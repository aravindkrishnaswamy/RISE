//////////////////////////////////////////////////////////////////////
//
//  HyLIoSForwardTransportTest.cpp
//  Consolidated HyLIoS forward transport, complex layout, and direction precision tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cfenv>
#include "../src/Library/Materials/HyLIoS/HyLIoSForwardTransport.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <string>
#include <stdexcept>
#include <vector>
#include "../src/Library/Materials/HyLIoS/HyLIoSForwardExperiment.h"
#include "../src/Library/Materials/HyLIoS/HyLIoSOptics.h"
#include <iomanip>

// ============================================================================
//  Sub-suite: HyLIoSForwardTransportTest (from HyLIoSForwardTransportTest.cpp)
// ============================================================================
namespace Suite_HyLIoSForwardTransportTest {

using namespace RISE::HyLIoS;
namespace {
int checks=0;
void Check(bool value,const char* message) {++checks;if(!value) throw std::runtime_error(message);}
void Near(double actual,double expected,double tolerance,const char* message) {Check(std::abs(actual-expected)<=tolerance,message);}
template<class F> void Reject(F f,const char* message) {bool rejected=false;try {f();}catch(const std::invalid_argument&){rejected=true;}Check(rejected,message);}
struct Random: RISE::ISampler {
    std::uint64_t bits,draws=0;explicit Random(std::uint64_t seed):bits(seed){}
    double Get1D() override {++draws;bits+=0x9e3779b97f4a7c15ULL;auto z=bits;z=(z^(z>>30))*0xbf58476d1ce4e5b9ULL;z=(z^(z>>27))*0x94d049bb133111ebULL;z^=z>>31;return static_cast<double>(z>>11)*0x1p-53;}
    RISE::Point2 Get2D() override {return {Get1D(),Get1D()};}
};
struct Sequence: RISE::ISampler {
    std::vector<double> values;std::size_t index=0;explicit Sequence(std::initializer_list<double> v):values(v){}
    double Get1D() override {if(index==values.size()) throw std::runtime_error("script exhausted");return values[index++];}
    RISE::Point2 Get2D() override {return {Get1D(),Get1D()};}
};
struct Fixed: Random {using Random::Random;bool HasFixedDimensionBudget()const override{return true;}};
std::array<ForwardLayer,6> Layers(double absorption=0,double index=1) {std::array<ForwardLayer,6> l{};for(auto& v:l) v={.001,absorption,index,std::nullopt};return l;}
std::array<SlabLayer,6> Slabs(double absorption=0,double index=1) {std::array<SlabLayer,6> l{};for(auto& v:l) v={.001,absorption,index};return l;}
std::array<ForwardLayer,6> Particles(double host=0,double particle=0,double radius=.0001) {
    auto l=Layers(host);l[0].organelle=ForwardOrganelle{ForwardOrganization::IndividualSpheroids,.2,radius,radius,particle,1};return l;
}
ForwardState Enter(const HyLIoSForwardTransport& k,SlabVector p={0,0,0},SlabVector d={0,0,1}) {
    auto s=k.Begin(p,d);auto e=s.PendingBoundary();k.ResumeBoundary(s,e.token,SampleSlabSmoothDielectric(e,.9));return s;
}
ForwardState Run(const HyLIoSForwardTransport& k,RISE::ISampler& rng,std::size_t quantum=1000) {
    auto s=k.Begin({0,0,0},{0,0,1});for(int calls=0;calls<100000;++calls) {
        const auto r=k.Advance(s,rng,quantum);if(r.kind==ForwardAdvanceKind::Terminal)return s;
        if(r.kind==ForwardAdvanceKind::OuterBoundaryEncounter){auto e=s.PendingBoundary();k.ResumeBoundary(s,e.token,SampleSlabSmoothDielectric(e,rng.Get1D()));}
    }std::cerr<<"phase="<<static_cast<int>(s.Phase())<<" layer="<<s.Layer()<<" accepted="<<s.Counters().acceptedParticles<<" reject="<<s.Counters().overlapRejections<<" containment="<<s.Counters().containmentRejections<<" z="<<s.Position().z<<" dz="<<s.Direction().z<<"\n";throw std::runtime_error("unfinished history");
}
SlabState RunSlab(const HyLIoSSlabTransport& k,RISE::ISampler& rng) {
    auto s=k.Begin({0,0,0},{0,0,1});for(int calls=0;calls<10000;++calls){auto r=k.Advance(s,rng,1000);if(r.kind==SlabAdvanceKind::Terminal)return s;if(r.kind==SlabAdvanceKind::OuterBoundaryEncounter){auto e=s.PendingBoundary();k.ResumeBoundary(s,e.token,SampleSlabSmoothDielectric(e,rng.Get1D()));}}throw std::runtime_error("unfinished slab");
}
double Sum(const std::array<double,6>& a){double s=0;for(double v:a)s+=v;return s;}
double Absorbed(const ForwardState& s){return Sum(s.HostAbsorbedByLayer())+Sum(s.ParticleAbsorbedByLayer());}
bool Returned(const ForwardState& s){return s.Termination()==ForwardTermination::SubsurfaceReturn||s.Termination()==ForwardTermination::ExternalReflection;}
struct Moments {double sum=0,sum2=0;std::size_t n=0;void Add(double x){sum+=x;sum2+=x*x;++n;}double Mean()const{return sum/static_cast<double>(n);}double SE()const{return std::sqrt(std::max(0.,(sum2-sum*sum/static_cast<double>(n))/static_cast<double>(n-1)/static_cast<double>(n)));}};
void ExactControls() {
    HyLIoSForwardTransport k(Layers(),1400,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);Random rng(4);
    for(int i=0;i<100;++i){auto s=Run(k,rng);Check(Returned(s)&&s.Weight()==1&&Absorbed(s)==0,"matched vacuum conserves power");Near(s.Counters().pathLengthMetres,.006*(1+1/std::abs(s.Direction().z)),1e-16,"six layer geometric path oracle");Check(s.Counters().acceptedParticles==0&&s.Counters().fiberEvents==0,"zero rates remove both processes");}
    auto s=k.Begin({0,0,0},{0,0,1});Fixed fixed(3);Reject([&]{k.Advance(s,fixed,1);},"fixed budget refused");Check(fixed.draws==0,"fixed budget refusal consumes no RNG");
    const auto e=s.PendingBoundary();Random noDraw(7);k.Advance(s,noDraw,100);Check(noDraw.draws==0,"pending boundary does not draw");
    Reject([&]{k.ResumeBoundary(s,e.token+1,SampleSlabSmoothDielectric(e,.5));},"token mismatch rejected");
    k.Cancel(s);Check(s.Termination()==ForwardTermination::Cancelled&&s.Weight()==1&&Absorbed(s)==0,"cancelled work is unresolved live power");
    Reject([&]{k.Begin({1e10,0,0},{0,0,1});},"scene translation must remain outside microscopic kernel");
    auto invalid=Layers();invalid[0].organelle=ForwardOrganelle{ForwardOrganization::UnsupportedComplexes,0,.0001,.0001,0,1};
    Reject([&]{HyLIoSForwardTransport bad(invalid,550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);},"complexes explicitly unsupported even at zero authored fraction");
    invalid=Particles(0,0,.0005);Reject([&]{HyLIoSForwardTransport bad(invalid,550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);},"minimum diameter cannot fit layer");
    auto a=Enter(k);Sequence badSample{1};k.Advance(a,badSample,1);Check(a.Termination()==ForwardTermination::InvalidSample&&a.Weight()==1&&Absorbed(a)==0,"invalid RNG is not absorption");
}
void AbsorbedTallyOverflow() {
    // A weighted round trip leaves a finite host absorption tally. A caller's
    // valid boundary proposal then promotes live power close to DBL_MAX and
    // sends it into an absorbing tangent, which samples complete absorption.
    // The final addition must fail before changing tally or live power.
    HyLIoSForwardTransport k(Layers(1),1400,1,0,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    auto s=k.Begin({0,0,0},{0,0,1});auto e=s.PendingBoundary();
    k.ResumeBoundary(s,e.token,{BoundaryAction::Transmit,SlabSide::Interior,{0,0,1},1e308});
    Sequence roundTrip{.5,.5,.5,.5,.5,0,0,.5,.5,.5,.5,.5};k.Advance(s,roundTrip,12);
    Check(s.HasPendingBoundary(),"hylios_absorbed_tally_overflow reaches return boundary");
    const double before=s.HostAbsorbedByLayer()[0];
    Check(std::isfinite(before)&&before>0,"hylios_absorbed_tally_overflow starts with finite nonzero tally");
    e=s.PendingBoundary();k.ResumeBoundary(s,e.token,{BoundaryAction::Reflect,SlabSide::Interior,{1,0,0},std::numeric_limits<double>::max()/s.Weight()});
    const double live=s.Weight();Check(std::isfinite(live)&&live>1e308,"hylios_absorbed_tally_overflow starts with finite live weight");
    Sequence absorb{.5};k.Advance(s,absorb,1);
    Check(s.Termination()==ForwardTermination::NumericalFailure,"hylios_absorbed_tally_overflow is numerical failure, not physical absorption");
    Check(s.HostAbsorbedByLayer()[0]==before&&std::isfinite(s.HostAbsorbedByLayer()[0]),"hylios_absorbed_tally_overflow preserves finite prior tally");
    Check(s.Weight()==live,"hylios_absorbed_tally_overflow preserves unresolved live weight");
    Check(s.FailureDetail()==ForwardFailureDetail::ArithmeticOrGeometry,"hylios_absorbed_tally_overflow retains arithmetic diagnostic");
    std::cout<<"PASS hylios_absorbed_tally_overflow\n";
}
void ParticleOracles() {
    constexpr double radius=.0001,rate=3*.2/(4*radius),distance=.0003;
    HyLIoSForwardTransport k(Particles(200,1000),1400,1,0,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    auto s=Enter(k);Sequence travel{-std::expm1(-rate*distance)};k.Advance(s,travel,1);
    Check(s.Phase()==ForwardPhase::CandidatePlacement&&s.Counters().acceptedParticles==0,"candidate placement phase freezes event");
    Sequence place{.5,0,0,0};k.Advance(s,place,1);Check(s.Phase()==ForwardPhase::ParticleChord&&s.Counters().acceptedParticles==1,"area uniform centre ray accepted");
    Sequence exit{.5};k.Advance(s,exit,1);
    Near(s.Counters().particlePathLengthMetres[0],2*radius,2e-19,"sphere central real chord");
    Near(s.Counters().hostPathLengthMetres[0],distance,2e-19,"distance is particle entry not centre");
    Near(s.Weight(),std::exp(-.06-.2),2e-15,"host and particle Beer each exactly once");
    Near(s.HostAbsorbedByLayer()[0],-std::expm1(-.06),2e-15,"host absorption excludes organelle chord");
    Near(s.ParticleAbsorbedByLayer()[0],std::exp(-.06)*(-std::expm1(-.2)),2e-15,"separate particle absorption tally");
    Near(Absorbed(s)+s.Weight(),1,2e-15,"weighted partial history conservation");
    Sequence none{};k.Advance(s,none,1);Check(s.Phase()==ForwardPhase::BulkFlight&&none.index==0,"1400nm forward delta consumes no angular RNG");
    // True spheroid exclusion uses the accepted predecessor, never a rejected
    // proposal. A second off-centre sphere at the previous exit overlaps it.
    HyLIoSForwardTransport overlapKernel(Particles(),1400,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    auto overlapState=Enter(overlapKernel);Sequence ot{.3};overlapKernel.Advance(overlapState,ot,1);
    Sequence op{.5,0,0,0};overlapKernel.Advance(overlapState,op,1);Sequence oe{.5};overlapKernel.Advance(overlapState,oe,1);
    Sequence od{};overlapKernel.Advance(overlapState,od,1);Sequence oz{-std::expm1(-rate*1e-6)};overlapKernel.Advance(overlapState,oz,1);
    Sequence ob{.5,0,.9,0};overlapKernel.Advance(overlapState,ob,1);
    Check(overlapState.Counters().overlapRejections==1&&overlapState.Counters().acceptedParticles==1&&overlapState.Phase()==ForwardPhase::CandidatePlacement,"true predecessor overlap rejects without replacing predecessor");
    Sequence og{.5,0,0,0};overlapKernel.Advance(overlapState,og,1);
    Check(overlapState.Counters().acceptedParticles==2,"nonoverlapping retry tested against original accepted predecessor");
    HyLIoSForwardTransport nullKernel(Particles(),1400,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    auto nullState=Enter(nullKernel);Sequence nt{-std::expm1(-rate*.00001)};nullKernel.Advance(nullState,nt,1);
    Sequence np{.5,0,.99,0};nullKernel.Advance(nullState,np,1);
    Check(nullState.Phase()==ForwardPhase::BulkFlight&&nullState.Counters().nullPlacements==1&&nullState.Counters().acceptedParticles==0&&nullState.Weight()==1,"explicit null collision consumes rejected event without inventing absorption");
    auto zeroNull=Enter(nullKernel);Sequence zn{0};nullKernel.Advance(zeroNull,zn,1);Sequence zp{.5,0,.99,0};nullKernel.Advance(zeroNull,zp,1);
    Check(zeroNull.Phase()==ForwardPhase::BulkFlight&&zeroNull.Counters().workUnits==2,"zero uniform null placement uses bounded two phase work");
    // Fixed candidate near a boundary: first projected point cannot fit; retry
    // keeps the physical event, weight and sampled free-flight unchanged.
    HyLIoSForwardTransport c(Particles(),1400,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);auto p=Enter(c);
    Sequence early{-std::expm1(-rate*.00001)};c.Advance(p,early,1);const auto before=p.Position();
    Sequence reject{.5,0,.99,0};c.Advance(p,reject,1);Check(p.Counters().containmentRejections==1&&p.Phase()==ForwardPhase::CandidatePlacement,"whole sphere containment rejection");
    Check(p.Position().z==before.z&&p.Counters().hostPathLengthMetres[0]==before.z,"placement rejection freezes distance");
    Sequence accept{.5,0,0,0};c.Advance(p,accept,1);Check(p.Counters().acceptedParticles==1&&p.Counters().placementAttempts==2,"bounded retry resumes same candidate");
    auto boundary=Enter(c);Sequence zero{0};c.Advance(boundary,zero,1);Check(boundary.Termination()==ForwardTermination::UnplaceableBoundaryCandidate&&boundary.Weight()==1&&Absorbed(boundary)==0,"U0 impossible boundary placement retains unresolved weight");
    // Force grazing exit then an exponential forward direction pointing inward.
    HyLIoSForwardTransport reentry(Particles(),550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);auto base=Enter(reentry);
    Sequence tr{-std::expm1(-rate*distance)};reentry.Advance(base,tr,1);Sequence pl{.5,0,.9999,0};reentry.Advance(base,pl,1);Sequence ex{.5};reentry.Advance(base,ex,1);
    bool found=false;for(int az=0;az<64;++az){auto trial=base;Sequence angle{.5,.5,0,static_cast<double>(az)/64};reentry.Advance(trial,angle,1);if(trial.Termination()==ForwardTermination::ForwardPerturbationReentry){found=true;Check(trial.Weight()==1&&Absorbed(trial)==0,"forced postexit reentry retains power without absorption");Check(trial.Direction().x!=base.Direction().x||trial.Direction().y!=base.Direction().y||trial.Direction().z!=base.Direction().z,"unresolved reentry retains sampled direction");break;}}
    Check(found,"synthetic grazing reentry topology exercised");
    // Physical axes + layer lengths scale together; optical rates scale inversely.
    auto scaled=Particles(100,500,.0002);for(auto& l:scaled)l.thicknessMetres*=2;
    HyLIoSForwardTransport scale(scaled,1400,1,0,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);auto q=Enter(scale);Sequence tq{-std::expm1(-rate*distance)};scale.Advance(q,tq,1);Sequence pq{.5,0,0,0};scale.Advance(q,pq,1);Sequence eq{.5};scale.Advance(q,eq,1);
    Near(q.Weight(),s.Weight(),3e-15,"physical length coefficient scaling identity");
}
void DiscardAfterScatterControls() {
    constexpr double radius=.0001,rate=1500,entry=.0003,gap=1e-6,host=200,particle=1000;
    const auto layers=Particles(host,particle);
    for(auto policy:{ForwardPostScatterPolicy::DiagnosticRetainParticleV1,ForwardPostScatterPolicy::DiscardAfterScatterV1}) {
        HyLIoSForwardTransport k(layers,550,1,0,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::NullCollisionPlacementV1,policy);
        auto s=Enter(k);Sequence travel{-std::expm1(-rate*entry)};k.Advance(s,travel,1);
        Sequence place{.5,0,0,0};k.Advance(s,place,1);Sequence exit{.5};k.Advance(s,exit,1);
        const double before=s.Weight(),particleAbsorbed=s.ParticleAbsorbedByLayer()[0];
        // Central sphere's exit normal is +z. This valid unconditioned polar
        // proposal has theta > pi/2, so its inward classification is independent
        // of the transport's geometry and classification implementation.
        Sequence angle{.99995,.99995,0,0};k.Advance(s,angle,1);
        constexpr double pi=3.141592653589793238462643383279502884;
        const double theta=-(5*pi/180)*2*std::log1p(-.99995);
        Check(theta>pi/2&&theta<pi,"hylios_discard_after_scatter forced proposal has independent inward geometry");
        Near(s.Direction().z,std::cos(theta),2e-15,"hylios_discard_after_scatter retains full polar draw");
        Check(angle.index==4&&s.Counters().inwardPostExitEvents==1,"hylios_discard_after_scatter counts one inward event without resampling");
        Check(s.Weight()==before&&s.ParticleAbsorbedByLayer()[0]==particleAbsorbed,"hylios_discard_after_scatter angular event adds no absorption");
        if(policy==ForwardPostScatterPolicy::DiagnosticRetainParticleV1) {
            Check(s.Termination()==ForwardTermination::ForwardPerturbationReentry,"diagnostic post-scatter retains unresolved inward event");
            continue;
        }
        Check(s.Termination()==ForwardTermination::None&&s.Phase()==ForwardPhase::BulkFlight,"hylios_discard_after_scatter resumes host even inward");
        // For the central sphere, the discarded interior ends at distance
        // -2*r*dz. Both host steps below are strictly inside its former volume.
        Check(2*gap < -2*radius*s.Direction().z,"hylios_discard_after_scatter host probes lie in former particle interior");
        for(int event=1;event<=2;++event) {
            Sequence next{-std::expm1(-rate*gap)};k.Advance(s,next,1);
            Near(s.Counters().hostPathLengthMetres[0],entry+event*gap,2e-18,"hylios_discard_after_scatter former interior is exact host distance");
            Near(s.Counters().particlePathLengthMetres[0],2*radius,2e-19,"hylios_discard_after_scatter never adds another particle chord");
            Near(s.Weight(),before*std::exp(-host*event*gap),3e-15,"hylios_discard_after_scatter former interior uses host Beer coefficient");
            Near(s.HostAbsorbedByLayer()[0],-std::expm1(-host*entry)+before*(-std::expm1(-host*event*gap)),3e-15,"hylios_discard_after_scatter host owns former interior absorption");
            Check(s.ParticleAbsorbedByLayer()[0]==particleAbsorbed,"hylios_discard_after_scatter former interior has no extra particle absorption");
            // A central new sphere entered inside the old sphere overlaps the
            // retained predecessor. Each rejected proposal is a null placement.
            Sequence overlap{.5,0,0,0};k.Advance(s,overlap,1);
            Check(s.Counters().overlapRejections==static_cast<std::uint64_t>(event)&&s.Counters().acceptedParticles==1&&s.Counters().nullPlacements==static_cast<std::uint64_t>(event),"hylios_discard_after_scatter retains accepted predecessor through rejected candidates");
        }
    }
    HyLIoSForwardTransport delta(layers,1400,1,0,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    auto d=Enter(delta);Sequence tr{.3};delta.Advance(d,tr,1);Sequence pl{.5,0,0,0};delta.Advance(d,pl,1);Sequence ex{.5};delta.Advance(d,ex,1);Sequence noAngular{};delta.Advance(d,noAngular,1);
    Check(noAngular.index==0&&d.Phase()==ForwardPhase::BulkFlight&&d.Counters().inwardPostExitEvents==0,"discard 1400nm delta consumes no angular draws");
    Reject([&]{HyLIoSForwardTransport bad(layers,550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,static_cast<ForwardPostScatterPolicy>(-1));},"invalid explicit post-scatter policy refused");
    std::cout<<"PASS hylios_discard_after_scatter exact controls\n";
}
void AnalogSphereSurvival() {
    auto layers=Particles(0,2500);HyLIoSForwardTransport k(layers,1400,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    Random rng(87878);int survivors=0;constexpr int count=20000;
    for(int i=0;i<count;++i) {
        auto s=Enter(k);Sequence travel{.3};k.Advance(s,travel,1);Sequence place{.5,0,0,0};k.Advance(s,place,1);k.Advance(s,rng,1);
        if(s.Termination()==ForwardTermination::None)++survivors;
        else Check(s.Termination()==ForwardTermination::Absorbed&&s.ParticleAbsorbedByLayer()[0]==1&&s.HostAbsorbedByLayer()[0]==0,"analog sphere absorption is counted exactly once");
    }
    const double expected=std::exp(-.5),mean=static_cast<double>(survivors)/count;
    Check(std::abs(mean-expected)<=5*std::sqrt(expected*(1-expected)/count),"analog central sphere survival matches independent Beer oracle");
    // Rotating launch azimuth about the layer normal leaves a central sphere
    // chord and separate absorption unchanged.
    HyLIoSForwardTransport weighted(Particles(20,2500),1400,1,0,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    auto a=Enter(weighted,{0,0,0},{.2,.3,std::sqrt(.87)}),b=Enter(weighted,{0,0,0},{-.3,.2,std::sqrt(.87)});
    Sequence ta{.3},tb{.3};weighted.Advance(a,ta,1);weighted.Advance(b,tb,1);Sequence pa{.5,0,0,0},pb{.5,0,0,0};weighted.Advance(a,pa,1);weighted.Advance(b,pb,1);Sequence ea{.5},eb{.5};weighted.Advance(a,ea,1);weighted.Advance(b,eb,1);
    Near(a.Weight(),b.Weight(),1e-15,"sphere transport rotates about planar normal");Near(a.Counters().particlePathLengthMetres[0],.0002,1e-18,"oblique sphere chord uses real path not layer depth");
}
void SingleSphereReentryProbability() {
    for(auto policy:{ForwardPostScatterPolicy::DiagnosticRetainParticleV1,ForwardPostScatterPolicy::DiscardAfterScatterV1}) {
        HyLIoSForwardTransport k(Particles(),550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,policy);
        Random rng(987123);constexpr int count=100000;int reentries=0,failures=0;
        constexpr double rate=1500,distance=.0003;
        for(int trial=0;trial<count;++trial) {
            auto s=Enter(k);Sequence travel{-std::expm1(-rate*distance)};k.Advance(s,travel,1);
            k.Advance(s,rng,1);k.Advance(s,rng,1);
            while(s.Termination()==ForwardTermination::None&&s.Phase()==ForwardPhase::ForwardPerturbation)k.Advance(s,rng,1);
            reentries+=static_cast<int>(s.Counters().inwardPostExitEvents);
            const auto expectedTermination=policy==ForwardPostScatterPolicy::DiagnosticRetainParticleV1&&s.Counters().inwardPostExitEvents>0 ? ForwardTermination::ForwardPerturbationReentry : ForwardTermination::None;
            failures+=s.Termination()!=expectedTermination;
            Check(s.Weight()==1&&Absorbed(s)==0,"matched first-sphere inward event keeps unit live power under both policies");
        }
        // Independent geometric integral: uniform projected sphere hits give
        // P(inward|theta)=(1-cos(theta))/2. Integrating against the normalized
        // exp(-theta/t)*sin(theta) polar law yields this exact probability.
        constexpr double pi=3.141592653589793238462643383279502884;
        const double t=5*pi/180;
        const double expected=(1-(1+t*t)/(1+4*t*t)*std::tanh(pi/(2*t)))/2;
        const double observed=static_cast<double>(reentries)/count;
        const double standardError=std::sqrt(expected*(1-expected)/count);
        Check(failures==0,"single matched sphere obeys explicit post-scatter policy without numerical/placement failures");
        Check(std::abs(observed-expected)<=5*standardError,"single sphere inward count matches independent projected-area angular integral under both policies");
        std::cout<<"sphere inward policy="<<static_cast<int>(policy)<<" n="<<count<<" count="<<reentries<<" observed="<<observed<<" exact="<<expected<<" SE="<<standardError<<" failures="<<failures<<'\n';
    }
}
void AbsorbingMismatchedSphereEstimators(double wavelength,ForwardPostScatterPolicy policy) {
    auto layers=Particles(40,2000);layers[0].organelle->realIOR=1.7;
    HyLIoSForwardTransport analog(layers,wavelength,1,500,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,policy);
    HyLIoSForwardTransport weighted(layers,wavelength,1,500,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::NullCollisionPlacementV1,policy);
    Moments analogReturn,weightedReturn,analogHost,weightedHost,analogParticle,weightedParticle;
    constexpr int count=12000;std::uint64_t analogReflections=0,weightedReflections=0;
    int analogRepeated=0,weightedRepeated=0,failures=0;std::uint64_t inwardEvents=0;
    for(int seed=1;seed<=count;++seed) {
        Random ra(static_cast<std::uint64_t>(seed)*23+9087),rw(static_cast<std::uint64_t>(seed)*31+2345);
        const auto a=Run(analog,ra),w=Run(weighted,rw);
        failures+=!(Returned(a)||a.Termination()==ForwardTermination::Absorbed);
        failures+=!(Returned(w)||w.Termination()==ForwardTermination::Absorbed);
        analogReturn.Add(Returned(a)?a.Weight():0);weightedReturn.Add(Returned(w)?w.Weight():0);
        analogHost.Add(Sum(a.HostAbsorbedByLayer()));weightedHost.Add(Sum(w.HostAbsorbedByLayer()));
        analogParticle.Add(Sum(a.ParticleAbsorbedByLayer()));weightedParticle.Add(Sum(w.ParticleAbsorbedByLayer()));
        inwardEvents+=a.Counters().inwardPostExitEvents+w.Counters().inwardPostExitEvents;
        analogReflections+=a.Counters().particleReflections;weightedReflections+=w.Counters().particleReflections;
        analogRepeated+=a.Counters().particleReflections>=2;weightedRepeated+=w.Counters().particleReflections>=2;
        Near(Absorbed(w)+w.Weight(),1,256*std::numeric_limits<double>::epsilon()*static_cast<double>(w.Counters().flights+1),"absorbing mismatched weighted host/particle accounting");
    }
    const auto Agreement=[](const Moments& a,const Moments& b){return std::abs(a.Mean()-b.Mean())<=5*std::hypot(a.SE(),b.SE());};
    Check(failures==0,"absorbing mismatched sphere estimators finish every history");
    Check(analogReflections>0&&weightedReflections>0&&analogRepeated>0&&weightedRepeated>0,"absorbing mismatched sphere exercises repeated internal reflections and chords");
    Check(Agreement(analogReturn,weightedReturn),"absorbing mismatched sphere escaped power agrees within combined sampling SE");
    Check(Agreement(analogHost,weightedHost),"absorbing mismatched sphere host absorption agrees within combined sampling SE");
    Check(Agreement(analogParticle,weightedParticle),"absorbing mismatched sphere particle absorption agrees within combined sampling SE");
    if(wavelength==550) Check(inwardEvents>0,"visible discard estimator agreement includes completed inward post-exit events");
    std::cout<<"absorbing mismatched sphere wavelength="<<wavelength<<" policy="<<static_cast<int>(policy)<<" inward="<<inwardEvents<<" n="<<count
        <<" R_analog="<<analogReturn.Mean()<<" SE="<<analogReturn.SE()<<" R_weighted="<<weightedReturn.Mean()<<" SE="<<weightedReturn.SE()
        <<" hostA_analog="<<analogHost.Mean()<<" SE="<<analogHost.SE()<<" hostA_weighted="<<weightedHost.Mean()<<" SE="<<weightedHost.SE()
        <<" particleA_analog="<<analogParticle.Mean()<<" SE="<<analogParticle.SE()<<" particleA_weighted="<<weightedParticle.Mean()<<" SE="<<weightedParticle.SE()
        <<" reflections_analog="<<analogReflections<<" reflections_weighted="<<weightedReflections
        <<" repeated_histories_analog="<<analogRepeated<<" repeated_histories_weighted="<<weightedRepeated<<" failures="<<failures<<'\n';
}
void FiberAndReflection() {
    HyLIoSForwardTransport k(Layers(),1400,1,1e8,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);auto s=Enter(k);
    Sequence interfaces{.5,.5,.5,.5};k.Advance(s,interfaces,4);Check(s.Layer()==4&&s.Counters().fiberPasses==1,"PD actual entry starts one pass");
    Sequence fiber{.5};k.Advance(s,fiber,1);Check(s.FiberUsedThisPass()&&s.Counters().fiberEvents==1,"fiber event marks pass before perturbation");
    Sequence normal{.999999,0,0};k.Advance(s,normal,1);Check(s.Phase()==ForwardPhase::BulkFlight,"Rayleigh one proposal resumes bulk");
    Sequence outgoing{.5};k.Advance(s,outgoing,1);Check(s.Layer()==5&&!s.FiberUsedThisPass(),"actual PD exit clears eligibility state");
    Sequence bottom{0,0};k.Advance(s,bottom,1);Sequence returnInterface{.5};k.Advance(s,returnInterface,1);Check(s.Layer()==4&&s.Counters().fiberPasses==2,"actual PD reentry starts second pass");
    Sequence second{.5};k.Advance(s,second,1);Check(s.Counters().fiberEvents==2,"one fiber event eligible on second pass");
    auto layers=Layers();layers[4].realIOR=1.5;HyLIoSForwardTransport refl(layers,1400,1,1e8,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);auto r=Enter(refl);
    Sequence entry{.5,.5,.5,.5};refl.Advance(r,entry,4);Sequence f{.5};refl.Advance(r,f,1);Sequence ray{.999999,0,0};refl.Advance(r,ray,1);
    Sequence reflect{0};refl.Advance(r,reflect,1);Check(r.Layer()==4&&r.FiberUsedThisPass()&&r.Counters().fiberEvents==1&&r.Counters().fiberPasses==1,"internal Fresnel reflection never resets fiber pass");
    // A high-index particle must reflect once at exit and perturb around the
    // specular reflected direction. No second Fresnel occurs in that proposal.
    auto parts=Particles();parts[0].organelle->realIOR=2;HyLIoSForwardTransport pk(parts,1400,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);auto p=Enter(pk);
    Sequence d{.3};pk.Advance(p,d,1);Sequence place{.5,0,0,0};pk.Advance(p,place,1);Sequence reflection{0};pk.Advance(p,reflection,1);
    Check(p.Counters().particleReflections==1&&p.Phase()==ForwardPhase::ReflectedPerturbation,"particle exit Fresnel reflects once");
    Sequence inward{0,0};pk.Advance(p,inward,1);Check(p.Phase()==ForwardPhase::ParticleChord,"conditional inward proposal obtains new real chord");Sequence transmission{.9};pk.Advance(p,transmission,1);
    Near(p.Counters().particlePathLengthMetres[0],.0004,1e-18,"reflected sphere travels two complete diameters");Check(p.Counters().particleExits==1,"survivor exit Fresnel counted once");
}
ForwardState Bounded(const HyLIoSForwardTransport& k,RISE::ISampler& rng,std::size_t quantum) {
    auto s=k.Begin({0,0,0},{0,0,1});constexpr std::uint64_t limit=2000;
    while(s.Termination()==ForwardTermination::None&&s.Counters().workUnits<limit) {
        auto r=k.Advance(s,rng,std::min<std::size_t>(quantum,static_cast<std::size_t>(limit-s.Counters().workUnits)));
        if(r.kind==ForwardAdvanceKind::OuterBoundaryEncounter) {auto e=s.PendingBoundary();k.ResumeBoundary(s,e.token,SampleSlabSmoothDielectric(e,rng.Get1D()));}
    }
    if(s.Termination()==ForwardTermination::None) k.StopForBudget(s);
    return s;
}
void BothPolicyQuantum() {
    for(auto policy:{ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPlacementPolicy::NullCollisionPlacementV1})
    for(auto postScatter:{ForwardPostScatterPolicy::DiagnosticRetainParticleV1,ForwardPostScatterPolicy::DiscardAfterScatterV1}) {
        HyLIoSForwardTransport k(Particles(15,150),550,1,1000,AbsorptionEstimator::Weighted,.1,policy,postScatter);
        for(int seed=1;seed<=50;++seed) {
            Random one(static_cast<std::uint64_t>(seed)),many(static_cast<std::uint64_t>(seed));auto a=Bounded(k,one,1),b=Bounded(k,many,64);
            Check(a.Termination()==b.Termination()&&a.Weight()==b.Weight()&&a.Position().x==b.Position().x&&a.Position().z==b.Position().z&&one.draws==many.draws&&a.Counters().workUnits==b.Counters().workUnits&&a.Direction().x==b.Direction().x&&a.Direction().y==b.Direction().y&&a.Direction().z==b.Direction().z&&a.Counters().inwardPostExitEvents==b.Counters().inwardPostExitEvents&&a.HostAbsorbedByLayer()==b.HostAbsorbedByLayer()&&a.ParticleAbsorbedByLayer()==b.ParticleAbsorbedByLayer(),"all placement/post-scatter policies retain RNG and live power across proposal quantum yields and hard budgets");
        }
    }
}
void QuantumAndStatistics() {
    auto layers=Particles(40,150);
    HyLIoSForwardTransport kernel(layers,1400,1,2000,AbsorptionEstimator::Weighted,.1,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    for(int seed=1;seed<=200;++seed) {Random one(static_cast<std::uint64_t>(seed)),many(static_cast<std::uint64_t>(seed));auto a=Run(kernel,one,1),b=Run(kernel,many,1000);Check(a.Termination()==b.Termination()&&a.Weight()==b.Weight()&&a.Position().x==b.Position().x&&a.Position().z==b.Position().z&&one.draws==many.draws,"quantum partition preserves entire RNG history");}
    auto dilute=Particles(40,150,1e-7);dilute[0].organelle->volumeFraction=1e-6;
    HyLIoSForwardTransport analog(dilute,1400,1,500,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1),weighted(dilute,1400,1,500,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    HyLIoSForwardTransport control(Layers(80,1.3),1400,1,0,AbsorptionEstimator::Weighted,0,ForwardPlacementPolicy::FixedEventDiagnosticV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);HyLIoSSlabTransport slab(Slabs(80,1.3),1400,1,AbsorptionEstimator::Weighted,0);
    HyLIoSForwardTransport rr(dilute,1400,1,500,AbsorptionEstimator::Weighted,.5,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);
    Moments ma,mw,mrr,mc,ms;int unresolved=0;
    constexpr int count=12000;
    for(int seed=1;seed<=count;++seed) {
        Random ra(static_cast<std::uint64_t>(seed)*3),rw(static_cast<std::uint64_t>(seed)*7+999),rc(static_cast<std::uint64_t>(seed)*11),rs(static_cast<std::uint64_t>(seed)*13);
        Random rrr(static_cast<std::uint64_t>(seed)*17+987);const auto wr=Run(rr,rrr);mrr.Add(Returned(wr)?wr.Weight():0);
        const auto a=Run(analog,ra),w=Run(weighted,rw),c=Run(control,rc);const auto z=RunSlab(slab,rs);
        if(!(Returned(a)||a.Termination()==ForwardTermination::Absorbed)||!(Returned(w)||w.Termination()==ForwardTermination::Absorbed))++unresolved;
        ma.Add(Returned(a)?a.Weight():0);mw.Add(Returned(w)?w.Weight():0);mc.Add(Returned(c)?c.Weight():0);ms.Add(z.Termination()==SlabTermination::SubsurfaceReturn||z.Termination()==SlabTermination::ExternalReflection?z.Weight():0);
        Near(Absorbed(w)+w.Weight(),1,2e-13,"matched weighted complete history R+A conservation");
    }
    Check(unresolved==0,"1400nm matched particles complete without unreported failures");
    Check(std::abs(ma.Mean()-mw.Mean())<=5*std::hypot(ma.SE(),mw.SE())+1e-4,"independent analog weighted estimator mean agreement");
    Check(std::abs(mc.Mean()-ms.Mean())<=5*std::hypot(mc.SE(),ms.SE())+1e-4,"zero particle fiber rates reduce independent slab statistics");
    Check(std::abs(ma.Mean()-mrr.Mean())<=5*std::hypot(ma.SE(),mrr.SE())+1e-4,"compensated weighted roulette mean agrees with analog");
    std::cout<<"statistics n="<<count<<" analog="<<ma.Mean()<<" weighted="<<mw.Mean()<<" roulette="<<mrr.Mean()<<" slab="<<ms.Mean()<<" control="<<mc.Mean()<<" unresolved="<<unresolved<<'\n';
}
}
int RunBase(int argc,char** argv){try {if(argc==2&&std::string(argv[1])=="--discard-only"){DiscardAfterScatterControls();return 0;}if(argc==2&&std::string(argv[1])=="--absorption-overflow-only"){AbsorbedTallyOverflow();return 0;}AbsorbedTallyOverflow();std::cout<<"exact\n";ExactControls();std::cout<<"particle\n";ParticleOracles();DiscardAfterScatterControls();std::cout<<"sphere\n";AnalogSphereSurvival();SingleSphereReentryProbability();AbsorbingMismatchedSphereEstimators(1400,ForwardPostScatterPolicy::DiagnosticRetainParticleV1);AbsorbingMismatchedSphereEstimators(550,ForwardPostScatterPolicy::DiscardAfterScatterV1);std::cout<<"fiber\n";FiberAndReflection();std::cout<<"quanta\n";BothPolicyQuantum();std::cout<<"stats\n";QuantumAndStatistics();std::cout<<"PASS "<<checks<<" forward transport checks\n";return 0;}catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}}

// --- Folded from HyLIoSComplexForwardTransportTest.cpp ---

namespace {
constexpr auto Discard=ForwardPostScatterPolicy::DiscardAfterScatterV1;
constexpr auto Null=ForwardPlacementPolicy::NullCollisionPlacementV1;
std::array<ForwardLayer,6> ComplexLayers(std::size_t count,double host=0,double child=0,double index=1) {
    auto layers=Layers();for(auto& layer:layers) layer.thicknessMetres=10;
    layers[0].hostAbsorptionPerMetre=host;
    layers[0].organelle=ForwardOrganelle{ForwardOrganization::ExplicitComplexPackV1,.2,.25,.25,child,index,1.25,count};
    return layers;
}
ForwardState EnvelopeEntry(const HyLIoSForwardTransport& k) {
    auto s=Enter(k);Sequence travel{-std::expm1(-.12*3)};k.Advance(s,travel,1);
    Sequence projected{0,0};k.Advance(s,projected,1);
    Check(s.Counters().acceptedParticles==1&&s.Counters().acceptedComplexes==1,"one accepted outer envelope counted once");
    Near(s.Position().z,3,1e-15,"outer geometric rate is 3*f/(4*R), distance ends at envelope entry");
    return s;
}
void BuildCentred(const HyLIoSForwardTransport& k,ForwardState& s) {
    Sequence proposal{.5,.5,.5,.5,0};k.Advance(s,proposal,1);
    Check(s.Phase()==ForwardPhase::ComplexHostFlight&&s.Counters().complexLayoutProposals==1,"one five-draw proposal builds centred child");
}
void FixedLayoutBeer() {
    for(std::size_t count:{0U,1U,2U}) {
        HyLIoSForwardTransport k(ComplexLayers(count,.2,.7),1400,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
        auto s=EnvelopeEntry(k);const auto before=s.Counters().pathLengthMetres;
        if(count==1) BuildCentred(k,s);
        if(count==2) {
            Sequence first{.5,.5,.25,.5,0},second{.5,.5,.75,.5,0};
            k.Advance(s,first,1);k.Advance(s,second,1);
        }
        Check(s.Counters().pathLengthMetres==before&&s.Counters().hostPathLengthMetres[0]==before,"layout construction never advances travel or absorption clocks");
        Random rng(1);for(int step=0;step<20&&s.Counters().complexExits==0;++step) k.Advance(s,rng,1);
        Check(s.Counters().complexExits==1&&(s.Phase()==ForwardPhase::ForwardPerturbation||(count==0&&s.Phase()==ForwardPhase::BulkFlight)),"known layout reaches envelope exit before final angular event");
        const double childLength=.5*static_cast<double>(count),hostLength=3+2.5-childLength;
        Near(s.Counters().particlePathLengthMetres[0],childLength,3e-15,"fixed layout exact sum of true child chords");
        Near(s.Counters().hostPathLengthMetres[0],hostLength,3e-15,"fixed layout exact sum of outer and internal host gaps");
        Near(s.Weight(),std::exp(-.2*hostLength-.7*childLength),3e-15,"fixed layout independent host/child Beer oracle");
        Check(s.Counters().complexChildEntries==count&&s.Counters().complexChildExits==count,"empty/one/two layout child entries follow real geometry");
        Check(s.Counters().perturbationProposals==0,"child transmission never applies final exponential law");
        Sequence delta{};if(count!=0) k.Advance(s,delta,1);
        Check(delta.index==0&&s.Phase()==ForwardPhase::BulkFlight,"envelope 1400nm final delta consumes no angular RNG");
    }
}
void TouchingAndRevisit() {
    auto layers=ComplexLayers(1);layers[0].organelle->semiMinorMetres=1.25;layers[0].organelle->semiMajorMetres=1.25;
    HyLIoSForwardTransport coincident(layers,550,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto same=EnvelopeEntry(coincident);BuildCentred(coincident,same);
    Sequence empty{};coincident.Advance(same,empty,1);
    Check(same.Phase()==ForwardPhase::ParticleChord&&same.Counters().complexChildEntries==1,"child touching envelope owns zero-distance entering boundary");
    Sequence transmit{.5};coincident.Advance(same,transmit,1);coincident.Advance(same,empty,1);
    Check(same.Counters().complexChildExits==1&&same.Counters().complexExits==1,"owned child exit precedes coincident envelope exit");
    Near(same.Counters().particlePathLengthMetres[0],2.5,2e-15,"coincident child/envelope has complete real diameter");
    Sequence kick{0,0,0,0};coincident.Advance(same,kick,1);
    Check(same.Counters().perturbationProposals==1&&kick.index==4,"nonempty envelope applies final angular law exactly once");

    HyLIoSForwardTransport touching(ComplexLayers(2),1400,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto contact=EnvelopeEntry(touching);Sequence lower{.5,.5,.375,.5,0},upper{.5,.5,.625,.5,0};
    touching.Advance(contact,lower,1);touching.Advance(contact,upper,1);Random r(52);
    while(contact.Counters().complexExits==0&&contact.Termination()==ForwardTermination::None) touching.Advance(contact,r,1);
    Check(contact.Counters().complexChildEntries==2&&contact.Counters().complexChildExits==2,"touching other child remains a legitimate zero-gap entry");
    Near(contact.Counters().particlePathLengthMetres[0],1,2e-15,"touching pair retains both full chords");

    HyLIoSForwardTransport tangent(ComplexLayers(1),1400,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto graze=EnvelopeEntry(tangent);Sequence offset{.625,.5,.5,.5,0};tangent.Advance(graze,offset,1);tangent.Advance(graze,empty,1);
    Check(graze.Counters().complexChildEntries==0&&graze.Counters().complexExits==1,"exact sphere tangency has zero chord and never enters child");
    Near(graze.Counters().hostPathLengthMetres[0],5.5,2e-15,"exact child tangency leaves entire envelope diameter to host");

    HyLIoSForwardTransport revisit(ComplexLayers(2,0,0,2),550,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto s=EnvelopeEntry(revisit);Sequence first{.5,.5,.25,.5,0},second{.5,.5,.75,.5,0};
    revisit.Advance(s,first,1);revisit.Advance(s,second,1);
    revisit.Advance(s,empty,1);Sequence firstExit{.9};revisit.Advance(s,firstExit,1);
    revisit.Advance(s,empty,1);Sequence reflect{0};revisit.Advance(s,reflect,1);
    Sequence inward{0,0};revisit.Advance(s,inward,1);Sequence secondExit{.9};revisit.Advance(s,secondExit,1);
    revisit.Advance(s,empty,1);Sequence revisitExit{.9};revisit.Advance(s,revisitExit,1);revisit.Advance(s,empty,1);
    Check(s.Termination()==ForwardTermination::None&&s.Counters().complexExits==1&&s.Counters().complexChildEntries==3,"two actual children permit three entries without optical count cap");
    Check(s.Counters().complexChildReflections==1&&s.Counters().complexChildExits==3,"reflected chord remains inside same child; revisit is a new entry");
    Near(s.Counters().particlePathLengthMetres[0],2,3e-15,"two-child revisit independently sums four real diameter chords");
    Near(s.Counters().hostPathLengthMetres[0],5,3e-15,"two-child revisit independently sums outer flight and four host gaps");
    Check(s.Counters().perturbationProposals==1,"child reflection kick occurs, per-child final angular kicks do not");
}
void CoincidentEnvelopeOwnership() {
    constexpr double radius=1e-4,fraction=.05,rate=3*fraction/(4*radius);
    Random proposals(0x434f494e43494445ULL);
    for(std::size_t count:{0U,1U}) for(int trial=0;trial<160;++trial) {
        auto layers=Layers();for(auto& layer:layers) layer.thicknessMetres=20*radius;
        layers[0].organelle=ForwardOrganelle{ForwardOrganization::ExplicitComplexPackV1,fraction,radius,radius,0,1,radius,count};
        HyLIoSForwardTransport k(layers,1400,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
        SlabVector incoming{2*proposals.Get1D()-1,2*proposals.Get1D()-1,.1+.9*proposals.Get1D()};
        auto state=k.Begin({0,0,0},incoming);const auto boundary=state.PendingBoundary();
        k.ResumeBoundary(state,boundary.token,{BoundaryAction::Transmit,SlabSide::Interior,incoming,1});
        const double entryDistance=5*radius/state.Direction().z;
        Sequence travel{-std::expm1(-rate*entryDistance)};k.Advance(state,travel,1);
        const double radial=.01+.98*proposals.Get1D(),azimuth=proposals.Get1D();
        Sequence projected{radial,azimuth};k.Advance(state,projected,1);
        Check(state.Counters().acceptedComplexes==1,"coincident envelope fixture accepts off-centre sampled entry");
        if(count!=0) {Sequence child{.1,.2,.3,.4,.5};k.Advance(state,child,1);}
        Random optics(static_cast<std::uint64_t>(trial)+31);
        for(int work=0;work<8&&state.Termination()==ForwardTermination::None&&state.Counters().complexExits==0;++work) k.Advance(state,optics,1);
        Check(state.Termination()==ForwardTermination::None&&state.Counters().complexExits==1,
            "owned off-centre envelope entry/full-child exit completes without uncertain surface reintersection");
        Check(state.Counters().complexChildEntries==count&&state.Counters().complexChildExits==count&&state.Counters().particleExits==count,
            "coincident child owns exactly one complete entry and exit, empty envelope owns none");
        const double chord=2*radius*std::sqrt(1-radial);
        Near(state.Counters().hostPathLengthMetres[0],entryDistance+(count==0 ? chord:0),2e-17,
            "coincident envelope ownership keeps exact host distance without microscopic extra gap");
        Near(state.Counters().particlePathLengthMetres[0],count==0 ? 0:chord,2e-18,
            "coincident full child owns the independently sampled sphere chord");
        Check(state.Weight()==1&&Absorbed(state)==0,"coincident ownership preserves unit live power and no absorption");
        Sequence noDraw{};if(count!=0) k.Advance(state,noDraw,1);
        Check(state.Phase()==ForwardPhase::BulkFlight&&state.Counters().perturbationProposals==0,
            "coincident envelope keeps the single 1400nm final delta and resumes host");
    }
}
void LayoutBudgets() {
    HyLIoSForwardTransport k(ComplexLayers(2,.2,.7),550,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto s=EnvelopeEntry(k);const double path=s.Counters().pathLengthMetres,weight=s.Weight(),absorbed=Absorbed(s);
    Sequence first{.5,.5,.5,.5,0};k.Advance(s,first,1);auto snapshot=s;
    for(int proposal=0;proposal<256;++proposal) {Sequence same{.5,.5,.5,.5,0};k.Advance(s,same,1);}
    Sequence distinct{.5,.5,.875,.5,0};k.Advance(snapshot,distinct,1);
    Check(snapshot.Phase()==ForwardPhase::ComplexHostFlight&&snapshot.Counters().complexLayoutProposals==2&&snapshot.Counters().complexLayoutRestarts==0,"copied resumable state owns its partial layout independently across another copy's restart");
    Check(s.Counters().complexLayoutProposals==257&&s.Counters().complexLayoutRestarts==1&&s.Counters().complexLayoutOverlapRejections==256&&s.Counters().complexLayoutPairChecks==256,"construction restart preserves exact proposal/rejection/pair-check counters");
    Check(s.Counters().pathLengthMetres==path&&s.Weight()==weight&&Absorbed(s)==absorbed,"257 construction proposals consume no travel or physical power");
    auto cancelled=s;k.Cancel(cancelled);k.StopForBudget(s);
    Check(cancelled.Termination()==ForwardTermination::Cancelled&&s.Termination()==ForwardTermination::BudgetExceeded&&cancelled.Weight()==weight&&s.Weight()==weight,"complex cancellation/budget retain live unresolved power");
    Sequence noDraw{};k.Advance(s,noDraw,100);k.Advance(cancelled,noDraw,100);
    Check(noDraw.index==0,"terminal construction cancellation/budget consumes no RNG");
    auto invalid=EnvelopeEntry(k);Sequence bad{.5,.5,1,.5,0};k.Advance(invalid,bad,1);
    Check(invalid.Termination()==ForwardTermination::InvalidSample&&invalid.Weight()==weight,"invalid layout sample never becomes absorption");
}
void EmptyVisibleSlab() {
    auto layers=Layers(80,1.3);layers[0].organelle=ForwardOrganelle{ForwardOrganization::ExplicitComplexPackV1,.002,.00002,.00005,999999,7,.0001,0};
    HyLIoSForwardTransport k(layers,550,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto exact=Enter(k);Sequence travel{-std::expm1(-15*.0002)};k.Advance(exact,travel,1);Sequence projection{0,0};k.Advance(exact,projection,1);
    Sequence noDraw{};k.Advance(exact,noDraw,1);
    Check(exact.Counters().complexExits==1&&exact.Phase()==ForwardPhase::BulkFlight&&exact.Direction().z==1&&exact.Counters().perturbationProposals==0,"visible empty complex has no final angular event or child optics");
    Check(exact.Counters().complexChildEntries==0&&Sum(exact.ParticleAbsorbedByLayer())==0,"visible empty complex never absorbs as child material");
    HyLIoSForwardTransport analog(layers,550,1,0,AbsorptionEstimator::Analog,0,Null,Discard);
    HyLIoSSlabTransport slab(Slabs(80,1.3),550,1,AbsorptionEstimator::Weighted,0);
    Moments a,w,control;std::uint64_t envelopes=0;
    for(int seed=1;seed<=3000;++seed) {
        Random ra(static_cast<std::uint64_t>(seed)*17),rw(static_cast<std::uint64_t>(seed)*23),rs(static_cast<std::uint64_t>(seed)*31);
        const auto sa=Run(analog,ra),sw=Run(k,rw);const auto sc=RunSlab(slab,rs);
        Check(Returned(sa)||sa.Termination()==ForwardTermination::Absorbed,"empty complex analog history completes");
        Check(Returned(sw)||sw.Termination()==ForwardTermination::Absorbed,"empty complex weighted history completes");
        a.Add(Returned(sa)?sa.Weight():0);w.Add(Returned(sw)?sw.Weight():0);control.Add(sc.Weight());
        envelopes+=sa.Counters().acceptedComplexes+sw.Counters().acceptedComplexes;
        Check(sa.Counters().perturbationProposals==0&&sw.Counters().perturbationProposals==0,"empty complex never introduces angular draws at visible wavelength");
    }
    Check(envelopes>0,"visible empty complex slab control actually exercises envelope events");
    Check(std::abs(a.Mean()-control.Mean())<=5*std::hypot(a.SE(),control.SE()),"visible empty complex analog matches independent slab mean");
    Check(std::abs(w.Mean()-control.Mean())<=5*std::hypot(w.SE(),control.SE()),"visible empty complex weighted matches independent slab mean");
    std::cout<<"empty visible n=3000 envelopes="<<envelopes<<" analog="<<a.Mean()<<" weighted="<<w.Mean()<<" slab="<<control.Mean()<<'\n';
}

void NearestSphereReference() {
    for(int step=0;step<=60;++step) {

        const double dx=static_cast<double>(step)/80;const SlabVector d{dx,0,std::sqrt(1-dx*dx)};
        HyLIoSForwardTransport k(ComplexLayers(2),1400,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
        auto state=k.Begin({0,0,0},d);const auto e=state.PendingBoundary();k.ResumeBoundary(state,e.token,{BoundaryAction::Transmit,SlabSide::Interior,d,1});
        Sequence travel{-std::expm1(-.12*3)},projection{0,0},first{.5,.5,.25,.5,0},second{.5,.5,.75,.5,0};
        k.Advance(state,travel,1);k.Advance(state,projection,1);k.Advance(state,first,1);k.Advance(state,second,1);
        // Independent naive sphere quadratic, used only at these ordinary
        // magnitudes and away from tangency. Production scans general prolates.
        const auto dir=state.Direction();
        const auto projected=SampleProlateProjectedHit({1.25,1.25,{0,0,1}},{dir.x,dir.y,dir.z},0,0);
        long double expected=2.5L;bool child=false;
        for(double centre:{-.5,.5}) {
            const long double x=projected.chord.entryPointMetres.x,z=projected.chord.entryPointMetres.z-centre;
            const long double A=static_cast<long double>(dir.x)*dir.x+static_cast<long double>(dir.z)*dir.z;
            const long double b=x*dir.x+z*dir.z,c=x*x+z*z-.25L*.25L,disc=b*b-A*c;
            if(disc<=0) continue;
            const long double entry=(-b-std::sqrt(disc))/std::sqrt(A);
            if(entry>=0&&entry<expected) {expected=entry;child=true;}
        }
        // Decimal(100), exact binary64-input polynomial oracle for the
        // deliberately retained near-tangent step40. On arm64 (-ffast-math),
        // Normalize yields dir.x=0.5+1ulp (crossing the child sphere); on
        // strict IEEE x64 (MSVC/Linux), dir.x=0.5 exactly (exact tangency).
        if(step==40) {
            if(dir.x==.50000000000000011&&dir.z==.86602540378443882&&projected.chord.entryPointMetres.x==-.62499999999999989&&projected.chord.entryPointMetres.z==-1.082531754730548) {
                expected=1.6830126965630604843973119973056605864L;child=true;
            } else {
                Check(std::fabs(dir.x-.5)<1e-14&&std::fabs(dir.z-.8660254037844386)<1e-14,"near-tangent step40 direction remains near 30 degrees");
                continue;
            }
        }
        Sequence noDraw{};k.Advance(state,noDraw,1);
        Near(state.Counters().hostPathLengthMetres[0],3+static_cast<double>(expected),8e-15,"nearest general-child hit matches independent sphere quadratic reference");
        Check(state.Counters().complexChildEntries==(child ? 1U:0U),"nearest sphere reference agrees on child event versus envelope exit");
    }
}
std::array<ForwardLayer,6> S3Layers() {
    constexpr double radius=.41e-6;
    auto layers=Layers();for(auto& layer:layers) layer.thicknessMetres=20*radius;
    layers[0].hostAbsorptionPerMetre=200000;
    layers[0].organelle=ForwardOrganelle{ForwardOrganization::ExplicitComplexPackV1,.2,.085e-6,.205e-6,1000000,1.7,radius,5};
    return layers;
}
ForwardState S3Envelope(const HyLIoSForwardTransport& k,AbsorptionEstimator estimator) {
    constexpr double radius=.41e-6,host=200000,entry=3*radius;
    auto state=k.Begin({0,0,0},{0,0,1});const auto e=state.PendingBoundary();
    // Normalize the state at the conditioned envelope entry to live weight1.
    // The forced analog clock merely conditions survival to this prescribed
    // entry. Weighted pre-entry Beer is cancelled by a public boundary proposal;
    // all statistics subtract pre-entry host absorption and concern this single
    // accepted complex, not an unconditioned specimen reflectance estimate.
    k.ResumeBoundary(state,e.token,{BoundaryAction::Transmit,SlabSide::Interior,{0,0,1},estimator==AbsorptionEstimator::Weighted ? std::exp(host*entry):1});
    Sequence analog{-std::expm1(-host*10*radius),-std::expm1(-.45)},weighted{-std::expm1(-.45)};
    if(estimator==AbsorptionEstimator::Analog) k.Advance(state,analog,1);else k.Advance(state,weighted,1);
    Sequence projection{0,0};k.Advance(state,projection,1);
    Near(state.Weight(),1,3e-16,"conditioned S3 envelope begins unit live power");
    Check(state.Counters().acceptedComplexes==1,"conditioned S3 control accepts its prescribed envelope");
    return state;
}
void S3EstimatorAndQuantum() {
    constexpr int count=300;
    Moments escape[3],host[3],child[3];std::uint64_t proposals=0,pairs=0,restarts=0,entries=0,rr=0;
    for(int estimator=0;estimator<3;++estimator) {
        const auto mode=estimator==0 ? AbsorptionEstimator::Analog:AbsorptionEstimator::Weighted;
        HyLIoSForwardTransport k(S3Layers(),550,1,0,mode,estimator==2 ? .8:0,Null,Discard);
        for(int seed=1;seed<=count;++seed) {
            auto state=S3Envelope(k,mode);const double before=Sum(state.HostAbsorbedByLayer());Random rng(static_cast<std::uint64_t>(seed)*19+12345+static_cast<std::uint64_t>(estimator)*1000000);
            while(state.Termination()==ForwardTermination::None&&state.Counters().complexExits==0&&state.Counters().workUnits<30000) k.Advance(state,rng,1);
            Check(state.Counters().complexExits==1||state.Termination()==ForwardTermination::Absorbed||state.Termination()==ForwardTermination::RouletteKilled,"default S3 N5 conditional history finishes without geometry or packing failure");
            if(state.Counters().complexExits==1) while(state.Termination()==ForwardTermination::None&&state.Phase()==ForwardPhase::ForwardPerturbation) k.Advance(state,rng,1);
            escape[estimator].Add(state.Counters().complexExits==1?state.Weight():0);
            host[estimator].Add(Sum(state.HostAbsorbedByLayer())-before);child[estimator].Add(Sum(state.ParticleAbsorbedByLayer()));
            proposals+=state.Counters().complexLayoutProposals;pairs+=state.Counters().complexLayoutPairChecks;restarts+=state.Counters().complexLayoutRestarts;entries+=state.Counters().complexChildEntries;rr+=state.Counters().rouletteTrials;
        }
    }
    for(int mode=1;mode<3;++mode) {
        for(const auto* moments:{escape,host,child}) Check(std::abs(moments[0].Mean()-moments[mode].Mean())<=5*std::hypot(moments[0].SE(),moments[mode].SE()),"S3 N5 analog/weighted/roulette agree on escaped, host and child power within combined SE");
    }
    Check(entries>0&&rr>0,"S3 N5 estimators exercise real child entries and compensated roulette");
    std::cout<<"S3 conditional n="<<count<<" escape="<<escape[0].Mean()<<','<<escape[1].Mean()<<','<<escape[2].Mean()<<" host="<<host[0].Mean()<<','<<host[1].Mean()<<','<<host[2].Mean()<<" child="<<child[0].Mean()<<','<<child[1].Mean()<<','<<child[2].Mean()<<" proposals="<<proposals<<" pairs="<<pairs<<" restarts="<<restarts<<" entries="<<entries<<" roulette="<<rr<<'\n';
    HyLIoSForwardTransport k(S3Layers(),550,1,0,AbsorptionEstimator::Weighted,.8,Null,Discard);
    for(int seed=1;seed<=30;++seed) {
        Random one(static_cast<std::uint64_t>(seed)),many(static_cast<std::uint64_t>(seed));
        const auto a=Bounded(k,one,1),b=Bounded(k,many,64);
        Check(a.Termination()==b.Termination()&&a.Weight()==b.Weight()&&a.Position().x==b.Position().x&&a.Position().z==b.Position().z&&a.Position().y==b.Position().y&&a.Phase()==b.Phase()&&a.FailureDetail()==b.FailureDetail()&&a.Direction().y==b.Direction().y&&a.Direction().x==b.Direction().x&&a.Direction().z==b.Direction().z&&one.draws==many.draws&&a.Counters().workUnits==b.Counters().workUnits&&a.Counters().complexLayoutProposals==b.Counters().complexLayoutProposals&&a.Counters().complexLayoutRestarts==b.Counters().complexLayoutRestarts&&a.Counters().complexChildEntries==b.Counters().complexChildEntries&&a.Counters().complexLayoutPairChecks==b.Counters().complexLayoutPairChecks&&a.Counters().complexLayoutContainmentRejections==b.Counters().complexLayoutContainmentRejections&&a.Counters().complexLayoutOverlapRejections==b.Counters().complexLayoutOverlapRejections&&a.Counters().complexChildExits==b.Counters().complexChildExits&&a.Counters().complexChildReflections==b.Counters().complexChildReflections&&a.Counters().acceptedComplexes==b.Counters().acceptedComplexes&&a.Counters().complexExits==b.Counters().complexExits&&a.Counters().complexHostSegments==b.Counters().complexHostSegments&&a.HostAbsorbedByLayer()==b.HostAbsorbedByLayer()&&a.ParticleAbsorbedByLayer()==b.ParticleAbsorbedByLayer(),"complex construction/optics quantum partition preserves RNG, counters and physical accounting");
    }
    auto pd=S3Layers();pd[4].organelle=pd[0].organelle;
    Reject([&]{HyLIoSForwardTransport unsupported(pd,550,1,1,AbsorptionEstimator::Analog,0,Null,Discard);},"PD complexes with nonzero fiber clock explicitly unsupported");
}

void NumericalControls() {
    HyLIoSForwardTransport k(ComplexLayers(1),550,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto build=EnvelopeEntry(k);const double initial=build.Weight();Sequence unsupported{.5,.5,.5,.5,0x1p-200};k.Advance(build,unsupported,1);
    Check(build.Termination()==ForwardTermination::NumericalFailure&&build.FailureDetail()==ForwardFailureDetail::OverlapUnsupportedRange&&build.Weight()==initial&&build.Counters().nullPlacements==0,"unsupported layout predicate propagates unresolved numerical failure, never null/retry/absorb");
    auto ray=EnvelopeEntry(k);BuildCentred(k,ray);const double path=ray.Counters().pathLengthMetres;
    const int original=std::fegetround();Check(std::fesetround(FE_DOWNWARD)==0,"numerical fault fixture can select unsupported FP environment");
    Sequence noDraw{};k.Advance(ray,noDraw,1);const int restore=std::fesetround(original);
    Check(restore==0,"numerical fault fixture restores FP environment");
    Check(ray.Termination()==ForwardTermination::NumericalFailure&&ray.FailureDetail()==ForwardFailureDetail::ArithmeticOrGeometry&&ray.Weight()==1&&ray.Counters().pathLengthMetres==path&&ray.Counters().nullPlacements==0,"general intersector exception propagates before host travel without null/retry/absorb");
}

void ComplexDiscardOwnership() {
    HyLIoSForwardTransport k(ComplexLayers(1,.2,.7),550,1,0,AbsorptionEstimator::Weighted,0,Null,Discard);
    auto s=EnvelopeEntry(k);BuildCentred(k,s);Sequence noDraw{};k.Advance(s,noDraw,1);Sequence exit{.5};k.Advance(s,exit,1);k.Advance(s,noDraw,1);
    Check(s.Counters().complexExits==1&&s.Counters().complexChildExits==1,"discard fixture leaves one real child and its envelope");
    const double weight=s.Weight(),hostBefore=s.HostAbsorbedByLayer()[0],childBefore=s.ParticleAbsorbedByLayer()[0],hostPath=s.Counters().hostPathLengthMetres[0],childPath=s.Counters().particlePathLengthMetres[0];
    Sequence inward{.99995,.99995,0,0};k.Advance(s,inward,1);
    Check(s.Phase()==ForwardPhase::BulkFlight&&s.Termination()==ForwardTermination::None&&s.Counters().inwardPostExitEvents==1&&s.Counters().perturbationProposals==1,"one final inward complex kick completes under discard");
    constexpr double gap=.001;Sequence travel{-std::expm1(-.12*gap)};k.Advance(s,travel,1);
    Near(s.Counters().hostPathLengthMetres[0],hostPath+gap,4e-15,"discarded complex interior owns exact host distance");
    Near(s.Weight(),weight*std::exp(-.2*gap),3e-15,"discarded complex interior owns host Beer absorption");
    Near(s.HostAbsorbedByLayer()[0],hostBefore+weight*(-std::expm1(-.2*gap)),3e-15,"discarded complex host loss tallied exactly once");
    Check(s.ParticleAbsorbedByLayer()[0]==childBefore&&s.Counters().particlePathLengthMetres[0]==childPath,"discarded layout adds no melanosome chord or absorption");
    // New central envelope overlaps the old radius1.25 envelope, while its
    // centre is farther than 1.25+.25 from the old centred radius.25 child.
    // Therefore exclusion proves retention of the outer envelope, not a child.
    const double centreDistance=std::sqrt(1.25*1.25+(1.25+gap)*(1.25+gap)+2*1.25*(1.25+gap)*s.Direction().z);
    Check(centreDistance>1.5&&centreDistance<2.5,"discard predecessor fixture geometrically distinguishes envelope from last child");
    Sequence newEnvelope{0,0};k.Advance(s,newEnvelope,1);
    Check(s.Counters().overlapRejections==1&&s.Counters().nullPlacements==1&&s.Counters().acceptedComplexes==1&&s.Counters().acceptedParticles==1,"discard retains envelope predecessor after removing all active children");
}

}
int RunComplexForward(){try {FixedLayoutBeer();TouchingAndRevisit();CoincidentEnvelopeOwnership();LayoutBudgets();EmptyVisibleSlab();NearestSphereReference();S3EstimatorAndQuantum();NumericalControls();ComplexDiscardOwnership();std::cout<<"PASS "<<checks<<" complex forward checks\n";return 0;}catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}}

int Run(int argc, char** argv)
{
	(void)argc; (void)argv;
	int r1 = RunBase(argc, argv);
	int r2 = RunComplexForward();
	return (r1 || r2) ? 1 : 0;
}

} // namespace Suite_HyLIoSForwardTransportTest

// ============================================================================
//  Sub-suite: HyLIoSForwardDirectionPrecisionTest (from HyLIoSForwardDirectionPrecisionTest.cpp)
// ============================================================================
namespace Suite_HyLIoSForwardDirectionPrecisionTest {
using namespace RISE::HyLIoS;
namespace {
void Check(bool b,const char* marker){if(!b)throw std::runtime_error(marker);std::cout<<"ok: "<<marker<<'\n';}
class Constant final:public RISE::ISampler {public:explicit Constant(double v):value(v){}double Get1D()override{return value;}RISE::Point2 Get2D()override{return {value,value};}double value;};
std::array<ForwardLayer,6> Layers(bool particle=false){std::array<ForwardLayer,6> layers;for(auto& l:layers)l={.001,0,1,std::nullopt};if(particle)layers[0].organelle=ForwardOrganelle{ForwardOrganization::IndividualSpheroids,.001,1e-6,1e-6,0,1};return layers;}
void Step(const HyLIoSForwardTransport& kernel,ForwardState& s,RISE::ISampler& rng){const auto result=kernel.Advance(s,rng,1);if(result.kind==ForwardAdvanceKind::OuterBoundaryEncounter){const auto e=s.PendingBoundary();kernel.ResumeBoundary(s,e.token,SampleSlabSmoothDielectric(e,.5));}if(s.Termination()!=ForwardTermination::None)throw std::runtime_error("unexpected terminal before angular event");}
ForwardState BeforeKick(const HyLIoSForwardTransport& kernel){auto s=kernel.Begin({0,0,0},{0,0,1});Constant rng(.5);for(unsigned k=0;s.Phase()!=ForwardPhase::ForwardPerturbation&&k<100;++k){rng.value=s.Phase()==ForwardPhase::CandidatePlacement?0:.5;Step(kernel,s,rng);}Check(s.Phase()==ForwardPhase::ForwardPerturbation,"reached matched-index axial final kick");return s;}

class Sequence final:public RISE::ISampler {
public:
    explicit Sequence(std::initializer_list<double> values):values_(values){}
    double Get1D() override {if(index_==values_.size())throw std::runtime_error("unexpected extra sampler draw");return values_[index_++];}
    RISE::Point2 Get2D() override {return {Get1D(),Get1D()};}
    std::size_t Count()const{return index_;}
private:std::vector<double> values_;std::size_t index_=0;
};
void OrientationDirect(){
    // Rounded references from 1400-decimal evaluation of the independently
    // integrated density: u=(r*d+(1-r)*d*d/2)/(1+r), d=1-|cos|.
    struct Case{double u,r,radius;};
    const Case cases[]={{0x1.79ca10c924223p-67,0x1.0000000000000p-1,0x1.0d5301bfa13a1p-32},{0x0.0000000000001p-1022,0x1.3333333333333p-2,0x1.78d26149296afp-536},{0x0.0000000000001p-1022,0x1.0000000000000p+0,0x1.0000000000000p-536},{0x0.0000000000001p-1022,0x1.87e92154ef7acp-665,0x1.306fe0a31b715p-268},{0x1.87e92154ef7acp-665,0x1.bff2ee48e0530p-333,0x1.21bcd3391bb4dp-166},{0x1.79ca10c924223p-67,0x1.fffffffffffffp-1,0x1.b7cdfd9d7bdbbp-33},{0x1.0000000000000p-3,0x1.0000000000000p-1,0x1.78c3c57c17aabp-1},{0x1.c000000000000p-1,0x1.0000000000000p-1,0x1.78c3c57c17aabp-1},{0x1.fffffffffffffp-1,0x1.0000000000000p-1,0x1.bb67ae8584ca9p-26},{0x1.0000000000000p-1,0x1.0000000000000p-1,0x1.0000000000000p+0}};
    for(const auto& q:cases){
        const auto sample=SampleOrientation(q.u,q.r,1);
        Check(sample.transverseRadius>0&&std::abs(sample.transverseRadius/q.radius-1)<2e-14,"ORIENTATION_DIRECT independent tiny-tail/sphere/aspect/reference radius");
        Check(std::abs(std::hypot(sample.cosine,sample.transverseRadius)-1)<2e-15,"orientation coupled components remain unit length");
        Check(sample.cosine==SampleOrientationCosine(q.u,q.r,1),"orientation cosine API delegates compatibly");
    }
    const auto endpoint=SampleOrientation(0,.5,1);Check(endpoint.cosine==-1&&endpoint.transverseRadius==0,"orientation exact lower endpoint");
    const auto extreme=SampleOrientation(std::numeric_limits<double>::denorm_min(),std::numeric_limits<double>::denorm_min(),std::numeric_limits<double>::max());
    // The underflowed axis ratio is negligible compared with sqrt(2*u).
    Check(extreme.transverseRadius>0&&std::abs(extreme.transverseRadius/0x1.306fe0a31b715p-268-1)<2e-14,"ORIENTATION_DIRECT underflowed axis ratio retains its finite limiting radius");
    for(double r:{1.,.5,1e-100}){
        for(double u:{.125,.25,.375}){auto lo=SampleOrientation(u,r,1),hi=SampleOrientation(1-u,r,1);Check(lo.cosine==-hi.cosine&&lo.transverseRadius==hi.transverseRadius,"orientation exact paired-tail symmetry");}
        // Midpoint quadrature of the inverse CDF, compared with an analytic
        // second moment obtained by integrating x^2*(1-(1-r)*|x|)/(1+r).
        double sum=0;constexpr unsigned count=1000000;
        for(unsigned i=0;i<count;++i){auto q=SampleOrientation((i+.5)/count,r,1);sum+=q.cosine*q.cosine;}
        Check(std::abs(sum/count-(1+3*r)/(6*(1+r)))<2e-9,"orientation independent analytic second moment");
    }
}
void OrientationPlacement(){
    auto layers=Layers(true);layers[0].organelle->semiMajorMetres=2e-6;layers[0].organelle->volumeFraction=.01;layers[0].organelle->realIOR=1.5;
    HyLIoSForwardTransport kernel(layers,550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    auto s=kernel.Begin({0,0,0},{0,0,1});Constant fixed(.5);
    for(unsigned k=0;s.Phase()!=ForwardPhase::CandidatePlacement&&k<100;++k)Step(kernel,s,fixed);
    Check(s.Phase()==ForwardPhase::CandidatePlacement&&s.Direction().x==0&&s.Direction().y==0&&s.Direction().z==1,"exact axial orientation placement fixture");
    Sequence placement{1e-20,0,0,0};Step(kernel,s,placement);
    Check(placement.Count()==4&&s.Counters().acceptedParticles==1&&s.Phase()==ForwardPhase::ParticleChord,"orientation placement keeps exactly four draws and accepted central chord");
    Constant reflect(0);Step(kernel,s,reflect);
    Check(s.Phase()==ForwardPhase::ReflectedPerturbation,"orientation fixture reflects at sole exit Fresnel");
    // A central +Z chord has exit gradient Q*Z. For r=1/2 and
    // alpha near pi, its transverse reflected direction is 6*sin(alpha)
    // to relative O(u); the 1400-decimal radius reference is above.
    const double expected=6*0x1.0d5301bfa13a1p-32;
    Check(std::hypot(s.Direction().x,s.Direction().y)>0&&std::abs(std::hypot(s.Direction().x,s.Direction().y)/expected-1)<2e-14,"ORIENTATION_PLACEMENT actual axial tiny-u orientation reaches reflected direction");
}
void ReflectedCosine(){
    auto layers=Layers(true);layers[0].organelle->realIOR=1.5;
    HyLIoSForwardTransport kernel(layers,550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    auto s=kernel.Begin({0,0,0},{0,0,1});Constant fixed(.5);
    for(unsigned k=0;s.Phase()!=ForwardPhase::CandidatePlacement&&k<100;++k)Step(kernel,s,fixed);
    Sequence placement{0,0,0,0};Step(kernel,s,placement);Constant reflect(0);Step(kernel,s,reflect);
    Check(s.Phase()==ForwardPhase::ReflectedPerturbation&&s.Direction().x==0&&s.Direction().y==0&&s.Direction().z==-1,"exact axial conditional reflected cosine fixture");
    Sequence angular{1e-20,0};Step(kernel,s,angular);
    Check(angular.Count()==2&&std::abs(std::hypot(s.Direction().x,s.Direction().y)/1e-10-1)<2e-14,"REFLECTED_COSINE_RADIUS actual tiny-u conditional proposal retains sqrt(u)");
}

}
int Run(int argc,char** argv){try{
    if(argc>1){const std::string which=argv[1];if(which=="--orientation-direct-only")OrientationDirect();else if(which=="--orientation-placement-only")OrientationPlacement();else if(which=="--reflected-only")ReflectedCosine();else throw std::runtime_error("unknown case");return 0;}
    OrientationDirect();OrientationPlacement();ReflectedCosine();
    const double near=std::nextafter(1400.0,0.0);HyLIoSForwardTransport kernel(Layers(true),near,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    auto s=BeforeKick(kernel);Check(s.Direction().x==0&&s.Direction().y==0&&s.Direction().z==1,"exact axial fixture before final kick");Constant fixed(.5);Step(kernel,s,fixed);
    Check(std::hypot(s.Direction().x,s.Direction().y)>0,"FINAL_KICK_RADIUS near-1400 axial transverse component retained");
    Check(s.AngularLineage().classification==ForwardAngularClass::AbsolutelyContinuous&&s.Phase()==ForwardPhase::BulkFlight,"accepted positive final kick refreshes AC before bulk");
    const double scale=(5*3.141592653589793238462643383279502884/180)*std::ldexp(1.0,-42)/620,theta=scale*(-2*std::log(.5));
    std::cout<<std::setprecision(17)<<"near_actual="<<std::hypot(s.Direction().x,s.Direction().y)<<" expected="<<std::sin(theta)<<" scale="<<scale<<" ratio="<<std::hypot(s.Direction().x,s.Direction().y)/std::sin(theta)<<'\n';
    Check(std::abs(std::hypot(s.Direction().x,s.Direction().y)/std::sin(theta)-1)<1e-14,"near-1400 transverse value matches sampled law");
    HyLIoSForwardTransport endpoint(Layers(true),1400,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    auto zero=BeforeKick(endpoint);Step(endpoint,zero,fixed);Check(zero.Direction().x==0&&zero.Direction().y==0&&zero.AngularLineage().classification==ForwardAngularClass::KnownPlanarMirrorEligible,"1400 exact zero-kick identity remains atomic");
    HyLIoSForwardTransport vacuum(Layers(),550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    auto bottom=vacuum.Begin({0,0,0},{0,0,1});Constant tiny(1e-20);for(unsigned k=0;bottom.Counters().bottomReflections==0&&k<100;++k)Step(vacuum,bottom,tiny);
    Check(bottom.Counters().bottomReflections==1&&std::hypot(bottom.Direction().x,bottom.Direction().y)>0,"COSINE_RADIUS tiny-u diffuse bottom transverse retained");
    Check(std::abs(std::hypot(bottom.Direction().x,bottom.Direction().y)/std::sqrt(tiny.value)-1)<1e-14,"tiny-u cosine radius equals sqrt(u)");
    HyLIoSForwardTransport fiber(Layers(),550,1,1e6,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    struct RayleighCase {double u,radius;};
    const RayleighCase rayleighCases[]={{1e-20,2e-10},{std::numeric_limits<double>::denorm_min(),0x1p-536},{.25,0x1.bb67ae8584caap-1},{.5,1}};
    for(const auto& q:rayleighCases) {
        auto ray=fiber.Begin({0,0,0},{0,0,1});Constant flight(.5);
        for(unsigned k=0;ray.Phase()!=ForwardPhase::FiberPerturbation&&k<100;++k)Step(fiber,ray,flight);
        Check(ray.Phase()==ForwardPhase::FiberPerturbation,"reached fiber angular event");
        Check(ray.Direction().x==0&&ray.Direction().y==0&&ray.Direction().z==1,"Rayleigh quantitative fixture has axial incoming direction");
        Sequence angular{q.u,0,0};Step(fiber,ray,angular);
        const double radius=std::hypot(ray.Direction().x,ray.Direction().y);
        Check(angular.Count()==3&&radius>0&&std::abs(radius/q.radius-1)<2e-14,"RAYLEIGH_RADIUS quantitative tiny/minsub/ordinary transverse law");
    }
    HyLIoSForwardTransport common(Layers(true),550,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
    auto commonState=BeforeKick(common);Step(common,commonState,fixed);const double commonTheta=(5*3.141592653589793238462643383279502884/180)*(-2*std::log(.5));
    Check(std::abs(commonState.Direction().z-std::cos(commonTheta))<2e-15&&std::abs(std::hypot(commonState.Direction().x,commonState.Direction().y)-std::sin(commonTheta))<2e-15,"common-angle exact direction components preserve law");
    // Endpoint gaps below are independent exact dyadic references. They do
    // not repeat the optimized constructor's 1400-nm expression.
    struct Boundary {double nm,gap;};
    const Boundary boundaries[]={{std::nextafter(780.0,0.0),620},{780,620},{std::nextafter(780.0,1000.0),620-0x1p-43},{std::nextafter(1024.0,0.0),376+0x1p-43},{1024,376},{std::nextafter(1024.0,2000.0),376-0x1p-42},{near,0x1p-42}};
    for(const auto& b:boundaries){
        HyLIoSForwardTransport boundary(Layers(true),b.nm,1,0,AbsorptionEstimator::Analog,0,ForwardPlacementPolicy::NullCollisionPlacementV1,ForwardPostScatterPolicy::DiscardAfterScatterV1);
        auto state=BeforeKick(boundary);Step(boundary,state,fixed);const double angle=(5*3.141592653589793238462643383279502884/180)*(b.gap/620)*(-2*std::log(.5));
        Check(std::abs(std::hypot(state.Direction().x,state.Direction().y)/std::sin(angle)-1)<1e-14,"ENDPOINT_GAP 780/1024/1400 dyadic gap scale preserved under full LTO");
    }
    // Independent analytic first moment of sin(theta)*exp(-theta/a), [0,pi].
    const double a=5*3.141592653589793238462643383279502884/180;const double expected=(1+a*a)/(1+4*a*a)*std::tanh(3.141592653589793238462643383279502884/(2*a));double sum=0,sum2=0;ForwardExperimentRandom rng(135);
    for(unsigned n=0;n<20000;++n){auto sample=common.Begin({0,0,0},{0,0,1});Constant placement(.5);for(unsigned k=0;sample.Phase()!=ForwardPhase::ForwardPerturbation&&k<100;++k)Step(common,sample,placement);for(unsigned k=0;sample.Phase()!=ForwardPhase::BulkFlight&&k<100;++k)Step(common,sample,rng);if(sample.Phase()!=ForwardPhase::BulkFlight)throw std::runtime_error("statistical final kick did not complete");const double c=sample.Direction().z;sum+=c;sum2+=c*c;}
    const double mean=sum/20000,se=std::sqrt((sum2/20000-mean*mean)/20000);Check(std::abs(mean-expected)<6*se,"common-angle analytic cosine moment within six measured SE");
    std::cout<<"mean="<<mean<<" expected="<<expected<<" se="<<se<<'\n';return 0;
}catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}}

} // namespace Suite_HyLIoSForwardDirectionPrecisionTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "HyLIoSForwardTransportTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSForwardTransportTest] ---\n");
		const int rc = Suite_HyLIoSForwardTransportTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSForwardTransportTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "HyLIoSForwardDirectionPrecisionTest") == 0) {
		++ran;
		std::printf("\n--- [HyLIoSForwardDirectionPrecisionTest] ---\n");
		const int rc = Suite_HyLIoSForwardDirectionPrecisionTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite HyLIoSForwardDirectionPrecisionTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== HyLIoSForwardTransportTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
