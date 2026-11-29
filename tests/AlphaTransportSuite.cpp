//////////////////////////////////////////////////////////////////////
//
//  AlphaTransportSuite.cpp
//  Consolidated Alpha transport, CSG medium, endpoint, and shadow/medium boundary tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "AlphaTransportFixture.h"
#include "../src/Library/Geometry/ClippedPlaneGeometry.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Materials/PerfectReflectorMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/ExpressionPainter.h"
#include "../src/Library/Utilities/ManifoldSolver.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Geometry/BoxGeometry.h"
#include "../src/Library/Objects/CSGObject.h"
#include <cmath>
#include <iostream>
#include <vector>
#include "../src/Library/Shaders/BDPTIntegrator.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/HomogeneousMedium.h"
#include "../src/Library/Materials/IsotropicPhaseFunction.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Utilities/ISampler.h"

// ============================================================================
//  Sub-suite: AlphaIntersectionTransportTest (from AlphaIntersectionTransportTest.cpp)
// ============================================================================
namespace Suite_AlphaIntersectionTransportTest {

int Run()
{
	passCount = 0; failCount = 0;
    const std::string rasters[] = { RastPT(1024), RastBDPT(256), RastVCM(256) };
    const char* labels[] = { "PT", "BDPT", "VCM" };
    for (unsigned r=0; r<3; ++r) {
        double base=Render(Assemble(rasters[r], ReceiverScene(kOmni,false,0,kWide)), labels[r]);
        Check(base>0, std::string(labels[r])+" lit-floor control renders");
        std::cout << labels[r] << " clear-floor " << base << std::endl;
        const double glow = 0.01/3.14159265358979323846;
        Check(std::abs(base-glow-kRho/3.14159265358979323846)<0.01, std::string(labels[r])+" control matches rho/pi");
        for(double transmission : {0.5,0.7}) {
            double value=Render(Assemble(rasters[r], ReceiverScene(kOmni,true,transmission,kWide)), labels[r]);
            std::cout << labels[r] << " transmission " << transmission << " measured " << (value-glow)/(base-glow) << std::endl;
            Check(value>=0 && base>0 && std::abs((value-glow)/(base-glow)-transmission)<0.035,
                std::string(labels[r])+" alpha irradiance matches closed form");
        }
    }


    for (unsigned r=0;r<3;++r) {
        // PT reaches the small area emitter by NEE + rare BSDF hits; give PT
        // 2048 spp on 8x8 (~0.15s) and use a 0.05 band (pre-fix bug is 0.09
        // double-counted or 1.0 uncounted).
        const std::string rast = (r == 0) ? RastPT(2048) : rasters[r];
        std::string scene=ReceiverScene(kArea,false,0,kWide);
        const double base=Render(Assemble(rast,scene),"area emitter control");
        const auto at=scene.find("name mat_emit\n");
        scene.insert(at+std::string("name mat_emit\n").size()," alpha_mode blend\n alpha_coverage 0.3\n");
        const double alpha=Render(Assemble(rast,scene),"alpha area emitter");
        const double glow=.01/3.14159265358979323846;
        const double ratio=(alpha-glow)/(base-glow);
        std::cout<<labels[r]<<" emitter coverage ratio="<<ratio<<std::endl;
        Check(base>glow+.01,std::string(labels[r])+" area emitter control lights receiver");
        Check(std::fabs(ratio-.3)<.05,std::string(labels[r])+" emitter endpoint coverage counted once across MIS strategies");
    }
    for (const char* kind : {"pathtracing_spectral_rasterizer","bdpt_spectral_rasterizer","vcm_spectral_rasterizer"}) {
        for(bool hwss : {true}) {
            // PT wavelengths use a separate RNG; budget 8192 samples on 8x8
            // with a 0.05 band (6x tighter than the 30% alpha bug) to avoid
            // spectral noise flakes while keeping BDPT/VCM at 256 samples.
            const unsigned samples=std::string(kind)=="pathtracing_spectral_rasterizer"?8192:256;
            const std::string raster=std::string(kind)+"\n{\n samples "+std::to_string(samples)+"\n hwss "+(hwss?"true":"false")+"\n pixel_filter box\n oidn_denoise FALSE\n}\n"+kOutputChunk;
            const double base=Render(Assemble(raster,ReceiverScene(kOmni,false,0,kWide)),kind);
            const double alpha=Render(Assemble(raster,ReceiverScene(kOmni,true,.7,kWide)),kind);
            const double ratio=alpha/base;
            // Glow is only 2% of the unobstructed floor and travels the same
            // spectral conversion; the expected ratio including it is known.
            const double expected=(.7*kRho+.01)/(kRho+.01);
            std::cout<<kind<<" hwss="<<hwss<<" ratio="<<ratio<<std::endl;
            Check(base>0,std::string(kind)+" finite spectral control");
            Check(std::fabs(ratio-expected)<.05,std::string(kind)+" spectral alpha has wavelength-independent coverage");
        }
    }

    // A delta mirror cannot receive NEE. The emitter is reached only by a
    // BSDF continuation, crossing the sheet after the first camera hit.
    // Absorbing global medium prices the original full segment after skips.
    for(unsigned r=0;r<3;++r)for(bool medium:{true}) {
        auto body=[&](bool sheet){
            std::string scene=ReceiverScene(kArea,sheet,.7,kWide);
            auto rep=[&](const std::string& a,const std::string& b){const auto at=scene.find(a);if(at!=std::string::npos)scene.replace(at,a.size(),b);};
            rep("lambertian_material\n{\n\tname mat_recv_base","perfectreflector_material\n{\n\tname mat_recv_base");
            rep("color 0.01 0.01 0.01","color 0 0 0");
            const auto emitter=scene.find("name geo_emit");
            if(emitter!=std::string::npos){
                std::string tail=scene.substr(emitter);size_t pos=0;
                while((pos=tail.find("0.25",pos))!=std::string::npos){tail.replace(pos,4,"8");++pos;}
                scene.replace(emitter,scene.size()-emitter,tail);
            }
            if(medium)scene+="homogeneous_medium\n{\n name absorber\n absorption 0.15 0.15 0.15\n scattering 0 0 0\n phase hg 0\n}\nglobal_medium\n{\n medium absorber\n}\n";
            return scene;
        };
        const double base=Render(Assemble(rasters[r],body(false)),"mirror continuation control");
        const double alpha=Render(Assemble(rasters[r],body(true)),"mirror alpha continuation");
        std::cout<<labels[r]<<" continuation medium="<<medium<<" ratio="<<alpha/base<<std::endl;
        Check(base>.01,std::string(labels[r])+" specular continuation reaches emitter");
        Check(std::fabs(alpha/base-.7)<.035,std::string(labels[r])+" skipped-alpha continuation retains full medium segment");
    }
    // VM-only has no NEE/VC source and zero glow. A positive control proves
    // the photon merge strategy actually contributes. Coverage at both eye
    // and photon endpoints must leave one (not two) factors of 0.5.
    for (unsigned mode : {0u, 2u}) {
        std::string rast=RastVCM(256);
        auto replace=[](std::string& text,const std::string& a,const std::string& b) {
            const auto at=text.find(a); if(at!=std::string::npos)text.replace(at,a.size(),b);
        };
        replace(rast,"merge_radius 0.0","merge_radius 0.20");
        if(mode==0)replace(rast,"vc_enabled true","vc_enabled false");
        std::string scene=ReceiverScene(kSpot,false,0,kWide);
        replace(scene,"color 0.01 0.01 0.01","color 0 0 0");
        replace(scene,"inner 1.5","inner 20"); replace(scene,"outer 2.0","outer 25");
        const double opaque=Render(Assemble(rast,scene),"VCM coverage control");
        replace(scene,"name mat_recv\n","name mat_recv\n alpha_mode blend\n alpha_coverage 0.5\n");
        const double alpha=Render(Assemble(rast,scene),"VCM coverage receiver");
        const char* modeName=mode==0?"VM-only":mode==1?"VC-only":"VC+VM";
        std::cout<<modeName<<" opaque="<<opaque<<" alpha="<<alpha<<" ratio="<<alpha/opaque<<std::endl;
        Check(opaque>.05,std::string(modeName)+" nonzero lit control (VM is active)");
        Check(std::fabs(alpha/opaque-.5)<.04,std::string(modeName)+" receiver coverage has one factor");
    }
    std::cout << passCount << " passed / " << failCount << " failed" << std::endl;
    return failCount ? 1 : 0;
}

} // namespace Suite_AlphaIntersectionTransportTest

// ============================================================================
//  Sub-suite: AlphaCSGTransportTest (from AlphaCSGTransportTest.cpp)
// ============================================================================
namespace Suite_AlphaCSGTransportTest {


inline double RenderCSGMedium( const std::string& sceneText, const char* tag )
{
	const std::string pathStr = AlphaTempScenePath( tag );
	const char* path = pathStr.c_str();
	{
		std::ofstream ofs( path );
		if( !ofs.is_open() ) return -1.0;
		ofs << sceneText;
	}

	std::srand( g_seedBase + g_renderIndex );
	g_renderIndex++;

	double result = -1.0;
	IJobPriv* pJob = nullptr;
	if( RISE_CreateJobPriv( &pJob ) && pJob )
	{
		if( pJob->LoadAsciiSceneViaCst( path ) )
		{
			if(!pJob->SetObjectInteriorMedium("medobj","med")){pJob->release();return -2;}
            pJob->RemoveRasterizerOutputs();
			CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
			GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
			pJob->GetRasterizer()->AddRasterizerOutput( pCap );
			if( pJob->Rasterize() ) {
				result = MeanLuminance( *pCap );
			}
			safe_release( pCap );
		}
		safe_release( pJob );
	}
	std::remove( path );
	return result;
}


static void Replace(std::string& s,const std::string& a,const std::string& b){auto at=s.find(a);if(at==std::string::npos)std::exit(2);s.replace(at,a.size(),b);}
int Run(){
	passCount = 0; failCount = 0;
 for(unsigned mode=0;mode<3;++mode)for(unsigned w:{0u,2u}){
 const unsigned spp=w==0?64u:128u;
 auto r=mode==0?RastPT(spp):mode==1?RastBDPT(spp):RastVCM(spp);const std::string family=mode==0?"pathtracing":mode==1?"bdpt":"vcm";
 if(mode){Replace(r,"max_light_depth 8","max_light_depth 1");Replace(r,"max_eye_depth 8","max_eye_depth 2");}
 if(w){Replace(r,family+"_pel_rasterizer",family+"_spectral_rasterizer");Replace(r,"{\n","{\n hwss "+std::string(w==2?"true":"false")+"\n");}
 auto s=ReceiverScene(kOmni,false,0,kTight);Replace(s,"color 0.01 0.01 0.01","color 0 0 0");
 s+="homogeneous_medium\n{\n name med\n absorption 1 1 1\n scattering 0 0 0\n phase hg 0\n}\nsphere_geometry\n{\n name medgeo\n radius 0.5\n}\nlambertian_material\n{\n name boundarymat\n reflectance pnt_recv\n alpha_mode mask\n alpha_coverage 0\n}\nstandard_object\n{\n name operandA\n geometry medgeo\n material boundarymat\n}\nstandard_object\n{\n name operandB\n geometry medgeo\n material boundarymat\n position 100 0 0\n}\ncsg_object\n{\n name medobj\n obja operandA\n objb operandB\n operation union\n allow_transformed_operands TRUE\n position 0 2 0\n casts_shadows FALSE\n}\n";
 auto clear=s;Replace(clear,"absorption 1 1 1","absorption 0 0 0");auto explicitRoot=s;Replace(explicitRoot,"name medobj\n","name medobj\n material boundarymat\n");
 const double a=RenderCSGMedium(Assemble(r,clear),"CSG_clear"),b=RenderCSGMedium(Assemble(r,s),"CSG_inherited"),c=RenderCSGMedium(Assemble(r,explicitRoot),"CSG_root_override");
 std::cout<<"CSG mode="<<mode<<" w="<<w<<" clear="<<a<<" inherited="<<b<<" rootAlpha="<<c<<" inheritedRatio="<<b/a<<" rootRatio="<<c/a<<std::endl;
 Check(std::isfinite(a)&&a>.01,"valid clear control");Check(std::fabs(b/a-1)<.025,"inherited MASK0 rejects all medium attenuation");Check(std::fabs(c/a-1)<.025,"explicit root MASK0 rejects medium attenuation");
 }
 std::cout<<passCount<<" passed / "<<failCount<<" failed"<<std::endl;return failCount?1:0;
}

} // namespace Suite_AlphaCSGTransportTest

// ============================================================================
//  Sub-suite: AlphaEndpointContextTest (from AlphaEndpointContextTest.cpp)
// ============================================================================
namespace Suite_AlphaEndpointContextTest {
// Manually built light/SMS coverage contexts must carry physical endpoint data.
static void Replace(std::string& s,const std::string& a,const std::string& b){const auto at=s.find(a);if(at==std::string::npos)std::exit(2);s.replace(at,a.size(),b);}
static void SMSContext(){
 auto* white=new UniformColorPainter(RISEPel(1));auto* mirror=new PerfectReflectorMaterial(*white);
 const Point3 pts[4]={Point3(-2,1,-2),Point3(2,1,-2),Point3(2,1,2),Point3(-2,1,2)};
 auto* geometry=new ClippedPlaneGeometry(pts,true);auto* object=new Object(geometry);object->AssignMaterial(*mirror);object->FinalizeTransformations();
 auto* enclosingGeo=new SphereGeometry(5);auto* enclosing=new Object(enclosingGeo);enclosing->FinalizeTransformations();
 auto* objects=new ObjectManager(false,false,4,8);objects->AddItem(object,"mirror");objects->AddItem(enclosing,"enclosing");auto* scene=new Scene;scene->SetObjectManager(objects);
 ExpressionProgram prog=ExpressionProgram::Invalid();ExpressionProgram::Builder builder;builder.EnableContextVars(true);Check(builder.Finalize("1-interior(2)",prog),"SMS scalar expression compiles");std::vector<ParamSpec> params;auto* coverage=new ExpressionScalarPainter(prog,params);
 std::vector<IShaderOp*> ops;IShader* shader=nullptr;RISE_API_CreateStandardShader(&shader,ops);IRayCaster* caster=nullptr;RISE_API_CreateRayCaster(&caster,false,8,*shader,true);caster->AttachScene(scene);
 RayIntersection control(Ray(Point3(.5,0,0),Vector3(0,1,0)),nullRasterizerState);objects->IntersectRay(control,true,true,false);
 Check(control.geometric.bHit&&control.pObject==object&&coverage->GetValuesAt(control.geometric).v[0]==0,"SMS real manager-hit context gives zero coverage");
 auto* one=new UniformScalarPainter(1);mirror->SetAlpha(one,eAlphaMask,.5);one->release();scene->BumpLightTopologyGeneration();caster->AttachScene(scene);
 auto* solver=new ManifoldSolver(ManifoldSolverConfig());RandomNumberGenerator random(214);IndependentSampler sampler(random);
 std::vector<ManifoldVertex> seed;Check(solver->BuildSeedChain(Point3(0,0,0),Point3(.5,1,0),*scene,*caster,seed,false,nullptr,&sampler)==1,"SMS context uses a production seed");
 auto solution=solver->Solve(Point3(0,0,0),Vector3(0,1,0),Point3(1,0,0),Vector3(0,1,0),seed,sampler);
 Check(solution.valid&&solution.specularChain.size()==1&&solution.specularChain[0].HasAlphaEndpoint(),"SMS context uses a validated captured endpoint");
 const auto& chain=solution.specularChain;
 const bool opaque=solution.valid&&solver->CheckChainVisibility(Point3(0,0,0),Point3(1,0,0),chain,*caster,&sampler);
 mirror->SetAlpha(coverage,eAlphaMask,.5);
 const bool alpha=solver->CheckChainVisibility(Point3(0,0,0),Point3(1,0,0),chain,*caster,&sampler);
 Check(opaque,"SMS MASK1 solved-chain visibility control");Check(!alpha,"SMS final physical coverage sees scene context");
 solver->release();caster->release();shader->release();scene->release();objects->release();enclosing->release();enclosingGeo->release();object->release();geometry->release();mirror->release();coverage->release();white->release();
}
class CountingSampler:public IndependentSampler {
public:
 unsigned ordinary=0,alpha=0;
 explicit CountingSampler(const RandomNumberGenerator& r):IndependentSampler(r){}
 Scalar Get1D()override{++ordinary;return IndependentSampler::Get1D();}
 Point2 Get2D()override{ordinary+=2;return IndependentSampler::Get2D();}
 Scalar GetAlpha1D()override{++alpha;return .5;}
};
class EndpointCoverage:public IScalarPainter,public Reference {
public:
 const IObjectManager* scene;const IObject* object;Scalar sampledY;bool rasterExpected=false;
 EndpointCoverage(const IObjectManager* s,const IObject* o,Scalar y):scene(s),object(o),sampledY(y){}
 ScalarTriple GetValuesAt(const RayIntersectionGeometric& r)const override {
  return ScalarTriple(r.signals.pScene==scene && r.signals.pSelf==object &&
   std::fabs(r.ptIntersection.y-sampledY)<1e-6 && std::fabs(r.signals.ptWorld.y-sampledY)<1e-6 &&
   (!rasterExpected || (r.rast.x==17 && r.rast.y==29)) ? 1:0);
 }
};
static void DirectContexts(){
 auto* white=new UniformColorPainter(RISEPel(1));auto* diffuse=new LambertianMaterial(*white);auto* emitter=new LambertianLuminaireMaterial(*white,40,*diffuse);
 const Point3 pts[4]={Point3(-.25,4,-.25),Point3(.25,4,-.25),Point3(.25,4,.25),Point3(-.25,4,.25)};auto* geometry=new ClippedPlaneGeometry(pts,false);auto* object=new Object(geometry);object->AssignMaterial(*emitter);object->FinalizeTransformations();
 auto* objects=new ObjectManager(false,false,4,8);objects->AddItem(object,"emitter");auto* scene=new Scene;scene->SetObjectManager(objects);
 // Single-sided clipped planes publish a normal-offset sample. Derive the
 // oracle from that actual proposal rather than guessing an epsilon slab.
 Point3 samplePoint;Vector3 sampleNormal;Point2 sampleUV;
 object->UniformRandomPoint(&samplePoint,&sampleNormal,&sampleUV,Point3(.5,.5,.5));
 auto* coverage=new EndpointCoverage(objects,object,samplePoint.y);
 std::vector<IShaderOp*> ops;IShader* shader=nullptr;RISE_API_CreateStandardShader(&shader,ops);IRayCaster* caster=nullptr;RISE_API_CreateRayCaster(&caster,false,8,*shader,true);caster->AttachScene(scene);
 const auto* ls=caster->GetLightSampler();auto* lm=const_cast<LuminaryManager*>(dynamic_cast<const LuminaryManager*>(caster->GetLuminaries()));Check(lm&&lm->getLuminaries().size()==1,"one actual mesh emitter prepared");
 RandomNumberGenerator ar(214),br(214);CountingSampler a(ar),b(br);LightSample base,alpha;
 const bool baseValid=ls->SampleLight(*scene,lm->getLuminaries(),a,base);emitter->SetAlpha(coverage,eAlphaMask,.5);const bool alphaValid=ls->SampleLight(*scene,lm->getLuminaries(),b,alpha);
 std::cout<<"emission baseValid="<<baseValid<<" alphaValid="<<alphaValid<<" baseLe="<<base.Le.r<<" alphaLe="<<alpha.Le.r<<std::endl;
 Check(baseValid&&base.Le.r>0,"opaque SampleLight control");Check(alphaValid&&alpha.Le.r==base.Le.r,"emission alpha gets known scene self and world context without signal demand");
 Check(a.ordinary==b.ordinary&&a.alpha==0&&b.alpha==0,"MASK1 emission context leaves proposal draws unchanged");
 coverage->rasterExpected=true;RayIntersectionGeometric ri(Ray(Point3(0,1,0),Vector3(0,-1,0)),RasterizerState{17,29});ri.ptIntersection=Point3(0,0,0);ri.vNormal=ri.vGeomNormal=Vector3(0,1,0);ri.onb.CreateFromW(ri.vNormal);
 for(bool nm:{false,true}){
  RandomNumberGenerator cr(214),dr(214);CountingSampler c(cr),d(dr);emitter->SetAlpha(nullptr,eAlphaOpaque,.5);
  const double original=nm?ls->EvaluateDirectLightingNM(ri,*diffuse->GetBSDF(),diffuse,550,*caster,c,nullptr,nullptr,false,nullptr):ls->EvaluateDirectLighting(ri,*diffuse->GetBSDF(),diffuse,*caster,c,nullptr,nullptr,false,nullptr).r;
  emitter->SetAlpha(coverage,eAlphaMask,.5);
  const double covered=nm?ls->EvaluateDirectLightingNM(ri,*diffuse->GetBSDF(),diffuse,550,*caster,d,nullptr,nullptr,false,nullptr):ls->EvaluateDirectLighting(ri,*diffuse->GetBSDF(),diffuse,*caster,d,nullptr,nullptr,false,nullptr).r;
  std::cout<<"direct nm="<<nm<<" original="<<original<<" covered="<<covered<<std::endl;
  Check(original>0,"opaque NEE entry control");Check(covered==original,"NEE alpha receives physical scene self world and receiver raster");Check(c.ordinary==d.ordinary&&c.alpha==0&&d.alpha==0,"MASK1 NEE context leaves proposal draws unchanged");
 }
 caster->release();shader->release();scene->release();objects->release();object->release();geometry->release();emitter->release();diffuse->release();coverage->release();white->release();
}
static void SMSMaterialCrossing(){
 auto* white=new UniformColorPainter(RISEPel(1));auto* leftMat=new PerfectReflectorMaterial(*white);auto* rightMat=new PerfectReflectorMaterial(*white);auto* zero=new UniformScalarPainter(0);rightMat->SetAlpha(zero,eAlphaMask,.5);
 auto* box=new BoxGeometry(2,.2,4);auto* left=new Object(box);left->AssignMaterial(*leftMat);left->SetPosition(Point3(-1,1.1,0));left->FinalizeTransformations();auto* right=new Object(box);right->AssignMaterial(*rightMat);right->SetPosition(Point3(1,1.1,0));right->FinalizeTransformations();auto* csg=new CSGObject(CSG_UNION);csg->AssignObjects(left,right);csg->FinalizeTransformations();
 auto* objects=new ObjectManager(false,false,4,8);objects->AddItem(csg,"composite");auto* scene=new Scene;scene->SetObjectManager(objects);std::vector<IShaderOp*> ops;IShader* shader=nullptr;RISE_API_CreateStandardShader(&shader,ops);IRayCaster* caster=nullptr;RISE_API_CreateRayCaster(&caster,false,8,*shader,true);caster->AttachScene(scene);
 ManifoldSolverConfig config;config.targetBounces=1;config.maxChainDepth=1;auto* solver=new ManifoldSolver(config);RandomNumberGenerator random(214);IndependentSampler sampler(random);std::vector<ManifoldVertex> chain;
 const Point3 start(.5,0,0),light(1.5,0,0);const auto seeds=solver->BuildSeedChain(start,Point3(-1,1,0),*scene,*caster,chain,false,nullptr,&sampler);
 Check(seeds==1&&chain[0].pMaterial==leftMat,"production seed trace selects opaque left CSG material");
 const auto result=solver->Solve(start,Vector3(0,1,0),light,Vector3(0,1,0),chain,sampler);
 Check(result.valid&&result.specularChain.size()==1,"unmodified Newton converges to physical mirror chain");
 if(result.valid){const auto& v=result.specularChain[0];RayIntersection hit(Ray(Point3Ops::mkPoint3(v.position,v.geomNormal*1e-4),-v.geomNormal),nullRasterizerState);csg->IntersectRay(hit,.001,true,true,false);
 std::cout<<"SMS seed-to-solve x="<<v.position.x<<" storedLeft="<<(v.pMaterial==leftMat)<<" actualRight="<<(hit.pMaterial==rightMat)<<std::endl;
 Check(hit.geometric.bHit&&hit.pMaterial==rightMat,"solved endpoint independently reaches right MASK0 material");
 Check(!solver->CheckChainVisibility(start,light,result.specularChain,*caster,&sampler),"final coverage belongs to actual solved material");}
 solver->release();caster->release();shader->release();scene->release();objects->release();csg->release();left->release();right->release();box->release();leftMat->release();rightMat->release();zero->release();white->release();
}
int Run(){
	passCount = 0; failCount = 0;
 SMSContext();DirectContexts();SMSMaterialCrossing();
 for(unsigned w:{0u,2u}){
  auto r=RastPT(64);if(w){Replace(r,"pathtracing_pel_rasterizer","pathtracing_spectral_rasterizer");Replace(r,"{\n","{\n hwss "+std::string(w==2?"true":"false")+"\n");}
  auto s=ReceiverScene(kArea,false,0,kTight);Replace(s,"color 0.01 0.01 0.01","color 0 0 0");
  const double base=Render(Assemble(r,s),"endpoint opaque control");
  const std::string expression="scalar_painter\n{\n name endpoint_alpha\n expression P.y/4\n}\n";
  Replace(s,"lambertian_luminaire_material\n{\n\tname mat_emit",expression+"lambertian_luminaire_material\n{\n alpha_mode mask\n alpha_coverage endpoint_alpha\n\tname mat_emit");
  const double alpha=Render(Assemble(r,s),"world position endpoint alpha");
  std::cout<<"NEE w="<<w<<" opaque="<<base<<" alpha="<<alpha<<" ratio="<<alpha/base<<std::endl;
  Check(std::isfinite(base)&&base>.01,"valid opaque area-light control");Check(alpha>=0&&std::fabs(alpha/base-1)<.025,"area-light alpha uses actual y4 endpoint rather than origin");
 }
 std::cout<<passCount<<" passed / "<<failCount<<" failed"<<std::endl;return failCount?1:0;
}

} // namespace Suite_AlphaEndpointContextTest

// ============================================================================
//  Sub-suite: AlphaBoundaryEndpointTest (from AlphaBoundaryEndpointTest.cpp)
// ============================================================================
namespace Suite_AlphaBoundaryEndpointTest {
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
class ContextCoverage:public UniformScalarPainter {
public:mutable unsigned calls=0;mutable bool context=true;Ray ray;Scalar range;RasterizerState raster;
 ContextCoverage(const Ray& r,Scalar d):UniformScalarPainter(.5),ray(r),range(d),raster{17,29}{}
 ScalarTriple GetValuesAt(const RayIntersectionGeometric& r)const override{
  ++calls;context=context&&r.rast.x==raster.x&&r.rast.y==raster.y&&Point3Ops::Distance(r.ray.origin,ray.origin)==0&&Vector3Ops::Magnitude(r.ray.Dir()-ray.Dir())==0&&r.range==range;return ScalarTriple(.5);
 }
};
static void OcclusionIntervals(){
 auto* color=new UniformColorPainter(RISEPel(.5));auto* coverage=new UniformScalarPainter(.5);auto* mat=new LambertianMaterial(*color);
 auto* geo=new SphereGeometry(1);auto* object=new Object(geo);object->AssignMaterial(*mat);object->FinalizeTransformations();auto* manager=new ObjectManager(false,false,4,8);manager->AddItem(object,"sphere");
 const Ray ray(Point3(0,0,-2),Vector3(0,0,1));
 {Decisions d{.1};Check(manager->IntersectShadowRaySampled(ray,1,d)&&d.count==0,"no-alpha null-output shadow retains legacy exact-end inclusion");}
 for(int mode=0;mode<3;++mode){mat->SetAlpha(coverage,mode==0?eAlphaOpaque:mode==1?eAlphaMask:eAlphaBlend,.5);
  for(int begin=-1;begin<=1;++begin)for(int end=-1;end<=1;++end)for(bool records:{false,true}){
   const Scalar lo=begin<0?std::nextafter(1.,-RISE_INFINITY):begin>0?std::nextafter(1.,RISE_INFINITY):1.;
   const Scalar hi=end<0?std::nextafter(1.,-RISE_INFINITY):end>0?std::nextafter(1.,RISE_INFINITY):1.;
   const bool expected=begin<=0&&end>0;RayIntersection q(ray,nullRasterizerState);Decisions d{.1};MediumBoundaryHits hits;
   manager->IntersectRaySampled(q,d,true,true,false,2,true,records?&hits:nullptr,false,hi,lo);
   Check(q.geometric.bHit==expected&&d.count==static_cast<size_t>(expected&&mode==2),"raw occlusion start/end membership and draws ignore optional output");
  }
 }
 auto* phase=new IsotropicPhaseFunction;auto* medium=new HomogeneousMedium(RISEPel(1.),RISEPel(0.),*phase);object->AssignInteriorMedium(*medium);mat->SetAlpha(coverage,eAlphaBlend,.5);
 for(bool accepted:{false,true}){Decisions d=accepted?Decisions{.1,.1}:Decisions{.9,.9};MediumBoundaryHits hits;RayIntersection q(ray,nullRasterizerState);
  manager->IntersectRaySampled(q,d,true,true,false,4,true,&hits,false,1,0);
  Check(!q.geometric.bHit&&d.count==2&&hits.size()==(accepted?2u:0u),"longer physical interval records accepted/rejected medium events after occlusion end");
 }
 manager->release();object->release();geo->release();mat->release();coverage->release();color->release();medium->release();phase->release();
}
int Run() {
	passCount = 0; failCount = 0;
 OcclusionIntervals();
 auto* color=new UniformColorPainter(RISEPel(.5));auto* alpha=new UniformScalarPainter(.5);
 auto* mat=new LambertianMaterial(*color);mat->SetAlpha(alpha,eAlphaBlend,.5);
 auto* phase=new IsotropicPhaseFunction();auto* medium=new HomogeneousMedium(RISEPel(1.),RISEPel(0.),*phase);
 for(int nested=0;nested<4;++nested)for(int front=0;front<2;++front)for(int snapshot=0;snapshot<2;++snapshot){
  auto* sphere=new SphereGeometry(1);auto* object=new Object(sphere);object->SetStretch(Vector3(2,4,2));object->FinalizeTransformations();sphere->release();
  Object* top=object;
  if(nested==1)for(int layer=0;layer<2;++layer){
   auto* g=new SphereGeometry(1);auto* remote=new Object(g);remote->SetPosition(Point3(100,0,0));remote->FinalizeTransformations();
   auto* csg=new CSGObject(CSG_UNION);csg->AssignObjects(top,remote);csg->SetStretch(Vector3(2,4,.5));csg->FinalizeTransformations();top->release();remote->release();g->release();top=csg;
  }
  if(nested>=2){
   auto* g=new SphereGeometry(1);auto* inner=new Object(g);inner->FinalizeTransformations();
   auto* csg=new CSGObject(nested==2?CSG_SUBTRACTION:CSG_INTERSECTION);csg->AssignObjects(top,inner);csg->FinalizeTransformations();
   top->release();inner->release();g->release();top=csg;
  }
  top->AssignMaterial(*mat);top->AssignInteriorMedium(*medium);top->SetShadowParams(false,true);
  if(snapshot){Object* clone=top->CloneSnapshot();top->release();top=clone;}
  auto* manager=new ObjectManager(false,false,4,8);manager->AddItem(top,"endpoint");
  const Scalar radius=nested==1?.5:nested>=2?1.:2.;
  const Ray ray(Point3(0,0,front?(nested==2?-3.:-2*radius):0),Vector3(0,0,1));
  const Scalar end=radius;MediumBoundaryHits exact,near;Decisions a{.1,.1},b{.1,.1};
  manager->IntersectShadowRaySampled(ray,end,a,&exact);
  manager->IntersectShadowRaySampled(ray,std::nextafter(end,RISE_INFINITY),b,&near);
  std::cout<<"nested="<<nested<<" front="<<front<<" snapshot="<<snapshot<<" exact="<<exact.size()<<" draws="<<a.count<<" near="<<near.size()<<" draws="<<b.count<<std::endl;
  Check(exact.empty()&&a.count==0,"exact physical endpoint is excluded before alpha draw");
  Check(near.size()==1&&b.count==1,"nearby real interior boundary retained with one draw");
  if(near.size()==1){
   const RayIntersection copy(near[0]);
   Check(copy.hasBoundaryRange&&std::fabs(copy.boundaryRange-end)<1e-12,"copy preserves raw caller-frame boundary parameter");
   Check(copy.geometric.range<copy.boundaryRange,"published shading backoff remains unchanged");
  }
  RayIntersection raw(ray,nullRasterizerState);manager->IntersectRay(raw,true,true,false);
  auto* context=new ContextCoverage(ray,raw.geometric.range);
  for(int mode=0;mode<3;++mode){mat->SetAlpha(context,mode==0?eAlphaOpaque:mode==1?eAlphaMask:eAlphaBlend,.5);
   // Snapshot materials can be reconstructed independently: set the actual root slot too.
   const_cast<IMaterial*>(top->GetMaterial())->SetAlpha(context,mode==0?eAlphaOpaque:mode==1?eAlphaMask:eAlphaBlend,.5);
   for(int side=-1;side<=1;++side)for(bool records:{false,true}){
    const Scalar limit=side<0?std::nextafter(end,-RISE_INFINITY):side>0?std::nextafter(end,RISE_INFINITY):end;
    Decisions decisions{.1,.1};MediumBoundaryHits hits;RayIntersection q(ray,RasterizerState{17,29});
    manager->IntersectRaySampled(q,decisions,true,true,false,limit,false,records?&hits:nullptr);
    Check(q.geometric.bHit==(side>0),"bounded sampled membership identical with and without records");
    Check(decisions.count==static_cast<size_t>(side>0&&mode==2),"exact/outside endpoint never consumes alpha; interior consumes once");
   }
  }
  Check(context->context&&context->calls>0,"physical membership preserves original ray raster and published shading range");context->release();
  mat->SetAlpha(alpha,eAlphaBlend,.5);
  top->release();manager->release();
 }
 medium->release();phase->release();mat->release();alpha->release();color->release();
 std::cout<<passed<<" passed / "<<failed<<" failed"<<std::endl;return failed?1:0;
}

} // namespace Suite_AlphaBoundaryEndpointTest

// ============================================================================
//  Sub-suite: AlphaMediumBoundaryTest (from AlphaMediumBoundaryTest.cpp)
// ============================================================================
namespace Suite_AlphaMediumBoundaryTest {
// DL-214: a single sampled boundary decision controls both visibility and media.
using namespace RISE;
using namespace RISE::Implementation;
static int passed=0, failed=0;
static void Check(bool b,const char* label) { (b ? passed : failed)++; if(!b) std::cout<<"FAIL "<<label<<'\n'; }
struct Decisions : ISampler {
    std::vector<Scalar> values; size_t count=0; int normalDraws=0;
    explicit Decisions(std::initializer_list<Scalar> v):values(v){}
    Scalar Get1D() override { ++normalDraws; return .5; }
    Point2 Get2D() override { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
    Scalar GetAlpha1D() override { return count<values.size()?values[count++]: (++count,.9); }
};
int Run() {
	passCount = 0; failCount = 0;
    auto* manager=new ObjectManager(false,false,4,8);
    auto* phase=new IsotropicPhaseFunction();
    auto* color=new UniformColorPainter(RISEPel(.5,.5,.5));
    auto* coverage=new UniformScalarPainter(.5);
    auto* mat=new LambertianMaterial(*color); mat->SetAlpha(coverage,eAlphaBlend,.5);
    for(int i=0;i<2;++i) {
        auto* geom=new SphereGeometry(i==0?2:1);
        auto* object=new Object(geom); object->FinalizeTransformations();
        object->AssignMaterial(*mat); object->SetShadowParams(false,true);
        const Scalar sigma=i==0?.25:.75;
        auto* medium=new HomogeneousMedium(RISEPel(sigma,sigma,sigma),RISEPel(0,0,0),*phase);
        object->AssignInteriorMedium(*medium);
        manager->AddItem(object,i==0?"outer":"inner");
        safe_release(medium); safe_release(object); safe_release(geom);
    }
    auto* scene=new Scene(); scene->SetObjectManager(manager);
    std::vector<IShaderOp*> ops; IShader* shader=nullptr;
    RISE_API_CreateStandardShader(&shader,ops);
    IRayCaster* caster=nullptr; RISE_API_CreateRayCaster(&caster,false,10,*shader,true); caster->AttachScene(scene);
    const StabilityConfig cfg; auto* integrator=new BDPTIntegrator(8,8,cfg);
    const Ray ray(Point3(0,0,-3),Vector3(0,0,1));
    auto run=[&](Decisions& sampler,Scalar distance,size_t expectedHits,Scalar expected,const char* label) {
        MediumBoundaryHits hits;
        Check(!caster->CastShadowRaySampled(ray,distance,sampler,&hits),"non-shadow boundary remains visible");
        Check(hits.size()==expectedHits,"only accepted medium boundaries recorded");
        const size_t draws=sampler.count;
        const RISEPel tr=integrator->EvalConnectionTransmittance(ray,distance,*scene,*caster,nullptr,nullptr,&hits);
        const Scalar nm=integrator->EvalConnectionTransmittanceNM(ray,distance,*scene,*caster,550,nullptr,nullptr,&hits);
        Check(std::fabs(tr.r-expected)<1e-5,label); Check(std::fabs(nm-expected)<1e-5,"spectral attenuation matches");
        Check(sampler.count==draws && sampler.normalDraws==0,"attenuation never resamples alpha or normal lane");
        std::cout<<label<<" draws="<<draws<<" accepted="<<hits.size()<<" Tr="<<tr.r<<" expected="<<expected<<" stack: air";
        for(const auto& h:hits) std::cout<<(h.geometric.TrueGeomFacing(ray.Dir())<0?" enter":" exit");
        std::cout<<'\n';
        if(distance==6) {
            const Ray reverse(Point3(0,0,3),Vector3(0,0,-1));
            const auto rev=integrator->EvalConnectionTransmittance(reverse,distance,*scene,*caster,nullptr,nullptr,&hits);
            Check(std::fabs(rev.r-expected)<1e-5,"reverse connection consumes same events in reverse order");
        }
    };
    Decisions reject{.9,.9,.9,.9}; run(reject,6,0,1,"all boundaries rejected: no medium state");
    Decisions outer{.1,.9,.9,.1}; run(outer,6,2,std::exp(-1.),"outer accepted inner rejected");
    Decisions nested{.1,.1,.1,.1}; run(nested,6,4,std::exp(-2.),"nested accepted boundaries unwind");
    Decisions finite{.1,.1}; run(finite,3,2,std::exp(-1.),"finite endpoint stays inside nested medium");
    Check(finite.count==2,"finite endpoint does not sample boundaries beyond it");
    // Original full-segment coordinates cover BOTH visibility exclusion tails.
    // Three boundaries (two before begin, one after end) fit inside gaps much
    // smaller than the old 1e-5 recast epsilon. All are physical events.
    auto* tailManager=new ObjectManager(false,false,4,8);
    for(int i=0;i<2;++i) {
        auto* geometry=new SphereGeometry(5e-7);
        auto* object=new Object(geometry);
        object->SetPosition(Point3(0,0,i==0?7.5e-7:.01));object->FinalizeTransformations();
        object->AssignMaterial(*mat);object->SetShadowParams(true,true);
        const Scalar sigma=i==0?1e6:2e6;
        auto* medium=new HomogeneousMedium(RISEPel(sigma),RISEPel(0.0),*phase);
        object->AssignInteriorMedium(*medium);tailManager->AddItem(object,i==0?"leading":"trailing");
        safe_release(medium);safe_release(object);safe_release(geometry);
    }
    scene->SetObjectManager(tailManager);caster->AttachScene(scene);
    const Ray fullRay(Point3(0,0,0),Vector3(0,0,1));
    Decisions tails{.1,.1,.1};MediumBoundaryHits tailHits;
    Check(!caster->CastShadowRaySampled(fullRay,.01-2e-6,tails,&tailHits,.01,2e-6),"endpoint-tail shadow casters remain excluded from occlusion");
    Check(tailHits.size()==3&&tails.count==3,"one alpha draw per physical boundary across both tails");
    bool fullContext=true;for(const auto& h:tailHits)fullContext=fullContext&&h.geometric.ray.origin.z==0&&std::fabs(h.geometric.range-h.geometric.ptIntersection.z)<1e-12;
    Check(fullContext,"tail events retain original full ray and range");
    const auto tailTr=integrator->EvalConnectionTransmittance(fullRay,.01,*scene,*caster,nullptr,nullptr,&tailHits);
    const auto tailNM=integrator->EvalConnectionTransmittanceNM(fullRay,.01,*scene,*caster,550,nullptr,nullptr,&tailHits);
    std::cout<<"both tails RGB="<<tailTr.r<<" NM="<<tailNM<<" expected="<<std::exp(-2.)<<std::endl;
    Check(std::fabs(tailTr.r-std::exp(-2.))<1e-4,"RGB integrates both tails including short active-medium remainder");
    Check(std::fabs(tailNM-std::exp(-2.))<1e-4,"NM integrates both tails including short active-medium remainder");
    Check(tails.count==3,"tail attenuation never resamples alpha");
    // A whole short connection still has real optical depth. Its known
    // starting medium must integrate independently of record availability.
    if(!tailHits.empty()) {
        const auto* obj=tailHits.back().pObject;const auto* med=obj->GetInteriorMedium();
        const Ray shortRay(Point3(0,0,.01),Vector3(0,0,1));MediumBoundaryHits noEvents;
        for(bool records:{false,true}) {
            const auto tr=integrator->EvalConnectionTransmittance(shortRay,5e-7,*scene,*caster,obj,med,records?&noEvents:nullptr);
            const auto nm=integrator->EvalConnectionTransmittanceNM(shortRay,5e-7,*scene,*caster,550,obj,med,records?&noEvents:nullptr);
            Check(std::fabs(tr.r-std::exp(-1.))<1e-6,"short known-medium connection RGB retains optical depth with/without records");
            Check(std::fabs(nm-std::exp(-1.))<1e-6,"short known-medium connection NM retains optical depth with/without records");
        }
    }
    if(!tailHits.empty()) {
        // Use the same true medium/normal event payloads to isolate integration
        // of a known enter/exit pair wholly inside the last recast epsilon.
        auto enter=tailHits.back(),leave=enter;
        enter.boundaryRange=.01-7.5e-7;leave.boundaryRange=.01-2.5e-7;
        leave.geometric.vGeomNormal=-leave.geometric.vGeomNormal;
        MediumBoundaryHits events{enter,leave};
        const auto tr=integrator->EvalConnectionTransmittance(fullRay,.01,*scene,*caster,nullptr,nullptr,&events);
        const auto nm=integrator->EvalConnectionTransmittanceNM(fullRay,.01,*scene,*caster,550,nullptr,nullptr,&events);
        Check(std::fabs(tr.r-std::exp(-1.))<1e-6,"additional final-epsilon exit event prevents over-absorption RGB");
        Check(std::fabs(nm-std::exp(-1.))<1e-6,"additional final-epsilon exit event prevents over-absorption NM");
    }
    safe_release(tailManager);
    safe_release(integrator);safe_release(caster);safe_release(shader);safe_release(scene);safe_release(manager);safe_release(mat);safe_release(coverage);safe_release(color);safe_release(phase);
    std::cout<<passed<<" passed / "<<failed<<" failed\n";return failed?1:0;
}

} // namespace Suite_AlphaMediumBoundaryTest

// ============================================================================
//  Sub-suite: AlphaShadowMediumTest (from AlphaShadowMediumTest.cpp)
// ============================================================================
namespace Suite_AlphaShadowMediumTest {
// Actual direct-light entry points must retain boundary events when shadows are disabled.
static void Replace(std::string& s,const std::string& a,const std::string& b) {
 const auto at=s.find(a);if(at==std::string::npos){std::cerr<<"Missing fixture token "<<a;std::exit(2);}s.replace(at,a.size(),b);
}
static std::string Raster(unsigned w) {
 std::string r=RastPT(w==0?64u:128u);if(w){Replace(r,"pathtracing_pel_rasterizer","pathtracing_spectral_rasterizer");Replace(r,"{\n","{\n hwss "+std::string(w==2?"true":"false")+"\n");}return r;
}
static std::string Scene(LightKind kind,bool shadows,int mediumAlpha=-1,bool blocker=false) {
 std::string s=ReceiverScene(kind,false,0,kTight);Replace(s,"color 0.01 0.01 0.01","color 0 0 0");
 if(!shadows)Replace(s,"name obj_recv\n","name obj_recv\n receives_shadows FALSE\n");
 s+="homogeneous_medium\n{\n name testmed\n absorption 1 1 1\n scattering 0 0 0\n phase hg 0\n}\nsphere_geometry\n{\n name medgeo\n radius 0.5\n}\nlambertian_material\n{\n name boundarymat\n reflectance pnt_recv\n";
 if(mediumAlpha>=0)s+=" alpha_mode mask\n alpha_coverage "+std::to_string(mediumAlpha)+"\n";
 s+="}\nstandard_object\n{\n name medobj\n geometry medgeo\n material boundarymat\n position 0 2 0\n casts_shadows FALSE\n interior_medium testmed\n}\n";
 if(blocker)s+="standard_object\n{\n name blocker\n geometry medgeo\n material mat_recv_base\n position 0 3.2 0\n}\n";
 return s;
}
int Run(){
	passCount = 0; failCount = 0;
 const std::string unused="lambertian_material\n{\n name unused_alpha\n reflectance pnt_recv\n alpha_mode blend\n alpha_coverage 0.5\n}\n";
 for(unsigned w:{0u,2u})for(LightKind kind:{kOmni,kDirectional,kArea})for(bool shadows:{true,false}) {
  const auto r=Raster(w);const auto s=Scene(kind,shadows);const double base=Render(Assemble(r,s),"medium baseline");
  Check(std::isfinite(base)&&base>.001,"opaque medium control finite and nonzero");
  if(w==0 && kind==kOmni && shadows){
   const double local=Render(Assemble(r,s+unused),"unused local alpha");
   IJobPriv* other=nullptr;RISE_CreateJobPriv(&other);double white[3]={1,1,1};other->AddUniformColorPainter("white",white,"Rec709RGB_Linear");other->AddLambertianMaterial("alpha","white");other->SetMaterialAlpha("alpha","0.5","blend",.5);
   const double foreign=Render(Assemble(r,s),"unrelated live alpha job");other->release();
   std::cout<<"w="<<w<<" kind="<<kind<<" shadows="<<shadows<<" base="<<base<<" local="<<local/base<<" foreign="<<foreign/base<<std::endl;
   Check(std::fabs(local/base-1)<.025,"unused material preserves medium attenuation");Check(std::fabs(foreign/base-1)<.025,"foreign job preserves medium attenuation");
  } else {
   std::cout<<"w="<<w<<" kind="<<kind<<" shadows="<<shadows<<" base="<<base<<std::endl;
  }
  if(!shadows){
   const double rejected=Render(Assemble(r,Scene(kind,false,0,true)),"rejected alpha boundary past ordinary occluder");
   const double accepted=Render(Assemble(r,Scene(kind,false,1,true)),"accepted alpha boundary past ordinary occluder");
   std::cout<<"accepted="<<accepted/base<<" rejected="<<rejected/base<<std::endl;
   Check(std::fabs(accepted/base-1)<.025,"disabled shadows ignore blocker but retain accepted medium");
   if(kind==kArea){auto clear=Scene(kind,false,1,true);Replace(clear,"absorption 1 1 1","absorption 0 0 0");const double noabs=Render(Assemble(r,clear),"area zero-absorption chord control");Check(std::fabs(rejected/noabs-1)<.025,"area rejected boundary matches unabsorbed chords");}
   else Check(rejected/base>2.65&&rejected/base<2.78,"rejected medium boundaries do not absorb (exp(1) ratio)");
  }
 }
 // Successive deterministic lights query distinct medium segments.
 for(unsigned w:{0u,2u})for(bool shadows:{true,false}){
  if(w==2 && shadows) continue;
  auto first=Scene(kDirectional,shadows,1);auto second=first;Replace(second,"direction 0 1 0","direction 1 1 0");
  const auto r=Raster(w);const double a=Render(Assemble(r,first),"first medium segment");const double b=Render(Assemble(r,second),"second medium segment");
  first+="directional_light\n{\n name second\n direction 1 1 0\n color 1 1 1\n power 1.0\n}\n";
  const double both=Render(Assemble(r,first),"successive distinct light rays");
  Check(std::fabs(both/(a+b)-1)<.025,"each directional light gets its own boundary records");
  auto env=Scene(kOmni,shadows,1);Replace(env,"radius 0.5","radius 1.2");auto at=env.find("omni_light\n");auto end=env.find("\n}",at);env.erase(at,end+2-at);
  // Index-matched delta boundary: changing alpha must not also remove a
  // diffuse scatterer from BSDF continuation under the environment.
  Replace(env,"lambertian_material\n{\n name boundarymat\n reflectance pnt_recv\n","dielectric_material\n{\n name boundarymat\n tau 1 1 1\n ior 1\n scattering 1000000\n");
  const std::string envPainter="uniformcolor_painter\n{\n name env\n color 1 1 1\n colorspace Rec709RGB_Linear\n}\n";
  auto er=r;Replace(er,"{\n","{\n radiance_map env\n");er=envPainter+er;
  const double opaque=Render(Assemble(er,env),"environment medium segment");
  auto cut=env;Replace(cut,"alpha_coverage 1","alpha_coverage 0");const double removed=Render(Assemble(er,cut),"environment rejected boundary");
  auto clear=env;Replace(clear,"absorption 1 1 1","absorption 0 0 0");const double unabsorbed=Render(Assemble(er,clear),"environment accepted unabsorbed control");
  // Match the alpha/path topology in each optical-depth comparison. Even
  // index1 delta vertices participate in legacy visibility/MIS policy.
  auto cutClear=cut;Replace(cutClear,"absorption 1 1 1","absorption 0 0 0");const double cutUnabsorbed=Render(Assemble(er,cutClear),"environment rejected unabsorbed control");
  std::cout<<"env w="<<w<<" shadows="<<shadows<<" absorbed="<<opaque<<" rejected="<<removed<<" clear="<<unabsorbed<<" cutClear="<<cutUnabsorbed<<std::endl;
  Check(std::isfinite(opaque)&&opaque>.01&&opaque<.90*unabsorbed,"environment control includes at least 10% object absorption");
  Check(std::fabs(removed/cutUnabsorbed-1)<.025,"environment rejected boundaries retain full segment light");
  if(!shadows){auto opaqueClear=clear;Replace(opaqueClear,"alpha_mode mask","alpha_mode opaque");const double opaqueValue=Render(Assemble(er,opaqueClear),"opaque index1 zero-absorption attribution");
   std::cout<<"opaque index1 w="<<w<<" value="<<opaqueValue<<" MASK1="<<unabsorbed<<std::endl;
   Check(std::fabs(opaqueValue/unabsorbed-1)<.025,"MASK1 preserves opaque index1 environment baseline");
  }
 }
 std::cout<<passCount<<" passed / "<<failCount<<" failed"<<std::endl;return failCount?1:0;
}

} // namespace Suite_AlphaShadowMediumTest

// ============================================================================
//  Sub-suite: AlphaMediumTailTest (from AlphaMediumTailTest.cpp)
// ============================================================================
namespace Suite_AlphaMediumTailTest {
// Finite light visibility must retain medium events in the endpoint exclusion tail.
static void Replace(std::string& s,const std::string& a,const std::string& b) {
 const auto at=s.find(a);if(at==std::string::npos)std::exit(2);s.replace(at,a.size(),b);
}
int Run() {
	passCount = 0; failCount = 0;
 for(unsigned mode=0;mode<3;++mode) for(unsigned w:{0u,2u}) {
  const unsigned spp=w==0?64u:128u;
  auto r=mode==0?RastPT(spp):mode==1?RastBDPT(spp):RastVCM(spp);const std::string family=mode==0?"pathtracing":mode==1?"bdpt":"vcm";if(mode){Replace(r,"max_light_depth 8","max_light_depth 1");Replace(r,"max_eye_depth 8","max_eye_depth 2");}if(w){Replace(r,family+"_pel_rasterizer",family+"_spectral_rasterizer");Replace(r,"{\n","{\n hwss "+std::string(w==2?"true":"false")+"\n");}
  auto s=ReceiverScene(kOmni,false,0,kTight);Replace(s,"color 0.01 0.01 0.01","color 0 0 0");
  s+="homogeneous_medium\n{\n name tailmed\n absorption 2000 2000 2000\n scattering 0 0 0\n phase hg 0\n}\nsphere_geometry\n{\n name tailgeo\n radius 0.0005\n}\nlambertian_material\n{\n name tailmat\n reflectance pnt_recv\n alpha_mode opaque\n alpha_coverage 1\n}\nstandard_object\n{\n name tailobj\n geometry tailgeo\n material tailmat\n position 0 4 0\n casts_shadows FALSE\n interior_medium tailmed\n}\n";
  if(mode){Replace(s,"radius 0.0005","radius 0.0000005");Replace(s,"absorption 2000 2000 2000","absorption 2000000 2000000 2000000");}
  auto clear=s;Replace(clear,mode?"absorption 2000000 2000000 2000000":"absorption 2000 2000 2000","absorption 0 0 0");
  const double baseline=Render(Assemble(r,clear),"unabsorbed endpoint control");
  const double opaque=Render(Assemble(r,s),"opaque endpoint absorber");
  if(mode==0 && w==0){
   IJobPriv* foreign=nullptr;RISE_CreateJobPriv(&foreign);double white[3]={1,1,1};
   foreign->AddUniformColorPainter("white",white,"Rec709RGB_Linear");foreign->AddLambertianMaterial("alpha","white");foreign->SetMaterialAlpha("alpha","0.5","blend",.5);
   const double unrelated=Render(Assemble(r,s),"opaque tail with unrelated live alpha job");foreign->release();
   Check(std::fabs(unrelated/opaque-1)<.025,"foreign alpha job cannot change this scene medium estimator");
  }
  Replace(s,"alpha_mode opaque","alpha_mode mask");
  const double mask=Render(Assemble(r,s),"MASK1 endpoint absorber");
  std::cout<<"tail mode="<<mode<<" w="<<w<<" clear="<<baseline<<" opaque="<<opaque<<" mask="<<mask<<" opaqueTr="<<opaque/baseline<<" maskTr="<<mask/baseline<<std::endl;
  Check(std::isfinite(baseline)&&baseline>.01,"finite unobstructed light control");
  if(mode==0)Check(std::fabs(opaque/baseline-std::exp(-1.0))<.01,"opaque tail matches exp(-1)");
  Check(std::fabs(mask/baseline-std::exp(-1.0))<.01,"MASK1 tail matches exp(-1)");
 }
 std::cout<<passCount<<" passed / "<<failCount<<" failed"<<std::endl;return failCount?1:0;
}

} // namespace Suite_AlphaMediumTailTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "AlphaIntersectionTransportTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaIntersectionTransportTest] ---\n");
		const int rc = Suite_AlphaIntersectionTransportTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaIntersectionTransportTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaCSGTransportTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaCSGTransportTest] ---\n");
		const int rc = Suite_AlphaCSGTransportTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaCSGTransportTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaEndpointContextTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaEndpointContextTest] ---\n");
		const int rc = Suite_AlphaEndpointContextTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaEndpointContextTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaBoundaryEndpointTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaBoundaryEndpointTest] ---\n");
		const int rc = Suite_AlphaBoundaryEndpointTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaBoundaryEndpointTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaMediumBoundaryTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaMediumBoundaryTest] ---\n");
		const int rc = Suite_AlphaMediumBoundaryTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaMediumBoundaryTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaShadowMediumTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaShadowMediumTest] ---\n");
		const int rc = Suite_AlphaShadowMediumTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaShadowMediumTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AlphaMediumTailTest") == 0) {
		++ran;
		std::printf("\n--- [AlphaMediumTailTest] ---\n");
		const int rc = Suite_AlphaMediumTailTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AlphaMediumTailTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== AlphaTransportSuite: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
