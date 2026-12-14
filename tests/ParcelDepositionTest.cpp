#include "../src/Library/Simulation/Parcels/ParcelDeposition.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>

using namespace RISE::Simulation::Parcels;
namespace {
unsigned checks=0,failures=0;
void Check(bool ok,const std::string& name) {++checks;if(!ok){++failures;std::cerr<<"FAIL: "<<name<<'\n';}}
bool Near(double a,double b,double relative=2e-13,double absolute=1e-30) {return std::fabs(a-b)<=absolute+relative*std::max(std::fabs(a),std::fabs(b));}
ParcelState One(const Vec3& position) { ParcelState s;Parcel p;p.position=position;p.mass=1;p.multiplicity=1;std::string e;Check(s.Append(p,e),"test parcel append");return s; }
void CSR() {
 std::string e;GridDomain d;d.dimensions={{2,2,2}};d.cellWidth=1;
 auto s=One({{0.25,0.5,0.75}});DepositionCSR csr;
 Check(BuildDepositionCSR(d,s,csr,e),"interior CIC builds: "+e);
 Check(csr.pairs.size()==8 && csr.offsets.size()==9 && csr.stencils.size()==1,"interior CIC has eight unique targets");
 if(csr.stencils.size()==1) {
  double sum=0;for(unsigned i=0;i<csr.stencils[0].count;++i){const auto c=csr.stencils[0].entries[i];sum+=c.weight;
   const double expected=(c.cell%2?0.25:0.75)*((c.cell/2)%2?0.5:0.5)*((c.cell/4)%2?0.75:0.25);
   Check(Near(c.weight,expected),"CIC trilinear analytic weight");}
  Check(sum==1,"CIC weights sum to exactly one");
 }
 s=One({{-1e100,-3,-2}});Check(BuildDepositionCSR(d,s,csr,e),"outside corner clamps without integer overflow");
 Check(csr.pairs.size()==1 && csr.pairs[0].cell==0 && csr.stencils[0].entries[0].weight==1,"boundary corner is deduplicated once");
 d.dimensions={{1,2,1}};s=One({{0.2,0.25,0.8}});Check(BuildDepositionCSR(d,s,csr,e),"thin-domain CIC builds");
 Check(csr.pairs.size()==2,"thin-domain octants deduplicate to two targets");
 if(csr.pairs.size()==2) Check(csr.stencils[0].entries[0].weight==0.75 && csr.stencils[0].entries[1].weight==0.25,"thin-domain clamped weights add before CSR");
 Parcel p;p.position={{0,0.75,0}};p.mass=1;Check(s.Append(p,e),"second parcel append");
 Check(BuildDepositionCSR(d,s,csr,e),"multi-parcel CSR builds");
 Check(csr.pairs.size()==4 && csr.pairs[0].parcel==0 && csr.pairs[1].parcel==1 && csr.pairs[2].parcel==0 && csr.pairs[3].parcel==1,"CSR fixed cell then ID order");
 const auto oldPairs=csr.pairs;d.dimensions[1]=0;
 Check(!BuildDepositionCSR(d,s,csr,e),"zero dimension fails closed");
 Check(csr.pairs.size()==oldPairs.size(),"failed CSR build leaves destination intact");
 d.dimensions={{UINT32_MAX,2,1}};Check(!BuildDepositionCSR(d,s,csr,e),"cell-index overflow refused before allocation");
 d.dimensions={{1,2,1}};s.ids[1]=s.ids[0];Check(!BuildDepositionCSR(d,s,csr,e),"duplicate parcel IDs refused");
 s.ids[1]=1;s.position[0].pop_back();Check(!BuildDepositionCSR(d,s,csr,e),"malformed SoA refused before indexing");
}
void Momentum() {
 MediumSample gas;gas.gravity={{0,0,-9.80665}};Parcel p;p.mass=1.0e-12;
 const double radius=1e-6,liquidDensity=1000,mu=1.846e-5;
 const double tau=2*liquidDensity*radius*radius/(9*mu),dt=0.01,x=dt/tau;
 const DragFactors drag{-std::expm1(-x),1+std::expm1(-x)/x};
 for(unsigned i=0;i<100;++i){Vec3 impulse{{0,0,p.mass*gas.gravity[2]*dt}};const auto m=CommitParcelMomentum(p,p.mass,gas,dt,drag,1,impulse);for(unsigned a=0;a<3;++a)p.velocity[a]=m[a]/p.mass;}
 const double terminal=gas.gravity[2]*tau;
 Check(std::fabs(p.velocity[2]/terminal-1)<0.02,"fine-mist Stokes settling less than 2 percent error");
 Check(Near(p.velocity[2],terminal,2e-12),"stiff drag retains exact gravity attenuation");
 p.mass=1;p.velocity={{10,0,0}};gas.velocity={{0,0,0}};gas.gravity={{0,0,0}};
 const auto burnt=CommitParcelMomentum(p,0,gas,1,DragFactors{1,1},0.5,Vec3{});
 Check(burnt==Vec3{},"burnout momentum is exactly zero");
 // One cell, gas mass 3, initial drop mass 1, condensed mass 1: gas remaining mass 2.
 // Phi=max(1,2)/2=1 -> theta=1/2; both phases finish at 10/(1+3)=2.5 m/s.
 const auto condensed=CommitParcelMomentum(p,2,gas,1,DragFactors{1,1},0.5,Vec3{});
 const double gasAfter=-((condensed[0]-10)/2);
 Check(condensed[0]/2==2.5 && gasAfter==2.5,"endpoint-weighted condensation reaches inelastic equilibrium without overshoot");
 for(unsigned k=0;k<=100;++k) {
  const double e1=k/100.0,theta=1/(1+e1);
  const auto m=CommitParcelMomentum(p,2,gas,1,DragFactors{e1,0},theta,Vec3{});
  const double vg=-(m[0]-10)/2;
  Check(m[0]/2>=vg && vg>=0 && m[0]/2<=10,"condensation drag monotonicity for every sampled E1");
 }
}
constexpr double Pi=3.141592653589793238462643383279502884;
double Mass(const SubstanceRecord& s,double radius) {return 4.0/3.0*Pi*s.density*radius*radius*radius;}
MediumSample Gas(const SubstanceRecord& s,double temperature,double vaporFraction=0) {
 MediumSample m;m.temperature=temperature;m.vaporMassFraction=vaporFraction;
 m.cp=(1-vaporFraction)*1006+(s.hasVaporPhase?vaporFraction*s.VaporCp(temperature):0);
 m.molarMass=s.hasVaporPhase?1/(vaporFraction/s.molarMass+(1-vaporFraction)/28.97):28.97;
 m.gravity={{0,0,0}};return m;
}
ParcelState Droplet(const SubstanceRecord& s,double temperature,double radius,double multiplicity=1) {
 ParcelState state;Parcel p;p.mass=Mass(s,radius);p.specificEnthalpy=s.CondensedEnthalpy(temperature);
 p.multiplicity=multiplicity;std::string e;Check(state.Append(p,e),"physical parcel append");return state;
}
bool Advance(const SubstanceRecord& s,const GridDomain& d,ParcelState& state,std::vector<CellShadow>& cells,
 double substep,double macro,std::vector<CellLedger>& ledger,unsigned workers,const std::string& label) {
 std::string e;const bool ok=AdvanceDepositedParcels(s,d,state,cells,substep,macro,ledger,workers,e);
 Check(ok,label+": "+e);return ok;
}

// Unlike a direct CommitParcelMomentum call, this exercises the loading
// reduction, final-mass relaxation time and gas momentum update together.
void DenseLoading()
{
    std::string error;
    GridDomain domain;
    SubstanceRecord water, ember;
    Check(FindSubstance("water", water, error) && FindSubstance("char_ember", ember, error),
        "dense loading materials");
    water.absorptionEfficiency = ember.absorptionEfficiency = 0;
    for (bool condensing : {false, true}) {
        const std::string label = condensing ? "dense condensation" : "dense evaporation";
        const double count = 1e10, dt = 1e-3;
        auto state = Droplet(water, condensing ? 250 : 340, 20e-6, count);
        state.velocity[0][0] = 1;
        const double m0 = state.mass[0];
        std::vector<CellShadow> cells(1);
        const auto gas = Gas(water, 350, condensing ? 0.4 : 0);
        cells[0].medium = gas;
        Check(InitializeCellShadows(water, cells, 200, error), label + " initialization");
        std::vector<CellLedger> ledger;
        if (!Advance(water, domain, state, cells, dt, dt, ledger, 1, label)) return;

        const double m1 = state.mass[0];
        Check(condensing ? m1 > m0 : (m1 > 0 && m1 < m0), label + " changes droplet mass");
        if (!(m1 > 0)) return;
        const double rho1 = gas.density + count * (m0 - m1); // one cubic metre
        const double r = std::cbrt(3 * m1 / (4 * Pi * water.density));
        const double tau = 2 * water.density * r * r / (9 * gas.viscosity);
        const double relaxation = -std::expm1(-dt / tau);
        // Condensed mass joins at zero velocity. Evaporated mass leaves
        // with the parcel, so the gas load uses the pre-evaporation mass.
        const double loading = condensing ? count * m1 / rho1 : count * m0 / gas.density;
        const double relaxed = 1 - 1 / (1 / relaxation + loading);
        const double momentum = (condensing ? m0 : m1) * relaxed;
        Check(Near(state.velocity[0][0], momentum / m1), label + " endpoint drag and loading");
        Check(Near(cells[0].medium.velocity[0], count * (m0 - momentum) / rho1),
            label + " gas receives the opposing impulse");
    }

    // For dt >> tau the two phases must reach the same inelastic speed.
    auto state = Droplet(ember, 300, 2e-6, 1e15);
    state.velocity[0][0] = 10;
    std::vector<CellShadow> cells(1);
    cells[0].medium = Gas(ember, 300);
    const double cloud = state.mass[0] * state.multiplicity[0];
    const double equilibrium = 10 * cloud / (cloud + cells[0].medium.density);
    Check(InitializeCellShadows(ember, cells, 200, error), "stiff cloud initialization");
    std::vector<CellLedger> ledger;
    if (Advance(ember, domain, state, cells, 0.1, 0.1, ledger, 1, "stiff cloud")) {
        Check(Near(state.velocity[0][0], equilibrium) && Near(cells[0].medium.velocity[0], equilibrium),
            "stiff cloud equilibrates without overshooting the gas velocity");
    }
}

void ExistingVaporCapacity()
{
    std::string error;
    SubstanceRecord water;
    Check(FindSubstance("water", water, error), "humid cloud material");
    water.absorptionEfficiency = 0;
    GridDomain domain;
    const double temperature = 260, humidity = 0.00075;
    auto state = Droplet(water, temperature, 0.6e-6, 1e14);
    const auto gas = Gas(water, temperature, humidity);
    std::vector<CellShadow> cells(1);
    cells[0].medium = gas;
    Check(InitializeCellShadows(water, cells, 200, error), "humid cloud initialization");
    // At equilibrium the ratio of vapor to dry-gas moles is psat / (p - psat).
    const double psat = water.SaturationPressure(temperature);
    const double dryMoles = gas.density * (1 - humidity) / 28.97;
    const double saturated = dryMoles * water.molarMass * psat / (gas.pressure - psat);
    const double available = saturated - gas.density * humidity;
    std::vector<CellLedger> ledger;
    if (Advance(water, domain, state, cells, 1, 1, ledger, 1, "humid cloud")) {
        Check(available > 0 && Near(ledger[0].mass, available),
            "sub-boiling evaporation fills only the remaining vapor capacity");
        Check(Near(cells[0].vaporDensity, saturated), "humid shadow reaches the saturation bound");
    }
}

void ShadowAndConservation() {
 std::string e;SubstanceRecord ember,water;
 Check(FindSubstance("char_ember",ember,e),"char record: "+e);Check(FindSubstance("water",water,e),"water record: "+e);
 ember.absorptionEfficiency=0;water.absorptionEfficiency=0;GridDomain domain;
 // Zero headroom at exactly the anchor: many substeps must neither divide
 // 0/0 nor spend a newly recomputed budget. The parcel is substantially colder.
 auto state=Droplet(ember,200,1e-4,1e6);const auto initial=state;
 std::vector<CellShadow> cells(1);cells[0].medium=Gas(ember,300);
 Check(InitializeCellShadows(ember,cells,300,e),"anchor shadow initialization: "+e);
 std::vector<CellLedger> ledger;
 for(unsigned k=0;k<16;++k)if(!Advance(ember,domain,state,cells,1.0/16,1,ledger,1,"anchor-equality substep"))return;
 Check(cells[0].medium.temperature==300 && cells[0].anchorTemperature==300,"multi-substep anchor equality remains exact");
 Check(cells[0].secantCapacity>0 && std::isfinite(cells[0].secantCapacity),"anchor secant uses finite removable-singularity value");
 Check(state.specificEnthalpy==initial.specificEnthalpy && ledger[0].enthalpy==0,"zero macro headroom admits no gas cooling");
 // A heavily loaded cold cloud must spend at most the original 45% over
 // every substep combined, even as the current temperature changes.
 state=Droplet(ember,200,1e-4,1e12);const double initialH=state.mass[0]*state.specificEnthalpy[0]*state.multiplicity[0];
 cells.assign(1,CellShadow{});cells[0].medium=Gas(ember,500);
 Check(InitializeCellShadows(ember,cells,300,e),"loaded shadow initialization: "+e);
 const double budget=cells[0].remainingThermalBudget,headroom=cells[0].headroom;ledger.clear();
 for(unsigned k=0;k<16;++k)if(!Advance(ember,domain,state,cells,1.0/16,1,ledger,4,"loaded macro substep"))return;
 Check(-ledger[0].enthalpy<=budget*(1+2e-12),"all substeps share one 45-percent headroom budget");
 Check(cells[0].anchorEnergy>=0.55*headroom*(1-2e-12),"one macro retains at least 55-percent initial headroom");
 const double parcelDelta=state.mass[0]*state.specificEnthalpy[0]*state.multiplicity[0]-initialH;
 Check(Near(parcelDelta+ledger[0].enthalpy,0,0,2e-12*std::max(1.0,std::fabs(initialH))),"parcel and gas enthalpy telescope at large multiplicity");
 // Pure vapor at its boiling plateau must bypass the psychrometric cap:
 // the non-vapor carrier is zero, yet positive convective boiling survives.
 state=Droplet(water,water.boilingTemperature,5e-5,10);const double initialMass=state.mass[0];
 cells.assign(1,CellShadow{});cells[0].medium=Gas(water,400,1);
 Check(InitializeCellShadows(water,cells,300,e),"pure-steam shadow initialization: "+e);ledger.clear();
 if(Advance(water,domain,state,cells,0.01,0.01,ledger,1,"pure-steam boiling step")) {
  Check(state.mass[0]<initialMass && ledger[0].mass>0,"boiling in pure steam is not psychrometrically frozen");
  Check(Near(10*(state.mass[0]-initialMass)+ledger[0].mass,0,0,1e-22),"pure-steam mass ledger closes");
 }
 // A tentative drop that reaches boiling cannot consume supersaturated
 // vapor under Stage2A's surface-equilibrium cap; retain that edge case.
 state=Droplet(water,250,5e-5,1e9);const double beforeMass=state.mass[0];
 cells.assign(1,CellShadow{});cells[0].medium=Gas(water,350,0.8);
 Check(InitializeCellShadows(water,cells,300,e),"condensation shadow initialization: "+e);ledger.clear();
 ParcelStep boilingTrial;Check(AdvanceParcel(water,state.Get(0),cells[0].medium,0.1,boilingTrial,e),"provisional boiling condensation: "+e);
 double liquid=0;
 Check(water.TemperatureFromEnthalpy(boilingTrial.parcel.specificEnthalpy,liquid)==water.boilingTemperature,"long condensation trial reaches boiling plateau");
 if(Advance(water,domain,state,cells,0.1,0.1,ledger,1,"boiling-limited condensation"))
  Check(state.mass[0]==beforeMass && ledger[0].mass==0,"boiling trial is trimmed to zero condensation by its surface equilibrium");
 // A shorter trial stays sub-boiling. Increase loading to make its depletion
 // cap bind without changing the per-droplet thermal trajectory.
 state=Droplet(water,250,5e-5,1e11);const double coldMass=state.mass[0];
 cells.assign(1,CellShadow{});cells[0].medium=Gas(water,350,0.8);
 Check(InitializeCellShadows(water,cells,300,e),"sub-boiling condensation initialization: "+e);
 const double vapor=cells[0].vaporDensity,carrier=cells[0].medium.density-vapor;ledger.clear();
 ParcelStep coldTrial;Check(AdvanceParcel(water,state.Get(0),cells[0].medium,0.001,coldTrial,e),"sub-boiling provisional condensation: "+e);
 Check(water.TemperatureFromEnthalpy(coldTrial.parcel.specificEnthalpy,liquid)<water.boilingTemperature,"short condensation trial remains below boiling");
 if(Advance(water,domain,state,cells,0.001,0.001,ledger,1,"depletion-limited condensation")) {
  Check(state.mass[0]>coldMass && ledger[0].mass<0,"sub-boiling cold cloud condenses vapor");
  Check(-ledger[0].mass<=0.45*vapor*(1+2e-12),"Stage2A withdrawal respects 45-percent vapor depletion bound");
  Check(Near(cells[0].medium.density-cells[0].vaporDensity,carrier),"species-specific carrier mass is preserved");
  Check(state.specificEnthalpy[0]<=water.LiquidEnthalpy(water.boilingTemperature),"mass-trim heat re-evaluation respects boiling endpoint");
 }

}
void SettlingDisplacement() {
 std::string e;SubstanceRecord ember;Check(FindSubstance("char_ember",ember,e),"settling displacement record: "+e);
 ember.absorptionEfficiency=0;GridDomain domain;auto state=Droplet(ember,300,1e-6);
 std::vector<CellShadow> cells(1);cells[0].medium=Gas(ember,300);cells[0].medium.gravity={{0,0,-9.80665}};
 Check(InitializeCellShadows(ember,cells,300,e),"settling displacement initialization: "+e);
 const double tau=2*ember.density*1e-12/(9*cells[0].medium.viscosity),dt=0.01;
 const double expected=cells[0].medium.gravity[2]*tau*(dt-tau*(-std::expm1(-dt/tau)));
 std::vector<CellLedger> ledger;
 if(Advance(ember,domain,state,cells,dt,dt,ledger,1,"stiff settling displacement step")) {
  const bool accurate=std::fabs(state.position[2][0]/expected-1)<0.02;
  Check(accurate,"stiff-settling-displacement: one step stays within 2 percent of exact Stokes trajectory");
  if(accurate)std::cout<<"PASS: stiff-settling-displacement analytic trajectory\n";
 }
}

void RadiationAndTrimmedArea() {
 std::string e;SubstanceRecord water;Check(FindSubstance("water",water,e),"radiation water record: "+e);
 constexpr double sigma=5.670374419e-8;
 GridDomain domain;auto state=Droplet(water,250,5e-5,1e11);const Parcel before=state.Get(0);
 std::vector<CellShadow> cells(1);cells[0].medium=Gas(water,350,0.8);
 cells[0].medium.radiationG=4*sigma*std::pow(350.0,4);
 Check(InitializeCellShadows(water,cells,300,e),"radiative condensation initialization: "+e);
 ParcelStep raw;
 Check(AdvanceParcel(water,before,cells[0].medium,0.001,raw,e),"radiative condensation provisional solve: "+e);
 const double available=0.45*cells[0].vaporDensity;
 Check((raw.parcel.mass-before.mass)*before.multiplicity>available,"radiative fixture has an active Stage2A mass cap");
 const double locked=before.mass+available/before.multiplicity;ParcelStep trimmed;
 Check(ReevaluateParcelHeat(water,before,cells[0].medium,0.001,locked,trimmed,e),"independent locked-mass heat endpoint solve: "+e);
 const double gasMass=-(trimmed.parcel.mass-before.mass);
 const double gasHeat=-(trimmed.parcel.mass*trimmed.parcel.specificEnthalpy-before.mass*before.specificEnthalpy-trimmed.radiationEnergy);
 const double demand=before.multiplicity*std::max(0.0,-(gasHeat-gasMass*water.VaporEnthalpy(cells[0].anchorTemperature)));
 const double floor=demand>0?std::min(1.0,cells[0].remainingThermalBudget/demand):1;
 const double expectedOpacity=before.multiplicity*floor*trimmed.radiationCap*trimmed.aliveTime*water.absorptionEfficiency*Pi*trimmed.meanRadiusSquared;
 const double rawOpacity=before.multiplicity*floor*raw.radiationCap*raw.aliveTime*water.absorptionEfficiency*Pi*raw.meanRadiusSquared;
 Check(std::fabs(expectedOpacity-rawOpacity)>1e-3*expectedOpacity,"post-trim area differs materially from provisional area");
 std::vector<CellLedger> ledger;
 if(Advance(water,domain,state,cells,0.001,0.001,ledger,4,"post-trim radiation deposition")) {
  Check(Near(ledger[0].absorption,expectedOpacity,2e-12),"spray opacity uses post-Stage2A radius and heat-cap factors");
  Check(Near(ledger[0].radiationEmission,before.multiplicity*floor*trimmed.emissionEnergy,2e-12),"spray emission uses realized post-trim nonnegative emission");
  Check(ledger[0].radiationEmission>=0 && ledger[0].absorption>=0,"optical source channels remain nonnegative");
 }
 // A straddling boiling drop sees unequal radiation fields. Gas sensible
 // enthalpy is symmetric; radiation extraction uses each cell's own G.
 domain.dimensions={{2,1,1}};state=Droplet(water,water.boilingTemperature,1e-4,1);state.position[0][0]=0.5;
 const double initialH=state.mass[0]*state.specificEnthalpy[0];
 cells.assign(2,CellShadow{});for(auto& c:cells)c.medium=Gas(water,water.boilingTemperature);
 cells[0].medium.radiationG=0;cells[1].medium.radiationG=1e8;
 Check(InitializeCellShadows(water,cells,300,e),"straddling radiation initialization: "+e);ledger.clear();
 if(Advance(water,domain,state,cells,0.0001,0.0001,ledger,1,"cell-local radiation step")) {
  Check(ledger[0].enthalpy==ledger[1].enthalpy,"radiation field contrast cannot create a phantom gas enthalpy kick");
  Check(ledger[0].radiationNet<0 && ledger[1].radiationNet>0,"cold radiation cell emits while illuminated cell absorbs");
  Check(ledger[0].radiationEmission==ledger[1].radiationEmission,"parcel thermal emission follows CIC without field contrast");
  Check(Near(ledger[1].radiationNet-ledger[0].radiationNet,ledger[0].absorption*1e8,2e-13),"radiation net extraction is cell-local absorption times G minus emission");
  const double deltaH=state.mass[0]*state.specificEnthalpy[0]-initialH;
  Check(Near(deltaH+ledger[0].enthalpy+ledger[1].enthalpy,ledger[0].radiationNet+ledger[1].radiationNet,2e-12),"straddling parcel gas and radiation energy telescope");
 }
}

bool SameBits(const std::vector<double>& a,const std::vector<double>& b) {
 return a.size()==b.size() && (a.empty() || std::memcmp(a.data(),b.data(),a.size()*sizeof(double))==0);
}
void ThreadAndMacroGravity() {
 std::string e;SubstanceRecord water;Check(FindSubstance("water",water,e),"thread test water record: "+e);
 water.absorptionEfficiency=0;GridDomain domain;domain.dimensions={{2,2,2}};
 ParcelState initial;
 for(unsigned i=0;i<256;++i) {
  Parcel p;p.position={{(i%7)/6.0,((i/7)%7)/6.0,((i/49)%6)/5.0}};
  p.velocity={{0.2,-0.1,0.3}};p.mass=Mass(water,2e-6+(i%13)*1e-6);
  p.specificEnthalpy=water.CondensedEnthalpy(290+(i%5)*5);p.multiplicity=100;
  Check(initial.Append(p,e),"thread test append");
 }
 std::vector<CellShadow> shadows(8);
 for(auto& c:shadows){c.medium=Gas(water,450,0.01);c.medium.gravity={{0,0,-9.80665}};}
 Check(InitializeCellShadows(water,shadows,300,e),"thread shadow initialization: "+e);
 auto serial=initial,parallel=initial;auto serialCells=shadows,parallelCells=shadows;
 std::vector<CellLedger> serialLedger,parallelLedger;
 for(unsigned k=0;k<4;++k) {
  if(!Advance(water,domain,serial,serialCells,0.00025,0.001,serialLedger,1,"one-worker substep"))return;
  if(!Advance(water,domain,parallel,parallelCells,0.00025,0.001,parallelLedger,4,"four-worker substep"))return;
 }
 Check(serial.ids==parallel.ids && SameBits(serial.mass,parallel.mass) && SameBits(serial.specificEnthalpy,parallel.specificEnthalpy),"1-vs-N thermodynamic state bit identity");
 for(unsigned a=0;a<3;++a)Check(SameBits(serial.position[a],parallel.position[a]) && SameBits(serial.velocity[a],parallel.velocity[a]) &&
  SameBits(serial.macroGravityImpulse[a],parallel.macroGravityImpulse[a]),"1-vs-N kinematic state bit identity");
 bool ledgersEqual=serialLedger.size()==parallelLedger.size();
 for(std::size_t c=0;c<serialLedger.size()&&ledgersEqual;++c) {
  const auto& a=serialLedger[c];const auto& b=parallelLedger[c];
  ledgersEqual=SameBits({a.mass,a.enthalpy,a.radiationNet,a.radiationEmission,a.absorption},
   {b.mass,b.enthalpy,b.radiationNet,b.radiationEmission,b.absorption}) && a.momentum==b.momentum;
 }
 Check(ledgersEqual,"1-vs-N fixed-order deposited ledger bit identity");
 double massDelta=0,massScale=0;Vec3 momentumDelta{},expectedGravity{};
 for(std::size_t p=0;p<initial.Size();++p) {
  const double multiplicity=initial.multiplicity[p];massDelta+=multiplicity*(serial.mass[p]-initial.mass[p]);massScale+=multiplicity*initial.mass[p];
  for(unsigned a=0;a<3;++a) {
   momentumDelta[a]+=multiplicity*(serial.mass[p]*serial.velocity[a][p]-initial.mass[p]*initial.velocity[a][p]);
   expectedGravity[a]+=multiplicity*0.5*(initial.mass[p]+serial.mass[p])*shadows[0].medium.gravity[a]*0.001;
  }
 }
 for(const auto& c:serialLedger){massDelta+=c.mass;for(unsigned a=0;a<3;++a)momentumDelta[a]+=c.momentum[a];}
 Check(std::fabs(massDelta)<=2e-12*massScale,"multi-substep parcel and grid mass telescope");
 for(unsigned a=0;a<3;++a)Check(Near(momentumDelta[a],expectedGravity[a],2e-12,2e-12*massScale),"macro momentum includes exact trapezoidal gravity timing residual");
 Check(serial.macroElapsed==0 && parallel.macroElapsed==0,"macro completion resets elapsed marker");
}

void CondensingSettlingLimit() {
 std::string e;SubstanceRecord water;Check(FindSubstance("water",water,e),"condensing settling record: "+e);
 water.absorptionEfficiency=0;GridDomain domain;
 // Negligible positive mass change must approach the ordinary Stokes
 // trajectory continuously. Slightly cooler gas prevents the psychrometric
 // cap from removing this weak condensation before the position commit.
 const double dropTemperature=301,radius=1e-6,dt=0.01;
 const double x=water.SaturationPressure(dropTemperature,1)/water.referencePressure;
 const double surfaceFraction=x*water.molarMass/(x*water.molarMass+(1-x)*28.97);
 auto state=Droplet(water,dropTemperature,radius);const double initialMass=state.mass[0];
 std::vector<CellShadow> cells(1);cells[0].medium=Gas(water,300,surfaceFraction+1e-10);
 cells[0].medium.gravity={{0,0,-9.80665}};
 Check(InitializeCellShadows(water,cells,300,e),"condensing settling initialization: "+e);
 const double tau=2*water.density*radius*radius/(9*cells[0].medium.viscosity);
 const double expected=cells[0].medium.gravity[2]*tau*(dt-tau*(-std::expm1(-dt/tau)));
 std::vector<CellLedger> ledger;
 if(Advance(water,domain,state,cells,dt,dt,ledger,1,"weak-condensation settling step")) {
  const double relativeGrowth=state.mass[0]/initialMass-1;
  Check(relativeGrowth>0 && relativeGrowth<1e-6,"settling fixture changes mass by less than one ppm");
  Check(std::fabs(state.velocity[2][0]/(cells[0].medium.gravity[2]*tau)-1)<0.02,
   "weak-condensation terminal settling velocity stays within two percent");
  const double relativeError=std::fabs(state.position[2][0]/expected-1);
  Check(relativeError<0.02,"weak-condensation settling displacement stays within two percent");
  if(relativeError>=0.02)std::cerr<<"  displacement="<<state.position[2][0]<<" expected="<<expected
   <<" relativeGrowth="<<relativeGrowth<<" relativeError="<<relativeError<<'\n';
 }
}
void SubBoilingBurnoutPsychrometricCap() {
 std::string e;SubstanceRecord water;Check(FindSubstance("water",water,e),"burnout cap record: "+e);
 water.absorptionEfficiency=0;GridDomain domain;
 // With no radiation and both phases at 260 K, a diffusive burnout cannot
 // reach the 373.15 K boiling plateau. Its zero-mass enthalpy sentinel must
 // therefore not grant the universal boiling exemption in Stage 2A.
 const double temperature=260,dt=1;
 auto state=Droplet(water,temperature,0.6e-6,1e14);
 std::vector<CellShadow> cells(1);cells[0].medium=Gas(water,temperature);
 Check(InitializeCellShadows(water,cells,250,e),"sub-boiling burnout cap initialization: "+e);
 ParcelStep trial;
 Check(AdvanceParcel(water,state.Get(0),cells[0].medium,dt,trial,e),"sub-boiling burnout provisional solve: "+e);
 Check(trial.parcel.mass==0 && trial.radiationEnergy==0,"cap fixture has purely diffusive provisional burnout");
 const double x=water.SaturationPressure(temperature,1)/water.referencePressure;
 const double surfaceFraction=x*water.molarMass/(x*water.molarMass+(1-x)*28.97);
 const double cap=cells[0].medium.density*surfaceFraction/(1-surfaceFraction);
 std::vector<CellLedger> ledger;
 if(Advance(water,domain,state,cells,dt,dt,ledger,1,"sub-boiling burnout capped step")) {
  Check(ledger[0].mass>0,"sub-boiling burnout fixture deposits vapor");
  Check(ledger[0].mass<=cap*(1+2e-12),"sub-boiling burnout respects Stage-2A psychrometric cap");
  if(ledger[0].mass>cap*(1+2e-12))std::cerr<<"  vaporDeposit="<<ledger[0].mass<<" cap="<<cap<<'\n';
 }
}

}

// Fire-coupled |dt_macro * S_div| <= 0.45 is a pre-scaled budget, not a clamp.
// Radiation-driven evaporation (G of a 3000 K field into 1400 K gas) cools the
// gas very little, so the thermal budget does not bind and only the divergence
// budget can.  The reference integral is evaluated from the committed ledger with
// the spec's low-Mach formula (§2.3) on the starting medium, independently of
// CellShadow::macroDivIntegral:
//   dt S_div = M W_g / (rho W_v) + (H - M h_v(T_g)) / (rho c_p T_g).
void FireCoupledDivergenceBudget() {
 std::string e;SubstanceRecord water;Check(FindSubstance("water",water,e),"water substance: "+e);
 auto run=[&](bool coupled,double& reference,double& committed,bool& ok,std::string& why){
  GridDomain d;d.dimensions={{1,1,1}};d.cellWidth=0.05;
  std::vector<CellShadow> cells(1);
  auto& m=cells[0].medium;m.temperature=1400;m.density=0.25;m.molarMass=28.97;m.carrierMolarMass=28.97;
  m.cp=1150;m.viscosity=4.5e-5;m.conductivity=0.085;m.radiationG=4*5.670374419e-8*std::pow(3000.0,4.0);
  const MediumSample start=m;
  ok=InitializeCellShadows(water,cells,300,why,coupled);
  ParcelState st;Parcel p;p.position={{0.025,0.025,0.025}};p.mass=1e-6;p.multiplicity=1e4;
  p.specificEnthalpy=water.CondensedEnthalpy(373.15,1.0);ok=ok&&st.Append(p,why);
  std::vector<CellLedger> ledger(1);
  ok=ok&&AdvanceDepositedParcels(water,d,st,cells,0.01,0.01,ledger,1u,why,{},coupled);
  const double hv=water.VaporEnthalpy(start.temperature);
  reference=ledger[0].mass*start.molarMass/(start.density*water.molarMass)+
   (ledger[0].enthalpy-ledger[0].mass*hv)/(start.density*start.cp*start.temperature);
  committed=cells[0].macroDivIntegral;
 };
 double refFree=0,unusedFree=0,refCapped=0,committedCapped=0;bool okFree=false,okCapped=false;std::string whyFree,whyCapped;
 run(false,refFree,unusedFree,okFree,whyFree);
 run(true,refCapped,committedCapped,okCapped,whyCapped);
 Check(okFree&&refFree>0.45,"uncoupled control exceeds the budget: dt*S_div = "+std::to_string(refFree)+" "+whyFree);
 Check(okCapped&&std::fabs(refCapped-0.45)<=1e-6,"fire-coupled pre-scaling lands on the 0.45 budget: "+std::to_string(refCapped)+" "+whyCapped);
 Check(okCapped&&std::fabs(committedCapped-refCapped)<=1e-9,"committed macro integral equals the ledger reference (no clamp): "+
  std::to_string(committedCapped));
 // [16, 45] kg/kmol carrier bound on both sides for fire-coupled media.
 for(double w:{15.9,45.1}){
  std::vector<CellShadow> cells(1);auto& m=cells[0].medium;m.temperature=600;m.density=0.6;m.molarMass=w;m.carrierMolarMass=w;
  m.cp=1100;m.viscosity=3e-5;m.conductivity=0.05;m.radiationG=4*5.670374419e-8*std::pow(600.0,4.0);
  std::string why;
  Check(!InitializeCellShadows(water,cells,300,why,true)&&why.find("[16, 45]")!=std::string::npos,
   "fire-coupled medium molar mass "+std::to_string(w)+" kg/kmol is refused");
  std::vector<CellShadow> free=cells;free[0].medium.molarMass=w;
  Check(InitializeCellShadows(water,free,300,why,false),"uncoupled medium accepts "+std::to_string(w)+" kg/kmol");
 }
}

int main(){
 DenseLoading();
 FireCoupledDivergenceBudget();
 ExistingVaporCapacity();
 CondensingSettlingLimit();SubBoilingBurnoutPsychrometricCap();CSR();Momentum();ShadowAndConservation();RadiationAndTrimmedArea();SettlingDisplacement();ThreadAndMacroGravity();std::cout<<"ParcelDepositionTest: "<<(checks-failures)<<" passed, "<<failures<<" failed\n";return failures?1:0;}
