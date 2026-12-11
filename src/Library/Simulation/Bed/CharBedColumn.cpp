#include "pch.h"
#include "CharBedColumn.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
namespace RISE { namespace Simulation { namespace CharBed {
namespace {
constexpr double Sigma=5.670374419e-8;
bool Fail(std::string& error,const char* message){error=message;return false;}
bool Nonnegative(double v){return std::isfinite(v)&&v>=0;}
double Black(double t){return Sigma*t*t*t*t;}
bool Temperature(double t){return std::isfinite(t)&&t>=0&&t<=5000;}
bool Validate(const Materials& m,const CellState& s,const CellForcing& f,const Options& o,double dt,std::string& error){
 if(!m.charcoal.Validate(error)||!m.water.Validate(error)||!m.fuel.Validate(error))return false;
 if(m.charcoal.hasVaporPhase||!m.water.hasVaporPhase||!m.fuel.hasVaporPhase||m.water.phase!=Parcels::SubstancePhase::Liquid||m.fuel.phase!=Parcels::SubstancePhase::Liquid)
  return Fail(error,"bed requires inert char and liquid water/fuel thermodynamic records");
 if(!Nonnegative(s.charMassKGPerM2)||!Nonnegative(s.waterMassKGPerM2)||!Nonnegative(s.fuelMassKGPerM2)||!(s.charMassKGPerM2+s.waterMassKGPerM2+s.fuelMassKGPerM2>0))
  return Fail(error,"bed masses must be finite, nonnegative and not all zero");
 if(!std::isfinite(dt)||!(dt>0)||!std::isfinite(o.minimumTemperatureK)||!std::isfinite(o.maximumTemperatureK)||o.minimumTemperatureK<300||o.maximumTemperatureK>5000||o.minimumTemperatureK>o.maximumTemperatureK||!std::isfinite(s.temperatureK)||s.temperatureK<o.minimumTemperatureK||s.temperatureK>o.maximumTemperatureK||!Nonnegative(o.emissivity)||o.emissivity>1)
  return Fail(error,"invalid bed interval, temperature bounds or emissivity");
 if((s.waterMassKGPerM2>0&&s.temperatureK>m.water.boilingTemperature)||(s.fuelMassKGPerM2>0&&s.temperatureK>m.fuel.boilingTemperature))
  return Fail(error,"initial retained liquid exceeds its boiling temperature");
 if(!Temperature(f.gasTemperatureK)||f.gasTemperatureK<300||!Nonnegative(f.incidentRadiationWPerM2)||!Nonnegative(f.convectionWPerM2K)||!Nonnegative(f.waterDepositionKGPerM2S)||!Nonnegative(f.fuelDepositionKGPerM2S)||!std::isfinite(f.depositionEnthalpyWPerM2)||!Nonnegative(f.requestedWaterEvaporationKGPerM2S)||!Nonnegative(f.requestedPyrolysisKGPerM2S)||!Nonnegative(f.pyrolysisExcessJPerKG)||!std::isfinite(f.cellHeightM)||!(f.cellHeightM>0)||!Nonnegative(f.gasHeadroomAbove300JPerM3))
  return Fail(error,"invalid bed forcing or gas cooling headroom");
 if(f.gasTemperatureK==300&&f.gasHeadroomAbove300JPerM3!=0)return Fail(error,"gas at the300K floor has no cooling headroom");
 return true;
}
}
bool SweepFloorIrradiance(const ColumnGrid& g,std::vector<double>& wattsPerM2,std::string& error){
 const auto limit=std::numeric_limits<std::size_t>::max();
 if(!g.nx||!g.ny||!g.nz||g.nx>limit/g.ny||g.nx*g.ny>limit/g.nz||g.cells.size()!=g.nx*g.ny*g.nz||!std::isfinite(g.cellHeightM)||!(g.cellHeightM>0)||!Temperature(g.topTemperatureK))
  return Fail(error,"invalid char-bed column dimensions, temperature or spacing");
 for(const auto& c:g.cells){
  if(!Temperature(c.temperatureK)||!Nonnegative(c.co2AbsorptionPerM)||!Nonnegative(c.coreWaterAbsorptionPerM)||!Nonnegative(c.companionWaterAbsorptionPerM)||!Nonnegative(c.sootAbsorptionPerM)||!Nonnegative(c.sprayAbsorptionPerM))return Fail(error,"invalid total-species column temperature or absorption");
  if(!std::isfinite(c.co2AbsorptionPerM+c.coreWaterAbsorptionPerM+c.companionWaterAbsorptionPerM+c.sootAbsorptionPerM+c.sprayAbsorptionPerM))return Fail(error,"total column absorption overflows");
 }
 const std::size_t columns=g.nx*g.ny;std::vector<double> result(columns,Black(g.topTemperatureK));
 // One downward pass. The affine update preserves isothermal columns exactly.
 for(std::size_t z=g.nz;z>0;--z)for(std::size_t c=0;c<columns;++c){const auto& cell=g.cells[c+columns*(z-1)];
  const double k=cell.co2AbsorptionPerM+cell.coreWaterAbsorptionPerM+cell.companionWaterAbsorptionPerM+cell.sootAbsorptionPerM+cell.sprayAbsorptionPerM;
  result[c]+=(Black(cell.temperatureK)-result[c])*(-std::expm1(-k*g.cellHeightM));
 }
 wattsPerM2=std::move(result);return true;
}
bool DefaultMaterials(Materials& materials,std::string& error){
 Materials result;if(!Parcels::FindSubstance("char_ember",result.charcoal,error)||!Parcels::FindSubstance("water",result.water,error)||!Parcels::FindSubstance("heptane",result.fuel,error))return false;
 materials=std::move(result);return true;
}
double Enthalpy(const Materials& m,const CellState& s){return s.charMassKGPerM2*m.charcoal.CondensedEnthalpy(s.temperatureK)+s.waterMassKGPerM2*m.water.LiquidEnthalpy(s.temperatureK)+s.fuelMassKGPerM2*m.fuel.LiquidEnthalpy(s.temperatureK);}
bool AdvanceCell(const Materials& m,const CellState& s,const CellForcing& f,const Options& o,double dt,StepResult& output,std::string& error){
 if(!Validate(m,s,f,o,dt,error))return false;
 const double waterAvailable=s.waterMassKGPerM2+dt*f.waterDepositionKGPerM2S,fuelAvailable=s.fuelMassKGPerM2+dt*f.fuelDepositionKGPerM2S;
 if(!std::isfinite(waterAvailable)||!std::isfinite(fuelAvailable))return Fail(error,"bed deposition inventory overflows");
 // Apply the stated rate bounds directly. In particular, fresh deposition
 // at rate r can leave at exactly r; (dt*r)/dt need not round back to r.
 const double waterLimit=s.waterMassKGPerM2/dt+f.waterDepositionKGPerM2S;
 const double fuelLimit=s.fuelMassKGPerM2/dt+f.fuelDepositionKGPerM2S;
 const double waterRate=std::min(f.requestedWaterEvaporationKGPerM2S,waterLimit);
 const double fuelRate=std::min(f.requestedPyrolysisKGPerM2S,fuelLimit);
 const double waterLost=waterRate==waterLimit?waterAvailable:std::min(waterAvailable,dt*waterRate);
 const double fuelLost=fuelRate==fuelLimit?fuelAvailable:std::min(fuelAvailable,dt*fuelRate);
 StepResult result;result.state=s;result.state.waterMassKGPerM2=waterAvailable-waterLost;result.state.fuelMassKGPerM2=fuelAvailable-fuelLost;
 double lo=o.minimumTemperatureK,hi=o.maximumTemperatureK;
 if(result.state.waterMassKGPerM2>0)hi=std::min(hi,m.water.boilingTemperature);
 if(result.state.fuelMassKGPerM2>0)hi=std::min(hi,m.fuel.boilingTemperature);
 if(lo>hi)return Fail(error,"no temperature interval retains the requested liquid inventory");
 const double coolingLimit=f.gasHeadroomAbove300JPerM3*f.cellHeightM/dt;
 const auto wall=[&](double t){return std::max(f.convectionWPerM2K*(t-f.gasTemperatureK),-coolingLimit);};
 const auto radiation=[&](double t){return o.emissivity*(f.incidentRadiationWPerM2-Black(t));};
 const double initialCharH=m.charcoal.CondensedEnthalpy(s.temperatureK);
 const auto residual=[&](double t){
  // Liquid differences use Cp*dT directly, avoiding latent-anchor cancellation.
  const double storage=s.charMassKGPerM2*(m.charcoal.CondensedEnthalpy(t)-initialCharH)+(s.waterMassKGPerM2*m.water.liquidCp+s.fuelMassKGPerM2*m.fuel.liquidCp)*(t-s.temperatureK);
  // Sum the liquid burden before subtracting it from the combined incoming
  // flux, so isothermal mixed deposition cancels exactly at a thermal bound.
  const double depositionBurden=f.waterDepositionKGPerM2S*m.water.LiquidEnthalpy(t)+f.fuelDepositionKGPerM2S*m.fuel.LiquidEnthalpy(t);
  const double depositionNet=f.depositionEnthalpyWPerM2-depositionBurden;
  const double net=radiation(t)-wall(t)+depositionNet-waterRate*m.water.LatentHeat(t)-fuelRate*(m.fuel.LatentHeat(t)+f.pyrolysisExcessJPerKG);
  return storage-dt*net;
 };
 double lowValue=residual(lo),highValue=residual(hi);
 if(!std::isfinite(lowValue)||!std::isfinite(highValue)||lowValue>0||highValue<0)return Fail(error,"requested bed rates have no admissible thermal root");
 double temperature=lo;
 if(lowValue==0)temperature=lo;
 else if(highValue==0)temperature=hi;
 else if(s.temperatureK>=lo&&s.temperatureK<=hi&&residual(s.temperatureK)==0)temperature=s.temperatureK;
 else {
  // Inventory bounds give positive retained-liquid/emitted-vapor heat capacities.
  for(unsigned iteration=0;iteration<128;++iteration){const double mid=lo+(hi-lo)*.5;if(mid==lo||mid==hi)break;
   const double value=residual(mid);if(!std::isfinite(value))return Fail(error,"bed thermal residual overflows");
   if(value==0){lo=hi=mid;lowValue=highValue=0;break;}
   if(value<0){lo=mid;lowValue=value;}else{hi=mid;highValue=value;}}
  temperature=std::abs(lowValue)<=std::abs(highValue)?lo:hi;
 }
 result.state.temperatureK=temperature;result.initialEnthalpyJPerM2=Enthalpy(m,s);result.finalEnthalpyJPerM2=Enthalpy(m,result.state);
 result.waterEvaporationKGPerM2S=waterRate;result.fuelOutgassingKGPerM2S=fuelRate;
 result.waterVaporSourceKGPerM3S=waterRate/f.cellHeightM;result.fuelVaporSourceKGPerM3S=fuelRate/f.cellHeightM;
 result.floorHeatingWPerM3=wall(temperature)/f.cellHeightM;
 result.waterVaporEnthalpyWPerM3=result.waterVaporSourceKGPerM3S*m.water.VaporEnthalpy(temperature);
 result.fuelVaporEnthalpyWPerM3=result.fuelVaporSourceKGPerM3S*m.fuel.VaporEnthalpy(temperature);
 result.radiationNetWPerM2=radiation(temperature);result.pyrolysisReactionWPerM2=fuelRate*f.pyrolysisExcessJPerKG;
 result.unextractedCoolingJPerM2=std::max(0.0,wall(temperature)-f.convectionWPerM2K*(temperature-f.gasTemperatureK))*dt;
 for(double v:{result.initialEnthalpyJPerM2,result.finalEnthalpyJPerM2,waterRate,fuelRate,result.waterVaporSourceKGPerM3S,result.fuelVaporSourceKGPerM3S,result.floorHeatingWPerM3,result.waterVaporEnthalpyWPerM3,result.fuelVaporEnthalpyWPerM3,result.radiationNetWPerM2,result.pyrolysisReactionWPerM2,result.unextractedCoolingJPerM2})
  if(!std::isfinite(v))return Fail(error,"bed source result overflows");
 output=std::move(result);return true;
}
} } }
