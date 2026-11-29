//////////////////////////////////////////////////////////////////////
//
//  SpectralDomainSuiteTest.cpp
//  Consolidated spectral-only emitter, spectral painter scale, and source-domain tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "SMSRenderTestSupport.h"
#include <sstream>
#include "../src/Library/Utilities/Color/ColorUtils.h"
#include "../src/Library/Utilities/Color/RGBSpectra.h"
#include <string_view>
#include "../src/Library/RISE_API.h"
#include "../src/Library/Painters/Painter.h"
#include "../src/Library/Painters/BlackBodyPainter.h"
#include "../src/Library/Utilities/Color/SpectralPacket.h"
#include "../src/Library/Utilities/PiecewiseLinearFunction.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Interfaces/IObjectPriv.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IGeometry.h"
#include "../src/Library/Interfaces/IEmitter.h"
#include "../src/Library/Managers/LightManager.h"
#include "../src/Library/Lights/PointLight.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include <cmath>
#include <random>

// ============================================================================
//  Sub-suite: SpectralOnlyEmitterTest (from SpectralOnlyEmitterTest.cpp)
// ============================================================================
namespace Suite_SpectralOnlyEmitterTest {
//////////////////////////////////////////////////////////////////////
//
//  SpectralOnlyEmitterTest.cpp - DL-396 regression: an area emitter whose
//    exitance is a PHYSICAL spectrum with no RGB authoring -- a
//    `piecewise_linear_function` bound as a painter
//    (`Function1DSpectralPainter`) -- must be a light like any other.
//
//    THE BUG: `Function1DSpectralPainter::GetColor` returned BLACK, so the
//    emitter's RGB `averageRadiantExitance` was zero and
//    `LightSampler::Prepare` left it out of the light list.  Its
//    per-wavelength radiance (`GetRadianceNM`) was right, so a spectral
//    render still saw it when a camera/BSDF path HIT it, but no
//    light-rooted strategy could select it: no NEE, no BDPT/VCM/MLT light
//    subpath, no photons, no SMS.  An RGB render showed it black outright.
//
//    THE FIX (one function, every side): the painter now carries the
//    spectrum's RGB projections -- as a reflectance under D65 (`GetColor`)
//    and as a source (`IPainter::GetRadianceColor`, what the spectral film
//    resolves the radiance to) -- and emitters read the source view.  The
//    light-selection weight / photon power stays the existing
//    wavelength-independent RGB proxy, now positive whenever the spectrum
//    has visible luminance; `PdfSelectLuminary` reads the same table.
//
//    ROWS
//      A. A 2x2 emitter behind the camera lights a 0.8 grey wall
//         (EmitterAverageExitanceTest's rig) with a chromatic ramp SPD:
//         Lambertian and Phong(N=2) luminaires, PT RGB, PT / BDPT / VCM /
//         MLT spectral, hwss FALSE / TRUE, against the closed-form wall
//         luminance (4 salted renders each).
//      B. Mixed lights: one RGB emitter + one spectral-only emitter side by
//         side -- the selection pmf must partition correctly between them
//         (closed form = sum of both).
//      C. SMS (sms_k1_refract): the light swapped for a spectral-only SPD
//         equal to the Y-normalised D65 the white RGB control radiates, so
//         both emit the SAME spectral radiance; snell / uniform / extended,
//         spectral hwss FALSE / TRUE and RGB: the caustic must be lit and
//         agree with the RGB-authored control.
//
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////


static const double kPi = 3.14159265358979323846;

//////////////////////////////////////////////////////////////////////
// Spectra
//////////////////////////////////////////////////////////////////////

// Chromatic ramp (reddish), in the Rec.709 gamut.
static double RampSPD( double nm )
{
	if( nm <= 550.0 ) return 0.4 + 0.6 * ( nm - 380.0 ) / 170.0;
	return 1.0 + 0.6 * ( nm - 550.0 ) / 230.0;
}
static const char* kRampChunk =
	"piecewise_linear_function\n{\n\tname pnt_emit\n\tcp 380 0.4\n\tcp 550 1.0\n\tcp 780 1.6\n}\n\n";

//! Int F ybar / Int ybar over [380, 780] -- the film luminance of a unit
//! source with spectrum F.
static double LuminanceOf( double (*F)( double ) )
{
	double num = 0, den = 0;
	for( int i = 0; i <= 4000; i++ ) {
		const double nm = 380.0 + 0.1 * i;
		XYZPel cmf;
		if( !ColorUtils::XYZFromNM( cmf, nm ) ) continue;
		num += F( nm ) * cmf.Y;
		den += cmf.Y;
	}
	return num / den;
}

static double Luminance( const std::vector<RISEColor>& px )
{
	double sum = 0;
	for( const RISEColor& c : px ) sum += 0.2126 * c.base.r + 0.7152 * c.base.g + 0.0722 * c.base.b;
	return px.empty() ? -1.0 : sum / double( px.size() );
}

struct Stat { double mean, sdMean; };

static Stat SaltedLuminance( const std::string& scene, const char* tag, int n )
{
	std::vector<double> v;
	for( int i = 0; i < n; i++ ) {
		const RenderResult r = Render( scene, tag );
		if( !r.ok ) { Check( false, std::string( tag ) + ": render succeeded" ); return { -1.0, 0.0 }; }
		v.push_back( Luminance( r.pixels ) );
	}
	const Stats s = Summarize( v );
	return { s.mean, s.sd / std::sqrt( double( n ) ) };
}

//////////////////////////////////////////////////////////////////////
// Rows A/B: closed-form wall
//////////////////////////////////////////////////////////////////////
static const char* kGeometry =
	"film\n{\n\twidth 16\n\theight 16\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.8 0.8 0.8\n}\n\n"
	"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
	"clippedplane_geometry\n{\n\tname quad\n\tpta -1 -1 0\n\tptb 1 -1 0\n\tptc 1 1 0\n\tptd -1 1 0\n}\n\n"
	"standard_object\n{\n\tname obj_quad\n\tgeometry quad\n\tmaterial mat_diffuse\n}\n\n";

static std::string EmitterQuad( const char* name, const char* mat, double x0, double x1 )
{
	std::ostringstream s;
	s << "clippedplane_geometry\n{\n\tname geo_" << name << "\n\tpta " << x0 << " 1.0 6.0\n\tptb " << x1
	  << " 1.0 6.0\n\tptc " << x1 << " -1.0 6.0\n\tptd " << x0 << " -1.0 6.0\n}\n\n"
	  << "standard_object\n{\n\tname obj_" << name << "\n\tgeometry geo_" << name << "\n\tmaterial " << mat << "\n}\n\n";
	return s.str();
}

static std::string LuminaireMaterial( const char* name, const char* painter, int phongN )
{
	std::ostringstream s;
	if( phongN > 0 ) {
		s << "scalar_painter\n{\n\tname pnt_N_" << name << "\n\tvalue " << phongN << "\n}\n\n"
		  << "phong_luminaire_material\n{\n\tname " << name << "\n\texitance " << painter
		  << "\n\tN pnt_N_" << name << "\n\tscale 10.0\n\tmaterial none\n}\n\n";
	} else {
		s << "lambertian_luminaire_material\n{\n\tname " << name << "\n\texitance " << painter
		  << "\n\tscale 10.0\n\tmaterial none\n}\n\n";
	}
	return s.str();
}

static const char* kShaderPT = "standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n\n";
static const char* kShaderBD = "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";

static std::string Rasterizer( const std::string& kind, bool hwss )
{
	const char* hw = hwss ? "TRUE" : "FALSE";
	char b[1024];
	if( kind == "PT RGB" ) {
		std::snprintf( b, sizeof b, "%spathtracing_pel_rasterizer\n{\n\tsamples 64\n\toidn_denoise FALSE\n\tpixel_filter box\n\tmax_diffuse_bounce 1\n}\n", kShaderPT );
	} else if( kind == "BDPT RGB" ) {
		std::snprintf( b, sizeof b, "%sbdpt_pel_rasterizer\n{\n\tmax_eye_depth 2\n\tmax_light_depth 2\n\tsamples 64\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", kShaderBD );
	} else if( kind == "PT spectral" ) {
		std::snprintf( b, sizeof b, "%spathtracing_spectral_rasterizer\n{\n\tsamples 64\n\toidn_denoise FALSE\n\tpixel_filter box\n\tnmbegin 380\n\tnmend 780\n"
			"\tnum_wavelengths 16\n\tspectral_samples 1\n\thwss %s\n\tmax_diffuse_bounce 1\n}\n", kShaderPT, hw );
	} else if( kind == "BDPT spectral" ) {
		std::snprintf( b, sizeof b, "%sbdpt_spectral_rasterizer\n{\n\tmax_eye_depth 2\n\tmax_light_depth 2\n\tsamples 64\n\tnmbegin 380\n\tnmend 780\n"
			"\tnum_wavelengths 16\n\tspectral_samples 1\n\thwss %s\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", kShaderBD, hw );
	} else {	// VCM spectral
		std::snprintf( b, sizeof b, "%svcm_spectral_rasterizer\n{\n\tmax_eye_depth 2\n\tmax_light_depth 2\n\tsamples 64\n\tnmbegin 380\n\tnmend 780\n"
			"\tnum_wavelengths 16\n\tspectral_samples 1\n\thwss %s\n\toidn_denoise FALSE\n\tpixel_filter box\n\tmerge_radius 0.0\n}\n", kShaderBD, hw );
	}
	return b;
}

//! Mean over the pixel centres of the wall LUMINANCE from an emitter quad
//! x in [x0, x1], y in [-1, 1], z = 6 facing the wall, source luminance Y
//! (exitance luminance x scale), Lambertian (n = 0) or Phong cos^n.
static double ClosedForm( double x0, double x1, double Y, int n )
{
	const int W = 16, G = 64;
	const double kScale = 10.0, rho = 0.8;
	const double half = 3.5 * std::tan( 15.0 * kPi / 180.0 );
	const double ang = n > 0 ? ( n + 1 ) / ( 2.0 * kPi ) : 1.0 / kPi;
	const double dA = ( x1 - x0 ) * 2.0 / ( double( G ) * G );
	double acc = 0;
	for( int j = 0; j < W; j++ ) for( int i = 0; i < W; i++ ) {
		const double px = half * ( 2.0 * ( i + 0.5 ) / W - 1.0 );
		const double py = half * ( 2.0 * ( j + 0.5 ) / W - 1.0 );
		double E = 0;
		for( int b = 0; b < G; b++ ) for( int a = 0; a < G; a++ ) {
			const double ex = x0 + ( x1 - x0 ) * ( a + 0.5 ) / G;
			const double ey = -1.0 + 2.0 * ( b + 0.5 ) / G;
			const double dx = px - ex, dy = py - ey, dz = 6.0;
			const double d2 = dx * dx + dy * dy + dz * dz;
			const double cs = dz / std::sqrt( d2 );
			const double Le = kScale * Y * ang * ( n > 0 ? std::pow( cs, n ) : 1.0 );
			E += Le * cs * cs / d2 * dA;
		}
		acc += rho / kPi * E;
	}
	return acc / ( W * W );
}

static void Gate( const std::string& label, const Stat& s, double truth, double slack )
{
	const double dev = s.mean - truth;
	std::printf( "  %-44s %.6f (sd_mean %.6f)  truth %.6f  ratio %.4f  z %.2f\n",
		label.c_str(), s.mean, s.sdMean, truth, s.mean / truth, s.sdMean > 0 ? dev / s.sdMean : 0.0 );
	Check( s.mean > 0.05 * truth, label + ": emitter lights the wall" );
	Check( 3.0 * s.sdMean <= 0.08 * truth, label + ": precision cap (3*sd_mean <= 8% of truth)" );
	Check( std::fabs( dev ) <= 3.0 * s.sdMean + slack * truth, label + ": matches the closed form within 3 sigma" );
}

static void RunClosedForm()
{
	std::cout << "Row A: spectral-only emitter vs closed form\n";
	const double Y = LuminanceOf( RampSPD );
	std::printf( "  ramp SPD luminance %.6f\n", Y );
	struct R { const char* kind; bool hwss; int phongN; double slack; };
	static const R rows[] = {
		{ "PT RGB", false, 0, 0.01 },
		{ "BDPT RGB", false, 0, 0.01 },
		{ "PT spectral", false, 0, 0.01 },
		{ "PT spectral", true, 0, 0.01 },
		{ "BDPT spectral", true, 0, 0.01 },
		{ "VCM spectral", true, 0, 0.01 },
		{ "PT spectral", false, 2, 0.01 },
	};
	for( const R& r : rows ) {
		const double truth = ClosedForm( -1.0, 1.0, Y, r.phongN );
		std::string scene = "RISE ASCII SCENE 7\n";
		scene += kGeometry;
		scene += kRampChunk;
		scene += LuminaireMaterial( "mat_emit", "pnt_emit", r.phongN );
		scene += EmitterQuad( "emit", "mat_emit", -1.0, 1.0 );
		scene += Rasterizer( r.kind, r.hwss );
		const std::string label = std::string( r.phongN ? "phong " : "lambert " ) + r.kind + ( r.hwss ? " hwss" : "" );
		Gate( label, SaltedLuminance( scene, "rowA", 4 ), truth, r.slack );
	}
}

static void RunMixed()
{
	std::cout << "Row B: one RGB emitter + one spectral-only emitter\n";
	const double Yspec = LuminanceOf( RampSPD );
	const double Yrgb = 0.6;
	const double truth = ClosedForm( -1.0, 0.0, Yrgb, 0 ) + ClosedForm( 0.0, 1.0, Yspec, 0 );
	for( const char* kind : { "PT RGB", "BDPT spectral", "VCM spectral" } ) {
		std::string scene = "RISE ASCII SCENE 7\n";
		scene += kGeometry;
		scene += kRampChunk;
		scene += "uniformcolor_painter\n{\n\tname pnt_rgb\n\tcolor 0.6 0.6 0.6\n}\n\n";
		scene += LuminaireMaterial( "mat_spec", "pnt_emit", 0 );
		scene += LuminaireMaterial( "mat_rgb", "pnt_rgb", 0 );
		scene += EmitterQuad( "rgb", "mat_rgb", -1.0, 0.0 );
		scene += EmitterQuad( "spec", "mat_spec", 0.0, 1.0 );
		scene += Rasterizer( kind, false );
		Gate( std::string( "mixed " ) + kind, SaltedLuminance( scene, "rowB", 4 ), truth, 0.01 );
	}
}

//////////////////////////////////////////////////////////////////////
// Row C: SMS caustic
//////////////////////////////////////////////////////////////////////
static std::string D65Chunk()
{
	std::ostringstream s;
	s << "piecewise_linear_function\n{\n\tname pnt_light\n";
	for( int nm = 380; nm <= 780; nm += 5 ) {
		s << "\tcp " << nm << " " << RGBIlluminantSpectrum::ReferenceIlluminant( Scalar( nm ) ) << "\n";
	}
	s << "}";
	return s.str();
}

static std::string SMSFixture( bool spectralOnly, const char* mode, bool spectral, bool hwss )
{
	std::string scene = ReadScene( "scenes/Tests/SMS/sms_k1_refract.RISEscene" );
	Check( !scene.empty(), "canonical SMS scene loaded" );
	ReplaceFirstChunk( scene, "film", "film\n{\n width 20\n height 16\n}" );
	ReplaceNamedChunk( scene, "uniformcolor_painter", "name\t\t\t\tpnt_light",
		spectralOnly ? D65Chunk() : std::string( "uniformcolor_painter\n{\n name pnt_light\n color 1 1 1\n}" ) );
	const std::string m( mode );
	std::ostringstream rast;
	const unsigned smsSpp = ( m == "uniform" ) ? 512u : 256u;
	rast << ( spectral ? "pathtracing_spectral_rasterizer" : "pathtracing_pel_rasterizer" )
	     << "\n{\n samples " << smsSpp << "\n oidn_denoise FALSE\n pixel_filter box\n sms_enabled TRUE\n"
	     << " sms_seeding " << ( m == "uniform" ? "uniform" : "snell" )
	     << "\n sms_max_iterations 30\n sms_threshold 1e-4\n sms_max_chain_depth 5\n sms_biased TRUE\n";
	if( m == "extended" ) rast << " sms_extended TRUE\n";
	if( spectral ) rast << " num_wavelengths 16\n hwss " << ( hwss ? "TRUE" : "FALSE" ) << "\n";
	rast << "}\n";
	ReplaceFirstChunk( scene, "pathtracing_pel_rasterizer", rast.str() );
	return scene;
}

static void RunSMS()
{
	std::cout << "Row C: SMS caustic, spectral-only D65 SPD vs RGB white control (same spectral radiance)\n";
	struct R { const char* mode; bool spectral; bool hwss; };
	static const R rows[] = {
		{ "snell", true, true },
		{ "uniform", true, false },
		{ "extended", false, false },
	};
	for( const R& r : rows ) {
		const Stat spec = SaltedLuminance( SMSFixture( true, r.mode, r.spectral, r.hwss ), "smsSpec", 4 );
		const Stat ctrl = SaltedLuminance( SMSFixture( false, r.mode, r.spectral, r.hwss ), "smsCtrl", 4 );
		const std::string label = std::string( "SMS " ) + r.mode + ( r.spectral ? " spectral" : " RGB" ) + ( r.hwss ? " hwss" : "" );
		const double sd = std::sqrt( spec.sdMean * spec.sdMean + ctrl.sdMean * ctrl.sdMean );
		std::printf( "  %-36s spectral-only %.6f (sd %.6f)  RGB control %.6f (sd %.6f)  ratio %.4f  z %.2f\n",
			label.c_str(), spec.mean, spec.sdMean, ctrl.mean, ctrl.sdMean,
			ctrl.mean > 0 ? spec.mean / ctrl.mean : -1.0, sd > 0 ? ( spec.mean - ctrl.mean ) / sd : 0.0 );
		Check( ctrl.mean > 0, label + ": control lit" );
		Check( spec.mean > 0.5 * ctrl.mean, label + ": spectral-only emitter's caustic is lit" );
		Check( 3.0 * sd <= 0.35 * ctrl.mean, label + ": SMS precision cap (3*sd <= 35% of control)" );
		Check( std::fabs( spec.mean - ctrl.mean ) <= 3.0 * sd + 0.01 * ctrl.mean, label + ": agrees with the RGB control within 3 sigma" );
	}
}

int Run(int argc, char** argv)
{
	g_seedBase = 396000u;
	const std::string only = argc > 1 ? argv[1] : "";
	if( only.empty() || only == "A" ) RunClosedForm();
	if( only.empty() || only == "B" ) RunMixed();
	if( only.empty() || only == "C" ) RunSMS();
	std::cout << "SpectralOnlyEmitterTest: " << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SpectralOnlyEmitterTest

// ============================================================================
//  Sub-suite: SpectralPainterScaleTest (from SpectralPainterScaleTest.cpp)
// ============================================================================
namespace Suite_SpectralPainterScaleTest {
//////////////////////////////////////////////////////////////////////
//
//  SpectralPainterScaleTest.cpp - DL-464 regression: `spectral_painter`
//    (SpectralColorPainter) and `blackbody_painter` (BlackBodyPainter)
//    must give an RGB render and a spectral render of the same scene the
//    same answer.
//
//    THE BUG: `spectral_painter`'s `GetColor` was `scale * mean_bins(cmf
//    * F)` -- an unnormalised bin mean -- while `GetColorNM` /
//    `GetRadianceNM` returned the UNSCALED F; `blackbody_painter`'s
//    `GetColor` was the bin mean of the spectrum, max-channel normalised
//    to 1 when `normalize` (ignoring `scale`), and `normalize` divided the
//    authored `scale` in place, so every keyframed RegenerateData divided
//    it by the Planck peak again.
//
//    THE RULING (2026-10-09): `scale` multiplies the spectrum on BOTH
//    paths; the RGB views are the DL-396 projections of the SCALED
//    spectrum (`GetColor` = reflectance under D65, `GetRadianceColor` =
//    the source view the spectral film resolves).
//
//    ROWS
//      A. Painter-level: NM samples carry `scale`; RGB views equal
//         `ProjectPhysicalSpectrumToRGB` of the scaled spectrum; a flat
//         reflectance projects to grey `scale`; blackbody `normalize`
//         peaks at `scale` and keyframe regeneration is idempotent.
//      B. Emitter: a `spectral_painter` (scale 4) and a `blackbody_painter`
//         (scale 2, normalize) luminaire light a white wall -- PT pel vs
//         PT spectral (num_wavelengths 160), 4 salted renders each, per
//         channel.
//      C. Reflectance slot: a `spectral_painter` (scale 0.8) wall under an
//         RGB-white emitter -- PT pel vs PT spectral, per channel.
//
//  Tabs: 4
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////


using namespace RISE::Implementation;

//////////////////////////////////////////////////////////////////////
// Row A: painter level
//////////////////////////////////////////////////////////////////////

static double Ramp( double nm ) { return 0.2 + 0.6 * ( nm - 400.0 ) / 300.0; }

static Scalar EvalScaledRamp( const void* ctx, const Scalar nm )
{
	const double s = *static_cast<const double*>( ctx );
	// The painter's packet is piecewise CONSTANT over 31 bins of 300/31 nm,
	// bin i holding F at its left edge (Ramp is linear, so the control
	// points' interpolation reproduces it exactly).
	const double delta = 300.0 / 31.0;
	if( nm < 400.0 || nm > 700.0 ) return 0;
	int idx = int( ( nm - 400.0 ) / delta );
	if( idx > 30 ) idx = 30;
	return s * Ramp( 400.0 + delta * idx );
}

static bool Near( const RISEPel& a, const RISEPel& b, double tol )
{
	for( int c = 0; c < 3; c++ ) {
		if( std::fabs( a[c] - b[c] ) > tol * std::max( 1e-12, std::fabs( b[c] ) ) ) return false;
	}
	return true;
}

static IPainter* MakeSpectral( double (*F)( double ), double scale )
{
	PiecewiseLinearFunction1D* pFunc = new PiecewiseLinearFunction1D();
	GlobalLog()->PrintNew( pFunc, __FILE__, __LINE__, "func" );
	for( int nm = 400; nm <= 700; nm += 10 ) {
		pFunc->addControlPoint( std::make_pair( Scalar( nm ), Scalar( F( nm ) ) ) );
	}
	// Job::AddSpectralColorPainter's construction: num_freq = number of
	// control points, bins over [nmbegin, nmend].
	const SpectralPacket sp( 400, 700, 31, pFunc );
	IPainter* p = 0;
	RISE_API_CreateSpectralColorPainter( &p, sp, scale );
	safe_release( pFunc );
	return p;
}

static void TestPacketAssignment()
{
	SpectralPacket source( 400, 800, 4 );
	for( unsigned int bin = 0; bin < source.NumBins(); ++bin ) {
		source.SetAtIndex( bin, bin + 1 );
	}

	SpectralPacket sameCount( 400, 600, 4 );
	sameCount = source;
	Check( sameCount.minLambda() == 400 && sameCount.maxLambda() == 800 &&
		sameCount.deltaLambda() == 100 && sameCount.ValueAtNM( 525 ) == 2,
		"packet assignment updates wavelength mapping for an equal bin count" );

	SpectralPacket differentCount;
	differentCount = source;
	Check( differentCount.NumBins() == 4 && differentCount.deltaLambda() == 100,
		"packet assignment copies metadata when the count changes" );
	Check( differentCount.ValueAtNM( 450 ) == 1 && differentCount.ValueAtNM( 525 ) == 2 &&
		differentCount.ValueAtNM( 650 ) == 3 && differentCount.ValueAtNM( 750 ) == 4,
		"packet assignment copies every bin when the count changes" );
	source.SetAtIndex( 1, 9 );
	Check( differentCount.ValueAtNM( 525 ) == 2,
		"packet assignment owns an independent copy of the bins" );
}

static void TestPacketEndpoints()
{
	SpectralPacket empty( 400, 700, 0 );
	const auto xyz = empty.GetXYZ();
	Check( empty.ValueAtNM( 500 ) == 0 && xyz.X == 0 && xyz.Y == 0 && xyz.Z == 0,
		"empty spectrum looks up and projects to zero" );

	SpectralPacket collapsed( 500, 500, 2 );
	collapsed.SetAtIndex( 0, 1 );
	collapsed.SetAtIndex( 1, 2 );
	Check( collapsed.ValueAtNM( 500 ) == 2 && collapsed.ValueAtNM( 501 ) == 0,
		"coincident endpoints select the last bin at the endpoint only" );

	VisibleSpectralPacket visible;
	visible.SetIndex( 39, 3 );
	Check( visible.ValueAtNM( 770 ) == 3 && visible.ValueAtNM( 780 ) == 3 &&
		visible.ValueAtNM( 781 ) == 0,
		"fixed visible spectrum includes 780 nm in the final bin" );
	SpectralPacket_Template<Scalar, 380, 780, 1> singleBin( 2 );
	Check( singleBin.ValueAtNM( 500 ) == 2 && singleBin.ValueAtNM( 780 ) == 2 &&
		singleBin.ValueAtNM( 781 ) == 0, "one fixed bin covers its entire wavelength range" );

	SpectralPacket outsidePDFBand( 730, 780, 5 );
	IProbabilityDensityFunction* pdf = nullptr;
	if( RISE_API_CreatePDF_SpectralPacket( &pdf, outsidePDFBand ) && pdf ) {
		Scalar lookupWeight = 1;
		Scalar directWeight = 1;
		Check( pdf->warp( 0.5, lookupWeight, true ) == 0 && lookupWeight == 0 &&
			pdf->warp( 0.5, directWeight, false ) == 0 && directWeight == 0,
			"empty spectral density produces zero weight in both lookup modes" );
		safe_release( pdf );
	} else {
		Check( false, "empty spectral density is representable through the PDF factory" );
	}

	SpectralPacket lastBinOnly( 400, 700, 11 );
	lastBinOnly.SetAtIndex( 10, 1 );
	if( RISE_API_CreatePDF_SpectralPacket( &pdf, lastBinOnly ) && pdf ) {
		Scalar lookupWeight = 0;
		Scalar directWeight = 0;
		const Scalar lookup = pdf->warp( 0.5, lookupWeight, true );
		const Scalar direct = pdf->warp( 0.5, directWeight, false );
		Check( lookup == direct && direct >= 672 && direct <= 673 &&
			lookupWeight == directWeight && directWeight > 0,
			"spectral density includes the final bin on a fractional wavelength grid" );
		safe_release( pdf );
	} else {
		Check( false, "fractional-grid spectral density is constructible" );
	}

	SpectralPacket visibleBoundary( 380, 754, 33 );
	visibleBoundary.SetAtIndex( 30, 1 );
	SpectralPacket positiveSingleBin( 400, 700, 1 );
	positiveSingleBin.SetAtIndex( 0, 1 );
	const auto checkDensity = [&]( const SpectralPacket& packet, Scalar wavelength, const char* label ) {
		const bool created = RISE_API_CreatePDF_SpectralPacket( &pdf, packet );
		Scalar lookupWeight = 0;
		Scalar directWeight = 0;
		Check( created && pdf && pdf->warp( 0.5, lookupWeight, true ) == wavelength &&
			pdf->warp( 0.5, directWeight, false ) == wavelength && lookupWeight > 0 &&
			lookupWeight == directWeight, label );
		safe_release( pdf );
	};
	checkDensity( visibleBoundary, 720, "spectral density includes the 720 nm boundary bin" );
	checkDensity( positiveSingleBin, 400, "positive one-bin spectral density samples its authored wavelength" );
}

static void TestSpectralFileCounts()
{
	const std::string stem = "rise_spectral_counts_" + std::to_string( ::getpid() );
	const std::string scene = TestTempPath( stem + ".RISEscene" );
	const std::string wavelengths = TestTempPath( stem + "_nm.txt" );
	const std::string amplitudes = TestTempPath( stem + "_amp.txt" );
	if( scene.empty() || wavelengths.empty() || amplitudes.empty() ) {
		Check( false, "spectral file count fixture has a temporary directory" );
		return;
	}

	std::ofstream( scene ) << "RISE ASCII SCENE 7\n\nspectral_painter\n{\n"
		<< "  name file_spectrum\n  nmfile " << wavelengths
		<< "\n  ampfile " << amplitudes << "\n}\n";
	std::ofstream( amplitudes ) << "0.2\n0.4\n";

	const auto loadWithWavelengths = [&]( const std::string& samples ) {
		std::ofstream( wavelengths ) << samples;
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) {
			Check( false, "spectral file count fixture creates a Job" );
			return false;
		}
		const bool loaded = job->LoadAsciiSceneViaCst( scene.c_str() );
		safe_release( job );
		return loaded;
	};
	const bool accepted = loadWithWavelengths( "400\n500\n" );
	Check( accepted, "spectral painter loads matching amplitude and wavelength files" );
	if( accepted ) {
		Check( !loadWithWavelengths( "400\n" ), "spectral painter rejects unequal file sample counts" );
		Check( !loadWithWavelengths( "400\nnan\n" ), "spectral painter rejects a nonfinite wavelength" );
		Check( loadWithWavelengths( "wavelength column\n400 7\n500 junk\n" ), "spectral painter skips headers and reads the first table column" );
		const std::string splitRecord = "400" + std::string( 8188, ' ' ) + "500\n";
		Check( !loadWithWavelengths( splitRecord ), "spectral painter treats a long physical row as one record" );
		const char embeddedNull[] = "400\n500\0junk\n";
		Check( !loadWithWavelengths( std::string( embeddedNull, sizeof(embeddedNull)-1 ) ),
			"spectral painter rejects an embedded NUL in a sample record" );
	}
	std::remove( scene.c_str() );
	std::remove( wavelengths.c_str() );
	std::remove( amplitudes.c_str() );
}

static void TestPainterLevel()
{
	std::cout << "Row A: painter level" << std::endl;
	RayIntersectionGeometric ri( Ray(), nullRasterizerState );

	// spectral_painter: NM samples carry scale.
	{
		const double s = 4.0;
		IPainter* p = MakeSpectral( Ramp, s );
		bool nmOK = true;
		for( int nm = 400; nm < 700; nm += 7 ) {
			const double expect = EvalScaledRamp( &s, nm );
			if( std::fabs( p->GetColorNM( ri, nm ) - expect ) > 1e-9 * expect ) nmOK = false;
			if( std::fabs( p->GetRadianceNM( ri, nm ) - expect ) > 1e-9 * expect ) nmOK = false;
		}
		Check( nmOK, "spectral_painter: GetColorNM / GetRadianceNM == scale * F" );
		Check( std::fabs( p->GetColorNM( ri, 700.0 ) - s * Ramp( 400.0 + 30.0 * 300.0 / 31.0 ) ) < 1e-9,
			"spectral_painter: nm == nmend reads the last bin (no read past the packet)" );

		const RISEPel refl = ProjectPhysicalSpectrumToRGB( &EvalScaledRamp, &s, false );
		const RISEPel rad = ProjectPhysicalSpectrumToRGB( &EvalScaledRamp, &s, true );
		Check( Near( p->GetColor( ri ), refl, 1e-9 ), "spectral_painter: GetColor == D65 reflectance projection of scale*F" );
		Check( Near( p->GetRadianceColor( ri ), rad, 1e-9 ), "spectral_painter: GetRadianceColor == source projection of scale*F" );
		std::cout << "  ramp scale 4: GetColor (" << refl[0] << ", " << refl[1] << ", " << refl[2]
		          << ")  GetRadianceColor (" << rad[0] << ", " << rad[1] << ", " << rad[2] << ")" << std::endl;
		safe_release( p );
	}

	// A flat reflectance F = 0.5 at scale 1.6 is grey 0.8 under D65
	// (the projection only covers [400,700] of the CIE table, so allow
	// the band-limit loss).
	{
		IPainter* p = MakeSpectral( []( double ) { return 0.5; }, 1.6 );
		const RISEPel c = p->GetColor( ri );
		std::cout << "  flat 0.5 x 1.6: GetColor (" << c[0] << ", " << c[1] << ", " << c[2] << ")" << std::endl;
		Check( std::fabs( c[1] - 0.8 ) < 0.01 && std::fabs( c[0] - c[1] ) < 0.02 && std::fabs( c[2] - c[1] ) < 0.02,
			"spectral_painter: flat 0.5 x scale 1.6 projects to grey ~0.8 as a reflectance" );
		Check( !IsUntintedWhitePainter( *p, RISEPel( 1, 1, 1 ) ),
			"spectral_painter is never white-guarded (IsUntintedWhitePainter)" );
		safe_release( p );
	}

	// blackbody_painter: normalize peaks at scale; RGB views project
	// GetColorNM; keyframed regeneration is idempotent.
	{
		const double T = 3000.0, s = 2.5;
		IPainter* p = 0;
		RISE_API_CreateBlackBodyPainter( &p, T, 400, 700, 30, true, s );
		const double peakM = 0.0029 / T;
		const double atPeak = p->GetColorNM( ri, peakM * 1e9 );
		Check( std::fabs( atPeak - s ) < 1e-9 * s, "blackbody normalize: GetColorNM at the Wien peak == scale" );

		struct Ctx { const IPainter* p; const RayIntersectionGeometric* ri; } ctx = { p, &ri };
		auto eval = []( const void* c, const Scalar nm ) -> Scalar {
			const Ctx* x = static_cast<const Ctx*>( c );
			return x->p->GetColorNM( *x->ri, nm );
		};
		const RISEPel refl = ProjectPhysicalSpectrumToRGB( eval, &ctx, false );
		const RISEPel rad = ProjectPhysicalSpectrumToRGB( eval, &ctx, true );
		Check( Near( p->GetColor( ri ), refl, 1e-9 ), "blackbody: GetColor == D65 reflectance projection of GetColorNM" );
		Check( Near( p->GetRadianceColor( ri ), rad, 1e-9 ), "blackbody: GetRadianceColor == source projection of GetColorNM" );
		std::cout << "  blackbody 3000K norm x2.5: GetRadianceColor (" << rad[0] << ", " << rad[1] << ", " << rad[2] << ")" << std::endl;

		const double before = p->GetColorNM( ri, 550 );
		IKeyframable* k = dynamic_cast<IKeyframable*>( p );
		IKeyframeParameter* kp = k->KeyframeFromParameters( "temperature", "3000" );
		for( int i = 0; i < 3; i++ ) {
			k->SetIntermediateValue( *kp );
			k->RegenerateData();
		}
		safe_release( kp );
		Check( std::fabs( p->GetColorNM( ri, 550 ) - before ) < 1e-12 * before,
			"blackbody normalize: repeated keyframe RegenerateData leaves the scale alone" );
		safe_release( p );
	}

	// Projection helper for scene-tuning: a normalised 5800 K blackbody
	// source view (planetary_survey's star).
	{
		IPainter* p = 0;
		RISE_API_CreateBlackBodyPainter( &p, 5800, 400, 700, 30, true, 1.0 );
		const RISEPel rad = p->GetRadianceColor( ri );
		std::cout << "  blackbody 5800K norm x1: GetRadianceColor (" << rad[0] << ", " << rad[1] << ", " << rad[2] << ")" << std::endl;
		safe_release( p );
	}
}

//////////////////////////////////////////////////////////////////////
// Rows B/C: renders
//////////////////////////////////////////////////////////////////////

struct ChanStat { double mean[3]; double sdMean[3]; };

static ChanStat SaltedChannels( const std::string& scene, const char* tag, int n )
{
	std::vector<double> v[3];
	for( int i = 0; i < n; i++ ) {
		const RenderResult r = Render( scene, tag );
		if( !r.ok ) { Check( false, std::string( tag ) + ": render succeeded" ); return ChanStat{ { -1, -1, -1 }, { 0, 0, 0 } }; }
		double s[3] = { 0, 0, 0 };
		for( const RISEColor& c : r.pixels ) { s[0] += c.base.r; s[1] += c.base.g; s[2] += c.base.b; }
		for( int k = 0; k < 3; k++ ) v[k].push_back( s[k] / double( r.pixels.size() ) );
	}
	ChanStat out;
	for( int k = 0; k < 3; k++ ) {
		const Stats st = Summarize( v[k] );
		out.mean[k] = st.mean;
		out.sdMean[k] = st.sd / std::sqrt( double( n ) );
	}
	return out;
}

static const char* kBase =
	"film\n{\n\twidth 24\n\theight 24\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n"
	"clippedplane_geometry\n{\n\tname quad\n\tpta -1 -1 0\n\tptb 1 -1 0\n\tptc 1 1 0\n\tptd -1 1 0\n}\n\n"
	"clippedplane_geometry\n{\n\tname geo_emit\n\tpta -1 1 6\n\tptb 1 1 6\n\tptc 1 -1 6\n\tptd -1 -1 6\n}\n\n";

static std::string Rasterizer( bool spectral )
{
	std::ostringstream s;
	s << "standard_shader\n{\n\tname global\n\tshaderop DefaultDirectLighting\n}\n\n";
	if( spectral ) {
		s << "pathtracing_spectral_rasterizer\n{\n\tsamples 256\n\toidn_denoise FALSE\n\tpixel_filter box\n"
		     "\tnmbegin 380\n\tnmend 780\n\tnum_wavelengths 160\n\tspectral_samples 1\n\thwss FALSE\n\tmax_diffuse_bounce 1\n}\n";
	} else {
		s << "pathtracing_pel_rasterizer\n{\n\tsamples 256\n\toidn_denoise FALSE\n\tpixel_filter box\n\tmax_diffuse_bounce 1\n}\n";
	}
	return s.str();
}

static std::string Scene( const std::string& painters, const char* wallPainter, const char* emitPainter, bool spectral )
{
	std::ostringstream s;
	s << "RISE ASCII SCENE 7\n" << kBase << painters
	  << "lambertian_material\n{\n\tname mat_wall\n\treflectance " << wallPainter << "\n}\n\n"
	  << "lambertian_luminaire_material\n{\n\tname mat_emit\n\texitance " << emitPainter << "\n\tscale 10.0\n\tmaterial none\n}\n\n"
	  << "standard_object\n{\n\tname obj_wall\n\tgeometry quad\n\tmaterial mat_wall\n}\n\n"
	  << "standard_object\n{\n\tname obj_emit\n\tgeometry geo_emit\n\tmaterial mat_emit\n}\n\n"
	  << Rasterizer( spectral );
	return s.str();
}

static void CompareRGBSpectral( const char* label, const std::string& painters, const char* wall, const char* emit, double tol )
{
	const ChanStat rgb = SaltedChannels( Scene( painters, wall, emit, false ), "dl464_rgb", 4 );
	const ChanStat spe = SaltedChannels( Scene( painters, wall, emit, true ), "dl464_spec", 4 );
	const char* ch = "RGB";
	for( int k = 0; k < 3; k++ ) {
		const double ratio = spe.mean[k] / rgb.mean[k];
		std::cout << "  " << label << " " << ch[k] << ": RGB " << rgb.mean[k] << " +/- " << rgb.sdMean[k]
		          << "  spectral " << spe.mean[k] << " +/- " << spe.sdMean[k] << "  ratio " << ratio << std::endl;
		Check( rgb.mean[k] > 0 && std::fabs( ratio - 1.0 ) < tol,
			std::string( label ) + " channel " + ch[k] + ": spectral / RGB within band" );
	}
}

static void TestRenders()
{
	std::cout << "Row B: emitters (PT pel vs PT spectral, 160 wavelengths)" << std::endl;
	const std::string white = "uniformcolor_painter\n{\n\tname pnt_wall\n\tcolor 0.8 0.8 0.8\n}\n\n";
	CompareRGBSpectral( "spectral_painter emitter scale 4",
		white + "spectral_painter\n{\n\tname pnt_emit\n\tnmbegin 380\n\tnmend 780\n\tscale 4\n"
		"\tcp 380 0.2\n\tcp 480 0.5\n\tcp 580 1.0\n\tcp 680 0.6\n\tcp 780 0.3\n}\n\n",
		"pnt_wall", "pnt_emit", 0.03 );
	CompareRGBSpectral( "blackbody_painter emitter 4000K scale 2",
		white + "blackbody_painter\n{\n\tname pnt_emit\n\ttemperature 4000\n\tscale 2\n}\n\n",
		"pnt_wall", "pnt_emit", 0.03 );

	std::cout << "Row C: reflectance slot (spectral_painter wall under an RGB white emitter)" << std::endl;
	CompareRGBSpectral( "spectral_painter reflectance scale 0.8",
		"uniformcolor_painter\n{\n\tname pnt_emit\n\tcolor 1 1 1\n}\n\n"
		"spectral_painter\n{\n\tname pnt_wall\n\tnmbegin 380\n\tnmend 780\n\tscale 0.8\n"
		"\tcp 380 0.3\n\tcp 480 0.9\n\tcp 580 0.6\n\tcp 680 0.4\n\tcp 780 0.4\n}\n\n",
		"pnt_wall", "pnt_emit", 0.03 );
	// Control: the same rig with an RGB-authored wall -- the spectral
	// estimator's own offset against RGB, independent of DL-464.
	CompareRGBSpectral( "RGB-authored reflectance control",
		"uniformcolor_painter\n{\n\tname pnt_emit\n\tcolor 1 1 1\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_wall\n\tcolor 0.3 0.45 0.3\n}\n\n",
		"pnt_wall", "pnt_emit", 0.03 );
}

int Run(int argc, char** argv)
{
	const bool packetOnly = argc == 2 && std::string_view( argv[1] ) == "--packet-only";
	std::cout << "SpectralPainterScaleTest (DL-464)" << std::endl;
	TestPacketAssignment();
	TestPacketEndpoints();
	TestSpectralFileCounts();
	if( !packetOnly ) {
		TestPainterLevel();
		TestRenders();
	}
	std::cout << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SpectralPainterScaleTest

// ============================================================================
//  Sub-suite: SpectralSourceDomainTest (from SpectralSourceDomainTest.cpp)
// ============================================================================
namespace Suite_SpectralSourceDomainTest {
// Scoped P6a proposal controls. No production raw output/coverage claim.
using namespace RISE;
using namespace RISE::Implementation;
namespace {
int failures=0;
void Check(bool ok,const char* label) { if (!ok) { ++failures; std::printf("FAIL %s\n",label); } }
void Near(double a,double b,const char* label,double tolerance=1e-11) {
    Check(std::isfinite(a) && std::abs(a-b)<=tolerance*std::max(1.0,std::abs(b)),label);
}
class Samples final: public ISampler {
    std::mt19937_64 rng{1234567};
public:
    Scalar Get1D() override { return std::generate_canonical<double,53>(rng); }
    // Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
    Point2 Get2D() override { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
};
class FixedSamples final: public ISampler {
public:
    double first=.5,rest=.37;
    Scalar Get1D() override { const auto r=first; first=rest; return r; }
    Point2 Get2D() override { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
};
class PairSamples final: public ISampler {
    unsigned int index=0;
    double first,second;
public:
    PairSamples(double a,double b):first(a),second(b) {}
    Scalar Get1D() override {++index;return index==1?first:index==2?second:.37;}
    Point2 Get2D() override {const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV );}
};
class UnitBSDF final: public IBSDF, public Reference {
public:
    RISEPel value(const Vector3&,const RayIntersectionGeometric&) const override {return RISEPel(.25,.25,.25);}
    Scalar valueNM(const Vector3&,const RayIntersectionGeometric&,Scalar) const override {return .25;}
};
class SpyPoint final: public PointLight {
public:
    mutable unsigned int deterministic=0;
    SpyPoint(std::shared_ptr<const PhysicalLightSpectrum> spd):PointLight(1,RISEPel(0,0,0),false,std::move(spd)) {}
    Scalar ComputeDirectLightingSampledNM(const RayIntersectionGeometric& ri,const IRayCaster& caster,
        const IBSDF& bsdf,bool shadows,Scalar nm,bool fullSphere,bool volume,const IORStack* stack,
        ISampler& sampler,MediumBoundaryHits* boundaries) const override {
        ++deterministic;
        return PointLight::ComputeDirectLightingSampledNM(ri,caster,bsdf,shadows,nm,fullSphere,volume,stack,sampler,boundaries);
    }
};
class SpectralPainter final: public UniformColorPainter {
public:
    double lo=1100,hi=1300,amplitude=4;
    bool patch=false;
    bool requireRecords=false;
    mutable unsigned int incomplete=0;
    explicit SpectralPainter(double a=4):UniformColorPainter(RISEPel(0,0,0)),amplitude(a) {}
    Scalar GetColorNM(const RayIntersectionGeometric&,Scalar) const override {return .8;}
    Scalar GetRadianceNM(const RayIntersectionGeometric& ri,Scalar nm) const override {
        if (nm<lo || nm>hi) return 0;
        if (patch && !(ri.ptCoord.x>.001 && ri.ptCoord.x<.002)) return 0;
        if (requireRecords && (!ri.pmxObjectToWorld || !ri.pmxWorldToObject || !ri.pObjectInfo ||
            std::abs(ri.ptIntersection.z-2)>1e-8 || std::abs(ri.ptObjIntersec.z)>1e-8)) ++incomplete;
        return amplitude;
    }
};
class WorldMap final: public IRadianceMap, public Reference {
    const IPainter& painter;
    Matrix4 transform;
    double scale=3;
public:
    bool patch=false;
    enum class Fault { None, Negative, Nonfinite } fault=Fault::None;
    double time=1;
    mutable unsigned int queries=0;
    explicit WorldMap(const IPainter& p):painter(p),transform(Matrix4Ops::Identity()) {painter.addref();}
    ~WorldMap() override {painter.release();}
    RISEPel GetRadiance(const Ray&,const RasterizerState&) const override {return RISEPel(0,0,0);}
    Scalar GetRadianceNM(const Ray& r,const RasterizerState&,Scalar nm) const override {
        ++queries;
        if (fault==Fault::Negative) return -1;
        if (fault==Fault::Nonfinite) return std::numeric_limits<double>::quiet_NaN(); // HYGIENE-OK: intentional rejected emission input, not a sentinel.
        if (nm<1100 || nm>1300) return 0;
        // Narrow world-space patch intentionally missed by the 8x16 grid.
        if (patch && !(r.Dir().x>.99999)) return 0;
        const Vector3 local=Vector3Ops::Transform(transform,r.Dir());
        return scale*time*(patch ? 7 : (2+local.x));
    }
    void SetOrientation(const Vector3&) override {}
    void SetTransformation(const Matrix4& t) override {transform=t;}
    const IPainter& GetPainter() const override {return painter;}
    Scalar GetScale() const override {return scale;}
    const Matrix4& GetTransform() const override {return transform;}
    void SetScale(Scalar v) override {scale=v;}
};
struct Fixture {
    Scene* scene=new Scene;
    IObjectManager* objects=nullptr;
    LightManager* lights=new LightManager;
    IShader* shader=nullptr;
    Fixture() {
        RISE_API_CreateObjectManager(&objects,false,false,4,32);
        scene->SetObjectManager(objects); scene->SetLightManager(lights);
        RISE_API_CreateStandardShader(&shader,{});
    }
    ~Fixture() {shader->release();objects->release();lights->release();scene->release();}
    RayCaster* Caster(std::shared_ptr<const SpectralSourceDomain> domain) {
        auto* c=new RayCaster(false,4,*shader,false);
        c->SetRISCandidates(16);c->SetUseLightBVH(true);c->SetLightSampleRRThreshold(1e9);
        c->SetSpectralSourceDomain(std::move(domain));c->AttachScene(scene);return c;
    }
    ILightPriv* Point(const char* name,double lower,double upper,double intensity) {
        const double nm[]={lower,upper},values[]={intensity,intensity};
        ILightPriv* l=nullptr; Check(RISE_API_CreatePhysicalPointOmniLight(&l,2,nm,values,"zero",1,false),"point fixture");
        if(l) { l->SetPosition(Point3(0,0,2)); l->FinalizeTransformations();lights->AddItem(l,name);l->release(); }
        return l;
    }
    IObjectPriv* Area(const char* name,SpectralPainter& painter) {
        const Point3 corners[]={Point3(-1,-1,0),Point3(1,-1,0),Point3(1,1,0),Point3(-1,1,0)};
        IGeometry* geometry=nullptr;IMaterial* nullMaterial=nullptr;IMaterial* material=nullptr;IObjectPriv* object=nullptr;
        RISE_API_CreateClippedPlaneGeometry(&geometry,corners,true);RISE_API_CreateNullMaterial(&nullMaterial);
        RISE_API_CreateLambertianLuminaireMaterial(&material,painter,*nullMaterial,1);
        RISE_API_CreateObject(&object,geometry);object->AssignMaterial(*material);object->SetPosition(Point3(0,0,2));object->FinalizeTransformations();
        objects->AddItem(object,name);geometry->release();material->release();nullMaterial->release();object->release();return object;
    }
};
std::shared_ptr<const SpectralSourceDomain> Domain(double nm) {return SpectralSourceDomain::Create({{nm,1}});}
RayIntersectionGeometric Receiver() {
    RayIntersectionGeometric ri(Ray(Point3(0,0,1),Vector3(0,0,-1)),nullRasterizerState);
    ri.ptIntersection=Point3(0,0,0);ri.vNormal=Vector3(0,0,1);ri.vGeomNormal=ri.vNormal;ri.onb.CreateFromW(ri.vNormal);
    return ri;
}
void DomainControls() {
    bool rejected=false;try {SpectralSourceDomain::Create({{1200,0}});} catch(const std::invalid_argument&){rejected=true;}
    Check(rejected,"reject zero quadrature weight");
    rejected=false;try {SpectralSourceDomain::Create({{1200,1},{1100,1}});} catch(const std::invalid_argument&){rejected=true;}
    Check(rejected,"reject unordered domain");
    rejected=false;try {SpectralSourceDomain::Create({{1200,1}},1e-20);} catch(const std::invalid_argument&){rejected=true;}
    Check(rejected,"reject tiny mixture that loses 32-bit Sobol/root support");
    const auto boundary=SpectralSourceDomain::Create({{1200,1}},2*SpectralSourceDomain::MinimumSourceProbability());
    SpectralSourceDomain::Mass empty,bright;bright.Add(1);
    const auto edge=boundary->Probabilities({empty,bright});
    Near(edge[0]/SpectralSourceDomain::MinimumSourceProbability(),1,"accepted two-cell root boundary floor");
    Check(edge[1]<1 && 1-edge[1]>0,"dominant class complement stays positive at supported boundary");
    AliasTable alias;alias.Build(edge);
    Check(alias.Sample(0)==0,"alias first Sobol endpoint reaches small first source");
    alias.Build({edge[1],edge[0]});
    Check(alias.Sample(.5)==1,"alias bin endpoint reaches small last source");
    Check(alias.Sample(1-1.0/4294967296.0)<2,"alias last Sobol endpoint remains in bounds");
    rejected=false;try {boundary->Probabilities({empty,bright,empty});} catch(const std::invalid_argument&){rejected=true;}
    Check(rejected,"reject actual source count with fewer than two Sobol cells per fallback");
    auto d=Domain(1200);
    SpectralSourceDomain::Mass tiny,huge,zero;
    tiny.Add(1e-300,1e-300);huge.Add(1e300,1e300);
    auto q=d->Probabilities({tiny,huge,zero});
    Near(q[0],.05/3,"tiny source retains actual uniform share");Near(q[1],.95+.05/3,"huge source stable normalization");
    Near(q[2],.05/3,"zero quadrature source retains support");Near(q[0]+q[1]+q[2],1,"PMF sums to unity");
}
double RootPMF(const LightSampler* ls,const IScene& scene,const ILight& light) {
    LuminaryManager::LuminariesList empty;
    return ls->PdfSelectLight(scene,empty,light,Point3(0,0,0),Vector3(0,0,1));
}
void DeltaAndContextControls() {
    Fixture f; const double nm[]={1100,1300},values[]={4,4};
    auto* spy=new SpyPoint(PhysicalLightSpectrum::Create(nm,values,2,"zero"));
    spy->SetPosition(Point3(0,0,2));spy->FinalizeTransformations();f.lights->AddItem(spy,"swir");spy->release();
    auto* c=f.Caster(Domain(1200)); auto* brdf=new UnitBSDF; Samples random;auto ri=Receiver();
    const auto* ls=c->GetLightSampler();
    Near(ls->EvaluateDirectLightingNM(ri,*brdf,nullptr,1200,*c,random,nullptr,nullptr,false,nullptr),.25,"SWIR point NEE inverse-square exactly once");
    Check(spy->deterministic==0,"selected RGB-black point never enters deterministic direct pass");
    Near(RootPMF(ls,*f.scene,*spy),1,"pure SWIR point selectable");
    LuminaryManager::LuminariesList empty;LightSample sample;
    Check(ls->SampleLight(*f.scene,empty,random,sample) && sample.pLight==spy,"root retains actual source pointer");
    Near(sample.pLight->emittedRadianceNM(sample.direction,1200),4,"root source recovers real NM emission");
    c->release();
    {
        const double directionalValues[]={2,2};ILightPriv* directional=nullptr;
        RISE_API_CreatePhysicalDirectionalLight(&directional,2,nm,directionalValues,"zero",1,Vector3(0,0,1));
        f.lights->AddItem(directional,"directional");directional->release();
        c=f.Caster(Domain(1200));
        Near(c->GetLightSampler()->EvaluateDirectLightingNM(ri,*brdf,nullptr,1200,*c,random,nullptr,nullptr,false,nullptr),.75,
            "NM selected delta adds to deterministic directional contribution");
        c->release();f.lights->RemoveItem("directional");
    }
    brdf->release();
    const auto* visible=f.Point("visible",400,700,8);
    auto* a=f.Caster(Domain(550));auto* b=f.Caster(Domain(1200));
    const double qa=RootPMF(a->GetLightSampler(),*f.scene,*visible),qb=RootPMF(b->GetLightSampler(),*f.scene,*visible);
    Near(qa,.975,"visible pass favors visible source");Near(qb,.025,"SWIR pass preserves dark estimate fallback");
    for (unsigned int i=0;i<5;++i) Near(RootPMF(a->GetLightSampler(),*f.scene,*visible),qa,"other context queries never alter first table");
    a->SetSpectralSourceDomain(Domain(280));
    Near(RootPMF(a->GetLightSampler(),*f.scene,*visible),.5,"domain replacement rebuilds even without scene-generation change");
    Near(RootPMF(b->GetLightSampler(),*f.scene,*visible),qb,"other context stays stable across domain replacement");
    a->release();Near(RootPMF(b->GetLightSampler(),*f.scene,*visible),qb,"second context survives first destruction");
    unsigned int hits=0; const unsigned int trials=100000;
    for(unsigned int i=0;i<trials;++i) {
        Check(b->GetLightSampler()->SampleLight(*f.scene,empty,random,sample),"mixed source root sample");
        if(sample.pLight==visible) ++hits;
        Near(sample.pdfSelect,RootPMF(b->GetLightSampler(),*f.scene,*sample.pLight),"returned/query root PMF match");
    }
    Check(std::abs(double(hits)/trials-qb)<.002,"empirical source frequencies match PMF");
    b->SetUseLightBVH(true);b->SetRISCandidates(32);b->SetLightSampleRRThreshold(1e30);
    for(int i=0;i<10;++i){char name[30];std::snprintf(name,sizeof(name),"more%d",i);f.Point(name,1100,1300,1);}
    b->InvalidateLightSamplers();b->AttachScene(f.scene);
    Check(!b->GetLightSampler()->IsRISActive() && !b->GetLightSampler()->IsLightBVHActive(),"pending accelerators stay off after >8-source rebuild");
    Near(b->GetLightSampler()->LightSampleRRThreshold(),0,"pending RR stays off after rebuild");
    b->AccumulateLightMotionSample();b->RefreshLightSamplers();
    Check(!b->GetLightSampler()->IsRISActive() && !b->GetLightSampler()->IsLightBVHActive(),"motion refresh suppresses Prepare auto RIS");
    Near(b->GetLightSampler()->LightSampleRRThreshold(),0,"motion refresh keeps RR off");
    b->SetSpectralSourceDomain(nullptr);
    Check(b->GetLightSampler()->IsRISActive(),"clearing domain restores pending legacy RIS setting");
    Near(b->GetLightSampler()->LightSampleRRThreshold(),1e30,"clearing domain restores pending legacy RR setting");
    b->release();
    RayCaster* survivor=nullptr;const ILight* retained=nullptr;const IScene* retainedScene=nullptr;
    {
        Fixture temporary;retained=temporary.Point("retained",1100,1300,9);retainedScene=temporary.scene;
        survivor=temporary.Caster(Domain(1200));
    }
    Near(RootPMF(survivor->GetLightSampler(),*retainedScene,*retained),1,"caster retains scene and source assets after authoring owner destruction");
    Near(retained->emittedRadianceNM(Vector3(0,0,-1),1200),9,"retained source emission remains alive");survivor->release();
}
void UVAndMagnitudeControls() {
    Fixture f;auto* uv=f.Point("uv",250,300,6);auto* c=f.Caster(Domain(280));
    auto* bsdf=new UnitBSDF;Samples random;auto ri=Receiver();
    Near(RootPMF(c->GetLightSampler(),*f.scene,*uv),1,"pure UV point selectable");
    Near(c->GetLightSampler()->EvaluateDirectLightingNM(ri,*bsdf,nullptr,280,*c,random,nullptr,nullptr,false,nullptr),.375,"UV direct irradiance oracle");
    c->release();f.lights->RemoveItem("uv");
    auto* tiny=f.Point("tiny",1100,1300,1e-300);auto* huge=f.Point("huge",1100,1300,1e300);
    c=f.Caster(Domain(1200));Near(RootPMF(c->GetLightSampler(),*f.scene,*tiny),.025,"actual tiny-source proposal floor");
    Near(RootPMF(c->GetLightSampler(),*f.scene,*huge),.975,"actual huge-source stable proposal");
    c->release();bsdf->release();
    Fixture tailFixture;tailFixture.Point("visible",400,700,8);
    const double tailNm[]={400,700,1099,1100,1300},tailValues[]={1e-200,1e-200,0,4,4};ILightPriv* tail=nullptr;
    Check(RISE_API_CreatePhysicalPointOmniLight(&tail,5,tailNm,tailValues,"zero",1,false),"tiny visible-tail SWIR source fixture");
    tail->SetPosition(Point3(0,0,2));tail->FinalizeTransformations();tailFixture.lights->AddItem(tail,"tail");tail->release();
    Check(ColorMath::MaxValue(tail->radiantExitance())>0,"tail fixture really has positive visible energy");
    auto* visibleContext=tailFixture.Caster(Domain(550));auto* swirContext=tailFixture.Caster(Domain(1200));
    Near(RootPMF(visibleContext->GetLightSampler(),*tailFixture.scene,*tail),.025,"tiny visible tail does not remove support in visible context");
    Near(RootPMF(swirContext->GetLightSampler(),*tailFixture.scene,*tail),.975,"SWIR proposal follows spectral emission despite tiny visible tail");
    Near(tail->emittedRadianceNM(Vector3(0,0,-1),1200),4,"tiny-tail source retains actual SWIR emission");
    visibleContext->release();swirContext->release();
}
void AreaControls() {
    Fixture f;auto* painter=new SpectralPainter;auto* area=f.Area("area",*painter);
    Check(area->GetMaterial()->GetEmitter()->averageRadiantExitanceNM(1200)==0,"legacy packet is zero for SWIR emitter");
    painter->requireRecords=true;
    auto* c=f.Caster(Domain(1200));const auto* ls=c->GetLightSampler();
    Near(ls->CachedPdfSelectLuminary(*area,Point3(0,0,0),Vector3(0,0,1)),1,"SWIR area hit-side finite NEE PMF");
    auto* lm=new LuminaryManager;lm->AttachScene(f.scene);Samples rng;LightSample sample;
    Check(ls->SampleLight(*f.scene,lm->getLuminaries(),rng,sample) && sample.pLuminary==area,"SWIR area root sample");
    RayIntersectionGeometric rig(Ray(),nullRasterizerState);
    LightSampler::FillEmitterRecord(rig,sample.position,sample.normal,sample.ptCoord,sample.ptObjIntersec,sample.pLuminary);
    Near(area->GetMaterial()->GetEmitter()->emittedRadianceNM(rig,sample.direction,sample.normal,1200),4/PI,"area NM emission recovered from complete source record");
    Check(painter->incomplete==0,"spectral surface quadrature preserves world/object coordinates");
    c->release();
    area->SetShadowParams(false,false);
    const double dirNm[]={1100,1300},dirValues[]={2,2};ILightPriv* directional=nullptr;
    RISE_API_CreatePhysicalDirectionalLight(&directional,2,dirNm,dirValues,"zero",1,Vector3(0,0,1));
    auto* bsdf=new UnitBSDF;auto receiver=Receiver();
    c=f.Caster(Domain(1200));FixedSamples controlRng;
    const double areaOnly=c->GetLightSampler()->EvaluateDirectLightingNM(receiver,*bsdf,nullptr,1200,*c,controlRng,nullptr,nullptr,false,nullptr);
    Check(areaOnly>0,"directional+area test area contribution is nonzero");c->release();
    f.lights->AddItem(directional,"directional");directional->release();c=f.Caster(Domain(1200));FixedSamples mixedRng;
    const double mixed=c->GetLightSampler()->EvaluateDirectLightingNM(receiver,*bsdf,nullptr,1200,*c,mixedRng,nullptr,nullptr,false,nullptr);
    Near(mixed,areaOnly+.5,"NM selected area adds to deterministic directional contribution");
    c->release();f.lights->RemoveItem("directional");bsdf->release();
    painter->requireRecords=false;
    // Both wavelength and spatial quadrature miss. Geometry remains supported.
    painter->lo=1200.123;painter->hi=1200.124;painter->patch=true;
    c=f.Caster(Domain(1200));Near(c->GetLightSampler()->CachedPdfSelectLuminary(*area,Point3(0,0,0),Vector3(0,0,1)),1,"missed line and patch retain selectable source");
    rig.ptCoord.x=.0015;Near(painter->GetRadianceNM(rig,1200.1235),4,"missed spectral/spatial patch really emits");
    c->release();c=f.Caster(Domain(1200.1235));
    Near(c->GetLightSampler()->CachedPdfSelectLuminary(*area,Point3(0,0,0),Vector3(0,0,1)),1,"spatial patch missed independently of wavelength nodes retains support");
    c->release();painter->patch=false;c=f.Caster(Domain(1200));
    Near(c->GetLightSampler()->CachedPdfSelectLuminary(*area,Point3(0,0,0),Vector3(0,0,1)),1,"spectral line missed independently of surface nodes retains support");
    c->release();
    auto* bright=new SpectralPainter(8);auto* competitor=f.Area("bright",*bright);
    painter->patch=true;c=f.Caster(Domain(1200.1235));
    Near(c->GetLightSampler()->CachedPdfSelectLuminary(*area,Point3(0,0,0),Vector3(0,0,1)),.025,"missed patch retains actual mixture PMF beside bright competitor");
    FixedSamples forced;forced.first=0;forced.rest=.0015;
    auto* freshLuminaries=new LuminaryManager;freshLuminaries->AttachScene(f.scene);
    Check(c->GetLightSampler()->SampleLight(*f.scene,freshLuminaries->getLuminaries(),forced,sample) && sample.pLuminary==area && sample.pLuminary!=competitor,"forced root draw reaches missed emitter beside bright competitor");
    LightSampler::FillEmitterRecord(rig,sample.position,sample.normal,sample.ptCoord,sample.ptObjIntersec,sample.pLuminary);
    Near(area->GetMaterial()->GetEmitter()->emittedRadianceNM(rig,sample.direction,sample.normal,1200.1235),4/PI,"forced missed-patch root recovers real NM emission");
    c->release();freshLuminaries->release();bright->release();lm->release();painter->release();
}
void EnvironmentControls() {
    Fixture f;auto* painter=new SpectralPainter;auto* map=new WorldMap(*painter);map->patch=true;
    f.scene->SetGlobalRadianceMap(map);auto* c=f.Caster(Domain(1200));
    const auto* es=c->GetLightSampler()->GetEnvironmentSampler();Check(es&&es->IsValid(),"spectral patch missed by grid still has environment proposal");
    Check(!es->SpectralPower().positive,"fixture intentionally misses map patch in quadrature");
    Near(es->Pdf(Vector3(1,0,0)),1/(4*PI),"missed patch gets world sphere density");Samples random;
    double sphereIntegral=0,mx=0,my=0,mz=0,mzz=0;unsigned int cap=0;
    for(unsigned int i=0;i<10000;++i){Vector3 dir;double pdf;const double xiU=random.Get1D();const double xiV=random.Get1D();es->Sample(xiU,xiV,dir,pdf);Near(pdf,es->Pdf(dir),"environment sample/query agreement");sphereIntegral+=pdf*4*PI;mx+=dir.x;my+=dir.y;mz+=dir.z;mzz+=dir.z*dir.z;if(dir.z>.5)++cap;}
    Near(mx/10000,0,"world-sphere sampled x moment",.025);Near(my/10000,0,"world-sphere sampled y moment",.025);Near(mz/10000,0,"world-sphere sampled z moment",.025);
    Near(mzz/10000,1.0/3,"world-sphere sampled quadratic moment",.02);Near(double(cap)/10000,.25,"world-sphere cap probability",.02);
    Vector3 pole;double polePdf;es->Sample(0,0,pole,polePdf);Near(pole.z,1,"uniform sphere north endpoint");
    es->Sample(.5,.25,pole,polePdf);Near(pole.y,1,"uniform sphere world azimuth mapping");
    es->Sample(1-1.0/4294967296.0,.5,pole,polePdf);Check(pole.z<-.999999,"uniform sphere last Sobol endpoint reaches south cap");
    Near(sphereIntegral/10000,1,"sphere PDF integrates to unity");
    Near(map->GetRadianceNM(Ray(Point3(0,0,0),Vector3(1,0,0)),nullRasterizerState,1200),21,"actual map scale retained");
    // Three distinct PDF families: finite NEE, independent environment NEE,
    // and source-root class selection. A missed environment remains a class.
    c->release();auto* area=f.Area("area",*painter);c=f.Caster(Domain(1200));
    const auto* lights=c->GetLightSampler();es=lights->GetEnvironmentSampler();
    Near(lights->EnvSelectProbability(),.025,"missed environment class retains uniform fallback");
    Near(lights->CachedPdfSelectLuminary(*area,Point3(0,0,0),Vector3(0,0,1)),1,"finite PT NEE excludes environment root class share");
    auto* lm=new LuminaryManager;lm->AttachScene(f.scene);
    Near(lights->PdfSelectLuminary(*f.scene,lm->getLuminaries(),*area,Point3(0,0,0),Vector3(0,0,1)),.975,"root finite PMF includes complementary environment class share");
    Near(es->Pdf(Vector3(1,0,0)),1/(4*PI),"PT environment NEE excludes root class share");
    LightSample root;unsigned int environmentRoots=0;
    for(unsigned int i=0;i<5000;++i) {
        Check(lights->SampleLight(*f.scene,lm->getLuminaries(),random,root),"mixed env/area root selection");
        if(root.pEnvLight) { ++environmentRoots;Near(root.pdfSelect,.025,"returned environment root selection PMF"); }
        else Near(root.pdfSelect,.975,"returned area root selection PMF");
    }
    Check(environmentRoots>50 && environmentRoots<200,"world environment root remains reachable");lm->release();
    const unsigned int before=map->queries;map->patch=false;map->time=2;map->SetScale(5);
    map->SetTransformation(Matrix4Ops::ZRotation(PI));
    c->RefreshLightSamplers();es=c->GetLightSampler()->GetEnvironmentSampler();Check(map->queries>before,"time refresh rebuilds actual NM map estimate");
    Near(std::exp(es->SpectralPower().logarithm),20*4*PI,"NM map time/scale integral retained");
    Near(map->GetRadianceNM(Ray(Point3(0,0,0),Vector3(1,0,0)),nullRasterizerState,1200),10,"actual map orientation remains authoritative");
    c->SetRadianceScale(7);bool scaleRejected=false;
    try {c->RefreshLightSamplers();} catch(const std::invalid_argument&) {scaleRejected=true;}
    Check(scaleRejected && !c->GetLightSampler(),"caster-only scale override is refused instead of silently ignored in spectral mode");
    map->SetScale(7);c->RefreshLightSamplers();
    Near(std::exp(c->GetLightSampler()->GetEnvironmentSampler()->SpectralPower().logarithm),28*4*PI,"matching map and caster scale restores spectral preparation");
    map->SetScale(0);scaleRejected=false;
    try {c->RefreshLightSamplers();} catch(const std::invalid_argument&) {scaleRejected=true;}
    Check(scaleRejected && !c->GetLightSampler(),"zero map cannot be reconstructed from a nonzero caster-only override");
    c->SetRadianceScale(-1);c->RefreshLightSamplers();
    Check(c->GetLightSampler()->GetEnvironmentSampler()->IsValid() && !c->GetLightSampler()->GetEnvironmentSampler()->SpectralPower().positive,"cleared override restores full-support black environment");
    c->release();map->release();painter->release();
}
void FailureAndRootBoundaryControls() {
    Fixture f;f.Point("point",1100,1300,1);auto* painter=new SpectralPainter;auto* area=f.Area("area",*painter);auto* map=new WorldMap(*painter);
    f.scene->SetGlobalRadianceMap(map);auto domain=Domain(1200);auto* c=f.Caster(domain);
    for(const auto fault:{WorldMap::Fault::Negative,WorldMap::Fault::Nonfinite}) {
        map->fault=fault;bool failed=false;try {c->RefreshLightSamplers();} catch(const std::invalid_argument&) {failed=true;}
        Check(failed && !c->GetLightSampler(),"failed environment preparation invalidates caster sampler coherently");
        Check(c->GetSpectralSourceDomain()==domain.get(),"failed preparation retains requested domain for retry");
        Check(map->refcount()==2 && painter->refcount()==3,"failed map build releases all temporary sampler refs");
    }
    map->fault=WorldMap::Fault::None;c->RefreshLightSamplers();Check(c->GetLightSampler()&&c->GetLightSampler()->IsPrepared(),"environment retry publishes complete prepared sampler");
    painter->amplitude=-1;bool failed=false;try {c->RefreshLightSamplers();} catch(const std::invalid_argument&) {failed=true;}
    Check(failed&&!c->GetLightSampler(),"finite surface failure invalidates caster before stale alias can be queried");
    painter->amplitude=4;c->RefreshLightSamplers();Check(c->GetLightSampler()&&c->GetLightSampler()->IsPrepared(),"finite-source retry recovers fully prepared context");
    auto* lm=new LuminaryManager;lm->AttachScene(f.scene);auto* standalone=new LightSampler;standalone->SetSpectralSourceDomain(domain);standalone->Prepare(*f.scene,lm->getLuminaries());
    painter->amplitude=-1;failed=false;try {standalone->Prepare(*f.scene,lm->getLuminaries());} catch(const std::invalid_argument&) {failed=true;}
    Check(failed&&!standalone->IsPrepared(),"direct sampler failure clears prepared-scene state");
    Samples random;LightSample sample;Check(!standalone->SampleLight(*f.scene,lm->getLuminaries(),random,sample),"failed sampler cannot sample stale alias or environment");
    Near(standalone->CachedPdfSelectLuminary(*area,Point3(0,0,0),Vector3(0,0,1)),0,"failed sampler hit PDF is zero without stale indices");
    painter->amplitude=4;standalone->Prepare(*f.scene,lm->getLuminaries());Check(standalone->IsPrepared(),"standalone sampler retry succeeds");standalone->release();
    f.lights->RemoveItem("point");
    const auto edge=SpectralSourceDomain::Create({{1200,1}},2*SpectralSourceDomain::MinimumSourceProbability());
    // Finite estimate misses a live narrow line; dominant environment must not
    // round its complementary finite root class to zero.
    painter->lo=1200.123;painter->hi=1200.124;c->SetSpectralSourceDomain(edge);
    Check(c->GetLightSampler()->EnvSelectProbability()<1,"dominant environment leaves finite root support");
    FixedSamples finiteDraw;finiteDraw.first=1-1.0/4294967296.0;
    Check(c->GetLightSampler()->SampleLight(*f.scene,lm->getLuminaries(),finiteDraw,sample)&&sample.pLuminary==area&&sample.pdfSelect>0,"last Sobol cell reaches finite root under environment dominance");
    painter->lo=1100;painter->hi=1300;map->patch=true;c->RefreshLightSamplers();
    FixedSamples envDraw;envDraw.first=0;
    Check(c->GetLightSampler()->SampleLight(*f.scene,lm->getLuminaries(),envDraw,sample)&&sample.pEnvLight==map&&sample.pdfSelect>0,"first Sobol cell reaches environment root under finite dominance");
    c->release();lm->release();map->release();painter->release();
}
void RootConditionalGridControl() {
    Fixture f;auto* bright=f.Point("bright",1100,1300,1);auto* missed=f.Point("missed",1200.123,1200.124,4);f.Point("missed2",1200.123,1200.124,4);
    IGeometry* geometry=nullptr;IObjectPriv* bounds=nullptr;RISE_API_CreateSphereGeometry(&geometry,1);RISE_API_CreateObject(&bounds,geometry);
    bounds->FinalizeTransformations();f.objects->AddItem(bounds,"bounds");bounds->release();geometry->release();
    auto* painter=new SpectralPainter;auto* map=new WorldMap(*painter);map->time=1e200;f.scene->SetGlobalRadianceMap(map);
    const double alpha=4*SpectralSourceDomain::MinimumSourceProbability();auto* c=f.Caster(SpectralSourceDomain::Create({{1200,1}},alpha));
    // A class roll in the last Sobol cell and a separate conditional roll
    // just inside alias bin 1. The old remapping produced u_alias=.75,
    // which always selected the bright alias instead of this missed light.
    const double h=1.0/4294967296.0;
    PairSamples forced(1-h,1431655766.0*h);LuminaryManager::LuminariesList empty;LightSample root;
    Check(c->GetLightSampler()->SampleLight(*f.scene,empty,forced,root) && root.pLight==missed && root.pLight!=bright,
        "independent conditional Sobol draw reaches missed source under tiny finite root class");
    Check(root.pdfSelect>0,"joint root PMF stays positive with independent class/conditional draws");
    c->release();map->release();painter->release();
}
void OneBounceEnvironmentOracle() {
    Fixture f;auto* painter=new SpectralPainter;auto* map=new WorldMap(*painter);
    f.scene->SetGlobalRadianceMap(map);auto* c=f.Caster(SpectralSourceDomain::Create({{1100,1},{1200,1},{1300,1}}));
    IMaterial* material=nullptr;RISE_API_CreateLambertianMaterial(&material,*painter);
    auto ri=Receiver();Samples random;double nee=0,combined=0,continuation=0;
    const unsigned int n=60000;
    for(unsigned int i=0;i<n;++i) {
        const double nm=1100+100*(i%3);
        // Actual NM NEE consumer; no BSDF partner for the NEE-only control.
        nee+=c->GetLightSampler()->EvaluateDirectLightingNM(ri,*material->GetBSDF(),nullptr,nm,*c,random,nullptr,nullptr,false,nullptr);
        combined+=c->GetLightSampler()->EvaluateDirectLightingNM(ri,*material->GetBSDF(),material,nm,*c,random,nullptr,nullptr,false,nullptr);
        const double u=random.Get1D(),phi=TWO_PI*random.Get1D(),z=sqrt(1-u),r=sqrt(u);
        const Vector3 direction(r*cos(phi),r*sin(phi),z);
        const double source=map->GetRadianceNM(Ray(ri.ptIntersection,direction),nullRasterizerState,nm);
        const double value=.8*source;
        continuation+=value;
        const double pb=z/PI,pe=c->GetLightSampler()->GetEnvironmentSampler()->Pdf(direction);
        combined+=value*(pb*pb)/(pb*pb+pe*pe);
    }
    // The x-varying term integrates to zero over the +z hemisphere.
    const double expected=.8*2*3;
    Near(nee/n,expected,"one-bounce NM NEE matches analytic Lambertian world map",.012);
    Near(continuation/n,expected,"independent cosine continuation matches analytic oracle",.005);
    Near(combined/n,expected,"NM environment NEE/escape-PDF MIS partition matches oracle",.008);
    c->release();material->release();map->release();painter->release();
}
}
int Run(){DomainControls();DeltaAndContextControls();UVAndMagnitudeControls();AreaControls();EnvironmentControls();FailureAndRootBoundaryControls();RootConditionalGridControl();OneBounceEnvironmentOracle();std::printf("SpectralSourceDomainTest: %d failures\n",failures);return failures?1:0;}

} // namespace Suite_SpectralSourceDomainTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SpectralOnlyEmitterTest") == 0) {
		++ran;
		std::printf("\n--- [SpectralOnlyEmitterTest] ---\n");
		const int rc = Suite_SpectralOnlyEmitterTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SpectralOnlyEmitterTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SpectralPainterScaleTest") == 0) {
		++ran;
		std::printf("\n--- [SpectralPainterScaleTest] ---\n");
		const int rc = Suite_SpectralPainterScaleTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SpectralPainterScaleTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SpectralSourceDomainTest") == 0) {
		++ran;
		std::printf("\n--- [SpectralSourceDomainTest] ---\n");
		const int rc = Suite_SpectralSourceDomainTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SpectralSourceDomainTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SpectralDomainSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
