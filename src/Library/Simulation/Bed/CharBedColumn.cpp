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
 if (!Nonnegative(s.pendingCoolingJPerM2))
    return Fail(error,"pending bed cooling must be finite and nonnegative");
 if(!Nonnegative(s.charMassKGPerM2)||!Nonnegative(s.waterMassKGPerM2)||!Nonnegative(s.fuelMassKGPerM2)||!(s.charMassKGPerM2+s.waterMassKGPerM2+s.fuelMassKGPerM2>0))
  return Fail(error,"bed masses must be finite, nonnegative and not all zero");
 if(!std::isfinite(dt)||!(dt>0)||!std::isfinite(o.minimumTemperatureK)||!std::isfinite(o.maximumTemperatureK)||o.minimumTemperatureK<250||o.maximumTemperatureK>5000||o.minimumTemperatureK>o.maximumTemperatureK||!std::isfinite(s.temperatureK)||s.temperatureK<o.minimumTemperatureK||s.temperatureK>o.maximumTemperatureK||!Nonnegative(o.emissivity)||o.emissivity>1)
  return Fail(error,"invalid bed interval, temperature bounds or emissivity");
 if((s.waterMassKGPerM2>0&&s.temperatureK>m.water.boilingTemperature)||(s.fuelMassKGPerM2>0&&s.temperatureK>m.fuel.boilingTemperature))
  return Fail(error,"initial retained liquid exceeds its boiling temperature");
 if(!Temperature(f.gasTemperatureK)||f.gasTemperatureK<o.minimumTemperatureK||!Nonnegative(f.incidentRadiationWPerM2)||!Nonnegative(f.convectionWPerM2K)||!Nonnegative(f.waterDepositionKGPerM2S)||!Nonnegative(f.fuelDepositionKGPerM2S)||!std::isfinite(f.depositionEnthalpyWPerM2)||!Nonnegative(f.requestedWaterEvaporationKGPerM2S)||!Nonnegative(f.requestedPyrolysisKGPerM2S)||!Nonnegative(f.pyrolysisExcessJPerKG)||!std::isfinite(f.cellHeightM)||!(f.cellHeightM>0)||!Nonnegative(f.gasHeadroomAboveFloorJPerM3))
  return Fail(error,"invalid bed forcing or gas cooling headroom");
 if(f.gasTemperatureK==o.minimumTemperatureK&&f.gasHeadroomAboveFloorJPerM3!=0)return Fail(error,"gas at the temperature floor has no cooling headroom");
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
 if (o.solveSaturation && (f.requestedWaterEvaporationKGPerM2S!=0 || f.requestedPyrolysisKGPerM2S!=0))
    return Fail(error,"a saturation solve cannot also prescribe evaporation or outgassing rates");
 const double waterAvailable=s.waterMassKGPerM2+dt*f.waterDepositionKGPerM2S,fuelAvailable=s.fuelMassKGPerM2+dt*f.fuelDepositionKGPerM2S;
 if(!std::isfinite(waterAvailable)||!std::isfinite(fuelAvailable))return Fail(error,"bed deposition inventory overflows");
 // Apply the stated rate bounds directly. In particular, fresh deposition
 // at rate r can leave at exactly r; (dt*r)/dt need not round back to r.
 const double waterLimit=s.waterMassKGPerM2/dt+f.waterDepositionKGPerM2S;
 const double fuelLimit=s.fuelMassKGPerM2/dt+f.fuelDepositionKGPerM2S;
 double waterRate = std::min(f.requestedWaterEvaporationKGPerM2S,waterLimit);
 double fuelRate = std::min(f.requestedPyrolysisKGPerM2S,fuelLimit);
 double lo=o.minimumTemperatureK,hi=o.maximumTemperatureK;
 const double coolingLimit=f.gasHeadroomAboveFloorJPerM3*f.cellHeightM/dt;
 // The bank is a deferred gas-to-bed transfer, not heat already received.
 // New convection gets first use of gas headroom. Limit repayment to one
 // additional convective dose so it vanishes continuously at equilibrium
 // and the implicit residual remains monotone even as heat flow reverses.
 const auto convection = [&](double t) {
    return f.convectionWPerM2K*(t-f.gasTemperatureK);
 };
 const auto repayment = [&](double q) {
    const double spare = std::max(0.0,std::min(-q,coolingLimit+q));
    return std::min(s.pendingCoolingJPerM2,dt*spare);
 };
 const auto wall = [&](double t) {
    const double q = convection(t);
    return std::max(q-repayment(q)/dt,-coolingLimit);
 };
 const auto radiation=[&](double t){return o.emissivity*(f.incidentRadiationWPerM2-Black(t));};
 const double initialCharH=m.charcoal.CondensedEnthalpy(s.temperatureK);
 const auto residual = [&](double t, bool checkEndpoint = false) {
    // Use Cp*dT to avoid subtracting two large latent anchors.
    const double storage = s.charMassKGPerM2*(m.charcoal.CondensedEnthalpy(t)-initialCharH)
        + (s.waterMassKGPerM2*m.water.liquidCp+s.fuelMassKGPerM2*m.fuel.liquidCp)*(t-s.temperatureK);
    const double waterIn = f.waterDepositionKGPerM2S*m.water.LiquidEnthalpy(t);
    const double fuelIn = f.fuelDepositionKGPerM2S*m.fuel.LiquidEnthalpy(t);
    const double waterOut = waterRate*m.water.LatentHeat(t);
    const double fuelOut = fuelRate*(m.fuel.LatentHeat(t)+f.pyrolysisExcessJPerKG);
    const double rad = radiation(t), conv = wall(t);
    const double net = rad-conv+f.depositionEnthalpyWPerM2-waterIn-fuelIn-waterOut-fuelOut;
    const double value = storage-dt*net;
    if (checkEndpoint) {
        // At a bound or the frozen temperature, compare against the roundoff
        // of the input energies before cancellation. A caller may use fused
        // multiply-adds or reduce the incoming flux in a different order.
        const double scale = std::max(std::abs(storage),dt*std::max({
            std::abs(rad),std::abs(conv),std::abs(f.depositionEnthalpyWPerM2),
            std::abs(waterIn),std::abs(fuelIn),std::abs(waterOut),std::abs(fuelOut)}));
        if (std::isfinite(scale) && std::abs(value) <= 8*std::numeric_limits<double>::epsilon()*scale)
            return 0.0;
    }
    return value;
 };
 if (o.solveSaturation) {
    // Each liquid adds a jump of limit*latent to the otherwise increasing
    // residual at its boiling point. Walk the two jumps in temperature order.
    // At a common boiling point use water first to break the degeneracy.
    struct Phase {
        const Parcels::SubstanceRecord& liquid;
        double limit;
        double extra;
        double& rate;
    };
    const Phase water{m.water,waterLimit,0,waterRate};
    const Phase fuel{m.fuel,fuelLimit,f.pyrolysisExcessJPerKG,fuelRate};
    const bool waterFirst = m.water.boilingTemperature <= m.fuel.boilingTemperature;
    for (const Phase& phase : {waterFirst ? water : fuel, waterFirst ? fuel : water}) {
        if (phase.limit == 0) continue;
        const double boiling = phase.liquid.boilingTemperature;
        if (boiling > hi) break;
        if (boiling < lo) {
            // A newly deposited volatile may boil below the gas domain.
            phase.rate = phase.limit;
            continue;
        }
        if (s.temperatureK >= lo && s.temperatureK <= boiling && residual(s.temperatureK,true) == 0)
            break;
        const double before = residual(boiling,true);
        if (!std::isfinite(before)) return Fail(error,"bed saturation residual overflows");
        if (before >= 0) break;  // subcooled or just reaching saturation

        phase.rate = phase.limit;
        const double after = residual(boiling,true);
        if (!std::isfinite(after)) return Fail(error,"bed outgassing residual overflows");
        lo = boiling;
        if (after < 0) continue;  // fully vaporized, sensible heat remains

        // Saturated endpoint. At exact exhaustion preserve the cap directly.
        if (after > 0) {
            const double burden = phase.liquid.LatentHeat(boiling)+phase.extra;
            phase.rate = std::min(phase.limit,(-before/dt)/burden);
        }
        hi = boiling;
        break;
    }
 }
 const double waterLost=waterRate==waterLimit?waterAvailable:std::min(waterAvailable,dt*waterRate);
 const double fuelLost=fuelRate==fuelLimit?fuelAvailable:std::min(fuelAvailable,dt*fuelRate);
 StepResult result;result.state=s;result.state.waterMassKGPerM2=waterAvailable-waterLost;result.state.fuelMassKGPerM2=fuelAvailable-fuelLost;
 if(result.state.waterMassKGPerM2>0)hi=std::min(hi,m.water.boilingTemperature);
 if(result.state.fuelMassKGPerM2>0)hi=std::min(hi,m.fuel.boilingTemperature);
 if(lo>hi)return Fail(error,"no temperature interval retains the requested liquid inventory");
 double lowValue=residual(lo,true),highValue=residual(hi,true);
 // Prefer a balanced frozen state even one ULP inside a bound. The
 // independently evaluated graphite primitive can round in either direction.
 const bool balanced = s.temperatureK>=lo && s.temperatureK<=hi && residual(s.temperatureK,true)==0;
 if (!std::isfinite(lowValue) || !std::isfinite(highValue) ||
     (!balanced && (lowValue>0 || highValue<0)))
    return Fail(error,"requested bed rates have no admissible thermal root");
 double temperature=lo;
 if (balanced) temperature=s.temperatureK;
 else if(lowValue==0)temperature=lo;
 else if(highValue==0)temperature=hi;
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
 const double requestedWall = convection(temperature);
 result.unextractedCoolingJPerM2 = std::max(0.0,-coolingLimit-requestedWall)*dt;
 result.state.pendingCoolingJPerM2 = (s.pendingCoolingJPerM2-repayment(requestedWall))
                                    + result.unextractedCoolingJPerM2;
 // A bed at or above the gas temperature owes the gas nothing: forget the
 // deferral rather than let a stale balance heat the bed in a later step.
 if (requestedWall >= 0) {
    result.clearedCoolingJPerM2 = result.state.pendingCoolingJPerM2;
    result.state.pendingCoolingJPerM2 = 0;
 }
 if (!std::isfinite(result.state.pendingCoolingJPerM2))
    return Fail(error,"pending bed cooling overflows");
 for(double v:{result.initialEnthalpyJPerM2,result.finalEnthalpyJPerM2,waterRate,fuelRate,result.waterVaporSourceKGPerM3S,result.fuelVaporSourceKGPerM3S,result.floorHeatingWPerM3,result.waterVaporEnthalpyWPerM3,result.fuelVaporEnthalpyWPerM3,result.radiationNetWPerM2,result.pyrolysisReactionWPerM2,result.unextractedCoolingJPerM2,result.clearedCoolingJPerM2})
  if(!std::isfinite(v))return Fail(error,"bed source result overflows");
 output=std::move(result);return true;
}
} } }
