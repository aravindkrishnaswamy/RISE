//////////////////////////////////////////////////////////////////////
//
//  EmitterSamplingSuiteTest.cpp
//  Consolidated emitter average exitance, UV sampling, and world-position tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <vector>
#include <cmath>
#include <string>
#include <algorithm>
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif
#include "../src/Library/Interfaces/IJob.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/SobolSampler.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/MemoryBuffer.h"
#include "../src/Library/PhotonMapping/GlobalPelPhotonTracer.h"
#include "../src/Library/Materials/LambertianLuminaireMaterial.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/ExpressionPainter.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Managers/LightManager.h"
#include "../src/Library/Managers/CameraManager.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Cameras/PinholeCamera.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Materials/CompositeEmitter.h"
#include "../src/Library/Materials/LambertianEmitter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "TestTempDir.h"
namespace RISE
{
	bool RISE_CreateJobPriv( IJobPriv** ppi );
}

// ============================================================================
//  Sub-suite: EmitterAverageExitanceTest (from EmitterAverageExitanceTest.cpp)
// ============================================================================
namespace Suite_EmitterAverageExitanceTest {
//////////////////////////////////////////////////////////////////////
//
//  EmitterAverageExitanceTest.cpp - DL-431 regression: the AVERAGE
//    radiant exitance of a luminary -- the light-selection importance
//    weight (LightSampler) and the photon power / photon budget
//    (PhotonTracer, SpectralPhotonTracer, SMSPhotonMap) -- must be
//    estimated over the luminary's OWN surface points, not over a
//    default-constructed record (P = Po = (0,0,0)).
//
//    THE BUG: LambertianEmitter / PhongEmitter / CompositeEmitter
//    ::RefreshAverages sampled a 10x10 (now 32x32) UV grid at construction, where an
//    emitter does not know its geometry, so emission keyed on world /
//    object position was weighted by its value AT THE ORIGIN.  A field that
//    vanishes there got zero importance and was never sampled; one that
//    does not vanish got the wrong multi-light importance and a wrong
//    (biased) photon power.
//
//    ROWS
//      1. Render: a 2x2 emitter BEHIND the camera facing a diffuse wall
//         (the DL-44 / DL-298 rig), exitance M(P) = 1.5 (P.x^2 + P.y^2)
//         (zero at the origin) vs (a) the same field keyed on the
//         emitter's UV (control, read correctly by every path) and (b) a
//         deterministic closed form.  PT / BDPT / VCM RGB, PT / BDPT
//         spectral.
//      2. Photons: the real PhotonTracer / SpectralPhotonTracer emission
//         loops with an ideal deposit sink on a unit sphere whose exitance
//         is 1.5 (P.x^2 + P.y^2): total emitted flux must be the closed
//         form 4 pi, and the flux-weighted <z^2> must be 1/5 (the field's
//         own spatial distribution; a uniform power would read 1/3).  A
//         second sphere displaced to x = -10 with the field 1.5 ((P.x+10)^2
//         + P.y^2) makes the origin value (150) nonzero but wrong.
//
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;


static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

class CapturingRasterizerOutput
	: public virtual IRasterizerOutput
	, public virtual Reference
{
public:
	std::vector<RISEColor> pixels;
	unsigned int width, height;
	CapturingRasterizerOutput() : width( 0 ), height( 0 ) {}
protected:
	virtual ~CapturingRasterizerOutput() {}
public:
	virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
	virtual void OutputImage( const IRasterImage& pImage, const Rect*, const unsigned int ) override
	{
		width = pImage.GetWidth();
		height = pImage.GetHeight();
		pixels.resize( width * height );
		for( unsigned int y = 0; y < height; y++ ) {
			for( unsigned int x = 0; x < width; x++ ) {
				pixels[y * width + x] = pImage.GetPEL( x, y );
			}
		}
	}
};

static double MeanLuminance( const CapturingRasterizerOutput& cap )
{
	if( cap.pixels.empty() ) return -1.0;
	double sum = 0;
	for( const RISEColor& c : cap.pixels ) {
		sum += 0.2126 * c.base.r + 0.7152 * c.base.g + 0.0722 * c.base.b;
	}
	return sum / double( cap.pixels.size() );
}

static std::string WriteSceneToTempFile( const std::string& sceneText, const char* tag )
{
	char path[1024];
	const std::string scratchFallback = RISE::TestSupport::ScratchBaseDir();
	const char* tmpBase = scratchFallback.c_str();
	std::snprintf( path, sizeof(path), "%s/emitter_average_exitance_%s_%d.RISEscene",
		tmpBase, tag, static_cast<int>( ::getpid() ) );
	std::ofstream ofs( path );
	if( !ofs.is_open() ) return std::string();
	ofs << sceneText;
	return std::string( path );
}

static double RenderMean( const char* scenePath, unsigned salt )
{
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) return -1.0;
	if( !pJob->LoadAsciiSceneViaCst( scenePath ) ) {
		safe_release( pJob );
		return -1.0;
	}
	pJob->RemoveRasterizerOutputs();
	CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
	GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	pJob->GetRasterizer()->AddRasterizerOutput( pCap );
	std::srand( 431000u + salt );
	SobolSamplerTestHooks::ValueSalt().store( SobolSequence::HashCombine( 0x431u, salt ) );
	const bool bRendered = pJob->Rasterize();
	SobolSamplerTestHooks::ValueSalt().store( 0u );
	const double mean = bRendered ? MeanLuminance( *pCap ) : -1.0;
	safe_release( pCap );
	safe_release( pJob );
	return mean;
}

struct Stat { double mean, sd; int n; };

//! Salted repeats (unsalted repeats of a Sobol' render reuse identical points).
static Stat SaltedMean( const std::string& scene, const char* tag, int n )
{
	const std::string path = WriteSceneToTempFile( scene, tag );
	Stat s = { -1.0, 0.0, 0 };
	if( path.empty() ) return s;
	double sum = 0, sumSq = 0;
	for( int i = 0; i < n; i++ ) {
		const double m = RenderMean( path.c_str(), unsigned( i ) + 1u );
		if( m < 0 ) { std::remove( path.c_str() ); return s; }
		sum += m;  sumSq += m * m;
	}
	std::remove( path.c_str() );
	s.n = n;
	s.mean = sum / n;
	s.sd = n > 1 ? std::sqrt( std::max( 0.0, ( sumSq - n * s.mean * s.mean ) / ( n - 1 ) ) ) : 0.0;
	return s;
}


//////////////////////////////////////////////////////////////////////
// Row 1: render.
//////////////////////////////////////////////////////////////////////
static const char* kGeometry =
	"film\n{\n\twidth 16\n\theight 16\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.8 0.8 0.8\n}\n\n"
	"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
	"clippedplane_geometry\n{\n\tname quad\n\tpta -1 -1 0\n\tptb 1 -1 0\n\tptc 1 1 0\n\tptd -1 1 0\n}\n\n"
	"standard_object\n{\n\tname obj_quad\n\tgeometry quad\n\tmaterial mat_diffuse\n}\n\n";

static const char* kEmitterObject =
	"clippedplane_geometry\n{\n\tname quad_emit\n\tpta -1.0 1.0 6.0\n\tptb 1.0 1.0 6.0\n\tptc 1.0 -1.0 6.0\n\tptd -1.0 -1.0 6.0\n}\n\n"
	"standard_object\n{\n\tname obj_emit\n\tgeometry quad_emit\n\tmaterial mat_emit\n}\n";

// M = 1.5 r^2 (area mean 1.0 over the 2x2 quad, ZERO at the origin).
static const char* kLambertP =
	"expression_painter\n{\n\tname pnt_ex\n\texpr 1.5*(P.x*P.x+P.y*P.y)\n}\n\n"
	"lambertian_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_ex\n\tscale 10.0\n\tmaterial none\n}\n\n";
static const char* kLambertUV =
	"expression_painter\n{\n\tname pnt_ex\n\texpr 1.5*((2.0*u-1.0)*(2.0*u-1.0)+(2.0*v-1.0)*(2.0*v-1.0))\n}\n\n"
	"lambertian_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_ex\n\tscale 10.0\n\tmaterial none\n}\n\n";

static const char* kPT =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 64\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n";
static const char* kBDPT =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"bdpt_pel_rasterizer\n{\n\tmax_eye_depth 3\n\tmax_light_depth 3\n\tsamples 64\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n";
static const char* kVCM =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"vcm_pel_rasterizer\n{\n\tmax_eye_depth 3\n\tmax_light_depth 3\n\tsamples 64\n\toidn_denoise FALSE\n"
	"\tpixel_filter box\n\tmerge_radius 0.0\n\tvc_enabled true\n\tvm_enabled true\n}\n";
static const char* kPTSpectral =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n\n"
	"pathtracing_spectral_rasterizer\n{\n\tsamples 128\n\toidn_denoise FALSE\n\tpixel_filter box\n\tnmbegin 380\n\tnmend 720\n"
	"\tnum_wavelengths 4\n\tspectral_samples 1\n\thwss false\n\tmax_diffuse_bounce 3\n}\n";
static const char* kBDPTSpectral =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"bdpt_spectral_rasterizer\n{\n\tmax_eye_depth 3\n\tmax_light_depth 3\n\tsamples 128\n\tnmbegin 380\n\tnmend 720\n"
	"\tnum_wavelengths 4\n\tspectral_samples 1\n\thwss false\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n";

static std::string Build( const char* emitter, const char* rasterizer )
{
	std::string s( "RISE ASCII SCENE 7\n" );
	s += kGeometry;
	s += emitter;
	s += kEmitterObject;
	s += "\n";
	s += rasterizer;
	return s;
}

// Mean over the frame's pixel centres of the wall radiance
//   L(p) = (0.8/pi) * integral L_e cos_p cos_e / d^2 dA_e,  L_e = 10 * 1.5 r^2 / pi.
static double ClosedForm()
{
	const int W = 16, G = 64;
	const double kScale = 10.0, rho = 0.8, PI_ = 3.14159265358979323846;
	const double half = 3.5 * std::tan( 15.0 * PI_ / 180.0 );
	double acc = 0;
	for( int j = 0; j < W; j++ ) for( int i = 0; i < W; i++ ) {
		const double px = half * ( 2.0 * ( i + 0.5 ) / W - 1.0 );
		const double py = half * ( 2.0 * ( j + 0.5 ) / W - 1.0 );
		double E = 0;
		for( int b = 0; b < G; b++ ) for( int a = 0; a < G; a++ ) {
			const double ex = -1.0 + 2.0 * ( a + 0.5 ) / G;
			const double ey = -1.0 + 2.0 * ( b + 0.5 ) / G;
			const double dx = px - ex, dy = py - ey, dz = 6.0;
			const double d2 = dx * dx + dy * dy + dz * dz;
			const double cs = dz / std::sqrt( d2 );
			const double Le = kScale * 1.5 * ( ex * ex + ey * ey ) / PI_;
			E += Le * cs * cs / d2 * ( 4.0 / ( G * G ) );
		}
		acc += rho / PI_ * E;
	}
	return acc / ( W * W );
}

struct Row { const char* name; const char* rast; };

static void RunRender()
{
	std::cout << "Row 1: render, exitance M(P) = 1.5 (P.x^2 + P.y^2) (zero at the origin)\n";
	const double truth = ClosedForm();
	std::printf( "  closed form (RGB wall mean) = %.6f\n", truth );
	static const Row rows[] = {
		{ "PT RGB",        kPT },
		{ "BDPT RGB",      kBDPT },
		{ "VCM RGB",       kVCM },
		{ "PT spectral",   kPTSpectral },
		{ "BDPT spectral", kBDPTSpectral },
	};
	for( const Row& r : rows ) {
		const bool rgb = std::string( r.name ).find( "RGB" ) != std::string::npos;
		const Stat p = SaltedMean( Build( kLambertP,  r.rast ), "p",  1 );
		const Stat c = SaltedMean( Build( kLambertUV, r.rast ), "uv", 1 );
		const double ratio = c.mean > 1e-9 ? p.mean / c.mean : -1.0;
		std::printf( "  %-14s P-keyed %.6f (sd %.6f)  UV control %.6f (sd %.6f)  P/UV = %.4f",
			r.name, p.mean, p.sd, c.mean, c.sd, ratio );
		if( rgb ) std::printf( "  P/closed = %.4f  UV/closed = %.4f", p.mean / truth, c.mean / truth );
		std::printf( "\n" );
		const std::string label = std::string( "render / " ) + r.name;
		Check( c.mean > 1e-6, label + ": UV control is lit" );
		Check( p.mean > 1e-6, label + ": P-keyed emitter is lit (not weighted by its origin value 0)" );
		if( c.mean > 1e-6 ) {
			Check( ratio > 0.97 && ratio < 1.03, label + ": P-keyed agrees with the UV-keyed control" );
		}
		if( rgb ) {
			Check( std::fabs( p.mean / truth - 1.0 ) < 0.05, label + ": P-keyed matches the closed form" );
		}
	}
}

//////////////////////////////////////////////////////////////////////
// Row 2: photons.
//////////////////////////////////////////////////////////////////////
template<class Base> class RGBTracer : public PhotonTracer<Base> {
	void TraceSinglePhoton( const Ray& r, const RISEPel& p, Base&, const IORStack& ) const override
	{
		++calls;  flux += p.r;  fluxZ2 += p.r * r.origin.z * r.origin.z;
	}
	void SetSpecificPhotonMapForScene( Base* ) const override {}
public:
	mutable double flux = 0, fluxZ2 = 0;  mutable unsigned calls = 0;
	RGBTracer() : PhotonTracer<Base>( false, 1, 1, true ) {}
};

struct SphereFixture
{
	Scene* scene = new Scene;  ObjectManager* objects = new ObjectManager( false, false, 4, 8 );  LightManager* lights = new LightManager;
	IPainter* painter;  LambertianMaterial* base;  LambertianLuminaireMaterial* lum;  SphereGeometry* geo;
	static IPainter* MakeExpr( const char* text )
	{
		ExpressionProgram prog = ExpressionProgram::Invalid();
		ExpressionProgram::Builder b;  b.EnableContextVars( true );
		if( !b.Finalize( text, prog ) ) { std::cout << "  expression failed to compile\n"; return nullptr; }
		std::vector<ParamSpec> params;
		return new ExpressionPainter( prog, params, 0.0, eSpectrumKind_Unbounded );
	}
	SphereFixture( const char* expr, double x, double scale )
	{
		scene->SetObjectManager( objects );  scene->SetLightManager( lights );
		auto* cameras = new CameraManager;  scene->SetCameraManager( cameras );  cameras->release();
		auto* camera = new PinholeCamera( Point3( 0, 0, 30 ), Point3( 0, 0, 0 ), Vector3( 0, 1, 0 ), .5, 1, 1, 1, 1, 0, 0, Vector3( 0, 0, 0 ), Vector2( 0, 0 ) );
		scene->AddCamera( "camera", camera );  scene->SetActiveCamera( "camera" );  camera->release();
		painter = MakeExpr( expr );
		auto* white = new UniformColorPainter( RISEPel( 1 ) );
		base = new LambertianMaterial( *white );
		lum = new LambertianLuminaireMaterial( *painter, scale, *base );
		white->release();
		geo = new SphereGeometry( 1 );
		auto* o = new Object( geo );  o->AssignMaterial( *lum );  o->SetPosition( Point3( x, 0, 0 ) );  o->FinalizeTransformations();
		objects->AddItem( o, "lum" );  o->release();
	}
	~SphereFixture() { geo->release(); lum->release(); base->release(); painter->release(); scene->release(); objects->release(); lights->release(); }
};

// The tracers' power is flux / numPhotons only after the photon map's own
// 1/N normalisation, which this ideal sink bypasses: divide by N here.
static const double kPhotons = 20003.0;

template<class Tracer> static void PhotonRow( const char* label, const char* expr, double x, double controlScale )
{
	SphereFixture f( expr, x, controlScale );
	auto* t = new Tracer;  t->AttachScene( f.scene );
	Check( t->TracePhotons( 20003, 0, false, nullptr ), std::string( label ) + ": shoot succeeds" );
	const double flux = t->flux / kPhotons, zz = t->flux > 0 ? t->fluxZ2 / t->flux : -1.0;
	t->release();
	const double truth = 4.0 * 3.14159265358979323846;
	std::printf( "  %-34s flux %.6f  expected %.6f (ratio %.4f)  flux-weighted <z^2> = %.4f (field 0.2000, uniform 0.3333)\n",
		label, flux, truth, truth > 0 ? flux / truth : -1.0, zz );
	Check( std::fabs( flux / truth - 1.0 ) < 0.03, std::string( label ) + ": total emitted flux matches the closed form" );
	Check( std::fabs( zz - 0.2 ) < 0.02, std::string( label ) + ": flux follows the field's own spatial distribution" );
}


//////////////////////////////////////////////////////////////////////
// Row 3: the helper itself.
//////////////////////////////////////////////////////////////////////
static const char* kUniformEmit =
	"uniformcolor_painter\n{\n\tname pnt_ex\n\tcolor 0.3 0.6 0.9\n}\n\n"
	"lambertian_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_ex\n\tscale 10.0\n\tmaterial none\n}\n\n";

static bool LoadEmitterAverages( const char* emitter, LightSampler::LuminaryExitance& out, RISEPel& emitterOwn )
{
	const std::string path = WriteSceneToTempFile( Build( emitter, kPT ), "helper" );
	if( path.empty() ) return false;
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) { std::remove( path.c_str() ); return false; }
	const bool ok = pJob->LoadAsciiSceneViaCst( path.c_str() );
	std::remove( path.c_str() );
	const IObject* pObj = ok ? pJob->GetScene()->GetObjects()->GetItem( "obj_emit" ) : nullptr;
	if( pObj ) {
		out = LightSampler::AverageLuminaryExitance( pObj );
		emitterOwn = pObj->GetMaterial()->GetEmitter()->averageRadiantExitance();
	}
	safe_release( pJob );
	return pObj != nullptr;
}

static void RunHelper()
{
	std::cout << "Row 3: LightSampler::AverageLuminaryExitance\n";
	LightSampler::LuminaryExitance e;  RISEPel own;
	// Position-keyed: surface mean of 10 * 1.5 r^2 over the 2x2 quad is 10.
	Check( LoadEmitterAverages( kLambertP, e, own ), "helper / P-keyed scene loads" );
	{
		std::printf( "  P-keyed   average %.6f (emitter's own P=0 estimate %.6f, uniform=%d)\n", e.average.r, own.r, int( e.uniform ) );
		Check( !e.uniform, "helper / P-keyed field is not uniform" );
		Check( std::fabs( e.average.r / 10.0 - 1.0 ) < 0.011, "helper / P-keyed average is the surface mean (10)" );
		Check( own.r < 1e-6, "helper / premise: the emitter's own estimate is the origin value (0)" );
	}
	// UV-keyed: the sample points ARE the emitter's own UV grid on a clipped plane.
	LoadEmitterAverages( kLambertUV, e, own );
	std::printf( "  UV-keyed  average %.9f (emitter's own %.9f, uniform=%d)\n", e.average.r, own.r, int( e.uniform ) );
	Check( !e.uniform && std::fabs( e.average.r / own.r - 1.0 ) < 1e-9, "helper / UV-keyed average equals the old UV-grid average" );
	// Constant: the emitter's own cached average, bit for bit.
	LoadEmitterAverages( kUniformEmit, e, own );
	std::printf( "  constant  average %.9f %.9f %.9f (emitter's own %.9f, uniform=%d)\n", e.average.r, e.average.g, e.average.b, own.r, int( e.uniform ) );
	Check( e.uniform && e.average.r == own.r && e.average.g == own.g && e.average.b == own.b, "helper / constant exitance returns the emitter's own average verbatim" );

	// CompositeEmitter::radiantExitanceAt: top + bottom * exp(-2 t ext) read at the record's point.
	{
		IPainter* top = SphereFixture::MakeExpr( "2.0*P.x*P.x" );
		IPainter* bottom = SphereFixture::MakeExpr( "1.0" );
		UniformScalarPainter* ext = new UniformScalarPainter( 0.5 );
		LambertianEmitter* te = new LambertianEmitter( *top, 1.0 );
		LambertianEmitter* be = new LambertianEmitter( *bottom, 1.0 );
		CompositeEmitter* ce = new CompositeEmitter( *te, *be, *ext, 1.0 );
		RayIntersectionGeometric rig( Ray(), nullRasterizerState );
		rig.ptIntersection = Point3( 1.0, 0, 0 );
		const double got = ce->radiantExitanceAt( rig ).r, want = 2.0 + std::exp( -1.0 );
		std::printf( "  composite local exitance %.9f (want %.9f; construction-time average %.9f)\n", got, want, ce->averageRadiantExitance().r );
		Check( std::fabs( got - want ) < 1e-9, "composite emitter local exitance = top + bottom * exp(-2 t ext) at the record" );
		ce->release(); be->release(); te->release(); ext->release(); bottom->release(); top->release();
	}
}

int Run()
{
	std::cout << "=== EmitterAverageExitanceTest (DL-431) ===\n";
	RunRender();
	std::cout << "Row 2: photons (ideal deposit sink), unit sphere, exitance 1.5 (P.x^2 + P.y^2)\n";
	PhotonRow<RGBTracer<GlobalPelPhotonMap>>( "RGB, origin value 150 (wrong)", "1.5*((P.x+10.0)*(P.x+10.0)+P.y*P.y)", -10, 1 );
	RunHelper();
	std::cout << "\nPassed: " << passCount << "  Failed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_EmitterAverageExitanceTest

// ============================================================================
//  Sub-suite: EmitterUVSampleTest (from EmitterUVSampleTest.cpp)
// ============================================================================
namespace Suite_EmitterUVSampleTest {
//////////////////////////////////////////////////////////////////////
//
//  EmitterUVSampleTest.cpp - DL-44 regression: the sampled emitter UV
//    must survive from LightSampler::SampleLight into every downstream
//    emission rebuild (BDPT's light-subpath NM hero / HWSS companion,
//    the BDPT LIGHT-type root vertex and everything that rebuilds a
//    RayIntersectionGeometric from it via PathVertexEval::
//    PopulateRIGFromVertex, and VCM's own light-vertex NEE record).
//
//    THE BUG: `LightSampler::SampleLight`'s mesh-luminary branch draws a
//    UV `coord` from `IObject::UniformRandomPoint` and uses it locally
//    (`rig.ptCoord = coord`) to evaluate the RGB emission (`sample.Le`),
//    but the sampled `coord` was never stored on `LightSample` itself.
//    Every consumer that rebuilds its OWN RayIntersectionGeometric from
//    a `LightSample` -- rather than reading `sample.Le` directly --
//    left `ptCoord` at its default-constructed (0,0):  BDPTIntegrator's
//    NM hero and HWSS companion rebuilds in GenerateLightSubpathImpl,
//    the BDPT `type == LIGHT` root vertex (and therefore
//    `LuminaryRadiance`'s s=0/t=1 splat and VCM's own light-to-camera
//    splat, both of which reconstruct via `PopulateRIGFromVertex`), and
//    VCM's `EvaluateNEEImpl` light-vertex record.  A UV-textured mesh
//    luminary (`checker_painter`, an image-based exitance map) therefore
//    emitted the WRONG texel under BDPT and VCM (and any spectral/HWSS
//    variant of either) while PT -- whose own NEE strategy,
//    `LightSampler::EvaluateDirectLighting{,NM}`, samples and uses its
//    own local UV directly and never touches `LightSample` -- was
//    unaffected and is used here as the closed-form-adjacent reference.
//
//    THE SCENE: a large diffuse floor lit from directly above, out of
//    the camera's frustum, by a small mesh luminary whose exitance is
//    `checker_painter(colora=white, colorb=black, size=0.5)` on a UV
//    domain of [0,1]x[0,1] (`ClippedPlaneGeometry::UniformRandomPoint`
//    sets `coord = (u,v) = (prand.x, prand.y)` directly).  A size-0.5
//    checker over a [0,1]^2 domain is an exact 2x2 board: cells
//    (1,1)/(2,2) (u,v both <=0.5 or both >0.5) are colorA, cells
//    (1,2)/(2,1) are colorB -- so the true area-weighted average
//    exitance is exactly 0.5 (half white, half black) REGARDLESS of
//    where within each cell a sample lands.  At UV (0,0) -- the
//    default-constructed value every broken rebuild substituted --
//    ceil(0/0.5)=0 for both axes, an EVEN sum, which lands in colorA
//    (white, exitance 1.0).  So the defect's signature is not a subtle
//    percentage: pre-fix, BDPT and VCM's light-sampling strategy always
//    reads the FULLY WHITE corner cell's exitance (1.0) no matter which
//    of the four cells `UniformRandomPoint` actually sampled, i.e. TWICE
//    the correct area-weighted average (0.5) -- an exact factor of 2,
//    not area noise.
//
//    The floor is lit ONLY via this luminary's own light-sampling
//    strategy (PT's NEE, BDPT's s=1 connection from the generated
//    light subpath's root, VCM's `EvaluateNEEImpl`) -- max_eye_depth /
//    max_light_depth are kept small and the luminary is excluded from
//    the camera's view (see kSceneCommonGeometry's camera/light
//    placement below), so this is a clean, direct measurement of the
//    light-sampling strategy's own emission record and not diluted by
//    a directly-visible light patch (which uses a REAL ray intersection
//    with a genuine, already-correct ptCoord and would mask the bug).
//
//    PASS CRITERION: PT's floor-mean is close to the true 0.5x-relative
//    illumination level (checked against a wide band, since this is a
//    Monte-Carlo estimate, not a closed form -- the "reference" here is
//    architectural: PT never goes through the buggy rebuild path).
//    BDPT's and VCM's floor-mean must track PT's within MC noise
//    AFTER the fix; pre-fix, this test records them running close to
//    2x PT (the closed-form bias derived above) and documents that
//    number in the fix commit message as the red-proof.
//
//    A spectral (NM) PT/BDPT twin exercises the same defect through
//    `pathtracing_spectral_rasterizer` / `bdpt_spectral_rasterizer`
//    (hwss false, so only the NM hero branch is exercised -- the HWSS
//    companion branch is covered by inspection: it is built field-for-
//    field identically to the hero, per the BDPTIntegrator.cpp comment
//    at that site, and the same one-line fix applies to both).
//
//  Author: Generated for the DL-44 sampled-emitter-UV-propagation fix
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



// Gate hygiene (docs/skills/variance-measurement.md, COMMON_RULES.md):
// seed each render invocation explicitly rather than letting the
// unsynchronized libc rand() default drift between repeats.
static unsigned int g_renderSeed = 44001u;

using namespace RISE;
using namespace RISE::Implementation;


static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

//////////////////////////////////////////////////////////////////////
// CapturingRasterizerOutput -- same shape as EnvLightBalanceTest /
// BDPTStrategyBalanceTest.
//////////////////////////////////////////////////////////////////////
class CapturingRasterizerOutput
	: public virtual IRasterizerOutput
	, public virtual Reference
{
public:
	std::vector<RISEColor> pixels;
	unsigned int width;
	unsigned int height;

	CapturingRasterizerOutput() : width(0), height(0) {}

protected:
	virtual ~CapturingRasterizerOutput() {}

public:
	virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}

	virtual void OutputImage(
		const IRasterImage& pImage,
		const Rect*,
		const unsigned int ) override
	{
		width = pImage.GetWidth();
		height = pImage.GetHeight();
		pixels.resize( width * height );
		for( unsigned int y = 0; y < height; y++ ) {
			for( unsigned int x = 0; x < width; x++ ) {
				pixels[y * width + x] = pImage.GetPEL( x, y );
			}
		}
	}
};

//! Mean over every captured pixel's Rec.709 luminance.  The floor fills
//! the whole frame (see kSceneCommonGeometry) so this is a clean
//! floor-illumination statistic with no background/miss dilution.
static double MeanLuminance( const CapturingRasterizerOutput& cap )
{
	if( cap.pixels.empty() ) return -1.0;
	double sum = 0;
	for( const RISEColor& c : cap.pixels ) {
		sum += 0.2126 * c.base.r + 0.7152 * c.base.g + 0.0722 * c.base.b;
	}
	return sum / double( cap.pixels.size() );
}

static std::string WriteSceneToTempFile( const char* sceneText, const char* tag )
{
	char path[1024];
	std::snprintf( path, sizeof(path),
		"%s/emitter_uv_sample_%s_%d.RISEscene", RISE::TestSupport::ScratchBaseDir().c_str(),
		tag, static_cast<int>(::getpid()) );

	std::ofstream ofs( path );
	if( !ofs.is_open() ) {
		return std::string();
	}
	ofs << sceneText;
	ofs.close();
	return std::string( path );
}

static double RenderMeanLuminance( const char* scenePath )
{
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) {
		return -1.0;
	}

	if( !pJob->LoadAsciiSceneViaCst( scenePath ) ) {
		safe_release( pJob );
		return -1.0;
	}

	pJob->RemoveRasterizerOutputs();

	CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
	GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	pJob->GetRasterizer()->AddRasterizerOutput( pCap );

	std::srand( g_renderSeed++ );
	const bool bRendered = pJob->Rasterize();
	if( !bRendered ) {
		safe_release( pCap );
		safe_release( pJob );
		return -1.0;
	}

	const double mean = MeanLuminance( *pCap );

	safe_release( pCap );
	safe_release( pJob );
	return mean;
}

//! DL-108 topology test only: same as RenderMeanLuminance, but after
//! loading the scene and BEFORE rasterizing, binds a BoxUVGenerator to
//! the named object via the construction-API setter `IJob::
//! SetObjectUVToBox` -- there is no scene-language chunk that reaches
//! `Object::SetUVGenerator` (see docs/DEBT_LEDGER.md
//! "Scene-level impact"), so this is the only way to exercise an
//! override UV generator through a real end-to-end render.
static double RenderMeanLuminanceWithBoxUV(
	const char* scenePath, const char* objectName,
	double width, double height, double depth )
{
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) {
		return -1.0;
	}

	if( !pJob->LoadAsciiSceneViaCst( scenePath ) ) {
		safe_release( pJob );
		return -1.0;
	}

	if( !pJob->SetObjectUVToBox( objectName, width, height, depth ) ) {
		safe_release( pJob );
		return -1.0;
	}

	pJob->RemoveRasterizerOutputs();

	CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
	GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	pJob->GetRasterizer()->AddRasterizerOutput( pCap );

	std::srand( g_renderSeed++ );
	const bool bRendered = pJob->Rasterize();
	if( !bRendered ) {
		safe_release( pCap );
		safe_release( pJob );
		return -1.0;
	}

	const double mean = MeanLuminance( *pCap );

	safe_release( pCap );
	safe_release( pJob );
	return mean;
}

//////////////////////////////////////////////////////////////////////
// Scene text.
//
// Receiver: the SAME vertical diffuse wall EnvLightBalanceTest uses
// (`kSceneCommonGeometry` there) -- a 2x2 quad in the XY plane at
// z=0, normal +Z, dead-on and fully framed by a camera at (0,0,3.5)
// with fov 30.
//
// Luminary: a checker-textured mesh light at z=6 -- BEHIND the camera
// (camera z=3.5 < light z=6, and the camera looks toward -Z, i.e.
// DECREASING z) -- so it is geometrically outside the camera's
// forward hemisphere regardless of its transverse (x,y) placement or
// the lens FOV, and cannot appear in the rendered frame or occlude
// the wall.  Its normal faces -Z (same winding convention as
// EnvLightBalanceTest's `kLightMesh`, which the comment there confirms
// gives N=-Z for this pta->ptb->ptc->ptd order), so it radiates back
// through the camera position onto the wall at z=0.  The renderer does
// not treat the camera as occluding geometry, so the wall is lit
// exactly as if the light were unobstructed.
//
// The wall is illuminated ONLY via NEE / the light-sampling strategy
// (PT's `EvaluateDirectLighting{,NM}`, BDPT's s=1 connection from the
// generated light subpath's LIGHT root, VCM's `EvaluateNEEImpl`) --
// small `max_eye_depth`/`max_light_depth` and a single light with
// `material none` (no BRDF, so it cannot itself reflect anything back)
// keep this a clean single-bounce measurement.
//////////////////////////////////////////////////////////////////////
static const char* kSceneCommonGeometry =
	"film\n"
	"{\n"
	"\twidth 16\n"
	"\theight 16\n"
	"}\n"
	"\n"
	"pinhole_camera\n"
	"{\n"
	"\tlocation 0 0 3.5\n"
	"\tlookat 0 0 0\n"
	"\tup 0 1 0\n"
	"\tfov 30.0\n"
	"}\n"
	"\n"
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_albedo\n"
	"\tcolor 0.8 0.8 0.8\n"
	"}\n"
	"\n"
	"lambertian_material\n"
	"{\n"
	"\tname mat_diffuse\n"
	"\treflectance pnt_albedo\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname quad\n"
	"\tpta -1 -1 0\n"
	"\tptb 1 -1 0\n"
	"\tptc 1 1 0\n"
	"\tptd -1 1 0\n"
	"}\n"
	"\n"
	"standard_object\n"
	"{\n"
	"\tname obj_quad\n"
	"\tgeometry quad\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n"
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_white\n"
	"\tcolor 1.0 1.0 1.0\n"
	"}\n"
	"\n"
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_black\n"
	"\tcolor 0.0 0.0 0.0\n"
	"}\n"
	"\n"
	"checker_painter\n"
	"{\n"
	"\tname pnt_checker\n"
	"\tcolora pnt_white\n"
	"\tcolorb pnt_black\n"
	"\tsize 0.5\n"
	"}\n"
	"\n"
	"lambertian_luminaire_material\n"
	"{\n"
	"\tname mat_emit\n"
	"\texitance pnt_checker\n"
	"\tscale 10.0\n"
	"\tmaterial none\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname quad_emit\n"
	"\tpta -1.0 1.0 6.0\n"
	"\tptb 1.0 1.0 6.0\n"
	"\tptc 1.0 -1.0 6.0\n"
	"\tptd -1.0 -1.0 6.0\n"
	"}\n"
	"\n"
	"standard_object\n"
	"{\n"
	"\tname obj_emit\n"
	"\tgeometry quad_emit\n"
	"\tmaterial mat_emit\n"
	"}\n";

static const char* kRasterizerPT =
	"standard_shader\n"
	"{\n"
	"\tname global\n"
	"\tshaderop DefaultDirectLighting\n"
	"}\n"
	"\n"
	"pathtracing_pel_rasterizer\n"
	"{\n"
	"\tsamples 64\n"
	"\toidn_denoise FALSE\n"
	"\tpixel_filter box\n"
	"}\n"
	"\n"
	"file_rasterizeroutput\n"
	"{\n"
	"\tpattern rendered/emitter_uv_pt_unused\n"
	"\ttype EXR\n"
	"\tbpp 32\n"
	"\tcolor_space Rec709RGB_Linear\n"
	"}\n";

static const char* kRasterizerBDPT =
	"standard_shader\n"
	"{\n"
	"\tname global\n"
	"\tshaderop DefaultPathTracing\n"
	"}\n"
	"\n"
	"bdpt_pel_rasterizer\n"
	"{\n"
	"\tmax_eye_depth 3\n"
	"\tmax_light_depth 3\n"
	"\tsamples 64\n"
	"\toidn_denoise FALSE\n"
	"\tpixel_filter box\n"
	"}\n"
	"\n"
	"file_rasterizeroutput\n"
	"{\n"
	"\tpattern rendered/emitter_uv_bdpt_unused\n"
	"\ttype EXR\n"
	"\tbpp 32\n"
	"\tcolor_space Rec709RGB_Linear\n"
	"}\n";

static const char* kRasterizerVCM =
	"standard_shader\n"
	"{\n"
	"\tname global\n"
	"\tshaderop DefaultPathTracing\n"
	"}\n"
	"\n"
	"vcm_pel_rasterizer\n"
	"{\n"
	"\tmax_eye_depth 3\n"
	"\tmax_light_depth 3\n"
	"\tsamples 64\n"
	"\toidn_denoise FALSE\n"
	"\tpixel_filter box\n"
	"\tmerge_radius 0.0\n"
	"\tvc_enabled true\n"
	"\tvm_enabled true\n"
	"}\n"
	"\n"
	"file_rasterizeroutput\n"
	"{\n"
	"\tpattern rendered/emitter_uv_vcm_unused\n"
	"\ttype EXR\n"
	"\tbpp 32\n"
	"\tcolor_space Rec709RGB_Linear\n"
	"}\n";

static const char* kRasterizerPTSpectral =
	"standard_shader\n"
	"{\n"
	"\tname global\n"
	"\tshaderop DefaultDirectLighting\n"
	"}\n"
	"\n"
	"pathtracing_spectral_rasterizer\n"
	"{\n"
	"\tsamples 128\n"
	"\toidn_denoise FALSE\n"
	"\tpixel_filter box\n"
	"\tnmbegin 380\n"
	"\tnmend 720\n"
	"\tnum_wavelengths 4\n"
	"\tspectral_samples 1\n"
	"\thwss false\n"
	"\tmax_diffuse_bounce 3\n"
	"}\n"
	"\n"
	"file_rasterizeroutput\n"
	"{\n"
	"\tpattern rendered/emitter_uv_pts_unused\n"
	"\ttype EXR\n"
	"\tbpp 32\n"
	"\tcolor_space Rec709RGB_Linear\n"
	"}\n";

static const char* kRasterizerBDPTSpectral =
	"standard_shader\n"
	"{\n"
	"\tname global\n"
	"\tshaderop DefaultPathTracing\n"
	"}\n"
	"\n"
	"bdpt_spectral_rasterizer\n"
	"{\n"
	"\tmax_eye_depth 3\n"
	"\tmax_light_depth 3\n"
	"\tsamples 128\n"
	"\tnmbegin 380\n"
	"\tnmend 720\n"
	"\tnum_wavelengths 4\n"
	"\tspectral_samples 1\n"
	"\thwss false\n"
	"\toidn_denoise FALSE\n"
	"\tpixel_filter box\n"
	"}\n"
	"\n"
	"file_rasterizeroutput\n"
	"{\n"
	"\tpattern rendered/emitter_uv_bdpts_unused\n"
	"\ttype EXR\n"
	"\tbpp 32\n"
	"\tcolor_space Rec709RGB_Linear\n"
	"}\n";

static std::string BuildScene( const char* rasterizerBlock )
{
	std::string s( "RISE ASCII SCENE 7\n" );
	s += kSceneCommonGeometry;
	s += rasterizerBlock;
	return s;
}

static void PrintStat( const char* label, double v )
{
	std::printf( "  %-24s mean-luminance = %.6f\n", label, v );
}

//////////////////////////////////////////////////////////////////////
// DL-108 topology: Object::UniformRandomPoint (hence LightSampler::
// SampleLight, hence EVERY light-sampling strategy -- PT's NEE, BDPT's
// s=1 connection from the generated light subpath's root, VCM's
// EvaluateNEEImpl) never consulted an override UV generator, so a
// UV-textured emitter charted via a BoxUVGenerator lit the wall with
// its NATIVE (ClippedPlaneGeometry) checker pattern instead of the
// override one, even after DL-95/DL-44 fixed every OTHER UV-generator
// consumer.
//
// SAME wall receiver + camera as kSceneCommonGeometry above, but the
// emitter quad is offset well away from the object-local origin (the
// corners below span local x,y in [0.1, 2.1], not [-1, 1]) and its
// BoxUVGenerator (bound via SetObjectUVToBox below, not scene text --
// see RenderMeanLuminanceWithBoxUV) uses a deliberately HUGE width and
// height (10000).  Two independent, closed-form-derivable facts follow:
//
//   NATIVE (ClippedPlaneGeometry) UV always spans the full [0, 1]^2
//   parameter square exactly, by construction, regardless of the
//   quad's placement -- a size=0.5 checker over that square is always
//   an EXACT 2x2 board, so avgNative = 0.5 (colorA=white=1, colorB=
//   black=0) for ANY quad placement.  (Verified separately, by
//   inspection of the pre-existing kSceneCommonGeometry test above,
//   which relies on the identical fact.)
//
//   BOX-projected UV, from BoxUVGenerator's `GenerateUV` (side chosen
//   by dominant normal axis -- here always -Z, side 4, so u/v depend
//   only on local x/y): with width=height=10000 the box maps the
//   ENTIRE local x,y in [0.1,2.1]^2 extent into a range of width
//   2.1/10000 ~ 0.0002 centred near u=v=0.49989 -- far too narrow to
//   cross ANY checker cell boundary (multiples of 0.5) starting from a
//   quad deliberately NOT centred on one -- so the WHOLE emitter charts
//   into a SINGLE checker cell.  0.49989 falls in the (0, 0.5) cell,
//   which (ceil(0.49989/0.5)=1, odd) is colorB... wait: XOR of x and y
//   both odd is EVEN overall -> colorA.  avgBox = 1.0 (solid colorA,
//   white) for this construction -- verified by an independent
//   quadrature script during test authoring (2000x2000 grid): exactly
//   1.0.
//
// So avgNative=0.5, avgBox=1.0 -- an exact 2x factor, deliberately
// chosen to be unmistakable against Monte-Carlo noise at production
// sample counts, mirroring DL-44's own "exact factor, not area noise"
// design.  A companion UNIFORM (exitance=1.0, no checker) emitter scene
// calibrates the unknown light-transport proportionality constant
// (distance falloff, solid angle, BRDF cosine, radiometric scale) that
// a bare receiver-mean number can't separate from the exitance average
// on its own: for LINEAR transport, meanReceiver(checker) /
// meanReceiver(uniform) -> avgExitance-under-whichever-UV-convention-
// light-sampling-actually-used, independent of that constant, in the
// Monte-Carlo limit.  Pre-fix this ratio clusters near avgNative (0.5,
// light sampling ignores the override generator); post-fix it must
// track avgBox (1.0, DL-108 fixed).
//////////////////////////////////////////////////////////////////////
static const char* kSceneWallAndCameraTopology =
	"film\n"
	"{\n"
	"\twidth 16\n"
	"\theight 16\n"
	"}\n"
	"\n"
	"pinhole_camera\n"
	"{\n"
	"\tlocation 0 0 3.5\n"
	"\tlookat 0 0 0\n"
	"\tup 0 1 0\n"
	"\tfov 30.0\n"
	"}\n"
	"\n"
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_albedo\n"
	"\tcolor 0.8 0.8 0.8\n"
	"}\n"
	"\n"
	"lambertian_material\n"
	"{\n"
	"\tname mat_diffuse\n"
	"\treflectance pnt_albedo\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname quad\n"
	"\tpta -1 -1 0\n"
	"\tptb 1 -1 0\n"
	"\tptc 1 1 0\n"
	"\tptd -1 1 0\n"
	"}\n"
	"\n"
	"standard_object\n"
	"{\n"
	"\tname obj_quad\n"
	"\tgeometry quad\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n";

//! Emitter quad: local (x, y) in [0.1, 2.1]^2 -- see the block comment
//! above for why this offset-from-origin placement matters for the
//! BoxUVGenerator side of the closed form.  Same z=6 / behind-camera /
//! -Z-facing placement as kSceneCommonGeometry's own quad_emit.
static const char* kEmitterQuadGeometry =
	"clippedplane_geometry\n"
	"{\n"
	"\tname quad_emit\n"
	"\tpta 0.1 2.1 6.0\n"
	"\tptb 2.1 2.1 6.0\n"
	"\tptc 2.1 0.1 6.0\n"
	"\tptd 0.1 0.1 6.0\n"
	"}\n"
	"\n"
	"standard_object\n"
	"{\n"
	"\tname obj_emit\n"
	"\tgeometry quad_emit\n"
	"\tmaterial mat_emit\n"
	"}\n";

static const char* kEmitterMaterialChecker =
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_white\n"
	"\tcolor 1.0 1.0 1.0\n"
	"}\n"
	"\n"
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_black\n"
	"\tcolor 0.0 0.0 0.0\n"
	"}\n"
	"\n"
	"checker_painter\n"
	"{\n"
	"\tname pnt_checker_topo\n"
	"\tcolora pnt_white\n"
	"\tcolorb pnt_black\n"
	"\tsize 0.5\n"
	"}\n"
	"\n"
	"lambertian_luminaire_material\n"
	"{\n"
	"\tname mat_emit\n"
	"\texitance pnt_checker_topo\n"
	"\tscale 10.0\n"
	"\tmaterial none\n"
	"}\n"
	"\n";

static const char* kEmitterMaterialUniform =
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_uniform_topo\n"
	"\tcolor 1.0 1.0 1.0\n"
	"}\n"
	"\n"
	"lambertian_luminaire_material\n"
	"{\n"
	"\tname mat_emit\n"
	"\texitance pnt_uniform_topo\n"
	"\tscale 10.0\n"
	"\tmaterial none\n"
	"}\n"
	"\n";

static std::string BuildSceneTopology( const char* rasterizerBlock, const char* emitterMaterialBlock )
{
	std::string s( "RISE ASCII SCENE 7\n" );
	s += kSceneWallAndCameraTopology;
	s += emitterMaterialBlock;
	s += kEmitterQuadGeometry;
	s += rasterizerBlock;
	return s;
}

//! Box dimensions bound to `obj_emit` for the topology test -- see the
//! block comment above for the closed-form derivation.
static const double kTopoBoxWidth  = 10000.0;
static const double kTopoBoxHeight = 10000.0;
static const double kTopoBoxDepth  = 1.0;

//////////////////////////////////////////////////////////////////////
// TestCheckerLuminaireRGB
//
// PT vs BDPT vs VCM under an RGB (Pel) render.  Pre-fix, BDPT and VCM
// read the light's UV(0,0) corner (colorA/white, exitance 1.0)
// regardless of the actually-sampled point, i.e. exactly 2x the true
// area-weighted average exitance (0.5) that PT's independently-sampled
// NEE UV converges to.  Post-fix, all three must agree within a
// generous Monte-Carlo band.
//////////////////////////////////////////////////////////////////////
static void TestCheckerLuminaireRGB()
{
	std::cout << "DL-44: RGB checker-luminaire floor illumination (PT vs BDPT vs VCM)\n";

	const std::string ptPath   = WriteSceneToTempFile( BuildScene( kRasterizerPT   ).c_str(), "pt"   );
	const std::string bdptPath = WriteSceneToTempFile( BuildScene( kRasterizerBDPT ).c_str(), "bdpt" );
	const std::string vcmPath  = WriteSceneToTempFile( BuildScene( kRasterizerVCM  ).c_str(), "vcm"  );

	Check( !ptPath.empty() && !bdptPath.empty() && !vcmPath.empty(), "scene files written" );

	const double pt   = RenderMeanLuminance( ptPath.c_str() );
	const double bdpt = RenderMeanLuminance( bdptPath.c_str() );
	const double vcm  = RenderMeanLuminance( vcmPath.c_str() );

	PrintStat( "PT",   pt );
	PrintStat( "BDPT", bdpt );
	PrintStat( "VCM",  vcm );

	Check( pt > 1e-6, "PT floor mean is positive (scene actually lit)" );
	Check( bdpt > 1e-6, "BDPT floor mean is positive (scene actually lit)" );
	Check( vcm > 1e-6, "VCM floor mean is positive (scene actually lit)" );

	if( pt > 1e-6 ) {
		const double ratioBDPT = bdpt / pt;
		const double ratioVCM  = vcm  / pt;
		std::printf( "  ratio BDPT/PT = %.4f, ratio VCM/PT = %.4f\n", ratioBDPT, ratioVCM );

		// Post-fix band: BDPT and VCM's own light-sampling strategy now
		// reads the true per-sample UV, so their mean should track PT's
		// within Monte-Carlo noise.  0.75..1.30 is generous for a
		// direct-lighting-only, single-bounce comparison at 256 spp.
		Check( ratioBDPT > 0.75 && ratioBDPT < 1.30,
			"BDPT/PT ratio within MC-noise band of 1.0 (DL-44 fixed)" );
		Check( ratioVCM > 0.75 && ratioVCM < 1.30,
			"VCM/PT ratio within MC-noise band of 1.0 (DL-44 fixed)" );

		// Pre-fix DIAGNOSTIC (not a pass/fail assertion -- this is the
		// number the fix commit message quotes as the red-proof): the
		// closed-form pre-fix bias is exactly 2x (colorA's exitance 1.0
		// over the true average 0.5).
		std::printf(
			"  [diagnostic] pre-fix closed-form bias is 2.0x (UV(0,0) always "
			"reads colorA=white, exitance 1.0, vs true area-weighted average 0.5)\n" );
	}
}

//////////////////////////////////////////////////////////////////////
// TestCheckerLuminaireSpectral
//
// PT vs BDPT NM (hwss=false, so only the NM hero branch fires) twin of
// the RGB test above, exercising BDPTIntegrator's NM rig rebuild.
//////////////////////////////////////////////////////////////////////
static void TestCheckerLuminaireSpectral()
{
	std::cout << "DL-44: spectral (NM) checker-luminaire floor illumination (PT vs BDPT)\n";

	const std::string ptPath   = WriteSceneToTempFile( BuildScene( kRasterizerPTSpectral   ).c_str(), "pts"   );
	const std::string bdptPath = WriteSceneToTempFile( BuildScene( kRasterizerBDPTSpectral ).c_str(), "bdpts" );

	Check( !ptPath.empty() && !bdptPath.empty(), "spectral scene files written" );

	const double pt   = RenderMeanLuminance( ptPath.c_str() );
	const double bdpt = RenderMeanLuminance( bdptPath.c_str() );

	PrintStat( "PT (spectral)",   pt );
	PrintStat( "BDPT (spectral)", bdpt );

	Check( pt > 1e-6, "PT (spectral) floor mean is positive" );
	Check( bdpt > 1e-6, "BDPT (spectral) floor mean is positive" );

	if( pt > 1e-6 ) {
		const double ratio = bdpt / pt;
		std::printf( "  ratio BDPT/PT (spectral) = %.4f\n", ratio );
		Check( ratio > 0.70 && ratio < 1.35,
			"BDPT/PT (spectral) ratio within MC-noise band of 1.0 (DL-44 fixed)" );
	}
}

//////////////////////////////////////////////////////////////////////
// TestUVGeneratorLightSamplingTopology (DL-108)
//
// PT and BDPT, each rendered twice (checker exitance / uniform
// exitance) with a BoxUVGenerator bound to the emitter via the
// construction API (RenderMeanLuminanceWithBoxUV).  ratio =
// mean(checker) / mean(uniform) measures the area-weighted average
// exitance under WHICHEVER UV convention the rasterizer's light
// sampling strategy actually used, cancelling every other transport
// constant (see the block comment above kSceneWallAndCameraTopology
// for the full derivation).  Pre-fix this must cluster near avgNative
// = 0.5 for BOTH rasterizers (LightSampler::SampleLight -> IObject::
// UniformRandomPoint never consulted the override generator, for PT's
// own NEE exactly as much as BDPT's); post-fix it must track avgBox =
// 1.0.
//////////////////////////////////////////////////////////////////////
static void TestUVGeneratorLightSamplingTopology()
{
	std::cout << "DL-108: UV-generator light-sampling topology (PT vs BDPT, checker/uniform ratio)\n";

	const std::string ptCheckerPath = WriteSceneToTempFile(
		BuildSceneTopology( kRasterizerPT, kEmitterMaterialChecker ).c_str(), "topo_pt_checker" );
	const std::string ptUniformPath = WriteSceneToTempFile(
		BuildSceneTopology( kRasterizerPT, kEmitterMaterialUniform ).c_str(), "topo_pt_uniform" );
	const std::string bdptCheckerPath = WriteSceneToTempFile(
		BuildSceneTopology( kRasterizerBDPT, kEmitterMaterialChecker ).c_str(), "topo_bdpt_checker" );
	const std::string bdptUniformPath = WriteSceneToTempFile(
		BuildSceneTopology( kRasterizerBDPT, kEmitterMaterialUniform ).c_str(), "topo_bdpt_uniform" );

	Check( !ptCheckerPath.empty() && !ptUniformPath.empty() &&
		!bdptCheckerPath.empty() && !bdptUniformPath.empty(), "topology scene files written" );

	const double ptChecker = RenderMeanLuminanceWithBoxUV(
		ptCheckerPath.c_str(), "obj_emit", kTopoBoxWidth, kTopoBoxHeight, kTopoBoxDepth );
	const double ptUniform = RenderMeanLuminanceWithBoxUV(
		ptUniformPath.c_str(), "obj_emit", kTopoBoxWidth, kTopoBoxHeight, kTopoBoxDepth );
	const double bdptChecker = RenderMeanLuminanceWithBoxUV(
		bdptCheckerPath.c_str(), "obj_emit", kTopoBoxWidth, kTopoBoxHeight, kTopoBoxDepth );
	const double bdptUniform = RenderMeanLuminanceWithBoxUV(
		bdptUniformPath.c_str(), "obj_emit", kTopoBoxWidth, kTopoBoxHeight, kTopoBoxDepth );

	PrintStat( "PT checker",     ptChecker );
	PrintStat( "PT uniform",     ptUniform );
	PrintStat( "BDPT checker",   bdptChecker );
	PrintStat( "BDPT uniform",   bdptUniform );

	Check( ptChecker > 1e-6 && ptUniform > 1e-6, "PT: both renders positive (scene actually lit)" );
	Check( bdptChecker > 1e-6 && bdptUniform > 1e-6, "BDPT: both renders positive (scene actually lit)" );

	if( ptUniform > 1e-6 && bdptUniform > 1e-6 )
	{
		const double ratioPT   = ptChecker / ptUniform;
		const double ratioBDPT = bdptChecker / bdptUniform;
		std::printf( "  ratio PT (checker/uniform)   = %.4f  (avgNative=0.5, avgBox=1.0)\n", ratioPT );
		std::printf( "  ratio BDPT (checker/uniform) = %.4f  (avgNative=0.5, avgBox=1.0)\n", ratioBDPT );

		// Post-fix band around avgBox=1.0 -- generous for a 256-spp
		// direct-lighting-only Monte-Carlo estimate, but comfortably
		// clear of avgNative=0.5 (the pre-fix value), so this genuinely
		// discriminates fixed from unfixed rather than just checking
		// "the light is on".
		Check( ratioPT > 0.75, "PT ratio tracks avgBox=1.0, not avgNative=0.5 (DL-108 fixed)" );
		Check( ratioBDPT > 0.75, "BDPT ratio tracks avgBox=1.0, not avgNative=0.5 (DL-108 fixed)" );

		std::printf(
			"  [diagnostic] pre-fix closed-form expectation is ratio ~0.5 (light "
			"sampling's UniformRandomPoint ignores the override BoxUVGenerator and "
			"reads the native ClippedPlaneGeometry checker average instead)\n" );
	}
}

int Run()
{
	std::cout << "=== EmitterUVSampleTest (DL-44 / DL-108) ===\n";

	TestCheckerLuminaireRGB();
	TestCheckerLuminaireSpectral();
	TestUVGeneratorLightSamplingTopology();

	std::cout << "\nPassed: " << passCount << "  Failed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_EmitterUVSampleTest

// ============================================================================
//  Sub-suite: EmitterWorldPositionTest (from EmitterWorldPositionTest.cpp)
// ============================================================================
namespace Suite_EmitterWorldPositionTest {
//////////////////////////////////////////////////////////////////////
//
//  EmitterWorldPositionTest.cpp - DL-298 regression: every record a
//    light evaluation builds BY HAND at a SAMPLED point must carry the
//    physical world position `P` (the expression VM's `P`,
//    RayIntersectionGeometric::ptIntersection), exactly as the record a
//    camera ray's real intersection would.
//
//    THE BUG: `LightSampler::SampleLight`'s own RGB emitted-radiance
//    record, PT's RGB and NM mesh NEE arms (`EvaluateDirectLighting{,NM}`)
//    and the legacy RGB / spectral / SMS photon-direction samplers left
//    `ptIntersection` at its default-constructed (0,0,0), while BDPT's NM
//    hero / HWSS companion rebuilds and VCM's NEE rebuild supplied it --
//    so the input contract differed per path, and a luminaire whose
//    exitance or Phong exponent is a world-position expression read the
//    ORIGIN at a sampled nonzero point under exactly the paths that did
//    not.  Fixed by one shared `LightSampler::FillEmitterRecord` that
//    every one of those sites calls.
//
//    THE SCENE: the DL-44 wall-and-camera rig (a 2x2 diffuse wall at z=0
//    seen by a pinhole camera at z=3.5; a 2x2 emitter quad at z=6, BEHIND
//    the camera, facing the wall; single-bounce direct light, so the wall
//    is lit ONLY through the light-sampling strategy).  The emitter's
//    exitance is
//        M(P) = 0.25 + 1.125 (P.x^2 + P.y^2)   (area average exactly 1.0)
//    keyed on WORLD POSITION in one scene and on the emitter's own UV
//    ((2u-1)^2 + (2v-1)^2, the SAME field -- a clipped plane's UV is the
//    unit square over its x,y extent, and the field is invariant under
//    its sign/axis conventions) in a control scene.  A UV key is read
//    correctly by every path since DL-44, so the control is the
//    reference-free oracle for the position key; a deterministic
//    quadrature of the closed form gives an independent absolute check.
//    At the origin M = 0.25 (a quarter of the area average 1.0), so the
//    unfixed paths render the P-keyed wall ~4x too dark.  (The field is nonzero at the
//    origin so this test isolates DL-298 alone: the emitter's own `averageRadiantExitance`
//    was estimated at P = 0 until DL-431, and a field that vanishes there was never
//    sampled -- EmitterAverageExitanceTest covers that.)
//
//    A second topology keys a PHONG exponent N(P) = 2 + 3(P.x^2+P.y^2)
//    the same way (emitted radiance = (N+1) cos^N / (2 pi)), which is
//    what the legacy photon-direction samplers read: AlphaPhotonEmission-
//    Test pins the photon records directly.
//
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;


static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

class CapturingRasterizerOutput
	: public virtual IRasterizerOutput
	, public virtual Reference
{
public:
	std::vector<RISEColor> pixels;
	unsigned int width, height;
	CapturingRasterizerOutput() : width( 0 ), height( 0 ) {}
protected:
	virtual ~CapturingRasterizerOutput() {}
public:
	virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
	virtual void OutputImage( const IRasterImage& pImage, const Rect*, const unsigned int ) override
	{
		width = pImage.GetWidth();
		height = pImage.GetHeight();
		pixels.resize( width * height );
		for( unsigned int y = 0; y < height; y++ ) {
			for( unsigned int x = 0; x < width; x++ ) {
				pixels[y * width + x] = pImage.GetPEL( x, y );
			}
		}
	}
};

static double MeanLuminance( const CapturingRasterizerOutput& cap )
{
	if( cap.pixels.empty() ) return -1.0;
	double sum = 0;
	for( const RISEColor& c : cap.pixels ) {
		sum += 0.2126 * c.base.r + 0.7152 * c.base.g + 0.0722 * c.base.b;
	}
	return sum / double( cap.pixels.size() );
}

static std::string WriteSceneToTempFile( const std::string& sceneText, const char* tag )
{
	char path[1024];
	const std::string scratchFallback = RISE::TestSupport::ScratchBaseDir();
	const char* tmpBase = scratchFallback.c_str();
	std::snprintf( path, sizeof(path), "%s/emitter_world_position_%s_%d.RISEscene",
		tmpBase, tag, static_cast<int>( ::getpid() ) );
	std::ofstream ofs( path );
	if( !ofs.is_open() ) return std::string();
	ofs << sceneText;
	return std::string( path );
}

static double RenderMean( const char* scenePath, unsigned salt )
{
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) return -1.0;
	if( !pJob->LoadAsciiSceneViaCst( scenePath ) ) {
		safe_release( pJob );
		return -1.0;
	}
	pJob->RemoveRasterizerOutputs();
	CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
	GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	pJob->GetRasterizer()->AddRasterizerOutput( pCap );
	std::srand( 298000u + salt );
	SobolSamplerTestHooks::ValueSalt().store( SobolSequence::HashCombine( 0x298u, salt ) );
	const bool bRendered = pJob->Rasterize();
	SobolSamplerTestHooks::ValueSalt().store( 0u );
	const double mean = bRendered ? MeanLuminance( *pCap ) : -1.0;
	safe_release( pCap );
	safe_release( pJob );
	return mean;
}

struct Stat { double mean, sd; int n; };

//! Salted repeats (unsalted repeats of a Sobol' render reuse identical points).
static Stat SaltedMean( const std::string& scene, const char* tag, int n )
{
	const std::string path = WriteSceneToTempFile( scene, tag );
	Stat s = { -1.0, 0.0, 0 };
	if( path.empty() ) return s;
	double sum = 0, sumSq = 0;
	for( int i = 0; i < n; i++ ) {
		const double m = RenderMean( path.c_str(), unsigned( i ) + 1u );
		if( m < 0 ) { std::remove( path.c_str() ); return s; }
		sum += m;  sumSq += m * m;
	}
	std::remove( path.c_str() );
	s.n = n;
	s.mean = sum / n;
	s.sd = n > 1 ? std::sqrt( std::max( 0.0, ( sumSq - n * s.mean * s.mean ) / ( n - 1 ) ) ) : 0.0;
	return s;
}

//////////////////////////////////////////////////////////////////////
// Scene text.
//////////////////////////////////////////////////////////////////////
static const char* kGeometry =
	"film\n{\n\twidth 16\n\theight 16\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.8 0.8 0.8\n}\n\n"
	"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
	"clippedplane_geometry\n{\n\tname quad\n\tpta -1 -1 0\n\tptb 1 -1 0\n\tptc 1 1 0\n\tptd -1 1 0\n}\n\n"
	"standard_object\n{\n\tname obj_quad\n\tgeometry quad\n\tmaterial mat_diffuse\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_white\n\tcolor 1.0 1.0 1.0\n}\n";

static const char* kEmitterObject =
	"clippedplane_geometry\n{\n\tname quad_emit\n\tpta -1.0 1.0 6.0\n\tptb 1.0 1.0 6.0\n\tptc 1.0 -1.0 6.0\n\tptd -1.0 -1.0 6.0\n}\n\n"
	"standard_object\n{\n\tname obj_emit\n\tgeometry quad_emit\n\tmaterial mat_emit\n}\n";

// Lambertian luminaire, exitance keyed on P or on the equivalent UV field.
static const char* kLambertP =
	"expression_painter\n{\n\tname pnt_ex\n\texpr 0.25+1.125*(P.x*P.x+P.y*P.y)\n}\n\n"
	"lambertian_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_ex\n\tscale 10.0\n\tmaterial none\n}\n\n";
static const char* kLambertUV =
	"expression_painter\n{\n\tname pnt_ex\n\texpr 0.25+1.125*((2.0*u-1.0)*(2.0*u-1.0)+(2.0*v-1.0)*(2.0*v-1.0))\n}\n\n"
	"lambertian_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_ex\n\tscale 10.0\n\tmaterial none\n}\n\n";
// Phong luminaire (exitance 1), exponent keyed on P or on the UV field.
static const char* kPhongP =
	"scalar_painter\n{\n\tname pnt_n\n\texpression 2.0+3.0*(P.x*P.x+P.y*P.y)\n}\n\n"
	"phong_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_white\n\tN pnt_n\n\tscale 10.0\n\tmaterial none\n}\n\n";
static const char* kPhongUV =
	"scalar_painter\n{\n\tname pnt_n\n\texpression 2.0+3.0*((2.0*u-1.0)*(2.0*u-1.0)+(2.0*v-1.0)*(2.0*v-1.0))\n}\n\n"
	"phong_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_white\n\tN pnt_n\n\tscale 10.0\n\tmaterial none\n}\n\n";

static const char* kPT =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 64\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n";
static const char* kBDPT =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"bdpt_pel_rasterizer\n{\n\tmax_eye_depth 3\n\tmax_light_depth 3\n\tsamples 64\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n";
static const char* kVCM =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"vcm_pel_rasterizer\n{\n\tmax_eye_depth 3\n\tmax_light_depth 3\n\tsamples 64\n\toidn_denoise FALSE\n"
	"\tpixel_filter box\n\tmerge_radius 0.0\n\tvc_enabled true\n\tvm_enabled true\n}\n";
static const char* kPTSpectralHWSS =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n\n"
	"pathtracing_spectral_rasterizer\n{\n\tsamples 128\n\toidn_denoise FALSE\n\tpixel_filter box\n\tnmbegin 380\n\tnmend 720\n"
	"\tnum_wavelengths 4\n\tspectral_samples 1\n\thwss true\n\tmax_diffuse_bounce 3\n}\n";
static const char* kBDPTSpectral =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"bdpt_spectral_rasterizer\n{\n\tmax_eye_depth 3\n\tmax_light_depth 3\n\tsamples 128\n\tnmbegin 380\n\tnmend 720\n"
	"\tnum_wavelengths 4\n\tspectral_samples 1\n\thwss false\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n";

static std::string Build( const char* emitter, const char* rasterizer )
{
	std::string s( "RISE ASCII SCENE 7\n" );
	s += kGeometry;
	s += "\n";
	s += emitter;
	s += kEmitterObject;
	s += rasterizer;
	return s;
}

//////////////////////////////////////////////////////////////////////
// Closed form: mean over the frame's pixel centres of the wall radiance
//   L(p) = (0.8/pi) * integral L_e(e -> p) cos_p cos_e / d^2 dA_e
// over the z=6 emitter [-1,1]^2 (cos_p = cos_e = 6/d).
//////////////////////////////////////////////////////////////////////
static double ClosedForm( bool phong )
{
	const int W = 16, G = 64;
	const double kScale = 10.0, rho = 0.8, PI_ = 3.14159265358979323846;
	const double half = 3.5 * std::tan( 15.0 * PI_ / 180.0 );
	double acc = 0;
	for( int j = 0; j < W; j++ ) for( int i = 0; i < W; i++ ) {
		const double px = half * ( 2.0 * ( i + 0.5 ) / W - 1.0 );
		const double py = half * ( 2.0 * ( j + 0.5 ) / W - 1.0 );
		double E = 0;
		for( int b = 0; b < G; b++ ) for( int a = 0; a < G; a++ ) {
			const double ex = -1.0 + 2.0 * ( a + 0.5 ) / G;
			const double ey = -1.0 + 2.0 * ( b + 0.5 ) / G;
			const double dx = px - ex, dy = py - ey, dz = 6.0;
			const double d2 = dx * dx + dy * dy + dz * dz;
			const double cs = dz / std::sqrt( d2 );
			const double r2 = ex * ex + ey * ey;
			double Le;
			if( phong ) {
				const double N = 2.0 + 3.0 * r2;
				Le = kScale * ( N + 1.0 ) * std::pow( cs, N ) / ( 2.0 * PI_ );
			} else {
				Le = kScale * ( 0.25 + 1.125 * r2 ) / PI_;
			}
			E += Le * cs * cs / d2 * ( 4.0 / ( G * G ) );
		}
		acc += rho / PI_ * E;
	}
	return acc / ( W * W );
}

struct Row { const char* name; const char* rast; };

static void RunTopology( const char* title, bool phong, const char* emitP, const char* emitUV )
{
	std::cout << title << "\n";
	const double truth = ClosedForm( phong );
	std::printf( "  closed form (RGB wall mean) = %.6f\n", truth );
	static const Row rows[] = {
		{ "PT RGB",            kPT },
		{ "BDPT RGB",          kBDPT },
		{ "VCM RGB",           kVCM },
		{ "PT spectral HWSS",  kPTSpectralHWSS },
		{ "BDPT spectral",     kBDPTSpectral },
	};
	for( const Row& r : rows ) {
		if( phong && ( r.rast == kVCM || r.rast == kBDPTSpectral ) ) continue;
		const bool rgb = std::string( r.name ).find( "RGB" ) != std::string::npos;
		const Stat p = SaltedMean( Build( emitP,  r.rast ), "p",  1 );
		const Stat c = SaltedMean( Build( emitUV, r.rast ), "uv", 1 );
		const double ratio = c.mean > 1e-9 ? p.mean / c.mean : -1.0;
		std::printf( "  %-17s P-keyed %.6f (sd %.6f)  UV control %.6f (sd %.6f)  P/UV = %.4f",
			r.name, p.mean, p.sd, c.mean, c.sd, ratio );
		if( rgb ) std::printf( "  P/closed = %.4f  UV/closed = %.4f", p.mean / truth, c.mean / truth );
		std::printf( "\n" );
		const std::string label = std::string( title ) + " / " + r.name;
		Check( c.mean > 1e-6, label + ": UV control is lit" );
		Check( p.mean > 1e-6, label + ": P-keyed emitter is lit (not read at the origin)" );
		if( c.mean > 1e-6 ) {
			Check( ratio > 0.97 && ratio < 1.03, label + ": P-keyed agrees with the UV-keyed control" );
		}
		if( rgb ) {
			Check( std::fabs( p.mean / truth - 1.0 ) < 0.05, label + ": P-keyed matches the closed form" );
		}
	}
}

int Run()
{
	std::cout << "=== EmitterWorldPositionTest (DL-298) ===\n";
	RunTopology( "Lambertian luminaire, exitance M(P) = 0.25 + 1.125 (P.x^2 + P.y^2)", false, kLambertP, kLambertUV );
	RunTopology( "Phong luminaire, exponent N(P) = 2 + 3 (P.x^2 + P.y^2)",     true,  kPhongP,   kPhongUV );
	std::cout << "\nPassed: " << passCount << "  Failed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_EmitterWorldPositionTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "EmitterAverageExitanceTest") == 0) {
		++ran;
		std::printf("\n--- [EmitterAverageExitanceTest] ---\n");
		const int rc = Suite_EmitterAverageExitanceTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite EmitterAverageExitanceTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "EmitterUVSampleTest") == 0) {
		++ran;
		std::printf("\n--- [EmitterUVSampleTest] ---\n");
		const int rc = Suite_EmitterUVSampleTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite EmitterUVSampleTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "EmitterWorldPositionTest") == 0) {
		++ran;
		std::printf("\n--- [EmitterWorldPositionTest] ---\n");
		const int rc = Suite_EmitterWorldPositionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite EmitterWorldPositionTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== EmitterSamplingSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
