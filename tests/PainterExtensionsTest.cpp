//////////////////////////////////////////////////////////////////////
//
//  PainterExtensionsTest.cpp - the scene-language additions made for
//    the Blender bridge's .RISEscene export (2026-11-28):
//
//    * PainterChannelScalarPainter's raw clamp + square
//      (RISE_API_CreateClampedPainterChannelScalarPainter and the
//      `scalar_painter` `painter` form's clamp_min / clamp_max /
//      nan_value / square), against the formula the bridge's removed
//      private ClampedRoughnessToAlphaScalarPainter computed:
//      (0.01 + 0.99 * clamp(R, 0, 1))^2, a non-finite R reading 0.5;
//    * the refusals: clamp/square on channel RGB or on a non-`painter`
//      form, a half-specified clamp, nan_value outside the clamp;
//    * `uv_transform_painter` == a directly built UVTransformPainter (offsets,
//      scales, rotation in degrees, clockwise image turn);
//    * UVTransformPainter transforms the texture footprint with the UV
//      (it used to forward it unchanged, so a scaled UV mip-filtered at
//      the untransformed level);
//    * `standard_object`'s Object Info params set the object's
//      ObjectInfoData, reset on an incremental re-apply that deletes
//      them, are not inherited by an instance, and read back in the
//      properties panel;
//    * DL-292: a P-reading `ior` through uv_transform / blend / mapping,
//      or from a native 3-D field painter, is refused (uniform controls
//      load).
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#include "CstRenderEquivalence.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/ILogPriv.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IObjectPriv.h"
#include "../src/Library/Interfaces/IPainterManager.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Interfaces/IScalarPainterManager.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Painters/Painter.h"
#include "../src/Library/Painters/PainterChannelScalarPainter.h"
#include "../src/Library/SceneEditor/ObjectIntrospection.h"
#include "../src/Library/Painters/UVTransformPainter.h"
#include "../src/Library/Utilities/Reference.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static void Check( const bool ok, const std::string& what )
{
	if( ok ) {
		++g_pass;
	} else {
		++g_fail;
		std::cout << "  FAIL  " << what << std::endl;
	}
}

//! Every log message, so a refusal check can assert WHY a scene was
//! refused (a typo'd fixture would otherwise pass as "refused").
class LogTap : public virtual ILogPrinter, public virtual Reference
{
public:
	void Print( const LogEvent& event ) override { messages.push_back( event.szMessage ); }
	void Flush() override {}
	std::vector<std::string> messages;
protected:
	~LogTap() override {}
};
static LogTap* g_log = nullptr;

static bool LoggedSince( const size_t mark, const std::string& needle )
{
	for( size_t i = mark; g_log && i < g_log->messages.size(); ++i ) {
		if( g_log->messages[i].find( needle ) != std::string::npos ) {
			return true;
		}
	}
	return false;
}

static size_t LogMark() { return g_log ? g_log->messages.size() : 0; }

static RayIntersectionGeometric Probe()
{
	return RayIntersectionGeometric( Ray(), nullRasterizerState );
}

//! A painter whose red channel is a settable value and which records the
//! uv and footprint it was sampled with.
class ProbePainter : public Painter
{
public:
	Scalar red = 0;
	unsigned int pathDependence = 0;
	mutable Point2 lastUV;
	mutable TextureFootprint lastFootprint;

	RISEPel GetColor( const RayIntersectionGeometric& ri ) const
	{
		lastUV = ri.ptCoord;
		lastFootprint = ri.txFootprint;
		return RISEPel( red, 0.0, 0.0 );
	}
	Scalar GetColorNM( const RayIntersectionGeometric& ri, const Scalar ) const { return GetColor( ri )[0]; }
	IKeyframeParameter* KeyframeFromParameters( const String&, const String& ) { return 0; }
	void SetIntermediateValue( const IKeyframeParameter& ) {}
	void RegenerateData() {}
	unsigned int GetPathDependence() const { return pathDependence; }
	// Every entry point records what it was sampled with.
	Scalar GetRadianceNM( const RayIntersectionGeometric& ri, const Scalar ) const { return GetColor( ri )[0]; }
	RISEPel GetRadianceColor( const RayIntersectionGeometric& ri ) const { return GetColor( ri ); }
	SpectralPacket GetSpectrum( const RayIntersectionGeometric& ri ) const { GetColor( ri ); return SpectralPacket(); }
	Scalar GetAlpha( const RayIntersectionGeometric& ri ) const { return GetColor( ri )[0]; }
};

static IJobPriv* LoadScene( const std::string& body, const char* tag )
{
	char path[1024];
	std::snprintf( path, sizeof( path ), "%s/painter_extensions_%s_%d.RISEscene",
		RISE::TestSupport::ScratchBaseDir().c_str(), tag, (int)getpid() );
	{
		std::ofstream ofs( path );
		ofs << "RISE ASCII SCENE 7\n\n" << body;
	}
	IJobPriv* job = nullptr;
	if( !RISE_CreateJobPriv( &job ) || !job ) {
		std::remove( path );
		return nullptr;
	}
	const bool ok = job->LoadAsciiSceneViaCst( path );
	std::remove( path );
	if( !ok ) {
		safe_release( job );
		return nullptr;
	}
	return job;
}

static double Expected( const double r )
{
	const double c = std::isfinite( r ) ? std::max( 0.0, std::min( 1.0, r ) ) : 0.5;
	const double a = 0.01 + 0.99 * c;
	return a * a;
}

static void TestClampSquareMatchesTheRemovedBridgeClass()
{
	ProbePainter* source = new ProbePainter();
	IScalarPainter* alpha = 0;
	Check( RISE_API_CreateClampedPainterChannelScalarPainter( &alpha, *source, 0, 0.99, 0.01, true, 0.0, 1.0, 0.5, true ) && alpha,
		"clamped squared channel painter is created" );
	const double probes[] = { -1.0, 0.0, 0.25, 0.5, 0.999, 1.0, 7.0,
		std::numeric_limits<double>::quiet_NaN(),		// HYGIENE-OK: probes the NaN branch the painter must handle
		std::numeric_limits<double>::infinity() };		// HYGIENE-OK: probes the non-finite branch
	const RayIntersectionGeometric ri = Probe();
	for( const double r : probes ) {
		source->red = r;
		const double v = alpha->GetValuesAt( ri ).v[0];
		const double nm = alpha->GetValueAtNM( ri, 550.0 );
		// Two ulps: the two sides are separate translation units, and FMA
		// contraction under fast-math may round them differently.
		const double want = Expected( r );
		Check( std::fabs( v - want ) <= 2.0 * std::numeric_limits<double>::epsilon() * std::max( 1.0, std::fabs( want ) ),
			"value matches (0.01 + 0.99 clamp(r))^2 for r = " + std::to_string( r ) );
		Check( nm == v, "NM value matches the RGB value for r = " + std::to_string( r ) );
	}
	source->pathDependence = 0x4u;	// a non-zero flag, so the check is not kNone == kNone
	Check( alpha->GetPathDependence() == 0x4u, "path dependence is forwarded" );
	source->pathDependence = 0u;
	IScalarPainter* bad = 0;
	Check( !RISE_API_CreateClampedPainterChannelScalarPainter( &bad, *source, 0, 1, 0, true, 1.0, 0.0, 0.5, false ),
		"clamp_min > clamp_max is refused" );
	safe_release( alpha );
	source->release();
}

static void TestScalarPainterParserForms()
{
	const std::string base =
		"uniformcolor_painter\n{\n\tname\tsrc\n\tcolor\t1.7 0.2 0.3\n}\n";
	IJobPriv* job = LoadScene( base +
		"scalar_painter\n{\n\tname\talpha\n\tpainter\tsrc\n\tchannel\tR\n\tscale\t0.99\n\tbias\t0.01\n"
		"\tclamp_min\t0\n\tclamp_max\t1\n\tnan_value\t0.5\n\tsquare\tTRUE\n}\n"
		"scalar_painter\n{\n\tname\tsquared\n\tpainter\tsrc\n\tchannel\tG\n\tsquare\tTRUE\n}\n", "forms" );
	Check( job != nullptr, "clamp + square scalar_painter parses" );
	if( job ) {
		const RayIntersectionGeometric ri = Probe();
		IScalarPainter* alpha = job->GetScalarPainters()->GetItem( "alpha" );
		Check( alpha && std::fabs( alpha->GetValuesAt( ri ).v[0] - 1.0 ) < 1e-12, "R = 1.7 clamps to 1, giving alpha 1" );
		IScalarPainter* sq = job->GetScalarPainters()->GetItem( "squared" );
		Check( sq && std::fabs( sq->GetValuesAt( ri ).v[0] - 0.2 * 0.2 ) < 1e-7, "square without a clamp squares G" );
		safe_release( job );
	}

	struct Refusal { const char* tag; const char* body; const char* why; };
	const Refusal refusals[] = {
		{ "rgb_clamp", "scalar_painter\n{\n\tname\tx\n\tpainter\tsrc\n\tchannel\tRGB\n\tclamp_min\t0\n\tclamp_max\t1\n}\n", "not channel RGB" },
		{ "rgb_square", "scalar_painter\n{\n\tname\tx\n\tpainter\tsrc\n\tchannel\tRGB\n\tsquare\tTRUE\n}\n", "not channel RGB" },
		{ "half_clamp", "scalar_painter\n{\n\tname\tx\n\tpainter\tsrc\n\tclamp_min\t0\n}\n", "a clamp needs both clamp_min and clamp_max" },
		{ "nan_outside", "scalar_painter\n{\n\tname\tx\n\tpainter\tsrc\n\tclamp_min\t0\n\tclamp_max\t1\n\tnan_value\t2\n}\n", "needs clamp_min <= nan_value <= clamp_max" },
		{ "value_form", "scalar_painter\n{\n\tname\tx\n\tvalue\t0.5\n\tsquare\tTRUE\n}\n", "belong to the `painter` form" },
	};
	for( const Refusal& r : refusals ) {
		const size_t mark = LogMark();
		IJobPriv* refused = LoadScene( base + r.body, r.tag );
		Check( refused == nullptr && LoggedSince( mark, r.why ), std::string( "refused, for the right reason: " ) + r.tag );
		safe_release( refused );
	}
}

static void TestUVTransformChunkAndFootprint()
{
	// The chunk builds the same painter IJob::AddUVTransformPainter does.
	IJobPriv* job = LoadScene(
		"uniformcolor_painter\n{\n\tname\tsrc\n\tcolor\t0.5 0.5 0.5\n}\n"
		"uv_transform_painter\n{\n\tname\tuvt\n\tsource\tsrc\n\toffset_u\t0.25\n\toffset_v\t-0.5\n"
		"\trotation\t30\n\tscale_u\t2\n\tscale_v\t3\n}\n", "uvt" );
	Check( job != nullptr, "uv_transform_painter parses" );
	if( job ) {
		Check( job->GetPainters()->GetItem( "uvt" ) != 0, "uv_transform_painter registers its painter" );
		safe_release( job );
	}
	const size_t missingMark = LogMark();
	IJobPriv* missing = LoadScene( "uv_transform_painter\n{\n\tname\tuvt\n\tsource\tnope\n}\n", "uvt_missing" );
	Check( missing == nullptr && LoggedSince( missingMark, "nope" ), "uv_transform_painter with an unknown source is refused, naming it" );
	safe_release( missing );

	// The footprint follows the UV's linear map.
	ProbePainter* source = new ProbePainter();
	const double rot = 0.3, su = 2.0, sv = 3.0;
	UVTransformPainter* uvt = new UVTransformPainter( *source, 0.1, 0.2, rot, su, sv );
	const double c = std::cos( rot ), s = std::sin( rot );
	auto mapU = [&]( double du, double dv ) { return c * su * du + s * sv * dv; };
	auto mapV = [&]( double du, double dv ) { return -s * su * du + c * sv * dv; };
	// Every entry point of the wrapper (a reversion of any one would leave a
	// pipe mip-filtering at the untransformed level).
	struct Entry { const char* name; std::function<void( const RayIntersectionGeometric& )> call; };
	const Entry entries[] = {
		{ "GetColor", [&]( const RayIntersectionGeometric& r ) { uvt->GetColor( r ); } },
		{ "GetColorNM", [&]( const RayIntersectionGeometric& r ) { uvt->GetColorNM( r, 550.0 ); } },
		{ "GetRadianceNM", [&]( const RayIntersectionGeometric& r ) { uvt->GetRadianceNM( r, 550.0 ); } },
		{ "GetRadianceColor", [&]( const RayIntersectionGeometric& r ) { uvt->GetRadianceColor( r ); } },
		{ "GetSpectrum", [&]( const RayIntersectionGeometric& r ) { uvt->GetSpectrum( r ); } },
		{ "GetAlpha", [&]( const RayIntersectionGeometric& r ) { uvt->GetAlpha( r ); } },
	};
	for( const Entry& e : entries ) {
		RayIntersectionGeometric ri = Probe();
		ri.ptCoord = Point2( 0.4, 0.7 );
		ri.txFootprint.valid = true;
		ri.txFootprint.dudx = 0.01; ri.txFootprint.dvdx = 0.002;
		ri.txFootprint.dudy = -0.003; ri.txFootprint.dvdy = 0.02;
		source->lastFootprint = TextureFootprint();
		e.call( ri );
		const TextureFootprint& f = source->lastFootprint;
		const std::string tag = std::string( e.name ) + ": ";
		Check( f.valid, tag + "the footprint stays valid" );
		Check( std::fabs( f.dudx - mapU( 0.01, 0.002 ) ) < 1e-15 && std::fabs( f.dvdx - mapV( 0.01, 0.002 ) ) < 1e-15,
			tag + "d(uv)/dx is transformed by the UV's linear map" );
		Check( std::fabs( f.dudy - mapU( -0.003, 0.02 ) ) < 1e-15 && std::fabs( f.dvdy - mapV( -0.003, 0.02 ) ) < 1e-15,
			tag + "d(uv)/dy is transformed by the UV's linear map" );
		Check( std::fabs( source->lastUV.x - ( mapU( 0.4, 0.7 ) + 0.1 ) ) < 1e-12 &&
			std::fabs( source->lastUV.y - ( mapV( 0.4, 0.7 ) + 0.2 ) ) < 1e-12, tag + "the uv itself is unchanged in behaviour" );
	}
	uvt->release();
	source->release();
}

static void TestObjectInfo()
{
	IJobPriv* job = LoadScene(
		"uniformcolor_painter\n{\n\tname\tw\n\tcolor\t1 1 1\n}\n"
		"lambertian_material\n{\n\tname\tm\n\treflectance\tw\n}\n"
		"box_geometry\n{\n\tname\tg\n\twidth\t1\n\theight\t1\n\tdepth\t1\n}\n"
		"standard_object\n{\n\tname\to\n\tgeometry\tg\n\tmaterial\tm\n"
		"\tobject_color\t0.25 0.5 0.75 1\n\tobject_index\t3\n\tobject_random\t0.125\n\tparticle_random\t0.5\n}\n"
		"standard_object\n{\n\tname\tplain\n\tgeometry\tg\n\tmaterial\tm\n}\n", "objinfo" );
	Check( job != nullptr, "standard_object with Object Info parses" );
	if( !job ) {
		return;
	}
	const IObjectPriv* o = job->GetObjects()->GetItem( "o" );
	const ObjectInfoData* info = o ? o->GetObjectInfo() : 0;
	Check( info && info->color[0] == 0.25f && info->color[1] == 0.5f && info->color[2] == 0.75f && info->alpha == 1.0f,
		"object_color sets colour and alpha" );
	Check( info && info->objectIndex == 3.0f && info->random == 0.125f && info->particleRandom == 0.5f,
		"object_index / object_random / particle_random are set" );
	const IObjectPriv* plain = job->GetObjects()->GetItem( "plain" );
	const ObjectInfoData* none = plain ? plain->GetObjectInfo() : 0;
	Check( !none || ( none->color[0] == 0.0f && none->color[1] == 0.0f && none->color[2] == 0.0f && none->alpha == 0.0f &&
		none->objectIndex == 0.0f && none->random == 0.0f && none->particleRandom == 0.0f ),
		"an object without Object Info keeps the all-zero default (every field)" );
	safe_release( job );
}

//! DL-292: an `ior` reached through a colour wrapper over a P-reading
//! painter, or driven by a native 3-D field painter, is refused like a
//! bare P-reading expression; the same wrappers over a uniform load.
static void TestWorldPositionIorThroughWrappers()
{
	const std::string base =
		"uniformcolor_painter\n{\n\tname\tone\n\tcolor\t1.5 1.5 1.5\n}\n"
		"expression_painter\n{\n\tname\tpx\n\texpr\tvec3(1.5 + 0.1 * P.x, 1.5, 1.5)\n}\n";
	auto scene = []( const std::string& wrapper ) {
		return wrapper +
			"scalar_painter\n{\n\tname\tn\n\tpainter\tw\n\tchannel\tR\n}\n"
			"dielectric_material\n{\n\tname\tglass\n\ttau\t1\n\tior\tn\n}\n";
	};
	struct Row { const char* tag; std::string wrapper; bool refused; };
	const Row rows[] = {
		{ "uvt_p",    "uv_transform_painter\n{\n\tname\tw\n\tsource\tpx\n\tscale_u\t2\n}\n", true },
		{ "uvt_1",    "uv_transform_painter\n{\n\tname\tw\n\tsource\tone\n\tscale_u\t2\n}\n", false },
		{ "blend_p",  "blend_painter\n{\n\tname\tw\n\tcolora\tone\n\tcolorb\tone\n\tmask\tpx\n}\n", true },
		{ "blend_1",  "blend_painter\n{\n\tname\tw\n\tcolora\tone\n\tcolorb\tone\n\tmask\tone\n}\n", false },
		{ "map_uv_p", "mapping_painter\n{\n\tname\tw\n\tsource\tpx\n\tprojection\tuv\n}\n", true },
		{ "map_uv_1", "mapping_painter\n{\n\tname\tw\n\tsource\tone\n\tprojection\tuv\n}\n", false },
		{ "map_world","mapping_painter\n{\n\tname\tw\n\tsource\tone\n\tprojection\tworld\n}\n", true },
		{ "perlin3d", "perlin3d_painter\n{\n\tname\tw\n\tcolora\tone\n\tcolorb\tone\n}\n", true },
		{ "worley3d", "worley3d_painter\n{\n\tname\tw\n\tcolora\tone\n\tcolorb\tone\n}\n", true },
	};
	for( const Row& r : rows ) {
		const size_t mark = LogMark();
		IJobPriv* job = LoadScene( base + scene( r.wrapper ), r.tag );
		if( r.refused ) {
			Check( job == nullptr && LoggedSince( mark, "reads the world position P" ),
				std::string( r.tag ) + ": a P-reading ior through it is refused (DL-292 diagnostic)" );
		} else {
			Check( job != nullptr, std::string( r.tag ) + ": the uniform control loads" );
		}
		safe_release( job );
		// The wrapper chunk itself parses: it is the ior use that is refused.
		IJobPriv* plain = LoadScene( base + r.wrapper + "lambertian_material\n{\n\tname\tm\n\treflectance\tw\n}\n",
			( std::string( r.tag ) + "_plain" ).c_str() );
		Check( plain != nullptr, std::string( r.tag ) + ": the painter chunk loads outside an ior" );
		safe_release( plain );
	}

	// The other refractive materials: perfectrefractor_material refuses the
	// same way; rough_dielectric_material refuses ANY world-position ior --
	// even the single-scalar expression of P the dielectric accepts.
	struct Material { const char* tag; std::string chunk; const char* why; };
	const std::string perlin = "perlin3d_painter\n{\n\tname\tw\n\tcolora\tone\n\tcolorb\tone\n}\n"
		"scalar_painter\n{\n\tname\tn\n\tpainter\tw\n\tchannel\tR\n}\n";
	const std::string pfield = "scalar_painter\n{\n\tname\tn\n\texpression\t1.5 + 0.01 * P.x\n}\n";
	const Material others[] = {
		{ "refractor_perlin", perlin + "perfectrefractor_material\n{\n\tname\tg\n\trefractance\tone\n\tior\tn\n}\n", "reads the world position P" },
		{ "rough_perlin", perlin + "rough_dielectric_material\n{\n\tname\tg\n\tior\tn\n\talphax\t0.1\n\talphay\t0.1\n}\n", "world-position IOR fields are not supported" },
		{ "rough_pfield", pfield + "rough_dielectric_material\n{\n\tname\tg\n\tior\tn\n\talphax\t0.1\n\talphay\t0.1\n}\n", "world-position IOR fields are not supported" },
	};
	for( const Material& m : others ) {
		const size_t mark = LogMark();
		IJobPriv* job = LoadScene( base + m.chunk, m.tag );
		Check( job == nullptr && LoggedSince( mark, m.why ), std::string( m.tag ) + ": refused, for the right reason" );
		safe_release( job );
	}
	{
		// ...while the dielectric accepts the P-field (the DL-09 graded index).
		IJobPriv* graded = LoadScene( base + pfield + "dielectric_material\n{\n\tname\tg\n\ttau\t1\n\tior\tn\n}\n", "dielectric_pfield" );
		Check( graded != nullptr, "dielectric_material accepts a scalar expression of P as its ior (graded index)" );
		safe_release( graded );
	}
}

//! The clamp without a square, and nan_value's default (clamp_min).
static void TestClampOnlyAndNanDefault()
{
	ProbePainter* source = new ProbePainter();
	IScalarPainter* clamped = 0;
	Check( RISE_API_CreateClampedPainterChannelScalarPainter( &clamped, *source, 0, 1.0, 0.0, true, 0.2, 0.8, 0.2, false ) && clamped,
		"clamp-only channel painter is created" );
	if( clamped ) {
		const RayIntersectionGeometric ri = Probe();
		const double probes[][2] = { { -3.0, 0.2 }, { 0.5, 0.5 }, { 9.0, 0.8 } };
		for( const auto& p : probes ) {
			source->red = p[0];
			Check( clamped->GetValuesAt( ri ).v[0] == p[1], "clamp-only reads clamp(r) unsquared for r = " + std::to_string( p[0] ) );
		}
		source->red = std::numeric_limits<double>::quiet_NaN();	// HYGIENE-OK: probes the non-finite branch
		Check( clamped->GetValuesAt( ri ).v[0] == 0.2, "clamp-only maps a NaN sample to its nan_value" );
		safe_release( clamped );
	}
	source->release();

	IJobPriv* job = LoadScene(
		"uniformcolor_painter\n{\n\tname\tsrc\n\tcolor\t1.7 0.2 0.3\n}\n"
		"scalar_painter\n{\n\tname\tc\n\tpainter\tsrc\n\tchannel\tR\n\tclamp_min\t0.25\n\tclamp_max\t0.75\n}\n", "clamp_only" );
	Check( job != nullptr, "clamp-only scalar_painter parses" );
	if( job ) {
		const IScalarPainter* c = job->GetScalarPainters()->GetItem( "c" );
		const PainterChannelScalarPainter* pc = dynamic_cast<const PainterChannelScalarPainter*>( c );
		Check( pc && pc->IsClamped() && !pc->IsSquared() && pc->GetClampMin() == 0.25 && pc->GetClampMax() == 0.75,
			"the parsed painter clamps to [0.25, 0.75] without squaring" );
		Check( pc && pc->GetNanValue() == 0.25, "nan_value defaults to clamp_min" );
		Check( c && c->GetValuesAt( Probe() ).v[0] == 0.75, "R = 1.7 clamps to clamp_max" );
		safe_release( job );
	}
}

//! The chunk's parameters map onto UVTransformPainter's: offsets, scales,
//! and the rotation in degrees.
static void TestUVTransformChunkMapping()
{
	IJobPriv* job = LoadScene(
		"expression_painter\n{\n\tname\tsrc\n\texpr\tvec3(u, v, 0.25)\n}\n"
		"uv_transform_painter\n{\n\tname\tuvt\n\tsource\tsrc\n\toffset_u\t0.25\n\toffset_v\t-0.5\n"
		"\trotation\t30\n\tscale_u\t2\n\tscale_v\t3\n}\n", "uvt_map" );
	Check( job != nullptr, "uv_transform_painter over an expression parses" );
	if( !job ) {
		return;
	}
	const IPainter* src = job->GetPainters()->GetItem( "src" );
	const IPainter* parsed = job->GetPainters()->GetItem( "uvt" );
	if( src && parsed ) {
		UVTransformPainter* direct = new UVTransformPainter( *src, 0.25, -0.5, 30.0 * DEG_TO_RAD, 2.0, 3.0 );
		const Point2 uvs[] = { Point2( 0.1, 0.2 ), Point2( 0.7, 0.3 ), Point2( -0.4, 0.9 ) };
		for( const Point2& uv : uvs ) {
			RayIntersectionGeometric ri = Probe();
			ri.ptCoord = uv;
			const RISEPel a = parsed->GetColor( ri ), b = direct->GetColor( ri );
			Check( std::fabs( a[0] - b[0] ) < 1e-12 && std::fabs( a[1] - b[1] ) < 1e-12,
				"the parsed painter samples where AddUVTransformPainter( 0.25, -0.5, 30 deg, 2, 3 ) does" );
		}
		RayIntersectionGeometric ri = Probe();
		ri.ptCoord = Point2( 1.0, 0.0 );
		const RISEPel a = parsed->GetColor( ri );
		const double c = std::cos( 30.0 * DEG_TO_RAD ), s = std::sin( 30.0 * DEG_TO_RAD );
		Check( std::fabs( a[0] - ( 2.0 * c + 0.25 ) ) < 1e-12 && std::fabs( a[1] - ( -2.0 * s - 0.5 ) ) < 1e-12,
			"u' = cos(r) su u + ..., v' = -sin(r) su u + ... (KHR_texture_transform's matrix; clockwise in glTF's v-down UV frame)" );
		direct->release();
	} else {
		Check( false, "uv_transform_painter registers its painter" );
	}
	safe_release( job );
}

//! Object Info: an incremental re-apply that deletes the params resets the
//! object; an instance does not inherit its source's Object Info; the
//! properties panel reads the live values.
static void TestObjectInfoIncrementalInstanceAndPanel()
{
	const std::string s =
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname w\ncolor 1 1 1\n}\n"
		"lambertian_material\n{\nname m\nreflectance w\n}\n"
		"sphere_geometry\n{\nname g\nradius 1\n}\n"
		"standard_object\n{\nname o\ngeometry g\nmaterial m\nobject_color 0.25 0.5 0.75 1\nobject_index 3\nobject_random 0.125\nparticle_random 0.5\n}\n";
	{
		// (A document with an instance always derives in full.)
		Cst::Document di0 = Cst::ParseToCst( s + "standard_object\n{\nname inst\nsource o\nposition 3 0 0\n}\n" );
		Job* ji = new Job();
		std::vector<std::string> d;
		Cst::DeriveToJob( di0, *ji, &d );
		const IObjectPriv* src = ji->GetObjects()->GetItem( "o" );
		const IObjectPriv* inst = ji->GetObjects()->GetItem( "inst" );
		Check( src && src->GetObjectInfo() && src->GetObjectInfo()->objectIndex == 3.0f, "(setup) the instance's source has its Object Info" );
		const ObjectInfoData* ii = inst ? inst->GetObjectInfo() : 0;
		Check( inst && ( !ii || ( ii->objectIndex == 0.0f && ii->random == 0.0f && ii->particleRandom == 0.0f &&
			ii->color[0] == 0.0f && ii->color[1] == 0.0f && ii->color[2] == 0.0f && ii->alpha == 0.0f ) ),
			"an instance does not inherit its source's Object Info" );
		ji->release();
	}
	Cst::Document d0 = Cst::ParseToCst( s );
	Job* j = new Job();
	std::vector<std::string> diags;
	Cst::DeriveToJob( d0, *j, &diags );
	const IObjectPriv* o = j->GetObjects()->GetItem( "o" );
	Check( o && o->GetObjectInfo() && o->GetObjectInfo()->objectIndex == 3.0f, "(setup) o has its Object Info" );

	if( o ) {
		const std::vector<CameraProperty> rows = ObjectIntrospection::Inspect( String( "o" ), *o, 0, 0, j );
		String color, index;
		for( const CameraProperty& r : rows ) {
			if( r.name == String( "object_color" ) ) color = r.value;
			if( r.name == String( "object_index" ) ) index = r.value;
		}
		double c[4] = { -1, -1, -1, -1 };
		Check( std::sscanf( color.c_str(), "%lf %lf %lf %lf", &c[0], &c[1], &c[2], &c[3] ) == 4 &&
			c[0] == 0.25 && c[1] == 0.5 && c[2] == 0.75 && c[3] == 1.0, "the panel reads the live object_color" );
		Check( std::atof( index.c_str() ) == 3.0, "the panel reads the live object_index" );
	}

	const Cst::NodeId oid = Cst::DocFindByName( d0, "standard_object/o" );
	Cst::Document d1 = d0;
	for( const char* p : { "object_color", "object_index", "object_random", "particle_random" } ) {
		d1 = Cst::DocRemoveParam( d1, oid, p );
	}
	std::vector<Cst::NodeId> closure = Cst::DocEditClosure( d1, oid );
	std::vector<std::string> di;
	const int applied = Cst::DeriveToJobIncremental( d1, *j, closure, &di );
	if( applied != int( closure.size() ) ) {
		std::cout << "  (incremental apply: " << applied << " of " << closure.size() << " applied)" << std::endl;
		for( const std::string& d : di ) std::cout << "    " << d << std::endl;
	}
	const IObjectPriv* after = j->GetObjects()->GetItem( "o" );
	const ObjectInfoData* ai = after ? after->GetObjectInfo() : 0;
	Check( after && ( !ai || ( ai->objectIndex == 0.0f && ai->random == 0.0f && ai->particleRandom == 0.0f && ai->color[0] == 0.0f ) ),
		"deleting the Object Info lines and re-applying incrementally resets the object" );
	Job* fresh = new Job();
	std::vector<std::string> df;
	Cst::DeriveToJob( d1, *fresh, &df );
	Check( risequiv::DumpJob( *j ) == risequiv::DumpJob( *fresh ), "the incremental result equals a fresh derive" );
	fresh->release();
	j->release();
}

int main()
{
	std::cout << "=== PainterExtensionsTest ===" << std::endl;
	g_log = new LogTap();
	GlobalLogPriv()->AddPrinter( g_log );	// AddPrinter holds its own reference
	TestClampSquareMatchesTheRemovedBridgeClass();
	TestScalarPainterParserForms();
	TestUVTransformChunkAndFootprint();
	TestObjectInfo();
	TestWorldPositionIorThroughWrappers();
	TestClampOnlyAndNanDefault();
	TestUVTransformChunkMapping();
	TestObjectInfoIncrementalInstanceAndPanel();
	std::cout << g_pass << " passed, " << g_fail << " failed." << std::endl;
	return g_fail == 0 ? 0 : 1;
}
