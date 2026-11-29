//////////////////////////////////////////////////////////////////////
//
//  AgentMaterialVerbsSuiteTest.cpp
//  Consolidated agent material authoring verb tests (add_fuzz, add_wear, add_wetness, make_fabric, vary_material).
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "../src/Library/Job.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentChatCodecs.h"
#include "../src/Library/Agent/AgentDiagnostic.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Interfaces/IRasterImageReader.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Utilities/MemoryBuffer.h"
#include "../src/Library/Utilities/Color/Color.h"
#include "../src/Library/Utilities/Reference.h"
#include "TestTempDir.h"
#include <filesystem>
#include <cctype>
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/IPainter.h"
#include "../src/Library/Interfaces/IPainterManager.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Interfaces/IScalarPainterManager.h"
#include "../src/Library/Intersection/RayIntersection.h"
#include "../src/Library/Materials/FabricPresets.h"
#include <chrono>
#include <thread>

// ============================================================================
//  Sub-suite: AgentAddFuzzTest (from AgentAddFuzzTest.cpp)
// ============================================================================
namespace Suite_AgentAddFuzzTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentAddFuzzTest.cpp - docs/CLOTH_FABRIC_DESIGN.md Phase 3
//    (2026-09-03): add_fuzz, the verb that grows a sparse
//    hair_geometry/hair_material fuzz shell over a fabric-like
//    material's own bound objects.
//
//  WHAT THIS VERB HAS TO GET RIGHT, and therefore what is measured
//  here.  Unlike make_fabric/add_wetness, this verb never REWRITES
//  anything -- it only ADDS a triad of new sibling chunks per bound
//  object.  The three ways that could silently fail:
//
//    (a) THE WRONG BASE.  hair_geometry's `base_geometry` must be the
//        TARGET OBJECT'S OWN geometry, not the fuzz object's own (there
//        is no such thing until this call mints it) -- case A asserts
//        this out of the document text.
//    (b) THE LOST DYE.  `color` on the minted hair_material must be
//        the EXACT string the fabric's own dye slot carries -- a chunk
//        name or an inline literal, copied verbatim, never re-resolved
//        into a different representation.  Case D covers the three
//        source shapes (fabric_material sheen_color, its base's
//        fallback, weave_material warp_color, a named plain diffuse).
//    (c) THE HALF-APPLIED ADD.  A triad per bound object must be ONE
//        undo step and ONE head bump, and every refusal must leave the
//        document BYTE-IDENTICAL.  Cases E and G.
//
//  Cases:
//    A  MINT: a wool fabric_material (Oren-Nayar base, no sheen_color)
//       bound to ONE sphere mints exactly three chunks, wires them
//       correctly (base_geometry, color, parent), leaves the ORIGINAL
//       material and object byte-identical, re-derives with no
//       error/warning diagnostic, and renders.
//    B  MULTI-OBJECT: the same material bound to TWO objects mints TWO
//       full triads (six chunks), and reports mintedObjectCount == 2.
//    C  AMOUNT BANDS: light < medium < heavy strand counts, and the
//       default (no `amount` argument) is `medium`.
//    D  COLOUR DERIVATION across the four source shapes.
//    E  THE FOUR REFUSALS, each with the document BYTE-IDENTICAL after.
//    F  THE LIGHT-COUNT WARN: a scene with < 2 lights gets a WARNING in
//       the message; a scene with >= 2 lights does not.
//    G  ONE headVersion bump, ONE undo step through a live controller.
//    H  SELECTION + DETERMINISM: the bare call takes the most-bound
//       fabric/weave material, never a plain diffuse; two runs from the
//       same document are byte-identical.
//    I  WIRE SURFACE: declared in the shared chat-codec tool table,
//       advertised AND routable on MCP, refused under Read, refused
//       under Propose with the verb's OWN posture-specific message,
//       refused under External authority with staged-step guidance.
//    J  `amount`'s enum list matches AgentSession's published array.
//    K  A REAL RENDER proving strands exist: a rim-lit sphere against a
//       black background reads brighter with a fuzz shell than without
//       one, because the fringe extends INTO pixels the bare material's
//       exact silhouette can never reach.
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static std::string TempPath( const char* name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
	return dir + name;
}

static Job* LoadScene( const std::string& text, const std::string& path )
{
	{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
	Job* pJob = new Job();
	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		pJob->release();
		std::remove( path.c_str() );
		return nullptr;
	}
	return pJob;
}

//----------------------------------------------------------------------
// A NO-OP-render SceneEditController, so case G can drive the REAL
// Undo() the GUI's Cmd-Z drives -- AgentMakeFabricTest's own idiom.
//----------------------------------------------------------------------
class QuietController : public SceneEditController
{
public:
	explicit QuietController( IJobPriv& job )
	: SceneEditController( job, /*interactiveRasterizer*/0 ) {}
protected:
	void DoOneRenderPass() override {}
};

//! Split one chunk body into its `param value` lines -- AgentMakeFabricTest's
//! own whitespace-agnostic reader (the emitted text uses tabs; fixtures
//! below use spaces, and the CST round-trips both).
static bool LineTokens( const std::string& line, std::string& key, std::string& value )
{
	const std::size_t ks = line.find_first_not_of( "\t " );
	if( ks == std::string::npos ) return false;
	const std::size_t ke = line.find_first_of( "\t ", ks );
	if( ke == std::string::npos ) { key = line.substr( ks ); value.clear(); return true; }
	key = line.substr( ks, ke - ks );
	const std::size_t vs = line.find_first_not_of( "\t ", ke );
	if( vs == std::string::npos ) { value.clear(); return true; }
	std::size_t ve = line.find_last_not_of( "\t \r" );
	value = line.substr( vs, ve + 1 - vs );
	return true;
}

//! Every `param value` pair of the chunk of kind `kind` whose `name`
//! line reads `name`.
static std::vector<std::pair<std::string, std::string> > ChunkParams(
	const std::string& doc, const std::string& kind, const std::string& name )
{
	std::vector<std::pair<std::string, std::string> > out;
	std::size_t at = 0;
	for( ;; ) {
		at = doc.find( kind, at );
		if( at == std::string::npos ) return out;
		const bool lineStart = ( at == 0 || doc[at-1] == '\n' );
		const std::size_t close = doc.find( "\n}", at );
		if( close == std::string::npos ) return out;
		if( lineStart ) {
			std::vector<std::pair<std::string, std::string> > pairs;
			bool named = false;
			const std::string body = doc.substr( at, close + 1 - at );
			std::size_t ls = 0;
			while( ls < body.size() ) {
				const std::size_t le = body.find( '\n', ls );
				const std::string line = body.substr( ls, ( le == std::string::npos ? body.size() : le ) - ls );
				std::string k, v;
				if( LineTokens( line, k, v ) && k != kind && k != "{" && k != "}" && k[0] != '#' ) {
					if( k == "name" && v == name ) named = true;
					pairs.push_back( std::make_pair( k, v ) );
				}
				if( le == std::string::npos ) break;
				ls = le + 1;
			}
			if( named ) return pairs;
		}
		at += kind.size();
	}
}

static bool ChunkBinds( const std::string& doc, const std::string& kind,
                        const std::string& name, const std::string& param,
                        const std::string& value )
{
	const std::vector<std::pair<std::string, std::string> > ps = ChunkParams( doc, kind, name );
	for( std::size_t i = 0; i < ps.size(); ++i )
		if( ps[i].first == param && ps[i].second == value ) return true;
	return false;
}

static bool ChunkExists( const std::string& doc, const std::string& kind, const std::string& name )
{
	return !ChunkParams( doc, kind, name ).empty();
}

//! Does the chunk named `name` of kind `kind` carry `param` at all?
static bool ChunkHasParam( const std::string& doc, const std::string& kind,
                           const std::string& name, const std::string& param )
{
	const std::vector<std::pair<std::string, std::string> > ps = ChunkParams( doc, kind, name );
	for( std::size_t i = 0; i < ps.size(); ++i )
		if( ps[i].first == param ) return true;
	return false;
}

static bool ValidatesClean( const std::string& doc, std::string& firstOffender )
{
	// The severity-aware oracle (commit f2ef553a's rationale): ValidateText
	// legitimately appends Info-severity DESIGN_* advisories, so "clean"
	// means no diagnostic whose severity is other than Info.
	const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( doc );
	for( const Agent::AgentDiagnostic& d : diags ) {
		if( d.severity == Agent::AgentDiagnostic::Severity::Info ) continue;
		firstOffender = d.code + ": " + d.message;
		return false;
	}
	return true;
}

//----------------------------------------------------------------------
// Fixtures.
//----------------------------------------------------------------------
static std::string Preamble()
{
	return
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise FALSE\n\tmax_diffuse_bounce 0\n}\n\n"
		"film\n{\n\twidth 24\n\theight 24\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 2 9\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname dye\n\tcolor 0.42 0.28 0.14\n\tcolorspace Rec709RGB_Linear\n}\n\n"
		"uniformcolor_painter\n{\n\tname dye2\n\tcolor 0.85 0.80 0.70\n\tcolorspace Rec709RGB_Linear\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.4 0.5 0.9\n}\n\n";
}

//! Radius matches the Phase 3 evaluation's own calibration sphere
//! (0.15 units), so `medium` reproduces its baseline ~24000-strand
//! recipe rather than the many-hundred-thousand-strand count a
//! MakeFabricTest-style radius-0.7 sphere would scale up to (real
//! area scales with radius SQUARED) -- fast text-only chunk checks
//! don't care, but case A's real Render() does.
static std::string Sphere( const std::string& name, double radius = 0.15 )
{
	char buf[128];
	std::snprintf( buf, sizeof( buf ),
		"sphere_geometry\n{\n\tname %s\n\tradius %g\n}\n\n", name.c_str(), radius );
	return buf;
}

//! A curv-barren geometry hair_geometry's own base check refuses --
//! FuzzGeometryKindHostsHair_'s exact family.
static std::string Plane( const std::string& name )
{
	return "infiniteplane_geometry\n{\n\tname " + name + "\n\txtile 1.0\n\tytile 1.0\n}\n\n";
}

static std::string Obj( const std::string& name, const std::string& geo,
                        const std::string& mat, double x )
{
	char buf[64];
	std::snprintf( buf, sizeof( buf ), "%g", x );
	return "standard_object\n{\n\tname " + name + "\n\tgeometry " + geo + "\n\tmaterial " + mat +
	       "\n\tposition " + buf + " 0 0\n}\n\n";
}

//! A wool fabric_material -- Oren-Nayar base, NO `sheen_color` (so the
//! colour-fallback path is exercised by default), bound to `sph`/`o1`.
static std::string SceneWoolFabric()
{
	std::string s = Preamble();
	s += Sphere( "sph" );
	s += "orennayar_material\n{\n\tname wool_base\n\treflectance dye\n\troughness 0.6\n}\n\n";
	s += "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}\n\n";
	s += Obj( "o1", "sph", "wool_fab", 0 );
	return s;
}

//! The same wool fabric bound to TWO objects sharing one sphere geometry.
static std::string SceneWoolFabricTwoObjects()
{
	std::string s = Preamble();
	s += Sphere( "sph" );
	s += "orennayar_material\n{\n\tname wool_base\n\treflectance dye\n\troughness 0.6\n}\n\n";
	s += "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}\n\n";
	s += Obj( "o1", "sph", "wool_fab", -1.5 );
	s += Obj( "o2", "sph", "wool_fab",  1.5 );
	return s;
}

//======================================================================
static void TestMintThreeChunks()
{
	std::printf( "A: MINT -- a wool fabric_material bound to one object mints three chunks and wires them\n" );
	const std::string tmp = TempPath( "addfuzz_a.RISEscene" );
	Job* pJob = LoadScene( SceneWoolFabric(), tmp );
	Check( pJob != nullptr, "A: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();

	const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
	Check( r.ok && r.applied, std::string( "A: applied -- " ) + r.message );
	Check( r.status == "applied", "A: status is \"applied\"" );
	Check( r.material == "wool_fab", "A: it fuzzed `wool_fab`" );
	Check( r.materialKind == "fabric_material", "A: materialKind is the picked chunk's own kind" );
	Check( r.amount == "medium", "A: the default amount is `medium`" );
	Check( r.qualifyingMaterials == 1, "A: one material qualified" );
	Check( r.boundObjects == 1, "A: it reports the blast radius (1 bound object)" );
	Check( r.mintedObjectCount == 1, "A: one fuzz triad was minted" );
	Check( r.fuzzGeometry == "o1_fuzz",          "A: the geometry is `o1_fuzz`" );
	Check( r.fuzzMaterial == "o1_fuzz_material", "A: the material is `o1_fuzz_material`" );
	Check( r.fuzzObject   == "o1_fuzz_object",   "A: the object is `o1_fuzz_object`" );
	Check( r.strandCount > 0, "A: a positive strand count was realized" );

	const std::string doc = sess->ReadDocument();

	Check( ChunkExists( doc, "hair_geometry", "o1_fuzz" ), "A: the hair_geometry chunk exists" );
	Check( ChunkExists( doc, "hair_material", "o1_fuzz_material" ), "A: the hair_material chunk exists" );
	Check( ChunkExists( doc, "standard_object", "o1_fuzz_object" ), "A: the standard_object chunk exists" );

	Check( ChunkBinds( doc, "hair_geometry", "o1_fuzz", "base_geometry", "sph" ),
	       "A MONEY: base_geometry is `sph` -- the TARGET OBJECT'S OWN geometry, not something new" );
	Check( ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "count" ) &&
	       ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "length" ) &&
	       ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "width_root" ) &&
	       ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "width_tip" ) &&
	       ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "seed" ),
	       "A: every scaled field was written" );
	Check( ChunkBinds( doc, "hair_geometry", "o1_fuzz", "segments", "4" ) &&
	       ChunkBinds( doc, "hair_geometry", "o1_fuzz", "base_detail", "48" ) &&
	       ChunkBinds( doc, "hair_geometry", "o1_fuzz", "frizz", "0.35" ),
	       "A: segments/base_detail/frizz stay at the evaluation's own tuned constants" );
	Check( !ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "comb" ) &&
	       !ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "clump" ) &&
	       !ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "gravity" ) &&
	       !ChunkHasParam( doc, "hair_geometry", "o1_fuzz", "curl_radius" ),
	       "A: no comb/clump/gravity/curl was written -- the cheapest groom recipe" );

	// REVIEW P3R1 P2-4 (2026-09-03): an ABSENT `sheen_color` is NOT "go
	// read the base's own dye" -- it is the chunk's own documented default,
	// WHITE for every preset but velvet (`wool_fab` uses `wool`, so white).
	// `hair_material.color` resolves strictly by name, so that inline
	// white literal is minted into its own `uniformcolor_painter` first.
	Check( ChunkBinds( doc, "hair_material", "o1_fuzz_material", "color", "wool_fab_fuzz_dye" ),
	       "A MONEY: colour is `wool_fab`'s own EFFECTIVE sheen default (WHITE, since `wool` sets no "
	       "sheen_color of its own) -- NOT the base's `reflectance` -- minted into a named painter "
	       "because hair_material.color cannot resolve an inline literal directly" );
	Check( ChunkBinds( doc, "uniformcolor_painter", "wool_fab_fuzz_dye", "color", "1.0 1.0 1.0" ),
	       "A MONEY: the minted dye painter carries the white literal verbatim" );
	Check( ChunkBinds( doc, "hair_material", "o1_fuzz_material", "beta_m", "0.4" ) &&
	       ChunkBinds( doc, "hair_material", "o1_fuzz_material", "beta_n", "0.4" ),
	       "A: beta_m/beta_n are the evaluation's tuned Chiang-lobe roughness" );

	Check( ChunkBinds( doc, "standard_object", "o1_fuzz_object", "geometry", "o1_fuzz" ) &&
	       ChunkBinds( doc, "standard_object", "o1_fuzz_object", "material", "o1_fuzz_material" ) &&
	       ChunkBinds( doc, "standard_object", "o1_fuzz_object", "parent", "o1" ),
	       "A MONEY: the fuzz object binds the minted geometry+material and is `parent`-ed to `o1` with "
	       "no transform of its own, so it exactly tracks the target" );

	// -- The original chunks are byte-identical (contained verbatim).
	Check( doc.find( "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}" )
	           != std::string::npos,
	       "A MONEY: the original `wool_fab` chunk is BYTE-IDENTICAL -- this verb never edits the target" );
	Check( doc.find( "standard_object\n{\n\tname o1\n\tgeometry sph\n\tmaterial wool_fab\n\tposition 0 0 0\n}" )
	           != std::string::npos,
	       "A MONEY: the original `o1` object is BYTE-IDENTICAL -- its `material` is STILL `wool_fab`, "
	       "never rebound" );

	{
		std::string offender;
		Check( ValidatesClean( doc, offender ),
		       "A MONEY: the re-derived document carries NO error/warning diagnostic"
		       + ( offender.empty() ? std::string() : ( " [" + offender + "]" ) ) );
	}
	{
		Agent::AgentRenderParams rp;
		rp.width = 24; rp.height = 24; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "A: the fuzzed scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0, "A: ...and is non-black" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestMultiObject()
{
	std::printf( "B: MULTI-OBJECT -- one material bound to two objects mints two full triads\n" );
	const std::string tmp = TempPath( "addfuzz_b.RISEscene" );
	Job* pJob = LoadScene( SceneWoolFabricTwoObjects(), tmp );
	Check( pJob != nullptr, "B: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
	Check( r.ok && r.applied, std::string( "B: applied -- " ) + r.message );
	Check( r.boundObjects == 2, "B: two bound objects" );
	Check( r.mintedObjectCount == 2, "B MONEY: TWO fuzz triads were minted, one per bound object" );

	const std::string doc = sess->ReadDocument();
	Check( ChunkExists( doc, "hair_geometry", "o1_fuzz" ) && ChunkExists( doc, "hair_geometry", "o2_fuzz" ),
	       "B: both hair_geometry chunks exist" );
	Check( ChunkExists( doc, "hair_material", "o1_fuzz_material" ) &&
	       ChunkExists( doc, "hair_material", "o2_fuzz_material" ),
	       "B: both hair_material chunks exist" );
	Check( ChunkExists( doc, "standard_object", "o1_fuzz_object" ) &&
	       ChunkExists( doc, "standard_object", "o2_fuzz_object" ),
	       "B: both standard_object chunks exist" );
	Check( ChunkBinds( doc, "standard_object", "o1_fuzz_object", "parent", "o1" ) &&
	       ChunkBinds( doc, "standard_object", "o2_fuzz_object", "parent", "o2" ),
	       "B MONEY: each fuzz object is parented to ITS OWN target, not the other one" );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestAmountBands()
{
	std::printf( "C: AMOUNT BANDS -- light < medium < heavy, default is medium\n" );

	double counts[3];
	const char* const amounts[3] = { "light", "medium", "heavy" };
	for( int i = 0; i < 3; ++i ) {
		const std::string tmp = TempPath( ( std::string( "addfuzz_c_" ) + amounts[i] + ".RISEscene" ).c_str() );
		Job* pJob = LoadScene( SceneWoolFabric(), tmp );
		Check( pJob != nullptr, "C: fixture derives" );
		if( !pJob ) return;
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz( std::string(), amounts[i] );
		Check( r.ok && r.applied, std::string( "C: applied (" ) + amounts[i] + ") -- " + r.message );
		Check( r.amount == amounts[i], std::string( "C: amount echoes `" ) + amounts[i] + "`" );
		counts[i] = r.strandCount;
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
	}
	Check( counts[0] < counts[1] && counts[1] < counts[2],
	       "C MONEY: light < medium < heavy strand counts, strictly increasing" );

	// REVIEW P3R1 fix round (2026-09-03): now that density reads the
	// object's own REAL surface area (IObject::GetArea()) rather than an
	// equivalent-sphere estimate, `SceneWoolFabric()`'s sphere -- radius
	// EXACTLY the calibration baseline (0.15) -- gives an EXACT,
	// numerically predictable answer rather than merely an ordering: a
	// sphere's `GetArea()` is the analytic `4*pi*r^2` (SphereGeometry.cpp),
	// identical in form to the baseline's own calibration arithmetic, so
	// `medium` must be exactly 24000 (the evaluation's own tuned count),
	// `light` exactly 12000 (the documented 0.5x multiplier), and `heavy`
	// exactly 48000 (the documented 2.0x multiplier) -- not merely "some
	// smaller/larger number".
	Check( (int)counts[0] == 12000, "C MONEY: `light` is EXACTLY 12000 (24000 * the documented 0.5x)" );
	Check( (int)counts[1] == 24000, "C MONEY: `medium` is EXACTLY 24000 (the evaluation's own tuned count)" );
	Check( (int)counts[2] == 48000, "C MONEY: `heavy` is EXACTLY 48000 (24000 * the documented 2.0x)" );

	// Default (no argument) matches `medium` exactly.
	{
		const std::string tmp = TempPath( "addfuzz_c_default.RISEscene" );
		Job* pJob = LoadScene( SceneWoolFabric(), tmp );
		Check( pJob != nullptr, "C: default fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( r.ok && r.applied, std::string( "C: default applied -- " ) + r.message );
			Check( r.strandCount == static_cast<int>( counts[1] ),
			       "C MONEY: omitting `amount` reproduces EXACTLY `medium`'s strand count" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

//======================================================================
static void TestColourDerivation()
{
	std::printf( "D: COLOUR DERIVATION -- fabric sheen_color, preset default (white/velvet), weave warp_color, named diffuse\n" );

	// D1: fabric_material WITH an explicit sheen_color -- it wins over
	// the base's own reflectance.
	{
		std::string s = Preamble();
		s += Sphere( "sph" );
		s += "orennayar_material\n{\n\tname base1\n\treflectance dye\n\troughness 0.6\n}\n\n";
		s += "fabric_material\n{\n\tname fab1\n\tfabric wool\n\tbase base1\n\tsheen_color dye2\n}\n\n";
		s += Obj( "o1", "sph", "fab1", 0 );
		const std::string tmp = TempPath( "addfuzz_d1.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "D1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( r.ok && r.applied, std::string( "D1: applied -- " ) + r.message );
			const std::string doc = sess->ReadDocument();
			Check( ChunkBinds( doc, "hair_material", "o1_fuzz_material", "color", "dye2" ),
			       "D1 MONEY: `sheen_color` (`dye2`) wins over the base's own `reflectance` (`dye`)" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// D4 (REVIEW P3R1 P2-4, 2026-09-03): fabric_material with NO
	// `sheen_color` -- the chunk's own documented default is the PRESET's
	// colour where the preset sets one (velvet only) and otherwise WHITE,
	// NEVER the base's own reflectance.  `wool` sets none, so Test A's own
	// fixture already covers the white branch; this covers the velvet
	// branch, the one preset with its own dark-grey default (0.30 0.30
	// 0.30 per FabricPresetTable).
	{
		std::string s = Preamble();
		s += Sphere( "sph" );
		s += "lambertian_material\n{\n\tname velvet_base\n\treflectance dye\n}\n\n";
		s += "fabric_material\n{\n\tname fab_velvet\n\tfabric velvet\n\tbase velvet_base\n}\n\n";
		s += Obj( "o1", "sph", "fab_velvet", 0 );
		const std::string tmp = TempPath( "addfuzz_d4.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "D4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( r.ok && r.applied, std::string( "D4: applied -- " ) + r.message );
			const std::string doc = sess->ReadDocument();
			Check( ChunkBinds( doc, "hair_material", "o1_fuzz_material", "color", "fab_velvet_fuzz_dye" ),
			       "D4: colour is the minted dye painter, not the base's own `reflectance`" );
			Check( ChunkBinds( doc, "uniformcolor_painter", "fab_velvet_fuzz_dye", "color", "0.3 0.3 0.3" ),
			       "D4 MONEY: velvet's own dark-grey preset default (0.30 0.30 0.30), NOT white and NOT "
			       "the base's `reflectance` (`dye`)" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// D2: weave_material -- warp_color is the dye.
	{
		std::string s = Preamble();
		s += Sphere( "sph" );
		s += "weave_material\n{\n\tname denim_fab\n\tfabric denim\n\twarp_color dye\n}\n\n";
		s += Obj( "o1", "sph", "denim_fab", 0 );
		const std::string tmp = TempPath( "addfuzz_d2.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "D2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( r.ok && r.applied, std::string( "D2: applied -- " ) + r.message );
			Check( r.materialKind == "weave_material", "D2: it picked the weave_material" );
			const std::string doc = sess->ReadDocument();
			Check( ChunkBinds( doc, "hair_material", "o1_fuzz_material", "color", "dye" ),
			       "D2 MONEY: colour came from `warp_color`" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// D3: a NAMED plain-diffuse material -- a bare call never reaches
	// it, but naming it explicitly does.
	{
		std::string s = Preamble();
		s += Sphere( "sph" );
		s += "lambertian_material\n{\n\tname plain\n\treflectance dye2\n}\n\n";
		s += Obj( "o1", "sph", "plain", 0 );
		const std::string tmp = TempPath( "addfuzz_d3.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "D3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

			// A BARE call must refuse -- nothing qualifies (`plain` is
			// not on the bare-call pool).
			const Agent::AgentSession::AgentAddFuzzResult bare = sess->AddFuzz();
			Check( !bare.ok || !bare.applied,
			       "D3 MONEY: a BARE call never reaches a plain-diffuse material -- it must be named" );

			const Agent::AgentSession::AgentAddFuzzResult named = sess->AddFuzz( "plain" );
			Check( named.ok && named.applied, std::string( "D3: named call applied -- " ) + named.message );
			Check( named.materialKind == "lambertian_material", "D3: it fuzzed the NAMED plain material" );
			const std::string doc = sess->ReadDocument();
			Check( ChunkBinds( doc, "hair_material", "o1_fuzz_material", "color", "dye2" ),
			       "D3 MONEY: colour came from the plain material's own `reflectance`" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
}

//======================================================================
static void TestRefusals()
{
	std::printf( "E: THE FOUR REFUSALS, document byte-identical after each\n" );

	// E1: nothing qualifies -- no fabric/weave material, no explicit name.
	{
		std::string s = Preamble();
		s += Sphere( "sph" );
		s += "lambertian_material\n{\n\tname plain\n\treflectance dye\n}\n\n";
		s += Obj( "o1", "sph", "plain", 0 );
		const std::string tmp = TempPath( "addfuzz_e1.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "E1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied, "E1: refused -- nothing qualifies" );
			Check( sess->ReadDocument() == before, "E1: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// E2: an existing fuzz shell collides.
	{
		std::string s = SceneWoolFabric();
		s += "hair_geometry\n{\n\tname o1_fuzz\n\tbase_geometry sph\n\tcount 10\n\tlength 0.01\n}\n\n";
		const std::string tmp = TempPath( "addfuzz_e2.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "E2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied, "E2 MONEY: refused -- `o1_fuzz` already exists" );
			Check( r.message.find( "o1_fuzz" ) != std::string::npos, "E2: the refusal NAMES the collision" );
			Check( sess->ReadDocument() == before, "E2: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// E3: the bound geometry cannot host a groom (infiniteplane_geometry).
	{
		std::string s = Preamble();
		s += Plane( "flr" );
		s += "orennayar_material\n{\n\tname wool_base\n\treflectance dye\n\troughness 0.6\n}\n\n";
		s += "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}\n\n";
		s += Obj( "o1", "flr", "wool_fab", 0 );
		const std::string tmp = TempPath( "addfuzz_e3.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "E3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied,
			       "E3 MONEY: refused -- an infiniteplane_geometry base cannot host hair_geometry" );
			Check( sess->ReadDocument() == before, "E3: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// E4: the picked material resolves to `silk` (or `satin`).
	{
		std::string s = Preamble();
		s += Sphere( "sph" );
		s += "weave_material\n{\n\tname silk_base\n\tfabric silk\n\twarp_color dye\n}\n\n";
		s += "fabric_material\n{\n\tname silk_fab\n\tfabric silk\n\tbase silk_base\n}\n\n";
		s += Obj( "o1", "sph", "silk_fab", 0 );
		const std::string tmp = TempPath( "addfuzz_e4.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "E4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied, "E4 MONEY: refused -- `silk` reads wrong with a fibrous fringe" );
			Check( sess->ReadDocument() == before, "E4: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// E5: an unknown `amount` value.
	{
		const std::string tmp = TempPath( "addfuzz_e5.RISEscene" );
		Job* pJob = LoadScene( SceneWoolFabric(), tmp );
		Check( pJob != nullptr, "E5: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz( std::string(), "extra_fluffy" );
			Check( !r.ok && !r.applied, "E5: refused -- `extra_fluffy` is not an amount" );
			Check( sess->ReadDocument() == before, "E5: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// R8 P2.4: E3 covers ONE shape of "the bound geometry cannot host a
	// groom" -- a resolved-but-refused geometry kind (infiniteplane_geometry).
	// The OTHER shape is an UNRESOLVED `geometry` param -- which is not one
	// thing but THREE different object shapes (a csg_object, a `source`
	// instance, a pure container), each wanting a DIFFERENT recommendation.
	// E6/E7/E8 distinguish them by message content, per the review round's
	// demand that the refusal name the object's actual shape and the route
	// forward rather than a single hedge covering all three.

	// E6: the bound object is a csg_object -- no `geometry` param exists on
	// that chunk at all (its shape comes from `obja`/`objb`/`operation`), so
	// there is nothing for hair_geometry's `base_geometry` to reference.
	{
		std::string s = Preamble();
		s += Sphere( "s1" );
		s += Sphere( "s2" );
		s += "orennayar_material\n{\n\tname wool_base\n\treflectance dye\n\troughness 0.6\n}\n\n";
		s += "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}\n\n";
		// The two CSG operands carry no material of their own (`none`) so
		// they are excluded from the fuzz scan entirely -- `o1`, the
		// csg_object combining them, is the ONLY object bound to `wool_fab`.
		s += Obj( "o1a", "s1", "none", -1 );
		s += Obj( "o1b", "s2", "none",  1 );
		s += "csg_object\n{\n\tname o1\n\tobja o1a\n\tobjb o1b\n\toperation union\n\tmaterial wool_fab\n}\n\n";
		const std::string tmp = TempPath( "addfuzz_e6.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "E6: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied, "E6: refused -- a csg_object owns no geometry chunk" );
			Check( r.message.find( "csg_object" ) != std::string::npos &&
			       r.message.find( "`o1`" ) != std::string::npos,
			       "E6 MONEY: the refusal NAMES the object and its actual shape (`csg_object`) -- " +
			       r.message );
			Check( r.message.find( "sdf_geometry" ) != std::string::npos,
			       "E6 MONEY: the refusal recommends the concrete route -- rebuild the boolean "
			       "combination as an `sdf_geometry` -- " + r.message );
			Check( r.message.find( "no chunk takes an Object and emits a Geometry" ) != std::string::npos,
			       "E6: the refusal is honest that RISE has no object-to-mesh bake/tessellate verb -- " +
			       r.message );
			Check( sess->ReadDocument() == before, "E6: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// E7: the bound object is a `source` INSTANCE -- it copies another
	// object's geometry binding rather than owning geometry of its own.
	{
		std::string s = Preamble();
		s += Sphere( "s1" );
		s += "orennayar_material\n{\n\tname wool_base\n\treflectance dye\n\troughness 0.6\n}\n\n";
		s += "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}\n\n";
		// `root` owns the geometry and is bound to a DIFFERENT material, so
		// it is not itself a fuzz candidate -- `o1`, the instance of it, is
		// the only object bound to `wool_fab`.
		s += "lambertian_material\n{\n\tname root_mat\n\treflectance dye\n}\n\n";
		s += Obj( "root", "s1", "root_mat", -1 );
		s += "standard_object\n{\n\tname o1\n\tsource root\n\tmaterial wool_fab\n\tposition 1 0 0\n}\n\n";
		const std::string tmp = TempPath( "addfuzz_e7.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "E7: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied, "E7: refused -- a `source` instance owns no geometry of its own" );
			Check( r.message.find( "INSTANCE" ) != std::string::npos &&
			       r.message.find( "`o1`" ) != std::string::npos &&
			       r.message.find( "source root" ) != std::string::npos,
			       "E7 MONEY: the refusal NAMES the object, its actual shape (an INSTANCE), and the "
			       "`source` it copies -- " + r.message );
			Check( r.message.find( "`root`" ) != std::string::npos,
			       "E7 MONEY: the refusal recommends the concrete route -- grow the fuzz shell on the "
			       "SOURCE object instead -- " + r.message );
			Check( sess->ReadDocument() == before, "E7: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// E8: the bound object is a pure CONTAINER -- neither `geometry` nor
	// `source`, just a transform other objects parent to.
	{
		std::string s = Preamble();
		s += "orennayar_material\n{\n\tname wool_base\n\treflectance dye\n\troughness 0.6\n}\n\n";
		s += "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}\n\n";
		s += "standard_object\n{\n\tname o1\n\tmaterial wool_fab\n}\n\n";
		const std::string tmp = TempPath( "addfuzz_e8.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "E8: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied, "E8: refused -- a pure container owns no geometry" );
			Check( r.message.find( "CONTAINER" ) != std::string::npos &&
			       r.message.find( "`o1`" ) != std::string::npos,
			       "E8 MONEY: the refusal NAMES the object and its actual shape (a pure CONTAINER) -- " +
			       r.message );
			Check( r.message.find( "no `geometry`" ) != std::string::npos &&
			       r.message.find( "no `source`" ) != std::string::npos,
			       "E8: the refusal says WHY it is a container -- neither slot is set -- " + r.message );
			Check( sess->ReadDocument() == before, "E8: document byte-identical" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
}

//======================================================================
static void TestLightWarn()
{
	std::printf( "F: the light-count WARN -- <2 lights warns, >=2 does not\n" );

	// F1: the base fixture has exactly ONE light -- warns.
	{
		const std::string tmp = TempPath( "addfuzz_f1.RISEscene" );
		Job* pJob = LoadScene( SceneWoolFabric(), tmp );
		Check( pJob != nullptr, "F1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( r.ok && r.applied, std::string( "F1: applied -- " ) + r.message );
			Check( r.message.find( "WARNING" ) != std::string::npos,
			       "F1 MONEY: one light in the scene -- the message WARNS about the missing rim/back light" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F2: add a second (rim) light -- no warning.
	{
		std::string s = SceneWoolFabric();
		s += "directional_light\n{\n\tname rim\n\tpower 2.0\n\tcolor 1 1 1\n\tdirection 0.1 0.1 0.99\n}\n\n";
		const std::string tmp = TempPath( "addfuzz_f2.RISEscene" );
		Job* pJob = LoadScene( s, tmp );
		Check( pJob != nullptr, "F2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( r.ok && r.applied, std::string( "F2: applied -- " ) + r.message );
			Check( r.message.find( "WARNING" ) == std::string::npos,
			       "F2 MONEY: two lights -- no warning" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
}

//======================================================================
static void TestUndo()
{
	std::printf( "G: ONE headVersion bump, ONE undo step\n" );
	const std::string tmp = TempPath( "addfuzz_g.RISEscene" );
	Job* pJob = LoadScene( SceneWoolFabric(), tmp );
	Check( pJob != nullptr, "G: fixture derives" );
	if( !pJob ) return;

	{
		QuietController c( *pJob );
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		sess->AttachController( &c );

		const std::string before = sess->ReadDocument();
		const RISE::Cst::CstHeadVersion hvBefore = sess->ReadDocumentSnapshot().headVersion;

		const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
		Check( r.ok && r.applied, std::string( "G: applied through the controller -- " ) + r.message );
		const std::string after = sess->ReadDocument();
		Check( after != before, "G: the controller-attached commit really changed the document" );

		const RISE::Cst::CstHeadVersion hvAfter = sess->ReadDocumentSnapshot().headVersion;
		Check( hvAfter.revision == hvBefore.revision + 1,
		       "G MONEY: EXACTLY ONE headVersion bump for three minted chunks -- it is one composite "
		       "document swap, not three edits" );

		c.Undo();
		Check( sess->ReadDocument() == before,
		       "G MONEY: ONE Undo() restores the pre-verb document BYTE-EXACTLY" );
		c.Redo();
		Check( sess->ReadDocument() == after, "G: Redo() reinstalls the post-verb document" );

		sess->AttachController( nullptr );
		sess.reset();
	}
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestSelectionAndDeterminism()
{
	std::printf( "H: the bare call takes the most-bound fabric/weave material; two runs are byte-identical\n" );

	std::string scene = Preamble();
	scene += Sphere( "sph" );
	scene += "orennayar_material\n{\n\tname base_a\n\treflectance dye\n\troughness 0.6\n}\n\n";
	scene += "orennayar_material\n{\n\tname base_b\n\treflectance dye\n\troughness 0.6\n}\n\n";
	scene += "fabric_material\n{\n\tname fab_a\n\tfabric wool\n\tbase base_a\n}\n\n";
	scene += "fabric_material\n{\n\tname fab_b\n\tfabric wool\n\tbase base_b\n}\n\n";
	scene += Obj( "o1", "sph", "fab_a", -2 );
	scene += Obj( "o2", "sph", "fab_b", -1 );
	scene += Obj( "o3", "sph", "fab_b",  0 );
	scene += Obj( "o4", "sph", "fab_b",  1 );

	std::string first;
	for( int pass = 0; pass < 2; ++pass ) {
		const std::string tmp = TempPath( "addfuzz_h.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "H: fixture derives" );
		if( !pJob ) return;
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
		Check( r.ok && r.applied, std::string( "H: applied -- " ) + r.message );
		if( pass == 0 ) {
			Check( r.material == "fab_b",
			       "H MONEY: the bare call took `fab_b` -- bound to THREE objects, not `fab_a` (one)" );
			Check( r.qualifyingMaterials == 2, "H: both fabrics qualified" );
			Check( r.mintedObjectCount == 3, "H: all three of its objects got a triad" );
			first = sess->ReadDocument();
		}
		else {
			Check( sess->ReadDocument() == first,
			       "H MONEY: two runs from the SAME input document produce BYTE-IDENTICAL output" );
		}
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
	}
}

//======================================================================
static void TestWireSurface()
{
	std::printf( "I: wire surface -- chat-codec table, MCP advertised AND routable, Read/Propose/External refuse\n" );

	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "add_fuzz" ) != std::string::npos,
		       "I: the verb is declared in the shared kToolDefs table" );
	}

	const std::string tmp = TempPath( "addfuzz_i.RISEscene" );
	{
		Job* pJob = LoadScene( SceneWoolFabric(), tmp );
		Check( pJob != nullptr, "I: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit );

			Agent::JsonValue listEnv; std::string lerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\",\"params\":{}}" ),
			       listEnv, lerr ), "I: tools/list parses" );
			bool advertised = false;
			Agent::JsonValue amountSchema;
			const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
			for( std::size_t i = 0; i < tools.size(); ++i )
				if( tools.at( i ).get( "name" ).asString() == "add_fuzz" ) {
					advertised = true;
					amountSchema = tools.at( i ).get( "inputSchema" )
						.get( "properties" ).get( "amount" ).get( "enum" );
				}
			Check( advertised, "I MONEY: tools/list ADVERTISES add_fuzz" );
			Check( amountSchema.isArray() && amountSchema.size() == 3,
			       "I MONEY: `amount` surfaces as a JSON `enum` of exactly the three selectable tiers" );

			Agent::JsonValue callEnv; std::string cerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
			           "\"params\":{\"name\":\"add_fuzz\",\"arguments\":{}}}" ),
			       callEnv, cerr ), "I: tools/call parses" );
			const bool disowned = callEnv.has( "error" ) &&
			                      callEnv.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
			Check( !disowned, "I MONEY: tools/call ROUTES add_fuzz (not -32601)" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// JSON-RPC dispatch, on a fresh job, plus the `amount` enum argument
	// travelling over the wire.
	{
		const std::string tmp2 = TempPath( "addfuzz_i2.RISEscene" );
		Job* pJob2 = LoadScene( SceneWoolFabric(), tmp2 );
		Check( pJob2 != nullptr, "I: rpc fixture derives" );
		if( pJob2 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob2 );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Commit );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"add_fuzz\","
				"\"params\":{\"amount\":\"heavy\"}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "I: response parses" );
			Check( !env.has( "error" ), "I: dispatch is not a JSON-RPC error" );
			const Agent::JsonValue& res = env.get( "result" );
			Check( res.get( "applied" ).asBool(), "I: the RPC call applied" );
			Check( res.get( "amount" ).asString() == "heavy",
			       "I MONEY: the ENUM argument travelled over the wire and selected the tier" );
			pJob2->release();
			std::remove( tmp2.c_str() );
		}
	}

	// Read autonomy refuses before the verb is ever reached.
	{
		const std::string tmp3 = TempPath( "addfuzz_i3.RISEscene" );
		Job* pJob3 = LoadScene( SceneWoolFabric(), tmp3 );
		Check( pJob3 != nullptr, "I: read-autonomy fixture derives" );
		if( pJob3 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob3 );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Read );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"add_fuzz\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.has( "error" ),
			       "I MONEY: add_fuzz is REFUSED under Read autonomy" );
			pJob3->release();
			std::remove( tmp3.c_str() );
		}
	}

	// Propose autonomy: refused with the verb's OWN posture-specific message.
	{
		const std::string tmpP = TempPath( "addfuzz_i5.RISEscene" );
		Job* pJobP = LoadScene( SceneWoolFabric(), tmpP );
		Check( pJobP != nullptr, "I: propose-autonomy fixture derives" );
		if( pJobP ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJobP );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Propose );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"add_fuzz\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "I: propose response parses" );
			Check( env.has( "error" ), "I MONEY: add_fuzz is REFUSED under Propose autonomy too" );
			const std::string msg = env.get( "error" ).get( "message" ).asString();
			Check( msg.find( "add_fuzz" ) != std::string::npos, "I: the Propose refusal NAMES the verb" );
			Check( msg.find( "--agent-autonomy=propose" ) != std::string::npos &&
			       msg.find( "--agent-autonomy=commit" ) != std::string::npos,
			       "I MONEY: it is the verb's OWN Propose message" );
			const std::string after = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"read_document\",\"params\":{}}" );
			Check( after.find( "o1_fuzz" ) == std::string::npos, "I: nothing was minted -- the refusal is a no-op" );
			pJobP->release();
			std::remove( tmpP.c_str() );
		}
	}

	// External authority has no staged-proposal form.
	{
		const std::string tmp4 = TempPath( "addfuzz_i4.RISEscene" );
		Job* pJob4 = LoadScene( SceneWoolFabric(), tmp4 );
		Check( pJob4 != nullptr, "I: external-authority fixture derives" );
		if( pJob4 ) {
			std::unique_ptr<Agent::AgentSession> sess =
				Agent::AgentSession::WrapJob( pJob4, Agent::AgentAuthority::External );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddFuzzResult r = sess->AddFuzz();
			Check( !r.ok && !r.applied,
			       "I: an External-authority session refuses -- one composite document swap is no "
			       "AgentProposalKind an Owner could approve card-by-card" );
			Check( r.message.find( "insert_chunk" ) != std::string::npos,
			       "I: ...and the refusal spells out the staged sequence that WOULD work" );
			Check( sess->ReadDocument() == before, "I: the document is BYTE-IDENTICAL" );
			sess.reset();
			pJob4->release();
			std::remove( tmp4.c_str() );
		}
	}
}

//======================================================================
static void TestAmountEnumParity()
{
	std::printf( "J: amount enum parity -- kAddFuzzAmountValues and AddFuzzAmountList()\n" );

	Check( Agent::AgentSession::kAddFuzzAmountCount == 3, "J: exactly three amount tiers" );
	Check( std::string( Agent::AgentSession::kAddFuzzAmountValues[0] ) == "light" &&
	       std::string( Agent::AgentSession::kAddFuzzAmountValues[1] ) == "medium" &&
	       std::string( Agent::AgentSession::kAddFuzzAmountValues[2] ) == "heavy",
	       "J MONEY: the order is light, medium, heavy -- matching the tool schema's enum" );
	Check( Agent::AgentSession::AddFuzzAmountList() == "light, medium, heavy",
	       "J: AddFuzzAmountList() joins them comma-separated in the same order" );
}

//======================================================================
// J2 (fix round 2026-09-03, REVIEW P3R1 coordinator round): FLAT-VS-ROUND
// PARITY.  The density model reads each object's own REAL world-space
// surface area (IObject::GetArea()) rather than an equivalent-sphere
// estimate off its bounding box, specifically so a flat object and a
// round object of the SAME real area realize the SAME strand count --
// the earlier equivalent-sphere model over-minted a large flat panel by
// well over an order of magnitude relative to a round object of equal
// area, which is exactly the bug this case guards against regressing to.
//======================================================================
static void TestFlatVsRoundAreaParity()
{
	std::printf( "J2: flat-vs-round parity -- equal real area gives equal strand count\n" );

	// A sphere of radius R has area 4*pi*R^2; a square clippedplane of
	// side s has area s^2 (ClippedPlaneGeometry::GetArea's parallelogram
	// formula is EXACT for an axis-aligned square).  Pick R so the two
	// areas match.
	const double R = 0.3;
	const double sphereArea = 4.0 * 3.14159265358979323846 * R * R;
	const double side = std::sqrt( sphereArea );
	const double half = side * 0.5;

	std::string scene = Preamble();
	scene += Sphere( "sph_round", R );
	{
		char buf[512];
		std::snprintf( buf, sizeof( buf ),
			"clippedplane_geometry\n{\n\tname sph_flat\n"
			"\tpta %g %g 0\n\tptb %g %g 0\n\tptc %g %g 0\n\tptd %g %g 0\n"
			"\tdoublesided TRUE\n}\n\n",
			-half, -half,  half, -half,  half, half,  -half, half );
		scene += buf;
	}
	scene += "orennayar_material\n{\n\tname base_round\n\treflectance dye\n\troughness 0.6\n}\n\n";
	scene += "orennayar_material\n{\n\tname base_flat\n\treflectance dye\n\troughness 0.6\n}\n\n";
	scene += "fabric_material\n{\n\tname fab_round\n\tfabric wool\n\tbase base_round\n}\n\n";
	scene += "fabric_material\n{\n\tname fab_flat\n\tfabric wool\n\tbase base_flat\n}\n\n";
	scene += Obj( "o_round", "sph_round", "fab_round", -2 );
	scene += Obj( "o_flat",  "sph_flat",  "fab_flat",   2 );

	const std::string tmp = TempPath( "addfuzz_j2.RISEscene" );
	Job* pJob = LoadScene( scene, tmp );
	Check( pJob != nullptr, "J2: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	const Agent::AgentSession::AgentAddFuzzResult rRound = sess->AddFuzz( "fab_round" );
	Check( rRound.ok && rRound.applied, std::string( "J2: round applied -- " ) + rRound.message );
	const Agent::AgentSession::AgentAddFuzzResult rFlat = sess->AddFuzz( "fab_flat" );
	Check( rFlat.ok && rFlat.applied, std::string( "J2: flat applied -- " ) + rFlat.message );

	Check( rRound.strandCount > 0 && rFlat.strandCount > 0,
	       "J2: both minted a positive strand count" );
	if( rRound.strandCount > 0 && rFlat.strandCount > 0 ) {
		const double diff = std::fabs( (double)rRound.strandCount - (double)rFlat.strandCount );
		const double denom = std::max( (double)rRound.strandCount, (double)rFlat.strandCount );
		const double relDiff = diff / denom;
		std::printf( "  (J2 measured: round=%d flat=%d relDiff=%.4f)\n",
		             rRound.strandCount, rFlat.strandCount, relDiff );
		Check( relDiff < 0.10,
		       "J2 MONEY: a flat object and a round object of the SAME real surface area realize "
		       "strand counts within 10% of each other -- the surface-area-based density model "
		       "means the same strands-per-unit-area everywhere, not just on round objects" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
// K: A REAL RENDER proving strands exist.  A small sphere against a
// black background, rim-lit near the camera's own axis (the same trick
// the Phase 3 evaluation's own rig uses -- a single directional light
// whose terminator coincides with the camera-visible limb).  The bare
// material's silhouette is an exact analytic circle; ANY light landing
// outside that circle in the bare render is impossible.  A fuzz shell
// adds real geometry PAST that circle, so pixels the bare render must
// leave EXACTLY at the background's zero can pick up non-zero radiance
// in the fuzzed render.  Background pixels carry NO Monte-Carlo noise
// (a ray that hits nothing returns exactly 0, deterministically), so
// the comparison isolates the geometric effect from sampling noise for
// every pixel that matters, even though the interior sphere body still
// carries ordinary per-pixel MC variance from the two independent
// renders' own (wall-clock-seeded) sample sequences.
//======================================================================
static std::string SilhouetteScene( bool withFuzzShell, unsigned int samples )
{
	char buf[256];
	std::string s = "RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
	std::snprintf( buf, sizeof( buf ),
		"pathtracing_pel_rasterizer\n{\n\tsamples %u\n\tpixel_filter box\n\toidn_denoise FALSE\n\tmax_diffuse_bounce 0\n}\n\n", samples );
	s += buf;
	s += "film\n{\n\twidth 32\n\theight 32\n}\n\n";
	// The sphere is deliberately SMALL in frame (a modest angular radius,
	// ~4-5 px at this distance/fov) so the black background -- exactly
	// zero, with NO Monte-Carlo noise -- dominates the pixel count, and
	// the thin silhouette-fringe band is a much larger FRACTION of the
	// object's own footprint than it would be on a sphere filling most
	// of the frame (edge pixels scale with radius; interior pixels scale
	// with radius SQUARED).
	s += "pinhole_camera\n{\n\tlocation 0 0 7\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 10.0\n}\n\n";
	s += "uniformcolor_painter\n{\n\tname dye\n\tcolor 0.35 0.30 0.24\n\tcolorspace Rec709RGB_Linear\n}\n\n";
	// ONE light only -- a RIM light nearly along the camera's own +Z axis
	// (the grazing-limb trick) -- so the body reads dark under grazing-only
	// illumination and the measured signal is dominated by the fringe, not
	// by a front-lit body whose per-pixel noise would otherwise swamp it.
	s += "directional_light\n{\n\tname rim\n\tpower 5.0\n\tcolor 1 1 1\n\tdirection 0.05 0.05 0.998\n}\n\n";
	s += Sphere( "sph", 0.15 );
	s += "orennayar_material\n{\n\tname wool_base\n\treflectance dye\n\troughness 0.6\n}\n\n";
	s += "fabric_material\n{\n\tname wool_fab\n\tfabric wool\n\tbase wool_base\n}\n\n";
	s += Obj( "o1", "sph", "wool_fab", 0 );
	if( withFuzzShell ) {
		// Thicker/longer than a photoreal groom on purpose: this is a
		// synthetic proof of the GEOMETRIC mechanism at a deliberately
		// coarse 32x32 resolution, not a beauty render -- a photoreal
		// 0.1 mm fibre would be sub-pixel here and prove nothing.
		s += "hair_geometry\n{\n\tname o1_fuzz\n\tbase_geometry sph\n\tcount 12000\n\tsegments 4\n"
		     "\tlength 0.045\n\twidth_root 0.0012\n\twidth_tip 0.0004\n\tseed 7\n\tbase_detail 32\n"
		     "\tfrizz 0.35\n}\n\n";
		s += "hair_material\n{\n\tname o1_fuzz_material\n\tcolor dye\n\tbeta_m 0.4\n\tbeta_n 0.4\n}\n\n";
		s += "standard_object\n{\n\tname o1_fuzz_object\n\tgeometry o1_fuzz\n\tmaterial o1_fuzz_material\n"
		     "\tparent o1\n}\n\n";
	}
	return s;
}

typedef std::vector<unsigned char> Rgb8Row;

//! Decode PNG bytes into flat RGB8 rows -- AgentRenderAnchorTest's own
//! `DecodePng` idiom (RISE_API_CreatePNGReader over a non-owning
//! MemoryBuffer, eColorSpace_Rec709RGB_Linear so ReadColor is a bare
//! byte/255 with no transfer-function conversion).
static bool DecodePngRgb8( const std::vector<unsigned char>& png,
                           unsigned int& outW, unsigned int& outH, Rgb8Row& outPx )
{
	if( png.empty() ) return false;
	Implementation::MemoryBuffer* buf = new Implementation::MemoryBuffer(
		const_cast<char*>( reinterpret_cast<const char*>( png.data() ) ),
		(unsigned int)png.size(), /*bTakeOwnership*/false );
	IRasterImageReader* reader = nullptr;
	if( !RISE_API_CreatePNGReader( &reader, *buf, eColorSpace_Rec709RGB_Linear ) || !reader ) {
		safe_release( buf );
		return false;
	}
	unsigned int w = 0, h = 0;
	if( !reader->BeginRead( w, h ) ) { safe_release( reader ); safe_release( buf ); return false; }
	outW = w; outH = h;
	outPx.assign( (std::size_t)w * h * 3, 0 );
	auto toB = []( double v ) -> unsigned char {
		int i = (int)( v * 255.0 + 0.5 );
		if( i < 0 ) i = 0;
		if( i > 255 ) i = 255;
		return (unsigned char)i;
	};
	for( unsigned int y = 0; y < h; ++y ) {
		for( unsigned int x = 0; x < w; ++x ) {
			RISEColor c;
			reader->ReadColor( c, x, y );
			const std::size_t o = ( (std::size_t)y * w + x ) * 3;
			outPx[o]   = toB( c.base.r );
			outPx[o+1] = toB( c.base.g );
			outPx[o+2] = toB( c.base.b );
		}
	}
	reader->EndRead();
	safe_release( reader );
	safe_release( buf );
	return true;
}

static void TestRenderSilhouette()
{
	std::printf( "K: a real render -- fuzz strands light up pixels the bare silhouette can never reach\n" );

	// A whole-image MEAN is the WRONG metric here (RED-PROVED this
	// session): a fuzz shell can plausibly OCCLUDE part of the bare
	// material's own bright grazing sheen ring at the SAME time as it
	// extends the visible material past the analytic edge, so the mean
	// can move either way depending on which effect dominates at a given
	// density/lighting -- measured swings from +8% to -75% across a few
	// parameter tweaks while the geometric extension itself was present
	// throughout.  The PER-PIXEL question the Phase 3 evaluation's own
	// "outer-edge row" metric actually answers is narrower and immune to
	// that confound: are there pixels the FUZZED render lights up that
	// the BARE render is GUARANTEED to leave at exactly zero (a ray that
	// misses every object returns EXACTLY 0, with no Monte-Carlo noise
	// to cross a threshold by chance)?  Decode both PNGs and count them.
	const unsigned int kSamples = 192;
	unsigned int bareW = 0, bareH = 0, fuzzW = 0, fuzzH = 0;
	Rgb8Row barePx, fuzzPx;

	{
		const std::string tmp = TempPath( "addfuzz_k_bare.RISEscene" );
		Job* pJob = LoadScene( SilhouetteScene( false, kSamples ), tmp );
		Check( pJob != nullptr, "K: bare fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentRenderParams rp;
			rp.width = 32; rp.height = 32; rp.samples = static_cast<int>( kSamples );
			const Agent::AgentRenderResult rr = sess->Render( rp );
			Check( rr.ok, "K: bare scene renders" );
			Check( DecodePngRgb8( rr.png, bareW, bareH, barePx ), "K: bare PNG decodes" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	{
		// Prove the fuzz shell really is what add_fuzz("heavy") mints,
		// rather than trusting the hand-authored fixture text: run the
		// verb itself on this fixture and check it applies and realizes
		// strands (the exact numbers legitimately differ from the
		// hand-authored render fixture's -- different sphere/camera).
		const std::string tmpv = TempPath( "addfuzz_k_verb.RISEscene" );
		Job* pJobV = LoadScene( SilhouetteScene( false, 4 ), tmpv );
		if( pJobV ) {
			std::unique_ptr<Agent::AgentSession> sessV = Agent::AgentSession::WrapJob( pJobV );
			const Agent::AgentSession::AgentAddFuzzResult rv = sessV->AddFuzz( std::string(), "heavy" );
			Check( rv.ok && rv.applied, std::string( "K: verb applies on the silhouette fixture -- " ) + rv.message );
			Check( rv.strandCount > 0, "K: the verb's own mint on this fixture realizes strands too" );
			sessV.reset();
			pJobV->release();
		}
		std::remove( tmpv.c_str() );

		const std::string tmp = TempPath( "addfuzz_k_fuzz.RISEscene" );
		Job* pJob = LoadScene( SilhouetteScene( true, kSamples ), tmp );
		Check( pJob != nullptr, "K: fuzzed fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentRenderParams rp;
			rp.width = 32; rp.height = 32; rp.samples = static_cast<int>( kSamples );
			const Agent::AgentRenderResult rr = sess->Render( rp );
			Check( rr.ok, "K: fuzzed scene renders" );
			Check( DecodePngRgb8( rr.png, fuzzW, fuzzH, fuzzPx ), "K: fuzzed PNG decodes" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	Check( bareW == fuzzW && bareH == fuzzH && bareW > 0 && bareH > 0,
	       "K: both renders share the same resolution" );
	if( bareW != fuzzW || bareH != fuzzH || bareW == 0 || bareH == 0 ) return;

	// A byte >2/255 is "lit"; PNG quantization/dither on an exact-zero
	// background is not expected to cross that on its own (this is an
	// 8-bit sRGB-quantized buffer, not the raw linear film, but a true
	// zero-radiance background pixel encodes to byte 0 exactly either way).
	const unsigned char kLitThreshold = 2;
	auto isLit = []( const Rgb8Row& px, std::size_t i, unsigned char thresh ) {
		return px[i] > thresh || px[i+1] > thresh || px[i+2] > thresh;
	};

	int newlyLit = 0, bareLitCount = 0, fuzzLitCount = 0;
	for( unsigned int y = 0; y < bareH; ++y ) {
		for( unsigned int x = 0; x < bareW; ++x ) {
			const std::size_t i = ( (std::size_t)y * bareW + x ) * 3;
			const bool bareIsLit = isLit( barePx, i, kLitThreshold );
			const bool fuzzIsLit = isLit( fuzzPx, i, kLitThreshold );
			if( bareIsLit ) ++bareLitCount;
			if( fuzzIsLit ) ++fuzzLitCount;
			if( !bareIsLit && fuzzIsLit ) ++newlyLit;
		}
	}

	std::printf( "  (K measured: %ux%u, bare lit=%d, fuzz lit=%d, newly-lit-by-fuzz=%d)\n",
	             bareW, bareH, bareLitCount, fuzzLitCount, newlyLit );
	Check( bareLitCount > 0, "K: the bare sphere itself is visible (sanity)" );
	Check( newlyLit > 0,
	       "K MONEY: at least one pixel is LIT in the fuzzed render that is EXACTLY DARK in the bare "
	       "render -- strand geometry catching the rim light strictly PAST the analytic silhouette, "
	       "in a location no BSDF on the bare material could ever reach" );
	// REVIEW P3R1 fix round (2026-09-03): "at least one pixel" alone would
	// pass on a fluke -- a single stray dithered pixel, or a shell that
	// minted almost no visible strands, both satisfy `newlyLit > 0` without
	// the halo being remotely "unmistakable".  Measured across five repeat
	// runs of this exact fixture (192 spp, wall-clock-seeded, so genuinely
	// independent samples): newlyLit was 30, 31, 31, 31, 32 -- tightly
	// clustered, because the background pixels it counts carry NO
	// Monte-Carlo noise (a ray that misses everything is exactly zero
	// every run) and the count is dominated by the FIXED strand geometry,
	// not sampling variance.  kMinNewlyLitPixels is set well below that
	// observed floor (a >3x margin) so ordinary run-to-run noise cannot
	// trip it, while a regression that minted a shell too sparse, too
	// short, or aimed at the wrong geometry to produce a real halo -- the
	// exact "zero visible strands" failure mode the fixture is here to
	// catch -- still fails it.
	constexpr int kMinNewlyLitPixels = 10;
	Check( newlyLit >= kMinNewlyLitPixels,
	       "K MONEY: newly-lit-by-fuzz count (" + std::to_string( newlyLit ) + ") meets the stated "
	       "minimum (" + std::to_string( kMinNewlyLitPixels ) + ") -- a shell that mints essentially "
	       "no visible strands (a handful of stray pixels rather than a real halo) must fail this, "
	       "not merely clear `> 0`" );
}

//======================================================================
int Run()
{
	std::printf( "AgentAddFuzzTest: docs/CLOTH_FABRIC_DESIGN.md Phase 3 (2026-09-03) add_fuzz\n" );

	TestMintThreeChunks();
	TestMultiObject();
	TestAmountBands();
	TestColourDerivation();
	TestRefusals();
	TestLightWarn();
	TestUndo();
	TestSelectionAndDeterminism();
	TestWireSurface();
	TestAmountEnumParity();
	TestFlatVsRoundAreaParity();
	TestRenderSilhouette();

	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_AgentAddFuzzTest

// ============================================================================
//  Sub-suite: AgentAddWearTest (from AgentAddWearTest.cpp)
// ============================================================================
namespace Suite_AgentAddWearTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentAddWearTest.cpp - docs/GEOMETRY_SHADING_SIGNALS_DESIGN.md
//    sec 11 / sec 13 Phase 4 (2026-08-30): add_wear, the VERB half of
//    design-note condition L and the C-VERB escalation the 2026-08-29
//    curv census earned.
//
//  WHAT THIS VERB HAS TO GET RIGHT, and therefore what is measured here.
//  Its contract is "band around the colour that is already there" --
//  vary_material's contract, on the colour pipe -- with one extra
//  obligation vary_material does not carry: the composition it writes
//  is only worth anything if the GEOMETRY SIGNAL actually drives it.  A
//  wear painter that parses, derives and renders a perfectly uniform
//  base colour is a silent no-op dressed as a success, and it is the
//  specific failure the census measured models talking themselves into
//  (a `P.z` threshold that "looks like" wear).  So the positive cases
//  assert four things a weaker test would miss --
//    (a) the minted colour painter responds to CURVATURE in the right
//        DIRECTION: evaluated through IPainter::GetColor at three
//        synthetic hits that differ ONLY in mean curvature (same world
//        point, so the fbm breakup contributes identically), a convex
//        hit must come back LIGHTER than a flat one and a concave hit
//        DARKER -- an execution-level proof of the sign convention, not
//        a render-pixel check that Monte-Carlo noise would satisfy on
//        its own;
//    (b) the minted roughness painter reads the SAME two masks, in the
//        same direction (polished on the rubbed edge, rougher in the
//        crevice), and every sample lands inside the band its `param`
//        metadata advertises;
//    (c) the numbers it emitted really are the ones that were already
//        there -- base_r/g/b equal the authored uniformcolor RGB,
//        rough_base equals the authored roughness, and the band is
//        vary_material's own VaryBandFor_ rule;
//    (d) the material chunk really points at both minted chunks, read
//        back out of the DOCUMENT, and the whole scene still derives
//        and renders.
//
//  Cases:
//    A  QUALIFY + SELECT + REWRITE.  Three flat-colour ggx materials on
//       sdf_geometry; the bare call takes the one bound to the MOST
//       objects (not the first in the document), mints an
//       expression_painter AND a scalar_painter, rebinds rd + alphax +
//       alphay, and the document still derives + renders.
//    A2 BAND-AROUND-EXISTING, numerically (the (c) claim above).
//    A3 THE SIGNAL DRIVES IT (the (a)/(b) claims above).
//    B  SELECTION: `material` overrides the auto-pick; the lexicographic
//       tie-break decides between two equally-used materials.
//    B2 A LAMBERTIAN (no microsurface at all) gets the colour half only
//       -- not a refusal, and no roughness chunk minted.
//    B4 A material authored with a literal roughness of 0.0 (a perfect
//       mirror) is a FOUND constant, not an absent one -- both halves
//       are rewritten, and the emitted band respects VaryBandFor_'s
//       degenerate-band floor rather than a live/inverted band.
//    C  DETERMINISM: two runs from the SAME input document produce
//       BYTE-IDENTICAL output.  No clock, no PRNG state.
//    D  REFUSALS, each with the document BYTE-IDENTICAL afterwards:
//       nothing qualifies; a colour that already varies; a material
//       already reading curv; PLANAR-ONLY geometry; an unknown name; a
//       named chunk with no colour slot this can read.
//    E  UNDO through a live SceneEditController restores the pre-verb
//       document EXACTLY -- two painters and three slot rebinds are ONE
//       undo step.
//    F  AUTONOMY: refused under Read; refused with a Propose-specific
//       message under Propose; refused (document byte-identical) under
//       External authority.
//    G  THE NOTE fires exactly on the predicate (>= 3 candidates), NAMES
//       the verb and the material, is byte-identical across its two
//       carriers, must NOT fire at 2, must NOT fire on planar-only
//       geometry, and STOPS firing once the verb has taken the document
//       below the gate.
//    H  WIRE SURFACE: dispatches through AgentRpcDispatcher, is declared
//       in the shared chat-codec tool table, and -- the 1ed4e7c3
//       two-list-drift lesson -- is ADVERTISED and ROUTABLE on MCP.
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static std::string TempPath( const char* name )
{
	std::string dir = std::filesystem::temp_directory_path().generic_string();
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
	return dir + name;
}

static Job* LoadScene( const std::string& text, const std::string& path )
{
	{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
	Job* pJob = new Job();
	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		pJob->release();
		std::remove( path.c_str() );
		return nullptr;
	}
	return pJob;
}

//----------------------------------------------------------------------
// A NO-OP-render SceneEditController, so case E can drive the REAL
// Undo() the GUI's Cmd-Z drives.  No Start() -- the test never needs a
// render thread, and not spawning one keeps the case deterministic.
//----------------------------------------------------------------------
class QuietController : public SceneEditController
{
public:
	explicit QuietController( IJobPriv& job )
	: SceneEditController( job, /*interactiveRasterizer*/0 ) {}
protected:
	void DoOneRenderPass() override {}
};

//----------------------------------------------------------------------
// THE OBSERVABLE, and the reason this file exists rather than a render
// diff: a hit record whose ONLY varying quantity is the mean curvature.
// Same world point, same UV, same everything -- so the fbm breakup term
// contributes the SAME amount to all three probes and any difference in
// the result is attributable to `curv` alone.
//
// `curvatureValid` + `curvature` is the SDF family's own path into
// ExpressionPainter::BuildContext (RayIntersectionGeometric.h's
// SurfaceDerivativesInfo doc: "BuildContext PREFERS this when
// curvatureValid"), and `scaleHint` 1.0 is the honest default, so `curv`
// reads back exactly the number set here.
//----------------------------------------------------------------------
static RayIntersectionGeometric ProbeHit( double meanCurvature )
{
	RayIntersectionGeometric ri( Ray(), nullRasterizerState );
	ri.bHit = true;
	ri.ptCoord = Point2( 0.31, 0.62 );
	ri.ptIntersection = Point3( 0.4, -0.2, 0.7 );
	ri.ptObjIntersec  = Point3( 0.4, -0.2, 0.7 );
	ri.vNormal = Vector3( 0, 1, 0 );
	ri.onb = OrthonormalBasis3D( Vector3( 1, 0, 0 ), Vector3( 0, 0, 1 ), Vector3( 0, 1, 0 ) );
	ri.derivatives.scaleHint      = 1.0;
	ri.derivatives.curvature      = meanCurvature;
	ri.derivatives.curvatureValid = true;
	return ri;
}

static double LumaOf( const RISEPel& p )
{
	return 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
}

//! The value on the FIRST `param <which> <value> ...` line at or after
//! chunk `chunkName`'s `name` line.
//! THE NAME MUST MATCH AT A WORD BOUNDARY.  `add_wear` mints `X_wear` and
//! `X_wearrough`, and the roughness chunk is spliced LAST so it lands
//! FIRST -- so a bare `find(chunkName)` asked for the COLOUR chunk returns
//! a position inside the ROUGHNESS one, and the forward `param` scan then
//! reads the wrong chunk's value.  The same shape as the `ChunkTextOf` bug
//! §8.4 S5 records; this pre-existing helper carried it too, and the
//! contact params (which exist in BOTH chunks with the same values) are
//! exactly where it would have gone unnoticed.
static double ParamValueInChunk( const std::string& doc, const std::string& chunkName,
                                 const std::string& which, bool& ok )
{
	ok = false;
	std::size_t namePos = std::string::npos;
	{
		std::size_t at = doc.find( chunkName );
		while( at != std::string::npos ) {
			const std::size_t e = at + chunkName.size();
			const bool endsClean = ( e >= doc.size() ) ||
				!( std::isalnum( static_cast<unsigned char>( doc[e] ) ) || doc[e] == '_' );
			// ...AND IT MUST BE THE CHUNK'S OWN `name` LINE, not a
			// reference to it from a material slot.  Without this the
			// helper depends on every painter chunk preceding the material
			// that binds it -- true today, and not a property this file
			// should rest on.
			std::size_t bol = doc.rfind( '\n', at );
			bol = ( bol == std::string::npos ) ? 0 : bol + 1;
			const std::string line = doc.substr( bol, at - bol );
			const std::size_t ls = line.find_first_not_of( " \t" );
			const bool isNameLine = ( ls != std::string::npos ) &&
				line.compare( ls, 4, "name" ) == 0;
			if( endsClean && isNameLine ) { namePos = at; break; }
			at = doc.find( chunkName, at + 1 );
		}
	}
	if( namePos == std::string::npos ) return 0.0;
	std::size_t pos = namePos;
	while( true ) {
		pos = doc.find( "param", pos );
		if( pos == std::string::npos ) return 0.0;
		const std::size_t eol = doc.find( '\n', pos );
		const std::string line = doc.substr( pos, eol - pos );
		const std::size_t w = line.find( which );
		if( w != std::string::npos ) {
			const std::size_t vs = line.find_first_not_of( " \t", w + which.size() );
			if( vs != std::string::npos ) {
				ok = true;
				return std::strtod( line.c_str() + vs, nullptr );
			}
		}
		pos = ( eol == std::string::npos ) ? doc.size() : eol;
		if( pos >= doc.size() ) return 0.0;
	}
}

//----------------------------------------------------------------------
// Fixtures.  Each derives on its own -- shader, rasterizer, film,
// camera, painters, materials, geometry -- so a failure is never "the
// scene did not load".
//----------------------------------------------------------------------
static std::string Preamble()
{
	return
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 24\n\theight 24\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 2 9\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_bronze\n\tcolor 0.42 0.28 0.14\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_spec\n\tcolor 0.6 0.6 0.6\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.4 0.5 0.9\n}\n\n";
}

//! An sdf_geometry blob -- the family `curv` is EXACT on, and the one
//! the design doc's own worked example uses.
static std::string SdfBlob( const std::string& name )
{
	return "sdf_geometry\n{\n\tname " + name + "\n"
	       "\tpart sphere union 0     0 0 0     0 0 0   1 1 1   0.75 0 0   0\n"
	       "\tpart sphere subtract 0.08   0.35 0.1 0.55   0 0 0   1 1 1   0.42 0 0   0\n"
	       "\tpart sphere union 0     -0.455 0.273 0.727   0 0 0   1 1 1   0.25 0 0   0\n}\n\n";
}

static std::string Ggx( const std::string& name, const std::string& rd, const std::string& alpha )
{
	return "ggx_material\n{\n\tname " + name + "\n\trd " + rd + "\n\trs pnt_spec\n"
	       "\talphax " + alpha + "\n\talphay " + alpha + "\n\tior 1.5\n\textinction 0.0\n}\n\n";
}

static std::string Obj( const std::string& name, const std::string& geo,
                        const std::string& mat, double x )
{
	char buf[64];
	std::snprintf( buf, sizeof( buf ), "%g", x );
	return "standard_object\n{\n\tname " + name + "\n\tgeometry " + geo + "\n\tmaterial " + mat +
	       "\n\tposition " + buf + " 0 0\n}\n\n";
}

//! Three qualifying flat-colour ggx materials on curv-bearing geometry.
//! `mat_b` is bound to THREE objects, `mat_a` to two and `mat_c` to one,
//! so the bare call has a unique most-prominent answer that is NOT the
//! first in document order -- a fixture whose document order and
//! prominence agreed could not tell the two selection rules apart.
static std::string SceneThreeMaterials()
{
	std::string s = Preamble();
	s += SdfBlob( "blob" );
	s += Ggx( "mat_a", "pnt_bronze", "0.3" );
	s += Ggx( "mat_b", "pnt_bronze", "0.25" );
	s += Ggx( "mat_c", "pnt_bronze", "0.4" );
	s += Obj( "o1", "blob", "mat_a", -3 );
	s += Obj( "o2", "blob", "mat_a", -2 );
	s += Obj( "o3", "blob", "mat_b", -1 );
	s += Obj( "o4", "blob", "mat_b", 0 );
	s += Obj( "o5", "blob", "mat_b", 1 );
	s += Obj( "o6", "blob", "mat_c", 2 );
	return s;
}

//----------------------------------------------------------------------

static void TestQualifySelectRewrite()
{
	std::printf( "A: qualify + select + rewrite -- the bare call takes the most-bound material\n" );
	const std::string tmp = TempPath( "addwear_a.RISEscene" );
	Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
	Check( pJob != nullptr, "A: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();

	const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
	Check( r.ok && r.applied, std::string( "A: the no-argument call APPLIED -- " ) + r.message );
	Check( r.status == "applied", "A: status is \"applied\"" );
	Check( r.material == "mat_b",
	       "A MONEY: it took `mat_b` -- the material bound to the MOST objects (3), not `mat_a`, "
	       "which is FIRST in the document (2 objects)" );
	Check( r.materialKind == "ggx_material", "A: the result names the material's kind" );
	Check( r.qualifyingMaterials == 3, "A: all three flat-colour materials qualified" );
	Check( r.boundObjects == 3, "A: it reports how many objects bind the chosen material" );
	Check( r.geometryKind == "sdf_geometry",
	       "A MONEY: it names the geometry family that makes the signal READ -- the clause that "
	       "separates a real wear pass from one that renders the flat colour it started from" );
	Check( r.colorSlot == "rd",
	       "A: it rebound `rd`, the ALBEDO slot, not `rs` (the preference list decides, not "
	       "descriptor order alone)" );
	Check( r.roughnessSlots.size() == 2 &&
	       r.roughnessSlots[0] == "alphax" && r.roughnessSlots[1] == "alphay",
	       "A: BOTH ggx roughness slots were rebound (a ggx with only alphax varying would be "
	       "anisotropic by accident)" );
	Check( !r.colorPainter.empty() && !r.roughnessPainter.empty(),
	       "A: it names BOTH chunks it minted" );

	const std::string docAfter = sess->ReadDocument();
	Check( docBefore != docAfter, "A: the document really changed" );
	Check( docAfter.find( "expression_painter" ) != std::string::npos,
	       "A: an expression_painter chunk landed (the colour half)" );
	Check( docAfter.find( "scalar_painter" ) != std::string::npos,
	       "A: ...and a scalar_painter chunk (the microsurface half)" );
	Check( docAfter.find( "rd " + r.colorPainter ) != std::string::npos,
	       "A MONEY: the DOCUMENT's rd names the minted colour chunk (the rebind is real, read back "
	       "out of the text rather than assumed from the result struct)" );
	Check( docAfter.find( "alphax " + r.roughnessPainter ) != std::string::npos &&
	       docAfter.find( "alphay " + r.roughnessPainter ) != std::string::npos,
	       "A: ...and both microsurface slots name the minted roughness chunk" );
	Check( docAfter.find( "curv*edge_wear" ) != std::string::npos &&
	       docAfter.find( "-curv*crevice_grime" ) != std::string::npos,
	       "A MONEY: the emitted body reads `curv` in BOTH signs -- positive for the edge mask, "
	       "negative for the crevice mask, which IS the composition the census found models will "
	       "not author unprompted" );
	Check( docAfter.find( "occlusion(0.08)" ) != std::string::npos,
	       "A MONEY: the occlusion radius is a NUMERIC LITERAL -- a `param`-bound radius compiles to "
	       "the DynR twin, which reads the neutral fallback on every triangle mesh and would "
	       "silently delete the cavity term (ExpressionEval.h's literalRadiusArg)" );
	// THE HUMAN-EDITABILITY CONTRACT: this verb's own output must obey the
	// rule the skills teach, or the worked example a model copies is wrong.
	Check( docAfter.find( "min " ) != std::string::npos && docAfter.find( "max " ) != std::string::npos &&
	       docAfter.find( "step " ) != std::string::npos && docAfter.find( "label " ) != std::string::npos,
	       "A MONEY: every emitted `param` carries min/max/step/label metadata -- the verb's own "
	       "output follows the human-editability contract it exists to teach" );
	Check( docAfter.find( "\tseed" ) != std::string::npos, "A: ...and a `seed` line for per-instance jitter" );
	// The two untouched materials are untouched.
	Check( docAfter.find( "rd pnt_bronze" ) != std::string::npos,
	       "A: the other two materials keep their own flat colour -- ONE material was worn, not all "
	       "three" );

	Check( pJob->GetScene() != nullptr, "A: the rewritten document still derives" );

	// It renders, non-black, with no diagnostics.
	{
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "A: the rewritten scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0, "A: ...and is non-black" );
	}
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( docAfter );
		bool anyError = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
		Check( !anyError,
		       "A MONEY: the rewritten document validates with ZERO error diagnostics -- the "
		       "generated expression bodies really compile in the VM, not merely parse as text" );
	}

	// ---- A2: BAND AROUND WHAT IS ALREADY THERE, numerically -------------
	{
		bool okR = false, okG = false, okB = false;
		const double br = ParamValueInChunk( docAfter, r.colorPainter, "base_r", okR );
		const double bg = ParamValueInChunk( docAfter, r.colorPainter, "base_g", okG );
		const double bb = ParamValueInChunk( docAfter, r.colorPainter, "base_b", okB );
		Check( okR && okG && okB, "A2: the three base-colour params are readable out of the chunk" );
		Check( std::fabs( br - 0.42 ) < 1e-9 && std::fabs( bg - 0.28 ) < 1e-9 &&
		       std::fabs( bb - 0.14 ) < 1e-9,
		       "A2 MONEY: base_r/g/b are EXACTLY the authored `pnt_bronze` 0.42 0.28 0.14 -- the "
		       "composition is banded around the colour that was already there, never a colour this "
		       "verb invented" );
		Check( std::fabs( r.baseR - 0.42 ) < 1e-9 && std::fabs( r.baseG - 0.28 ) < 1e-9 &&
		       std::fabs( r.baseB - 0.14 ) < 1e-9,
		       "A2: ...and the result struct reports the same three numbers" );

		bool okBase = false, okLo = false, okHi = false;
		const double rBase = ParamValueInChunk( docAfter, r.roughnessPainter, "rough_base", okBase );
		const double rLo   = ParamValueInChunk( docAfter, r.roughnessPainter, "rough_polished", okLo );
		const double rHi   = ParamValueInChunk( docAfter, r.roughnessPainter, "rough_crusted", okHi );
		Check( okBase && okLo && okHi, "A2: the three roughness params are readable out of the chunk" );
		Check( std::fabs( rBase - 0.25 ) < 1e-9,
		       "A2 MONEY: rough_base is EXACTLY the authored 0.25" );
		Check( std::fabs( r.previousRoughness - 0.25 ) < 1e-12,
		       "A2: ...and the result struct reports the constant it banded around" );
		// vary_material's OWN band rule (VaryBandFor_): 0.7x .. 1.4x below 1.
		// Pinned numerically, not merely as an inequality, so a private
		// second band rule growing here is caught.
		Check( std::fabs( rLo - 0.25 * 0.7 ) < 1e-9 && std::fabs( rHi - 0.25 * 1.4 ) < 1e-9,
		       "A2 MONEY: the roughness band is vary_material's own VaryBandFor_ rule (0.7x .. 1.4x "
		       "of 0.25), SHARED rather than re-derived -- two verbs cannot grow two ideas of a safe "
		       "roughness band" );
	}

	// ---- A3: THE SIGNAL DRIVES IT ---------------------------------------
	{
		IPainterManager* pm = pJob->GetPainters();
		IPainter* colourField = pm ? pm->GetItem( r.colorPainter.c_str() ) : nullptr;
		Check( colourField != nullptr, "A3: the minted colour painter resolved in the live manager" );
		if( colourField ) {
			const double convex = LumaOf( colourField->GetColor( ProbeHit(  1.5 ) ) );
			const double flat   = LumaOf( colourField->GetColor( ProbeHit(  0.0 ) ) );
			const double concav = LumaOf( colourField->GetColor( ProbeHit( -1.5 ) ) );
			std::printf( "    A3: colour luma  convex %.4f  flat %.4f  concave %.4f\n",
			             convex, flat, concav );
			Check( convex > flat + 1e-4,
			       "A3 MONEY: a CONVEX hit comes back LIGHTER than a flat one at the SAME world "
			       "point -- the edge mask is genuinely driven by positive `curv`, with the fbm "
			       "breakup held constant across the three probes so nothing else can explain it" );
			Check( concav < flat - 1e-4,
			       "A3 MONEY: a CONCAVE hit comes back DARKER than flat -- the crevice mask is "
			       "driven by negative `curv`. Together these two pin the SIGN CONVENTION the "
			       "descriptor states, which is the one thing a mask built from `P.z` can never "
			       "reproduce" );
		}

		IScalarPainterManager* sm = pJob->GetScalarPainters();
		IScalarPainter* roughField = sm ? sm->GetItem( r.roughnessPainter.c_str() ) : nullptr;
		Check( roughField != nullptr, "A3: the minted roughness painter resolved in the live manager" );
		if( roughField ) {
			const double convex = roughField->GetValuesAt( ProbeHit(  1.5 ) ).v[0];
			const double flat   = roughField->GetValuesAt( ProbeHit(  0.0 ) ).v[0];
			const double concav = roughField->GetValuesAt( ProbeHit( -1.5 ) ).v[0];
			std::printf( "    A3: roughness    convex %.4f  flat %.4f  concave %.4f\n",
			             convex, flat, concav );
			Check( convex < flat - 1e-4,
			       "A3 MONEY: a CONVEX hit is SMOOTHER -- a rubbed edge is polished, which is what "
			       "the composition claims" );
			Check( concav > flat + 1e-4,
			       "A3 MONEY: a CONCAVE hit is ROUGHER -- crusted crevice. The colour and roughness "
			       "chunks read the SAME two masks, so they cannot disagree about where the wear is" );
			const double lo = 0.25 * 0.7, hi = 0.25 * 1.4;
			Check( convex >= lo - 1e-9 && concav <= hi + 1e-9 &&
			       flat >= lo - 1e-9 && flat <= hi + 1e-9,
			       "A3: every probe lands INSIDE the band the emitted params advertise -- the clamps "
			       "on the two masks are what make that metadata true rather than decorative" );
		}
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestSelection()
{
	std::printf( "B: selection -- `material` overrides, and ties break lexicographically\n" );

	// (1) A NAMED material overrides the most-prominent pick.
	{
		const std::string tmp = TempPath( "addwear_b1.RISEscene" );
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "B1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear( "mat_c" );
			Check( r.ok && r.applied && r.material == "mat_c",
			       std::string( "B1 MONEY: `material` takes the named one, not the most prominent -- " ) +
			       r.message );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// (2) TWO equally-used materials: the LEXICOGRAPHIC tie-break decides,
	//     not document position -- so reordering two equally-bound chunks
	//     cannot silently change which one a bare call takes.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += Ggx( "zeta", "pnt_bronze", "0.3" );
		body += Ggx( "alpha", "pnt_bronze", "0.3" );
		body += Obj( "o1", "blob", "zeta", -1 );
		body += Obj( "o2", "blob", "alpha", 1 );
		const std::string tmp = TempPath( "addwear_b2.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "B2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
			Check( r.ok && r.applied && r.material == "alpha",
			       std::string( "B2 MONEY: the tie between two 1-object materials breaks "
			                    "LEXICOGRAPHICALLY (`alpha`), not by document order (`zeta` is "
			                    "first) -- " ) + r.message );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

static void TestLambertianColourOnly()
{
	std::printf( "B3: a material with NO microsurface gets the colour half only -- not a refusal\n" );
	std::string body = Preamble();
	body += SdfBlob( "blob" );
	body += "lambertian_material\n{\n\tname mat_flat\n\treflectance pnt_bronze\n}\n\n";
	body += Obj( "o1", "blob", "mat_flat", 0 );
	const std::string tmp = TempPath( "addwear_b3.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "B3: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
	Check( r.ok && r.applied, std::string( "B3: applied -- " ) + r.message );
	Check( r.material == "mat_flat" && r.colorSlot == "reflectance",
	       "B3: it rebound lambertian's `reflectance`" );
	Check( r.roughnessSlots.empty() && r.roughnessPainter.empty(),
	       "B3 MONEY: NO roughness chunk was minted -- the microsurface half is opportunistic, never "
	       "part of qualification, so a lambertian is a perfectly good colour-wear target rather "
	       "than a refusal" );
	const std::string doc = sess->ReadDocument();
	Check( doc.find( "scalar_painter" ) == std::string::npos,
	       "B3: ...and no scalar_painter chunk is in the document at all" );
	Check( doc.find( "reflectance " + r.colorPainter ) != std::string::npos,
	       "B3: the rebind is real, read back out of the document" );
	Check( pJob->GetScene() != nullptr, "B3: the rewritten document still derives" );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestRoughnessZeroSentinel()
{
	std::printf( "B4: a material authored with a literal roughness of 0.0 still gets BOTH halves\n" );
	std::string body = Preamble();
	body += SdfBlob( "blob" );
	body += Ggx( "mat_mirror", "pnt_bronze", "0.0" );
	body += Obj( "o1", "blob", "mat_mirror", 0 );
	const std::string tmp = TempPath( "addwear_b4.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "B4: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
	Check( r.ok && r.applied, std::string( "B4: applied -- " ) + r.message );
	Check( r.material == "mat_mirror" && r.colorSlot == "rd", "B4: it rebound the colour slot" );
	Check( r.roughnessSlots.size() == 2 &&
	       r.roughnessSlots[0] == "alphax" && r.roughnessSlots[1] == "alphay",
	       "B4 MONEY: a material authored with a literal roughness of 0.0 (a perfect mirror) is a "
	       "FOUND constant, not an absent one -- both ggx roughness slots were rebound, exactly as "
	       "any other flat-roughness material would be" );
	Check( !r.roughnessPainter.empty(),
	       "B4 MONEY: a roughness (scalar_painter) chunk WAS minted -- roughness 0.0 must never be "
	       "conflated with \"no roughness slot found\", which is what a `roughness > 0.0` found-check "
	       "would do" );
	Check( std::fabs( r.previousRoughness - 0.0 ) < 1e-12,
	       "B4: the result struct reports the authored constant, 0.0" );

	const std::string doc = sess->ReadDocument();
	Check( doc.find( "scalar_painter" ) != std::string::npos,
	       "B4: ...and the scalar_painter chunk really is in the document" );

	bool okBase = false, okLo = false, okHi = false;
	const double rBase = ParamValueInChunk( doc, r.roughnessPainter, "rough_base", okBase );
	const double rLo   = ParamValueInChunk( doc, r.roughnessPainter, "rough_polished", okLo );
	const double rHi   = ParamValueInChunk( doc, r.roughnessPainter, "rough_crusted", okHi );
	Check( okBase && okLo && okHi, "B4: the three roughness params are readable out of the chunk" );
	Check( std::fabs( rBase - 0.0 ) < 1e-9, "B4: rough_base is EXACTLY the authored 0.0" );
	// VaryBandFor_'s own degenerate-band fallback (AgentSession.cpp ~33661-33664):
	// the primary band collapses to zero width at roughness 0.0 (0.7x and 1.4x of
	// 0 are both 0), so the function falls back to its floor -- lo=0.001,
	// hi=0.041 -- rather than emitting an inverted or zero-width band.  This is
	// the SAME shared rule vary_material uses; pinned numerically so a future
	// change to it is caught here too.
	Check( rLo > 0.0 && rHi > rLo,
	       "B4 MONEY: the emitted band is neither zero-width nor inverted for a roughness-0.0 "
	       "material -- VaryBandFor_'s floor is doing exactly the job this material needs" );
	Check( std::fabs( rLo - 0.001 ) < 1e-9 && std::fabs( rHi - 0.041 ) < 1e-9,
	       "B4: the degenerate-band floor's exact numbers (0.001 .. 0.041), matching VaryBandFor_'s "
	       "own fallback rule for a roughness of 0.0" );

	Check( pJob->GetScene() != nullptr, "B4: the rewritten document still derives" );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestDeterminism()
{
	std::printf( "C: determinism -- two runs from the same input produce byte-identical output\n" );
	const std::string tmpA = TempPath( "addwear_c1.RISEscene" );
	const std::string tmpB = TempPath( "addwear_c2.RISEscene" );
	std::string first, second;

	for( int pass = 0; pass < 2; ++pass ) {
		const std::string& tmp = pass ? tmpB : tmpA;
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "C: fixture derives" );
		if( !pJob ) return;
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
		Check( r.ok && r.applied, "C: applied" );
		( pass ? second : first ) = sess->ReadDocument();
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
	}

	Check( !first.empty() && first == second,
	       "C MONEY: the two documents are BYTE-IDENTICAL -- every field scale and the `seed` are "
	       "hashed from the MATERIAL NAME (FNV-1a), so there is no clock and no PRNG state in this "
	       "verb's output" );
}

static void ExpectRefusal( const char* label, const std::string& body,
                           const std::string& expectSubstr,
                           const std::string& material = std::string() )
{
	const std::string tmp = TempPath( ( std::string( "addwear_ref_" ) + label + ".RISEscene" ).c_str() );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, std::string( "D(" ) + label + "): fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string before = sess->ReadDocument();
	const Agent::AgentSession::AgentAddWearResult r = sess->AddWear( material );
	Check( !r.ok && !r.applied && r.status.empty(),
	       std::string( "D(" ) + label + "): REFUSED pre-commit (ok=false, empty status)" );
	Check( r.message.find( expectSubstr ) != std::string::npos,
	       std::string( "D(" ) + label + "): the message names THIS rule (\"" + expectSubstr +
	       "\") -- got: " + r.message );
	Check( sess->ReadDocument() == before,
	       std::string( "D(" ) + label + "): the document is BYTE-IDENTICAL afterwards" );
	Check( r.colorPainter.empty() && r.roughnessPainter.empty() && r.colorSlot.empty() &&
	       r.roughnessSlots.empty(),
	       std::string( "D(" ) + label + "): it reports no chunk and no rebind (a caller that "
	       "believed them would go looking for something that does not exist)" );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestRefusals()
{
	std::printf( "D: refusals -- each specific, each non-mutating\n" );

	// (1) NOTHING QUALIFIES: the only material's colour already varies.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += "perlin3d_painter\n{\n\tname pnt_noise\n\tcolora pnt_bronze\n\tcolorb pnt_spec\n}\n\n";
		body += Ggx( "mat_v", "pnt_noise", "0.3" );
		body += Obj( "o1", "blob", "mat_v", 0 );
		ExpectRefusal( "nothing-qualifies", body, "no material in this document is a flat, readable colour" );
	}

	// (2) A NAMED material whose colour already varies -- the SPECIFIC rule,
	//     not the generic nothing-qualifies text, because the two need
	//     different corrections.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += "perlin3d_painter\n{\n\tname pnt_noise\n\tcolora pnt_bronze\n\tcolorb pnt_spec\n}\n\n";
		body += Ggx( "mat_v", "pnt_noise", "0.3" );
		body += Ggx( "mat_ok", "pnt_bronze", "0.3" );
		body += Obj( "o1", "blob", "mat_v", -1 );
		body += Obj( "o2", "blob", "mat_ok", 1 );
		ExpectRefusal( "already-varying", body, "its colour already varies", "mat_v" );
	}

	// (3) ALREADY WORN: the material's roughness slot already reads `curv`,
	//     so a second pass would stack two wear layers.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += "scalar_painter\n{\n\tname sp_worn\n\tparam k 3.0\n"
		        "\texpression clamp(-curv*k + 0.5, 0.05, 0.9)\n}\n\n";
		body += Ggx( "mat_worn", "pnt_bronze", "sp_worn" );
		body += Obj( "o1", "blob", "mat_worn", 0 );
		ExpectRefusal( "already-worn", body, "already binds an expression that reads `curv`", "mat_worn" );
		// ...and it is not silently taken by a BARE call either.
		ExpectRefusal( "already-worn-bare", body,
		               "no material in this document is a flat, readable colour" );
	}

	// (4) PLANAR-ONLY GEOMETRY.  Every object bound to the material sits on
	//     a box, where `curv` is 0 everywhere a ray can land -- the whole
	//     composition would render the flat colour it started from, which is
	//     the silent no-op this refusal exists to prevent.
	{
		std::string body = Preamble();
		body += "box_geometry\n{\n\tname slab\n\twidth 1\n\theight 1\n\tdepth 1\n}\n\n";
		body += Ggx( "mat_box", "pnt_bronze", "0.3" );
		body += Obj( "o1", "slab", "mat_box", 0 );
		ExpectRefusal( "planar-only", body, "planar geometry", "mat_box" );
		ExpectRefusal( "planar-only-bare", body,
		               "no material in this document is a flat, readable colour" );
	}

	// (5) A NAMED material that does not exist at all.
	{
		std::string body = SceneThreeMaterials();
		ExpectRefusal( "unknown-name", body, "no chunk named", "not_a_thing" );
	}

	// (6) A NAMED chunk that EXISTS but carries no colour slot this can read
	//     -- a geometry chunk.  Distinct message from (5).
	{
		std::string body = SceneThreeMaterials();
		ExpectRefusal( "wrong-kind", body, "carries no colour slot this can read", "blob" );
	}
}

static void TestUndo()
{
	std::printf( "E: undo -- ONE step restores the pre-verb document EXACTLY\n" );
	const std::string tmp = TempPath( "addwear_undo.RISEscene" );
	Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
	Check( pJob != nullptr, "E: fixture derives" );
	if( !pJob ) return;

	{
		QuietController c( *pJob );
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		sess->AttachController( &c );

		const std::string before = sess->ReadDocument();
		const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
		Check( r.ok && r.applied, std::string( "E: applied through the controller -- " ) + r.message );
		const std::string after = sess->ReadDocument();
		Check( after != before, "E: the controller-attached commit really changed the document" );

		c.Undo();
		Check( sess->ReadDocument() == before,
		       "E MONEY: ONE Undo() restores the pre-verb document BYTE-EXACTLY -- TWO painter "
		       "inserts and THREE slot rebinds are one undoable unit, so undo can never strand a "
		       "material pointing at a chunk that is gone" );
		c.Redo();
		Check( sess->ReadDocument() == after, "E: Redo() reinstalls the post-verb document" );

		sess->AttachController( nullptr );
		sess.reset();
	}
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestAutonomyAndAuthority()
{
	std::printf( "F: autonomy + authority -- Read refuses, Propose refuses with its own message, "
	             "External has no staged form\n" );

	const std::string tmp = TempPath( "addwear_autonomy.RISEscene" );

	// (1) READ autonomy: the dispatcher's deny-by-default gate refuses the
	//     verb BEFORE it reaches AgentSession.
	{
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "F1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Read );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"add_wear\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "F1: response parses" );
			Check( env.has( "error" ),
			       "F1 MONEY: add_wear is REFUSED under Read autonomy -- it is not on the read-safe "
			       "allowlist, so the deny-by-default gate catches it without any per-verb code" );
			const std::string readResp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"read_document\",\"params\":{}}" );
			Agent::JsonValue readEnv; std::string rerr;
			Check( Agent::JsonParse( readResp, readEnv, rerr ) &&
			       readEnv.get( "result" ).get( "document" ).asString() == before,
			       "F1: the document is BYTE-IDENTICAL after the Read-autonomy refusal" );
		}
	}

	// (2) PROPOSE autonomy: refused too, with the Propose-SPECIFIC message.
	{
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "F2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Propose );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"add_wear\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "F2: response parses" );
			Check( env.has( "error" ), "F2: refused under Propose autonomy as well" );
			const std::string msg = env.get( "error" ).get( "message" ).asString();
			Check( msg.find( "add_wear" ) != std::string::npos, "F2: the refusal NAMES the verb" );
			Check( msg.find( "--agent-autonomy=propose" ) != std::string::npos &&
			       msg.find( "--agent-autonomy=commit" ) != std::string::npos,
			       "F2 MONEY: the Propose refusal is the verb's OWN message -- truthful about the "
			       "current posture and about commit being the real escape hatch, not the generic "
			       "Read-flavoured fallback" );
		}
	}

	// (3) EXTERNAL authority: refused, document byte-identical, and the
	//     message names the staged steps that DO exist.
	{
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "F3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess =
				Agent::AgentSession::WrapJob( pJob, Agent::AgentAuthority::External );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
			Check( !r.ok && !r.applied, "F3: an External-authority session cannot commit this verb" );
			Check( r.message.find( "no staged-proposal form" ) != std::string::npos,
			       "F3 MONEY: the refusal states the SAME reason vary_material gives -- ONE composite "
			       "document swap is no AgentProposalKind an Owner could approve card-by-card -- "
			       "rather than inventing a different staging shape" );
			Check( r.message.find( "insert_chunk" ) != std::string::npos &&
			       r.message.find( "propose_patch" ) != std::string::npos,
			       "F3: ...and names the staged steps that DO exist, so the refusal is actionable" );
			Check( sess->ReadDocument() == before, "F3: the document is byte-identical" );
			// F3 reaches this refusal AFTER the candidate is fully composed, so
			// it is the case that proves the result fields are published on the
			// COMMIT, not on the plan.
			Check( r.colorPainter.empty() && r.roughnessPainter.empty() && r.colorSlot.empty(),
			       "F3 MONEY: a refusal that happens AFTER the candidate was composed still reports "
			       "no painter and no rebind -- those fields describe the document, never a "
			       "discarded plan" );
			Check( r.material == "mat_b" && r.qualifyingMaterials == 3,
			       "F3: ...while `material`/`qualifying` stay set, because those describe the "
			       "document as it stands and are true either way" );
			sess.reset();
			pJob->release();
		}
	}
	std::remove( tmp.c_str() );
}

static void TestNote()
{
	std::printf( "G: the design note -- fires exactly on the predicate, and NAMES the verb\n" );

	auto hasCode = []( const std::vector<Agent::AgentDiagnostic>& d, const char* code )
		-> const Agent::AgentDiagnostic* {
		for( const Agent::AgentDiagnostic& e : d ) if( e.code == code ) return &e;
		return nullptr;
	};
	const char* const kCode = "DESIGN_UNWORN_MATERIALS";

	// (1) THREE candidates -> FIRES, and names the verb + the material.
	{
		const std::string doc = SceneThreeMaterials();
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( doc );
		const Agent::AgentDiagnostic* d = hasCode( diags, kCode );
		Check( d != nullptr, "G1: three flat-colour materials on curved geometry FIRES" );
		if( d ) {
			Check( d->severity == Agent::AgentDiagnostic::Severity::Info,
			       "G1: it is an Info-severity ADVISORY, not a correctness problem" );
			Check( d->message.find( "add_wear" ) != std::string::npos,
			       "G1 MONEY: the clause NAMES THE VERB -- the 2026-08-29 census measured descriptor "
			       "text plus a worked example at 1/6 adoption, so the note's whole job is to state "
			       "a call" );
			Check( d->message.find( "NO ARGUMENTS" ) != std::string::npos,
			       "G1: ...and states the zero-argument form, the lowest-friction one" );
			Check( d->message.find( "mat_b" ) != std::string::npos,
			       "G1 MONEY: it names the SAME material a bare call takes -- note and verb read one "
			       "shared predicate, so the note cannot advertise a call that edits something else" );
			Check( d->message.find( "curv" ) != std::string::npos,
			       "G1: ...and names the signal, so a model that wants to hand-author it can" );
			Check( d->message.find( "REFUSES" ) != std::string::npos,
			       "G1: ...and is honest about the refusal, so trying it is knowably free" );
			Check( d->message.find( "ignore and do not churn" ) != std::string::npos,
			       "G1: ...and carries its own anti-churn escape" );

			const std::string note = Agent::AgentSession::ComputeDesignNote( doc );
			Check( note.find( d->message ) != std::string::npos,
			       "G1 MONEY: the diagnostic message appears BYTE-IDENTICALLY inside the "
			       "render-result note -- one shared formatter, two carriers, so they cannot drift" );
		}
	}

	// (2) TWO candidates -> SILENT.  The gate is three.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += Ggx( "m1", "pnt_bronze", "0.3" );
		body += Ggx( "m2", "pnt_bronze", "0.2" );
		body += Obj( "o1", "blob", "m1", -1 );
		body += Obj( "o2", "blob", "m2", 1 );
		Check( hasCode( Agent::AgentSession::ValidateText( body ), kCode ) == nullptr,
		       "G2 MONEY: TWO candidates does NOT fire -- the gate is three, and a note that fired "
		       "on every small scene would be noise" );
	}

	// (3) PLANAR-ONLY geometry -> SILENT even at three materials.  The note
	//     must not ask for a mask that would render nothing.
	{
		std::string body = Preamble();
		body += "box_geometry\n{\n\tname slab\n\twidth 1\n\theight 1\n\tdepth 1\n}\n\n";
		body += Ggx( "m1", "pnt_bronze", "0.3" );
		body += Ggx( "m2", "pnt_bronze", "0.2" );
		body += Ggx( "m3", "pnt_bronze", "0.4" );
		body += Obj( "o1", "slab", "m1", -1 );
		body += Obj( "o2", "slab", "m2", 0 );
		body += Obj( "o3", "slab", "m3", 1 );
		Check( hasCode( Agent::AgentSession::ValidateText( body ), kCode ) == nullptr,
		       "G3 MONEY: three flat materials on BOX geometry does NOT fire -- `curv` is 0 "
		       "everywhere a ray can land there, so advertising the call would be advertising a "
		       "no-op. The note and the verb share the geometry clause, not just the colour one" );
	}

	// (4) SELF-DISARM: after the verb runs, the document drops below the
	//     gate and the note goes quiet -- the fired-forever failure
	//     materials-realism item 1 found in the OLD binary disarms.
	{
		const std::string tmp = TempPath( "addwear_g4.RISEscene" );
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "G4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Check( hasCode( Agent::AgentSession::ValidateText( sess->ReadDocument() ), kCode ) != nullptr,
			       "G4: the note fires before the call" );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
			Check( r.ok && r.applied, "G4: the verb applied" );
			Check( hasCode( Agent::AgentSession::ValidateText( sess->ReadDocument() ), kCode ) == nullptr,
			       "G4 MONEY: the note STOPS firing on the document the verb just produced -- the "
			       "worn material leaves the candidate set (clause (d): it now reads `curv`), which "
			       "drops the count below the gate. The predicate self-disarms as work lands rather "
			       "than nagging forever" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

static void TestWireSurface()
{
	std::printf( "H: wire surface -- RPC dispatch, chat-codec table, MCP advertised AND routable\n" );

	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "add_wear" ) != std::string::npos,
		       "H: the verb is declared in the shared kToolDefs table (so every provider codec "
		       "carries it -- one table, four formatters)" );
	}

	const std::string tmp = TempPath( "addwear_rpc.RISEscene" );
	Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
	Check( pJob != nullptr, "H: fixture derives" );
	if( !pJob ) return;

	// MCP: ADVERTISED and ROUTABLE.  The 1ed4e7c3 lesson is that the adapter
	// keeps two independent lists (BuildToolsList and IsKnownToolName) and a
	// verb can land in one but not the other -- advertised, and answering
	// -32601 to every call.
	{
		std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit );

		Agent::JsonValue listEnv; std::string lerr;
		Check( Agent::JsonParse( mcp.HandleLine(
		           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\",\"params\":{}}" ),
		       listEnv, lerr ), "H: tools/list parses" );
		bool advertised = false;
		const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
		for( std::size_t i = 0; i < tools.size(); ++i )
			if( tools.at( i ).get( "name" ).asString() == "add_wear" ) advertised = true;
		Check( advertised, "H MONEY: tools/list ADVERTISES add_wear" );

		Agent::JsonValue callEnv; std::string cerr;
		Check( Agent::JsonParse( mcp.HandleLine(
		           "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
		           "\"params\":{\"name\":\"add_wear\",\"arguments\":{}}}" ),
		       callEnv, cerr ), "H: tools/call parses" );
		const bool disowned = callEnv.has( "error" ) &&
		                      callEnv.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
		Check( !disowned,
		       "H MONEY: tools/call ROUTES add_wear (not -32601) -- the two-list-drift bug 1ed4e7c3 "
		       "fixed for build_element/place_element cannot recur for this verb" );
	}

	pJob->release();
	std::remove( tmp.c_str() );

	// JSON-RPC dispatch, on a FRESH job (the MCP block above owned its own
	// session and mutated the document).
	{
		const std::string tmp2 = TempPath( "addwear_rpc2.RISEscene" );
		Job* pJob2 = LoadScene( SceneThreeMaterials(), tmp2 );
		Check( pJob2 != nullptr, "H: rpc fixture derives" );
		if( pJob2 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob2 );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"add_wear\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H: the response parses" );
			const Agent::JsonValue& result = env.get( "result" );
			Check( result.get( "applied" ).asBool(), "H: the RPC form applied the rewrite" );
			Check( result.get( "material" ).asString() == "mat_b", "H: ...and echoes the material" );
			Check( result.get( "colorSlot" ).asString() == "rd", "H: ...and the colour slot" );
			Check( result.get( "roughSlots" ).isArray() && result.get( "roughSlots" ).size() == 2,
			       "H: ...and the microsurface slots it rebound" );
			Check( !result.get( "painter" ).asString().empty() &&
			       !result.get( "roughPainter" ).asString().empty(),
			       "H: ...and both painters it minted" );
			Check( result.get( "geometry" ).asString() == "sdf_geometry",
			       "H: ...and the geometry family that makes the signal read" );
			Check( result.get( "baseColor" ).isArray() && result.get( "baseColor" ).size() == 3,
			       "H: ...and the base colour it banded around" );
			pJob2->release();
			std::remove( tmp2.c_str() );
		}
	}

	// A REFUSAL comes back as a SUCCESSFUL JSON-RPC response with ok=false --
	// not an error envelope -- because "nothing here qualifies" is an answer.
	{
		std::string body = Preamble();
		body += "box_geometry\n{\n\tname slab\n\twidth 1\n\theight 1\n\tdepth 1\n}\n\n";
		body += Ggx( "mat_box", "pnt_bronze", "0.3" );
		body += Obj( "o1", "slab", "mat_box", 0 );
		const std::string tmp3 = TempPath( "addwear_rpc3.RISEscene" );
		Job* pJob3 = LoadScene( body, tmp3 );
		Check( pJob3 != nullptr, "H-refuse: fixture derives" );
		if( pJob3 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob3 );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"add_wear\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H-refuse: response parses" );
			Check( !env.has( "error" ),
			       "H-refuse MONEY: a pre-commit refusal is a SUCCESSFUL response, not a JSON-RPC "
			       "error -- \"nothing here qualifies\" is an answer, not a malformed call" );
			Check( !env.get( "result" ).get( "ok" ).asBool() &&
			       env.get( "result" ).get( "status" ).asString().empty(),
			       "H-refuse: ok=false with an EMPTY status, so a caller branches on `applied`" );
			Check( !env.get( "result" ).get( "message" ).asString().empty(),
			       "H-refuse: ...and the reason rides in `message`" );
			pJob3->release();
			std::remove( tmp3.c_str() );
		}
	}
}

//----------------------------------------------------------------------
// Condition M (2026-08-30): the "emissive-on-opaque-shell" translucency
// fake -- DESIGN_ENCLOSED_LIGHT_OPAQUE_SHELL.  A sibling design-note
// condition to L (both ride the SAME ComputeDesignNoteConditionsFromDoc_
// scan and the same ValidateText/ComputeDesignNote carriers this file
// already exercises for L), so its coverage lives in this file too even
// though there is no `add_wear`-style verb for it to test alongside --
// condition M is note/diagnostic-only.
//
// Cases, mirroring condition L's TestNote coverage:
//   (a) opaque pbr-family shell + interior omni_light + a spatially-
//       VARYING `emissive` -> fires, BOTH sentences.
//   (b) same shell + light, no `emissive` bound at all -> fires, first
//       sentence only.
//   (c) SELF-DISARM: the shell is `translucent_material` -> silent.
//   (d) no positional light in the document at all (only the Preamble's
//       directional key light) -> silent.
//   (e) the "shell" is a scene-encompassing box that also contains the
//       camera (a room, not a lantern) -> silent.
//   (f) a small lambertian_luminaire_material "flame" sits at the SAME
//       point as the light, inside a bigger opaque shell -> the flame is
//       never flagged (it is an emitter, excluded from the opaque set by
//       the same rule that excludes it from condition I's), the outer
//       shell is.
//   (g) P1 coverage: a genuine sdf_geometry shell (a single sphere part)
//       with an interior light -> fires, exactly like the analytic-kind
//       shells above.
//   (h) THE P1 REGRESSION: a thin, elongated sdf_geometry cylinder part
//       (radius 0.05, half-height 3) with a light 2 units off its SIDE
//       (laterally, off the thin radius) -> does NOT fire.  Originally a
//       regression against the pre-fix SDFGeometryLocalBounds_, which
//       broadcast the part's isotropic reach radius (~3.0) onto every axis
//       and would have falsely claimed containment.  That hand-rolled
//       reader is GONE (2026-08-30: condition M reads the derived scene),
//       so (h) and (h2) now pin the SAME per-axis / signed-scale behaviour
//       through the REAL SDFGeometry::ComputeBounds -- which is the point:
//       the property is a fact about the engine, not about a port of it.
//   (i) SMALLEST-VOLUME TIE-BREAK: two nested opaque box shells both
//       enclose the light -> the finding names the SMALLER (inner) one,
//       never the outer.
//   (j) an analytic-kind shell beyond box_geometry (sphere_geometry) also
//       fires.
//   (k) THE MEASURED BLIND SPOT (2026-08-30): a multi-piece element -- a
//       container root, an opaque shell with `parent <root>`, and a
//       `shape_light` with `parent <root>` inside it -> fires, names the
//       shell.  Impossible before condition M read the derived scene: the
//       document-side scan excluded every `parent`-bearing object and every
//       parented area light, which is EVERY piece of every element
//       `build_element` writes.  Carries M13 too -- the shape_light's own
//       derived emissive object trivially contains its own centre and must
//       never be named as the shell.  Shell and light carry DIFFERENT
//       non-zero local offsets (not both (0,0,0)) so the fixture actually
//       requires both kinds' parent composition to run with the right sign;
//       (k2) is its companion negative -- mirroring the light's local
//       offset composes to a world point just outside the shell's box, and
//       must NOT fire.
//   (l) THE GEOMETRY-KIND GAP (2026-08-30): a `lathe_geometry` vessel
//       around an interior omni -> fires.  lathe was outside the old
//       analytic allowlist entirely, so no lathe shell could ever be seen.
//   (m)/(n) THE UNBOUNDED-SENTINEL REGRESSION (P2-1, 2026-08-30): an
//       axis-aligned and a rotated `infiniteplane_geometry` (opaque
//       material) with a light above it -> silent in both.  The
//       box-usability filter must reject the plane's +-DBL_MAX bbox via an
//       explicit sentinel-magnitude check, not merely rely on `hi - lo`
//       overflowing to +inf.
//----------------------------------------------------------------------

//! `ggx_material` with an explicit (possibly empty) `emissive` binding.
static std::string GgxEmissive( const std::string& name, const std::string& rd,
                                const std::string& alpha, const std::string& emissive )
{
	std::string s = "ggx_material\n{\n\tname " + name + "\n\trd " + rd + "\n\trs pnt_spec\n"
	                "\talphax " + alpha + "\n\talphay " + alpha + "\n\tior 1.5\n\textinction 0.0\n";
	if( !emissive.empty() ) s += "\temissive " + emissive + "\n";
	s += "}\n\n";
	return s;
}

static std::string Box( const std::string& name, double size )
{
	char buf[64];
	std::snprintf( buf, sizeof( buf ), "%g", size );
	return "box_geometry\n{\n\tname " + name + "\n\twidth " + buf + "\n\theight " + buf +
	       "\n\tdepth " + buf + "\n}\n\n";
}

static std::string OmniAtOrigin( const std::string& name )
{
	return "omni_light\n{\n\tname " + name + "\n\tpower 5.0\n\tcolor 1 1 1\n\tposition 0 0 0\n}\n\n";
}

static std::string OmniAt( const std::string& name, double x, double y, double z )
{
	char buf[128];
	std::snprintf( buf, sizeof( buf ), "%g %g %g", x, y, z );
	return "omni_light\n{\n\tname " + name + "\n\tpower 5.0\n\tcolor 1 1 1\n\tposition " +
	       buf + "\n}\n\n";
}

//! A single-sphere-part sdf_geometry -- a genuine sdf SHELL (as opposed to
//! SdfBlob's dissolved creature), for condition M's (g) coverage: the local-
//! bounds reader must handle sdf_geometry as an enclosure candidate exactly
//! like the analytic allowlist kinds.
static std::string SdfSphereShell( const std::string& name, double radius )
{
	char buf[64];
	std::snprintf( buf, sizeof( buf ), "%g", radius );
	return "sdf_geometry\n{\n\tname " + name + "\n"
	       "\tpart sphere union 0   0 0 0   0 0 0   1 1 1   " + buf + " 0 0   0\n}\n\n";
}

//! P1 regression fixture (review-round M): ONE thin, elongated sdf_geometry
//! part -- a cylinder of radius 0.05 and half-height 3, axis-aligned along
//! local Y, no rotation.  The pre-fix SDFGeometryLocalBounds_ broadcast
//! SDFPartReachRadius_'s ISOTROPIC envelope radius (sqrt(0.05^2+3^2) ~= 3.0)
//! onto every axis, so a point 2 units off the cylinder's THIN side (radius
//! 0.05) still fell inside the resulting ~3x3x3 cube -- a false "enclosed"
//! claim.  The fixed reader keeps radius 0.05 on X/Z and only extends +-3 on
//! Y, so the same point is correctly outside.
static std::string SdfThinCylinderShell( const std::string& name )
{
	return "sdf_geometry\n{\n\tname " + name + "\n"
	       "\tpart cylinder union 0   0 0 0   0 0 0   1 1 1   0.05 3 0   0\n}\n\n";
}

//! P1 regression fixture (convergence round on 49718c7e): a roundcone is the
//! ONE primitive whose local box is asymmetric about the origin on Y
//! (ry0 = min(-a, c-b), ry1 = max(a, c+b) -- here [-0.1, 3.1] for
//! a=b=0.1, c=3), and a NEGATIVE per-part scale component is a legitimate
//! mirroring construct the parser preserves.  scale = (1,-1,1) reflects the
//! true bound to [-3.1, 0.1]; an abs()-scale corner transform leaves it at
//! [-0.1, 3.1] -- shifted to the WRONG side of the origin, capable of a
//! false "enclosed" claim for a light the mirrored geometry never wraps.
static std::string SdfMirroredRoundconeShell( const std::string& name )
{
	return "sdf_geometry\n{\n\tname " + name + "\n"
	       "\tpart roundcone union 0   0 0 0   0 0 0   1 -1 1   0.1 0.1 3   0\n}\n\n";
}

static std::string ChunkTextOf( const std::string& doc, const std::string& chunkName )
{
	std::size_t at = doc.find( chunkName );
	while( at != std::string::npos ) {
		const std::size_t e = at + chunkName.size();
		const bool endsClean = ( e >= doc.size() ) ||
			!( std::isalnum( static_cast<unsigned char>( doc[e] ) ) || doc[e] == '_' );
		std::size_t bol = doc.rfind( '\n', at );
		bol = ( bol == std::string::npos ) ? 0 : bol + 1;
		const std::string line = doc.substr( bol, at - bol );
		const bool isNameLine = ( line.find( "name" ) != std::string::npos ) &&
			( line.find_first_not_of( " \t" ) != std::string::npos ) &&
			( line.substr( line.find_first_not_of( " \t" ) ).compare( 0, 4, "name" ) == 0 );
		if( endsClean && isNameLine ) {
			const std::size_t open  = doc.rfind( '{', at );
			const std::size_t close = doc.find( '}', at );
			if( open == std::string::npos || close == std::string::npos ) return std::string();
			return doc.substr( open, close - open + 1 );
		}
		at = doc.find( chunkName, at + 1 );
	}
	return std::string();
}

static int CountOccurrences( const std::string& hay, const std::string& needle )
{
	if( needle.empty() ) return 0;
	int n = 0;
	std::size_t at = hay.find( needle );
	while( at != std::string::npos ) { ++n; at = hay.find( needle, at + needle.size() ); }
	return n;
}

static bool EveryParamIsRead( const std::string& chunkText, std::string& firstDead )
{
	firstDead.clear();
	std::vector<std::string> names;
	std::size_t at = chunkText.find( "param" );
	while( at != std::string::npos ) {
		const std::size_t eol = chunkText.find( '\n', at );
		const std::string line = chunkText.substr( at, ( eol == std::string::npos ? chunkText.size() : eol ) - at );
		const std::size_t ns = line.find_first_not_of( " \t", 5 );
		if( ns != std::string::npos ) {
			const std::size_t ne = line.find_first_of( " \t", ns );
			if( ne != std::string::npos ) names.push_back( line.substr( ns, ne - ns ) );
		}
		at = ( eol == std::string::npos ) ? std::string::npos : chunkText.find( "param", eol );
	}
	for( const std::string& nm : names ) {
		// Count every whole-word occurrence; one of them is the declaration.
		int uses = 0;
		std::size_t p = chunkText.find( nm );
		while( p != std::string::npos ) {
			const bool leftOk  = ( p == 0 ) ||
				!( std::isalnum( static_cast<unsigned char>( chunkText[p-1] ) ) || chunkText[p-1] == '_' );
			const std::size_t e = p + nm.size();
			const bool rightOk = ( e >= chunkText.size() ) ||
				!( std::isalnum( static_cast<unsigned char>( chunkText[e] ) ) || chunkText[e] == '_' );
			if( leftOk && rightOk ) ++uses;
			p = chunkText.find( nm, p + 1 );
		}
		if( uses < 2 ) { firstDead = nm; return false; }
	}
	return true;
}

//! A flat BOX receiver with a neighbour close enough for the contact seam
//! to have something to measure -- the flagship case the curvature-only
//! verb has always refused.
static std::string SceneFlatReceiver()
{
	std::string s = Preamble();
	s += "box_geometry\n{\n\tname slab\n\twidth 4\n\theight 0.2\n\tdepth 4\n}\n\n";
	s += "sphere_geometry\n{\n\tname pebble\n\tradius 0.35\n}\n\n";
	s += Ggx( "mat_deck", "pnt_bronze", "0.3" );
	// THE NEIGHBOUR MUST NOT ITSELF QUALIFY, or the scene has a curved
	// candidate and the "no material qualifies" and "qualifyingMaterials
	// is 0" checks below would be measuring the pebble instead of the
	// deck.  A perlin-bound reflectance already varies, so clause (a)
	// turns it down -- and it is still a perfectly good NEIGHBOUR for the
	// deck's contact seam, which is all this fixture needs it to be.
	s += "perlin3d_painter\n{\n\tname pnt_pebble\n\tcolora pnt_bronze\n\tcolorb pnt_spec\n}\n\n";
	s += "lambertian_material\n{\n\tname mat_pebble\n\treflectance pnt_pebble\n}\n\n";
	s += "standard_object\n{\n\tname o_deck\n\tgeometry slab\n\tmaterial mat_deck\n\tposition 0 0 0\n}\n\n";
	s += "standard_object\n{\n\tname o_pebble\n\tgeometry pebble\n\tmaterial mat_pebble\n\tposition 0 0.45 0\n}\n\n";
	return s;
}

static void TestContactRadius()
{
	std::printf( "P: contact_radius -- the contact seam, and the flat receiver it unlocks\n" );

	// ---- P1: contact_radius 0 keeps TODAY'S body, to the line ----------
	//
	// The byte-identity claim §5.6 makes, expressed as assertions over the
	// emitted text: the prelude's own `crevice_mask` line unchanged, both
	// CONSUMING lines unchanged, and not one contact token anywhere.
	{
		const std::string tmp = TempPath( "addwear_p1.RISEscene" );
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "P1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear( "mat_b", nullptr, 0.0, 0.5 );
			Check( r.ok && r.applied, std::string( "P1: contact_radius 0 applies as before -- " ) + r.message );
			const std::string doc = sess->ReadDocument();
			Check( doc.find( "clamp(crevice_raw*cavity_boost, 0, 1)" ) != std::string::npos,
			       "P1 MONEY: the `crevice_mask` line is TODAY'S, with no addend -- the shared prelude "
			       "is byte-identical at contact_radius 0" );
			Check( doc.find( "mix(mix(base, edge_tint, wear_mask), patina_tint, crevice_mask)" ) != std::string::npos,
			       "P1: ...the colour chunk's consuming line is unchanged" );
			Check( doc.find( "mix(mix(rough_base, rough_polished, wear_mask), rough_crusted, crevice_mask)" )
			       != std::string::npos,
			       "P1: ...and the roughness chunk's" );
			Check( doc.find( "contact_" ) == std::string::npos,
			       "P1 MONEY: not one `contact_` token is emitted -- the argument is genuinely off, "
			       "not merely defaulted to something inert" );
			Check( doc.find( "proximity(" ) == std::string::npos,
			       "P1: ...and no proximity() call at all" );
			Check( r.qualifyingMaterials == 3,
			       "P1: the scan's own count is unchanged -- `qualifyingMaterials` still reports the "
			       "CURVED candidates" );
			Check( r.geometryKind == "sdf_geometry", "P1: ...and the geometry kind it names" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// ---- P2: a CURVING receiver, with the contact term folded in --------
	{
		const std::string tmp = TempPath( "addwear_p2.RISEscene" );
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "P2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear( "mat_b", nullptr, 0.002, 0.6 );
			Check( r.ok && r.applied, std::string( "P2: applied -- " ) + r.message );
			const std::string doc = sess->ReadDocument();

			Check( doc.find( "clamp(crevice_raw*cavity_boost + contact_grime*contact_mask, 0, 1)" )
			       != std::string::npos,
			       "P2 MONEY: the contact term enters at the ONE `crevice_mask` line BOTH chunks read, "
			       "so the colour and roughness halves agree by construction -- and the result is "
			       "CLAMPED, which is the only bound that holds (a `param`'s max is slider metadata "
			       "the VM ignores, and `mix` does not clamp its weight)" );
			Check( doc.find( "mix(mix(base, edge_tint, wear_mask), patina_tint, crevice_mask)" ) != std::string::npos &&
			       doc.find( "mix(mix(rough_base, rough_polished, wear_mask), rough_crusted, crevice_mask)" )
			       != std::string::npos,
			       "P2 MONEY: the two CONSUMING lines are BYTE-IDENTICAL to the contact-free recipe's "
			       "-- the term was added to the shared prelude, not to each consumer" );

			const std::string colourChunk = ChunkTextOf( doc, r.colorPainter );
			const std::string roughChunk  = ChunkTextOf( doc, r.roughnessPainter );
			Check( !colourChunk.empty() && !roughChunk.empty(), "P2: both minted chunks are locatable" );
			Check( CountOccurrences( colourChunk, "proximity(" ) == 1,
			       "P2 MONEY: the colour chunk calls proximity() EXACTLY ONCE (got " +
			       std::to_string( CountOccurrences( colourChunk, "proximity(" ) ) + ")" );
			Check( CountOccurrences( roughChunk, "proximity(" ) == 1,
			       "P2: ...and so does the roughness chunk" );
			Check( colourChunk.find( "proximity(contact_r)" ) != std::string::npos,
			       "P2 MONEY: the radius is the RETUNABLE `contact_r` param, not a baked literal -- "
			       "safe here precisely because `proximity` has no DynR twin, unlike the "
			       "occlusion(0.08) on the line above it" );
			Check( colourChunk.find( "occlusion(0.08)" ) != std::string::npos,
			       "P2: ...and that occlusion literal is still a literal, for the opposite reason" );

			bool okR = false, okG = false;
			const double cr = ParamValueInChunk( doc, r.colorPainter, "contact_r", okR );
			const double cg = ParamValueInChunk( doc, r.colorPainter, "contact_grime", okG );
			Check( okR && okG && std::fabs( cr - 0.002 ) < 1e-12 && std::fabs( cg - 0.6 ) < 1e-12,
			       "P2: the two arguments land in the emitted params verbatim (contact_r 0.002, "
			       "contact_grime 0.6)" );

			std::string dead;
			Check( EveryParamIsRead( colourChunk, dead ),
			       "P2: every param the colour chunk declares is READ (dead: " + dead + ")" );
			Check( EveryParamIsRead( roughChunk, dead ),
			       "P2: every param the roughness chunk declares is READ (dead: " + dead + ")" );

			Check( pJob->GetScene() != nullptr, "P2: the rewritten document still derives" );
			{
				const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( doc );
				bool anyError = false;
				for( const Agent::AgentDiagnostic& d : diags )
					if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
				Check( !anyError, "P2 MONEY: ZERO error diagnostics -- the contact body really compiles "
				       "in the VM, `proximity(contact_r)` and all" );
			}
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// ---- P3: a FLAT receiver, accepted from the barren list -------------
	{
		const std::string tmp = TempPath( "addwear_p3.RISEscene" );
		Job* pJob = LoadScene( SceneFlatReceiver(), tmp );
		Check( pJob != nullptr, "P3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

			// WITHOUT the argument it is still refused, with the same words.
			{
				const Agent::AgentSession::AgentAddWearResult no = sess->AddWear( "mat_deck" );
				Check( !no.ok && !no.applied,
				       "P3 MONEY: WITHOUT contact_radius the flat receiver is still refused" );
				Check( no.message.find( "planar geometry" ) != std::string::npos,
				       "P3: ...with the same clause-(c) words as before -- got: " + no.message );
			}

			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear( "mat_deck", nullptr, 0.01, 0.7 );
			Check( r.ok && r.applied,
			       std::string( "P3 MONEY: WITH contact_radius the flat box receiver is ACCEPTED -- " ) + r.message );
			Check( r.geometryKind == "box_geometry",
			       "P3: ...and the result names the BARREN geometry kind it landed on" );
			Check( r.qualifyingMaterials == 0,
			       "P3 MONEY: `qualifyingMaterials` still reports the CURVED count (0 here) -- the "
			       "barren list is a second source, not a widening of the scan's own output" );
			Check( r.message.find( "touch" ) != std::string::npos ||
			       r.message.find( "proximity" ) != std::string::npos,
			       "P3: the success message says it TOUCHES a neighbour rather than that it curves -- "
			       "got: " + r.message );

			const std::string doc = sess->ReadDocument();
			const std::string colourChunk = ChunkTextOf( doc, r.colorPainter );
			const std::string roughChunk  = ChunkTextOf( doc, r.roughnessPainter );
			Check( !colourChunk.empty() && !roughChunk.empty(), "P3: both minted chunks are locatable" );

			// THE CONTACT RECIPE: no curv, no occlusion, no wear_mask.  On a
			// flat face `curv` is 0 everywhere, so the edge/crevice half
			// would collapse to a pure-noise wash plus a dead occlusion call
			// per shade.
			Check( colourChunk.find( "curv" ) == std::string::npos &&
			       roughChunk.find( "curv" ) == std::string::npos,
			       "P3 MONEY: the barren body reads NO `curv` -- it is 0 everywhere on a box, so a "
			       "curvature mask there is a pure-noise wash dressed as wear" );
			Check( colourChunk.find( "occlusion" ) == std::string::npos &&
			       roughChunk.find( "occlusion" ) == std::string::npos,
			       "P3 MONEY: ...and no `occlusion()` -- a dead call per shade otherwise" );
			Check( colourChunk.find( "wear_mask" ) == std::string::npos &&
			       roughChunk.find( "wear_mask" ) == std::string::npos,
			       "P3: ...and no `wear_mask`" );
			Check( colourChunk.find( "edge_tint" ) == std::string::npos &&
			       colourChunk.find( "edge_desat" ) == std::string::npos &&
			       colourChunk.find( "edge_lift" ) == std::string::npos,
			       "P3: ...and none of the edge half's knobs or defs" );
			Check( roughChunk.find( "rough_polished" ) == std::string::npos,
			       "P3: ...and no `rough_polished`, which rides the mask that is not there" );

			Check( doc.find( "clamp(contact_grime*contact_mask, 0, 1)" ) != std::string::npos,
			       "P3 MONEY: the barren `crevice_mask` IS the contact mask, clamped" );
			Check( colourChunk.find( "mix(base, patina_tint, crevice_mask)" ) != std::string::npos,
			       "P3: the colour chunk consumes it as a single mix" );
			Check( roughChunk.find( "mix(rough_base, rough_crusted, crevice_mask)" ) != std::string::npos,
			       "P3: ...and the roughness chunk as its own" );
			Check( CountOccurrences( colourChunk, "proximity(" ) == 1 &&
			       CountOccurrences( roughChunk, "proximity(" ) == 1,
			       "P3: exactly one proximity() call per chunk" );

			std::string dead;
			Check( EveryParamIsRead( colourChunk, dead ),
			       "P3 MONEY: every param the barren colour chunk declares is READ -- no inert "
			       "slider (dead: " + dead + ")" );
			Check( EveryParamIsRead( roughChunk, dead ),
			       "P3 MONEY: ...and every param of the barren roughness chunk (dead: " + dead + ")" );

			Check( pJob->GetScene() != nullptr, "P3 MONEY: the rewritten flat-receiver scene DERIVES" );
			{
				const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( doc );
				bool anyError = false;
				for( const Agent::AgentDiagnostic& d : diags )
					if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
				Check( !anyError, "P3: ...with ZERO error diagnostics" );
			}
			{
				Agent::AgentRenderParams rp;
				rp.width = 32; rp.height = 32; rp.samples = 4;
				const Agent::AgentRenderResult rr = sess->Render( rp );
				Check( rr.ok && rr.meanR + rr.meanG + rr.meanB > 0.0,
				       "P3: ...and renders non-black" );
			}
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// ---- P4: the BARE call selects over the union -----------------------
	{
		const std::string tmp = TempPath( "addwear_p4.RISEscene" );
		Job* pJob = LoadScene( SceneFlatReceiver(), tmp );
		Check( pJob != nullptr, "P4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear( std::string(), nullptr, 0.01, 0.5 );
			Check( r.ok && r.applied && r.material == "mat_deck",
			       std::string( "P4 MONEY: the BARE call takes the flat receiver when contact_radius is "
			       "set -- the union pool, under the SAME prominence rule -- " ) + r.message );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// ---- P4b: THE TWO ROUND-1 FIXES, pinned -----------------------------
	//
	// (a) `contact_r`'s slider bounds must CONTAIN the value written on
	// them.  A fixed `max 1` looked harmless: `min`/`max` are metadata the
	// VM ignores at evaluation, so a metre-scale scene asking for a 2-unit
	// radius got `contact_r 2` sitting under `max 1`, and the first touch
	// of that slider in a property panel would have halved it.  Nothing
	// exercised the widening branch until this check.
	{
		const std::string tmp = TempPath( "addwear_p4b.RISEscene" );
		Job* pJob = LoadScene( SceneFlatReceiver(), tmp );
		Check( pJob != nullptr, "P4b: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r =
				sess->AddWear( "mat_deck", nullptr, 2.5, 0.5 );
			Check( r.ok && r.applied,
				std::string( "P4b: a metre-scale contact_radius applies -- " ) + r.message );
			const std::string doc = sess->ReadDocument();
			const std::string colourChunk = ChunkTextOf( doc, r.colorPainter );
			Check( !colourChunk.empty(), "P4b: the minted chunk is locatable" );
			bool okR = false;
			const double cr = ParamValueInChunk( doc, r.colorPainter, "contact_r", okR );
			Check( okR && std::fabs( cr - 2.5 ) < 1e-12, "P4b: contact_r carries the 2.5 asked for" );
			// The line reads `param contact_r 2.5 min <lo> max <hi> ...`;
			// what matters is that `hi` is not below the value.
			const std::size_t at = colourChunk.find( "contact_r" );
			Check( at != std::string::npos, "P4b: the contact_r line is present" );
			if( at != std::string::npos ) {
				const std::size_t eol = colourChunk.find( '\n', at );
				const std::string line = colourChunk.substr( at, eol - at );
				const std::size_t mx = line.find( "max " );
				Check( mx != std::string::npos, "P4b: it declares a max" );
				if( mx != std::string::npos ) {
					const double hi = std::strtod( line.c_str() + mx + 4, nullptr );
					Check( hi >= 2.5 - 1e-12,
						"P4b MONEY -- the slider max (" + std::to_string( hi ) + ") CONTAINS the "
						"2.5 written on the same line, so scrubbing the slider cannot silently "
						"shrink the radius the caller asked for" );
				}
			}
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}
	// (b) the bare-call clause about `contact_radius` is ADVICE FOR A CALL
	// THAT DID NOT SET IT.  P6b pins that it PRINTS at 0; this pins that it
	// is ABSENT when the caller already passed the argument and still
	// found nothing -- repeating the advice back would read as the verb not
	// having noticed.  The fixture's only colour-bearing materials are
	// already worn, so nothing qualifies on either list.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += "scalar_painter\n{\n\tname sp_worn3\n\tparam k 3.0\n"
		        "\texpression clamp(-curv*k + 0.5, 0.05, 0.9)\n}\n\n";
		body += Ggx( "mat_worn3", "pnt_bronze", "sp_worn3" );
		body += Obj( "o1", "blob", "mat_worn3", 0 );
		const std::string tmp = TempPath( "addwear_p4c.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "P4c: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r =
				sess->AddWear( std::string(), nullptr, 0.01, 0.5 );
			Check( !r.ok && !r.applied, "P4c: nothing qualifies even with contact_radius set" );
			Check( r.message.find( "no material in this document is a flat, readable colour" )
			       != std::string::npos,
				"P4c: ...and the opening words are the same" );
			Check( r.message.find( "contact_radius" ) == std::string::npos,
				"P4c MONEY -- the appended clause is ABSENT when the caller ALREADY passed "
				"contact_radius: it is advice for a call that did not, and handing it back to a "
				"caller who took it would read as the verb not having noticed -- got: " + r.message );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// ---- P5: it REFUSES a body that already reads the cross-object pair -
	//
	// `proximity` IS the contact signal this argument writes, so a body
	// already reading it is already painting this wear; `interior` is its
	// signed sibling and joins the list for the same reason.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += "scalar_painter\n{\n\tname sp_prox\n\tparam k 1.0\n"
		        "\texpression clamp(k*proximity(0.002), 0.05, 0.9)\n}\n\n";
		body += Ggx( "mat_prox", "pnt_bronze", "sp_prox" );
		body += Obj( "o1", "blob", "mat_prox", 0 );
		ExpectRefusal( "already-contact", body, "already binds an expression that reads", "mat_prox" );
	}
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += "scalar_painter\n{\n\tname sp_int\n\tparam k 1.0\n"
		        "\texpression clamp(k*interior(0.002), 0.05, 0.9)\n}\n\n";
		body += Ggx( "mat_int", "pnt_bronze", "sp_int" );
		body += Obj( "o1", "blob", "mat_int", 0 );
		ExpectRefusal( "already-interior", body, "already binds an expression that reads", "mat_int" );
	}

	// ---- P6: the TWO pinned exceptions to the byte-identity claim -------
	//
	// Both print at contact_radius 0, so both had to be asserted by NEW
	// checks: the existing ones match only the OPENING substring of each
	// message, which an appended clause and a widened list leave intact.
	{
		std::string body = Preamble();
		body += SdfBlob( "blob" );
		body += "scalar_painter\n{\n\tname sp_worn2\n\tparam k 3.0\n"
		        "\texpression clamp(-curv*k + 0.5, 0.05, 0.9)\n}\n\n";
		body += Ggx( "mat_worn2", "pnt_bronze", "sp_worn2" );
		body += Obj( "o1", "blob", "mat_worn2", 0 );
		const std::string tmp = TempPath( "addwear_p6a.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "P6a: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear( "mat_worn2" );
			Check( !r.ok && r.message.find( "`interior`" ) != std::string::npos,
			       "P6a MONEY: clause (d)'s decline string names ALL SIX signals including `interior` "
			       "-- the predicate has matched more than the three it used to list since "
			       "`convexity` shipped, and the text is only now caught up -- got: " + r.message );
			Check( r.message.find( "`convexity`" ) != std::string::npos &&
			       r.message.find( "`proximity`" ) != std::string::npos,
			       "P6a: ...and `convexity` and `proximity` with it" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}
	{
		// The bare-call "nothing qualifies" message, on a scene where the
		// only material sits on a flat box: the appended clause has to tell
		// the caller that `contact_radius` is what unlocks it.
		const std::string tmp = TempPath( "addwear_p6b.RISEscene" );
		Job* pJob = LoadScene( SceneFlatReceiver(), tmp );
		Check( pJob != nullptr, "P6b: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
			Check( !r.ok && !r.applied, "P6b: the bare call at contact_radius 0 still refuses" );
			Check( r.message.find( "no material in this document is a flat, readable colour" ) != std::string::npos,
			       "P6b: ...with its OPENING words unchanged (which is why the appended clause needs "
			       "its own check)" );
			Check( r.message.find( "contact_radius" ) != std::string::npos,
			       "P6b MONEY: ...and an APPENDED clause telling the caller that a FLAT receiver "
			       "qualifies once `contact_radius` is set -- advice for exactly this call, which is "
			       "why it prints at contact_radius 0 -- got: " + r.message );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}
}

//! Roadmap 0.1.2: since DL-20 gave BezierPatchGeometry and BilinearPatchGeometry
//! exact analytical Weingarten curvature at intersection time, neither kind
//! belongs in CurvBarrenGeometryKind_.  Both must qualify for add_wear
//! directly without contact_radius, and the resulting curv-driven wear
//! material must derive and render cleanly on real patch ray hits.
static void TestPatchGeometriesAccepted()
{
	std::printf( "N: PATCH GEOMETRIES -- bezierpatch_geometry and bilinearpatch_geometry qualify for add_wear\n" );
	{
		// Self-contained 1-patch curved bicubic Bezier cap facing the camera
		// at z = 0..0.4 over [-0.8, 0.8]^2 (no RISE_MEDIA_PATH dependency).
		const std::string bezFile = TempPath( "addwear_cap.bezier" );
		{
			std::ofstream o( bezFile.c_str(), std::ios::binary );
			o << "1\n";
			const double g[4] = { -0.8, -0.25, 0.25, 0.8 };
			for( int j = 0; j < 4; ++j ) {
				for( int k = 0; k < 4; ++k ) {
					const bool inner = ( j == 1 || j == 2 ) && ( k == 1 || k == 2 );
					const double z = inner ? 0.45 : 0.0;
					o << g[k] << " " << g[j] << " " << z << "\n";
				}
			}
		}
		std::string body = Preamble();
		body += "bezierpatch_geometry\n{\n\tname teapot_geo\n\tfile " + bezFile + "\n}\n\n";
		body += Ggx( "mat_bez", "pnt_bronze", "0.3" );
		body += Obj( "o_bez", "teapot_geo", "mat_bez", 0 );
		const std::string tmp = TempPath( "addwear_bezier.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "N1: bezierpatch fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
			Check( r.ok && r.applied, std::string( "N1 MONEY: add_wear accepts bezierpatch_geometry: " ) + r.message );
			if( r.ok && r.applied ) std::printf( "  PASS: N1 MONEY: add_wear accepts bezierpatch_geometry\n" );
			Check( r.material == "mat_bez" && r.geometryKind == "bezierpatch_geometry",
			       "N1: selects mat_bez on bezierpatch_geometry (got " + r.material + " / " + r.geometryKind + ")" );
			Agent::AgentRenderParams rp;
			rp.width = 24; rp.height = 24; rp.samples = 2;
			const Agent::AgentRenderResult rr = sess->Render( rp );
			Check( rr.ok && rr.meanR + rr.meanG + rr.meanB > 0.0,
			       "N1: worn bezierpatch_geometry renders non-black" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
		std::remove( bezFile.c_str() );
	}
	{
		// Self-contained 1-patch non-planar bilinear saddle over [-0.8, 0.8]^2.
		const std::string bilinFile = TempPath( "addwear_saddle.bilinear" );
		{
			std::ofstream o( bilinFile.c_str(), std::ios::binary );
			o << "1\n"
			  << "-0.8 -0.8 0.0\n"
			  << " 0.8 -0.8 0.35\n"
			  << "-0.8  0.8 0.35\n"
			  << " 0.8  0.8 0.0\n";
		}
		std::string body = Preamble();
		body += "bilinearpatch_geometry\n{\n\tname bilin_geo\n\tfile " + bilinFile + "\n}\n\n";
		body += Ggx( "mat_bilin", "pnt_bronze", "0.3" );
		body += Obj( "o_bilin", "bilin_geo", "mat_bilin", 0 );
		const std::string tmp = TempPath( "addwear_bilinear.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "N2: bilinearpatch fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult r = sess->AddWear();
			Check( r.ok && r.applied, std::string( "N2 MONEY: add_wear accepts bilinearpatch_geometry: " ) + r.message );
			Check( r.material == "mat_bilin" && r.geometryKind == "bilinearpatch_geometry",
			       "N2: selects mat_bilin on bilinearpatch_geometry (got " + r.material + " / " + r.geometryKind + ")" );
			Agent::AgentRenderParams rp;
			rp.width = 24; rp.height = 24; rp.samples = 2;
			const Agent::AgentRenderResult rr = sess->Render( rp );
			Check( rr.ok && rr.meanR + rr.meanG + rr.meanB > 0.0,
			       "N2: worn bilinearpatch_geometry renders non-black" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
		std::remove( bilinFile.c_str() );
	}
}

int Run()
{
	std::printf( "AgentAddWearTest -- GEOMETRY_SHADING_SIGNALS sec 11: add_wear\n" );
	TestQualifySelectRewrite();
	TestSelection();
	TestLambertianColourOnly();
	TestRoughnessZeroSentinel();
	TestDeterminism();
	TestRefusals();
	TestUndo();
	TestAutonomyAndAuthority();
	TestNote();
	TestWireSurface();
	TestContactRadius();
	TestPatchGeometriesAccepted();
	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

} // namespace Suite_AgentAddWearTest

// ============================================================================
//  Sub-suite: AgentAddWetnessTest (from AgentAddWetnessTest.cpp)
// ============================================================================
namespace Suite_AgentAddWetnessTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentAddWetnessTest.cpp - docs/WETNESS_COAT_DESIGN.md Phase 1 + Phase
//    2 item 8 (sec 5 Track 1, sec 6, sec 13, 2026-08-31): add_wetness,
//    the VERB half of design-note condition P.
//
//  WHAT THIS VERB HAS TO GET RIGHT, and therefore what is measured here,
//  mirrors AgentAddWearTest.cpp's own discipline:
//    (a) the FOUR branches (Lambertian -> `coated_material` WRAP, item
//        8: the base chunk is left untouched and every bound object's
//        `material` reference moves to a new wrapper chunk; GGX/PBR
//        in-place roughness modulation, UNCHANGED by item 8; Oren-Nayar
//        damp-only, UNCHANGED by item 8; a NAMED metallic material's
//        coat-only) each write exactly the chunks sec 6.2/13 item 8
//        specify and nothing else;
//    (b) the wet <= damp invariant holds BOTH textually (the shared
//        param/def prelude is byte-identical across every consumer
//        chunk a single call writes -- sec 6.1's mechanism) AND
//        numerically (a sweep of every emitted param at its declared
//        min/max keeps 0 <= wet <= damp <= 1, evaluated through the
//        REAL expression VM, not recomputed by hand in the test);
//    (c) EVERY generated chunk round-trips through RISE::Cst::ParseToCst
//        -- the mid-flight correction this file exists to guard: the
//        design doc's own sec 6.3/6.5 prelude listing wraps the final
//        `expr`/`expression` value across two physical lines for
//        readability, and that two-line form does NOT parse (the chunk
//        parser is line-based per parameter) -- so every value this
//        verb emits must be ONE physical line, and this file proves it
//        by deriving the rewritten document, not merely string-matching
//        it;
//    (d) every refusal clause leaves the document BYTE-IDENTICAL,
//        including both directions of the add_wear collision (which
//        item 8 had to re-derive: a coat-WRAPPED base no longer trips
//        either verb's own-params scan, so both scans now also check
//        `namesAlreadyCoated`, "is this material named as `base` by a
//        `coated_material` chunk");
//    (e) collision-safe name minting, and the eight-surface wire
//        checks (MCP advertised + routable, RPC dispatch, chat-codec
//        table).
//
//  Cases:
//    A  LAMBERTIAN -> `coated_material` WRAP, bare call (item 8): the
//       sole qualifying material's OWN chunk is left BYTE-IDENTICAL;
//       coat_weight/coat_roughness minted and bound on a NEW
//       `coated_material` chunk naming it as `base`; every bound object
//       rebound to the wrapper; NO reflectance/darkening painter (the
//       layered transport performs it); prelude byte-identical across
//       both minted chunks, parses+derives+renders non-black with zero
//       error diagnostics.
//    A2 THE wet <= damp INVARIANT, numerically, swept over every
//       emitted param at its declared min/max.
//    A3 THE SIGNAL DRIVES IT: a pooled (occlusion-favourable, high
//       curvature-favourable via ridge=0) synthetic hit reads WETTER
//       than a ridge (convex, ridge-favourable) hit, read straight off
//       the minted `coat_weight` painter.
//    B  GGX in-place, named (UNCHANGED by item 8): reflectance -> `rd`;
//       alphax/alphay each get their OWN roughness field (never one
//       shared chunk), banded around the authored constant.
//    C  PBR-MR in-place, named (UNCHANGED by item 8): reflectance ->
//       `base_color`; roughness field is an `expression_painter` (the
//       colour-pipe trap), not a `scalar_painter`.
//    D  OREN-NAYAR, named (UNCHANGED by item 8, evaluated and declined
//       for this slice -- see the design doc's item 8 note): reflectance
//       only -- no coat, no roughness touch at all (damp-only, sec 6.2).
//    E  METALLIC, named: coat/gloss only -- no reflectance touch, `rd`
//       stays bound to the ORIGINAL painter.
//    F  REFUSALS, each with the document BYTE-IDENTICAL afterwards: no
//       non-metallic candidate (bare call on an all-metallic document);
//       unknown chunk name; a named chunk of the wrong kind; a textured
//       albedo (clause 2); already wet (re-running on the same
//       material, on BOTH the coat-wrap and the in-place shapes); the
//       add_wear collision, BOTH directions (including the coat-wrap
//       shape, which neither verb's own-params scan alone can see).
//    G  NAME-COLLISION MINTING: a pre-existing `<material>_wetcoat`
//       chunk forces the mint to bump to `<material>_wetcoat2`, not a
//       refusal.
//    H  WIRE SURFACE: declared in the shared chat-codec table,
//       advertised AND routable on MCP, dispatches through
//       AgentRpcDispatcher, and a refusal is a SUCCESSFUL response.
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static std::string TempPath( const char* name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
	return dir + name;
}

static Job* LoadScene( const std::string& text, const std::string& path )
{
	{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
	Job* pJob = new Job();
	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		pJob->release();
		std::remove( path.c_str() );
		return nullptr;
	}
	return pJob;
}

//----------------------------------------------------------------------
// A synthetic hit, ProbeHit's own idiom from AgentAddWearTest.cpp: only
// mean curvature varies between probes, so any difference in output is
// attributable to `curv` alone.  Wetness ALSO reads `occlusion()`, which
// on a synthetic (scene-less) hit reads its NEUTRAL fallback (1.0,
// unoccluded) regardless of geometry -- fine for the invariant sweep
// below, which pins the EXPRESSION MATH at a fixed occlusion reading,
// not the occlusion signal itself (that is GEOMETRY_SHADING_SIGNALS_
// DESIGN.md's own coverage).
//----------------------------------------------------------------------
static RayIntersectionGeometric ProbeHit( double meanCurvature )
{
	RayIntersectionGeometric ri( Ray(), nullRasterizerState );
	ri.bHit = true;
	ri.ptCoord = Point2( 0.31, 0.62 );
	ri.ptIntersection = Point3( 0.4, 0.2, 0.7 );
	ri.ptObjIntersec  = Point3( 0.4, 0.2, 0.7 );
	ri.vNormal = Vector3( 0, 1, 0 );
	ri.onb = OrthonormalBasis3D( Vector3( 1, 0, 0 ), Vector3( 0, 0, 1 ), Vector3( 0, 1, 0 ) );
	ri.derivatives.scaleHint      = 1.0;
	ri.derivatives.curvature      = meanCurvature;
	ri.derivatives.curvatureValid = true;
	return ri;
}

static double LumaOf( const RISEPel& p )
{
	return 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
}

//! The value on the FIRST `param <which> <value> ...` line at or after
//! chunk `chunkName`'s `name` line -- AgentAddWearTest.cpp's own helper.
static double ParamValueInChunk( const std::string& doc, const std::string& chunkName,
                                 const std::string& which, bool& ok )
{
	ok = false;
	const std::size_t namePos = doc.find( chunkName );
	if( namePos == std::string::npos ) return 0.0;
	std::size_t pos = namePos;
	while( true ) {
		pos = doc.find( "param", pos );
		if( pos == std::string::npos ) return 0.0;
		const std::size_t eol = doc.find( '\n', pos );
		const std::string line = doc.substr( pos, eol - pos );
		const std::size_t w = line.find( which );
		if( w != std::string::npos ) {
			const std::size_t vs = line.find_first_not_of( " \t", w + which.size() );
			if( vs != std::string::npos ) {
				ok = true;
				return std::strtod( line.c_str() + vs, nullptr );
			}
		}
		pos = ( eol == std::string::npos ) ? doc.size() : eol;
		if( pos >= doc.size() ) return 0.0;
	}
}

//! The prelude substring emitted for `chunkName` -- from the `dryness`
//! param line through the `wet` def line inclusive.  Byte-identical
//! across every consumer chunk a single add_wetness call writes is
//! sec 6.1's own mechanism for the wet<=damp invariant; this is the
//! textual half of case A2/G's check.
static std::string ExtractPrelude( const std::string& doc, const std::string& chunkName )
{
	const std::string nameMarker = "name\t\t\t" + chunkName + "\n";
	const std::size_t namePos = doc.find( nameMarker );
	if( namePos == std::string::npos ) return std::string();
	const std::size_t start = doc.find( "param\t\t\tdryness", namePos );
	if( start == std::string::npos ) return std::string();
	static const char* const kEndMarker = "def\t\t\t\twet clamp(damp * film_amount, 0, damp)\n";
	const std::size_t endMarkerPos = doc.find( kEndMarker, start );
	if( endMarkerPos == std::string::npos ) return std::string();
	const std::size_t end = endMarkerPos + std::strlen( kEndMarker );
	return doc.substr( start, end - start );
}

//! The full `{ ... }` body text of the FIRST chunk named `chunkName`
//! (our own emitted chunks never contain a literal brace, so the next
//! "\n}\n" after the name line is always the close).
static std::string ExtractChunkFullText( const std::string& doc, const std::string& chunkName )
{
	const std::string nameMarker = "name\t\t\t" + chunkName + "\n";
	std::size_t namePos = doc.find( nameMarker );
	if( namePos == std::string::npos ) return std::string();
	// Walk back to the start of this chunk (the keyword line before the
	// nearest preceding "\n{\n" -- i.e. the last blank-or-keyword line).
	std::size_t braceOpen = doc.rfind( "\n{\n", namePos );
	if( braceOpen == std::string::npos ) return std::string();
	std::size_t lineStart = doc.rfind( '\n', ( braceOpen == 0 ) ? 0 : braceOpen - 1 );
	lineStart = ( lineStart == std::string::npos ) ? 0 : lineStart + 1;
	const std::size_t close = doc.find( "\n}\n", namePos );
	if( close == std::string::npos ) return std::string();
	return doc.substr( lineStart, close + 3 - lineStart );
}

//----------------------------------------------------------------------
// Fixtures.
//----------------------------------------------------------------------
static std::string Preamble()
{
	return
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 24\n\theight 24\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 2 9\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_stone\n\tcolor 0.42 0.4 0.37\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_spec\n\tcolor 0.6 0.6 0.6\n}\n\n"
		"expression_painter\n{\n\tname pnt_textured\n\texpr vec3(u, v, 0.5)\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.4 0.5 0.9\n}\n\n";
}

static std::string SphereGeo( const std::string& name )
{
	return "sphere_geometry\n{\n\tname " + name + "\n\tradius 1.0\n}\n\n";
}

static std::string Obj( const std::string& name, const std::string& geo,
                        const std::string& mat, double x )
{
	char buf[64];
	std::snprintf( buf, sizeof( buf ), "%g", x );
	return "standard_object\n{\n\tname " + name + "\n\tgeometry " + geo + "\n\tmaterial " + mat +
	       "\n\tposition " + buf + " 0 0\n}\n\n";
}

static std::string Lambertian( const std::string& name, const std::string& refl )
{
	return "lambertian_material\n{\n\tname " + name + "\n\treflectance " + refl + "\n}\n\n";
}

static std::string OrenNayar( const std::string& name, const std::string& refl, double roughness )
{
	char buf[32]; std::snprintf( buf, sizeof( buf ), "%g", roughness );
	return "orennayar_material\n{\n\tname " + name + "\n\treflectance " + refl + "\n\troughness " + buf + "\n}\n\n";
}

static std::string GgxNonMetal( const std::string& name, const std::string& rd, double alpha )
{
	char buf[32]; std::snprintf( buf, sizeof( buf ), "%g", alpha );
	return "ggx_material\n{\n\tname " + name + "\n\trd " + rd + "\n\trs pnt_spec\n"
	       "\talphax " + buf + "\n\talphay " + buf + "\n\tior 1.5\n\textinction 0.0\n"
	       "\tfresnel_mode schlick_f0\n}\n\n";
}

static std::string GgxMetal( const std::string& name, const std::string& rd, double alpha )
{
	char buf[32]; std::snprintf( buf, sizeof( buf ), "%g", alpha );
	// fresnel_mode UNSPELLED -- the descriptor default is "conductor", so
	// this is metallic per WetnessMaterialIsMetallic_ without needing to
	// say so explicitly (proving the DEFAULT is read correctly, not just
	// an explicit "fresnel_mode conductor" line).
	return "ggx_material\n{\n\tname " + name + "\n\trd " + rd + "\n\trs pnt_spec\n"
	       "\talphax " + buf + "\n\talphay " + buf + "\n\tior 2.45\n\textinction 3.45\n}\n\n";
}

static std::string PbrNonMetal( const std::string& name, const std::string& baseColor, double roughness )
{
	char buf[32]; std::snprintf( buf, sizeof( buf ), "%g", roughness );
	return "pbr_metallic_roughness_material\n{\n\tname " + name + "\n\tbase_color " + baseColor +
	       "\n\tmetallic 0.0\n\troughness " + buf + "\n}\n\n";
}

//----------------------------------------------------------------------

static void TestLambertianRewrite()
{
	std::printf( "A: Lambertian -> coated_material WRAP, bare call (item 8)\n" );
	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += Lambertian( "mat_lam", "pnt_stone" );
	body += Obj( "o1", "s", "mat_lam", 0 );
	const std::string tmp = TempPath( "addwet_a.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "A: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();

	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness();
	Check( r.ok && r.applied, std::string( "A: the no-argument call APPLIED -- " ) + r.message );
	Check( r.status == "applied", "A: status is \"applied\"" );
	Check( r.material == "mat_lam", "A: it took the sole qualifying material" );
	Check( r.materialKind == "lambertian_material",
	       "A MONEY: it STILL reports lambertian_material -- item 8's wrap never changes the base's own kind" );
	Check( r.wrappedInCoat, "A MONEY: wrappedInCoat is true" );
	Check( !r.coatedMaterial.empty(), "A: the minted coated_material chunk is named" );
	Check( !r.coatWeightPainter.empty() && !r.coatRoughnessPainter.empty(),
	       "A: both coat field chunks are named" );
	Check( r.rebindObjectCount == 1, "A MONEY: exactly the one bound object was rebound" );
	Check( r.reflectanceSlot.empty() && r.reflectancePainter.empty(),
	       "A MONEY: NO reflectance/darkening painter on this branch -- coated_material's own layered "
	       "transport performs the darkening (sec 7.1), so a second painter here would double-count it" );
	Check( r.scatteringSlots.empty() && r.scatteringPainters.empty(),
	       "A: the GGX/PBR in-place branch's scatteringSlots/Painters stay EMPTY here -- this branch's "
	       "gloss half is coatRoughnessPainter instead" );
	// The POSITIVE half of review P1-2's pair: a flat `uniformcolor_painter`
	// base DOES have a literal triple, so `hasBaseColor` is true and
	// baseR/G/B carry it.  Without this control, F4b's `!hasBaseColor`
	// would also pass if the flag were simply hard-wired false.
	Check( r.hasBaseColor,
	       "A2: hasBaseColor is TRUE on a flat uniformcolor_painter base -- there really is a literal "
	       "triple the darkening bands around" );
	Check( std::fabs( r.baseR - 0.42 ) < 1e-9 && std::fabs( r.baseG - 0.4 ) < 1e-9 &&
	       std::fabs( r.baseB - 0.37 ) < 1e-9,
	       "A2: baseR/G/B still report the authored pnt_stone colour (read, even though never rewritten)" );
	// ---- P2: the success message states the +Y-up axis assumption AND
	// interpolates the bound-object count into the PROSE (not just JSON).
	Check( r.message.find( "+Y" ) != std::string::npos && r.message.find( "vec3(0,1,0)" ) != std::string::npos,
	       "A MONEY: the success message states the gravity gate assumes +Y up (dot(N, vec3(0,1,0))) -- "
	       "a Z-up scene needs that axis hand-edited, and the message says so rather than leaving it a "
	       "silent surprise" );
	Check( r.message.find( std::to_string( r.boundObjects ) ) != std::string::npos,
	       "A MONEY: the bound-object count is interpolated into the PROSE message, not just the JSON "
	       "`objects` field -- sec 6.9 item 14's blast-radius figure" );
	Check( r.message.find( "double-count" ) != std::string::npos,
	       "A MONEY: the success message itself explains why there is no separate darkening painter, not "
	       "just the empty struct field" );

	const std::string docAfter = sess->ReadDocument();
	Check( docBefore != docAfter, "A: the document really changed" );
	Check( docAfter.find( "coated_material" ) != std::string::npos,
	       "A MONEY: a `coated_material` chunk was minted" );
	Check( docAfter.find( "lambertian_material" ) != std::string::npos,
	       "A MONEY: the ORIGINAL `lambertian_material` keyword is STILL PRESENT -- item 8's wrap, unlike "
	       "Phase 1's rewrite, never removes the base chunk" );
	Check( docAfter.find( "name mat_lam\n\treflectance pnt_stone\n" ) != std::string::npos,
	       "A MONEY: the base chunk's own body -- name AND reflectance -- is BYTE-IDENTICAL to what was "
	       "authored: `mat_lam` is still `reflectance pnt_stone`, untouched" );
	Check( docAfter.find( "base\t\t\tmat_lam" ) != std::string::npos,
	       "A MONEY: the coated_material's `base` names the untouched original" );
	Check( docAfter.find( "coat_weight\t\t" + r.coatWeightPainter ) != std::string::npos,
	       "A: coat_weight names the minted scalar_painter" );
	Check( docAfter.find( "coat_roughness\t\t" + r.coatRoughnessPainter ) != std::string::npos,
	       "A: coat_roughness names the minted scalar_painter" );
	Check( docAfter.find( "coat_ior" ) == std::string::npos,
	       "A MONEY: NO `coat_ior` line -- the descriptor's own default (1.33, sec 7.2's water value) is "
	       "left to speak for itself rather than spelling out a literal that matches it anyway" );
	Check( docAfter.find( "material " + r.coatedMaterial ) != std::string::npos,
	       "A MONEY: the bound object's `material` reference now names the coated wrapper, not `mat_lam`" );

	// ---- Parse round-trip -- the mid-flight correction this file exists
	// to guard: a two-line-wrapped `expr`/`expression` value does NOT
	// parse, so every value this verb emits must be ONE physical line.
	{
		const RISE::Cst::Document rt = RISE::Cst::ParseToCst( docAfter );
		Check( RISE::Cst::DocItemCount( rt ) > 0,
		       "A MONEY: the emitted document ROUND-TRIPS through RISE::Cst::ParseToCst -- catches a "
		       "line-wrapped expr/expression/def value the way a plain string-match on the source text "
		       "cannot" );
	}
	Check( pJob->GetScene() != nullptr, "A: the rewritten document still derives" );
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( docAfter );
		bool anyError = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
		Check( !anyError,
		       "A MONEY: the rewritten document validates with ZERO error diagnostics -- the generated "
		       "expression bodies really compile in the VM, not merely parse as text" );
	}
	{
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "A: the rewritten scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0, "A: ...and is non-black" );
	}

	// ---- Textual half of the wet<=damp invariant: byte-identical prelude.
	{
		const std::string preludeWeight = ExtractPrelude( docAfter, r.coatWeightPainter );
		const std::string preludeRough  = ExtractPrelude( docAfter, r.coatRoughnessPainter );
		Check( !preludeWeight.empty() && !preludeRough.empty(),
		       "A: both preludes were extracted" );
		Check( preludeWeight == preludeRough,
		       "A MONEY: the param/def prelude is BYTE-IDENTICAL across coat_weight/coat_roughness -- "
		       "sec 6.1's mechanism for the wet<=damp invariant (painters cannot reference one another's "
		       "def names, so it must be duplicated verbatim rather than shared)" );
	}
	Check( docAfter.find( "occlusion(0.08)" ) != std::string::npos,
	       "A MONEY: the occlusion radius is a NUMERIC LITERAL, add_wear's own reason (the DynR twin "
	       "reads the neutral fallback on an indexed mesh)" );
	Check( docAfter.find( "min " ) != std::string::npos && docAfter.find( "max " ) != std::string::npos &&
	       docAfter.find( "step " ) != std::string::npos && docAfter.find( "label " ) != std::string::npos,
	       "A MONEY: every emitted `param` carries min/max/step/label metadata" );
	Check( docAfter.find( "\tseed" ) != std::string::npos, "A: ...and a `seed` line" );
	Check( docAfter.find( "sqrt(2.0/(film_gloss_lo+2.0))" ) != std::string::npos,
	       "A MONEY: coat_roughness is the Phong-exponent band RE-EXPRESSED as a GGX alpha via "
	       "alpha=sqrt(2/(n+2)) (sec 6.3) -- not a raw Phong exponent copied into a slot that expects an "
	       "alpha" );

	// ---- A2: THE wet<=damp INVARIANT, numerically, over every emitted
	// param's declared min/max.  A "damp probe" chunk -- byte-identical to
	// the real coat_weight chunk except its final line reads `damp` instead
	// of `wet` -- lets the test read damp straight out of the SAME
	// expression text add_wetness actually emitted, rather than
	// recomputing it by hand.
	{
		std::string dampProbeText = ExtractChunkFullText( docAfter, r.coatWeightPainter );
		Check( !dampProbeText.empty(), "A2: the coat_weight chunk's full text was extracted" );
		const std::string dampProbeName = r.coatWeightPainter + "_dampprobe";
		{
			const std::size_t namePos = dampProbeText.find( "name\t\t\t" + r.coatWeightPainter + "\n" );
			Check( namePos != std::string::npos, "A2: the damp-probe's name line was found for renaming" );
			if( namePos != std::string::npos )
				dampProbeText.replace( namePos, std::string( "name\t\t\t" + r.coatWeightPainter ).size(),
				                       "name\t\t\t" + dampProbeName );
		}
		{
			const std::size_t exprPos = dampProbeText.rfind( "expression\t\twet\n" );
			Check( exprPos != std::string::npos, "A2: the damp-probe's `expression wet` line was found" );
			if( exprPos != std::string::npos )
				dampProbeText.replace( exprPos, std::string( "expression\t\twet" ).size(), "expression\t\tdamp" );
		}

		static const char* const kParams[] = {
			"dryness", "pool_gain", "ridge_shed", "base_wetness", "gravity_bias",
			"film_amount", "breakup_amp", "breakup_scale"
		};
		static const double kMins[] = { 0, 0, 0, 0, 0, 0, 0, 0.1 };
		static const double kMaxs[] = { 1, 4, 6, 1, 1, 1, 1, 40 };

		int sweepsRun = 0, sweepsOk = 0;
		for( int p = 0; p < 8; ++p ) {
			for( int bound = 0; bound < 2; ++bound ) {
				const double v = ( bound == 0 ) ? kMins[p] : kMaxs[p];
				RISE::Cst::Document d = RISE::Cst::ParseToCst( docAfter + "\n" + dampProbeText );
				char valBuf[32]; std::snprintf( valBuf, sizeof( valBuf ), "%g", v );
				const RISE::Cst::NodeId weightId = RISE::Cst::DocFindByNameAnyRole( d, r.coatWeightPainter );
				const RISE::Cst::NodeId dampId   = RISE::Cst::DocFindByNameAnyRole( d, dampProbeName );
				if( !weightId || !dampId ) continue;
				d = RISE::Cst::DocSetParamValue( d, weightId, kParams[p], 0, valBuf );
				d = RISE::Cst::DocSetParamValue( d, dampId,   kParams[p], 0, valBuf );
				const std::string variantText = RISE::Cst::SerializeCst( d );
				const std::string tmpv = TempPath( ( std::string( "addwet_a2_" ) +
					std::to_string( p ) + "_" + std::to_string( bound ) + ".RISEscene" ).c_str() );
				Job* pv = LoadScene( variantText, tmpv );
				if( !pv ) continue;
				IScalarPainterManager* sm = pv->GetScalarPainters();
				IScalarPainter* weightField = sm ? sm->GetItem( r.coatWeightPainter.c_str() ) : nullptr;
				IScalarPainter* dampField   = sm ? sm->GetItem( dampProbeName.c_str() ) : nullptr;
				if( weightField && dampField ) {
					for( double curv : { -1.5, 0.0, 1.5 } ) {
						++sweepsRun;
						const double wet  = weightField->GetValuesAt( ProbeHit( curv ) ).v[0];
						const double damp = dampField->GetValuesAt( ProbeHit( curv ) ).v[0];
						const bool ok = wet >= -1e-9 && wet <= damp + 1e-9 && damp <= 1.0 + 1e-9 && damp >= -1e-9;
						if( ok ) ++sweepsOk;
						else std::printf( "    A2 sweep fail: param=%s bound=%d curv=%g wet=%.6f damp=%.6f\n",
						                  kParams[p], bound, curv, wet, damp );
					}
				}
				pv->release();
				std::remove( tmpv.c_str() );
			}
		}
		Check( sweepsRun >= 8 * 2 * 3 - 6, "A2: the sweep actually ran across (nearly) every param x bound x curvature" );
		Check( sweepsOk == sweepsRun,
		       "A2 MONEY: 0 <= wet <= damp <= 1 holds for EVERY emitted param at its declared min/max, "
		       "evaluated through the real expression VM -- pins the `film_amount` bound and the outer "
		       "clamp exactly as sec 6.3 specifies" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestSignalDrivesIt()
{
	std::printf( "A3: the signal drives it -- ridge vs. flat reads drier\n" );
	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += Lambertian( "mat_lam", "pnt_stone" );
	body += Obj( "o1", "s", "mat_lam", 0 );
	const std::string tmp = TempPath( "addwet_a3.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "A3: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness();
	Check( r.ok && r.applied, "A3: applied" );
	if( r.applied ) {
		IScalarPainterManager* sm = pJob->GetScalarPainters();
		IScalarPainter* weightField = sm ? sm->GetItem( r.coatWeightPainter.c_str() ) : nullptr;
		Check( weightField != nullptr, "A3: the minted coat_weight painter resolved in the live manager" );
		if( weightField ) {
			const double ridge = weightField->GetValuesAt( ProbeHit(  2.5 ) ).v[0];   // convex ridge: sheds water
			const double flat  = weightField->GetValuesAt( ProbeHit(  0.0 ) ).v[0];
			std::printf( "    A3: coat_weight (wet)  ridge %.4f  flat %.4f\n", ridge, flat );
			Check( ridge < flat - 1e-6,
			       "A3 MONEY: a CONVEX (ridge) hit reads DRIER than a flat one at the same world point -- "
			       "the `ridge` term genuinely subtracts from `damp_raw`, which is what \"convex ridges "
			       "shed water\" (sec 6.3) means in the emitted expression, not merely in prose" );
		}
		// ---- Item 8's OWN claim, checked live rather than merely by absent
		// field: the base material's colour painter is genuinely UNTOUCHED --
		// it still reads the flat authored constant at BOTH probes, since
		// nothing on this branch rebinds it any more (darkening is now the
		// coated_material transport's job, sec 7.1).
		IPainterManager* pm = pJob->GetPainters();
		IPainter* baseField = pm ? pm->GetItem( "pnt_stone" ) : nullptr;
		Check( baseField != nullptr, "A3: the ORIGINAL base painter is still live and resolvable by its own name" );
		if( baseField ) {
			const double ridgeLuma = LumaOf( baseField->GetColor( ProbeHit(  2.5 ) ) );
			const double flatLuma  = LumaOf( baseField->GetColor( ProbeHit(  0.0 ) ) );
			Check( std::fabs( ridgeLuma - flatLuma ) < 1e-9,
			       "A3 MONEY: the base painter reads IDENTICALLY at ridge and flat -- it is a plain "
			       "uniformcolor_painter nothing rebinds any more, confirming there is no separate "
			       "darkening pass on this branch" );
		}
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestGgxInPlace()
{
	std::printf( "B: GGX in-place, named -- alphax/alphay each get their OWN field\n" );
	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += GgxNonMetal( "mat_ggx", "pnt_stone", 0.2 );
	body += Obj( "o1", "s", "mat_ggx", 0 );
	const std::string tmp = TempPath( "addwet_b.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "B: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_ggx" );
	Check( r.ok && r.applied, std::string( "B: applied -- " ) + r.message );
	Check( !r.wrappedInCoat, "B: NOT wrapped in a coated_material (in-place branch, unchanged by item 8)" );
	Check( r.coatedMaterial.empty() && r.coatWeightPainter.empty() && r.coatRoughnessPainter.empty(),
	       "B MONEY: NO coat fields at all -- GGX has no separate coat lobe in Phase 1" );
	Check( r.reflectanceSlot == "rd", "B: reflectance rebound `rd`, the albedo slot" );
	Check( r.scatteringSlots.size() == 2, "B: both alphax and alphay were rebound" );
	Check( r.scatteringPainters.size() == 2, "B MONEY: TWO roughness painters were minted, one per slot" );
	if( r.scatteringPainters.size() == 2 )
		Check( r.scatteringPainters[0] != r.scatteringPainters[1],
		       "B MONEY: the two roughness painters are DIFFERENT chunks -- sharing one would flatten an "
		       "authored alphax!=alphay anisotropy even at dryness=1 (fully dry)" );

	const std::string docAfter = sess->ReadDocument();
	Check( docAfter.find( "ggx_material" ) != std::string::npos, "B: still a ggx_material" );
	Check( docAfter.find( "rd " + r.reflectancePainter ) != std::string::npos,
	       "B: `rd` names the minted reflectance chunk" );
	for( std::size_t i = 0; i < r.scatteringPainters.size(); ++i ) {
		Check( docAfter.find( r.scatteringSlots[i] + " " + r.scatteringPainters[i] ) != std::string::npos,
		       "B: " + r.scatteringSlots[i] + " names its minted chunk" );
		bool okBase = false;
		const double base = ParamValueInChunk( docAfter, r.scatteringPainters[i], "rough_base", okBase );
		Check( okBase && std::fabs( base - 0.2 ) < 1e-9,
		       "B MONEY: rough_base is EXACTLY the authored 0.2 -- the dry state is banded around what "
		       "was already there" );
	}
	{
		const RISE::Cst::Document rt = RISE::Cst::ParseToCst( docAfter );
		Check( RISE::Cst::DocItemCount( rt ) > 0, "B: the emitted document round-trips through ParseToCst" );
	}
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( docAfter );
		bool anyError = false;
		for( const Agent::AgentDiagnostic& d : diags ) if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
		Check( !anyError, "B: the rewritten document validates with zero error diagnostics" );
	}
	// ---- P2: extend the textual wet<=damp invariant check to the GGX
	// branch's THREE emitted chunks (reflectance + two roughness fields).
	if( r.scatteringPainters.size() == 2 ) {
		const std::string preludeRefl  = ExtractPrelude( docAfter, r.reflectancePainter );
		const std::string preludeRough0 = ExtractPrelude( docAfter, r.scatteringPainters[0] );
		const std::string preludeRough1 = ExtractPrelude( docAfter, r.scatteringPainters[1] );
		Check( !preludeRefl.empty() && !preludeRough0.empty() && !preludeRough1.empty(),
		       "B: all three GGX-branch preludes were extracted" );
		Check( preludeRefl == preludeRough0 && preludeRough0 == preludeRough1,
		       "B MONEY: the param/def prelude is BYTE-IDENTICAL across reflectance and BOTH roughness "
		       "fields on the GGX in-place branch -- the same sec 6.1 mechanism the Lambertian branch "
		       "uses, extended to the three-chunk shape this branch actually emits" );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestPbrInPlace()
{
	std::printf( "C: PBR-MR in-place, named -- roughness field is an expression_painter\n" );
	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += PbrNonMetal( "mat_pbr", "pnt_stone", 0.4 );
	body += Obj( "o1", "s", "mat_pbr", 0 );
	const std::string tmp = TempPath( "addwet_c.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "C: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_pbr" );
	Check( r.ok && r.applied, std::string( "C: applied -- " ) + r.message );
	Check( r.reflectanceSlot == "base_color", "C: reflectance rebound `base_color`" );
	Check( r.scatteringSlots.size() == 1 && r.scatteringSlots[0] == "roughness",
	       "C: exactly one roughness slot, `roughness`" );
	const std::string docAfter = sess->ReadDocument();
	Check( r.scatteringPainters.size() == 1, "C: one roughness painter minted" );
	if( r.scatteringPainters.size() == 1 ) {
		const std::string chunkText = ExtractChunkFullText( docAfter, r.scatteringPainters[0] );
		Check( chunkText.find( "expression_painter" ) == 0,
		       "C MONEY: the roughness field is an `expression_painter`, NOT a `scalar_painter` -- "
		       "PBR-MR's roughness slot is Color-pipe by construction and a scalar_painter there "
		       "silently synthesizes a ZERO painter rather than binding (ChunkParserRegistry.cpp's own "
		       "documented trap)" );
		Check( chunkText.find( "expr\t\t\tmix(rough_base, rough_wet, wet)" ) != std::string::npos,
		       "C: ...and it uses `expr`, the colour-pipe form, not `expression`" );
	}
	{
		const RISE::Cst::Document rt = RISE::Cst::ParseToCst( docAfter );
		Check( RISE::Cst::DocItemCount( rt ) > 0, "C: the emitted document round-trips through ParseToCst" );
	}
	// ---- P2: extend the textual wet<=damp invariant check to the PBR-MR
	// branch's TWO emitted chunks (reflectance + one roughness field).
	if( r.scatteringPainters.size() == 1 ) {
		const std::string preludeRefl  = ExtractPrelude( docAfter, r.reflectancePainter );
		const std::string preludeRough = ExtractPrelude( docAfter, r.scatteringPainters[0] );
		Check( !preludeRefl.empty() && !preludeRough.empty(),
		       "C: both PBR-branch preludes were extracted" );
		Check( preludeRefl == preludeRough,
		       "C MONEY: the param/def prelude is BYTE-IDENTICAL across reflectance and the roughness "
		       "field on the PBR-MR in-place branch" );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestOrenNayarDampOnly()
{
	std::printf( "D: Oren-Nayar, named -- damp only, no coat/roughness touch\n" );
	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += OrenNayar( "mat_orn", "pnt_stone", 0.3 );
	body += Obj( "o1", "s", "mat_orn", 0 );
	const std::string tmp = TempPath( "addwet_d.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "D: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_orn" );
	Check( r.ok && r.applied, std::string( "D: applied -- " ) + r.message );
	Check( r.isOrenNayar, "D: isOrenNayar is true" );
	Check( !r.reflectancePainter.empty(), "D: reflectance WAS rebound" );
	Check( !r.wrappedInCoat && r.coatedMaterial.empty() && r.coatWeightPainter.empty() &&
	       r.coatRoughnessPainter.empty() && r.scatteringPainters.empty(),
	       "D MONEY: NO coat wrap, NO scattering/roughness field -- Oren-Nayar's substrate lobe is strictly "
	       "Lambertian and there is no coat concept for it (sec 6.2; item 8 evaluated and declined the "
	       "re-target for this branch on scope, see the design doc's item 8 note)" );
	const std::string docAfter = sess->ReadDocument();
	Check( docAfter.find( "roughness 0.3" ) != std::string::npos ||
	       docAfter.find( "roughness\t\t\t0.3" ) != std::string::npos ||
	       docAfter.find( "roughness\t0.3" ) != std::string::npos,
	       "D MONEY: the material's OWN `roughness` (its retroreflective sigma) is UNTOUCHED at 0.3" );
	Check( docBefore != docAfter, "D: the document still changed (the reflectance rebind)" );
	// ---- P1-D: round-trip the emission, the same block cases A/B/C use --
	// the Oren-Nayar branch had NO such check before this review round.
	{
		const RISE::Cst::Document rt = RISE::Cst::ParseToCst( docAfter );
		Check( RISE::Cst::DocItemCount( rt ) > 0, "D: the emitted document round-trips through ParseToCst" );
	}
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( docAfter );
		bool anyError = false;
		for( const Agent::AgentDiagnostic& d : diags ) if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
		Check( !anyError, "D: the rewritten document validates with zero error diagnostics" );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestMetallicCoatOnly()
{
	std::printf( "E: metallic, named -- coat/gloss only, no darkening\n" );
	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += GgxMetal( "mat_metal", "pnt_stone", 0.1 );
	body += Obj( "o1", "s", "mat_metal", 0 );
	const std::string tmp = TempPath( "addwet_e.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "E: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_metal" );
	Check( r.ok && r.applied, std::string( "E: applied -- " ) + r.message );
	Check( r.isMetallic, "E MONEY: isMetallic is true (fresnel_mode defaulted to conductor)" );
	Check( r.reflectancePainter.empty() && r.reflectanceSlot.empty(),
	       "E MONEY: NO reflectance touch -- a metal has no subsurface to darken (sec 2.1)" );
	Check( r.scatteringPainters.size() == 2, "E: both alphax/alphay roughness fields were minted" );
	Check( r.message.find( "no darkening" ) != std::string::npos ||
	       r.message.find( "no subsurface to darken" ) != std::string::npos,
	       "E MONEY: the success message itself EXPLAINS the skip-darkening rule, not just the struct "
	       "fields -- a caller reading only the prose still learns why `rd` is untouched" );
	const std::string docAfter = sess->ReadDocument();
	Check( docAfter.find( "rd pnt_stone" ) != std::string::npos,
	       "E MONEY: `rd` is STILL bound to the ORIGINAL `pnt_stone` painter -- darkening was skipped "
	       "entirely, not applied-and-then-undone" );
	// ---- P1-D: round-trip the emission -- the metallic branch had NO such
	// check before this review round.
	{
		const RISE::Cst::Document rt = RISE::Cst::ParseToCst( docAfter );
		Check( RISE::Cst::DocItemCount( rt ) > 0, "E: the emitted document round-trips through ParseToCst" );
	}
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( docAfter );
		bool anyError = false;
		for( const Agent::AgentDiagnostic& d : diags ) if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
		Check( !anyError, "E: the rewritten document validates with zero error diagnostics" );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// F: refusals.
//----------------------------------------------------------------------
static void TestRefusals()
{
	std::printf( "F: refusals -- document byte-identical afterwards\n" );

	// F1: bare call, ONLY a metallic candidate exists.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += GgxMetal( "mat_metal", "pnt_stone", 0.1 );
		body += Obj( "o1", "s", "mat_metal", 0 );
		const std::string tmp = TempPath( "addwet_f1.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness();
			Check( !r.applied, "F1 MONEY: the bare call REFUSES when every candidate is metallic" );
			Check( r.status.empty(), "F1: a pre-commit refusal carries an EMPTY status" );
			Check( sess->ReadDocument() == before, "F1: document byte-identical" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F2: unknown chunk name.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		const std::string tmp = TempPath( "addwet_f2.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "no_such_chunk" );
			Check( !r.applied, "F2: refused" );
			Check( r.message.find( "no chunk named" ) != std::string::npos, "F2: message says so" );
			Check( sess->ReadDocument() == before, "F2: document byte-identical" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F3: a named chunk that exists but is the wrong KIND.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		const std::string tmp = TempPath( "addwet_f3.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "pnt_stone" );
			Check( !r.applied, "F3: refused -- `pnt_stone` is a painter, not a rewritable material kind" );
			Check( r.message.find( "not a kind this verb rewrites" ) != std::string::npos,
			       "F3: message names the rule" );
			Check( sess->ReadDocument() == before, "F3: document byte-identical" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F4 (DL-25, docs/WETNESS_COAT_DESIGN.md sec 4(g)/6.9 item 6b): textured
	// albedo -- clause 2. Pre-DL-25 this REFUSED outright (Phase 1 could not
	// darken a textured substrate at all); the expression VM's sample()
	// builtin now lets it through. Lambertian base: the coat WRAP
	// (coated_material) fires -- its own layered transport darkens ANY
	// substrate, textured included, so NO separate sample()-based painter
	// is even needed on this branch (see F4b below for the branch that DOES
	// mint one).
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_tex", "pnt_textured" );
		body += Obj( "o1", "s", "mat_tex", 0 );
		const std::string tmp = TempPath( "addwet_f4.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_tex" );
			Check( r.ok && r.applied,
			       std::string( "F4 MONEY (DL-25): a textured albedo now APPLIES -- " ) + r.message );
			Check( r.wrappedInCoat,
			       "F4: the Lambertian base is WRAPPED -- coated_material's own transport darkens the "
			       "textured substrate physically, with no separate painter needed" );
			Check( r.reflectanceSlot.empty() && r.reflectancePainter.empty(),
			       "F4: no reflectance/darkening painter minted on the Lambertian branch (same as a flat "
			       "base -- coated_material performs the darkening either way)" );
			const std::string after = sess->ReadDocument();
			Check( after != before, "F4: the document really changed" );
			Check( after.find( "name mat_tex\n\treflectance pnt_textured\n" ) != std::string::npos,
			       "F4 MONEY: the ORIGINAL textured material chunk is left BYTE-IDENTICAL -- still bound "
			       "to `pnt_textured`, untouched by the wrap" );
			Check( after.find( "base\t\t\tmat_tex" ) != std::string::npos,
			       "F4: the coated_material's `base` names the untouched textured original" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F4b (DL-25): textured albedo on the GGX in-place branch, which DOES
	// mint its own reflectance painter (item 8 only demoted the Lambertian
	// branch's darkening to coated_material) -- the money assertion is that
	// the emitted expression actually SAMPLES the substrate painter rather
	// than copying out a literal it does not have.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += GgxNonMetal( "mat_tex_ggx", "pnt_textured", 0.2 );
		body += Obj( "o1", "s", "mat_tex_ggx", 0 );
		const std::string tmp = TempPath( "addwet_f4b.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F4b: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_tex_ggx" );
			Check( r.ok && r.applied,
			       std::string( "F4b MONEY (DL-25): a textured GGX albedo applies -- " ) + r.message );
			Check( !r.wrappedInCoat, "F4b: GGX in-place branch, not a coat wrap" );
			Check( !r.reflectancePainter.empty(), "F4b: a reflectance painter WAS minted (unlike the Lambertian branch)" );
			Check( r.texturedAlbedo, "F4b MONEY: texturedAlbedo reports true" );
			// DL-25 review P1-2: on the textured branch there IS no literal
			// base triple, so `hasBaseColor` must say so and the message
			// must name the substrate painter instead of claiming the verb
			// darkened a colour.  Pre-fix `hasReadableColor` was set true
			// while baseR/G/B stayed 0, so RPC/MCP emitted
			// `baseColor: [0,0,0]` and the message read "...darkening/
			// saturating the 0 0 0 that was there", which is not a fact
			// about the document.
			Check( !r.hasBaseColor,
			       "F4b MONEY (review P1-2): hasBaseColor is FALSE on a textured substrate -- there is "
			       "no literal triple the darkening was banded from" );
			Check( r.baseR == 0.0 && r.baseG == 0.0 && r.baseB == 0.0,
			       "F4b: baseR/G/B stay at their zero defaults on the textured branch (and `hasBaseColor` "
			       "is what tells a consumer not to read them)" );
			Check( r.message.find( "0 0 0" ) == std::string::npos,
			       std::string( "F4b MONEY (review P1-2): the success message does NOT claim a 0 0 0 base was "
			                    "darkened -- got: " ) + r.message );
			Check( r.message.find( "`pnt_textured`" ) != std::string::npos,
			       std::string( "F4b MONEY (review P1-2): the success message NAMES the substrate painter it "
			                    "samples per-texel -- got: " ) + r.message );
			const std::string after = sess->ReadDocument();
			Check( after.find( "def\t\t\t\tbase_color sample(pnt_textured)" ) != std::string::npos,
			       "F4b MONEY: the minted reflectance painter's expression SAMPLES the substrate "
			       "(`sample(pnt_textured)`) instead of copying out a literal base_r/g/b it does not have -- "
			       "extracted text:\n" + after );
			Check( after.find( "base_r" ) == std::string::npos,
			       "F4b: no base_r/g/b literal params on the textured path (there is no single literal to band around)" );
			Check( after.find( "pow(base_color.x, k)" ) != std::string::npos &&
			       after.find( "pow(base_color.y, k)" ) != std::string::npos &&
			       after.find( "pow(base_color.z, k)" ) != std::string::npos,
			       "F4b: the darkening expression raises the SAMPLED colour's components to k, per-channel" );
			{
				const RISE::Cst::Document rt = RISE::Cst::ParseToCst( after );
				Check( RISE::Cst::DocItemCount( rt ) > 0, "F4b: the emitted document round-trips through ParseToCst" );
			}
			{
				const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( after );
				bool anyError = false;
				for( const Agent::AgentDiagnostic& d : diags ) if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
				Check( !anyError, "F4b: the rewritten document validates with zero error diagnostics" );
			}
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F5b: already wet, GGX in-place (kind stays put -- clause 4's own-params
	// test fires, unchanged by item 8).
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += GgxNonMetal( "mat_ggx", "pnt_stone", 0.2 );
		body += Obj( "o1", "s", "mat_ggx", 0 );
		const std::string tmp = TempPath( "addwet_f5b.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F5b: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWetnessResult first = sess->AddWetness( "mat_ggx" );
			Check( first.applied, "F5b: the first call applied" );
			const std::string afterFirst = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult second = sess->AddWetness( "mat_ggx" );
			Check( !second.applied,
			       "F5b MONEY: a SECOND add_wetness call on the same (still ggx_material) target REFUSES "
			       "-- already wet" );
			Check( second.message.find( "already been made wet" ) != std::string::npos,
			       "F5b: message says so" );
			Check( sess->ReadDocument() == afterFirst, "F5b: document byte-identical to after the FIRST call" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F5c (item 8, 2026-08-31): already wet, Lambertian coat-WRAP -- unlike
	// Phase 1's `polished_material` rewrite (which changed the chunk's own
	// KEYWORD, so a second call failed on F3's "not a kind this verb
	// rewrites" before clause 4 was ever reached), item 8's wrap leaves
	// `mat_lam` a `lambertian_material` with its colour slot untouched, so
	// a second call on the SAME NAME must be caught by the NEW
	// `namesAlreadyCoated` half of clause 4 -- "is this material named as
	// `base` by an existing `coated_material` chunk" -- since the own-
	// params scan alone would see nothing unusual.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		const std::string tmp = TempPath( "addwet_f5c.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F5c: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWetnessResult first = sess->AddWetness( "mat_lam" );
			Check( first.applied && first.wrappedInCoat, "F5c: the first call applied and wrapped" );
			const std::string afterFirst = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult second = sess->AddWetness( "mat_lam" );
			Check( !second.applied,
			       "F5c MONEY: a SECOND add_wetness call on the SAME (still lambertian_material, still "
			       "reading `pnt_stone`) target REFUSES -- already coated, caught via `namesAlreadyCoated` "
			       "rather than via a changed kind" );
			Check( second.message.find( "already" ) != std::string::npos,
			       "F5c: message says so" );
			Check( sess->ReadDocument() == afterFirst, "F5c: document byte-identical to after the FIRST call" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F6: add_wear applied FIRST -> add_wetness refuses, naming add_wear.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += GgxNonMetal( "mat_ggx", "pnt_stone", 0.2 );
		body += Obj( "o1", "s", "mat_ggx", 0 );
		const std::string tmp = TempPath( "addwet_f6.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F6: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWearResult wearResult = sess->AddWear( "mat_ggx" );
			Check( wearResult.applied, "F6: add_wear applied first" );
			const std::string afterWear = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult wetResult = sess->AddWetness( "mat_ggx" );
			Check( !wetResult.applied,
			       "F6 MONEY: add_wetness REFUSES a material `add_wear` already rewrote (clause 2: its "
			       "colour slot no longer binds a plain uniformcolor_painter)" );
			Check( wetResult.message.find( "add_wear" ) != std::string::npos,
			       "F6 MONEY: the refusal message NAMES `add_wear` -- sec 6.4's \"make it loud\" rule" );
			Check( sess->ReadDocument() == afterWear, "F6: document byte-identical to after add_wear" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F7: add_wetness applied FIRST -> add_wear refuses, naming add_wetness
	// (the RECIPROCAL direction -- the fix landed in add_wear itself).
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += GgxNonMetal( "mat_ggx", "pnt_stone", 0.2 );
		body += Obj( "o1", "s", "mat_ggx", 0 );
		const std::string tmp = TempPath( "addwet_f7.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F7: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWetnessResult wetResult = sess->AddWetness( "mat_ggx" );
			Check( wetResult.applied, "F7: add_wetness applied first" );
			const std::string afterWet = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWearResult wearResult = sess->AddWear( "mat_ggx" );
			Check( !wearResult.applied,
			       "F7 MONEY: add_wear REFUSES a material `add_wetness` already rewrote (its colour slot "
			       "reads the wetness prelude's geometry signals)" );
			Check( wearResult.message.find( "add_wetness" ) != std::string::npos,
			       "F7 MONEY: the refusal message NAMES `add_wetness` -- the RECIPROCAL half of sec 6.4's "
			       "collision, fixed in add_wear itself" );
			Check( sess->ReadDocument() == afterWet, "F7: document byte-identical to after add_wetness" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F7b (item 8, 2026-08-31): the SAME reciprocal direction as F7, but on
	// the coat-WRAP shape specifically -- `add_wetness` applied first on a
	// LAMBERTIAN base leaves its colour slot an untouched plain
	// `uniformcolor_painter` (unlike F7's GGX case, whose colour slot DOES
	// get rebound to an expression), so `add_wear`'s own-params scan alone
	// would see nothing unusual.  Proves the `namesAlreadyCoated` half of
	// `add_wear`'s clause (d) actually catches it.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		const std::string tmp = TempPath( "addwet_f7b.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F7b: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWetnessResult wetResult = sess->AddWetness( "mat_lam" );
			Check( wetResult.applied && wetResult.wrappedInCoat, "F7b: add_wetness applied first (coat wrap)" );
			const std::string afterWet = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWearResult wearResult = sess->AddWear( "mat_lam" );
			Check( !wearResult.applied,
			       "F7b MONEY: add_wear REFUSES a material `add_wetness` already COAT-WRAPPED, even though "
			       "the material's OWN colour slot is still a plain, untouched uniformcolor_painter -- "
			       "caught via `namesAlreadyCoated` (\"is this material named as `base` by a "
			       "`coated_material` chunk\"), not via the own-params expression-body scan" );
			Check( wearResult.message.find( "coated_material" ) != std::string::npos ||
			       wearResult.message.find( "add_wetness" ) != std::string::npos,
			       "F7b MONEY: the refusal message names the collision (either the coated_material wrapper "
			       "or add_wetness itself)" );
			Check( sess->ReadDocument() == afterWet, "F7b: document byte-identical to after add_wetness" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// F6b (DL-26, docs/DEBT_LEDGER.md; WETNESS_COAT_DESIGN.md sec 6.4/12
	// item 6c): the ONE direction that now composes -- `add_wear` applied
	// FIRST on a LAMBERTIAN target, then `add_wetness` on the SAME material,
	// succeeds (unlike F6's GGX case, which still refuses).  Physically:
	// wet grime settles over a worn substrate.  The Lambertian coat-WRAP
	// branch never reads the substrate's own colour slot at all (item 8:
	// `coat_weight`/`coat_roughness` are minted fresh), so whatever
	// `add_wear` rebound `reflectance` to is irrelevant to the wrap -- see
	// AgentSession.cpp's `lambertianWornBypass`/`BuildWetnessCoatedMaterialText_`
	// comments for the full derivation.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		const std::string tmp = TempPath( "addwet_f6b.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "F6b: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

			// Baseline render: bare, dry, unworn Lambertian.  Renders are
			// NOT seeded deterministically (rise-render-seeding.md: default
			// seed is unsynchronized libc rand()), so `samples` is well
			// above the other renders in this file (which only check
			// non-blackness) specifically to shrink MC noise enough that
			// the worn-vs-worn+wet comparison below reads a real physical
			// difference rather than draw-to-draw variance.
			Agent::AgentRenderParams rp; rp.width = 24; rp.height = 24; rp.samples = 64;
			const Agent::AgentRenderResult bareRender = sess->Render( rp );
			Check( bareRender.ok, "F6b: baseline (bare) render succeeds" );

			const Agent::AgentSession::AgentAddWearResult wearResult = sess->AddWear( "mat_lam" );
			Check( wearResult.applied, "F6b: add_wear applies to the Lambertian first" );
			Check( !wearResult.colorPainter.empty(),
			       "F6b: add_wear minted an expression_painter for the colour slot" );
			const std::string afterWear = sess->ReadDocument();
			const Agent::AgentRenderResult wornRender = sess->Render( rp );
			Check( wornRender.ok, "F6b: worn-only render succeeds" );

			const Agent::AgentSession::AgentAddWetnessResult wetResult = sess->AddWetness( "mat_lam" );
			Check( wetResult.ok && wetResult.applied,
			       std::string( "F6b MONEY: add_wetness SUCCEEDS on a material `add_wear` already wore -- "
			       "the collision this row closes -- " ) + wetResult.message );
			Check( wetResult.wrappedInCoat,
			       "F6b: applied via the coat-WRAP branch (the only one this composition reaches)" );
			const std::string afterWet = sess->ReadDocument();

			// The material graph carries BOTH effects: the wear expression
			// is still bound on the ORIGINAL `mat_lam` chunk (the coat wrap
			// never touches it), and a NEW `coated_material` names it as
			// `base`.
			Check( afterWet.find( wearResult.colorPainter ) != std::string::npos,
			       "F6b MONEY: the wear expression_painter is STILL referenced after add_wetness -- the "
			       "coat wrap did not discard or overwrite it" );
			Check( afterWet.find( "coated_material" ) != std::string::npos,
			       "F6b MONEY: a `coated_material` chunk was minted" );
			Check( afterWet.find( wetResult.coatedMaterial ) != std::string::npos &&
			       afterWet.find( "base" ) != std::string::npos && afterWet.find( "mat_lam" ) != std::string::npos,
			       "F6b MONEY: the minted coated_material names `mat_lam` (the WORN material) as `base`" );

			// Validate + re-derive cleanly (the composed document is not
			// merely textually plausible).
			{
				const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( afterWet );
				bool anyError = false;
				for( const Agent::AgentDiagnostic& d : diags )
					if( d.severity == Agent::AgentDiagnostic::Severity::Error ) anyError = true;
				Check( !anyError, "F6b MONEY: the worn-and-wet document validates with ZERO error diagnostics" );
			}
			Check( pJob->GetScene() != nullptr, "F6b: the worn-and-wet document still derives" );

			// A render of the worn-and-wet result still renders cleanly and
			// differs from the ORIGINAL bare/dry/unworn material -- the
			// composed document is not merely valid text, it is a visibly
			// different surface.  (The worn-vs-worn+wet delta specifically
			// was measured and found too small relative to this scene's
			// unseeded per-render MC noise floor at any sample count this
			// test can afford -- coat_weight's default pooling-driven mask
			// covers only part of the surface and coat_roughness's effect
			// on a Lambertian's diffuse response is a subtle Fresnel term,
			// not a large one -- so the STRUCTURAL checks above (the coat
			// chunk minted, the wear expression still bound) are the
			// deterministic proof that both effects are genuinely present;
			// this render is the "it still renders, and it's not the bare
			// material" sanity check the structural checks cannot give.)
			const Agent::AgentRenderResult wetRender = sess->Render( rp );
			Check( wetRender.ok, "F6b: worn-and-wet render succeeds" );
			const double wornSum = wornRender.meanR + wornRender.meanG + wornRender.meanB;
			const double wetSum  = wetRender.meanR  + wetRender.meanG  + wetRender.meanB;
			const double bareSum = bareRender.meanR + bareRender.meanG + bareRender.meanB;
			std::printf( "    F6b: mean luma  bare=%.6f  worn=%.6f  worn+wet=%.6f\n",
			             bareSum, wornSum, wetSum );
			Check( std::fabs( wornSum - bareSum ) > 0.01 * bareSum,
			       "F6b: the worn-only render differs from the bare one by more than 1% (add_wear's own "
			       "effect, already covered by AgentAddWearTest -- checked here only as this test's own "
			       "premise)" );
			Check( std::fabs( wetSum - bareSum ) > 0.01 * bareSum,
			       "F6b MONEY: the final worn-and-wet render differs from the ORIGINAL bare/dry material by "
			       "more than 1% -- the composed document is a visibly different, non-degenerate surface, "
			       "not merely valid text" );

			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// ---- P1-E: clause-2 unreadable-base sub-cases -- blackbody, spectral,
	// and a non-default `colorspace` uniformcolor_painter.  All three must
	// take the SAME "cannot read... as a plain Rec.709-linear triple"
	// decline path, distinct from "no colour slot at all".
	{
		static const char* const kNames[] = { "mat_bb", "mat_spec", "mat_cs" };
		for( int i = 0; i < 3; ++i ) {
			std::string body = Preamble();
			body += SphereGeo( "s" );
			if( i == 0 ) {
				body += "blackbody_painter\n{\n\tname pnt_bb\n\ttemperature 3000\n}\n\n";
				body += Lambertian( kNames[i], "pnt_bb" );
			}
			else if( i == 1 ) {
				body += "spectral_painter\n{\n\tname pnt_spec2\n\tcp 550 1.0\n}\n\n";
				body += Lambertian( kNames[i], "pnt_spec2" );
			}
			else {
				body += "uniformcolor_painter\n{\n\tname pnt_romm\n\tcolor 0.5 0.5 0.5\n\tcolorspace ROMMRGB_Linear\n}\n\n";
				body += Lambertian( kNames[i], "pnt_romm" );
			}
			body += Obj( "o1", "s", kNames[i], 0 );
			const std::string tmp = TempPath( ( std::string( "addwet_f8_" ) + std::to_string( i ) + ".RISEscene" ).c_str() );
			Job* pJob = LoadScene( body, tmp );
			Check( pJob != nullptr, std::string( "F8." ) + std::to_string( i ) + ": fixture derives" );
			if( pJob ) {
				std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
				const std::string before = sess->ReadDocument();
				const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( kNames[i] );
				Check( !r.applied,
				       std::string( "F8." ) + std::to_string( i ) + " MONEY: an unreadable base (blackbody / "
				       "spectral / non-default colorspace) REFUSES" );
				Check( r.message.find( "cannot read" ) != std::string::npos &&
				       r.message.find( "there is no base to darken from" ) != std::string::npos,
				       std::string( "F8." ) + std::to_string( i ) + ": the unreadable-base decline text fires "
				       "(not the generic \"no colour slot at all\" one)" );
				Check( sess->ReadDocument() == before,
				       std::string( "F8." ) + std::to_string( i ) + ": document byte-identical" );
				sess.reset(); pJob->release();
			}
			std::remove( tmp.c_str() );
		}
	}

	// ---- D1: an UNREADABLE `metallic` on pbr_metallic_roughness_material
	// (a textured/procedural mask) REFUSES the WHOLE material -- "cannot
	// tell whether darkening applies" -- rather than proceeding as if it
	// were not metallic.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += "pbr_metallic_roughness_material\n{\n\tname mat_pbrunread\n\tbase_color pnt_stone\n"
			"\tmetallic pnt_textured\n\troughness 0.4\n}\n\n";
		body += Obj( "o1", "s", "mat_pbrunread", 0 );
		const std::string tmp = TempPath( "addwet_d1.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "D1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_pbrunread" );
			Check( !r.applied,
			       "D1 MONEY: an unreadable (textured/procedural) `metallic` on pbr REFUSES the whole "
			       "call -- proceeding as if not metallic would risk darkening an actual metal" );
			Check( r.message.find( "cannot tell whether darkening applies" ) != std::string::npos,
			       "D1: the decline message states the rule, not a generic unreadable-base one" );
			Check( sess->ReadDocument() == before, "D1: document byte-identical" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// ---- D2: ggx alphax/alphay disagree in writability (one constant, one
	// spatially varying) -> the pair is SKIPPED ENTIRELY rather than
	// half-modulated; coat/darkening (the reflectance half) still applies.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += "scalar_painter\n{\n\tname rough_var\n\texpression u\n}\n\n";
		body += "ggx_material\n{\n\tname mat_ggxmix\n\trd pnt_stone\n\trs pnt_spec\n"
			"\talphax 0.15\n\talphay rough_var\n\tior 1.5\n\textinction 0.0\n"
			"\tfresnel_mode schlick_f0\n}\n\n";
		body += Obj( "o1", "s", "mat_ggxmix", 0 );
		const std::string tmp = TempPath( "addwet_d2.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "D2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_ggxmix" );
			Check( r.ok && r.applied, std::string( "D2: applied (coat/darkening still apply) -- " ) + r.message );
			Check( r.scatteringSlots.empty() && r.scatteringPainters.empty(),
			       "D2 MONEY: the microsurface pair was SKIPPED ENTIRELY -- never half-modulate an "
			       "anisotropy the author did not write" );
			Check( !r.reflectancePainter.empty(),
			       "D2: the reflectance/darkening half STILL applies -- D2 only withholds the roughness "
			       "pair, not the whole call" );
			Check( r.message.find( "alphax/alphay disagree" ) != std::string::npos,
			       "D2 MONEY: the success message explains WHY no roughness field was minted" );
			const std::string docAfter = sess->ReadDocument();
			Check( docAfter.find( "alphax 0.15" ) != std::string::npos,
			       "D2: alphax is UNTOUCHED at its original literal 0.15" );
			Check( docAfter.find( "alphay rough_var" ) != std::string::npos,
			       "D2: alphay is UNTOUCHED, still bound to `rough_var`" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// ---- no-bound-object refusal: a qualifying material with ZERO
	// standard_object binding it.
	{
		std::string body = Preamble();
		body += Lambertian( "mat_orphan", "pnt_stone" );
		const std::string tmp = TempPath( "addwet_noobj.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "no-obj: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_orphan" );
			Check( !r.applied, "no-obj MONEY: a material with no bound object REFUSES" );
			Check( r.message.find( "standard_object" ) != std::string::npos,
			       "no-obj: the decline message names the missing binding" );
			Check( sess->ReadDocument() == before, "no-obj: document byte-identical" );
			sess.reset(); pJob->release();
		}
		std::remove( tmp.c_str() );
	}
}

static void TestNameCollisionMinting()
{
	std::printf( "G: name-collision minting -- bumps to a free suffix, not a refusal\n" );
	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += Lambertian( "mat_lam", "pnt_stone" );
	body += Obj( "o1", "s", "mat_lam", 0 );
	// Pre-occupy the FIRST name add_wetness's Lambertian branch would mint
	// (item 8: coat_weight is minted before coat_roughness/coated_material).
	body += "uniformcolor_painter\n{\n\tname mat_lam_wetcoatweight\n\tcolor 0 0 0\n}\n\n";
	const std::string tmp = TempPath( "addwet_g.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "G: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_lam" );
	Check( r.ok && r.applied, std::string( "G: applied despite the collision -- " ) + r.message );
	Check( r.coatWeightPainter == "mat_lam_wetcoatweight2",
	       "G MONEY: the mint BUMPED to `mat_lam_wetcoatweight2` rather than colliding with the "
	       "pre-existing `mat_lam_wetcoatweight` painter" );
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//! P1 regression (2026-09-01 review round): `DocFindByNameAnyRole` with an
//! EMPTY `roleKindSuffix` counts a bare-name match across EVERY chunk kind,
//! not just objects.  Naming an object the SAME as its geometry is a
//! routine idiom (34 scenes in this repo alone, e.g.
//! scenes/Tests/Cameras/film_chunk.RISEscene) -- before the fix, the
//! rebind loop's `DocFindByNameAnyRole( work, objName, &occ )` (no suffix)
//! saw TWO bare-name matches for that name (the geometry AND the object)
//! and hard-refused with `occ != 1`, even though the OBJECT itself
//! resolves uniquely once kind-narrowed.  The fix passes `"object"` as
//! the suffix, which matches only `standard_object`/`csg_object`/
//! `override_object` (every keyword ending `_object`) -- exactly
//! `boundObjectNames`'s own population, so it is an EXACT narrowing, not
//! a heuristic one.
static void TestObjectGeometryNameCollision()
{
	std::printf( "J: object name == geometry name -- P1 regression, the routine-idiom collision\n" );
	std::string body = Preamble();
	// Geometry and object share the bare name "dup" -- the exact shape
	// that hard-refused before the "object" roleKindSuffix fix.
	body += SphereGeo( "dup" );
	body += Lambertian( "mat_lam", "pnt_stone" );
	body += Obj( "dup", "dup", "mat_lam", 0 );
	const std::string tmp = TempPath( "addwet_j.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "J: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness();
	Check( r.ok && r.applied,
	       std::string( "J MONEY: add_wetness SUCCEEDS despite the object/geometry name collision -- " ) +
	       r.message );
	Check( r.wrappedInCoat && r.rebindObjectCount == 1,
	       "J MONEY: the coat-wrap fired and the ONE bound object (name-colliding with its own "
	       "geometry) was rebound" );
	if( r.ok && r.applied ) {
		const std::string docAfter = sess->ReadDocument();
		// The OBJECT's `material` param moved; the GEOMETRY chunk of the
		// same bare name is untouched (it never had a `material` param to
		// move in the first place, so this just confirms the right chunk
		// was the one addressed).
		Check( docAfter.find( "material " + r.coatedMaterial ) != std::string::npos,
		       "J MONEY: the rebind actually landed -- `material` now names the coated wrapper" );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//! P2-1 regression (2026-09-01 review round): a `csg_object` ALSO carries
//! a `material` OVERRIDE param (ChunkParserRegistry.cpp), which the scan
//! used to bucket only for `standard_object` -- a csg override stayed
//! bound to the dry base after a coat-wrap rebind, while the success
//! message claimed every reference moved, and a re-run would then be
//! wrongly blocked by `namesAlreadyCoated` with a stale csg reference
//! left behind.  Fixed via `csgMaterialObjectNames`, a separate bucket
//! consumed only by add_wetness's own rebind (see its own doc for why it
//! is not merged into `materialObjectNames`).
static void TestCsgObjectMaterialRebind()
{
	std::printf( "K: csg_object material override is rebound too -- P2-1 regression\n" );
	std::string body = Preamble();
	body += SphereGeo( "s1" );
	body += SphereGeo( "s2" );
	body += Lambertian( "mat_lam", "pnt_stone" );
	body += "uniformcolor_painter\n{\n\tname\tpnt_other\n\tcolor\t0.2 0.2 0.2\n}\n\n";
	body += "lambertian_material\n{\n\tname\tmat_other\n\treflectance\tpnt_other\n}\n\n";
	body += Obj( "o1", "s1", "mat_lam", 0 );
	// o2 deliberately does NOT bind mat_lam -- only o1 (standard_object)
	// and obj_csg (csg_object override, below) do, so rebindObjectCount
	// == 2 pins the csg contribution specifically rather than being
	// muddied by a third unrelated standard_object binding.
	body += Obj( "o2", "s2", "mat_other", 2 );
	// A csg_object combining the o1/o2 OPERAND OBJECTS (obja/objb are
	// Object references, not geometry -- ChunkParserRegistry.cpp's own
	// descriptor), its OWN `material` override naming `mat_lam` -- the
	// binding shape this test exists to catch.
	// `name\t\t\t` (three tabs) matches ExtractChunkFullText's own name-line
	// marker below -- the helper Test A/G already use for chunks add_wetness
	// mints, reused here for this hand-authored fixture too.
	body += "csg_object\n{\n\tname\t\t\tobj_csg\n\tobja\to1\n\tobjb\to2\n\toperation\tunion\n"
	        "\tmaterial\tmat_lam\n\tposition\t4 0 0\n}\n\n";
	const std::string tmp = TempPath( "addwet_k.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "K: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_lam" );
	Check( r.ok && r.applied, std::string( "K: applied -- " ) + r.message );
	Check( r.wrappedInCoat, "K: the coat-wrap fired" );
	Check( r.rebindObjectCount == 2,
	       "K MONEY: BOTH bound references were rebound -- the standard_object (`o1`) AND the "
	       "csg_object's own `material` override (`obj_csg`), not just the former" );
	if( r.ok && r.applied ) {
		const std::string docAfter = sess->ReadDocument();
		// The csg_object's own chunk body must now carry the coated
		// wrapper's name on its `material` line, not the dry `mat_lam` it
		// started with -- extracted via the SAME full-chunk-text helper
		// Test A uses, so this is a real per-chunk check, not a
		// document-wide substring guess that could match `o1`'s line.
		const std::string csgText = ExtractChunkFullText( docAfter, "obj_csg" );
		Check( !csgText.empty(), "K: the csg_object chunk's full text was extracted" );
		Check( csgText.find( "material\t" + r.coatedMaterial + "\n" ) != std::string::npos,
		       "K MONEY: the csg_object's `material` line now names the coated wrapper `" +
		       r.coatedMaterial + "` -- extracted chunk text: " + csgText );
		Check( csgText.find( "material\tmat_lam\n" ) == std::string::npos,
		       "K: ...and no longer names the dry `mat_lam`" );
	}
	// A second call must now be refused -- `namesAlreadyCoated` sees
	// `mat_lam` as `base` on the wrapper, so re-running does not leave
	// the csg reference in limbo (the bug this test guards against would
	// otherwise have let a second call slip through and double-wrap).
	const Agent::AgentSession::AgentAddWetnessResult second = sess->AddWetness( "mat_lam" );
	Check( !second.applied, "K: a second call on the same (now-coated) material refuses" );
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestWireSurface()
{
	std::printf( "H: wire surface -- RPC dispatch, chat-codec table, MCP advertised AND routable\n" );

	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "add_wetness" ) != std::string::npos,
		       "H: the verb is declared in the shared kToolDefs table" );
	}

	std::string body = Preamble();
	body += SphereGeo( "s" );
	body += Lambertian( "mat_lam", "pnt_stone" );
	body += Obj( "o1", "s", "mat_lam", 0 );
	const std::string tmp = TempPath( "addwet_h.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "H: fixture derives" );
	if( !pJob ) return;

	{
		std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit );

		Agent::JsonValue listEnv; std::string lerr;
		Check( Agent::JsonParse( mcp.HandleLine(
		           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\",\"params\":{}}" ),
		       listEnv, lerr ), "H: tools/list parses" );
		bool advertised = false;
		const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
		for( std::size_t i = 0; i < tools.size(); ++i )
			if( tools.at( i ).get( "name" ).asString() == "add_wetness" ) advertised = true;
		Check( advertised, "H MONEY: tools/list ADVERTISES add_wetness" );

		Agent::JsonValue callEnv; std::string cerr;
		Check( Agent::JsonParse( mcp.HandleLine(
		           "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
		           "\"params\":{\"name\":\"add_wetness\",\"arguments\":{}}}" ),
		       callEnv, cerr ), "H: tools/call parses" );
		const bool disowned = callEnv.has( "error" ) &&
		                      callEnv.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
		Check( !disowned, "H MONEY: tools/call ROUTES add_wetness (not -32601)" );
	}

	pJob->release();
	std::remove( tmp.c_str() );

	{
		const std::string tmp2 = TempPath( "addwet_h2.RISEscene" );
		Job* pJob2 = LoadScene( body, tmp2 );
		Check( pJob2 != nullptr, "H: rpc fixture derives" );
		if( pJob2 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob2 );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"add_wetness\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H: the response parses" );
			const Agent::JsonValue& result = env.get( "result" );
			Check( result.get( "applied" ).asBool(), "H: the RPC form applied the rewrite" );
			Check( result.get( "material" ).asString() == "mat_lam", "H: ...and echoes the material" );
			Check( result.get( "wrappedInCoat" ).asBool(), "H: ...and wrappedInCoat" );
			Check( result.get( "coatedMaterial" ).asString().size() > 0, "H: ...and the coated_material it minted" );
			Check( result.get( "coatWeightPainter" ).asString().size() > 0, "H: ...and the coat_weight painter it minted" );
			pJob2->release();
			std::remove( tmp2.c_str() );
		}
	}

	// DL-25 review P1-2, at the RPC surface this time: on a TEXTURED
	// substrate the `baseColor` field must be ABSENT, not `[0, 0, 0]`.
	// Pre-fix the session set `hasReadableColor` true while leaving
	// baseR/G/B at their zero defaults, and this emitter published them
	// unconditionally -- so a caller reading the JSON was told the
	// document's base colour was black.
	{
		std::string bodyT = Preamble();
		bodyT += SphereGeo( "s" );
		bodyT += GgxNonMetal( "mat_tex_rpc", "pnt_textured", 0.2 );
		bodyT += Obj( "o1", "s", "mat_tex_rpc", 0 );
		const std::string tmpT = TempPath( "addwet_h_tex.RISEscene" );
		Job* pJobT = LoadScene( bodyT, tmpT );
		Check( pJobT != nullptr, "H-textured: fixture derives" );
		if( pJobT ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJobT );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"add_wetness\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H-textured: the response parses" );
			const Agent::JsonValue& result = env.get( "result" );
			Check( result.get( "applied" ).asBool(), "H-textured: the RPC form applied the rewrite" );
			Check( result.get( "texturedAlbedo" ).asBool(), "H-textured: ...and reports texturedAlbedo" );
			Check( resp.find( "\"baseColor\"" ) == std::string::npos,
			       std::string( "H-textured MONEY (review P1-2): `baseColor` is OMITTED on a textured "
			                    "substrate -- a zero triple there is not a fact about the document. "
			                    "Response: " ) + resp );
			pJobT->release();
			std::remove( tmpT.c_str() );
		}
	}

	// A refusal is a SUCCESSFUL JSON-RPC response, ok=false, never an error envelope.
	{
		std::string body3 = Preamble();
		body3 += SphereGeo( "s" );
		body3 += GgxMetal( "mat_metal", "pnt_stone", 0.1 );
		body3 += Obj( "o1", "s", "mat_metal", 0 );
		const std::string tmp3 = TempPath( "addwet_h3.RISEscene" );
		Job* pJob3 = LoadScene( body3, tmp3 );
		Check( pJob3 != nullptr, "H-refuse: fixture derives" );
		if( pJob3 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob3 );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"add_wetness\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H-refuse: response parses" );
			Check( !env.has( "error" ),
			       "H-refuse MONEY: a pre-commit refusal is a SUCCESSFUL response, not a JSON-RPC error" );
			Check( env.get( "result" ).get( "applied" ).asBool() == false, "H-refuse: applied is false" );
			pJob3->release();
			std::remove( tmp3.c_str() );
		}
	}
}

//----------------------------------------------------------------------
// P1-C: design-note condition P (DESIGN_DRY_RAIN_SCENE) -- mirrors
// AgentAddWearTest.cpp's condition-L pattern (TestNote), which had ZERO
// coverage for condition P before this review round.
//----------------------------------------------------------------------
static void TestDesignNote()
{
	std::printf( "I: the design note -- condition P (dry rain scene) fires exactly on the predicate\n" );

	auto hasCode = []( const std::vector<Agent::AgentDiagnostic>& d, const char* code )
		-> const Agent::AgentDiagnostic* {
		for( const Agent::AgentDiagnostic& e : d ) if( e.code == code ) return &e;
		return nullptr;
	};
	const char* const kCode = "DESIGN_DRY_RAIN_SCENE";

	// (1) Rain-language COMMENT TRIVIA + a qualifying dry material -> FIRES,
	// names the verb and the material, byte-identical across carriers.
	// (A rain WORD glued into an identifier by underscores, e.g.
	// `rainy_plaza`, deliberately does NOT count -- see WetnessBodyReads-
	// PreludeDefs_'s whole-word discipline; a real standalone word needs a
	// `#`-comment or an unglued chunk `name`.)
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		body += "\n# The rain finally stopped, but the plaza is still soaked.\n";
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( body );
		const Agent::AgentDiagnostic* d = hasCode( diags, kCode );
		Check( d != nullptr, "I1 MONEY: rain-language comment trivia + a dry qualifying material FIRES" );
		if( d ) {
			Check( d->severity == Agent::AgentDiagnostic::Severity::Info,
			       "I1: it is an Info-severity ADVISORY" );
			Check( d->message.find( "add_wetness" ) != std::string::npos,
			       "I1 MONEY: the clause NAMES THE VERB" );
			Check( d->message.find( "NO ARGUMENTS" ) != std::string::npos,
			       "I1: ...and states the zero-argument form" );
			Check( d->message.find( "mat_lam" ) != std::string::npos,
			       "I1 MONEY: it names the SAME material a bare call would take -- one shared predicate" );
			Check( d->message.find( "REFUSES" ) != std::string::npos,
			       "I1: ...and is honest about the refusal shape" );
			Check( d->message.find( "ignore" ) != std::string::npos,
			       "I1: ...and carries its own anti-churn escape" );

			const std::string note = Agent::AgentSession::ComputeDesignNote( body );
			Check( note.find( d->message ) != std::string::npos,
			       "I1 MONEY: the diagnostic message appears BYTE-IDENTICALLY inside the render-result "
			       "note -- one shared formatter, two carriers" );
		}
	}

	// (2) SILENT without rain language -- the SAME material/geometry, no
	// rain word anywhere.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		Check( hasCode( Agent::AgentSession::ValidateText( body ), kCode ) == nullptr,
		       "I2 MONEY: no rain vocabulary anywhere -- SILENT, even with a qualifying material" );
	}

	// (3) Rain language present, but NO wettable material kind at all
	// (`dielectric_material` is not in add_wetness's four-kind vocabulary,
	// so `wetCandidateCount` is 0 regardless of the rain language).
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += "dielectric_material\n{\n\tname mat_glass\n\ttau 0.9\n\tior 1.5\n}\n\n";
		body += Obj( "o1", "s", "mat_glass", 0 );
		body += "\n# Set during a rainstorm in the alley out back.\n";
		Check( hasCode( Agent::AgentSession::ValidateText( body ), kCode ) == nullptr,
		       "I3 MONEY: rain language present but NOTHING in the document qualifies (no lambertian/"
		       "orennayar/ggx/pbr material at all) -- SILENT, the gate is on candidate count, not merely "
		       "on the vocabulary" );
	}

	// (3b) Rain language + ONLY metallic candidates -- SILENT.  Regression
	// for the missing !addWetName guard (2026-08-31 review round): metallic
	// materials COUNT as wet candidates (the clause teaches the explicit-
	// naming rule for them) but the SELECTOR skips them, so without the
	// guard the note fired with an EMPTY material name, advertising a bare
	// call that then refuses.  Every plain conductor-default ggx_material
	// classifies metallic, making this the common case, not a corner.
	{
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += GgxMetal( "mat_chrome", "pnt_stone", 0.15 );
		body += Obj( "o1", "s", "mat_chrome", 0 );
		body += "\n# Rain hammers the chrome awning all night.\n";
		Check( hasCode( Agent::AgentSession::ValidateText( body ), kCode ) == nullptr,
		       "I3b MONEY: rain language + only-metallic candidates -- SILENT; the note never "
		       "advertises a bare call the selector cannot satisfy (the !addWetName guard is "
		       "load-bearing here, unlike condition L's belt-and-braces twin)" );
	}

	// (4) SELF-DISARM: after add_wetness runs the sole candidate, the note
	// stops firing (wetCandidateCount drops to 0, below the gate).
	{
		const std::string tmp = TempPath( "addwet_i4.RISEscene" );
		std::string body = Preamble();
		body += SphereGeo( "s" );
		body += Lambertian( "mat_lam", "pnt_stone" );
		body += Obj( "o1", "s", "mat_lam", 0 );
		body += "\n# The rain finally stopped, but the plaza is still soaked.\n";
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "I4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Check( hasCode( Agent::AgentSession::ValidateText( sess->ReadDocument() ), kCode ) != nullptr,
			       "I4: the note fires before the call" );
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness();
			Check( r.ok && r.applied, "I4: the verb applied" );
			Check( hasCode( Agent::AgentSession::ValidateText( sess->ReadDocument() ), kCode ) == nullptr,
			       "I4 MONEY: the note STOPS firing on the document the verb just produced -- the wet "
			       "material leaves the candidate set (clause 4: it now reads the wetness prelude), "
			       "which drops the count below the gate" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// (5) P2 SELF-CERTIFICATION GUARD: a wetted document (carrying `def
	// wet`/`def damp` lines full of rain vocabulary) with NO OTHER rain
	// language must NOT fire condition P on a SEPARATE, still-dry,
	// qualifying material -- the vocabulary scan must exclude
	// param/def/expr/expression lines, or a document would certify its
	// OWN evidence forever after a single add_wetness call.
	{
		const std::string tmp = TempPath( "addwet_i5.RISEscene" );
		std::string body = Preamble();
		body += SphereGeo( "s1" );
		body += SphereGeo( "s2" );
		body += Lambertian( "mat_a", "pnt_stone" );
		body += Lambertian( "mat_b", "pnt_stone" );
		body += Obj( "o1", "s1", "mat_a", -2 );
		body += Obj( "o2", "s2", "mat_b", 2 );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "I5: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Check( hasCode( Agent::AgentSession::ValidateText( sess->ReadDocument() ), kCode ) == nullptr,
			       "I5: no rain language at all yet -- silent before the call" );
			const Agent::AgentSession::AgentAddWetnessResult r = sess->AddWetness( "mat_a" );
			Check( r.ok && r.applied, "I5: mat_a was made wet (now carries `def wet`/`def damp` text)" );
			const std::vector<Agent::AgentDiagnostic> diags =
				Agent::AgentSession::ValidateText( sess->ReadDocument() );
			Check( hasCode( diags, kCode ) == nullptr,
			       "I5 MONEY: mat_b is STILL a dry qualifying candidate (wetCandidateCount==1, >= gate), "
			       "but condition P does NOT fire -- the only 'wet'/'damp'/'dryness' text in the document "
			       "lives inside excluded param/def/expr/expression lines, never in a chunk name or "
			       "comment, so the document does not certify its own evidence" );
			sess.reset();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
}

int Run()
{
	std::printf( "=== AgentAddWetnessTest ===\n" );
	TestLambertianRewrite();
	TestSignalDrivesIt();
	TestGgxInPlace();
	TestPbrInPlace();
	TestOrenNayarDampOnly();
	TestMetallicCoatOnly();
	TestRefusals();
	TestNameCollisionMinting();
	TestObjectGeometryNameCollision();
	TestCsgObjectMaterialRebind();
	TestWireSurface();
	TestDesignNote();
	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_AgentAddWetnessTest

// ============================================================================
//  Sub-suite: AgentMakeFabricTest (from AgentMakeFabricTest.cpp)
// ============================================================================
namespace Suite_AgentMakeFabricTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentMakeFabricTest.cpp - docs/CLOTH_FABRIC_DESIGN.md 9.7
//    (2026-09-02): make_fabric, the verb that converts one material
//    into cloth.
//
//  WHAT THIS VERB HAS TO GET RIGHT, and therefore what is measured
//  here.  Its contract is NOT add_wetness's ("wrap what is there, edit
//  nothing"): 9.3's whole argument is that a pure wrap is INSUFFICIENT,
//  because `fabric_material` holds a REFERENCE to a base it can neither
//  retype nor re-parameterise -- so `fabric satin` over a Lambertian is
//  chalk with a faint sheen, and a verb that shipped that would be
//  WORSE than no verb, because it would look like it worked.  So this
//  verb MINTS a substrate, and the assertions below are aimed at the
//  three ways minting can silently fail:
//
//    (a) THE SILENT BLACK SATIN.  `ggx_material.fresnel_mode` defaults
//        to `conductor` and `rs` ("Specular reflectance / F0") is a
//        REQUIRED colour-painter reference resolved BY NAME.  A minted
//        base carrying only rd/alphax/alphay therefore gets `rs`
//        unset -- the built-in `none` painter, which is BLACK -- under
//        conductor Fresnel: no dielectric specular at all, i.e. NO
//        HIGHLIGHT, which is the entire reason GGX was chosen for
//        denim/silk/satin.  Case A asserts all three of the required
//        fields, out of the DOCUMENT text, and that the fourth minted
//        chunk (the 0.04 F0 painter) is what `rs` names.
//    (b) THE DROPPED DYE.  The point of re-homing rather than
//        re-authoring is that the author's colour painter -- a texture,
//        an expression graph, anything -- survives the conversion
//        untouched.  Case A asserts the minted base's colour slot names
//        the ORIGINAL painter, and case D asserts the three-name lookup
//        (`reflectance` -> `base_color` -> `rd`) finds it on each of the
//        three predecessor classes.
//    (c) THE HALF-APPLIED CONVERSION.  Four minted chunks plus N object
//        rebinds must be ONE undo step and ONE head bump, and every
//        refusal must leave the document BYTE-IDENTICAL.  Cases F and G.
//
//  Cases:
//    A  MINT: a Lambertian + `fabric satin` mints FOUR chunks
//       (_fabric_f0, _fabric_base, _fabric_weave, _fabric), binds them
//       to each other correctly, re-homes `reflectance`, rebinds every
//       bound object, leaves the ORIGINAL chunk byte-identical, and the
//       re-derived document validates with no error/warning diagnostic
//       and renders.
//    B  MINT, the two-chunk shape: a Lambertian + `fabric wool` mints
//       exactly the base and the wrapper -- no F0 painter (an
//       Oren-Nayar substrate needs none) and no weave rotation (wool is
//       isotropic).
//    C  PURE WRAP: a ggx base + `fabric silk` mints NO substrate,
//       reports substrateWasReused, and does NOT claim the original is
//       unreferenced -- it IS the substrate now.
//    D  THE THREE-NAME COLOUR LOOKUP, across lambertian / pbr / ggx.
//    E  INFERENCE from the object's own name: `denim_jacket` -> denim;
//       `cushion` -> cotton, and the message SAYS it guessed.
//    F  THE FIVE REFUSALS, each with the document BYTE-IDENTICAL after.
//    G  ONE headVersion bump, ONE undo step through a live controller.
//    H  SELECTION + DETERMINISM: the bare call takes the most-bound
//       material; two runs from the same document are byte-identical.
//    I  WIRE SURFACE: declared in the shared chat-codec tool table, and
//       -- the 1ed4e7c3 two-list-drift lesson -- ADVERTISED and
//       ROUTABLE on MCP; refused under Read, and refused under Propose
//       with the verb's OWN posture-specific message.
//    J  PRESET PARITY: the verb's value list IS FabricPresetTable()'s
//       rows in order, and the chat codec's hand-authored JSON literal
//       carries the same seven in the same order.
//    K  `originalNowUnreferenced` is a TRUTH, not "did we mint?": a
//       `composite_material` reaching the original through `top` or
//       `bottom` still counts, the removal advice is withheld, and the
//       document still derives.
//    L  The message NAMES the slots the mint did not carry across.
//    M  Round 9 (reviewer P2.4): the OPTIONAL `weft_color` argument --
//       `"match"` binds the warp's own painter, a name binds that
//       painter, no argument is PINNED byte-for-byte to pre-round-9
//       output (not just compared to a tautological second call --
//       reviewer P2.5), four refusals (non-weave preset, reused weave
//       base, unknown name, a name that exists but is the wrong
//       CATEGORY, and -- the colour-PIPE gate fix -- a name that
//       exists, is Painter-category, but is a `scalar_painter`), a
//       colour-pipe-capable non-uniformcolor kind (`checker_painter`)
//       accepted, MCP/kToolDefs wire parity, and the undo round trip
//       stays one step.
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static std::string TempPath( const char* name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
	return dir + name;
}

static Job* LoadScene( const std::string& text, const std::string& path )
{
	{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
	Job* pJob = new Job();
	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		pJob->release();
		std::remove( path.c_str() );
		return nullptr;
	}
	return pJob;
}

//----------------------------------------------------------------------
// A NO-OP-render SceneEditController, so case G can drive the REAL
// Undo() the GUI's Cmd-Z drives.
//----------------------------------------------------------------------
class QuietController : public SceneEditController
{
public:
	explicit QuietController( IJobPriv& job )
	: SceneEditController( job, /*interactiveRasterizer*/0 ) {}
protected:
	void DoOneRenderPass() override {}
};

//! Split one chunk body into its `param value` lines.  Deliberately
//! whitespace-agnostic (the fixtures below author `name o1` with a
//! space; the verb emits `name\t\t\to1` with tabs, and the CST is
//! lossless, so BOTH spellings survive into the same document) -- these
//! assertions are about the BINDING, never about tabs.
static bool LineTokens( const std::string& line, std::string& key, std::string& value )
{
	const std::size_t ks = line.find_first_not_of( "\t " );
	if( ks == std::string::npos ) return false;
	const std::size_t ke = line.find_first_of( "\t ", ks );
	if( ke == std::string::npos ) { key = line.substr( ks ); value.clear(); return true; }
	key = line.substr( ks, ke - ks );
	const std::size_t vs = line.find_first_not_of( "\t ", ke );
	if( vs == std::string::npos ) { value.clear(); return true; }
	std::size_t ve = line.find_last_not_of( "\t \r" );
	value = line.substr( vs, ve + 1 - vs );
	return true;
}

//! Every `param value` pair of the chunk of kind `kind` whose `name`
//! line reads `name`.  Used to prove the ORIGINAL material chunk came
//! through the swap intact and that every minted chunk really binds what
//! the result struct claims.
static std::vector<std::pair<std::string, std::string> > ChunkParams(
	const std::string& doc, const std::string& kind, const std::string& name )
{
	std::vector<std::pair<std::string, std::string> > out;
	std::size_t at = 0;
	for( ;; ) {
		at = doc.find( kind, at );
		if( at == std::string::npos ) return out;
		// The keyword must start a line and be followed by the block.
		const bool lineStart = ( at == 0 || doc[at-1] == '\n' );
		const std::size_t close = doc.find( "\n}", at );
		if( close == std::string::npos ) return out;
		if( lineStart ) {
			std::vector<std::pair<std::string, std::string> > pairs;
			bool named = false;
			const std::string body = doc.substr( at, close + 1 - at );
			std::size_t ls = 0;
			while( ls < body.size() ) {
				const std::size_t le = body.find( '\n', ls );
				const std::string line = body.substr( ls, ( le == std::string::npos ? body.size() : le ) - ls );
				std::string k, v;
				if( LineTokens( line, k, v ) && k != kind && k != "{" && k != "}" && k[0] != '#' ) {
					if( k == "name" && v == name ) named = true;
					pairs.push_back( std::make_pair( k, v ) );
				}
				if( le == std::string::npos ) break;
				ls = le + 1;
			}
			if( named ) return pairs;
		}
		at += kind.size();
	}
}

//! Is `param value` bound on the chunk named `name` of kind `kind`?
static bool ChunkBinds( const std::string& doc, const std::string& kind,
                        const std::string& name, const std::string& param,
                        const std::string& value )
{
	const std::vector<std::pair<std::string, std::string> > ps = ChunkParams( doc, kind, name );
	for( std::size_t i = 0; i < ps.size(); ++i )
		if( ps[i].first == param && ps[i].second == value ) return true;
	return false;
}

//! Does the chunk named `name` of kind `kind` carry `param` at all?
static bool ChunkHasParam( const std::string& doc, const std::string& kind,
                           const std::string& name, const std::string& param )
{
	const std::vector<std::pair<std::string, std::string> > ps = ChunkParams( doc, kind, name );
	for( std::size_t i = 0; i < ps.size(); ++i )
		if( ps[i].first == param ) return true;
	return false;
}

static bool ValidatesClean( const std::string& doc, std::string& firstOffender )
{
	// The severity-aware oracle (commit f2ef553a's rationale):
	// ValidateText legitimately appends Info-severity DESIGN_* advisories,
	// so "clean" means NO diagnostic whose severity is other than Info --
	// not "no diagnostics".
	const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( doc );
	for( const Agent::AgentDiagnostic& d : diags ) {
		if( d.severity == Agent::AgentDiagnostic::Severity::Info ) continue;
		firstOffender = d.code + ": " + d.message;
		return false;
	}
	return true;
}

//----------------------------------------------------------------------
// Fixtures.
//----------------------------------------------------------------------
static std::string Preamble()
{
	return
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\tmax_diffuse_bounce 0\n}\n\n"
		"film\n{\n\twidth 24\n\theight 24\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 2 9\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname dye\n\tcolor 0.42 0.28 0.14\n\tcolorspace Rec709RGB_Linear\n}\n\n"
		"uniformcolor_painter\n{\n\tname spec\n\tcolor 0.6 0.6 0.6\n\tcolorspace Rec709RGB_Linear\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.4 0.5 0.9\n}\n\n";
}

//! A curv-bearing geometry, so refusal 3's gate never fires by accident
//! in the positive cases.
static std::string Sphere( const std::string& name )
{
	return "sphere_geometry\n{\n\tname " + name + "\n\tradius 0.7\n}\n\n";
}

//! A curv-BARREN geometry -- CurvBarrenGeometryKind_'s own family.  The
//! normal field is constant across it, so `curv` is 0 everywhere and a
//! grazing-halo preset has no silhouette to appear on.
static std::string Plane( const std::string& name )
{
	return "infiniteplane_geometry\n{\n\tname " + name + "\n\txtile 1.0\n\tytile 1.0\n}\n\n";
}

static std::string Obj( const std::string& name, const std::string& geo,
                        const std::string& mat, double x )
{
	char buf[64];
	std::snprintf( buf, sizeof( buf ), "%g", x );
	return "standard_object\n{\n\tname " + name + "\n\tgeometry " + geo + "\n\tmaterial " + mat +
	       "\n\tposition " + buf + " 0 0\n}\n\n";
}

static const char* const kLambChunk =
	"lambertian_material\n{\n\tname cloth\n\treflectance dye\n}\n\n";

//! ONE Lambertian bound to two spheres -- the canonical mint case.
static std::string SceneLambertian()
{
	std::string s = Preamble();
	s += Sphere( "sph" );
	s += kLambChunk;
	s += Obj( "o1", "sph", "cloth", -1 );
	s += Obj( "o2", "sph", "cloth",  1 );
	return s;
}

//======================================================================
static void TestMintFourChunks()
{
	std::printf( "A: MINT -- a Lambertian + `fabric satin` mints three chunks and wires them\n" );
	const std::string tmp = TempPath( "makefabric_a.RISEscene" );
	Job* pJob = LoadScene( SceneLambertian(), tmp );
	Check( pJob != nullptr, "A: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();

	const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( std::string(), "satin" );
	Check( r.ok && r.applied, std::string( "A: applied -- " ) + r.message );
	Check( r.status == "applied", "A: status is \"applied\"" );
	Check( r.material == "cloth", "A: it converted `cloth`" );
	Check( r.materialKind == "lambertian_material",
	       "A: materialKind still reports the ORIGINAL kind -- this verb never retypes a chunk" );
	Check( r.fabricPreset == "satin", "A: the explicit `fabric` argument won" );
	Check( r.qualifyingMaterials == 1, "A: one material qualified" );
	Check( r.boundObjects == 2, "A: it reports the blast radius (2 bound objects)" );

	Check( r.fabricMaterial   == "cloth_fabric",       "A: the wrapper is `cloth_fabric`" );
	Check( r.mintedSubstrate  == "cloth_fabric_base",  "A: the substrate is `cloth_fabric_base`" );
	Check( r.mintedSubstrateKind == "weave_material",
	       "A MONEY: satin's recommended substrate is a weave_material since Phase 2, and a "
	       "Lambertian is not one, so one was MINTED -- 9.3's whole point is that the preset "
	       "cannot retype the base it merely references" );
	Check( r.baseMaterial     == "cloth_fabric_base",  "A: the wrapper's `base` names the minted substrate" );
	Check( r.weavePainter     == "cloth_fabric_weave", "A: a weave painter was minted (satin is directional)" );
	Check( r.rotationPainter  == r.weavePainter,
	       "A: rotationPainter reports what `weave_rotation` actually binds, which IS the minted "
	       "painter here" );
	Check( !r.substrateWasReused, "A: substrateWasReused is FALSE on the mint path" );
	Check( r.originalNowUnreferenced,
	       "A MONEY: the original chunk is reported as UNREFERENCED -- a different and more "
	       "surprising outcome than add_wetness's wrap, which leaves the original as the substrate" );
	Check( r.rebindObjectCount == 2, "A: both bound objects moved to the wrapper" );

	const std::string doc = sess->ReadDocument();
	Check( doc != docBefore, "A: the document really changed" );

	// -- The minted chunks, read back out of the DOCUMENT.
	//
	// PHASE 2 CHANGED THE SHAPE HERE FROM FOUR CHUNKS TO THREE, and the
	// chunk that went away is the point.  The Phase-1 mint was an
	// anisotropic `ggx_material` plus a 0.04 dielectric-F0
	// `uniformcolor_painter` its `rs` had to name; 9.9 gate 9b measured
	// that composition and found it reads as BRUSHED METAL (95-99 % of
	// the substrate's anisotropy survives the sheen, and there is still
	// no pattern scale).  A `weave_material` carries its own fibre model
	// and its own Fresnel, so there is no `rs` to name and no F0 painter
	// to mint.
	Check( doc.find( "cloth_fabric_f0" ) == std::string::npos,
	       "A MONEY: NO F0 painter is minted any more -- it existed only to feed a ggx substrate's "
	       "`rs`, which resolves BY NAME and would otherwise bind the built-in BLACK `none` "
	       "painter.  A weave_material has no such slot" );

	Check( ChunkBinds( doc, "weave_material", "cloth_fabric_base", "fabric", "satin" ),
	       "A MONEY: the minted substrate names satin's WEAVE preset, which is what carries the "
	       "5-harness float draft, the 2.5-degree flat warp and the opposite float tilts -- the "
	       "things that are actually satin" );
	Check( ChunkBinds( doc, "weave_material", "cloth_fabric_base", "warp_color", "dye" ),
	       "A MONEY: the ORIGINAL colour painter was RE-HOMED onto the minted substrate's WARP -- "
	       "the author's dye, texture or expression graph survives the conversion untouched.  The "
	       "warp specifically, because satin_5 puts it on top 4/5 of the time, so the author's "
	       "tone stays dominant while the preset's own WEFT colour survives to carry the two-tone" );
	Check( !ChunkHasParam( doc, "weave_material", "cloth_fabric_base", "weft_color" ),
	       "A MONEY: ...and `weft_color` is DELIBERATELY unwritten, so the chunk seeds it from the "
	       "same preset table -- overwriting both families with one painter would flatten exactly "
	       "the two-tone the weave was minted for" );
	Check( !ChunkHasParam( doc, "weave_material", "cloth_fabric_base", "warp_width" ) &&
	       !ChunkHasParam( doc, "weave_material", "cloth_fabric_base", "weave" ),
	       "A: every other slot is left to the chunk's own preset seeding -- writing the numbers "
	       "into the document would freeze them against a later retune" );

	// R8 P2.2: the warp-only dye is deliberate (see the `weft_color` check
	// just above) but was previously UNDISCLOSED -- an author who wanted a
	// single uniform dye across both thread families had no way to learn
	// that only the warp took their colour short of reading the source.
	// The verb's own return message must say so whenever it MINTS a weave
	// substrate.
	Check( r.message.find( "warp_color" ) != std::string::npos &&
	       r.message.find( "cloth_fabric_base" ) != std::string::npos,
	       "A MONEY: the disclosure names the slot the colour landed on and the minted chunk that "
	       "carries it -- " + r.message );
	Check( r.message.find( "weft_color <painter>" ) != std::string::npos &&
	       r.message.find( "uniform dye" ) != std::string::npos,
	       "A MONEY: the disclosure names the concrete fix -- bind `weft_color` on the minted base "
	       "for a uniform dye -- " + r.message );
	// R8 review C.1: the disclosure must state the weft dye the chunk
	// will ACTUALLY be seeded with, read from WeavePresets.h -- satin's
	// weft is a rose RISEPel(0.430, 0.155, 0.120), not "undyed white",
	// which a hard-coded first cut claimed for every weave preset.
	Check( r.message.find( "satin's own weft dye (linear Rec.709 0.43 0.155 0.12)" ) != std::string::npos,
	       "A MONEY: the disclosure prints satin's real weft dye from the preset table -- " + r.message );
	Check( r.message.find( "undyed" ) == std::string::npos,
	       "A MONEY: satin's weft is dyed; the message must not call it undyed -- " + r.message );

	Check( ChunkBinds( doc, "scalar_painter", "cloth_fabric_weave", "value", "0.0" ),
	       "A: the weave painter is a CONSTANT 0 -- a bit-exact no-op rotation; the point is that "
	       "the slot is wired for the author to rebind" );
	Check( ChunkBinds( doc, "weave_material", "cloth_fabric_base", "weave_rotation", "cloth_fabric_weave" ),
	       "A MONEY: the rotation is bound on the WEAVE, not on the fabric wrapper -- the weave is "
	       "the thing with a grain, and writing it in both places would ADD the two rotations and "
	       "turn the yarn twice" );
	Check( !ChunkHasParam( doc, "fabric_material", "cloth_fabric", "weave_rotation" ),
	       "A: ...and the wrapper leaves its own `weave_rotation` unwritten, taking the 0.0 default" );

	Check( ChunkBinds( doc, "fabric_material", "cloth_fabric", "fabric", "satin" ),
	       "A: the wrapper names the preset" );
	Check( ChunkBinds( doc, "fabric_material", "cloth_fabric", "base", "cloth_fabric_base" ),
	       "A: ...binds the minted substrate as `base`" );
	Check( !ChunkHasParam( doc, "fabric_material", "cloth_fabric", "sheen_roughness" ) &&
	       !ChunkHasParam( doc, "fabric_material", "cloth_fabric", "sheen_color" ),
	       "A MONEY: `sheen_color` and `sheen_roughness` are DELIBERATELY unwritten, so the chunk "
	       "seeds them from the same preset table this verb read -- writing them would freeze the "
	       "numbers into the document against a later retune" );

	// -- The original chunk, byte-identical.
	Check( doc.find( "lambertian_material\n{\n\tname cloth\n\treflectance dye\n}" ) != std::string::npos,
	       "A MONEY: the ORIGINAL `cloth` chunk came through the swap BYTE-IDENTICAL -- this verb "
	       "never edits it, on either path" );

	// -- Declare-before-use, which for `base` and `rs` is not a style
	//    choice: both resolve out of already-registered managers.
	{
		const std::size_t weave = doc.find( "name\t\t\tcloth_fabric_weave" );
		const std::size_t base  = doc.find( "name\t\t\tcloth_fabric_base" );
		const std::size_t wrap  = doc.find( "name\t\t\tcloth_fabric\n" );
		Check( weave != std::string::npos && base != std::string::npos && wrap != std::string::npos &&
		       weave < base && base < wrap,
		       "A MONEY: the emitted order is weave painter, then substrate, then wrapper -- a "
		       "forward reference does not merely read badly here, it FAILS TO PARSE, because "
		       "`base` and `weave_rotation` both resolve out of already-registered managers" );
	}

	// -- The rebinds.
	Check( ChunkBinds( doc, "standard_object", "o1", "material", "cloth_fabric" ) &&
	       ChunkBinds( doc, "standard_object", "o2", "material", "cloth_fabric" ),
	       "A MONEY: BOTH bound objects' `material` reference moved to the wrapper, read back out "
	       "of the document -- a mint that left an object on the original would render the "
	       "unconverted material" );

	// -- It really derives, and really renders.
	{
		std::string offender;
		Check( ValidatesClean( doc, offender ),
		       "A MONEY: the re-derived document carries NO error/warning diagnostic -- in "
		       "particular no `fabric_material ... expects a weave_material substrate` mismatch "
		       "warning, which is exactly the diagnostic this verb exists to make unnecessary"
		       + ( offender.empty() ? std::string() : ( " [" + offender + "]" ) ) );
	}
	{
		Agent::AgentRenderParams rp;
		rp.width = 24; rp.height = 24; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "A: the converted scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0, "A: ...and is non-black" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestMintTwoChunks()
{
	std::printf( "B: MINT, two-chunk shape -- `fabric wool` needs no F0 and no weave\n" );
	std::string scene = Preamble();
	scene += Sphere( "sph" );
	// A LAMBERTIAN predecessor on purpose: wool's recommended substrate is
	// an orennayar_material, so an Oren-Nayar predecessor would take the
	// PURE-WRAP path (case C's shape) and this case would prove nothing
	// about minting.
	scene += "lambertian_material\n{\n\tname felt\n\treflectance dye\n}\n\n";
	scene += Obj( "o1", "sph", "felt", 0 );

	const std::string tmp = TempPath( "makefabric_b.RISEscene" );
	Job* pJob = LoadScene( scene, tmp );
	Check( pJob != nullptr, "B: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "felt", "wool" );
	Check( r.ok && r.applied, std::string( "B: applied -- " ) + r.message );
	Check( r.fabricPreset == "wool", "B: the preset is wool" );
	Check( r.mintedSubstrateKind == "orennayar_material",
	       "B: wool's recommended substrate is an orennayar_material" );
	Check( r.mintedSubstrate == "felt_fabric_base", "B: it minted the base" );
	Check( r.weavePainter.empty() && r.rotationPainter.empty(),
	       "B MONEY: NO weave painter -- wool is isotropic, and a preset that minted a rotation it "
	       "does not use would be authoring a knob with nothing behind it" );

	const std::string doc = sess->ReadDocument();
	Check( doc.find( "felt_fabric_f0" ) == std::string::npos,
	       "B MONEY: NO F0 painter -- an orennayar_material's whole surface is `reflectance` plus "
	       "`roughness`; the F0 chunk exists only to satisfy ggx's by-name `rs`" );
	Check( doc.find( "felt_fabric_weave" ) == std::string::npos, "B: ...and no weave chunk" );
	// R8 P2.2: the warp-only-dye disclosure is a weave_material-specific
	// fact (only that chunk has separate `warp_color`/`weft_color` slots)
	// -- an orennayar_material substrate has neither, so the disclosure
	// must be ABSENT here, not just harmlessly repeated.
	Check( r.message.find( "warp_color" ) == std::string::npos &&
	       r.message.find( "weft_color" ) == std::string::npos,
	       "B MONEY: NO warp/weft dye disclosure for a non-weave (orennayar_material) substrate -- " +
	       r.message );
	Check( !ChunkHasParam( doc, "fabric_material", "felt_fabric", "weave_rotation" ),
	       "B: the wrapper leaves `weave_rotation` unwritten, taking the chunk's own 0.0 default" );
	Check( ChunkBinds( doc, "orennayar_material", "felt_fabric_base", "reflectance", "dye" ),
	       "B: the colour painter was re-homed" );
	Check( ChunkBinds( doc, "orennayar_material", "felt_fabric_base", "roughness", "0.6" ),
	       "B MONEY: the minted base carries WOOL's calibrated sigma (0.6) straight off the one preset "
	       "table -- a Lambertian predecessor has no roughness of its own, so this number can only "
	       "have come from the preset" );
	Check( ChunkBinds( doc, "standard_object", "o1", "material", "felt_fabric" ),
	       "B: the bound object moved to the wrapper" );
	{
		std::string offender;
		Check( ValidatesClean( doc, offender ),
		       "B: the re-derived document carries no error/warning diagnostic"
		       + ( offender.empty() ? std::string() : ( " [" + offender + "]" ) ) );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestPureWrap()
{
	std::printf( "C: PURE WRAP -- an orennayar base + `fabric wool` mints no substrate\n" );
	// PHASE 2 MOVED THIS CASE.  It used to be a ggx base under `silk`,
	// which was the pure-wrap path while silk recommended a GGX
	// substrate; silk now recommends a `weave_material`, so that same
	// pair MINTS.  The pure-wrap path itself is unchanged and still
	// needs a positive case, so the fixture moved to a preset whose
	// recommendation Phase 2 did not touch -- and the silk-over-ggx pair
	// is kept below as the MINT case it has become, because a change
	// that quietly stopped minting there would otherwise go unnoticed.
	std::string scene = Preamble();
	scene += Sphere( "sph" );
	scene += "orennayar_material\n{\n\tname shot\n\treflectance dye\n\troughness 0.25\n}\n\n";
	scene += Obj( "o1", "sph", "shot", 0 );

	const std::string tmp = TempPath( "makefabric_c.RISEscene" );
	Job* pJob = LoadScene( scene, tmp );
	Check( pJob != nullptr, "C: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "shot", "wool" );
	Check( r.ok && r.applied, std::string( "C: applied -- " ) + r.message );
	Check( r.substrateWasReused,
	       "C MONEY: the bound base ALREADY matched wool's recommended class, so nothing was minted "
	       "-- 9.7's pure-wrap path, which is add_wetness's whole shape and this verb's exception" );
	Check( r.mintedSubstrate.empty() && r.mintedSubstrateKind.empty(),
	       "C: no substrate is reported, because none was minted" );
	Check( r.baseMaterial == "shot",
	       "C: the wrapper's `base` names the ORIGINAL material, which is now the substrate" );
	Check( !r.originalNowUnreferenced,
	       "C MONEY: the original is NOT reported unreferenced on this path -- it is the substrate, "
	       "and telling the author otherwise would invite them to delete a live chunk" );
	Check( r.weavePainter.empty(),
	       "C: and NO weave painter is minted -- wool is isotropic, so there is no yarn direction "
	       "for the slot to steer" );

	const std::string doc = sess->ReadDocument();
	Check( doc.find( "shot_fabric_base" ) == std::string::npos, "C: no substrate chunk landed" );
	Check( doc.find( "shot_fabric_f0" )   == std::string::npos, "C: and no F0 painter" );
	Check( ChunkBinds( doc, "orennayar_material", "shot", "roughness", "0.25" ),
	       "C MONEY: the reused substrate's OWN roughness was NOT retuned to wool's 0.6 -- this "
	       "verb never edits the original chunk, on either path, and the message says so" );
	Check( ChunkBinds( doc, "standard_object", "o1", "material", "shot_fabric" ),
	       "C: the bound object moved to the wrapper" );
	{
		std::string offender;
		Check( ValidatesClean( doc, offender ),
		       "C: the re-derived document carries no error/warning diagnostic"
		       + ( offender.empty() ? std::string() : ( " [" + offender + "]" ) ) );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestGgxUnderSilkNowMints()
{
	std::printf( "C2: a ggx base + `fabric silk` MINTS a weave, because Phase 2 moved the "
	             "recommendation\n" );
	// The pair this case is built from -- an anisotropic ggx_material
	// under `silk` -- was Phase 1's pure-wrap path, and it is exactly the
	// composition 9.9 gate 9b measured and found wanting: 95 % of the
	// substrate's anisotropy survives the sheen and the frame still reads
	// as brushed metal, because one elliptical lobe has no pattern scale.
	// So the verb must now MINT rather than reuse, and it must do so
	// without touching the original chunk.
	std::string scene = Preamble();
	scene += Sphere( "sph" );
	scene += "ggx_material\n{\n\tname shot\n\trd dye\n\trs spec\n\talphax 0.3\n\talphay 0.1\n"
	         "\tfresnel_mode schlick_f0\n}\n\n";
	scene += Obj( "o1", "sph", "shot", 0 );

	const std::string tmp = TempPath( "makefabric_c2.RISEscene" );
	Job* pJob = LoadScene( scene, tmp );
	Check( pJob != nullptr, "C2: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "shot", "silk" );
	Check( r.ok && r.applied, std::string( "C2: applied -- " ) + r.message );
	Check( !r.substrateWasReused && r.mintedSubstrateKind == "weave_material",
	       "C2 MONEY: a ggx base under `silk` now MINTS a weave_material -- the Phase-1 pure-wrap "
	       "path for this pair is gone, because the composition it produced is the one gate 9b "
	       "measured as brushed metal" );

	const std::string doc = sess->ReadDocument();
	Check( ChunkBinds( doc, "weave_material", "shot_fabric_base", "fabric", "silk" ) &&
	       ChunkBinds( doc, "weave_material", "shot_fabric_base", "warp_color", "dye" ),
	       "C2: the minted weave names silk's preset and re-homes the original's `rd` painter" );
	Check( ChunkBinds( doc, "ggx_material", "shot", "alphax", "0.3" ) &&
	       ChunkBinds( doc, "ggx_material", "shot", "alphay", "0.1" ),
	       "C2 MONEY: the ORIGINAL ggx chunk is untouched -- this verb never edits it, and the "
	       "author still has their old material to fall back on" );
	{
		std::string offender;
		Check( ValidatesClean( doc, offender ),
		       "C2: the re-derived document carries no error/warning diagnostic"
		       + ( offender.empty() ? std::string() : ( " [" + offender + "]" ) ) );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestWeaveBaseReuses()
{
	std::printf( "C3: a `weave_material` base + `fabric satin` PURE-WRAPS -- REVIEW_P2R2.md P2\n" );
	// The predecessor to C2: an author has ALREADY bound a correct
	// `weave_material` (satin's own recommended class since Phase 2) as
	// the base.  `FabricSubstrateClassOfChunkKind_` must map
	// "weave_material" to `eFabricSubstrateWeave` -- without that row the
	// verb cannot tell this base apart from an unrelated one and would
	// MINT A SECOND, REDUNDANT weave_material on top of an already-
	// correct one, exactly the "minting when nothing was needed" defect
	// 9.7's pure-wrap path exists to avoid for lambertian/orennayar/ggx.
	std::string scene = Preamble();
	scene += Sphere( "sph" );
	scene += "weave_material\n{\n\tname wbase\n\tfabric satin\n\twarp_color dye\n}\n\n";
	scene += Obj( "o1", "sph", "wbase", 0 );

	const std::string tmp = TempPath( "makefabric_c3.RISEscene" );
	Job* pJob = LoadScene( scene, tmp );
	Check( pJob != nullptr, "C3: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "wbase", "satin" );
	Check( r.ok && r.applied, std::string( "C3: applied -- " ) + r.message );
	Check( r.substrateWasReused,
	       "C3 MONEY: the bound base is ALREADY a weave_material, satin's own recommended class, "
	       "so nothing is minted -- the pure-wrap path C/C2 established for lambertian/orennayar/"
	       "ggx also covers an already-correct weave base" );
	Check( r.mintedSubstrate.empty() && r.mintedSubstrateKind.empty(),
	       "C3: no substrate is reported minted" );
	Check( r.baseMaterial == "wbase",
	       "C3: the wrapper's `base` names the ORIGINAL weave_material, now the substrate" );
	Check( !r.originalNowUnreferenced,
	       "C3: the original weave_material is NOT reported unreferenced -- it IS the substrate" );

	const std::string doc = sess->ReadDocument();
	Check( doc.find( "wbase_fabric_base" ) == std::string::npos,
	       "C3: no second weave_material chunk landed" );
	Check( ChunkBinds( doc, "weave_material", "wbase", "fabric", "satin" ),
	       "C3: the ORIGINAL weave_material chunk is untouched" );
	{
		std::string offender;
		Check( ValidatesClean( doc, offender ),
		       "C3: the re-derived document carries no error/warning diagnostic"
		       + ( offender.empty() ? std::string() : ( " [" + offender + "]" ) ) );
	}
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestColourLookupOrder()
{
	std::printf( "D: the three-name colour lookup across lambertian / pbr / ggx predecessors\n" );

	struct Case_ { const char* label; const char* chunk; const char* mat; const char* preset;
	               const char* substrateKind; };
	// Each predecessor spells the albedo with a DIFFERENT name, and there
	// is no common accessor -- 9.7 step 0's whole reason for existing.
	const Case_ cases[] = {
		{ "lambertian/reflectance",
		  "lambertian_material\n{\n\tname m\n\treflectance dye\n}\n\n", "m", "wool", "orennayar_material" },
		{ "pbr/base_color",
		  "pbr_metallic_roughness_material\n{\n\tname m\n\tbase_color dye\n\tmetallic 0.0\n"
		  "\troughness 0.5\n}\n\n", "m", "wool", "orennayar_material" },
		{ "ggx/rd",
		  "ggx_material\n{\n\tname m\n\trd dye\n\trs spec\n\talphax 0.2\n\talphay 0.2\n"
		  "\tfresnel_mode schlick_f0\n}\n\n", "m", "wool", "orennayar_material" },
	};

	for( const Case_& c : cases ) {
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += c.chunk;
		scene += Obj( "o1", "sph", c.mat, 0 );
		const std::string tmp = TempPath( "makefabric_d.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, std::string( "D[" ) + c.label + "]: fixture derives" );
		if( !pJob ) continue;
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( c.mat, c.preset );
		Check( r.ok && r.applied, std::string( "D[" ) + c.label + "]: applied -- " + r.message );
		Check( r.mintedSubstrateKind == c.substrateKind,
		       std::string( "D[" ) + c.label + "]: it minted the preset's class" );
		const std::string doc = sess->ReadDocument();
		Check( ChunkBinds( doc, c.substrateKind, "m_fabric_base", "reflectance", "dye" ),
		       std::string( "D[" ) + c.label + "] MONEY: the painter was found under THIS class's own "
		       "slot name and re-homed -- the lookup tries reflectance, then base_color, then rd, "
		       "because the four convertible kinds do not agree on a name and there is no accessor "
		       "that asks them all" );
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
	}

	// A pbr predecessor under a DIRECTIONAL preset always MINTS.  Under
	// Phase 1 the reason was that pbr_metallic_roughness_material
	// resolves to a GGXMaterial at scene-build time but its CHUNK has one
	// isotropic `roughness` and no alphax/alphay to express the ratio
	// with.  Under Phase 2 the reason is simpler and stronger: the
	// recommended class is `weave_material`, which no predecessor is.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += "pbr_metallic_roughness_material\n{\n\tname m\n\tbase_color dye\n\tmetallic 0.0\n"
		         "\troughness 0.5\n}\n\n";
		scene += Obj( "o1", "sph", "m", 0 );
		const std::string tmp = TempPath( "makefabric_d2.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "D[pbr/silk]: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "m", "silk" );
			Check( r.ok && r.applied && !r.substrateWasReused &&
			       r.mintedSubstrateKind == "weave_material",
			       "D MONEY: a pbr predecessor under `silk` MINTS -- Phase 1 minted an anisotropic "
			       "ggx substrate here because the pbr CHUNK has no alphax/alphay to express the "
			       "ratio with; Phase 2 mints a weave_material, which has the whole draft" );
			const std::string doc = sess->ReadDocument();
			Check( ChunkBinds( doc, "weave_material", "m_fabric_base", "warp_color", "dye" ),
			       "D: ...with `base_color`'s painter re-homed onto the minted weave's WARP dye" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

//======================================================================
static void TestInference()
{
	std::printf( "E: preset inference from the object's own name\n" );

	// `denim_jacket` names a fabric unambiguously.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += kLambChunk;
		scene += Obj( "denim_jacket", "sph", "cloth", 0 );
		const std::string tmp = TempPath( "makefabric_e1.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "E1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric();
			Check( r.ok && r.applied, std::string( "E1: applied -- " ) + r.message );
			Check( r.fabricPreset == "denim",
			       "E1 MONEY: `denim_jacket` -> denim, with NO argument at all -- the no-argument call "
			       "is the intended one, and the author's own naming is the cheapest signal there is" );
			Check( r.mintedSubstrateKind == "weave_material",
			       "E1: ...and the inferred preset drives the SUBSTRATE too, not just the sheen -- "
			       "`denim_jacket` mints a weave carrying the 3/1 twill draft that IS the wale" );
			Check( r.message.find( "INFERRED" ) != std::string::npos,
			       "E1: the message says it inferred rather than being told" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// `cushion` names no fabric -- velvet is NOT inferable from it.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += kLambChunk;
		scene += Obj( "cushion", "sph", "cloth", 0 );
		const std::string tmp = TempPath( "makefabric_e2.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "E2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric();
			Check( r.ok && r.applied, std::string( "E2: applied -- " ) + r.message );
			Check( r.fabricPreset == "cotton",
			       "E2 MONEY: `cushion` names no fabric, so this falls back to cotton rather than "
			       "guessing velvet -- 9.7 names this exact pair as the inferable/not-inferable line" );
			Check( r.message.find( "DEFAULTED to `cotton`" ) != std::string::npos,
			       "E2 MONEY: ...and the message SAYS it defaulted, naming the alternatives -- a guess "
			       "the author cannot see is a guess they cannot correct" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// TWO different fabrics named across the bound objects is ambiguity,
	// not a first-wins race.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += kLambChunk;
		scene += Obj( "silk_scarf",  "sph", "cloth", -1 );
		scene += Obj( "wool_throw",  "sph", "cloth",  1 );
		const std::string tmp = TempPath( "makefabric_e3.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "E3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric();
			Check( r.ok && r.applied && r.fabricPreset == "cotton",
			       "E3 MONEY: two objects naming DIFFERENT fabrics is ambiguous, so the inference "
			       "declines and falls back -- taking the first would silently make one of the two "
			       "names a lie" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}
}

//======================================================================
static void TestRefusals()
{
	std::printf( "F: the five refusals, each leaving the document BYTE-IDENTICAL\n" );

	// -- Refusal 1: nothing qualifies.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += "dielectric_material\n{\n\tname glass\n\tior 1.5\n\ttau 1.0\n\tscattering 1000000\n}\n\n";
		scene += Obj( "o1", "sph", "glass", 0 );
		const std::string tmp = TempPath( "makefabric_f1.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "F1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric();
			Check( !r.ok && !r.applied && r.status.empty(),
			       "F1: refusal 1 -- ok=false with an EMPTY status, the pre-commit refusal shape" );
			Check( r.qualifyingMaterials == 0, "F1: nothing qualified" );
			Check( sess->ReadDocument() == before, "F1 MONEY: the document is BYTE-IDENTICAL" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// -- Refusal 2: already a fabric_material, in both its forms.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += kLambChunk;
		scene += "fabric_material\n{\n\tname already\n\tfabric cotton\n\tbase cloth\n}\n\n";
		scene += Obj( "o1", "sph", "already", 0 );
		const std::string tmp = TempPath( "makefabric_f2.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "F2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r1 = sess->MakeFabric( "already", "silk" );
			Check( !r1.ok && !r1.applied,
			       "F2a: naming the fabric_material itself refuses" );
			Check( r1.message.find( "ALREADY a `fabric_material`" ) != std::string::npos,
			       "F2a: ...and the message says which rule it tripped" );
			const Agent::AgentSession::AgentMakeFabricResult r2 = sess->MakeFabric( "cloth", "silk" );
			Check( !r2.ok && !r2.applied,
			       "F2b MONEY: naming the SUBSTRATE of an existing fabric_material also refuses -- "
			       "wrapping it again would put a fabric inside a fabric and leave the outer one "
			       "pointing at a material nothing else reaches" );
			Check( r2.message.find( "already the SUBSTRATE" ) != std::string::npos,
			       "F2b: ...and names the wrapper to retune instead" );
			Check( sess->ReadDocument() == before, "F2 MONEY: the document is BYTE-IDENTICAL" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// -- Refusal 3: planar-only geometry under a grazing-halo preset.
	{
		std::string scene = Preamble();
		scene += Plane( "flat" );
		scene += kLambChunk;
		scene += "standard_object\n{\n\tname o1\n\tgeometry flat\n\tmaterial cloth\n}\n\n";
		const std::string tmp = TempPath( "makefabric_f3.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "F3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( std::string(), "velvet" );
			Check( !r.ok && !r.applied,
			       "F3 MONEY: velvet on planar-only geometry REFUSES -- the Charlie lobe's mass sits "
			       "at grazing half-vectors, and on a constant normal field there is no silhouette "
			       "for the halo to appear on, so it would render a uniform faint lift over the "
			       "colour it started from" );
			Check( r.geometryUniform, "F3: ...and the result reports WHY (every bound object is planar)" );
			Check( sess->ReadDocument() == before, "F3: the document is BYTE-IDENTICAL" );

			// The SAME geometry under a broad preset is NOT refused: the
			// gate is a claim about the LOBE, not about the geometry.
			const Agent::AgentSession::AgentMakeFabricResult r2 =
				sess->MakeFabric( std::string(), "cotton" );
			Check( r2.ok && r2.applied,
			       "F3 MONEY: the SAME planar scene under `cotton` APPLIES -- refusal 3 is "
			       "preset-dependent, because a matte cloth reads perfectly well on a slab and a "
			       "blanket geometry ban would refuse most of the real uses of this verb" );
			Check( r2.message.find( "uniform lift" ) != std::string::npos,
			       "F3: ...and says the sheen will read uniform there, rather than pretending" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// -- Refusal 4: an unconvertible kind, and a material with no colour slot.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += "dielectric_material\n{\n\tname glass\n\tior 1.5\n\ttau 1.0\n\tscattering 1000000\n}\n\n";
		scene += "lambertian_material\n{\n\tname blank\n}\n\n";
		scene += kLambChunk;
		scene += Obj( "o1", "sph", "glass", -2 );
		scene += Obj( "o2", "sph", "blank",  0 );
		scene += Obj( "o3", "sph", "cloth",  2 );
		const std::string tmp = TempPath( "makefabric_f4.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "F4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();

			const Agent::AgentSession::AgentMakeFabricResult r1 = sess->MakeFabric( "glass", "silk" );
			Check( !r1.ok && !r1.applied, "F4a: a dielectric refuses" );
			Check( r1.message.find( "dielectric" ) != std::string::npos &&
			       r1.message.find( "IOR-stack" ) != std::string::npos,
			       "F4a MONEY: the refusal NAMES what could not be carried across -- minting a "
			       "substrate does not make this refusal obsolete, it sharpens it" );
			Check( r1.message.find( "lambertian_material, orennayar_material, ggx_material, "
			                        "pbr_metallic_roughness_material" ) != std::string::npos,
			       "F4a MONEY: ...and NAMES THE ALLOWLIST, read off FabricMaterial's own "
			       "SubstrateAllowlistText so the message cannot drift from what the engine enforces" );

			const Agent::AgentSession::AgentMakeFabricResult r2 = sess->MakeFabric( "blank", "silk" );
			Check( !r2.ok && !r2.applied,
			       "F4b MONEY: a convertible KIND carrying none of reflectance/base_color/rd still "
			       "refuses -- a fabric whose dye was silently dropped is worse than no fabric" );
			Check( r2.message.find( "no colour painter to re-home" ) != std::string::npos,
			       "F4b: ...and says so" );

			Check( sess->ReadDocument() == before, "F4: the document is BYTE-IDENTICAL after both" );

			// An unknown preset spelling is refused rather than silently
			// resolving to `custom` -- the reason the argument is an enum.
			const Agent::AgentSession::AgentMakeFabricResult r3 =
				sess->MakeFabric( "cloth", "crushed burgundy velour" );
			Check( !r3.ok && !r3.applied,
			       "F4c MONEY: an unknown `fabric` spelling REFUSES rather than falling back to "
			       "`custom` -- LookupFabricPreset's fallback is a defence for API callers, and "
			       "letting it answer here would produce a fabric with none of the look that was "
			       "asked for" );
			Check( r3.message.find( "cotton, denim, silk, satin, velvet, wool, linen" ) != std::string::npos,
			       "F4c: ...and lists the values that DO exist, in FabricPresetTable()'s own order" );
			Check( sess->ReadDocument() == before, "F4c: the document is BYTE-IDENTICAL" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// -- Refusal 5: collision with an add_wetness coat on the same material.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += kLambChunk;
		scene += "scalar_painter\n{\n\tname cw\n\tvalue 0.6\n}\n\n";
		scene += "coated_material\n{\n\tname cloth_wetcoat\n\tbase cloth\n\tcoat_weight cw\n}\n\n";
		scene += Obj( "o1", "sph", "cloth_wetcoat", 0 );
		const std::string tmp = TempPath( "makefabric_f5.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "F5: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "cloth", "velvet" );
			Check( !r.ok && !r.applied,
			       "F5 MONEY: a material already wrapped by an add_wetness coat REFUSES -- wet fabric "
			       "is a legitimate and commonly wanted composition, but it needs coated_material to "
			       "accept a fabric_material substrate, which is a separate slice" );
			Check( r.message.find( "coated_material" ) != std::string::npos,
			       "F5: ...and names the wrapper that blocked it" );
			const Agent::AgentSession::AgentMakeFabricResult r2 = sess->MakeFabric( "cloth_wetcoat", "velvet" );
			Check( !r2.ok && !r2.applied,
			       "F5b: naming the COAT itself refuses too (an existing layered stack)" );
			Check( sess->ReadDocument() == before, "F5 MONEY: the document is BYTE-IDENTICAL" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}

	// -- An unknown name, and a name that exists but is not a material.
	{
		const std::string tmp = TempPath( "makefabric_f6.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "F6: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r1 = sess->MakeFabric( "nope", "silk" );
			Check( !r1.ok && r1.message.find( "no chunk named" ) != std::string::npos,
			       "F6a: an unknown name says so, distinctly from a rule it tripped" );
			const Agent::AgentSession::AgentMakeFabricResult r2 = sess->MakeFabric( "sph", "silk" );
			Check( !r2.ok && r2.message.find( "exists but is not a material chunk" ) != std::string::npos,
			       "F6b: a name that EXISTS but is a geometry says THAT instead" );
			Check( sess->ReadDocument() == before, "F6: the document is BYTE-IDENTICAL" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}
}

//======================================================================
static void TestUndo()
{
	std::printf( "G: ONE headVersion bump, ONE undo step\n" );
	const std::string tmp = TempPath( "makefabric_g.RISEscene" );
	Job* pJob = LoadScene( SceneLambertian(), tmp );
	Check( pJob != nullptr, "G: fixture derives" );
	if( !pJob ) return;

	{
		QuietController c( *pJob );
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		sess->AttachController( &c );

		const std::string before = sess->ReadDocument();
		const RISE::Cst::CstHeadVersion hvBefore = sess->ReadDocumentSnapshot().headVersion;

		const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( std::string(), "satin" );
		Check( r.ok && r.applied, std::string( "G: applied through the controller -- " ) + r.message );
		const std::string after = sess->ReadDocument();
		Check( after != before, "G: the controller-attached commit really changed the document" );

		const RISE::Cst::CstHeadVersion hvAfter = sess->ReadDocumentSnapshot().headVersion;
		Check( hvAfter.revision == hvBefore.revision + 1,
		       "G MONEY: EXACTLY ONE headVersion bump for four minted chunks and two object rebinds "
		       "-- it is one composite document swap, not six edits" );

		c.Undo();
		Check( sess->ReadDocument() == before,
		       "G MONEY: ONE Undo() restores the pre-verb document BYTE-EXACTLY -- so undo can never "
		       "strand an object pointing at a wrapper that is gone, or a wrapper at a substrate "
		       "that is gone" );
		c.Redo();
		Check( sess->ReadDocument() == after, "G: Redo() reinstalls the post-verb document" );

		sess->AttachController( nullptr );
		sess.reset();
	}
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
static void TestSelectionAndDeterminism()
{
	std::printf( "H: the bare call takes the most-bound material; two runs are byte-identical\n" );

	std::string scene = Preamble();
	scene += Sphere( "sph" );
	scene += "lambertian_material\n{\n\tname mat_a\n\treflectance dye\n}\n\n";
	scene += "lambertian_material\n{\n\tname mat_b\n\treflectance dye\n}\n\n";
	scene += Obj( "o1", "sph", "mat_a", -2 );
	scene += Obj( "o2", "sph", "mat_b", -1 );
	scene += Obj( "o3", "sph", "mat_b",  0 );
	scene += Obj( "o4", "sph", "mat_b",  1 );

	std::string first;
	for( int pass = 0; pass < 2; ++pass ) {
		const std::string tmp = TempPath( "makefabric_h.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "H: fixture derives" );
		if( !pJob ) return;
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric();
		Check( r.ok && r.applied, std::string( "H: applied -- " ) + r.message );
		if( pass == 0 ) {
			Check( r.material == "mat_b",
			       "H MONEY: the bare call took `mat_b` -- bound to THREE objects, not `mat_a`, which "
			       "is FIRST in the document (one object). The rule is the identical "
			       "most-objects-then-lexicographic rule add_wear and add_wetness use" );
			Check( r.qualifyingMaterials == 2, "H: both flat materials qualified" );
			Check( r.rebindObjectCount == 3, "H: all three of its objects moved to the wrapper" );
			first = sess->ReadDocument();
		}
		else {
			Check( sess->ReadDocument() == first,
			       "H MONEY: two runs from the SAME input document produce BYTE-IDENTICAL output -- "
			       "no clock, no PRNG state, nothing to make a re-run of a scene diff noisily" );
		}
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
	}
}

//======================================================================
static void TestWireSurface()
{
	std::printf( "I: wire surface -- chat-codec table, MCP advertised AND routable, Read refuses\n" );

	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "make_fabric" ) != std::string::npos,
		       "I: the verb is declared in the shared kToolDefs table (so every provider codec "
		       "carries it -- one table, four formatters)" );
	}

	const std::string tmp = TempPath( "makefabric_i.RISEscene" );
	{
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "I: fixture derives" );
		if( pJob ) {
			// MCP: ADVERTISED and ROUTABLE.  The 1ed4e7c3 lesson is that the
			// adapter keeps two independent lists (BuildToolsList and
			// IsKnownToolName) and a verb can land in one but not the other
			// -- advertised, and answering -32601 to every call.
			std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit );

			Agent::JsonValue listEnv; std::string lerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\",\"params\":{}}" ),
			       listEnv, lerr ), "I: tools/list parses" );
			bool advertised = false;
			Agent::JsonValue fabricSchema;
			const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
			for( std::size_t i = 0; i < tools.size(); ++i )
				if( tools.at( i ).get( "name" ).asString() == "make_fabric" ) {
					advertised = true;
					fabricSchema = tools.at( i ).get( "inputSchema" )
						.get( "properties" ).get( "fabric" ).get( "enum" );
				}
			Check( advertised, "I MONEY: tools/list ADVERTISES make_fabric" );
			Check( fabricSchema.isArray() && fabricSchema.size() == 7,
			       "I MONEY: `fabric` surfaces as a JSON `enum` of exactly the seven selectable "
			       "presets -- a closed list is what constrains a model toward a value that exists, "
			       "where a free string invites a spelling that only earns a refusal" );

			Agent::JsonValue callEnv; std::string cerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
			           "\"params\":{\"name\":\"make_fabric\",\"arguments\":{}}}" ),
			       callEnv, cerr ), "I: tools/call parses" );
			const bool disowned = callEnv.has( "error" ) &&
			                      callEnv.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
			Check( !disowned,
			       "I MONEY: tools/call ROUTES make_fabric (not -32601) -- the two-list-drift bug "
			       "1ed4e7c3 fixed for build_element/place_element cannot recur for this verb" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// JSON-RPC dispatch, on a FRESH job, plus the enum argument travelling
	// over the wire.
	{
		const std::string tmp2 = TempPath( "makefabric_i2.RISEscene" );
		Job* pJob2 = LoadScene( SceneLambertian(), tmp2 );
		Check( pJob2 != nullptr, "I: rpc fixture derives" );
		if( pJob2 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob2 );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Commit );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"make_fabric\","
				"\"params\":{\"fabric\":\"velvet\"}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "I: response parses" );
			Check( !env.has( "error" ), "I: dispatch is not a JSON-RPC error" );
			const Agent::JsonValue& res = env.get( "result" );
			Check( res.get( "applied" ).asBool(), "I: the RPC call applied" );
			Check( res.get( "fabricPreset" ).asString() == "velvet",
			       "I MONEY: the ENUM argument travelled over the wire and selected the preset -- "
			       "the first enum-typed argument on any of these verbs" );
			Check( res.get( "substrateWasReused" ).asBool() &&
			       res.get( "mintedSubstrate" ).asString().empty() &&
			       !res.get( "originalNowUnreferenced" ).asBool(),
			       "I: velvet over a Lambertian is the PURE WRAP -- velvet's recommended substrate IS "
			       "a lambertian_material, so nothing needed minting and the three substrate-decision "
			       "fields say so consistently over the wire" );
			pJob2->release();
			std::remove( tmp2.c_str() );
		}
	}

	// Read autonomy refuses before the verb is ever reached.
	{
		const std::string tmp3 = TempPath( "makefabric_i3.RISEscene" );
		Job* pJob3 = LoadScene( SceneLambertian(), tmp3 );
		Check( pJob3 != nullptr, "I: read-autonomy fixture derives" );
		if( pJob3 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob3 );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Read );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"make_fabric\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.has( "error" ),
			       "I MONEY: make_fabric is REFUSED under Read autonomy -- it is not on the read-safe "
			       "allowlist, and the deny-by-default gate stops it before AgentSession sees it" );
			pJob3->release();
			std::remove( tmp3.c_str() );
		}
	}

	// PROPOSE autonomy: refused too, and with the verb's OWN
	// posture-specific message rather than the generic Read-flavoured
	// fallback.  make_fabric is deliberately excluded from
	// IsProposeSafeVerb for add_wetness's reason -- its commit is one
	// composite whole-document swap, which is no AgentProposalKind an
	// Owner could approve card-by-card -- so a regression that either
	// silently ALLOWED it under Propose or dropped it to the generic
	// message would otherwise pass unnoticed.
	{
		const std::string tmpP = TempPath( "makefabric_i5.RISEscene" );
		Job* pJobP = LoadScene( SceneLambertian(), tmpP );
		Check( pJobP != nullptr, "I: propose-autonomy fixture derives" );
		if( pJobP ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJobP );
			const std::string before = sess->ReadDocument();
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Propose );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"make_fabric\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "I: propose response parses" );
			Check( env.has( "error" ), "I MONEY: make_fabric is REFUSED under Propose autonomy too" );
			const std::string msg = env.get( "error" ).get( "message" ).asString();
			Check( msg.find( "make_fabric" ) != std::string::npos,
			       "I: the Propose refusal NAMES the verb" );
			Check( msg.find( "--agent-autonomy=propose" ) != std::string::npos &&
			       msg.find( "--agent-autonomy=commit" ) != std::string::npos,
			       "I MONEY: it is the verb's OWN Propose message -- truthful about the current posture "
			       "and about commit being the real escape hatch, not the generic Read-flavoured "
			       "fallback" );
			// The dispatcher owns the session, so read the document back
			// through it rather than through the moved-from pointer.
			const std::string after = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"read_document\",\"params\":{}}" );
			Check( after.find( "cloth_fabric" ) == std::string::npos,
			       "I: nothing was minted -- the Propose refusal is a no-op" );
			Check( !before.empty(), "I: the pre-refusal document was captured" );
			pJobP->release();
			std::remove( tmpP.c_str() );
		}
	}

	// External authority has no staged-proposal form.
	{
		const std::string tmp4 = TempPath( "makefabric_i4.RISEscene" );
		Job* pJob4 = LoadScene( SceneLambertian(), tmp4 );
		Check( pJob4 != nullptr, "I: external-authority fixture derives" );
		if( pJob4 ) {
			std::unique_ptr<Agent::AgentSession> sess =
				Agent::AgentSession::WrapJob( pJob4, Agent::AgentAuthority::External );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( std::string(), "satin" );
			Check( !r.ok && !r.applied,
			       "I: an External-authority session refuses -- one composite document swap is no "
			       "AgentProposalKind an Owner could approve card-by-card" );
			Check( r.message.find( "insert_chunk" ) != std::string::npos,
			       "I: ...and the refusal spells out the staged sequence that WOULD work" );
			Check( sess->ReadDocument() == before, "I: the document is BYTE-IDENTICAL" );
			sess.reset();
			pJob4->release();
			std::remove( tmp4.c_str() );
		}
	}
}

//======================================================================
// J: PRESET PARITY.  Three copies of one value list exist by design --
// `FabricPresetTable()` (the numbers), `AgentSession::
// kMakeFabricPresetValues` (what the verb accepts and what
// AgentMcpAdapter reads programmatically), and AgentChatCodecs'
// hand-authored JSON literal ("two texts, one verb").  A comment
// claiming they agree is exactly the thing a reorder of the table
// falsifies silently, so the claim is ASSERTED here instead.
//======================================================================
static void TestPresetParity()
{
	std::printf( "J: preset parity -- the verb's list, the table, and the chat codec's literal\n" );

	unsigned int n = 0;
	const RISE::Implementation::FabricPreset* table = RISE::Implementation::FabricPresetTable( n );
	Check( table != nullptr && n == Agent::AgentSession::kMakeFabricPresetCount + 1,
	       "J: the table has exactly ONE row more than the verb's list -- `custom`, which has no "
	       "recommended substrate to mint and is therefore deliberately not selectable" );
	if( !table || n < 1 ) return;

	Check( std::string( table[n-1].name ) == "custom",
	       "J: `custom` is the table's LAST row, which is also LookupFabricPreset's fallback" );

	bool ordered = true;
	for( std::size_t i = 0; i < Agent::AgentSession::kMakeFabricPresetCount && i + 1 < n; ++i )
		if( std::string( Agent::AgentSession::kMakeFabricPresetValues[i] ) != table[i].name )
			ordered = false;
	Check( ordered,
	       "J MONEY: the verb's value list is FabricPresetTable()'s rows, IN ORDER -- reordering the "
	       "table without reordering the array fails HERE rather than shipping a tool schema whose "
	       "order disagrees with the numbers behind it" );

	// The chat codec's copy is a hand-authored JSON string literal, so it
	// cannot read the array; that is precisely why it needs pinning.
	const std::string defs = Agent::ChatToolDefsFingerprint();
	std::string wanted = "\"enum\":[";
	for( std::size_t i = 0; i < Agent::AgentSession::kMakeFabricPresetCount; ++i ) {
		if( i ) wanted += ",";
		wanted += "\"" + std::string( Agent::AgentSession::kMakeFabricPresetValues[i] ) + "\"";
	}
	wanted += "]";
	Check( defs.find( wanted ) != std::string::npos,
	       "J MONEY: the chat codec's HAND-AUTHORED enum literal carries the same seven values in the "
	       "same order -- \"two texts, one verb\" for the one part of the schema that cannot be read "
	       "off the shared array" );
}

//======================================================================
// K: the `originalNowUnreferenced` TRUTH.  The mint path leaves the
// original chunk in the document with nothing pointing at it -- USUALLY.
// A material can also be reached through a `composite_material`'s
// `top`/`bottom`, which is the legacy sheen-over-base pairing this
// tree's own `sheen_material` descriptor points at, and that reference
// survives the swap untouched.  Claiming otherwise and advising
// `remove_chunk` would leave a dangling reference and stop the document
// deriving for every object that uses the composite.
//======================================================================
static void TestForeignReferences()
{
	std::printf( "K: originalNowUnreferenced is a TRUTH -- composite top/bottom still count\n" );

	const char* const kSlots[] = { "top", "bottom" };
	for( const char* slot : kSlots ) {
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += kLambChunk;
		scene += "lambertian_material\n{\n\tname other\n\treflectance dye\n}\n\n";
		// `cloth` is bound to an object AND composed into a composite --
		// both legal, and only the first is what this verb rewrites.
		scene += std::string( "composite_material\n{\n\tname layered\n\t" ) + slot +
		         " cloth\n\t" + ( std::string( slot ) == "top" ? "bottom" : "top" ) + " other\n}\n\n";
		scene += Obj( "o1", "sph", "cloth",  -1 );
		scene += Obj( "o2", "sph", "layered", 1 );

		const std::string tmp = TempPath( "makefabric_k.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, std::string( "K[" ) + slot + "]: fixture derives" );
		if( !pJob ) continue;

		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "cloth", "satin" );
		Check( r.ok && r.applied,
		       std::string( "K[" ) + slot + "] : the conversion still APPLIES -- composing the original "
		       "into a composite_material is legal, so this is a report, not a refusal -- " + r.message );
		Check( !r.substrateWasReused && r.mintedSubstrate == "cloth_fabric_base",
		       std::string( "K[" ) + slot + "]: it is the MINT path, where the first cut claimed the "
		       "original was unreferenced unconditionally" );
		Check( !r.originalNowUnreferenced,
		       std::string( "K[" ) + slot + "] MONEY: originalNowUnreferenced is FALSE -- "
		       "`composite_material`.`" + slot + "` still names `cloth`, and the reference set is "
		       "derived from the DESCRIPTORS (every Material-piped parameter on every chunk kind), "
		       "not from a hand-kept list of slot names that never had `top`/`bottom` in it" );
		Check( r.message.find( "STILL REFERENCED" ) != std::string::npos &&
		       r.message.find( std::string( "composite_material `layered`." ) + slot ) != std::string::npos,
		       std::string( "K[" ) + slot + "]: the message NAMES the chunk and slot that still points "
		       "at it" );
		Check( r.message.find( "remove_chunk it if you do not want it back" ) == std::string::npos,
		       std::string( "K[" ) + slot + "] MONEY: the removal advice is WITHHELD -- following it "
		       "would leave a dangling `" + slot + "` reference and the document would stop deriving "
		       "for every object bound to the composite" );
		Check( r.message.find( "do NOT remove it" ) != std::string::npos,
		       std::string( "K[" ) + slot + "]: ...and says so explicitly rather than merely staying "
		       "quiet" );

		const std::string doc = sess->ReadDocument();
		Check( ChunkBinds( doc, "composite_material", "layered", slot, "cloth" ),
		       std::string( "K[" ) + slot + "]: the composite still binds the ORIGINAL, untouched -- "
		       "this verb rebinds OBJECT `material` slots only" );
		Check( ChunkBinds( doc, "standard_object", "o1", "material", "cloth_fabric" ),
		       std::string( "K[" ) + slot + "]: ...while the directly-bound object DID move" );
		{
			std::string offender;
			Check( ValidatesClean( doc, offender ),
			       std::string( "K[" ) + slot + "] MONEY: the document still DERIVES -- which is exactly "
			       "what removing the original on the strength of the old message would have broken"
			       + ( offender.empty() ? std::string() : ( " [" + offender + "]" ) ) );
		}
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
	}

	// The control: the SAME fixture without the composite really does
	// report the original as unreferenced, so the case above is testing
	// the predicate rather than a message that never fires.
	{
		const std::string tmp = TempPath( "makefabric_k2.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "K3: control fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "cloth", "satin" );
			Check( r.ok && r.applied && r.originalNowUnreferenced,
			       "K3: with NOTHING else pointing at it, the same mint DOES report the original "
			       "unreferenced -- the predicate discriminates" );
			Check( r.message.find( "remove_chunk it if you do not want it back" ) != std::string::npos,
			       "K3: ...and the removal advice IS given there" );
			sess.reset(); pJob->release(); std::remove( tmp.c_str() );
		}
	}
}

//======================================================================
// L: what did NOT come across.  Only the colour painter is re-homed; a
// pbr predecessor's `metallic`/`roughness` can be spatially-varying
// MAPS, and losing one is a real texture loss from a verb whose
// headline promise is that the dye survives.
//======================================================================
static void TestUnportedSlotsAreNamed()
{
	std::printf( "L: the message names the slots the mint did NOT carry across\n" );
	std::string scene = Preamble();
	scene += Sphere( "sph" );
	// `pbr_metallic_roughness_material.roughness` is the COLOUR pipe by
	// construction, not by meaning (its descriptor says so: a
	// `scalar_painter` name here is looked up in the wrong manager, missed,
	// and silently synthesized as a ZERO painter).  So the painter-bound
	// roughness this case is about has to be a real Colour-pipe painter.
	scene += "uniformcolor_painter\n{\n\tname rough_map\n\tcolor 0.3 0.3 0.3\n"
	         "\tcolorspace Rec709RGB_Linear\n}\n\n";
	scene += "pbr_metallic_roughness_material\n{\n\tname panel\n\tbase_color dye\n"
	         "\tmetallic 0.0\n\troughness rough_map\n}\n\n";
	scene += Obj( "o1", "sph", "panel", 0 );

	const std::string tmp = TempPath( "makefabric_l.RISEscene" );
	Job* pJob = LoadScene( scene, tmp );
	Check( pJob != nullptr, "L: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentMakeFabricResult r = sess->MakeFabric( "panel", "denim" );
	Check( r.ok && r.applied, std::string( "L: applied -- " ) + r.message );
	Check( r.message.find( "NOTHING ELSE came across" ) != std::string::npos,
	       "L MONEY: the message says only the colour painter was re-homed" );
	Check( r.message.find( "roughness" ) != std::string::npos &&
	       r.message.find( "metallic" ) != std::string::npos,
	       "L MONEY: ...and NAMES the dropped slots -- `panel`'s roughness was bound to a PAINTER, and "
	       "that binding is gone, which is a real texture loss from a verb whose headline promise is "
	       "that the dye survives" );
	Check( r.message.find( "re-authored on `panel_fabric_base`" ) != std::string::npos,
	       "L: ...and says where to put it back" );
	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//======================================================================
// M: round 9 (reviewer P2.4) -- the OPTIONAL `weft_color` argument.
// C-VERB law: the zero-argument call must keep working unchanged, and
// this argument may never become required or change the default path's
// output by one byte.  It only has somewhere to land on the MINT half
// of the weave branch (denim/silk/satin, no reused weave base).
//======================================================================
static void TestWeftColorArgument()
{
	std::printf( "M: OPTIONAL `weft_color` -- match, a named painter, refusals, wire, undo\n" );

	// -- M-a: `weft_color "match"` on a satin mint -- binds the SAME
	// painter the warp received, names it in the message, and the
	// c81fedf4 disclosure ("landed on `warp_color` only") is ABSENT.
	{
		const std::string tmp = TempPath( "makefabric_m_a.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "M-a: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentMakeFabricResult r =
				sess->MakeFabric( std::string(), "satin", "match" );
			Check( r.ok && r.applied, std::string( "M-a: applied -- " ) + r.message );
			Check( r.weftColorPainter == "dye",
			       "M-a MONEY: `match` binds the SAME painter `warp_color` took (`dye`, `cloth`'s own "
			       "reflectance painter)" );
			const std::string doc = sess->ReadDocument();
			Check( ChunkBinds( doc, "weave_material", "cloth_fabric_base", "warp_color", "dye" ) &&
			       ChunkBinds( doc, "weave_material", "cloth_fabric_base", "weft_color", "dye" ),
			       "M-a MONEY: the minted weave_material binds BOTH `warp_color` and `weft_color` to "
			       "`dye` -- a single uniform dye across both thread families" );
			Check( r.message.find( "weft_color" ) != std::string::npos &&
			       r.message.find( "`dye`" ) != std::string::npos,
			       "M-a: the message NAMES the painter the weft took -- " + r.message );
			Check( r.message.find( "landed on `warp_color` only" ) == std::string::npos,
			       "M-a MONEY: the c81fedf4 no-argument disclosure is ABSENT -- weft_color really did "
			       "take the argument, not the preset's own default -- " + r.message );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// -- M-b: a NAMED painter -- `spec` (Preamble()'s own second
	// uniformcolor_painter) -- is bound by name, not `match`ed against
	// the warp.
	{
		const std::string tmp = TempPath( "makefabric_m_b.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "M-b: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentMakeFabricResult r =
				sess->MakeFabric( std::string(), "satin", "spec" );
			Check( r.ok && r.applied, std::string( "M-b: applied -- " ) + r.message );
			Check( r.weftColorPainter == "spec", "M-b MONEY: the named painter, not the warp's, was bound" );
			const std::string doc = sess->ReadDocument();
			Check( ChunkBinds( doc, "weave_material", "cloth_fabric_base", "warp_color", "dye" ) &&
			       ChunkBinds( doc, "weave_material", "cloth_fabric_base", "weft_color", "spec" ),
			       "M-b MONEY: `warp_color` keeps the re-homed `dye`; `weft_color` takes the NAMED `spec`" );
			Check( r.message.find( "`spec`" ) != std::string::npos &&
			       r.message.find( "the painter you named" ) != std::string::npos,
			       "M-b: the message names the painter and says it was NAMED, not matched -- " + r.message );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// -- M-c: NO argument -- byte-identical to pre-round-9 output.
	//
	// Round 9 (reviewer P2.5): `MakeFabric(mat,"satin")` and
	// `MakeFabric(mat,"satin",std::string())` are the SAME call after
	// compiler default-argument substitution -- comparing them is a
	// TAUTOLOGY that can never fail, not a regression guard.  The
	// determinism loop below is kept (it is harmless), but it is NOT
	// the lock.
	//
	// THE LOCK: `kLockedWeaveChunkM_c` / `kLockedMessageM_c` are the
	// no-argument satin mint's minted `weave_material` chunk text and
	// success message, byte-for-byte, captured from a real run of this
	// binary after review R9-A diffed the no-argument arm's output
	// character-for-character against commit b7ab74c0 (the last commit
	// before `weftColor` existed as a parameter at all) and found it
	// UNCHANGED.  From here on, any future edit to the no-argument path
	// that moves the minted chunk or the message by even one byte trips
	// this test -- which is what "byte-identical" is supposed to mean.
	{
		static const char* const kLockedWeaveChunkM_c =
			"weave_material\n"
			"{\n"
			"\tname\t\t\tcloth_fabric_base\n"
			"\tfabric\t\t\tsatin\n"
			"\twarp_color\t\tdye\n"
			"\tweave_rotation\tcloth_fabric_weave\n"
			"}\n";
		static const std::string kLockedMessageM_c =
			"`cloth` (lambertian_material) now reads as satin: a `fabric_material` `cloth_fabric` over a "
			"NEWLY MINTED weave_material `cloth_fabric_base` carrying the preset's calibrated draft -- a "
			"two-family warp/weft weave, which is the whole reason `satin` recommends it over a "
			"single-lobe substrate. Your colour painter `dye` was RE-HOMED from `cloth`.`reflectance` "
			"onto it, so the dye, texture or expression graph you authored survives untouched. `dye` "
			"landed on `warp_color` only: `cloth_fabric_base`'s weft keeps satin's own weft dye (linear "
			"Rec.709 0.43 0.155 0.12) -- set `weft_color <painter>` on `cloth_fabric_base` for a uniform "
			"dye. 2 bound objects had their `material` reference moved to `cloth_fabric`. A "
			"`scalar_painter` `cloth_fabric_weave` is bound to `weave_rotation` at a CONSTANT 0 -- a "
			"bit-exact no-op today. The point is that the slot is already WIRED: rebind it to a painted "
			"angle field (or give that chunk an `expression`) to make the twill wale / float direction "
			"follow the yarn, including across a seam. It rotates the frame handed to the SUBSTRATE, not "
			"the sheen lobe, which is isotropic. `sheen_color` and `sheen_roughness` were deliberately "
			"left UNWRITTEN so the chunk seeds them from the `satin` preset itself (sheen_roughness "
			"0.12) -- retuning the preset later then moves this material with it. THE ORIGINAL `cloth` "
			"CHUNK WAS NOT EDITED -- it is still in the document, byte-identical, but NOTHING "
			"REFERENCES IT ANY MORE. remove_chunk it if you do not want it back. ONE full re-derive, "
			"ONE undo step.";

		std::string docOld, docNew, msgOld, msgNew;
		for( int pass = 0; pass < 2; ++pass ) {
			const std::string tmp = TempPath( ( std::string( "makefabric_m_c_" ) +
			                                     std::to_string( pass ) + ".RISEscene" ).c_str() );
			Job* pJob = LoadScene( SceneLambertian(), tmp );
			Check( pJob != nullptr, "M-c: fixture derives" );
			if( pJob ) {
				std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
				const Agent::AgentSession::AgentMakeFabricResult r = ( pass == 0 )
					? sess->MakeFabric( std::string(), "satin" )                    // pre-round-9 call shape
					: sess->MakeFabric( std::string(), "satin", std::string() );    // explicit empty weftColor
				Check( r.ok && r.applied, std::string( "M-c: applied -- " ) + r.message );
				Check( r.weftColorPainter.empty(),
				       "M-c: `weftColorPainter` stays empty when no argument was given" );
				( pass == 0 ? docOld : docNew ) = sess->ReadDocument();
				( pass == 0 ? msgOld : msgNew ) = r.message;
				sess.reset();
				pJob->release();
				std::remove( tmp.c_str() );
			}
		}
		// The (non-load-bearing) determinism check.
		Check( !docOld.empty() && docOld == docNew,
		       "M-c: the two-argument call and the explicit-empty-third-argument call produce a "
		       "byte-identical document (expected -- they are the same call after default-argument "
		       "substitution; NOT the lock, see below)" );
		Check( !msgOld.empty() && msgOld == msgNew,
		       "M-c: ...and a byte-identical message, same reason" );

		// THE LOCK.
		Check( msgOld == kLockedMessageM_c,
		       "M-c MONEY (the REAL lock): the no-argument path's success message is PINNED, "
		       "byte-for-byte, to the text captured when review R9-A diffed it against b7ab74c0 and "
		       "found it unchanged -- " + msgOld );
		Check( docOld.find( kLockedWeaveChunkM_c ) != std::string::npos,
		       "M-c MONEY: the minted `weave_material` chunk's exact text is PINNED too -- " + docOld );
		Check( !ChunkHasParam( docOld, "weave_material", "cloth_fabric_base", "weft_color" ),
		       "M-c MONEY: ...confirmed structurally, not just textually -- no `weft_color` param on "
		       "the no-argument mint" );
		Check( kLockedMessageM_c.find( "satin's own weft dye (linear Rec.709 0.43 0.155 0.12)" ) !=
		           std::string::npos,
		       "M-c: the pinned message is the c81fedf4 disclosure text, verbatim" );
	}

	// -- M-d1: `weft_color` given, but the resolved preset does not mint
	// a weave at all (`wool` mints an orennayar_material).
	{
		const std::string tmp = TempPath( "makefabric_m_d1.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "M-d1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r =
				sess->MakeFabric( std::string(), "wool", "dye" );
			Check( !r.ok && !r.applied,
			       "M-d1 MONEY: `weft_color` on a non-weave preset REFUSES" );
			Check( r.message.find( "does not mint a weave substrate" ) != std::string::npos,
			       "M-d1: ...and says why -- " + r.message );
			Check( sess->ReadDocument() == before, "M-d1 MONEY: the document is BYTE-IDENTICAL" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// -- M-d2: `weft_color` given, but the bound base is ALREADY a
	// `weave_material` -- PURE-WRAPPED, not minted -- so there is no
	// minted chunk for the argument to land on.  Reuses TestWeaveBaseReuses'
	// own fixture shape.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += "weave_material\n{\n\tname wbase\n\tfabric satin\n\twarp_color dye\n}\n\n";
		scene += Obj( "o1", "sph", "wbase", 0 );
		const std::string tmp = TempPath( "makefabric_m_d2.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "M-d2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentMakeFabricResult r =
				sess->MakeFabric( "wbase", "satin", "match" );
			Check( !r.ok && !r.applied,
			       "M-d2 MONEY: `weft_color` on a REUSED weave base REFUSES -- make_fabric never edits "
			       "an existing chunk" );
			Check( r.message.find( "wbase" ) != std::string::npos &&
			       r.message.find( "weft_color <painter>" ) != std::string::npos &&
			       r.message.find( "yourself instead" ) != std::string::npos,
			       "M-d2: ...and NAMES `wbase` as the route -- set `weft_color` there directly -- " +
			       r.message );
			Check( sess->ReadDocument() == before, "M-d2 MONEY: the document is BYTE-IDENTICAL" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// -- M-d3: the named value is neither `match` nor an existing
	// COLOUR painter chunk.  Round 9 (reviewer P2.4): the gate is
	// colour-PIPE-aware, not category-aware, so this now covers FOUR
	// cases -- an unknown name; a name that exists but is a different
	// CATEGORY (a geometry); a name that exists, IS Painter-category,
	// but is the WRONG PIPE (`scalar_painter`, IScalarPainter -- the
	// bug this round fixed: it used to pass the old category-only
	// gate and only fail later, opaquely, in Job::AddWeaveMaterial);
	// and a name that IS colour-pipe-capable although not one of the
	// "plain" uniformcolor_painter kinds (`checker_painter`, standing
	// in for `expression_painter`, which this fixture does not carry)
	// -- ACCEPTED and bound.
	{
		std::string scene = Preamble();
		scene += Sphere( "sph" );
		scene += "scalar_painter\n{\n\tname cw\n\tvalue 0.6\n}\n\n";
		scene += "checker_painter\n{\n\tname checkers\n\tcolora dye\n\tcolorb spec\n\tsize 1.0\n}\n\n";
		scene += kLambChunk;
		scene += Obj( "o1", "sph", "cloth", -1 );
		scene += Obj( "o2", "sph", "cloth",  1 );
		const std::string tmp = TempPath( "makefabric_m_d3.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "M-d3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const RISE::Cst::CstHeadVersion hvBefore = sess->ReadDocumentSnapshot().headVersion;

			const Agent::AgentSession::AgentMakeFabricResult r1 =
				sess->MakeFabric( std::string(), "satin", "nope_painter" );
			Check( !r1.ok && !r1.applied, "M-d3a: an unknown painter name REFUSES" );
			Check( r1.message.find( "no chunk named `nope_painter`" ) != std::string::npos,
			       "M-d3a: ...and says so, distinctly from a wrong-kind name -- " + r1.message );

			const Agent::AgentSession::AgentMakeFabricResult r2 =
				sess->MakeFabric( std::string(), "satin", "sph" );
			Check( !r2.ok && !r2.applied, "M-d3b: a name that EXISTS but is a geometry, not a painter, REFUSES" );
			Check( r2.message.find( "exists but is not a colour painter" ) != std::string::npos,
			       "M-d3b: ...and says THAT instead -- " + r2.message );

			const Agent::AgentSession::AgentMakeFabricResult r3 =
				sess->MakeFabric( std::string(), "satin", "cw" );
			Check( !r3.ok && !r3.applied,
			       "M-d3c MONEY (round 9 reviewer P2.4): a `scalar_painter` name REFUSES -- category "
			       "Painter is not enough, the slot is colour-PIPE gated" );
			Check( r3.message.find( "`cw` exists but is not a colour painter" ) != std::string::npos,
			       "M-d3c: ...and the PURPOSE-BUILT refusal fires (not a generic \"rejected\" surfaced "
			       "later out of Job::AddWeaveMaterial) -- " + r3.message );

			Check( sess->ReadDocument() == before,
			       "M-d3 MONEY: the document is BYTE-IDENTICAL after all three refusals" );
			const RISE::Cst::CstHeadVersion hvAfter = sess->ReadDocumentSnapshot().headVersion;
			Check( hvAfter.revision == hvBefore.revision,
			       "M-d3 MONEY: headVersion is UNBUMPED by any of the three refusals" );

			// M-d3d: `checker_painter` -- Painter-category, NOT
			// `scalar_painter` -- IS colour-pipe-capable, exactly like
			// any of the 36 colour-painter kinds (or `expression_painter`,
			// which this fixture does not carry) -- ACCEPTED and bound.
			const Agent::AgentSession::AgentMakeFabricResult r4 =
				sess->MakeFabric( std::string(), "satin", "checkers" );
			Check( r4.ok && r4.applied,
			       std::string( "M-d3d MONEY: a `checker_painter` name is ACCEPTED (colour-pipe-capable) "
			                     "-- " ) + r4.message );
			Check( r4.weftColorPainter == "checkers", "M-d3d: `checkers` was bound to `weft_color`" );
			Check( ChunkBinds( sess->ReadDocument(), "weave_material", r4.mintedSubstrate,
			                   "weft_color", "checkers" ),
			       "M-d3d MONEY: the minted weave_material's `weft_color` binds `checkers`" );

			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// -- M-e: WIRE SURFACE -- the MCP schema and the chat-codec's
	// kToolDefs text both describe `weft_color`, the way AgentAddFuzzTest
	// checks add_fuzz's `amount` (parity across the two hand-authored
	// tool texts).
	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "\"weft_color\"" ) != std::string::npos,
		       "M-e: kToolDefs describes `weft_color` for make_fabric" );
		Check( defs.find( "match binds the minted substrate's weft_color" ) != std::string::npos,
		       "M-e: ...and the description explains the `match` value" );

		const std::string tmp = TempPath( "makefabric_m_e.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "M-e: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit );
			Agent::JsonValue listEnv; std::string lerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\",\"params\":{}}" ),
			       listEnv, lerr ), "M-e: tools/list parses" );
			Agent::JsonValue weftSchema;
			const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
			for( std::size_t i = 0; i < tools.size(); ++i )
				if( tools.at( i ).get( "name" ).asString() == "make_fabric" )
					weftSchema = tools.at( i ).get( "inputSchema" ).get( "properties" ).get( "weft_color" );
			Check( weftSchema.get( "type" ).asString() == "string",
			       "M-e MONEY: the MCP schema advertises `weft_color` as a plain string property (not an "
			       "enum -- it names an arbitrary painter chunk, which is not a closed list)" );
			Check( weftSchema.get( "description" ).asString().find( "match" ) != std::string::npos,
			       "M-e: ...with a description that explains `\"match\"`" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// JSON-RPC dispatch: the argument travels over the wire and lands
	// on the result.
	{
		const std::string tmp = TempPath( "makefabric_m_e2.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "M-e2: rpc fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Commit );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"make_fabric\","
				"\"params\":{\"fabric\":\"satin\",\"weft_color\":\"match\"}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "M-e2: response parses" );
			Check( !env.has( "error" ), "M-e2: dispatch is not a JSON-RPC error" );
			const Agent::JsonValue& res = env.get( "result" );
			Check( res.get( "applied" ).asBool(), "M-e2: the RPC call applied" );
			Check( res.get( "weftColorPainter" ).asString() == "dye",
			       "M-e2 MONEY: `weft_color` travelled over the wire and landed on the result" );
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// -- M-f: undo round trip -- STILL one headVersion bump, one undo
	// step, with the argument in play.
	{
		const std::string tmp = TempPath( "makefabric_m_f.RISEscene" );
		Job* pJob = LoadScene( SceneLambertian(), tmp );
		Check( pJob != nullptr, "M-f: fixture derives" );
		if( pJob ) {
			QuietController c( *pJob );
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			sess->AttachController( &c );

			const std::string before = sess->ReadDocument();
			const RISE::Cst::CstHeadVersion hvBefore = sess->ReadDocumentSnapshot().headVersion;

			const Agent::AgentSession::AgentMakeFabricResult r =
				sess->MakeFabric( std::string(), "satin", "match" );
			Check( r.ok && r.applied, std::string( "M-f: applied through the controller -- " ) + r.message );
			const std::string after = sess->ReadDocument();
			Check( after != before, "M-f: the commit really changed the document" );

			const RISE::Cst::CstHeadVersion hvAfter = sess->ReadDocumentSnapshot().headVersion;
			Check( hvAfter.revision == hvBefore.revision + 1,
			       "M-f MONEY: STILL exactly ONE headVersion bump with `weft_color` in play" );

			c.Undo();
			Check( sess->ReadDocument() == before,
			       "M-f MONEY: ONE Undo() restores the pre-verb document BYTE-EXACTLY" );
			c.Redo();
			Check( sess->ReadDocument() == after, "M-f: Redo() reinstalls the post-verb document" );

			sess->AttachController( nullptr );
			sess.reset();
		}
		pJob->release();
		std::remove( tmp.c_str() );
	}
}

int Run()
{
	std::printf( "AgentMakeFabricTest -- CLOTH_FABRIC_DESIGN 9.7: make_fabric\n" );
	TestMintFourChunks();
	TestMintTwoChunks();
	TestPureWrap();
	TestGgxUnderSilkNowMints();
	TestWeaveBaseReuses();
	TestColourLookupOrder();
	TestInference();
	TestRefusals();
	TestUndo();
	TestSelectionAndDeterminism();
	TestWireSurface();
	TestPresetParity();
	TestForeignReferences();
	TestUnportedSlotsAreNamed();
	TestWeftColorArgument();
	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

} // namespace Suite_AgentMakeFabricTest

// ============================================================================
//  Sub-suite: AgentVaryMaterialTest (from AgentVaryMaterialTest.cpp)
// ============================================================================
namespace Suite_AgentVaryMaterialTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentVaryMaterialTest.cpp - 88 S5 (2026-08-20): vary_material, the
//    VERB half of design-note condition D.
//
//  WHAT THIS VERB HAS TO GET RIGHT, and therefore what is measured here.
//  Its contract is "band around the number that is already there": the
//  material it touches must stay the material the author wrote, with the
//  ONE difference that its microsurface stops being flat.  So every
//  positive case asserts three things a weaker test would miss --
//    (a) the minted painter is GENUINELY spatially varying, evaluated
//        directly through IScalarPainter::GetValuesAt at distinct world
//        points (a render-pixel check is vacuous: Monte-Carlo noise
//        varies every pixel whether or not the material does);
//    (b) every sample it produces lands INSIDE the band the emitted
//        `param` metadata advertises -- an unclamped mix would walk a
//        roughness slot toward zero and silently mirror the surface, and
//        the params would be lying;
//    (c) the material chunk's roughness slot really points at it, read
//        back out of the DOCUMENT, and the whole scene still derives.
//
//  Cases:
//    A  QUALIFY + SELECT + REWRITE.  Three constant-roughness ggx
//       materials; the bare call takes the one bound to the MOST objects
//       (not the first in the document), mints ONE scalar_painter, rebinds
//       BOTH alphax and alphay, and the document still derives + renders.
//    A2 The band, numerically: every probe of the minted painter is inside
//       [rough_lo, rough_hi] and the spread is real.
//    B  SELECTION: `material` overrides the auto-pick; the lexicographic
//       tie-break decides between two equally-used materials; a material
//       bound through a `source` + `count_u` instancing chunk counts as
//       ONE chunk toward prominence, never the minted copies (B3).
//    C  DETERMINISM: two runs from the SAME input document produce
//       BYTE-IDENTICAL output.  No clock, no PRNG state.
//    D  REFUSALS, each with the document BYTE-IDENTICAL afterwards: no
//       qualifying material, an already-varying material, an unknown
//       name, a material whose kind has no microsurface slot, and a
//       roughness of zero (a deliberate mirror).
//    E  UNDO through a live SceneEditController restores the pre-verb
//       document EXACTLY -- the whole rewrite is ONE undo step, so a
//       Cmd-Z can never leave a material pointing at a chunk that is no
//       longer there.
//    F  AUTONOMY: refused under Read; refused with a Propose-specific
//       message under Propose; refused (document byte-identical) under
//       External authority, with the SAME no-staged-form shape
//       collapse_to_instances uses.
//    G  THE NOTE fires exactly on the predicate (>= 3 qualifying AND 0
//       varying), NAMES the verb, and is byte-identical across its two
//       carriers.  Must NOT fire at 2 qualifying; must NOT fire when one
//       spatially-varying microsurface binding already exists; must STILL
//       fire when a fourth, non-qualifying OPAQUE material is present
//       (TestOpaqueTripleDisqualifies); must STOP firing on the document
//       vary_material itself just mutated (TestPostVaryDisarmsCensus).
//    H  WIRE SURFACE: dispatches through AgentRpcDispatcher, is declared
//       in the shared chat-codec tool table, and -- the 1ed4e7c3
//       two-list-drift lesson -- is ADVERTISED and ROUTABLE on MCP.
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static std::string TempPath( const char* name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
	return dir + name;
}

static Job* LoadScene( const std::string& text, const std::string& path )
{
	{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
	Job* pJob = new Job();
	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		pJob->release();
		std::remove( path.c_str() );
		return nullptr;
	}
	return pJob;
}

//----------------------------------------------------------------------
// A NO-OP-render SceneEditController, so case E can drive the REAL
// Undo() the GUI's Cmd-Z drives (EditHistory lives on the controller;
// the headless direct-Job path has no undo stack at all, so an
// undo-restores-the-document claim can only be tested here).  No
// Start() -- the test never needs a render thread, and not spawning one
// keeps the case deterministic.
//----------------------------------------------------------------------
class QuietController : public SceneEditController
{
public:
	explicit QuietController( IJobPriv& job )
	: SceneEditController( job, /*interactiveRasterizer*/0 ) {}
protected:
	void DoOneRenderPass() override {}
};

//----------------------------------------------------------------------
// THE OBSERVABLE: evaluate a minted scalar_painter through the same
// accessor the renderer uses, at distinct WORLD points (the expression
// bodies this verb writes read `P`), and report both the spread and the
// extremes.
//----------------------------------------------------------------------
struct ScalarProbe
{
	double lo = 1e30;
	double hi = -1e30;
	bool   found = false;
	double Spread() const { return found ? ( hi - lo ) : -1.0; }
};

static ScalarProbe ProbeScalarPainter( Job& j, const std::string& name )
{
	ScalarProbe out;
	IScalarPainterManager* mgr = j.GetScalarPainters();
	IScalarPainter* p = mgr ? mgr->GetItem( name.c_str() ) : nullptr;
	if( !p ) return out;
	out.found = true;
	for( int i = 0; i < 24; ++i ) {
		RayIntersectionGeometric ri( Ray(), nullRasterizerState );
		ri.bHit = true;
		ri.ptCoord = Point2( ( i % 7 ) / 7.0, ( ( i * 3 ) % 5 ) / 5.0 );
		ri.ptIntersection = Point3( i * 0.41 - 2.0, i * 0.73 - 1.3, i * 1.17 + 0.5 );
		const double v = p->GetValuesAt( ri ).v[0];
		out.lo = std::min( out.lo, v );
		out.hi = std::max( out.hi, v );
	}
	return out;
}

//! The value on the FIRST line whose first token is `param` and whose
//! SECOND token is `which`, searched from chunk `chunkName`'s `name` line.
static double ParamValueInChunk( const std::string& doc, const std::string& chunkName,
                                 const std::string& which, bool& ok )
{
	ok = false;
	const std::size_t namePos = doc.find( chunkName );
	if( namePos == std::string::npos ) return 0.0;
	const std::string marker = "param";
	std::size_t pos = namePos;
	while( true ) {
		pos = doc.find( marker, pos );
		if( pos == std::string::npos ) return 0.0;
		const std::size_t eol = doc.find( '\n', pos );
		const std::string line = doc.substr( pos, eol - pos );
		// line looks like: param<ws>which<ws>value<ws>min ...
		std::size_t w = line.find( which );
		if( w != std::string::npos ) {
			const std::size_t vs = line.find_first_not_of( " \t", w + which.size() );
			if( vs != std::string::npos ) {
				ok = true;
				return std::strtod( line.c_str() + vs, nullptr );
			}
		}
		pos = eol == std::string::npos ? doc.size() : eol;
		if( pos >= doc.size() ) return 0.0;
	}
}

//----------------------------------------------------------------------
// Fixtures.  Each derives on its own -- shader, rasterizer, film, camera,
// painters, materials, geometry -- so a failure is never "the scene did
// not load".
//----------------------------------------------------------------------
static std::string Preamble()
{
	return
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 24\n\theight 24\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 2 9\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_dark\n\tcolor 0.1 0.1 0.1\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_spec\n\tcolor 0.6 0.6 0.6\n}\n\n"
		"sphere_geometry\n{\n\tname sph\n\tradius 0.6\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.4 0.5 0.9\n}\n\n";
}

static std::string Ggx( const std::string& name, const std::string& alpha )
{
	return "ggx_material\n{\n\tname " + name + "\n\trd pnt_dark\n\trs pnt_spec\n"
	       "\talphax " + alpha + "\n\talphay " + alpha + "\n\tior 1.5\n\textinction 0.0\n}\n\n";
}

static std::string Obj( const std::string& name, const std::string& mat, double x )
{
	char buf[64];
	std::snprintf( buf, sizeof( buf ), "%g", x );
	return "standard_object\n{\n\tname " + name + "\n\tgeometry sph\n\tmaterial " + mat +
	       "\n\tposition " + buf + " 0 0\n}\n\n";
}

//! pbr_metallic_roughness_material -- 88 S6.  `roughness` resolves through
//! the COLOUR painter manager (Job::AddPBRMetallicRoughnessMaterial calls
//! pPntManager->GetItem() on it), unlike every other qualifying kind's
//! primary roughness slot.
static std::string Pbr( const std::string& name, const std::string& roughness )
{
	return "pbr_metallic_roughness_material\n{\n\tname " + name + "\n\tbase_color pnt_dark\n"
	       "\tmetallic 0.0\n\troughness " + roughness + "\n}\n\n";
}

//! Three qualifying ggx materials.  `mat_b` is bound to THREE objects,
//! `mat_a` to two and `mat_c` to one, so the bare call has a unique
//! most-prominent answer that is NOT the first in document order -- a
//! test whose fixture made document order and prominence agree could not
//! tell the two selection rules apart.
static std::string SceneThreeMaterials()
{
	std::string s = Preamble();
	s += Ggx( "mat_a", "0.3" );
	s += Ggx( "mat_b", "0.25" );
	s += Ggx( "mat_c", "0.4" );
	s += Obj( "o1", "mat_a", -3 );
	s += Obj( "o2", "mat_a", -2 );
	s += Obj( "o3", "mat_b", -1 );
	s += Obj( "o4", "mat_b", 0 );
	s += Obj( "o5", "mat_b", 1 );
	s += Obj( "o6", "mat_c", 2 );
	return s;
}

//----------------------------------------------------------------------

static void TestQualifySelectRewrite()
{
	std::printf( "A: qualify + select + rewrite -- the bare call takes the most-bound material\n" );
	const std::string tmp = TempPath( "varymat_a.RISEscene" );
	Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
	Check( pJob != nullptr, "A: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();

	const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
	Check( r.ok && r.applied, std::string( "A: the no-argument call APPLIED -- " ) + r.message );
	Check( r.status == "applied", "A: status is \"applied\"" );
	Check( r.material == "mat_b",
	       "A MONEY: it took `mat_b` -- the material bound to the MOST objects (3), not `mat_a`, "
	       "which is FIRST in the document (2 objects)" );
	Check( r.materialKind == "ggx_material", "A: the result names the material's kind" );
	Check( r.qualifyingMaterials == 3, "A: all three constant-roughness materials qualified" );
	Check( r.boundObjects == 3, "A: it reports how many objects bind the chosen material" );
	Check( std::fabs( r.previousRoughness - 0.25 ) < 1e-12,
	       "A: it reports the constant it banded around, exactly as authored" );
	Check( r.reboundSlots.size() == 2 &&
	       r.reboundSlots[0] == "alphax" && r.reboundSlots[1] == "alphay",
	       "A: BOTH ggx roughness slots were rebound (a ggx with only alphax varying would be "
	       "anisotropic by accident)" );
	Check( !r.painterChunk.empty(), "A: it names the painter chunk it minted" );

	const std::string docAfter = sess->ReadDocument();
	Check( docBefore != docAfter, "A: the document really changed" );
	Check( docAfter.find( "scalar_painter" ) != std::string::npos, "A: a scalar_painter chunk landed" );
	Check( docAfter.find( "expression" ) != std::string::npos, "A: ...in the `expression` form" );
	Check( docAfter.find( "alphax " + r.painterChunk ) != std::string::npos,
	       "A MONEY: the DOCUMENT's alphax names the minted chunk (the rebind is real, read back "
	       "out of the text rather than assumed from the result struct)" );
	Check( docAfter.find( "alphay " + r.painterChunk ) != std::string::npos,
	       "A: ...and so does alphay" );
	// THE HUMAN-EDITABILITY CONTRACT: this verb's own output must obey the
	// rule the skills teach, or the worked example a model copies is wrong.
	Check( docAfter.find( "min " ) != std::string::npos && docAfter.find( "max " ) != std::string::npos &&
	       docAfter.find( "step " ) != std::string::npos && docAfter.find( "label " ) != std::string::npos,
	       "A MONEY: every emitted `param` carries min/max/step/label metadata -- the verb's own "
	       "output follows the human-editability contract it exists to teach" );
	Check( docAfter.find( "\tseed" ) != std::string::npos, "A: ...and a `seed` line for per-instance jitter" );
	// The two untouched materials are byte-identically untouched.
	Check( docAfter.find( "name mat_a\n" ) != std::string::npos &&
	       docAfter.find( "name mat_c\n" ) != std::string::npos,
	       "A: the other two materials survive" );
	Check( docAfter.find( "alphax 0.3" ) != std::string::npos &&
	       docAfter.find( "alphax 0.4" ) != std::string::npos,
	       "A: ...with their own roughness untouched -- ONE material was varied, not all three" );

	// The scene still derives (the chunk landed BEFORE its consumer) and
	// the live scalar-painter manager resolved it.
	Check( pJob->GetScene() != nullptr, "A: the rewritten document still derives" );

	// ---- A2: THE BAND, numerically --------------------------------------
	{
		const ScalarProbe p = ProbeScalarPainter( *pJob, r.painterChunk );
		Check( p.found, "A2: the minted painter resolved in the live scalar-painter manager" );
		bool okLo = false, okHi = false;
		const double lo = ParamValueInChunk( docAfter, r.painterChunk, "rough_lo", okLo );
		const double hi = ParamValueInChunk( docAfter, r.painterChunk, "rough_hi", okHi );
		Check( okLo && okHi, "A2: both band params are readable out of the emitted chunk" );
		std::printf( "    A2: band [%g, %g], observed [%g, %g], spread %g\n",
		             lo, hi, p.lo, p.hi, p.Spread() );
		Check( p.Spread() > 0.01,
		       "A2 MONEY: the minted painter is GENUINELY spatially varying (spread " +
		       std::to_string( p.Spread() ) + " over 24 distinct world points, evaluated through "
		       "IScalarPainter::GetValuesAt -- NOT a render-pixel check)" );
		Check( p.lo >= lo - 1e-9 && p.hi <= hi + 1e-9,
		       "A2 MONEY: every sample lands INSIDE the band the emitted params advertise -- the "
		       "clamp before the mix is what makes the min/max metadata true rather than "
		       "decorative (an unclamped fbm mix walks a roughness slot toward zero)" );
		Check( lo > 0.0 && hi > lo,
		       "A2: the band is well-formed (positive, non-inverted) around the authored 0.25" );
	}

	// It renders.
	{
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "A: the rewritten scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0, "A: ...and is non-black" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//! A2b: an authored roughness ABOVE 1 must keep real headroom above itself.
//! `VaryBandFor_`'s earlier `cap = roughness` collapsed `hi` to EXACTLY the
//! authored value for this regime -- zero headroom -- while every
//! model-facing description of this verb (AgentChatCodecs kToolDefs,
//! AgentMcpAdapter's tool description, this file's own AgentSession.h doc
//! comment) claimed "roughly 0.7x .. 1.4x" for every regime.  1.6 is deep
//! enough into the >1 branch that 1.4x (2.24) would also have exceeded the
//! old `cap == roughness` ceiling, so a regression back to the old formula
//! fails this the same way it fails the model-facing claim.
static void TestBandAboveOne()
{
	std::printf( "A3: an authored roughness above 1 keeps real headroom -- hi > roughness, never == it\n" );

	std::string body = Preamble();
	body += Ggx( "mat_hi", "1.6" );
	body += Obj( "o1", "mat_hi", 0 );
	const std::string tmp = TempPath( "varymat_a3.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "A3: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
	Check( r.ok && r.applied, std::string( "A3: applied -- " ) + r.message );
	Check( std::fabs( r.previousRoughness - 1.6 ) < 1e-12, "A3: it banded around the authored 1.6" );

	const std::string doc = sess->ReadDocument();
	bool okLo = false, okHi = false;
	const double lo = ParamValueInChunk( doc, r.painterChunk, "rough_lo", okLo );
	const double hi = ParamValueInChunk( doc, r.painterChunk, "rough_hi", okHi );
	Check( okLo && okHi, "A3: both band params are readable out of the emitted chunk" );
	std::printf( "    A3: authored 1.6, band [%g, %g]\n", lo, hi );

	Check( hi > r.previousRoughness,
	       "A3 MONEY: hi (" + std::to_string( hi ) + ") is STRICTLY GREATER than the authored "
	       "roughness (1.6) -- the earlier `cap = roughness` collapsed hi to exactly the authored "
	       "value here, zero headroom, contradicting the \"roughly 0.7x .. 1.4x\" every model-facing "
	       "description of this verb claims" );
	Check( lo < r.previousRoughness && lo > 0.0,
	       "A3: lo stays below the authored value and positive, unaffected by the >1 headroom fix" );
	// The fixed ceiling is 1.15x rather than 1.4x above 1 (deliberately
	// smaller -- see VaryBandFor_'s own comment) -- pin the actual number
	// rather than only the inequality, so a silent formula change elsewhere
	// (e.g. reverting to 1.4x, which would ALSO satisfy hi > roughness) is
	// still caught.
	Check( std::fabs( hi - 1.6 * 1.15 ) < 1e-9,
	       "A3 MONEY: hi is exactly 1.6 * 1.15 (" + std::to_string( 1.6 * 1.15 ) + ") -- the specific "
	       "above-1 ceiling this fix chose, not merely SOME value greater than 1.6" );
	Check( std::fabs( lo - 1.6 * 0.7 ) < 1e-9, "A3: lo is exactly 1.6 * 0.7, the unchanged floor rule" );

	// And the minted painter's live samples really do land inside that band
	// (the same clamp-before-mix property A2 pins at roughness < 1), so the
	// headroom fix did not disturb the clamp.
	{
		const ScalarProbe p = ProbeScalarPainter( *pJob, r.painterChunk );
		Check( p.found, "A3: the minted painter resolved in the live scalar-painter manager" );
		Check( p.lo >= lo - 1e-9 && p.hi <= hi + 1e-9,
		       "A3: every sample still lands inside the (now wider) band" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestSelection()
{
	std::printf( "B: selection -- explicit `material`, and the lexicographic tie-break\n" );

	// (1) Explicit override.
	{
		const std::string tmp = TempPath( "varymat_b1.RISEscene" );
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "B1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial( "mat_c" );
			Check( r.ok && r.applied, std::string( "B1: the explicit call applied -- " ) + r.message );
			Check( r.material == "mat_c",
			       "B1 MONEY: `material` OVERRIDES the auto-pick (mat_c has ONE object; the bare "
			       "call would have taken mat_b)" );
			Check( std::fabs( r.previousRoughness - 0.4 ) < 1e-12, "B1: it banded around mat_c's own 0.4" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// (2) TIE-BREAK.  Two materials, one object each: lexicographic by name
	//     decides, so re-ordering the two chunks cannot silently change the
	//     answer.  `zed_mat` is FIRST in the document precisely so document
	//     order and the lexicographic rule disagree.
	{
		std::string body = Preamble();
		body += Ggx( "zed_mat", "0.2" );
		body += Ggx( "alpha_mat", "0.2" );
		body += Obj( "oz", "zed_mat", -1 );
		body += Obj( "oa", "alpha_mat", 1 );
		const std::string tmp = TempPath( "varymat_b2.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "B2: tie fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
			Check( r.ok && r.applied, std::string( "B2: applied -- " ) + r.message );
			Check( r.material == "alpha_mat",
			       "B2 MONEY: a tie on object count breaks LEXICOGRAPHICALLY, not by document "
			       "position -- `alpha_mat` wins although `zed_mat` is declared first" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// (3) INSTANCED CHUNK COUNTS AS ONE.  `mat_b` is bound via a `source` +
	//     `count_u 5` instancing chunk (plus the source object itself, which
	//     `source` COPIES rather than moves or hides -- 88's own condition-C
	//     comment) -- TWO standard_object CHUNKS, minting FIVE more world
	//     copies through the source.  `mat_a` is bound to THREE plain
	//     objects.  Prominence here is "how much of the frame is this
	//     material", proxied by CHUNK count, not by expanded copies -- so
	//     `mat_a` (3 chunks) must beat `mat_b` (2 chunks) even though mat_b's
	//     material paints far more geometry (6 copies) once the instancing
	//     chunk expands.  A selector that counted copies instead of chunks
	//     would take `mat_b` here (6 > 3) and this case would fail.
	{
		std::string body = Preamble();
		body += Ggx( "mat_a", "0.3" );
		body += Ggx( "mat_b", "0.25" );
		body += Obj( "o1", "mat_a", -3 );
		body += Obj( "o2", "mat_a", -2 );
		body += Obj( "o3", "mat_a", -1 );
		body += "standard_object\n{\n\tname src\n\tgeometry sph\n\tmaterial mat_b\n"
		        "\tposition 0 5 0\n}\n\n";
		body += "standard_object\n{\n\tname grid\n\tsource src\n\tcount_u 5\n\tmaterial mat_b\n"
		        "\tposition expr(u*1.4-2.8) 7 0\n}\n\n";
		const std::string tmp = TempPath( "varymat_b3.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "B3: instanced fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
			Check( r.ok && r.applied, std::string( "B3: applied -- " ) + r.message );
			Check( r.material == "mat_a",
			       "B3 MONEY: the bare call takes `mat_a` (3 chunks) over `mat_b` (2 chunks, `src` + "
			       "`grid`) even though mat_b's count_u expansion paints twice as many world copies -- "
			       "prominence counts the CHUNK, not the minted copies" );

			// And selected EXPLICITLY, `boundObjects` itself pins the exact
			// number: 2 (the source chunk plus the one instancing chunk), not
			// 6 (source plus five expanded copies) and not 1 (missing the
			// still-visible source).
			std::unique_ptr<Agent::AgentSession> sess2;
			{
				Job* pJob2 = LoadScene( body, TempPath( "varymat_b3b.RISEscene" ) );
				Check( pJob2 != nullptr, "B3b: second instanced fixture derives" );
				if( pJob2 ) {
					sess2 = Agent::AgentSession::WrapJob( pJob2 );
					const Agent::AgentSession::AgentVaryMaterialResult r2 = sess2->VaryMaterial( "mat_b" );
					Check( r2.ok && r2.applied, std::string( "B3b: explicit mat_b applied -- " ) + r2.message );
					Check( r2.boundObjects == 2,
					       "B3b MONEY: `boundObjects` reports 2 -- the `src` chunk and the `grid` "
					       "instancing chunk, ONE credit each, never the 5 copies `count_u` mints and "
					       "never omitting the still-visible source" );
					sess2.reset();
					pJob2->release();
					std::remove( TempPath( "varymat_b3b.RISEscene" ).c_str() );
				}
			}

			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

static void TestDeterminism()
{
	std::printf( "C: determinism -- two runs on the same document are BYTE-IDENTICAL\n" );

	auto run = [&]( const char* tag ) -> std::string {
		const std::string tmp = TempPath( ( std::string( "varymat_c_" ) + tag + ".RISEscene" ).c_str() );
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		if( !pJob ) return std::string();
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
		Check( r.applied, std::string( "C(" ) + tag + "): applied" );
		const std::string doc = sess->ReadDocument();
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
		return doc;
	};

	// A real wall-clock gap between the two runs, so a clock-seeded jitter
	// (the failure mode this case exists to exclude) would have time to
	// produce a different number rather than passing by being too fast.
	const std::string one = run( "one" );
	std::this_thread::sleep_for( std::chrono::milliseconds( 25 ) );
	const std::string two = run( "two" );

	Check( !one.empty() && !two.empty(), "C: both runs produced a document" );
	Check( one == two,
	       "C MONEY: two runs on the SAME input document produce BYTE-IDENTICAL output -- the "
	       "field scale, contrast and seed are hashed from the material NAME, never from a clock "
	       "or a PRNG" );

	// And a DIFFERENT material name really does jitter different constants,
	// so the determinism above is not "the same constant every time".
	{
		std::string body = Preamble();
		body += Ggx( "other_mat", "0.25" );
		body += Obj( "oo", "other_mat", 0 );
		const std::string tmp = TempPath( "varymat_c_other.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "C: second-name fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
			Check( r.applied, "C: second-name run applied" );
			const std::string doc = sess->ReadDocument();
			bool okA = false, okB = false;
			const double scaleA = ParamValueInChunk( one, "mat_b_roughfield", "field_scale", okA );
			const double scaleB = ParamValueInChunk( doc, "other_mat_roughfield", "field_scale", okB );
			Check( okA && okB, "C: field_scale readable from both documents" );
			Check( scaleA != scaleB,
			       "C: a DIFFERENT material name jitters a DIFFERENT field_scale (the constants "
			       "really vary with the name, not just the chunk labels)" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

//! Every refusal: the document must come back BYTE-IDENTICAL and the
//! message must carry a RULE-SPECIFIC substring, so no refusal can be
//! satisfied by a different rule firing.
static void ExpectRefusal( const char* label, const std::string& body,
                           const std::string& expectSubstr,
                           const std::string& material = std::string() )
{
	const std::string tmp = TempPath( ( std::string( "varymat_ref_" ) + label + ".RISEscene" ).c_str() );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, std::string( "D(" ) + label + "): fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string before = sess->ReadDocument();
	const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial( material );
	Check( !r.ok && !r.applied && r.status.empty(),
	       std::string( "D(" ) + label + "): REFUSED pre-commit (ok=false, empty status)" );
	Check( r.message.find( expectSubstr ) != std::string::npos,
	       std::string( "D(" ) + label + "): the message names THIS rule (\"" + expectSubstr +
	       "\") -- got: " + r.message );
	Check( sess->ReadDocument() == before,
	       std::string( "D(" ) + label + "): the document is BYTE-IDENTICAL afterwards" );
	Check( r.painterChunk.empty() && r.reboundSlots.empty(),
	       std::string( "D(" ) + label + "): it reports no chunk and no rebind (a caller that "
	       "believed them would go looking for something that does not exist)" );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestRefusals()
{
	std::printf( "D: refusals -- each specific, each non-mutating\n" );

	// (1) NOTHING QUALIFIES: only lambertians, which have no microsurface
	//     scalar slot at all.
	{
		std::string body = Preamble();
		body += "lambertian_material\n{\n\tname flat\n\treflectance pnt_dark\n}\n\n";
		body += Obj( "o1", "flat", 0 );
		ExpectRefusal( "nothing-qualifies", body, "no material in this document has a microsurface" );
	}

	// (2) ALREADY VARYING: the only ggx's roughness is already an
	//     expression, so there is no constant to band around.
	{
		std::string body = Preamble();
		body += "scalar_painter\n{\n\tname sp_var\n\tparam f 3.0\n\texpression clamp(fbm(P*f, 3, 0.5, 2.0)+0.5, 0.05, 0.9)\n}\n\n";
		body += Ggx( "mat_v", "sp_var" );
		body += Obj( "o1", "mat_v", 0 );
		ExpectRefusal( "already-varying", body, "no material in this document has a microsurface" );
	}

	// (3) A NAMED material that does not exist at all.  The message must
	//     say so specifically -- "no chunk named" -- rather than reporting
	//     the generic nothing-qualifies reason, because the two need
	//     different corrections.
	{
		std::string body = Preamble();
		body += Ggx( "mat_a", "0.3" );
		body += Obj( "o1", "mat_a", 0 );
		ExpectRefusal( "unknown-name", body, "no chunk named", "not_a_thing" );
	}

	// (4) A NAMED chunk that EXISTS but has no readable microsurface -- a
	//     lambertian.  Distinct message from (3).
	{
		std::string body = Preamble();
		body += "lambertian_material\n{\n\tname flat\n\treflectance pnt_dark\n}\n\n";
		body += Ggx( "mat_a", "0.3" );
		body += Obj( "o1", "mat_a", 0 );
		ExpectRefusal( "wrong-kind", body, "exists but its microsurface is not a readable constant", "flat" );
	}

	// (5) A ROUGHNESS OF ZERO is a deliberate mirror-specular surface;
	//     banding it would change what the material IS.
	{
		std::string body = Preamble();
		body += Ggx( "mat_mirror", "0" );
		body += Obj( "o1", "mat_mirror", 0 );
		ExpectRefusal( "zero-roughness", body, "deliberate mirror-specular surface" );
	}
}

static void TestUndo()
{
	std::printf( "E: undo -- ONE step restores the pre-verb document EXACTLY\n" );
	const std::string tmp = TempPath( "varymat_undo.RISEscene" );
	Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
	Check( pJob != nullptr, "E: fixture derives" );
	if( !pJob ) return;

	{
		QuietController c( *pJob );
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		sess->AttachController( &c );

		const std::string before = sess->ReadDocument();
		const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
		Check( r.ok && r.applied, std::string( "E: applied through the controller -- " ) + r.message );
		const std::string after = sess->ReadDocument();
		Check( after != before, "E: the controller-attached commit really changed the document" );

		// ONE Undo(), not two: the inserted painter and the rebound slot are
		// ONE composite swap, so a single Cmd-Z must restore both.  If they
		// were two ops, one Undo would leave `alphax` pointing at a chunk
		// that no longer exists.
		c.Undo();
		const std::string restored = sess->ReadDocument();
		Check( restored == before,
		       "E MONEY: ONE Undo() restores the pre-verb document BYTE-EXACTLY -- the painter "
		       "insert and the slot rebind are one undoable unit, so undo can never strand a "
		       "material pointing at a chunk that is gone" );

		// And redo puts it back, so the step is a real history entry rather
		// than a discarded document.
		c.Redo();
		Check( sess->ReadDocument() == after, "E: Redo() reinstalls the post-verb document" );

		sess->AttachController( nullptr );
		sess.reset();
	}
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestAutonomyAndAuthority()
{
	std::printf( "F: autonomy + authority -- Read refuses, Propose refuses with its own message, "
	             "External has no staged form\n" );

	const std::string tmp = TempPath( "varymat_autonomy.RISEscene" );

	// (1) READ autonomy: the dispatcher's deny-by-default gate refuses the
	//     verb BEFORE it reaches AgentSession, exactly like every other
	//     mutating verb.
	{
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "F1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Read );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"vary_material\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "F1: response parses" );
			Check( env.has( "error" ),
			       "F1 MONEY: vary_material is REFUSED under Read autonomy -- it is not on the "
			       "read-safe allowlist, so the deny-by-default gate catches it without any "
			       "per-verb code" );
			// The dispatcher owns the session now, so the document is read
			// back through the dispatcher's own read_document rather than
			// through the (moved-from) session handle.
			const std::string readResp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"read_document\",\"params\":{}}" );
			Agent::JsonValue readEnv; std::string rerr;
			Check( Agent::JsonParse( readResp, readEnv, rerr ) &&
			       readEnv.get( "result" ).get( "document" ).asString() == before,
			       "F1: the document is BYTE-IDENTICAL after the Read-autonomy refusal" );
		}
	}

	// (2) PROPOSE autonomy: refused too, and with the Propose-SPECIFIC
	//     message shape (a truthful data.autonomy, not the generic Read
	//     fallback's hardcoded "read") -- the same treatment
	//     collapse_to_instances gets, for the same reason: a composite
	//     whole-document swap has no AgentProposalKind to stage.
	{
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "F2: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Propose );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"vary_material\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "F2: response parses" );
			Check( env.has( "error" ), "F2: refused under Propose autonomy as well" );
			const std::string msg = env.get( "error" ).get( "message" ).asString();
			Check( msg.find( "vary_material" ) != std::string::npos,
			       "F2: the refusal NAMES the verb" );
			Check( msg.find( "--agent-autonomy=propose" ) != std::string::npos &&
			       msg.find( "--agent-autonomy=commit" ) != std::string::npos,
			       "F2 MONEY: the Propose refusal is the verb's OWN message -- truthful about the "
			       "current posture and about commit being the real escape hatch, not the generic "
			       "Read-flavoured fallback" );
		}
	}

	// (3) EXTERNAL authority: refused, document byte-identical, and the
	//     message names the staged steps that DO exist -- collapse_to_
	//     instances' exact shape, deliberately not a new one.
	{
		Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
		Check( pJob != nullptr, "F3: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess =
				Agent::AgentSession::WrapJob( pJob, Agent::AgentAuthority::External );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
			Check( !r.ok && !r.applied,
			       "F3: an External-authority session cannot commit this verb" );
			Check( r.message.find( "no staged-proposal form" ) != std::string::npos,
			       "F3 MONEY: the refusal states the SAME reason collapse_to_instances gives -- ONE "
			       "composite document swap is no AgentProposalKind an Owner could approve "
			       "card-by-card -- rather than inventing a different staging shape" );
			Check( r.message.find( "insert_chunk" ) != std::string::npos &&
			       r.message.find( "propose_patch" ) != std::string::npos,
			       "F3: ...and names the two staged steps that DO exist, so the refusal is actionable" );
			Check( sess->ReadDocument() == before, "F3: the document is byte-identical" );
			// F3 reaches this refusal AFTER the candidate is fully composed --
			// the field chunk was named and the slots were rebound in the
			// CANDIDATE -- so it is the case that proves the result fields are
			// published on the COMMIT, not on the plan.  A caller that read
			// them here and believed them would go looking for a chunk that
			// was never written.
			Check( r.painterChunk.empty() && r.reboundSlots.empty(),
			       "F3 MONEY: a refusal that happens AFTER the candidate was composed still reports "
			       "no painter and no rebind -- those fields describe the document, never a "
			       "discarded plan" );
			Check( r.material == "mat_b" && r.qualifyingMaterials == 3,
			       "F3: ...while `material`/`qualifying` stay set, because those describe the "
			       "document as it stands and are true either way" );
			sess.reset();
			pJob->release();
		}
	}
	std::remove( tmp.c_str() );
}

static void TestNote()
{
	std::printf( "G: the design note -- fires exactly on the predicate, and NAMES the verb\n" );

	auto hasCode = []( const std::vector<Agent::AgentDiagnostic>& d, const char* code ) -> const Agent::AgentDiagnostic* {
		for( const Agent::AgentDiagnostic& e : d ) if( e.code == code ) return &e;
		return nullptr;
	};
	const char* const kCode = "DESIGN_CONSTANT_MICROSURFACE";

	// (1) THREE qualifying, ZERO varying -> FIRES.
	{
		const std::string doc = SceneThreeMaterials();
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( doc );
		const Agent::AgentDiagnostic* d = hasCode( diags, kCode );
		Check( d != nullptr, "G1: three constant-microsurface materials + zero varying bindings FIRES" );
		if( d ) {
			Check( d->severity == Agent::AgentDiagnostic::Severity::Info,
			       "G1: it is an Info-severity ADVISORY, not a correctness problem" );
			Check( d->message.find( "vary_material" ) != std::string::npos,
			       "G1 MONEY: the clause NAMES THE VERB -- advice asking for the hand rewrite is "
			       "measured dead (0/24), so the note's whole job is to state a call" );
			Check( d->message.find( "NO ARGUMENTS" ) != std::string::npos,
			       "G1: ...and states the zero-argument form, the lowest-friction one" );
			Check( d->message.find( "mat_b" ) != std::string::npos,
			       "G1 MONEY: it names the SAME material a bare call takes -- note and verb read one "
			       "shared predicate, so the note cannot advertise a call that edits something else" );
			Check( d->message.find( "REFUSES" ) != std::string::npos,
			       "G1: ...and is honest about the refusal, so trying it is knowably free" );
			Check( d->message.find( "ignore and do not churn" ) != std::string::npos,
			       "G1: ...and carries its own anti-churn escape" );

			// THE VERBATIM-COPY INVARIANT, by construction (one shared
			// formatter, two carriers).
			const std::string note = Agent::AgentSession::ComputeDesignNote( doc );
			Check( note.find( d->message ) != std::string::npos,
			       "G1 MONEY: the diagnostic message appears BYTE-IDENTICALLY inside the "
			       "render-result note -- one shared formatter, two carriers, so they cannot drift" );
		}
	}

	// (2) TWO qualifying -> SILENT.  The gate is three.
	{
		std::string body = Preamble();
		body += Ggx( "m1", "0.3" );
		body += Ggx( "m2", "0.2" );
		body += Obj( "o1", "m1", -1 );
		body += Obj( "o2", "m2", 1 );
		Check( hasCode( Agent::AgentSession::ValidateText( body ), kCode ) == nullptr,
		       "G2 MONEY: TWO qualifying materials does NOT fire -- the gate is three, and a note "
		       "that fired on every small scene would be noise" );
	}

	// (3) THREE qualifying flat materials (one object each) plus ONE
	//     already-varying microsurface binding (also one object) ->
	//     materials-realism item 1 (2026-08-24): this does NOT fully
	//     disarm the note anymore.  No material here is a HERO (every one
	//     binds exactly one object), so coverage falls back to the plain
	//     fraction: 1 of 4 varying (25%) is below kCoverageFraction (50%),
	//     so the note correctly KEEPS FIRING -- three flat materials are
	//     still an unfixed deficit.  This is the exact measured bug item 1
	//     closes: the OLD binary disarm ("does ANY binding vary anywhere")
	//     let one incidental fix silence a note about three others.
	{
		std::string body = Preamble();
		body += "scalar_painter\n{\n\tname sp_var\n\tparam f 3.0\n\texpression clamp(fbm(P*f, 3, 0.5, 2.0)+0.5, 0.05, 0.9)\n}\n\n";
		body += Ggx( "m1", "0.3" );
		body += Ggx( "m2", "0.2" );
		body += Ggx( "m3", "0.4" );
		body += Ggx( "m4", "sp_var" );
		body += Obj( "o1", "m1", -2 );
		body += Obj( "o2", "m2", -1 );
		body += Obj( "o3", "m3", 1 );
		body += Obj( "o4", "m4", 2 );
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( body );
		const Agent::AgentDiagnostic* d = hasCode( diags, kCode );
		Check( d != nullptr,
		       "G3 MONEY (materials-realism item 1): three flat materials + one already-varying "
		       "one-object material does NOT disarm the note -- coverage 1/4 (25%, no hero material "
		       "exists) is below the 50% fraction gate, so it correctly keeps firing" );
		if( d ) {
			Check( d->message.find( "1 of 4" ) != std::string::npos,
			       "G3: ...reporting the true coverage count (1 of 4 vary)" );
		}
		// ...and the VERB still works on that document (unaffected by item
		// 1 -- VaryMaterial's own gate has always been per-material, not
		// coverage), because a scene that textured one material may still
		// be shipping three flat ones.
		{
			const std::string tmp = TempPath( "varymat_g3.RISEscene" );
			Job* pJob = LoadScene( body, tmp );
			Check( pJob != nullptr, "G3: disarmed-note fixture derives" );
			if( pJob ) {
				std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
				const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
				Check( r.ok && r.applied,
				       "G3 MONEY: the VERB does NOT inherit the note's disarm -- it still varies one "
				       "of the three flat materials, because a scene that textured its floor may "
				       "still be shipping plastic props" );
				sess.reset();
				pJob->release();
				std::remove( tmp.c_str() );
			}
		}
	}
}

//! An UNEQUAL scalar_painter{values} triple on a PRIMARY microsurface slot
//! -- a per-channel dispersive binding authored on purpose
//! (MicrosurfaceParseUniformNumber_'s own doc) -- disqualifies its material
//! via the OPAQUE path: the three components disagree, so it is not
//! MicrosurfaceBinding_::Constant, and a `values` triple is not one of the
//! four forms the scalar_painter descriptor documents as spatially varying,
//! so it is not MicrosurfaceBinding_::Varying either.  It must therefore
//! NOT increment the census (`varyingMicrosurfaceBindings`) that disarms
//! condition D wholesale -- an Opaque slot on an otherwise-unrelated fourth
//! material must not silence the note about the three OTHER materials that
//! genuinely qualify.
static void TestOpaqueTripleDisqualifies()
{
	std::printf( "D6/G4a: an UNEQUAL scalar_painter{values} triple on a primary slot disqualifies via "
	             "the OPAQUE path (neither Constant nor Varying), and does not disarm the note\n" );

	auto hasCode = []( const std::vector<Agent::AgentDiagnostic>& d, const char* code ) -> const Agent::AgentDiagnostic* {
		for( const Agent::AgentDiagnostic& e : d ) if( e.code == code ) return &e;
		return nullptr;
	};
	const char* const kCode = "DESIGN_CONSTANT_MICROSURFACE";

	std::string body = Preamble();
	body += Ggx( "mat_a", "0.3" );
	body += Ggx( "mat_b", "0.25" );
	body += Ggx( "mat_c", "0.4" );
	body += Obj( "o1", "mat_a", -3 );
	body += Obj( "o2", "mat_b", -2 );
	body += Obj( "o3", "mat_c", -1 );
	// The fourth material: alphax bound to an UNEQUAL per-channel triple.
	// alphay is left unspelled (descriptor default, itself a Constant) so
	// the ONLY disqualifying slot is the Opaque one.
	body += "scalar_painter\n{\n\tname sp_triple\n\tvalues 0.2 0.3 0.4\n}\n\n";
	body += "ggx_material\n{\n\tname mat_bad\n\trd pnt_dark\n\trs pnt_spec\n"
	        "\talphax sp_triple\n\tior 1.5\n\textinction 0.0\n}\n\n";
	body += Obj( "obad", "mat_bad", 5 );

	// (1) Named explicitly: refused via the SAME "not a readable constant"
	//     message a wrong-kind material gets, not "no chunk named" (it DOES
	//     exist) and not silently treated as qualifying.
	ExpectRefusal( "opaque-triple", body, "exists but its microsurface is not a readable constant", "mat_bad" );

	// (2) THE CENSUS: condition D still FIRES on this document (three real
	//     qualifying materials, mat_bad excluded) -- if the Opaque slot had
	//     been miscounted as Varying, `varyingMicrosurfaceBindings` would be
	//     nonzero and the note's disarm clause would wrongly silence it.
	const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( body );
	const Agent::AgentDiagnostic* d = hasCode( diags, kCode );
	Check( d != nullptr,
	       "G4a MONEY: condition D still FIRES with the opaque-triple material present -- an Opaque "
	       "slot does not disarm the note the way a genuinely Varying one would" );

	// (3) THE BARE CALL: qualifyingMaterials is 3, never 4 -- mat_bad is
	//     excluded from the qualifying set, not silently included as a
	//     fourth candidate.
	{
		const std::string tmp = TempPath( "varymat_opaque.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "D6: opaque-triple fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
			Check( r.ok && r.applied, std::string( "D6: the bare call applied -- " ) + r.message );
			Check( r.qualifyingMaterials == 3,
			       "D6 MONEY: qualifyingMaterials is 3 -- `mat_bad` (Opaque alphax) never counts as a "
			       "fourth qualifying material" );
			Check( r.material != "mat_bad", "D6: the bare call never picks the disqualified material" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

//! Materials-realism item 1 (2026-08-24) rewrote this case: the OLD
//! assertion was "ONE vary_material call disarms the census" -- exactly
//! the measured bug item 1 exists to close (a roughness note vanishing
//! after 2 fixes with 17 materials still flat).  SceneThreeMaterials has
//! TWO hero materials (mat_a: 2 objects, mat_b: 3 objects -- both >=
//! kHeroObjectCount) plus one incidental one (mat_c: 1 object).  A bare
//! VaryMaterial() call picks the MOST-bound material (mat_b) -- fixing
//! ONE hero while the OTHER hero (mat_a) stays flat must NOT silence the
//! note under hero-weighted coverage.  A SECOND call (naming mat_a, the
//! remaining flat hero) is what actually clears it -- which is exactly
//! the coverage note's own "or `all true`" guidance (materials-realism
//! item 2) pointing at this same fix.
static void TestPostVaryDisarmsCensus()
{
	std::printf( "G4b: after vary_material runs, re-running the census on the MUTATED document -- "
	             "coverage-aware, so ONE hero fixed while another stays flat KEEPS firing\n" );

	auto hasCode = []( const std::vector<Agent::AgentDiagnostic>& d, const char* code ) -> const Agent::AgentDiagnostic* {
		for( const Agent::AgentDiagnostic& e : d ) if( e.code == code ) return &e;
		return nullptr;
	};
	const char* const kCode = "DESIGN_CONSTANT_MICROSURFACE";

	const std::string before = SceneThreeMaterials();
	Check( hasCode( Agent::AgentSession::ValidateText( before ), kCode ) != nullptr,
	       "G4b: the PRE-verb document fires condition D (three qualifying, zero varying) -- the "
	       "baseline this case's MONEY assertion needs to be meaningful" );

	const std::string tmp = TempPath( "varymat_g4b.RISEscene" );
	Job* pJob = LoadScene( before, tmp );
	Check( pJob != nullptr, "G4b: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
	Check( r.ok && r.applied, std::string( "G4b: vary_material applied -- " ) + r.message );
	Check( r.material == "mat_b", "G4b: the bare call picked mat_b -- the most-bound (3 objects) hero" );
	const std::string afterOne = sess->ReadDocument();

	Check( hasCode( Agent::AgentSession::ValidateText( afterOne ), kCode ) != nullptr,
	       "G4b MONEY (materials-realism item 1): fixing ONE hero (mat_b) does NOT silence the "
	       "census -- mat_a (2 objects, also a hero) is still flat, and hero-weighted coverage "
	       "requires EVERY hero to vary. This is the exact 'one fix, still-flat materials remain' "
	       "bug the binary disarm used to hide." );

	// The SECOND call -- naming the remaining flat hero directly -- is
	// what the coverage note's own text now points a model at.
	const Agent::AgentSession::AgentVaryMaterialResult r2 = sess->VaryMaterial( "mat_a" );
	Check( r2.ok && r2.applied, std::string( "G4b: second vary_material(mat_a) applied -- " ) + r2.message );
	const std::string after = sess->ReadDocument();

	Check( hasCode( Agent::AgentSession::ValidateText( after ), kCode ) == nullptr,
	       "G4b MONEY: once BOTH heroes (mat_a, mat_b) vary, the census falls silent even though "
	       "mat_c (1 object, not a hero) is still a bare number -- hero-weighted coverage does not "
	       "veto on an incidental prop.  (Review-round P2-1: this ALSO clears the 50% fraction -- "
	       "2 of 3 vary -- which is now a SECOND, independently-checked requirement alongside "
	       "'every hero varies'; see TestOneHeroManyFlatPropsFires below for the case where the "
	       "hero rule alone is NOT enough.)" );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//! Review-round P2-1 firing pin: ONE hero material varies, but coverage
//! is STILL below the 50% fraction because many incidental one-off props
//! stay flat.  This is the EXACT bug the "every hero varies is
//! sufficient on its own" rule re-opened -- one varying hero + fifteen
//! flat one-off props used to go silent, structurally identical to the
//! measured underwater-session miss (one vary_material call silencing a
//! note that should still describe sixteen other flat materials).
static void TestOneHeroManyFlatPropsFires()
{
	std::printf( "G4c (P2-1): one varying HERO + many flat one-off props -- STILL fires\n" );

	auto hasCode = []( const std::vector<Agent::AgentDiagnostic>& d, const char* code ) -> const Agent::AgentDiagnostic* {
		for( const Agent::AgentDiagnostic& e : d ) if( e.code == code ) return &e;
		return nullptr;
	};
	const char* const kCode = "DESIGN_CONSTANT_MICROSURFACE";

	std::string body = Preamble();
	body += "scalar_painter\n{\n\tname sp_hero\n\texpression\tu\n}\n\n";
	body += Ggx( "hero_mat", "sp_hero" );
	body += Obj( "hero_o1", "hero_mat", -3 );
	body += Obj( "hero_o2", "hero_mat", -2 );
	body += Obj( "hero_o3", "hero_mat", -1 );
	for( int i = 0; i < 15; ++i ) {
		const std::string nm = "prop" + std::to_string( i );
		body += Ggx( nm, "0.3" );
		body += Obj( "obj_" + nm, nm, static_cast<double>( i ) );
	}

	const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( body );
	const Agent::AgentDiagnostic* d = hasCode( diags, kCode );
	Check( d != nullptr,
	       "G4c MONEY (P2-1): a varying HERO (3 objects) with 15 flat one-off props (1 of 16 = "
	       "6.25%, below the 50% fraction) still FIRES -- the hero rule alone is necessary, not "
	       "sufficient" );
	if( d ) Check( d->message.find( "1 of 16" ) != std::string::npos,
	               "G4c: ...reporting the true coverage count (1 of 16 vary)" );
}

//----------------------------------------------------------------------
// I: pbr_metallic_roughness_material -- 88 S6 (2026-08-20).  The live
// census log caught this: `roughness` resolves through the COLOUR painter
// manager (`Job::AddPBRMetallicRoughnessMaterial` calls
// `pPntManager->GetItem()` on it, then bridges the composed IPainter graph
// back to the material's scalar alpha slots via `PainterToScalarAdapter`),
// unlike every other qualifying kind's primary roughness slot, which lives
// in the SCALAR painter manager.  Before the fix, this verb always minted a
// `scalar_painter` -- a name invisible to `pPntManager` -- so
// `Job::AddPBRMetallicRoughnessMaterial` fell through to `atof()` on a
// non-numeric name and refused ("`roughness` must be a finite scalar or a
// painter name"), and the whole candidate document failed to derive.
//----------------------------------------------------------------------
static ScalarProbe ProbeColourPainterAsScalar( Job& j, const std::string& name )
{
	ScalarProbe out;
	IPainterManager* mgr = j.GetPainters();
	IPainter* p = mgr ? mgr->GetItem( name.c_str() ) : nullptr;
	if( !p ) return out;
	out.found = true;
	for( int i = 0; i < 24; ++i ) {
		RayIntersectionGeometric ri( Ray(), nullRasterizerState );
		ri.bHit = true;
		ri.ptCoord = Point2( ( i % 7 ) / 7.0, ( ( i * 3 ) % 5 ) / 5.0 );
		ri.ptIntersection = Point3( i * 0.41 - 2.0, i * 0.73 - 1.3, i * 1.17 + 0.5 );
		const double v = p->GetColor( ri )[0];
		out.lo = std::min( out.lo, v );
		out.hi = std::max( out.hi, v );
	}
	return out;
}

static void TestPbrColourPipe()
{
	std::printf( "I: pbr_metallic_roughness_material -- roughness resolves through the COLOUR "
	             "painter manager, so this verb must mint an expression_painter, never a "
	             "scalar_painter\n" );

	std::string body = Preamble();
	body += Pbr( "pbr_mat", "0.35" );
	body += Obj( "o1", "pbr_mat", 0 );
	const std::string tmp = TempPath( "varymat_i.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "I: pbr fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();

	const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
	Check( r.ok && r.applied,
	       std::string( "I MONEY: the no-argument call APPLIED on a pbr-only scene (the live census "
	       "log's derive-refusal is fixed) -- " ) + r.message );
	Check( r.status == "applied", "I: status is \"applied\"" );
	Check( r.material == "pbr_mat", "I: it took the sole qualifying pbr material" );
	Check( r.materialKind == "pbr_metallic_roughness_material", "I: kind reported correctly" );
	Check( r.reboundSlots.size() == 1 && r.reboundSlots[0] == "roughness",
	       "I: only the primary `roughness` slot was rebound (metallic is left alone)" );
	Check( !r.painterChunk.empty(), "I: it names the painter chunk it minted" );

	const std::string docAfter = sess->ReadDocument();
	Check( docBefore != docAfter, "I: the document really changed" );
	Check( docAfter.find( "expression_painter" ) != std::string::npos,
	       "I MONEY: an expression_painter chunk landed -- NOT a scalar_painter, which pbr's "
	       "roughness slot cannot see" );
	Check( docAfter.find( "expr\t\t\tmix(" ) != std::string::npos,
	       "I: ...using the `expr` field (expression_painter's final-value keyword, distinct from "
	       "scalar_painter's `expression`) -- so it actually parses" );
	Check( docAfter.find( "scalar_painter" ) == std::string::npos,
	       "I: no scalar_painter chunk landed anywhere in this pbr-only fixture" );
	Check( docAfter.find( "roughness " + r.painterChunk ) != std::string::npos,
	       "I MONEY: the DOCUMENT's roughness slot names the minted chunk, read back out of the "
	       "text rather than assumed from the result struct" );
	// The human-editability contract still holds on the colour-pipe form.
	Check( docAfter.find( "min " ) != std::string::npos && docAfter.find( "max " ) != std::string::npos &&
	       docAfter.find( "step " ) != std::string::npos && docAfter.find( "label " ) != std::string::npos,
	       "I: every emitted `param` still carries min/max/step/label metadata" );

	// THE ROOT-CAUSE REGRESSION, through the REAL parser path (not just CST
	// text manipulation): before the fix, AddPBRMetallicRoughnessMaterial
	// rejected the rebound `roughness` before the painter-existence check
	// ever ran, and the whole candidate document failed to derive.
	Check( pJob->GetScene() != nullptr,
	       "I MONEY: the rewritten document DERIVES through the real parser path -- "
	       "Job::AddPBRMetallicRoughnessMaterial actually resolved the minted chunk" );

	// The minted chunk lives in the COLOUR painter manager (GetPainters()),
	// not the scalar one, and is genuinely spatially varying there, inside
	// the advertised band -- the same three properties case A pins for the
	// native scalar_painter form.
	{
		const ScalarProbe p = ProbeColourPainterAsScalar( *pJob, r.painterChunk );
		Check( p.found, "I: the minted painter resolved in the live COLOUR painter manager" );
		bool okLo = false, okHi = false;
		const double lo = ParamValueInChunk( docAfter, r.painterChunk, "rough_lo", okLo );
		const double hi = ParamValueInChunk( docAfter, r.painterChunk, "rough_hi", okHi );
		Check( okLo && okHi, "I: both band params are readable out of the emitted chunk" );
		std::printf( "    I: band [%g, %g], observed [%g, %g], spread %g\n",
		             lo, hi, p.lo, p.hi, p.Spread() );
		Check( p.Spread() > 0.01,
		       "I MONEY: the minted painter is GENUINELY spatially varying (spread " +
		       std::to_string( p.Spread() ) + " over 24 distinct world points, evaluated through "
		       "IPainter::GetColor -- the SAME accessor PainterToScalarAdapter reads, so no JH "
		       "spectral uplift reaches it: that adapter calls ONLY GetColor, never GetColorNM)" );
		Check( p.lo >= lo - 1e-9 && p.hi <= hi + 1e-9,
		       "I MONEY: every sample lands INSIDE the band the emitted params advertise" );
		Check( lo > 0.0 && hi > lo,
		       "I: the band is well-formed (positive, non-inverted) around the authored 0.35" );
	}

	// It renders, with the roughness genuinely varying across the sphere.
	{
		Agent::AgentRenderParams rp;
		rp.width = 32; rp.height = 32; rp.samples = 4;
		const Agent::AgentRenderResult rr = sess->Render( rp );
		Check( rr.ok, "I: the rewritten pbr scene renders" );
		Check( rr.meanR + rr.meanG + rr.meanB > 0.0, "I: ...and is non-black" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//! I2: DETERMINISM for the pbr colour-pipe form specifically -- the same
//! byte-identical guarantee case C pins for the scalar_painter form, so the
//! new emission branch is not exempt from it.
static void TestPbrDeterminism()
{
	std::printf( "I2: pbr colour-pipe determinism -- two runs on the same document are "
	             "BYTE-IDENTICAL\n" );

	auto run = [&]( const char* tag ) -> std::string {
		const std::string tmp = TempPath( ( std::string( "varymat_i2_" ) + tag + ".RISEscene" ).c_str() );
		std::string body = Preamble();
		body += Pbr( "pbr_mat", "0.35" );
		body += Obj( "o1", "pbr_mat", 0 );
		Job* pJob = LoadScene( body, tmp );
		if( !pJob ) return std::string();
		std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
		const Agent::AgentSession::AgentVaryMaterialResult r = sess->VaryMaterial();
		Check( r.applied, std::string( "I2(" ) + tag + "): applied" );
		const std::string doc = sess->ReadDocument();
		sess.reset();
		pJob->release();
		std::remove( tmp.c_str() );
		return doc;
	};

	const std::string one = run( "one" );
	std::this_thread::sleep_for( std::chrono::milliseconds( 25 ) );
	const std::string two = run( "two" );

	Check( !one.empty() && !two.empty(), "I2: both runs produced a document" );
	Check( one == two,
	       "I2 MONEY: two runs on the SAME input document produce BYTE-IDENTICAL output on the "
	       "colour-pipe emission branch too" );
}

static void TestWireSurface()
{
	std::printf( "H: wire surface -- RPC dispatch, chat-codec table, MCP advertised AND routable\n" );

	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "vary_material" ) != std::string::npos,
		       "H: the verb is declared in the shared kToolDefs table (so every provider codec "
		       "carries it -- one table, four formatters)" );
	}

	const std::string tmp = TempPath( "varymat_rpc.RISEscene" );
	Job* pJob = LoadScene( SceneThreeMaterials(), tmp );
	Check( pJob != nullptr, "H: fixture derives" );
	if( !pJob ) return;

	// MCP: ADVERTISED and ROUTABLE.  The 1ed4e7c3 lesson is that the adapter
	// keeps two independent lists (BuildToolsList and IsKnownToolName) and a
	// verb can land in one but not the other -- advertised, and answering
	// -32601 to every call.  AgentMcpAdapterTest's structural sweep covers
	// every tool generically; this pins THIS verb by name so a reader
	// grepping vary_material finds a test rather than only a loop.
	{
		std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob );
		Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit );

		Agent::JsonValue listEnv; std::string lerr;
		Check( Agent::JsonParse( mcp.HandleLine(
		           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\",\"params\":{}}" ),
		       listEnv, lerr ), "H: tools/list parses" );
		bool advertised = false;
		const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
		for( std::size_t i = 0; i < tools.size(); ++i )
			if( tools.at( i ).get( "name" ).asString() == "vary_material" ) advertised = true;
		Check( advertised, "H MONEY: tools/list ADVERTISES vary_material" );

		Agent::JsonValue callEnv; std::string cerr;
		Check( Agent::JsonParse( mcp.HandleLine(
		           "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
		           "\"params\":{\"name\":\"vary_material\",\"arguments\":{}}}" ),
		       callEnv, cerr ), "H: tools/call parses" );
		const bool disowned = callEnv.has( "error" ) &&
		                      callEnv.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
		Check( !disowned,
		       "H MONEY: tools/call ROUTES vary_material (not -32601) -- the two-list-drift bug "
		       "1ed4e7c3 fixed for build_element/place_element cannot recur for this verb" );
	}

	// JSON-RPC dispatch, on a FRESH job (the MCP block above owned its own
	// session and may have mutated the document).
	{
		const std::string tmp2 = TempPath( "varymat_rpc2.RISEscene" );
		Job* pJob2 = LoadScene( SceneThreeMaterials(), tmp2 );
		Check( pJob2 != nullptr, "H: rpc fixture derives" );
		if( pJob2 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob2 );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"vary_material\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H: the response parses" );
			const Agent::JsonValue& result = env.get( "result" );
			Check( result.get( "applied" ).asBool(), "H: the RPC form applied the rewrite" );
			Check( result.get( "material" ).asString() == "mat_b", "H: ...and echoes the material" );
			Check( result.get( "slots" ).isArray() && result.get( "slots" ).size() == 2,
			       "H: ...and the slots it rebound" );
			Check( !result.get( "painter" ).asString().empty(), "H: ...and the painter it minted" );
			pJob2->release();
			std::remove( tmp2.c_str() );
		}
	}

	pJob->release();
	std::remove( tmp.c_str() );

	//----------------------------------------------------------------
	// Review-round P2-4: end-to-end `all:true` wire coverage -- the
	// coverage whose ABSENCE let P2-2 (the batch refusal losing its
	// reason on the wire) ship in fd899428.  Mutual-exclusivity
	// rejection, JSON field names, the MCP adapter, and (with P2-2) the
	// status field on a stale-head call.
	//----------------------------------------------------------------
	{
		const std::string tmp3 = TempPath( "varymat_all_rpc.RISEscene" );
		Job* pJob3 = LoadScene( SceneThreeMaterials(), tmp3 );
		Check( pJob3 != nullptr, "H-all: fixture derives" );
		if( pJob3 ) {
			const RISE::Cst::CstHeadVersion preVersion = pJob3->GetCstHeadVersion();
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob3 );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );

			// Mutual exclusivity: all:true + material together -> a
			// malformed-params JSON-RPC ERROR, not a silently-prioritized
			// pick of one over the other.
			{
				const std::string resp = disp.HandleLine(
					"{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"vary_material\","
					"\"params\":{\"all\":true,\"material\":\"mat_a\"}}" );
				Agent::JsonValue env; std::string perr;
				Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H-all: mutual-exclusivity response parses" );
				Check( env.has( "error" ),
				       "H-all MONEY: all:true + material together is a JSON-RPC ERROR (mutually "
				       "exclusive), not a silent pick" );
			}

			// The all:true round trip itself -- JSON field names.
			{
				const std::string resp = disp.HandleLine(
					"{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"vary_material\",\"params\":{\"all\":true}}" );
				Agent::JsonValue env; std::string perr;
				Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H-all: response parses" );
				const Agent::JsonValue& result = env.get( "result" );
				Check( result.get( "ok" ).asBool(), "H-all MONEY: ok=true (at least one applied)" );
				Check( result.get( "status" ).asString().empty(),
				       "H-all: status is EMPTY on a normal (non-conflict/non-rejected) outcome" );
				Check( static_cast<long long>( result.get( "qualifying" ).asNumber() ) == 3,
				       "H-all MONEY: qualifying == 3 (the true flagged count)" );
				Check( static_cast<long long>( result.get( "applied" ).asNumber() ) == 3,
				       "H-all MONEY: applied == 3 (all three materials, one call)" );
				Check( static_cast<long long>( result.get( "refused" ).asNumber() ) == 0,
				       "H-all: refused == 0" );
				Check( static_cast<long long>( result.get( "remaining" ).asNumber() ) == 0,
				       "H-all: remaining == 0 (3 < the cap of 24)" );
				Check( result.get( "perMaterial" ).isArray() && result.get( "perMaterial" ).size() == 3,
				       "H-all MONEY: perMaterial carries one entry per applied material" );
				const Agent::JsonValue& entry0 = result.get( "perMaterial" ).at( 0 );
				Check( entry0.has( "applied" ) && entry0.has( "material" ) && entry0.has( "materialKind" ) &&
				       entry0.has( "painter" ),
				       "H-all: each perMaterial entry carries applied/material/materialKind/painter" );
			}

			// P2-2's own money assertion: a STALE baseHeadVersion on the
			// all:true form sets status=="conflict" -- reachable by the
			// wire's generic status interception -- rather than silently
			// reporting "0 applied, 0 refused" with the reason buried.
			{
				char line[256];
				std::snprintf( line, sizeof( line ),
					"{\"jsonrpc\":\"2.0\",\"id\":22,\"method\":\"vary_material\",\"params\":"
					"{\"all\":true,\"baseHeadVersion\":{\"uuid\":%llu,\"revision\":%llu}}}",
					static_cast<unsigned long long>( preVersion.uuid ),
					static_cast<unsigned long long>( preVersion.revision + 100 ) );
				const std::string resp = disp.HandleLine( line );
				Agent::JsonValue env; std::string perr;
				Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H-all: stale-head response parses" );
				const Agent::JsonValue& result = env.get( "result" );
				Check( result.get( "status" ).asString() == "conflict",
				       "H-all MONEY (P2-2): a stale baseHeadVersion on all:true sets "
				       "status==\"conflict\" -- the wire's generic conflict interception can now "
				       "catch a batch refusal" );
				Check( !result.get( "message" ).asString().empty(),
				       "H-all: ...and the reason is still in `message`" );
				Check( result.get( "perMaterial" ).isArray() && result.get( "perMaterial" ).size() == 0,
				       "H-all: ...with an EMPTY perMaterial (nothing was attempted)" );
			}
		}
	}

	// MCP adapter: all:true is ADVERTISED in the schema and ROUTABLE.
	{
		const std::string tmp4 = TempPath( "varymat_all_mcp.RISEscene" );
		Job* pJob4 = LoadScene( SceneThreeMaterials(), tmp4 );
		Check( pJob4 != nullptr, "H-all MCP: fixture derives" );
		if( pJob4 ) {
			std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob4 );
			Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit );

			Agent::JsonValue listEnv; std::string lerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":23,\"method\":\"tools/list\",\"params\":{}}" ),
			       listEnv, lerr ), "H-all MCP: tools/list parses" );
			bool sawAllProp = false;
			const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				if( tools.at( i ).get( "name" ).asString() != "vary_material" ) continue;
				const Agent::JsonValue& props =
					tools.at( i ).get( "inputSchema" ).get( "properties" );
				sawAllProp = props.has( "all" );
			}
			Check( sawAllProp, "H-all MCP MONEY: the tool schema ADVERTISES the `all` property" );

			Agent::JsonValue callEnv; std::string cerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":24,\"method\":\"tools/call\","
			           "\"params\":{\"name\":\"vary_material\",\"arguments\":{\"all\":true}}}" ),
			       callEnv, cerr ), "H-all MCP: tools/call parses" );
			const bool disowned = callEnv.has( "error" ) &&
			                      callEnv.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
			Check( !disowned, "H-all MCP MONEY: tools/call ROUTES vary_material{all:true} (not -32601)" );
		}
	}
}

//! Materials-realism item 2 (2026-08-24): vary_material {all:true} applies
//! the SAME per-material idiom to EVERY currently-flagged constant-
//! microsurface material in ONE call -- the coverage-per-call fix
//! (measured motivation: coverage-per-call observed at 1, against
//! 17-20 flagged materials per underwater-session document).
static void TestVaryMaterialAllBatch()
{
	std::printf( "I1: vary_material {all:true} -- batch applies to EVERY flagged material in one call\n" );

	auto hasCode = []( const std::vector<Agent::AgentDiagnostic>& d, const char* code ) -> const Agent::AgentDiagnostic* {
		for( const Agent::AgentDiagnostic& e : d ) if( e.code == code ) return &e;
		return nullptr;
	};

	// FIVE flat ggx materials, one object each -- no hero, so ONLY a batch
	// (or five separate calls) can clear coverage; the design note itself
	// would report "0 of 5 vary".
	{
		std::string body = Preamble();
		for( int i = 0; i < 5; ++i ) {
			const std::string nm = "matb" + std::to_string( i );
			body += Ggx( nm, "0.3" );
			body += Obj( "objb" + std::to_string( i ), nm, static_cast<double>( i ) - 2.0 );
		}
		const std::string tmp = TempPath( "varymat_all.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "I1: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialBatchResult br = sess->VaryMaterialAll();
			Check( br.ok, "I1: batch call succeeded (ok=true)" );
			Check( br.qualifyingMaterials == 5, "I1: qualifyingMaterials reports the true flagged count (5)" );
			Check( br.appliedCount == 5, "I1 MONEY: all 5 flagged materials applied in ONE call" );
			Check( br.refusedCount == 0, "I1: none refused" );
			Check( br.remainingCount == 0, "I1: nothing left beyond the cap (5 < 24)" );
			Check( br.perMaterial.size() == 5, "I1: per-material summary carries one entry per applied material" );
			bool allApplied = true;
			for( const Agent::AgentSession::AgentVaryMaterialResult& r : br.perMaterial )
				if( !r.applied ) allApplied = false;
			Check( allApplied, "I1: every per-material entry itself reports applied=true" );

			// ...and re-running the design-note census on the batch-mutated
			// document confirms it end to end: condition D is now silent.
			const std::vector<Agent::AgentDiagnostic> after =
				Agent::AgentSession::ValidateText( sess->ReadDocument() );
			Check( hasCode( after, "DESIGN_CONSTANT_MICROSURFACE" ) == nullptr,
			       "I1 MONEY: re-running the census on the batch-mutated document -- condition D is "
			       "silent (5 of 5 now vary)" );

			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// CAP: 26 flat materials -- the batch call attempts only 24 (the cap)
	// and reports 2 remaining, "call again".
	{
		std::string body = Preamble();
		for( int i = 0; i < 26; ++i ) {
			const std::string nm = "matc" + std::to_string( i );
			body += Ggx( nm, "0.3" );
			body += Obj( "objc" + std::to_string( i ), nm, static_cast<double>( i ) - 13.0 );
		}
		const std::string tmp = TempPath( "varymat_all_cap.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "I1 CAP: 26-material fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialBatchResult br = sess->VaryMaterialAll();
			Check( br.qualifyingMaterials == 26, "I1 CAP: qualifyingMaterials reports the true total (26)" );
			Check( br.appliedCount == 24, "I1 CAP MONEY: only the cap (24) is applied in one call" );
			Check( br.perMaterial.size() == 24, "I1 CAP: the per-material summary itself is bounded at 24" );
			Check( br.remainingCount == 2, "I1 CAP MONEY: remainingCount names the 2 left beyond the cap" );
			Check( br.message.find( "call again" ) != std::string::npos,
			       "I1 CAP: the message tells the caller to call again for the rest" );

			// A SECOND batch call on the now-mutated document clears the
			// remaining two.
			const Agent::AgentSession::AgentVaryMaterialBatchResult br2 = sess->VaryMaterialAll();
			Check( br2.qualifyingMaterials == 2, "I1 CAP: the second call sees only the 2 still-flat materials" );
			Check( br2.appliedCount == 2 && br2.remainingCount == 0,
			       "I1 CAP MONEY: the second call clears the rest -- 'call again' was honest" );

			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// RED-PROVE ONE ASSERTION (item 2): a fixture with ZERO qualifying
	// materials must REFUSE (ok=false), not silently report success -- if
	// the batch loop's empty-input guard were missing, `ok = appliedCount
	// > 0` would still correctly read false, but `qualifyingMaterials`
	// would misreport; this pins the refusal message itself fires and
	// names why.
	{
		std::string body = Preamble();
		body += "lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_dark\n}\n\n";
		body += Obj( "o1", "mat_diffuse", 0 );
		const std::string tmp = TempPath( "varymat_all_none.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "I1 RED-PROVE fixture: derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialBatchResult br = sess->VaryMaterialAll();
			Check( !br.ok, "I1 RED-PROVE: zero qualifying materials (lambertian has no roughness slot) "
			       "refuses (ok=false), not a false success" );
			Check( br.appliedCount == 0 && br.qualifyingMaterials == 0,
			       "I1 RED-PROVE: applied/qualifying both report zero, honestly" );
			Check( !br.message.empty(), "I1 RED-PROVE: the refusal states a reason" );
			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	// Review-round P3-c: TWO flagged materials sharing ONE constant
	// scalar_painter (both `alphax`/`alphay` point at the SAME
	// `shared_rough { value 0.3 }` chunk by name -- still Constant, per
	// ClassifyMicrosurfaceBinding_'s `value` form, so BOTH qualify) --
	// pin no cross-contamination: each gets its OWN independently-named
	// field chunk, rebound only on ITS OWN alphax/alphay, and the shared
	// source chunk itself is left untouched (neither material rewrites
	// it -- VaryMaterial always MINTS a new field, never edits the
	// chunk a slot currently points at).
	{
		std::string body = Preamble();
		body += "scalar_painter\n{\n\tname shared_rough\n\tvalue 0.3\n}\n\n";
		body += "ggx_material\n{\n\tname mat_x\n\trd pnt_dark\n\trs pnt_spec\n"
		        "\talphax shared_rough\n\talphay shared_rough\n\tior 1.5\n\textinction 0.0\n}\n\n";
		body += "ggx_material\n{\n\tname mat_y\n\trd pnt_dark\n\trs pnt_spec\n"
		        "\talphax shared_rough\n\talphay shared_rough\n\tior 1.5\n\textinction 0.0\n}\n\n";
		body += Obj( "ox", "mat_x", -1 );
		body += Obj( "oy", "mat_y", 1 );
		const std::string tmp = TempPath( "varymat_all_shared.RISEscene" );
		Job* pJob = LoadScene( body, tmp );
		Check( pJob != nullptr, "P3-c fixture: derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentVaryMaterialBatchResult br = sess->VaryMaterialAll();
			Check( br.ok && br.appliedCount == 2 && br.qualifyingMaterials == 2,
			       "P3-c: both materials sharing the constant painter qualify, and both applied" );

			std::string matX, matY, painterX, painterY;
			for( const Agent::AgentSession::AgentVaryMaterialResult& r : br.perMaterial ) {
				if( r.material == "mat_x" ) { matX = r.material; painterX = r.painterChunk; }
				if( r.material == "mat_y" ) { matY = r.material; painterY = r.painterChunk; }
			}
			Check( !painterX.empty() && !painterY.empty(),
			       "P3-c: both minted their own field chunk" );
			Check( painterX != painterY,
			       "P3-c MONEY: the two minted field chunks are DIFFERENTLY NAMED -- no collision" );

			const std::string after = sess->ReadDocument();
			// Each material's OWN alphax/alphay now names ITS OWN field --
			// cross-contamination would show up as mat_x pointing at
			// mat_y's field (or vice versa), or either slot still naming
			// the ORIGINAL shared_rough chunk.
			const std::size_t xBlock = after.find( "name mat_x" );
			const std::size_t yBlock = after.find( "name mat_y" );
			Check( xBlock != std::string::npos && yBlock != std::string::npos,
			       "P3-c: both material chunks are still present in the mutated document" );
			if( xBlock != std::string::npos && yBlock != std::string::npos ) {
				const std::size_t xEnd = after.find( '}', xBlock );
				const std::size_t yEnd = after.find( '}', yBlock );
				const std::string xText = after.substr( xBlock, xEnd - xBlock );
				const std::string yText = after.substr( yBlock, yEnd - yBlock );
				Check( xText.find( painterX ) != std::string::npos && xText.find( painterY ) == std::string::npos,
				       "P3-c MONEY: mat_x's block names ONLY its own field, never mat_y's" );
				Check( yText.find( painterY ) != std::string::npos && yText.find( painterX ) == std::string::npos,
				       "P3-c MONEY: mat_y's block names ONLY its own field, never mat_x's" );
				Check( xText.find( "shared_rough" ) == std::string::npos &&
				       yText.find( "shared_rough" ) == std::string::npos,
				       "P3-c: neither material still points at the original shared_rough chunk" );
			}
			// The ORIGINAL shared chunk is untouched (still `value 0.3`) --
			// VaryMaterial rebinds the SLOT, it never edits the chunk the
			// slot used to point at.
			const std::size_t sharedBlock = after.find( "name shared_rough" );
			Check( sharedBlock != std::string::npos, "P3-c: the original shared_rough chunk is still present" );
			if( sharedBlock != std::string::npos ) {
				const std::size_t sharedEnd = after.find( '}', sharedBlock );
				Check( after.substr( sharedBlock, sharedEnd - sharedBlock ).find( "value 0.3" ) != std::string::npos,
				       "P3-c MONEY: the original shared_rough chunk is BYTE-UNTOUCHED (still `value 0.3`)" );
			}

			sess.reset();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

int Run()
{
	std::printf( "AgentVaryMaterialTest -- 88 S5: vary_material\n" );
	TestQualifySelectRewrite();
	TestBandAboveOne();
	TestSelection();
	TestDeterminism();
	TestRefusals();
	TestUndo();
	TestAutonomyAndAuthority();
	TestNote();
	TestOpaqueTripleDisqualifies();
	TestPostVaryDisarmsCensus();
	TestOneHeroManyFlatPropsFires();
	TestPbrColourPipe();
	TestPbrDeterminism();
	TestWireSurface();
	TestVaryMaterialAllBatch();
	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

} // namespace Suite_AgentVaryMaterialTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "AgentAddFuzzTest") == 0) {
		++ran;
		std::printf("\n--- [AgentAddFuzzTest] ---\n");
		const int rc = Suite_AgentAddFuzzTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentAddFuzzTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentAddWearTest") == 0) {
		++ran;
		std::printf("\n--- [AgentAddWearTest] ---\n");
		const int rc = Suite_AgentAddWearTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentAddWearTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentAddWetnessTest") == 0) {
		++ran;
		std::printf("\n--- [AgentAddWetnessTest] ---\n");
		const int rc = Suite_AgentAddWetnessTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentAddWetnessTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentMakeFabricTest") == 0) {
		++ran;
		std::printf("\n--- [AgentMakeFabricTest] ---\n");
		const int rc = Suite_AgentMakeFabricTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentMakeFabricTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentVaryMaterialTest") == 0) {
		++ran;
		std::printf("\n--- [AgentVaryMaterialTest] ---\n");
		const int rc = Suite_AgentVaryMaterialTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentVaryMaterialTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== AgentMaterialVerbsSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
