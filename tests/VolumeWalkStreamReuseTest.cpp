//////////////////////////////////////////////////////////////////////
//
//  VolumeWalkStreamReuseTest.cpp - Sampler-correlation regression gate
//    for the Phase 2 review's B1 and B2 (2026-12-13).
//
//  B1 (PT).  Volume scatters stopped consuming path depth in Phase 2
//  (`depthIncrement = 0`), but the surface vertex that ends a volume walk
//  re-opened `sampler.StartStream( 16 + depth )` -- the very stream the
//  walk's FIRST scatter vertex (or, on the camera-scatter fire route, the
//  camera vertex) had already drawn its NEE, phase and roulette numbers
//  from.  The surface vertex therefore replayed those numbers: one Sobol'
//  dimension drove two decisions on one path, a real bias in every
//  volumetric PT render (no fire needed).  The camera-walk and HWSS-walk
//  surface hand-offs did the same at start depth 0.
//
//  B2 (BDPT/VCM/MLT).  Under a fixed-budget sampler every medium segment
//  draws its free-flight distance from `MediumDistanceStream( side,
//  depth )`.  A null-boundary pass keeps `depth`, so the segment past the
//  boundary re-drew the SAME free-flight number: having survived segment
//  1 (`-ln(1-u)/sigma > L1`), segment 2 could not scatter within its
//  first L1.
//
//  THE CHECK.  The same scene is rendered n times with a distinct per-
//  render value salt (SobolSamplerTestHooks::ValueSalt: independent
//  randomized-QMC replicates) and n times with every SobolSampler draw
//  replaced by an i.i.d. stream (SobolSamplerTestHooks::Independent: a
//  reference no sampler-correlation defect can reach).  The two means
//  must agree within 4 standard errors of their difference, measured in
//  the run itself (false-red ~6e-5 per row); a row whose own standard
//  error exceeds its power cap fails too, so the band cannot widen
//  silently.  Readings (n = 24 each side, 32x32, 4 spp; Sobol/indep - 1):
//  see the per-row comments in main().
//
//  THE STREAM AUDIT (deterministic, the primary B1/B2 gate).  An i.i.d.
//  fixed-budget sampler records every (stream, dimension) a single path
//  draws; no path may draw one twice.  Pre-fix (c0330a042): PT Pel 772 /
//  4000 and NM 787 / 4000 paths in the fog room, 1702 / 1675 with the null
//  box; BDPT 3974 / 4000 samples through the null box.  Fixed: 0 for all.
//  HWSS (IntegrateRayHWSS, camera walk + IntegrateFromHitHWSS walk) is
//  audited per lane (each wavelength lane is its own path; lanes share the
//  bundle prefix and re-use the hand-off streams by design -- see
//  StreamAuditSampler's lane mode).  A second BDPT fixture puts a 50/50
//  mix_material floor in the null box: its per-hit lobe draws (alpha lane)
//  happen between a segment's start and BDPT's re-open of the vertex
//  stream after the medium-distance draw, so a coverage draw on the vertex
//  stream would show up as a repeat.  RISE_VWSR_TRACE=1 prints the stream
//  trace of a failing path.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: December 13, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <set>
#include <utility>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif

#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/SobolSampler.h"
#include "../src/Library/Utilities/ISampler.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/RuntimeContext.h"
#include "../src/Library/Utilities/StabilityConfig.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/IRayCaster.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Rendering/PixelBasedRasterizerHelper.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Shaders/BDPTIntegrator.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE
{
	bool RISE_CreateJobPriv( IJobPriv** ppi );
}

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

class MeanCapture
	: public virtual IRasterizerOutput
	, public virtual Reference
{
public:
	double mean = 0;
	bool finite = false;
	bool got = false;

protected:
	virtual ~MeanCapture() {}

public:
	void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
	void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
	{
		double sum = 0;
		finite = true;
		for( unsigned int y = 0; y < img.GetHeight(); y++ ) {
			for( unsigned int x = 0; x < img.GetWidth(); x++ ) {
				const RISEColor c = img.GetPEL( x, y );
				const double a = ( c.base.r + c.base.g + c.base.b ) / 3.0;
				if( !std::isfinite( a ) ) finite = false;
				sum += a;
			}
		}
		const double count = double( img.GetWidth() ) * double( img.GetHeight() );
		mean = count > 0 ? sum / count : 0;
		got = count > 0;
	}
};

struct Stats
{
	double mean = 0;
	double sd = 0;
	int n = 0;
	bool ok = false;
};

// n renders of one loaded scene; each render a distinct value salt, and
// with `independent` every SobolSampler draw is an i.i.d. stream.
static Stats RenderStatsSalted( const std::string& sceneText, int n, unsigned int seedBase,
	bool independent )
{
	Stats st;
	st.n = n;
	char path[1024];
	std::snprintf( path, sizeof(path), "%s/volume_walk_stream_reuse_%d.RISEscene",
		RISE::TestSupport::ScratchBaseDir().c_str(), static_cast<int>(::getpid()) );
	{
		std::ofstream ofs( path );
		if( !ofs.is_open() ) return st;
		ofs << sceneText;
	}
	IJobPriv* pJob = nullptr;
	if( !RISE_CreateJobPriv( &pJob ) || !pJob ) { std::remove( path ); return st; }
	if( !pJob->LoadAsciiSceneViaCst( path ) ) { safe_release( pJob ); std::remove( path ); return st; }
	std::remove( path );
	pJob->RemoveRasterizerOutputs();
	MeanCapture* pCap = new MeanCapture();
	GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	pJob->GetRasterizer()->AddRasterizerOutput( pCap );

	std::vector<double> v;
	bool ok = true;
	for( int i = 0; i < n && ok; i++ ) {
		SobolSamplerTestHooks::ValueSalt().store(
			SobolSequence::HashCombine( seedBase + unsigned(i), independent ? 0x1u : 0x5u ) );
		SobolSamplerTestHooks::Independent().store( independent );
		std::srand( seedBase + unsigned(i) );
		pCap->got = false;
		if( !pJob->Rasterize() || !pCap->got || !pCap->finite ) { ok = false; break; }
		v.push_back( pCap->mean );
	}
	SobolSamplerTestHooks::ValueSalt().store( 0u );
	SobolSamplerTestHooks::Independent().store( false );
	safe_release( pCap );
	safe_release( pJob );
	if( !ok || n < 2 ) return st;
	for( double x : v ) st.mean += x;
	st.mean /= double( n );
	double var = 0;
	for( double x : v ) var += ( x - st.mean ) * ( x - st.mean );
	st.sd = std::sqrt( var / double( n - 1 ) );
	st.ok = true;
	return st;
}

static int Repeats()
{
	const char* e = std::getenv( "RISE_VWSR_REPEATS" );
	const int n = e ? std::atoi( e ) : 24;
	return n >= 4 ? n : 4;
}

// `powerCap`: the largest relative standard error of the difference at
// which the row still has the power to see the defect it guards (the
// pre-fix bias must clear 4 se of it by a margin; see each row).
static void BiasRow( const std::string& label, const std::string& scene,
	unsigned int seedBase, double powerCap )
{
	const int n = Repeats();
	const Stats sob = RenderStatsSalted( scene, n, seedBase, false );
	const Stats ind = RenderStatsSalted( scene, n, seedBase + 5000u, true );
	Check( sob.ok && ind.ok, label + ": salted renders produced output" );
	if( !sob.ok || !ind.ok || ind.mean <= 1e-9 ) return;
	const double rel = sob.mean / ind.mean - 1.0;
	const double se = std::sqrt( sob.sd * sob.sd / n + ind.sd * ind.sd / n ) / ind.mean;
	const double z = se > 0 ? rel / se : 0.0;
	std::printf( "  %-34s Sobol %.7f +/- %.7f  indep %.7f +/- %.7f (sd, n=%d)  "
		"Sobol/indep - 1 = %+.3f%% (se %.3f%%, z %+.2f)\n",
		label.c_str(), sob.mean, sob.sd, ind.mean, ind.sd, n, 100.0 * rel, 100.0 * se, z );
	char buf[400];
	std::snprintf( buf, sizeof(buf), "%s: |z| = %.2f <= 4 (Sobol/independent - 1 = %+.3f%%, se %.3f%%)",
		label.c_str(), std::fabs( z ), 100.0 * rel, 100.0 * se );
	Check( std::fabs( z ) <= 4.0, buf );
	std::snprintf( buf, sizeof(buf), "%s: se %.3f%% within the row's power cap %.2f%%",
		label.c_str(), 100.0 * se, 100.0 * powerCap );
	Check( se <= powerCap, buf );
}

//////////////////////////////////////////////////////////////////////
// Scenes
//////////////////////////////////////////////////////////////////////

static const char* kFog =
	"homogeneous_medium\n{\n\tname fog\n\tabsorption 0.05 0.05 0.05\n"
	"\tscattering 0.45 0.45 0.45\n\tphase isotropic\n}\n\n";

// A fog-filled room (global medium): Lambertian floor and back wall, three
// small area lights of different power above.  Camera ray -> floor ->
// fog scatter -> wall is the B1 main-loop path; camera ray -> fog scatter
// -> floor is the camera-walk hand-off.  `nullBox` adds an exact null
// boundary box filled with the SAME fog (a transport no-op) so the
// prepared scene has null boundaries and PT's camera scatters take the
// fire collision route (`bFireCollisionRoute`).
static std::string FogRoom( const std::string& rasterizer, bool nullBox )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"film\n{\n\twidth 32\n\theight 32\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0.2 3.0\n\tlookat 0 -0.4 -1.5\n\tup 0 1 0\n\tfov 55\n}\n\n";
	s += kFog;
	s += "global_medium\n{\n\tmedium fog\n}\n\n";
	s += "uniformcolor_painter\n{\n\tname pnt_wall\n\tcolor 0.7 0.7 0.7\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_light\n\tcolor 1.0 1.0 1.0\n}\n\n"
		"lambertian_material\n{\n\tname mat_wall\n\treflectance pnt_wall\n}\n\n";
	const char* lights[3][2] = {
		{ "lum_a", "4.0" }, { "lum_b", "12.0" }, { "lum_c", "30.0" } };
	const double lx[3] = { -1.4, 0.2, 1.5 };
	const double lz[3] = { -1.2, 0.4, -0.3 };
	for( int i = 0; i < 3; i++ ) {
		char buf[768];
		std::snprintf( buf, sizeof(buf),
			"lambertian_luminaire_material\n{\n\tname %s\n\texitance pnt_light\n\tscale %s\n\tmaterial none\n}\n\n"
			"clippedplane_geometry\n{\n\tname %s_geo\n"
			"\tpta %g 1.5 %g\n\tptb %g 1.5 %g\n\tptc %g 1.5 %g\n\tptd %g 1.5 %g\n}\n\n"
			"standard_object\n{\n\tname %s_obj\n\tgeometry %s_geo\n\tmaterial %s\n}\n\n",
			lights[i][0], lights[i][1], lights[i][0],
			lx[i] - 0.25, lz[i] - 0.25, lx[i] + 0.25, lz[i] - 0.25,
			lx[i] + 0.25, lz[i] + 0.25, lx[i] - 0.25, lz[i] + 0.25,
			lights[i][0], lights[i][0], lights[i][0] );
		s += buf;
	}
	s += "clippedplane_geometry\n{\n\tname floor_geo\n"
		"\tpta -3 -1 -2\n\tptb -3 -1 3\n\tptc 3 -1 3\n\tptd 3 -1 -2\n}\n\n"
		"standard_object\n{\n\tname obj_floor\n\tgeometry floor_geo\n\tmaterial mat_wall\n}\n\n"
		"clippedplane_geometry\n{\n\tname back_geo\n"
		"\tpta -3 -1 -2\n\tptb 3 -1 -2\n\tptc 3 2 -2\n\tptd -3 2 -2\n}\n\n"
		"standard_object\n{\n\tname obj_back\n\tgeometry back_geo\n\tmaterial mat_wall\n}\n\n";
	if( nullBox ) {
		s += "null_boundary_material\n{\n\tname mat_null\n}\n\n"
			"box_geometry\n{\n\tname null_geo\n\twidth 0.6\n\theight 0.6\n\tdepth 0.6\n}\n\n"
			"standard_object\n{\n\tname obj_null\n\tgeometry null_geo\n\tmaterial mat_null\n"
			"\tcasts_shadows FALSE\n\tinterior_medium fog\n\tposition 2.4 1.0 -1.6\n}\n\n";
	}
	s += rasterizer;
	return s;
}

// B2: camera in global fog OUTSIDE a null-bounded box of the same fog,
// looking into it.  A Lambertian floor and an omni light inside the box.
// Physically the box is a no-op; every eye and light segment that crosses
// its face is a same-segment null pass.
static std::string FogNullBox( const std::string& rasterizer, bool mixFloor = false )
{
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"film\n{\n\twidth 32\n\theight 32\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 4.0\n\tlookat 0 -0.5 0\n\tup 0 1 0\n\tfov 45\n}\n\n";
	s += kFog;
	s += "global_medium\n{\n\tmedium fog\n}\n\n";
	s += "uniformcolor_painter\n{\n\tname pnt_floor\n\tcolor 0.7 0.7 0.7\n}\n\n"
		+ std::string( mixFloor
			// Stochastic coverage: a 50/50 mix_material resolves its lobe
			// per hit with a sampler draw (the alpha lane).
			? "uniformcolor_painter\n{\n\tname pnt_dark\n\tcolor 0.2 0.2 0.2\n}\n\n"
			  "lambertian_material\n{\n\tname mat_light\n\treflectance pnt_floor\n}\n\n"
			  "lambertian_material\n{\n\tname mat_dark\n\treflectance pnt_dark\n}\n\n"
			  "scalar_painter\n{\n\tname sp_half\n\texpression 0.5\n}\n\n"
			  "mix_material\n{\n\tname mat_floor\n"
			  "\tchild mat_light weight sp_half modifier none\n"
			  "\tchild mat_dark weight sp_half modifier none\n}\n\n"
			: "lambertian_material\n{\n\tname mat_floor\n\treflectance pnt_floor\n}\n\n" ) +
		"null_boundary_material\n{\n\tname mat_null\n}\n\n"
		"box_geometry\n{\n\tname null_geo\n\twidth 4.0\n\theight 4.0\n\tdepth 4.0\n}\n\n"
		"standard_object\n{\n\tname obj_null\n\tgeometry null_geo\n\tmaterial mat_null\n"
		"\tcasts_shadows FALSE\n\tinterior_medium fog\n}\n\n"
		"clippedplane_geometry\n{\n\tname floor_geo\n"
		"\tpta -1.9 -1.5 -1.9\n\tptb -1.9 -1.5 1.9\n\tptc 1.9 -1.5 1.9\n\tptd 1.9 -1.5 -1.9\n}\n\n"
		"standard_object\n{\n\tname obj_floor\n\tgeometry floor_geo\n\tmaterial mat_floor\n}\n\n"
		"omni_light\n{\n\tname lamp\n\tpower 60\n\tcolor 1 1 1\n\tposition 0 0.8 0\n}\n\n";
	s += rasterizer;
	return s;
}

static std::string Raster( const std::string& kind )
{
	std::string body;
	if( kind == "pt" ) {
		body = "pathtracing_pel_rasterizer\n{\n\tsamples 4\n";
	} else if( kind == "ptnm" ) {
		body = "pathtracing_spectral_rasterizer\n{\n\tsamples 4\n\thwss FALSE\n"
		       "\tnmbegin 400\n\tnmend 700\n\tnum_wavelengths 8\n\tspectral_samples 1\n";
	} else if( kind == "pthwss" ) {
		body = "pathtracing_spectral_rasterizer\n{\n\tsamples 4\n\thwss TRUE\n"
		       "\tnmbegin 400\n\tnmend 700\n\tnum_wavelengths 8\n\tspectral_samples 1\n";
	} else if( kind == "bdpt" ) {
		body = "bdpt_pel_rasterizer\n{\n\tsamples 4\n\tmax_eye_depth 8\n\tmax_light_depth 8\n";
	} else if( kind == "vcm" ) {
		body = "vcm_pel_rasterizer\n{\n\tsamples 4\n\tmax_eye_depth 8\n\tmax_light_depth 8\n"
		       "\tvc_enabled true\n\tvm_enabled false\n";
	}
	body += "\tmax_volume_bounce 16\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n";
	return body;
}


//////////////////////////////////////////////////////////////////////
// Stream audit: the deterministic half of the gate.  A fixed-budget
// sampler (so the integrators take their Sobol' code paths) whose values
// are i.i.d. but which records every (stream, dimension) coordinate a
// path draws.  Within ONE path no coordinate may be drawn twice: a
// repeat means one Sobol' dimension would drive two decisions of the
// path.  Alpha draws have their own lane (GetAlpha1D) and are not
// recorded.  Values are i.i.d., so the audit itself is unbiased; it
// fails on the coordinate reuse, not on an image.
//////////////////////////////////////////////////////////////////////
class StreamAuditSampler : public ISampler
{
	RandomNumberGenerator m_rng;
	int m_stream = -1;
	unsigned int m_dim = 0;
	std::set<std::pair<int, unsigned int>> m_seen;
	unsigned int m_repeats = 0;
	unsigned int m_alphaDraws = 0;
public:
	int m_firstStream = 0; unsigned int m_firstDim = 0; std::vector<int> m_trace;
private:
	// HWSS lane mode: the hero bundle's prefix is shared by every lane; at
	// the split each lane w opens PTVolumeWalkStream( w, . ) for its own
	// walk, then hands off through lane-0 walk streams and `16 + d`, which
	// every lane re-uses BY DESIGN (each lane is its own estimator).  So a
	// lane boundary -- the first walk stream of a higher lane -- restores
	// the coordinate set to the bundle prefix; repeats are counted within
	// one lane's path (prefix + that lane).
	bool m_laneMode = false;
	bool m_cameraStreamOpened = false;
	int m_lane = -1;
	std::set<std::pair<int, unsigned int>> m_prefix;

	void Record()
	{
		if( !m_seen.insert( std::make_pair( m_stream, m_dim ) ).second ) {
			if( !m_repeats ) { m_firstStream = m_stream; m_firstDim = m_dim; }
			m_repeats++;
		}
		m_trace.push_back( m_stream );
		m_dim++;
	}

public:
	explicit StreamAuditSampler( unsigned int seed ) : m_rng( seed ) {}
	Scalar Get1D() override { Record(); return m_rng.CanonicalRandom(); }
	Point2 Get2D() override
	{
		Record(); Record();
		const double u = m_rng.CanonicalRandom();
		const double v = m_rng.CanonicalRandom();
		return Point2( u, v );
	}
	void StartStream( int s ) override
	{
		// Lane mode, per-lane fallback: IntegrateRayHWSS (e.g. with null
		// boundaries in the scene) and IntegrateFromHitHWSS's per-lane
		// fallbacks trace each lane as its own NM path from the camera
		// vertex, re-opening stream 16 per lane by design: a new lane path.
		if( m_laneMode && s == 16 && m_cameraStreamOpened ) {
			m_seen.clear(); m_prefix.clear(); m_lane = -1;
		}
		if( s == 16 ) m_cameraStreamOpened = true;
		if( m_laneMode && s >= 4096 && s < 8192 ) {
			const int lane = ( s - 4096 ) / 1024;
			if( lane > m_lane ) {
				if( m_lane < 0 ) {
					m_prefix = m_seen;
				} else {
					m_seen = m_prefix;
				}
				m_lane = lane;
			} else if( m_lane < 0 ) {
				m_prefix = m_seen;
				m_lane = 0;
			}
		}
		m_stream = s; m_dim = 0;
	}
	bool HasFixedDimensionBudget() const override { return true; }
	Scalar GetAlpha1D() override { m_alphaDraws++; return m_rng.CanonicalRandom(); }
	void NewPath( bool laneMode = false )
	{
		m_seen.clear(); m_prefix.clear(); m_stream = -1; m_dim = 0; m_repeats = 0;
		m_laneMode = laneMode; m_lane = -1; m_cameraStreamOpened = false; m_trace.clear();
	}
	unsigned int Repeats() const { return m_repeats; }
	unsigned int AlphaDraws() const { return m_alphaDraws; }
};

struct LoadedScene
{
	IJobPriv* job = nullptr;
	const IScene* scene = nullptr;
	IRayCaster* caster = nullptr;
};

static bool LoadForAudit( const std::string& sceneText, LoadedScene& out )
{
	char path[1024];
	std::snprintf( path, sizeof(path), "%s/volume_walk_stream_audit_%d.RISEscene",
		RISE::TestSupport::ScratchBaseDir().c_str(), static_cast<int>(::getpid()) );
	{
		std::ofstream ofs( path );
		if( !ofs.is_open() ) return false;
		ofs << sceneText;
	}
	if( !RISE_CreateJobPriv( &out.job ) || !out.job ) { std::remove( path ); return false; }
	const bool loaded = out.job->LoadAsciiSceneViaCst( path );
	std::remove( path );
	if( !loaded ) return false;
	out.scene = out.job->GetScene();
	auto* pRaster = dynamic_cast<PixelBasedRasterizerHelper*>( out.job->GetRasterizer() );
	out.caster = pRaster ? pRaster->GetRayCaster() : nullptr;
	if( !out.scene || !out.caster ) return false;
	out.caster->AttachScene( out.scene );
	out.scene->GetObjects()->PrepareForRendering();
	return true;
}

static Ray AuditRay( RandomNumberGenerator& rng, const Point3& eye, const Point3& at )
{
	const Vector3 look = Vector3Ops::Normalize( Vector3Ops::mkVector3( at, eye ) );
	Vector3 right = Vector3Ops::Cross( look, Vector3( 0, 1, 0 ) );
	right = Vector3Ops::Normalize( right );
	const Vector3 up = Vector3Ops::Cross( right, look );
	const double a = rng.CanonicalRandom() - 0.5;
	const double b = rng.CanonicalRandom() - 0.5;
	return Ray( eye, Vector3Ops::Normalize( look + right * a + up * b ) );
}

// Every PT (Pel and NM) path through the fog room, with and without the
// null box, must draw each (stream, dimension) at most once.
static void PTStreamAudit( bool nullBox )
{
	const std::string label = std::string( "PT stream audit, fog room" ) + ( nullBox ? " + null box" : "" );
	LoadedScene ls;
	const bool ok = LoadForAudit( FogRoom( Raster( "pt" ), nullBox ), ls );
	Check( ok, label + ": scene loads" );
	if( !ok ) { safe_release( ls.job ); return; }
	StabilityConfig stab;
	stab.maxVolumeBounce = 16;
	PathTracingIntegrator* pt = new PathTracingIntegrator( ManifoldSolverConfig(), stab );
	const RasterizerState rast = { 0, 0 };
	RandomNumberGenerator dirRng( 4100u + ( nullBox ? 1u : 0u ) );
	unsigned int pelBad = 0, nmBad = 0;
	const unsigned int N = 4000;
	for( unsigned int i = 0; i < N; i++ ) {
		const Ray ray = AuditRay( dirRng, Point3( 0, 0.2, 3.0 ), Point3( 0, -0.4, -1.5 ) );
		{
			RandomNumberGenerator rng( 7000u + i );
			RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
			StreamAuditSampler audit( 9000u + i );
			audit.NewPath();
			pt->IntegrateRay( rc, rast, ray, *ls.scene, *ls.caster, audit, nullptr, nullptr );
			if( audit.Repeats() ) pelBad++;
		}
		{
			RandomNumberGenerator rng( 17000u + i );
			RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
			StreamAuditSampler audit( 19000u + i );
			audit.NewPath();
			pt->IntegrateRayNM( rc, rast, ray, 550.0, *ls.scene, *ls.caster, audit, nullptr, nullptr );
			if( audit.Repeats() ) nmBad++;
		}
	}
	std::printf( "  %-40s paths re-drawing a coordinate: Pel %u / %u, NM %u / %u\n",
		label.c_str(), pelBad, N, nmBad, N );
	Check( pelBad == 0, label + ": no Pel path draws a (stream, dimension) twice" );
	Check( nmBad == 0, label + ": no NM path draws a (stream, dimension) twice" );
	safe_release( pt );
	safe_release( ls.job );
}

// Every BDPT sample (light walk then eye walk, one sampler, as the
// rasterizers run them) through the null-bounded fog box.
static void BDPTStreamAudit( bool mixFloor )
{
	const std::string label = std::string( "BDPT stream audit, fog through null box" ) +
		( mixFloor ? " + mix floor" : "" );
	LoadedScene ls;
	const bool ok = LoadForAudit( FogNullBox( Raster( "bdpt" ), mixFloor ), ls );
	Check( ok, label + ": scene loads" );
	if( !ok ) { safe_release( ls.job ); return; }
	StabilityConfig stab;
	stab.maxVolumeBounce = 16;
	BDPTIntegrator* bdpt = new BDPTIntegrator( 8, 8, stab );
	bdpt->SetLightSampler( ls.caster->GetLightSampler() );
	RandomNumberGenerator dirRng( 4200u );
	unsigned int bad = 0, alphaDraws = 0;
	const unsigned int N = 4000;
	std::vector<BDPTVertex> lightVerts, eyeVerts;
	std::vector<uint32_t> lightStarts, eyeStarts;
	for( unsigned int i = 0; i < N; i++ ) {
		const Ray ray = AuditRay( dirRng, Point3( 0, 0, 4.0 ), Point3( 0, -0.5, 0 ) );
		RandomNumberGenerator rng( 27000u + i );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		StreamAuditSampler audit( 29000u + i );
		audit.NewPath();
		bdpt->GenerateLightSubpath( *ls.scene, *ls.caster, audit, lightVerts, lightStarts, rng );
		bdpt->GenerateEyeSubpath( rc, ray, Point2( 0.5, 0.5 ), *ls.scene, *ls.caster, audit,
			eyeVerts, eyeStarts );
		if( audit.Repeats() ) bad++;
		alphaDraws += audit.AlphaDraws();
	}
	std::printf( "  %-40s samples re-drawing a coordinate: %u / %u (alpha-lane draws %u)\n",
		label.c_str(), bad, N, alphaDraws );
	Check( bad == 0, label + ": no BDPT sample draws a (stream, dimension) twice" );
	if( mixFloor ) {
		Check( alphaDraws > 0, label + ": the fixture exercises stochastic (mix) coverage draws" );
	}
	safe_release( bdpt );
	safe_release( ls.job );
}

// HWSS: every IntegrateRayHWSS path through the fog room (camera walk and,
// after a floor bounce, IntegrateFromHitHWSS's walk), audited per lane --
// see StreamAuditSampler's lane mode.
static void HWSSStreamAudit( bool nullBox )
{
	const std::string label = std::string( "HWSS stream audit, fog room" ) + ( nullBox ? " + null box" : "" );
	LoadedScene ls;
	const bool ok = LoadForAudit( FogRoom( Raster( "pthwss" ), nullBox ), ls );
	Check( ok, label + ": scene loads" );
	if( !ok ) { safe_release( ls.job ); return; }
	StabilityConfig stab;
	stab.maxVolumeBounce = 16;
	PathTracingIntegrator* pt = new PathTracingIntegrator( ManifoldSolverConfig(), stab );
	const RasterizerState rast = { 0, 0 };
	RandomNumberGenerator dirRng( 4300u + ( nullBox ? 1u : 0u ) );
	unsigned int bad = 0;
	const unsigned int N = 4000;
	for( unsigned int i = 0; i < N; i++ ) {
		const Ray ray = AuditRay( dirRng, Point3( 0, 0.2, 3.0 ), Point3( 0, -0.4, -1.5 ) );
		RandomNumberGenerator rng( 37000u + i );
		RuntimeContext rc( rng, RuntimeContext::PASS_NORMAL, false );
		StreamAuditSampler audit( 39000u + i );
		audit.NewPath( /*laneMode=*/true );
		SampledWavelengths swl = SampledWavelengths::SampleEquidistant(
			rng.CanonicalRandom(), 400.0, 700.0 );
		Scalar out[SampledWavelengths::N] = {};
		pt->IntegrateRayHWSS( rc, rast, ray, swl, *ls.scene, *ls.caster, audit, nullptr, out );
		if( audit.Repeats() ) {
			bad++;
			if( std::getenv( "RISE_VWSR_TRACE" ) ) {
				std::printf( "    repeat at (%d,%u); stream trace:", audit.m_firstStream, audit.m_firstDim );
				int last = -999;
				for( int t : audit.m_trace ) { if( t != last ) std::printf( " %d", t ); last = t; }
				std::printf( "\n" );
			}
		}
	}
	std::printf( "  %-40s paths re-drawing a coordinate within a lane: %u / %u\n", label.c_str(), bad, N );
	Check( bad == 0, label + ": no HWSS lane path draws a (stream, dimension) twice" );
	safe_release( pt );
	safe_release( ls.job );
}

int main( int argc, char** argv )
{
	std::cout << "=== VolumeWalkStreamReuseTest (Phase 2 review B1/B2) ===" << std::endl;
	std::string only = argc > 1 ? argv[1] : "";

	if( only.empty() || only == "audit" ) {
		std::cout << "Stream audit (deterministic; B1 and B2):" << std::endl;
		PTStreamAudit( false );
		PTStreamAudit( true );
		HWSSStreamAudit( false );
		HWSSStreamAudit( true );
		BDPTStreamAudit( false );
		BDPTStreamAudit( true );
	}

	// B1 render rows: SANITY rows, not the B1 gate.  In this room the
	// replayed numbers (the surface's light choice re-using the scatter's,
	// its BSDF draw re-using the phase draw) shift the image by less than
	// these rows resolve: pre-fix (c0330a042) Pel +1.37% (se 1.59%), Pel +
	// null box +0.80% (se 1.09%), NM +1.29% (se 1.75%), HWSS -0.10% (se
	// 0.76%); fixed Pel -0.23% (se 1.14%, null box), NM +1.77% (se 1.55%),
	// HWSS -0.78% (se 0.69%).  The stream audit above is the B1 gate (it
	// fails on 19-43% of the pre-fix paths and on none after the fix).  The
	// power caps are ~1.6x the measured se, so a row whose noise grows
	// fails rather than passes vacuously.
	if( only.empty() || only == "pt" ) {
		std::cout << "B1: PT surface vertex after a volume walk (global fog room):" << std::endl;
		BiasRow( "PT pel fog room", FogRoom( Raster( "pt" ), false ), 11100u, 0.026 );
		BiasRow( "PT pel fog room + null box", FogRoom( Raster( "pt" ), true ), 11200u, 0.020 );
		BiasRow( "PT spectral NM fog room", FogRoom( Raster( "ptnm" ), false ), 11300u, 0.028 );
		BiasRow( "PT spectral HWSS fog room", FogRoom( Raster( "pthwss" ), false ), 11400u, 0.012 );
	}
	// B2 rows: the null box is a transport no-op, so Sobol' and independent
	// must agree.  Pre-fix (c0330a042): BDPT -24.29% (se 0.36%, z -67.8),
	// VCM -22.83% (se 0.38%, z -60.2).  Fixed: BDPT +0.03% (se 0.46%,
	// z +0.07), VCM +0.75% (se 0.35%, z +2.11).
	if( only.empty() || only == "bdpt" ) {
		std::cout << "B2: BDPT/VCM null-boundary pass in fog:" << std::endl;
		BiasRow( "BDPT pel fog through null box", FogNullBox( Raster( "bdpt" ) ), 12100u, 0.0075 );
		BiasRow( "VCM pel fog through null box", FogNullBox( Raster( "vcm" ) ), 12200u, 0.0075 );
	}

	std::cout << std::endl << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}
