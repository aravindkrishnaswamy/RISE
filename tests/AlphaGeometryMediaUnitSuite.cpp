//////////////////////////////////////////////////////////////////////
//
//  AlphaGeometryMediaUnitSuite.cpp
//  Consolidated Alpha geometry, emitter, ray-context, sampler-lane, snapshot, and subsurface unit tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <iostream>
#include <vector>
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Shaders/BDPTIntegrator.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/HomogeneousMedium.h"
#include "../src/Library/Materials/IsotropicPhaseFunction.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Utilities/ISampler.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Objects/CSGObject.h"
#include "../src/Library/Lights/LightSampler.h"
#include "AlphaTransportFixture.h"
#include "../src/Library/Geometry/InfinitePlaneGeometry.h"
#include "../src/Library/Painters/CheckerPainter.h"
#include <set>
#include "../src/Library/Utilities/SobolSampler.h"
#include "../src/Library/Utilities/PSSMLTSampler.h"
#include "../src/Library/Objects/SnapshotLeafClone.h"
#include "../src/Library/Materials/LambertianLuminaireMaterial.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Materials/SubSurfaceScatteringMaterial.h"
#include "../src/Library/Painters/RGBScalarPainter.h"
#include "../src/Library/Utilities/BSSRDFSampling.h"
#include "../src/Library/Utilities/RandomWalkSSS.h"
#include "../src/Library/Painters/ExpressionPainter.h"

// ============================================================================
//  Sub-suite: AlphaCSGCapabilityTest (from AlphaCSGCapabilityTest.cpp)
// ============================================================================
namespace Suite_AlphaCSGCapabilityTest {
// DL-214: a single sampled boundary decision controls both visibility and media.
using namespace RISE;
using namespace RISE::Implementation;
static int passed=0, failed=0;
static void Check(bool b,const char* label) { (b ? passed : failed)++; if(!b) std::cout<<"FAIL "<<label<<'\n'; }
struct Decisions : ISampler {
    std::vector<Scalar> values; size_t count=0; int normalDraws=0;
    explicit Decisions(std::initializer_list<Scalar> v):values(v){}
    Scalar Get1D() override { ++normalDraws; return .5; }
    // Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
    Point2 Get2D() override { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
    Scalar GetAlpha1D() override { return count<values.size()?values[count++]: (++count,.9); }
};


int Run() {
 for(int nested=0;nested<2;++nested)for(int snapshot=0;snapshot<2;++snapshot)for(int overrideMode=0;overrideMode<4;++overrideMode){
 auto* manager=new ObjectManager(false,false,4,8);auto* color=new UniformColorPainter(RISEPel(.5));auto* alpha=new UniformScalarPainter(0);
 auto* cut=new LambertianMaterial(*color);cut->SetAlpha(alpha,eAlphaMask,.5);auto* opaque=new LambertianMaterial(*color);
 auto* geo=new SphereGeometry(1);auto* left=new Object(geo);auto* right=new Object(geo);
 left->AssignMaterial(*cut);left->FinalizeTransformations();right->AssignMaterial(*opaque);right->SetPosition(Point3(100,0,0));right->FinalizeTransformations();
 auto* csg=new CSGObject(CSG_UNION);csg->AssignObjects(left,right);csg->FinalizeTransformations();
 if(overrideMode==3)csg->AssignMaterial(*opaque);
 Object* top=csg;
 if(nested){auto* remote=new Object(geo);remote->AssignMaterial(*opaque);remote->SetPosition(Point3(200,0,0));remote->FinalizeTransformations();auto* outer=new CSGObject(CSG_UNION);outer->AssignObjects(top,remote);outer->FinalizeTransformations();top->release();remote->release();top=outer;}
 if(overrideMode==1 || overrideMode==2)top->AssignMaterial(overrideMode==1?*opaque:*cut);
 auto* phase=new IsotropicPhaseFunction;auto* medium=new HomogeneousMedium(RISEPel(1.),RISEPel(0.),*phase);top->AssignInteriorMedium(*medium);top->SetShadowParams(false,true);
 if(snapshot){auto* clone=top->CloneSnapshot();top->release();top=clone;}
 // Hidden, unused alpha and foreign scene roots must not affect this scan.
 auto* unused=new Object(geo);unused->AssignMaterial(*cut);unused->FinalizeTransformations();unused->SetWorldVisible(false);manager->AddItem(unused,"unused");
 auto* foreignObjects=new ObjectManager(false,false,4,8);auto* foreign=new Object(geo);foreign->AssignMaterial(*cut);foreign->FinalizeTransformations();foreignObjects->AddItem(foreign,"foreign");auto* foreignScene=new Scene;foreignScene->SetObjectManager(foreignObjects);
 manager->AddItem(top,"top");auto* scene=new Scene;scene->SetObjectManager(manager);
 std::vector<IShaderOp*> ops;IShader* shader=nullptr;RISE_API_CreateStandardShader(&shader,ops);IRayCaster* caster=nullptr;RISE_API_CreateRayCaster(&caster,false,10,*shader,true);caster->AttachScene(scene);
 const bool sceneAlpha=caster->GetLightSampler()->SceneHasAlphaCoverage();const Ray ray(Point3(0,0,-2),Vector3(0,0,1));
 RayIntersection raw(ray,nullRasterizerState);manager->IntersectRay(raw,true,true,false);
 Decisions decisions{.1,.1};MediumBoundaryHits hits;caster->CastShadowRaySampled(ray,4,decisions,&hits);
 auto* integrator=new BDPTIntegrator(8,8,StabilityConfig());
 const auto conditional=integrator->EvalConnectionTransmittance(ray,4,*scene,*caster,nullptr,nullptr,sceneAlpha?&hits:nullptr);
 const auto reference=integrator->EvalConnectionTransmittance(ray,4,*scene,*caster,nullptr,nullptr,&hits);
 const auto conditionalNM=integrator->EvalConnectionTransmittanceNM(ray,4,*scene,*caster,550,nullptr,nullptr,sceneAlpha?&hits:nullptr);
 std::cout<<"nested="<<nested<<" snapshot="<<snapshot<<" override="<<overrideMode<<" sceneAlpha="<<sceneAlpha<<" hitAlpha="<<raw.pMaterial->AlphaCoverage(raw.geometric)<<" records="<<hits.size()<<" selectedRGB="<<conditional.r<<" selectedNM="<<conditionalNM<<" authoritativeRGB="<<reference.r<<std::endl;
 Check(sceneAlpha==(overrideMode==0 || overrideMode==2),"capability matches effective CSG material");Check(std::fabs(conditional.r-reference.r)<1e-5,"selected RGB medium estimator matches accepted events");Check(std::fabs(conditionalNM-reference.r)<1e-5,"selected NM medium estimator matches accepted events");
 foreignScene->release();foreignObjects->release();foreign->release();unused->release();integrator->release();caster->release();shader->release();scene->release();manager->release();top->release();left->release();right->release();geo->release();medium->release();phase->release();cut->release();opaque->release();alpha->release();color->release();
 }
 std::cout<<passed<<" passed / "<<failed<<" failed"<<std::endl;return failed?1:0;
}

} // namespace Suite_AlphaCSGCapabilityTest

// ============================================================================
//  Sub-suite: AlphaEmitterNormalizationTest (from AlphaEmitterNormalizationTest.cpp)
// ============================================================================
namespace Suite_AlphaEmitterNormalizationTest {
// Production VCM rasterizer store must count rejected emission attempts.
static void Replace(std::string& s,const std::string& a,const std::string& b) {
 const auto at=s.find(a);if(at==std::string::npos){std::cerr<<"Missing fixture token "<<a;std::exit(2);}s.replace(at,a.size(),b);
}
int Run() {
 for(unsigned wavelength:{0u,2u})for(unsigned mode:{0u,2u}) {
  // VM-only (mode==0) relies solely on photons landing inside the 0.20 merge
  // radius on 8x8; budget 2048 spp for VM-only (vs 256 spp for VC+VM) and a
  // 0.08 band (still well inside the 0.09 double-count and 1.0 uncounted bugs).
  std::string rast=RastVCM(mode==0?2048u:256u);
  Replace(rast,"merge_radius 0.0","merge_radius 0.20");
  if(mode==0)Replace(rast,"vc_enabled true","vc_enabled false");
  if(wavelength) {
   Replace(rast,"vcm_pel_rasterizer","vcm_spectral_rasterizer");
   Replace(rast,"{\n","{\n hwss "+std::string(wavelength==2?"true":"false")+"\n");
  }
  std::string scene=ReceiverScene(kArea,false,0,kWide);
  Replace(scene,"color 0.01 0.01 0.01","color 0 0 0");
  const double base=Render(Assemble(rast,scene),"nonzero-radius opaque emitter");
  Replace(scene,"name mat_emit\n","name mat_emit\n alpha_mode blend\n alpha_coverage 0.3\n");
  const double alpha=Render(Assemble(rast,scene),"nonzero-radius alpha emitter");
  std::cout<<"wavelength="<<wavelength<<" mode="<<mode<<" opaque="<<base<<" alpha="<<alpha<<" ratio="<<alpha/base<<std::endl;
  Check(base>.01,"opaque emitter lights receiver with requested strategies");
  const double tol=(mode==0)?0.08:0.035;
  Check(alpha>=0 && std::fabs(alpha/base-.3)<tol,"emission attempts retain exactly one coverage factor");
 }
 std::cout<<passCount<<" passed / "<<failCount<<" failed"<<std::endl;return failCount?1:0;
}

} // namespace Suite_AlphaEmitterNormalizationTest

// ============================================================================
//  Sub-suite: AlphaRayContextTest (from AlphaRayContextTest.cpp)
// ============================================================================
namespace Suite_AlphaRayContextTest {
// Null alpha traversal preserves camera ray lines, UV footprints and coverage context.
using namespace RISE;
using namespace RISE::Implementation;
static int passed=0,failed=0;
static void Check(bool ok,const char* name) { (ok?passed:failed)++; if(!ok) std::cout<<"FAIL "<<name<<'\n'; }
struct FixedSampler : ISampler {
    Scalar Get1D() override { return .5; }
    Point2 Get2D() override { return Point2(.5,.5); }
};
class ContextCoverage : public UniformScalarPainter {
public:
    ContextCoverage():UniformScalarPainter(0){}
    ScalarTriple GetValuesAt(const RayIntersectionGeometric& ri) const override {
        return ScalarTriple(ri.range>9.9 && std::fabs(ri.ray.origin.z+10)<1e-12 ? .8 : .2);
    }
};
static void Run(bool originOffsets) {
    auto* manager=new ObjectManager(false,false,4,8);
    auto* white=new UniformColorPainter(RISEPel(1,1,1));
    auto* black=new UniformColorPainter(RISEPel(0,0,0));
    auto* texture=new CheckerPainter(.1,*white,*black);
    auto* receiverMat=new LambertianMaterial(*texture);
    auto* holeMat=new LambertianMaterial(*white);
    auto* zero=new UniformScalarPainter(0); holeMat->SetAlpha(zero,eAlphaMask,.5);
    auto* plane=new InfinitePlaneGeometry(1,1);
    auto* sphere=new SphereGeometry(1);
    auto* receiver=new Object(sphere); receiver->AssignMaterial(*receiverMat); receiver->SetPosition(Point3(0,0,1));receiver->FinalizeTransformations();
    manager->AddItem(receiver,"receiver");
    Ray ray(Point3(.07,.09,-10),Vector3(0,0,1)); ray.hasDifferentials=true;
    ray.diffs.rxOrigin=originOffsets?Vector3(.03,0,0):Vector3(0,0,0);
    ray.diffs.ryOrigin=originOffsets?Vector3(0,.04,0):Vector3(0,0,0);
    ray.diffs.rxDir=Vector3Ops::Normalize(Vector3(.01,0,1))-ray.Dir();
    ray.diffs.ryDir=Vector3Ops::Normalize(Vector3(0,.02,1))-ray.Dir();
    RasterizerState rast={0}; FixedSampler sampler;
    RayIntersection baseline(ray,rast);manager->IntersectRaySampled(baseline,sampler);
    Check(baseline.geometric.bHit && baseline.geometric.txFootprint.valid,"unobstructed textured receiver has valid UV footprint");
    for(int i=0;i<2;++i) {
        auto* sheet=new Object(plane);sheet->AssignMaterial(*holeMat);sheet->SetPosition(Point3(0,0,i==0?-5:-2));sheet->FinalizeTransformations();
        manager->AddItem(sheet,i==0?"hole1":"hole2");safe_release(sheet);
        RayIntersection hit(ray,rast);manager->IntersectRaySampled(hit,sampler);
        Check(hit.geometric.bHit && hit.pObject==receiver,"MASK0 sheets retain receiver hit");
        Check(std::fabs(hit.geometric.range-baseline.geometric.range)<1e-9,"null traversal preserves full camera distance");
        const auto& a=baseline.geometric.txFootprint;const auto& b=hit.geometric.txFootprint;
        std::cout<<"originOffsets="<<originOffsets<<" sheets="<<i+1<<" width="<<b.worldWidth<<" reference="<<a.worldWidth<<" dudx="<<b.dudx<<" reference="<<a.dudx<<'\n';
        Check(b.valid && std::fabs(b.worldWidth-a.worldWidth)<1e-9,"null traversal preserves world texture filter width");
        Check(std::fabs(b.dudx-a.dudx)<1e-9 && std::fabs(b.dudy-a.dudy)<1e-9 && std::fabs(b.dvdx-a.dvdx)<1e-9 && std::fabs(b.dvdy-a.dvdy)<1e-9,"null traversal preserves entire UV Jacobian");
        Check(hit.geometric.ray.origin.z==ray.origin.z && hit.geometric.ray.diffs.rxOrigin.x==ray.diffs.rxOrigin.x,"published ray retains original differential context");
    }
    auto* context=new ContextCoverage();receiverMat->SetAlpha(context,eAlphaBlend,.5);
    RayIntersection hit(ray,rast);manager->IntersectRaySampled(hit,sampler);
    Check(hit.geometric.bHit && hit.pObject==receiver && hit.acceptedAlphaCoverage==.8,"coverage painter observes full original ray and distance");
    safe_release(context);safe_release(receiver);safe_release(sphere);safe_release(plane);safe_release(manager);safe_release(receiverMat);safe_release(holeMat);safe_release(zero);safe_release(texture);safe_release(white);safe_release(black);
}
int Run() { Run(false);Run(true);std::cout<<passed<<" passed / "<<failed<<" failed\n";return failed?1:0; }

} // namespace Suite_AlphaRayContextTest

// ============================================================================
//  Sub-suite: AlphaSamplerLaneTest (from AlphaSamplerLaneTest.cpp)
// ============================================================================
namespace Suite_AlphaSamplerLaneTest {
// DL-214: variable alpha work cannot alias bounce dimensions or replay a lane.
using namespace RISE;
using namespace RISE::Implementation;
static int pass=0,fail=0;
static void Check(bool b,const char* s){(b?pass:fail)++;if(!b)std::cout<<"FAIL "<<s<<'\n';}
struct Probe : PSSMLTSampler {
    Probe():PSSMLTSampler(73,.3){}
    unsigned Index() const{return sampleIndex;}
    int Stream() const{return streamIndex;}
    Scalar Stored(unsigned i){return FindOrCreateExtraStream(3072)[i].value;}
    size_t AlphaSize(){return FindOrCreateExtraStream(3072).size();}
};
int Run(){
    SobolSampler sobol(29,73),reference(29,73);
    std::set<Scalar> values;
    bool match=true;
    for(unsigned i=0;i<8192;++i){
        sobol.StartStream(int(i%139264)); reference.StartStream(int(i%139264));
        const auto a=sobol.GetAlpha1D();values.insert(a);
        match &= a==SobolSequence::Sample(29,(1u<<29)+i,73);
        match &= sobol.Get1D()==reference.Get1D();
    }
    Check(match,"Sobol alpha is reserved dimension; normal stream unchanged");
    Check(values.size()==8192,"StartStream never reuses alpha dimensions");
    Probe p; p.StartIteration();p.StartStream(17);p.Get1D();
    const unsigned index=p.Index();const int stream=p.Stream();
    values.clear();for(int i=0;i<2048;++i){p.StartStream(17);values.insert(p.GetAlpha1D());}
    Check(p.AlphaSize()==2048 && values.size()==2048,"PSSMLT stream resets do not reset alpha counter");
    p.StartStream(stream);for(unsigned i=0;i<index;++i)p.Get1D();
    p.GetAlpha1D();Check(p.Index()==index && p.Stream()==stream,"alpha preserves normal primary vector cursor");
    p.Accept();const Scalar accepted=p.Stored(0);
    p.StartIteration();p.GetAlpha1D();Check(p.AlphaSize()==2049,"new mutation resets alpha cursor without allocating a new lane");
    p.Reject();Check(p.Stored(0)==accepted,"rejected alpha mutation restores accepted primary state");
    std::cout<<pass<<" passed / "<<fail<<" failed\n";return fail?1:0;
}

} // namespace Suite_AlphaSamplerLaneTest

// ============================================================================
//  Sub-suite: AlphaSnapshotTest (from AlphaSnapshotTest.cpp)
// ============================================================================
namespace Suite_AlphaSnapshotTest {
// Snapshot material reconstruction must preserve root alpha and painter ownership.
using namespace RISE;using namespace RISE::Implementation;
int Run(){int pass=0,fail=0;auto check=[&](bool ok,const char* label){(ok?pass:fail)++;std::cout<<(ok?"PASS ":"FAIL ")<<label<<std::endl;};
 const RayIntersectionGeometric ri(Ray(Point3(0,0,0),Vector3(0,0,1)),nullRasterizerState);
 auto* color=new UniformColorPainter(RISEPel(.5));
 for(unsigned mode=0;mode<3;++mode){
  auto* mat=new LambertianMaterial(*color);auto* alpha=new UniformScalarPainter(.6);
  mat->SetAlpha(alpha,static_cast<AlphaMode>(mode),.75);alpha->release();
  const IMaterial* clone=CloneMaterialForSnapshot(mat);
  check(clone!=mat,"standard material is independently reconstructed");
  const double expected=mode==0?1:mode==1?0:.6;
  check(std::fabs(clone->AlphaCoverage(ri)-expected)<1e-12,"mode and nondefault cutoff preserved");
  mat->SetAlpha(nullptr,eAlphaOpaque,.5);mat->release();
  check(std::fabs(clone->AlphaCoverage(ri)-expected)<1e-12,"clone owns alpha painter across source rebind and destruction");
  clone->release();
 }
 auto* base=new LambertianMaterial(*color);auto* a=new UniformScalarPainter(.2);base->SetAlpha(a,eAlphaBlend,.5);a->release();
 auto* inner=new LambertianLuminaireMaterial(*color,1,*base);a=new UniformScalarPainter(.3);inner->SetAlpha(a,eAlphaBlend,.5);a->release();
 auto* outer=new LambertianLuminaireMaterial(*color,1,*inner);a=new UniformScalarPainter(.4);outer->SetAlpha(a,eAlphaBlend,.5);a->release();
 const IMaterial* clone=CloneMaterialForSnapshot(outer);
 check(std::fabs(clone->AlphaCoverage(ri)-.4)<1e-12,"nested wrapper preserves root alpha rather than child alpha");
 outer->release();inner->release();base->release();color->release();
 check(std::fabs(clone->AlphaCoverage(ri)-.4)<1e-12,"existing shared-wrapper policy retains root and painter lifetime");clone->release();
 std::cout<<pass<<" passed / "<<fail<<" failed"<<std::endl;return fail?1:0;
}

} // namespace Suite_AlphaSnapshotTest

// ============================================================================
//  Sub-suite: AlphaSubsurfaceContextTest (from AlphaSubsurfaceContextTest.cpp)
// ============================================================================
namespace Suite_AlphaSubsurfaceContextTest {
// DL-214: coverage multiplies the selected nonlocal kernel endpoint;
// its geometric chord/domain proposal and PDF remain unchanged.
using namespace RISE;using namespace RISE::Implementation;
static int pass=0,fail=0;
static void Check(bool b,const char* s){(b?pass:fail)++;if(!b)std::cout<<"FAIL "<<s<<'\n';}
struct PairedSampler:ISampler {
    RandomNumberGenerator ordinary,alpha;unsigned calls=0,alphaCalls=0;
    explicit PairedSampler(unsigned seed):ordinary(seed),alpha(seed+90123){}
    Scalar Get1D() override {++calls;return ordinary.CanonicalRandom();}
    Point2 Get2D() override {const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV );}
    Scalar GetAlpha1D() override {++alphaCalls;return alpha.CanonicalRandom();}
};
struct CountSphere:SphereGeometry {
    mutable unsigned count=0;CountSphere():SphereGeometry(1){}
    void IntersectRay(RayIntersectionGeometric& ri,bool f,bool b,bool e)const override {++count;SphereGeometry::IntersectRay(ri,f,b,e);}
};
class RasterCoverage:public IScalarPainter,public Reference {
public:ScalarTriple GetValuesAt(const RayIntersectionGeometric& r)const override {
 return ScalarTriple(r.rast.x==17 && r.rast.y==29 ? .5 : 1);
}
};
int Run(){
 auto* ior=new UniformScalarPainter(1.3);auto* absorption=new RGBScalarPainter(.05,.05,.05);auto* scattering=new RGBScalarPainter(1,1,1);
 auto* mat=new SubSurfaceScatteringMaterial(*ior,*absorption,*scattering,0,.2);auto* geo=new CountSphere();auto* object=new Object(geo);object->AssignMaterial(*mat);object->FinalizeTransformations();
 auto* enclosingGeo=new SphereGeometry(5);auto* enclosing=new Object(enclosingGeo);enclosing->FinalizeTransformations();
 auto* manager=new ObjectManager(false,false,4,8);manager->AddItem(object,"sss");manager->AddItem(enclosing,"enclosing");
 ExpressionProgram prog=ExpressionProgram::Invalid();ExpressionProgram::Builder builder;builder.EnableContextVars(true);
 Check(builder.Finalize("1-interior(2)",prog),"production interior expression compiles");
 std::vector<ParamSpec> params;auto* expression=new ExpressionScalarPainter(prog,params);auto* raster=new RasterCoverage;
 const RasterizerState rasterState={17,29};RayIntersection entry(Ray(Point3(0,-3,0),Vector3(0,1,0)),rasterState);manager->IntersectRay(entry,true,true,false);
 Check(entry.geometric.bHit&&entry.pObject==object,"manager hit reaches SSS sphere inside enclosing sphere");
 Check(expression->GetValuesAt(entry.geometric).v[0]==0,"manager scene context yields closed-form zero coverage");
 Check(raster->GetValuesAt(entry.geometric).v[0]==.5,"manager raster context yields half coverage");
 for(bool walk:{false,true})for(bool rasterMode:{false,true})for(Scalar nm:{0.,550.}){
  unsigned baseValid=0,alphaValid=0;bool proposals=true,stamps=true,draws=true,weights=true;
  for(unsigned k=0;k<4000;++k){
   auto sample=[&](PairedSampler& sampler){return walk?RandomWalkSSS::SampleExit(entry.geometric,object,RISEPel(.05),RISEPel(1),RISEPel(1.05),0,1.3,64,sampler,nm):BSSRDFSampling::SampleEntryPoint(entry.geometric,object,mat,sampler,nm);};
   PairedSampler a(k+1),b(k+1);mat->SetAlpha(nullptr,eAlphaOpaque,.5);geo->count=0;const auto base=sample(a);const unsigned hits=geo->count;
   mat->SetAlpha(rasterMode?static_cast<IScalarPainter*>(raster):expression,rasterMode?eAlphaBlend:eAlphaMask,.5);geo->count=0;const auto alpha=sample(b);
   proposals &= geo->count==hits;
   draws &= a.alphaCalls==0 && b.alphaCalls==(rasterMode&&base.valid?1u:0u);
   if(alpha.valid)weights &= base.valid && base.pdfSurface==alpha.pdfSurface && base.weight.r==alpha.weight.r && base.weightNM==alpha.weightNM && a.calls==b.calls;baseValid+=base.valid;alphaValid+=alpha.valid;
   if(alpha.valid)stamps &= alpha.acceptedAlphaCoverage==.5;
  }
  std::cout<<"walk="<<walk<<" raster="<<rasterMode<<" nm="<<nm<<" opaque="<<baseValid<<" alpha="<<alphaValid<<std::endl;
  Check(baseValid>100,"valid opaque proposal control");Check(proposals,"coverage leaves geometric query count unchanged");
  Check(rasterMode?std::fabs(double(alphaValid)/baseValid-.5)<.035:alphaValid==0,"endpoint alpha sees forwarded scene and raster context");
  Check(draws,"only selected endpoint draws alpha");Check(weights,"accepted ordinary draws PDF and weights unchanged");
  Check(stamps,"accepted context-sensitive coverage stamp is exact");
 }
 manager->release();enclosing->release();enclosingGeo->release();object->release();geo->release();mat->release();expression->release();raster->release();scattering->release();absorption->release();ior->release();
 std::cout<<pass<<" passed / "<<fail<<" failed"<<std::endl;return fail?1:0;
}

} // namespace Suite_AlphaSubsurfaceContextTest

// ============================================================================
//  Sub-suite: AlphaBSSRDFMaterialTest (from AlphaBSSRDFMaterialTest.cpp)
// ============================================================================
namespace Suite_AlphaBSSRDFMaterialTest {
// DL-214: coverage multiplies the selected nonlocal kernel endpoint;
// its geometric chord/domain proposal and PDF remain unchanged.
using namespace RISE;using namespace RISE::Implementation;
static int pass=0,fail=0;
static void Check(bool b,const char* s){(b?pass:fail)++;if(!b)std::cout<<"FAIL "<<s<<'\n';}
struct PairedSampler:ISampler {
    RandomNumberGenerator ordinary,alpha;unsigned calls=0,alphaCalls=0;
    explicit PairedSampler(unsigned seed):ordinary(seed),alpha(seed+90123){}
    Scalar Get1D() override {++calls;return ordinary.CanonicalRandom();}
    Point2 Get2D() override {const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV );}
    Scalar GetAlpha1D() override {++alphaCalls;return alpha.CanonicalRandom();}
};
struct CountSphere:SphereGeometry {
    mutable unsigned count=0;CountSphere():SphereGeometry(1){}
    void IntersectRay(RayIntersectionGeometric& ri,bool f,bool b,bool e)const override {++count;SphereGeometry::IntersectRay(ri,f,b,e);}
};


class ShiftUV:public IRayIntersectionModifier,public Reference{public:void Modify(RayIntersectionGeometric& r)const override{r.ptCoord.x=2;}};
class UVMask:public IScalarPainter,public Reference{public:ScalarTriple GetValuesAt(const RayIntersectionGeometric& r)const override{return ScalarTriple(r.ptCoord.x>1.5?1:0);}};
int Run(){
 auto* ior=new UniformScalarPainter(1.3);auto* absorption=new RGBScalarPainter(.05,.05,.05);auto* scattering=new RGBScalarPainter(1,1,1);auto* coverage=new UVMask;
 auto* entryMat=new SubSurfaceScatteringMaterial(*ior,*absorption,*scattering,0,.2);auto* otherMat=new SubSurfaceScatteringMaterial(*ior,*absorption,*scattering,0,.2);
 auto* geo=new CountSphere();auto* a=new Object(geo);a->AssignMaterial(*entryMat);a->SetPosition(Point3(-.5,0,0));a->FinalizeTransformations();auto* b=new Object(geo);b->AssignMaterial(*otherMat);b->SetPosition(Point3(.5,0,0));b->FinalizeTransformations();
 auto* csg=new CSGObject(CSG_UNION);csg->AssignObjects(a,b);csg->FinalizeTransformations();
 const Ray ray(Point3(-.01,-3,0),Vector3(0,1,0));RayIntersection entry(ray,nullRasterizerState);csg->IntersectRay(entry,RISE_INFINITY,true,true,false);
 Check(entry.geometric.bHit&&entry.pMaterial==entryMat,"entry comes from opaque left operand");
 auto* modifier=new ShiftUV;
 for(bool modified:{false,true})for(Scalar nm:{0.,550.}){
 if(modified)b->AssignModifier(*modifier);
 bool proposals=true,weights=true,draws=true;
 unsigned baseRight=0,alphaRight=0,baseLeft=0,alphaLeft=0,identityMatches=0,baseIdentityMatches=0;double stamp=0;bool modifierPreserved=true;
 for(unsigned k=0;k<4000;++k){
 PairedSampler u(k+1),v(k+1);otherMat->SetAlpha(nullptr,eAlphaOpaque,.5);geo->count=0;const auto base=BSSRDFSampling::SampleEntryPoint(entry.geometric,csg,entryMat,u,nm);
 const unsigned baseHits=geo->count;geo->count=0;otherMat->SetAlpha(coverage,eAlphaMask,.5);const auto alpha=BSSRDFSampling::SampleEntryPoint(entry.geometric,csg,entryMat,v,nm);
 proposals &= geo->count==baseHits;draws &= u.alphaCalls==0 && v.alphaCalls==0;
 if(alpha.valid)weights &= base.valid && base.pdfSurface==alpha.pdfSurface && base.weightNM==alpha.weightNM && base.weight.r==alpha.weight.r && u.calls==v.calls && alpha.acceptedAlphaCoverage==1;
 if(base.valid){if(base.entryPoint.x>0){
 ++baseRight;
 const Ray probe(Point3Ops::mkPoint3(base.entryPoint,base.entryGeomNormal*1e-4),-base.entryGeomNormal);RayIntersection hit(probe,nullRasterizerState);csg->IntersectRay(hit,1e-3,true,true,false);
 if(hit.geometric.bHit&&hit.pMaterial==otherMat&&hit.pMaterial->AlphaCoverage(hit.geometric)==0)++baseIdentityMatches;
 if(modified)modifierPreserved &= base.ptCoord.x==2;
 }else ++baseLeft;}
 if(alpha.valid){if(alpha.entryPoint.x>0){++alphaRight;stamp=alpha.acceptedAlphaCoverage;const Ray probe(Point3Ops::mkPoint3(alpha.entryPoint,alpha.entryGeomNormal*1e-4),-alpha.entryGeomNormal);RayIntersection hit(probe,nullRasterizerState);csg->IntersectRay(hit,1e-3,true,true,false);if(hit.geometric.bHit&&hit.pMaterial==otherMat&&hit.pMaterial->AlphaCoverage(hit.geometric)==0)++identityMatches;}else ++alphaLeft;}
 }
 std::cout<<"modified="<<modified<<" nm="<<nm<<" opaqueRight="<<baseRight<<" maskedRight="<<alphaRight<<" opaqueLeft="<<baseLeft<<" maskedLeft="<<alphaLeft<<" confirmedRightMaterial="<<identityMatches<<" maskedStamp="<<stamp<<std::endl;
 Check(baseIdentityMatches==baseRight,"every opaque proposed right endpoint independently has MASK0 material");Check(modifierPreserved,"endpoint shading UV modifier remains active");
 Check(proposals,"all geometric chord candidate counts unchanged");Check(weights,"retained endpoint PDFs weights and ordinary draws unchanged");Check(draws,"deterministic MASK uses no random alpha draw");
 Check(identityMatches==alphaRight,"selected right endpoints really carry MASK0 right material");Check(baseRight>100,"geometric kernel reaches right endpoint material");Check(alphaRight==0,"MASK0 right endpoints rejected");Check(alphaLeft==baseLeft,"opaque left endpoints preserved");
 }
 modifier->release();csg->release();a->release();b->release();geo->release();entryMat->release();otherMat->release();coverage->release();scattering->release();absorption->release();ior->release();
 std::cout<<pass<<" passed / "<<fail<<" failed"<<std::endl;return fail?1:0;
}

} // namespace Suite_AlphaBSSRDFMaterialTest

// ============================================================================
//  Sub-suite: AlphaRandomWalkMaterialTest (from AlphaRandomWalkMaterialTest.cpp)
// ============================================================================
namespace Suite_AlphaRandomWalkMaterialTest {
// DL-214: coverage multiplies the selected nonlocal kernel endpoint;
// its geometric chord/domain proposal and PDF remain unchanged.
using namespace RISE;using namespace RISE::Implementation;
static int pass=0,fail=0;
static void Check(bool b,const char* s){(b?pass:fail)++;if(!b)std::cout<<"FAIL "<<s<<'\n';}
struct PairedSampler:ISampler {
    RandomNumberGenerator ordinary,alpha;unsigned calls=0,alphaCalls=0;
    explicit PairedSampler(unsigned seed):ordinary(seed),alpha(seed+90123){}
    Scalar Get1D() override {++calls;return ordinary.CanonicalRandom();}
    Point2 Get2D() override {const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV );}
    Scalar GetAlpha1D() override {++alphaCalls;return alpha.CanonicalRandom();}
};
struct CountSphere:SphereGeometry {
    mutable unsigned count=0;CountSphere():SphereGeometry(1){}
    void IntersectRay(RayIntersectionGeometric& ri,bool f,bool b,bool e)const override {++count;SphereGeometry::IntersectRay(ri,f,b,e);}
};


class ShiftUV:public IRayIntersectionModifier,public Reference{public:void Modify(RayIntersectionGeometric& r)const override{r.ptCoord.x=2;}};
class UVAlpha:public IScalarPainter,public Reference{public:ScalarTriple GetValuesAt(const RayIntersectionGeometric& r)const override{return ScalarTriple(r.ptCoord.x>1.5?1:.5);}};
// Force the documented front-face fallback while retaining the same sphere
// boundary geometry. This is a branch-control fixture, not a physical mesh.
class FallbackObject:public Object {
public:
    explicit FallbackObject(IGeometry* g):Object(g){}
    void IntersectRay(RayIntersection& r,const Scalar d,const bool f,const bool b,const bool e)const override {
        if(!f && b)return;
        Object::IntersectRay(r,d,true,true,e);
    }
};
int Run(){
 for(int kind=0;kind<8;++kind)for(Scalar nm:{0.,550.}){
    auto* ior=new UniformScalarPainter(1.3);auto* absorption=new RGBScalarPainter(.05,.05,.05);auto* scattering=new RGBScalarPainter(1,1,1);auto* coverage=new UVAlpha;
    auto* mat=new SubSurfaceScatteringMaterial(*ior,*absorption,*scattering,0,.2);
    auto* overrideMat=new SubSurfaceScatteringMaterial(*ior,*absorption,*scattering,0,.2);
    auto* geo=new CountSphere();Object* object=kind==7?new FallbackObject(geo):new Object(geo);
    object->AssignMaterial(*mat);object->FinalizeTransformations();
    auto* modifier=new ShiftUV;if(kind==2 || kind==7)object->AssignModifier(*modifier);
    Object* top=object;top->addref();
    // 0 plain; 1 inherited; 2 modified; 3 nested; 4 snapshot;
    // 5 opaque root override; 6 alpha root override; 7 modified fallback.
    if(kind==1 || (kind>=3 && kind<=6)){
        const int levels=kind==3?2:1;
        for(int level=0;level<levels;++level){
            auto* remote=new Object(geo);remote->AssignMaterial(*mat);remote->SetPosition(Point3(100*(level+1),0,0));remote->FinalizeTransformations();
            auto* composite=new CSGObject(CSG_UNION);composite->AssignObjects(top,remote);composite->FinalizeTransformations();top->release();remote->release();top=composite;
        }
    }
    if(kind==5 || kind==6)top->AssignMaterial(*overrideMat);
    // Snapshot clones scalar slots independently; change mode on both its
    // actual leaf binding and the live original for paired opaque/alpha runs.
    if(kind==4){auto* clone=top->CloneSnapshot();top->release();top=clone;}
    RayIntersectionGeometric ri(Ray(Point3(0,-3,0),Vector3(0,1,0)),nullRasterizerState);ri.bHit=true;ri.ptIntersection=Point3(0,-1,0);ri.ptObjIntersec=ri.ptIntersection;ri.vNormal=Vector3(0,-1,0);ri.vGeomNormal=ri.vNormal;ri.onb.CreateFromW(ri.vNormal);
    RayIntersection materialHit(Ray(Point3(0,-3,0),Vector3(0,1,0)),nullRasterizerState);top->IntersectRay(materialHit,10,true,true,false);
    auto* effective=const_cast<IMaterial*>(materialHit.pMaterial);
    Check(effective!=nullptr,"actual endpoint material exists");
    unsigned baseValid=0,alphaValid=0;bool proposals=true,weights=true,draws=true,modified=true;
    for(unsigned k=0;k<4000;++k){
        auto sample=[&](PairedSampler& sampler){return RandomWalkSSS::SampleExit(ri,top,RISEPel(.05),RISEPel(1),RISEPel(1.05),0,1.3,64,sampler,nm);};
        PairedSampler a(k+1),b(k+1);mat->SetAlpha(nullptr,eAlphaOpaque,.5);effective->SetAlpha(nullptr,eAlphaOpaque,.5);geo->count=0;const auto base=sample(a);const unsigned hits=geo->count;
        mat->SetAlpha(coverage,eAlphaBlend,.5);effective->SetAlpha(kind==5?nullptr:coverage,kind==5?eAlphaOpaque:eAlphaBlend,.5);geo->count=0;const auto alpha=sample(b);
        proposals &= geo->count==hits && a.calls==b.calls;
        draws &= a.alphaCalls==0 && b.alphaCalls==(base.valid && kind!=5?1u:0u);
        baseValid+=base.valid;alphaValid+=alpha.valid;
        if(alpha.valid){weights &= base.valid && base.pdfSurface==alpha.pdfSurface && base.cosinePdf==alpha.cosinePdf && base.weightNM==alpha.weightNM && base.weight.r==alpha.weight.r && alpha.acceptedAlphaCoverage==(kind==5?1:.5);if(kind==2 || kind==7)modified &= alpha.ptCoord.x==2;}
    }
    std::cout<<"kind="<<kind<<" nm="<<nm<<" opaque="<<baseValid<<" alpha="<<alphaValid<<std::endl;
    Check(baseValid>100,"valid opaque-domain endpoint control");
    Check(kind==5?alphaValid==baseValid:std::fabs(double(alphaValid)/baseValid-.5)<.035,"effective pre-modifier endpoint coverage including override");
    Check(proposals,"all geometric queries and ordinary proposal draws unchanged");
    Check(weights,"accepted coverage stamp PDFs and weights unchanged");
    Check(draws,"one final alpha draw only, no internal boundary draws");
    Check(modified,"shading modifier still reaches returned endpoint");
    top->release();object->release();modifier->release();geo->release();overrideMat->release();mat->release();coverage->release();scattering->release();absorption->release();ior->release();
 }
 std::cout<<pass<<" passed / "<<fail<<" failed"<<std::endl;return fail?1:0;
}

} // namespace Suite_AlphaRandomWalkMaterialTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "AlphaCSGCapabilityTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaCSGCapabilityTest] ---\n");
		const int rc = Suite_AlphaCSGCapabilityTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaCSGCapabilityTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaEmitterNormalizationTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaEmitterNormalizationTest] ---\n");
		const int rc = Suite_AlphaEmitterNormalizationTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaEmitterNormalizationTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaRayContextTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaRayContextTest] ---\n");
		const int rc = Suite_AlphaRayContextTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaRayContextTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaSamplerLaneTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaSamplerLaneTest] ---\n");
		const int rc = Suite_AlphaSamplerLaneTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaSamplerLaneTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaSnapshotTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaSnapshotTest] ---\n");
		const int rc = Suite_AlphaSnapshotTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaSnapshotTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaSubsurfaceContextTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaSubsurfaceContextTest] ---\n");
		const int rc = Suite_AlphaSubsurfaceContextTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaSubsurfaceContextTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaBSSRDFMaterialTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaBSSRDFMaterialTest] ---\n");
		const int rc = Suite_AlphaBSSRDFMaterialTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaBSSRDFMaterialTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaRandomWalkMaterialTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaRandomWalkMaterialTest] ---\n");
		const int rc = Suite_AlphaRandomWalkMaterialTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaRandomWalkMaterialTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== AlphaGeometryMediaUnitSuite: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
