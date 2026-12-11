#include "../src/Library/Simulation/Parcels/ParcelKernel.h"
#include <algorithm>
#include <cmath>
#include <iostream>
using namespace RISE::Simulation::Parcels;
namespace {unsigned pass=0,fail=0;constexpr double pi=3.141592653589793238462643383279502884;
void Check(bool b,const char* message){if(b)++pass;else{++fail;std::cerr<<"FAIL: "<<message<<'\n';}}
bool Near(double a,double b,double r=1e-11){return std::isfinite(a)&&std::isfinite(b)&&std::abs(a-b)<=r*std::max(1e-25,std::max(std::abs(a),std::abs(b)));}
Parcel Make(const SubstanceRecord& s,double radius,double temperature) {Parcel p;p.mass=4*pi*s.density*radius*radius*radius/3;p.specificEnthalpy=s.CondensedEnthalpy(temperature);return p;}
}
int main(){
 for(double conv:{-100.0,0.0,100.0}) for(double absorb:{0.0,50.0,200.0}) for(double emit:{0.0,50.0,200.0}) for(double target:{-300.0,-50.0,0.0,50.0,300.0}){
  const auto h=ApportionCappedHeat(conv,absorb-emit,target);
  Check(Near(h.convection+h.radiation,target)||std::abs(h.convection+h.radiation-target)<1e-12,"capped heat conserves every signed target");
  Check(h.radiationCap>=0&&h.radiationCap<=1&&h.radiationCap*absorb-h.radiation>=-1e-12,"capped heat retains nonnegative thermal emission");
 }
 for(double x:{0.0,1e-12,1e-6,0.000999,0.001,0.1,1.0,1000.0}) {
  auto d=EvaluateDragFactors(x);const long double xx=x;
  const double e=static_cast<double>(-std::expm1(-xx));
  const double phi=x==0?0:static_cast<double>(1+std::expm1(-xx)/xx);
  Check(Near(d.e1,e),"drag exponential matches long-double oracle");
  Check(std::abs(d.phi2-phi)<4e-12,"drag phi2 is cancellation-safe across threshold");
 }
 Check(SpaldingMassNumber(1,0)==20 && SpaldingMassNumber(1,1)==0,"division-free saturated mass-transfer endpoints");
 Check(SpaldingMassNumber(0,1)==-0.9,"condensation number bounded below");
 Check(Near(CarrierMolarMass(18.01528,1-1e-7,18.01528),28.97),"near-pure vapor uses physical carrier fallback");
 std::string error;SubstanceRecord water,propane,heptane,charcoal;FindSubstance("water",water,error);FindSubstance("propane",propane,error);FindSubstance("heptane",heptane,error);FindSubstance("char_ember",charcoal,error);
 // Initial d2 slope against the analytic stagnant-gas Godsave law; the
 // short step bounds thermal drift without changing thermophysical properties.
 auto iso=water;iso.absorptionEfficiency=0;
 MediumSample air;air.gravity={0,0,0};air.temperature=300;
 const Parcel p=Make(iso,100e-6,300);ParcelStep step;
 Check(AdvanceParcel(iso,p,air,1e-6,step,error),"d2 fixture advances");
 const double x=iso.SaturationPressure(300)/air.pressure;
 const double ys=x*iso.molarMass/(x*iso.molarMass+(1-x)*air.carrierMolarMass);
 const double slope=-8*air.density*air.diffusivity/iso.density*std::log1p(ys/(1-ys));
 const double actual=4*(std::pow(ParcelRadius(iso,step.parcel.mass),2)-1e-8)/1e-6;
 Check(std::abs(actual-slope)/std::abs(slope)<0.01,"Godsave d2-law error below1percent");
 for(const auto& s:{propane,heptane}) {
  const double t=s.id=="propane"?231.02:300.0;const auto drop=Make(s,100e-6,t);
  Check(AdvanceParcel(s,drop,air,1e-4,step,error)&&step.parcel.mass>0&&step.parcel.mass<drop.mass,"propane and heptane evaporate in300K dry air");
  double fraction=0;Check(s.TemperatureFromEnthalpy(step.parcel.specificEnthalpy,fraction)>=200,"fuel parcel stays above200K floor");
 }
 MediumSample steam=air;steam.temperature=450;steam.vaporMassFraction=1;steam.molarMass=water.molarMass;
 const auto boiling=Make(water,50e-6,water.boilingTemperature);
 Check(AdvanceParcel(water,boiling,steam,1e-4,step,error)&&step.parcel.mass<boiling.mass,"pure-steam hot pocket permits heat-driven boiling");
 double fraction=0;Check(Near(water.TemperatureFromEnthalpy(step.parcel.specificEnthalpy,fraction),water.boilingTemperature),"boiling plateau holds saturation temperature");
 auto micro=Make(water,0.8e-6,300);MediumSample hot=air;hot.temperature=1200;hot.radiationG=4*5.670374419e-8*std::pow(1200.0,4);
 Check(AdvanceParcel(water,micro,hot,0.1,step,error)&&step.parcel.mass==0&&step.aliveTime<0.1,"micron burnout clips heat and gravity to survival time");
 Check(std::isfinite(step.gravityImpulse[2])&&std::isfinite(step.radiationEnergy)&&step.parcel.velocity==Vec3{},"zero-mass burnout never divides by zero relaxation time");
 MediumSample warm=air;
 const auto diffDrop=Make(water,0.8e-6,300);
 const double xs=water.SaturationPressure(300)/warm.pressure;
 const double ysDiff=xs*water.molarMass/(xs*water.molarMass+(1-xs)*warm.carrierMolarMass);
 const double expectedLife=0.8e-6*0.8e-6*water.density/(2*warm.density*warm.diffusivity*std::log1p(ysDiff/(1-ysDiff)));
 // Choose the gas temperature analytically so the full diffusive-burnout
 // enthalpy equation has its interior root exactly at300K (not the boil cap).
 const double bt=std::expm1(water.VaporCp(300)*warm.density*warm.diffusivity/warm.conductivity*std::log1p(ysDiff/(1-ysDiff)));
 const double conductance=4*pi*(2.0/3)*0.8e-6*warm.conductivity*std::log1p(bt)/bt;
 const double emitted300=expectedLife*water.absorptionEfficiency*pi*0.5*0.8e-6*0.8e-6*4*5.670374419e-8*std::pow(300.0,4);
 warm.temperature=300+(diffDrop.mass*water.latentHeatAtReference+emitted300)/(expectedLife*conductance);
 Check(AdvanceParcel(water,diffDrop,warm,0.1,step,error)&&step.parcel.mass==0&&Near(step.aliveTime,expectedLife,1e-10),"sub-boiling diffusive burnout uses exact d2 survival time");
 const double emissionTemperature=std::pow(step.emissionEnergy/(step.aliveTime*water.absorptionEfficiency*pi*step.meanRadiusSquared*4*5.670374419e-8),0.25);
 Check(emissionTemperature<water.boilingTemperature&&emissionTemperature>200,"diffusive burnout remains strictly sub-boiling");
 if(!(emissionTemperature<water.boilingTemperature&&emissionTemperature>200))std::cerr<<"burnout fixture: expectedLife="<<expectedLife<<" actualLife="<<step.aliveTime<<" mass="<<step.parcel.mass<<" T="<<emissionTemperature<<" error="<<error<<"\n";
 const auto ember=Make(charcoal,100e-6,1000);
 Check(AdvanceParcel(charcoal,ember,air,0.001,step,error)&&step.parcel.mass==ember.mass&&step.parcel.specificEnthalpy<ember.specificEnthalpy,"inert ember cools without mass transfer");
 Check(step.emissionEnergy>=0,"ember emission remains nonnegative");
 // Locked-mass trimming has independent upper and lower endpoint checks.
 auto drop=Make(water,50e-6,350);
 Check(ReevaluateParcelHeat(water,drop,hot,0.01,drop.mass*1.1,step,error),"locked-mass hot condensation trim solves");
 Check(step.parcel.mass<=drop.mass*1.1&&step.parcel.mass>=drop.mass,"hot trim never increases requested condensation");
 Check(step.emissionEnergy>=0&&step.radiationCap>=0&&step.radiationCap<=1,"post-trim heat partition remains physical");
 ParcelStep untouched;untouched.aliveTime=42;
 Check(!AdvanceParcel(water,drop,air,-1,untouched,error)&&untouched.aliveTime==42,"negative time refused without mutating result");

 // At normal boiling in pure propane vapor there is no concentration
 // gradient: only conduction supplies latent heat. This closed-form oracle
 // must not acquire a condensation flux from enthalpy-inversion roundoff.
 {
  auto fuel=propane;fuel.absorptionEfficiency=0;
  MediumSample pure;pure.gravity={0,0,0};pure.temperature=500;
  pure.vaporMassFraction=1;pure.molarMass=fuel.molarMass;
  pure.density=pure.pressure*fuel.molarMass/(8314.46261815324*pure.temperature);
  pure.diffusivity=fuel.vaporDiffusivity;
  const auto initial=Make(fuel,100e-6,fuel.boilingTemperature);
  const double power=4*pi*100e-6*pure.conductivity*(pure.temperature-fuel.boilingTemperature);
  const double lifetime=initial.mass*425000.0/power; // Built-in normal-boiling latent anchor.
  Check(AdvanceParcel(fuel,initial,pure,lifetime*0.25,step,error),"pure-propane quarter-life step succeeds");
  if(!Near(step.parcel.mass,0.75*initial.mass,1e-12)) {
   std::cerr.precision(17);
   const double initialT=fuel.TemperatureFromEnthalpy(initial.specificEnthalpy,fraction);
   std::cerr<<"pure propane: T="<<initialT<<" Tsat="<<fuel.boilingTemperature
    <<" psat="<<fuel.SaturationPressure(initialT)<<" p="<<pure.pressure
    <<" final mass="<<step.parcel.mass<<" expected="<<0.75*initial.mass<<'\n';
  }
  Check(Near(step.parcel.mass,0.75*initial.mass,1e-12),"pure-propane conduction consumes exactly one-quarter mass");
  Check(AdvanceParcel(fuel,initial,pure,lifetime*2,step,error),"pure-propane burnout step succeeds");
  if(!(step.parcel.mass==0&&Near(step.aliveTime,lifetime,1e-12)))
   std::cerr<<"pure propane: alive="<<step.aliveTime<<" expected="<<lifetime<<'\n';
  Check(step.parcel.mass==0&&Near(step.aliveTime,lifetime,1e-12),"pure-propane burnout matches conduction lifetime");
 }
 std::cout<<"ParcelKernelTest: "<<pass<<" passed, "<<fail<<" failed\n";return fail?1:0;
}
