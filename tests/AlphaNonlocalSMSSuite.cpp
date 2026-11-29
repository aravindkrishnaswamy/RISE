//////////////////////////////////////////////////////////////////////
//
//  AlphaNonlocalSMSSuite.cpp
//  Consolidated Alpha specular manifold sampling (SMS) geometry, reciprocity, and transport tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>
#include <cmath>
#include "../src/Library/Geometry/EllipsoidGeometry.h"
#include "../src/Library/Geometry/BoxGeometry.h"
#include "../src/Library/Objects/CSGObject.h"
#include "../src/Library/Geometry/SDFGeometry.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Materials/PerfectReflectorMaterial.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Utilities/ManifoldSolver.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/RISE_API.h"
#include <chrono>
#include "../src/Library/Geometry/ClippedPlaneGeometry.h"
#include "../src/Library/Managers/LightManager.h"
#include "../src/Library/Lights/PointLight.h"

// ============================================================================
//  Sub-suite: AlphaSMSGeometryTest (from AlphaSMSGeometryTest.cpp)
// ============================================================================
namespace Suite_AlphaSMSGeometryTest {
// DL-214: final SMS alpha uses the geometry hit that produced its endpoint.
using namespace RISE; using namespace RISE::Implementation;
static int passed=0,failed=0;
static void Check(bool b,const char* label){(b?passed:failed)++;std::cout<<(b?"PASS ":"FAIL ")<<label<<std::endl;}
class DrawSampler:public IndependentSampler {
public: unsigned draws=0; explicit DrawSampler(const RandomNumberGenerator& r):IndependentSampler(r){}
 Scalar GetAlpha1D()override{++draws;return .25;}
};
class CountingEllipsoid:public EllipsoidGeometry {
public: mutable unsigned smoothCalls=0,physicalCalls=0;
 CountingEllipsoid():EllipsoidGeometry(Vector3(1,1,1)){}
 bool ComputeAnalyticalDerivatives(const Point2& uv,Scalar sm,Point3& p,Vector3& n,Vector3& u,Vector3& v,Vector3& nu,Vector3& nv)const override{
  if(sm>0)++smoothCalls;else ++physicalCalls;
  return EllipsoidGeometry::ComputeAnalyticalDerivatives(uv,sm,p,n,u,v,nu,nv);
 }
};
class ShiftUV:public IRayIntersectionModifier,public Reference {
public:void Modify(RayIntersectionGeometric& r)const override{r.ptCoord.x+=10;r.derivatives.valid=false;}
};
class PreModifierAlpha:public UniformScalarPainter {
public:PreModifierAlpha():UniformScalarPainter(.5){}
 ScalarTriple GetValuesAt(const RayIntersectionGeometric& r)const override{return ScalarTriple(r.ptCoord.x<2?.5:0);}
};
static void Run(bool sdf,double scale,bool stretch=false,bool twoStage=false,bool modifier=false){
 std::cout<<"CASE sdf="<<sdf<<" scale="<<scale<<std::endl;
 auto* white=new UniformColorPainter(RISEPel(1)); auto* mirror=new PerfectReflectorMaterial(*white);
 std::vector<SDFGeometry::Part> parts;
 Check(SDFGeometry::ParsePartLines("sphere union 0  0 0 0  0 0 0  1 1 1  1 0 0  0","review-sms",parts),"valid source geometry");
 IGeometry* geo=twoStage?static_cast<IGeometry*>(new CountingEllipsoid):sdf?static_cast<IGeometry*>(new SDFGeometry(parts,256,.002)):static_cast<IGeometry*>(new SphereGeometry(1));
 auto* obj=new Object(geo);obj->AssignMaterial(*mirror);obj->SetScale(scale);if(stretch)obj->SetStretch(Vector3(2,1,.5));obj->SetPosition(Point3(0,2*scale,0));obj->FinalizeTransformations();if(modifier){auto* m=new ShiftUV;obj->AssignModifier(*m);m->release();}
 auto* remoteGeo=new SphereGeometry(1);auto* remoteMat=new LambertianMaterial(*white);auto* remote=new Object(remoteGeo);remote->AssignMaterial(*remoteMat);remote->SetPosition(Point3(100,100,100));remote->FinalizeTransformations();auto* one=new UniformScalarPainter(1);auto* zero=new UniformScalarPainter(0);
 auto* objects=new ObjectManager(false,false,4,8);objects->AddItem(obj,"mirror");objects->AddItem(remote,"remote");auto* scene=new Scene;scene->SetObjectManager(objects);
 std::vector<IShaderOp*> ops;IShader* shader=nullptr;RISE_API_CreateStandardShader(&shader,ops);IRayCaster* caster=nullptr;RISE_API_CreateRayCaster(&caster,false,8,*shader,true);caster->AttachScene(scene);
 ManifoldSolverConfig cfg;cfg.twoStage=twoStage;cfg.targetBounces=1;cfg.maxChainDepth=1;auto* solver=new ManifoldSolver(cfg);RandomNumberGenerator rng(214);IndependentSampler sampler(rng);
 const Point3 start(-.5*scale,0,0),light(.5*scale,0,0);
 const auto solve=[&](){std::vector<ManifoldVertex> chain;const unsigned n=solver->BuildSeedChain(start,Point3(0,scale,0),*scene,*caster,chain,false,nullptr,&sampler);Check(n==1,"production seed trace reaches one mirror");return solver->Solve(start,Vector3(0,1,0),light,Vector3(0,1,0),chain,sampler);};
 auto original=solve();Check(original.valid&&original.specularChain.size()==1,"production Newton solve succeeds");
 if(!original.valid||original.specularChain.size()!=1)return;
 const auto& v=original.specularChain[0];
 std::cout<<"position="<<v.position.x<<","<<v.position.y<<","<<v.position.z<<std::endl;
 for(double eps:{.0001,.05*scale}){RayIntersection ri(Ray(Point3Ops::mkPoint3(v.position,v.geomNormal*eps),-v.geomNormal),nullRasterizerState);obj->IntersectRay(ri,eps*2,true,true,false);std::cout<<"probe eps="<<eps<<" hit="<<ri.geometric.bHit<<" sameMaterial="<<(ri.pMaterial==mirror)<<" distance="<<Point3Ops::Distance(ri.geometric.ptIntersection,v.position)<<std::endl;if(eps!=.0001)Check(ri.geometric.bHit&&ri.pMaterial==mirror&&Point3Ops::Distance(ri.geometric.ptIntersection,v.position)<1e-5*scale,"independent endpoint identity matches actual mirror");}
 Check(!v.alphaEndpoint,"fully opaque solve retains no alpha payload");
 Check(!caster->GetLightSampler()->SceneHasAlphaCoverage(),"opaque capability control");Check(solver->CheckChainVisibility(start,light,original.specularChain,*caster,&sampler),"opaque solved path visible");
 remoteMat->SetAlpha(one,eAlphaMask,.5);scene->BumpLightTopologyGeneration();caster->AttachScene(scene);
 auto remoteResult=solve();Check(remoteResult.valid&&remoteResult.specularChain.size()==1,"remote MASK1 keeps actual Newton solve valid");
 Check(caster->GetLightSampler()->SceneHasAlphaCoverage(),"remote MASK1 capability active");Check(solver->CheckChainVisibility(start,light,remoteResult.specularChain,*caster,&sampler),"remote MASK1 preserves physical path visibility");
 remoteMat->SetAlpha(nullptr,eAlphaOpaque,.5);mirror->SetAlpha(one,eAlphaMask,.5);scene->BumpLightTopologyGeneration();caster->AttachScene(scene);
 auto maskResult=solve();Check(maskResult.valid&&maskResult.specularChain.size()==1,"mirror MASK1 keeps actual Newton solve valid");Check(solver->CheckChainVisibility(start,light,maskResult.specularChain,*caster,&sampler),"mirror MASK1 preserves physical path visibility");
 Check(maskResult.specularChain[0].HasAlphaEndpoint(),"solved alpha endpoint owns valid position-producing record");
 auto copied=maskResult.specularChain;
 Check(copied[0].alphaEndpoint==maskResult.specularChain[0].alphaEndpoint,"Newton chain copy shares immutable endpoint record");
 copied[0].position.x=std::nextafter(copied[0].position.x,RISE_INFINITY);
 Check(!copied[0].HasAlphaEndpoint()&&!solver->CheckChainVisibility(start,light,copied,*caster,&sampler),"stale position record refuses without a distance tolerance");
 copied=maskResult.specularChain;copied[0].pObject=remote;
 Check(!copied[0].HasAlphaEndpoint()&&!solver->CheckChainVisibility(start,light,copied,*caster,&sampler),"wrong-object record refuses");
 copied=maskResult.specularChain;copied[0].alphaEndpoint.reset();
 Check(!solver->CheckChainVisibility(start,light,copied,*caster,&sampler),"uncertified hand-built endpoint refuses");
 copied=maskResult.specularChain;
 Check(solver->CheckChainVisibility(start,light,copied,*caster,&sampler),"rollback copy restores physical endpoint");
 if(twoStage){auto* e=dynamic_cast<CountingEllipsoid*>(geo);Check(e->smoothCalls>0&&e->physicalCalls>0,"two-stage actually traverses analytic Stage1 and geometric transition");}
 if(modifier)Check(copied[0].alphaEndpoint->geometric.ptCoord.x<2&&copied[0].uv.x>=10,"payload retains pre-modifier UV while solver sees modified UV");
 auto* half=modifier?static_cast<UniformScalarPainter*>(new PreModifierAlpha):new UniformScalarPainter(.5);mirror->SetAlpha(half,eAlphaBlend,.5);half->release();DrawSampler draws(rng);
 const bool blendVisible=solver->CheckChainVisibility(start,light,copied,*caster,&draws);std::cout<<"BLEND visible="<<blendVisible<<" draws="<<draws.draws<<std::endl;Check(blendVisible&&draws.draws==1,"BLEND final endpoint makes exactly one coverage draw");
 mirror->SetAlpha(zero,eAlphaMask,.5);scene->BumpLightTopologyGeneration();caster->AttachScene(scene);
 Check(!solver->CheckChainVisibility(start,light,maskResult.specularChain,*caster,&sampler),"mirror MASK0 rejects final physical endpoint");std::vector<ManifoldVertex> zeroChain;Check(solver->BuildSeedChain(start,Point3(0,scale,0),*scene,*caster,zeroChain,false,nullptr,&sampler)==0,"mirror MASK0 rejects actual seed");
 solver->release();caster->release();shader->release();scene->release();objects->release();remote->release();remoteGeo->release();remoteMat->release();one->release();zero->release();obj->release();geo->release();mirror->release();white->release();
}

static void CloseFaces(){
 auto* white=new UniformColorPainter(RISEPel(1));auto* mainMat=new PerfectReflectorMaterial(*white);auto* otherMat=new PerfectReflectorMaterial(*white);auto* one=new UniformScalarPainter(1);auto* zero=new UniformScalarPainter(0);mainMat->SetAlpha(one,eAlphaMask,.5);otherMat->SetAlpha(zero,eAlphaMask,.5);
 auto* mainGeo=new BoxGeometry(2,.2,2);auto* otherGeo=new BoxGeometry(.01,.02,2);
 auto* mainObj=new Object(mainGeo);mainObj->AssignMaterial(*mainMat);mainObj->SetPosition(Point3(0,1.1,0));mainObj->FinalizeTransformations();
 auto* otherObj=new Object(otherGeo);otherObj->AssignMaterial(*otherMat);otherObj->SetPosition(Point3(0,.97,0));otherObj->FinalizeTransformations();
 auto* csg=new CSGObject(CSG_UNION);csg->AssignObjects(mainObj,otherObj);csg->FinalizeTransformations();auto* objects=new ObjectManager(false,false,4,8);objects->AddItem(csg,"close-faces");auto* scene=new Scene;scene->SetObjectManager(objects);
 std::vector<IShaderOp*> ops;IShader* shader=nullptr;RISE_API_CreateStandardShader(&shader,ops);IRayCaster* caster=nullptr;RISE_API_CreateRayCaster(&caster,false,8,*shader,true);caster->AttachScene(scene);
 ManifoldSolverConfig cfg;cfg.targetBounces=1;cfg.maxChainDepth=1;auto* solver=new ManifoldSolver(cfg);RandomNumberGenerator rng(214);IndependentSampler sampler(rng);const Point3 start(-.5,0,0),light(.5,0,0);std::vector<ManifoldVertex> seed;
 Check(solver->BuildSeedChain(start,Point3(0,1,0),*scene,*caster,seed,false,nullptr,&sampler)==1,"close faces production seed reaches intended mirror");
 auto result=solver->Solve(start,Vector3(0,1,0),light,Vector3(0,1,0),seed,sampler);
 Check(result.valid&&result.specularChain.size()==1,"close faces production Newton solve succeeds");
 if(result.valid&&result.specularChain.size()==1){const auto& v=result.specularChain[0];
 RayIntersection probe(Ray(Point3Ops::mkPoint3(v.position,v.normal*.05),-v.normal),nullRasterizerState);csg->IntersectRay(probe,.1,true,true,false);
 Check(probe.geometric.bHit&&probe.pMaterial==otherMat,"existing FD verification encounters distinct nearby MASK0 face");
 Check(v.HasAlphaEndpoint()&&v.alphaEndpoint->pMaterial==mainMat,"FD verification cannot replace actual endpoint material");
 Check(solver->CheckChainVisibility(start,light,result.specularChain,*caster,&sampler),"nearby MASK0 does not erase actual MASK1 endpoint");
 mainMat->SetAlpha(zero,eAlphaMask,.5);otherMat->SetAlpha(one,eAlphaMask,.5);
 Check(!solver->CheckChainVisibility(start,light,result.specularChain,*caster,&sampler),"nearby MASK1 does not replace actual MASK0 endpoint");}
 solver->release();caster->release();shader->release();scene->release();objects->release();csg->release();mainObj->release();otherObj->release();mainGeo->release();otherGeo->release();mainMat->release();otherMat->release();one->release();zero->release();white->release();
}
int Run(){for(bool sdf:{false,true})for(double scale:{.1,1.,10.})Run(sdf,scale);Run(true,1,true);Run(false,1,true,true);Run(false,1,false,true,true);CloseFaces();std::cout<<passed<<" passed / "<<failed<<" failed"<<std::endl;return failed?1:0;}

} // namespace Suite_AlphaSMSGeometryTest

// ============================================================================
//  Sub-suite: AlphaSMSReciprocalTest (from AlphaSMSReciprocalTest.cpp)
// ============================================================================
namespace Suite_AlphaSMSReciprocalTest {
// DL-214: alpha seed thinning needs an unbiased reciprocal beyond the old cap.
using namespace RISE; using namespace RISE::Implementation;
static int pass=0,fail=0;
static void Check(bool b,const char* label){(b?pass:fail)++;if(!b)std::cout<<"FAIL "<<label<<'\n';}
struct EndTail : ISampler {
    Scalar Get1D() override {return .999999;}
    // Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
    Point2 Get2D() override {const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV );}
};
int Run(){
    EndTail end;SMSReciprocalTail first(3);
    Check(first.Estimate()==1,"initial K term is one");
    Check(first.ContinueAfterFailure(end)&&first.ContinueAfterFailure(end),"prefix retained through B-1 failures");
    Check(!first.ContinueAfterFailure(end)&&first.Estimate()==3,"roulette termination returns prefix, never discards it");
    struct Case { Scalar p; unsigned B; };
    const Case cases[] = { {.5, 64u}, {.1, 64u}, {.01, 64u}, {1./256., 64u}, {.5, 1024u}, {.01, 1024u}, {1./1024., 1024u} };
    for(const Case& c : cases){
        const Scalar p = c.p; const unsigned B = c.B;
        const int N=(p<.005 && B==64)?300000:50000;
        RandomNumberGenerator random(214u+B);IndependentSampler sampler(random);
        double sum=0,sq=0,work=0;
        for(int i=0;i<N;++i){
            SMSReciprocalTail tail(B);
            for(;;){++work;if(random.CanonicalRandom()<p)break;if(!tail.ContinueAfterFailure(sampler))break;}
            const double x=tail.Estimate();sum+=x;sq+=x*x;
        }
        const double mean=sum/N,variance=(sq-sum*sum/N)/(N-1),se=std::sqrt(variance/N);
        std::cout<<"p="<<p<<" B="<<B<<" mean="<<mean<<" expected="<<1/p<<" SE="<<se<<" meanTrials="<<work/N<<'\n';
        Check(std::fabs(mean-1/p)<6*se+.001,"reciprocal mean matches 1/p within six standard errors");
        Check(std::fabs(mean*p-1)<.08,"absolute relative accuracy floor, independent of estimated variance");
        Check(work/N<2*B+1,"mean work bounded by tail survival budget");
    }
    std::cout<<pass<<" passed / "<<fail<<" failed\n";return fail?1:0;
}

} // namespace Suite_AlphaSMSReciprocalTest

// ============================================================================
//  Sub-suite: AlphaSMSTransportTest (from AlphaSMSTransportTest.cpp)
// ============================================================================
namespace Suite_AlphaSMSTransportTest {
// DL-214: SMS proposal thinning, final coverage, and scene-local mode selection.
using namespace RISE;using namespace RISE::Implementation;
static int pass=0,fail=0;
static void Check(bool b,const char* s){(b?pass:fail)++;if(!b)std::cout<<"FAIL "<<s<<'\n';}
static double Measure(bool alpha,bool requestedBiased,bool requestedSnell,bool nm,bool inherited=false,int N=4000){
    auto* white=new UniformColorPainter(RISEPel(1,1,1));
    auto* mirror=new PerfectReflectorMaterial(*white);auto* receiver=new LambertianMaterial(*white);
    auto* coverage=new UniformScalarPainter(.5);if(alpha)mirror->SetAlpha(coverage,eAlphaBlend,.5);
    const Point3 points[4]={Point3(-2,1,-2),Point3(2,1,-2),Point3(2,1,2),Point3(-2,1,2)};
    auto* geometry=new ClippedPlaneGeometry(points,true);auto* object=new Object(geometry);
    object->AssignMaterial(*mirror);object->FinalizeTransformations();
    auto* objects=new ObjectManager(false,false,4,8);objects->AddItem(object,"mirror");
    // An off-path inherited-alpha composite must still select the accounted
    // SMS mode. The mirror itself stays opaque to isolate capability dispatch.
    auto* remoteGeo=new SphereGeometry(1);auto* remoteMat=new LambertianMaterial(*white);
    auto* remoteA=new Object(remoteGeo);auto* remoteB=new Object(remoteGeo);auto* composite=new CSGObject(CSG_UNION);
    if(inherited)remoteMat->SetAlpha(coverage,eAlphaBlend,.5);
    remoteA->AssignMaterial(*remoteMat);remoteB->AssignMaterial(*remoteMat);
    remoteA->SetPosition(Point3(100,100,100));remoteB->SetPosition(Point3(200,100,100));remoteA->FinalizeTransformations();remoteB->FinalizeTransformations();
    composite->AssignObjects(remoteA,remoteB);composite->FinalizeTransformations();objects->AddItem(composite,"inherited_alpha");
    auto* light=new PointLight(1,RISEPel(1,1,1),true);light->SetPosition(Point3(1,0,0));light->FinalizeTransformations();
    auto* lights=new LightManager();lights->AddItem(light,"point");
    auto* scene=new Scene();scene->SetObjectManager(objects);scene->SetLightManager(lights);
    std::vector<IShaderOp*> ops;IShader* shader=nullptr;RISE_API_CreateStandardShader(&shader,ops);
    IRayCaster* caster=nullptr;RISE_API_CreateRayCaster(&caster,false,8,*shader,true);caster->AttachScene(scene);
    Check(caster->GetLightSampler()->SceneHasAlphaCoverage()==(alpha||inherited),"SMS alpha policy is scene-local");
    ManifoldSolverConfig cfg;cfg.biased=requestedBiased;cfg.seedingMode=requestedSnell?ManifoldSolverConfig::eSeedingSnell:ManifoldSolverConfig::eSeedingUniform;
    cfg.targetBounces=1;cfg.maxChainDepth=1;cfg.maxBernoulliTrials=2;
    auto* solver=new ManifoldSolver(cfg);std::vector<const IObject*> casters;ManifoldSolver::EnumerateSpecularCasters(*scene,casters);solver->SetSpecularCasters(casters);
    RandomNumberGenerator rng(214);IndependentSampler sampler(rng);OrthonormalBasis3D onb;onb.CreateFromW(Vector3(0,1,0));
    const auto start=std::chrono::steady_clock::now();double total=0;
    for(int i=0;i<N;++i){
        if(nm)total+=solver->EvaluateAtShadingPointNM(Point3(0,0,0),Vector3(0,1,0),Vector3(0,1,0),onb,receiver,Vector3(0,1,0),*scene,*caster,sampler,550).contribution;
        else total+=solver->EvaluateAtShadingPoint(Point3(0,0,0),Vector3(0,1,0),Vector3(0,1,0),onb,receiver,Vector3(0,1,0),*scene,*caster,sampler).contribution.r;
    }
    const double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
    std::cout<<"alpha="<<alpha<<" requestedBiased="<<requestedBiased<<" requestedSnell="<<requestedSnell<<" nm="<<nm<<" mean="<<total/N<<" seconds="<<seconds<<'\n';
    safe_release(composite);safe_release(remoteA);safe_release(remoteB);safe_release(remoteGeo);safe_release(remoteMat);safe_release(solver);safe_release(caster);safe_release(shader);safe_release(scene);safe_release(objects);safe_release(lights);safe_release(light);safe_release(object);safe_release(geometry);safe_release(mirror);safe_release(receiver);safe_release(coverage);safe_release(white);
    return total/N;
}
int Run(){
    // A separate live alpha material must not influence the opaque scene.
    auto* unrelatedPaint=new UniformColorPainter(RISEPel(1,1,1));auto* unrelated=new LambertianMaterial(*unrelatedPaint);auto* a=new UniformScalarPainter(.2);unrelated->SetAlpha(a,eAlphaBlend,.5);
    for(bool nm:{false,true}){
        const double base=Measure(false,false,false,nm,false,4000);
        const double uniform=Measure(true,false,false,nm,false,4000);
        const double uniformShort=Measure(true,false,false,nm,false,200);
        const double requestedFast=Measure(true,true,true,nm,false,200);
        const double inheritedUniform=Measure(false,false,false,nm,true,200);
        const double inheritedFast=Measure(false,true,true,nm,true,200);
        Check(inheritedUniform>0,"inherited alpha scene SMS control produces contribution");
        Check(inheritedUniform==inheritedFast,"inherited CSG alpha selects identical accounted SMS estimator");
        Check(base>0,"opaque SMS control produces physical contribution");
        Check(std::fabs(uniform/base-.5)<.035,"alpha SMS has exactly one physical coverage factor");
        Check(uniformShort==requestedFast,"alpha requested modes select identical accounted estimator");
    }
    safe_release(unrelated);safe_release(unrelatedPaint);safe_release(a);
    std::cout<<pass<<" passed / "<<fail<<" failed\n";return fail?1:0;
}

} // namespace Suite_AlphaSMSTransportTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "AlphaSMSGeometryTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaSMSGeometryTest] ---\n");
		const int rc = Suite_AlphaSMSGeometryTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaSMSGeometryTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaSMSReciprocalTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaSMSReciprocalTest] ---\n");
		const int rc = Suite_AlphaSMSReciprocalTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaSMSReciprocalTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaSMSTransportTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaSMSTransportTest] ---\n");
		const int rc = Suite_AlphaSMSTransportTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaSMSTransportTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== AlphaNonlocalSMSSuite: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
