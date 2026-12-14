#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/SimulationField.h"
#include "../src/Library/Simulation/Parcels/ParcelPorts.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <functional>
#include <memory>
using namespace RISE::Simulation;
namespace RISECBOR64=RISE::RISECBOR64;
using V=RISECBOR64::Value;
namespace {
constexpr std::size_t Budget=1u<<24;
int failures=0;
void Check(bool ok,const std::string& label,const std::string& error={}) {if(!ok){++failures;std::cerr<<"FAIL: "<<label<<" "<<error<<'\n';}else std::cout<<"PASS: "<<label<<'\n';}
std::uint32_t F32(double x) {float f=static_cast<float>(x);std::uint32_t w;std::memcpy(&w,&f,4);return w;}
double Number(std::uint32_t w) {float f;std::memcpy(&f,&w,4);return f;}
std::shared_ptr<const Bytes> Grid(double rate,double optical,std::string& error,bool inactiveMomentum=false) {
 GridFrame g;
 for(const auto& v:{std::pair<const char*,double>{"momentum",0},{"optical",optical},{"rate",rate}}) {
  GridChannel c;c.name=v.first;c.units="1";c.dimensions={{1,1,1}};
  GridBlock b;b.dimensions=c.dimensions;b.constant=true;b.active={static_cast<std::uint8_t>(inactiveMomentum && std::string(v.first)=="momentum" ? 0 : 1)};b.values={F32(v.second)};c.blocks.push_back(b);g.channels.push_back(c);
 }
 auto b=std::make_shared<Bytes>();if(!EncodeGrid(g,Budget,*b,error))return nullptr;return b;
}
double Rate(const Bytes& b,const char* name) {GridFrame g;std::string e;if(!DecodeGrid(b,Budget,g,e))return -1e100;for(const auto& c:g.channels)if(c.name==name)return c.blocks.empty() || (c.blocks[0].active[0]&1u)==0 ? Number(c.background[0]):Number(c.blocks[0].values[0]);return -1e100;}
struct Token final:SolverStateToken {double t=0,dose=0,lastRate=0,momentum=0;std::int64_t next=0;};
class PulseSolver final:public ISimulationSolver {
public:
 PulseSolver(bool source,double interval,double amplitude,bool steady=false,bool conserved=true,bool transfer=false):source_(source),interval_(interval),amplitude_(amplitude),steady_(steady),conserved_(conserved),transfer_(transfer){}
 bool Configure(const V&,const ISceneInputs&,SolverDescription& d,std::string&)override {
  d={};d.solverId=source_?"test.dose.source":"test.dose.consumer";d.version="1";d.effectiveParameters=V::MapValue({{"interval",V::Float(interval_)},{"amplitude",V::Float(amplitude_)},{"steady",V::Bool(steady_)}});
  d.cache.count=terminal_?2:16;d.cache.interval=interval_;d.cache.outputs={{"state","grid.v1",{{"momentum","1","binary32"},{"optical","1","binary32"},{"rate","1","binary32"}}}};
  PortDeclaration p;p.name="dose";p.quantity=quantity_;p.units="1";p.codec="grid.v1";p.offers=source_;p.startOfStep=startOfStep_;p.channels={{"momentum","momentum","1",1,conserved_},{"optical","state","1",1,false},{"rate","rate","1",1,conserved_}};if(transfer_)p.doseTransfers={{"rate","momentum",0,0,-8.0}};d.ports={p};
  d.capabilities.couplingVeto = veto_ || rejectFrom_ >= 0 || vetoBelow_;
  d.capabilities.externalMacroStep=true;d.capabilities.rollback=rollback_;d.capabilities.resumable=true;d.capabilities.deterministic=true;d.capabilities.threadCountInvariant=true;return true;
 }
 bool Start(std::string&)override {state_={};return true;}
 bool Advance(const AdvanceRequest& r,IFrameSink& sink,IPortExchange* ports,IProgress*,AdvanceResult& result,std::string& error)override {
  stateBefore_=state_.t;++calls_;inputVeto_=false;
  if(failFrom_>=0 && stateBefore_>=failFrom_ && r.macroEnd>state_.t){error="solver diverged (test hard failure)";return false;}
  const double end=terminal_?std::min(r.macroEnd,interval_):r.macroEnd;
  const double dt=end-state_.t;
  if(source_) {
   const double rate=dt==0?0:(steady_||state_.t<interval_*0.5?amplitude_:0);
   auto bytes=Grid(rate,1e20,error,inactiveMomentum_);if(!bytes||!ports->Offer("dose",end,bytes,error))return false;
  } else if(dt>0) {
   std::shared_ptr<const Bytes> b;auto status=ports->Accept("dose",state_.t,b,error);if(status!=PortStatus::Ready)return false;
   state_.lastRate=Rate(*b,"rate");state_.dose+=state_.lastRate*dt;state_.momentum+=Rate(*b,"momentum")*dt;
   if(vetoBelow_ && state_.lastRate<vetoThreshold_)inputVeto_=true;
   if(state_.lastRate==0 && std::signbit(state_.lastRate)){error="negative-zero served rate";return false;}
  }
  state_.t=end;
  if(publishFrames_) {auto bytes=Grid(state_.dose,0,error);if(!bytes||!sink.Publish(state_.next,"state",state_.t,bytes,{},error))return false;}
  ++state_.next;result.position=Position();return true;
 }
 bool Checkpoint(Bytes& out,std::string& e)override {return RISECBOR64::Encode(V::ArrayValue({V::Float(state_.t),V::Float(state_.dose),V::Float(state_.lastRate),V::Signed(state_.next),V::Float(state_.momentum)}),out,&e);}
 bool Restore(const Bytes& in,std::string& e)override {V v;if(!RISECBOR64::DecodeCanonical(in,v,&e)||v.GetType()!=V::Array||v.GetArray().size()!=5)return false;const auto&a=v.GetArray();state_.t=a[0].GetFloat();state_.dose=a[1].GetFloat();state_.lastRate=a[2].GetFloat();state_.next=static_cast<std::int64_t>(a[3].GetIntegerArgument());state_.momentum=a[4].GetFloat();return true;}
 SolverPosition Position()const override{return {state_.t,state_.next,state_.t>=(terminal_?interval_:15*interval_)};}
 void RequestStop()override{}
 bool SaveState(std::shared_ptr<const SolverStateToken>& token, std::string&) override {
  ++saves_;
  token = std::make_shared<Token>(state_);
  lastSave_ = token;
  return true;
 }
 int Saves() const { return saves_; }
 bool SaveReleased() const { return lastSave_.expired(); }
 void DisableRollback() { rollback_ = false; }
 bool RestoreState(const SolverStateToken& token,std::string&)override {state_=dynamic_cast<const Token&>(token);return true;}
 void StartOfStep(){startOfStep_=true;}
 void PublishFrames(){publishFrames_=true;}
 void InactiveMomentum(){inactiveMomentum_=true;}
 void FinishAtFirstOutput(){terminal_=true;}
 double Momentum()const{return state_.momentum;}
 double Dose()const{return state_.dose;} double LastRate()const{return state_.lastRate;}
 bool HasCouplingVeto()const override{return (veto_ && state_.t-stateBefore_>vetoLimit_) || (rejectFrom_>=0 && stateBefore_>=rejectFrom_) || inputVeto_;}
 // Phase 3: a member that vetoes an iterate whose served rate is below a threshold (a clip
 // caused by a stale input), records the coupling context, and reports a carry ledger.
 void VetoBelow(double threshold){vetoBelow_=true;vetoThreshold_=threshold;}
 void FailFrom(double time){failFrom_=time;}
 void Quantity(const char* q){quantity_=q;}
 void SetCouplingContext(const CouplingContext& c)override{context_=c;++contexts_;}
 const CouplingContext& Context()const{return context_;}
 int Contexts()const{return contexts_;}
 void ReportCarry(double scale){carryScale_=scale;}
 bool CouplingCarry(CouplingCarries& c)const override{
  if(carryScale_==0)return false;
  c.massKG=carryScale_*state_.t;c.enthalpyJ=-2*carryScale_*state_.t;c.momentumKGMPerS[2]=3*carryScale_*state_.t;c.radiationJ=carryScale_;
  return true;
 }
 void VetoAfter(double limit){veto_=true;vetoLimit_=limit;}
 void RejectFrom(double time){rejectFrom_=time;}
 double Time()const{return state_.t;}
 int Calls()const{return calls_;}
private:
 int saves_ = 0;
 bool rollback_ = true;
 std::weak_ptr<const SolverStateToken> lastSave_;
 bool source_;double interval_,amplitude_;bool steady_,conserved_,transfer_;Token state_;
 bool inactiveMomentum_=false,publishFrames_=false,startOfStep_=false,terminal_=false;
 bool veto_=false;double vetoLimit_=0,stateBefore_=0,rejectFrom_=-1;int calls_=0;
 double failFrom_=-1;std::string quantity_="rate";
 bool vetoBelow_=false,inputVeto_=false;double vetoThreshold_=0,carryScale_=0;CouplingContext context_;int contexts_=0;
};
struct Pair {std::unique_ptr<SimulationGroup> group;PulseSolver* sink=nullptr;};
Pair Make(double fps,double amplitude,bool implicit,bool fresh,bool steady=false,bool start=true,bool conserved=true,bool transfer=false,bool terminal=false) {
 Pair p;p.group=std::make_unique<SimulationGroup>();auto sink=std::make_unique<PulseSolver>(false,1/fps,amplitude,steady,conserved,transfer);p.sink=sink.get();std::string e;
 GroupPolicy policy;policy.order=fresh?ExchangeOrder::GaussSeidel:ExchangeOrder::Jacobi;policy.subIterations=implicit?12:1;policy.convergenceTolerance=1e-8;policy.absoluteTolerance=1e-30;policy.relaxation=0.5;policy.aitken=true;
 auto producer=std::make_unique<PulseSolver>(true,1/fps,amplitude,steady,conserved,transfer);if(terminal)producer->FinishAtFirstOutput();
 bool ok=p.group->AddMember("source",std::move(producer),V::MapValue({}),e)&&p.group->AddMember("sink",std::move(sink),V::MapValue({}),e)&&p.group->Connect({"source","dose","sink","dose"},e)&&p.group->Configure(policy,EmptySceneInputs(),e);
 if(start)ok=ok&&p.group->Start(e);Check(ok,"configure pulse group",e);return p;
}
std::string Format(const Bytes& b){V v;std::string e;if(!RISECBOR64::DecodeCanonical(b,v,&e))return "bad";return v.Find("format")->GetText();}
// The final physical output may lie before, after, or exactly on the first
// dyadic macro boundary. A constant source has the independent dose A / fps.
void TerminalPulse(double fps,double amplitude,bool implicit,bool fresh) {
 const std::string label="terminal "+std::to_string(fps)+(amplitude>0?" positive":" negative")+(implicit?" implicit":" staggered")+(fresh?" GaussSeidel":" Jacobi");
 auto p=Make(fps,amplitude,implicit,fresh,true,true,true,false,true);std::string e;
 const double expected=amplitude/fps;
 bool ok=p.group->StepMacro(e);Check(ok,label+" first step",e);if(!ok)return;
 Bytes state;MemoryCheckpointSink stream;
 ok=p.group->Checkpoint(state,e)&&p.group->CheckpointTo(stream,e);
 auto resumed=Make(fps,amplitude,implicit,fresh,true,false,true,false,true);
 auto streamed=Make(fps,amplitude,implicit,fresh,true,false,true,false,true);MemoryCheckpointSource source(stream.bytes);
 ok=ok&&resumed.group->Restore(state,e)&&streamed.group->RestoreFrom(source,e);
 Check(ok,label+" restores before or after the terminal boundary",e);if(!ok)return;
 for(unsigned step=0;step<6;++step) {
  Check(amplitude>0?p.sink->Dose()<=expected:p.sink->Dose()>=expected,label+" never overshoots actual source duration");
  ok=p.group->StepMacro(e)&&resumed.group->StepMacro(e)&&streamed.group->StepMacro(e);
  Check(ok,label+" drains after source completion",e);if(!ok)return;
  Bytes a,b,c;ok=p.sink->Checkpoint(a,e)&&resumed.sink->Checkpoint(b,e)&&streamed.sink->Checkpoint(c,e);
  Check(ok&&a==b&&a==c,label+" terminal delivery replays bit-identically",e);
 }
 Check(std::fabs(p.sink->Dose()-expected)<=1e-30,label+" delivers exactly the terminal dose");
 Check(p.group->Checkpoint(state,e)&&Format(state)=="rise.simulation.group.state.v1",label+" terminal carry drains to v1",e);
}
void Pulse(double fps,double amplitude,bool implicit,bool fresh) {
 auto p=Make(fps,amplitude,implicit,fresh);std::string e;Check(p.group->StepMacro(e),"pulse step",e);const double expected=Number(F32(amplitude))*p.group->Time();
 Check(std::round(p.group->Time()/0x1p-22)*0x1p-22==p.group->Time(),"dose group events lie on simQuanta");
 if(implicit&&!fresh)Check(p.group->LastStep().iterations>1&&p.sink->Dose()==expected,"radiation scale cannot hide rate residual");
 if(!implicit&&!fresh)Check(p.sink->Dose()==0,"lagged first pulse banks all dose");
 Bytes state;Check(p.group->Checkpoint(state,e),"checkpoint at pulse",e);
 if(!implicit&&!fresh)Check(Format(state)=="rise.simulation.group.state.v2","outstanding dose selects v2");
 auto resumed=Make(fps,amplitude,implicit,fresh,false,false);Check(resumed.group->Restore(state,e),"restore dose checkpoint",e);
 MemoryCheckpointSink stream;Check(p.group->CheckpointTo(stream,e),"write streamed dose",e);auto streamed=Make(fps,amplitude,implicit,fresh,false,false);MemoryCheckpointSource source(stream.bytes);Check(streamed.group->RestoreFrom(source,e),"restore streamed dose",e);
 for(int i=0;i<5;++i){
  Check(p.group->StepMacro(e)&&resumed.group->StepMacro(e)&&streamed.group->StepMacro(e),"drain step",e);
  Check((amplitude>0?p.sink->LastRate()>=0:p.sink->LastRate()<=0),"drain never reverses sign");
  Check(amplitude>0?p.sink->Dose()<=expected:p.sink->Dose()>=expected,"integral dose never overshoots");
  if(i==0)Check(std::fabs(expected-p.sink->Dose())<std::fabs(expected)*1e-7,"first cessation step drains more than 99.99999 percent");
  Check(p.sink->Dose()==resumed.sink->Dose()&&p.sink->Dose()==streamed.sink->Dose(),"checkpoint and stream resume bit-identically");
 }
 Check(std::fabs(p.sink->Dose()-expected)<=1e-30,"exact accumulated dose after drain");
 Check(p.group->Checkpoint(state,e)&&Format(state)=="rise.simulation.group.state.v1","empty carry returns to v1 within five drain steps",e);
 {auto v1=Make(fps,amplitude,implicit,fresh,false,false);MemoryCheckpointSink s1;Check(p.group->CheckpointTo(s1,e),"revcg stream v1",e);MemoryCheckpointSource src(s1.bytes);auto v1s=Make(fps,amplitude,implicit,fresh,false,false);
  Bytes pa,pb;p.sink->Checkpoint(pa,e);
  bool ok=v1.group->Restore(state,e)&&v1s.group->RestoreFrom(src,e);Check(ok,"revcg v1 state and stream restore into dose group",e);
  // the sink member state in the restored group must equal the original's
  if(ok){v1.sink->Checkpoint(pb,e);Check(pa==pb,"revcg v1 restore reproduces member state");
   for(int i=0;i<3;++i){ok=p.group->StepMacro(e)&&v1.group->StepMacro(e)&&v1s.group->StepMacro(e);Check(ok&&p.sink->Dose()==v1.sink->Dose()&&p.sink->Dose()==v1s.sink->Dose(),"revcg v1 restore continues bit-identically",e);}}
 }
}
struct SurfaceToken final : SolverStateToken {
	std::array<double,10> dose{};
	double time = 0;
	std::int64_t next = 0;
};

class SurfaceSolver final : public ISimulationSolver {
public:
	explicit SurfaceSolver(bool producer) : producer_(producer) {}
	bool Configure(const V&, const ISceneInputs&, SolverDescription& d, std::string&) override
	{
		d = {};
		d.solverId = producer_ ? "test.surface.source" : "test.surface.consumer";
		d.version = "1";
		d.effectiveParameters = V::MapValue({});
		d.cache.count = 10;
		d.cache.interval = 1.0 / 32;
		d.cache.outputs = {{"state","field.v1",{{"mass_rate","kg/s","binary32"}}}};
		auto p = Parcels::SurfaceDepositionPort(producer_);
		p.domain = fixedDomain;
		p.doseTransfers = {{"mass_rate","momentum_rate",0,2,-8}};
		d.ports = {p};
		d.capabilities.externalMacroStep = d.capabilities.rollback = d.capabilities.resumable = true;
		d.capabilities.deterministic = d.capabilities.threadCountInvariant = true;
		return true;
	}
	bool Start(std::string&) override { state_ = {}; return true; }
	bool Advance(const AdvanceRequest& request, IFrameSink&, IPortExchange* ports,
		IProgress*, AdvanceResult& result, std::string& error) override
	{
		const double dt = request.macroEnd - state_.time;
		FieldFrame field;
		if (producer_) {
			const double rate = dt > 0 && state_.time == 0 ? 1 : 0;
			field.domain.assign(64, switchDomain && state_.time > 0 ? 'b' : 'a');
			field.count = 2;
			field.channels = {
				{"enthalpy_rate","W",1,{F32(-2*rate),F32(4*rate)}},
				{"mass_rate","kg/s",1,{F32(rate/4),F32(rate*1.5)}},
				{"momentum_rate","N",3,{F32(2*rate),F32(3*rate),0,F32(-rate),F32(-3*rate),0}}};
			auto bytes = std::make_shared<Bytes>();
			if (!EncodeField(field,Budget,*bytes,error) ||
				!ports->Offer("surface_deposition",request.macroEnd,bytes,error)) return false;
		} else if (dt > 0) {
			std::shared_ptr<const Bytes> bytes;
			if (ports->Accept("surface_deposition",state_.time,bytes,error) != PortStatus::Ready ||
				!bytes || !DecodeField(*bytes,Budget,field,error) || field.count != 2 ||
				field.domain != std::string(64,'a')) return false;
			std::size_t at = 0;
			for (const auto& ch : field.channels) for (auto w : ch.values) {
				if (at >= state_.dose.size() || w == 0x80000000u) return false;
				state_.dose[at++] += dt * Number(w);
			}
			if (at != state_.dose.size()) return false;
		}
		state_.time = request.macroEnd;
		++state_.next;
		result.position = Position();
		return true;
	}
	bool Checkpoint(Bytes& bytes, std::string& error) override
	{
		V::Values v = {V::Float(state_.time),V::Signed(state_.next)};
		for (double x : state_.dose) v.push_back(V::Float(x));
		return RISECBOR64::Encode(V::ArrayValue(v),bytes,&error);
	}
	bool Restore(const Bytes& bytes, std::string& error) override
	{
		V v;
		if (!RISECBOR64::DecodeCanonical(bytes,v,&error) || v.GetType()!=V::Array || v.GetArray().size()!=12) return false;
		state_.time = v.GetArray()[0].GetFloat();
		state_.next = static_cast<std::int64_t>(v.GetArray()[1].GetIntegerArgument());
		for (std::size_t i=0; i<state_.dose.size(); ++i) state_.dose[i] = v.GetArray()[2+i].GetFloat();
		return true;
	}
	SolverPosition Position() const override { return {state_.time,state_.next,state_.next >= 10}; }
	void RequestStop() override {}
	bool SaveState(std::shared_ptr<const SolverStateToken>& token, std::string&) override
	{ token = std::make_shared<SurfaceToken>(state_); return true; }
	bool RestoreState(const SolverStateToken& token, std::string&) override
	{ state_ = dynamic_cast<const SurfaceToken&>(token); return true; }
	const std::array<double,10>& Dose() const { return state_.dose; }
	bool switchDomain = false;
	std::string fixedDomain;
private:
	bool producer_;
	SurfaceToken state_;
};

void FixedSurfaceDomain()
{
	std::string e;
	SimulationGroup g;
	auto receiver = std::make_unique<SurfaceSolver>(false);
	receiver->fixedDomain.assign(64, 'b');
	const bool ready = g.AddMember("source",std::make_unique<SurfaceSolver>(true),V::MapValue({}),e)
		&& g.AddMember("sink",std::move(receiver),V::MapValue({}),e)
		&& g.Connect({"source","surface_deposition","sink","surface_deposition"},e)
		&& g.Configure({},EmptySceneInputs(),e) && g.Start(e);
	Check(ready && !g.StepMacro(e) && e.find("domain")!=std::string::npos,
		"first surface dose must match the receiver's declared domain digest",e);
}

void SurfaceDeposition(bool implicit)
{
	std::string e;
	GroupPolicy policy;
	policy.order = ExchangeOrder::Jacobi;
	policy.subIterations = implicit ? 12 : 1;
	policy.convergenceTolerance = 1e-8;
	policy.absoluteTolerance = 1e-30;
	policy.relaxation = 0.5;
	policy.aitken = true;
	SimulationGroup group, resumed, streamed;
	SurfaceSolver *source = nullptr, *sink = nullptr, *restored = nullptr, *fromStream = nullptr;
	auto configure = [&](SimulationGroup& g, SurfaceSolver*& consumer) {
		auto a = std::make_unique<SurfaceSolver>(true);
		auto b = std::make_unique<SurfaceSolver>(false);
		if (&g == &group) source = a.get();
		consumer = b.get();
		return g.AddMember("source",std::move(a),V::MapValue({}),e)
			&& g.AddMember("sink",std::move(b),V::MapValue({}),e)
			&& g.Connect({"source","surface_deposition","sink","surface_deposition"},e)
			&& g.Configure(policy,EmptySceneInputs(),e);
	};
	bool ok = configure(group,sink) && group.Start(e) && group.StepMacro(e);
	Check(ok, implicit ? "implicit field.v1 surface dose" : "staggered field.v1 surface dose",e);
	if (!ok) return;
	Bytes state;
	MemoryCheckpointSink stream;
	ok = group.Checkpoint(state,e) && group.CheckpointTo(stream,e);
	if (!implicit) {
		Check(ok && Format(state) == "rise.simulation.group.state.v2", "field pulse banks binary64 carry");
		source->switchDomain = true;
		Bytes rollback;
		Check(!group.StepMacro(e) && group.Checkpoint(rollback,e) && rollback==state,
			"surface domain digest cannot change under a live dose");
		source->switchDomain = false;
	}
	MemoryCheckpointSource reader(stream.bytes);
	ok = ok && configure(resumed,restored) && resumed.Restore(state,e)
		&& configure(streamed,fromStream) && streamed.RestoreFrom(reader,e);
	for (int i=0; ok && i<4; ++i)
		ok = group.StepMacro(e) && resumed.StepMacro(e) && streamed.StepMacro(e)
			&& sink->Dose()==restored->Dose() && sink->Dose()==fromStream->Dose();
	Check(ok, "surface state and stream carry replay is bit-identical",e);
	const double gravity = implicit ? 0 : -8.0 / 32;
	std::array<double,10> expected{{-2,4,.25,1.5,2,3,.25*gravity,-1,-3,1.5*gravity}};
	for (auto& x : expected) x /= 32;
	Check(ok && sink->Dose()==expected, "both elements close signed energy, mass and three momentum components including gravity");
	Check(ok && group.Checkpoint(state,e) && Format(state)=="rise.simulation.group.state.v1",
		"empty surface carry returns to v1");
}

void CanonicalBricks() {
 GridChannel a;a.name="a";a.units="1";a.origin={{-2,0,0}};a.dimensions={{10,1,1}};a.background[0]=0x3dcccccd;
 GridBlock block;block.origin=a.origin;block.dimensions=a.dimensions;block.constant=true;block.active={0};block.values={F32(77)};a.blocks={block};
 GridFrame x,y;x.channels={a};a.blocks.clear();y.channels={a};Bytes xb,yb;std::string e;
 Check(EncodeGrid(x,Budget,xb,e)&&EncodeGrid(y,Budget,yb,e),"encode inactive uniform grid",e);
 std::shared_ptr<const Bytes> ca,cb;Check(CanonicalizeSparseGridPair(xb,yb,ca,cb,e),"canonicalize inactive constant bricks",e);
 if(!ca||!cb)return;GridFrame g;Check(DecodeGrid(*ca,Budget,g,e),"decode canonical brick grid",e);
 bool words=true,clipped=true;
 for(const auto& b:g.channels[0].blocks){clipped=clipped&&!b.constant&&b.origin[0]>=-2&&b.origin[0]+static_cast<std::int64_t>(b.dimensions[0])<=8;for(auto w:b.values)words=words&&w==0x3dcccccd;}
 Check(words,"inactive constants expand from raw background words");Check(clipped&&g.channels[0].blocks.size()==2,"canonical bricks are domain clipped");Check(*ca==*cb,"equivalent sparse partitions canonicalize byte-identically");
 // A constant active block versus dense equivalent must compare the same values.
 x.channels[0].blocks[0].active[0]=1;x.channels[0].blocks[0].values[0]=F32(3);
 auto dense=x.channels[0].blocks[0];dense.constant=false;dense.active={255,3};dense.values.assign(10,F32(3));y.channels[0].blocks={dense};
 Check(EncodeGrid(x,Budget,xb,e)&&EncodeGrid(y,Budget,yb,e)&&CanonicalizeSparseGridPair(xb,yb,ca,cb,e)&&*ca==*cb,"active constant and dense representations agree",e);
}
void SpeciesRouter() {
 std::string e;Check(RegisterBuiltinPortAdapters(e),"register species router factory",e);
 PortDeclaration offered;offered.name="sources";offered.quantity="continuum_sources";offered.units="SI";offered.codec="grid.v1";offered.offers=true;
 offered.channels={{"momentum","momentum","1",1,true},{"optical","state","1",1,false},{"rate","rate","1",1,true}};
 auto accepted=offered;accepted.offers=false;PortAdapterContext context;context.offer=&offered;context.accept=&accepted;
 const auto params=V::MapValue({{"source_species",V::String("C3H8")},{"target_species",V::String("C3H8")}});
 auto router=CreatePortAdapter("species_source_router",params,context,e);Check(router && router->Fidelity()=="predictive","identical vapor species route can qualify",e);
 if(router) {auto raw=Grid(0.125,7,e);std::shared_ptr<const Bytes> converted;Check(raw&&router->Convert(offered,accepted,*raw,{},converted,e)&&converted&&*converted==*raw,"exact-species router preserves every payload byte",e);}
 auto surrogate=CreatePortAdapter("species_source_router",V::MapValue({{"source_species",V::String("C7H16")},{"target_species",V::String("C3H8")}}),context,e);
 Check(!surrogate&&e.find("surrogate")!=std::string::npos,"surrogate routing refuses until target enthalpy mapping exists",e);
 Check(!CreatePortAdapter("species_source_router",V::MapValue({}),context,e),"missing species identity refuses");
 accepted.channels.back().units="kg/s";Check(!CreatePortAdapter("species_source_router",params,context,e),"species identity cannot hide incompatible units");
 double scale=0;Check(UnitFactor("g/(m3*s)","kg/(m3*s)",scale)&&scale==0.001,"source mass-rate units convert explicitly");
}



void ObserverAcceptedFrame() {
 auto p=Make(32,0.25,true,true,false,false,false);p.sink->PublishFrames();std::string e;
 Check(p.group->Start(e),"start observer regression group",e);
 bool called=false,visible=false;
 p.group->SetStepObserver([&](double t,const SimulationGroup& group){
  called=true;const auto snapshot=group.Snapshot("sink");CacheEntry entry;
  visible=snapshot && snapshot->FindEntry(1,"state",entry) && entry.time==t;
 });
 Check(p.group->StepMacro(e),"observer regression implicit step",e);
 Check(called&&visible,"accepted-step observer sees the frame for its reported end time");
 CacheEntry entry;Check(p.group->Snapshot("sink")->FindEntry(1,"state",entry),"accepted frame appears after observer returns");
}

void InactiveTransferSupport() {
 SimulationGroup g;std::string e;
 auto source=std::make_unique<PulseSolver>(true,1.0/32,0.25,false,true,true);
 auto sink=std::make_unique<PulseSolver>(false,1.0/32,0.25,false,true,true);
 source->InactiveMomentum();auto* consumer=sink.get();
 GroupPolicy policy;policy.order=ExchangeOrder::Jacobi;
 Check(g.AddMember("source",std::move(source),V::MapValue({}),e)&&g.AddMember("sink",std::move(sink),V::MapValue({}),e)&&g.Connect({"source","dose","sink","dose"},e)&&g.Configure(policy,EmptySceneInputs(),e)&&g.Start(e),"configure inactive momentum transfer",e);
 for(int i=0;i<6;++i)Check(g.StepMacro(e),"drain inactive momentum transfer",e);
 const double expected=-8.0*0.25/(32*32);
 Check(consumer->Dose()==0.25/32,"inactive momentum leaves mass dose intact");
 Check(consumer->Momentum()==expected,"gravity reaches initially inactive momentum cells",std::to_string(consumer->Momentum())+" expected "+std::to_string(expected));
}

void VetoRollback() {
 SimulationGroup g;std::string e;
 auto source=std::make_unique<PulseSolver>(true,1.0/32,0.25);auto sink=std::make_unique<PulseSolver>(false,1.0/32,0.25);
 auto* a=source.get();auto* b=sink.get();a->VetoAfter(0.01);b->PublishFrames();
 GroupPolicy policy;policy.order=ExchangeOrder::GaussSeidel;policy.subIterations=4;policy.onNonConvergence=GroupPolicy::NonConvergence::Halve;policy.minimumMacroStep=1.0/256;
 Check(g.AddMember("source",std::move(source),V::MapValue({}),e)&&g.AddMember("sink",std::move(sink),V::MapValue({}),e)&&g.Connect({"source","dose","sink","dose"},e)&&g.Configure(policy,EmptySceneInputs(),e)&&g.Start(e),"configure veto-halving group",e);
 int observed=0;bool visible=true;
 g.SetStepObserver([&](double time,const SimulationGroup& group){CacheEntry entry;++observed;visible=visible&&group.Snapshot("sink")->FindEntry(observed,"state",entry)&&entry.time==time;});
 Check(g.StepMacro(e)&&g.LastStep().halvings>0&&a->Time()==1.0/32&&b->Time()==1.0/32,"coupling veto halves immediately and reaches exact quantum boundary",e);
 Check(observed==4&&visible,"accepted half-step callbacks see each corresponding published frame");
 const int acceptedObservations=observed;
 const int before=b->Calls();a->VetoAfter(0);Bytes saved;Check(g.Checkpoint(saved,e),"save before failed halving",e);
 Check(!g.StepMacro(e),"veto at quantum floor fails");Bytes after;Check(g.Checkpoint(after,e)&&after==saved,"failed halving restores all member, offer and carry bytes",e);
 Check(b->Calls()==before,"veto stops before advancing the next member");
 a->VetoAfter(0.01);a->RejectFrom(1.0/32+1.0/128);
 Check(!g.StepMacro(e)&&b->Calls()>before,"a later failed half rejects an already accepted prefix");
 Check(g.Checkpoint(after,e)&&after==saved,"late halving failure restores checkpoint exactly",e);
 CacheEntry rejected;Check(observed==acceptedObservations&&!g.Snapshot("sink")->FindEntry(acceptedObservations+1,"state",rejected),"rejected macro prefix exposes neither frames nor callbacks");
}

void StartOfStepDose() {
 SimulationGroup g;std::string e;
 auto source=std::make_unique<PulseSolver>(true,1.0/32,0.25);
 auto sink=std::make_unique<PulseSolver>(false,1.0/32,0.25);
 sink->StartOfStep();auto* consumer=sink.get();
 GroupPolicy policy;policy.order=ExchangeOrder::GaussSeidel;
 Check(g.AddMember("source",std::move(source),V::MapValue({}),e)&&g.AddMember("sink",std::move(sink),V::MapValue({}),e)&&g.Connect({"source","dose","sink","dose"},e)&&g.Configure(policy,EmptySceneInputs(),e)&&g.Start(e),"configure start-of-step dose",e);
 Check(g.StepMacro(e)&&consumer->Dose()==0,"start-of-step receiver remains lagged while fresh pulse is banked",e);
 for(int i=0;i<5;++i)Check(g.StepMacro(e),"drain start-of-step dose",e);
 Check(consumer->Dose()==0.25/32,"start-of-step source pulse is banked and drained",std::to_string(consumer->Dose())+" expected "+std::to_string(0.25/32));
}

void SnapshotLifetime()
{
 for (bool dose : {false, true}) for (bool implicit : {false, true}) {
  const std::string label = std::string(dose ? "dose" : "state") + (implicit ? " implicit" : " staggered");
  auto p = Make(32, 0.25, implicit, false, false, true, dose);
  std::string error;
  Check(p.group->StepMacro(error), label + " steps", error);
  const int expected = (implicit || dose) ? 1 : 0;
  Check(p.sink->Saves() == expected, label + " takes " + std::to_string(expected) +
   " solver snapshot(s) per interval", std::to_string(p.sink->Saves()));
  Check(p.sink->SaveReleased(), label + " drops its snapshot when the interval commits");
 }

 SimulationGroup g;
 std::string error;
 auto source = std::make_unique<PulseSolver>(true, 1.0/32, 0.25, false, false);
 auto sink = std::make_unique<PulseSolver>(false, 1.0/32, 0.25, false, false);
 source->VetoAfter(0.01);
 sink->DisableRollback();
 Check(g.AddMember("source", std::move(source), V::MapValue({}), error) &&
  g.AddMember("sink", std::move(sink), V::MapValue({}), error) &&
  g.Connect({"source", "dose", "sink", "dose"}, error) &&
  !g.Configure(GroupPolicy{}, EmptySceneInputs(), error) && error.find("rollback") != std::string::npos,
  "a state-only veto requires rollback from every live member", error);
}

void StateOnlyVeto() {
 SnapshotLifetime();
 SimulationGroup g;std::string e;
 auto source=std::make_unique<PulseSolver>(true,1.0/32,0.25,false,false);
 auto sink=std::make_unique<PulseSolver>(false,1.0/32,0.25,false,false);
 sink->PublishFrames();
 auto* producer=source.get();auto* consumer=sink.get();producer->VetoAfter(0.01);
 GroupPolicy policy;policy.order=ExchangeOrder::GaussSeidel;policy.onNonConvergence=GroupPolicy::NonConvergence::Halve;policy.minimumMacroStep=1.0/256;
 Check(g.AddMember("source",std::move(source),V::MapValue({}),e)&&g.AddMember("sink",std::move(sink),V::MapValue({}),e)&&g.Connect({"source","dose","sink","dose"},e)&&g.Configure(policy,EmptySceneInputs(),e)&&g.Start(e),"configure state-only veto group",e);
 int observations=0;
 g.SetStepObserver([&](double t,const SimulationGroup& accepted) {
  ++observations;CacheEntry entry;
  Check(accepted.Snapshot("sink")->FindEntry(observations,"state",entry)&&entry.time==t,"state-only accepted substep frames precede callbacks");
 });
 const bool advanced=g.StepMacro(e);
 Check(advanced&&producer->Time()==1.0/32&&consumer->Time()==1.0/32&&g.LastStep().halvings>0,"state-only coupling veto retries by halving",e);
 Bytes before,after;Check(g.Checkpoint(before,e),"checkpoint state-only accepted macro",e);
 const int acceptedObservations=observations;producer->RejectFrom(1.0/32+1.0/64);
 Check(!g.StepMacro(e),"state-only late veto rejects an accepted prefix");
 Check(g.Checkpoint(after,e)&&before==after&&producer->Time()==1.0/32&&consumer->Time()==1.0/32,"state-only failed halving restores complete macro state",e);
 CacheEntry rejected;Check(observations==acceptedObservations&&!g.Snapshot("sink")->FindEntry(acceptedObservations+1,"state",rejected),"state-only rejected prefix exposes neither frames nor callbacks");
}

// A staggered Jacobi step emits its dose after the receiver has sampled.
// Equal lifetimes leave one full pulse in flight with no way to consume it.
void StrandedCarry()
{
	{
		SimulationGroup group;
		std::string detail;
		auto producer = std::make_unique<PulseSolver>(true, 1.0/32, 0.25, true);
		auto consumer = std::make_unique<PulseSolver>(false, 1.0/64, 0.25);
		auto* receiver = consumer.get();
		producer->FinishAtFirstOutput();
		consumer->FinishAtFirstOutput();
		GroupPolicy policy;
		policy.macroStep = 1.0/32;
		policy.order = ExchangeOrder::GaussSeidel;
		const bool started = group.AddMember("source", std::move(producer), V::MapValue({}), detail) &&
			group.AddMember("sink", std::move(consumer), V::MapValue({}), detail) &&
			group.Connect({"source","dose","sink","dose"}, detail) &&
			group.Configure(policy, EmptySceneInputs(), detail) && group.Start(detail);
		Check(started, "configure a receiver ending inside a fresh dose step", detail);
		if (started) {
			const bool completed = group.Run(detail);
			Check(receiver->Dose() == 0.25/64, "terminal receiver consumed precisely half the pulse");
			const auto& dropped = group.DroppedDoses();
			Check(completed && group.Finished() && dropped.size() == 1 &&
				dropped.front().connection == "source.dose -> sink.dose" &&
				std::fabs(dropped.front().total - 0.25/64) <= 1e-15,
				"a producer outliving its receiver drops and reports the unserved half dose", detail);
		}
	}

	std::string error;
	auto p = Make(32, 0.25, false, false, true);
	bool ok = true;
	for (int step = 0; step < 15 && ok; ++step) ok = p.group->StepMacro(error);
	Check(ok && p.sink->Position().finished && p.sink->Dose() == 14 * 0.25 / 32,
		"last steady Jacobi step leaves one pulse in flight", error);
	if (!ok) return;
	Bytes state;
	MemoryCheckpointSink stream;
	ok = p.group->Checkpoint(state, error) && Format(state) == "rise.simulation.group.state.v2"
		&& p.group->CheckpointTo(stream, error);
	Check(ok, "terminal carry is checkpointed", error);
	if (!ok) return;
	auto resumed = Make(32, 0.25, false, false, true, false);
	auto streamed = Make(32, 0.25, false, false, true, false);
	MemoryCheckpointSource source(stream.bytes);
	ok = resumed.group->Restore(state, error) && streamed.group->RestoreFrom(source, error);
	Check(ok, "restore both terminal carry formats", error);
	if (!ok) return;
	for (auto* group : {p.group.get(), resumed.group.get(), streamed.group.get()}) {
		Check(!group->Finished(), "carry still in flight keeps the group unfinished");
		error.clear();
		Check(group->Run(error) && group->Finished(), "Run finishes once the in-flight pulse is dropped", error);
		const auto& dropped = group->DroppedDoses();
		Check(dropped.size() == 1 && dropped.front().connection == "source.dose -> sink.dose" &&
			std::fabs(dropped.front().total - 0.25/32) <= 1e-15 && dropped.front().values > 0,
			"the dropped pulse is reported", error);
		Bytes after;
		Check(group->Checkpoint(after, error) && after != state, "the checkpoint after the drop carries no dose", error);
	}
	error.clear();
	auto lagged = Make(32, 0.25, false, false, true, true, true, false, true);
	Check(lagged.group->Run(error) && lagged.group->Finished() && lagged.sink->Dose() == 0.25 / 32,
		"active receiver drains the completed producer and finishes", error);
	auto fresh = Make(32, 0.25, false, true, true);
	Check(fresh.group->Run(error) && fresh.group->Finished() && fresh.sink->Dose() == 15 * 0.25 / 32,
		"steady fresh delivery finishes normally", error);
}

void RevCgCarryRollback(bool implicit) {
 SimulationGroup g;std::string e;
 auto source=std::make_unique<PulseSolver>(true,1.0/32,0.25,true);auto sink=std::make_unique<PulseSolver>(false,1.0/32,0.25,true);
 auto* a=source.get();
 GroupPolicy policy;policy.order=ExchangeOrder::Jacobi;policy.subIterations=implicit?4:1;policy.convergenceTolerance=1e-8;policy.absoluteTolerance=1e-30;policy.relaxation=0.5;policy.onNonConvergence=GroupPolicy::NonConvergence::Halve;policy.minimumMacroStep=1.0/256;
	// A steady implicit link delivers the whole pulse once Picard converges.
	// Give its group a second source that ends one third into step two.
	// The receiver rounds the one-third rate toward zero, leaving real carry.
	auto* receiver = sink.get();
	PulseSolver* partial = nullptr;
	if (implicit) {
		policy.aitken = true;
		auto terminal = std::make_unique<PulseSolver>(true, 1.0 / 24, 0.25, true);
		terminal->FinishAtFirstOutput();
		auto drain = std::make_unique<PulseSolver>(false, 1.0 / 32, 0.25);
		partial = drain.get();
		Check(g.AddMember("terminal", std::move(terminal), V::MapValue({}), e)
			&& g.AddMember("drain", std::move(drain), V::MapValue({}), e)
			&& g.Connect({"terminal", "dose", "drain", "dose"}, e), "connect partial dose", e);
	}
 Check(g.AddMember("source",std::move(source),V::MapValue({}),e)&&g.AddMember("sink",std::move(sink),V::MapValue({}),e)&&g.Connect({"source","dose","sink","dose"},e)&&g.Configure(policy,EmptySceneInputs(),e)&&g.Start(e),"revcg configure carry rollback",e);
 Check(g.StepMacro(e)&&g.StepMacro(e),"revcg steady lagged steps",e);
	if (implicit) {
		Check(g.LastStep().iterations > 1 && receiver->Dose() == 2 * 0.25 / 32,
			"implicit Jacobi converges and delivers both steady doses", e);
		Check(partial->Dose() > 0.25 / 32 && partial->Dose() < 0.25 / 24,
			"nonrepresentable terminal rate leaves positive implicit carry", e);
	}
	const int before = receiver->Calls();
 Bytes saved;Check(g.Checkpoint(saved,e)&&Format(saved)=="rise.simulation.group.state.v2","revcg lagged steady source holds carry (v2)",e);
 a->VetoAfter(0.01);a->RejectFrom(2.0/32+1.0/64);
 {bool r=g.StepMacro(e);std::cout<<"revcg late error: "<<e<<" halvings="<<g.LastStep().halvings<<" srcT="<<a->Time()<<"\n";Check(!r,"revcg late veto rejects accepted prefix");}
	Check(receiver->Calls() > before && g.LastStep().halvings > 0,
		"late veto follows an advanced prefix", e);
 Bytes after;bool okc=g.Checkpoint(after,e);std::cout<<"revcg sizes "<<saved.size()<<" "<<after.size()<<" "<<Format(after)<<" eq="<<(after==saved)<<" err="<<e<<"\n";Check(okc&&after==saved,"revcg rejected prefix restores carry dose exactly",e);
}

}

// Phase 3 (spec Appendix A §2.2.3): a coupling veto forces converged = false but
// an implicit step keeps iterating; the attempt is abandoned only under (a) every
// link converged yet the veto remains, (b) the vetoing member's inputs are fixed
// (fresh and unchanged, or none), or (c) the last pass.
struct VetoGroup {std::unique_ptr<SimulationGroup> g;PulseSolver* source=nullptr;PulseSolver* sink=nullptr;bool ok=false;};
VetoGroup MakeVetoGroup(ExchangeOrder order,unsigned passes,double relaxation,GroupPolicy::NonConvergence onFail,
 const std::function<void(PulseSolver&,PulseSolver&)>& setup,double tolerance=1e-8,bool sinkFirst=false)
{
 VetoGroup v;v.g=std::make_unique<SimulationGroup>();std::string e;
 auto source=std::make_unique<PulseSolver>(true,1.0/32,0.25,true,false);
 auto sink=std::make_unique<PulseSolver>(false,1.0/32,0.25,true,false);
 v.source=source.get();v.sink=sink.get();setup(*v.source,*v.sink);
 GroupPolicy policy;policy.order=order;policy.subIterations=passes;policy.convergenceTolerance=tolerance;policy.absoluteTolerance=1e-30;
 policy.relaxation=relaxation;policy.onNonConvergence=onFail;policy.minimumMacroStep=1.0/256;
 if(sinkFirst)policy.memberOrder={"sink","source"};
 v.ok=v.g->AddMember("source",std::move(source),V::MapValue({}),e)&&v.g->AddMember("sink",std::move(sink),V::MapValue({}),e)&&
  v.g->Connect({"source","dose","sink","dose"},e)&&v.g->Configure(policy,EmptySceneInputs(),e)&&v.g->Start(e);
 Check(v.ok,"configure veto-semantics group",e);
 return v;
}
void ImplicitVetoSemantics()
{
 const auto fail=GroupPolicy::NonConvergence::Fail;
 // Pass 1 replaces pass 0's stale warm start.  Jacobi serves the source's start-of-step
 // offer (rate 0 from Start's zero-length advance) in pass 0, which the sink vetoes; pass 1
 // serves the end-of-step offer (0.25, relaxation 1) and is accepted without halving.
 // The old rule (break and halve at the first veto) fails this step: every half again
 // starts from the same stale warm start until the floor.
 {
  auto v=MakeVetoGroup(ExchangeOrder::Jacobi,4,1.0,GroupPolicy::NonConvergence::Halve,[](PulseSolver&,PulseSolver& sink){sink.VetoBelow(0.1);});
  std::string e;const bool stepped=v.ok&&v.g->StepMacro(e);
  Check(stepped&&v.g->LastStep().vetoes==1&&v.g->LastStep().halvings==0&&v.g->LastStep().iterations==2,
   "a vetoed stale pass-0 warm start is replaced by pass 1 and accepted",e+" vetoes="+std::to_string(v.g->LastStep().vetoes)+
   " halvings="+std::to_string(v.g->LastStep().halvings)+" iterations="+std::to_string(v.g->LastStep().iterations));
  Check(stepped&&v.sink->LastRate()==0.25&&v.sink->Dose()==0.25/32,"the accepted iterate is the unclipped one");
  Check(v.sink->Context().grouped&&v.sink->Context().implicit&&v.sink->Contexts()==1&&v.source->Context().implicit,
   "members are told the implicit policy once, before Configure");
 }
 // (a): the link converges (pass 1 serves what pass 2 would) but the sink always vetoes.
 {
  auto v=MakeVetoGroup(ExchangeOrder::Jacobi,8,1.0,fail,[](PulseSolver&,PulseSolver& sink){sink.VetoAfter(0);});
  std::string e;const bool stepped=v.ok&&v.g->StepMacro(e);
  Check(!stepped&&v.g->LastStep().vetoRule=='a'&&v.sink->Calls()==1+2&&e.find("rule a")!=std::string::npos,
   "rule (a): a veto that remains once every link converged abandons the attempt",e+" calls="+std::to_string(v.sink->Calls()));
 }
 // (b): Gauss-Seidel (fresh) inputs: pass 1 serves the same bytes as pass 0, so pass 2 would
 // repeat it.  The sink advances twice in the attempt, not subIterations times.
 {
  // A fixed pass count (tolerance 0) never converges a link, so (a) cannot end it first.
  auto v=MakeVetoGroup(ExchangeOrder::GaussSeidel,8,1.0,fail,[](PulseSolver&,PulseSolver& sink){sink.VetoAfter(0);},0.0);
  std::string e;const bool stepped=v.ok&&v.g->StepMacro(e);
  Check(!stepped&&v.g->LastStep().vetoRule=='b'&&v.sink->Calls()==1+2&&e.find("rule b")!=std::string::npos,
   "rule (b): fresh, unchanged inputs abandon the attempt at pass 1",e+" calls="+std::to_string(v.sink->Calls()));
 }
 // (b) at pass 0: a vetoing member with no inputs stops the pass before the next member advances.
 {
  auto v=MakeVetoGroup(ExchangeOrder::GaussSeidel,8,1.0,fail,[](PulseSolver& source,PulseSolver&){source.VetoAfter(0);});
  std::string e;const bool stepped=v.ok&&v.g->StepMacro(e);
  Check(!stepped&&v.g->LastStep().vetoRule=='b'&&v.source->Calls()==1+1&&v.sink->Calls()==1,
   "rule (b): a vetoing member without inputs abandons the attempt at once",e);
 }
 // (c): under-relaxed Jacobi never converges in two passes; the veto lasts to the last pass.
 {
  auto v=MakeVetoGroup(ExchangeOrder::Jacobi,2,0.5,fail,[](PulseSolver&,PulseSolver& sink){sink.VetoAfter(0);});
  std::string e;const bool stepped=v.ok&&v.g->StepMacro(e);
  Check(!stepped&&v.g->LastStep().vetoRule=='c'&&v.sink->Calls()==1+2&&e.find("rule c")!=std::string::npos,
   "rule (c): the last pass abandons a vetoed attempt",e);
 }
 // Staggered: one pass, so a veto is rule (c) at once; members are told the policy.
 {
  auto v=MakeVetoGroup(ExchangeOrder::GaussSeidel,1,1.0,fail,[](PulseSolver&,PulseSolver& sink){sink.VetoAfter(0);});
  std::string e;const bool stepped=v.ok&&v.g->StepMacro(e);
  Check(!stepped&&v.g->LastStep().vetoRule=='c'&&v.sink->Calls()==2&&v.sink->Context().grouped&&!v.sink->Context().implicit,
   "staggered: a veto abandons the single pass; members are told the staggered policy",e);
 }
}
// A veto that lets the pass go on must not turn a later member's hard failure into a
// retried veto: the step fails at once, unhalved, with the member's own error.
void VetoThenHardFailure()
{
 // Sink first: its Jacobi-like input (the source steps after it) is not fresh, so its veto at
 // pass 0 lets the pass go on; the source then fails hard.
 auto v=MakeVetoGroup(ExchangeOrder::GaussSeidel,8,1.0,GroupPolicy::NonConvergence::Halve,
  [](PulseSolver& source,PulseSolver& sink){sink.VetoAfter(0);source.FailFrom(0);},1e-8,true);
 std::string e;const bool stepped=v.ok&&v.g->StepMacro(e);
 Check(!stepped&&e.find("solver diverged")!=std::string::npos&&v.g->LastStep().halvings==0&&v.g->LastStep().vetoes==1&&
  v.source->Calls()==1+1,"a hard failure after a continued veto fails the step, not retried as a veto",e);
}
// Phase 3: the group ledger sums the carries each member banks, after every accepted step.
void CarryLedger()
{
 auto v=MakeVetoGroup(ExchangeOrder::GaussSeidel,1,1.0,GroupPolicy::NonConvergence::Fail,[](PulseSolver& source,PulseSolver& sink){source.ReportCarry(0.5);sink.ReportCarry(2.0);});
 std::string e;
 for(int step=1;step<=3;++step){
  const bool stepped=v.ok&&v.g->StepMacro(e);
  const auto& r=v.g->LastStep();
  const double t=step/32.0;
  Check(stepped&&r.carries.size()==2&&r.carries[0].first=="source"&&r.carries[1].first=="sink"&&
   r.carryTotal.massKG==2.5*t&&r.carryTotal.enthalpyJ==-5.0*t&&r.carryTotal.momentumKGMPerS[2]==7.5*t&&
   r.carryTotal.momentumKGMPerS[0]==0&&r.carryTotal.radiationJ==2.5,"the group ledger sums every member's banked carries after each step",e);
 }
 auto none=MakeVetoGroup(ExchangeOrder::GaussSeidel,1,1.0,GroupPolicy::NonConvergence::Fail,[](PulseSolver&,PulseSolver&){});
 Check(none.ok&&none.g->StepMacro(e)&&none.g->LastStep().carries.empty()&&none.g->LastStep().carryTotal.massKG==0,"members without carries leave the ledger empty",e);
}
// Phase 3: fire+parcels coupling evidence is registered for every multiphase kind and stays
// preview (no owner-chosen case); a plain direct coupling still has none.
void FireParcelsEvidence()
{
 for(const char* kind:{"continuum_sources+medium_state","bed_deposition+continuum_sources+medium_state",
  "medium_state+species_source_router","bed_deposition+medium_state+species_source_router","continuum_sources"}){
  Evidence ev;std::string e;
  Check(CouplingEvidence(kind,ev,e)&&ev.fidelity=="preview"&&ev.cases.empty()&&ev.scope.find("owner-pending")!=std::string::npos,
   std::string("fire+parcels coupling evidence is registered and preview: ")+kind,e);
 }
 Evidence ev;std::string e;
 Check(!CouplingEvidence("species_source_router",ev,e)&&!CouplingEvidence("direct",ev,e),"the router alone and a plain direct coupling are not fire+parcels");
 // The seed reaches a coupled member's description: a direct medium_state exchange names its
 // kind, and the member's limit and scope carry the owner-pending text.
 {
  auto v=MakeVetoGroup(ExchangeOrder::GaussSeidel,8,1.0,GroupPolicy::NonConvergence::Fail,
   [](PulseSolver& source,PulseSolver& sink){source.Quantity("medium_state");sink.Quantity("medium_state");},1e-8);
  const auto* d=v.ok?v.g->Description("sink"):nullptr;
  // (The test members are not predictive themselves, so the limit names that first; the
  // scope still carries the coupling's own evidence text.)
  Check(d&&v.g->MemberFidelity("sink")=="preview"&&d->evidence.scope.find("Coupled in a co-stepping group (medium_state")!=std::string::npos&&
   d->evidence.scope.find("owner-pending")!=std::string::npos,
   "the seeded fire+parcels evidence reaches the member's scope",d?d->evidence.scope:std::string("group"));
 }
 // The owner's real evidence replaces the seed (registered before the groups that need it);
 // only a non-seed registration is final.
 Check(RegisterCouplingEvidence("bed_deposition+medium_state",[](Evidence& ev,std::string&){
   EvidenceCase c;c.id="owner-case";c.error=0;c.tolerance=1;c.passed=true;c.digest=EvidenceDigest(c.id,V::MapValue({}),0,1,true);
   ev.fidelity="predictive";ev.cases={c};ev.scope="owner evidence";return true;},e)&&
  CouplingEvidence("bed_deposition+medium_state",ev,e)&&ev.fidelity=="predictive"&&ev.scope=="owner evidence",
  "the owner's evidence replaces the fire+parcels seed",e);
 Check(!RegisterCouplingEvidence("bed_deposition+medium_state",[](Evidence&,std::string&){return true;},e),
  "a real coupling registration is not replaced");
}
int main(){
 for(double fps:{24.0,30.0,32.0})for(double amplitude:{0.25,-0.25})for(bool implicit:{false,true})for(bool fresh:{false,true})TerminalPulse(fps,amplitude,implicit,fresh);
	StrandedCarry();
 RevCgCarryRollback(false);RevCgCarryRollback(true);StartOfStepDose();StateOnlyVeto();
 FixedSurfaceDomain(); SurfaceDeposition(false);SurfaceDeposition(true);
 CanonicalBricks();VetoRollback();SpeciesRouter();InactiveTransferSupport();ObserverAcceptedFrame();
 ImplicitVetoSemantics();VetoThenHardFailure();CarryLedger();FireParcelsEvidence();
 {std::string e;auto transfer=Make(32,0.25,false,false,false,true,true,true);for(int i=0;i<6;++i)Check(transfer.group->StepMacro(e),"generic carry transfer step",e);Check(transfer.sink->Dose()==0.25/32&&transfer.sink->Momentum()==-8.0*0.25/(32*32),"in-flight trapezoidal gravity closes exactly");}
 for(double fps:{32.0,30.0})for(double amplitude:{0.123456789,-0.123456789})for(bool implicit:{false,true})for(bool fresh:{false,true})Pulse(fps,amplitude,implicit,fresh);
 std::string e;auto steady=Make(32,0.25,true,false,true);Check(steady.group->StepMacro(e)&&steady.group->StepMacro(e),"steady implicit steps",e);Check(steady.group->LastStep().iterations==1,"implicit steady state converges in one warm-start pass");
 auto legacy=Make(20,0.25,false,true,false,true,false);Check(legacy.group->StepMacro(e)&&legacy.group->Time()==0.05,"legacy group retains exact non-dyadic time",e);
 std::cout<<"SimulationGroupDoseTest: "<<failures<<" failed\n";return failures?1:0;
}
