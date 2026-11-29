//////////////////////////////////////////////////////////////////////
//
//  SSSBoundarySuiteTest.cpp
//  Consolidated SSS boundary furnace, spectral, HWSS companion, and position-painter tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <type_traits>
#ifdef _WIN32
#include <process.h>
#ifndef getpid
#define getpid _getpid
#endif
#else
#include <unistd.h>
#endif
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IObject.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/IORStackSeeding.h"
#include "../src/Library/Utilities/Color/SampledWavelengths.h"
namespace RISE { bool RISE_CreateJobPriv(IJobPriv**); }
#include <vector>
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Interfaces/ISubSurfaceDiffusionProfile.h"
#include "../src/Library/Shaders/BSSRDFEntryAdapters.h"
#include "../src/Library/Utilities/PathVertexEval.h"
#include <iostream>
#include "../src/Library/Interfaces/IOptions.h"
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/SobolSampler.h"
#include "TestTempDir.h"
namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Materials/RandomWalkSSSMaterial.h"

// ============================================================================
//  Sub-suite: SSSBoundaryFurnaceTest (from SSSBoundaryFurnaceTest.cpp)
// ============================================================================
namespace Suite_SSSBoundaryFurnaceTest {
// DL-334: monochromatic slab furnace through the real PT NM/HWSS entry points.
// Independent reference: conservative complete scattering returns environment
// radiance; a camera in a uniform exterior reads n_camera^2 times air radiance.
using namespace RISE;
using namespace RISE::Implementation;
// Keep the regression source buildable against committed original production.
template<class F> static void Seed(F f, IORStack& stack, const Point3& p, const IScene& scene, double nm) {
 if constexpr(std::is_invocable_v<F,IORStack&,const Point3&,const IScene&,Scalar>) f(stack,p,scene,nm);
 else f(stack,p,scene);
}
static std::string Scratch() {
 std::error_code ec;
 std::filesystem::path d = std::filesystem::temp_directory_path(ec);
 if(ec || d.empty()) return ".";
 std::string s = d.generic_string();
 if(!s.empty() && s.back() == '/') s.pop_back();
 return s;
}
static int checks=0,failures=0;
static void Check(bool ok,const char* label) { checks++;if(!ok){failures++;std::printf("FAIL %s\n",label);} }
static std::string Scene(bool rw,int ambient,int control) {
 std::ostringstream s;
 s<<"RISE ASCII SCENE 7\nfilm\n{\nwidth 16\nheight 16\n}\n"
  <<"orthographic_camera\n{\nlocation 0 0 4\nlookat 0 0 0\nup 0 1 0\nviewport_scale 2 2\n}\n"
  <<"uniformcolor_painter\n{\nname white\ncolor 1 1 1\n}\n"
  <<"scalar_painter\n{\nname curve\nfile "<<Scratch()<<"/dl334_measured_"<<getpid()<<".txt\n}\n";
 if(control==2)s<<"perfectrefractor_material\n{\nname subject\nior curve\nrefractance white\n}\n";
 else if(control)s<<"lambertian_material\n{\nname subject\nreflectance white\n}\n";
 else s<<(rw?"randomwalk_sss_material":"subsurfacescattering_material")<<"\n{\nname subject\nior curve\nabsorption 0\nscattering "<<(rw?2:200)<<"\ng 0\nroughness 0\n"<<(rw?"max_bounces 8192\n":"")<<"}\n";
 s<<"box_geometry\n{\nname slab_geo\nwidth 10\nheight 10\ndepth 1\n}\nstandard_object\n{\nname slab\ngeometry slab_geo\nmaterial subject\n}\n";
 if(ambient) {
   s<<"perfectrefractor_material\n{\nname ambient_mat\nior "<<(ambient==1?"1.2":"curve")<<"\nrefractance white\n}\nsphere_geometry\n{\nname ambient_geo\nradius 60\n}\nstandard_object\n{\nname ambient\ngeometry ambient_geo\nmaterial ambient_mat\n}\n";
 }
 if(ambient==3) {
   s<<"perfectrefractor_material\n{\nname inner_mat\nior 1.1\nrefractance white\n}\nsphere_geometry\n{\nname inner_geo\nradius 20\n}\nstandard_object\n{\nname inner\ngeometry inner_geo\nmaterial inner_mat\n}\n";
 }
 s<<"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\npathtracing_spectral_rasterizer\n{\nsamples 1\nrr_min_depth 20\noidn_denoise FALSE\nradiance_map white\nradiance_scale 1\nradiance_background TRUE\n}\n";
 return s.str();
}
static void BoundaryChain(IJobPriv& job,double nm) {
 const IObject* objects[4]={job.GetObjects()->GetItem("ambient"),job.GetObjects()->GetItem("inner"),job.GetObjects()->GetItem("inner"),job.GetObjects()->GetItem("ambient")};
 const Point3 starts[4]={Point3(0,0,80),Point3(0,0,40),Point3(0,0,10),Point3(0,0,30)};
 const Vector3 dirs[4]={Vector3(0,0,-1),Vector3(0,0,-1),Vector3(0,0,1),Vector3(0,0,1)};
 IORStack stack(1.17);double factor=1;
 RayIntersectionGeometric query(Ray(Point3(0,0,0),Vector3(0,0,-1)),nullRasterizerState);
 const double outer=job.GetScalarPainters()->GetItem("curve")->GetValueAtNM(query,nm);
 const double after[4]={outer,1.1,outer,1.17};
 RandomNumberGenerator rng(17);IndependentSampler sampler(rng);
 for(unsigned k=0;k<4;k++) {
  RayIntersection hit(Ray(starts[k],dirs[k]),nullRasterizerState);
  objects[k]->IntersectRay(hit,1000,true,true,false);Check(hit.geometric.bHit,"public nested boundary hit");
  IORStack replay(1.17);const Point3 mid=hit.geometric.ray.PointAtLength(hit.geometric.range*.5);
  Seed(&IORStackSeeding::SeedFromPoint,replay,mid,*job.GetScene(),nm);
  Check(std::fabs(replay.top()-stack.top())<1e-12,"incoming segment midpoint exterior");
  stack.SetCurrentObject(objects[k]);ScatteredRayContainer rays;
  hit.pMaterial->GetSPF()->ScatterNM(hit.geometric,sampler,nm,rays,stack);
  bool found=false;
  for(unsigned r=0;r<rays.Count();r++)if(rays[r].type==ScatteredRay::eRayRefraction && rays[r].ior_stack) {
   found=true;Check(std::fabs(rays[r].ior_stack->top()-after[k])<1e-12,"public enter exit wavelength chain");
   factor*=RadianceEtaScale(stack,rays[r].ior_stack);stack=*rays[r].ior_stack;break;
  }
  Check(found,"nested transmitted ray");
 }
 Check(std::fabs(stack.top()-1.17)<1e-12&&std::fabs(factor-1)<1e-12,"environment and eta square telescope");
 // A grazing incoming segment intersects the outer sphere alone. Its midpoint
 // stays outside even arbitrarily close to tangency; seeding must retain root.
 RayIntersection grazing(Ray(Point3(59.9,0,80),Vector3(0,0,-1)),nullRasterizerState);
 objects[0]->IntersectRay(grazing,1000,true,true,false);
 Check(grazing.geometric.bHit,"grazing public sphere hit");IORStack outside(1.17);
 Seed(&IORStackSeeding::SeedFromPoint,outside,grazing.geometric.ray.PointAtLength(grazing.geometric.range*.5),*job.GetScene(),nm);
 Check(outside.top()==1.17,"grazing midpoint physical exterior");
}
int Run() {
 const std::string curveFile=Scratch()+"/dl334_measured_"+std::to_string(getpid())+".txt";
 {std::ofstream f(curveFile); f<<"380 1.8\n465 1.6\n549 1.35\n611 1.2\n780 1.1\n";}
 const double nm[4]={420,500,611,700};
 for(bool rw:{false,true}) for(int ambient:{0,2,3}) for(int control:{0,1,2}) {
  if(rw && control != 0) continue;
  IJobPriv* job=nullptr;Check(RISE_CreateJobPriv(&job),"create job");if(!job)continue;
  const std::string sceneFile=Scratch()+"/dl334_furnace_"+std::to_string(getpid())+".RISEscene";
  {std::ofstream f(sceneFile);f<<Scene(rw,ambient,control);}
  const bool loaded=job->LoadAsciiSceneViaCst(sceneFile.c_str());Check(loaded,"load furnace");std::remove(sceneFile.c_str());if(!loaded){job->release();continue;}
  IRayCaster* caster=nullptr;const IShader* shader=job->GetShaders()->GetItem("global");
  Check(shader && RISE_API_CreateRayCaster(&caster,true,2000,*shader,true),"create caster");
  if(!caster){job->release();continue;}caster->AttachScene(job->GetScene());
  StabilityConfig config;config.maxTranslucentBounce=1000;config.rrMinDepth=20;
  PathTracingIntegrator* pt=new PathTracingIntegrator(ManifoldSolverConfig(),config);pt->SetMaxPathDepth(1000);
  const IRadianceMap* env=job->GetScene()->GetGlobalRadianceMap();Check(env!=nullptr,"live environment");
  if(ambient==3&&control==2)for(double w:nm)BoundaryChain(*job,w);
  RandomNumberGenerator rng(91);IndependentSampler sampler(rng);RuntimeContext rc(rng,RuntimeContext::PASS_NORMAL,false);rc.pSampler=&sampler;
  const Ray ray(Point3(0,0,4),Vector3(0,0,-1));
  // Independent incident-medium reference, including an outer dispersive
  // enclosure hidden by a constant inner volume in the nested row.
  for(unsigned w=0;w<4;w++) {
   IORStack stack(1);Seed(&IORStackSeeding::SeedFromPoint,stack,ray.origin,*job->GetScene(),nm[w]);
   const double nc=ambient==0?1:ambient==1?1.2:ambient==3?1.1:job->GetScalarPainters()->GetItem("curve")->GetValueAtNM(RayIntersectionGeometric(ray,nullRasterizerState),nm[w]);
   Check(std::fabs(stack.top()-nc)<1e-12,"spectral containment top");
   double sum=0,sum2=0;const int n=15000;
   for(int i=0;i<n;i++) {double v=pt->IntegrateRayNM(rc,nullRasterizerState,ray,nm[w],*job->GetScene(),*caster,sampler,env)/(env->GetRadianceNM(ray,nullRasterizerState,nm[w])*nc*nc);sum+=v;sum2+=v*v;}
   const double mean=sum/n,sd=std::sqrt(std::fmax(0.,sum2/n-mean*mean)),se=sd/std::sqrt(double(n));
   std::printf("NM rw=%d ambient=%d control=%d nm=%.0f N=%d mean=%.9g se=%.6g\n",rw,ambient,control,nm[w],n,mean,se);
   Check(std::isfinite(mean)&&se<0.025&&std::fabs(mean-1)<0.015+6*se,"NM conservative slab furnace");
  }
  double sums[4]={},sums2[4]={}; const int n=15000;
  for(int i=0;i<n;i++) {
   SampledWavelengths swl;for(unsigned w=0;w<4;w++){swl.lambda[w]=nm[w];swl.pdf[w]=0.0025;}
   if(i==0)Check(!swl.terminated[0]&&!swl.terminated[1]&&!swl.terminated[2]&&!swl.terminated[3],"all HWSS lanes active");
   double values[4];pt->IntegrateRayHWSS(rc,nullRasterizerState,ray,swl,*job->GetScene(),*caster,sampler,env,values);
   for(unsigned w=0;w<4;w++){sums[w]+=values[w];sums2[w]+=values[w]*values[w];}
  }
  for(unsigned w=0;w<4;w++) {
   const double nc=ambient==0?1:ambient==1?1.2:ambient==3?1.1:job->GetScalarPainters()->GetItem("curve")->GetValueAtNM(RayIntersectionGeometric(ray,nullRasterizerState),nm[w]);
   const double mean=sums[w]/n/(env->GetRadianceNM(ray,nullRasterizerState,nm[w])*nc*nc);
   const double reference=env->GetRadianceNM(ray,nullRasterizerState,nm[w])*nc*nc;
   const double se=std::sqrt(std::fmax(0.,sums2[w]/n-(sums[w]/n)*(sums[w]/n))/n)/reference;
   std::printf("HWSS rw=%d ambient=%d control=%d nm=%.0f N=%d mean=%.9g se=%.6g\n",rw,ambient,control,nm[w],n,mean,se);
   Check(std::isfinite(mean)&&se<0.025&&std::fabs(mean-1)<0.015+6*se,"HWSS companion slab furnace");
  }
  pt->release();caster->release();job->release();
 }
 std::remove(curveFile.c_str());std::printf("Checks: %d Failures: %d\n",checks,failures);return failures?1:0;
}

} // namespace Suite_SSSBoundaryFurnaceTest

// ============================================================================
//  Sub-suite: SSSBoundarySpectralTest (from SSSBoundarySpectralTest.cpp)
// ============================================================================
namespace Suite_SSSBoundarySpectralTest {
// DL-334: public painter/material spectral boundary regression.
// Oracle uses scalar Snell + polarized Fresnel and midpoint quadrature,
// independently of Optics and BSSRDFSampling's production boundary helpers.
using namespace RISE;
using namespace RISE::Implementation;
static int checks=0, failures=0;
static double Fresnel(double mu,double ni,double nt) {
    if(ni==nt) return 0;
    const double st2=(ni/nt)*(ni/nt)*(1-mu*mu);
    if(st2>=1) return 1;
    const double ct=std::sqrt(1-st2);
    const double rs=(ni*mu-nt*ct)/(ni*mu+nt*ct);
    const double rp=(nt*mu-ni*ct)/(nt*mu+ni*ct);
    return (rs*rs+rp*rp)/2;
}
static double Norm(double ni,double nt) {
    // Transform through Snell below unity to avoid integrating across TIR.
    if(nt<ni) return (nt/ni)*(nt/ni)*Norm(nt,ni);
    double s=0; const int n=100000;
    for(int i=0;i<n;i++){ double mu=(i+0.5)/n; s+=2*mu*(1-Fresnel(mu,ni,nt))/n; }
    return s;
}
static void Check(bool ok,const char* label,double nm,double actual,double expected) {
    checks++; if(!ok){failures++; std::printf("FAIL %s nm=%.1f actual=%.12g expected=%.12g\n",label,nm,actual,expected);}
}
int Run() {
    IScalarPainter *sell=nullptr,*curve=nullptr,*constant=nullptr,*zero=nullptr,*scatter=nullptr;
    RISE_API_CreateSellmeierScalarPainter(&sell,1.03961212,0.231792344,1.01046945,0.00600069867,0.0200179144,103.560653);
    RISE_API_CreatePiecewiseLinearScalarPainter(&curve,{{380,1.8},{465,1.6},{549,1.35},{611,1.2},{780,1.1}});
    RISE_API_CreateUniformScalarPainter(&constant,1.5);
    RISE_API_CreateUniformScalarPainter(&zero,0);
    RISE_API_CreateUniformScalarPainter(&scatter,100);
    double worst=0,worstNM=0;
    for(IScalarPainter* raw:{sell,curve,constant}) {
        // Mirror the parser's single-scalar IOR slot binding for spectral curves.
        IScalarPainter* view=raw->MakeSingleScalarSlotView();
        const IScalarPainter& ior=view?*view:*raw;
        IMaterial *diff=nullptr,*rw=nullptr;
        RISE_API_CreateSubSurfaceScatteringMaterial(&diff,ior,*zero,*scatter,0,0);
        RISE_API_CreateRandomWalkSSSMaterial(&rw,ior,*zero,*scatter,0,0,512);
        for(double nm:{380.,420.,465.,500.,549.,611.,700.,780.}) {
            RayIntersectionGeometric ri(Ray(Point3(0,0,0),Vector3(0,0,-1)),nullRasterizerState);
            ri.bHit=true; ri.vNormal=ri.vGeomNormal=Vector3(0,0,1); ri.onb.CreateFromW(ri.vNormal);
            const double nt=ior.GetValueAtNM(ri,nm);
            // Air, immersed, matched and TIR controls. Ambient may itself be dispersive.
            for(double ni:{1.,curve->GetValueAtNM(ri,nm),nt,nt*1.2}) {
                const double c=Norm(ni,nt); ri.ambientIOR=ni;
                BSSRDFAdapters::BSSRDFEntryBSDF adapter(diff->GetDiffusionProfile(),0);
                for(double mu:{1.,0.8,0.5,0.1,0.001}) {
                    const Vector3 wi(std::sqrt(1-mu*mu),0,mu); ri.ray=Ray(Point3(0,0,0),-wi);
                    IORStack stack(ni); RandomNumberGenerator rng; IndependentSampler sampler(rng);
                    ScatteredRayContainer rays; diff->GetSPF()->ScatterNM(ri,sampler,nm,rays,stack);
                    double r=0; for(unsigned j=0;j<rays.Count();j++)r+=rays[j].krayNM;
                    const double ref=Fresnel(mu,ni,nt);
                    Check(std::fabs(r-ref)<1e-6,"public SPF reflection",nm,r,ref);
                    const double sw=adapter.valueNM(wi,ri,nm);
                    const double t=sw*c*PI;
                    Check(std::fabs(t-(1-ref))<1e-6,"spectral adapter transmission",nm,t,1-ref);
                    const double err=std::fabs(r+t-1); if(err>worst){worst=err;worstNM=nm;}
                    Check(err<1e-6,"public NM R+T",nm,r+t,1);
                    BDPTVertex vertex; vertex.pMaterial=diff; vertex.type=BDPTVertex::SURFACE; vertex.isBSSRDFEntry=true;
                    vertex.position=Point3(0,0,0);vertex.normal=vertex.geomNormal=ri.vNormal;vertex.onb=ri.onb;vertex.mediumIOR=ni;
                    const double bsdf=PathVertexEval::EvalBSDFAtVertexNM(vertex,wi,wi,nm);
                    Check(std::fabs(bsdf-sw)<1e-10,"NM shared consumer",nm,bsdf,sw);
                }
                RandomWalkSSSParams params;
                const bool has=rw->GetRandomWalkSSSParamsNM(nm,params);
                Check(has,"public RW spectral params",nm,has,1);
                if(has) Check(std::fabs(params.ior-nt)<1e-12,"RW index at wavelength",nm,params.ior,nt);
            }
        }
        diff->release();rw->release();if(view)view->release();
    }
    // Public skin material: spectral boundary and spectral layer tables must
    // agree with a constant-index material at the same wavelength, independent
    // of the RGB slot anchor. Exact table nodes avoid interpolation ambiguity.
    IScalarPainter* skinP[7]={};
    const double skinV[7]={.02,.5,.002,.001,.005,.025,.7};
    for(unsigned i=0;i<7;i++)RISE_API_CreateUniformScalarPainter(&skinP[i],skinV[i]);
    IMaterial* skin=nullptr;
    RISE_API_CreateDonnerJensenSkinBSSRDFMaterial(&skin,*skinP[0],*skinP[1],*skinP[2],*skinP[3],*skinP[4],*skinP[5],*curve,*sell,*skinP[6],0);
    for(double nm:{400.,500.,700.}) {
        RayIntersectionGeometric ri(Ray(Point3(0,0,0),Vector3(0,0,-1)),nullRasterizerState);
        ri.vNormal=ri.vGeomNormal=Vector3(0,0,1);ri.onb.CreateFromW(ri.vNormal);
        const double nt=curve->GetValueAtNM(ri,nm), nd=sell->GetValueAtNM(ri,nm);
        IScalarPainter *ep=nullptr,*de=nullptr;IMaterial* reference=nullptr;
        RISE_API_CreateUniformScalarPainter(&ep,nt);RISE_API_CreateUniformScalarPainter(&de,nd);
        RISE_API_CreateDonnerJensenSkinBSSRDFMaterial(&reference,*skinP[0],*skinP[1],*skinP[2],*skinP[3],*skinP[4],*skinP[5],*ep,*de,*skinP[6],0);
        for(double ni:{1.,1.2,nt,nt*1.2}) {
            ri.ambientIOR=ni;
            BSSRDFAdapters::BSSRDFEntryBSDF adapter(skin->GetDiffusionProfile(),0);
            for(double mu:{1.,.5,.1}) {
                const Vector3 wi(std::sqrt(1-mu*mu),0,mu);
                const double t=adapter.valueNM(wi,ri,nm)*Norm(ni,nt)*PI;
                Check(std::fabs(t-(1-Fresnel(mu,ni,nt)))<1e-6,"skin spectral boundary",nm,t,1-Fresnel(mu,ni,nt));
            }
            for(double r:{.001,.01,.1}) {
                const double v=skin->GetDiffusionProfile()->EvaluateProfileNM(r,ri,nm);
                const double ref=reference->GetDiffusionProfile()->EvaluateProfileNM(r,ri,nm);
                Check(std::fabs(v-ref)<1e-10*std::fmax(1.,std::fabs(ref)),"skin spectral layer table",nm,v,ref);
            }
        }
        reference->release();ep->release();de->release();
    }
    skin->release();for(auto* p:skinP)p->release();
    // Exact constant/RGB policy controls. The parser view is green-anchored;
    // raw Sellmeier painters retain their existing per-channel policy.
    for(IScalarPainter* raw:{sell,curve,constant}) {
        IScalarPainter* view=raw->MakeSingleScalarSlotView();const auto& ior=view?*view:*raw;
        IMaterial* material=nullptr;RISE_API_CreateSubSurfaceScatteringMaterial(&material,ior,*zero,*scatter,0,0);
        RayIntersectionGeometric ri(Ray(Point3(0,0,0),Vector3(0,0,-1)),nullRasterizerState);
        ri.vNormal=ri.vGeomNormal=Vector3(0,0,1);ri.onb.CreateFromW(ri.vNormal);
        const double nt=ior.GetValuesAt(ri).v[0];
        Check(material->GetDiffusionProfile()->GetIOR(ri)==nt,"RGB slot preserved",549,material->GetDiffusionProfile()->GetIOR(ri),nt);
        Check(std::fabs(material->GetDiffusionProfile()->FresnelTransmission(.5,ri)-(1-Fresnel(.5,1,nt)))<1e-12,"RGB Fresnel preserved",549,material->GetDiffusionProfile()->FresnelTransmission(.5,ri),1-Fresnel(.5,1,nt));
        material->release();if(view)view->release();
    }
    std::printf("Worst public partition nm=%.1f error=%.12g\nChecks: %d Failures: %d\n",worstNM,worst,checks,failures);
    sell->release();curve->release();constant->release();zero->release();scatter->release();
    return failures?1:0;
}

} // namespace Suite_SSSBoundarySpectralTest

// ============================================================================
//  Sub-suite: SSSHWSSCompanionTest (from SSSHWSSCompanionTest.cpp)
// ============================================================================
namespace Suite_SSSHWSSCompanionTest {
//////////////////////////////////////////////////////////////////////
//
//  SSSHWSSCompanionTest.cpp - DL-357 regression: under hero-wavelength
//    spectral sampling (`hwss TRUE`), BDPT and VCM must price a
//    subsurface jump at every companion wavelength, not broadcast the
//    hero's.
//
//  THE DEFECT
//
//    The generators fold the jump's weight (diffusion: Rd(r) Ft(exit) /
//    pdfSurface; random walk: the walk weight) into the BSSRDF entry
//    vertex's throughput at the HERO wavelength, and store the exit hit
//    delta.  `BDPTIntegrator::RecomputeSubpathThroughputNM` skipped both,
//    so every companion inherited the hero's spatial profile / walk
//    weight and subsurface materials rendered GREY under `hwss TRUE`.
//
//  THE FIX
//
//    Diffusion: re-priced exactly (the entry density is wavelength-
//    independent), ratio [Rd(r;lc) Ft(cos;lc)] / [Rd(r;lh) Ft(cos;lh)].
//    Random walk: secondaries terminated (the walk was sampled from the
//    hero's coefficients and is not recorded), DL-126/DL-201 accounting.
//
//  WHAT IS GATED
//
//    A chromatic sphere in a white furnace, once with diffusion SSS and
//    once with random-walk SSS.  For BDPT and VCM, each channel of the
//    `hwss TRUE` render must match the same integrator's `hwss FALSE`
//    render, and its B/R ratio must match PT spectral's.  Each
//    configuration is the mean of kRepeats salted renders
//    (SobolSamplerTestHooks::ValueSalt + pinned std::srand); bands are
//    measured (docs/DEBT_LEDGER.md DL-357).
//
//    Usage: [--mlt]   (adds printed-only MLT spectral rows)
//
//  Author: RISE debt-cleanup, slice `debt-dl357`
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;


namespace
{
	char workerOptionsPath[1024] = {};
	int passCount = 0;
	int failCount = 0;
	unsigned int g_renderIndex = 0;
	const unsigned int kSeedBase = 357000u;
	const uint32_t kSaltTag = 0x357u;
	const int kRepeats = 2;

	void Check( const bool condition, const std::string& label )
	{
		if( condition ) {
			passCount++;
		} else {
			failCount++;
			std::cout << "  FAIL: " << label << std::endl;
		}
	}

	class CapturingRasterizerOutput : public virtual IRasterizerOutput, public virtual Reference
	{
	public:
		std::vector<RISEColor> pixels;
		CapturingRasterizerOutput() {}
	protected:
		virtual ~CapturingRasterizerOutput() {}
	public:
		virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		virtual void OutputImage( const IRasterImage& image, const Rect*, const unsigned int ) override
		{
			pixels.resize( size_t( image.GetWidth() ) * image.GetHeight() );
			for( unsigned int y = 0; y < image.GetHeight(); y++ )
				for( unsigned int x = 0; x < image.GetWidth(); x++ )
					pixels[size_t( y ) * image.GetWidth() + x] = image.GetPEL( x, y );
		}
	};

	// Diffusion: the ledger row's fixture.  Random walk: RandomWalkSSS-
	// SpectralColourTest's chromatic medium.
	std::string DiffusionMaterial()
	{
		return "subsurfacescattering_material\n{\n\tname subject\n\tior 1.3\n\tabsorption 0.4 0.1 0.02\n"
		       "\tscattering 4\n\tg 0\n\troughness 0\n}\n\n";
	}

	std::string RandomWalkMaterial()
	{
		return "randomwalk_sss_material\n{\n\tname subject\n\tior 1.3\n\tabsorption 3.0 0.5 0.02\n"
		       "\tscattering 4\n\tg 0\n\troughness 0\n\tmax_bounces 256\n}\n\n";
	}

	// Control: an ordinary chromatic Lambertian sphere (no subsurface jump),
	// carrying whatever hwss TRUE-vs-FALSE estimator offset exists without
	// DL-357.
	std::string LambertianMaterial()
	{
		return "uniformcolor_painter\n{\n\tname tint\n\tcolor 0.25 0.55 0.9\n}\n\n"
		       "lambertian_material\n{\n\tname subject\n\treflectance tint\n}\n\n";
	}

	std::string Rasterizer( const char* kind, const int spp, const bool hwss )
	{
		std::ostringstream s;
		s << kind << "\n{\n";
		if( std::strstr( kind, "mlt" ) ) {
			// MLT has no `samples` and no radiance map: lit by the quad
			// BuildScene adds for it.
			s << "\tmax_eye_depth 16\n\tmax_light_depth 16\n\tbootstrap_samples 20000\n\tchains 64\n"
			  << "\tmutations_per_pixel " << spp << "\n";
		} else {
			s << "\tsamples " << spp << "\n";
			if( std::strstr( kind, "bdpt" ) || std::strstr( kind, "vcm" ) ) {
				s << "\tmax_eye_depth 16\n\tmax_light_depth 16\n";
			} else {
				s << "\trr_min_depth 8\n";
			}
			s << "\tradiance_map env\n\tradiance_background FALSE\n";
		}
		// num_wavelengths 160: hwss FALSE samples a discrete left-endpoint
		// grid whose default 10 nodes misreport the red channel by ~6% on a
		// plain chromatic Lambertian (DL-219's quadrature note); matched
		// quadrature makes the hwss TRUE/FALSE comparison measure transport.
		s << "\thwss " << ( hwss ? "TRUE" : "FALSE" ) << "\n\tnum_wavelengths 160\n";
		s << "\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n";
		return s.str();
	}

	std::string BuildScene( const std::string& material, const std::string& rasterizer )
	{
		std::ostringstream s;
		s << "RISE ASCII SCENE 7\n";
		s << "film\n{\n\twidth 16\n\theight 16\n}\n\n";
		s << "pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n";
		s << "uniformcolor_painter\n{\n\tname env\n\tcolor 1 1 1\n}\n\n";
		s << material;
		s << "sphere_geometry\n{\n\tname subject_geo\n\tradius 0.8\n}\n\n";
		s << "standard_object\n{\n\tname subject_obj\n\tgeometry subject_geo\n\tmaterial subject\n}\n\n";
		if( rasterizer.find( "mlt" ) != std::string::npos ) {
			s << "lambertian_luminaire_material\n{\n\tname light_mat\n\texitance env\n\tscale 1.0\n\tmaterial none\n}\n\n";
			s << "clippedplane_geometry\n{\n\tname light_geo\n\tpta -3 3 -3\n\tptb 3 3 -3\n\tptc 3 3 3\n\tptd -3 3 3\n}\n\n";
			s << "standard_object\n{\n\tname light_obj\n\tgeometry light_geo\n\tmaterial light_mat\n}\n\n";
		}
		s << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
		s << rasterizer;
		s << "file_rasterizeroutput\n{\n\tpattern rendered/dl357_unused\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";
		return s.str();
	}

	bool RenderOnce( const std::string& scene, double out[3] )
	{
		char path[1024];
		std::snprintf( path, sizeof( path ), "%s/dl357_sss_%d.RISEscene", RISE::TestSupport::ScratchBaseDir().c_str(), static_cast<int>( ::getpid() ) );
		{
			std::ofstream ofs( path );
			if( !ofs.is_open() ) return false;
			ofs << scene;
		}
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) { std::remove( path ); return false; }
		bool ok = job->LoadAsciiSceneViaCst( path );
		std::remove( path );
		if( !ok ) { safe_release( job ); return false; }
		job->RemoveRasterizerOutputs();
		CapturingRasterizerOutput* cap = new CapturingRasterizerOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "dl357 capture" );
		job->GetRasterizer()->AddRasterizerOutput( cap );
		SobolSamplerTestHooks::ValueSalt().store( SobolSequence::HashCombine( kSeedBase + g_renderIndex, kSaltTag ) );
		std::srand( kSeedBase + g_renderIndex++ );
		ok = job->Rasterize() && !cap->pixels.empty();
		SobolSamplerTestHooks::ValueSalt().store( 0u );
		out[0] = out[1] = out[2] = 0;
		if( ok ) {
			for( const RISEColor& c : cap->pixels ) {
				out[0] += c.base.r * c.a; out[1] += c.base.g * c.a; out[2] += c.base.b * c.a;
			}
			for( int k = 0; k < 3; ++k ) {
				out[k] /= double( cap->pixels.size() );
				ok = ok && std::isfinite( out[k] ) && out[k] > 0;
			}
		}
		safe_release( cap );
		safe_release( job );
		return ok;
	}

	struct Stat { double ch[3]; double chSd[3]; double br; double brSd; bool ok; };

	// Mean over kRepeats salted renders, with the standard error of each mean.
	Stat Measure( const std::string& material, const char* kind, const int spp, const bool hwss, const char* label )
	{
		Stat st = {};
		st.ok = true;
		double sum[4] = { 0, 0, 0, 0 }, sum2[4] = { 0, 0, 0, 0 };
		for( int n = 0; n < kRepeats; ++n ) {
			double c[3];
			if( !RenderOnce( BuildScene( material, Rasterizer( kind, spp, hwss ) ), c ) ) { st.ok = false; return st; }
			const double v[4] = { c[0], c[1], c[2], c[2] / c[0] };
			for( int k = 0; k < 4; ++k ) { sum[k] += v[k]; sum2[k] += v[k] * v[k]; }
		}
		double m[4], se[4];
		for( int k = 0; k < 4; ++k ) {
			m[k] = sum[k] / kRepeats;
			const double var = ( sum2[k] - kRepeats * m[k] * m[k] ) / ( kRepeats - 1 );
			se[k] = std::sqrt( var > 0 ? var / kRepeats : 0 );
		}
		for( int k = 0; k < 3; ++k ) { st.ch[k] = m[k]; st.chSd[k] = se[k]; }
		st.br = m[3]; st.brSd = se[3];
		std::printf( "    %-24s R %.5f G %.5f B %.5f  B/R %.4f +/- %.4f  (se %.2f%% %.2f%% %.2f%%)\n",
			label, m[0], m[1], m[2], m[3], se[3],
			100 * se[0] / m[0], 100 * se[1] / m[1], 100 * se[2] / m[2] );
		return st;
	}

	void RunKind( const char* title, const std::string& material, const int spp,
		const double chBand, const double brBand, const bool withMlt )
	{
		std::cout << title << " (16x16, " << spp << " spp, mean of " << kRepeats << " salted renders)" << std::endl;
		const Stat pt = Measure( material, "pathtracing_spectral_rasterizer", spp, false, "PT spectral" );
		Check( pt.ok, std::string( title ) + ": PT spectral rendered" );
		if( !pt.ok ) return;

		const char* kinds[2] = { "bdpt_spectral_rasterizer", "vcm_spectral_rasterizer" };
		const char* names[2] = { "BDPT", "VCM" };
		for( int i = 0; i < 2; ++i ) {
			const Stat off = Measure( material, kinds[i], spp, false, ( std::string( names[i] ) + " hwss FALSE" ).c_str() );
			const Stat on  = Measure( material, kinds[i], spp, true,  ( std::string( names[i] ) + " hwss TRUE" ).c_str() );
			Check( off.ok && on.ok, std::string( title ) + ": " + names[i] + " rendered" );
			if( !off.ok || !on.ok ) continue;
			char buf[256];
			for( int k = 0; k < 3; ++k ) {
				const double r = on.ch[k] / off.ch[k];
				std::snprintf( buf, sizeof( buf ), "%s: %s hwss TRUE/FALSE channel %d = %.4f (band +/-%.3f)",
					title, names[i], k, r, chBand );
				std::cout << "      " << buf << std::endl;
				Check( std::fabs( r - 1.0 ) <= chBand, buf );
			}
			const double rb = on.br / pt.br;
			std::snprintf( buf, sizeof( buf ), "%s: %s hwss TRUE B/R over PT spectral B/R = %.4f (band +/-%.3f)",
				title, names[i], rb, brBand );
			std::cout << "      " << buf << std::endl;
			Check( std::fabs( rb - 1.0 ) <= brBand, buf );
		}
		if( withMlt ) {
			Measure( material, "mlt_spectral_rasterizer", spp, false, "MLT hwss FALSE (printed)" );
			Measure( material, "mlt_spectral_rasterizer", spp, true,  "MLT hwss TRUE (printed)" );
		}
	}
}

int Run(int argc, char** argv)
{
    // Set options before the first cached GlobalOptions read or scene load.
    if(!std::getenv("RISE_OPTIONS_FILE")) {
        std::snprintf(workerOptionsPath,sizeof(workerOptionsPath),"%s/dl454_options_%d.txt", RISE::TestSupport::ScratchBaseDir().c_str(),int(::getpid()));
        std::ofstream options(workerOptionsPath);options<<"force_number_of_threads 1\n";options.close();
        if(!options) return 1;
        std::atexit([](){std::remove(workerOptionsPath);});
#ifdef _WIN32
        if(_putenv_s("RISE_OPTIONS_FILE",workerOptionsPath)!=0) return 1;
#else
        if(setenv("RISE_OPTIONS_FILE",workerOptionsPath,1)!=0) return 1;
#endif
    }
	Check(GlobalOptions().ReadInt("force_number_of_threads",0)==1,"DL-454 companion renders use exactly one worker");
	if(argc==2&&std::strcmp(argv[1],"--worker-only")==0) return failCount?1:0;
	const bool withMlt = argc >= 2 && std::strcmp( argv[1], "--mlt" ) == 0;
	if( argc >= 2 && std::strcmp( argv[1], "--control" ) == 0 ) {
		RunKind( "lambertian control", LambertianMaterial(), 256, 0.03, 0.03, false );
		return 0;
	}
	// Bands measured on the fixed build -- see docs/DEBT_LEDGER.md DL-357.
	RunKind( "diffusion", DiffusionMaterial(), 128, 0.06, 0.06, withMlt );
	RunKind( "random walk", RandomWalkMaterial(), 256, 0.15, 0.16, withMlt );
	std::cout << "Passed: " << passCount << "\nFailed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SSSHWSSCompanionTest

// ============================================================================
//  Sub-suite: SSSPositionPainterRejectionTest (from SSSPositionPainterRejectionTest.cpp)
// ============================================================================
namespace Suite_SSSPositionPainterRejectionTest {
// DL-314: frozen-volume/table models must reject painters that depend on
// position, instead of evaluating them at a construction-time dummy hit.
using namespace RISE;
using namespace RISE::Implementation;
class PositionPainter : public UniformScalarPainter {
public:
    explicit PositionPainter(Scalar v=1.5) : UniformScalarPainter(v) {}
    ScalarTriple GetValuesAt(const RayIntersectionGeometric& ri) const override {
        return ScalarTriple(value + ri.ptIntersection.x * 0.1);
    }
    Scalar GetValueAtNM(const RayIntersectionGeometric& ri,Scalar) const override { return GetValuesAt(ri).v[0]; }
    bool IsPositionIndependent() const override { return false; }
};
int Run()
{
    int failures=0,checks=0;
    auto* varying = new PositionPainter;
    auto* index = new UniformScalarPainter(1.5);
    auto* zero = new UniformScalarPainter(0);
    auto* scattering = new UniformScalarPainter(2);
    const IScalarPainter* base[3] = {index,zero,scattering};
    for(int slot=0;slot<3;++slot) {
        const IScalarPainter* p[3]={base[0],base[1],base[2]};p[slot]=varying;
        IMaterial* m=nullptr;
        const bool ok=RISE_API_CreateRandomWalkSSSMaterial(&m,*p[0],*p[1],*p[2],0,0,8192);
        ++checks;if(ok || m) { ++failures;std::cerr << "FAIL RW slot " << slot << '\n'; }
        if(m)m->release();
    }
    const Scalar defaults[9]={0.025,0.8,0,0,0.002,0.025,1.4,1.38,0.75};
    UniformScalarPainter* skin[9];
    for(int i=0;i<9;++i)skin[i]=new UniformScalarPainter(defaults[i]);
    for(int slot=0;slot<9;++slot) {
        auto* skinVarying=new PositionPainter(defaults[slot]);
        const IScalarPainter* p[9];for(int i=0;i<9;++i)p[i]=i==slot ? static_cast<IScalarPainter*>(skinVarying) : skin[i];
        IMaterial* m=nullptr;
        const bool ok=RISE_API_CreateDonnerJensenSkinBSSRDFMaterial(&m,*p[0],*p[1],*p[2],*p[3],*p[4],*p[5],*p[6],*p[7],*p[8],0);
        ++checks;if(ok || m) { ++failures;std::cerr << "FAIL skin slot " << slot << '\n'; }
        if(m)m->release();
        skinVarying->release();
    }
    IMaterial* control=nullptr;
    bool valid=RISE_API_CreateRandomWalkSSSMaterial(&control,*index,*zero,*scattering,0,0,8192);
    ++checks;if(!valid || !control)++failures;
    if(control) {
        auto* rw=dynamic_cast<RandomWalkSSSMaterial*>(control);
        ++checks;if(!rw)++failures;
        if(rw) {
            rw->SetIOR(*varying);
            ++checks;if(&rw->GetIOR()!=index || rw->GetRandomWalkSSSParams()->ior!=1.5)++failures;
        }
        control->release();
    }
    IMaterial* skinControl=nullptr;
    const bool skinOK=RISE_API_CreateDonnerJensenSkinBSSRDFMaterial(&skinControl,*skin[0],*skin[1],*skin[2],*skin[3],*skin[4],*skin[5],*skin[6],*skin[7],*skin[8],0);
    ++checks;if(!skinOK || !skinControl)++failures;
    if(skinControl)skinControl->release();
    IJobPriv* job=nullptr;
    const bool jobReady=RISE_CreateJobPriv(&job) && job && job->GetScalarPainters()->AddItem(varying,"position");
    ++checks;if(!jobReady)++failures;
    if(jobReady) {
        ++checks;if(job->AddRandomWalkSSSMaterial("rw","position","0","2","0","0","8192"))++failures;
        ++checks;if(!job->AddRandomWalkSSSMaterial("rw","1.5","0","2","0","0","8192"))++failures;
        ++checks;if(job->AddDonnerJensenSkinBSSRDFMaterial("skin","0.025","0.8","0","0","0.002","0.025","position","1.38","0.75","0"))++failures;
        ++checks;if(!job->AddDonnerJensenSkinBSSRDFMaterial("skin","0.025","0.8","0","0","0.002","0.025","1.4","1.38","0.75","0"))++failures;
    }
    if(job)job->release();
    for(auto* p:skin)p->release();
    varying->release();index->release();zero->release();scattering->release();
    std::cout << "DL-314 checks " << checks << " failures " << failures << '\n';
    return failures?1:0;
}

} // namespace Suite_SSSPositionPainterRejectionTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SSSHWSSCompanionTest") == 0) {
		++ran;
		std::printf("\n--- [SSSHWSSCompanionTest] ---\n");
		const int rc = Suite_SSSHWSSCompanionTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SSSHWSSCompanionTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SSSBoundaryFurnaceTest") == 0) {
		++ran;
		std::printf("\n--- [SSSBoundaryFurnaceTest] ---\n");
		const int rc = Suite_SSSBoundaryFurnaceTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SSSBoundaryFurnaceTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SSSBoundarySpectralTest") == 0) {
		++ran;
		std::printf("\n--- [SSSBoundarySpectralTest] ---\n");
		const int rc = Suite_SSSBoundarySpectralTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SSSBoundarySpectralTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SSSPositionPainterRejectionTest") == 0) {
		++ran;
		std::printf("\n--- [SSSPositionPainterRejectionTest] ---\n");
		const int rc = Suite_SSSPositionPainterRejectionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SSSPositionPainterRejectionTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SSSBoundarySuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
