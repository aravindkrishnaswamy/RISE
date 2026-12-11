#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include <cmath>
#include <iostream>
using namespace RISE::Simulation::Parcels;
namespace { unsigned fail=0,pass=0;
void Check(bool b,const char* message) { if(b)++pass;else{++fail;std::cerr<<"FAIL: "<<message<<'\n';} }
bool Near(double a,double b,double rel=1e-10) {return std::isfinite(a)&&std::isfinite(b)&&std::abs(a-b)<=rel*std::max(1.0,std::max(std::abs(a),std::abs(b)));}
}
int main() {
 std::string error;
 for(const char* id:{"water","propane","heptane","ice","char_ember"}) {
  SubstanceRecord s;const bool found=FindSubstance(id,s,error);Check(found,"built-in substance loads");if(!found)continue;
  Check(s.Validate(error),"built-in thermodynamic record validates");
  if(s.hasVaporPhase) {
   Check(s.VaporEnthalpy(300)==0,"vapor reference enthalpy is exactly zero");
   double boilingFraction=0;
   Check(s.TemperatureFromEnthalpy(s.LiquidEnthalpy(s.boilingTemperature),boilingFraction)==s.boilingTemperature&&boilingFraction==1,"boiling enthalpy selects the exact saturation endpoint");
   Check(Near(s.SaturationPressure(s.boilingTemperature),s.referencePressure),"saturation pressure equals boiling anchor");
   for(double t:{200.0,231.02,273.15,299.0,300.0,373.15,1000.0,5000.0}) {
    Check(std::isfinite(s.VaporEnthalpy(t)) && s.VaporCp(t)>0,"vapor cp and enthalpy cover full parcel domain");
    Check(Near(s.LatentHeat(t),s.VaporEnthalpy(t)-s.LiquidEnthalpy(t)),"Kirchhoff cycle closes independently at each temperature");
   }
   const double dt=1e-3;
   Check(Near((s.VaporEnthalpy(300+dt)-s.VaporEnthalpy(300-dt))/(2*dt),s.VaporCp(300),2e-7),"low-temperature continuation is C1 at300K");
   const double t=0.5*(s.minimumTemperature+s.boilingTemperature),f=(s.phase==SubstancePhase::MeltableSolid && t<s.meltingTemperature)?0:1;
   const double dlog=(std::log(s.SaturationPressure(t+dt,f))-std::log(s.SaturationPressure(t-dt,f)))/(2*dt);
   const double latent=s.VaporEnthalpy(t)-s.CondensedEnthalpy(t,f);
   Check(Near(dlog,latent*s.molarMass/(8314.46261815324*t*t),3e-7),"analytic Clausius-Clapeyron derivative matches phase latent heat");
  }else {
   Check(s.SaturationPressure(1000)==0,"inert solid has zero saturation pressure");
   Check(s.absorptionEfficiency==0.92 && s.density==1350,"char radiative and density constants match spec");
  }
  for(double t:{200.0,250.0,300.0}) {
   if(s.hasVaporPhase && t>s.boilingTemperature)continue;
   double fraction=0;const double h=s.CondensedEnthalpy(t);
   Check(Near(s.TemperatureFromEnthalpy(h,fraction),t),"condensed enthalpy inverts below boiling");
  }
 }
 SubstanceRecord water,ice,propane;FindSubstance("water",water,error);FindSubstance("ice",ice,error);FindSubstance("propane",propane,error);
 Check(water.latentHeatAtReference==2438000,"water retains explicit300K latent anchor");
 Check(propane.boilingTemperature==231.02,"propane retains cryogenic boiling anchor");
 for(double t:{300.0,500.0,1000.0,3000.0,5000.0}) {
  double h=0,cp=0;
  const auto& ref=RISE::FireSimulationMethaneRecord::PhysicalV1();
  Check(ref.SensibleEnthalpyJPerKG("H2O",t,h,&error)&&Near(h,water.VaporEnthalpy(t),2e-12),"water uses frozen NASA vapor enthalpy without model fit");
  Check(ref.CpJPerKGK("H2O",t,cp,&error)&&Near(cp,water.VaporCp(t),2e-12),"water uses frozen NASA vapor cp without model fit");
 }
 const double low=ice.CondensedEnthalpy(ice.meltingTemperature,0),high=ice.LiquidEnthalpy(ice.meltingTemperature);
 double f=0;
 Check(Near(high-low,ice.fusionHeat),"ice fusion jump equals configured fusion heat");
 Check(ice.TemperatureFromEnthalpy((low+high)/2,f)==ice.meltingTemperature&&Near(f,0.5),"slush enthalpy inverts to isothermal half melt");
 Check(Near(ice.SaturationPressure(ice.meltingTemperature,0),ice.SaturationPressure(ice.meltingTemperature,1)),"solid and liquid saturation branches meet continuously");
 Check(ice.SaturationPressure(240,0)<ice.SaturationPressure(240,1),"ice saturation lies below supercooled-liquid branch");
 SubstanceRecord untouched=water;Check(!FindSubstance("absent",untouched,error)&&untouched.id==water.id,"unknown substance refuses without mutating destination");
 std::cout<<"SubstanceRecordTest: "<<pass<<" passed, "<<fail<<" failed\n";return fail?1:0;
}
