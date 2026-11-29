//////////////////////////////////////////////////////////////////////
//
//  BDPTContractSuiteTest.cpp
//  Consolidated BDPT depth-cap MIS, eye-depth, guided continuation, see-through MIS, and RIG rebuild tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <sstream>
#include <vector>
#include <cmath>
#include <string>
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
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/SobolSampler.h"
#include "../src/Library/Shaders/BDPTIntegrator.h"
#include "../src/Library/Materials/HairMaterial.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Shaders/BDPTVertex.h"
#include "../src/Library/Utilities/BDPTUtilities.h"
#include "../src/Library/Utilities/PathTransportUtilities.h"
#include "../src/Library/Utilities/StabilityConfig.h"
#include "../src/Library/Rendering/Rasterizer.h"
#include "TestTempDir.h"
namespace RISE
{
	bool RISE_CreateJobPriv( IJobPriv** ppi );
}
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/ICamera.h"
#include "../src/Library/Interfaces/IRayCaster.h"
#include "../src/Library/Utilities/RuntimeContext.h"
#include "../src/Library/Rendering/PixelBasedRasterizerHelper.h"
#include <filesystem>
#ifdef _WIN32
#include <process.h>
inline int RiseTestPid() { return _getpid(); }
#else
#include <unistd.h>
inline int RiseTestPid() { return static_cast<int>( ::getpid() ); }
#endif
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Utilities/PathGuidingField.h"
#include "../src/Library/Utilities/PathVertexEval.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Lights/PointLight.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"

// ============================================================================
//  Sub-suite: BDPTDepthCapMISTest (from BDPTDepthCapMISTest.cpp)
// ============================================================================
namespace Suite_BDPTDepthCapMISTest {
//////////////////////////////////////////////////////////////////////
//
//  BDPTDepthCapMISTest.cpp - Red-proof and regression gate for DL-351:
//    BDPT's MIS weights must not reserve density for strategies that the
//    subpath DEPTH CAPS (`max_eye_depth`, `max_light_depth`, and the walk
//    iteration budget they share with `max_volume_bounce`) make
//    ungeneratable.
//
//  THE DEFECT (pre-fix).  `BDPTIntegrator::MISWeight` enumerated every
//    split (s', t') of a path, ignoring whether the eye walk could
//    produce a t'-vertex eye part or the light walk an s'-vertex light
//    part.  A strategy past a cap has density ZERO, but its ratio still
//    entered the power-heuristic denominator, so every strategy that DOES
//    exist was down-weighted: energy lost, and lost differently at each
//    cap setting.
//
//  THE INVARIANT (reference-free).  With cap-aware weights, BDPT at
//    (max_eye_depth a, max_light_depth b) estimates EXACTLY the paths that
//    have at least one CONNECTIBLE split within the caps.  In an
//    all-diffuse scene every vertex is a valid split point, so a path of K
//    surfaces is covered iff K <= a + b (the light part takes L <= b
//    surfaces, the eye part K - L <= a; the s = 0 strategy needs K + 1 <=
//    a because the emitter hit is an eye-walk surface hit, but NEE covers
//    the same path at K <= a) and the image depends on a + b ONLY.  (With a
//    delta vertex it does not: camera -> mirror -> floor -> light cannot
//    split at the mirror, so (2,0) reaches it and (1,1) / (0,2) do not.)
//    Both rows are delta-free, apart from the fog box's pass-through shell,
//    which the eye walk alone crosses at max_eye_depth 20:
//
//      Row A  closed Lambertian box (area light): (2,0) == (1,1) == (0,2),
//             and (3,0) == (2,1) == (1,2).
//      Row B  env-lit scattering box behind an index-matched delta shell
//             (MediumInsideOutsideInvariantTest's box, camera outside):
//             the shell crossings are surface hits, so at
//             max_eye_depth 20 every max_light_depth from 0 to 20 covers
//             the same paths; pre-fix the review measured 0.674 / 0.832 /
//             0.864 / 0.872 at 0 / 1 / 2 / 20.
//
//  Both rows are also gated against PT at large caps (the cap-free
//    estimate), within a combined-standard-error band.
//
//  Every row is a mean over salted randomized-QMC replicates of ONE loaded
//  scene (SobolSamplerTestHooks), so the sd includes the QMC error.
//
//  DL-467: VCM's recurrence MIS must honour the same caps.  Its running
//    quantities reserved density for every strategy whatever the caps, so
//    at (1,1) on Row A's box VCM read 0.0643 against BDPT's cap-invariant
//    0.0839.  Now VCM gets the same rows: Row A at the same (a, b) splits,
//    gated against each other AND against BDPT's group mean (VCM is
//    balance-heuristic, BDPT power-2, so only the estimated integral is
//    shared), and Row B's fog box (whose delta shell turns merging on, so
//    the merge weights' windows are exercised too).
//
//  DL-467 (3): PT's per-type caps.  At a vertex whose BSDF continuation
//    would exceed `max_diffuse_bounce`, PT used to DROP the continuation
//    while NEE there kept its MIS weight against it, losing the
//    BSDF-sampled share of that vertex's direct light.  The capped
//    continuation is now traced for its MIS-weighted emission only.  In
//    Row A's all-Lambertian box, PT at max_diffuse_bounce N then estimates
//    exactly the paths of at most N + 1 surfaces -- BDPT's (N + 1, 0):
//
//      Row C  PT max_diffuse_bounce 0 / 1 / 2  ==  BDPT (1,0) / (2,0) / (3,0).
//
//    Row C barely discriminates: its 1 x 1 emitter is small, so the
//    power heuristic gives the BSDF-sampled hit almost no weight and the
//    lost share is ~0.03 %.  The discriminating row is one where BSDF
//    sampling dominates:
//
//      Row D  a lone Lambertian quad (albedo 0.8) under a uniform unit
//             environment, filling the frame: nothing can interreflect, so
//             the image is 0.8 at EVERY max_diffuse_bounce, including 0.
//             Gated on RGB PT (closed form) and on spectral PT with
//             `hwss TRUE` (max_diffuse_bounce 0 == unlimited).
//
//  DL-471: per-type caps are per PATH in BDPT / VCM / MLT too (they were
//    per SUBPATH, so a joined path could carry ~2N + 2 vertices of the
//    type, and the MIS weights ignored them).  BDPTUtilities::
//    JoinedTypeCapStatus counts the lobe types of the joined path's
//    x_1 .. x_{K-1} (x_K, the vertex next to the light, free unless its
//    scatter is delta or it has no BSDF -- PT's rule), only caps below
//    max_eye_depth + max_light_depth can bind, and BDPT / MLT drop a
//    strategy whose counted endpoint's material has several possible lobe
//    types one of which is capped (IMaterial::ConnectionScatterTypes).
//
//      Row F  open Lambertian corner (floor + back wall, small area light,
//             black surround): BDPT (8,8) and VCM (8,8) at
//             max_diffuse_bounce 0 / 1 == PT at the same cap.  Pre-fix the
//             review measured BDPT +2.97 % at 0.
//      Row G  the same corner in `ggx_material` (a diffuse AND a glossy
//             lobe, so no declared type), all walls and (G2) the back wall
//             only: BDPT (which drops the strategies with such a counted
//             endpoint) and VCM (which estimates such a path with S0 + NEE
//             alone) == PT under max_glossy_bounce / max_diffuse_bounce.
//      Row H  a point-light caustic onto a GGX / Lambertian floor (only
//             light tracing, connections and merges reach it): a cap that
//             cannot bind or cannot apply to the floor's lobes equals the
//             no-cap render (the first cut read 0.71); since DL-481 a
//             binding glossy cap keeps the caustic (0.71 -> 0.97: the
//             no-cap image less glossy-labelled bounces: floor lobe + glass reflections).
//      Row I  DL-481's exact red-proof: an omni light INSIDE a glass
//             sphere over a Ward / Phong floor under max_glossy_bounce 0
//             equals a Lambertian floor of the same rd under the same cap
//             (BDPT, VCM, RGB and hwss TRUE; 0 before DL-481).
//      Row J  an area light inside glass over a GGX floor: BDPT / VCM ==
//             PT under a binding glossy or diffuse cap (DL-481).
//      Row P  a brute-force partition check on synthetic paths: with caps,
//             MISWeight over every strategy that evaluates a nonzero
//             contribution sums to exactly 1 for a path within the caps
//             and to 0 for one over them, for single-type, undeclared-type
//             and delta vertices, and at the free x_K.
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

protected:
	virtual ~CapturingRasterizerOutput() {}

public:
	virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}

	virtual void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
	{
		pixels.resize( img.GetWidth() * img.GetHeight() );
		for( unsigned int y = 0; y < img.GetHeight(); y++ ) {
			for( unsigned int x = 0; x < img.GetWidth(); x++ ) {
				pixels[y * img.GetWidth() + x] = img.GetPEL( x, y );
			}
		}
	}
};

struct Stats
{
	double mean;
	double sd;		///< sd of ONE replicate
	int n;
	bool ok;
	std::vector<std::uint64_t> hashes{};
	double se() const { return n > 0 ? sd / std::sqrt( double( n ) ) : 0; }
};

//! `singleThread`: pixel-hash identity checks need it.  Multi-threaded
//! BDPT/VCM renders are not bit-reproducible run to run (splat commit
//! order and the per-worker fallback RNG; docs/AUTO_RASTERIZER_DESIGN.md),
//! so two otherwise identical MT renders can differ in the last bits.
static Stats RenderStatsSalted( const std::string& sceneText, int n, unsigned int seedBase,
	bool singleThread = false )
{
	Stats st = { 0, 0, n, false };
	char path[1024];
	std::snprintf( path, sizeof(path), "%s/bdpt_depthcap_mis_%d.RISEscene",
		RISE::TestSupport::ScratchBaseDir().c_str(), static_cast<int>(::getpid()) );
	{
		std::ofstream ofs( path );
		if( !ofs.is_open() ) return st;
		ofs << sceneText;
	}
	std::srand(seedBase);
	GlobalRNG()=RandomNumberGenerator(seedBase);
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) { std::remove( path ); return st; }
	if( !pJob->LoadAsciiSceneViaCst( path ) ) { safe_release( pJob ); std::remove( path ); return st; }
	std::remove( path );
	pJob->RemoveRasterizerOutputs();
	CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
	GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	pJob->GetRasterizer()->AddRasterizerOutput( pCap );
	if( singleThread ) {
		Rasterizer* pRas = dynamic_cast<Rasterizer*>( pJob->GetRasterizer() );
		if( !pRas ) { safe_release( pCap ); safe_release( pJob ); return st; }
		pRas->ForTest_SetThreadCountOverride( 1 );
	}

	std::vector<double> v;
	bool ok = true;
	for( int i = 0; i < n && ok; i++ ) {
		SobolSamplerTestHooks::ValueSalt().store(
			SobolSequence::HashCombine( seedBase + unsigned(i), 0x351u ) );
		std::srand( seedBase + unsigned(i) );
		GlobalRNG()=RandomNumberGenerator(seedBase+unsigned(i));
		if( !pJob->Rasterize() || pCap->pixels.empty() ) { ok = false; break; }
		double sum = 0;
		for( const RISEColor& c : pCap->pixels ) sum += ( c.base.r + c.base.g + c.base.b ) / 3.0;
		std::uint64_t hash=14695981039346656037ull;
		for(const RISEColor& c:pCap->pixels) for(double x:{c.base.r,c.base.g,c.base.b,c.a}) {
			std::uint64_t bits;std::memcpy(&bits,&x,sizeof(bits));hash=(hash^bits)*1099511628211ull;
		}
		st.hashes.push_back(hash);
		if(std::getenv("RISE_CAP_HASH")) std::printf("CAP_HASH seed=%u replicate=%d hash=%016llx\n",seedBase,i,static_cast<unsigned long long>(hash));
		const double m = sum / double( pCap->pixels.size() );
		if( !std::isfinite( m ) ) { ok = false; break; }
		v.push_back( m );
	}
	SobolSamplerTestHooks::ValueSalt().store( 0u );
	safe_release( pCap );
	safe_release( pJob );
	if( !ok || n < 1 ) return st;
	for( double x : v ) st.mean += x;
	st.mean /= double( n );
	if( n > 1 ) {
		double var = 0;
		for( double x : v ) var += ( x - st.mean ) * ( x - st.mean );
		st.sd = std::sqrt( var / double( n - 1 ) );
	}
	st.ok = true;
	return st;
}

static int Repeats()
{
	const char* e = std::getenv( "RISE_DL351_REPEATS" );
	const int n = e ? std::atoi( e ) : 4;
	return n >= 2 ? n : 2;
}

//////////////////////////////////////////////////////////////////////
// Row A scene: closed 4x4x4 Lambertian box, camera inside, small area
// luminaire under the ceiling (BDPTEyeDepthConsistencyTest's box).
//////////////////////////////////////////////////////////////////////
static std::string Wall( const char* name, const char* a, const char* b, const char* c, const char* d,
	const char* mat )
{
	std::string s = "clippedplane_geometry\n{\n\tname ";
	s += name; s += "_g\n\tpta "; s += a; s += "\n\tptb "; s += b;
	s += "\n\tptc "; s += c; s += "\n\tptd "; s += d; s += "\n}\n";
	s += "standard_object\n{\n\tname "; s += name; s += "\n\tgeometry "; s += name;
	s += "_g\n\tmaterial "; s += mat; s += "\n}\n\n";
	return s;
}

static std::string BoxScene( const std::string& rasterizerChunk )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"film\n{\n\twidth 12\n\theight 12\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 1.5\n\tlookat 0 0 -1\n\tup 0 1 0\n\tfov 60.0\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_diffuse\n\tcolor 0.7 0.7 0.7\n}\n\n"
		"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_diffuse\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_lum\n\tcolor 20.0 20.0 20.0\n}\n\n"
		"lambertian_luminaire_material\n{\n\tname mat_lum\n\texitance pnt_lum\n\tscale 1.0\n\tmaterial none\n}\n\n";
	s += Wall( "floor",   "-2 -2 -2", "2 -2 -2", "2 -2 2",  "-2 -2 2", "mat_diffuse" );
	s += Wall( "ceiling", "-2 2 -2",  "-2 2 2",  "2 2 2",   "2 2 -2",  "mat_diffuse" );
	s += Wall( "back",    "-2 -2 -2", "-2 2 -2", "2 2 -2",  "2 -2 -2", "mat_diffuse" );
	s += Wall( "front",   "-2 -2 2",  "2 -2 2",  "2 2 2",   "-2 2 2",  "mat_diffuse" );
	s += Wall( "left",    "-2 -2 -2", "-2 -2 2", "-2 2 2",  "-2 2 -2", "mat_diffuse" );
	s += Wall( "right",   "2 -2 -2",  "2 2 -2",  "2 2 2",   "2 -2 2",  "mat_diffuse" );
	// One-sided panel facing down (doublesided FALSE: DL-320).
	s += "clippedplane_geometry\n{\n\tname lum_g\n\tpta -0.5 1.99 -0.5\n\tptb 0.5 1.99 -0.5\n"
	     "\tptc 0.5 1.99 0.5\n\tptd -0.5 1.99 0.5\n\tdoublesided FALSE\n}\n"
	     "standard_object\n{\n\tname lum\n\tgeometry lum_g\n\tmaterial mat_lum\n}\n\n";
	s += rasterizerChunk;
	return s;
}

static std::string BDPTChunk( unsigned int eyeDepth, unsigned int lightDepth, unsigned int spp )
{
	char buf[512];
	std::snprintf( buf, sizeof(buf),
		"bdpt_pel_rasterizer\n{\n\tmax_eye_depth %u\n\tmax_light_depth %u\n\tsamples %u\n"
		"\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", eyeDepth, lightDepth, spp );
	return buf;
}

static std::string VCMChunk( unsigned int eyeDepth, unsigned int lightDepth, unsigned int spp )
{
	char buf[512];
	std::snprintf( buf, sizeof(buf),
		"vcm_pel_rasterizer\n{\n\tmax_eye_depth %u\n\tmax_light_depth %u\n\tsamples %u\n"
		"\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", eyeDepth, lightDepth, spp );
	return buf;
}

static void Print( const char* label, const Stats& s )
{
	std::printf( "    %-28s mean %.6f  sd %.6f  se %.6f  (n=%d)\n", label, s.mean, s.sd, s.se(), s.n );
}

// |a - b| within k combined standard errors, plus a small relative floor
// for the QMC replicate sd's own estimation error at small n.
static bool Agree( const Stats& a, const Stats& b, double k, double relFloor )
{
	const double se = std::sqrt( a.se() * a.se() + b.se() * b.se() );
	return std::fabs( a.mean - b.mean ) <= k * se + relFloor * 0.5 * ( a.mean + b.mean );
}

static void RowA()
{
	std::cout << "--- Row A: closed Lambertian box, image depends on max_eye_depth + max_light_depth only ---" << std::endl;
	const int n = Repeats();
	const unsigned int spp = 16;
	struct Cfg { unsigned int a, b; const char* label; };
	const Cfg sum2[] = { { 2, 0, "BDPT (2,0)" }, { 1, 1, "BDPT (1,1)" }, { 0, 2, "BDPT (0,2)" } };
	unsigned int seed = 3510u;
	Stats st[3];
	for( int k = 0; k < 3; k++ ) {
		st[k] = RenderStatsSalted( BoxScene( BDPTChunk( sum2[k].a, sum2[k].b, spp ) ), n, seed );
		seed += 100u;
		Check( st[k].ok, std::string( sum2[k].label ) + ": rendered" );
		Print( sum2[k].label, st[k] );
	}
	for( int k = 1; k < 3; k++ ) {
		Check( Agree( st[0], st[k], 4.0, 0.01 ),
			std::string( sum2[k].label ) + " agrees with " + sum2[0].label + " (same a + b)" );
	}
	const double bdptGroupMean = ( st[0].mean + st[1].mean + st[2].mean ) / 3.0;
	const Stats bdptRef = st[0];

	// DL-467: VCM over the same splits.
	const Cfg vsum2[] = { { 2, 0, "VCM (2,0)" }, { 1, 1, "VCM (1,1)" }, { 0, 2, "VCM (0,2)" } };
	Stats vst[3];
	for( int k = 0; k < 3; k++ ) {
		vst[k] = RenderStatsSalted( BoxScene( VCMChunk( vsum2[k].a, vsum2[k].b, spp ) ), n, seed );
		seed += 100u;
		Check( vst[k].ok, std::string( vsum2[k].label ) + ": rendered" );
		Print( vsum2[k].label, vst[k] );
	}
	for( int k = 1; k < 3; k++ ) {
		Check( Agree( vst[0], vst[k], 4.0, 0.01 ),
			std::string( vsum2[k].label ) + " agrees with " + vsum2[0].label + " (same a + b)" );
	}
	for( int k = 0; k < 3; k++ ) {
		Stats ref = bdptRef;
		ref.mean = bdptGroupMean;
		Check( Agree( vst[k], ref, 4.0, 0.015 ),
			std::string( vsum2[k].label ) + " agrees with BDPT at the same a + b" );
	}

	// At (32, 32) BDPT must agree with PT -- the cap-free estimate.
	const Stats big = RenderStatsSalted( BoxScene( BDPTChunk( 32, 32, spp ) ), n, seed + 300u );
	Print( "BDPT (32,32)", big );
	const Stats pt = RenderStatsSalted( BoxScene(
		"pathtracing_pel_rasterizer\n{\n\tsamples 16\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n" ), n, seed + 200u );
	Print( "PT", pt );
	Check( big.ok && pt.ok && Agree( big, pt, 4.0, 0.01 ), "BDPT (32,32) agrees with PT within 4 combined se" );
}

//////////////////////////////////////////////////////////////////////
// Row B scene: MediumInsideOutsideInvariantTest's env-lit box -- an
// index-matched delta-pass-through shell with an absorbing+scattering
// interior medium and a Lambertian floor inside, camera outside.
//////////////////////////////////////////////////////////////////////
static std::string FogBoxScene( const std::string& rasterizerBody )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"film\n{\n\twidth 12\n\theight 12\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 2.0001\n\tlookat 0 -1.0 0\n\tup 0 1 0\n\tfov 50.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_env\n\tcolor 1.0 1.0 1.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_floor\n\tcolor 0.8 0.8 0.8\n}\n\n"
		"lambertian_material\n{\n\tname mat_floor\n\treflectance pnt_floor\n}\n\n"
		"homogeneous_medium\n{\n\tname med\n"
		"\tabsorption 0.3 0.3 0.3\n\tscattering 0.7 0.7 0.7\n\tphase isotropic\n}\n\n"
		"dielectric_material\n{\n\tname mat_shell\n\ttau 1.0 1.0 1.0\n"
		"\tior 1.0\n\tscattering 1000000.0\n}\n\n"
		"box_geometry\n{\n\tname shell_box\n\twidth 4.0\n\theight 4.0\n\tdepth 4.0\n}\n\n"
		"standard_object\n{\n\tname obj_shell\n\tgeometry shell_box\n"
		"\tmaterial mat_shell\n\tinterior_medium med\n}\n\n"
		"clippedplane_geometry\n{\n\tname floor_quad\n"
		"\tpta -1.9 -1.5 -1.9\n\tptb -1.9 -1.5 1.9\n\tptc 1.9 -1.5 1.9\n\tptd 1.9 -1.5 -1.9\n}\n\n"
		"standard_object\n{\n\tname obj_floor\n\tgeometry floor_quad\n\tmaterial mat_floor\n}\n\n";
	s += rasterizerBody;
	return s;
}

static std::string FogRasterizer( const char* kind, unsigned int eyeDepth, unsigned int lightDepth )
{
	char buf[512];
	if( std::string( kind ) == "pt" ) {
		std::snprintf( buf, sizeof(buf), "pathtracing_pel_rasterizer\n{\n\tsamples 16\n" );
	} else if( std::string( kind ) == "vcm" ) {
		std::snprintf( buf, sizeof(buf),
			"vcm_pel_rasterizer\n{\n\tmax_eye_depth %u\n\tmax_light_depth %u\n\tsamples 16\n",
			eyeDepth, lightDepth );
	} else {
		std::snprintf( buf, sizeof(buf),
			"bdpt_pel_rasterizer\n{\n\tmax_eye_depth %u\n\tmax_light_depth %u\n\tsamples 16\n",
			eyeDepth, lightDepth );
	}
	std::string s = buf;
	s += "\tpixel_filter box\n\toidn_denoise FALSE\n"
	     "\tradiance_map pnt_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
	return s;
}

static void RowB()
{
	std::cout << "--- Row B: env-lit fog box, max_eye_depth 20, max_light_depth swept ---" << std::endl;
	const int n = Repeats();
	const unsigned int lightDepths[] = { 0, 2, 20 };
	Stats st[3];
	unsigned int seed = 35100u;
	for( int k = 0; k < 3; k++ ) {
		st[k] = RenderStatsSalted( FogBoxScene( FogRasterizer( "bdpt", 20, lightDepths[k] ) ), n, seed );
		seed += 100u;
		char label[64];
		std::snprintf( label, sizeof(label), "BDPT (20,%u)", lightDepths[k] );
		Check( st[k].ok, std::string( label ) + ": rendered" );
		Print( label, st[k] );
	}
	for( int k = 0; k < 2; k++ ) {
		char label[96];
		std::snprintf( label, sizeof(label), "BDPT (20,%u) agrees with (20,20)", lightDepths[k] );
		Check( Agree( st[k], st[2], 4.0, 0.015 ), label );
	}
	const Stats pt = RenderStatsSalted( FogBoxScene( FogRasterizer( "pt", 0, 0 ) ), n, seed );
	Print( "PT", pt );
	Check( pt.ok && Agree( st[2], pt, 4.0, 0.015 ), "BDPT (20,20) agrees with PT within 4 combined se" );

	// DL-467: VCM over the same sweep.  The shell is a delta surface, so
	// merging is live here.  VCM's sd is larger (merging is consistent,
	// not unbiased), hence the wider relative floor.
	seed += 100u;
	Stats vst[3];
	for( int k = 0; k < 3; k++ ) {
		vst[k] = RenderStatsSalted( FogBoxScene( FogRasterizer( "vcm", 20, lightDepths[k] ) ), n, seed );
		seed += 100u;
		char label[64];
		std::snprintf( label, sizeof(label), "VCM (20,%u)", lightDepths[k] );
		Check( vst[k].ok, std::string( label ) + ": rendered" );
		Print( label, vst[k] );
	}
	for( int k = 0; k < 2; k++ ) {
		char label[96];
		std::snprintf( label, sizeof(label), "VCM (20,%u) agrees with (20,20)", lightDepths[k] );
		Check( Agree( vst[k], vst[2], 4.0, 0.025 ), label );
	}
	Check( pt.ok && Agree( vst[2], pt, 4.0, 0.025 ), "VCM (20,20) agrees with PT" );
}

//////////////////////////////////////////////////////////////////////
// Row C (DL-467): PT max_diffuse_bounce N == BDPT (N+1, 0) on Row A's box.
//////////////////////////////////////////////////////////////////////
static void RowC()
{
	std::cout << "--- Row C: PT max_diffuse_bounce N vs BDPT (N+1, 0), closed Lambertian box ---" << std::endl;
	const int n = Repeats();
	unsigned int seed = 46700u;
	for( unsigned int N = 0; N <= 1; N++ ) {
		char buf[512];
		std::snprintf( buf, sizeof(buf),
			"pathtracing_pel_rasterizer\n{\n\tsamples 16\n\tmax_diffuse_bounce %u\n"
			"\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", N );
		const Stats pt = RenderStatsSalted( BoxScene( buf ), n, seed );
		const Stats bd = RenderStatsSalted( BoxScene( BDPTChunk( N + 1, 0, 16 ) ), n, seed + 50u );
		seed += 100u;
		char lp[64], lb[64];
		std::snprintf( lp, sizeof(lp), "PT max_diffuse_bounce %u", N );
		std::snprintf( lb, sizeof(lb), "BDPT (%u,0)", N + 1 );
		Check( pt.ok && bd.ok, std::string( lp ) + ": rendered" );
		Print( lp, pt );
		Print( lb, bd );
		Check( Agree( pt, bd, 4.0, 0.01 ), std::string( lp ) + " agrees with " + lb );
	}

	// The HWSS loop's emission-only segment ends on this box's BSDF-less
	// luminaire, where the bundle would otherwise hand each lane to the
	// NM body: `hwss TRUE` must agree with the per-wavelength NM walk.
	{
		const unsigned int N = 0;
		Stats sp[2];
		for( int h = 0; h < 2; h++ ) {
			char buf[512];
			std::snprintf( buf, sizeof(buf),
				"pathtracing_spectral_rasterizer\n{\n\tsamples 16\n\tnmbegin 380\n\tnmend 720\n"
				"\tnum_wavelengths 8\n\tspectral_samples 1\n\thwss %s\n\tmax_diffuse_bounce %u\n"
				"\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", h ? "TRUE" : "FALSE", N );
			sp[h] = RenderStatsSalted( BoxScene( buf ), n, seed + 10u * unsigned( h ) );
			char l[64];
			std::snprintf( l, sizeof(l), "PT spectral hwss %s mdb %u", h ? "TRUE" : "FALSE", N );
			Print( l, sp[h] );
		}
		char l[96];
		std::snprintf( l, sizeof(l), "PT spectral mdb %u: hwss TRUE agrees with hwss FALSE", N );
		Check( sp[0].ok && sp[1].ok && Agree( sp[0], sp[1], 4.0, 0.015 ), l );
	}
}

//////////////////////////////////////////////////////////////////////
// Row D (DL-467): env-lit lone floor -- max_diffuse_bounce must not matter.
//////////////////////////////////////////////////////////////////////
static std::string EnvFloorScene( const std::string& rasterizerBody )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"film\n{\n\twidth 12\n\theight 12\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 3 0.001\n\tlookat 0 0 0\n\tup 0 0 -1\n\tfov 30.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_env\n\tcolor 1.0 1.0 1.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_floor\n\tcolor 0.8 0.8 0.8\n}\n\n"
		"lambertian_material\n{\n\tname mat_floor\n\treflectance pnt_floor\n}\n\n"
		"clippedplane_geometry\n{\n\tname floor_quad\n"
		"\tpta -4 0 -4\n\tptb -4 0 4\n\tptc 4 0 4\n\tptd 4 0 -4\n}\n\n"
		"standard_object\n{\n\tname obj_floor\n\tgeometry floor_quad\n\tmaterial mat_floor\n}\n\n";
	s += rasterizerBody;
	return s;
}

static std::string EnvFloorPT( bool spectral, unsigned int mdb )
{
	std::string s = spectral ?
		"pathtracing_spectral_rasterizer\n{\n\tsamples 16\n\tnmbegin 380\n\tnmend 720\n"
		"\tnum_wavelengths 8\n\tspectral_samples 1\n\thwss TRUE\n" :
		"pathtracing_pel_rasterizer\n{\n\tsamples 16\n";
	if( mdb != 0xFFFFFFFFu ) {
		char buf[64];
		std::snprintf( buf, sizeof(buf), "\tmax_diffuse_bounce %u\n", mdb );
		s += buf;
	}
	s += "\tpixel_filter box\n\toidn_denoise FALSE\n"
	     "\tradiance_map pnt_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
	return s;
}

static void RowD()
{
	std::cout << "--- Row D: env-lit lone Lambertian floor, max_diffuse_bounce must not matter ---" << std::endl;
	const int n = Repeats();
	unsigned int seed = 46800u;
	const unsigned int mdbs[] = { 0, 0xFFFFFFFFu };
	Stats pel[2], spec[2];
	for( int k = 0; k < 2; k++ ) {
		char lp[64], ls[64];
		if( mdbs[k] == 0xFFFFFFFFu ) {
			std::snprintf( lp, sizeof(lp), "PT unlimited" );
			std::snprintf( ls, sizeof(ls), "PT spectral hwss unlimited" );
		} else {
			std::snprintf( lp, sizeof(lp), "PT max_diffuse_bounce %u", mdbs[k] );
			std::snprintf( ls, sizeof(ls), "PT spectral hwss mdb %u", mdbs[k] );
		}
		pel[k] = RenderStatsSalted( EnvFloorScene( EnvFloorPT( false, mdbs[k] ) ), n, seed );
		spec[k] = RenderStatsSalted( EnvFloorScene( EnvFloorPT( true, mdbs[k] ) ), n, seed + 50u );
		seed += 100u;
		Check( pel[k].ok && spec[k].ok, std::string( lp ) + ": rendered" );
		Print( lp, pel[k] );
		Print( ls, spec[k] );
		Stats closed = { 0.8, 0, n, true };
		Check( Agree( pel[k], closed, 4.0, 0.005 ), std::string( lp ) + " equals the closed form 0.8" );
	}
	Check( Agree( spec[0], spec[1], 4.0, 0.005 ),
		std::string( "PT spectral hwss mdb 0 agrees with unlimited" ) );
}

//////////////////////////////////////////////////////////////////////
// Row E (DL-470): the MERGE's light-side window.  A glass sphere under
// a small one-sided area light casts a caustic (L S S D E) on a
// Lambertian floor; the camera sees the caustic and nothing of the
// sphere.  Strategies for the caustic: the t = 1 splat (light walk 3
// surfaces), the merge at the floor, and the eye hitting the light
// through the sphere (s = 0, eye walk 4 surfaces) -- so at
// max_eye_depth 1 / 2 / 3 the s = 0 strategy cannot be generated, and
// every merge there is at i <= max_eye_depth.  Before DL-470 the merge's
// wLight still reserved the s = 0 level (only its wCamera was windowed),
// so the caustic lost that share.  BDPT at the SAME caps estimates the
// same path set (VCM's merges reach no path its connections cannot here:
// the camera sees no specular surface), so it is the reference.
//   E2: three index-matched delta slabs in front of the lens make the
//   floor the eye's 7th surface: at the DEFAULT caps (8, 8) the merge at
//   i = 7 is the only caustic strategy (s = 0 needs 10, the splat is
//   blocked by the slabs), at (12, 8) s = 0 joins it -- same paths, so
//   VCM (8,8) == VCM (12,8) == PT (uncapped, s = 0 only).
//////////////////////////////////////////////////////////////////////
static std::string CausticScene( const std::string& rasterizerChunk, const bool slabs )
{
	std::string s =
		"RISE ASCII SCENE 7\n"
		"film\n"
		"{\n"
		"\twidth 16\n"
		"\theight 16\n"
		"}\n"
		"\n"
		"pinhole_camera\n"
		"{\n"
		"\tlocation 1.3 2.0 1.2\n"
		"\tlookat 1.0 0 0\n"
		"\tup 0 1 0\n"
		"\tfov 30.0\n"
		"}\n"
		"\n"
		"standard_shader\n"
		"{\n"
		"\tname global\n"
		"\tshaderop DefaultPathTracing\n"
		"}\n"
		"\n"
		"uniformcolor_painter\n"
		"{\n"
		"\tname pnt_floor\n"
		"\tcolor 0.8 0.8 0.8\n"
		"}\n"
		"\n"
		"lambertian_material\n"
		"{\n"
		"\tname mat_floor\n"
		"\treflectance pnt_floor\n"
		"}\n"
		"\n"
		"uniformcolor_painter\n"
		"{\n"
		"\tname pnt_lum\n"
		"\tcolor 30.0 30.0 30.0\n"
		"}\n"
		"\n"
		"lambertian_luminaire_material\n"
		"{\n"
		"\tname mat_lum\n"
		"\texitance pnt_lum\n"
		"\tscale 1.0\n"
		"\tmaterial none\n"
		"}\n"
		"\n"
		"dielectric_material\n"
		"{\n"
		"\tname glass\n"
		"\ttau 1.0 1.0 1.0\n"
		"\tior 1.5\n"
		"\tscattering 1000000.0\n"
		"}\n"
		"\n"
		"clippedplane_geometry\n"
		"{\n"
		"\tname floor_g\n"
		"\tpta -3 0 -3\n"
		"\tptb -3 0 3\n"
		"\tptc 3 0 3\n"
		"\tptd 3 0 -3\n"
		"}\n"
		"\n"
		"standard_object\n"
		"{\n"
		"\tname floor\n"
		"\tgeometry floor_g\n"
		"\tmaterial mat_floor\n"
		"}\n"
		"\n"
		"sphere_geometry\n"
		"{\n"
		"\tname sph_g\n"
		"\tradius 0.6\n"
		"}\n"
		"\n"
		"standard_object\n"
		"{\n"
		"\tname sph\n"
		"\tgeometry sph_g\n"
		"\tmaterial glass\n"
		"\tposition 0 1.0 0\n"
		"}\n"
		"\n"
		"clippedplane_geometry\n"
		"{\n"
		"\tname lum_g\n"
		"\tpta -1.5 3 -0.5\n"
		"\tptb -0.5 3 -0.5\n"
		"\tptc -0.5 3 0.5\n"
		"\tptd -1.5 3 0.5\n"
		"\tdoublesided FALSE\n"
		"}\n"
		"\n"
		"standard_object\n"
		"{\n"
		"\tname lum\n"
		"\tgeometry lum_g\n"
		"\tmaterial mat_lum\n"
		"}\n"
		"\n"
		"\n";
	if( slabs ) {
		s += "dielectric_material\n{\n\tname slabmat\n\ttau 1.0 1.0 1.0\n\tior 1.0\n\tscattering 1000000.0\n}\n\n";
		const double ys[3] = { 1.95, 1.90, 1.85 };
		for( int k = 0; k < 3; k++ ) {
			char buf[512];
			std::snprintf( buf, sizeof(buf),
				"box_geometry\n{\n\tname slab%d_g\n\twidth 0.8\n\theight 0.02\n\tdepth 0.8\n}\n\n"
				"standard_object\n{\n\tname slab%d\n\tgeometry slab%d_g\n\tmaterial slabmat\n\tposition 1.27 %.2f 1.02\n}\n\n",
				k, k, k, ys[k] );
			s += buf;
		}
	}
	s += rasterizerChunk;
	return s;
}

static void RowE()
{
	std::cout << "--- Row E: caustic box, VCM merge window (DL-470) ---" << std::endl;
	const int n = Repeats();
	const unsigned int spp = 32;
	unsigned int seed = 4700u;
	const unsigned int eyeCaps[] = { 1, 8 };
	for( unsigned int a : eyeCaps ) {
		char lb[64], lv[64];
		std::snprintf( lb, sizeof(lb), "BDPT (%u,8)", a );
		std::snprintf( lv, sizeof(lv), "VCM (%u,8)", a );
		const Stats b = RenderStatsSalted( CausticScene( BDPTChunk( a, 8, spp ), false ), n, seed );
		seed += 100u;
		const Stats v = RenderStatsSalted( CausticScene( VCMChunk( a, 8, spp ), false ), n, seed );
		seed += 100u;
		Print( lb, b );
		Print( lv, v );
		std::printf( "    VCM/BDPT %.4f\n", b.mean > 0 ? v.mean / b.mean : 0.0 );
		Check( b.ok && v.ok, std::string( lv ) + ": rendered" );
		Check( b.ok && v.ok && Agree( v, b, 4.0, 0.025 ), std::string( lv ) + " agrees with " + lb );
	}

	// E2: default caps with the floor at eye depth 7.
	const Stats v8 = RenderStatsSalted( CausticScene( VCMChunk( 8, 8, spp ), true ), n, seed );
	seed += 100u;
	const Stats pt = RenderStatsSalted( CausticScene(
		"pathtracing_pel_rasterizer\n{\n\tsamples 64\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", true ), n, seed );
	Print( "slabs VCM (8,8)", v8 );
	Print( "slabs PT", pt );
	std::printf( "    VCM(8,8)/PT %.4f\n", pt.mean > 0 ? v8.mean / pt.mean : 0.0 );
	Check( v8.ok && pt.ok, "slabs: rendered" );
	Check( v8.ok && pt.ok && Agree( v8, pt, 4.0, 0.025 ), "slabs: VCM (8,8) agrees with PT" );
}

//////////////////////////////////////////////////////////////////////
// Row F / G (DL-471): an open corner -- floor and back wall, a small
// one-sided area light above, nothing else (escapes are black).
//////////////////////////////////////////////////////////////////////
//! `walls`: 0 all Lambertian, 1 all GGX, 2 GGX back wall over a Lambertian floor.
static std::string CornerScene( const std::string& rasterizerChunk, const int walls )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"film\n{\n\twidth 12\n\theight 12\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0.6 2.5\n\tlookat 0 -0.4 -1.5\n\tup 0 1 0\n\tfov 55.0\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_diffuse\n\tcolor 0.7 0.7 0.7\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.6 0.6 0.6\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_lum\n\tcolor 20.0 20.0 20.0\n}\n\n"
		"lambertian_luminaire_material\n{\n\tname mat_lum\n\texitance pnt_lum\n\tscale 1.0\n\tmaterial none\n}\n\n";
	s += "ggx_material\n{\n\tname mat_ggx\n\trd pnt_diffuse\n\trs pnt_rs\n\talphax 0.3\n\talphay 0.3\n"
	     "\tfresnel_mode schlick_f0\n}\n\n";
	s += "lambertian_material\n{\n\tname mat_lam\n\treflectance pnt_diffuse\n}\n\n";
	s += Wall( "floor", "-2 -1 -3", "-2 -1 1", "2 -1 1", "2 -1 -3", walls == 1 ? "mat_ggx" : "mat_lam" );
	s += Wall( "back",  "-2 -1 -3", "2 -1 -3", "2 3 -3", "-2 3 -3", walls == 0 ? "mat_lam" : "mat_ggx" );
	s += "clippedplane_geometry\n{\n\tname lum_g\n\tpta -0.5 2 -1.5\n\tptb 0.5 2 -1.5\n"
	     "\tptc 0.5 2 -0.5\n\tptd -0.5 2 -0.5\n\tdoublesided FALSE\n}\n"
	     "standard_object\n{\n\tname lum\n\tgeometry lum_g\n\tmaterial mat_lum\n}\n\n";
	s += rasterizerChunk;
	return s;
}

//! `kind` 0 PT, 1 BDPT (8,8), 2 VCM (8,8); `capLine` e.g. "\tmax_diffuse_bounce 0\n".
static std::string CappedChunk( const int kind, const std::string& capLine, const unsigned int spp )
{
	const char* names[] = { "pathtracing_pel_rasterizer", "bdpt_pel_rasterizer", "vcm_pel_rasterizer" };
	char buf[512];
	std::snprintf( buf, sizeof(buf), "%s\n{\n%s\tsamples %u\n%s\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n",
		names[kind], kind == 0 ? "" : "\tmax_eye_depth 8\n\tmax_light_depth 8\n", spp, capLine.c_str() );
	return buf;
}

static void CornerRow( const char* rowName, const int walls, const char* capName, const unsigned int capValue,
	unsigned int& seed )
{
	const int n = Repeats();
	char cap[96];
	std::snprintf( cap, sizeof(cap), "\t%s %u\n", capName, capValue );
	const Stats pt = RenderStatsSalted( CornerScene( CappedChunk( 0, cap, 32 ), walls ), n, seed );
	const Stats bd = RenderStatsSalted( CornerScene( CappedChunk( 1, cap, 16 ), walls ), n, seed + 30u );
	const Stats vc = RenderStatsSalted( CornerScene( CappedChunk( 2, cap, 16 ), walls ), n, seed + 60u );
	seed += 100u;
	char lp[96], lb[96], lv[96];
	std::snprintf( lp, sizeof(lp), "%s PT %s %u", rowName, capName, capValue );
	std::snprintf( lb, sizeof(lb), "%s BDPT %s %u", rowName, capName, capValue );
	std::snprintf( lv, sizeof(lv), "%s VCM %s %u", rowName, capName, capValue );
	Check( pt.ok && bd.ok && vc.ok, std::string( lp ) + ": rendered" );
	Print( lp, pt );
	Print( lb, bd );
	Print( lv, vc );
	std::printf( "    BDPT/PT %.4f  VCM/PT %.4f\n", pt.mean > 0 ? bd.mean / pt.mean : 0.0, pt.mean > 0 ? vc.mean / pt.mean : 0.0 );
	Check( pt.ok && bd.ok && Agree( bd, pt, 4.0, 0.01 ), std::string( lb ) + " agrees with PT" );
	Check( pt.ok && vc.ok && Agree( vc, pt, 4.0, 0.01 ), std::string( lv ) + " agrees with PT" );
}

static void RowF()
{
	std::cout << "--- Row F: open Lambertian corner, per-type cap per PATH (DL-471) ---" << std::endl;
	unsigned int seed = 47100u;
	CornerRow( "F", 0, "max_diffuse_bounce", 0, seed );
	CornerRow( "F", 0, "max_diffuse_bounce", 1, seed );
}

static void RowG()
{
	std::cout << "--- Row G: GGX corner (several lobe types: priced by the DL-481 per-label split) ---" << std::endl;
	unsigned int seed = 47200u;
	CornerRow( "G", 1, "max_glossy_bounce", 0, seed );
	CornerRow( "G", 1, "max_diffuse_bounce", 0, seed );
}

//////////////////////////////////////////////////////////////////////
// Row H (DL-471 review P1): a point-light caustic -- omni light, glass
// sphere, floor, the camera above.  Light tracing, connections and merges
// are its only strategies (the eye cannot hit a point light, NEE cannot
// see it through the glass), so a strategy exclusion at the floor loses
// it.  A cap that cannot bind (max_transmission_bounce 100 at depths
// 10 + 10) or cannot apply to the floor's lobes (max_translucent_bounce 0
// on GGX: diffuse + glossy only) must render exactly the no-cap image; the
// first-cut DL-471 read GGX VCM 0.711 of it (caustic centre 0.025).
// A cap that binds on a floor lobe (max_glossy_bounce 0 on GGX) still
// loses the caustic: DL-481, pinned here so a fix shows up.
//////////////////////////////////////////////////////////////////////
static std::string PointCausticScene( const std::string& rasterizerChunk, const bool ggxFloor )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"film\n{\n\twidth 16\n\theight 16\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 3 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_d\n\tcolor 0.7 0.7 0.7\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.04 0.04 0.04\n}\n\n"
		"ggx_material\n{\n\tname mat_ggx\n\trd pnt_d\n\trs pnt_rs\n\talphax 0.3\n\talphay 0.3\n\tfresnel_mode schlick_f0\n}\n\n"
		"lambertian_material\n{\n\tname mat_lam\n\treflectance pnt_d\n}\n\n"
		"dielectric_material\n{\n\tname mat_glass\n\ttau 1.0 1.0 1.0\n\tior 1.5\n\tscattering 1000000.0\n}\n\n"
		"clippedplane_geometry\n{\n\tname floor_g\n\tpta -2 0 -2\n\tptb -2 0 2\n\tptc 2 0 2\n\tptd 2 0 -2\n}\n\n";
	s += std::string( "standard_object\n{\n\tname floor\n\tgeometry floor_g\n\tmaterial " ) +
		( ggxFloor ? "mat_ggx" : "mat_lam" ) + "\n}\n\n";
	s += "sphere_geometry\n{\n\tname sph\n\tradius 0.5\n}\n\n"
		"standard_object\n{\n\tname ball\n\tgeometry sph\n\tposition 0 1.0 0\n\tmaterial mat_glass\n}\n\n"
		"omni_light\n{\n\tname key\n\tpower 50.0\n\tcolor 1 1 1\n\tposition 0 2.5 0\n}\n\n";
	s += rasterizerChunk;
	return s;
}

static std::string PointCausticChunk( const char* kind, const std::string& capLine )
{
	char buf[512];
	std::snprintf( buf, sizeof(buf), "%s_pel_rasterizer\n{\n\tmax_eye_depth 10\n\tmax_light_depth 10\n"
		"\tsamples 16\n%s\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", kind, capLine.c_str() );
	return buf;
}

static void RowH()
{
	std::cout << "--- Row H: point-light caustic onto GGX floor, inert & binding caps (DL-471/481) ---" << std::endl;
	const int n = Repeats();
	unsigned int seed = 47300u;
	const char* kinds[] = { "bdpt", "vcm" };
	Stats glossy0Bdpt = { 0, 0, 0, false };
	for( const char* kind : kinds ) {
		const Stats none = RenderStatsSalted( PointCausticScene( PointCausticChunk( kind, "" ), true ), n, seed );
		seed += 100u;
		char l0[96];
		std::snprintf( l0, sizeof(l0), "%s GGX no cap", kind );
		Print( l0, none );
		const char* caps[] = { "\tmax_translucent_bounce 0\n", "\tmax_glossy_bounce 100\n" };
		const char* capNames[] = { "max_translucent_bounce 0", "max_glossy_bounce 100" };
		for( int c = 0; c < 2; c++ ) {
			const Stats st = RenderStatsSalted( PointCausticScene( PointCausticChunk( kind, caps[c] ), true ), n, seed );
			seed += 100u;
			char l[128];
			std::snprintf( l, sizeof(l), "%s GGX %s", kind, capNames[c] );
			Print( l, st );
			std::printf( "    ratio to no cap %.4f\n", none.mean > 0 ? st.mean / none.mean : 0.0 );
			Check( none.ok && st.ok && Agree( st, none, 4.0, 0.01 ), std::string( l ) + " equals the no-cap render" );
		}
		{
			const Stats st = RenderStatsSalted( PointCausticScene( PointCausticChunk( kind, "\tmax_glossy_bounce 0\n" ), true ), n, seed );
			seed += 100u;
			char l[128];
			std::snprintf( l, sizeof(l), "%s GGX max_glossy_bounce 0 (DL-481)", kind );
			Print( l, st );
			const double ratio = none.mean > 0 ? st.mean / none.mean : 0.0;
			std::printf( "    ratio to no cap %.4f (no-cap less glossy-labelled bounces: floor glossy lobe + glass reflections)\n", ratio );
			// The cap can only remove energy, but the deficit it removes is
			// small (n = 32 repeats: BDPT 0.962 +- 0.006, VCM 0.974 +- 0.006
			// of the no-cap image) against a per-render VCM sd of 2-4%, so
			// at the default n = 4 a bare `st.mean < none.mean` is a coin
			// flip on the realization (the inert max_glossy_bounce 100 cap
			// itself reads 1.009 there).  Bound it by what n can resolve.
			const double capSe = std::sqrt( st.se() * st.se() + none.se() * none.se() );
			Check( none.ok && st.ok && ratio > 0.93 && st.mean < none.mean + 3.0 * capSe,
				std::string( l ) + ": the caustic survives (ratio in (0.93, 1 + 3 combined se))" );
			if( kind == std::string( "bdpt" ) ) {
				glossy0Bdpt = st;
			} else if( glossy0Bdpt.ok ) {
				Check( st.ok && Agree( st, glossy0Bdpt, 4.0, 0.01 ),
					std::string( l ) + ": VCM agrees with BDPT" );
			}
		}
	}
}

//////////////////////////////////////////////////////////////////////
// Row I (DL-481): the exact red-proof.  An omni light INSIDE a glass
// sphere over a floor: every path reaches the floor through the delta
// glass, so the floor is never the free x_K and its lobe always counts.
// Under max_glossy_bounce 0 the floor may scatter only through its
// DIFFUSE lobe, so a floor whose diffuse-labelled lobe is exactly
// rd / pi (ward_isotropic_material with rd + rs < 1 -- the DL-310
// coupling min(rd, 1 - rs) is then rd -- and isotropic_phong_material,
// both with no multiscatter lobe) must render EXACTLY like a
// lambertian_material floor of reflectance rd under the SAME cap.  The
// glass's own delta reflections (eRayReflection) are counted in both
// renders alike, and the Lambertian floor has one declared type, so its
// estimate does not use the DL-481 split at all: it is an independent
// reference.  Light tracing, connections and merges are the only
// strategies (the eye cannot hit a point light, NEE cannot see it
// through the glass), so before DL-481 the multi-lobe floor read ~0.
// RGB and HWSS spectral (companion wavelengths) alike.
//////////////////////////////////////////////////////////////////////
static std::string EnclosedPointScene( const std::string& rasterizerChunk, const int floorKind )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"film\n{\n\twidth 14\n\theight 14\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 3 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_d\n\tcolor 0.7 0.5 0.3\n\tcolorspace Rec709RGB_Linear\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.2 0.2 0.2\n\tcolorspace Rec709RGB_Linear\n}\n\n"
		"lambertian_material\n{\n\tname mat_floor\n\treflectance pnt_d\n}\n\n";
	std::string floorMat;
	if( floorKind == 0 ) {
		floorMat = "mat_floor";
	} else if( floorKind == 1 ) {
		s += "ward_isotropic_material\n{\n\tname mat_multi\n\trd pnt_d\n\trs pnt_rs\n\talpha 0.2\n}\n\n";
		floorMat = "mat_multi";
	} else if( floorKind == 2 ) {
		s += "isotropic_phong_material\n{\n\tname mat_multi\n\trd pnt_d\n\trs pnt_rs\n\tN 20\n}\n\n";
		floorMat = "mat_multi";
	}
	if(floorKind == 3) {
		s += "weave_material\n{\n name mat_multi\n fabric linen\n warp_color pnt_d\n weft_color pnt_d\n gap 0\n transmission none\n}\n";
		floorMat="mat_multi";
	} else if(floorKind == 4) {
		s += "hair_material\n{\n name mat_multi\n sigma_a 0.1\n beta_m 0.3\n beta_n 0.3\n}\n";
		floorMat="mat_multi";
	}

	if(floorKind == 5) {
		s += "uniformcolor_painter\n{\n name pnt_black\n color 0 0 0\n colorspace Rec709RGB_Linear\n}\n\nfabric_material\n{\n name mat_multi\n base mat_floor\n sheen_color pnt_black\n sheen_roughness 0.3\n weave_rotation 0\n}\n";
		floorMat="mat_multi";
	}
	if(floorKind == 6) {
        s += "coated_material\n{\n name mat_multi\n base mat_floor\n coat_weight 0\n coat_ior 1.5\n coat_roughness 0.3\n}\n";
        floorMat="mat_multi";
    }
	s += "dielectric_material\n{\n\tname mat_glass\n\ttau 1.0 1.0 1.0\n\tior 1.5\n\tscattering 1000000.0\n}\n\n"
		"clippedplane_geometry\n{\n\tname floor_g\n\tpta -2 0 -2\n\tptb -2 0 2\n\tptc 2 0 2\n\tptd 2 0 -2\n}\n\n";
	s += "standard_object\n{\n\tname floor\n\tgeometry floor_g\n\tmaterial " + floorMat + "\n}\n\n";
	s += "sphere_geometry\n{\n\tname sph\n\tradius 0.5\n}\n\n"
		"standard_object\n{\n\tname ball\n\tgeometry sph\n\tposition 0 1.0 0\n\tmaterial mat_glass\n}\n\n"
		"omni_light\n{\n\tname key\n\tpower 50.0\n\tcolor 1 1 1\n\tposition 0 1.0 0\n}\n\n";
	s += rasterizerChunk;
	return s;
}

//! `kind`: "bdpt_pel", "vcm_pel", "bdpt_spectral", "vcm_spectral" (the
//! spectral ones with hwss TRUE).
static std::string EnclosedChunk( const std::string& kind, const std::string& capLine )
{
	const bool spectral = kind.find( "spectral" ) != std::string::npos;
	char buf[640];
	std::snprintf( buf, sizeof(buf), "%s_rasterizer\n{\n\tmax_eye_depth 10\n\tmax_light_depth 10\n"
		"\tsamples %u\n%s%s\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", kind.c_str(), spectral ? 32u : 16u,
		spectral ? "\thwss TRUE\n" : "", capLine.c_str() );
	return buf;
}

static void RowI()
{
	std::cout << "--- Row I: omni light inside glass over a multi-lobe floor, max_glossy_bounce 0 == Lambertian twin (DL-481) ---" << std::endl;
	const int n = Repeats();
	unsigned int seed = 48100u;
	const char* kinds[] = { "bdpt_pel", "vcm_spectral" };
	for( const char* kind : kinds ) {
		const Stats twin = RenderStatsSalted( EnclosedPointScene( EnclosedChunk( kind, "\tmax_glossy_bounce 0\n" ), 0 ), n, seed );
		seed += 100u;
		char lt[128];
		std::snprintf( lt, sizeof(lt), "%s Lambertian twin", kind );
		Print( lt, twin );
		Check( twin.ok && twin.mean > 1e-3, std::string( lt ) + ": rendered and lit" );
		const Stats st = RenderStatsSalted( EnclosedPointScene( EnclosedChunk( kind, "\tmax_glossy_bounce 0\n" ), 1 ), n, seed );
		seed += 100u;
		char l[128];
		std::snprintf( l, sizeof(l), "%s ward_isotropic", kind );
		Print( l, st );
		std::printf( "    ratio to the Lambertian twin %.4f\n", twin.mean > 0 ? st.mean / twin.mean : 0.0 );
		Check( twin.ok && st.ok && Agree( st, twin, 4.0, 0.01 ), std::string( l ) + " under max_glossy_bounce 0 == the Lambertian twin" );
	}
}

// DL-502: aggregate-weighted weave draws need a density-share split.
// An area emitter inside the shell lets native PT price the cap by its
// sampled labels, independently of the bidirectional endpoint split.
static std::string WeaveAreaScene(const std::string& chunk) {
    std::string text=EnclosedPointScene(chunk,3);
    const auto begin=text.find("omni_light\n"), end=text.find("}\n\n",begin);
    text.replace(begin,end+3-begin,
        "sphere_geometry\n{\n name emitter_g\n radius 0.15\n}\n"
        "uniformcolor_painter\n{\n name emission_p\n color 20 20 20\n colorspace Rec709RGB_Linear\n}\n"
        "lambertian_luminaire_material\n{\n name emission\n exitance emission_p\n scale 1\n material none\n}\n"
        "standard_object\n{\n name area_emitter\n geometry emitter_g\n material emission\n position 0 1 0\n}\n");
    const auto glassIOR=text.find("ior 1.5");text.replace(glassIOR,7,"ior 1.0");
    return text;
}
static void RowK()
{
    const int n=Repeats();
    const bool weavePin=std::getenv("RISE_DL502_WEAVE_PIN") != nullptr;
    if(weavePin) {
    const Stats pt=RenderStatsSalted(WeaveAreaScene("pathtracing_pel_rasterizer\n{\n samples 1024\n max_glossy_bounce 0\n rr_min_depth 8\n pixel_filter box\n oidn_denoise FALSE\n}\n"),n,50200);
    Print("DL502 weave PT glossy cap zero",pt);
    for(const char* kind:{"bdpt_pel","vcm_pel","bdpt_spectral","vcm_spectral"}) {
        const Stats weave=RenderStatsSalted(WeaveAreaScene(EnclosedChunk(kind,"\tmax_glossy_bounce 0\n")),n,50300);
        Print((std::string(kind)+" DL502 weave").c_str(),weave);
        // Pel PT is a reference for Pel; spectral lanes need their own PT
        // reference because the dye's spectral uplift changes its energy.
        const bool spectral=std::string(kind).find("spectral")!=std::string::npos;
        const Stats refWeave=spectral?RenderStatsSalted(WeaveAreaScene("pathtracing_spectral_rasterizer\n{\n samples 1024\n hwss TRUE\n max_glossy_bounce 0\n rr_min_depth 8\n pixel_filter box\n oidn_denoise FALSE\n}\n"),n,50200):pt;
        Print((std::string(kind)+" DL502 weave reference").c_str(),refWeave);
        Check(refWeave.ok && refWeave.mean>1e-3 && weave.ok && Agree(weave,refWeave,3.0,0),std::string(kind)+": DL502 weave glossy cap zero == PT");
        std::string weaveFree=EnclosedPointScene(EnclosedChunk(kind,""),3);
        const auto weaveIOR=weaveFree.find("ior 1.5");weaveFree.replace(weaveIOR,7,"ior 1.0");
        std::string weaveCap=weaveFree;weaveCap.insert(weaveCap.find("max_eye_depth"),"max_glossy_bounce 1\n\t");
        const Stats wf=RenderStatsSalted(weaveFree,n,51100),wc=RenderStatsSalted(weaveCap,n,51200);
        Print((std::string(kind)+" DL502 weave point free").c_str(),wf);
        Print((std::string(kind)+" DL502 weave point cap").c_str(),wc);
        Check(wf.ok && wf.mean>1e-3 && wc.ok && Agree(wf,wc,3.0,0),std::string(kind)+": DL502 weave point cap one == uncapped");
    }
    }
    for(const char* kind:{"bdpt_pel","vcm_spectral"}) {
        std::string hairFree=EnclosedPointScene(EnclosedChunk(kind,""),4);
        const auto pos=hairFree.find("ior 1.5"); hairFree.replace(pos,7,"ior 1.0");
        std::string hairCap=hairFree;
        const auto capPos=hairCap.find("max_eye_depth"); hairCap.insert(capPos,"max_glossy_bounce 1\n\t");
        // Common salts isolate the cap: this scene has at most one hair
        // scatter and an index-matched delta shell, so the cap is non-truncating.
        const Stats ref=RenderStatsSalted(hairFree,n,50400), capped=RenderStatsSalted(hairCap,n,50400);
        Print((std::string(kind)+" DL502 hair free").c_str(),ref);
        Print((std::string(kind)+" DL502 hair cap").c_str(),capped);
        Check(ref.ok && ref.mean>1e-3 && capped.ok && Agree(ref,capped,4.0,0.01),std::string(kind)+": DL502 hair cap one == uncapped");
        for(int f:{4}) {
            const unsigned salt=50600+100*f;
            // Single-threaded: bit identity needs a reproducible render (n=1 deterministic).
            const Stats free=RenderStatsSalted(EnclosedPointScene(EnclosedChunk(kind,""),f),1,salt,true);
            const Stats nonbinding=RenderStatsSalted(EnclosedPointScene(EnclosedChunk(kind,"\tmax_glossy_bounce 100\n"),f),1,salt,true);
            Check(free.ok && nonbinding.ok && free.hashes==nonbinding.hashes,std::string(kind)+": DL502 nonbinding cap pixel identity material "+std::to_string(f));
        }

    }
}

// DL-502 reciprocal single-label fabric slice. Zero sheen is an independent
// Lambertian twin; nonzero sheen is covered by the walk/quadrature unit gate.
static void RowN()
{
    const unsigned n=8;
    for(const char* kind:{"bdpt_pel","vcm_pel","bdpt_spectral","vcm_spectral"}) {
        auto scene=[&](int floor,const char* cap) {
            std::string s=EnclosedPointScene(EnclosedChunk(kind,cap),floor);
            s.replace(s.find("ior 1.5"),7,"ior 1.0"); return s;
        };
        const Stats ref=RenderStatsSalted(scene(0,""),n,52000);
        const Stats cap=RenderStatsSalted(scene(5,"\tmax_glossy_bounce 1\n"),n,52000);
        Print((std::string(kind)+" fabric Lambertian twin").c_str(),ref);
        Print((std::string(kind)+" fabric cap one").c_str(),cap);
        Check(ref.ok && ref.mean>1e-3 && cap.ok && Agree(ref,cap,3.0,0),std::string(kind)+": fabric cap == Lambertian twin");
        const Stats free=RenderStatsSalted(scene(5,""),n,52100);
        const Stats nonbinding=RenderStatsSalted(scene(5,"\tmax_glossy_bounce 100\n"),n,52100);
        Print((std::string(kind)+" fabric free identity").c_str(),free);
        Print((std::string(kind)+" fabric nonbinding identity").c_str(),nonbinding);
        Check(free.ok && nonbinding.ok && free.hashes==nonbinding.hashes,std::string(kind)+": fabric nonbinding pixel identity");
    }
}

static void CoatedSingleThreadOptions()
{
    char path[1024];
    std::snprintf(path,sizeof(path),"%s/coated_cap_options_%d.txt",
        RISE::TestSupport::ScratchBaseDir().c_str(),int(::getpid()));
    std::ofstream file(path); file << "force_number_of_threads 1\nrender_thread_reserve_count 0\n"; file.close();
#ifdef _WIN32
    _putenv_s("RISE_OPTIONS_FILE",path);
#else
    setenv("RISE_OPTIONS_FILE",path,1);
#endif
}

static void RowQ()
{
    const unsigned n=8;
    for(const char* kind:{"bdpt_pel","vcm_pel","bdpt_spectral","vcm_spectral"}) {
        auto scene=[&](int floor,const char* cap) {
            std::string s=EnclosedPointScene(EnclosedChunk(kind,cap),floor);
            s.replace(s.find("\tior 1.5\n"),9,"\tior 1.0\n"); return s;
        };
        const Stats ref=RenderStatsSalted(scene(0,""),n,56200);
        const Stats cap=RenderStatsSalted(scene(6,"\tmax_glossy_bounce 1\n"),n,56200);
        Print((std::string(kind)+" coated Lambertian twin").c_str(),ref);
        Print((std::string(kind)+" coated cap one").c_str(),cap);
        Check(ref.ok && ref.mean>1e-3 && cap.ok && Agree(ref,cap,3.0,0),std::string(kind)+": coated cap == Lambertian twin");
        const Stats free=RenderStatsSalted(scene(6,""),n,56300);
        const Stats nonbinding=RenderStatsSalted(scene(6,"\tmax_glossy_bounce 100\n"),n,56300);
        Print((std::string(kind)+" coated free identity").c_str(),free);
        Print((std::string(kind)+" coated nonbinding identity").c_str(),nonbinding);
        Check(free.ok && nonbinding.ok && free.hashes==nonbinding.hashes,std::string(kind)+": coated nonbinding pixel identity");
    }
}

// DL-502: a genuinely binding glossy cap. The glass keeps IOR1.5,
// so Fresnel reflection paths have positive probability and cap0 removes them.
// Both receivers are compared under that same cap; zero coat coverage is
// exactly a Lambertian value and diffuse-labelled walk in either direction.
static void RowR()
{
    const int n=Repeats();
    for(const char* kind:{"bdpt_pel","vcm_spectral"}) {
        const std::string chunk=EnclosedChunk(kind,"\tmax_glossy_bounce 0\n");
        const Stats ref=RenderStatsSalted(EnclosedPointScene(chunk,0),n,56500);
        const Stats cap=RenderStatsSalted(EnclosedPointScene(chunk,6),n,56500);
        Print((std::string(kind)+" refractive-shell Lambertian cap0 twin").c_str(),ref);
        Print((std::string(kind)+" coated refractive-shell cap0").c_str(),cap);
        Check(ref.ok && ref.mean>1e-3 && cap.ok && Agree(ref,cap,4.0,0.01),
            std::string(kind)+": coated binding cap0 == same-cap Lambertian twin");
    }
}

// DL-482 zero-cap gate and positive-cap strict residual. Reuses
// SSSHWSSCompanionTest's sphere/material
// topology with achromatic coefficients and native PT as the cap oracle.
static std::string SubsurfaceCapScene(const char* kind, bool randomWalk, int cap, bool spectral=false)
{
    std::ostringstream s;
    s << "RISE ASCII SCENE 7\nfilm\n{\n width 10\n height 10\n}\n"
      << "pinhole_camera\n{\n location 0 0 3.5\n lookat 0 0 0\n up 0 1 0\n fov 30\n}\n"
      << "uniformcolor_painter\n{\n name env\n color 1 1 1\n colorspace Rec709RGB_Linear\n}\n"
      << (randomWalk?"randomwalk_sss_material":"subsurfacescattering_material")
      << "\n{\n name subject\n ior 1.3\n absorption 0.1 0.1 0.1\n scattering 4\n g 0\n roughness 0\n";
    if(randomWalk) s << " max_bounces 128\n";
    s << "}\nsphere_geometry\n{\n name geo\n radius 0.8\n}\n"
      << "standard_object\n{\n name subject_obj\n geometry geo\n material subject\n}\n"
      << (cap>0?"standard_object\n{\n name second_subject\n geometry geo\n material subject\n position 0 0 -1.8\n}\n":"")
      << "standard_shader\n{\n name global\n shaderop DefaultPathTracing\n}\n"
      << kind << (spectral?"_spectral_rasterizer":"_pel_rasterizer") << "\n{\n samples 24\n radiance_map env\n radiance_background FALSE\n max_translucent_bounce " << cap << "\n";
    if(std::string(kind)=="pathtracing") s << " rr_min_depth 8\n";
    else s << " max_eye_depth 16\n max_light_depth 16\n";
    if(spectral) s << " hwss TRUE\n num_wavelengths 8\n";
    s << " pixel_filter box\n oidn_denoise FALSE\n}\n";
    return s.str();
}
static void RowL()
{
    const int n=Repeats();
    struct Combo { bool spectral; bool rw; };
    const Combo combos[] = { { false, false }, { true, true } };
    for(const Combo& combo : combos) for(int cap:{0,1,2}) {
        const bool spectral = combo.spectral;
        const bool rw = combo.rw;
        if(std::getenv("RISE_DL482_METADATA_ONLY")) continue;
        if(cap>0 && !std::getenv("RISE_DL482_POSITIVE_PIN")) continue;
        const unsigned seed=48200+100*unsigned(rw)+10*unsigned(cap)+2000*unsigned(spectral);
        const Stats pt=RenderStatsSalted(SubsurfaceCapScene("pathtracing",rw,cap,spectral),n,seed);
        const std::string label=std::string(spectral?"HWSS ":"RGB ")+(rw?"random-walk":"diffusion")+" translucent cap "+std::to_string(cap);
        Print((label+" PT").c_str(),pt);
        for(const char* kind:{"bdpt","vcm"}) {
            const Stats st=RenderStatsSalted(SubsurfaceCapScene(kind,rw,cap,spectral),n,seed+1000);
            Print((label+" "+kind).c_str(),st);
            Check(pt.ok && st.ok,label+" "+kind+": finite valid captures");
            // Zero is repaired; the optional positive-cap probe stays strict.
            Check(pt.ok && st.ok && Agree(pt,st,4.0,0.01),label+" "+kind+": DL482 agrees with PT at 4 combined SE");
        }
    }
    if(std::getenv("RISE_DL482_POSITIVE_PIN")) {
        // The production jump pair stores no capType at the hit and an
        // isBSSRDFEntry at its nonlocal partner. Two such jumps consume
        // two translucent bounces in PT, even when the final Sw is free.
        BDPTVertex eye[6];
        eye[0].type=BDPTVertex::CAMERA;eye[5].type=BDPTVertex::LIGHT;
        for(int i=1;i<5;++i) { eye[i].type=BDPTVertex::SURFACE;eye[i].capType=ScatteredRay::eRayUnknown; }
        eye[1].isDelta=eye[3].isDelta=true;
        eye[2].isBSSRDFEntry=eye[4].isBSSRDFEntry=true;
        eye[2].isConnectible=eye[4].isConnectible=true;
        const auto caps=BDPTUtilities::MakeBounceTypeCaps(UINT_MAX,UINT_MAX,UINT_MAX,1,16,16);
        BDPTUtilities::TypeCapPlan plan;
        const auto status=BDPTUtilities::JoinedTypeCapPlan(nullptr,eye,0,6,caps,plan);
        std::printf("DL482 positive-cap metadata: counted jumps=%u expected=2 status=%d expected-over=%d\n",plan.base.n[3],int(status),int(BDPTUtilities::eTypeCapOver));
        Check(status==BDPTUtilities::eTypeCapOver,"DL482 positive-cap strict pin: two subsurface jumps exceed translucent cap one");
        Check(plan.base.n[3]==2,"DL482 exactly one charge per nonlocal jump");
        const auto capTwo=BDPTUtilities::MakeBounceTypeCaps(UINT_MAX,UINT_MAX,UINT_MAX,2,16,16);
        Check(BDPTUtilities::JoinedTypeCapPlan(nullptr,eye,0,6,capTwo,plan)==BDPTUtilities::eTypeCapOK && plan.base.n[3]==2,"DL482 cap two admits exactly two jumps");
        unsigned char prefix[4];
        BDPTUtilities::LightPrefixTypeCounts(eye,4,prefix);
        Check(prefix[3]==2,"DL482 light merge prefix includes jump ending at merge vertex");
        unsigned char emptyPrefix[4]={};
        Check(BDPTUtilities::MergeTypeCapPlan(eye,4,emptyPrefix,1,caps,plan)==BDPTUtilities::eTypeCapOver && plan.base.n[3]==2,"DL482 eye merge counts nonlocal jumps including free angular endpoint");
    }
}

// DL-482 ordinary reflection: the matte floor makes a reflected ray's
// SSS receiver an interior vertex, not the free last scatter before the env.
// Translucent cap zero isolates surface reflection from nonlocal jumps.
static std::string RoughSSSReflectionScene(const char* kind,bool rw,bool spectral,int glossy,bool controls=false)
{
    std::string s=SubsurfaceCapScene(kind,rw,0,spectral);
    const auto rough=s.find("roughness 0\n");s.replace(rough,12,"roughness 0.4\n");
    const auto ior=s.find("ior 1.3");s.replace(ior,7,"ior 1.8");
    const auto samples=s.find("samples 24");s.replace(samples,10,controls?"samples 32":"samples 512");
    const auto cap=s.find("max_translucent_bounce 0");
    if(controls) s.erase(cap,24); // all transport caps free except optional nonbinding glossy cap
    if(glossy>=0) s.insert(s.find("pixel_filter"),"max_glossy_bounce "+std::to_string(glossy)+"\n ");
    const auto shader=s.find("standard_shader\n");
    s.insert(shader,"uniformcolor_painter\n{\n name matte_p\n color 0.8 0.8 0.8\n colorspace Rec709RGB_Linear\n}\n"
        "lambertian_material\n{\n name matte\n reflectance matte_p\n}\n"
        "clippedplane_geometry\n{\n name floor_geo\n pta -3 -0.9 -3\n ptb -3 -0.9 3\n ptc 3 -0.9 3\n ptd 3 -0.9 -3\n}\n"
        "standard_object\n{\n name floor_obj\n geometry floor_geo\n material matte\n}\n");
    return s;
}
static void RowS()
{
    const int n=std::max(8,Repeats());
    const bool controls=std::getenv("RISE_DL482_CONTROL_ONLY");
    for(bool spectral:{false,true}) for(bool rw:{false,true}) {
        const unsigned seed=482120+1000*unsigned(spectral)+100*unsigned(rw);
        const std::string label=std::string(spectral?"HWSS ":"RGB ")+(rw?"random-walk":"diffusion");
        if(!controls) {
            const Stats pt=RenderStatsSalted(RoughSSSReflectionScene("pathtracing",rw,spectral,0),n,seed);
            Print((label+" rough reflection cap0 PT").c_str(),pt);
            for(const char* kind:{"bdpt","vcm"}) {
                const Stats st=RenderStatsSalted(RoughSSSReflectionScene(kind,rw,spectral,0),n,seed+10000);
                Print((label+" rough reflection cap0 "+kind).c_str(),st);
                Check(pt.ok && st.ok && pt.mean>1e-5 && Agree(pt,st,3,0),label+" "+kind+": rough SSS glossy-cap0 parity with PT");
            }
        } else for(const char* kind:{"pathtracing","bdpt","vcm"}) {
            const Stats free=RenderStatsSalted(RoughSSSReflectionScene(kind,rw,spectral,-1,true),4,seed);
            const Stats cap=RenderStatsSalted(RoughSSSReflectionScene(kind,rw,spectral,100,true),4,seed);
            Print((label+" "+kind+" cap-free control").c_str(),free);
            Check(free.ok && cap.ok && free.hashes==cap.hashes,label+" "+kind+": nonbinding glossy-cap pixel identity");
        }
    }
}

// DL-483 strict metadata pins, deliberately excluded from default green gates.
// These exercise JoinedTypeCapPlan, not a trained guiding-field render.
static void RowM()
{
    BDPTVertex gapLight[4],gapEye[1];
    gapEye[0].type=BDPTVertex::CAMERA;
    gapLight[0].type=BDPTVertex::LIGHT;
    for(int i=1;i<4;++i) {gapLight[i].type=BDPTVertex::SURFACE;gapLight[i].isConnectible=true;}
    gapLight[2].isDelta=true;gapLight[2].isConnectible=false;
    gapLight[2].capType=ScatteredRay::eRayRefraction; // current light-walk stamp
    gapLight[2].passThroughProb=0.5; // the light walk's thin-weave gap metadata
    const auto gapCaps=BDPTUtilities::MakeBounceTypeCaps(UINT_MAX,UINT_MAX,0,UINT_MAX,16,16);
    BDPTUtilities::TypeCapPlan gapPlan;
    const auto gapStatus=BDPTUtilities::JoinedTypeCapPlan(gapLight,gapEye,4,1,gapCaps,gapPlan);
    std::printf("DL483 gap metadata: transmission=%u expected=0 status=%d expected-ok=%d (n=1 sd=0)\n",gapPlan.base.n[2],int(gapStatus),int(BDPTUtilities::eTypeCapOK));
    Check(gapStatus==BDPTUtilities::eTypeCapOK,"DL483 gap pass-through does not consume transmission cap zero");
    // Single-label guide-template regression; mixed-label guide draws remain open.
    // It tests the current metadata convention, not a trained-field render.
    UniformScalarPainter* rough=new UniformScalarPainter(0.3);
    UniformScalarPainter* eta=new UniformScalarPainter(1.55);
    UniformScalarPainter* alpha=new UniformScalarPainter(2.0);
    HairPainters hp;hp.sigma_a=rough;hp.beta_m=hp.beta_n=rough;hp.alpha=alpha;hp.ior=eta;
    HairMaterial* hair=new HairMaterial(hp);
    rough->release();eta->release();alpha->release();
    BDPTVertex eye[5],light[3];
    eye[0].type=BDPTVertex::CAMERA;eye[4].type=BDPTVertex::LIGHT;
    for(int i=1;i<4;++i) {eye[i].type=BDPTVertex::SURFACE;eye[i].isConnectible=true;}
    eye[1].pMaterial=eye[2].pMaterial=hair;
    eye[1].capType=ScatteredRay::eRayReflection;
    eye[2].capType=PathTransportUtilities::GuidedSingleLabelType(hair); // production template label
    eye[3].capType=ScatteredRay::eRayDiffuse; // free x_K
    for(int i=0;i<3;++i) light[i]=eye[4-i];
    const auto caps=BDPTUtilities::MakeBounceTypeCaps(0,UINT_MAX,UINT_MAX,UINT_MAX,16,16);
    BDPTUtilities::TypeCapPlan walk,connection;
    const auto a=BDPTUtilities::JoinedTypeCapPlan(nullptr,eye,0,5,caps,walk);
    const auto b=BDPTUtilities::JoinedTypeCapPlan(light,eye,3,2,caps,connection);
    std::printf("DL483 guide metadata: walk diffuse=%u status=%d connection diffuse=%u status=%d (n=1 sd=0)\n",walk.base.n[0],int(a),connection.base.n[0],int(b));
    Check(a==BDPTUtilities::eTypeCapOK && b==BDPTUtilities::eTypeCapOK,"DL483 single-label guided interior and endpoint both admit the path");
    hair->release();
}

//////////////////////////////////////////////////////////////////////
// Row J (DL-481): the split against PT.  A small spherical area emitter
// inside a glass sphere over a GGX floor (Schlick F0 0.3, so the glossy
// lobe is a real share), the same open dark surround.  PT reaches the
// emitter through the glass by BSDF sampling and applies the per-type
// caps per path itself (DL-467), so it is a reference independent of the
// split; BDPT and VCM, whose light tracing / connections / merges now
// price the GGX floor through its allowed lobes, must agree with it under
// a glossy cap and under a diffuse cap.  (S0 also reaches these paths, so
// this row gates the split's bias, not the pre-fix loss -- Row I does.)
//////////////////////////////////////////////////////////////////////
static std::string EnclosedAreaScene( const std::string& rasterizerChunk )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"film\n{\n\twidth 12\n\theight 12\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 3 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_d\n\tcolor 0.7 0.7 0.7\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.3 0.3 0.3\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_lum\n\tcolor 20.0 20.0 20.0\n}\n\n"
		"ggx_material\n{\n\tname mat_ggx\n\trd pnt_d\n\trs pnt_rs\n\talphax 0.3\n\talphay 0.3\n\tfresnel_mode schlick_f0\n}\n\n"
		"lambertian_luminaire_material\n{\n\tname mat_lum\n\texitance pnt_lum\n\tscale 1.0\n\tmaterial none\n}\n\n"
		"dielectric_material\n{\n\tname mat_glass\n\ttau 1.0 1.0 1.0\n\tior 1.5\n\tscattering 1000000.0\n}\n\n"
		"clippedplane_geometry\n{\n\tname floor_g\n\tpta -2 0 -2\n\tptb -2 0 2\n\tptc 2 0 2\n\tptd 2 0 -2\n}\n\n"
		"standard_object\n{\n\tname floor\n\tgeometry floor_g\n\tmaterial mat_ggx\n}\n\n"
		"sphere_geometry\n{\n\tname sph\n\tradius 0.5\n}\n\n"
		"standard_object\n{\n\tname ball\n\tgeometry sph\n\tposition 0 1.0 0\n\tmaterial mat_glass\n}\n\n"
		"sphere_geometry\n{\n\tname lsph\n\tradius 0.25\n}\n\n"
		"standard_object\n{\n\tname lum\n\tgeometry lsph\n\tposition 0 1.0 0\n\tmaterial mat_lum\n}\n\n";
	s += rasterizerChunk;
	return s;
}

static void RowJ()
{
	std::cout << "--- Row J: area light inside glass over a GGX floor, BDPT / VCM == PT under a binding cap (DL-481) ---" << std::endl;
	const int n = Repeats();
	unsigned int seed = 48200u;
	const char* caps[] = { "\tmax_glossy_bounce 0\n", "\tmax_diffuse_bounce 0\n" };
	const char* capNames[] = { "max_glossy_bounce 0", "max_diffuse_bounce 0" };
	for( int c = 0; c < 2; c++ ) {
		char pt[384], bd[384], vc[384];
		std::snprintf( pt, sizeof(pt), "pathtracing_pel_rasterizer\n{\n\tsamples 48\n%s\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", caps[c] );
		std::snprintf( bd, sizeof(bd), "bdpt_pel_rasterizer\n{\n\tmax_eye_depth 10\n\tmax_light_depth 10\n\tsamples 24\n%s\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", caps[c] );
		std::snprintf( vc, sizeof(vc), "vcm_pel_rasterizer\n{\n\tmax_eye_depth 10\n\tmax_light_depth 10\n\tsamples 24\n%s\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n", caps[c] );
		const Stats sp = RenderStatsSalted( EnclosedAreaScene( pt ), n, seed );
		const Stats sb = RenderStatsSalted( EnclosedAreaScene( bd ), n, seed + 30u );
		const Stats sv = RenderStatsSalted( EnclosedAreaScene( vc ), n, seed + 60u );
		seed += 100u;
		char lp[96], lb[96], lv[96];
		std::snprintf( lp, sizeof(lp), "J PT %s", capNames[c] );
		std::snprintf( lb, sizeof(lb), "J BDPT %s", capNames[c] );
		std::snprintf( lv, sizeof(lv), "J VCM %s", capNames[c] );
		Print( lp, sp );
		Print( lb, sb );
		Print( lv, sv );
		std::printf( "    BDPT/PT %.4f  VCM/PT %.4f\n", sp.mean > 0 ? sb.mean / sp.mean : 0.0, sp.mean > 0 ? sv.mean / sp.mean : 0.0 );
		Check( sp.ok && sp.mean > 1e-3, std::string( lp ) + ": rendered and lit" );
		Check( sp.ok && sb.ok && Agree( sb, sp, 4.0, 0.015 ), std::string( lb ) + " agrees with PT" );
		Check( sp.ok && sv.ok && Agree( sv, sp, 4.0, 0.015 ), std::string( lv ) + " agrees with PT" );
	}
}

//////////////////////////////////////////////////////////////////////
// Row P (DL-471): brute-force MIS partition under per-type caps.
//////////////////////////////////////////////////////////////////////
namespace
{
	class TypedStubMaterial : public IMaterial, public Reference
	{
		unsigned int mask;
		bool split;
	protected:
		virtual ~TypedStubMaterial() {}
	public:
		explicit TypedStubMaterial( unsigned int m, bool split_ = false ) : mask( m ), split( split_ ) {}
		IBSDF* GetBSDF() const override { return nullptr; }
		ISPF* GetSPF() const override { return nullptr; }
		IEmitter* GetEmitter() const override { return nullptr; }
		unsigned int ConnectionScatterTypes() const override { return mask; }
		//! DL-481: MISWeight only asks whether the split exists (the
		//! values are read by ConnectAndEvaluate's caller, not here).
		bool HasConnectionTypeSplit() const override { return split; }
	};

	struct PVert
	{
		int kind;					///< 0 root (area light), 1 surface, 2 camera, 3 root (point light)
		const IMaterial* mat;
		bool delta;					///< sampled lobe was a delta (a mirror)
		unsigned int label;			///< ScatRayType of the scatter here
		Scalar l, e;				///< light- / eye-side area densities
	};

	BDPTVertex MakeP( const std::vector<PVert>& p, unsigned int i, bool lightSide )
	{
		BDPTVertex v;
		v.position = Point3( 0.1 * i, 0.37 * ( i % 2 ), 0.2 * i );
		const PVert& d = p[i];
		if( d.kind == 0 || d.kind == 3 ) {
			v.type = BDPTVertex::LIGHT;
			v.isDelta = ( d.kind == 3 );
		} else if( d.kind == 2 ) {
			v.type = BDPTVertex::CAMERA;
		} else {
			v.type = BDPTVertex::SURFACE;
			v.pMaterial = d.mat;
			v.isDelta = d.delta;
			v.isConnectible = true;
		}
		v.isLightSubpathVertex = lightSide;
		v.pdfFwd = lightSide ? d.l : d.e;
		v.pdfRev = lightSide ? d.e : d.l;
		return v;
	}

	//! Sum of MISWeight over every strategy whose connection evaluates
	//! (neither endpoint a delta vertex) and that covers this labelling's
	//! term, with each walk's `capType` stamped as the walks stamp it.
	Scalar PartitionSum( const std::vector<PVert>& p, const StabilityConfig& stab )
	{
		BDPTIntegrator* integ = new BDPTIntegrator( 16, 16, stab );
		const unsigned int n = static_cast<unsigned int>( p.size() );
		Scalar sum = 0;
		for( unsigned int s = 0; s + 1 <= n; s++ ) {
			const unsigned int t = n - s;
			if( t < 1 ) continue;
			std::vector<BDPTVertex> lv, ev;
			for( unsigned int i = 0; i < s; i++ ) {
				BDPTVertex v = MakeP( p, i, true );
				// The light walk does not count its free first vertex.
				if( i >= 2 || ( i == 1 && ( v.isDelta || !v.isConnectible ) ) ) {
					v.capType = static_cast<ScatteredRay::ScatRayType>( p[i].label );
				}
				lv.push_back( v );
			}
			for( unsigned int j = 0; j < t; j++ ) {
				BDPTVertex v = MakeP( p, n - 1 - j, false );
				if( j >= 1 && p[n - 1 - j].kind == 1 ) {
					v.capType = static_cast<ScatteredRay::ScatRayType>( p[n - 1 - j].label );
				}
				ev.push_back( v );
			}
			// The eye walk cannot hit a point light.
			if( s == 0 && p[0].kind == 3 ) continue;
			// A connection through a delta endpoint evaluates nothing.
			if( s >= 1 && lv[s - 1].type == BDPTVertex::SURFACE && lv[s - 1].isDelta ) continue;
			if( t >= 1 && ev[t - 1].type == BDPTVertex::SURFACE && ev[t - 1].isDelta ) continue;
			// DL-481: a strategy with a split endpoint prices only the
			// endpoint labels its caps allow, so it covers THIS labelling's
			// term only when the path's own labels at its split endpoints
			// are an allowed combination.
			const BDPTUtilities::BounceTypeCaps caps = BDPTUtilities::MakeBounceTypeCaps(
				stab.maxDiffuseBounce, stab.maxGlossyBounce, stab.maxTransmissionBounce, stab.maxTranslucentBounce, 16, 16 );
			BDPTUtilities::TypeCapPlan plan;
			if( BDPTUtilities::JoinedTypeCapPlan( lv.data(), ev.data(), s, t, caps, plan ) == BDPTUtilities::eTypeCapSplit &&
				!BDPTUtilities::TypeComboWithin( plan.base,
					plan.splitLight ? p[s - 1].label : 0u, plan.splitEye ? p[s].label : 0u, caps ) ) {
				continue;
			}
			sum += integ->MISWeight( lv, ev, s, t );
		}
		safe_release( integ );
		return sum;
	}
}

static void RowP()
{
	std::cout << "--- Row P: brute-force MIS partition under per-type caps (DL-471) ---" << std::endl;
	TypedStubMaterial* lam = new TypedStubMaterial( 1u << ScatteredRay::eRayDiffuse );
	TypedStubMaterial* multi = new TypedStubMaterial( IMaterial::kAllConnectionScatterTypes );
	TypedStubMaterial* mirror = new TypedStubMaterial( IMaterial::kAllConnectionScatterTypes );
	// A GGX-like receiver: diffuse and glossy lobes, never transmission or
	// translucency, with a per-label split of its value (DL-481).
	TypedStubMaterial* ggx = new TypedStubMaterial( ( 1u << ScatteredRay::eRayDiffuse ) | ( 1u << ScatteredRay::eRayReflection ), true );
	// Every lobe type, WITH a split (DL-481).
	TypedStubMaterial* multiSplit = new TypedStubMaterial( IMaterial::kAllConnectionScatterTypes, true );
	const unsigned int T = ScatteredRay::eRayRefraction;
	const unsigned int D = ScatteredRay::eRayDiffuse, G = ScatteredRay::eRayReflection;
	auto root = []() { PVert v = { 0, nullptr, false, 0, 0.8, 0.6 }; return v; };
	auto cam  = []() { PVert v = { 2, nullptr, false, 0, 0.5, 1.0 }; return v; };
	auto point = []() { PVert v = { 3, nullptr, true, 0, 0.8, 0.0 }; return v; };
	auto surf = []( const IMaterial* m, bool delta, unsigned int label, Scalar l, Scalar e ) {
		PVert v = { 1, m, delta, label, l, e }; return v; };

	struct Case { const char* name; std::vector<PVert> path; unsigned int mdb, mgb; Scalar expect; unsigned int mtb = UINT_MAX, mlb = UINT_MAX; };
	std::vector<Case> cases;
	// root, x_K .. x_1, camera (path order from the light)
	cases.push_back( { "3 Lambertian, diffuse cap 1 (2 counted)", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( lam, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 1, UINT_MAX, 0 } );
	cases.push_back( { "3 Lambertian, diffuse cap 2", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( lam, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 2, UINT_MAX, 1 } );
	cases.push_back( { "4 Lambertian, diffuse cap 3", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( lam, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.2, 1.1 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 3, UINT_MAX, 1 } );
	cases.push_back( { "4 Lambertian, diffuse cap 2", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( lam, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.2, 1.1 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 2, UINT_MAX, 0 } );
	cases.push_back( { "undeclared x2 (diffuse label), diffuse cap 2", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( multi, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 2, UINT_MAX, 1 } );
	cases.push_back( { "undeclared x2 (diffuse label), diffuse cap 1", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( multi, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 1, UINT_MAX, 0 } );
	cases.push_back( { "undeclared x2 (glossy label), glossy cap 1, diffuse cap 1", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( multi, false, G, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 1, 1, 1 } );
	cases.push_back( { "undeclared x2 (glossy label), glossy cap 0", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( multi, false, G, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, 0, 0 } );
	cases.push_back( { "undeclared free x_K (glossy label), glossy cap 0", { root(), surf( multi, false, G, 0.3, 0.9 ), surf( lam, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 2, 0, 1 } );
	cases.push_back( { "two undeclared, diffuse cap 3", { root(), surf( multi, false, D, 0.3, 0.9 ), surf( multi, false, D, 1.7, 0.4 ), surf( multi, false, D, 0.2, 1.1 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 3, UINT_MAX, 1 } );
	cases.push_back( { "delta mirror at x_K counted, glossy cap 1", { root(), surf( mirror, true, G, 1.3, 0.7 ), surf( lam, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, 1, 1 } );
	cases.push_back( { "delta mirror at x_K counted, glossy cap 0", { root(), surf( mirror, true, G, 1.3, 0.7 ), surf( lam, false, D, 1.7, 0.4 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, 0, 0 } );
	cases.push_back( { "delta mirror at x2, glossy cap 0", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( mirror, true, G, 1.3, 0.7 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, 0, 0 } );
	cases.push_back( { "delta mirror at x2, glossy cap 1, diffuse cap 1", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( mirror, true, G, 1.3, 0.7 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 1, 1, 1 } );
	// A point-light caustic: point light -> glass (delta, x_K) -> receiver -> camera.
	// Only the light-tracing splat reaches it.
	cases.push_back( { "point caustic, GGX-like receiver, translucent cap 0 (cannot apply to it)", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( ggx, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, UINT_MAX, 1, UINT_MAX, 0 } );
	cases.push_back( { "point caustic, GGX-like receiver, transmission cap 100 (cannot bind)", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( ggx, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, UINT_MAX, 1, 100, UINT_MAX } );
	// Rule (a) alone (MakeBounceTypeCaps' depth bound): an all-types
	// receiver, so its type mask cannot excuse it; the cap 100 is above
	// max_eye_depth + max_light_depth = 32 and must be ignored.
	cases.push_back( { "point caustic, all-types receiver, transmission cap 100 (depth bound only)", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( multi, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, UINT_MAX, 1, 100, UINT_MAX } );
	// DL-481 residual, pinned: a receiver with several lobe types and NO
	// split (coated, composite, fabric, ...) still has the splat excluded.
	cases.push_back( { "DL-481 residual: point caustic, all-types receiver without a split, transmission cap 1 -> lost", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( multi, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, UINT_MAX, 0, 1, UINT_MAX } );
	// DL-481: with a split the splat prices the receiver's allowed lobes,
	// so the path keeps its only strategy (was 0 before DL-481).
	cases.push_back( { "DL-481: point caustic, all-types receiver with a split, transmission cap 1", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( multiSplit, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, UINT_MAX, 1, 1, UINT_MAX } );
	cases.push_back( { "DL-481: point caustic, GGX-like receiver, glossy cap 0", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( ggx, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, 0, 1 } );
	// Both of the receiver's types capped at 0 (the glass is x_K and counts
	// as transmission, uncapped): every labelling is over, so the path is
	// correctly outside the estimate.
	cases.push_back( { "DL-481: point caustic, GGX-like receiver, diffuse 0 + glossy 0 -> outside", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( ggx, false, D, 0.6, 2.2 ), cam() }, 0, 0, 0 } );
	// A split endpoint in the middle of an area-light path, with the
	// connection between two split endpoints (both counted).
	cases.push_back( { "DL-481: two split receivers, glossy cap 0", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( ggx, false, D, 1.7, 0.4 ), surf( ggx, false, D, 0.2, 1.1 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, 0, 1 } );
	cases.push_back( { "DL-481: two split receivers, diffuse cap 2 (labels D,G,D counted: 2 diffuse)", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( ggx, false, D, 1.7, 0.4 ), surf( ggx, false, G, 0.2, 1.1 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 2, UINT_MAX, 1 } );
	cases.push_back( { "DL-481: two split receivers, diffuse cap 2 (labels D,D,D counted: 3 > 2)", { root(), surf( lam, false, D, 0.3, 0.9 ), surf( ggx, false, D, 1.7, 0.4 ), surf( ggx, false, D, 0.2, 1.1 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 2, UINT_MAX, 0 } );
	cases.push_back( { "point caustic, Lambertian receiver, diffuse cap 1", { point(), surf( mirror, true, T, 1.3, 0.7 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, 1, UINT_MAX, 1 } );
	cases.push_back( { "no caps (control)", { root(), surf( multi, false, D, 0.3, 0.9 ), surf( mirror, true, G, 1.3, 0.7 ), surf( lam, false, D, 0.6, 2.2 ), cam() }, UINT_MAX, UINT_MAX, 1 } );

	for( Case& c : cases ) {
		// A delta scatter generates its neighbours' densities as Diracs:
		// zero (remap0 in MISWeight).
		for( std::size_t i = 1; i + 1 < c.path.size(); i++ ) {
			if( c.path[i].delta ) {
				c.path[i + 1].l = 0;
				c.path[i - 1].e = 0;
			}
		}
		StabilityConfig stab;
		stab.maxDiffuseBounce = c.mdb;
		stab.maxGlossyBounce = c.mgb;
		stab.maxTransmissionBounce = c.mtb;
		stab.maxTranslucentBounce = c.mlb;
		const Scalar sum = PartitionSum( c.path, stab );
		std::printf( "    %-60s sum %.12f (expect %.0f)\n", c.name, sum, c.expect );
		Check( std::fabs( sum - c.expect ) < 1e-9, std::string( "partition: " ) + c.name );
	}
	safe_release( lam );
	safe_release( multi );
	safe_release( mirror );
	safe_release( ggx );
	safe_release( multiSplit );
}

int Run()
{
	std::cout << "BDPTDepthCapMISTest (DL-351, DL-467, DL-470, DL-471, DL-481)" << std::endl;
	// RISE_DL351_ROWS (e.g. "CD") runs a subset; default all.
	const char* rows = std::getenv( "RISE_DL351_ROWS" );
	const std::string sel = rows ? rows : "ABCDEFGHIJKLPR";
	if(sel.find_first_of("QS")!=std::string::npos) CoatedSingleThreadOptions();
	if( sel.find( 'A' ) != std::string::npos ) RowA();
	if( sel.find( 'B' ) != std::string::npos ) RowB();
	if( sel.find( 'C' ) != std::string::npos ) RowC();
	if( sel.find( 'D' ) != std::string::npos ) RowD();
	if( sel.find( 'E' ) != std::string::npos ) RowE();
	if( sel.find( 'F' ) != std::string::npos ) RowF();
	if( sel.find( 'G' ) != std::string::npos ) RowG();
	if( sel.find( 'H' ) != std::string::npos ) RowH();
	if( sel.find( 'I' ) != std::string::npos ) RowI();
	if( sel.find( 'J' ) != std::string::npos ) RowJ();
	if( sel.find( 'K' ) != std::string::npos ) RowK();
	if( sel.find( 'N' ) != std::string::npos ) RowN();
	if( sel.find( 'Q' ) != std::string::npos ) RowQ();
	if( sel.find( 'R' ) != std::string::npos ) RowR();
	if( sel.find( 'S' ) != std::string::npos ) RowS();
	if( sel.find( 'L' ) != std::string::npos ) RowL();
	if( sel.find( 'M' ) != std::string::npos ) RowM();
	if( sel.find( 'P' ) != std::string::npos ) RowP();
	std::cout << std::endl << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_BDPTDepthCapMISTest

// ============================================================================
//  Sub-suite: BDPTEyeDepthConsistencyTest (from BDPTEyeDepthConsistencyTest.cpp)
// ============================================================================
namespace Suite_BDPTEyeDepthConsistencyTest {
//////////////////////////////////////////////////////////////////////
//
//  BDPTEyeDepthConsistencyTest.cpp - Red-proof and consistency gate
//    for DL-210: BDPT eye subpath surface bounce truncation parity
//    between Pel (RGB) and NM (spectral) walks.
//
//  THE DEFECT (pre-fix):
//    In `BDPTIntegrator.cpp` `GenerateEyeSubpathImpl`:
//    `eyeSurfaceBounces` was declared `[[maybe_unused]] unsigned int eyeSurfaceBounces = 0;`
//    and its depth check was guarded by `if constexpr( Traits::is_nm )`:
//
//        if constexpr( Traits::is_nm ) {
//            if( eyeSurfaceBounces >= maxEyeDepth ) {
//                break;
//            }
//            eyeSurfaceBounces++;
//        }
//
//    Because of `if constexpr( Traits::is_nm )`, the Pel (RGB) eye walk
//    never checked `eyeSurfaceBounces >= maxEyeDepth`! Instead, on scenes
//    with no media, the Pel eye walk ran up to
//    `maxEyeTotalDepth = maxEyeDepth + stabilityConfig.maxVolumeBounce`
//    (where default `max_volume_bounce` is 64).
//    Consequently, on any multi-bounce scene, Pel BDPT generated up to
//    64 extra surface bounces beyond `max_eye_depth`, evaluating deeper
//    indirect transport than authored and creating a severe discrepancy
//    between Pel and NM BDPT when `max_eye_depth` was constrained.
//    In contrast, `GenerateLightSubpathImpl` unconditionally capped
//    `surfaceBounces >= maxLightDepth` for both Pel and NM.
//
//  THE FIX:
//    1. Remove `[[maybe_unused]]` from `eyeSurfaceBounces = 0;`.
//    2. Remove `if constexpr( Traits::is_nm )` wrapper around the
//       `eyeSurfaceBounces >= maxEyeDepth` check so it applies
//       unconditionally to both Pel and NM walks, matching
//       `GenerateLightSubpathImpl`.
//
//  WHAT THIS TEST PINS:
//    1. Subpath Generation Level: Directly traces eye subpaths in an
//       enclosed diffuse box with `max_eye_depth` = 1, 2, and 3.
//       Asserts that Pel and NM walks strictly obey the surface bounce cap
//       and produce identical surface vertex counts.
//       (Pre-fix: Pel generates > maxEyeDepth surface vertices on every
//       multi-bounce ray, failing the assertion).
//    2. Render Level: Renders an enclosed multi-bounce diffuse scene
//       under `bdpt_pel_rasterizer` and `bdpt_spectral_rasterizer` with
//       constrained `max_eye_depth 2`.
//       Asserts that Pel BDPT and NM BDPT agree on mean radiance within
//       Monte Carlo tolerance.
//       (Pre-fix: Pel BDPT accumulates 64 extra indirect bounces,
//       rendering substantially brighter than NM BDPT).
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

// Enclosed diffuse box: 6 Lambertian walls forming a 4x4x4 cube [-2, 2]^3.
// Camera is at (0, 0, 0) pointing at (0, 0, -1).
// Overhead area luminaire on the ceiling at y = 1.99.
static const char* kEnclosedBoxSceneTemplate =
	"RISE ASCII SCENE 7\n"
	"film\n"
	"{\n"
	"\twidth 32\n"
	"\theight 32\n"
	"}\n"
	"\n"
	"pinhole_camera\n"
	"{\n"
	"\tlocation 0 0 0\n"
	"\tlookat 0 0 -1\n"
	"\tup 0 1 0\n"
	"\tfov 60.0\n"
	"}\n"
	"\n"
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_diffuse\n"
	"\tcolor 0.8 0.8 0.8\n"
	"}\n"
	"\n"
	"lambertian_material\n"
	"{\n"
	"\tname mat_diffuse\n"
	"\treflectance pnt_diffuse\n"
	"}\n"
	"\n"
	"uniformcolor_painter\n"
	"{\n"
	"\tname pnt_lum\n"
	"\tcolor 20.0 20.0 20.0\n"
	"}\n"
	"\n"
	"lambertian_luminaire_material\n"
	"{\n"
	"\tname mat_lum\n"
	"\texitance pnt_lum\n"
	"\tscale 1.0\n"
	"\tmaterial none\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname floor_geom\n"
	"\tpta -2 -2 -2\n"
	"\tptb 2 -2 -2\n"
	"\tptc 2 -2 2\n"
	"\tptd -2 -2 2\n"
	"}\n"
	"standard_object\n"
	"{\n"
	"\tname obj_floor\n"
	"\tgeometry floor_geom\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname ceiling_geom\n"
	"\tpta -2 2 -2\n"
	"\tptb -2 2 2\n"
	"\tptc 2 2 2\n"
	"\tptd 2 2 -2\n"
	"}\n"
	"standard_object\n"
	"{\n"
	"\tname obj_ceiling\n"
	"\tgeometry ceiling_geom\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname back_geom\n"
	"\tpta -2 -2 -2\n"
	"\tptb -2 2 -2\n"
	"\tptc 2 2 -2\n"
	"\tptd 2 -2 -2\n"
	"}\n"
	"standard_object\n"
	"{\n"
	"\tname obj_back\n"
	"\tgeometry back_geom\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname front_geom\n"
	"\tpta -2 -2 2\n"
	"\tptb 2 -2 2\n"
	"\tptc 2 2 2\n"
	"\tptd -2 2 2\n"
	"}\n"
	"standard_object\n"
	"{\n"
	"\tname obj_front\n"
	"\tgeometry front_geom\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname left_geom\n"
	"\tpta -2 -2 -2\n"
	"\tptb -2 -2 2\n"
	"\tptc -2 2 2\n"
	"\tptd -2 2 -2\n"
	"}\n"
	"standard_object\n"
	"{\n"
	"\tname obj_left\n"
	"\tgeometry left_geom\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname right_geom\n"
	"\tpta 2 -2 -2\n"
	"\tptb 2 2 -2\n"
	"\tptc 2 2 2\n"
	"\tptd 2 -2 2\n"
	"}\n"
	"standard_object\n"
	"{\n"
	"\tname obj_right\n"
	"\tgeometry right_geom\n"
	"\tmaterial mat_diffuse\n"
	"}\n"
	"\n"
	"clippedplane_geometry\n"
	"{\n"
	"\tname light_geom\n"
	"\tpta -0.5 1.99 -0.5\n"
	"\tptb 0.5 1.99 -0.5\n"
	"\tptc 0.5 1.99 0.5\n"
	"\tptd -0.5 1.99 0.5\n"
	"}\n"
	"standard_object\n"
	"{\n"
	"\tname obj_light\n"
	"\tgeometry light_geom\n"
	"\tmaterial mat_lum\n"
	"}\n";

static std::string MakeSceneFile( const std::string& sceneContent )
{
	char path[1024];
	std::snprintf( path, sizeof(path), "%s/bdpt_eye_depth_%d.RISEscene", RISE::TestSupport::ScratchBaseDir().c_str(),
		static_cast<int>(::getpid()) );
	std::ofstream ofs( path );
	if( !ofs.is_open() ) {
		return std::string();
	}
	ofs << sceneContent;
	ofs.close();
	return std::string( path );
}

static double RenderMean( const std::string& sceneText )
{
	const std::string path = MakeSceneFile( sceneText );
	if( path.empty() ) return -1.0;

	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) {
		std::remove( path.c_str() );
		return -1.0;
	}

	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		safe_release( pJob );
		std::remove( path.c_str() );
		return -1.0;
	}

	pJob->RemoveRasterizerOutputs();
	CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
	GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	pJob->GetRasterizer()->AddRasterizerOutput( pCap );

	static unsigned renderIndex = 0;
	std::srand( 54321u + renderIndex++ );
	const bool bRendered = pJob->Rasterize();

	double mean = -1.0;
	if( bRendered && !pCap->pixels.empty() ) {
		double sum = 0.0;
		bool finite = true;
		for( const RISEColor& c : pCap->pixels ) {
			const double a = ( c.base.r + c.base.g + c.base.b ) / 3.0;
			if( !std::isfinite( a ) ) { finite = false; break; }
			sum += a;
		}
		if( finite ) {
			mean = sum / double( pCap->pixels.size() );
		}
	}

	safe_release( pCap );
	safe_release( pJob );
	std::remove( path.c_str() );
	return mean;
}

//////////////////////////////////////////////////////////////////////
// Test 1: Subpath Generation Level (Unit Level)
//
// Directly tests `GenerateEyeSubpath` (Pel) and `GenerateEyeSubpathNM`
// (NM) with `max_eye_depth` set to 1, 2, and 3 on an enclosed diffuse
// box scene where rays undergo multiple scattering events.
//
// Asserts:
// - NM surface vertex count <= maxEyeDepth
// - Pel surface vertex count <= maxEyeDepth
// - Pel surface vertex count == NM surface vertex count
//////////////////////////////////////////////////////////////////////
static void TestEyeSubpathBounceCap()
{
	std::cout << "--- Sub-test 1: Eye subpath surface bounce truncation (unit level) ---" << std::endl;

	std::string baseScene = kEnclosedBoxSceneTemplate;
	baseScene +=
		"standard_shader\n"
		"{\n"
		"\tname global\n"
		"\tshaderop DefaultPathTracing\n"
		"}\n"
		"bdpt_pel_rasterizer\n"
		"{\n"
		"\tmax_eye_depth 2\n"
		"\tmax_light_depth 2\n"
		"\tsamples 4\n"
		"\tpixel_filter box\n"
		"\toidn_denoise FALSE\n"
		"}\n";

	const std::string path = MakeSceneFile( baseScene );
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) {
		Check( false, "CreateJobPriv failed" );
		return;
	}

	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		safe_release( pJob );
		std::remove( path.c_str() );
		Check( false, "LoadAsciiSceneViaCst failed" );
		return;
	}

	const IScene* pScene = pJob->GetScene();
	const ICamera* pCamera = pScene ? pScene->GetCamera() : nullptr;
	auto* pRaster = dynamic_cast<PixelBasedRasterizerHelper*>( pJob->GetRasterizer() );
	IRayCaster* pCaster = pRaster ? pRaster->GetRayCaster() : nullptr;

	if( !pScene || !pCamera || !pCaster ) {
		safe_release( pJob );
		std::remove( path.c_str() );
		Check( false, "Scene/Camera/Caster setup failed" );
		return;
	}

	RandomNumberGenerator rng;
	RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );

	const unsigned int testedDepths[] = { 1, 2, 3 };

	for( unsigned int maxEye : testedDepths ) {
		StabilityConfig stabilityCfg; // default maxVolumeBounce = 64
		BDPTIntegrator* pBdpt = new BDPTIntegrator( maxEye, 2, stabilityCfg );

		unsigned int pelExceededCount = 0;
		unsigned int nmExceededCount = 0;
		unsigned int mismatchCount = 0;
		unsigned int totalRaysTested = 0;
		unsigned int maxPelSurfaceSeen = 0;

		// Sample across 16 screen points
		for( int sy = 0; sy < 4; sy++ ) {
			for( int sx = 0; sx < 4; sx++ ) {
				const Point2 ptOnScreen( ( sx + 0.5 ) / 4.0, ( sy + 0.5 ) / 4.0 );
				Ray cameraRay;
				if( !pCamera->GenerateRay( rc, cameraRay, ptOnScreen ) ) {
					continue;
				}

				SobolSampler samplerPel( totalRaysTested, 0x1234 );
				SobolSampler samplerNM( totalRaysTested, 0x1234 );

				std::vector<BDPTVertex> eyeVertsPel;
				std::vector<uint32_t> eyeStartsPel;
				pBdpt->GenerateEyeSubpath( rc, cameraRay, ptOnScreen, *pScene, *pCaster,
					samplerPel, eyeVertsPel, eyeStartsPel, nullptr );

				std::vector<BDPTVertex> eyeVertsNM;
				std::vector<uint32_t> eyeStartsNM;
				pBdpt->GenerateEyeSubpathNM( rc, cameraRay, ptOnScreen, *pScene, *pCaster,
					samplerNM, eyeVertsNM, eyeStartsNM, 550.0, nullptr, nullptr );

				unsigned int pelSurfaceVerts = 0;
				for( const auto& v : eyeVertsPel ) {
					if( v.type == BDPTVertex::SURFACE ) pelSurfaceVerts++;
				}

				unsigned int nmSurfaceVerts = 0;
				for( const auto& v : eyeVertsNM ) {
					if( v.type == BDPTVertex::SURFACE ) nmSurfaceVerts++;
				}

				if( pelSurfaceVerts > maxPelSurfaceSeen ) {
					maxPelSurfaceSeen = pelSurfaceVerts;
				}
				if( nmSurfaceVerts > maxEye ) {
					nmExceededCount++;
				}
				if( pelSurfaceVerts > maxEye ) {
					pelExceededCount++;
				}
				if( pelSurfaceVerts != nmSurfaceVerts ) {
					mismatchCount++;
				}

				totalRaysTested++;
			}
		}

		safe_release( pBdpt );

		std::cout << "  max_eye_depth = " << maxEye << ":"
		          << " rays=" << totalRaysTested
		          << " maxPelSurface=" << maxPelSurfaceSeen
		          << " pelExceeded=" << pelExceededCount
		          << " nmExceeded=" << nmExceededCount
		          << " mismatches=" << mismatchCount
		          << std::endl;

		char msgNm[128];
		std::snprintf( msgNm, sizeof(msgNm),
			"DL-210: NM eye subpath surface bounce count <= max_eye_depth (%u)", maxEye );
		Check( nmExceededCount == 0, msgNm );

		char msgPel[128];
		std::snprintf( msgPel, sizeof(msgPel),
			"DL-210: Pel eye subpath surface bounce count <= max_eye_depth (%u)", maxEye );
		Check( pelExceededCount == 0, msgPel );

		char msgMatch[128];
		std::snprintf( msgMatch, sizeof(msgMatch),
			"DL-210: Pel and NM eye subpaths agree on surface bounce count at max_eye_depth (%u)", maxEye );
		Check( mismatchCount == 0, msgMatch );
	}

	safe_release( pJob );
	std::remove( path.c_str() );
}

//////////////////////////////////////////////////////////////////////
// Test 2: Multi-bounce Enclosed Scene Render Level
//
// Renders the enclosed diffuse box under:
//   1. `bdpt_pel_rasterizer` with `max_eye_depth 2`, `max_light_depth 2`
//   2. `bdpt_spectral_rasterizer` with `max_eye_depth 2`, `max_light_depth 2`
//
// At `max_eye_depth 2` with default `max_volume_bounce 64`:
// - Pre-fix: Pel BDPT runs up to 66 surface vertices, accumulating
//   substantially more multi-bounce indirect illumination than NM BDPT.
// - Post-fix: Pel BDPT and NM BDPT both truncate at 2 surface vertices
//   and agree on the mean radiance.
//////////////////////////////////////////////////////////////////////
static void TestEnclosedCornellBoxDepthParity()
{
	std::cout << std::endl << "--- Sub-test 2: Enclosed scene render parity (system level) ---" << std::endl;

	std::string scenePel = kEnclosedBoxSceneTemplate;
	scenePel +=
		"standard_shader\n"
		"{\n"
		"\tname global\n"
		"\tshaderop DefaultPathTracing\n"
		"}\n"
		"bdpt_pel_rasterizer\n"
		"{\n"
		"\tmax_eye_depth 2\n"
		"\tmax_light_depth 2\n"
		"\tsamples 64\n"
		"\tpixel_filter box\n"
		"\toidn_denoise FALSE\n"
		"}\n"
		"file_rasterizeroutput\n"
		"{\n"
		"\tpattern rendered/dl210_box_pel\n"
		"\ttype EXR\n"
		"\tbpp 32\n"
		"\tcolor_space Rec709RGB_Linear\n"
		"}\n";

	std::string sceneNM = kEnclosedBoxSceneTemplate;
	sceneNM +=
		"standard_shader\n"
		"{\n"
		"\tname global\n"
		"\tshaderop DefaultPathTracing\n"
		"}\n"
		"bdpt_spectral_rasterizer\n"
		"{\n"
		"\tmax_eye_depth 2\n"
		"\tmax_light_depth 2\n"
		"\tsamples 64\n"
		"\tnum_wavelengths 160\n"
		"\tspectral_samples 1\n"
		"\tpixel_filter box\n"
		"\toidn_denoise FALSE\n"
		"}\n"
		"file_rasterizeroutput\n"
		"{\n"
		"\tpattern rendered/dl210_box_spectral\n"
		"\ttype EXR\n"
		"\tbpp 32\n"
		"\tcolor_space Rec709RGB_Linear\n"
		"}\n";

	const double meanPel = RenderMean( scenePel );
	const double meanNM  = RenderMean( sceneNM );

	std::cout << "  Enclosed box at max_eye_depth 2, max_light_depth 2 (64 spp):" << std::endl;
	std::cout << "    Pel BDPT mean radiance:      " << meanPel << std::endl;
	std::cout << "    Spectral BDPT mean radiance: " << meanNM << std::endl;

	Check( meanPel > 0.0, "Pel BDPT render produced non-zero radiance" );
	Check( meanNM  > 0.0, "Spectral BDPT render produced non-zero radiance" );

	if( meanPel > 0.0 && meanNM > 0.0 ) {
		const double ratio = meanPel / meanNM;
		const double relDiff = std::fabs( meanPel - meanNM ) / meanNM * 100.0;
		std::cout << "    Pel / Spectral ratio:        " << ratio << " (rel diff " << relDiff << "%)" << std::endl;

		// Post-fix: Pel and Spectral BDPT agree within 8% Monte Carlo tolerance.
		// Pre-fix: Pel BDPT runs up to 66 surface vertices and exceeds Spectral BDPT by > 15-30%.
		Check( relDiff < 8.0,
			"DL-210: Pel BDPT and Spectral BDPT agree on mean radiance within 8% at max_eye_depth 2" );
	}
}

int Run()
{
	std::cout << "=== BDPTEyeDepthConsistencyTest ===" << std::endl;

	TestEyeSubpathBounceCap();
	TestEnclosedCornellBoxDepthParity();

	std::cout << std::endl;
	std::cout << "Passed: " << passCount << std::endl;
	std::cout << "Failed: " << failCount << std::endl;

	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_BDPTEyeDepthConsistencyTest

// ============================================================================
//  Sub-suite: BDPTGuidedContinuationTest (from BDPTGuidedContinuationTest.cpp)
// ============================================================================
namespace Suite_BDPTGuidedContinuationTest {
//////////////////////////////////////////////////////////////////////
//
//  BDPTGuidedContinuationTest.cpp - Generator-level red-proof for
//    DL-67 (docs/DEBT_LEDGER.md) on BDPT's eye and
//    light subpath generators: path guiding must not move the
//    expectation of the continuation weight at a MULTI-LOBE,
//    multi-emit SPF.
//
//  WHY GENERATOR LEVEL.  A full BDPT render cannot pin one-sample
//  guiding: the rasterizer scales the configured alpha by its adaptive
//  variance heuristic (`BDPTRasterizerBase`), which settles near 0.016
//  on the scene-level twin (BDPTStrategyBalanceTest's guided topology
//  L), so the one-sample branches fire on ~1% of vertices.  Here the
//  field is installed directly with `BDPTIntegrator::SetGuidingField`
//  at a FIXED alpha, and the quantity measured is the continuation
//  weight itself -- no MIS, no connection strategies, no film.
//
//  THE INVARIANT.
//
//   Eye side.  A camera ray hits a large plane at the origin at a
//   fixed incidence; the continuation escapes to a constant
//   environment, so the generator emits exactly three vertices
//   (camera, surface, synthetic env vertex) and the env vertex's stored
//   throughput IS the surface vertex's continuation weight.  Its mean
//   is the material's directional albedo `integral f(w) |cos w| dw`,
//   which a deterministic quadrature of the material's own `IBSDF`
//   gives independently of any integrator.  An UN-GUIDED row validates
//   that reference (green before and after the fix).
//
//   Light side.  A narrow spot light far along the same incidence
//   direction hits the plane; an enclosing sphere catches every
//   continuation, so the weight is `beta(v2) / beta(v1)`.  The
//   light-side estimator prices IMPORTANCE through a radiance-mode
//   `kray`, and `translucent_material` is not reciprocal (DL-223), so
//   the reference here is the UN-GUIDED generator's own mean at 4x the
//   sample count: guiding must reproduce it.
//
//  WHAT WAS BROKEN (pre-fix, `BDPTIntegrator.cpp` at master 6b91fd19).
//  A guide-SUBSTITUTED direction was priced `f_agg cos / (selectProb *
//  p_c)` -- a `1/selectProb` on a draw that is not conditioned on any
//  lobe; the kept direction divided `kray_I p_I` by a mixture built
//  from the lobe's OWN `p_I`; RIS candidate 0's proposal density was
//  `p_I` while candidate 1's was the aggregate, and a RIS pick of
//  candidate 0 was then priced as if substituted; a guide draw that
//  produced nothing fell back to the lobe's own direction; and a lobe
//  the generator never guides (`schlick_material`'s specular,
//  `translucent_material`'s transmission) kept `kray/q` un-weighted
//  while the guide, pricing the AGGREGATE BSDF, covered it too.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;


static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* what )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

static void CheckRel( double measured, double expected, double relTol, const char* what )
{
	const double relErr = expected != 0 ? std::fabs( measured / expected - 1.0 ) : std::fabs( measured );
	const bool ok = relErr <= relTol;
	if( ok ) {
		passCount++;
		std::cout << "    ok   " << what << "  measured=" << measured << " expected="
			<< expected << " relErr=" << relErr * 100.0 << "%" << std::endl;
	} else {
		failCount++;
		std::cout << "  FAIL: " << what << "  measured=" << measured << " expected="
			<< expected << " relErr=" << relErr * 100.0 << "% tol=" << relTol * 100.0 << "%"
			<< std::endl;
	}
}

#ifdef RISE_ENABLE_OPENPGL

class NullRasterizerOutput
	: public virtual IRasterizerOutput
	, public virtual Reference
{
protected:
	virtual ~NullRasterizerOutput() {}
public:
	virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
	virtual void OutputImage( const IRasterImage&, const Rect*, const unsigned int ) override {}
};

//! Builds the Job and renders one throwaway frame so the live
//! RayCaster / LightSampler / EnvironmentSampler exist.
struct Fixture
{
	IJobPriv* pJob;
	IRayCaster* pCaster;
	const IScene* pScene;
	std::string scenePath;

	Fixture() : pJob( 0 ), pCaster( 0 ), pScene( 0 ) {}

	bool Build( const std::string& sceneText, const char* tag )
	{
		std::error_code ec;
		std::filesystem::path dir = std::filesystem::temp_directory_path( ec );
		if( ec || dir.empty() ) dir = ".";
		char fname[256];
		std::snprintf( fname, sizeof(fname), "bdpt_guided_cont_%s_%d.RISEscene", tag, RiseTestPid() );
		scenePath = ( dir / fname ).generic_string();
		{
			std::ofstream ofs( scenePath );
			if( !ofs.is_open() ) return false;
			ofs << sceneText;
		}
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) return false;
		if( !pJob->LoadAsciiSceneAuto( scenePath.c_str() ) ) return false;

		pJob->RemoveRasterizerOutputs();
		NullRasterizerOutput* pOut = new NullRasterizerOutput();
		GlobalLog()->PrintNew( pOut, __FILE__, __LINE__, "test null output" );
		pJob->GetRasterizer()->AddRasterizerOutput( pOut );
		safe_release( pOut );

		std::srand( 991u );
		if( !pJob->Rasterize() ) return false;

		PixelBasedRasterizerHelper* pHelper =
			dynamic_cast<PixelBasedRasterizerHelper*>( pJob->GetRasterizer() );
		if( !pHelper ) return false;
		pCaster = pHelper->GetRayCaster();
		pScene = pJob->GetScene();
		return pCaster != 0 && pScene != 0;
	}

	~Fixture()
	{
		safe_release( pJob );
		if( !scenePath.empty() ) {
			std::remove( scenePath.c_str() );
		}
	}
};

//////////////////////////////////////////////////////////////////////
// Scenes.
//////////////////////////////////////////////////////////////////////

//! The three materials under test, each named `mat_under_test`.
//! DL-67 round 2 added the last three: a BLACK-diffuse schlick (the
//! realization can hold only a zero-weight diffuse ray -- external review
//! P1-1) and two materials under a 30-degree TILTED SHADING NORMAL (a
//! constant `normal_map_modifier`; the diffuse draw is dropped below the
//! geometric horizon on some realizations -- review P2).
//! DL-67 round 3 added one row per remaining multi-lobe SPF family
//! (both Ward models, isotropic Phong, Ashikhmin-Shirley -- review P2-3:
//! no test had exercised them under guiding) and a smooth
//! (roughness 0) `subsurfacescattering_material`, whose scattered lobes
//! are all DELTA -- mass only the BSDF technique can reach (review P1-A).
enum MaterialKind { kSchlick, kTranslucent, kLambertian,
	kSchlickBlackDiffuse, kLambertianTilted, kSchlickTilted,
	kWardIso, kWardAniso, kPhong, kAshikmin, kSmoothSSS, kHair };

static const char* MaterialName( MaterialKind k )
{
	switch( k ) {
		case kSchlick:             return "schlick_material";
		case kTranslucent:         return "translucent_material";
		case kSchlickBlackDiffuse: return "schlick_material (black diffuse)";
		case kLambertianTilted:    return "lambertian_material (30 deg tilted normal)";
		case kSchlickTilted:       return "schlick_material (30 deg tilted normal)";
		case kWardIso:             return "ward_isotropic_material";
		case kWardAniso:           return "ward_anisotropic_material";
		case kPhong:               return "isotropic_phong_material";
		case kAshikmin:            return "ashikminshirley_anisotropicphong_material";
		case kSmoothSSS:           return "subsurfacescattering_material (roughness 0)";
		default:                   return "lambertian_material";
	}
}

static bool IsTilted( MaterialKind k )
{
	return k == kLambertianTilted || k == kSchlickTilted;
}

//! A constant tangent-space normal (sin 30, 0, cos 30), stored linear:
//! a uniform 30-degree tilt of the shading normal toward +u.
static std::string TiltModifier()
{
	return
		"uniformcolor_painter\n{\n\tname pnt_tilt\n\tcolor 0.75 0.5 0.9330127\n"
		"\tcolorspace Rec709RGB_Linear\n}\n"
		"normal_map_modifier\n{\n\tname nm_tilt\n\tnormal_map pnt_tilt\n\tscale 1.0\n}\n";
}

static std::string MaterialChunk( MaterialKind k )
{
	switch( k ) {
        case kHair: return "hair_material\n{\n name mat_under_test\n sigma_a 0.1\n beta_m 0.3\n beta_n 0.3\n}\n";
		case kSchlickBlackDiffuse:
			return
				"uniformcolor_painter\n{\n\tname pnt_rd\n\tcolor 0 0 0\n}\n"
				"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.9 0.9 0.9\n}\n"
				"scalar_painter\n{\n\tname pnt_rough\n\tvalue 0.2\n}\n"
				"scalar_painter\n{\n\tname pnt_iso\n\tvalue 1.0\n}\n"
				"schlick_material\n{\n\tname mat_under_test\n\trd pnt_rd\n\trs pnt_rs\n"
				"\troughness pnt_rough\n\tisotropy pnt_iso\n}\n";
		case kLambertianTilted:
			return MaterialChunk( kLambertian ) + TiltModifier();
		case kSchlickTilted:
			return MaterialChunk( kSchlick ) + TiltModifier();
		case kWardIso:
			return
				"uniformcolor_painter\n{\n\tname pnt_rd\n\tcolor 0.4 0.4 0.4\n}\n"
				"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.5 0.5 0.5\n}\n"
				"ward_isotropic_material\n{\n\tname mat_under_test\n\trd pnt_rd\n\trs pnt_rs\n"
				"\talpha 0.3\n}\n";
		case kWardAniso:
			return
				"uniformcolor_painter\n{\n\tname pnt_rd\n\tcolor 0.4 0.4 0.4\n}\n"
				"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.5 0.5 0.5\n}\n"
				"ward_anisotropic_material\n{\n\tname mat_under_test\n\trd pnt_rd\n\trs pnt_rs\n"
				"\talphax 0.2\n\talphay 0.4\n}\n";
		case kPhong:
			return
				"uniformcolor_painter\n{\n\tname pnt_rd\n\tcolor 0.4 0.4 0.4\n}\n"
				"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.5 0.5 0.5\n}\n"
				"isotropic_phong_material\n{\n\tname mat_under_test\n\trd pnt_rd\n\trs pnt_rs\n"
				"\tN 20.0\n}\n";
		case kAshikmin:
			return
				"uniformcolor_painter\n{\n\tname pnt_rd\n\tcolor 0.4 0.4 0.4\n}\n"
				"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.5 0.5 0.5\n}\n"
				"ashikminshirley_anisotropicphong_material\n{\n\tname mat_under_test\n\trd pnt_rd\n"
				"\trs pnt_rs\n\tnu 40.0\n\tnv 10.0\n}\n";
		case kSmoothSSS:
			return
				"subsurfacescattering_material\n{\n\tname mat_under_test\n\tior 1.3\n"
				"\tabsorption 0.1\n\tscattering 1.0\n\tg 0.0\n\troughness 0.0\n}\n";
		case kSchlick:
			return
				"uniformcolor_painter\n{\n\tname pnt_rd\n\tcolor 0.5 0.5 0.5\n}\n"
				"uniformcolor_painter\n{\n\tname pnt_rs\n\tcolor 0.5 0.5 0.5\n}\n"
				"scalar_painter\n{\n\tname pnt_rough\n\tvalue 0.2\n}\n"
				"scalar_painter\n{\n\tname pnt_iso\n\tvalue 1.0\n}\n"
				"schlick_material\n{\n\tname mat_under_test\n\trd pnt_rd\n\trs pnt_rs\n"
				"\troughness pnt_rough\n\tisotropy pnt_iso\n}\n";
		case kTranslucent:
			return
				"uniformcolor_painter\n{\n\tname pnt_ref\n\tcolor 0.4 0.4 0.4\n}\n"
				"uniformcolor_painter\n{\n\tname pnt_tau\n\tcolor 0.5 0.5 0.5\n}\n"
				"translucent_material\n{\n\tname mat_under_test\n\tref pnt_ref\n\ttau pnt_tau\n"
				"\text 0.0\n\tN 4.0\n\tscattering 0.0\n}\n";
		default:
			return
				"uniformcolor_painter\n{\n\tname pnt_lam\n\tcolor 0.8 0.8 0.8\n}\n"
				"lambertian_material\n{\n\tname mat_under_test\n\treflectance pnt_lam\n}\n";
	}
}

static std::string Plane( MaterialKind k )
{
	return std::string(
		"clippedplane_geometry\n{\n\tname plane\n"
		"\tpta -50 -50 0\n\tptb 50 -50 0\n\tptc 50 50 0\n\tptd -50 50 0\n}\n"
		"standard_object\n{\n\tname obj_plane\n\tgeometry plane\n\tmaterial mat_under_test\n" )
		+ ( IsTilted( k ) ? "\tmodifier nm_tilt\n" : "" ) + "}\n";
}

static const char* kRasterizerAndCamera =
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
	"film\n{\n\twidth 4\n\theight 4\n}\n"
	"pinhole_camera\n{\n\tlocation 0 0 3\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 10.0\n}\n";

//! Eye scene: the plane under a constant environment.
static std::string EyeScene( MaterialKind k )
{
	return std::string( "RISE ASCII SCENE 7\n" )
		+ "uniformcolor_painter\n{\n\tname pnt_env\n\tcolor 0.6 0.6 0.6\n}\n"
		+ MaterialChunk( k ) + Plane( k ) + kRasterizerAndCamera
		+ "bdpt_pel_rasterizer\n{\n\tsamples 1\n\tmax_eye_depth 3\n\tmax_light_depth 3\n"
		  "\tpixel_filter box\n\toidn_denoise FALSE\n\tradiance_map pnt_env\n"
		  "\tradiance_background TRUE\n}\n";
}

static const Scalar kIncidenceDeg = 40.0;
static const Scalar kSpotDist = 50.0;

//! Light scene: the plane, a narrow spot light far along the
//! incidence direction, and an enclosing sphere that catches every
//! continuation.
static std::string LightScene( MaterialKind k )
{
	const Scalar t = kIncidenceDeg * PI / 180.0;
	std::ostringstream ss;
	ss << "RISE ASCII SCENE 7\n"
		<< MaterialChunk( k ) << Plane( k )
		<< "uniformcolor_painter\n{\n\tname pnt_wall\n\tcolor 0.5 0.5 0.5\n}\n"
		<< "lambertian_material\n{\n\tname mat_wall\n\treflectance pnt_wall\n}\n"
		<< "sphere_geometry\n{\n\tname enclosure\n\tradius 200\n}\n"
		<< "standard_object\n{\n\tname obj_enclosure\n\tgeometry enclosure\n\tmaterial mat_wall\n}\n"
		<< "spot_light\n{\n\tname spot\n\tposition "
		<< kSpotDist * std::sin( t ) << " 0 " << kSpotDist * std::cos( t )
		<< "\n\ttarget 0 0 0\n\tcolor 1 1 1\n\tpower 100.0\n\tinner 0.25\n\touter 0.5\n}\n"
		<< kRasterizerAndCamera
		<< "bdpt_pel_rasterizer\n{\n\tsamples 1\n\tmax_eye_depth 3\n\tmax_light_depth 3\n"
		   "\tpixel_filter box\n\toidn_denoise FALSE\n}\n";
	return ss.str();
}

//! The incoming direction: from +x/+z toward the origin at
//! `kIncidenceDeg` off the +Z normal (the spot light's own direction).
static Vector3 Incidence()
{
	const Scalar t = kIncidenceDeg * PI / 180.0;
	return Vector3( -std::sin( t ), 0, -std::cos( t ) );
}

//////////////////////////////////////////////////////////////////////
// Deterministic quadrature of `value(w) |cos(w, +Z)|` over the full
// sphere, at the hit the eye camera ray really produces (probed through
// the live scene), evaluated through the SAME
// `PathVertexEval::EvalBSDFAtSurface` and live IOR stack the path
// integrators use.
//////////////////////////////////////////////////////////////////////
static Scalar AlbedoQuadrature( const Fixture& fx, const Vector3& inDir, bool& ok )
{
	ok = false;
	const RasterizerState rast{};
	RayIntersection probe( Ray( Point3( -inDir.x, -inDir.y, -inDir.z ), inDir ), rast );
	fx.pScene->GetObjects()->IntersectRay( probe, true, true, false );
	if( !probe.geometric.bHit || !probe.pMaterial || !probe.pMaterial->GetBSDF() ) {
		return 0;
	}
	// The generators apply the intersection modifier (the tilt) before
	// scattering; the quadrature must see the same shading frame.
	if( probe.pModifier ) {
		probe.pModifier->Modify( probe.geometric );
	}
	const Vector3 shadingN = probe.geometric.vNormal;
	IORStack stack( 1.0 );
	stack.SetCurrentObject( probe.pObject );
	const IBSDF* pB = probe.pMaterial->GetBSDF();

	const unsigned int nz = 128, nphi = 128;
	const double dz = 2.0 / nz;
	const double dphi = TWO_PI / nphi;
	double sum = 0;
	for( unsigned int iz = 0; iz < nz; ++iz ) {
		const double z = -1.0 + ( iz + 0.5 ) * dz;
		const double r = std::sqrt( r_max( 0.0, 1.0 - z * z ) );
		double ring = 0;
		for( unsigned int ip = 0; ip < nphi; ++ip ) {
			const double phi = ( ip + 0.5 ) * dphi;
			const Vector3 w( r * std::cos( phi ), r * std::sin( phi ), z );
			// The generators' cosine is against the SHADING normal.
			ring += ColorMath::MaxValue(
				PathVertexEval::EvalBSDFAtSurface( pB, w, probe.geometric, &stack ) ) *
				std::fabs( Vector3Ops::Dot( w, shadingN ) );
		}
		sum += ring;
	}
	ok = true;
	return static_cast<Scalar>( sum * dz * dphi );
}

//////////////////////////////////////////////////////////////////////
// A trained guiding field about `axis` (cos^power "incident radiance"),
// every sample deposited at the origin so the field has one spatial
// region -- the same construction as PTGuidingMISPartitionTest's.
//////////////////////////////////////////////////////////////////////
static PathGuidingField* BuildField( const Vector3& axis, const double power )
{
	PathGuidingConfig config;
	config.enabled = true;
	PathGuidingField* guide = new PathGuidingField( config,
		Point3( -2, -2, -2 ), Point3( 2, 2, 2 ) );
	GlobalLog()->PrintNew( guide, __FILE__, __LINE__, "guiding field" );
	guide->BeginTrainingIteration();
	const unsigned int kSamples = 4096;
	const Point3 at( 0, 0, 0 );
	for( unsigned int i = 0; i < kSamples; ++i ) {
		const Scalar z = -1 + 2 * ( i + 0.5 ) / kSamples;
		const Scalar phi = i * 2.399963229728653;
		const Scalar r = std::sqrt( 1 - z * z );
		const Vector3 dir( r * std::cos( phi ), r * std::sin( phi ), z );
		const Scalar c = Vector3Ops::Dot( dir, axis );
		const Scalar lum = c > 0 ? std::pow( (double)c, power ) : 0.0;
		if( lum <= 1e-9 ) {
			guide->AddZeroValueSample( at, dir );
		} else {
			guide->AddSample( at, dir, 1, 1 / ( 4 * PI ), lum, false );
		}
	}
	guide->EndTrainingIteration();
	return guide;
}

struct GuidingMode
{
	const char*			name;
	GuidingSamplingType	type;
	Scalar				alpha;		///< 0 = un-guided
};

static const GuidingMode kModes[] = {
	{ "one-sample alpha 0.7", eGuidingOneSampleMIS, 0.7 },
	{ "RIS",                  eGuidingRIS,          0.7 },
};

//! DL-67 round 3 (review P3): every fixture draws from its OWN seed block
//! -- round 2's ranges were disjoint within one fixture but restarted at
//! the same base in every RunEyeFurnace / RunLightFurnace call, so rows
//! of different fixtures shared their per-sample streams.
static const unsigned int kSeedBlock = 8000000;
static unsigned int FixtureSeedBase( const unsigned int fixtureIndex )
{
	return 100000000u + fixtureIndex * kSeedBlock;
}

//////////////////////////////////////////////////////////////////////
// Eye-side batch: mean continuation weight over `n` eye subpaths.
//////////////////////////////////////////////////////////////////////
static Scalar EyeBatch(
	const Fixture& fx,
	PathGuidingField* guide,
	const GuidingMode& mode,
	const bool bNM,
	const unsigned int n,
	const unsigned int seedBase,
	unsigned int& nEscaped,
	Scalar* pStdErr = 0 )
{
	BDPTIntegrator* bdpt = new BDPTIntegrator( 3, 3, StabilityConfig() );
	GlobalLog()->PrintNew( bdpt, __FILE__, __LINE__, "bdpt integrator" );
	bdpt->SetLightSampler( fx.pCaster->GetLightSampler() );
	bdpt->SetGuidingField( mode.alpha > 0 ? guide : 0, 0, mode.alpha, 4, 0, mode.type, 2 );

	const Vector3 inDir = Incidence();
	const Ray camRay( Point3( -inDir.x, -inDir.y, -inDir.z ), inDir );
	std::vector<BDPTVertex> verts;
	std::vector<uint32_t> starts;
	double sum = 0;
	double sumSq = 0;
	nEscaped = 0;
	for( unsigned int i = 0; i < n; ++i ) {
		RandomNumberGenerator rng( seedBase + i );
		IndependentSampler sampler( rng );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		verts.clear();
		starts.clear();
		if( bNM ) {
			bdpt->GenerateEyeSubpathNM( rc, camRay, Point2( 0, 0 ), *fx.pScene, *fx.pCaster,
				sampler, verts, starts, 550.0, 0 );
		} else {
			bdpt->GenerateEyeSubpath( rc, camRay, Point2( 0, 0 ), *fx.pScene, *fx.pCaster,
				sampler, verts, starts );
		}
		if( verts.size() == 3 && verts[2].pEnvLight != 0 ) {
			nEscaped++;
			const double w = bNM ? verts[2].throughputNM : ColorMath::MaxValue( verts[2].throughput );
			sum += w;
			sumSq += w * w;
		}
	}
	bdpt->release();
	const double mean = sum / n;
	if( pStdErr ) {
		*pStdErr = static_cast<Scalar>( std::sqrt( r_max( 0.0, sumSq / n - mean * mean ) / n ) );
	}
	return static_cast<Scalar>( mean );
}

//////////////////////////////////////////////////////////////////////
// Light-side batch: mean `beta(v2) / beta(v1)` over `n` light subpaths
// whose first surface vertex is the plane.
//////////////////////////////////////////////////////////////////////
static Scalar LightBatch(
	const Fixture& fx,
	PathGuidingField* guide,
	const GuidingMode& mode,
	const unsigned int n,
	const unsigned int seedBase,
	unsigned int& nOnPlane )
{
	BDPTIntegrator* bdpt = new BDPTIntegrator( 3, 3, StabilityConfig() );
	GlobalLog()->PrintNew( bdpt, __FILE__, __LINE__, "bdpt integrator" );
	bdpt->SetLightSampler( fx.pCaster->GetLightSampler() );
	bdpt->SetGuidingField( 0, mode.alpha > 0 ? guide : 0, mode.alpha, 0, 4, mode.type, 2 );

	std::vector<BDPTVertex> verts;
	std::vector<uint32_t> starts;
	double sum = 0;
	nOnPlane = 0;
	for( unsigned int i = 0; i < n; ++i ) {
		RandomNumberGenerator rng( seedBase + i );
		IndependentSampler sampler( rng );
		verts.clear();
		starts.clear();
		bdpt->GenerateLightSubpath( *fx.pScene, *fx.pCaster, sampler, verts, starts, rng );
		if( verts.size() < 2 || verts[1].type != BDPTVertex::SURFACE ||
			std::fabs( verts[1].position.z ) > 1e-3 ) {
			continue;
		}
		nOnPlane++;
		const Scalar b1 = ColorMath::MaxValue( verts[1].throughput );
		if( b1 <= 0 ) {
			continue;
		}
		if( verts.size() >= 3 ) {
			sum += ColorMath::MaxValue( verts[2].throughput ) / b1;
		}
	}
	bdpt->release();
	return nOnPlane > 0 ? static_cast<Scalar>( sum / nOnPlane ) : Scalar( 0 );
}

static void RunEyeFurnace( MaterialKind k, const unsigned int fixtureIndex, PathGuidingField* const (&eyeGuides)[2] )
{
	std::cout << "BDPT eye generator, " << MaterialName( k )
		<< " at " << kIncidenceDeg << " deg under a constant environment" << std::endl;
	Fixture fx;
	Check( fx.Build( EyeScene( k ), "eye" ), "eye fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	bool ok = false;
	const Scalar albedo = AlbedoQuadrature( fx, Incidence(), ok );
	Check( ok, "eye fixture: the camera ray hits the plane's material" );
	if( !ok ) return;
	std::cout << "    directional albedo (quadrature) " << albedo << std::endl;

	const unsigned int kN = 12000;
	unsigned int nEsc = 0;
	{
		const GuidingMode off{ "un-guided", eGuidingOneSampleMIS, 0.0 };
		const Scalar m = EyeBatch( fx, 0, off, false, kN, FixtureSeedBase( fixtureIndex ), nEsc );
		Check( nEsc > kN / 2, "eye un-guided: most subpaths escape to the environment" );
		const std::string label = std::string( "eye " ) + MaterialName( k ) +
			" [un-guided]: continuation weight reads the quadrature albedo";
		CheckRel( m, albedo, 0.05, label.c_str() );
	}

	const double power = 64.0;
	const unsigned int numAxes = ( k == kSchlick || k == kTranslucent || k == kSchlickTilted ) ? 2u : 1u;
	// Distinct, non-overlapping per-row seed ranges (external review P3:
	// `seed += 1000` with 200000 samples made consecutive rows share
	// ~99.5% of their per-sample seeds, so the rows were not independent).
	unsigned int seed = FixtureSeedBase( fixtureIndex ) + kN;
	for( unsigned int ai = 0; ai < numAxes; ++ai ) {
		PathGuidingField* guide = eyeGuides[ai];
		for( unsigned int mi = 0; mi < sizeof( kModes ) / sizeof( kModes[0] ); ++mi ) {
			for( unsigned int nm = 0; nm < 2; ++nm ) {
				if( nm == 1 && ( k != kSchlick || ai != 0 ) ) {
					continue;
				}
				Scalar se = 0;
				const Scalar m = EyeBatch( fx, guide, kModes[mi], nm == 1, kN, seed, nEsc, &se );
				seed += kN;
				std::cout << "    z = " << ( m - albedo ) / r_max( se, Scalar( 1e-12 ) )
					<< " (standard error " << se << ")" << std::endl;
				std::ostringstream label;
				label << "eye " << MaterialName( k ) << " [" << kModes[mi].name
					<< ( nm ? ", NM" : ", RGB" ) << ", guide axis " << ai
					<< " cos^" << power << "]: guided continuation reads the albedo";
				CheckRel( m, albedo, 0.05, label.str().c_str() );
			}
		}
	}
}

static void RunLightFurnace( MaterialKind k, const unsigned int fixtureIndex, PathGuidingField* softGuide )
{
	std::cout << "BDPT light generator, " << MaterialName( k )
		<< ": guided vs un-guided continuation weight" << std::endl;
	Fixture fx;
	Check( fx.Build( LightScene( k ), "light" ), "light fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	unsigned int nOn = 0;
	const GuidingMode off{ "un-guided", eGuidingOneSampleMIS, 0.0 };
	const Scalar reference = LightBatch( fx, 0, off, 48000, FixtureSeedBase( fixtureIndex ), nOn );
	Check( nOn > 24000, "light un-guided: most light subpaths land on the plane" );
	std::cout << "    un-guided reference " << reference << " over " << nOn << " subpaths" << std::endl;

	unsigned int seed = FixtureSeedBase( fixtureIndex ) + 100000;
	for( unsigned int mi = 0; mi < sizeof( kModes ) / sizeof( kModes[0] ); ++mi ) {
		const Scalar m = LightBatch( fx, softGuide, kModes[mi], 15000, seed, nOn );
		seed += 100000;
		std::ostringstream label;
		label << "light " << MaterialName( k ) << " [" << kModes[mi].name
			<< ", guide axis 0]: guided continuation matches un-guided";
		CheckRel( m, reference, 0.05, label.str().c_str() );
	}
}

//////////////////////////////////////////////////////////////////////
// DL-67 round 3 (external review P1-A): a smooth `subsurfacescattering_
// material` (roughness 0) scatters ONLY delta lobes, which the guide
// cannot produce -- their mass belongs entirely to the BSDF technique
// (W_b = 1), which fires with probability 1 - a.  A one-sample alpha of
// 1 made that probability zero and the delta transport vanished
// (d56ace70 read EXACTLY 0 here).  The firing probability is now capped
// strictly below 1 (`GuidingOneSampleProbability`), so alpha 1.0
// must still read the un-guided expectation.  No quadrature reference
// exists for a delta lobe, so the reference is a 4x-sample un-guided
// run and each row is judged by a combined-standard-error z score.
//////////////////////////////////////////////////////////////////////
static void RunDeltaLobeFurnace( const unsigned int fixtureIndex, PathGuidingField* softGuide )
{
	const MaterialKind k = kSmoothSSS;
	std::cout << "BDPT eye generator, " << MaterialName( k )
		<< " at " << kIncidenceDeg << " deg: delta lobes under one-sample alpha up to 1" << std::endl;
	Fixture fx;
	Check( fx.Build( EyeScene( k ), "eye delta" ), "delta-lobe eye fixture builds" );
	if( !fx.pCaster || !fx.pScene ) return;

	const unsigned int kN = 15000;
	unsigned int seed = FixtureSeedBase( fixtureIndex );
	unsigned int nEsc = 0;
	Scalar seRef = 0;
	const GuidingMode off{ "un-guided", eGuidingOneSampleMIS, 0.0 };
	const Scalar ref = EyeBatch( fx, 0, off, false, 4 * kN, seed, nEsc, &seRef );
	seed += 4 * kN;
	std::cout << "    un-guided reference " << ref << " (standard error " << seRef << ")" << std::endl;
	Check( ref > 0, "delta-lobe eye: the un-guided reference is positive" );

	const GuidingMode modes[2] = {
		{ "one-sample alpha 1.0", eGuidingOneSampleMIS, 1.0 },
		{ "RIS", eGuidingRIS, 1.0 } };
	for( unsigned int mi = 0; mi < 2; ++mi ) {
		Scalar se = 0;
		const Scalar m = EyeBatch( fx, softGuide, modes[mi], false, kN, seed, nEsc, &se );
		seed += kN;
		const Scalar z = ( m - ref ) / r_max( Scalar( std::sqrt( se * se + seRef * seRef ) ), Scalar( 1e-12 ) );
		std::cout << "    [" << modes[mi].name << "] " << m << " (standard error " << se
			<< "), z = " << z << " against the un-guided reference" << std::endl;
		std::ostringstream label;
		label << "eye " << MaterialName( k ) << " [" << modes[mi].name
			<< "]: delta transport survives guiding (|z| <= 4)";
		Check( m > 0 && std::fabs( z ) <= 4.0, label.str().c_str() );
	}
}

// DL-483: actual trained-field eye generators, not hard-coded metadata.
static void RunHairCapLabels()
{
    Fixture fx;
    Check(fx.Build(EyeScene(kHair),"hair_cap"),"DL483 hair fixture builds");
    if(!fx.pScene || !fx.pCaster) return;
    PathGuidingField* guide=BuildField(Vector3(0,0,1),10);
    const Vector3 d=Incidence();
    const Ray ray(Point3(-d.x,-d.y,-d.z),d);
    for(bool nm:{false,true}) for(const auto& mode:kModes) {
        StabilityConfig sc; sc.maxDiffuseBounce=0; sc.maxGlossyBounce=8;
        auto* guided=new BDPTIntegrator(3,3,sc);
        auto* plain=new BDPTIntegrator(3,3,sc);
        guided->SetLightSampler(fx.pCaster->GetLightSampler());
        plain->SetLightSampler(fx.pCaster->GetLightSampler());
        guided->SetGuidingField(guide,0,mode.alpha,4,0,mode.type,2);
        unsigned checked=0,wrong=0,changed=0;
        for(unsigned i=0;i<512;++i) {
            std::vector<BDPTVertex> a,b; std::vector<uint32_t> starts;
            auto trace=[&](BDPTIntegrator* integrator,std::vector<BDPTVertex>& v) {
                RandomNumberGenerator rng(483000+i); IndependentSampler sampler(rng);
                RuntimeContext rc(rng,RuntimeContext::PASS_NORMAL,false);
                if(nm) integrator->GenerateEyeSubpathNM(rc,ray,Point2(0,0),*fx.pScene,*fx.pCaster,sampler,v,starts,550,0);
                else integrator->GenerateEyeSubpath(rc,ray,Point2(0,0),*fx.pScene,*fx.pCaster,sampler,v,starts);
            };
            trace(guided,a);starts.clear();trace(plain,b);
            if(a.size()>1) { ++checked; if(a[1].capType!=ScatteredRay::eRayReflection) ++wrong; }
            if(a.size()>2 && b.size()>2 && Vector3Ops::Magnitude(Vector3Ops::mkVector3(a[2].position,b[2].position))>1e-8) ++changed;
        }
        std::cout<<"DL483 hair "<<mode.name<<" nm="<<nm<<" checked="<<checked<<" wrong="<<wrong<<" changed outgoing="<<changed<<std::endl;
        Check(checked>=128,"DL483 enough production hair stamps");
        Check(wrong==0,"DL483 guide preserves single reflection label under diffuse cap zero");
        Check(changed>=16,"DL483 trained guide substitutes actual outgoing directions");
        guided->release();plain->release();
    }
    guide->release();
}

int Run(int argc,char** argv)
{
	GlobalLog();
    if(argc==2 && std::string(argv[1])=="--dl483-only") { RunHairCapLabels();std::cout<<passCount<<" passed, "<<failCount<<" failed\n";return failCount?1:0; }
    RunHairCapLabels();
	PathGuidingField* eyeGuides[2] = {
		BuildField( Vector3Ops::Normalize( Vector3( -0.6, 0.0, 0.8 ) ), 64.0 ),
		BuildField( Vector3Ops::Normalize( Vector3( 0.3, 0.0, -0.95 ) ), 64.0 ) };
	PathGuidingField* softGuide =
		BuildField( Vector3Ops::Normalize( Vector3( -0.6, 0.0, 0.8 ) ), 2.0 );

	unsigned int fixture = 0;
	RunEyeFurnace( kLambertian, fixture++, eyeGuides );
	RunEyeFurnace( kSchlick, fixture++, eyeGuides );
	RunEyeFurnace( kTranslucent, fixture++, eyeGuides );
	RunEyeFurnace( kSchlickBlackDiffuse, fixture++, eyeGuides );
	RunEyeFurnace( kSchlickTilted, fixture++, eyeGuides );
	RunEyeFurnace( kAshikmin, fixture++, eyeGuides );
	RunDeltaLobeFurnace( fixture++, softGuide );
	RunLightFurnace( kSchlick, fixture++, softGuide );
	RunLightFurnace( kTranslucent, fixture++, softGuide );
	RunLightFurnace( kSchlickBlackDiffuse, fixture++, softGuide );

	eyeGuides[0]->release();
	eyeGuides[1]->release();
	softGuide->release();

	std::cout << std::endl;
	std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
	if( failCount == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	}
	return 1;
}

#else

int Run(int, char**)
{
	std::cout << "BDPTGuidedContinuationTest: build without OpenPGL -- no guiding to test" << std::endl;
	std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
	(void)Check;
	(void)CheckRel;
	return 0;
}

#endif

} // namespace Suite_BDPTGuidedContinuationTest

// ============================================================================
//  Sub-suite: BDPTSeeThroughMISPartitionTest (from BDPTSeeThroughMISPartitionTest.cpp)
// ============================================================================
namespace Suite_BDPTSeeThroughMISPartitionTest {
//////////////////////////////////////////////////////////////////////
//
//  BDPTSeeThroughMISPartitionTest.cpp - DL-424/425 review follow-up:
//  a DETERMINISTIC partition-of-unity check for BDPT's see-through s = 1
//  strategy (docs/DEBT_LEDGER.md section 11).
//
//  Tabs: 4
//  Comments:
//
//    A synthetic path  L - S1..Sk - D - [D2] - E  (L a point light, Si
//    thin-weave delta pass-throughs on the straight segment L -> D, D and
//    D2 diffuse, E a pinhole camera) is built vertex by vertex, and every
//    strategy BDPT evaluates for it is split out of the SAME full-path
//    densities exactly as ConnectAndEvaluate leaves them (light-side
//    density l[i], eye-side density e[i]; the delta-transparency zeros:
//    the vertex after a delta scatter has forward density 0).  The
//    strategies that exist are the light-tracing ones whose light subpath
//    passes the gaps and the see-through connection (s = 1, gaps = k,
//    whose eye endpoint carries pdfRev = the light's emission density
//    toward D times the gaps' pseudo-probabilities, converted to area
//    over |L - D|).  Everything else crosses a delta edge and evaluates
//    zero.  MISWeight over the existing strategies must sum to 1.
//
//    Variants: one / two gaps; with / without D2; generous depth caps and
//    caps that cut one family (max_light_depth too small for a light
//    walk to reach D2, max_eye_depth too small for the see-through's eye
//    walk to reach D) -- the strategies that cannot exist under a cap are
//    then left out of the sum, which must not exceed 1 (BDPT's standard
//    ratio walk ignores caps, so truncation alone can leave it below 1).
//
//    A second check pins the pairing guard: a light subpath whose gap
//    did NOT record its pseudo-probability (passThroughProb 0, the
//    state a future SPF emitting its gap ray with a different type would
//    produce if the recording keyed on the type) breaks the partition --
//    the sum moves off 1.  That configuration also trips the MISWeight
//    assert in an assert-enabled build, so it is evaluated only when
//    NDEBUG is defined.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const std::string& name )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << name << std::endl;
	}
}

namespace
{
	//! Minimal material: only identity and HasDeltaPassThrough matter to
	//! MISWeight.
	class StubMaterial : public IMaterial, public Reference
	{
		bool passThrough;
	protected:
		virtual ~StubMaterial() {}
	public:
		explicit StubMaterial( bool p ) : passThrough( p ) {}
		IBSDF* GetBSDF() const override { return nullptr; }
		ISPF* GetSPF() const override { return nullptr; }
		IEmitter* GetEmitter() const override { return nullptr; }
		bool HasDeltaPassThrough() const override { return passThrough; }
	};

	enum Kind { kLight, kGap, kDiffuse, kCamera };

	struct PathSpec
	{
		std::vector<Kind>		kinds;
		std::vector<Point3>		pos;
		std::vector<Scalar>		l;			// light-side area density
		std::vector<Scalar>		e;			// eye-side area density
		std::vector<Scalar>		gapProb;	// pseudo-probability per gap
	};

	struct Ctx
	{
		const PointLight*	light;
		const StubMaterial*	gap;
		const StubMaterial*	diffuse;
	};

	//! Gap-chain see-through density of D: emission density toward D times
	//! the gap product, to area at D over |L - D| (as the integrator does).
	Scalar SeeThroughArea( const PathSpec& p, unsigned int dIdx, const Ctx& c )
	{
		const Vector3 dL = Vector3Ops::mkVector3( p.pos[dIdx], p.pos[0] );
		const Scalar d2 = Vector3Ops::SquaredModulus( dL );
		const Vector3 dir = dL * ( Scalar( 1 ) / std::sqrt( d2 ) );
		Scalar prob = 1;
		for( unsigned int q = 1; q < dIdx; q++ ) prob *= p.gapProb[q];
		const Vector3 n( 0, 0, 1 );
		return BDPTUtilities::SolidAngleToArea( c.light->pdfDirection( dir ) * prob,
			std::fabs( Vector3Ops::Dot( n, dir ) ), d2 );
	}

	BDPTVertex MakeVertex( const PathSpec& p, unsigned int i, const Ctx& c, bool lightSide )
	{
		BDPTVertex v;
		v.position = p.pos[i];
		v.geomNormal = Vector3( 0, 0, 1 );
		v.normal = v.geomNormal;
		switch( p.kinds[i] ) {
		case kLight:
			v.type = BDPTVertex::LIGHT;
			v.pLight = c.light;
			v.isDelta = true;
			v.isConnectible = false;
			break;
		case kGap:
			v.type = BDPTVertex::SURFACE;
			v.pMaterial = c.gap;
			v.isDelta = true;
			v.isConnectible = true;
			v.passThroughProb = lightSide ? p.gapProb[i] : 0;
			break;
		case kDiffuse:
			v.type = BDPTVertex::SURFACE;
			v.pMaterial = c.diffuse;
			break;
		case kCamera:
			v.type = BDPTVertex::CAMERA;
			break;
		}
		v.isLightSubpathVertex = lightSide;
		v.pdfFwd = lightSide ? p.l[i] : p.e[i];
		v.pdfRev = lightSide ? p.e[i] : p.l[i];
		return v;
	}

	//! Sum of MISWeight over every strategy BDPT evaluates (nonzero
	//! contribution) for the path, under the integrator's caps.
	Scalar PartitionSum( const PathSpec& p, const Ctx& c, unsigned int maxEye,
		unsigned int maxLight, bool recordGapProbs, std::string& detail,
		bool lightSideSeesThrough = true )
	{
		StabilityConfig stab;
		BDPTIntegrator* integ = new BDPTIntegrator( maxEye, maxLight, stab );

		const unsigned int n = static_cast<unsigned int>( p.kinds.size() );
		unsigned int dIdx = 1;
		while( p.kinds[dIdx] == kGap ) dIdx++;
		const unsigned int k = dIdx - 1;

		// Light walk surfaces/iterations to reach vertex i (gaps count).
		auto lightReaches = [&]( unsigned int lastIdx ) {
			return lastIdx <= maxLight;		// vertices 1..lastIdx are all surfaces
		};
		// Eye walk: camera + surfaces back to index j (n-1 .. j).
		auto eyeReaches = [&]( unsigned int firstIdx ) {
			return ( n - 1 - firstIdx ) <= maxEye;
		};

		Scalar sum = 0;
		char buf[128];
		detail.clear();

		// Light tracing / interior connections: s >= dIdx + 1 (light
		// subpath passes all gaps and reaches D), t >= 1, s + t = n.
		for( unsigned int s = dIdx + 1; s + 1 <= n; s++ ) {
			const unsigned int t = n - s;
			if( !lightReaches( s - 1 ) || !eyeReaches( n - t ) ) continue;
			std::vector<BDPTVertex> lv, ev;
			for( unsigned int i = 0; i < s; i++ ) {
				BDPTVertex v = MakeVertex( p, i, c, true );
				if( !recordGapProbs ) v.passThroughProb = 0;
				lv.push_back( v );
			}
			for( unsigned int j = 0; j < t; j++ ) ev.push_back( MakeVertex( p, n - 1 - j, c, false ) );
			BDPTIntegrator::SeeThroughMIS st;
			st.live = lightSideSeesThrough;
			st.gaps = 0;
			const Scalar w = integ->MISWeight( lv, ev, s, t, &st );
			std::snprintf( buf, sizeof(buf), " (%u,%u)=%.6f", s, t, w );
			detail += buf;
			sum += w;
		}

		// See-through: s = 1, t = n - 1 - k (eye walk reaches D).
		{
			const unsigned int t = n - 1 - k;
			if( eyeReaches( dIdx ) ) {
				std::vector<BDPTVertex> lv, ev;
				lv.push_back( MakeVertex( p, 0, c, true ) );
				lv[0].pdfRev = 0;			// a point light is never hit
				for( unsigned int j = 0; j < t; j++ ) ev.push_back( MakeVertex( p, n - 1 - j, c, false ) );
				ev[t - 1].pdfRev = SeeThroughArea( p, dIdx, c );
				BDPTIntegrator::SeeThroughMIS st;
				st.live = true;
				st.gaps = k;
				const Scalar w = integ->MISWeight( lv, ev, 1, t, &st );
				std::snprintf( buf, sizeof(buf), " ST(1,%u)=%.6f", t, w );
				detail += buf;
				sum += w;
			}
		}

		safe_release( integ );
		return sum;
	}

	PathSpec MakePath( unsigned int gaps, bool withD2 )
	{
		PathSpec p;
		// L at z = 3, gaps on the straight segment down to D at the origin.
		p.kinds.push_back( kLight );	p.pos.push_back( Point3( 0, 0, 3 ) );
		for( unsigned int g = 0; g < gaps; g++ ) {
			p.kinds.push_back( kGap );
			p.pos.push_back( Point3( 0, 0, 2.0 - 0.5 * g ) );
		}
		p.kinds.push_back( kDiffuse );	p.pos.push_back( Point3( 0, 0, 0 ) );
		if( withD2 ) {
			p.kinds.push_back( kDiffuse );	p.pos.push_back( Point3( 1.5, 0.5, 0.8 ) );
		}
		p.kinds.push_back( kCamera );	p.pos.push_back( Point3( 0.3, -0.4, 4 ) );

		const unsigned int n = static_cast<unsigned int>( p.kinds.size() );
		p.l.assign( n, 0 );
		p.e.assign( n, 0 );
		p.gapProb.assign( n, 0 );
		// Arbitrary positive densities; the delta-transparency zeros are
		// what BDPT stores: l = 0 right after a delta scatter on the light
		// side (D after the last gap, a gap after a gap), e = 0 right after
		// a delta scatter on the eye side (the vertex before each gap).
		const Scalar lv[] = { 1.0, 0.31, 0.27, 0.9, 0.44, 0.6, 0.5 };
		const Scalar evv[] = { 0.0, 0.52, 0.47, 1.7, 0.83, 1.0, 1.0 };
		for( unsigned int i = 0; i < n; i++ ) {
			p.l[i] = lv[i % 7];
			p.e[i] = evv[i % 7];
			if( p.kinds[i] == kGap ) p.gapProb[i] = 0.3 + 0.1 * i;
		}
		for( unsigned int i = 1; i < n; i++ ) {
			if( p.kinds[i - 1] == kGap ) p.l[i] = 0;
		}
		for( unsigned int i = 0; i + 1 < n; i++ ) {
			if( p.kinds[i + 1] == kGap ) p.e[i] = 0;
		}
		// Balance the two families at D: the see-through's density of D
		// is ~3e-3 here (1/(4 pi) * gaps / |L - D|^2), so give the eye
		// walk a comparable density there and both weights are O(1).
		{
			unsigned int d = 1;
			while( p.kinds[d] == kGap ) d++;
			p.e[d] = 0.004 / gaps;
		}
		p.e[0] = 0;					// L never hit
		p.e[n - 1] = 1;				// camera pixel density
		return p;
	}
}

int Run()
{
	std::cout << "BDPTSeeThroughMISPartitionTest (DL-424/425 follow-up)" << std::endl;

	PointLight* light = new PointLight( 1.0, RISEPel( 1, 1, 1 ), false );
	StubMaterial* gap = new StubMaterial( true );
	StubMaterial* diffuse = new StubMaterial( false );
	const Ctx c = { light, gap, diffuse };

	struct Variant { unsigned int gaps; bool d2; unsigned int maxEye, maxLight; const char* label; };
	const Variant variants[] = {
		{ 1, false, 8, 8, "1 gap, L-S-D-E" },
		{ 2, false, 8, 8, "2 gaps, L-S-S-D-E" },
		{ 1, true,  8, 8, "1 gap, L-S-D-D2-E" },
		{ 2, true,  8, 8, "2 gaps, L-S-S-D-D2-E" },
		{ 1, true,  8, 2, "1 gap + D2, max_light_depth 2 (no light walk to D2)" },
		{ 1, true,  1, 8, "1 gap + D2, max_eye_depth 1 (no see-through to D)" },
		{ 2, true,  8, 3, "2 gaps + D2, max_light_depth 3" },
	};
	for( const Variant& v : variants ) {
		const PathSpec p = MakePath( v.gaps, v.d2 );
		std::string detail;
		const Scalar sum = PartitionSum( p, c, v.maxEye, v.maxLight, true, detail );
		std::cout << "  " << v.label << ": sum " << sum << "  [" << detail << " ]" << std::endl;
		if( v.maxEye >= 8 && v.maxLight >= 8 ) {
			Check( std::fabs( sum - 1.0 ) < 1e-9, std::string( "partition of unity: " ) + v.label );
		} else {
			// Under a cap BDPT's STANDARD ratio walk still reserves mass
			// for strategies past the cap (ordinary truncation, an
			// under-count); the see-through rule may only ever leave
			// strategies OUT, so the sum must not exceed 1.
			Check( sum <= 1.0 + 1e-9 && sum > 0.5, std::string( "no over-count under caps: " ) + v.label );
		}
	}

	// Contrast (assert-free): light-tracing strategies that do not count
	// the see-through connection while it still counts them -- the
	// one-sided bookkeeping the pairing exists to prevent -- over-count.
	{
		const PathSpec p = MakePath( 1, true );
		std::string detail;
		const Scalar sum = PartitionSum( p, c, 8, 8, true, detail, false );
		std::cout << "  contrast, light side blind to the see-through: sum " << sum << "  [" << detail << " ]" << std::endl;
		Check( sum > 1.0 + 1e-3, "one-sided see-through bookkeeping double counts (sum > 1)" );
	}

#ifdef NDEBUG
	// Pairing guard (see the header): an unrecorded gap pseudo-probability
	// breaks the partition, which is what the recording / assert guard.
	{
		const PathSpec p = MakePath( 1, true );
		std::string detail;
		const Scalar sum = PartitionSum( p, c, 8, 8, false, detail );
		std::cout << "  unrecorded gap probability: sum " << sum << "  [" << detail << " ]" << std::endl;
		Check( sum > 1.0 + 1e-6, "unrecorded gap probability double counts (sum > 1)" );
	}
#endif

	safe_release( light );
	safe_release( gap );
	safe_release( diffuse );

	std::cout << "\nBDPTSeeThroughMISPartitionTest: " << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_BDPTSeeThroughMISPartitionTest

// ============================================================================
//  Sub-suite: BDPTVertexRIGRebuildTest (from BDPTVertexRIGRebuildTest.cpp)
// ============================================================================
namespace Suite_BDPTVertexRIGRebuildTest {
//////////////////////////////////////////////////////////////////////
//
//  BDPTVertexRIGRebuildTest.cpp - Verifies that
//    PathVertexEval::PopulateRIGFromVertex copies every surface-state
//    field from a BDPTVertex into a freshly-built
//    RayIntersectionGeometric.
//
//    Why this test exists:  BDPT and VCM used to contain several
//    sites that each manually reconstructed a
//    RayIntersectionGeometric from a stored BDPTVertex and then handed
//    that `ri` to a BSDF / painter.  When a new field was added to
//    RayIntersectionGeometric (e.g. vertex color) and to the
//    BDPTVertex mirror, some of those sites were silently left out,
//    biasing one BDPT strategy's BSDF evaluation relative to the
//    others and producing fireflies in MIS-weighted output.  Every
//    reconstruction now goes through the one helper -- six call sites
//    inside PathVertexEval.h itself (the RGB and NM BSDF / pdf
//    evaluators plus their two BSSRDF-profile branches), five in
//    BDPTIntegrator.cpp and two in VCMIntegrator.cpp, all of which
//    reach it by name, so the helper IS the copy list.  This test is
//    the canary on that helper: if a future refactor drops a field
//    from it, the corresponding sentinel assertion below fails.
//
//    GRANULARITY IS THE SCALAR, POINTER OR FLAG -- never the struct.
//    Three of the mirrored fields (derivatives, signals, txFootprint)
//    are themselves structs, and a member-by-member copy that dropped
//    one member would still look like a copy at the struct level, so
//    each of their members gets its own uniquely-valued sentinel and
//    its own Check.  When adding a new mirrored field, extend this
//    test the same way.
//
//    BOOLEANS NEED A SECOND, MIXED PASS.  A uniquely-valued sentinel
//    means nothing for a bool -- there are only two values, so every
//    boolean in a struct shares its value with every other boolean in
//    the same struct across the all-true (TestPopulateRIG_AllFields)
//    and all-false (TestPopulateRIG_DefaultsAlsoCopy) cases.  A
//    member-by-member copy that SWAPPED two same-struct booleans (e.g.
//    `valid` <-> `curvatureValid` in `derivatives`) would pass both of
//    those cases undetected: PopulateCurvature would take the wrong
//    branch and nothing here would catch it.
//    TestPopulateRIG_MixedBooleanPatterns runs two additional passes
//    whose boolean assignments are chosen so every pair of same-struct
//    booleans differs in at least one pass -- see that function's
//    comment for the derivation.  `signals.bComplementedField` has no
//    same-struct boolean sibling to be swapped with, so it needs no
//    mixed pass of its own; the existing all-true / all-false cases
//    already cover it.
//
//    ambientIOR (BDPTVertex::mediumIOR, the G6 stamp) is a scalar
//    guarded by a branch, not a straight copy, so it gets its own
//    sentinel function: TestPopulateRIG_AmbientIOR exercises the
//    pass-through branch and both guard inputs (zero and negative).
//
//////////////////////////////////////////////////////////////////////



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

static bool IsClose( Scalar a, Scalar b, Scalar eps = 1e-9 )
{
	return std::fabs( a - b ) < eps;
}

//////////////////////////////////////////////////////////////////////
// Distinct, never-dereferenced pointer sentinels for the three
// back-pointers SurfaceSignalInfo carries.  They must be three
// DIFFERENT non-null addresses: pSelf and pScene in particular are
// stamped side by side by ObjectManager::IntersectRay, so a copy that
// wrote one into the other's slot would be invisible to a "non-null"
// check.  Nothing ever dereferences these -- the helper copies
// pointers, it does not call through them -- so the incomplete types
// are fine.
//////////////////////////////////////////////////////////////////////
static const char kProviderTagByte = 'p';
static const char kSceneTagByte    = 's';
static const char kSelfTagByte     = 'o';
static const char kW2OTagByte      = 'w';
static const char kO2WTagByte      = 'm';
static const char kCameraTagByte   = 'c';
static const char kObjInfoTagByte  = 'i';

static const ISurfaceSignalProvider* const kProviderSentinel =
	reinterpret_cast<const ISurfaceSignalProvider*>( &kProviderTagByte );
static const IObjectManager* const kSceneSentinel =
	reinterpret_cast<const IObjectManager*>( &kSceneTagByte );
static const IObject* const kSelfSentinel =
	reinterpret_cast<const IObject*>( &kSelfTagByte );
static const Matrix4* const kW2OSentinel =
	reinterpret_cast<const Matrix4*>( &kW2OTagByte );
static const Matrix4* const kO2WSentinel =
	reinterpret_cast<const Matrix4*>( &kO2WTagByte );
static const ICamera* const kCameraSentinel =
	reinterpret_cast<const ICamera*>( &kCameraTagByte );
static const ObjectInfoData* const kObjInfoSentinel =
	reinterpret_cast<const ObjectInfoData*>( &kObjInfoTagByte );

//////////////////////////////////////////////////////////////////////
// FillSurfaceStateSentinels
//
// Populates a BDPTVertex with non-default, distinguishable values for
// every field that PopulateRIGFromVertex copies.  Each scalar is
// unique so a swapped-source field would produce a detectable mismatch.
//////////////////////////////////////////////////////////////////////
static BDPTVertex MakeSentinelSurfaceVertex()
{
	BDPTVertex v;
	v.type = BDPTVertex::SURFACE;
	v.position      = Point3( 7.0,  -3.0,  11.0 );
	v.normal        = Vector3( 0.0,  1.0,   0.0 );
	// geomNormal sentinel intentionally distinct from normal — on a real
	// triangle mesh under heavy bump-mapping these can diverge by tens of
	// degrees; the rebuild must propagate them independently.
	v.geomNormal    = Vector3( 0.0,  0.0,   1.0 );
	v.onb.CreateFromW( v.normal );
	v.ptCoord       = Point2( 0.375, 0.625 );
	// ptCoord1 sentinel intentionally distinct from ptCoord — on real
	// glTF assets with a TEXCOORD_1 binding, the secondary UV chart can
	// be wholly different (lightmap atlas, AO bake) from the primary;
	// the rebuild must propagate the secondary coords independently or
	// any TexCoord1Painter wrapped by the importer would silently sample
	// from TEXCOORD_0 on every BDPT/VCM-rebuilt path vertex.
	v.ptCoord1      = Point2( 0.875, 0.125 );
	v.bHasTexCoord1 = true;
	v.ptObjIntersec = Point3( 0.125, -0.875, 0.5 );
	v.vColor          = RISEPel( 0.42, 0.71, 0.13 );
	v.bHasVertexColor = true;
	v.bHasCoatDecodeOnb = true;		// DL-302 sentinel: a frame distinct from v.onb
	v.coatDecodeOnb.CreateFromW( Vector3( 1, 0, 0 ) );

	// ---- derivatives: the expression VM's curv / curvR, plus the UV
	// Jacobian and the texcoord chart map.  Every scalar distinct, and
	// every one distinct from the struct's OWN default (scaleHint 1.0,
	// dsdu/dtdv 1, dsdv/dtdu 0), so a dropped member leaves a value the
	// matching Check rejects.
	v.derivatives.dpdu           = Vector3( 1.01, 1.02, 1.03 );
	v.derivatives.dpdv           = Vector3( 1.04, 1.05, 1.06 );
	v.derivatives.dndu           = Vector3( 1.07, 1.08, 1.09 );
	v.derivatives.dndv           = Vector3( 1.10, 1.11, 1.12 );
	v.derivatives.valid          = true;
	v.derivatives.scaleHint      = 1.13;
	v.derivatives.curvature      = 1.14;
	v.derivatives.curvatureValid = true;
	v.derivatives.dsdu           = 1.15;
	v.derivatives.dsdv           = 1.16;
	v.derivatives.dtdu           = 1.17;
	v.derivatives.dtdv           = 1.18;
	v.derivatives.texChartValid  = true;

	// ---- signals: the own-surface half (provider + where on it) AND
	// the cross-object half (pScene / pSelf / ptWorld / time).  Three
	// DIFFERENT pointer sentinels so a slot swap is detectable.
	v.signals.pProvider          = kProviderSentinel;
	v.signals.ptObject           = Point3( 2.01, 2.02, 2.03 );
	v.signals.nObject            = Vector3( 2.04, 2.05, 2.06 );
	v.signals.primId             = 271;
	v.signals.baryA              = 2.07;
	v.signals.baryB              = 2.08;
	v.signals.bComplementedField = true;
	v.signals.pScene             = kSceneSentinel;
	v.signals.pSelf              = kSelfSentinel;
	v.signals.ptWorld            = Point3( 2.09, 2.10, 2.11 );
	v.signals.time               = 2.12;

	// ---- txFootprint: the expression VM's fw / fwo.  Real at the depth-0
	// eye vertex (the camera ray's differentials, DL-14) and on the copy a
	// light-traced connection shades (stamped with its landing pixel's
	// footprint, DL-14 doc §10); zero elsewhere.  The sentinels are
	// non-zero so a rebuild that drops the field is caught.
	v.txFootprint.dudx        = 3.01;
	v.txFootprint.dudy        = 3.02;
	v.txFootprint.dvdx        = 3.03;
	v.txFootprint.dvdy        = 3.04;
	v.txFootprint.dpdx        = Vector3( 3.05, 3.06, 3.07 );
	v.txFootprint.dpdy        = Vector3( 3.08, 3.09, 3.10 );
	v.txFootprint.worldWidth  = 3.11;
	v.txFootprint.objectWidth = 3.12;
	v.txFootprint.valid       = true;
	v.txFootprint.widthValid  = true;

	// ---- Group 7 space transforms & per-object Cycles Object Info pointers.
	v.pmxWorldToObject        = kW2OSentinel;
	v.pmxObjectToWorld        = kO2WSentinel;
	v.pCamera                 = kCameraSentinel;
	v.pObjectInfo             = kObjInfoSentinel;
	v.bIsCameraRay            = true;

	return v;
}

//////////////////////////////////////////////////////////////////////
// TestPopulateRIG_AllFields
//
// The canonical sentinel-value test.  Every field in the helper's copy
// list must be propagated.  If a future refactor drops a field, the
// matching Check fails and points at the omitted line in
// PathVertexEval::PopulateRIGFromVertex.
//////////////////////////////////////////////////////////////////////
void TestPopulateRIG_AllFields()
{
	std::cout << "Testing PopulateRIGFromVertex copies every mirrored field..." << std::endl;

	const BDPTVertex v = MakeSentinelSurfaceVertex();

	const Ray dummyRay( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) );
	RayIntersectionGeometric ri( dummyRay, nullRasterizerState );

	PathVertexEval::PopulateRIGFromVertex( v, ri );

	// bHit
	Check( ri.bHit == true,
		"bHit should be set to true" );

	// position -> ptIntersection
	Check( IsClose( ri.ptIntersection.x, 7.0 )  &&
		   IsClose( ri.ptIntersection.y, -3.0 ) &&
		   IsClose( ri.ptIntersection.z, 11.0 ),
		"ptIntersection should mirror vertex.position" );

	// normal -> vNormal
	Check( IsClose( ri.vNormal.x, 0.0 ) &&
		   IsClose( ri.vNormal.y, 1.0 ) &&
		   IsClose( ri.vNormal.z, 0.0 ),
		"vNormal should mirror vertex.normal" );

	// geomNormal -> vGeomNormal — must propagate independently of vNormal
	// so downstream side-of-surface tests can read the geometric face
	// normal even when the shading normal has been Phong-interpolated or
	// perturbed by one of the normal-perturbing modifiers (bump map,
	// normal map, glint, relief).
	Check( IsClose( ri.vGeomNormal.x, 0.0 ) &&
		   IsClose( ri.vGeomNormal.y, 0.0 ) &&
		   IsClose( ri.vGeomNormal.z, 1.0 ),
		"vGeomNormal should mirror vertex.geomNormal" );

	// onb (compare W axis — the onb was built from the normal)
	Check( IsClose( ri.onb.w().x, 0.0 ) &&
		   IsClose( ri.onb.w().y, 1.0 ) &&
		   IsClose( ri.onb.w().z, 0.0 ),
		"onb.w() should mirror the vertex onb (built from normal)" );

	// ptCoord
	Check( IsClose( ri.ptCoord.x, 0.375 ) &&
		   IsClose( ri.ptCoord.y, 0.625 ),
		"ptCoord should mirror vertex.ptCoord" );

	// ptCoord1 — TEXCOORD_1 (secondary glTF UV).  Distinct from ptCoord
	// so a swapped-source field (e.g. accidentally copying ptCoord into
	// both slots) is detectable.
	Check( IsClose( ri.ptCoord1.x, 0.875 ) &&
		   IsClose( ri.ptCoord1.y, 0.125 ),
		"ptCoord1 should mirror vertex.ptCoord1" );

	// bHasTexCoord1 — gates whether TexCoord1Painter swaps in ptCoord1.
	Check( ri.bHasTexCoord1 == true,
		"bHasTexCoord1 should mirror vertex.bHasTexCoord1" );

	// ptObjIntersec
	Check( IsClose( ri.ptObjIntersec.x, 0.125 )  &&
		   IsClose( ri.ptObjIntersec.y, -0.875 ) &&
		   IsClose( ri.ptObjIntersec.z, 0.5 ),
		"ptObjIntersec should mirror vertex.ptObjIntersec" );

	// vColor — the firefly-prone field that prompted the helper.
	Check( IsClose( ri.vColor.r, 0.42 ) &&
		   IsClose( ri.vColor.g, 0.71 ) &&
		   IsClose( ri.vColor.b, 0.13 ),
		"vColor should mirror vertex.vColor" );

	// bHasVertexColor — gates whether painters consume vColor.
	Check( ri.bHasVertexColor == true,
		"bHasVertexColor should mirror vertex.bHasVertexColor" );

	// DL-302: coat-normal decode frame.
	Check( ri.bHasCoatDecodeOnb && IsClose( ri.coatDecodeOnb.w().x, 1.0 ),
		"coatDecodeOnb / bHasCoatDecodeOnb should mirror the vertex (DL-302)" );

	// ------------------------------------------------------------------
	// derivatives — the expression VM's `curv` / `curvR` come from this
	// struct (scaleHint normalises H; curvature/curvatureValid is the
	// SDF family's direct answer), and SolveFootprintUV's chart map
	// lives here too.  One Check per member: a member-by-member copy
	// that dropped one would still look like a copy at struct level.
	// ------------------------------------------------------------------
	Check( IsClose( ri.derivatives.dpdu.x, 1.01 ) &&
		   IsClose( ri.derivatives.dpdu.y, 1.02 ) &&
		   IsClose( ri.derivatives.dpdu.z, 1.03 ),
		"derivatives.dpdu should mirror vertex.derivatives.dpdu" );

	Check( IsClose( ri.derivatives.dpdv.x, 1.04 ) &&
		   IsClose( ri.derivatives.dpdv.y, 1.05 ) &&
		   IsClose( ri.derivatives.dpdv.z, 1.06 ),
		"derivatives.dpdv should mirror vertex.derivatives.dpdv" );

	Check( IsClose( ri.derivatives.dndu.x, 1.07 ) &&
		   IsClose( ri.derivatives.dndu.y, 1.08 ) &&
		   IsClose( ri.derivatives.dndu.z, 1.09 ),
		"derivatives.dndu should mirror vertex.derivatives.dndu" );

	Check( IsClose( ri.derivatives.dndv.x, 1.10 ) &&
		   IsClose( ri.derivatives.dndv.y, 1.11 ) &&
		   IsClose( ri.derivatives.dndv.z, 1.12 ),
		"derivatives.dndv should mirror vertex.derivatives.dndv" );

	Check( ri.derivatives.valid == true,
		"derivatives.valid should mirror vertex.derivatives.valid" );

	// scaleHint's own default is 1.0, so the sentinel 1.13 separates
	// "copied" from "left at the struct default".
	Check( IsClose( ri.derivatives.scaleHint, 1.13 ),
		"derivatives.scaleHint should mirror vertex.derivatives.scaleHint "
		"(and not fall back to the 1.0 default)" );

	Check( IsClose( ri.derivatives.curvature, 1.14 ),
		"derivatives.curvature should mirror vertex.derivatives.curvature" );

	Check( ri.derivatives.curvatureValid == true,
		"derivatives.curvatureValid should mirror vertex.derivatives.curvatureValid" );

	// The chart map's defaults are the IDENTITY (1,0,0,1), so these four
	// sentinels also catch a copy that silently reinitialised the struct.
	Check( IsClose( ri.derivatives.dsdu, 1.15 ),
		"derivatives.dsdu should mirror vertex.derivatives.dsdu" );
	Check( IsClose( ri.derivatives.dsdv, 1.16 ),
		"derivatives.dsdv should mirror vertex.derivatives.dsdv" );
	Check( IsClose( ri.derivatives.dtdu, 1.17 ),
		"derivatives.dtdu should mirror vertex.derivatives.dtdu" );
	Check( IsClose( ri.derivatives.dtdv, 1.18 ),
		"derivatives.dtdv should mirror vertex.derivatives.dtdv" );

	Check( ri.derivatives.texChartValid == true,
		"derivatives.texChartValid should mirror vertex.derivatives.texChartValid" );

	// ------------------------------------------------------------------
	// signals — both halves.  The own-surface half feeds `occlusion(r)`
	// / `thickness(r)` / `convexity(r)`; the cross-object half feeds
	// `proximity(r)` / `interior(r)`.  A dropped pScene turns every
	// proximity() in the frame into its neutral 0, which still renders
	// — just wrong — so each pointer is checked by IDENTITY against its
	// own sentinel, not merely for non-nullness.
	// ------------------------------------------------------------------
	Check( ri.signals.pProvider == kProviderSentinel,
		"signals.pProvider should mirror vertex.signals.pProvider" );

	Check( IsClose( ri.signals.ptObject.x, 2.01 ) &&
		   IsClose( ri.signals.ptObject.y, 2.02 ) &&
		   IsClose( ri.signals.ptObject.z, 2.03 ),
		"signals.ptObject should mirror vertex.signals.ptObject" );

	Check( IsClose( ri.signals.nObject.x, 2.04 ) &&
		   IsClose( ri.signals.nObject.y, 2.05 ) &&
		   IsClose( ri.signals.nObject.z, 2.06 ),
		"signals.nObject should mirror vertex.signals.nObject" );

	// primId's default is -1 ("answers positionally"), so a dropped copy
	// would make a mesh provider look like an SDF one.
	Check( ri.signals.primId == 271,
		"signals.primId should mirror vertex.signals.primId "
		"(and not fall back to the -1 default)" );

	Check( IsClose( ri.signals.baryA, 2.07 ),
		"signals.baryA should mirror vertex.signals.baryA" );
	Check( IsClose( ri.signals.baryB, 2.08 ),
		"signals.baryB should mirror vertex.signals.baryB" );

	Check( ri.signals.bComplementedField == true,
		"signals.bComplementedField should mirror vertex.signals.bComplementedField "
		"(a dropped flag inverts occlusion/convexity's sense under CSG subtraction)" );

	Check( ri.signals.pScene == kSceneSentinel,
		"signals.pScene should mirror vertex.signals.pScene — this is the "
		"object manager's own stamp, forwarded, and a null here silently "
		"neutralises every proximity() and interior() on the path" );

	Check( ri.signals.pSelf == kSelfSentinel,
		"signals.pSelf should mirror vertex.signals.pSelf, distinctly from pScene" );

	Check( IsClose( ri.signals.ptWorld.x, 2.09 ) &&
		   IsClose( ri.signals.ptWorld.y, 2.10 ) &&
		   IsClose( ri.signals.ptWorld.z, 2.11 ),
		"signals.ptWorld should mirror vertex.signals.ptWorld" );

	Check( IsClose( ri.signals.time, 2.12 ),
		"signals.time should mirror vertex.signals.time" );

	// ------------------------------------------------------------------
	// txFootprint — the expression VM's `fw` / `fwo` octave fade.  Real at
	// the depth-0 eye vertex (DL-14) and on the copy a light-traced
	// connection shades (DL-14 doc §10), zero elsewhere; pinned here so a
	// rebuild that drops the field is caught.
	// ------------------------------------------------------------------
	Check( IsClose( ri.txFootprint.dudx, 3.01 ),
		"txFootprint.dudx should mirror vertex.txFootprint.dudx" );
	Check( IsClose( ri.txFootprint.dudy, 3.02 ),
		"txFootprint.dudy should mirror vertex.txFootprint.dudy" );
	Check( IsClose( ri.txFootprint.dvdx, 3.03 ),
		"txFootprint.dvdx should mirror vertex.txFootprint.dvdx" );
	Check( IsClose( ri.txFootprint.dvdy, 3.04 ),
		"txFootprint.dvdy should mirror vertex.txFootprint.dvdy" );

	Check( IsClose( ri.txFootprint.dpdx.x, 3.05 ) &&
		   IsClose( ri.txFootprint.dpdx.y, 3.06 ) &&
		   IsClose( ri.txFootprint.dpdx.z, 3.07 ),
		"txFootprint.dpdx should mirror vertex.txFootprint.dpdx" );

	Check( IsClose( ri.txFootprint.dpdy.x, 3.08 ) &&
		   IsClose( ri.txFootprint.dpdy.y, 3.09 ) &&
		   IsClose( ri.txFootprint.dpdy.z, 3.10 ),
		"txFootprint.dpdy should mirror vertex.txFootprint.dpdy" );

	Check( IsClose( ri.txFootprint.worldWidth, 3.11 ),
		"txFootprint.worldWidth should mirror vertex.txFootprint.worldWidth" );
	Check( IsClose( ri.txFootprint.objectWidth, 3.12 ),
		"txFootprint.objectWidth should mirror vertex.txFootprint.objectWidth "
		"(distinct from worldWidth — it is the same width in ptObjIntersec's frame)" );

	Check( ri.txFootprint.valid == true,
		"txFootprint.valid should mirror vertex.txFootprint.valid" );
	Check( ri.txFootprint.widthValid == true,
		"txFootprint.widthValid should mirror vertex.txFootprint.widthValid" );

	// ---- Group 7 space transforms & ObjectInfo pointers
	Check( ri.pmxWorldToObject == kW2OSentinel,
		"pmxWorldToObject should mirror vertex.pmxWorldToObject" );
	Check( ri.pmxObjectToWorld == kO2WSentinel,
		"pmxObjectToWorld should mirror vertex.pmxObjectToWorld" );
	Check( ri.pCamera == kCameraSentinel,
		"pCamera should mirror vertex.pCamera" );
	Check( ri.pObjectInfo == kObjInfoSentinel,
		"pObjectInfo should mirror vertex.pObjectInfo" );
	Check( ri.bIsCameraRay == true,
		"bIsCameraRay should mirror vertex.bIsCameraRay" );
}

//////////////////////////////////////////////////////////////////////
// TestPopulateRIG_DefaultsAlsoCopy
//
// Confirms the helper isn't selectively copying "interesting" values:
// a vertex with bHasVertexColor=false and a zero vColor must produce
// the same false flag and zero color in `ri`.  Important because the
// painter's behaviour gates on bHasVertexColor; a copy that always set
// it to true (or always set vColor to a sentinel) would silently break
// non-vertex-color materials.
//////////////////////////////////////////////////////////////////////
void TestPopulateRIG_DefaultsAlsoCopy()
{
	std::cout << "Testing PopulateRIGFromVertex preserves default/false values..." << std::endl;

	BDPTVertex v;
	v.type = BDPTVertex::SURFACE;
	v.position        = Point3( 0, 0, 0 );
	v.normal          = Vector3( 0, 0, 1 );
	v.onb.CreateFromW( v.normal );
	// Leave ptCoord, ptObjIntersec, vColor as default-constructed (zero).
	// bHasVertexColor is already false from the BDPTVertex default ctor.

	const Ray dummyRay( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) );
	RayIntersectionGeometric ri( dummyRay, nullRasterizerState );

	// Pre-set the destination ri's vertex-color fields to sentinel
	// values so we can detect whether the helper actually overwrites
	// them — a no-op helper would let the sentinel through.
	ri.vColor          = RISEPel( 9.99, 9.99, 9.99 );
	ri.bHasVertexColor = true;
	// Same defensive sentinel for the UV1 fields — if the helper
	// silently leaves them, a TexCoord1Painter wrapped on the rebuilt
	// ri would sample at the sentinel UV instead of UV0.
	ri.ptCoord1        = Point2( 9.99, 9.99 );
	ri.bHasTexCoord1   = true;
	// Same defensive sentinel for the three painter-input structs.  This
	// direction matters more than it looks: a NON-surface vertex (camera,
	// light, env, medium) and a BSSRDF entry vertex both carry the
	// defaults deliberately, and the record handed to the helper may be
	// reused across evaluations.  A helper that copied only "interesting"
	// values would leak a previous surface hit's provider, scene pointer
	// or curvature into a vertex that has none — painting a signal where
	// the honest answer is its neutral.
	ri.derivatives.dpdu           = Vector3( 9.99, 9.99, 9.99 );
	ri.derivatives.valid          = true;
	ri.derivatives.scaleHint      = 9.99;
	ri.derivatives.curvature      = 9.99;
	ri.derivatives.curvatureValid = true;
	ri.derivatives.dsdu           = 9.99;
	ri.derivatives.texChartValid  = true;
	ri.signals.pProvider          = kProviderSentinel;
	ri.signals.pScene             = kSceneSentinel;
	ri.signals.pSelf              = kSelfSentinel;
	ri.signals.primId             = 271;
	ri.signals.bComplementedField = true;
	ri.signals.time               = 9.99;
	ri.txFootprint.worldWidth     = 9.99;
	ri.txFootprint.objectWidth    = 9.99;
	ri.txFootprint.valid          = true;
	ri.txFootprint.widthValid     = true;
	ri.pmxWorldToObject           = kW2OSentinel;
	ri.pmxObjectToWorld           = kO2WSentinel;
	ri.pCamera                    = kCameraSentinel;
	ri.pObjectInfo                = kObjInfoSentinel;
	ri.bIsCameraRay               = true;

	PathVertexEval::PopulateRIGFromVertex( v, ri );

	Check( IsClose( ri.vColor.r, 0.0 ) &&
		   IsClose( ri.vColor.g, 0.0 ) &&
		   IsClose( ri.vColor.b, 0.0 ),
		"vColor should be overwritten with vertex.vColor (zero) — not the pre-existing sentinel" );

	Check( ri.bHasVertexColor == false,
		"bHasVertexColor should be overwritten with vertex.bHasVertexColor (false)" );

	Check( IsClose( ri.ptCoord1.x, 0.0 ) &&
		   IsClose( ri.ptCoord1.y, 0.0 ),
		"ptCoord1 should be overwritten with vertex.ptCoord1 (zero) — not the pre-existing sentinel" );

	Check( ri.bHasTexCoord1 == false,
		"bHasTexCoord1 should be overwritten with vertex.bHasTexCoord1 (false)" );

	Check( IsClose( ri.derivatives.dpdu.x, 0.0 ) &&
		   IsClose( ri.derivatives.dpdu.y, 0.0 ) &&
		   IsClose( ri.derivatives.dpdu.z, 0.0 ) &&
		   ri.derivatives.valid == false,
		"derivatives should be overwritten with the vertex's default "
		"(zero basis, valid=false) — not the pre-existing sentinel" );

	Check( IsClose( ri.derivatives.scaleHint, 1.0 ) &&
		   IsClose( ri.derivatives.curvature, 0.0 ) &&
		   ri.derivatives.curvatureValid == false,
		"derivatives' curvature trio should be overwritten with the vertex's "
		"default (scaleHint 1.0 — the honest `this geometry did not say`, "
		"which collapses curv to raw curvR rather than to zero)" );

	Check( IsClose( ri.derivatives.dsdu, 1.0 ) &&
		   ri.derivatives.texChartValid == false,
		"derivatives' chart map should be overwritten with the vertex's "
		"default identity + texChartValid=false" );

	Check( ri.signals.pProvider == 0 &&
		   ri.signals.pScene == 0 &&
		   ri.signals.pSelf == 0,
		"signals' three back-pointers should be overwritten with the vertex's "
		"defaults (null) — a leaked provider or scene pointer would paint a "
		"signal at a vertex that publishes none" );

	Check( ri.signals.primId == -1 &&
		   ri.signals.bComplementedField == false &&
		   IsClose( ri.signals.time, 0.0 ),
		"signals' primId / bComplementedField / time should be overwritten "
		"with the vertex's defaults" );

	Check( IsClose( ri.txFootprint.worldWidth, 0.0 ) &&
		   IsClose( ri.txFootprint.objectWidth, 0.0 ) &&
		   ri.txFootprint.valid == false &&
		   ri.txFootprint.widthValid == false,
		"txFootprint should be overwritten with the vertex's default "
		"(zero widths, both validity flags false)" );

	Check( ri.pmxWorldToObject == 0 &&
		   ri.pmxObjectToWorld == 0 &&
		   ri.pCamera == 0 &&
		   ri.pObjectInfo == 0 &&
		   ri.bIsCameraRay == false,
		"Group 7 space-transform, ObjectInfo pointers, and bIsCameraRay should be overwritten "
		"with the vertex's defaults" );
}

//////////////////////////////////////////////////////////////////////
// TestPopulateRIG_MixedBooleanPatterns
//
// Closes the boolean-swap blind spot in the all-true / all-false
// sentinel cases above.  With only two values, a bool can never carry
// a "uniquely-valued" sentinel the way a scalar or pointer can -- so a
// member-by-member copy that SWAPPED two same-struct booleans (e.g.
// `derivatives.valid` <-> `derivatives.curvatureValid`, which would
// make PopulateCurvature take the wrong branch) passes both the
// all-true and all-false cases undetected, because within each of
// those cases every boolean in the struct already shares its
// neighbours' value.
//
// The fix: run two more passes whose per-boolean assignment is chosen
// so every PAIR of same-struct booleans differs in at least one pass.
// Treat each boolean's two-pass assignment as a 2-bit column; a swap
// between booleans i and j is invisible iff their columns are
// identical, so the passes below give `derivatives`' three booleans
// (valid, curvatureValid, texChartValid) the columns (T,F), (F,T) and
// (F,F) -- pairwise distinct, so no swap among the three can hide --
// and give `txFootprint`'s two booleans (valid, widthValid) the
// columns (T,F) and (F,T), the inverse of each other.
//
// `signals.bComplementedField` is the only boolean in SurfaceSignalInfo
// -- it has no same-struct sibling to be swapped with, so it is not
// re-exercised here; the existing all-true / all-false cases already
// pin its value.
//////////////////////////////////////////////////////////////////////
void TestPopulateRIG_MixedBooleanPatterns()
{
	std::cout << "Testing PopulateRIGFromVertex against mixed boolean patterns "
		"(catches a same-struct boolean swap the all-true/all-false cases can't)..." << std::endl;

	// ---- Pass A: derivatives (valid, curvatureValid, texChartValid) =
	// (true, false, false); txFootprint (valid, widthValid) = (true, false).
	{
		BDPTVertex v;
		v.type   = BDPTVertex::SURFACE;
		v.normal = Vector3( 0, 0, 1 );
		v.onb.CreateFromW( v.normal );

		v.derivatives.valid          = true;
		v.derivatives.curvatureValid = false;
		v.derivatives.texChartValid  = false;

		v.txFootprint.valid      = true;
		v.txFootprint.widthValid = false;

		const Ray dummyRay( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) );
		RayIntersectionGeometric ri( dummyRay, nullRasterizerState );

		PathVertexEval::PopulateRIGFromVertex( v, ri );

		Check( ri.derivatives.valid == true,
			"[mixed pass A] derivatives.valid should be true" );
		Check( ri.derivatives.curvatureValid == false,
			"[mixed pass A] derivatives.curvatureValid should be false "
			"(a valid<->curvatureValid swap would flip this)" );
		Check( ri.derivatives.texChartValid == false,
			"[mixed pass A] derivatives.texChartValid should be false "
			"(a valid<->texChartValid swap would flip this)" );

		Check( ri.txFootprint.valid == true,
			"[mixed pass A] txFootprint.valid should be true" );
		Check( ri.txFootprint.widthValid == false,
			"[mixed pass A] txFootprint.widthValid should be false "
			"(a valid<->widthValid swap would flip this)" );
	}

	// ---- Pass B: derivatives (valid, curvatureValid, texChartValid) =
	// (false, true, false); txFootprint (valid, widthValid) = (false, true)
	// -- the inverse of pass A.
	{
		BDPTVertex v;
		v.type   = BDPTVertex::SURFACE;
		v.normal = Vector3( 0, 0, 1 );
		v.onb.CreateFromW( v.normal );

		v.derivatives.valid          = false;
		v.derivatives.curvatureValid = true;
		v.derivatives.texChartValid  = false;

		v.txFootprint.valid      = false;
		v.txFootprint.widthValid = true;

		const Ray dummyRay( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) );
		RayIntersectionGeometric ri( dummyRay, nullRasterizerState );

		PathVertexEval::PopulateRIGFromVertex( v, ri );

		Check( ri.derivatives.valid == false,
			"[mixed pass B] derivatives.valid should be false "
			"(a valid<->curvatureValid swap would flip this)" );
		Check( ri.derivatives.curvatureValid == true,
			"[mixed pass B] derivatives.curvatureValid should be true" );
		Check( ri.derivatives.texChartValid == false,
			"[mixed pass B] derivatives.texChartValid should be false "
			"(a curvatureValid<->texChartValid swap would flip this)" );

		Check( ri.txFootprint.valid == false,
			"[mixed pass B] txFootprint.valid should be false "
			"(a valid<->widthValid swap would flip this)" );
		Check( ri.txFootprint.widthValid == true,
			"[mixed pass B] txFootprint.widthValid should be true" );
	}
}

//////////////////////////////////////////////////////////////////////
// TestPopulateRIG_AmbientIOR
//
// `PopulateRIGFromVertex` writes `ri.ambientIOR` from
// `vertex.mediumIOR` through a guard -- `(mediumIOR > 0.0) ?
// mediumIOR : 1.0` -- rather than a straight copy, so it needs its
// own sentinel coverage distinct from the struct-copy fields above:
// one case exercising the pass-through branch, and two exercising the
// guard (zero and negative).  Each destination `ri.ambientIOR` is
// pre-poisoned to a value equal to none of the expected outcomes, so a
// forgotten write is caught rather than accidentally matching either
// branch's result.
//////////////////////////////////////////////////////////////////////
void TestPopulateRIG_AmbientIOR()
{
	std::cout << "Testing PopulateRIGFromVertex's ambientIOR guard..." << std::endl;

	const Scalar kPoison = -999.0;

	// mediumIOR = 1.337 (positive, non-default) -> ambientIOR should
	// pass through unchanged.
	{
		BDPTVertex v;
		v.type      = BDPTVertex::SURFACE;
		v.normal    = Vector3( 0, 0, 1 );
		v.onb.CreateFromW( v.normal );
		v.mediumIOR = 1.337;

		const Ray dummyRay( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) );
		RayIntersectionGeometric ri( dummyRay, nullRasterizerState );
		ri.ambientIOR = kPoison;

		PathVertexEval::PopulateRIGFromVertex( v, ri );

		Check( IsClose( ri.ambientIOR, 1.337 ),
			"ambientIOR should mirror vertex.mediumIOR (1.337) when positive" );
	}

	// mediumIOR = 0.0 -> guard should substitute 1.0 (air).
	{
		BDPTVertex v;
		v.type      = BDPTVertex::SURFACE;
		v.normal    = Vector3( 0, 0, 1 );
		v.onb.CreateFromW( v.normal );
		v.mediumIOR = 0.0;

		const Ray dummyRay( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) );
		RayIntersectionGeometric ri( dummyRay, nullRasterizerState );
		ri.ambientIOR = kPoison;

		PathVertexEval::PopulateRIGFromVertex( v, ri );

		Check( IsClose( ri.ambientIOR, 1.0 ),
			"ambientIOR should guard mediumIOR == 0.0 to 1.0 (air), "
			"not pass the non-positive value through" );
	}

	// mediumIOR = -2.0 -> guard should substitute 1.0 (air).
	{
		BDPTVertex v;
		v.type      = BDPTVertex::SURFACE;
		v.normal    = Vector3( 0, 0, 1 );
		v.onb.CreateFromW( v.normal );
		v.mediumIOR = -2.0;

		const Ray dummyRay( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) );
		RayIntersectionGeometric ri( dummyRay, nullRasterizerState );
		ri.ambientIOR = kPoison;

		PathVertexEval::PopulateRIGFromVertex( v, ri );

		Check( IsClose( ri.ambientIOR, 1.0 ),
			"ambientIOR should guard mediumIOR == -2.0 (negative) to 1.0 (air), "
			"not pass the non-positive value through" );
	}
}

//////////////////////////////////////////////////////////////////////
// main
//////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////
// TestPopulateRIG_SurfaceIdentityFlags (DL-341 review rounds 2 and 5)
//
// Round 5 adds a fifth one-hot pass: `bGeomNormalOpposesArrival`, replayed
// as `arrivalGeomFacing` (-1 / +1, never the live-record 0).
//
// The four surface-identity booleans BDPTVertex mirrors.  Same-struct
// booleans, so per the file header they need distinguishing patterns: four
// ONE-HOT passes (each flag true alone) make every pair differ in some pass,
// so a dropped flag OR a swapped pair fails; the all-false pass is the
// default.  Before the fields existed a rebuilt record always read all four
// false, so `UnflippedGeomNormal()` on a double-sided mesh vertex returned
// the ray-facing normal and a composite repriced the connection in the
// flipped frame its Scatter had unflipped.
//////////////////////////////////////////////////////////////////////
void TestPopulateRIG_SurfaceIdentityFlags()
{
	std::cout << "Testing PopulateRIGFromVertex surface-identity flags (one-hot passes)..." << std::endl;
	for( int hot = -1; hot < 5; ++hot ) {
		BDPTVertex v = MakeSentinelSurfaceVertex();
		v.bGeomNormalOpposesArrival = ( hot == 4 );
		v.bGeomNormalOrientedToRay = ( hot == 0 );
		v.bGeomNormalRayDerived    = ( hot == 1 );
		v.bOpenSheet               = ( hot == 2 );
		v.bProvablyNoInterior      = ( hot == 3 );
		RayIntersectionGeometric ri( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
		ri.bGeomNormalOrientedToRay = !v.bGeomNormalOrientedToRay;
		ri.bGeomNormalRayDerived    = !v.bGeomNormalRayDerived;
		ri.bOpenSheet               = !v.bOpenSheet;
		ri.bProvablyNoInterior      = !v.bProvablyNoInterior;
		ri.arrivalGeomFacing        = 0;
		PathVertexEval::PopulateRIGFromVertex( v, ri );
		Check( ri.bGeomNormalOrientedToRay == ( hot == 0 ), "bGeomNormalOrientedToRay should mirror the vertex" );
		Check( ri.bGeomNormalRayDerived    == ( hot == 1 ), "bGeomNormalRayDerived should mirror the vertex" );
		Check( ri.bOpenSheet               == ( hot == 2 ), "bOpenSheet should mirror the vertex" );
		Check( ri.bProvablyNoInterior      == ( hot == 3 ), "bProvablyNoInterior should mirror the vertex" );
		// Review round 5 (DL-341): the live hit's arrival facing.  A rebuilt
		// record's ray is aimed per query, so it must NEVER read 0 ("read it
		// off ray"), and the replayed value must not depend on that ray.
		Check( ri.arrivalGeomFacing == ( hot == 4 ? -1 : 1 ), "arrivalGeomFacing should replay bGeomNormalOpposesArrival" );
		Check( ri.GeomNormalOpposesArrival() == ( hot == 4 ), "GeomNormalOpposesArrival() should read the replayed facing, not the query ray" );
	}
}

int Run()
{
	std::cout << "=== BDPTVertexRIGRebuildTest ===" << std::endl;

	TestPopulateRIG_AllFields();
	TestPopulateRIG_DefaultsAlsoCopy();
	TestPopulateRIG_MixedBooleanPatterns();
	TestPopulateRIG_AmbientIOR();
	TestPopulateRIG_SurfaceIdentityFlags();

	std::cout << std::endl;
	std::cout << "Passed: " << passCount << std::endl;
	std::cout << "Failed: " << failCount << std::endl;

	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_BDPTVertexRIGRebuildTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BDPTDepthCapMISTest") == 0) {
		++ran;
		std::printf("\n--- [BDPTDepthCapMISTest] ---\n");
		const int rc = Suite_BDPTDepthCapMISTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BDPTDepthCapMISTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BDPTEyeDepthConsistencyTest") == 0) {
		++ran;
		std::printf("\n--- [BDPTEyeDepthConsistencyTest] ---\n");
		const int rc = Suite_BDPTEyeDepthConsistencyTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BDPTEyeDepthConsistencyTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BDPTGuidedContinuationTest") == 0) {
		++ran;
		std::printf("\n--- [BDPTGuidedContinuationTest] ---\n");
		const int rc = Suite_BDPTGuidedContinuationTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BDPTGuidedContinuationTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BDPTSeeThroughMISPartitionTest") == 0) {
		++ran;
		std::printf("\n--- [BDPTSeeThroughMISPartitionTest] ---\n");
		const int rc = Suite_BDPTSeeThroughMISPartitionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BDPTSeeThroughMISPartitionTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BDPTVertexRIGRebuildTest") == 0) {
		++ran;
		std::printf("\n--- [BDPTVertexRIGRebuildTest] ---\n");
		const int rc = Suite_BDPTVertexRIGRebuildTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BDPTVertexRIGRebuildTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== BDPTContractSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
