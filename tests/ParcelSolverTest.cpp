// Phase 1 solver lifecycle gates: independent codec observations and exact replay.
#include "../src/Library/Simulation/Parcels/ParcelSolver.h"
#include "../src/Library/Simulation/Parcels/ParcelParameterSchema.h"
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
using namespace RISE;
using namespace RISE::Simulation;
using V=RISECBOR64::Value;
namespace {
unsigned passed=0,failed=0;
void Check(bool ok,const std::string& name){if(ok){++passed;std::cout<<"PASS: "<<name<<'\n';}else{++failed;std::cerr<<"FAIL: "<<name<<'\n';}}
V Params(unsigned workers=1,const char* substance="water") {
 return V::MapValue({{"frames",V::Unsigned(4)},{"frame_rate",V::Float(32)},
 {"substeps",V::Unsigned(4)},{"workers",V::Unsigned(workers)},{"substance",V::String(substance)},
 {"parcel_count",V::Unsigned(3)},{"radius",V::Float(1e-4)},{"multiplicity",V::Float(8)},
 {"temperature",V::Float(300)}});
}
struct Sink: IFrameSink {
 std::map<std::pair<std::int64_t,std::string>,Bytes> frames;
 bool Publish(std::int64_t i,const std::string& output,double,std::shared_ptr<const Bytes> p,const Bytes&,std::string& error) override {
  auto key=std::make_pair(i,output);auto it=frames.find(key);
  if(it!=frames.end() && it->second!=*p){error="different replay";return false;}frames[key]=*p;return true;
 }
};
struct Offers: IPortExchange {
 std::map<std::string,Bytes> values;
 bool Offer(const std::string& name,double,std::shared_ptr<const Bytes> value,std::string&) override {values[name]=*value;return true;}
 PortStatus Accept(const std::string&,double,std::shared_ptr<const Bytes>&,std::string&) override {return PortStatus::Unbound;}
};
double F32(std::uint32_t bits){float f=0;std::memcpy(&f,&bits,4);return f;}
std::unique_ptr<ISimulationSolver> New(const V& parameters,SolverDescription& desc,std::string& error) {
 auto solver=CreateSolver(ParcelSolverId,error);
 if(!solver || !solver->Configure(parameters,EmptySceneInputs(),desc,error)) return {};
 return solver;
}
bool Finish(ISimulationSolver& s,Sink& sink,std::string& error) {
 AdvanceResult result;
 while(!s.Position().finished) if(!s.Advance({},sink,nullptr,nullptr,result,error))return false;
 return true;
}
}
int main(){
 std::string error;
 Check(RegisterParcelSolver(error) && RegisterParcelSolver(error),"factory registration is idempotent: "+error);
 Check(RegisterParcelParameterSchema(error) && RegisterParcelParameterSchema(error),"schema registration is idempotent: "+error);
 const auto* schema=FindSolverSchema(ParcelSolverId);
 Check(schema && schema->solverId==ParcelSolverId,"schema is discoverable");
 SolverDescription d;
 auto s=New(Params(),d,error);
 Check(bool(s),"Configure standalone water: "+error);if(!s)return 1;
 Check(d.solverId==ParcelSolverId && d.capabilities.backend=="cpu" && d.capabilities.externalMacroStep && d.capabilities.rollback,"CPU macro/rollback capabilities");
 Check(d.evidence.fidelity=="preview" && d.capabilities.earnableFidelity==std::vector<std::string>{"preview"},"no unearned predictive claim");
 SolverDescription effectiveDesc;auto effective=New(d.effectiveParameters,effectiveDesc,error);
 Bytes first,second;RISECBOR64::Encode(d.effectiveParameters,first);RISECBOR64::Encode(effectiveDesc.effectiveParameters,second);
 Check(effective && first==second,"effective parameters Configure round trip");
 SolverDescription threadedDesc;auto threaded=New(Params(4),threadedDesc,error);RISECBOR64::Encode(threadedDesc.effectiveParameters,second);
 Check(threaded && first==second,"workers never enter effective parameters");
 for(const auto& bad:std::vector<V>{V::MapValue({{"typo",V::Unsigned(1)}}),V::MapValue({{"frames",V::Float(1.5)}}),V::MapValue({{"workers",V::Unsigned(0)}}),V::MapValue({{"radius",V::Float(0)}}),V::MapValue({{"substance",V::String("absent")}}),V::MapValue({{"backend",V::String("metal")}})}) {
  SolverDescription unused;auto rejected=CreateSolver(ParcelSolverId,error);
  Check(rejected && !rejected->Configure(bad,EmptySceneInputs(),unused,error) && !rejected->Start(error),"invalid Configure leaves unconfigured solver");
 }
 Check(s->Start(error),"Start: "+error);
 Sink sink;Offers offers;AdvanceResult result;
 AdvanceRequest initial;initial.mode=AdvanceRequest::Mode::MacroStep;initial.macroEnd=0;
 Check(s->Advance(initial,sink,&offers,nullptr,result,error),"initial zero-length macro advance: "+error);
 Check(offers.values.count("continuum_sources")==1,"initial continuum source offer exists");
 GridFrame grid;bool zero=offers.values.count("continuum_sources") && DecodeGrid(offers.values["continuum_sources"],std::size_t(64)<<20,grid,error);
 if(zero)for(const auto& c:grid.channels){for(auto word:c.background)zero=zero && word==0;for(const auto& b:c.blocks)for(auto word:b.values)zero=zero && word==0;}
 Check(zero && grid.channels.size()==9,"initial offer has nine canonical positive-zero rate channels");
 PointsFrame points;
 Check(sink.frames.count({0,"parcels"}) && DecodePoints(sink.frames[{0,"parcels"}],std::size_t(64)<<20,points,error),"initial points.v1 decodes");
 Check(points.Count()==3 && points.ids==std::vector<std::uint64_t>{0,256,512},"sorted deterministic parcel IDs");
 Check(points.radii.size()==3 && std::fabs(F32(points.radii[0])-2e-4)<1e-11,"liquid radius is cbrt(multiplicity) times physical radius");
 Bytes checkpoint;Check(s->Checkpoint(checkpoint,error),"checkpoint after initial publication");
 MemoryCheckpointSink stream;Check(s->CheckpointTo(stream,error),"streamed checkpoint writes");
 SolverDescription rd;auto restored=New(Params(),rd,error);MemoryCheckpointSource source(stream.bytes);
 Check(restored && restored->RestoreFrom(source,error) && source.Remaining()==0,"streamed checkpoint restores exactly");
 Sink originalTail,restoredTail;Check(Finish(*s,originalTail,error) && Finish(*restored,restoredTail,error),"uninterrupted and restored simulations complete: "+error);
 Check(originalTail.frames==restoredTail.frames,"streamed restore produces bit-identical frames");
 Sink threadedSink;Check(threaded->Start(error) && Finish(*threaded,threadedSink,error),"four-worker run completes");
 for(const auto& entry:sink.frames)originalTail.frames[entry.first]=entry.second;
 Check(originalTail.frames==threadedSink.frames,"one versus four workers produces bit-identical frames");
 auto rollback=New(Params(),rd,error);Check(rollback && rollback->Start(error),"rollback solver starts");
 std::shared_ptr<const SolverStateToken> token;Check(rollback->SaveState(token,error),"SaveState captures initial solver");
 Sink beforeRollback,afterRollback;Check(Finish(*rollback,beforeRollback,error) && rollback->RestoreState(*token,error) && Finish(*rollback,afterRollback,error),"rollback and replay complete");
 Check(beforeRollback.frames==afterRollback.frames,"rollback reproduces every payload bit");
 auto stopped=New(Params(),rd,error);Check(stopped && stopped->Start(error),"stop solver starts");stopped->RequestStop();Sink stopSink;
 Check(stopped->Advance({},stopSink,nullptr,nullptr,result,error) && result.status==AdvanceResult::Status::Stopped,"sticky RequestStop is consumed at a safe point");
 Check(Finish(*stopped,stopSink,error) && stopSink.frames==beforeRollback.frames,"stop then resume repeats uninterrupted frames");
 auto wrong=New(Params(1,"ice"),rd,error);Check(wrong && !wrong->Restore(checkpoint,error),"cross-substance checkpoint is refused");
 std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;
}
