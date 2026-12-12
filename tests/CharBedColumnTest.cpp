#include "../src/Library/Simulation/Bed/CharBedColumn.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
using namespace RISE::Simulation::CharBed;
namespace {
unsigned passed=0,failed=0;
constexpr double Sigma=5.670374419e-8;
void Check(bool ok,const char* label){if(ok)++passed;else{++failed;std::cerr<<"FAIL: "<<label<<'\n';}}
bool Near(double a,double b,double rel=2e-12){return std::isfinite(a)&&std::isfinite(b)&&std::abs(a-b)<=rel*std::max({1.0,std::abs(a),std::abs(b)});}
double Black(double t){return Sigma*t*t*t*t;}
bool Advance(const Materials& m,const CellState& s,const CellForcing& f,const Options& o,double dt,StepResult& out){std::string e;const bool ok=AdvanceCell(m,s,f,o,dt,out,e);if(!ok)std::cerr<<"advance diagnostic: "<<e<<'\n';return ok;}
void Conservation(const StepResult& r,const CellForcing& f,double dt){
 const double net=r.radiationNetWPerM2-r.floorHeatingWPerM3*f.cellHeightM+f.depositionEnthalpyWPerM2-
  (r.waterVaporEnthalpyWPerM3+r.fuelVaporEnthalpyWPerM3)*f.cellHeightM-r.pyrolysisReactionWPerM2;
 Check(Near(r.finalEnthalpyJPerM2-r.initialEnthalpyJPerM2,dt*net,2e-11),"bed/gas/radiation/reaction First-Law ledger closes");
}
void Columns(){
 std::string e;std::vector<double> out;
 for(double t:{300.0,373.15,1200.0})for(double k:{0.0,1e-16,0.3,1e5}){
  ColumnGrid g;g.nx=3;g.ny=2;g.nz=5;g.cellHeightM=.17;g.topTemperatureK=t;g.cells.resize(30);
  for(auto& c:g.cells){c.temperatureK=t;c.co2AbsorptionPerM=k;c.coreWaterAbsorptionPerM=2*k;c.companionWaterAbsorptionPerM=3*k;c.sootAbsorptionPerM=4*k;c.sprayAbsorptionPerM=5*k;}
  Check(SweepFloorIrradiance(g,out,e),"isothermal total-species column accepted");Check(out.size()==6,"column output is two-dimensional");
  for(double q:out)Check(q==Black(t),"isothermal column is exactly sigma T^4 for every optical depth");
 }
 for(unsigned selected=0;selected<5;++selected){
  ColumnGrid g;g.nx=2;g.ny=3;g.nz=7;g.cellHeightM=.2;g.topTemperatureK=700;g.cells.resize(42);
  for(std::size_t z=0;z<g.nz;++z)for(std::size_t j=0;j<g.ny;++j)for(std::size_t i=0;i<g.nx;++i){auto& c=g.cells[i+g.nx*(j+g.ny*z)];c.temperatureK=300+100*z+7*j+3*i;
   double* fields[]={&c.co2AbsorptionPerM,&c.coreWaterAbsorptionPerM,&c.companionWaterAbsorptionPerM,&c.sootAbsorptionPerM,&c.sprayAbsorptionPerM};*fields[selected]=.2+.1*z+.03*j+.01*i;}
  Check(SweepFloorIrradiance(g,out,e),"each species independently contributes to floor radiation");
  if(out.size()!=g.nx*g.ny)continue;
  for(std::size_t j=0;j<g.ny;++j)for(std::size_t i=0;i<g.nx;++i){long double below=0,expected=0;
   for(std::size_t z=0;z<g.nz;++z){const auto& c=g.cells[i+g.nx*(j+g.ny*z)];const long double tau=(c.co2AbsorptionPerM+c.coreWaterAbsorptionPerM+c.companionWaterAbsorptionPerM+c.sootAbsorptionPerM+c.sprayAbsorptionPerM)*g.cellHeightM;
    expected+=Black(c.temperatureK)*(-std::expm1(-tau))*std::exp(-below);below+=tau;}
   expected+=Black(g.topTemperatureK)*std::exp(-below);Check(Near(out[i+g.nx*j],static_cast<double>(expected)),"column matches independent sum of attenuated layer sources");}
 }
 ColumnGrid thin;thin.topTemperatureK=0;thin.cells.resize(1);thin.cells[0].temperatureK=5000;thin.cells[0].companionWaterAbsorptionPerM=1e-18;
 Check(SweepFloorIrradiance(thin,out,e)&&Near(out[0]/(Black(5000)*1e-18),1),"optically thin companion emission retains sub-ULP optical depth");
 thin.cells[0].companionWaterAbsorptionPerM=0;Check(SweepFloorIrradiance(thin,out,e)&&out[0]==0,"transparent hot gas cannot create floor radiation");
 ColumnGrid bad;bad.cells.resize(1);bad.cells[0].sprayAbsorptionPerM=-1;out={123};
 Check(!SweepFloorIrradiance(bad,out,e)&&out==std::vector<double>{123},"negative absorption refuses without mutating output");
 bad.cells[0].sprayAbsorptionPerM=0;bad.nx=std::numeric_limits<std::size_t>::max();bad.ny=2;
 Check(!SweepFloorIrradiance(bad,out,e)&&out==std::vector<double>{123},"overflowing grid dimensions refuse before indexing");
}
void MixedDeposition()
{
    Materials materials;
    std::string error;
    if (!DefaultMaterials(materials,error)) {
        Check(false,"mixed deposition materials load");
        return;
    }
    constexpr double dt = .5;
    for (double t : {300.,std::nextafter(300.,301.),317.25,350.,
                     std::nextafter(371.58,370.),371.58}) {
        CellState bed;
        bed.temperatureK = t;
        CellForcing forcing;
        forcing.gasTemperatureK = t;
        forcing.incidentRadiationWPerM2 = Black(t);
        const double waterH = materials.water.LiquidEnthalpy(t);
        const double fuelH = materials.fuel.LiquidEnthalpy(t);
        unsigned refusals = 0, drifts = 0;
        for (double water : {1e-9,1e-6,.0001,.00037,.001,.002,.007,.01,.03,.1,.2,.37,.7,1.,10.}) {
            for (double fuel : {1e-8,.0001,.001,.013,.05,.1,.3,1.,10.}) {
                forcing.waterDepositionKGPerM2S = water;
                forcing.fuelDepositionKGPerM2S = fuel;
                // Fused products, or separate rounding in an upstream flux reduction.
                const double flux = std::fma(water,waterH,fuel*fuelH);
                for (double input : {flux,std::nextafter(flux,0.),std::nextafter(flux,-INFINITY)}) {
                    forcing.depositionEnthalpyWPerM2 = input;
                    StepResult result;
                    const bool ok = AdvanceCell(materials,bed,forcing,{},dt,result,error);
                    if (!ok || result.state.temperatureK != t) {
                        if (!ok) ++refusals;
                        else ++drifts;
                        if (water == .00037 && fuel == .013)
                            std::cerr << "mixed water=0.00037 fuel=0.013 T=" << t
                                      << " K: " << (ok ? "temperature drift" : error) << '\n';
                    }
                    Check(ok && result.state.temperatureK == t &&
                          result.state.waterMassKGPerM2 == dt*water &&
                          result.state.fuelMassKGPerM2 == dt*fuel,
                          "mixed isothermal deposition preserves exact temperature and masses");
                    if (ok) Conservation(result,forcing,dt);
                }
            }
        }
        std::cout.precision(17);
        std::cout << "Mixed deposition T=" << t << " K: " << refusals
                  << " refusals, " << drifts << " drifts (135 rate pairs, 3 roundings)\n";
        if (t == 300. || t == 371.58) {
            // A real energy deficit at the floor (or surplus at the ceiling) still fails.
            forcing.depositionEnthalpyWPerM2 += t == 300. ? -.001 : .001;
            StepResult untouched;
            untouched.state.temperatureK = 4321;
            Check(!AdvanceCell(materials,bed,forcing,{},dt,untouched,error) &&
                  untouched.state.temperatureK == 4321,
                  "thermal boundary snap cannot mask an inadmissible energy input");
        }
    }
}
// Independent energy ledger. Use the frozen JANAF records directly for graphite
// and both vapors, and the specified Cp and latent anchors for the two liquids.
double ReferenceH(const char* species,double t)
{
    double h = 0;
    std::string error;
    const auto& record = RISE::FireSimulationThermochemistryRecord::OpenSubsetV1();
    Check(record.SensibleEnthalpyJPerKG(species,t,h,&error),"reference JANAF enthalpy available");
    return h;
}
double ReferenceBedH(const CellState& bed)
{
    const double t = bed.temperatureK;
    const double waterH = -2438000 + 4180*(t-300);
    const double fuelH = ReferenceH("C7H16,n-heptane",371.58) - 316000 + 2240*(t-371.58);
    return bed.charMassKGPerM2*ReferenceH("C(gr)",t)
         + bed.waterMassKGPerM2*waterH + bed.fuelMassKGPerM2*fuelH;
}
void Saturation()
{
    Materials m;
    std::string error;
    if (!DefaultMaterials(m,error)) {
        Check(false,"saturation materials load");
        return;
    }
    Options options;
    options.solveSaturation = true;
    constexpr double dt = .25;
    // Feed only heat and liquid inventory. Prescribe the exact final state to
    // the oracle, which builds the necessary incoming energy by the First Law.
    for (const auto& target : {
        CellState{1,.1,.05,350},       // subcooled
        CellState{1,.1,.03,371.58},    // partial fuel outgassing
        CellState{1,.1,0,372.5},       // fuel exhausted, water still subcooled
        CellState{1,.07,0,373.15},     // partial water evaporation
        CellState{1,0,0,525}           // both exhausted before superheating
    }) {
        CellState bed{1,.1,.05,340};
        CellForcing forcing;
        forcing.cellHeightM = .125;
        forcing.pyrolysisExcessJPerKG = 100000;
        forcing.convectionWPerM2K = 20;
        const double t = target.temperatureK;
        const double water = (bed.waterMassKGPerM2-target.waterMassKGPerM2)/dt;
        const double fuel = (bed.fuelMassKGPerM2-target.fuelMassKGPerM2)/dt;
        const double steamH = water*ReferenceH("H2O",t);
        const double vaporH = fuel*ReferenceH("C7H16,n-heptane",t);
        const double wall = 20*(t-300);
        const double radiation = (ReferenceBedH(target)-ReferenceBedH(bed))/dt
                               + steamH + vaporH + fuel*100000 + wall;
        forcing.incidentRadiationWPerM2 = Black(t) + radiation/options.emissivity;
        StepResult result;
        const bool ok = Advance(m,bed,forcing,options,dt,result);
        Check(ok,"automatic thermal and phase solve found a physical root");
        if (!ok) continue;
        const bool plateau = t == 371.58 || t == 373.15;
        Check(plateau ? result.state.temperatureK == t : Near(result.state.temperatureK,t),
              "exact saturation plateau or independent sensible temperature");
        Check(Near(result.waterEvaporationKGPerM2S,water) &&
              Near(result.fuelOutgassingKGPerM2S,fuel),"independent mass flux from heat and inventory");
        Check(Near(result.state.waterMassKGPerM2,target.waterMassKGPerM2) &&
              Near(result.state.fuelMassKGPerM2,target.fuelMassKGPerM2),
              "saturation solve retains the predicted water and fuel");
        Check(Near(result.waterVaporEnthalpyWPerM3,steamH/.125) &&
              Near(result.fuelVaporEnthalpyWPerM3,vaporH/.125) &&
              Near(result.pyrolysisReactionWPerM2,fuel*100000),
              "independent JANAF vapor and reaction power");
        Check(Near(result.initialEnthalpyJPerM2,ReferenceBedH(bed)) &&
              Near(result.finalEnthalpyJPerM2,ReferenceBedH(target)),
              "bed enthalpies match independent liquid and char ledger");
        Conservation(result,forcing,dt);
    }

    // Rain on hot dry char. Some of the fresh deposition must flash to
    // vapor while the rest remains at saturation. No rates are supplied.
    CellState hot{1,0,0,600};
    CellForcing rain;
    rain.waterDepositionKGPerM2S = .5;
    rain.depositionEnthalpyWPerM2 = -.5*2438000;
    rain.incidentRadiationWPerM2 = 50000;
    const double steam = ReferenceH("H2O",373.15);
    const double liquid = -2438000+4180*(373.15-300);
    const double heat = ReferenceH("C(gr)",600)-ReferenceH("C(gr)",373.15)
                      + options.emissivity*(50000-Black(373.15)) - .5*4180*(373.15-300);
    const double evaporated = heat/(steam-liquid);
    StepResult quenched;
    Check(Advance(m,hot,rain,options,1,quenched) && quenched.state.temperatureK == 373.15 &&
          evaporated > 0 && evaporated < .5 &&
          Near(quenched.waterEvaporationKGPerM2S,evaporated) &&
          Near(quenched.state.waterMassKGPerM2,.5-evaporated),
          "rain quenches hot dry char with simultaneous steam generation and liquid retention");
    Conservation(quenched,rain,1);
    StepResult untouched;
    untouched.state.temperatureK = 4321;
    CellState wet{1,.5,0,300};
    CellForcing conflict;
    conflict.incidentRadiationWPerM2 = Black(300);
    conflict.requestedWaterEvaporationKGPerM2S = .1;
    conflict.depositionEnthalpyWPerM2 = 243800;
    Check(!AdvanceCell(m,wet,conflict,options,1,untouched,error) && untouched.state.temperatureK == 4321,
          "ambiguous simultaneous prescribed and solved rates refuse transactionally");
}
void TemperatureFloor()
{
    Materials m;
    std::string error;
    if (!DefaultMaterials(m,error)) {
        Check(false,"low temperature materials load");
        return;
    }
    Options options;
    CellState cold{1,.2,.1,250};
    CellForcing forcing;
    forcing.gasTemperatureK = 250;
    forcing.incidentRadiationWPerM2 = Black(250);
    forcing.convectionWPerM2K = 100;
    StepResult result;
    result.state.temperatureK = 4321;
    Check(!AdvanceCell(m,cold,forcing,options,1,result,error) && result.state.temperatureK == 4321,
          "default V1 bed still refuses a 250 K state");
    options.minimumTemperatureK = 250;
    Check(Advance(m,cold,forcing,options,1,result) && result.state.temperatureK == 250 &&
          result.floorHeatingWPerM3 == 0 && result.radiationNetWPerM2 == 0,
          "V2 wet bed is exactly stationary at its 250 K floor");
    // Below 300 K the parcel-side graphite continuation is linear in Cp.
    // Integrate the value and derivative of the frozen polynomial at 300 K.
    const auto& record = RISE::FireSimulationThermochemistryRecord::OpenSubsetV1();
    const auto* graphite = record.FindSpecies("C(gr)");
    if (!graphite || graphite->segments.empty()) {
        Check(false,"reference graphite polynomial available");
        return;
    }
    double cp = 0, derivative = 0;
    Check(record.CpJPerKGK("C(gr)",300,cp,&error),"reference graphite Cp available");
    for (int i=0; i<7; ++i) {
        derivative += (i-2)*graphite->segments.front().coefficients[i]*std::pow(300.,i-3);
    }
    derivative *= 8314.46261815324/graphite->molecularWeightKGPerKMol;
    const double h = -50*cp + 1250*derivative + .2*(-2438000-50*4180)
                   + .1*(ReferenceH("C7H16,n-heptane",371.58)-316000+2240*(250-371.58));
    Check(Near(result.finalEnthalpyJPerM2,h),
          "250 K graphite continuation and both liquid anchors match independent energy");
    forcing.gasHeadroomAboveFloorJPerM3 = 1;
    Check(!AdvanceCell(m,cold,forcing,options,1,result,error),
          "gas at the selected lower bound cannot have headroom");
    forcing.gasHeadroomAboveFloorJPerM3 = 1000;
    forcing.gasTemperatureK = 300;
    Check(Advance(m,cold,forcing,options,1,result) && result.state.temperatureK > 250 &&
          result.state.temperatureK < 300 && result.floorHeatingWPerM3 == -1000 &&
          result.state.pendingCoolingJPerM2 > 0,
          "300 K gas above the V2 floor supplies sensible heat up to its headroom");
    Conservation(result,forcing,1);
    forcing.gasTemperatureK = 249;
    Check(!AdvanceCell(m,cold,forcing,options,1,result,error),"gas below floor refuses");
    options.minimumTemperatureK = 249;
    forcing.gasTemperatureK = 300;
    Check(!AdvanceCell(m,cold,forcing,options,1,result,error),"floors below the V2 domain refuse");
}
void CoolingBank()
{
    Materials m;
    std::string error;
    if (!DefaultMaterials(m,error)) {
        Check(false,"cooling materials load");
        return;
    }
    Options options;
    options.emissivity = 0;
    CellState bed;
    CellForcing forcing;
    forcing.gasTemperatureK = 400;
    forcing.convectionWPerM2K = 100;
    forcing.cellHeightM = .25;
    forcing.gasHeadroomAboveFloorJPerM3 = 400;
    StepResult first;
    if (!Advance(m,bed,forcing,options,1,first)) {
        Check(false,"initial gas clamp admits a partial thermal exchange");
        return;
    }
    const double carry = 100*(400-first.state.temperatureK)-100;
    Check(carry > 0 && Near(first.unextractedCoolingJPerM2,carry) &&
          Near(first.state.pendingCoolingJPerM2,carry) && bed.pendingCoolingJPerM2 == 0,
          "tentative bed banks precisely the unmet cooling without changing the input");
    Check(Near(ReferenceBedH(first.state)-ReferenceBedH(bed),100),
          "the pending exchange does not heat the bed early");
    Conservation(first,forcing,1);

    // Partial payment with a changed timestep. Replaying the same frozen
    // trial, and rejecting an invalid one, cannot debit the stored energy.
    forcing.gasHeadroomAboveFloorJPerM3 = 24000;
    StepResult partial,replay;
    Check(Advance(m,first.state,forcing,options,.5,partial) &&
          Advance(m,first.state,forcing,options,.5,replay) &&
          partial.state.pendingCoolingJPerM2 == replay.state.pendingCoolingJPerM2 &&
          partial.state.temperatureK == replay.state.temperatureK,
          "a retried thermal exchange consumes no additional bank");
    const double left = carry + .5*100*(400-partial.state.temperatureK)-6000;
    Check(left > 0 && left < carry && Near(partial.state.pendingCoolingJPerM2,left) &&
          Near(partial.floorHeatingWPerM3,-48000) && partial.unextractedCoolingJPerM2 == 0,
          "only spare gas headroom repays the carry in joules per square metre");
    Conservation(partial,forcing,.5);
    const CellState frozen = partial.state;
    forcing.gasTemperatureK = 300;
    Check(!AdvanceCell(m,frozen,forcing,options,.5,partial,error) &&
          partial.state.pendingCoolingJPerM2 == frozen.pendingCoolingJPerM2,
          "gas at the floor with positive headroom refuses transactionally");
    forcing.gasHeadroomAboveFloorJPerM3 = 0;
    StepResult reversed;
    Check(Advance(m,frozen,forcing,options,.5,reversed) &&
          reversed.state.pendingCoolingJPerM2 == 0 &&
          reversed.clearedCoolingJPerM2 == frozen.pendingCoolingJPerM2 &&
          reversed.floorHeatingWPerM3 > 0,
          "deferred cooling cannot reverse heat flow, and a bed above the gas clears its stale balance");
    Conservation(reversed,forcing,.5);

    forcing.gasTemperatureK = 600;
    forcing.gasHeadroomAboveFloorJPerM3 = 1e6;
    StepResult paid;
    Check(Advance(m,frozen,forcing,options,1,paid) && paid.state.pendingCoolingJPerM2 == 0 &&
          Near(-paid.floorHeatingWPerM3*.25,100*(600-paid.state.temperatureK)+left),
          "spare headroom returns the full balance once");
    Check(paid.clearedCoolingJPerM2 == 0 && partial.clearedCoolingJPerM2 == 0 &&
          first.clearedCoolingJPerM2 == 0,
          "a bed still below the gas temperature keeps its balance");
    Conservation(paid,forcing,1);
    Check(Near(ReferenceBedH(paid.state)-ReferenceBedH(bed),
               6100-paid.floorHeatingWPerM3*.25),
          "three-step JANAF energy closes over bank, partial payment, and discharge");

    CellState bad = frozen;
    for (double invalid : {-1.,std::numeric_limits<double>::infinity()}) {
        bad.pendingCoolingJPerM2 = invalid;
        Check(!AdvanceCell(m,bad,forcing,options,1,paid,error) && paid.state.pendingCoolingJPerM2 == 0,
              "invalid pending cooling refuses transactionally");
    }
}
void BedCells(){
 Materials m;std::string e;const bool materials=DefaultMaterials(m,e);Check(materials,"default JANAF bed materials load");if(!materials)return;
 const auto& ref=RISE::FireSimulationMethaneRecord::PhysicalV1();
 for(double t:{300.0,373.15,1000.0,2000.0,5000.0}){double h=0;CellState s;s.charMassKGPerM2=2;s.temperatureK=t;
  Check(ref.SensibleEnthalpyJPerKG("C(gr)",t,h,&e)&&Near(Enthalpy(m,s),2*h),"bed char enthalpy matches frozen JANAF graphite");}
 for(double t:{300.0,373.15}){CellState s;s.waterMassKGPerM2=.05;s.temperatureK=t;CellForcing f;f.incidentRadiationWPerM2=Black(t);f.gasTemperatureK=t;f.convectionWPerM2K=20;Options o;StepResult r;
  Check(Advance(m,s,f,o,.1,r),"isothermal wet bed advances");Check(r.state.temperatureK==t&&r.state.waterMassKGPerM2==s.waterMassKGPerM2,"wet bed zero-drift at300K and373.15K");
  Check(r.waterEvaporationKGPerM2S==0&&r.floorHeatingWPerM3==0&&r.radiationNetWPerM2==0,"equilibrium has zero sources and nonnegative evaporation");Conservation(r,f,.1);}
 CellState dry,target=dry;CellForcing heat;Options noRad;noRad.emissivity=0;StepResult hot;target.temperatureK=800;heat.depositionEnthalpyWPerM2=(Enthalpy(m,target)-Enthalpy(m,dry))/.25;
 Check(Advance(m,dry,heat,noRad,.25,hot)&&Near(hot.state.temperatureK,800),"implicit JANAF heating reaches independent enthalpy target");Conservation(hot,heat,.25);
 CellForcing radiant;Options emissive;target=dry;target.temperatureK=600;radiant.incidentRadiationWPerM2=Black(600)+(Enthalpy(m,target)-Enthalpy(m,dry))/emissive.emissivity;StepResult lit;
 Check(Advance(m,dry,radiant,emissive,1,lit)&&Near(lit.state.temperatureK,600),"implicit emission uses solved temperature and bed emissivity");Conservation(lit,radiant,1);
 CellState warm=dry;warm.temperatureK=500;CellForcing convective;convective.convectionWPerM2K=100;StepResult convected;
 Check(Advance(m,warm,convective,noRad,1,convected)&&convected.state.temperatureK<500,"hot bed heats bottom gas through sensible source");
 Check(Near(convected.finalEnthalpyJPerM2-convected.initialEnthalpyJPerM2,-100*(convected.state.temperatureK-300)),"implicit convective exchange satisfies independent endpoint equation");Conservation(convected,convective,1);
 CellForcing clamp;clamp.gasTemperatureK=400;clamp.convectionWPerM2K=100;clamp.cellHeightM=.1;clamp.gasHeadroomAboveFloorJPerM3=1000;StepResult cooled;
 Check(Advance(m,dry,clamp,noRad,1,cooled),"cold bed solves with finite gas cooling headroom");Check(cooled.floorHeatingWPerM3==-1000&&cooled.unextractedCoolingJPerM2>0,"volumetric cooling stops at300K headroom");
 Check(Near(cooled.finalEnthalpyJPerM2-cooled.initialEnthalpyJPerM2,100),"throttled cooling gives only realizable energy to bed");Conservation(cooled,clamp,1);
 CellState wet;wet.waterMassKGPerM2=.2;wet.temperatureK=350;CellForcing evap;evap.gasTemperatureK=350;evap.requestedWaterEvaporationKGPerM2S=.01;evap.cellHeightM=.125;evap.depositionEnthalpyWPerM2=.01*m.water.LatentHeat(350);StepResult vapor;
 Check(Advance(m,wet,evap,noRad,.1,vapor)&&Near(vapor.state.temperatureK,350),"latent-only heating supports isothermal evaporation");Check(Near(vapor.state.waterMassKGPerM2,.199)&&Near(vapor.waterVaporSourceKGPerM3S,.08),"evaporation has exact bottom-cell dz scaling");
 Check(Near(vapor.waterVaporEnthalpyWPerM3,.08*m.water.VaporEnthalpy(350)),"companion vapor carries anchored vapor enthalpy");Conservation(vapor,evap,.1);
 CellForcing dep;dep.waterDepositionKGPerM2S=.05;dep.depositionEnthalpyWPerM2=.05*m.water.LiquidEnthalpy(300);StepResult deposited;
 Check(Advance(m,wet,dep,noRad,.1,deposited)&&deposited.state.temperatureK<350,"cold deposited water cools bed implicitly");Check(Near(deposited.state.waterMassKGPerM2,.205),"deposition mass commits once");Conservation(deposited,dep,.1);
 CellState thin=dry;thin.waterMassKGPerM2=.002;CellForcing cap;cap.requestedWaterEvaporationKGPerM2S=10;target=thin;target.temperatureK=500;cap.depositionEnthalpyWPerM2=(Enthalpy(m,target)-Enthalpy(m,thin))/.1+.02*m.water.LatentHeat(500);StepResult all;
 Check(Advance(m,thin,cap,noRad,.1,all)&&Near(all.state.temperatureK,500),"complete evaporation supports dry hot final bed");Check(all.state.waterMassKGPerM2==0&&Near(all.waterEvaporationKGPerM2S,.02),"evaporation capped by frozen inventory");Conservation(all,cap,.1);
 CellState fuel=dry;fuel.fuelMassKGPerM2=.001;CellForcing pyr;pyr.requestedPyrolysisKGPerM2S=1;pyr.pyrolysisExcessJPerKG=1e5;target=fuel;target.temperatureK=600;pyr.depositionEnthalpyWPerM2=(Enthalpy(m,target)-Enthalpy(m,fuel))/.2+.005*(m.fuel.LatentHeat(600)+pyr.pyrolysisExcessJPerKG);StepResult gas;
 Check(Advance(m,fuel,pyr,noRad,.2,gas)&&Near(gas.state.temperatureK,600),"inventory-capped pyrolysis solves thermal equation");Check(gas.state.fuelMassKGPerM2==0&&Near(gas.fuelOutgassingKGPerM2S,.005)&&Near(gas.pyrolysisReactionWPerM2,500),"fuel and reaction energy separately conserved");Conservation(gas,pyr,.2);
 StepResult untouched;untouched.state.temperatureK=4321;CellForcing impossible;impossible.requestedWaterEvaporationKGPerM2S=1;
 Check(!AdvanceCell(m,thin,impossible,noRad,1,untouched,e)&&untouched.state.temperatureK==4321,"missing physical root refuses without mutating output");impossible.requestedWaterEvaporationKGPerM2S=-1;
 Check(!AdvanceCell(m,thin,impossible,noRad,1,untouched,e)&&untouched.state.temperatureK==4321,"negative evaporation refuses instead of condensing");
 CellForcing overheat;target=wet;target.temperatureK=450;overheat.depositionEnthalpyWPerM2=Enthalpy(m,target)-Enthalpy(m,wet);Check(!AdvanceCell(m,wet,overheat,noRad,1,untouched,e),"retained liquid above boiling refuses rather than inventing kinetics");
 StepResult replay;Check(Advance(m,wet,evap,noRad,.1,replay)&&replay.state.temperatureK==vapor.state.temperatureK&&replay.finalEnthalpyJPerM2==vapor.finalEnthalpyJPerM2,"tentative trial repeats bit-identically");Check(wet.temperatureK==350&&wet.waterMassKGPerM2==.2,"trial never mutates frozen input");
 CellState chain=wet;double gasEnergy=0,externalEnergy=0;const double startEnergy=Enthalpy(m,chain);
 for(unsigned i=0;i<100;++i){StepResult step;const bool ok=Advance(m,chain,evap,noRad,.1,step);Check(ok,"sequential tentative wet-bed step advances");if(!ok)break;
  gasEnergy+=.1*(step.waterVaporEnthalpyWPerM3+step.floorHeatingWPerM3)*evap.cellHeightM;externalEnergy+=.1*evap.depositionEnthalpyWPerM2;chain=step.state;}
 Check(Near(chain.waterMassKGPerM2,.1)&&Near(chain.temperatureK,350),"100 committed steps preserve mass and isothermal phase balance");
 Check(Near(Enthalpy(m,chain)-startEnergy+gasEnergy,externalEnergy,2e-11),"100-step bed plus companion energy telescopes");
 CellForcing invalid=evap;invalid.cellHeightM=std::numeric_limits<double>::quiet_NaN();
 Check(!AdvanceCell(m,wet,invalid,noRad,.1,untouched,e)&&untouched.state.temperatureK==4321,"nonfinite forcing refuses transactionally");

 // A requested rate below the inventory cap must preserve an exact endpoint
 // energy balance even when (dt * rate) / dt rounds to a neighbouring double.
 for(double endpoint:{300.0,m.water.boilingTemperature}) {
  CellState boundary;boundary.waterMassKGPerM2=1;boundary.temperatureK=endpoint;
  CellForcing balanced;balanced.gasTemperatureK=endpoint;
  const double dt=endpoint==300.0?.1:.7;
  balanced.requestedWaterEvaporationKGPerM2S=.1;
  balanced.depositionEnthalpyWPerM2=balanced.requestedWaterEvaporationKGPerM2S*m.water.LatentHeat(endpoint);
  StepResult result;
  Check(Advance(m,boundary,balanced,noRad,dt,result)&&result.state.temperatureK==endpoint,
   endpoint==300.0?"isothermal evaporation at 300 K accepts an uncapped requested rate":"isothermal evaporation at boiling accepts an uncapped requested rate");
  Check(result.waterEvaporationKGPerM2S==balanced.requestedWaterEvaporationKGPerM2S,"uncapped water rate is preserved without multiply/divide round trip");
  Conservation(result,balanced,dt);
 }
 CellState emptyWet;CellForcing turnover;turnover.waterDepositionKGPerM2S=.1;turnover.requestedWaterEvaporationKGPerM2S=.1;StepResult through;
 Check(Advance(m,emptyWet,turnover,noRad,.1,through)&&through.state.temperatureK==300&&through.state.waterMassKGPerM2==0&&through.waterEvaporationKGPerM2S==.1,"balanced deposition and evaporation preserve rate at exact inventory boundary");

 for(double endpoint:{300.0,m.fuel.boilingTemperature}) {
  CellState boundary;boundary.fuelMassKGPerM2=1;boundary.temperatureK=endpoint;
  CellForcing balanced;balanced.gasTemperatureK=endpoint;balanced.requestedPyrolysisKGPerM2S=.1;
  balanced.pyrolysisExcessJPerKG=1e5;balanced.depositionEnthalpyWPerM2=.1*(m.fuel.LatentHeat(endpoint)+balanced.pyrolysisExcessJPerKG);
  StepResult result;const double dt=endpoint==300.0?.1:.7;
  Check(Advance(m,boundary,balanced,noRad,dt,result)&&result.state.temperatureK==endpoint,"balanced fuel outgassing preserves endpoint temperature");
  Check(result.fuelOutgassingKGPerM2S==.1,"uncapped fuel rate is preserved without multiply/divide round trip");Conservation(result,balanced,dt);
 }

 // Spec 4.4: material deposited at the bed temperature changes its
 // inventory, not its temperature. Both liquid enthalpies share the 300 K
 // vapor reference, so the deposition burden cancels their combined input.
 // Form that input the same way a caller sums the two incoming energy fluxes.
 CellState depositionEquilibrium;CellForcing mixedDeposition;
 mixedDeposition.waterDepositionKGPerM2S=.001;
 mixedDeposition.fuelDepositionKGPerM2S=.001;
 mixedDeposition.depositionEnthalpyWPerM2=
  mixedDeposition.waterDepositionKGPerM2S*m.water.LiquidEnthalpy(300)+
  mixedDeposition.fuelDepositionKGPerM2S*m.fuel.LiquidEnthalpy(300);
 StepResult mixedResult;std::string mixedError;
 const bool mixedOK=AdvanceCell(m,depositionEquilibrium,mixedDeposition,noRad,.1,mixedResult,mixedError);
 if(!mixedOK)std::cerr<<"mixed deposition (water=fuel=0.001 kg/m2/s, T=300 K, dt=0.1 s): "<<mixedError<<'\n';
 Check(mixedOK,"mixed 300 K deposition has an admissible isothermal bed root");
 if(mixedOK) {
  Check(mixedResult.state.temperatureK==300&&
   Near(mixedResult.state.waterMassKGPerM2,.0001)&&
   Near(mixedResult.state.fuelMassKGPerM2,.0001),
   "mixed 300 K deposition changes only the liquid inventories");
  Conservation(mixedResult,mixedDeposition,.1);
 }

}
}
int main(){Columns();BedCells();MixedDeposition();Saturation();TemperatureFloor();CoolingBank();std::cout<<"CharBedColumnTest: "<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;}
