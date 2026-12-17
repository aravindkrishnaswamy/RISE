// Phase 1 solver lifecycle gates: independent codec observations and exact replay.
#include "../src/Library/Simulation/Parcels/ParcelSolver.h"
#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Simulation/Parcels/ParcelParameterSchema.h"
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Simulation/Fire/FireRunHostMemory.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/Parcels/ParcelPorts.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Cst/Cst.h"
#include <algorithm>
namespace RISE { bool RISE_CreateJobPriv(IJobPriv**); }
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
V Changed(const V& base,const std::string& key,const V& replacement) {
 auto entries=base.GetMap();entries.erase(std::remove_if(entries.begin(),entries.end(),[&](const auto& e){return e.first==key;}),entries.end());entries.emplace_back(key,replacement);return V::MapValue(entries);
}
std::uint32_t Bits(double x){float f=static_cast<float>(x);std::uint32_t w=0;std::memcpy(&w,&f,4);return w;}
struct MeshInput:ISceneInputs {
 std::shared_ptr<Bytes> payload;
 std::string identity=std::string(64,'a');
 MeshInput() {
  MeshFrame mesh;mesh.positions={Bits(0),Bits(0),Bits(1),Bits(2),Bits(0),Bits(1),Bits(0),Bits(2),Bits(1)};mesh.indices={0,1,2};
  payload=std::make_shared<Bytes>();std::string error;EncodeMesh(mesh,std::size_t(1)<<20,*payload,error);
 }
 bool Identity(const std::string& name,std::string& hash,std::string& error)const override {if(name!="emitter"){error="no input";return false;}hash=identity;return true;}
 bool Sample(const std::string& name,double,std::shared_ptr<const Bytes>& out,std::string& codec,std::string& error)const override {if(name!="emitter"){error="no input";return false;}out=payload;codec="mesh.v1";return true;}
};
struct StopInside:IProgress {unsigned calls=0;bool Report(double,double,const std::string&)override{return ++calls<3;}};
struct Sink: IFrameSink {
 std::map<std::pair<std::int64_t,std::string>,Bytes> frames;
 bool Publish(std::int64_t i,const std::string& output,double,std::shared_ptr<const Bytes> p,const Bytes&,std::string& error) override {
  auto key=std::make_pair(i,output);auto it=frames.find(key);
  if(it!=frames.end() && it->second!=*p){error="different replay";return false;}frames[key]=*p;return true;
 }
};
struct MediumExchange:IPortExchange {
 std::shared_ptr<Bytes> payload=std::make_shared<Bytes>();unsigned accepted=0;
 MediumExchange(double temperature=450,double vapor=0) {
  GridFrame f;
  for(const auto& pc:Parcels::MediumStatePort().channels){GridChannel ch;ch.name=pc.name;ch.units=pc.units;ch.components=pc.components;ch.dimensions={{1,1,1}};
   double value=0;if(ch.name=="T")value=temperature;else if(ch.name=="W_g")value=28.97;else if(ch.name=="Y_H2O")value=vapor;
   else if(ch.name=="k_g")value=.02624;else if(ch.name=="mu_g")value=1.846e-5;else if(ch.name=="rho_g")value=1.1766;
   ch.background[0]=Bits(value);f.channels.push_back(ch);
  }
  std::string error;EncodeGrid(f,std::size_t(1)<<20,*payload,error);
 }
 bool Offer(const std::string&,double,std::shared_ptr<const Bytes>,std::string&)override{return true;}
 PortStatus Accept(const std::string&,double,std::shared_ptr<const Bytes>& value,std::string&)override{++accepted;value=payload;return PortStatus::Ready;}
};
struct Offers: IPortExchange {
 std::map<std::string,Bytes> values; std::map<double,Bytes> sourceHistory; double lastTime=-1;
 bool Offer(const std::string& name,double time,std::shared_ptr<const Bytes> value,std::string&) override {lastTime=time;values[name]=*value;if(name=="continuum_sources")sourceHistory[time]=*value;return true;}
 PortStatus Accept(const std::string&,double,std::shared_ptr<const Bytes>&,std::string&) override {return PortStatus::Unbound;}
};
double F32(std::uint32_t bits){float f=0;std::memcpy(&f,&bits,4);return f;}
std::unique_ptr<ISimulationSolver> New(const V& parameters,SolverDescription& desc,std::string& error) {
 auto solver=CreateSolver(ParcelSolverId,error);
 if(!solver || !solver->Configure(parameters,EmptySceneInputs(),desc,error)) return {};
 return solver;
}
// At defaults and for the 20 um water regression, compare the
// loss of a single physical droplet with the independently published vapor rate.
void DefaultEvaporation(const std::string& substance, bool smallWaterDrop = false)
{
    V::Members parameters = {{"substance", V::String(substance)}};
    if (smallWaterDrop) {
        parameters.emplace_back("radius", V::Float(20e-6));
    }
    const std::string label = substance + (smallWaterDrop ? " 20 um" : " defaults");
    std::string error;
    SolverDescription description;
    auto solver = New(V::MapValue(parameters), description, error);
    Sink sink;
    AdvanceResult result;
    bool ok = solver && solver->Start(error);
    const unsigned last = smallWaterDrop ? 3 : 1;
    double initialMass = 0, remainingMass = 0, evaporated = 0;
    for (unsigned i = 0; ok && i <= last; ++i) {
        PointsFrame points;
        GridFrame sources;
        ok = solver->Advance({}, sink, nullptr, nullptr, result, error)
            && DecodePoints(sink.frames[{i, "parcels"}], 1u << 20, points, error)
            && DecodeGrid(sink.frames[{i, "continuum_sources"}], 1u << 20, sources, error)
            && points.Count() == 1;
        if (!ok) break;
        double temperature = 0;
        remainingMass = 0;
        for (const auto& a : points.attributes) {
            if (a.name == "mass") remainingMass = F32(a.values[0]);
            if (a.name == "temperature") temperature = F32(a.values[0]);
        }
        if (i == 0) {
            initialMass = remainingMass;
            const double expected = substance == "propane" ? 231.02 : 300;
            Check(temperature == F32(Bits(expected)), label + " starts at " + std::to_string(expected) + " K");
        } else {
            const char* channel = substance == "water" ? "mass_rate_h2o" : "mass_rate_fuel";
            for (const auto& c : sources.channels) {
                if (c.name == channel) {
                    const double rate = F32(c.blocks.empty() ? c.background[0] : c.blocks[0].values[0]);
                    evaporated += rate / 30; // default 30 fps and 1 m^3
                }
            }
        }
    }
    Check(ok && description.effectiveParameters.Find("head_floor")
        && description.effectiveParameters.Find("head_floor")->GetFloat() == 200,
        label + " uses the substance minimum for thermal headroom " + error);
    std::cout << label << " initial kg=" << initialMass << " final kg=" << remainingMass
        << " vapor kg=" << evaporated << '\n';
    Check(ok && remainingMass > 0 && remainingMass < initialMass && evaporated > 0
        && std::abs(initialMass - remainingMass - evaporated) <= 2e-7 * initialMass,
        label + " evaporates in dry 300 K air and conserves published mass " + error);
}
// Integration-only consumer: uses the producer's complete, authoritative port
// declaration and integrates every served channel over the actual group dt.
struct ContinuumToken:SolverStateToken {
 double time=0;std::int64_t next=0;std::array<double,9> dose{},rate{};
};
class ContinuumConsumer final:public ISimulationSolver {
public:
 ContinuumConsumer(PortDeclaration port,double interval):port_(std::move(port)),interval_(interval){}
 bool Configure(const V&,const ISceneInputs&,SolverDescription& d,std::string&)override {
  d={};d.solverId="test.parcel.continuum.consumer";d.version="1";d.effectiveParameters=V::MapValue({{"interval",V::Float(interval_)}});
  d.cache.count=10;d.cache.interval=interval_;d.cache.outputs={{"state","grid.v1",{{"mass","kg","f32"}}}};
  port_.offers=false;port_.output.clear();d.ports={port_};
  d.capabilities.externalMacroStep=d.capabilities.rollback=d.capabilities.resumable=d.capabilities.deterministic=d.capabilities.threadCountInvariant=true;return true;
 }
 bool Start(std::string&)override{state_={};return true;}
 bool Advance(const AdvanceRequest& r,IFrameSink&,IPortExchange* ports,IProgress*,AdvanceResult& result,std::string& error)override {
  const double dt=r.macroEnd-state_.time;
  if(dt>0){std::shared_ptr<const Bytes> payload;if(!ports || ports->Accept("continuum_sources",state_.time,payload,error)!=PortStatus::Ready || !payload)return false;
   GridFrame g;if(!DecodeGrid(*payload,std::size_t(64)<<20,g,error) || g.channels.size()!=9)return false;
   for(std::size_t i=0;i<g.channels.size();++i){const auto& c=g.channels[i];if(c.name!=port_.channels[i].name || c.dimensions!=std::array<std::uint32_t,3>{{1,1,1}})return false;
    const auto word=c.blocks.empty() || !(c.blocks[0].active[0]&1u)?c.background[0]:c.blocks[0].values[0];
    const double rate=F32(word);
    if(!std::isfinite(rate) || word==0x80000000u || ((c.name=="mass_rate_h2o" || c.name=="mass_rate_fuel") && rate<0)){error="invalid served continuum rate";return false;}
    state_.rate[i]=rate;state_.dose[i]+=rate*dt;
   }
  }
  state_.time=r.macroEnd;++state_.next;result.position=Position();return true;
 }
 bool Checkpoint(Bytes& out,std::string& error)override {
  V::Values values={V::Float(state_.time),V::Unsigned(static_cast<std::uint64_t>(state_.next))};
  for(double v:state_.dose)values.push_back(V::Float(v));for(double v:state_.rate)values.push_back(V::Float(v));return RISECBOR64::Encode(V::ArrayValue(values),out,&error);
 }
 bool Restore(const Bytes& in,std::string& error)override {
  V v;if(!RISECBOR64::DecodeCanonical(in,v,&error) || v.GetType()!=V::Array || v.GetArray().size()!=20)return false;
  const auto& a=v.GetArray();state_.time=a[0].GetFloat();state_.next=static_cast<std::int64_t>(a[1].GetIntegerArgument());
  for(unsigned i=0;i<9;++i){state_.dose[i]=a[2+i].GetFloat();state_.rate[i]=a[11+i].GetFloat();}return true;
 }
 SolverPosition Position()const override{return {state_.time,state_.next,state_.time>=9*interval_};}
 void RequestStop()override{}
 bool SaveState(std::shared_ptr<const SolverStateToken>& out,std::string&)override{out=std::make_shared<ContinuumToken>(state_);return true;}
 bool RestoreState(const SolverStateToken& in,std::string&)override{state_=dynamic_cast<const ContinuumToken&>(in);return true;}
 double MassDose()const{return state_.dose[2];}
private:
 PortDeclaration port_;double interval_;ContinuumToken state_;
};
struct ParcelGroup {std::unique_ptr<SimulationGroup> group;ContinuumConsumer* consumer=nullptr;};
ParcelGroup MakeParcelGroup(const V& params,const PortDeclaration& port,double fps,bool implicit,bool fresh,bool start,std::string& error) {
 ParcelGroup p;p.group=std::make_unique<SimulationGroup>();auto consumer=std::make_unique<ContinuumConsumer>(port,1/fps);p.consumer=consumer.get();
 GroupPolicy policy;policy.order=fresh?ExchangeOrder::GaussSeidel:ExchangeOrder::Jacobi;policy.subIterations=implicit?12:1;policy.convergenceTolerance=1e-8;policy.absoluteTolerance=1e-30;policy.relaxation=.5;policy.aitken=true;
 bool ok=p.group->AddMember("parcels",CreateSolver(ParcelSolverId,error),params,error)
  && p.group->AddMember("continuum",std::move(consumer),V::MapValue({}),error)
  && p.group->Connect({"parcels","continuum_sources","continuum","continuum_sources"},error)
  && p.group->Configure(policy,EmptySceneInputs(),error);
 if(ok && start)ok=p.group->Start(error);if(!ok){p.group.reset();p.consumer=nullptr;}return p;
}
// The producer remains active for several exchanges, then runs dry. A full
// group checkpoint covers both solvers, the nine-channel offers and any carry.
void SustainedGroupEvaporation(double fps, bool implicit, bool fresh)
{
    const std::string label = "multi-step spray " + std::to_string(fps)
        + (implicit ? " implicit" : " staggered") + (fresh ? " GS" : " Jacobi");
    const unsigned count = 128;
    const double radius = 20e-6;
    auto params = Changed(Params(), "frames", V::Unsigned(10));
    params = Changed(params, "frame_rate", V::Float(fps));
    params = Changed(params, "parcel_count", V::Unsigned(count));
    params = Changed(params, "radius", V::Float(radius));
    params = Changed(params, "ambient_temperature", V::Float(600));
    // Params sets multiplicity to eight. Compare the entire production and
    // delivery against the physical inventory, independent of source offers.
    const double inventory = count * 8 * (4.0 / 3) * std::acos(-1.0) * 1000 * radius * radius * radius;
    std::string error;
    SolverDescription d;
    auto reference = New(params, d, error);
    PortDeclaration port;
    for (const auto& q : d.ports) {
        if (q.offers && q.name == "continuum_sources") port = q;
    }
    auto serial = MakeParcelGroup(params, port, fps, implicit, fresh, true, error);
    const auto parallelParams = Changed(params, "workers", V::Unsigned(4));
    auto parallel = MakeParcelGroup(parallelParams, port, fps, implicit, fresh, true, error);
    bool ok = reference && reference->Start(error) && serial.group && parallel.group;
    Sink sink;
    Offers offers;
    unsigned active = 0, drains = 0;
    double produced = 0;
    Bytes state;
    for (unsigned i = 0; ok && i < 9 && drains < 5; ++i) {
        const double start = serial.group->Time();
        AdvanceRequest request;
        request.mode = AdvanceRequest::Mode::MacroStep;
        AdvanceResult result;
        Bytes threaded;
        ok = serial.group->StepMacro(error) && parallel.group->StepMacro(error)
            && serial.group->Checkpoint(state, error) && parallel.group->Checkpoint(threaded, error);
        if (!ok) break;
        Check(state == threaded, label + " checkpoint identical at 1 and 4 workers, step " + std::to_string(i + 1));
        request.macroEnd = serial.group->Time();
        GridFrame sources;
        ok = reference->Advance(request, sink, &offers, nullptr, result, error)
            && offers.lastTime == request.macroEnd
            && DecodeGrid(offers.values["continuum_sources"], 1u << 20, sources, error);
        if (!ok) break;
        double rate = -1;
        for (const auto& c : sources.channels) {
            if (c.name == "mass_rate_h2o") rate = F32(c.blocks.empty() ? c.background[0] : c.blocks[0].values[0]);
        }
        if (rate > 0) {
            ++active;
            Check(drains == 0, label + " no new production after cessation");
        } else {
            Check(rate == 0, label + " exhausted spray has zero source");
            ++drains;
        }
        produced += rate * (request.macroEnd - start);
        const double delivered = serial.consumer->MassDose();
        Check(delivered <= produced, label + " never overshoots actual production");
        if (drains == 1) {
            Check(std::abs(delivered - produced) < 1e-7 * produced,
                label + " first cessation step drains more than 99.99999 percent");
        }
    }
    Check(ok && active >= 2 && drains == 5, label + " sustains production before five drain steps " + error);
    if (!ok || !serial.consumer) return;
    Check(std::abs(produced - inventory) <= 1e-7 * inventory
        && std::abs(serial.consumer->MassDose() - inventory) <= 1e-7 * inventory,
        label + " produced and delivered mass both close against initial inventory");
    V checkpoint;
    Check(RISECBOR64::DecodeCanonical(state, checkpoint) && checkpoint.Find("format")
        && checkpoint.Find("format")->GetText() == "rise.simulation.group.state.v1",
        label + " returns to a carry-free v1 checkpoint");
}

void RealParcelGroupPulse(double fps,bool implicit,bool fresh) {
 const std::string label="real parcel group "+std::to_string(fps)+(implicit?" implicit":" staggered")+(fresh?" GaussSeidel":" Jacobi");
 const V params=Changed(Changed(Changed(Changed(Changed(Params(),"frames",V::Unsigned(10)),"frame_rate",V::Float(fps)),"radius",V::Float(1e-6)),"temperature",V::Float(373.15)),"ambient_temperature",V::Float(1000));
 std::string error;SolverDescription d;auto reference=New(params,d,error);Sink referenceSink;Offers referenceOffers;AdvanceResult result;
 AdvanceRequest first;first.mode=AdvanceRequest::Mode::MacroStep;first.macroEnd=std::round((1/fps)*4194304)/4194304;
 bool referenceOK=reference && reference->Start(error) && reference->Advance(first,referenceSink,&referenceOffers,nullptr,result,error);
 double expected=0,initialMass=0;PortDeclaration port;
 if(referenceOK){GridFrame g;PointsFrame points;referenceOK=DecodeGrid(referenceOffers.values["continuum_sources"],std::size_t(64)<<20,g,error) && DecodePoints(referenceSink.frames[{0,"parcels"}],std::size_t(64)<<20,points,error);
  if(referenceOK){for(const auto& c:g.channels)if(c.name=="mass_rate_h2o")expected=(c.blocks.empty()?F32(c.background[0]):F32(c.blocks[0].values[0]))*first.macroEnd;
   const PointAttribute *m=nullptr,*n=nullptr;for(const auto& a:points.attributes){if(a.name=="mass")m=&a;if(a.name=="multiplicity")n=&a;}
   if(!m || !n)referenceOK=false;else for(std::size_t i=0;i<points.Count();++i)initialMass+=F32(m->values[i])*F32(n->values[i]);
  }
  for(const auto& declared:d.ports)if(declared.offers && declared.name=="continuum_sources")port=declared;
  if(referenceOK)referenceOK=reference->Advance({},referenceSink,nullptr,nullptr,result,error);
  PointsFrame extinct;if(referenceOK)referenceOK=DecodePoints(referenceSink.frames[{1,"parcels"}],std::size_t(64)<<20,extinct,error) && extinct.Count()==0;
 }
 Check(referenceOK && expected>0 && std::fabs(expected-initialMass)<=1e-6*initialMass,label+" burns out in first macro and exported dose closes mass: "+error);
 if(!referenceOK || expected<=0)return;
 auto p=MakeParcelGroup(params,port,fps,implicit,fresh,true,error);
 bool ok=p.group && p.group->StepMacro(error);Check(ok,label+" first real production step: "+error);if(!ok)return;
 Check(p.group->Time()==first.macroEnd,label+" uses the expected dyadic endpoint");
 if(!implicit && !fresh)Check(p.consumer->MassDose()==0,label+" first lagged step banks the whole pulse");
 Bytes state;MemoryCheckpointSink stream;ok=p.group->Checkpoint(state,error) && p.group->CheckpointTo(stream,error);
 auto resumed=MakeParcelGroup(params,port,fps,implicit,fresh,false,error);auto streamed=MakeParcelGroup(params,port,fps,implicit,fresh,false,error);MemoryCheckpointSource source(stream.bytes);
 ok=ok && resumed.group && streamed.group && resumed.group->Restore(state,error) && streamed.group->RestoreFrom(source,error);
 Check(ok,label+" restores both group checkpoint paths: "+error);if(!ok)return;
 for(unsigned step=0;step<5;++step){
  ok=p.group->StepMacro(error) && resumed.group->StepMacro(error) && streamed.group->StepMacro(error);
  Check(ok,label+" cessation step "+std::to_string(step+1)+" accepts finite signed-zero-clean sources: "+error);if(!ok)return;
  Check(p.consumer->MassDose()<=expected,label+" never overshoots exported mass");
  if(step==0)Check(std::fabs(p.consumer->MassDose()-expected)<expected*1e-7,label+" drains more than 99.99999 percent on first cessation step");
  Bytes a,b,c;p.consumer->Checkpoint(a,error);resumed.consumer->Checkpoint(b,error);streamed.consumer->Checkpoint(c,error);
  Check(a==b && a==c,label+" all nine integrated channels replay bit-identically");
 }
 Check(std::fabs(p.consumer->MassDose()-expected)<=1e-30,label+" final consumer mass equals actual exported pulse dose");
}
// A finished producer can stop between dyadic macro boundaries. Its final
// rate represents only its actual remaining interval, never a full group step.
void RealParcelFinalInterval() {
 const V params=Changed(Changed(Changed(Params(),"frames",V::Unsigned(2)),"frame_rate",V::Float(30)),"ambient_temperature",V::Float(450));
 std::string error;SolverDescription d;auto reference=New(params,d,error);Sink sink;Offers offers;AdvanceResult result;
 bool ok=reference && reference->Start(error);double expected=0;
 for(unsigned step=1;ok && step<=2;++step) {
  const double before=reference->Position().time;
  AdvanceRequest request;request.mode=AdvanceRequest::Mode::MacroStep;request.macroEnd=std::round((double(step)/30)*4194304)/4194304;
  ok=reference->Advance(request,sink,&offers,nullptr,result,error);
  GridFrame frame;if(ok)ok=DecodeGrid(offers.values["continuum_sources"],std::size_t(64)<<20,frame,error);
  if(ok)for(const auto& c:frame.channels)if(c.name=="mass_rate_h2o")expected+=(c.blocks.empty()?F32(c.background[0]):F32(c.blocks[0].values[0]))*(reference->Position().time-before);
 }
 Check(ok && reference->Position().finished && expected>0,"cross-lane final-interval reference exports positive dose: "+error);
 if(!ok || expected<=0)return;
 PortDeclaration port;for(const auto& p:d.ports)if(p.offers && p.name=="continuum_sources")port=p;
 auto group=MakeParcelGroup(params,port,30,false,true,true,error);
 ok=group.group && group.group->StepMacro(error) && group.group->StepMacro(error);
 Check(ok,"cross-lane final-interval group reaches producer completion: "+error);
 if(!ok)return;
 std::cout<<"final-interval actual="<<group.consumer->MassDose()<<" expected="<<expected<<" ratio="<<group.consumer->MassDose()/expected<<'\n';
 Check(group.consumer->MassDose()<=expected,"cross-lane final parcel interval cannot create extra delivered mass");
}

// rev-cg: whole-run closure. Parcel mass lost (published points) must equal
// mass delivered to the consumer through the group, including a substantial
// terminal partial macro interval (parcels at 24 fps, consumer at 32 fps).
double PointsMass(const IReadOnlyCacheSnapshot& snap,std::int64_t index){
 std::shared_ptr<const Bytes> b;std::string e;if(snap.Read(index,"parcels",std::size_t(64)<<20,b,e)!=FrameStatus::Ready||!b)return -1;
 PointsFrame pf;if(!DecodePoints(*b,std::size_t(64)<<20,pf,e))return -1;const PointAttribute *m=nullptr,*n=nullptr;
 for(const auto& a:pf.attributes){if(a.name=="mass")m=&a;if(a.name=="multiplicity")n=&a;}
 double t=0;if(!m||!n)return pf.Count()==0?0:-1;for(std::size_t i=0;i<pf.Count();++i)t+=F32(m->values[i])*F32(n->values[i]);return t;}
void RevCgClosure(bool implicit,bool fresh,std::uint64_t frames,double fps){
 const V params=Changed(Changed(Changed(Changed(Params(),"frames",V::Unsigned(frames)),"frame_rate",V::Float(fps)),"radius",V::Float(2e-5)),"ambient_temperature",V::Float(600));
 std::string error;SolverDescription d;auto ref=New(params,d,error);PortDeclaration port;for(const auto& q:d.ports)if(q.offers&&q.name=="continuum_sources")port=q;
 auto g=MakeParcelGroup(params,port,32,implicit,fresh,true,error);
 bool ok=bool(g.group);int steps=0;while(ok&&!g.group->Finished()&&steps<40){ok=g.group->StepMacro(error);++steps;}
 auto snap=ok?g.group->Snapshot("parcels"):nullptr;
 const double m0=snap?PointsMass(*snap,0):-1,m1=snap?PointsMass(*snap,static_cast<std::int64_t>(frames-1)):-1;
 const double lost=m0-m1,got=g.consumer?g.consumer->MassDose():0;
 std::cout<<"revcg closure implicit="<<implicit<<" fresh="<<fresh<<" frames="<<frames<<" fps="<<fps<<" steps="<<steps<<" lost="<<lost<<" delivered="<<got<<" rel="<<(got-lost)/lost<<'\n';
 Check(ok&&m0>0&&lost>0&&std::fabs(got-lost)<=1e-6*lost,"revcg whole-run parcel->group mass closure: "+error);
}

// Cache samples are interval averages. Sampling the latest grid at a dyadic
// boundary can miss an entire interval, even at nominally matching rates.
void CachedParcelDose(double fps, ExchangeOrder order)
{
	const V params = Changed(Changed(Changed(Params(), "frames", V::Unsigned(2)),
		"frame_rate", V::Float(fps)), "ambient_temperature", V::Float(450));
	std::string error;
	SimulationGroup producer;
	bool ok = producer.AddMember("parcels", CreateSolver(ParcelSolverId, error), params, error)
		&& producer.Configure({}, EmptySceneInputs(), error) && producer.Start(error) && producer.Run(error);
	const auto snap = ok ? producer.Snapshot("parcels") : nullptr;
	const double lost = snap ? PointsMass(*snap, 0) - PointsMass(*snap, 1) : 0;
	Check(ok && lost > 0, "cached parcels publish a nonzero terminal interval " + error);
	if (!ok || lost <= 0) return;

	PortDeclaration input;
	for (const auto& port : producer.Description("parcels")->ports)
		if (port.offers && port.name == "continuum_sources") input = port;
	const double interval = fps == 24 ? 1.0 / 32 : 1.0 / fps;
	GroupPolicy policy;
	policy.order = order;
	for (bool conserve : {true, false}) {
		if (!conserve) {
			input.doseTransfers.clear();
			for (auto& channel : input.channels) channel.conserveIntegralDose = false;
		}
		error.clear();
		SimulationGroup replay;
		auto consumer = std::make_unique<ContinuumConsumer>(input, interval);
		auto* receiver = consumer.get();
		ok = replay.AddCachedMember("cache", snap, error)
			&& replay.AddMember("sink", std::move(consumer), V::MapValue({}), error)
			&& replay.Connect({"cache", "continuum_sources", "sink", "continuum_sources"}, error);
		Check(ok, "connect cached parcel source " + error);
		if (!ok) return;
		const bool configured = replay.Configure(policy, EmptySceneInputs(), error);
		if (conserve) {
			Check(!configured && error.find("cached") != std::string::npos && error.find("dose") != std::string::npos,
				"Configure refuses cached integral dose at " + std::to_string(fps) + " fps " + error);
			if (configured && replay.Start(error) && replay.StepMacro(error)) {
				std::cerr << "cached source fps=" << fps << " first dt=" << replay.Time()
					<< " interval loss=" << lost << " delivered=" << receiver->MassDose() << '\n';
			}
		} else {
			ok = configured && replay.Start(error) && replay.StepMacro(error);
			Check(ok, "cached state-only channels remain usable " + error);
		}
	}
}

bool Finish(ISimulationSolver& s,Sink& sink,std::string& error) {
 AdvanceResult result;
 while(!s.Position().finished) if(!s.Advance({},sink,nullptr,nullptr,result,error))return false;
 return true;
}
void ContinuousInjection()
{
	std::string error;
	SolverDescription description;
	const V parameters = V::MapValue({
		{"frames", V::Unsigned(5)}, {"frame_rate", V::Float(32)},
		{"substeps", V::Unsigned(1)}, {"parcel_count", V::Unsigned(0)},
		{"substance", V::String("char_ember")}, {"emission_rate", V::Float(48)},
		{"producer_tag", V::Unsigned(15)}, {"radius", V::Float(0.001)}});
	auto solver = New(parameters, description, error);
	Sink sink;
	AdvanceResult result;
	AdvanceRequest request;
	request.mode = AdvanceRequest::Mode::MacroStep;
	request.macroEnd = 1.0 / 8;
	StopInside interrupt;
	bool ok = solver && solver->Start(error)
		&& solver->Advance(request, sink, nullptr, &interrupt, result, error)
		&& result.status == AdvanceResult::Status::Stopped;
	Check(ok, "mid-injection stop accepted at an exact event boundary " + error);
	if (!ok) return;
	Bytes checkpoint;
	auto resume = New(Changed(parameters, "workers", V::Unsigned(4)), description, error);
	auto wrong = New(Changed(parameters, "emission_rate", V::Float(49)), description, error);
	Sink resumed = sink;
	ok = solver->Checkpoint(checkpoint, error) && resume && resume->Restore(checkpoint, error)
		&& solver->Advance(request, sink, nullptr, nullptr, result, error)
		&& resume->Advance(request, resumed, nullptr, nullptr, result, error);
	Check(ok && sink.frames == resumed.frames, "fractional emission phase and stable IDs replay across workers " + error);
	Check(wrong && !wrong->Restore(checkpoint, error), "emission rate participates in parcel configuration identity");
	if (!ok) return;
	double condensedMomentum = 0, depositedMomentum = 0;
	for (int i = 0; i <= 4; ++i) {
		PointsFrame points;
		GridFrame grid;
		ok = DecodePoints(sink.frames[{i, "parcels"}], 1u<<20, points, error)
			&& DecodeGrid(sink.frames[{i, "continuum_sources"}], 1u<<20, grid, error)
			&& points.Count() == std::size_t(3*i/2);
		for (std::size_t p = 0; ok && p < points.Count(); ++p) {
			ok = points.ids[p] == (p<<8 | 15);
			if (i == 4) condensedMomentum += F32(points.velocities[3*p+2]);
		}
		if (ok && i != 0 && i % 2 == 0) ok = points.positions.back() == 0 && points.velocities.back() == 0;
		for (const auto& c : grid.channels) if (c.name == "momentum_rate_z" && !c.blocks.empty())
			depositedMomentum += F32(c.blocks[0].values[0]) / 32;
		if (!ok) break;
	}
	Check(ok, "zero initial population emits at n/rate including exact frame boundaries, ordered by stable ID");
	const double mass = (4.0/3) * std::acos(-1.0) * 1350 * 1e-9;
	const double expected = -9.80665 * mass * (5+4+3+2+1) / 48;
	Check(ok && std::fabs(mass*condensedMomentum + depositedMomentum - expected) < 1e-6*std::fabs(expected),
		"newborn parcels receive gravity only over the post-injection interval");
	MeshInput input;
	auto mesh = CreateSolver(ParcelSolverId, error);
	Sink meshSink;
	PointsFrame last;
	ok = mesh && mesh->Configure(Changed(parameters,"emitter_input",V::String("emitter")), input, description, error)
		&& mesh->Start(error) && Finish(*mesh, meshSink, error)
		&& DecodePoints(meshSink.frames[{4,"parcels"}], 1u<<20, last, error);
	Check(ok && last.Count() == 6 && F32(last.positions.back()) == 1 && last.positions[0] != last.positions[3],
		"continuous mesh births use the configured triangle and per-ID draws " + error);
	Check(!New(Changed(parameters, "emission_rate", V::Float(-1)), description, error),
		"negative emission rate refused");
	Check(!New(Changed(Changed(parameters, "frames", V::Unsigned(1000000)),
		"emission_rate", V::Float(1000000)), description, error), "unaffordable birth inventory refused before Start");
	// The cache timestamp is i*(1/fps), while a naive n/rate can be one
	// representable tick later (frame 5 at 24 fps and frame 23 at 30 fps).
	for (const double fps : {24.,30.}) {
		const auto timed=Changed(Changed(Changed(parameters,"frames",V::Unsigned(33)),
			"frame_rate",V::Float(fps)),"emission_rate",V::Float(2*fps));
		auto aligned=New(timed,description,error);
		Sink series;
		ok=aligned && aligned->Start(error) && Finish(*aligned,series,error);
		for (int i=1; ok && i<33; ++i) {
			PointsFrame p;
			ok=DecodePoints(series.frames[{i,"parcels"}],1u<<20,p,error)
				&& p.Count()==std::size_t(2*i) && p.positions.back()==0 && p.velocities.back()==0;
		}
		Check(ok,"coincident births occur on the exact cache boundary at "+std::to_string(fps)+" fps");
	}
	// At 24 fps, 21 / 11.2 is one ULP later than frame 45 despite the
	// exact decimal schedule. Distinguish both neighboring binary64 rates.
	for (double rate : {std::nextafter(11.2,0.),11.2,std::nextafter(11.2,12.)}) {
		const auto timed=Changed(Changed(Changed(parameters,"frames",V::Unsigned(46)),
			"frame_rate",V::Float(24)),"emission_rate",V::Float(rate));
		auto aligned=New(timed,description,error);
		Sink series;
		PointsFrame p;
		ok=aligned && aligned->Start(error) && Finish(*aligned,series,error)
			&& DecodePoints(series.frames[{45,"parcels"}],1u<<20,p,error);
		const auto count=rate<11.2?20u:21u;
		Check(ok && p.Count()==count && (rate==11.2?p.velocities.back()==0:F32(p.velocities.back())<0),
			std::string("24 fps frame 45 and 11.2 Hz ")+(rate<11.2?"predecessor":rate>11.2?"successor":"coincidence")
			+" count="+std::to_string(p.Count())+" "+(ok?"":error));
	}
	// Both schedules put birth 3 exactly on the indicated cache frame.
	// At 24 fps, multiplying the predecessor by 5 still rounds to 72.
	// At 20.1 fps, multiplying fps by 3 rounds to the successor of 60.3.
	// The successor can also produce the same binary timestamp as the
	// output, but has already experienced gravity at publication.
	auto thirdBirth = [&](double fps, int frame, double exactRate) {
		for (double rate : {std::nextafter(exactRate, 0.), exactRate, std::nextafter(exactRate, 100.)}) {
			const auto timed = Changed(Changed(Changed(parameters, "frames", V::Unsigned(frame+1)),
				"frame_rate", V::Float(fps)), "emission_rate", V::Float(rate));
			auto aligned = New(timed, description, error);
			Sink series;
			PointsFrame p;
			const bool decoded = aligned && aligned->Start(error) && Finish(*aligned, series, error)
				&& DecodePoints(series.frames[{frame, "parcels"}], 1u<<20, p, error);
			const auto expected = rate < exactRate ? 2u : 3u;
			Check(decoded && p.Count() == expected
				&& (rate == exactRate ? p.velocities.back() == 0 : F32(p.velocities.back()) < 0),
				std::to_string(fps) + " fps frame " + std::to_string(frame) + " and "
				+ std::to_string(exactRate) + " Hz "
				+ (rate < exactRate ? "predecessor" : rate > exactRate ? "successor" : "coincidence")
				+ " count=" + std::to_string(p.Count()) + " " + (decoded ? "" : error));
		}
	};
	thirdBirth(24., 5, 14.4);
	thirdBirth(20.1, 1, 60.3);
	// Keyed-only-when-set emission_start / emission_end window.
	{
		SolverDescription d0, d1, dBad;
		const auto base = Changed(Changed(Changed(parameters, "frames", V::Unsigned(9)),
			"frame_rate", V::Float(8)), "emission_rate", V::Float(16));
		const auto windowed = Changed(Changed(Changed(base, "parcel_count", V::Unsigned(0)),
			"emission_start", V::Float(0.25)), "emission_end", V::Float(0.50));
		const auto badWindow = Changed(windowed, "emission_end", V::Float(0.10));
		auto s0 = New(base, d0, error);
		auto s1 = New(windowed, d1, error);
		auto sBad = New(badWindow, dBad, error);
		Check(s0 && s1 && !sBad, "emission_start/emission_end validates end >= start");
		Check(d0.effectiveParameters.Find("emission_start") == nullptr &&
			d0.effectiveParameters.Find("emission_end") == nullptr &&
			d1.effectiveParameters.Find("emission_start") != nullptr &&
			d1.effectiveParameters.Find("emission_end") != nullptr,
			"emission_start/emission_end are keyed only when > 0");
		Sink winSink;
		PointsFrame f2, f4, f8;
		const bool ok = s1 && s1->Start(error) && Finish(*s1, winSink, error) &&
			DecodePoints(winSink.frames[{2, "parcels"}], 1u << 20, f2, error) &&
			DecodePoints(winSink.frames[{4, "parcels"}], 1u << 20, f4, error) &&
			DecodePoints(winSink.frames[{8, "parcels"}], 1u << 20, f8, error);
		Check(ok && f2.Count() == 0 && f4.Count() == 4 && f8.Count() == 4,
			"emission_start=0.25 emission_end=0.50 at 16 Hz emits 0 before 0.25 s, 4 in (0.25,0.50], 0 after");
	}
}
void PreviewFuelRouting()
{
	std::string e;
	SolverDescription d;
	const V parameters = V::MapValue({
		{"frames", V::Unsigned(2)}, {"frame_rate", V::Float(32)}, {"substeps", V::Unsigned(1)},
		{"substance", V::String("heptane")}, {"temperature", V::Float(325)},
		{"ambient_temperature", V::Float(500)}, {"head_floor", V::Float(250)},
		{"radius", V::Float(1e-4)}, {"multiplicity", V::Float(1e10)},
		{"target_species", V::String("C3H8")}});
	auto solver = New(parameters,d,e);
	Sink sink;
	bool ok = solver && solver->Start(e) && Finish(*solver,sink,e);
	Check(ok, "preview heptane source can solve directly against propane vapor " + e);
	if (!ok) return;
	const auto from = Parcels::ContinuumSourcesPort();
	const auto to = Parcels::ContinuumSourcesPort(false);
	PortAdapterContext context{&from,&to,&d.cache,nullptr};
	const auto route = V::MapValue({{"source_species",V::String("C7H16,n-heptane")},{"target_species",V::String("C3H8")}});
	Check(RegisterBuiltinPortAdapters(e), "species router available");
	auto adapter = CreatePortAdapter("species_source_router",route,context,e);
	std::shared_ptr<const Bytes> delivered;
	const auto& raw = sink.frames[{1,"continuum_sources"}];
	ok = adapter && adapter->Fidelity()=="preview" && adapter->Scope().find("preview_only")!=std::string::npos
		&& adapter->Convert(from,to,raw,{},delivered,e) && delivered && *delivered==raw;
	Check(ok, "verified target-anchored source reaches only preview coupling " + e);
	GridFrame frame;
	Parcels::SubstanceRecord target,source;
	ok = ok && DecodeGrid(*delivered,1u<<20,frame,e) && Parcels::FindSubstance("propane",target,e)
		&& Parcels::FindSubstance("heptane",source,e);
	double mass=0,enthalpy=0;
	for (const auto& c : frame.channels) {
		const double integral = F32(c.blocks.empty()?c.background[0]:c.blocks[0].values[0]) / 32;
		if (c.name=="mass_rate_fuel") mass=integral;
		if (c.name=="enthalpy_rate") enthalpy=integral;
	}
	// A dense sub-boiling spray consumes all Stage 2B headroom. Only the
	// Eulerian target reference closes the anchored cell-energy equation.
	const double budget=0.45*1.1766*1006*(500-250);
	const double targetSpent=mass*target.VaporEnthalpy(250)-enthalpy;
	const double nativeSpent=mass*source.VaporEnthalpy(250)-enthalpy;
	Check(ok && mass>0 && std::abs(targetSpent-budget)<1e-6*budget && std::abs(nativeSpent-budget)>1e-3*budget,
		"preview enthalpy and thermal limiter close against target propane, not native heptane "
		+std::to_string(targetSpent)+" native "+std::to_string(nativeSpent)+" expected "+std::to_string(budget));
	Check(!CreatePortAdapter("species_source_router",Changed(route,"target_species",V::String("CH4")),context,e)
		&& !CreatePortAdapter("species_source_router",Changed(route,"source_species",V::String("C3H8")),context,e),
		"router rejects false target or a forged exact-species claim");
	SolverDescription ignored;
	Check(!New(Changed(parameters,"target_species",V::String("H2O")),ignored,e),
		"no surrogate mapping between water and fuel");
	Check(bool(New(Changed(parameters,"target_species",V::String("CH4")),ignored,e)),
		"preview also supports Eulerian methane");
}
// Unit-cell indices (-2,3,2) and (-1,3,2) map to world (0,0,0)
// and (0,1,0). Rotation, reflection, shear and nonuniform scale have
// det=-3. One parcel at y=.25 must gather 450 K and scatter 3:1.
const std::array<std::int32_t,3> kMediumOrigin{{-2,3,2}};
const std::array<double,16> kMediumTransform{{0,2,0,-6, 1,.5,0,.5, 0,0,1.5,-3, 0,0,0,1}};
// The 128-cubed medium is rotated a quarter turn about z and sheared, with a
// centred index origin, so the large path runs the affine remap too.
const std::array<std::int32_t,3> kLargeOrigin{{-64,-64,-64}};
const std::array<double,16> kLargeTransform{{0,1,0,0, -1,0,0,0, 0,.25,1,0, 0,0,0,1}};
struct AffineMedium : MediumExchange {
	std::map<double,Bytes> offers;
	bool Configure(bool large,std::string& e)
	{
		GridFrame frame;
		const auto budget=SimulationGridCodecBudget();
		if (!DecodeGrid(*payload,budget,frame,e)) return false;
		for (auto& c : frame.channels) {
			if (large) {
				c.dimensions={{128,128,128}};
				c.indexToWorld=kLargeTransform;
				c.origin=kLargeOrigin;
				continue;
			}
			c.indexToWorld=kMediumTransform;
			c.origin=kMediumOrigin;
			c.dimensions={{2,1,1}};
			if (c.name=="T") {
				c.background[0]=Bits(400);
				GridBlock b;
				b.origin={{-1,3,2}};
				b.dimensions={{1,1,1}};
				b.constant=true;
				b.active={1};
				b.values={Bits(600)};
				c.blocks={b};
			}
		}
		return EncodeGrid(frame,budget,*payload,e);
	}
	bool Offer(const std::string&,double t,std::shared_ptr<const Bytes> value,std::string&) override
	{
		offers[t]=*value;
		return true;
	}
};

double Voxel(const GridChannel& c,std::array<int,3> at)
{
	for (const auto& b : c.blocks) {
		std::array<std::size_t,3> d{};
		for (unsigned k=0; k<3; ++k) d[k]=static_cast<std::size_t>(at[k]-b.origin[k]);
		if (d[0]>=b.dimensions[0] || d[1]>=b.dimensions[1] || d[2]>=b.dimensions[2]) continue;
		const auto q=b.constant?0:d[0]+b.dimensions[0]*(d[1]+b.dimensions[1]*d[2]);
		if (b.active[q/8] & (1u<<(q%8))) return F32(b.values[q]);
	}
	return F32(c.background[0]);
}

// Integral and centroid of a sparse source channel, in world units.  An
// index-to-world map applied in the wrong order moves the centroid.
struct GridMoments { double total=0; std::array<double,3> centroid{}; bool scalar=true; };
GridMoments Moments(const GridChannel& c)
{
	const auto& m=c.indexToWorld;
	const double volume=std::fabs(m[0]*(m[5]*m[10]-m[6]*m[9])-m[1]*(m[4]*m[10]-m[6]*m[8])
		+m[2]*(m[4]*m[9]-m[5]*m[8]));
	GridMoments s;
	s.scalar=c.components==1 && F32(c.background[0])==0;
	std::array<double,3> moment{};
	for (const auto& b : c.blocks)
		for (std::uint32_t k=0; k<b.dimensions[2]; ++k)
			for (std::uint32_t j=0; j<b.dimensions[1]; ++j)
				for (std::uint32_t i=0; i<b.dimensions[0]; ++i) {
					const std::size_t cell=i+b.dimensions[0]*(j+static_cast<std::size_t>(b.dimensions[1])*k);
					const std::size_t q=b.constant?0:cell;
					if (!(b.active[q/8] & (1u<<(q%8)))) continue;
					const double v=F32(b.values[q])*volume;
					const double at[3]={double(b.origin[0]+int(i)),double(b.origin[1]+int(j)),double(b.origin[2]+int(k))};
					s.total+=v;
					for (unsigned a=0; a<3; ++a)
						moment[a]+=v*(m[4*a]*at[0]+m[4*a+1]*at[1]+m[4*a+2]*at[2]+m[4*a+3]);
				}
	for (unsigned a=0; a<3; ++a) s.centroid[a]=s.total!=0?moment[a]/s.total:0;
	return s;
}
// Every channel of the live affine offer integrates, with its first moment,
// to the cached source on the parcel lattice.
bool SameMoments(const GridFrame& live,const GridFrame& cache,double tolerance,std::string& why)
{
	if (live.channels.size()!=cache.channels.size()) { why="channel count"; return false; }
	bool any=false;
	for (std::size_t c=0; c<live.channels.size(); ++c) {
		const auto a=Moments(live.channels[c]), b=Moments(cache.channels[c]);
		if (!a.scalar || !b.scalar) { why=live.channels[c].name+" is not a scalar source"; return false; }
		const double scale=std::max(std::fabs(a.total),1e-300);
		double centroid=0;
		for (unsigned k=0; k<3; ++k) centroid=std::max(centroid,std::fabs(a.centroid[k]-b.centroid[k]));
		if (std::fabs(a.total-b.total)>1e-6*scale || (a.total!=0 && centroid>tolerance)) {
			why=live.channels[c].name+" live "+std::to_string(a.total)+" cache "+std::to_string(b.total)
				+" centroid difference "+std::to_string(centroid);
			return false;
		}
		any=any || a.total!=0;
	}
	if (!any) why="every channel is empty";
	return any;
}

V GridParameters(double y)
{
	return V::MapValue({{"frames",V::Unsigned(3)},{"frame_rate",V::Float(32)},
		{"substeps",V::Unsigned(1)},{"cell_width",V::Float(2)},
		{"position",V::ArrayValue({V::Float(0),V::Float(y),V::Float(0)})}});
}
void AffineCoupling(double y)
{
	std::string e;
	SolverDescription d;
	AdvanceRequest step;
	step.mode=AdvanceRequest::Mode::MacroStep;
	step.macroEnd=1.0/32;
	AdvanceResult result;
	Sink sink;
	AffineMedium medium;
	auto solver=New(GridParameters(y),d,e);
	bool ok=medium.Configure(false,e) && solver && solver->Start(e)
		&& solver->Advance(step,sink,&medium,nullptr,result,e);
	Check(ok,"affine medium accepted with shifted index origin and signed determinant "+e);
	if (!ok) return;
	GridFrame offered,cached;
	ok=DecodeGrid(medium.offers[step.macroEnd],1u<<20,offered,e)
		&& DecodeGrid(sink.frames[{1,"continuum_sources"}],1u<<20,cached,e);
	const double w=std::clamp(y,0.0,1.0);
	bool evaporation=false;
	for (std::size_t i=0; ok && i<offered.channels.size(); ++i) {
		const auto& c=offered.channels[i];
		const auto& local=cached.channels[i];
		const double a=Voxel(c,{{-2,3,2}}), b=Voxel(c,{{-1,3,2}});
		const double integral=8*Voxel(local,{{0,0,0}});
		ok=c.origin==kMediumOrigin && c.indexToWorld==kMediumTransform
			&& c.dimensions==std::array<std::uint32_t,3>{{2,1,1}}
			&& local.dimensions==std::array<std::uint32_t,3>{{1,1,1}}
			&& local.indexToWorld[0]==2 && std::abs(3*(a+b)-integral)<=2e-7*std::abs(integral)
			&& std::abs(b-w*(a+b))<=2e-7*std::abs(a+b);
		if (c.name=="mass_rate_h2o" && integral>0) evaporation=true;
	}
	Check(ok && evaporation,"all live vs cached channel integrals and clamped CIC weights agree");
	MediumExchange uniform(400+200*w);
	Sink expected;
	auto reference=New(GridParameters(y),d,e);
	ok=reference && reference->Start(e) && reference->Advance(step,expected,&uniform,nullptr,result,e);
	PointsFrame a,b;
	ok=ok && DecodePoints(sink.frames[{1,"parcels"}],1u<<20,a,e)
		&& DecodePoints(expected.frames[{1,"parcels"}],1u<<20,b,e)
		&& a.Count()==1 && b.Count()==1 && a.radii==b.radii;
	Check(ok,"droplet thermal endpoint matches independent uniform-temperature gather");
	Bytes state;
	auto resumed=New(GridParameters(y),d,e);
	Sink replay;
	AffineMedium other;
	ok=solver->Checkpoint(state,e) && resumed && resumed->Restore(state,e) && other.Configure(false,e);
	step.macroEnd=2.0/32;
	ok=ok && solver->Advance(step,sink,&medium,nullptr,result,e)
		&& resumed->Advance(step,replay,&other,nullptr,result,e);
	Check(ok && medium.offers[step.macroEnd]==other.offers[step.macroEnd]
		&& sink.frames[{2,"parcels"}]==replay.frames[{2,"parcels"}],
		"affine coupled checkpoint preserves physical domain and accepted source bytes "+e);
}

void LargeCoupledGrid()
{
	std::string e;
	SolverDescription d;
	V params=Changed(GridParameters(0),"cell_width",V::Float(1));
	for (auto axis : {"grid_nx","grid_ny","grid_nz"}) params=Changed(params,axis,V::Unsigned(128));
	auto solver=New(params,d,e);
	Sink sink;
	AdvanceResult result;
	AdvanceRequest step;
	step.mode=AdvanceRequest::Mode::MacroStep;
	step.macroEnd=1.0/32;
	AffineMedium medium;
	bool ok=solver && d.capabilities.backend=="cpu" && d.capabilities.memoryEstimate>=128*128*128*512ULL
		&& medium.Configure(true,e) && solver->Start(e) && solver->Advance(step,sink,&medium,nullptr,result,e);
	GridFrame frame;
	ok=ok && DecodeGrid(medium.offers[step.macroEnd],SimulationGridCodecBudget(),frame,e)
		&& frame.channels.size()==9 && frame.channels[2].dimensions==std::array<std::uint32_t,3>{{128,128,128}}
		&& Voxel(frame.channels[2],{{0,0,0}})>0;
	Check(ok,"128 cubed CPU coupled medium returns nonzero vapor in the 128 cubed offer "+e);
	GridFrame cache;
	std::string why;
	ok=ok && DecodeGrid(sink.frames[{1,"continuum_sources"}],SimulationGridCodecBudget(),cache,e)
		&& frame.channels[2].indexToWorld==kLargeTransform && frame.channels[2].origin==kLargeOrigin
		&& SameMoments(frame,cache,1e-5,why);
	Check(ok,"128 cubed rotated, sheared medium conserves every source integral and centroid "+e+why);
	auto wide=New(Changed(GridParameters(0),"grid_nx",V::Unsigned(513)),d,e);
	Check(bool(wide),"memory admission permits a thin domain wider than 256 cells "+e);
	for (auto axis : {"grid_nx","grid_ny","grid_nz"}) params=Changed(params,axis,V::Unsigned(512));
	Check(!New(params,d,e) && e.find("memory")!=std::string::npos,"unaffordable grid rejected by memory before allocation");
}
class AffineFeedback final : public ISimulationSolver {
public:
	bool Configure(const V&,const ISceneInputs&,SolverDescription& d,std::string& e) override
	{
		d={};
		d.solverId="test.feedback.affine";
		d.version="1";
		d.effectiveParameters=V::MapValue({});
		d.cache.count=6;
		d.cache.interval=1.0/32;
		d.cache.outputs={{"state","grid.v1",{{"water","kg","f32"}}}};
		d.ports={Parcels::MediumStatePort(true),Parcels::ContinuumSourcesPort(false)};
		d.capabilities.externalMacroStep=d.capabilities.rollback=d.capabilities.resumable=true;
		d.capabilities.deterministic=d.capabilities.threadCountInvariant=true;
		return medium.Configure(false,e);
	}
	bool Start(std::string&) override { state={};return true; }
	bool Advance(const AdvanceRequest& request,IFrameSink&,IPortExchange* ports,IProgress*,
		AdvanceResult& result,std::string& e) override
	{
		if (!ports->Offer("medium_state",request.macroEnd,medium.payload,e)) return false;
		const auto dt=request.macroEnd-state.time;
		if (dt>0) {
			std::shared_ptr<const Bytes> sources;
			GridFrame frame;
			if (ports->Accept("continuum_sources",state.time,sources,e)!=PortStatus::Ready ||
				!sources || !DecodeGrid(*sources,1u<<20,frame,e)) return false;
			const auto& c=frame.channels[2];
			if (c.origin!=kMediumOrigin || c.indexToWorld!=kMediumTransform) {
				e="consumer received sources on the parcel lattice";
				return false;
			}
			state.dose[2]+=dt*3*(Voxel(c,{{-2,3,2}})+Voxel(c,{{-1,3,2}}));
		}
		state.time=request.macroEnd;
		++state.next;
		result.position=Position();
		return true;
	}
	SolverPosition Position() const override { return {state.time,state.next,state.next>=6}; }
	void RequestStop() override {}
	bool Checkpoint(Bytes& b,std::string& e) override
	{
		return RISECBOR64::Encode(V::ArrayValue({V::Float(state.time),V::Signed(state.next),V::Float(state.dose[2])}),b,&e);
	}
	bool Restore(const Bytes& b,std::string& e) override
	{
		V v;
		if (!RISECBOR64::DecodeCanonical(b,v,&e) || v.GetType()!=V::Array || v.GetArray().size()!=3) return false;
		state.time=v.GetArray()[0].GetFloat();
		state.next=static_cast<std::int64_t>(v.GetArray()[1].GetIntegerArgument());
		state.dose[2]=v.GetArray()[2].GetFloat();
		return true;
	}
	bool SaveState(std::shared_ptr<const SolverStateToken>& t,std::string&) override
	{ t=std::make_shared<ContinuumToken>(state); return true; }
	bool RestoreState(const SolverStateToken& t,std::string&) override
	{ state=dynamic_cast<const ContinuumToken&>(t); return true; }
	AffineMedium medium;
	ContinuumToken state;
};
// Independent of AffineMedium: a 3-cubed medium under a general affine map
// (rotation, shear, nonuniform scale, offset origin) with the parcel off the
// cell lattice.  Live and cached sources must agree in integral and centroid,
// the medium centroid must sit on the parcel, and mass and energy must close.
struct GeneralAffineMedium : IPortExchange {
	static constexpr std::array<std::int32_t,3> origin{{-1,2,0}};
	static constexpr std::array<double,16> transform{{.3,.1,0,.1, 0,-.25,.05,.2, .02,0,.4,-.1, 0,0,0,1}};
	std::shared_ptr<Bytes> payload=std::make_shared<Bytes>();
	std::map<double,Bytes> offers;
	GeneralAffineMedium()
	{
		GridFrame f;
		for (const auto& pc : Parcels::MediumStatePort().channels) {
			GridChannel ch;
			ch.name=pc.name; ch.units=pc.units; ch.components=pc.components;
			ch.dimensions={{3,3,3}}; ch.origin=origin; ch.indexToWorld=transform;
			double value=0;
			if (ch.name=="T") value=450; else if (ch.name=="W_g") value=28.97;
			else if (ch.name=="k_g") value=.02624; else if (ch.name=="mu_g") value=1.846e-5;
			else if (ch.name=="rho_g") value=1.1766;
			ch.background[0]=Bits(value);
			f.channels.push_back(ch);
		}
		std::string e;
		EncodeGrid(f,std::size_t(1)<<20,*payload,e);
	}
	bool Offer(const std::string& n,double t,std::shared_ptr<const Bytes> v,std::string&) override
	{
		if (n=="continuum_sources") offers[t]=*v;
		return true;
	}
	PortStatus Accept(const std::string&,double,std::shared_ptr<const Bytes>& v,std::string&) override
	{
		v=payload;
		return PortStatus::Ready;
	}
};
double ParcelMass(const Bytes& b)
{
	PointsFrame p;
	std::string e;
	if (!DecodePoints(b,1u<<20,p,e)) return -1;
	const PointAttribute *m=nullptr,*n=nullptr;
	for (const auto& a : p.attributes) {
		if (a.name=="mass") m=&a;
		if (a.name=="multiplicity") n=&a;
	}
	if (!m || !n) return -1;
	double s=0;
	for (std::size_t i=0; i<p.Count(); ++i) s+=F32(m->values[i])*F32(n->values[i]);
	return s;
}
void GeneralAffineConservation()
{
	using M=GeneralAffineMedium;
	const auto& t=M::transform;
	const double at[3]={.3,3.4,1.2};
	std::array<double,3> position{};
	for (unsigned a=0; a<3; ++a) position[a]=t[4*a]*at[0]+t[4*a+1]*at[1]+t[4*a+2]*at[2]+t[4*a+3];
	std::string e;
	SolverDescription d;
	const V params=V::MapValue({{"frames",V::Unsigned(3)},{"frame_rate",V::Float(32)},{"substeps",V::Unsigned(4)},
		{"parcel_count",V::Unsigned(4)},{"multiplicity",V::Float(1000)},{"radius",V::Float(5e-6)},
		{"temperature",V::Float(300)},{"cell_width",V::Float(.25)},
		{"grid_nx",V::Unsigned(8)},{"grid_ny",V::Unsigned(8)},{"grid_nz",V::Unsigned(8)},
		{"grid_origin",V::ArrayValue({V::Float(-.5),V::Float(-1.3),V::Float(-.6)})},
		{"position",V::ArrayValue({V::Float(position[0]),V::Float(position[1]),V::Float(position[2])})},
		{"velocity",V::ArrayValue({V::Float(1),V::Float(.5),V::Float(0)})}});
	auto s=New(params,d,e);
	M medium;
	Sink sink;
	AdvanceResult r;
	AdvanceRequest step;
	step.mode=AdvanceRequest::Mode::MacroStep;
	step.macroEnd=1.0/32;
	bool ok=s && s->Start(e) && s->Advance(step,sink,&medium,nullptr,r,e);
	GridFrame live,cache;
	ok=ok && DecodeGrid(medium.offers[step.macroEnd],1u<<24,live,e)
		&& DecodeGrid(sink.frames[{1,"continuum_sources"}],1u<<24,cache,e);
	std::string why;
	Check(ok && SameMoments(live,cache,1e-5,why),
		"general affine medium: every source integral and centroid matches the cache "+e+why);
	if (!ok) return;
	double mass=0,enthalpy=0,radiated=0;
	bool centred=true;
	for (const auto& c : live.channels) {
		const auto m=Moments(c);
		if (m.total!=0 && c.name!="momentum_rate_z")
			for (unsigned a=0; a<3; ++a) centred=centred && std::fabs(m.centroid[a]-position[a])<1e-3;
		if (c.name=="mass_rate_h2o") mass=m.total*step.macroEnd;
		if (c.name=="enthalpy_rate") enthalpy=m.total*step.macroEnd;
		if (c.name=="spray_rad_net_rate") radiated=m.total*step.macroEnd;
	}
	Check(centred,"general affine medium: source centroids sit on the parcel");
	const double m0=ParcelMass(sink.frames[{0,"parcels"}]), m1=ParcelMass(sink.frames[{1,"parcels"}]);
	Check(m0>0 && m0-m1>0 && std::fabs((m0-m1)-mass)<=1e-5*m0,"general affine medium: parcel mass loss equals the medium source");
	Parcels::SubstanceRecord water;
	Check(Parcels::FindSubstance("water",water,e) && m1==0
		&& std::fabs(m0*water.CondensedEnthalpy(300)-(enthalpy-radiated))<=1e-6*std::fabs(enthalpy),
		"general affine medium: evaporated parcel enthalpy equals gas enthalpy plus net radiation");
}
void AffineGroup(bool jacobi)
{
	std::string e;
	SimulationGroup g;
	auto receiver=std::make_unique<AffineFeedback>();
	auto* gas=receiver.get();
	GroupPolicy policy;
	policy.order=jacobi?ExchangeOrder::Jacobi:ExchangeOrder::GaussSeidel;
	auto params=Changed(Changed(GridParameters(.25),"frames",V::Unsigned(2)),"radius",V::Float(1e-6));
	bool ok=g.AddMember("spray",CreateSolver(ParcelSolverId,e),params,e)
		&& g.AddMember("gas",std::move(receiver),V::MapValue({}),e)
		&& g.Connect({"gas","medium_state","spray","medium_state"},e)
		&& g.Connect({"spray","continuum_sources","gas","continuum_sources"},e)
		&& g.Configure(policy,EmptySceneInputs(),e) && g.Start(e)
		&& g.StepMacro(e) && g.StepMacro(e) && g.StepMacro(e);
	const double mass=(4.0/3)*std::acos(-1.0)*1000*1e-18;
	Check(ok && std::abs(gas->state.dose[2]-mass)<=2e-7*mass,
		std::string(jacobi?"Jacobi":"Gauss-Seidel")+" medium receives full dose on its own affine grid "+e);
}
}
int main(){
 std::string error;
 Check(RegisterParcelSolver(error) && RegisterParcelSolver(error),"factory registration is idempotent: "+error);
 Check(RegisterParcelParameterSchema(error) && RegisterParcelParameterSchema(error),"schema registration is idempotent: "+error);
 for (const char* name : {"water", "propane", "heptane"}) DefaultEvaporation(name);
 DefaultEvaporation("water", true);
 for (double fps : {30., 32.}) {
     for (bool implicit : {false, true}) {
         for (bool fresh : {false, true}) SustainedGroupEvaporation(fps, implicit, fresh);
     }
 }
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
	{
		SolverDescription description;
		auto constrained = New(Params(), description, error);
		auto& physical = FireRunHostMemory::Overrides().physicalBytes;
		const auto original = physical.exchange(128);
		const bool refused = constrained && !constrained->Restore(checkpoint, error);
		physical.store(original);
		Check(refused && constrained->Restore(checkpoint, error), "parcel checkpoint respects the current host codec budget");
	}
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

 // Exact source timing around the group's dyadic clock, including an output boundary within a macro.
 auto thirty=New(Changed(Params(),"frame_rate",V::Float(30)),rd,error);Sink thirtySink;Offers thirtyOffers;
 bool thirtyOK=thirty && thirty->Start(error);
 if(thirtyOK)for(unsigned i=1;i<=2;++i){AdvanceRequest q;q.mode=AdvanceRequest::Mode::MacroStep;q.macroEnd=std::round((double(i)/30)*4194304)/4194304;
  thirtyOK=thirty->Advance(q,thirtySink,&thirtyOffers,nullptr,result,error) && thirtyOffers.lastTime==q.macroEnd;if(!thirtyOK)break;}
 Check(thirtyOK,"30fps quantized macro endpoints publish sources at actual macro end: "+error);
 auto mid=New(Changed(Params(),"ambient_temperature",V::Float(450)),rd,error);Sink midSink;StopInside inside;
 AdvanceRequest macro;macro.mode=AdvanceRequest::Mode::MacroStep;macro.macroEnd=0.0625;
 bool midOK=mid && mid->Start(error) && mid->Advance(macro,midSink,nullptr,&inside,result,error) && result.status==AdvanceResult::Status::Stopped && mid->Position().time>0 && mid->Position().time<macro.macroEnd;
 Check(midOK,"progress stop lands inside a held macro interval: "+error);
 if(midOK){MemoryCheckpointSink checkpointStream;midOK=mid->CheckpointTo(checkpointStream,error);auto resumed=New(Changed(Params(),"ambient_temperature",V::Float(450)),rd,error);MemoryCheckpointSource checkpointSource(checkpointStream.bytes);
  midOK=midOK && resumed && resumed->RestoreFrom(checkpointSource,error);Sink midA,midB;
  midOK=midOK && mid->Advance(macro,midA,nullptr,nullptr,result,error) && resumed->Advance(macro,midB,nullptr,nullptr,result,error) && midA.frames==midB.frames;
  Check(midOK,"mid-macro streamed restore preserves held shadow and integrated dose bits: "+error);}
 // A malformed time record is rejected before exposing started state.
 V corrupted;Bytes badState;RISECBOR64::DecodeCanonical(checkpoint,corrupted);RISECBOR64::Encode(Changed(corrupted,"time",V::Float(-1)),badState);
 auto malformed=New(Params(),rd,error);Check(malformed && !malformed->Restore(badState,error) && !malformed->Advance({},sink,nullptr,nullptr,result,error),"malformed checkpoint time leaves solver unstarted");
 MeshInput input;SolverDescription emittedDesc;auto emitted=CreateSolver(ParcelSolverId,error);
 const V emittedParams=Changed(Params(),"emitter_input",V::String("emitter"));
 bool emitterOK=emitted && emitted->Configure(emittedParams,input,emittedDesc,error) && emitted->Start(error);Sink emittedSink;
 if(emitterOK)emitterOK=emitted->Advance({},emittedSink,nullptr,nullptr,result,error);
 Check(emitterOK,"scene mesh emitter configures and publishes initial surface samples: "+error);
 if(emitterOK){PointsFrame f;emitterOK=DecodePoints(emittedSink.frames[{0,"parcels"}],std::size_t(64)<<20,f,error);
  for(std::size_t i=0;emitterOK && i<f.Count();++i){const double x=F32(f.positions[3*i]),y=F32(f.positions[3*i+1]),z=F32(f.positions[3*i+2]);emitterOK=x>=0 && y>=0 && x+y<=2.000001 && z==1;}
  Check(emitterOK && emittedDesc.inputs==std::vector<std::string>{"emitter"},"emitter samples lie on the declared triangle and input is keyed");
  Bytes emittedState;emitted->Checkpoint(emittedState,error);input.identity=std::string(64,'b');auto changedInput=CreateSolver(ParcelSolverId,error);
  Check(changedInput && changedInput->Configure(emittedParams,input,rd,error) && !changedInput->Restore(emittedState,error),"checkpoint refuses changed emitter identity");}
 // Scene route exercises the actual registered parser and schema, without baking.
 IJobPriv* job=nullptr;bool parsed=RegisterBuiltinSolvers(error) && RISE_CreateJobPriv(&job) && job;
 if(parsed){auto doc=Cst::ParseToCst("RISE ASCII SCENE 7\ndispersed_parcels_simulation\n{\n name spray\n substance water\n frames 2\n parcel_count 1\n}\n");std::vector<std::string> diagnostics;
  parsed=Cst::DeriveToJob(doc,*job,&diagnostics)==1 && diagnostics.empty();job->release();}
 Check(parsed,"dispersed_parcels_simulation parses through the registered schema");

 // Publication conservation oracle: recover total condensed mass/enthalpy from points,
 // integrate the independently decoded source rates over the 1 m^3 cell.
 const V hotParams=Changed(Params(),"ambient_temperature",V::Float(450));auto hot=New(hotParams,rd,error);Sink hotSink;
 bool conservation=hot && hot->Start(error) && Finish(*hot,hotSink,error);double gasMass=0,gasEnergy=0,radiation=0;
 double initialMass=0,finalMass=0,initialEnergy=0,finalEnergy=0;
 if(conservation)for(unsigned frame=0;frame<4;++frame) {
  PointsFrame f;GridFrame sourcesFrame;conservation=DecodePoints(hotSink.frames[{frame,"parcels"}],std::size_t(64)<<20,f,error) && DecodeGrid(hotSink.frames[{frame,"continuum_sources"}],std::size_t(64)<<20,sourcesFrame,error);
  if(!conservation)break;
  const PointAttribute *m=nullptr,*n=nullptr,*t=nullptr;
  for(const auto& attr:f.attributes){if(attr.name=="mass")m=&attr;if(attr.name=="multiplicity")n=&attr;if(attr.name=="temperature")t=&attr;}
  if(!m || !n || !t){conservation=false;break;}
  double totalM=0,totalH=0;
  for(std::size_t i=0;i<f.Count();++i){const double mi=F32(m->values[i])*F32(n->values[i]);totalM+=mi;totalH+=mi*(-2438000+4180*(F32(t->values[i])-300));}
  if(frame==0){initialMass=totalM;initialEnergy=totalH;}if(frame==3){finalMass=totalM;finalEnergy=totalH;}
  if(frame>0)for(const auto& c:sourcesFrame.channels){const double value=c.blocks.empty()?F32(c.background[0]):F32(c.blocks[0].values[0]);
   if(c.name=="mass_rate_h2o")gasMass+=value/32;
   if(c.name=="enthalpy_rate")gasEnergy+=value/32;
   if(c.name=="spray_rad_net_rate")radiation+=value/32;
   if(c.name=="spray_kappa_abs" || c.name=="spray_rad_emit")conservation=conservation && value>=0;
  }
 }
 Check(conservation && gasMass>0 && std::fabs(finalMass+gasMass-initialMass)<=1e-6*initialMass,"published water mass plus integrated vapor sources conserves inventory");
 Check(conservation && std::fabs(finalEnergy-initialEnergy+gasEnergy-radiation)<=2e-6*std::fabs(initialEnergy),"published enthalpy plus gas/radiation source integrals closes First Law");
 Check(PrepareCacheDescription(rd,EmptySceneInputs(),"",error),"host accepts the parcel cache description and port metadata: "+error);
 // Inert solid effective radii preserve radiative cross-section (sqrt N), unlike liquid volume radii.
 auto ember=New(Changed(Params(1,"char_ember"),"temperature",V::Float(800)),rd,error);Sink emberSink;
 bool emberOK=ember && ember->Start(error) && ember->Advance({},emberSink,nullptr,nullptr,result,error);PointsFrame emberPoints;
 emberOK=emberOK && DecodePoints(emberSink.frames[{0,"parcels"}],std::size_t(64)<<20,emberPoints,error);
 Check(emberOK && emberPoints.radii.size()==3 && std::fabs(F32(emberPoints.radii[0])-std::sqrt(8.0)*1e-4)<2e-11,"char radius is sqrt multiplicity times physical radius");
 // Hot physics exercises the deterministic reduction, rather than only zero-dose states.
 auto hotThreaded=New(Changed(hotParams,"workers",V::Unsigned(4)),rd,error);Sink hotThreadedSink;
 Check(hotThreaded && hotThreaded->Start(error) && Finish(*hotThreaded,hotThreadedSink,error) && hotThreadedSink.frames==hotSink.frames,"hot evaporating one versus four workers is bit-identical: "+error);
 bool ratesOK=true;
 for(double rate:{24.,30.,60.,100.}) {
  const V timing=Changed(Changed(Changed(hotParams,"frame_rate",V::Float(rate)),"substeps",V::Unsigned(7)),"frames",V::Unsigned(6));
  auto timed=New(timing,rd,error);Sink timedSink;ratesOK=ratesOK && timed && timed->Start(error) && Finish(*timed,timedSink,error);
 }
 Check(ratesOK,"non-dyadic output intervals complete exact held macro steps: "+error);
 MediumExchange medium;auto coupled=New(Params(),rd,error);Sink coupledSink;StopInside couplingStop;
 bool coupledOK=coupled && coupled->Start(error) && coupled->Advance(macro,coupledSink,&medium,&couplingStop,result,error) && result.status==AdvanceResult::Status::Stopped;
 if(coupledOK)coupledOK=coupled->Advance(macro,coupledSink,&medium,nullptr,result,error) && medium.accepted==1;
 Check(coupledOK,"coupled medium is sampled only once through a stopped/resumed macro interval: "+error);
 for(double badVapor:{-0.01,1.01}) {
  MediumExchange invalid(450,badVapor);auto refuse=New(Params(),rd,error);Sink rejectSink;
  Check(refuse && refuse->Start(error) && !refuse->Advance(macro,rejectSink,&invalid,nullptr,result,error),"nonphysical coupled vapor fraction is refused");
 }
 // A valid grid with the wrong nine-channel schema must never be replayed as sources.
 GridFrame wrongSchema;DecodeGrid(offers.values["continuum_sources"],std::size_t(64)<<20,wrongSchema,error);wrongSchema.channels[0].units="K";
 Bytes wrongSources;EncodeGrid(wrongSchema,std::size_t(64)<<20,wrongSources,error);
 RISECBOR64::Encode(Changed(corrupted,"last_sources",V::BytesValue(wrongSources)),badState);
 auto wrongSourceRestore=New(Params(),rd,error);
 Check(wrongSourceRestore && !wrongSourceRestore->Restore(badState,error),"checkpoint refuses source channels with incompatible units");
 // G review: an empty accepted population must still emit valid empty points.
 auto emptyPopulation=New(Changed(Params(),"parcel_count",V::Unsigned(0)),rd,error);Sink emptySink;
 bool emptyOK=emptyPopulation && emptyPopulation->Start(error) && Finish(*emptyPopulation,emptySink,error);
 if(emptyOK){PointsFrame emptyPoints;emptyOK=DecodePoints(emptySink.frames[{3,"parcels"}],std::size_t(64)<<20,emptyPoints,error) && emptyPoints.Count()==0;}
 Check(emptyOK,"zero-count population publishes valid empty frames: "+error);

 // The identical empty-frame boundary is reached naturally by full evaporation.
 V burnoutParams=Changed(Changed(Changed(Params(),"radius",V::Float(1e-6)),"temperature",V::Float(373.15)),"ambient_temperature",V::Float(1000));
 auto burnout=New(burnoutParams,rd,error);Sink burnoutSink;
 bool burnoutOK=burnout && burnout->Start(error) && Finish(*burnout,burnoutSink,error);
 if(burnoutOK){PointsFrame extinct;burnoutOK=DecodePoints(burnoutSink.frames[{3,"parcels"}],std::size_t(64)<<20,extinct,error) && extinct.Count()==0;}
 Check(burnoutOK,"micron burnout completes with valid zero-survivor frames: "+error);

 // Contract section 8 requires an offer at every published output, including
 // an output strictly inside an externally requested macro interval.
 auto spanning=New(hotParams,rd,error);Sink spanningSink;Offers spanningOffers;
 bool spanningOK=spanning && spanning->Start(error) && spanning->Advance(initial,spanningSink,&spanningOffers,nullptr,result,error)
  && spanning->Advance(macro,spanningSink,&spanningOffers,nullptr,result,error);
 Check(spanningOK && spanningOffers.sourceHistory.count(1.0/32)==1
  && spanningOffers.sourceHistory[1.0/32]==spanningSink.frames[{1,"continuum_sources"}],
  "macro spanning outputs offers the cached source payload at t=0.03125 (offers="+std::to_string(spanningOffers.sourceHistory.count(1.0/32))+")");
 // A stopped macro retains its held physics, but NextOutput still requests
 // precisely the next output index, not the remainder of that macro.
 auto singleOutput=New(hotParams,rd,error);Sink singleOutputSink;StopInside singleOutputStop;
 bool singleOK=singleOutput && singleOutput->Start(error)
  && singleOutput->Advance(macro,singleOutputSink,nullptr,&singleOutputStop,result,error)
  && result.status==AdvanceResult::Status::Stopped;
 const auto previousIndex=singleOutput?singleOutput->Position().nextIndex:-1;
 if(singleOK)singleOK=singleOutput->Advance({},singleOutputSink,nullptr,nullptr,result,error);
 Check(singleOK && result.framesPublished==2 && result.position.nextIndex==previousIndex+1
  && result.position.time==1.0/32,
  "NextOutput after stopped macro publishes one index at t=0.03125 (payloads="+std::to_string(result.framesPublished)+", time="+std::to_string(result.position.time)+")");
 // Partial publication/checkpointing must not reset the full macro dose or
 // resample the held medium. Compare complete bytes against uninterrupted work.
 if(singleOK) {
  MemoryCheckpointSink partialStream;singleOK=singleOutput->CheckpointTo(partialStream,error);
  auto partialRestored=New(hotParams,rd,error);MemoryCheckpointSource partialSource(partialStream.bytes);Sink partialTail;Offers partialOffers;
  singleOK=singleOK && partialRestored && partialRestored->RestoreFrom(partialSource,error)
   && partialRestored->Advance(macro,partialTail,&partialOffers,nullptr,result,error);
  Check(singleOK && partialTail.frames[{2,"parcels"}]==spanningSink.frames[{2,"parcels"}]
   && partialOffers.sourceHistory[macro.macroEnd]==spanningOffers.sourceHistory[macro.macroEnd],
   "interior NextOutput plus streamed restore preserves full macro source dose and particles");
 }

 // R2: each cached source frame covers the preceding output interval. A
 // two-output macro must not publish the first interval's exhausted dose twice.
 auto sourcePulse=New(burnoutParams,rd,error);Sink pulseSink;Offers pulseOffers;
 bool pulseOK=sourcePulse && sourcePulse->Start(error)
  && sourcePulse->Advance(initial,pulseSink,&pulseOffers,nullptr,result,error)
  && sourcePulse->Advance(macro,pulseSink,&pulseOffers,nullptr,result,error);
 double pulseInitialMass=0,pulseFinalMass=0,pulseIntegratedMass=0;
 if(pulseOK)for(unsigned index=0;index<=2;++index) {
  PointsFrame particles;GridFrame sources;
  pulseOK=DecodePoints(pulseSink.frames[{index,"parcels"}],std::size_t(64)<<20,particles,error)
   && DecodeGrid(pulseSink.frames[{index,"continuum_sources"}],std::size_t(64)<<20,sources,error);
  if(!pulseOK)break;
  const PointAttribute *m=nullptr,*n=nullptr;
  for(const auto& a:particles.attributes){if(a.name=="mass")m=&a;if(a.name=="multiplicity")n=&a;}
  if(!m || !n){pulseOK=false;break;}
  double massSum=0;for(std::size_t i=0;i<particles.Count();++i)massSum+=F32(m->values[i])*F32(n->values[i]);
  if(index==0)pulseInitialMass=massSum;if(index==2)pulseFinalMass=massSum;
  if(index>0)for(const auto& c:sources.channels)if(c.name=="mass_rate_h2o")
   pulseIntegratedMass+=(c.blocks.empty()?F32(c.background[0]):F32(c.blocks[0].values[0]))/32;
 }
 const double pulseRatio=pulseInitialMass>0?(pulseIntegratedMass+pulseFinalMass)/pulseInitialMass:0;
 Check(pulseOK && pulseInitialMass>0 && std::fabs(pulseRatio-1)<=1e-6,
  "R2 cached multi-output macro conserves condensed plus vapor mass (ratio="+std::to_string(pulseRatio)+")");

 // R2: an inactive checkpoint cannot be later than its last committed macro
 // end. This initial state has no evolved cells/ledger and macro_end == 0;
 // moving only time to 1/64 silently skips the first half output interval.
 Bytes impossibleTime;
 RISECBOR64::Encode(Changed(corrupted,"time",V::Float(1.0/64)),impossibleTime);
 auto inactiveTime=New(Params(),rd,error);
 const bool inactiveAccepted=inactiveTime && inactiveTime->Restore(impossibleTime,error);
 Sink skippedTail;const bool skippedPhysics=inactiveAccepted && Finish(*inactiveTime,skippedTail,error)
  && skippedTail.frames[{3,"parcels"}]!=originalTail.frames[{3,"parcels"}];
 Check(!inactiveAccepted,"R2 checkpoint refuses time beyond its inactive macro end (accepted="
  +std::to_string(inactiveAccepted)+", changed_tail="+std::to_string(skippedPhysics)+")");
 // A real committed macro may end between output timestamps. Preserve the
 // not-yet-published dose across this checkpoint, then emit each dose once.
 auto between=New(burnoutParams,rd,error);Sink betweenInitial;AdvanceRequest half;half.mode=AdvanceRequest::Mode::MacroStep;half.macroEnd=1.0/64;
 bool betweenOK=between && between->Start(error) && between->Advance(half,betweenInitial,nullptr,nullptr,result,error);
 MemoryCheckpointSink betweenState;if(betweenOK)betweenOK=between->CheckpointTo(betweenState,error);
 auto betweenRestored=New(burnoutParams,rd,error);MemoryCheckpointSource betweenSource(betweenState.bytes);Sink betweenA,betweenB;
 betweenOK=betweenOK && betweenRestored && betweenRestored->RestoreFrom(betweenSource,error)
  && between->Advance(macro,betweenA,nullptr,nullptr,result,error)
  && betweenRestored->Advance(macro,betweenB,nullptr,nullptr,result,error);
 Check(betweenOK && betweenA.frames==betweenB.frames,"R2 legitimate non-output macro checkpoint restores pending cache dose bit-identically");
 double betweenMass=0;
 if(betweenOK)for(unsigned index=1;index<=2;++index){GridFrame f;betweenOK=DecodeGrid(betweenB.frames[{index,"continuum_sources"}],std::size_t(64)<<20,f,error);if(!betweenOK)break;
  for(const auto& c:f.channels)if(c.name=="mass_rate_h2o")betweenMass+=(c.blocks.empty()?F32(c.background[0]):F32(c.blocks[0].values[0]))/32;
 }
 Check(betweenOK && std::fabs(betweenMass-pulseInitialMass)<=1e-6*pulseInitialMass,"R2 restored cache includes pre-output macro dose exactly once");
	for (double fps : {24., 30.}) {
		CachedParcelDose(fps, ExchangeOrder::GaussSeidel);
		CachedParcelDose(fps, ExchangeOrder::Jacobi);
	}
 AffineGroup(true); AffineGroup(false);
 AffineCoupling(0.25); AffineCoupling(2.0); LargeCoupledGrid(); GeneralAffineConservation();
 PreviewFuelRouting();
 ContinuousInjection();
 RealParcelFinalInterval();
 for(bool im:{false,true})for(bool fr:{false,true}){RevCgClosure(im,fr,3,24);RevCgClosure(im,fr,4,30);}
 for(double fps:{32.,30.})for(bool implicit:{false,true})for(bool fresh:{false,true})RealParcelGroupPulse(fps,implicit,fresh);
 std::cout<<passed<<" passed, "<<failed<<" failed\n";return failed?1:0;
}
