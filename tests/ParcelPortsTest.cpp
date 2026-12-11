#include "../src/Library/Simulation/Parcels/ParcelPorts.h"
#include "../src/Library/Simulation/Parcels/ParcelState.h"
#include <algorithm>
#include <iostream>
using namespace RISE::Simulation;
using namespace RISE::Simulation::Parcels;
int main() {
 unsigned failures=0;
 auto check=[&](bool ok,const char* msg){ if(!ok){++failures;std::cerr<<"FAIL: "<<msg<<'\n';} };
 const auto medium=MediumStatePort(),sources=ContinuumSourcesPort();
 check(medium.channels.size()==9 && sources.channels.size()==9,"canonical ports have nine channels");
 for(const auto& p : {medium,sources,BedDepositionPort(),SurfaceDepositionPort()}) {
  check(std::is_sorted(p.channels.begin(),p.channels.end(),[](const PortChannel& a,const PortChannel& b){return a.name<b.name;}),"channels are lexically sorted");
  for(const auto& c:p.channels) check(!c.units.empty() && !c.quantity.empty(),"channel units and quantity are stated");
 }
 for(const auto& c:medium.channels) check(!c.conserveIntegralDose,"state channels never accumulate dose");
 for(const auto& c:sources.channels) check(c.conserveIntegralDose==(c.name!="spray_kappa_abs" && c.name!="spray_rad_emit"),"only conserved source channels accumulate dose");
 std::string error;
 check(PortsCompatible(MediumStatePort(true),medium,error),"opposite directions share a compatible schema");
 check(SpeciesRouteIsPredictive("C3H8","C3H8"),"exact species can qualify");
 check(!SpeciesRouteIsPredictive("C7H16","C3H8") && !SpeciesRouteIsPredictive("",""),"surrogate or absent species cannot qualify");
 ParcelState state;state.nextSequence=(1ULL<<56)-1;state.producerTag=255;
 Parcel p;p.mass=1;p.specificEnthalpy=2;p.multiplicity=3;
 check(state.Append(p,error),"last legal sequence is accepted");
 check(state.ids.size()==1 && state.ids[0]==UINT64_MAX,"producer tag occupies only the low eight bits");
 check(!state.Append(p,error) && state.Size()==1,"sequence exhaustion refuses before mutating storage");
 check(state.Get(0).mass==1 && state.Get(0).specificEnthalpy==2 && state.Get(0).multiplicity==3,"SoA preserves per-droplet extensive state and multiplicity");
 std::cout<<"ParcelPortsTest: "<<failures<<" failed\n";return failures?1:0;
}
