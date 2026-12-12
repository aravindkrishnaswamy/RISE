#include "../src/Library/Simulation/Parcels/ParcelKernel.h"
#include <algorithm>
#include <cmath>
#include <iostream>
using namespace RISE::Simulation::Parcels;
namespace {unsigned pass=0,fail=0;constexpr double pi=3.141592653589793238462643383279502884;
void Check(bool b,const char* message){if(b)++pass;else{++fail;std::cerr<<"FAIL: "<<message<<'\n';}}
bool Near(double a,double b,double r=1e-11){return std::isfinite(a)&&std::isfinite(b)&&std::abs(a-b)<=r*std::max(1e-25,std::max(std::abs(a),std::abs(b)));}
Parcel Make(const SubstanceRecord& s,double radius,double temperature) {Parcel p;p.mass=4*pi*s.density*radius*radius*radius/3;p.specificEnthalpy=s.CondensedEnthalpy(temperature);return p;}

// Dry, stagnant film. At the wet bulb, the enthalpy flux needed to
// evaporate the diffusive mass flux is exactly the incoming heat flux.
double DryMassNumber(const SubstanceRecord& s, const MediumSample& gas, double temperature)
{
    const double p = s.SaturationPressure(temperature);
    return (p / (gas.pressure - p)) * (s.molarMass / gas.carrierMolarMass);
}

double DryHeatNumber(const SubstanceRecord& s, const MediumSample& gas, double temperature)
{
    const double phi = s.VaporCp(temperature) * gas.density * gas.diffusivity / gas.conductivity;
    return std::pow(1 + DryMassNumber(s, gas, temperature), phi) - 1;
}

void DropletLifetime(SubstanceRecord s, double gasTemperature)
{
    s.absorptionEfficiency = 0;
    MediumSample gas;
    gas.gravity = {};
    gas.temperature = gasTemperature;
    gas.diffusivity = s.vaporDiffusivity;

    // Solve the steady Spalding balance independently, before advancing
    // the drop. Sh = Nu = 2 for a stagnant spherical film.
    double lo = s.minimumTemperature, hi = std::min(gas.temperature, s.boilingTemperature);
    for (unsigned i = 0; i < 64; ++i) {
        const double t = (lo + hi) / 2;
        const double input = s.VaporCp(t) * (gas.temperature - t);
        if (DryHeatNumber(s, gas, t) * s.LatentHeat(t) < input) lo = t;
        else hi = t;
    }
    const double wetBulb = (lo + hi) / 2;
    Check(wetBulb > s.minimumTemperature && wetBulb < s.boilingTemperature,
        "dry film has an interior wet-bulb solution");
    const double slope = 8 * gas.density * gas.diffusivity
        * std::log1p(DryMassNumber(s, gas, wetBulb)) / s.density;
    const double radius = 25e-6;
    const double lifetime = 4 * radius * radius / slope;
    Parcel drop = Make(s, radius, wetBulb);
    const double initialMass = drop.mass;
    double elapsed = 0, worstD2 = 0, worstTemperature = 0;
    std::string error;
    for (unsigned i = 0; i < 1024 && drop.mass > 0; ++i) {
        // Thermal relaxation scales as r². Resolve it as the analytic
        // radius shrinks, then cross burnout from 1 um (above the fold).
        const double remaining = lifetime - elapsed;
        const double dt = remaining <= lifetime / (25 * 25)
            ? 2 * remaining : std::min(lifetime / 512.5, remaining / 64);
        ParcelStep step;
        if (!AdvanceParcel(s, drop, gas, dt, step, error) ||
            !(step.aliveTime > 0 && step.aliveTime <= dt && step.parcel.mass < drop.mass)) {
            std::cerr << s.id << " step " << i << " " << error << '\n';
            Check(false, "d2-law advances with strictly decreasing mass");
            return;
        }
        elapsed += step.aliveTime;
        drop = step.parcel;
        const double normalizedD2 = std::pow(drop.mass / initialMass, 2.0 / 3);
        worstD2 = std::max(worstD2, std::abs(normalizedD2 - (1 - elapsed / lifetime)));
        if (drop.mass > 0) {
            double fraction = 0;
            const double t = s.TemperatureFromEnthalpy(drop.specificEnthalpy, fraction);
            worstTemperature = std::max(worstTemperature, std::abs(t - wetBulb));
        }
    }
    std::cout << s.id << " at " << gasTemperature << " K, wet bulb " << wetBulb
        << " K, lifetime " << elapsed << " s, expected " << lifetime
        << " s, max normalized d2 error " << worstD2 << '\n';
    Check(drop.mass == 0 && std::abs(elapsed / lifetime - 1) < 0.01,
        "Godsave d2-law lifetime within 1 percent through burnout");
    Check(worstD2 < 0.01, "normalized diameter squared tracks the full analytic trajectory");
    Check(worstTemperature < 1e-6, "stagnant droplet stays at the independently solved wet bulb");
}

void CarrierBounds()
{
    // A generic nine-channel medium has no fire-manifold marker. Exercise
    // the reconstruction bounds separately, including binary32 cancellation.
    constexpr double vapor = 18.01528;
    const double almostPure = static_cast<double>(0.99998f);
    const double low = static_cast<double>(18.0152f);
    const double high = static_cast<double>(18.0156f);
    Check(CarrierMolarMass(low, almostPure, vapor) < 16
        && CarrierMolarMass(high, almostPure, vapor) > 45,
        "generic carriers are not restricted to the fire manifold");
    Check(CarrierMolarMass(low, almostPure, vapor, 28.97, 16, 45) == 16
        && CarrierMolarMass(high, almostPure, vapor, 28.97, 16, 45) == 45,
        "fire carrier bounds limit near-steam cancellation to 16 through 45 kg/kmol");
    Check(CarrierMolarMass(high, 0.999999f, vapor, 28.97, 16, 45) == 28.97,
        "near-pure steam uses the carrier fallback before reconstruction");
}

void HeatCapsAndTrims(const SubstanceRecord& water)
{
    // The excess or deficit must be charged to radiation first. Checking
    // only the sum cannot tell which component paid it.
    const auto excess = ApportionCappedHeat(-3, 8, 1);
    Check(excess.convection == -3 && excess.radiation == 4 && excess.radiationCap == 0.5,
        "upper cap halves absorbed and emitted radiation before changing convection");
    const auto deficit = ApportionCappedHeat(3, -8, -1);
    Check(deficit.convection == 3 && deficit.radiation == -4 && deficit.radiationCap == 1,
        "lower cap cuts net emission while retaining full absorption");

    MediumSample cold;
    cold.temperature = 200;
    const auto atFloor = Make(water, 50e-6, 200);
    ParcelStep step;
    std::string error;
    // At 200 K with no incident light, even a tiny radiative loss would
    // require cooling below the floor. Bisection alone cannot cap emission.
    Check(ReevaluateParcelHeat(water, atFloor, cold, 0.01, atFloor.mass, step, error)
        && step.temperature == 200 && step.radiationEnergy == 0 && step.emissionEnergy == 0,
        "lower endpoint extinguishes emission when no sensible heat is left");

    auto transparent = water;
    transparent.absorptionEfficiency = 0;
    const auto warm = Make(transparent, 50e-6, 300);
    // At the lower endpoint both heat fluxes vanish. The drop can fund
    // evaporation only from its initial 100 K of sensible heat.
    const double latent = transparent.VaporEnthalpy(200) - (-2438000 - 4180 * 100);
    const double expected = warm.mass * (1 - 4180 * 100 / latent);
    Check(ReevaluateParcelHeat(transparent, warm, cold, 0.01, warm.mass / 2, step, error)
        && Near(step.parcel.mass, expected) && Near(step.temperature, 200),
        "Stage 2A trims excess evaporation to the available sensible heat");

    const auto saturated = Make(water, 50e-6, 373.15);
    MediumSample hot;
    hot.temperature = 1000;
    Check(ReevaluateParcelHeat(water, saturated, hot, 0.01, 1.1 * saturated.mass, step, error)
        && step.parcel.mass == saturated.mass && step.temperature == 373.15,
        "Stage 2A cannot condense into an already heated boiling drop");
}

void BurnoutAndDrag(SubstanceRecord water)
{
    water.absorptionEfficiency = 0;
    MediumSample gas;
    ParcelStep step;
    std::string error;
    // Warm water diffuses away faster than the cold gas can supply latent
    // heat. Once the floor binds, average radius is 2r/3 until burnout.
    const double t = 340;
    const double bm = DryMassNumber(water, gas, t);
    const double bt = DryHeatNumber(water, gas, t);
    for (double r : {1e-6, 20e-6, 30e-6}) {
        const auto drop = Make(water, r, t);
        const double diffusion = r * r * water.density / (2 * gas.density * gas.diffusivity * std::log1p(bm));
        const double power = 4 * pi * (2 * r / 3) * gas.conductivity * 100 * std::log1p(bt) / bt;
        const double expected = drop.mass * (water.VaporEnthalpy(200) - drop.specificEnthalpy) / power;
        const double dt = 2 * expected;
        const bool ok = AdvanceParcel(water, drop, gas, dt, step, error);
        Check(ok && step.parcel.mass == 0 && step.temperature == 200
            && step.aliveTime > diffusion && step.aliveTime < dt && Near(step.aliveTime, expected),
            "cold burnout is heat-limited between diffusive death and the step end");
        if (ok) {
            // Dividing by the heat rate can round the survival time one
            // ULP beyond this shorter step. Never integrate beyond dt.
            const double shorter = std::nextafter(step.aliveTime, 0.0);
            Check(AdvanceParcel(water, drop, gas, shorter, step, error)
                && step.aliveTime <= shorter && Near(step.aliveTime, expected),
                "cold burnout survival is clamped to the requested duration");
        }
    }

    // No slip initially. The exact terminal-speed approach for the held
    // endpoint size depends strongly on radius during evaporation.
    const auto warm = Make(water, 20e-6, t);
    const double dt = 0.005;
    const bool advanced = AdvanceParcel(water, warm, gas, dt, step, error);
    const double finalRadius = std::cbrt(3 * step.parcel.mass / (4 * pi * water.density));
    const double tau = 2 * water.density * finalRadius * finalRadius / (9 * gas.viscosity);
    Check(advanced && step.parcel.mass > 0 && step.parcel.mass < warm.mass
        && Near(step.parcel.velocity[2], gas.gravity[2] * tau * (-std::expm1(-dt / tau))),
        "Stokes relaxation uses the evaporated endpoint radius");

    // Neither size has time to burn out physically in this short step.
    for (double r : {0.49e-6, 0.51e-6}) {
        const auto small = Make(water, r, 300);
        Check(AdvanceParcel(water, small, gas, 1e-10, step, error)
            && (r < 0.5e-6 ? step.parcel.mass == 0 && step.parcel.specificEnthalpy == 0
                           : step.parcel.mass > 0 && step.parcel.mass < small.mass),
            "only the sub-0.5 um endpoint folds into the gas");
    }
}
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
 CarrierBounds();
 HeatCapsAndTrims(water);
 BurnoutAndDrag(water);
 DropletLifetime(water, 300);
 DropletLifetime(water, 400);
 DropletLifetime(water, 600);
 DropletLifetime(heptane, 300);
 DropletLifetime(heptane, 600);
 DropletLifetime(propane, 300);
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
