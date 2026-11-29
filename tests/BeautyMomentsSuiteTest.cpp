//////////////////////////////////////////////////////////////////////
//
//  BeautyMomentsSuiteTest.cpp
//  Consolidated BeautyMoments accumulation and rasterizer tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Rendering/PixelBasedPelRasterizer.h"
#include "../src/Library/Rendering/PixelBasedSpectralIntegratingRasterizer.h"
#include "../src/Library/Rendering/ProgressiveFilm.h"
#include "../src/Library/Cameras/PinholeCamera.h"
#include "../src/Library/Managers/CameraManager.h"
#include "../src/Library/Scene.h"
#include "../src/Library/RISE_API.h"
#include <limits>
#include "../src/Library/Rendering/BeautyMoments.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "BeautyMomentOracles.h"
#include <cmath>

// ============================================================================
//  Sub-suite: BeautyMomentsRasterizerTest (from BeautyMomentsRasterizerTest.cpp)
// ============================================================================
namespace Suite_BeautyMomentsRasterizerTest {
// Calls the real IntegratePixel seam directly with controlled camera/caster
// trials. No image render, scene parser, worker pool, or file output.

using namespace RISE;
using namespace RISE::Implementation;
namespace {
unsigned int passed=0,failed=0;
void Check(bool ok,const char* message) {
    std::printf("%s: beauty-producer %s\n",ok?"PASS":"FAIL",message);
    if(ok) ++passed; else ++failed;
}
class ControlledCamera final : public PinholeCamera {
public:
    bool reject=false;
    ControlledCamera():CameraCommon(Point3(0,0,1),Point3(0,0,0),Vector3(0,1,0),1,0,0,0,Vector3(0,0,0),Vector2(0,0)),PinholeCamera(Point3(0,0,1),Point3(0,0,0),Vector3(0,1,0),1,1,1,1,0,0,0,Vector3(0,0,0),Vector2(0,0)){}
    bool GenerateRay(const RuntimeContext& rc,Ray& ray,const Point2& point) const override {
        return !reject && PinholeCamera::GenerateRay(rc,ray,point);
    }
};
class ControlledCaster final : public IRayCaster,public Reference {
    const IScene* scene;
public:
    bool hit=true;
    double luminance=1+0x1p-51;
    explicit ControlledCaster(const IScene* value):scene(value){}
    bool CastRay(const RuntimeContext&,const RasterizerState&,const Ray&,RISEPel&,
        const RAY_STATE&,Scalar*,const IRadianceMap*) const override {return false;}
    bool CastRayNM(const RuntimeContext&,const RasterizerState&,const Ray&,Scalar&,
        const RAY_STATE&,Scalar,Scalar*,const IRadianceMap*) const override {return false;}
    bool CastRay(const RuntimeContext&,const RasterizerState&,const Ray&,RISEPel& color,
        const RAY_STATE&,Scalar*,const IRadianceMap*,const IORStack&) const override {
        color=RISEPel(luminance);return hit;
    }
    bool CastRayNM(const RuntimeContext&,const RasterizerState&,const Ray&,Scalar& value,
        const RAY_STATE&,Scalar,Scalar*,const IRadianceMap*,const IORStack&) const override {
        value=luminance;return hit;
    }
    bool CastShadowRay(const Ray&,Scalar) const override {return false;}
    bool CastOcclusionRay(const Ray&,Scalar) const override {return false;}
    void AttachScene(const IScene*) override {}
    const IScene* GetAttachedScene() const override {return scene;}
    void SetLuminaireSampling(ISampling2D*) override {}
    const ILuminaryManager* GetLuminaries() const override {return nullptr;}
    const LightSampler* GetLightSampler() const override {return nullptr;}
    void SetRISCandidates(unsigned int) override {}
    void SetLightSampleRRThreshold(Scalar) override {}
    void SetUseLightBVH(bool) override {}
    bool IsRadianceMapVisibleAsBackground() const override {return false;}
};
class PelProbe final : public PixelBasedPelRasterizer {
public:
    PelProbe(IRayCaster* caster,const AdaptiveSamplingConfig& config):Rasterizer(nullptr),
        PixelBasedRasterizerHelper(caster,nullptr),PixelBasedPelRasterizer(caster,PathGuidingConfig(),config,StabilityConfig(),false){}
    using PixelBasedPelRasterizer::IntegratePixel;
};
class SpectralProbe final : public PixelBasedSpectralIntegratingRasterizer {
public:
    explicit SpectralProbe(IRayCaster* caster):Rasterizer(nullptr),PixelBasedRasterizerHelper(caster,nullptr),
        PixelBasedSpectralIntegratingRasterizer(caster,400,700,1,1,StabilityConfig(),false,false){}
    using PixelBasedSpectralIntegratingRasterizer::IntegratePixel;
};
}
int Run() {
    auto* scene=new Scene;
    auto* manager=new CameraManager;
    scene->SetCameraManager(manager);manager->release();
    auto* camera=new ControlledCamera;
    Check(scene->AddCamera("controlled",camera) && scene->SetActiveCamera("controlled"),"camera seam setup");
    auto* caster=new ControlledCaster(scene);
    ISampling2D* sampling=nullptr;IPixelFilter* filter=nullptr;
    Check(RISE_API_CreateUniformSampling2D(&sampling,1,1) && RISE_API_CreateBoxPixelFilter(&filter,1,1),"sampling seam setup");
    if(!sampling || !filter) {caster->release();camera->release();scene->release();return 1;}
    sampling->SetNumSamples(1);
    RandomNumberGenerator random;
    RuntimeContext rc(random,RuntimeContext::PASS_NORMAL,false);
    ProgressiveFilm film(1,1);
    rc.pProgressiveFilm=&film;rc.totalProgressiveSPP=128;
    AdaptiveSamplingConfig config;config.maxSamples=128;config.threshold=1e-30;
    auto* pel=new PelProbe(caster,config);pel->SubSampleRays(sampling,filter);
    RISEColor color;
    caster->luminance=1+0x1p-52;
    pel->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(color.base.r==caster->luminance && color.base.g==caster->luminance && color.base.b==caster->luminance,
        "moment correction leaves actual Pel sample color unchanged");
    caster->luminance=1+0x1p-51;
    pel->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(film.Get(0,0).beautyMoments.count==2 && film.Get(0,0).beautyMoments.m2==0x1p-105 &&
        film.Get(0,0).beautyMoments.meanCorrection==-0x1p-53,
        "actual Pel producer preserves adjacent-float positive variance");
    film.Clear();caster->hit=false;
    pel->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(film.Get(0,0).beautyMoments.count==1 && film.Get(0,0).beautyMoments.mean==0,
        "actual Pel miss contributes a zero trial");
    film.Clear();camera->reject=true;
    for(unsigned int i=0;i<64;++i) pel->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(film.Get(0,0).beautyMoments.count==64 && film.Get(0,0).converged,
        "actual Pel camera rejection zeros survive passes and black convergence minimum");
    film.Clear();film.Get(0,0).beautyMoments.valid=false;
    for(unsigned int i=0;i<65;++i) pel->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(!film.Get(0,0).converged && film.Get(0,0).sampleIndex==65,
        "actual Pel sticky invalid variance cannot terminate black early");
    pel->release();
    film.Clear();config.maxSamples=0;
    pel=new PelProbe(caster,config);pel->SubSampleRays(sampling,filter);
    for(unsigned int i=0;i<65;++i) pel->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(film.Get(0,0).beautyMoments.count==0 && !film.Get(0,0).converged && film.Get(0,0).sampleIndex==65,
        "actual nonadaptive progressive Pel preserves fixed sample budget gating");
    pel->release();
    auto* spectral=new SpectralProbe(caster);spectral->SubSampleRays(sampling,filter);
    film.Clear();camera->reject=false;
    spectral->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(film.Get(0,0).beautyMoments.count==1 && film.Get(0,0).beautyMoments.mean==0,
        "actual legacy spectral miss contributes a zero trial");
    film.Clear();camera->reject=true;
    for(unsigned int i=0;i<64;++i) spectral->IntegratePixel(rc,0,0,1,*scene,color,false,0,0);
    Check(film.Get(0,0).beautyMoments.count==64 && film.Get(0,0).converged,
        "actual legacy spectral retains progressive-only moment and convergence policy");
    spectral->release();sampling->release();filter->release();caster->release();camera->release();scene->release();
    std::printf("%u passed, %u failed\n",passed,failed);
    return failed?1:0;
}

} // namespace Suite_BeautyMomentsRasterizerTest

// ============================================================================
//  Sub-suite: BeautyMomentsTest (from BeautyMomentsTest.cpp)
// ============================================================================
namespace Suite_BeautyMomentsTest {
// Deterministic beauty moment contracts; no scene/image renders.

using namespace RISE::Implementation;
namespace {
unsigned int passed = 0, failed = 0;
void Check(bool ok, const char* message)
{
    std::printf("%s: beauty-moments %s\n",ok ? "PASS" : "FAIL",message);
    if(ok) ++passed; else ++failed;
}
bool Close(double actual, double expected, double relative = 2e-14)
{
    return std::isfinite(actual) && std::fabs(actual-expected) <= std::fabs(expected)*relative;
}
bool Same(const BeautyMoments& a, const BeautyMoments& b)
{
    return a.mean == b.mean && a.meanCorrection == b.meanCorrection &&
        a.m2 == b.m2 && a.m2Correction == b.m2Correction && a.count == b.count && a.valid == b.valid;
}
void Adjacent()
{
    const double u = 0x1p-52;
    BeautyMoments m;
    m.Add(1+u); m.Add(1+2*u);
    double error = 0;
    Check(m.valid && m.count == 2 && m.m2 == 0x1p-105 &&
        m.mean == 1+2*u && m.meanCorrection == -0x1p-53,
        "adjacent finite samples retain exact positive M2 and half-ULP mean");
    Check(m.StandardError(error) && error == 0x1p-53,
        "adjacent finite samples retain nonzero standard error");
}
void ExactOracles()
{
    for(const auto& expected : beautyOracles) {
        BeautyMoments m;
        // n identical ones have exactly this state without spending billions
        // of test iterations. Inputs and oracle use exact sum/squared sums.
        m.mean = 1; m.count = expected.n;
        for(unsigned int i=0;i<expected.k;++i) m.Add(expected.x);
        double error = 0;
        Check(m.valid && m.count == expected.n+expected.k && m.mean == expected.mean &&
            Close(m.meanCorrection,expected.meanLow,1e-11) && Close(m.m2,expected.m2) &&
            m.StandardError(error) && Close(error,expected.se),
            "100k sub-ULP updates and near-uint32 count match exact independent moments");
    }
}
void SignedAndZeros()
{
    BeautyMoments exactSigned;
    exactSigned.Add(2); exactSigned.Add(-2);
    Check(exactSigned.valid && exactSigned.mean == 0 && exactSigned.meanCorrection == 0 && exactSigned.m2 == 8,
        "exact signed cancellation permits zero mean with positive M2");
    BeautyMoments signedMean;
    for(unsigned int i=0;i<64;++i) signedMean.Add(i%2 ? -2.0 : 2.0);
    double error = 0;
    Check(signedMean.valid && std::fabs(signedMean.mean+signedMean.meanCorrection) < 1e-12 && signedMean.m2 == 256 &&
        signedMean.StandardError(error) && Close(error,2.0/std::sqrt(63.0)) &&
        !signedMean.IsConverged(0.01,1e-12),
        "signed mean zero retains positive variance and cannot use black shortcut");
    BeautyMoments zeros;
    for(unsigned int i=0;i<63;++i) zeros.Add(0);
    Check(zeros.valid && !zeros.IsConverged(0.01,1e-12),"zero trials count and preserve 64-trial black minimum");
    zeros.Add(-0.0);
    Check(zeros.count == 64 && zeros.IsConverged(0.01,1e-12),"zero trials allow original black convergence policy");
    BeautyMoments misses;
    misses.Add(2); misses.Add(0);
    Check(misses.count == 2 && misses.mean == 1 && misses.m2 == 2,
        "misses and camera rejection zeros remain real trials");
    BeautyMoments negative;
    for(unsigned int i=0;i<32;++i) negative.Add(-3);
    Check(negative.valid && negative.IsConverged(0.01,1e-12),"finite negative constant luminance remains supported");
}
void RangeAndPolicy()
{
    BeautyMoments huge;
    huge.Add(std::numeric_limits<double>::max()); huge.Add(std::numeric_limits<double>::max());
    Check(huge.valid && huge.mean == std::numeric_limits<double>::max() && huge.m2 == 0,
        "first and repeated DBL_MAX observation do not square absolute luminance");
    huge.Add(-std::numeric_limits<double>::max());
    Check(!huge.valid && !huge.IsConverged(1,1e-12),"unrepresentable signed range disables convergence");
    BeautyMoments tiny;
    for(unsigned int i=0;i<64;++i) tiny.Add(0);
    tiny.Add(std::numeric_limits<double>::denorm_min());
    Check(!tiny.valid && !tiny.IsConverged(1,1e-12),"positive M2 range underflow blocks black heuristic");
    const BeautyMoments invalid = tiny;
    tiny.Add(0);
    Check(Same(tiny,invalid),"range failure remains sticky across later trials");
    BeautyMoments overflow;
    overflow.count = std::numeric_limits<unsigned int>::max();
    overflow.Add(0);
    Check(!overflow.valid && overflow.count == std::numeric_limits<unsigned int>::max(),"count guard disables convergence before uint32 wrap");
    BeautyMoments nonfinite;
    for(unsigned int i=0;i<64;++i) nonfinite.Add(0);
    nonfinite.Add(std::numeric_limits<double>::infinity());
    Check(!nonfinite.valid && !nonfinite.IsConverged(1,1e-12),"nonfinite luminance cannot drop a trial and converge black");
    BeautyMoments corrupt;
    corrupt.count = 64; corrupt.m2 = -1;
    Check(!corrupt.IsConverged(1,1e-12),"invalid negative M2 is validated before black shortcut");
    corrupt.m2 = std::numeric_limits<double>::infinity();
    Check(!corrupt.IsConverged(1,1e-12),"invalid infinite M2 is validated before black shortcut");
    BeautyMoments subnormal;
    subnormal.count = std::numeric_limits<unsigned int>::max();
    subnormal.m2 = std::numeric_limits<double>::denorm_min();
    double error = 0;
    Check(subnormal.StandardError(error) && error > 0 && std::isfinite(error),
        "square-root-before-division retains SE when sequential variance division underflows");
    BeautyMoments boundary;
    boundary.mean = 1; boundary.count = 32; boundary.m2 = 0.01;
    boundary.StandardError(error);
    const double threshold = error/(1-4.0/32);
    Check(!boundary.IsConverged(threshold*0.99,1e-12) && boundary.IsConverged(threshold*1.01,1e-12),
        "relative threshold and confidence factor retain original policy");
}
void Progressive()
{
    ProgressiveFilm film(1,1);
    BeautyMoments uninterrupted;
    for(unsigned int i=0;i<1001;++i) {
        const double x = i%3 ? 1+0x1p-52 : -2;
        uninterrupted.Add(x);
        BeautyMoments pass = film.Get(0,0).beautyMoments;
        pass.Add(x);
        film.Get(0,0).beautyMoments = pass;
    }
    Check(Same(uninterrupted,film.Get(0,0).beautyMoments),
        "progressive load/store preserves exact compensated state across 1001 passes");
    ProgressiveFilm copied = film;
    Check(Same(copied.Get(0,0).beautyMoments,uninterrupted),"progressive film copy carries both residuals and validity");
    film.Get(0,0).beautyMoments.valid = false;
    ProgressiveFilm invalid = film;
    Check(!invalid.Get(0,0).beautyMoments.valid,"progressive copy retains sticky invalid state");
    film.Get(0,0).colorSum = RISE::XYZPel(2,3,4);
    film.Get(0,0).sampleIndex = 99;
    film.Get(0,0).converged = true;
    film.Clear();
    Check(Same(film.Get(0,0).beautyMoments,BeautyMoments()) &&
        film.Get(0,0).sampleIndex == 0 && !film.Get(0,0).converged && film.Get(0,0).colorSum.Y == 0,
        "progressive clear resets corrections validity count and color state");
    std::printf("sizeof BeautyMoments=%zu ProgressivePixel=%zu\n",sizeof(BeautyMoments),sizeof(ProgressivePixel));
}
}
int Run()
{
    Adjacent(); ExactOracles(); SignedAndZeros(); RangeAndPolicy(); Progressive();
    std::printf("%u passed, %u failed\n",passed,failed);
    return failed ? 1 : 0;
}

} // namespace Suite_BeautyMomentsTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BeautyMomentsRasterizerTest") == 0) {
		++ran;
		std::printf("\n--- [BeautyMomentsRasterizerTest] ---\n");
		const int rc = Suite_BeautyMomentsRasterizerTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BeautyMomentsRasterizerTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BeautyMomentsTest") == 0) {
		++ran;
		std::printf("\n--- [BeautyMomentsTest] ---\n");
		const int rc = Suite_BeautyMomentsTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BeautyMomentsTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== BeautyMomentsSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
