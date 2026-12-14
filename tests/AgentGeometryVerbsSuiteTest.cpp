//////////////////////////////////////////////////////////////////////
//
//  AgentGeometryVerbsSuiteTest.cpp
//  Consolidated agent geometry/scaffold verb tests (collapse_instances, element_root, fix_blend_scale, quadruped_scaffold).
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
#include <vector>
#include "../src/Library/Job.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/IObject.h"
#include "../src/Library/Interfaces/IObjectPriv.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IEnumCallback.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentChatCodecs.h"
#include "../src/Library/Agent/Json.h"
#include "TestTempDir.h"
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include <cctype>
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentDiagnostic.h"
#include <map>
#include <sstream>
#include "../src/Library/Interfaces/IGeometryManager.h"
#include "../src/Library/Geometry/SDFGeometry.h"

// ============================================================================
//  Sub-suite: AgentCollapseInstancesTest (from AgentCollapseInstancesTest.cpp)
// ============================================================================
namespace Suite_AgentCollapseInstancesTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentCollapseInstancesTest.cpp - 88 step 2 (2026-08-19):
//    collapse_to_instances, the VERB half of design-note condition C.
//
//  THE CORRECTNESS BAR IS "NO-OP ON THE RENDERED SCENE", and this file
//  measures exactly that, numerically.  Every positive case derives the
//  document BEFORE the collapse, records the world transform of EVERY
//  object in the live scene, runs the verb, re-derives, records them
//  again, and asserts the two MULTISETS match to floating-point
//  tolerance.  Multisets, not sequences: the copies are renamed to
//  `<chunk>[i,j]` entries by construction, so name-keyed comparison would
//  measure the renaming rather than the geometry -- while a multiset of
//  world matrices catches the two failure modes that actually matter,
//  an array that sits one step off and an array that dropped its last
//  copy.  A test that only checked "a chunk with count_u appeared" would
//  catch neither.
//
//  Cases:
//    A  LINE.  Six copies on one geometry at an even spacing collapse to
//       ONE instancing chunk (`count_u 5`), the world-transform multiset
//       is unchanged, the object COUNT is unchanged, and the emitted
//       expression is the short decimal (`2.6`, not 2.6000000000000005).
//    A2 The OFF-BY-ONE, isolated: the derived entry names are exactly
//       [0,0]..[4,0] -- five, not six and not four -- and the source is
//       still there under its own name.
//    B  GRID.  Two rows of three collapse to TWO chunks (row-zero
//       remainder + every later row), because `source` COPIES and the
//       kept copy already occupies cell (0,0).  Same multiset proof.
//    C  NEGATIVE / DEGENERATE steps: a run marching in -X with a constant
//       Y and Z still fits, and the constant components emit as bare
//       literals rather than `+ i*0`.
//    D  REFUSALS, each with the document BYTE-IDENTICAL afterwards:
//       an irregular arrangement, a run with a per-copy `orientation`, a
//       run carrying a `matrix`, a member named by another chunk (a
//       `parent` link), a run below the size floor, and a colliding
//       `name`.
//    E  The note names the verb (the coupling that makes the verb worth
//       more than the note alone) and still carries its anti-churn
//       escape, at BOTH carriers, byte-identically.
//    F  Wire surface: the verb dispatches through AgentRpcDispatcher and
//       is declared in the shared chat-codec tool table.
//
//  RED-PROOF (documented, not automated): breaking the fit -- e.g.
//  emitting `i` where the row chunk emits `(i+1)`, or fitting against
//  member 0 instead of member 1 -- makes case A's multiset assertion
//  FAIL, because every minted copy lands one step short and the topmost
//  original position has no partner.  See the arc log for the counts.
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
	if( !dir.empty() && dir.back() != '/' ) dir += '/';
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
// The world-transform census -- the observable this whole file is built
// on.  ONE entry per object the derive registered, carrying the composed
// world matrix.  Read through IObjectPriv::GetFinalTransformMatrix, the
// same accessor SceneGraphParentTest's composition oracles use, so this
// measures what the renderer will actually see rather than what the
// document says.
//----------------------------------------------------------------------
struct ObjectPose
{
	std::string name;
	Scalar      m[16];
};

class NameCollector : public IEnumCallback<const char*>
{
public:
	std::vector<std::string> names;
	bool operator()( const char* const& n ) override { if( n ) names.push_back( n ); return true; }
};

static std::vector<ObjectPose> CensusPoses( Job& j )
{
	std::vector<ObjectPose> out;
	const IScene* s = j.GetScene();
	if( !s ) return out;
	const IObjectManager* om = s->GetObjects();
	if( !om ) return out;
	NameCollector c;
	om->EnumerateItemNames( c );
	for( const std::string& n : c.names ) {
		IObjectPriv* o = om->GetItem( n.c_str() );
		if( !o ) continue;
		ObjectPose p;
		p.name = n;
		const Matrix4 w = o->GetFinalTransformMatrix();
		const Scalar* src = &w._00;
		for( int i = 0; i < 16; ++i ) p.m[i] = src[i];
		out.push_back( p );
	}
	return out;
}

static bool PoseClose( const ObjectPose& a, const ObjectPose& b, double eps )
{
	for( int i = 0; i < 16; ++i ) {
		const double d = std::fabs( static_cast<double>( a.m[i] ) - static_cast<double>( b.m[i] ) );
		const double tol = eps * std::max( 1.0, std::fabs( static_cast<double>( b.m[i] ) ) );
		if( d > tol ) return false;
	}
	return true;
}

//! THE PROOF.  Greedy multiset match: every BEFORE pose must find an
//! unused AFTER pose within tolerance, and vice versa by construction
//! (equal sizes plus a total matching).  `worst` receives the largest
//! per-element deviation actually seen, so a pass reports HOW exact it
//! was rather than merely that it passed -- a bar the numbers have to
//! clear out loud, not silently.
static bool PoseMultisetsMatch( const std::vector<ObjectPose>& before,
                                const std::vector<ObjectPose>& after,
                                double eps, double& worst, std::string& why )
{
	worst = 0.0;
	if( before.size() != after.size() ) {
		why = "object COUNT changed: " + std::to_string( before.size() ) +
			" -> " + std::to_string( after.size() );
		return false;
	}
	std::vector<bool> used( after.size(), false );
	for( const ObjectPose& b : before ) {
		std::size_t at = after.size();
		for( std::size_t k = 0; k < after.size(); ++k ) {
			if( used[k] ) continue;
			if( PoseClose( b, after[k], eps ) ) { at = k; break; }
		}
		if( at == after.size() ) {
			why = "no surviving object carries `" + b.name + "`'s world transform (origin " +
				std::to_string( static_cast<double>( b.m[12] ) ) + " " +
				std::to_string( static_cast<double>( b.m[13] ) ) + " " +
				std::to_string( static_cast<double>( b.m[14] ) ) + ")";
			return false;
		}
		used[at] = true;
		for( int i = 0; i < 16; ++i )
			worst = std::max( worst, std::fabs( static_cast<double>( b.m[i] ) - static_cast<double>( after[at].m[i] ) ) );
	}
	return true;
}

//----------------------------------------------------------------------
// Fixtures.  Every one derives on its own -- shader, rasterizer, film,
// camera, painter, material, geometry -- so a failure is never "the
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
		"uniformcolor_painter\n{\n\tname pnt\n\tcolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\n\tname mat\n\treflectance pnt\n}\n\n"
		"lambertian_material\n{\n\tname mat2\n\treflectance pnt\n}\n\n"
		"sphere_geometry\n{\n\tname bottle\n\tradius 0.2\n}\n\n";
}

static std::string Bottle( const std::string& name, const std::string& pos,
                           const std::string& extra = std::string() )
{
	return "standard_object\n{\n\tname " + name + "\n\tgeometry bottle\n\tmaterial mat\n"
	       "\tposition " + pos + "\n" + extra + "}\n\n";
}

//! Six bottles at x = 0.6 + 2.6*k.  The spacing is deliberately a value
//! whose double difference is NOT the decimal an author wrote
//! (3.2 - 0.6 == 2.6000000000000005), so the emitted step is only `2.6`
//! if the fit really does search over the decimal text.
static std::string SceneLine()
{
	std::string s = Preamble();
	const char* const xs[] = { "0.6", "3.2", "5.8", "8.4", "11", "13.6" };
	for( int k = 0; k < 6; ++k )
		s += Bottle( std::string( "b" ) + std::to_string( k ), std::string( xs[k] ) + " 1.5 -2" );
	return s;
}

//! A 3 x 3 grid in document order (i fastest): x in (0.6, 3.2, 5.8),
//! z in (-2, -4.9, -7.8).  THREE rows, not two, deliberately: with two
//! rows the later-rows chunk has countV-1 == 1 and emits no `count_v` at
//! all (the descriptor default), so a two-row fixture could not tell a
//! correct row progression from one that ignored `j`.
static std::string SceneGrid()
{
	std::string s = Preamble();
	const char* const xs[] = { "0.6", "3.2", "5.8" };
	const char* const zs[] = { "-2", "-4.9", "-7.8" };
	int k = 0;
	for( int j = 0; j < 3; ++j )
		for( int i = 0; i < 3; ++i, ++k )
			s += Bottle( std::string( "g" ) + std::to_string( k ),
			             std::string( xs[i] ) + " 1.5 " + zs[j] );
	return s;
}

//----------------------------------------------------------------------

static void TestLineCollapse()
{
	std::printf( "A: LINE -- six copies -> one `source` + `count_u 5`, world transforms unchanged\n" );
	const std::string tmp = TempPath( "collapse_line.RISEscene" );
	Job* pJob = LoadScene( SceneLine(), tmp );
	Check( pJob != nullptr, "A: line fixture derives" );
	if( !pJob ) return;

	const std::vector<ObjectPose> before = CensusPoses( *pJob );
	Check( before.size() == 6, "A: six objects before the collapse" );

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();

	const Agent::AgentSession::AgentCollapseResult r = sess->CollapseToInstances();
	Check( r.ok && r.applied, std::string( "A: the no-argument call APPLIED -- " ) + r.message );
	Check( r.status == "applied", "A: status is \"applied\"" );
	Check( r.sourceObject == "b0", "A: the FIRST copy in document order is the one kept as `source`" );
	Check( r.geometry == "bottle", "A: the result names the shared geometry" );
	Check( r.collapsedCount == 6, "A: it reports collapsing all SIX copies" );
	Check( r.countU == 6 && r.countV == 1, "A: fitted as a LINE of six (countV == 1), not a grid" );
	Check( r.instanceChunks.size() == 1, "A: a line takes exactly ONE instancing chunk" );
	Check( r.removedObjects.size() == 5, "A: five copies were replaced (the source stayed)" );

	const std::string docAfter = sess->ReadDocument();
	Check( docAfter.find( "source b0" ) != std::string::npos, "A: the new chunk sources `b0`" );
	Check( docAfter.find( "count_u 5" ) != std::string::npos,
	       "A: count_u is FIVE, not six -- `source` copies, so the still-visible source is the sixth" );
	Check( docAfter.find( "count_v" ) == std::string::npos, "A: a line emits no count_v" );
	// The MONEY assertion on the emitted text: the step is the decimal an
	// author would write, which is only possible if the fit searched the
	// rendered TEXT.  3.2 - 0.6 is 2.6000000000000005 in double.
	Check( docAfter.find( "(i+1)*2.6" ) != std::string::npos,
	       "A: the step emits as the SHORT decimal `2.6` (the raw double difference is "
	       "2.6000000000000005) -- the fit searches the text it will write" );
	Check( docAfter.find( "2.6000000000000005" ) == std::string::npos,
	       "A: ...and the unrounded difference never reaches the document" );
	Check( docAfter.find( "0.6 + (i+1)" ) != std::string::npos,
	       "A: the base is the SOURCE's own position and the index term is `(i+1)` -- the "
	       "off-by-one is written out, not hidden in a shifted base" );
	// The N-1 replaced copies are gone as chunks.
	for( int k = 1; k < 6; ++k ) {
		const std::string nm = "name b" + std::to_string( k ) + "\n";
		Check( docAfter.find( nm ) == std::string::npos,
		       "A: `b" + std::to_string( k ) + "` is no longer an authored chunk" );
	}
	Check( docAfter.find( "name b0\n" ) != std::string::npos, "A: `b0` survives as the source chunk" );
	Check( docBefore != docAfter, "A: the document really changed" );

	// ---- THE PROOF -------------------------------------------------------
	const std::vector<ObjectPose> after = CensusPoses( *pJob );
	double worst = 0.0;
	std::string why;
	const bool ok = PoseMultisetsMatch( before, after, 1e-9, worst, why );
	Check( ok, "A MONEY: the world-transform MULTISET is identical after the collapse -- " + why );
	std::printf( "    A: %d objects before / %d after, worst per-element deviation %.3g\n",
	             static_cast<int>( before.size() ), static_cast<int>( after.size() ), worst );

	// A2 -- the off-by-one in isolation, on the DERIVED entry names.
	{
		const IObjectManager* om = pJob->GetScene() ? pJob->GetScene()->GetObjects() : nullptr;
		Check( om && om->GetItem( "b0" ) != nullptr, "A2: the source renders under its own name" );
		int seen = 0;
		for( int i = 0; i < 8; ++i ) {
			const std::string nm = "b0_array[" + std::to_string( i ) + ",0]";
			if( om && om->GetItem( nm.c_str() ) ) ++seen;
		}
		Check( seen == 5,
		       "A2 MONEY: exactly FIVE minted entries [0,0]..[4,0] -- one fewer would have dropped "
		       "the last copy, one more would have doubled the source" );
	}

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestGridCollapse()
{
	std::printf( "B: GRID -- 3x3 copies -> two chunks (row-zero remainder + later rows)\n" );
	const std::string tmp = TempPath( "collapse_grid.RISEscene" );
	Job* pJob = LoadScene( SceneGrid(), tmp );
	Check( pJob != nullptr, "B: grid fixture derives" );
	if( !pJob ) return;

	const std::vector<ObjectPose> before = CensusPoses( *pJob );
	Check( before.size() == 9, "B: nine objects before the collapse" );

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentCollapseResult r = sess->CollapseToInstances();
	Check( r.ok && r.applied, std::string( "B: applied -- " ) + r.message );
	Check( r.countU == 3 && r.countV == 3, "B: fitted as a 3 x 3 grid" );
	Check( r.instanceChunks.size() == 2,
	       "B: a grid takes TWO instancing chunks -- `source` COPIES, so the kept copy already "
	       "occupies cell (0,0) and a countU x countV grid plus a visible source would be one "
	       "object too many" );
	Check( r.collapsedCount == 9 && r.removedObjects.size() == 8, "B: eight copies replaced" );

	const std::string docAfter = sess->ReadDocument();
	Check( docAfter.find( "count_u 2" ) != std::string::npos,
	       "B: the row-zero remainder is count_u 2 (three wide, minus the kept cell)" );
	Check( docAfter.find( "count_u 3" ) != std::string::npos &&
	       docAfter.find( "count_v 2" ) != std::string::npos,
	       "B: the later rows are a full-width 3 x (3-1) block" );
	Check( docAfter.find( "(j+1)*" ) != std::string::npos,
	       "B: the second chunk's row index is `(j+1)` -- row zero is already accounted for" );

	const std::vector<ObjectPose> after = CensusPoses( *pJob );
	double worst = 0.0;
	std::string why;
	const bool ok = PoseMultisetsMatch( before, after, 1e-9, worst, why );
	Check( ok, "B MONEY: the world-transform MULTISET is identical after the grid collapse -- " + why );
	std::printf( "    B: %d objects before / %d after, worst per-element deviation %.3g\n",
	             static_cast<int>( before.size() ), static_cast<int>( after.size() ), worst );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestNegativeAndConstantComponents()
{
	std::printf( "C: negative step + constant components\n" );
	std::string body = Preamble();
	// Marching in -X, with a per-copy `scale` that is CONSTANT across the run
	// (so it must be restated on the instancing chunk -- `scale` is not
	// inherited through `source`) and a constant Y/Z.
	const char* const xs[] = { "-1", "-2.5", "-4", "-5.5", "-7" };
	for( int k = 0; k < 5; ++k )
		body += Bottle( std::string( "n" ) + std::to_string( k ),
		                std::string( xs[k] ) + " 0.75 0", "\tscale 1.5 1.5 1.5\n" );

	const std::string tmp = TempPath( "collapse_neg.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "C: negative-step fixture derives" );
	if( !pJob ) return;

	const std::vector<ObjectPose> before = CensusPoses( *pJob );
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const Agent::AgentSession::AgentCollapseResult r = sess->CollapseToInstances();
	Check( r.ok && r.applied, std::string( "C: applied -- " ) + r.message );

	const std::string docAfter = sess->ReadDocument();
	Check( docAfter.find( "- (i+1)*1.5" ) != std::string::npos,
	       "C: a NEGATIVE step flips the joining sign rather than emitting `+ (i+1)*-1.5`" );
	Check( docAfter.find( "*0" ) == std::string::npos,
	       "C: a ZERO step drops its whole term rather than emitting `+ (i+1)*0`" );
	Check( docAfter.find( "position expr(" ) != std::string::npos &&
	       docAfter.find( ") 0.75 0\n" ) != std::string::npos,
	       "C: the constant Y and Z components emit as BARE LITERALS, not degenerate exprs" );
	Check( docAfter.find( "scale 1.5 1.5 1.5" ) != std::string::npos,
	       "C: the run's constant `scale` is RESTATED on the instancing chunk -- it is not "
	       "inherited through `source`, so omitting it would silently shrink every copy" );

	const std::vector<ObjectPose> after = CensusPoses( *pJob );
	double worst = 0.0;
	std::string why;
	Check( PoseMultisetsMatch( before, after, 1e-9, worst, why ),
	       "C MONEY: world-transform multiset identical (scale carried through) -- " + why );
	std::printf( "    C: worst per-element deviation %.3g\n", worst );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

//! Run `body` through the verb and assert it REFUSED with the document
//! byte-identical.  `needle` must appear in the refusal so the test pins
//! WHICH rule fired, not merely that something did -- a fixture rejected
//! by a different rule than the one under test is a green test guarding
//! nothing.
static void ExpectRefusal( const char* label, const std::string& body,
                           const std::string& needle, const std::string& target = std::string(),
                           const std::string& name = std::string() )
{
	const std::string tmp = TempPath( "collapse_refuse.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, std::string( "D/" ) + label + ": fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	const std::string docBefore = sess->ReadDocument();
	const RISE::Cst::CstHeadVersion vBefore = sess->HeadVersion();

	const Agent::AgentSession::AgentCollapseResult r = sess->CollapseToInstances( target, name );
	Check( !r.applied, std::string( "D/" ) + label + ": REFUSED (nothing applied)" );
	Check( r.message.find( needle ) != std::string::npos,
	       std::string( "D/" ) + label + ": refused for the RIGHT reason (message contains \"" +
	       needle + "\"), got: " + r.message );
	Check( sess->ReadDocument() == docBefore,
	       std::string( "D/" ) + label + ": the document is BYTE-IDENTICAL after the refusal" );
	Check( sess->HeadVersion() == vBefore,
	       std::string( "D/" ) + label + ": the head version did not move" );

	sess.reset();
	pJob->release();
	std::remove( tmp.c_str() );
}

static void TestRefusals()
{
	std::printf( "D: refusals -- each specific, each non-mutating\n" );

	// (1) IRREGULAR: five copies whose spacing is not constant.  The middle
	//     one is nudged, so no line fits; five is prime, so no grid does
	//     either.  THE headline refusal -- an array that looked right and sat
	//     one step off is the failure this verb exists to avoid.
	{
		std::string body = Preamble();
		const char* const xs[] = { "0", "1", "2", "3.4", "4" };
		for( int k = 0; k < 5; ++k )
			body += Bottle( std::string( "i" ) + std::to_string( k ), std::string( xs[k] ) + " 1 0" );
		ExpectRefusal( "irregular", body, "not on a regular arrangement" );
	}

	// (2) PER-COPY ORIENTATION.  Fittable positions, but each copy is turned
	//     differently -- and one instancing chunk states `orientation` once
	//     for every copy it mints.
	{
		std::string body = Preamble();
		for( int k = 0; k < 5; ++k )
			body += Bottle( std::string( "o" ) + std::to_string( k ),
			                std::to_string( k ) + " 1 0",
			                "\torientation 0 " + std::to_string( k * 15 ) + " 0\n" );
		ExpectRefusal( "orientation", body, "differ in `orientation`" );
	}

	// (3) A `matrix` ANYWHERE in the run.  A matrix overrides
	//     position/orientation/quaternion/scale, so the differing positions
	//     are not what places these copies and a fitted expr would be
	//     decorative.
	{
		std::string body = Preamble();
		for( int k = 0; k < 5; ++k )
			body += Bottle( std::string( "m" ) + std::to_string( k ), std::to_string( k ) + " 1 0",
			                "\tmatrix 1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1\n" );
		ExpectRefusal( "matrix", body, "carries a `matrix`" );
	}

	// (4) A MEMBER IS NAMED BY ANOTHER CHUNK.  Here the kept copy has a
	//     child: `source` clones a whole SUBTREE, so every minted copy would
	//     arrive with a clone of that child attached -- which is precisely NOT
	//     a no-op, and is invisible in the chunk text.
	{
		std::string body = Preamble();
		for( int k = 0; k < 5; ++k )
			body += Bottle( std::string( "p" ) + std::to_string( k ), std::to_string( k ) + " 1 0" );
		body += "standard_object\n{\n\tname tag\n\tparent p0\n\tgeometry bottle\n\tmaterial mat2\n"
		        "\tposition 0 0.5 0\n}\n\n";
		ExpectRefusal( "referenced", body, "other chunks NAME copies in this run" );
	}

	// (5) BELOW THE FLOOR.  Two copies is not a run worth collapsing.
	{
		std::string body = Preamble();
		body += Bottle( "t0", "0 1 0" );
		body += Bottle( "t1", "1 1 0" );
		ExpectRefusal( "too-small", body, "no run of hand-authored copies to collapse" );
	}

	// (6) An EXPLICIT `name` that is already taken.
	{
		std::string body = Preamble();
		for( int k = 0; k < 5; ++k )
			body += Bottle( std::string( "c" ) + std::to_string( k ), std::to_string( k ) + " 1 0" );
		ExpectRefusal( "name-collision", body, "already exists", std::string(), "mat2" );
	}

	// (7) An explicit `target` that is not a copy at all.
	{
		std::string body = Preamble();
		for( int k = 0; k < 5; ++k )
			body += Bottle( std::string( "q" ) + std::to_string( k ), std::to_string( k ) + " 1 0" );
		ExpectRefusal( "bad-target", body, "is not a geometry-bearing", "no_such_object" );
	}
}

static void TestNoteNamesTheVerb()
{
	// Regression note (2026-08-24): 46504bc5 retuned condition C's note
	// gate (kRepeatedCopyGate) from 5 to 10 and updated
	// AgentReadValidateTest.cpp's fixtures to match, but missed this
	// file's own separate fixture -- it stayed at 6 copies, which the
	// retuned gate (>= 10) silently no longer fires on.  Bisected
	// precisely (e2515d1c, 46504bc5's parent: 92/0; 46504bc5 itself:
	// 85/1, this one test) -- the regression predates fd899428/651ab688
	// and a2204592/1a8c17cf by multiple commits; none of those touched
	// kRepeatedCopyGate or this file.  Bumped to 10, the exact gate --
	// AgentReadValidateTest.cpp already pins the 9-silent/10-fires
	// boundary itself, so this file only needs enough copies to
	// reliably exercise the verb-naming clause content below.
	std::printf( "E: the design note NAMES the verb, and keeps its escape\n" );
	std::string body = Preamble();
	for( int k = 0; k < 10; ++k )
		body += Bottle( std::string( "b" ) + std::to_string( k ), std::to_string( k ) + " 1 0" );

	const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( body );
	const Agent::AgentDiagnostic* d = nullptr;
	for( const Agent::AgentDiagnostic& e : diags )
		if( e.code == "DESIGN_HAND_REPEATED_COPIES" ) { d = &e; break; }
	Check( d != nullptr, "E: condition C still fires on ten hand-authored copies" );
	if( !d ) return;

	Check( d->message.find( "`collapse_to_instances` writes it for you" ) != std::string::npos,
	       "E MONEY: the clause NAMES the verb -- the coupling that makes the verb worth more "
	       "than the note alone (step 1's advice was delivered five times and adopted zero times)" );
	Check( d->message.find( "call it with no arguments" ) != std::string::npos,
	       "E: ...and states the zero-argument call, the lowest-friction form" );
	Check( d->message.find( "REFUSES -- changing nothing" ) != std::string::npos,
	       "E: ...and is honest about the refusal, so trying it is knowably free" );
	Check( d->message.find( "count_u 9" ) != std::string::npos &&
	       d->message.find( "are 10, not 9" ) != std::string::npos,
	       "E: ...while still teaching the off-by-one (unchanged from step 1)" );
	Check( d->message.find( "this is fine -- ignore and do not churn" ) != std::string::npos,
	       "E: ...and the ANTI-CHURN escape survives (load-bearing for conditions A and B)" );

	const std::string note = Agent::AgentSession::ComputeDesignNote( body );
	Check( note.find( d->message ) != std::string::npos,
	       "E: the verbatim-copy invariant holds -- the diagnostic message appears BYTE-IDENTICALLY "
	       "inside the render-result note (one shared formatter, two carriers)" );
}

static void TestWireSurface()
{
	std::printf( "F: wire surface -- RPC dispatch + shared chat-codec tool table\n" );
	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "collapse_to_instances" ) != std::string::npos,
		       "F: the verb is declared in the shared kToolDefs table (so every provider codec "
		       "carries it -- one table, four formatters)" );
	}

	std::string body = Preamble();
	for( int k = 0; k < 6; ++k )
		body += Bottle( std::string( "b" ) + std::to_string( k ),
		                std::to_string( k ) + " 1 0" );
	const std::string tmp = TempPath( "collapse_rpc.RISEscene" );
	Job* pJob = LoadScene( body, tmp );
	Check( pJob != nullptr, "F: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	Agent::AgentRpcDispatcher disp( std::move( sess ) );
	const std::string resp = disp.HandleLine(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"collapse_to_instances\",\"params\":{}}" );
	Agent::JsonValue env;
	std::string perr;
	Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "F: the response parses" );
	const Agent::JsonValue& result = env.get( "result" );
	Check( result.get( "applied" ).asBool(), "F: the RPC form applied the collapse" );
	Check( result.get( "source" ).asString() == "b0", "F: the result echoes the kept source" );
	Check( static_cast<int>( result.get( "collapsed" ).asNumber() ) == 6, "F: ...and the run size" );
	Check( result.get( "instanceChunks" ).isArray() && result.get( "instanceChunks" ).size() == 1,
	       "F: ...and names the chunk it minted" );

	pJob->release();
	std::remove( tmp.c_str() );
}

int Run()
{
	std::printf( "AgentCollapseInstancesTest -- 88 step 2: collapse_to_instances\n" );
	TestLineCollapse();
	TestGridCollapse();
	TestNegativeAndConstantComponents();
	TestRefusals();
	TestNoteNamesTheVerb();
	TestWireSurface();
	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

} // namespace Suite_AgentCollapseInstancesTest

// ============================================================================
//  Sub-suite: AgentElementRootTest (from AgentElementRootTest.cpp)
// ============================================================================
namespace Suite_AgentElementRootTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentElementRootTest.cpp - docs/agentic-redesign/87-recursive-scene-graph.md
//    step 5, the AGENT surface: an element becomes a real node in the
//    recursive scene graph, and `place_element` becomes ONE local
//    transform on that node.
//
//  WHAT THIS FILE EXISTS TO PROVE.  Before 87 there was no parent to move,
//  so `place_element` composed the placement ARITHMETICALLY into every
//  object recorded against the element.  That forced four defects, and all
//  four were consequences of the missing node rather than of the verb:
//
//    1. Rotation was APPROXIMATE -- it added Euler triples per axis
//       (`oldRot[i] + rot[i]`), which is the right answer only when both
//       rotations are about one shared axis.  The old code knew, and said so
//       in the result message.
//    2. A `quaternion`-authored object could not be rotated AT ALL
//       (`quaternion` outranks `orientation`), so it was named and skipped.
//    3. Scale was UNIFORM-ONLY, by explicit refusal.
//    4. It was DESTRUCTIVE -- the author's own numbers were overwritten, so
//       re-placing compounded the error.
//
//  Case B is the numeric proof for 1: it composes one element by hand from
//  first principles (scale, then Euler rotation, then translation; child
//  first, then parent) and asserts the ENGINE's world matrix matches to
//  1e-9, then computes what the Euler-sum formula would have produced on
//  the SAME scene and reports how far off it is.  Cases C and D retire 2
//  and 3; case E retires 4.
//
//  Cases:
//    A -- the root node is minted with the element's FIRST object, is a
//         geometry-less container, and every later object of that element
//         is parented to it -- including through an authored sub-hierarchy.
//    B -- THE NUMERIC PROOF: a rotated, non-uniformly-scaled placement over
//         a child that carries a rotation of its own composes EXACTLY,
//         where Euler addition does not.
//    C -- a `quaternion` child and a `matrix` child are CARRIED, not skipped.
//    D -- non-uniform `scale` is admitted; a zero component is still refused.
//    E -- IDEMPOTENCE: placing twice with the same arguments is a no-op, and
//         the objects' OWN authored params are never rewritten.
//    F -- a `csg_object` in an element: its operands are detached from the
//         root (the engine refuses a parented operand) and the COMPOSITE is
//         parented instead, so the composite is carried -- which the pre-87
//         verb never moved at all.
//    G -- the refusal that replaces the four that are gone: an element with
//         no root node says so, names the root it looked for, and changes
//         nothing.
//    H -- the reported bounding box excludes the container root.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int gChecks = 0;
static int gFails  = 0;

static void Check( bool cond, const std::string& what )
{
	++gChecks;
	if( !cond ) { ++gFails; std::printf( "  FAILED: %s\n", what.c_str() ); }
}

//----------------------------------------------------------------------
// Fixture scaffolding, deliberately the same shape AgentChunkCrudTest uses
// so a reader moving between the two files is not decoding two idioms.
//----------------------------------------------------------------------

static const char* const kScene =
	"RISE ASCII SCENE 7\n"
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
	"film\n{\n\twidth 24\n\theight 24\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 8\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.5 0.5 0.5\n}\n\n"
	"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
	"sphere_geometry\n{\n\tname sph\n\tradius 0.8\n}\n\n"
	"standard_object\n{\n\tname obj_sph\n\tgeometry sph\n\tmaterial mat_diffuse\n}\n";

static std::string TempPath( const char* leaf )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir() + "/";
	if( dir.empty() || dir[ dir.size() - 1 ] != '/' ) dir += '/';
	return dir + leaf;
}

static Job* LoadScene( const std::string& path )
{
	{ std::ofstream o( path.c_str(), std::ios::binary ); o << kScene; }
	Job* pJob = new Job();
	if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) ) {
		pJob->release();
		std::remove( path.c_str() );
		return nullptr;
	}
	return pJob;
}

static std::unique_ptr<Agent::AgentSession> WrapBuilding( Job* pJob )
{
	Agent::AgentSession::SetBuildPlanGateDefaultEnabled( true );
	std::unique_ptr<Agent::AgentSession> s = Agent::AgentSession::WrapJobWithSessionMode(
		pJob, Agent::AgentSession::AgentSessionMode::Building );
	Agent::AgentSession::SetBuildPlanGateDefaultEnabled( true );
	return s;
}

static std::vector<Agent::AgentSession::AgentBuildPlanEntry> OnePartPlan( const char* element )
{
	std::vector<Agent::AgentSession::AgentBuildPlanEntry> p;
	Agent::AgentSession::AgentBuildPlanEntry a;
	a.element      = element;
	a.construction.push_back( "primitive" );
	a.pieces.push_back( "piece" );
	a.outline      = "0 0; 2 0; 2 2; 0 2";
	p.push_back( a );
	return p;
}

static IObjectPriv* Obj( Job& j, const std::string& name )
{
	const IScene* s = j.GetScene();
	if( !s ) return nullptr;
	const IObjectManager* om = s->GetObjects();
	return om ? om->GetItem( name.c_str() ) : nullptr;
}

//! Does the document declare a param `pname` on the chunk named `cname`, and
//! with what value?  Reads the SESSION's document text, so this is what an
//! author (and the next derive) would see, not a live-object readback.
static std::string DocParam( Agent::AgentSession& sess, const std::string& role,
                             const std::string& cname, const std::string& pname,
                             bool* outFoundChunk = nullptr )
{
	if( outFoundChunk ) *outFoundChunk = false;
	const RISE::Cst::Document doc = RISE::Cst::ParseToCst( sess.ReadDocument() );
	const int n = RISE::Cst::DocItemCount( doc );
	for( int i = 0; i < n; ++i ) {
		const RISE::Cst::NodeRef it = RISE::Cst::DocResolveNodeId( doc, RISE::Cst::DocNodeIdAt( doc, i ) );
		if( !it || it->kind != RISE::Cst::NodeKind::Chunk ) continue;
		if( it->role != role ) continue;
		std::string thisName, want;
		bool haveWant = false;
		for( const RISE::Cst::NodeRef& kid : it->kids ) {
			if( !kid || kid->kind != RISE::Cst::NodeKind::Param ) continue;
			std::string pn, val;
			for( const RISE::Cst::NodeRef& tk : kid->kids ) {
				if( !tk || tk->kind != RISE::Cst::NodeKind::Token ) continue;
				if( tk->role == "pname" ) pn = tk->text;
				else if( tk->role == "pvalue" ) { if( !val.empty() ) val += ' '; val += tk->text; }
			}
			if( pn == "name" )  thisName = val;
			if( pn == pname ) { want = val; haveWant = true; }
		}
		if( thisName != cname ) continue;
		if( outFoundChunk ) *outFoundChunk = true;
		return haveWant ? want : std::string();
	}
	return std::string();
}

//----------------------------------------------------------------------
// The hand-composed oracle for case B.
//
// Written out from first principles rather than by calling Matrix4Ops, so
// that a change in the engine's composition cannot make the oracle agree
// with it by construction.  Two facts about the convention, both READ OFF
// the tree rather than assumed, and both independently pinned by
// SceneGraphParentTest case A:
//
//   * ROW-VECTOR.  A world matrix carries its translation in row 3
//     (`m._30/_31/_32` is where the node's local origin lands), so rows
//     0..2 are the images of the local basis vectors.
//   * `local = P * O * Stretch * S` applied in that reading order means
//     SCALE acts first, then the Euler rotation, then the translation; and
//     `world = parent.world * local` means the CHILD's local transform acts
//     before the parent's.  SceneGraphParentTest A3 is the pin: a leaf at
//     local (1,0,0) under a parent scaled 2 lands 2 units out, not 1.
//   * The Euler triple is applied X first, then Y, then Z (the composition
//     Transformable::SetOrientation builds).
//----------------------------------------------------------------------

static void RotEulerDeg( const double deg[3], const double p[3], double out[3] )
{
	const double d2r = 3.14159265358979323846 / 180.0;
	const double cx = std::cos( deg[0]*d2r ), sx = std::sin( deg[0]*d2r );
	const double cy = std::cos( deg[1]*d2r ), sy = std::sin( deg[1]*d2r );
	const double cz = std::cos( deg[2]*d2r ), sz = std::sin( deg[2]*d2r );
	double x = p[0], y = p[1], z = p[2];
	// X
	double ny = cx*y - sx*z, nz = sx*y + cx*z;   y = ny; z = nz;
	// Y
	double nx = cy*x + sy*z;  nz = -sy*x + cy*z; x = nx; z = nz;
	// Z
	nx = cz*x - sz*y;  ny = sz*x + cz*y;
	out[0] = nx; out[1] = ny; out[2] = z;
}

//! Push one local point through child-local then parent-local, by hand.
static void ComposeByHand( const double childRot[3], const double childPos[3],
                           const double rootScale[3], const double rootRot[3],
                           const double rootPos[3],
                           const double localPoint[3], bool isDirection,
                           double out[3] )
{
	// Child local: scale (none here) -> rotate -> translate.
	double q[3];
	RotEulerDeg( childRot, localPoint, q );
	if( !isDirection ) { q[0] += childPos[0]; q[1] += childPos[1]; q[2] += childPos[2]; }
	// Root local: scale -> rotate -> translate.
	const double sq[3] = { q[0]*rootScale[0], q[1]*rootScale[1], q[2]*rootScale[2] };
	RotEulerDeg( rootRot, sq, out );
	if( !isDirection ) { out[0] += rootPos[0]; out[1] += rootPos[1]; out[2] += rootPos[2]; }
}

static double MaxAbsDiff3( const double a[3], const double b[3] )
{
	double m = 0.0;
	for( int k = 0; k < 3; ++k ) {
		const double d = std::fabs( a[k] - b[k] );
		if( d > m ) m = d;
	}
	return m;
}

//======================================================================
// A -- the root node itself.
//======================================================================
static void TestRootNodeIsMinted()
{
	std::printf( "A: the element root is minted with the FIRST object and every later object is "
	             "parented to it...\n" );
	const std::string tmp = TempPath( "agent_elem_root_a.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "A fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "wizard" ) ).ok, "A the plan files" );

	const std::string root = Agent::AgentSession::ElementRootName( "wizard" );
	Check( root == "wizard_element_root", "A the root name is <prefix>element_root" );

	// A non-object chunk must NOT mint a root: a painter has no transform.
	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname wizard_pnt\n\tcolor 0.4 0.3 0.6\n}" ).applied,
		"A a painter inserts" );
	{
		bool found = false;
		DocParam( *sess, "standard_object", root, "name", &found );
		Check( !found,
		       "A MONEY ASSERTION: a painter does NOT mint the root -- the root is minted by the "
		       "first chunk that has a transform to compose, not by the first chunk of any kind" );
	}

	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname wizard_mat\n\treflectance wizard_pnt\n}" ).applied,
		"A a material inserts" );
	Check( sess->InsertChunk(
		"box_geometry\n{\n\tname wizard_body_geo\n\twidth 1\n\theight 2\n\tdepth 1\n}" ).applied,
		"A a geometry inserts" );

	Check( sess->InsertChunk(
		"standard_object\n{\n\tname wizard_body\n\tgeometry wizard_body_geo\n"
		"\tmaterial wizard_mat\n\tposition 0 1 0\n}" ).applied,
		"A the first object inserts" );
	{
		bool found = false;
		const std::string geom = DocParam( *sess, "standard_object", root, "geometry", &found );
		Check( found, "A MONEY ASSERTION: the first OBJECT minted the element's root node" );
		Check( geom.empty(),
		       "A the root is a pure CONTAINER -- no `geometry`, so it is world-invisible and "
		       "takes no surface binding" );
	}
	Check( DocParam( *sess, "standard_object", "wizard_body", "parent" ) == root,
	       "A MONEY ASSERTION: the object carries `parent <root>`, so the element is a real subtree "
	       "in the authored graph and not a session-only ledger" );

	// DOCUMENT ORDER is the load-bearing property: `parent` is
	// declare-before-use, and Object-tier chunks APPEND, so a root minted
	// after its children would be a forward reference the derive refuses.
	{
		const std::string doc = sess->ReadDocument();
		const std::size_t rootAt = doc.find( "name " + root );
		const std::size_t bodyAt = doc.find( "name wizard_body\n" );
		Check( rootAt != std::string::npos && bodyAt != std::string::npos && rootAt < bodyAt,
		       "A MONEY ASSERTION: the root is declared BEFORE its first child in the document" );
	}

	// A second object reuses the SAME root; it is not re-minted.
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname wizard_hat\n\tgeometry wizard_body_geo\n"
		"\tmaterial wizard_mat\n\tposition 0 2.2 0\n\tscale 1.4 0.3 1.4\n}" ).applied,
		"A a second object inserts" );
	Check( DocParam( *sess, "standard_object", "wizard_hat", "parent" ) == root,
	       "A the second object is parented to the same root" );
	{
		const std::string doc = sess->ReadDocument();
		std::size_t at = 0, n = 0;
		while( ( at = doc.find( "name " + root, at ) ) != std::string::npos ) { ++n; at += 1; }
		Check( n == 1, "A the root is minted ONCE, not once per object" );
	}

	// An AUTHORED parent inside the element wins, and still rides the root
	// transitively -- which is what makes real internal hierarchy possible.
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname wizard_brim\n\tgeometry wizard_body_geo\n"
		"\tmaterial wizard_mat\n\tparent wizard_hat\n\tposition 0 0.2 0\n}" ).applied,
		"A a hand-parented object inserts" );
	Check( DocParam( *sess, "standard_object", "wizard_brim", "parent" ) == "wizard_hat",
	       "A MONEY ASSERTION: an AUTHORED `parent` is never overruled -- the harness supplies a "
	       "default parent, it does not take the choice away" );

	const Agent::AgentSession::AgentPlaceElementResult pr =
		sess->PlaceElement( "wizard", "5 0 -2" );
	Check( pr.ok, "A the placement applies (" + pr.message + ")" );
	Check( pr.root == root, "A the result names the root it wrote to" );
	Check( pr.objects.size() == 3 && pr.skipped.empty(),
	       "A MONEY ASSERTION: all three objects are carried, including the one two levels down -- "
	       "the reach is established by WALKING the live parent links, not assumed" );
	Check( pr.patchResults.size() == 3,
	       "A the whole placement is THREE patches on ONE chunk, not up to three per object" );
	// The authored numbers are untouched: placement is now separable from
	// construction, which is defect 4's real cost.
	Check( DocParam( *sess, "standard_object", "wizard_body", "position" ) == "0 1 0" &&
	       DocParam( *sess, "standard_object", "wizard_hat",  "position" ) == "0 2.2 0" &&
	       DocParam( *sess, "standard_object", "wizard_hat",  "scale" )    == "1.4 0.3 1.4",
	       "A MONEY ASSERTION: NOT ONE authored parameter was rewritten by the placement" );
	{
		IObjectPriv* brim = Obj( *pJob, "wizard_brim" );
		Check( brim != nullptr, "A the deepest child resolves" );
		if( brim ) {
			const Matrix4 w = brim->GetFinalTransformMatrix();
			Check( std::fabs( w._30 - 5.0 ) < 1e-9 && std::fabs( w._32 + 2.0 ) < 1e-9,
			       "A the deepest child moved with the root" );
		}
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

//======================================================================
// B -- THE NUMERIC PROOF.
//======================================================================
static void TestExactComposition()
{
	std::printf( "B: a rotated, non-uniformly-scaled placement composes EXACTLY through the root, "
	             "where Euler addition does not...\n" );
	const std::string tmp = TempPath( "agent_elem_root_b.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "B fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "arm" ) ).ok, "B the plan files" );

	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname arm_pnt\n\tcolor 0.5 0.5 0.5\n}" ).applied, "B painter" );
	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname arm_mat\n\treflectance arm_pnt\n}" ).applied, "B material" );
	Check( sess->InsertChunk(
		"box_geometry\n{\n\tname arm_geo\n\twidth 1\n\theight 1\n\tdepth 1\n}" ).applied, "B geometry" );

	// THE CHILD CARRIES A ROTATION OF ITS OWN, about a DIFFERENT axis than
	// the placement's.  That is what separates matrix composition from Euler
	// addition: rotations about different axes do not commute, so the sum of
	// two Euler triples is not the composition of their rotations.
	const double childRot[3] = { 0.0, 0.0, 55.0 };
	const double childPos[3] = { 1.0, 2.0, 0.0 };
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname arm_link\n\tgeometry arm_geo\n\tmaterial arm_mat\n"
		"\tposition 1 2 0\n\torientation 0 0 55\n}" ).applied, "B the child inserts" );

	const double rootPos[3]   = { 5.0, -1.0, 3.0 };
	const double rootRot[3]   = { 37.0, 0.0, 0.0 };
	const double rootScale[3] = { 2.0, 1.0, 3.0 };

	const Agent::AgentSession::AgentPlaceElementResult pr =
		sess->PlaceElement( "arm", "5 -1 3", "2 1 3", "37 0 0" );
	Check( pr.ok, "B the placement applies (" + pr.message + ")" );
	Check( pr.skipped.empty(), "B nothing is skipped" );

	IObjectPriv* link = Obj( *pJob, "arm_link" );
	Check( link != nullptr, "B the child resolves" );
	if( !link ) { sess.reset(); pJob->release(); std::remove( tmp.c_str() ); return; }

	const Matrix4 w = link->GetFinalTransformMatrix();

	// -------- the ORIGIN, against the hand-composed chain --------
	{
		const double zero[3] = { 0.0, 0.0, 0.0 };
		double expect[3];
		ComposeByHand( childRot, childPos, rootScale, rootRot, rootPos, zero, false, expect );
		const double got[3] = { w._30, w._31, w._32 };
		const double err = MaxAbsDiff3( got, expect );
		std::printf( "    world origin: engine (%.12f, %.12f, %.12f)\n", got[0], got[1], got[2] );
		std::printf( "                  hand   (%.12f, %.12f, %.12f)   max|diff| = %.3e\n",
		             expect[0], expect[1], expect[2], err );
		Check( err < 1e-9,
		       "B MONEY ASSERTION: the composed world ORIGIN matches the hand-composed chain to 1e-9" );
	}

	// -------- the LINEAR part, basis vector by basis vector --------
	{
		const double basis[3][3] = { { 1,0,0 }, { 0,1,0 }, { 0,0,1 } };
		const double rows[3][3]  = { { w._00, w._01, w._02 },
		                             { w._10, w._11, w._12 },
		                             { w._20, w._21, w._22 } };
		double worst = 0.0;
		for( int b = 0; b < 3; ++b ) {
			double expect[3];
			ComposeByHand( childRot, childPos, rootScale, rootRot, rootPos, basis[b], true, expect );
			const double err = MaxAbsDiff3( rows[b], expect );
			if( err > worst ) worst = err;
			std::printf( "    e%d -> engine (%.12f, %.12f, %.12f)  hand (%.12f, %.12f, %.12f)\n",
			             b, rows[b][0], rows[b][1], rows[b][2], expect[0], expect[1], expect[2] );
		}
		std::printf( "    linear part max|diff| = %.3e\n", worst );
		Check( worst < 1e-9,
		       "B MONEY ASSERTION: every basis vector's image matches the hand-composed chain to "
		       "1e-9 -- including the SHEAR a non-uniform parent scale between two rotations "
		       "produces, which no per-object Euler/scale patch can express at all" );
	}

	// -------- what the pre-87 Euler-SUM formula would have produced --------
	//
	// The old code wrote `orientation = oldRot + rot` onto the child and
	// scaled/rotated its position.  Reproduced here on the same numbers, with
	// the scale made UNIFORM (2 2 2) so the comparison is against a placement
	// the old verb would actually have ACCEPTED -- a non-uniform scale it
	// refused outright.  The gap is the size of defect 1.
	{
		const double uniform[3] = { 2.0, 2.0, 2.0 };
		const double sumRot[3]  = { childRot[0] + rootRot[0],
		                            childRot[1] + rootRot[1],
		                            childRot[2] + rootRot[2] };
		const double ex[3] = { 1.0, 0.0, 0.0 };
		double truth[3], oldWay[3];
		ComposeByHand( childRot, childPos, uniform, rootRot, rootPos, ex, true, truth );
		RotEulerDeg( sumRot, ex, oldWay );
		oldWay[0] *= uniform[0]; oldWay[1] *= uniform[1]; oldWay[2] *= uniform[2];
		const double gap = MaxAbsDiff3( truth, oldWay );
		std::printf( "    Euler-SUM check (uniform scale 2, the case the old verb accepted):\n"
		             "      true  R_root(S*R_child(ex)) = (%.9f, %.9f, %.9f)\n"
		             "      old   S*R(childRot+rootRot)(ex) = (%.9f, %.9f, %.9f)\n"
		             "      max|diff| = %.6f\n",
		             truth[0], truth[1], truth[2], oldWay[0], oldWay[1], oldWay[2], gap );
		Check( gap > 0.1,
		       "B MONEY ASSERTION: the Euler-SUM formula the pre-87 verb used is measurably WRONG "
		       "on this scene -- so the exactness above is a real change of answer, not a "
		       "restatement of the same arithmetic in another place" );
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

//======================================================================
// C -- quaternion and matrix children are carried, not skipped.
//======================================================================
static void TestQuaternionAndMatrixChildren()
{
	std::printf( "C: a `quaternion` child and a `matrix` child are CARRIED (both were refused "
	             "before)...\n" );
	const std::string tmp = TempPath( "agent_elem_root_c.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "C fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "rig" ) ).ok, "C the plan files" );

	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname rig_pnt\n\tcolor 0.5 0.5 0.5\n}" ).applied, "C painter" );
	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname rig_mat\n\treflectance rig_pnt\n}" ).applied, "C material" );
	Check( sess->InsertChunk(
		"box_geometry\n{\n\tname rig_geo\n\twidth 1\n\theight 1\n\tdepth 1\n}" ).applied, "C geometry" );

	// A quaternion child: 90 degrees about Z, glTF xyzw.
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname rig_quat\n\tgeometry rig_geo\n\tmaterial rig_mat\n"
		"\tposition 2 0 0\n\tquaternion 0 0 0.7071067811865476 0.7071067811865476\n}" ).applied,
		"C the quaternion child inserts" );
	// A matrix child: identity linear part with a translation, so its own
	// pose is unambiguous whichever way the 16 doubles are read.
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname rig_mtx\n\tgeometry rig_geo\n\tmaterial rig_mat\n"
		"\tmatrix 1 0 0 0  0 1 0 0  0 0 1 0  0 3 0 1\n}" ).applied,
		"C the matrix child inserts" );

	Check( DocParam( *sess, "standard_object", "rig_quat", "parent" ) ==
	       Agent::AgentSession::ElementRootName( "rig" ), "C the quaternion child is parented" );
	Check( DocParam( *sess, "standard_object", "rig_mtx", "parent" ) ==
	       Agent::AgentSession::ElementRootName( "rig" ),
	       "C MONEY ASSERTION: the MATRIX child is parented too -- a `matrix` is the node's LOCAL "
	       "transform and composes with the parent's, where the pre-87 verb had to skip it because "
	       "it bypasses the position/orientation/scale params that verb patched" );

	// Where each child sits BEFORE the placement, so the assertions below are
	// about the placement's effect and not about the authored pose.
	double quatBefore[3] = { 0, 0, 0 }, mtxBefore[3] = { 0, 0, 0 };
	{
		IObjectPriv* q = Obj( *pJob, "rig_quat" );
		IObjectPriv* m = Obj( *pJob, "rig_mtx" );
		Check( q && m, "C both children resolve before the placement" );
		if( q ) { const Matrix4 a = q->GetFinalTransformMatrix();
		          quatBefore[0] = a._30; quatBefore[1] = a._31; quatBefore[2] = a._32; }
		if( m ) { const Matrix4 a = m->GetFinalTransformMatrix();
		          mtxBefore[0] = a._30; mtxBefore[1] = a._31; mtxBefore[2] = a._32; }
	}

	const Agent::AgentSession::AgentPlaceElementResult pr =
		sess->PlaceElement( "rig", "0 0 0", "", "0 90 0" );
	Check( pr.ok, "C the placement applies (" + pr.message + ")" );
	Check( pr.skipped.empty(),
	       "C MONEY ASSERTION: NOTHING is skipped -- the `matrix` skip and the `quaternion` "
	       "not-rotated skip are both gone, because neither was ever a property of the scene, only "
	       "of patching each object's own params" );
	Check( pr.objects.size() == 2, "C both children are reported as carried" );
	Check( pr.message.find( "Euler" ) == std::string::npos &&
	       pr.message.find( "ADDED" ) == std::string::npos,
	       "C the message no longer warns about approximated rotation, because none happens" );

	// A 90-degree yaw sends +X to -Z and +Z to +X (X first, then Y, then Z;
	// only Y is non-zero here).  Both children must obey it.
	{
		IObjectPriv* q = Obj( *pJob, "rig_quat" );
		IObjectPriv* m = Obj( *pJob, "rig_mtx" );
		if( q && m ) {
			const Matrix4 qa = q->GetFinalTransformMatrix();
			const Matrix4 ma = m->GetFinalTransformMatrix();
			const double rot[3] = { 0.0, 90.0, 0.0 };
			double qExpect[3], mExpect[3];
			RotEulerDeg( rot, quatBefore, qExpect );
			RotEulerDeg( rot, mtxBefore,  mExpect );
			const double qGot[3] = { qa._30, qa._31, qa._32 };
			const double mGot[3] = { ma._30, ma._31, ma._32 };
			std::printf( "    quaternion child: (%.9f, %.9f, %.9f) -> (%.9f, %.9f, %.9f)\n",
			             quatBefore[0], quatBefore[1], quatBefore[2], qGot[0], qGot[1], qGot[2] );
			std::printf( "    matrix     child: (%.9f, %.9f, %.9f) -> (%.9f, %.9f, %.9f)\n",
			             mtxBefore[0], mtxBefore[1], mtxBefore[2], mGot[0], mGot[1], mGot[2] );
			Check( MaxAbsDiff3( qGot, qExpect ) < 1e-9,
			       "C the quaternion child's origin is rotated exactly by the placement" );
			Check( MaxAbsDiff3( mGot, mExpect ) < 1e-9,
			       "C the matrix child's origin is rotated exactly by the placement" );
			// The quaternion child's own rotation must SURVIVE the placement:
			// under the pre-87 verb it was left alone entirely.
			Check( std::fabs( qa._00 ) < 1e-9 || std::fabs( qa._01 ) < 1e-9,
			       "C the quaternion child's own rotation is still in its world matrix" );
		}
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

//======================================================================
// D -- non-uniform scale admitted; a zero component still refused.
//======================================================================
static void TestScaleForms()
{
	std::printf( "D: `scale` takes one factor or three; a zero component is still refused...\n" );
	const std::string tmp = TempPath( "agent_elem_root_d.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "D fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "slab" ) ).ok, "D the plan files" );
	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname slab_pnt\n\tcolor 0.5 0.5 0.5\n}" ).applied, "D painter" );
	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname slab_mat\n\treflectance slab_pnt\n}" ).applied, "D material" );
	Check( sess->InsertChunk(
		"box_geometry\n{\n\tname slab_geo\n\twidth 1\n\theight 1\n\tdepth 1\n}" ).applied, "D geometry" );
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname slab_obj\n\tgeometry slab_geo\n\tmaterial slab_mat\n"
		"\tposition 1 0 0\n}" ).applied, "D object" );

	const std::string root = Agent::AgentSession::ElementRootName( "slab" );

	const Agent::AgentSession::AgentPlaceElementResult uniform =
		sess->PlaceElement( "slab", "0 0 0", "2" );
	Check( uniform.ok, "D one factor still means uniform" );
	Check( DocParam( *sess, "standard_object", root, "scale" ) == "2 2 2",
	       "D a single factor is written to all three axes" );

	const Agent::AgentSession::AgentPlaceElementResult nonUniform =
		sess->PlaceElement( "slab", "0 0 0", "3 0.5 1" );
	Check( nonUniform.ok,
	       "D MONEY ASSERTION: a NON-UNIFORM scale is admitted -- a parent node expresses it "
	       "directly, so the refusal that existed only because per-object arithmetic could not "
	       "is lifted (" + nonUniform.message + ")" );
	Check( DocParam( *sess, "standard_object", root, "scale" ) == "3 0.5 1",
	       "D the three factors reach the root verbatim" );
	{
		IObjectPriv* o = Obj( *pJob, "slab_obj" );
		Check( o != nullptr, "D the object resolves" );
		if( o ) {
			const Matrix4 w = o->GetFinalTransformMatrix();
			Check( std::fabs( w._30 - 3.0 ) < 1e-9,
			       "D the child's own offset (1,0,0) is scaled by the X factor alone" );
		}
	}

	// STILL REFUSED, and for a stated reason: a zero component makes the
	// composed matrix singular for the whole subtree, and Matrix4Ops::Inverse
	// returns its input unchanged at det == 0 (87 section 4).
	{
		const std::string before = sess->ReadDocument();
		const Agent::AgentSession::AgentPlaceElementResult zero =
			sess->PlaceElement( "slab", "0 0 0", "1 0 1" );
		Check( !zero.ok, "D a zero scale component is refused" );
		Check( zero.message.find( "singular" ) != std::string::npos,
		       "D and the refusal says WHY -- the composed transform goes singular for everything "
		       "under the root" );
		Check( sess->ReadDocument() == before, "D with the document byte-identical" );
	}
	{
		const std::string before = sess->ReadDocument();
		const Agent::AgentSession::AgentPlaceElementResult bad =
			sess->PlaceElement( "slab", "0 0 0", "1 2" );
		Check( !bad.ok, "D a two-component scale is refused" );
		Check( sess->ReadDocument() == before, "D with the document byte-identical" );
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

//======================================================================
// E -- idempotence.
//======================================================================
static void TestIdempotence()
{
	std::printf( "E: placing twice with the same arguments is a NO-OP...\n" );
	const std::string tmp = TempPath( "agent_elem_root_e.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "E fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "post" ) ).ok, "E the plan files" );
	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname post_pnt\n\tcolor 0.5 0.5 0.5\n}" ).applied, "E painter" );
	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname post_mat\n\treflectance post_pnt\n}" ).applied, "E material" );
	Check( sess->InsertChunk(
		"box_geometry\n{\n\tname post_geo\n\twidth 1\n\theight 1\n\tdepth 1\n}" ).applied, "E geometry" );
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname post_obj\n\tgeometry post_geo\n\tmaterial post_mat\n"
		"\tposition 0 1 0\n}" ).applied, "E object" );

	Check( sess->PlaceElement( "post", "5 0 -2", "2", "0 30 0" ).ok, "E the first placement applies" );
	const std::string afterFirst = sess->ReadDocument();
	double first[3] = { 0, 0, 0 };
	{
		IObjectPriv* o = Obj( *pJob, "post_obj" );
		Check( o != nullptr, "E the object resolves" );
		if( o ) { const Matrix4 w = o->GetFinalTransformMatrix();
		          first[0] = w._30; first[1] = w._31; first[2] = w._32; }
	}

	Check( sess->PlaceElement( "post", "5 0 -2", "2", "0 30 0" ).ok, "E the second placement applies" );
	Check( sess->ReadDocument() == afterFirst,
	       "E MONEY ASSERTION: the document is BYTE-IDENTICAL after the repeat -- the pre-87 verb "
	       "read each object's CURRENT pose and added to it, so a repeat doubled the translation, "
	       "squared the scale and added the rotation again" );
	{
		IObjectPriv* o = Obj( *pJob, "post_obj" );
		if( o ) {
			const Matrix4 w = o->GetFinalTransformMatrix();
			const double second[3] = { w._30, w._31, w._32 };
			std::printf( "    after 1st (%.9f, %.9f, %.9f); after 2nd (%.9f, %.9f, %.9f)\n",
			             first[0], first[1], first[2], second[0], second[1], second[2] );
			Check( MaxAbsDiff3( first, second ) < 1e-12, "E and so is the composed world transform" );
		}
	}

	// A DIFFERENT placement replaces rather than compounds.
	Check( sess->PlaceElement( "post", "0 0 0" ).ok, "E a third, different placement applies" );
	Check( DocParam( *sess, "standard_object", Agent::AgentSession::ElementRootName( "post" ),
	                 "scale" ) == "1 1 1",
	       "E MONEY ASSERTION: an omitted `scale` RESETS to 1 rather than leaving the previous "
	       "call's 2 in place -- every param is written every call, which is what makes the "
	       "placement a statement about where the element IS" );

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

//======================================================================
// F -- a csg_object in an element.
//======================================================================
static void TestCsgElement()
{
	std::printf( "F: a csg_object's operands are detached from the root and the COMPOSITE is "
	             "parented instead...\n" );
	const std::string tmp = TempPath( "agent_elem_root_f.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "F fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "lens" ) ).ok, "F the plan files" );
	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname lens_pnt\n\tcolor 0.5 0.5 0.5\n}" ).applied, "F painter" );
	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname lens_mat\n\treflectance lens_pnt\n}" ).applied, "F material" );
	Check( sess->InsertChunk(
		"sphere_geometry\n{\n\tname lens_geo\n\tradius 1\n}" ).applied, "F geometry" );
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname lens_a\n\tgeometry lens_geo\n\tmaterial lens_mat\n"
		"\tposition -0.5 0 0\n}" ).applied, "F operand A inserts" );
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname lens_b\n\tgeometry lens_geo\n\tmaterial lens_mat\n"
		"\tposition 0.5 0 0\n}" ).applied, "F operand B inserts" );

	const std::string root = Agent::AgentSession::ElementRootName( "lens" );
	Check( DocParam( *sess, "standard_object", "lens_a", "parent" ) == root,
	       "F the operands-to-be are parented like any other object at the time they are written" );

	// THE ENGINE'S OWN RULE: `Job::AddCSGObject` refuses a parented operand
	// ("an operand's transform is interpreted in this csg_object's frame, not
	// the world's.  Parent the csg_object instead").  Without the repair this
	// insert is refused and a csg-construction element cannot be built at all.
	const Agent::AgentChunkResult cr = sess->InsertChunk(
		"csg_object\n{\n\tname lens_comp\n\tobja lens_a\n\tobjb lens_b\n"
		"\toperation intersection\n\tmaterial lens_mat\n}" );
	Check( cr.applied,
	       "F MONEY ASSERTION: the composite INSERTS -- the operands were detached from the root "
	       "first, which is exactly what the engine's own refusal message prescribes (" +
	       cr.message + ")" );
	Check( DocParam( *sess, "standard_object", "lens_a", "parent" ) == "none" &&
	       DocParam( *sess, "standard_object", "lens_b", "parent" ) == "none",
	       "F both operands were detached, and only they" );
	Check( DocParam( *sess, "csg_object", "lens_comp", "parent" ) == root,
	       "F the COMPOSITE carries the parent instead" );

	const Agent::AgentSession::AgentPlaceElementResult pr =
		sess->PlaceElement( "lens", "4 0 0" );
	Check( pr.ok, "F the placement applies (" + pr.message + ")" );
	bool carriesComposite = false;
	for( std::size_t i = 0; i < pr.objects.size(); ++i )
		if( pr.objects[i] == "lens_comp" ) carriesComposite = true;
	Check( carriesComposite,
	       "F MONEY ASSERTION: the COMPOSITE is carried by the placement -- the pre-87 verb "
	       "transformed `standard_object` chunks only, so a csg-construction element was never "
	       "moved by place_element at all" );
	Check( pr.skipped.size() == 2,
	       "F and the two operands are NAMED as not carried rather than silently dropped" );
	{
		IObjectPriv* c = Obj( *pJob, "lens_comp" );
		Check( c != nullptr, "F the composite resolves" );
		if( c ) {
			const Matrix4 w = c->GetFinalTransformMatrix();
			Check( std::fabs( w._30 - 4.0 ) < 1e-9, "F and it actually moved" );
		}
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

//======================================================================
// G -- the refusal that replaces the four that are gone.
//======================================================================
static void TestNoRootRefusal()
{
	std::printf( "G: an element with no root node says so, and changes nothing...\n" );
	const std::string tmp = TempPath( "agent_elem_root_g.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "G fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "ghost" ) ).ok, "G the plan files" );
	// A painter only: nothing with a transform, so no root.
	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname ghost_pnt\n\tcolor 0.2 0.2 0.2\n}" ).applied, "G painter" );

	const std::string before = sess->ReadDocument();
	const Agent::AgentSession::AgentPlaceElementResult pr = sess->PlaceElement( "ghost", "1 2 3" );
	Check( !pr.ok, "G the placement refuses" );
	Check( pr.message.find( "ghost_element_root" ) != std::string::npos,
	       "G MONEY ASSERTION: the refusal NAMES the root it looked for and says when one is "
	       "created -- silently doing nothing on a document whose objects have no parent is the "
	       "one outcome this must never have" );
	Check( sess->ReadDocument() == before, "G with the document byte-identical" );

	// AND THE LAST SILENT NO-OP: a root someone has given a `matrix` or a
	// `quaternion` would swallow what this verb writes (transform precedence
	// is `matrix` > `quaternion` > `orientation`).  That is the pre-87
	// per-object skip cause, surviving at exactly one place -- so it is
	// refused there rather than applied into nothing.
	{
		Check( sess->InsertChunk(
			"box_geometry\n{\n\tname ghost_geo\n\twidth 1\n\theight 1\n\tdepth 1\n}" ).applied,
			"G a geometry inserts" );
		Check( sess->InsertChunk(
			"lambertian_material\n{\n\tname ghost_mat\n\treflectance ghost_pnt\n}" ).applied,
			"G a material inserts" );
		Check( sess->InsertChunk(
			"standard_object\n{\n\tname ghost_obj\n\tgeometry ghost_geo\n\tmaterial ghost_mat\n"
			"\tposition 0 0 0\n}" ).applied, "G an object inserts, minting the root" );

		Agent::AgentSetPatch mp;
		mp.target = Agent::AgentSession::ElementRootName( "ghost" );
		mp.kind   = "standard_object";
		mp.param  = "quaternion";
		mp.value  = "0 0 0.7071067811865476 0.7071067811865476";
		Check( sess->ProposePatch( mp ).applied, "G a quaternion is patched onto the root" );

		const std::string beforeQ = sess->ReadDocument();
		const Agent::AgentSession::AgentPlaceElementResult qr =
			sess->PlaceElement( "ghost", "1 2 3" );
		Check( !qr.ok, "G MONEY ASSERTION: the placement REFUSES rather than writing params the "
		               "root's transform precedence would discard" );
		Check( qr.message.find( "quaternion" ) != std::string::npos &&
		       qr.message.find( "no effect" ) != std::string::npos,
		       "G and the refusal names the parameter and says what it would have cost" );
		Check( sess->ReadDocument() == beforeQ, "G with the document byte-identical" );
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

//======================================================================
// H -- the reported bounding box excludes the container root.
//======================================================================
static void TestBoundsExcludeRoot()
{
	std::printf( "H: the reported element bounding box excludes the container root...\n" );
	const std::string tmp = TempPath( "agent_elem_root_h.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "H fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "brick" ) ).ok, "H the plan files" );
	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname brick_pnt\n\tcolor 0.5 0.5 0.5\n}" ).applied, "H painter" );
	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname brick_mat\n\treflectance brick_pnt\n}" ).applied, "H material" );
	Check( sess->InsertChunk(
		"box_geometry\n{\n\tname brick_geo\n\twidth 1\n\theight 1\n\tdepth 1\n}" ).applied, "H geometry" );
	// FAR from the origin on every axis, so a container folded in at the
	// element's origin would visibly widen the box.
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname brick_obj\n\tgeometry brick_geo\n\tmaterial brick_mat\n"
		"\tposition 20 20 20\n}" ).applied, "H object" );

	const Agent::AgentSession::AgentPlaceElementResult pr = sess->PlaceElement( "brick", "0 0 0" );
	Check( pr.ok, "H the placement applies" );
	Check( pr.bboxValid, "H a bounding box is reported" );
	if( pr.bboxValid ) {
		std::printf( "    bbox (%.6f, %.6f, %.6f) .. (%.6f, %.6f, %.6f)\n",
		             pr.bboxMin[0], pr.bboxMin[1], pr.bboxMin[2],
		             pr.bboxMax[0], pr.bboxMax[1], pr.bboxMax[2] );
		Check( pr.bboxMin[0] > 19.0 && pr.bboxMin[1] > 19.0 && pr.bboxMin[2] > 19.0,
		       "H MONEY ASSERTION: the box is the OBJECT's, not the object's unioned with a "
		       "container whose default box sits at the element's origin" );
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}


//======================================================================
// I -- THE E1 GATE MUST STILL SEE THE CSG OBJECT.
//
// This is a REFUSAL guard, and a refusal guard cannot be caught by any
// correctness assertion: unguarded, the insert still lands the RIGHT
// chunk and the scene still renders.  Only an assertion demanding the
// DEGRADED answer -- "the gate finds nothing" -- discriminates.
//
// The mechanism.  `CheckNonSamplingEmitterGateForInsert` DERIVES head +
// candidate into a throwaway Job and then asks that Job's object manager
// for the csg_object by name (`CollectNullGeometryEmitters_`).  Inside an
// element window the composite's operands are auto-parented, and
// `Job::AddCSGObject` REFUSES a parented operand -- so the candidate does
// not derive, the composite is never registered, `GetItem` returns null,
// the finder returns empty, and the gate passes an unacknowledged
// non-sampling emitter straight through.  It is silent: nothing logs, the
// insert succeeds, and the only symptom is an emissive object that never
// gets light-sampled.
//
// The fix splits the operand repair into a PLAN (pure) that the gate
// judges and an APPLY that runs after every gate.  Fold the two back
// together -- have the gate read `snap.document` instead of the computed
// head -- and case I(a) goes green->red while every other assertion in
// this file, and every correctness test in the suite, stays green.
//
// I(a) is the discriminator; I(b) is the positive control that proves the
// fixture really is a null-geometry emitter and that the GATE is what
// refused it, not some unrelated element-window rule.
//======================================================================
static void TestEmitterGateSeesCsgInsideAnElement()
{
	std::printf( "I: the non-sampling-emitter gate still fires on a csg_object built INSIDE an "
	             "element window...\n" );
	const std::string tmp = TempPath( "agent_elem_root_i.RISEscene" );
	Job* pJob = LoadScene( tmp );
	Check( pJob != nullptr, "I fixture loads" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = WrapBuilding( pJob );
	Check( sess->FileBuildPlan( OnePartPlan( "beacon" ) ).ok, "I the plan files" );

	Check( sess->InsertChunk(
		"uniformcolor_painter\n{\n\tname beacon_pnt\n\tcolor 1 0.9 0.7\n}" ).applied, "I painter" );
	Check( sess->InsertChunk(
		"lambertian_material\n{\n\tname beacon_matte\n\treflectance beacon_pnt\n}" ).applied,
		"I matte material" );
	// The emissive material the composite will bind.  A csg_object is the
	// ONLY chunk that can produce a null-GEOMETRY object carrying one --
	// which is the whole reason the E1 gate exists.
	Check( sess->InsertChunk(
		"lambertian_luminaire_material\n{\n\tname beacon_glow\n\texitance beacon_pnt\n"
		"\tscale 30.0\n\tmaterial none\n}" ).applied, "I luminaire material" );
	Check( sess->InsertChunk(
		"sphere_geometry\n{\n\tname beacon_geo_a\n\tradius 0.6\n}" ).applied, "I geometry A" );
	Check( sess->InsertChunk(
		"sphere_geometry\n{\n\tname beacon_geo_b\n\tradius 0.6\n}" ).applied, "I geometry B" );
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname beacon_opA\n\tgeometry beacon_geo_a\n"
		"\tmaterial beacon_matte\n}" ).applied, "I operand A" );
	Check( sess->InsertChunk(
		"standard_object\n{\n\tname beacon_opB\n\tgeometry beacon_geo_b\n"
		"\tmaterial beacon_matte\n\tposition 0.35 0 0\n}" ).applied, "I operand B" );

	// THE PRECONDITION that makes this test the one that matters: the
	// operands really are parented, so the head the gate would naively read
	// really is a document that cannot derive.
	const std::string root = Agent::AgentSession::ElementRootName( "beacon" );
	Check( DocParam( *sess, "standard_object", "beacon_opA", "parent" ) == root &&
	       DocParam( *sess, "standard_object", "beacon_opB", "parent" ) == root,
	       "I PRECONDITION: both operands are auto-parented to the element root, which is what "
	       "makes the naive candidate document underivable" );

	// ---- I(a): THE DISCRIMINATOR ----
	{
		const std::string headBefore = sess->ReadDocument();
		const RISE::Cst::CstHeadVersion vBefore = sess->HeadVersion();

		const Agent::AgentChunkResult r = sess->InsertChunk(
			"csg_object\n{\n\tname beacon_lamp\n\tobja beacon_opA\n\tobjb beacon_opB\n"
			"\toperation union\n\tmaterial beacon_glow\n}" );

		Check( !r.applied && r.status == "rejected",
		       "I(a) MONEY ASSERTION: the emitter gate FIRES on a csg_object inserted inside an "
		       "element window -- with the operand repair folded into the apply instead of planned "
		       "for the gate, the candidate derive fails, the composite is never registered, the "
		       "finder returns empty and this insert LANDS unacknowledged" );
		// On the gate's OWN findings, not on a message that could read the
		// same way for another reason: these three clauses are composed by
		// DescribeUnacknowledgedNullGeometryEmitters_ and by nothing else in
		// this file.
		Check( r.message.find( "NOT act as an area light for next-event estimation" ) != std::string::npos,
		       "I(a) and it is THE EMITTER GATE that refused -- its own consequence clause" );
		Check( r.message.find( "allow_non_sampling_emitter" ) != std::string::npos,
		       "I(a) its own escape clause" );
		Check( r.message.find( "beacon_lamp" ) != std::string::npos,
		       "I(a) naming the composite it found" );

		// THE SECOND HALF OF WHAT THE SPLIT BOUGHT.  The repair is a PLAN at
		// gate time, so a refused insert performs no detach -- the operands
		// keep their parent and not one byte moves.  An implementation that
		// detached first and asked afterwards would pass every assertion
		// above and silently fail these.
		Check( sess->ReadDocument() == headBefore,
		       "I(a) MONEY ASSERTION: the refusal leaves the document BYTE-IDENTICAL -- the operand "
		       "detach is computed for the gate, never applied to reach it" );
		Check( sess->HeadVersion() == vBefore, "I(a) and the revision unmoved" );
		Check( DocParam( *sess, "standard_object", "beacon_opA", "parent" ) == root &&
		       DocParam( *sess, "standard_object", "beacon_opB", "parent" ) == root,
		       "I(a) with both operands still parented" );
	}

	// ---- I(b): THE POSITIVE CONTROL ----
	//
	// The SAME insert with the acknowledgement flag APPLIES.  Without this,
	// I(a)'s `!applied` could be satisfied by any unrelated element-window
	// refusal and the test would pin nothing.  It also exercises the repair
	// end to end on the accepted path.
	{
		const Agent::AgentChunkResult r2 = sess->InsertChunk(
			"csg_object\n{\n\tname beacon_lamp\n\tobja beacon_opA\n\tobjb beacon_opB\n"
			"\toperation union\n\tmaterial beacon_glow\n\tallow_non_sampling_emitter TRUE\n}" );
		Check( r2.applied && r2.status == "applied",
		       "I(b) MONEY ASSERTION: the SAME chunk WITH the acknowledgement flag APPLIES -- so "
		       "I(a) is the emitter gate refusing, not an element-window rule refusing every "
		       "csg_object (" + r2.message + ")" );
		Check( DocParam( *sess, "standard_object", "beacon_opA", "parent" ) == "none" &&
		       DocParam( *sess, "standard_object", "beacon_opB", "parent" ) == "none",
		       "I(b) and on the ACCEPTED path the planned detach is applied for real" );
		Check( DocParam( *sess, "csg_object", "beacon_lamp", "parent" ) == root,
		       "I(b) with the composite parented in their place" );
	}

	sess.reset(); pJob->release(); std::remove( tmp.c_str() );
}

int Run()
{
	std::printf( "AgentElementRootTest -- 87 step 5: the element becomes a scene-graph node\n" );
	TestRootNodeIsMinted();
	TestExactComposition();
	TestQuaternionAndMatrixChildren();
	TestScaleForms();
	TestIdempotence();
	TestCsgElement();
	TestNoRootRefusal();
	TestBoundsExcludeRoot();
	TestEmitterGateSeesCsgInsideAnElement();
	std::printf( "%d checks, %d failures\n", gChecks, gFails );
	if( gFails ) { std::printf( "FAILED\n" ); return 1; }
	std::printf( "Passed!\n" );
	return 0;
}

} // namespace Suite_AgentElementRootTest

// ============================================================================
//  Sub-suite: AgentFixBlendScaleTest (from AgentFixBlendScaleTest.cpp)
// ============================================================================
namespace Suite_AgentFixBlendScaleTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentFixBlendScaleTest.cpp - cat plan item 1 (2026-08-25):
//    fix_blend_scale, the CALLABLE VERB half of design-note condition J
//    (the blend-scale law) -- the vary_material of geometry.
//
//  MOTIVATION (measured, cat plan brief): condition J's own ADVICE was
//  read and then ignored four straight times by gemini-3.7-flash on the
//  melted-ear cat, while vary_material (a callable VERB) was acted on in
//  every run across providers.  This verb mechanizes condition J's own
//  suggested fix: clamp every flagged smin joint's k down to its safe
//  bound, in one call.
//
//  Cases:
//    A  BASIC APPLY: the cat-ear fixture (isotropic scale) -- the verb
//       clamps k, the document text actually changes, and a RE-SCAN
//       (AgentSession::ValidateText) goes SILENT afterward.
//    B  TARGET SCOPE: two offending sdf_geometry chunks; `target` fixes
//       only the named one, the other's offender survives untouched.
//    C  NO-OFFENDER REFUSAL: a compliant document -- clean, honest
//       refusal, document byte-identical.
//    D  WIRE SURFACE: chat-codec table, RPC dispatch, MCP (advertised
//       AND routable) -- the P2-4 lesson (in-process-only coverage let a
//       wire bug ship once already).
//    E  PROPORTION CAVEAT HONESTY (engine A/B mid-flight finding): the
//       verb's own per-joint summary carries the SAME caveat condition
//       J's clause does when a flagged part is <=1/5 the size of what it
//       joins (the cat ear); a merely over-blended, proportionate join
//       carries no caveat.
//    F  THE RECONCILIATION INVARIANT (item 3-b): on an ANISOTROPICALLY
//       scaled part, the REPORTED suggested max (what the message shows)
//       can exceed the DETECTION max (what decides fire/silent) -- the
//       verb's actual clamp target is the min of the two, so the re-scan
//       is GUARANTEED silent afterward even when the message's own
//       number would not have been strict enough on its own.
//    G  finish_element's INLINE FINDING (item 3-a): the shown object's
//       worst offending joint is named in the finish message, with the
//       verb, and the SAME proportion caveat when it applies; silent
//       when the shown object has no offender; and the "no score, ever"
//       sweep (Phase 2b's law) still holds over the new sentence.
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;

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
		"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.4 0.5 0.9\n}\n\n";
}

//! The apothecary-cat ear: a sphere head (radius 0.05) with a roundcone
//! ear (base 0.02, TIP 0.004, height 0.05) smin-joined at k=0.012 -- 3x
//! the tip radius, and 12.5x mismatched against the head (the SAME
//! fixture AgentReadValidateTest's RunSDFBlendScaleScanTest pins for
//! condition J itself, so this verb is proven against the identical
//! offender the note fires on).  Isotropic scale (1 1 1): reportedMaxK
//! == detectionMaxK here, so this fixture cannot by itself distinguish
//! the two -- case F below uses a squashed twin for that.
static std::string CatEarSdf( const std::string& name )
{
	return "sdf_geometry\n{\n\tname " + name + "\n"
		"\tpart\tsphere union 0  0 0 0  0 0 0  1 1 1  0.05 0 0  0\n"
		"\tpart\troundcone smin 0.012  0 0.05 0  0 0 0  1 1 1  0.02 0.004 0.05  0\n"
		"}\n\n";
}

static std::string StdObj( const std::string& name, const std::string& geom )
{
	return "standard_object\n{\n\tname " + name + "\n\tgeometry " + geom +
		"\n\tmaterial mat_diffuse\n}\n\n";
}

static std::string CatEarScene()
{
	std::string s = Preamble();
	s += CatEarSdf( "cat_head" );
	s += StdObj( "cat_obj", "cat_head" );
	return s;
}

//! The SAME ear geometry, compliant: k dropped to 0.001 (well under the
//! ~1/3 bound) -- no offender anywhere in this document.
static std::string CompliantScene()
{
	std::string s = Preamble();
	s += "sdf_geometry\n{\n\tname compliant_head\n"
		"\tpart\tsphere union 0  0 0 0  0 0 0  1 1 1  0.05 0 0  0\n"
		"\tpart\troundcone smin 0.001  0 0.05 0  0 0 0  1 1 1  0.02 0.004 0.05  0\n"
		"}\n\n";
	s += StdObj( "compliant_obj", "compliant_head" );
	return s;
}

//! TWO offending sdf_geometry chunks, for the target-scoping case.
static std::string TwoOffenderScene()
{
	std::string s = Preamble();
	s += CatEarSdf( "chunk_a" );
	s += CatEarSdf( "chunk_b" );
	s += StdObj( "obj_a", "chunk_a" );
	s += StdObj( "obj_b", "chunk_b" );
	return s;
}

//! The ANISOTROPIC squash: local dims are isotropic-looking (a==b==0.06
//! for the roundcone), but scale (0.05, 1, 1) squashes one axis hard.
//! detection dim (min-scaled) collapses to 0.003 (unreadable, absurd
//! "max ~0.001"); reported dim (median-scaled) stays at 0.06 (readable,
//! "max ~0.0167").  k=0.012 sits BETWEEN the two maxes: it exceeds
//! detectionMaxK (fires) but is UNDER reportedMaxK on its own -- so a
//! clamp that naively used reportedMaxK's rounder number would leave
//! the scan still firing.  This is the exact case the item 3-b
//! reconciliation (clampTargetK = min(reportedMaxK, detectionMaxK))
//! exists for.
static std::string AnisotropicScene()
{
	std::string s = Preamble();
	s += "sdf_geometry\n{\n\tname squashed_head\n"
		"\tpart\tsphere union 0  0 0 0  0 0 0  1 1 1  0.05 0 0  0\n"
		"\tpart\troundcone smin 0.012  0 0.05 0  0 0 0  0.05 1 1  0.06 0.06 0.05  0\n"
		"}\n\n";
	s += StdObj( "squashed_obj", "squashed_head" );
	return s;
}

//! Two SAME-size (radius 0.05) spheres joined at k=0.3 -- well past the
//! total-dissolve gate (dimEffective*5 = 0.25), so it fires on "blend
//! too wide" alone, with NO proportion mismatch (ratio 1:1).  The
//! no-caveat twin of CatEarScene.
static std::string ProportionateOverBlendScene()
{
	std::string s = Preamble();
	s += "sdf_geometry\n{\n\tname proportionate_join\n"
		"\tpart\tsphere union 0  0 0 0  0 0 0  1 1 1  0.05 0 0  0\n"
		"\tpart\tsphere smin 0.3  0.06 0 0  0 0 0  1 1 1  0.05 0 0  0\n"
		"}\n\n";
	s += StdObj( "prop_obj", "proportionate_join" );
	return s;
}

//! Review round P1 (empirically reproduced): the reach gate that decides
//! which prior part an offending joint's k is measured against depends
//! on the joint's OWN k (`gap > 2*pt.k`).  This fixture is engineered so
//! that gap, dim and distance ARE the numbers below -- worked out by
//! hand against SDFPartReachRadius_ / SDFPartEnvelopeRadius_'s own
//! formulas, not guessed:
//!   pt (part 2, the offender): sphere a=10 at origin -- huge dim/reach,
//!     deliberately irrelevant, so dimEffective is decided ENTIRELY by
//!     whichever prior wins (isolates the swap mechanism cleanly).
//!   part 0 "close_sphere": sphere a=0.6 at (11.6,0,0).  reach=0.6,
//!     dim=0.6.  gap = 11.6 - 0.6 - 10 = 1.0.
//!   part 1 "far_thin_box": box a=0.33 b=0.33 c=8 at (15,0,0).  envelope=
//!     sqrt(0.33^2+0.33^2+8^2)=~8.0136, reach=~8.0136, dim=min(a,b,c)=
//!     0.33.  gap = 15 - 8.0136 - 10 = ~-3.0136 (deeply within reach,
//!     admitted at essentially any k>0).  (0.33, not the rounder 0.3:
//!     0.3/3 lands within one ULP-after-%g-rounding of the clean
//!     decimal 0.1 on the WRONG side, which stalls convergence on a
//!     text round-trip artifact unrelated to the swap mechanism this
//!     fixture targets -- FormatSafeClampK_'s own fix-round doc has the
//!     worked numbers; 0.33/3 = 0.11 round-trips cleanly.)
//! Pass 0 (k=1, threshold 2*1=2): BOTH gaps (1.0 and -3.0136) admitted;
//!   close_sphere is CLOSER by raw distance (11.6 < 15) -> WINS.
//!   dimEffective=min(10,0.6)=0.6, detectionMaxK=0.2 -- fires "k=1 >
//!   max ~0.2" (the reviewer's own reproduction numbers).  A SINGLE-PASS
//!   clamp writes k=0.2 and (the pre-fix bug) reports success.
//! Pass 1 (re-scan at k=0.2, threshold 2*0.2=0.4): close_sphere's gap
//!   (1.0) now EXCEEDS 0.4 -- EXCLUDED.  far_thin_box's gap (-3.0136)
//!   still admitted -- WINS BY DEFAULT (a farther candidate, larger
//!   reach, SMALLER dim: 0.33 vs 0.6).  dimEffective=min(10,0.33)=0.33,
//!   detectionMaxK=0.11 -- k=0.2 > 0.11, STILL FIRES on the SAME joint.
//!   The multi-pass fix clamps again, to k=0.11.
//! Pass 2 (re-scan at k=0.11, threshold 0.22): far_thin_box still wins
//!   (same as pass 1: its own gap does not depend on k), detectionMaxK
//!   stays 0.11 -- k=0.11 <= 0.11, SILENT.  Converges in 2 writes.
static std::string SwapCaseScene()
{
	std::string s = Preamble();
	s += "sdf_geometry\n{\n\tname swap_case\n"
		"\tpart\tsphere union 0  11.6 0 0  0 0 0  1 1 1  0.6 0 0  0\n"
		"\tpart\tbox union 0  15 0 0  0 0 0  1 1 1  0.33 0.33 8  0\n"
		"\tpart\tsphere smin 1  0 0 0  0 0 0  1 1 1  10 0 0  0\n"
		"}\n\n";
	s += StdObj( "swap_obj", "swap_case" );
	return s;
}

//! Review round P2-1: a NaN dimension fails EVERY ordered comparison
//! against it (including `<= 0.0`), so a bare `dimCur <= 0.0` guard
//! sails straight past it.  `a=nan` on this roundcone (the `r1` field)
//! propagates through SDFPartLocalCharacteristicDim_'s `min(a,b)` (NaN
//! either way, per std::min's `(b<a)?b:a` definition -- `b<NaN` is
//! always false) into dimCur, dimEffective, detectionMaxK and (pre-fix)
//! clampTargetK -- which the OLD verb code would `%g`-format into the
//! literal text "nan" and WRITE into the document, corrupting the part
//! line with a non-numeric k.  sscanf's `%lf` accepts the literal
//! "nan" token, so this parses cleanly (no parse-time rejection) and
//! actually reaches the scan.  A SECOND, ordinary offending chunk
//! (the cat ear) sits alongside it in the same document, to prove the
//! NaN part poisons neither the scan nor the verb call for anything
//! else.
static std::string NanScene()
{
	std::string s = Preamble();
	s += "sdf_geometry\n{\n\tname badnum_chunk\n"
		"\tpart\tsphere union 0  0 0 0  0 0 0  1 1 1  0.05 0 0  0\n"
		"\tpart\troundcone smin 0.012  0 0.05 0  0 0 0  1 1 1  nan 0.004 0.05  0\n"
		"}\n\n";
	s += StdObj( "badnum_obj", "badnum_chunk" );
	s += CatEarSdf( "cat_head" );
	s += StdObj( "cat_obj", "cat_head" );
	return s;
}

//! ITEM 2 (woodland-experiment fox-donut regression, 2026-08-25): the
//! mass-clamp caveat fixtures.  A big head sphere (radius 2.0 -- large
//! enough that EVERY ear position below is close to its surface, distance
//! == radius by construction) with `count` roundcone "ear" parts spread
//! around a great circle in the XZ plane at 360/count degree spacing --
//! far enough apart (chord well past the smin reach-gate's 2*k exclusion
//! radius, ~0.024 here) that the HEAD is always each ear's ONLY admitted
//! "prior", so every ear measures identically to the single-ear CatEarSdf
//! case regardless of how many others share the chunk.  `flaggedCount` of
//! the `count` ears carry the SAME offending k(0.012) CatEarSdf uses (the
//! same 0.02/0.004/0.05 roundcone, so dimEffective/detectionMaxK are
//! IDENTICAL to the proven single-ear numbers); the rest carry a
//! comfortably-compliant k(0.0005), which the SAME arithmetic (dim ~0.004,
//! detectionMaxK ~0.0013) keeps silent.
static std::string ManyEarSdf( const std::string& name, int count, int flaggedCount )
{
	std::string s = "sdf_geometry\n{\n\tname " + name + "\n"
		"\tpart\tsphere union 0  0 0 0  0 0 0  1 1 1  2.0 0 0  0\n";
	for( int i = 0; i < count; ++i ) {
		const double theta = ( 2.0 * 3.14159265358979323846 * i ) / count;
		const double px = 2.0 * std::sin( theta );
		const double pz = 2.0 * std::cos( theta );
		const bool flagged = ( i < flaggedCount );
		char buf[256];
		std::snprintf( buf, sizeof(buf),
			"\tpart\troundcone smin %s  %.10f 0 %.10f  0 0 0  1 1 1  0.02 0.004 0.05  0\n",
			flagged ? "0.012" : "0.0005", px, pz );
		s += buf;
	}
	s += "}\n\n";
	return s;
}

//! 6 ears, ALL flagged (6 >= kMassClampMinCount, 6/6 = 100% >= 70%) --
//! the "curled pose / organic mass" shape the mass-clamp caveat exists
//! to recognize: MOST of one chunk's smin joints blend wide.
static std::string MassClampCurlScene()
{
	std::string s = Preamble();
	s += ManyEarSdf( "mass_head", 6, 6 );
	s += StdObj( "mass_obj", "mass_head" );
	return s;
}

//! 10 ears, only 2 flagged (2 < kMassClampMinCount(4), and 2/10 = 20% <<
//! 70%) -- the cat-ear class the verb exists for, now proven to survive
//! the caveat even sharing a chunk with several other joints.
static std::string CatEarAmongManyScene()
{
	std::string s = Preamble();
	s += ManyEarSdf( "catear_many_head", 10, 2 );
	s += StdObj( "catear_many_obj", "catear_many_head" );
	return s;
}

//! Review round P2-1: chunk A (mass_head, 6-of-6 flagged -- gate-skipped)
//! and chunk B (the ordinary single-offender cat ear -- genuinely
//! clamped) sharing ONE document, for the undirected sweep's MIXED-SCOPE
//! report.
static std::string MixedMassClampAndCatEarScene()
{
	std::string s = Preamble();
	s += ManyEarSdf( "mixed_mass_head", 6, 6 );
	s += StdObj( "mixed_mass_obj", "mixed_mass_head" );
	s += CatEarSdf( "mixed_cat_head" );
	s += StdObj( "mixed_cat_obj", "mixed_cat_head" );
	return s;
}

//! Review round P3(a): the mass-clamp gate's AND-logic boundary --
//! `count`(name(A)) exactly kMassClampMinCount(4) with fraction well
//! above 70% (isolates the COUNT boundary); fraction exactly 0.70 with
//! count well above 4 (isolates the FRACTION boundary); count>=4 but
//! fraction<70% (should NOT skip); count<4 but fraction>=70% (should NOT
//! skip). Each its own single-chunk document.
static std::string MassClampCountBoundaryScene()      // 4-of-5 = 80%, count==4 exactly
{
	std::string s = Preamble();
	s += ManyEarSdf( "boundary_count4_head", 5, 4 );
	s += StdObj( "boundary_count4_obj", "boundary_count4_head" );
	return s;
}
static std::string MassClampFractionBoundaryScene()   // 7-of-10 = 0.70 exactly, count==7
{
	std::string s = Preamble();
	s += ManyEarSdf( "boundary_frac70_head", 10, 7 );
	s += StdObj( "boundary_frac70_obj", "boundary_frac70_head" );
	return s;
}
static std::string MassClampCountOkFractionLowScene()  // 4-of-10 = 40%, count==4 (>=4, <70%)
{
	std::string s = Preamble();
	s += ManyEarSdf( "boundary_fraclow_head", 10, 4 );
	s += StdObj( "boundary_fraclow_obj", "boundary_fraclow_head" );
	return s;
}
static std::string MassClampCountLowFractionOkScene()  // 3-of-3 = 100%, count==3 (<4, >=70%)
{
	std::string s = Preamble();
	s += ManyEarSdf( "boundary_countlow_head", 3, 3 );
	s += StdObj( "boundary_countlow_obj", "boundary_countlow_head" );
	return s;
}

//! The FULL raw `part` line text (marker through end-of-line) for
//! occurrence `occ` of chunk `chunkName` -- for a byte-level "this line
//! was never touched" assertion (PartKToken alone only shows the k
//! token, which would miss a write that corrupted some OTHER token on
//! the same line).
static std::string PartFullLine( const std::string& doc, const std::string& chunkName, int occ )
{
	const std::size_t chunkPos = doc.find( "name " + chunkName );
	if( chunkPos == std::string::npos ) return std::string();
	static const std::string kMarker = "\tpart\t";
	std::size_t pos = chunkPos;
	int seen = -1;
	while( seen < occ ) {
		pos = doc.find( kMarker, pos );
		if( pos == std::string::npos ) return std::string();
		++seen;
		if( seen == occ ) break;
		pos += kMarker.size();
	}
	const std::size_t eol = doc.find( '\n', pos );
	return doc.substr( pos, eol == std::string::npos ? std::string::npos : eol - pos );
}

//! The `k` token (index 2 of the 16-token `part` grammar) for `part`
//! occurrence `occ` of chunk `chunkName`, read straight out of the
//! serialized document text -- independent of AgentSession, so this can
//! verify the ACTUAL BYTES changed rather than trusting the struct the
//! verb itself returned.
//! Every fixture in this file authors `part` lines as "\tpart\t<prim> ...",
//! so the literal marker "\tpart\t" (indent + keyword + the pname-to-
//! first-value separator) locates one occurrence -- and, load-bearingly,
//! STILL locates it after DocSetParamValue's own edit: WithParamValue
//! (Cst.cpp) keeps the pname token and its OWN leading trivia untouched,
//! re-tokenizing (to single spaces) only the tokens from the first
//! VALUE token onward. So the "\tpart\t" marker survives the edit
//! byte-for-byte; only the tokens after it change.
static std::string PartKToken( const std::string& doc, const std::string& chunkName, int occ )
{
	const std::size_t chunkPos = doc.find( "name " + chunkName );
	if( chunkPos == std::string::npos ) return std::string();
	static const std::string kMarker = "\tpart\t";
	std::size_t pos = chunkPos;
	int seen = -1;
	while( seen < occ ) {
		pos = doc.find( kMarker, pos );
		if( pos == std::string::npos ) return std::string();
		++seen;
		if( seen == occ ) break;
		pos += kMarker.size();
	}
	// Tokenize the line starting at `pos` (the leading tab before "part").
	const std::size_t eol = doc.find( '\n', pos );
	const std::string line = doc.substr( pos, eol == std::string::npos ? std::string::npos : eol - pos );
	std::vector<std::string> toks;
	std::size_t i = 0;
	while( i < line.size() ) {
		while( i < line.size() && std::isspace( static_cast<unsigned char>( line[i] ) ) ) ++i;
		if( i >= line.size() ) break;
		const std::size_t s = i;
		while( i < line.size() && !std::isspace( static_cast<unsigned char>( line[i] ) ) ) ++i;
		toks.push_back( line.substr( s, i - s ) );
	}
	// toks[0] == "part", toks[1] == prim, toks[2] == op, toks[3] == k
	// (the KEYWORD itself is a token here, unlike the CST param VALUE
	// which excludes it) -- so k is index 3 in THIS line-text tokenization.
	if( toks.size() < 4 ) return std::string();
	return toks[3];
}

//----------------------------------------------------------------------
// A.  BASIC APPLY: clamp, verify the bytes changed, re-scan silent.
//----------------------------------------------------------------------
static void TestBasicApply()
{
	std::printf( "A: basic apply -- clamp, bytes change, re-scan goes silent\n" );
	const std::string tmp = TempPath( "fixblend_a.RISEscene" );
	Job* pJob = LoadScene( CatEarScene(), tmp );
	Check( pJob != nullptr, "A: fixture derives" );
	if( !pJob ) return;

	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	// PRECONDITION: the scan fires before the call.
	{
		const std::vector<Agent::AgentDiagnostic> diags =
			Agent::AgentSession::ValidateText( sess->ReadDocument() );
		bool fired = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE ) fired = true;
		Check( fired, "A PRECONDITION: the cat-ear fixture fires DESIGN_SDF_BLEND_SCALE before the call" );
	}

	const std::string before = sess->ReadDocument();
	const std::string kBefore = PartKToken( before, "cat_head", 1 );
	Check( kBefore == "0.012", "A: the authored k reads back as 0.012 before the call (got `" + kBefore + "`)" );

	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
	Check( r.ok && r.applied, "A MONEY: fix_blend_scale applies" );
	Check( r.offendersFound == 1, "A: exactly one offender found" );
	Check( r.fixedCount == 1, "A: exactly one joint clamped" );
	Check( r.remainingCount == 0, "A: nothing left beyond the cap" );
	Check( r.perJointSummary.size() == 1, "A: one per-joint summary line" );
	Check( r.perJointSummary[0].find( "cat_head" ) != std::string::npos &&
	       r.perJointSummary[0].find( "part 2" ) != std::string::npos &&
	       r.perJointSummary[0].find( "0.012" ) != std::string::npos,
	       "A: the summary names the chunk, the part, and the OLD k (got `" + r.perJointSummary[0] + "`)" );

	const std::string after = sess->ReadDocument();
	Check( after != before, "A MONEY: the document actually changed" );
	const std::string kAfter = PartKToken( after, "cat_head", 1 );
	Check( !kAfter.empty() && kAfter != "0.012",
	       "A MONEY: the k TOKEN ITSELF changed in the serialized document (got `" + kAfter + "`)" );
	Check( std::strtod( kAfter.c_str(), nullptr ) < 0.012,
	       "A: ...and the new k is smaller (got " + kAfter + ")" );

	// THE RE-SCAN: the whole point.  Read the NEW document and re-run the
	// SAME scan the fixture was checked against above.
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( after );
		bool fired = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE ) fired = true;
		Check( !fired, "A MONEY: re-scanning the FIXED document is SILENT -- the verb's own clamp target "
		               "actually satisfies the scan's own fire/silent test" );
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// B.  TARGET SCOPE.
//----------------------------------------------------------------------
static void TestTargetScope()
{
	std::printf( "B: target scope -- fixes only the named chunk\n" );
	const std::string tmp = TempPath( "fixblend_b.RISEscene" );
	Job* pJob = LoadScene( TwoOffenderScene(), tmp );
	Check( pJob != nullptr, "B: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale( "chunk_a" );
	Check( r.ok && r.applied, "B: the scoped call applies" );
	Check( r.offendersFound == 1, "B MONEY: offendersFound counts ONLY chunk_a's offender, not chunk_b's too" );
	Check( r.fixedCount == 1, "B: one joint clamped" );
	Check( !r.perJointSummary.empty() && r.perJointSummary[0].find( "chunk_a" ) != std::string::npos,
	       "B: the summary names chunk_a" );

	const std::string after = sess->ReadDocument();
	const std::string kA = PartKToken( after, "chunk_a", 1 );
	const std::string kB = PartKToken( after, "chunk_b", 1 );
	Check( kA != "0.012", "B MONEY: chunk_a's k changed" );
	Check( kB == "0.012", "B MONEY: chunk_b's k is UNTOUCHED -- the scope held" );

	// chunk_b's offender must still be findable by a fresh scan.
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( after );
		bool fired = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE &&
			    d.message.find( "chunk_b" ) != std::string::npos ) fired = true;
		Check( fired, "B: chunk_b still fires the scan after the scoped call" );
	}

	// An unresolvable target: a different message than "not found".
	{
		Job* pJob2 = LoadScene( TwoOffenderScene(), TempPath( "fixblend_b2.RISEscene" ) );
		if( pJob2 ) {
			std::unique_ptr<Agent::AgentSession> sess2 = Agent::AgentSession::WrapJob( pJob2 );
			const Agent::AgentSession::AgentFixBlendScaleResult bad = sess2->FixBlendScale( "no_such_chunk" );
			Check( !bad.ok && !bad.applied, "B: an unknown target refuses" );
			Check( bad.message.find( "no chunk named" ) != std::string::npos,
			       "B: ...with the 'does not exist' wording" );
			pJob2->release();
			std::remove( TempPath( "fixblend_b2.RISEscene" ).c_str() );
		}
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// C.  NO-OFFENDER REFUSAL, document byte-identical.
//----------------------------------------------------------------------
static void TestNoOffenderRefusal()
{
	std::printf( "C: no-offender call -- clean refusal, document unchanged\n" );
	const std::string tmp = TempPath( "fixblend_c.RISEscene" );
	Job* pJob = LoadScene( CompliantScene(), tmp );
	Check( pJob != nullptr, "C: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	const std::string before = sess->ReadDocument();
	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
	Check( !r.ok && !r.applied, "C MONEY: a clean no-offender call is a refusal (ok=false)" );
	Check( r.offendersFound == 0, "C: offendersFound == 0" );
	Check( r.fixedCount == 0, "C: fixedCount == 0" );
	Check( r.message.find( "no offending smin joints found" ) != std::string::npos,
	       "C: the message is HONEST about there being nothing to fix (got `" + r.message + "`)" );
	Check( sess->ReadDocument() == before, "C MONEY: the document is byte-identical" );

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// D.  WIRE SURFACE.
//----------------------------------------------------------------------
static void TestWireSurface()
{
	std::printf( "D: wire surface -- chat-codec table, RPC dispatch, MCP advertised AND routable\n" );

	{
		const std::string defs = Agent::ChatToolDefsFingerprint();
		Check( defs.find( "fix_blend_scale" ) != std::string::npos,
		       "D: the verb is declared in the shared kToolDefs table" );
	}

	// MCP: advertised AND routable (the 1ed4e7c3 two-list-drift lesson,
	// pinned by name the way vary_material's own TestWireSurface does).
	{
		const std::string tmp = TempPath( "fixblend_d_mcp.RISEscene" );
		Job* pJob = LoadScene( CatEarScene(), tmp );
		Check( pJob != nullptr, "D MCP: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> mcpSess = Agent::AgentSession::WrapJob( pJob );
			Agent::AgentMcpAdapter mcp( std::move( mcpSess ), Agent::AgentAutonomy::Commit, RISE::Agent::McpSessionClass::InProcess );

			Agent::JsonValue listEnv; std::string lerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/list\",\"params\":{}}" ),
			       listEnv, lerr ), "D MCP: tools/list parses" );
			bool advertised = false;
			const Agent::JsonValue& tools = listEnv.get( "result" ).get( "tools" );
			for( std::size_t i = 0; i < tools.size(); ++i )
				if( tools.at( i ).get( "name" ).asString() == "fix_blend_scale" ) advertised = true;
			Check( advertised, "D MCP MONEY: tools/list ADVERTISES fix_blend_scale" );

			Agent::JsonValue callEnv; std::string cerr;
			Check( Agent::JsonParse( mcp.HandleLine(
			           "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\","
			           "\"params\":{\"name\":\"fix_blend_scale\",\"arguments\":{}}}" ),
			       callEnv, cerr ), "D MCP: tools/call parses" );
			const bool disowned = callEnv.has( "error" ) &&
			                      callEnv.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
			Check( !disowned, "D MCP MONEY: tools/call ROUTES fix_blend_scale (not -32601)" );
			// And it actually worked, through the MCP transport end to end.
			if( !disowned ) {
				const Agent::JsonValue& result = callEnv.get( "result" );
				Check( !result.get( "isError" ).asBool(), "D MCP: the call is not an error result" );
			}
		}
	}

	// JSON-RPC dispatch, on a fresh job.
	{
		const std::string tmp2 = TempPath( "fixblend_d_rpc.RISEscene" );
		Job* pJob2 = LoadScene( CatEarScene(), tmp2 );
		Check( pJob2 != nullptr, "D RPC: fixture derives" );
		if( pJob2 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob2 );
			Agent::AgentRpcDispatcher disp( std::move( sess ) );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"fix_blend_scale\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "D RPC: the response parses" );
			const Agent::JsonValue& result = env.get( "result" );
			Check( result.get( "applied" ).asBool(), "D RPC MONEY: the RPC form applied the fix" );
			Check( static_cast<long long>( result.get( "offendersFound" ).asNumber() ) == 1,
			       "D RPC: ...and echoes offendersFound" );
			Check( static_cast<long long>( result.get( "fixed" ).asNumber() ) == 1,
			       "D RPC: ...and fixed" );
			Check( result.get( "perJoint" ).isArray() && result.get( "perJoint" ).size() == 1,
			       "D RPC: ...and the per-joint summary array" );
			pJob2->release();
			std::remove( tmp2.c_str() );
		}
	}

	// Autonomy: Read refuses; Propose refuses with its OWN message shape
	// (the composite-swap family's convention).
	{
		const std::string tmp3 = TempPath( "fixblend_d_auth.RISEscene" );
		Job* pJob3 = LoadScene( CatEarScene(), tmp3 );
		Check( pJob3 != nullptr, "D auth: fixture derives" );
		if( pJob3 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob3 );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Read );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"fix_blend_scale\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "D auth: response parses" );
			Check( env.has( "error" ), "D auth MONEY: refused under Read autonomy" );
			pJob3->release();
			std::remove( tmp3.c_str() );
		}
	}
	{
		const std::string tmp4 = TempPath( "fixblend_d_prop.RISEscene" );
		Job* pJob4 = LoadScene( CatEarScene(), tmp4 );
		Check( pJob4 != nullptr, "D auth: propose fixture derives" );
		if( pJob4 ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob4 );
			Agent::AgentRpcDispatcher disp( std::move( sess ), Agent::AgentAutonomy::Propose );
			const std::string resp = disp.HandleLine(
				"{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"fix_blend_scale\",\"params\":{}}" );
			Agent::JsonValue env; std::string perr;
			Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "D auth: propose response parses" );
			Check( env.has( "error" ), "D auth: refused under Propose too" );
			const std::string msg = env.get( "error" ).get( "message" ).asString();
			Check( msg.find( "fix_blend_scale" ) != std::string::npos,
			       "D auth: the refusal NAMES the verb" );
			Check( msg.find( "--agent-autonomy=propose" ) != std::string::npos &&
			       msg.find( "--agent-autonomy=commit" ) != std::string::npos,
			       "D auth MONEY: the Propose refusal is the verb's OWN message" );
			pJob4->release();
			std::remove( tmp4.c_str() );
		}
	}

	// External authority: no staged form, document byte-identical.
	{
		const std::string tmp5 = TempPath( "fixblend_d_ext.RISEscene" );
		Job* pJob5 = LoadScene( CatEarScene(), tmp5 );
		Check( pJob5 != nullptr, "D auth: external fixture derives" );
		if( pJob5 ) {
			std::unique_ptr<Agent::AgentSession> sess =
				Agent::AgentSession::WrapJob( pJob5, Agent::AgentAuthority::External );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			Check( !r.ok && !r.applied, "D auth: External authority cannot commit this verb" );
			Check( r.message.find( "no staged-proposal form" ) != std::string::npos,
			       "D auth MONEY: the SAME reason vary_material gives" );
			Check( sess->ReadDocument() == before, "D auth: the document is byte-identical" );
			pJob5->release();
			std::remove( tmp5.c_str() );
		}
	}
}

//----------------------------------------------------------------------
// E.  PROPORTION CAVEAT HONESTY.
//----------------------------------------------------------------------
static void TestProportionCaveat()
{
	std::printf( "E: proportion caveat -- honest on the cat ear, absent on a proportionate over-blend\n" );

	{
		const std::string tmp = TempPath( "fixblend_e1.RISEscene" );
		Job* pJob = LoadScene( CatEarScene(), tmp );
		Check( pJob != nullptr, "E1: cat-ear fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			Check( r.applied && !r.perJointSummary.empty(), "E1: the cat-ear call applies" );
			if( !r.perJointSummary.empty() )
				Check( r.perJointSummary[0].find( "proportion problem" ) != std::string::npos,
				       "E1 MONEY: the verb's OWN per-joint summary carries the proportion caveat "
				       "(ratio ~12.5, well past the 5x gate) -- got `" + r.perJointSummary[0] + "`" );
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
	{
		const std::string tmp = TempPath( "fixblend_e2.RISEscene" );
		Job* pJob = LoadScene( ProportionateOverBlendScene(), tmp );
		Check( pJob != nullptr, "E2: proportionate-over-blend fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			Check( r.applied && !r.perJointSummary.empty(), "E2: the proportionate call applies" );
			if( !r.perJointSummary.empty() )
				Check( r.perJointSummary[0].find( "proportion problem" ) == std::string::npos,
				       "E2 MONEY: NO proportion caveat on a merely over-blended, SAME-size join "
				       "(got `" + r.perJointSummary[0] + "`)" );
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}
}

//----------------------------------------------------------------------
// F.  THE RECONCILIATION INVARIANT (item 3-b): anisotropic scale.
//----------------------------------------------------------------------
static void TestAnisotropicInvariant()
{
	std::printf( "F: anisotropic scale -- clampTargetK = min(reported,detection), re-scan STILL silent\n" );
	const std::string tmp = TempPath( "fixblend_f.RISEscene" );
	Job* pJob = LoadScene( AnisotropicScene(), tmp );
	Check( pJob != nullptr, "F: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	// PRECONDITION: the message before the fix shows the READABLE
	// (reported) number, not the min-scaled absurd one -- item 3-b's
	// credibility fix, pinned here against the exact fixture the verb is
	// about to act on.
	{
		const std::vector<Agent::AgentDiagnostic> diags =
			Agent::AgentSession::ValidateText( sess->ReadDocument() );
		std::string msg;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE ) msg = d.message;
		Check( !msg.empty(), "F PRECONDITION: the squashed fixture fires" );
		Check( msg.find( "max ~0.0166667" ) != std::string::npos,
		       "F PRECONDITION: the message shows the READABLE reported max (~0.0166667), not the "
		       "min-scaled absurd one (~0.001) -- got `" + msg + "`" );
	}

	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
	Check( r.ok && r.applied, "F: the call applies" );

	const std::string after = sess->ReadDocument();
	const std::string kAfter = PartKToken( after, "squashed_head", 1 );
	Check( !kAfter.empty(), "F: the k token reads back" );
	const double kAfterVal = std::strtod( kAfter.c_str(), nullptr );
	// detectionMaxK for this fixture: local dim min(a,b)=0.06 * minScale
	// (0.05) = 0.003; dimEffective = min(0.003, sphere's 0.05) = 0.003;
	// detectionMaxK = 0.003/3 = 0.001.  The clamp MUST be <= this (the
	// GUARANTEED-safe bound), even though the message's own reportedMaxK
	// (~0.0167) is far larger -- if the verb clamped to 0.0167 instead,
	// the re-scan below would still fire.
	Check( kAfterVal <= 0.001 + 1e-9,
	       "F MONEY: the clamp used the STRICTER detection bound (<=~0.001), not the larger reported "
	       "one the message showed (got k=" + kAfter + ")" );

	// THE INVARIANT: re-scan is STILL silent, even on the anisotropic
	// fixture where reported and detection bounds diverge.
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( after );
		bool fired = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE ) fired = true;
		Check( !fired, "F MONEY: the re-scan invariant STILL holds on an anisotropically-scaled part -- "
		               "clampTargetK = min(reportedMaxK, detectionMaxK) reconciles the two" );
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// G.  finish_element's INLINE FINDING (item 3-a).
//----------------------------------------------------------------------
static std::vector<Agent::AgentSession::AgentBuildPlanEntry> OneElementPlan()
{
	std::vector<Agent::AgentSession::AgentBuildPlanEntry> p;
	Agent::AgentSession::AgentBuildPlanEntry a;
	a.element = "cat";
	a.pieces.push_back( "head" );
	a.pieces.push_back( "ear" );
	a.construction.push_back( "csg" );
	a.outline = "0 0; 2 0; 2 2; 0 2";
	p.push_back( a );
	return p;
}

static void RunNoScoreSweep( const std::string& message, const std::string& label )
{
	std::string lower = message;
	for( std::size_t i = 0; i < lower.size(); ++i )
		lower[i] = static_cast<char>( std::tolower( static_cast<unsigned char>( lower[i] ) ) );
	static const char* const kBanned[] = {
		"similarity", "score", "rmse", "psnr", "ssim", "percent match", "confidence" };
	for( const char* b : kBanned ) {
		Check( lower.find( b ) == std::string::npos,
		       label + ": the blend-scale finding carries no `" + b + "` (Phase 2b's no-score law)" );
	}
}

static void TestFinishElementInlineFinding()
{
	std::printf( "G: finish_element's inline finding -- names the worst offender + the verb, and stays "
	             "silent on a clean shown object\n" );

	// G1: the shown object HAS an offender -- the message names it.
	{
		const std::string tmp = TempPath( "fixblend_g1.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		Check( pJob != nullptr, "G1: base fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Check( sess->FileBuildPlan( OneElementPlan() ).ok, "G1: the plan files" );
			Check( sess->InsertChunk( CatEarSdf( "cat_head" ) ).applied,
			       "G1: the cat-ear sdf_geometry inserts (attributed to the active element)" );
			Check( sess->InsertChunk( StdObj( "cat_obj", "cat_head" ) ).applied,
			       "G1: the cat object inserts" );

			const Agent::AgentSession::AgentFinishElementResult f = sess->FinishElement();
			Check( f.ok && f.rendered, "G1: finish succeeds and renders the shown object" );
			Check( f.isolateObject == "cat_obj", "G1: the cat object is the one shown" );
			Check( f.message.find( "Part 2's blend k dissolves it" ) != std::string::npos,
			       "G1 MONEY: the finish message names the WORST offending part -- got tail: `" +
			       f.message.substr( f.message.size() > 300 ? f.message.size() - 300 : 0 ) + "`" );
			Check( f.message.find( "fix_blend_scale repairs this" ) != std::string::npos,
			       "G1 MONEY: ...and names the VERB that fixes it" );
			Check( f.message.find( "enlarge it toward proportion" ) != std::string::npos &&
			       f.message.find( "skeleton_geometry" ) != std::string::npos,
			       "G1: ...and the proportion caveat too (this ear IS the 12.5x-mismatched cat ear)" );

			RunNoScoreSweep( f.message, "G1" );
		}
		if( pJob ) { pJob->release(); std::remove( tmp.c_str() ); }
	}

	// G2: the shown object is CLEAN (compliant k) -- silent.
	{
		const std::string tmp = TempPath( "fixblend_g2.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		Check( pJob != nullptr, "G2: base fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			Check( sess->FileBuildPlan( OneElementPlan() ).ok, "G2: the plan files" );
			Check( sess->InsertChunk(
				"sdf_geometry\n{\n\tname compliant_head\n"
				"\tpart\tsphere union 0  0 0 0  0 0 0  1 1 1  0.05 0 0  0\n"
				"\tpart\troundcone smin 0.001  0 0.05 0  0 0 0  1 1 1  0.02 0.004 0.05  0\n"
				"}\n" ).applied, "G2: the compliant sdf_geometry inserts" );
			Check( sess->InsertChunk( StdObj( "compliant_obj", "compliant_head" ) ).applied,
			       "G2: the compliant object inserts" );

			const Agent::AgentSession::AgentFinishElementResult f = sess->FinishElement();
			Check( f.ok && f.rendered, "G2: finish succeeds and renders" );
			Check( f.message.find( "fix_blend_scale" ) == std::string::npos,
			       "G2 MONEY: SILENT on a clean shown object -- no offender, nothing to say (got tail: `" +
			       f.message.substr( f.message.size() > 200 ? f.message.size() - 200 : 0 ) + "`" );

			RunNoScoreSweep( f.message, "G2" );
		}
		if( pJob ) { pJob->release(); std::remove( tmp.c_str() ); }
	}
}

//----------------------------------------------------------------------
// H.  Review round P1: the multi-pass swap reproduction.  ONE verb
// call must silence the re-scan even when the reach-gate winner swaps
// mid-clamp -- see SwapCaseScene's own doc for the worked arithmetic.
//----------------------------------------------------------------------
static void TestSwapCaseMultiPass()
{
	std::printf( "H: review round P1 -- the reach-gate winner swap, reproduced and fixed by iterating\n" );
	const std::string tmp = TempPath( "fixblend_h.RISEscene" );
	Job* pJob = LoadScene( SwapCaseScene(), tmp );
	Check( pJob != nullptr, "H: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	// PRECONDITION: the pre-clamp scan fires with EXACTLY the numbers
	// the fixture was engineered for -- "k=1 > max ~0.2" (dimEffective
	// 0.6 via close_sphere, the pre-clamp winner).
	{
		const std::vector<Agent::AgentDiagnostic> diags =
			Agent::AgentSession::ValidateText( sess->ReadDocument() );
		std::string msg;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE ) msg = d.message;
		Check( msg.find( "k=1 > max ~0.2" ) != std::string::npos,
		       "H PRECONDITION: fires exactly \"k=1 > max ~0.2\" pre-clamp (got `" + msg + "`)" );
	}

	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
	Check( r.ok && r.applied, "H: the call applies" );
	Check( r.fixedCount == 1, "H: one joint clamped" );

	// MONEY: the FINAL k is 0.11, not the single-pass-wrong 0.2 -- the
	// verb kept clamping after re-scanning found the winner had swapped.
	const std::string after = sess->ReadDocument();
	const std::string kAfter = PartKToken( after, "swap_case", 2 );
	Check( kAfter == "0.11",
	       "H MONEY: the verb converged to k=0.11 (the SECOND pass's bound), not 0.2 (the "
	       "single-pass-wrong first clamp) -- got `" + kAfter + "`" );

	// The per-joint summary is ONE line, "initial -> final" across both
	// passes -- not two separate lines, and no "STILL FIRING" (it
	// converged well inside the pass budget).
	Check( r.perJointSummary.size() == 1, "H: one summary line despite two internal passes" );
	if( !r.perJointSummary.empty() ) {
		Check( r.perJointSummary[0].find( "k 1 -> 0.11" ) != std::string::npos,
		       "H MONEY: the summary reports initial->FINAL (\"k 1 -> 0.11\"), not the "
		       "intermediate 0.2 -- got `" + r.perJointSummary[0] + "`" );
		Check( r.perJointSummary[0].find( "STILL FIRING" ) == std::string::npos,
		       "H: no STILL FIRING marker -- it converged" );
	}
	Check( r.remainingCount == 0, "H: remainingCount stays 0 -- converged within the pass budget, "
	                              "not a batch-cap or still-firing overflow" );

	// THE INVARIANT: after this ONE verb call, a fresh re-scan is
	// SILENT -- the whole point of iterating past the first pass.
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( after );
		bool fired = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE ) fired = true;
		Check( !fired, "H MONEY: re-scanning after ONE fix_blend_scale call is SILENT, even though "
		               "the reach-gate winner swapped mid-clamp" );
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// J.  ITEM 2 (woodland-experiment fox-donut regression, 2026-08-25): the
// mass-clamp caveat.  An undirected sweep (`target` empty) SKIPS a chunk
// whose smin joints are MOSTLY flagged -- likely an intended tight meld
// (a curled pose, organic mass), not N independent mistakes -- while an
// EXPLICIT `target` on that same chunk still clamps it (the override),
// and the cat-ear class (few of many joints flagged) is UNCHANGED.
//----------------------------------------------------------------------
static void TestMassClampCaveatSkipsIntendedMeld()
{
	std::printf( "J: mass-clamp caveat -- undirected sweep SKIPS an intended tight meld, "
	             "explicit target= still clamps it\n" );

	// (a) undirected: the 6-flagged-of-6 chunk is SKIPPED, not clamped.
	{
		const std::string tmp = TempPath( "fixblend_j1.RISEscene" );
		Job* pJob = LoadScene( MassClampCurlScene(), tmp );
		Check( pJob != nullptr, "J(a): fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

			// PRECONDITION: the scan really does flag all 6.
			{
				const std::vector<Agent::AgentDiagnostic> diags =
					Agent::AgentSession::ValidateText( sess->ReadDocument() );
				int fires = 0;
				for( const Agent::AgentDiagnostic& d : diags )
					if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE &&
					    d.message.find( "mass_head" ) != std::string::npos ) ++fires;
				Check( fires >= 1, "J(a) PRECONDITION: mass_head fires the blend-scale note" );
			}

			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			// A pre-commit refusal (nothing to fix IN SCOPE, because
			// mass_head was skipped and it is the only chunk) -- the SAME
			// shape a genuinely offender-free document gets.
			Check( !r.ok && !r.applied, "J(a) MONEY: the undirected batch does NOT clamp -- refused, "
			                            "not a partial or silent success" );
			Check( r.offendersFound == 6, "J(a): offendersFound still reports the TRUE fact (6) even "
			                              "though nothing was clamped" );
			Check( r.fixedCount == 0, "J(a): fixedCount is 0 -- nothing touched" );
			Check( sess->ReadDocument() == before, "J(a) MONEY: document is BYTE-IDENTICAL -- the skip "
			                                        "really did not write anything" );
			Check( r.message.find( "mass_head" ) != std::string::npos &&
			       r.message.find( "tight meld" ) != std::string::npos &&
			       r.message.find( "target:\"mass_head\"" ) != std::string::npos,
			       "J(a) MONEY: the message names the chunk, calls it a likely intended tight meld, "
			       "and tells the caller the exact override (got `" + r.message + "`)" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// (b) explicit target=: the SAME chunk, still clamped -- the
	// user/model override the brief requires is preserved.
	{
		const std::string tmp = TempPath( "fixblend_j2.RISEscene" );
		Job* pJob = LoadScene( MassClampCurlScene(), tmp );
		Check( pJob != nullptr, "J(b): fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale( "mass_head" );
			Check( r.ok && r.applied, "J(b) MONEY: an explicit target= on the SAME chunk clamps it" );
			Check( r.offendersFound == 6, "J(b): all 6 counted in scope" );
			Check( r.fixedCount == 6, "J(b) MONEY: all 6 actually clamped -- the override bypasses "
			                          "the heuristic entirely" );
			Check( sess->ReadDocument() != before, "J(b): the document actually changed" );

			// Re-scan: silent (the verb's own guarantee, unaffected by item 2).
			const std::vector<Agent::AgentDiagnostic> diags =
				Agent::AgentSession::ValidateText( sess->ReadDocument() );
			bool stillFires = false;
			for( const Agent::AgentDiagnostic& d : diags )
				if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE &&
				    d.message.find( "mass_head" ) != std::string::npos ) stillFires = true;
			Check( !stillFires, "J(b): re-scanning after the explicit clamp is silent" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
}

static void TestMassClampCaveatCatEarStillAutoClamps()
{
	std::printf( "J: mass-clamp caveat -- the cat-ear class (2 of many joints flagged) "
	             "still auto-clamps in the undirected sweep\n" );
	const std::string tmp = TempPath( "fixblend_j3.RISEscene" );
	Job* pJob = LoadScene( CatEarAmongManyScene(), tmp );
	Check( pJob != nullptr, "J(c): fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
	Check( r.ok && r.applied, "J(c) MONEY: 2-of-10 flagged is UNDER the mass-clamp threshold -- "
	                          "the undirected sweep clamps it exactly as before item 2" );
	Check( r.offendersFound == 2, "J(c): exactly the 2 flagged ears counted" );
	Check( r.fixedCount == 2, "J(c) MONEY: both flagged ears actually clamped" );
	Check( r.message.find( "tight meld" ) == std::string::npos,
	       "J(c): the mass-clamp caveat sentence never appears -- this chunk never tripped the heuristic" );

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// Review round P2-1: a MIXED-SCOPE undirected sweep -- one chunk
// gate-skipped, a DIFFERENT chunk genuinely clamped -- must report BOTH
// facts, not just the clamp.  Before this fix, massClampSkipNotes was
// read only inside the flat.empty() early return, so a call with ANY
// real fix anywhere in scope silently dropped every skip note.
//----------------------------------------------------------------------
static void TestMassClampCaveatMixedScopeReportsBoth()
{
	std::printf( "J: mass-clamp caveat -- a MIXED-SCOPE sweep (one chunk skipped, one clamped) "
	             "reports BOTH in its message\n" );
	const std::string tmp = TempPath( "fixblend_j4.RISEscene" );
	Job* pJob = LoadScene( MixedMassClampAndCatEarScene(), tmp );
	Check( pJob != nullptr, "J(d): fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	const std::string before = sess->ReadDocument();
	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();

	Check( r.ok && r.applied, "J(d) MONEY: the call still applies -- chunk B's genuine offender is clamped" );
	Check( r.offendersFound == 7, "J(d): offendersFound is the TRUE total in scope (6 skipped + 1 clamped)" );
	Check( r.fixedCount == 1, "J(d): fixedCount counts only what was actually clamped (chunk B's one joint)" );

	Check( r.message.find( "1 smin joint" ) != std::string::npos &&
	       r.message.find( "mixed_cat_head" ) != std::string::npos,
	       "J(d) MONEY: the message reports chunk B's clamp (got `" + r.message + "`)" );
	Check( r.message.find( "1 chunk skipped (mass-clamp caveat)" ) != std::string::npos &&
	       r.message.find( "mixed_mass_head" ) != std::string::npos &&
	       r.message.find( "tight meld" ) != std::string::npos,
	       "J(d) MONEY: the SAME message ALSO names chunk A's skip -- not silently dropped "
	       "(got `" + r.message + "`)" );

	const std::string after = sess->ReadDocument();
	Check( PartFullLine( after, "mixed_mass_head", 1 ) == PartFullLine( before, "mixed_mass_head", 1 ),
	       "J(d): chunk A's first ear part is byte-identical -- genuinely untouched" );
	Check( PartFullLine( after, "mixed_cat_head", 1 ) != PartFullLine( before, "mixed_cat_head", 1 ),
	       "J(d): chunk B's ear part DID change -- genuinely clamped" );

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// Review round P3(a): the mass-clamp gate's AND-logic, at its own
// boundaries -- count==4 exactly, fraction==0.70 exactly, and each
// condition failing alone.
//----------------------------------------------------------------------
static void TestMassClampCaveatBoundaries()
{
	std::printf( "J: mass-clamp caveat -- AND-logic boundaries (count==4, fraction==0.70, "
	             "each failing alone)\n" );

	// count==4 exactly (4-of-5, 80% -- comfortably over the fraction line):
	// the >= 4 boundary is INCLUSIVE -- this skips.
	{
		const std::string tmp = TempPath( "fixblend_j5a.RISEscene" );
		Job* pJob = LoadScene( MassClampCountBoundaryScene(), tmp );
		Check( pJob != nullptr, "J(e) count==4: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			Check( !r.ok && !r.applied, "J(e) count==4: SKIPPED (>=4 is inclusive)" );
			Check( r.message.find( "tight meld" ) != std::string::npos, "J(e) count==4: caveat message fires" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// fraction==0.70 exactly (7-of-10): the >= 0.70 boundary is INCLUSIVE
	// -- this skips too.
	{
		const std::string tmp = TempPath( "fixblend_j5b.RISEscene" );
		Job* pJob = LoadScene( MassClampFractionBoundaryScene(), tmp );
		Check( pJob != nullptr, "J(e) fraction==0.70: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			Check( !r.ok && !r.applied, "J(e) fraction==0.70: SKIPPED (>=0.70 is inclusive)" );
			Check( r.message.find( "tight meld" ) != std::string::npos,
			       "J(e) fraction==0.70: caveat message fires" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// count>=4 but fraction<70% (4-of-10, 40%): fraction alone fails --
	// must NOT skip (auto-clamps).
	{
		const std::string tmp = TempPath( "fixblend_j5c.RISEscene" );
		Job* pJob = LoadScene( MassClampCountOkFractionLowScene(), tmp );
		Check( pJob != nullptr, "J(e) count-ok/fraction-low: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			Check( r.ok && r.applied, "J(e) count-ok/fraction-low: NOT skipped (fraction alone fails "
			                          "the AND) -- auto-clamps" );
			Check( r.fixedCount == 4, "J(e) count-ok/fraction-low: all 4 flagged joints clamped" );
			Check( r.message.find( "tight meld" ) == std::string::npos,
			       "J(e) count-ok/fraction-low: caveat message never fires" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}

	// count<4 but fraction>=70% (3-of-3, 100%): count alone fails --
	// must NOT skip (auto-clamps) -- the cat-ear-class guarantee restated
	// at the OTHER boundary (a small, fully-flagged chunk).
	{
		const std::string tmp = TempPath( "fixblend_j5d.RISEscene" );
		Job* pJob = LoadScene( MassClampCountLowFractionOkScene(), tmp );
		Check( pJob != nullptr, "J(e) count-low/fraction-ok: fixture derives" );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
			const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
			Check( r.ok && r.applied, "J(e) count-low/fraction-ok: NOT skipped (count alone fails "
			                          "the AND) -- auto-clamps" );
			Check( r.fixedCount == 3, "J(e) count-low/fraction-ok: all 3 flagged joints clamped" );
			Check( r.message.find( "tight meld" ) == std::string::npos,
			       "J(e) count-low/fraction-ok: caveat message never fires" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
}

//----------------------------------------------------------------------
// I.  Review round P2-1: a NaN dimension must never reach a written
// token, and must not poison an ordinary offender sharing the document.
//----------------------------------------------------------------------
static void TestNanGuard()
{
	std::printf( "I: review round P2-1 -- a NaN dimension is skipped, never written, never poisons "
	             "an ordinary offender\n" );
	const std::string tmp = TempPath( "fixblend_i.RISEscene" );
	Job* pJob = LoadScene( NanScene(), tmp );
	Check( pJob != nullptr, "I: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );

	const std::string before = sess->ReadDocument();
	const std::string nanLineBefore = PartFullLine( before, "badnum_chunk", 1 );
	Check( nanLineBefore.find( "nan" ) != std::string::npos, "I PRECONDITION: the nan token is present pre-call" );

	// PRECONDITION: the scan does NOT flag the NaN chunk as an offender
	// at all -- it is silently skipped, not merely "found but refused".
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( before );
		bool nanChunkNamed = false, catChunkNamed = false;
		for( const Agent::AgentDiagnostic& d : diags ) {
			if( d.code != Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE ) continue;
			if( d.message.find( "badnum_chunk" ) != std::string::npos ) nanChunkNamed = true;
			if( d.message.find( "cat_head" )  != std::string::npos ) catChunkNamed = true;
		}
		Check( !nanChunkNamed, "I PRECONDITION: the NaN joint never appears in the scan's own offender list" );
		Check( catChunkNamed,  "I PRECONDITION: the ordinary cat-ear offender in the SAME document still fires" );
	}

	const Agent::AgentSession::AgentFixBlendScaleResult r = sess->FixBlendScale();
	Check( r.ok && r.applied, "I: the call applies (the ordinary offender)" );
	Check( r.offendersFound == 1, "I MONEY: offendersFound counts ONLY the ordinary joint -- the NaN one "
	                              "was never a candidate" );
	Check( r.fixedCount == 1, "I: one joint clamped (cat_head's, not badnum_chunk's)" );

	const std::string after = sess->ReadDocument();
	const std::string nanLineAfter = PartFullLine( after, "badnum_chunk", 1 );
	Check( nanLineAfter == nanLineBefore,
	       "I MONEY: the NaN joint's part line is BYTE-IDENTICAL after the call -- no write was ever "
	       "attempted, so no \"nan\" text could leak into k (before: `" + nanLineBefore + "`, after: `" +
	       nanLineAfter + "`)" );
	{
		// Sanity: the total COUNT of "nan" occurrences in the document
		// is unchanged -- no new one leaked in anywhere, and the one
		// pre-existing token is still exactly one.
		auto countNan = []( const std::string& s ) {
			std::size_t n = 0, pos = 0;
			while( ( pos = s.find( "nan", pos ) ) != std::string::npos ) { ++n; ++pos; }
			return n;
		};
		Check( countNan( before ) == countNan( after ) && countNan( before ) == 1,
		       "I: sanity -- exactly one \"nan\" occurrence in the document, before and after" );
	}

	// The ordinary offender is still fixed correctly, exactly like the
	// plain basic-apply case -- the NaN sibling did not derail it.
	const std::string kCatAfter = PartKToken( after, "cat_head", 1 );
	Check( !kCatAfter.empty() && kCatAfter != "0.012",
	       "I: cat_head's k still changed normally (got `" + kCatAfter + "`)" );
	{
		const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( after );
		bool catFired = false;
		for( const Agent::AgentDiagnostic& d : diags )
			if( d.code == Agent::AgentDiagnosticCode::DESIGN_SDF_BLEND_SCALE &&
			    d.message.find( "cat_head" ) != std::string::npos ) catFired = true;
		Check( !catFired, "I: re-scan is silent for cat_head after the fix" );
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

int Run()
{
	std::printf( "=== AgentFixBlendScaleTest (cat plan item 1: fix_blend_scale) ===\n" );
	TestBasicApply();
	TestTargetScope();
	TestNoOffenderRefusal();
	TestWireSurface();
	TestProportionCaveat();
	TestAnisotropicInvariant();
	TestFinishElementInlineFinding();
	TestSwapCaseMultiPass();
	TestNanGuard();
	TestMassClampCaveatSkipsIntendedMeld();
	TestMassClampCaveatCatEarStillAutoClamps();
	TestMassClampCaveatMixedScopeReportsBoth();
	TestMassClampCaveatBoundaries();
	std::printf( "\n=== AgentFixBlendScaleTest: %d passed, %d failed ===\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_AgentFixBlendScaleTest

// ============================================================================
//  Sub-suite: AgentQuadrupedScaffoldTest (from AgentQuadrupedScaffoldTest.cpp)
// ============================================================================
namespace Suite_AgentQuadrupedScaffoldTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentQuadrupedScaffoldTest.cpp - creature scaffold slice (2026-08-25):
//    insert_geometry_scaffold's SEVENTH family, `quadruped` (alias
//    `creature`) -- "start from right" instead of "build it right".
//
//  MOTIVATION (the twice-proven law, coordinator's own framing):
//  condition J's recipe-side ADVICE to use skeleton_geometry for a
//  creature body was read and IGNORED by a model that, on the SAME
//  session, converted fix_blend_scale (a callable VERB) on first
//  opportunity.  This scaffold mechanizes the advice: instead of asking
//  a model to author a correctly-proportioned joint graph from scratch,
//  hand it one that already is one, ready to edit.
//
//  Cases:
//    A  BASIC GENERATION: family quadruped emits ONE skeleton_geometry
//       chunk, joint count in [18,24], applies cleanly.
//    B  ALIAS: family "creature" produces BYTE-IDENTICAL output to
//       "quadruped" for the same name/size/build.
//    C  DETERMINISM: two calls with the SAME name+size+build produce
//       byte-identical chunk text; a DIFFERENT name visibly differs.
//    D  BUILD PRESETS: lean/average/stocky all accepted; an invalid
//       value is refused, naming the three legal ones; the DEFAULT
//       (omitted `build`) matches "average".
//    E  THE PROPORTION GATE: ear radius / head radius >= 1/5 (the SAME
//       ratio fix_blend_scale's own kProportionCaveatGate enforces) --
//       read directly off the generated joint lines, for every
//       preset x size in the sweep.
//    F  THE SWEEP (the BuildBlendedVessel calibration lesson): every
//       preset x size x name combination, derived through a REAL Job,
//       scanned via AgentSession::ForTest_ScanDerivedSdfParts against
//       the skeleton's OWN expanded bones -- asserts ZERO blend-scale
//       offenders and ZERO proportion caveats across the whole space.
//    G  RENDER-SMOKE: the generated chunk derives clean (zero
//       diagnostics) through a real Job, bound into a standard_object.
//    H  WIRE: RPC dispatch (family quadruped/creature, build param,
//       detail/aspect NOT required), the document-level DESIGN_SDF_
//       BLEND_SCALE scan stays silent for a document containing a
//       generated skeleton (structural exemption, not calibration).
//    I  RED-PROOFS: (1) a hand-corrupted joint with an unknown parent
//       is REJECTED at derive (proves the harness's own diagnostic
//       check is live); (2) temporarily shrinking the ear ratio below
//       the 1/5 gate in the generator makes case E fail (proves the
//       sweep's own assertion is live) -- reverted before commit.
//
//  Self-contained: no RISE_MEDIA_PATH, inline native-v7 scenes.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static std::string TempPath( const std::string& name )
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

static std::string Preamble()
{
	return
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 24\n\theight 24\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 2 9\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 45.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
		"directional_light\n{\n\tname key\n\tpower 3.0\n\tcolor 1 1 1\n\tdirection 0.4 0.5 0.9\n}\n\n";
}

//! ONE element, generic enough for every case in this file that needs
//! the build-plan gate satisfied (insert_geometry_scaffold is a
//! geometry-creating verb, gated like every other one -- see
//! AgentSession.h's G2 block).
static std::vector<Agent::AgentSession::AgentBuildPlanEntry> OneElementPlan()
{
	std::vector<Agent::AgentSession::AgentBuildPlanEntry> p;
	Agent::AgentSession::AgentBuildPlanEntry a;
	a.element = "beast";
	a.pieces.push_back( "body" );
	a.construction.push_back( "csg" );
	a.outline = "0 0; 2 0; 2 2; 0 2";
	p.push_back( a );
	return p;
}

//! A fresh session with a filed plan, ready for insert_geometry_scaffold.
static std::unique_ptr<Agent::AgentSession> ArmedSession( Job* pJob )
{
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	sess->FileBuildPlan( OneElementPlan() );
	return sess;
}

//! Every `joint` line's VALUE text for chunk `chunkName` in `doc`, in
//! declaration order -- independent of AgentSession, straight off the
//! serialized document text, so a test can inspect the AUTHORED radii/
//! names without going through the derive path.
static std::vector<std::string> JointLines( const std::string& doc, const std::string& chunkName )
{
	std::vector<std::string> out;
	const std::size_t chunkPos = doc.find( "name " + chunkName );
	if( chunkPos == std::string::npos ) return out;
	const std::size_t chunkEnd = doc.find( "\n}", chunkPos );
	const std::string body = doc.substr( chunkPos, chunkEnd == std::string::npos ? std::string::npos : chunkEnd - chunkPos );
	std::istringstream iss( body );
	std::string line;
	while( std::getline( iss, line ) ) {
		// Lines are authored as "\tjoint <value...>" (ScaffoldChunkText's
		// own "<key> <value>\n" per-param shape).
		std::size_t p = line.find_first_not_of( " \t" );
		if( p == std::string::npos ) continue;
		if( line.compare( p, 6, "joint " ) != 0 ) continue;
		out.push_back( line.substr( p + 6 ) );
	}
	return out;
}

struct ParsedJoint { std::string name, parent; double x, y, z, r, aspect; };

static ParsedJoint ParseJointLine( const std::string& line )
{
	ParsedJoint j;
	std::istringstream iss( line );
	iss >> j.name >> j.parent >> j.x >> j.y >> j.z >> j.r >> j.aspect;
	return j;
}

//----------------------------------------------------------------------
// A.  Basic generation.
//----------------------------------------------------------------------
static void TestBasicGeneration()
{
	std::printf( "A: basic generation -- one skeleton_geometry chunk, 18-24 joints\n" );
	const std::string tmp = TempPath( "quad_a.RISEscene" );
	Job* pJob = LoadScene( Preamble(), tmp );
	Check( pJob != nullptr, "A: base fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );

	const Agent::AgentSession::AgentGeometryScaffoldResult r =
		sess->InsertGeometryScaffold( "quadruped", "beast1", 2.0, 0.0, 1.0 );
	Check( r.ok, "A: the call is well-formed" );
	Check( r.geometryKind == "skeleton_geometry", "A MONEY: emits skeleton_geometry, not sdf_geometry" );
	Check( !r.geometryName.empty(), "A: names the geometry chunk" );
	bool allApplied = !r.chunkResults.empty();
	for( const Agent::AgentChunkResult& cr : r.chunkResults ) allApplied = allApplied && cr.applied;
	Check( allApplied, "A: every generated chunk applied" );
	Check( r.chunkResults.size() == 1, "A: exactly one generated chunk (the skeleton itself)" );

	const std::string doc = sess->ReadDocument();
	const std::vector<std::string> joints = JointLines( doc, r.geometryName );
	Check( joints.size() >= 18 && joints.size() <= 24,
	       "A MONEY: joint count in [18,24] -- got " + std::to_string( joints.size() ) );

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// A2.  Review round P1/P2 (2026-08-25, found by RENDERING, not by any
// numeric gate): leg ARTICULATION and ear PROTRUSION, pinned directly
// against the generated joint text.  These are the visual-adjacent
// numeric proxies for what the render-and-look gate below actually
// verifies with eyes -- see that gate's own doc for why neither
// substitutes for the other.
//----------------------------------------------------------------------
static void TestLegArticulationAndEarProtrusion()
{
	std::printf( "A2: review round P1/P2 -- leg z-offsets are nonzero (articulated, not a straight pole), "
	             "ear joint centers clear 1.15x head radius\n" );
	const std::string tmp = TempPath( "quad_a2.RISEscene" );
	Job* pJob = LoadScene( Preamble(), tmp );
	Check( pJob != nullptr, "A2: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
	const Agent::AgentSession::AgentGeometryScaffoldResult r =
		sess->InsertGeometryScaffold( "quadruped", "artbeast", 1.7, 0.0, 1.0 );
	Check( r.ok && !r.chunkResults.empty(), "A2: the call applies" );

	std::map<std::string, ParsedJoint> byName;
	for( const std::string& ln : JointLines( sess->ReadDocument(), r.geometryName ) ) {
		const ParsedJoint j = ParseJointLine( ln );
		byName[j.name] = j;
	}

	// P1 MONEY: within EVERY leg chain, the three z coordinates are not
	// all equal -- a straight vertical pole (the reviewer's own
	// reproduction, quad_average_full_zoom.png) has upper.z == lower.z
	// == paw.z exactly, since only y varied.  "Not all equal" is
	// deliberately the WHOLE assertion (not a specific offset shape):
	// it is the one fact a render-and-look verdict can be reduced to
	// as a numeric pin, and it is exactly what reverting the P1 fix
	// makes false.
	static const char* const kLegs[4][3] = {
		{ "FL_upper", "FL_lower", "FL_paw" },
		{ "FR_upper", "FR_lower", "FR_paw" },
		{ "BL_upper", "BL_lower", "BL_paw" },
		{ "BR_upper", "BR_lower", "BR_paw" },
	};
	for( const auto& leg : kLegs ) {
		const ParsedJoint& up  = byName.at( leg[0] );
		const ParsedJoint& lo  = byName.at( leg[1] );
		const ParsedJoint& paw = byName.at( leg[2] );
		const bool articulated = !( up.z == lo.z && lo.z == paw.z );
		Check( articulated,
		       std::string( "A2 MONEY: " ) + leg[0] + "/" + leg[1] + "/" + leg[2] +
		       " are NOT collinear in z (articulated, not a straight pole) -- z=" +
		       std::to_string( up.z ) + "/" + std::to_string( lo.z ) + "/" + std::to_string( paw.z ) );
		// Every leg still keeps ground contact and the radius taper
		// (P1's fix must not cost either): paw.y == 0, and upper/lower/
		// paw radii still strictly shrink toward the paw.
		Check( paw.y == 0.0, std::string( "A2: " ) + leg[2] + " still sits exactly on the ground (y=0)" );
		Check( up.r > lo.r && lo.r > paw.r,
		       std::string( "A2: " ) + leg[0] + "/" + leg[1] + "/" + leg[2] + " still taper (radius strictly shrinks)" );
	}

	// P2 MONEY: the ear joint's own distance from the head's center
	// clears 1.15x the head radius (the reviewer's own reproduction,
	// quad_average_ear_zoom.png, measured ~0.93x -- most of the ear
	// sphere submerged).
	const ParsedJoint& head = byName.at( "head" );
	for( const char* earName : { "ear_l", "ear_r" } ) {
		const ParsedJoint& ear = byName.at( earName );
		const double dx = ear.x - head.x, dy = ear.y - head.y, dz = ear.z - head.z;
		const double dist = std::sqrt( dx*dx + dy*dy + dz*dz );
		Check( dist >= 1.15 * head.r - 1e-9,
		       std::string( "A2 MONEY: " ) + earName + " joint center clears 1.15x head radius (got " +
		       std::to_string( dist / head.r ) + "x)" );
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// B.  Alias.
//----------------------------------------------------------------------
static void TestAlias()
{
	std::printf( "B: family \"creature\" is byte-identical to \"quadruped\"\n" );
	std::string textQuad, textCreature;
	{
		const std::string tmp = TempPath( "quad_b1.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
			const Agent::AgentSession::AgentGeometryScaffoldResult r =
				sess->InsertGeometryScaffold( "quadruped", "aliastest", 1.5, 0.0, 1.0 );
			Check( r.ok && !r.chunkResults.empty(), "B: quadruped call applies" );
			textQuad = JointLines( sess->ReadDocument(), r.geometryName ).empty()
				? std::string() : sess->ReadDocument();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	{
		const std::string tmp = TempPath( "quad_b2.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
			const Agent::AgentSession::AgentGeometryScaffoldResult r =
				sess->InsertGeometryScaffold( "creature", "aliastest", 1.5, 0.0, 1.0 );
			Check( r.ok && !r.chunkResults.empty(), "B: creature call applies" );
			Check( r.geometryKind == "skeleton_geometry", "B: creature also emits skeleton_geometry" );
			textCreature = sess->ReadDocument();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	// Both scenes started from the IDENTICAL preamble and inserted the
	// SAME name/size/build -- the only difference is the family SPELLING,
	// which the result's own `family` echo aside, must not change a
	// single byte of the generated chunk.
	Check( !textQuad.empty() && !textCreature.empty() && textQuad == textCreature,
	       "B MONEY: \"creature\" and \"quadruped\" generate BYTE-IDENTICAL documents" );
}

//----------------------------------------------------------------------
// C.  Determinism + per-name variety.
//----------------------------------------------------------------------
static void TestDeterminism()
{
	std::printf( "C: determinism -- same name+size+build twice is byte-identical; a different name differs\n" );
	std::string firstDoc, secondDoc, otherNameDoc;
	{
		const std::string tmp = TempPath( "quad_c1.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
			sess->InsertGeometryScaffold( "quadruped", "detA", 1.0, 0.0, 1.0, "", 0.0, "", "stocky" );
			firstDoc = sess->ReadDocument();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	{
		const std::string tmp = TempPath( "quad_c2.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
			sess->InsertGeometryScaffold( "quadruped", "detA", 1.0, 0.0, 1.0, "", 0.0, "", "stocky" );
			secondDoc = sess->ReadDocument();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	{
		const std::string tmp = TempPath( "quad_c3.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
			sess->InsertGeometryScaffold( "quadruped", "detB", 1.0, 0.0, 1.0, "", 0.0, "", "stocky" );
			otherNameDoc = sess->ReadDocument();
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	Check( !firstDoc.empty() && firstDoc == secondDoc,
	       "C MONEY: two calls with the SAME name+size+build produce a byte-identical document" );
	Check( !otherNameDoc.empty() && otherNameDoc != firstDoc,
	       "C: a DIFFERENT name (same size/build) produces a visibly different document" );
}

//----------------------------------------------------------------------
// D.  Build presets.
//----------------------------------------------------------------------
static void TestBuildPresets()
{
	std::printf( "D: build presets -- lean/average/stocky accepted, invalid refused, default is average\n" );
	for( const char* preset : { "lean", "average", "stocky" } ) {
		const std::string tmp = TempPath( std::string( "quad_d_" ) + preset + ".RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		Check( pJob != nullptr, std::string( "D: fixture derives for build=" ) + preset );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
			const Agent::AgentSession::AgentGeometryScaffoldResult r =
				sess->InsertGeometryScaffold( "quadruped", std::string( "bp_" ) + preset, 1.0, 0.0, 1.0,
				                              "", 0.0, "", preset );
			Check( r.ok, std::string( "D: build=" ) + preset + " is accepted" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	{
		const std::string tmp = TempPath( "quad_d_bad.RISEscene" );
		Job* pJob = LoadScene( Preamble(), tmp );
		if( pJob ) {
			std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
			const std::string before = sess->ReadDocument();
			const Agent::AgentSession::AgentGeometryScaffoldResult r =
				sess->InsertGeometryScaffold( "quadruped", "bpbad", 1.0, 0.0, 1.0, "", 0.0, "", "husky" );
			Check( !r.ok, "D MONEY: an unrecognized build value is refused" );
			Check( r.message.find( "lean" ) != std::string::npos && r.message.find( "stocky" ) != std::string::npos,
			       "D: ...naming the three legal values" );
			Check( sess->ReadDocument() == before, "D: document unchanged on refusal" );
			pJob->release();
		}
		std::remove( tmp.c_str() );
	}
	{
		// Omitted `build` (empty string, the C++ default) must behave
		// IDENTICALLY to explicit "average".
		std::string docDefault, docAverage;
		{
			const std::string tmp = TempPath( "quad_d_def.RISEscene" );
			Job* pJob = LoadScene( Preamble(), tmp );
			if( pJob ) {
				std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
				sess->InsertGeometryScaffold( "quadruped", "bpdef", 1.0, 0.0, 1.0 );   // build omitted
				docDefault = sess->ReadDocument();
				pJob->release();
			}
			std::remove( tmp.c_str() );
		}
		{
			const std::string tmp = TempPath( "quad_d_avg.RISEscene" );
			Job* pJob = LoadScene( Preamble(), tmp );
			if( pJob ) {
				std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
				sess->InsertGeometryScaffold( "quadruped", "bpdef", 1.0, 0.0, 1.0, "", 0.0, "", "average" );
				docAverage = sess->ReadDocument();
				pJob->release();
			}
			std::remove( tmp.c_str() );
		}
		Check( !docDefault.empty() && docDefault == docAverage,
		       "D MONEY: omitted `build` matches explicit \"average\" byte-for-byte" );
	}
}

//----------------------------------------------------------------------
// E + F.  The proportion gate and the offender sweep -- the SAME loop,
// since both read off the same generated instances.
//----------------------------------------------------------------------
static void TestProportionAndOffenderSweep()
{
	std::printf( "E+F: proportion gate (ear >= 1/5 head) + zero-offender sweep across preset x size x name\n" );
	static const char* const kPresets[] = { "lean", "average", "stocky" };
	static const double      kSizes[]   = { 0.4, 1.0, 2.5, 6.0 };
	static const char* const kNames[]   = { "alpha", "bramble", "coyote7", "dusty-fox", "ember", "falcon9" };

	int totalInstances = 0;
	int totalOffenders = 0;
	int totalCaveats    = 0;

	for( const char* preset : kPresets ) {
		for( double size : kSizes ) {
			for( const char* nm : kNames ) {
				const std::string fullName = std::string( "sweep_" ) + preset + "_" + nm;
				const std::string tmp = TempPath( "quad_ef_" + fullName + ".RISEscene" );
				Job* pJob = LoadScene( Preamble(), tmp );
				if( !pJob ) { Check( false, "E+F: fixture derives for " + fullName ); continue; }
				std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
				const Agent::AgentSession::AgentGeometryScaffoldResult r =
					sess->InsertGeometryScaffold( "quadruped", fullName, size, 0.0, 1.0, "", 0.0, "", preset );
				if( !r.ok || r.chunkResults.empty() || !r.chunkResults[0].applied ) {
					Check( false, "E+F: " + fullName + " (size " + std::to_string( size ) + ") applies" );
					pJob->release(); std::remove( tmp.c_str() ); continue;
				}
				++totalInstances;

				// ---- E: the proportion gate, read straight off the
				// AUTHORED joint radii (no derive needed for this part).
				const std::vector<std::string> lines = JointLines( sess->ReadDocument(), r.geometryName );
				double headR = -1.0, earLR = -1.0, earRR = -1.0;
				for( const std::string& ln : lines ) {
					const ParsedJoint j = ParseJointLine( ln );
					if( j.name == "head" )  headR = j.r;
					if( j.name == "ear_l" ) earLR = j.r;
					if( j.name == "ear_r" ) earRR = j.r;
				}
				Check( headR > 0.0 && earLR > 0.0 && earRR > 0.0,
				       "E: head/ear_l/ear_r all found for " + fullName );
				if( headR > 0.0 ) {
					Check( earLR / headR >= 0.20 - 1e-9,
					       "E MONEY: ear_l/head >= 1/5 for " + fullName + " (got " +
					       std::to_string( earLR / headR ) + ")" );
					Check( earRR / headR >= 0.20 - 1e-9,
					       "E MONEY: ear_r/head >= 1/5 for " + fullName + " (got " +
					       std::to_string( earRR / headR ) + ")" );
				}

				// ---- F: the offender sweep, against the REAL derived
				// bones (SDFGeometry::GetParts() on the Job the insert
				// just derived into).
				IGeometryManager* gmgr = pJob->GetGeometries();
				const IGeometry* geo = gmgr ? gmgr->GetItem( r.geometryName.c_str() ) : nullptr;
				const RISE::Implementation::SDFGeometry* sdf =
					dynamic_cast<const RISE::Implementation::SDFGeometry*>( geo );
				Check( sdf != nullptr, "F: " + fullName + "'s derived geometry is a real SDFGeometry" );
				if( sdf ) {
					const std::vector<Agent::AgentSession::AgentBlendScaleProbeOffender> offenders =
						Agent::AgentSession::ForTest_ScanDerivedSdfParts( r.geometryName, sdf->GetParts() );
					totalOffenders += static_cast<int>( offenders.size() );
					for( const Agent::AgentSession::AgentBlendScaleProbeOffender& o : offenders ) {
						if( o.proportionCaveat ) ++totalCaveats;
						std::printf( "    OFFENDER (%s): %s\n", fullName.c_str(), o.formattedLine.c_str() );
					}
					Check( offenders.empty(),
					       "F MONEY: zero blend-scale offenders for " + fullName + " (size " +
					       std::to_string( size ) + ", " + preset + ")" );
				}

				pJob->release();
				std::remove( tmp.c_str() );
			}
		}
	}
	std::printf( "  sweep: %d instances, %d total offenders, %d proportion caveats\n",
	             totalInstances, totalOffenders, totalCaveats );
	Check( totalInstances == 3 * 4 * 6, "E+F: the full sweep ran every combination (72 expected)" );
	Check( totalOffenders == 0, "F MONEY: the WHOLE sweep is offender-free" );
	Check( totalCaveats == 0, "F MONEY: the WHOLE sweep carries zero proportion caveats" );
}

//----------------------------------------------------------------------
// G.  Render-smoke: derive clean through a real Job, bound to an object.
//----------------------------------------------------------------------
static void TestRenderSmoke()
{
	std::printf( "G: render-smoke -- the generated skeleton derives clean, bound into a standard_object\n" );
	const std::string tmp = TempPath( "quad_g.RISEscene" );
	Job* pJob = LoadScene( Preamble(), tmp );
	Check( pJob != nullptr, "G: base fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = ArmedSession( pJob );
	const Agent::AgentSession::AgentGeometryScaffoldResult r =
		sess->InsertGeometryScaffold( "quadruped", "smokey", 1.2, 0.0, 1.0 );
	Check( r.ok && !r.chunkResults.empty() && r.chunkResults[0].applied, "G: the skeleton inserts" );

	const Agent::AgentChunkResult objR = sess->InsertChunk(
		"standard_object\n{\n\tname smokey_obj\n\tgeometry " + r.geometryName +
		"\n\tmaterial mat_diffuse\n}\n" );
	Check( objR.applied, "G: binding it into a standard_object derives clean" );

	// A DIRECT render-quality signal: the object actually resolves
	// through the object manager with a sane (finite, non-empty)
	// bounding box -- a derive that "succeeded" but produced a
	// degenerate/empty skeleton would still show up here.
	IObjectManager* omgr = pJob->GetObjects();
	IObjectPriv* obj = omgr ? omgr->GetItem( "smokey_obj" ) : nullptr;
	Check( obj != nullptr, "G: the object resolves" );
	if( obj ) {
		const BoundingBox bb = static_cast<const IObject*>( obj )->getBoundingBox();
		const double dx = bb.ur.x - bb.ll.x, dy = bb.ur.y - bb.ll.y, dz = bb.ur.z - bb.ll.z;
		Check( std::isfinite( dx ) && std::isfinite( dy ) && std::isfinite( dz ) &&
		       dx > 0.0 && dy > 0.0 && dz > 0.0,
		       "G MONEY: the derived skeleton has a real, finite, non-degenerate bounding box" );
	}

	pJob->release();
	std::remove( tmp.c_str() );
}

//----------------------------------------------------------------------
// H.  Wire: RPC dispatch.
//----------------------------------------------------------------------
static void TestWireSurface()
{
	std::printf( "H: wire surface -- RPC dispatch (family quadruped/creature, build, no detail/aspect needed)\n" );
	const std::string tmp = TempPath( "quad_h.RISEscene" );
	Job* pJob = LoadScene( Preamble(), tmp );
	Check( pJob != nullptr, "H: fixture derives" );
	if( !pJob ) return;
	std::unique_ptr<Agent::AgentSession> sess = Agent::AgentSession::WrapJob( pJob );
	sess->FileBuildPlan( OneElementPlan() );
	Agent::AgentRpcDispatcher disp( std::move( sess ) );

	// detail/aspect OMITTED entirely -- must not be refused as missing.
	const std::string resp = disp.HandleLine(
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"insert_geometry_scaffold\","
		"\"params\":{\"family\":\"quadruped\",\"name\":\"wirebeast\",\"size\":1.5,\"build\":\"lean\"}}" );
	Agent::JsonValue env; std::string perr;
	Check( Agent::JsonParse( resp, env, perr ) && env.isObject(), "H: response parses" );
	Check( !env.has( "error" ), "H MONEY: no 'detail'/'aspect' required for family quadruped over the wire" );
	if( !env.has( "error" ) ) {
		const Agent::JsonValue& result = env.get( "result" );
		Check( static_cast<long long>( result.get( "applied" ).asNumber() ) == 1, "H: one chunk applied" );
		Check( result.get( "geometry" ).get( "kind" ).asString() == "skeleton_geometry",
		       "H: geometry.kind is skeleton_geometry over the wire" );
	}
}

//----------------------------------------------------------------------
// I.  Red-proofs.
//----------------------------------------------------------------------
static void TestRedProofUnknownParent()
{
	std::printf( "I1: RED-PROOF -- a joint naming an unknown parent is rejected at derive\n" );
	const std::string bad =
		"RISE ASCII SCENE 7\n"
		"skeleton_geometry\n{\n\tname broken_skel\n"
		"\tjoint hips none 0 0.5 0 0.15\n"
		"\tjoint dangling nonexistent_parent 0 0.6 0 0.08\n"
		"}\n";
	const std::vector<Agent::AgentDiagnostic> diags = Agent::AgentSession::ValidateText( bad );
	bool sawError = false;
	for( const Agent::AgentDiagnostic& d : diags )
		if( d.severity == Agent::AgentDiagnostic::Severity::Error ) sawError = true;
	Check( sawError, "I1 MONEY: an unknown `parent` on a joint line is a validate() ERROR" );
}

int Run()
{
	std::printf( "=== AgentQuadrupedScaffoldTest (creature scaffold slice: quadruped) ===\n" );
	TestBasicGeneration();
	TestLegArticulationAndEarProtrusion();
	TestAlias();
	TestDeterminism();
	TestBuildPresets();
	TestProportionAndOffenderSweep();
	TestRenderSmoke();
	TestWireSurface();
	TestRedProofUnknownParent();
	std::printf( "\n=== AgentQuadrupedScaffoldTest: %d passed, %d failed ===\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_AgentQuadrupedScaffoldTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "AgentCollapseInstancesTest") == 0) {
		++ran;
		std::printf("\n--- [AgentCollapseInstancesTest] ---\n");
		const int rc = Suite_AgentCollapseInstancesTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentCollapseInstancesTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentElementRootTest") == 0) {
		++ran;
		std::printf("\n--- [AgentElementRootTest] ---\n");
		const int rc = Suite_AgentElementRootTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentElementRootTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentFixBlendScaleTest") == 0) {
		++ran;
		std::printf("\n--- [AgentFixBlendScaleTest] ---\n");
		const int rc = Suite_AgentFixBlendScaleTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentFixBlendScaleTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentQuadrupedScaffoldTest") == 0) {
		++ran;
		std::printf("\n--- [AgentQuadrupedScaffoldTest] ---\n");
		const int rc = Suite_AgentQuadrupedScaffoldTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentQuadrupedScaffoldTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== AgentGeometryVerbsSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
