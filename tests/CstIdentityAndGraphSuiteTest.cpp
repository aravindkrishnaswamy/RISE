//////////////////////////////////////////////////////////////////////
//
//  CstIdentityAndGraphSuiteTest.cpp
//  Consolidated CST identity, incremental safety, maintained graph, override edit, and rename tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Cst/Cst.h"
#include <string>
#include <vector>
#include <algorithm>
#include "CstRenderEquivalence.h"      // Job, DumpJob
#include "CstRenderEquivalence.h"
#include <cmath>
#include <cstdlib>
#include "TestTempDir.h"
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>			// getpid() -- per-process temp scene filenames
#endif
#include "../src/Library/Job.h"
#include <fstream>

// ============================================================================
//  Sub-suite: CstIdentityTest (from CstIdentityTest.cpp)
// ============================================================================
namespace Suite_CstIdentityTest {
//////////////////////////////////////////////////////////////////////
//
//  CstIdentityTest.cpp - transfer-gate item 4: NodeId identity + name-path
//  addressing (the name-path half of the counted lookup; the byte-offset half
//  is item 3).
//
//  Proves the item-3 review's acceptance bar for item 4:
//   * a SEPARATE persistent identity side-map (occurrence -> NodeId), NOT a
//     field on the green/seq node -- so a NodeId is NOT derivable from content:
//     a value edit changes the green node yet the id at that slot persists;
//   * name-path resolution is COUNTED and O(log N) (a balanced name index), not
//     an O(N) scan;
//   * identity survives a value edit (the unchanged chunk keeps its id) AND an
//     insert/erase index shift (position moves; the NodeId moves WITH its item);
//   * a within-chunk descent resolves a byte offset to the Param-in-chunk (the
//     "edit geometry/s.radius" path);
//   * reparse re-matches by content-key: a value edit keeps its id, a reorder of
//     distinct chunks keeps ids regardless of position, a RENAME of a unique-of-type
//     chunk KEEPS its id (lineage survives rename + reparse, D9/D44); only a
//     genuinely-ambiguous row is invalidated rather than position-remapped (D9/D15).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;

static int g_pass = 0, g_fail = 0;
static void Check( bool cond, const char* what ) { if( cond ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", what ); } }
static int CeilLog2( int n ) { int b = 0; while( (1 << b) < n ) ++b; return b; }

// An N-sphere scene (header strays + N uniquely-named chunks), as in the item-3
// cost test: items are [RISE, ASCII, SCENE, 6, chunk s0, ... chunk s(N-1)].
static std::string SceneN( int n )
{
	std::string s = "RISE ASCII SCENE 7\n";
	for( int i = 0; i < n; ++i )
		s += "sphere_geometry\n{\nname s" + std::to_string(i) + "\nradius 0." + std::to_string(100 + i) + "\n}\n";
	return s;
}
static Cst::NodeRef FirstChunk( const std::string& src )
{
	Cst::Document d = Cst::ParseToCst( src );
	Cst::NodeRef item; size_t start = 0; int v = 0;
	Cst::DocItemAtByteOffset( d, 0, &item, &start, &v );
	return item;
}
static Cst::NodeRef MakeSphere( const std::string& name, const std::string& radius )
{
	return FirstChunk( "sphere_geometry\n{\nname " + name + "\nradius " + radius + "\n}\n" );
}
static int ChunkIndexAt( const Cst::Document& d, const std::string& scene, const std::string& needle )
{
	size_t off = scene.find( needle );
	Cst::NodeRef it; size_t st = 0; int v = 0;
	return Cst::DocItemAtByteOffset( d, off, &it, &st, &v );
}

int Run()
{
	std::printf( "CstIdentityTest -- transfer-gate item 4 (NodeId identity + name-path addressing)\n" );

	// ============================================================
	// [name] name-path resolution is COUNTED and O(log N), not O(N).
	// ============================================================
	const int Ns[] = { 8, 64, 512 };
	for( int N : Ns ) {
		const std::string scene = SceneN( N );
		Cst::Document doc = Cst::ParseToCst( scene );
		char m[128];

		int v = 0;
		Cst::NodeId id = Cst::DocFindByName( doc, "sphere_geometry/s" + std::to_string(N/2), &v );
		std::snprintf( m, sizeof(m), "N=%d: name-path resolves to a NodeId", N );
		Check( id != 0, m );

		const int bound = 3 * ( CeilLog2(N) + 1 );   // byName has N entries
		std::snprintf( m, sizeof(m), "N=%d: name lookup visits %d <= ~3*log2(N)=%d (NOT O(N)=%d)", N, v, bound, N );
		Check( v > 0 && v <= bound, m );

		int vm = 0;
		std::snprintf( m, sizeof(m), "N=%d: unknown name-path resolves to 0", N );
		Check( Cst::DocFindByName( doc, "sphere_geometry/nope", &vm ) == 0, m );

		std::printf( "  N=%4d  byName entries=%d  findVisits=%d  bound=%d\n", N, N, v, bound );

		// worst-case over ALL keys, not just the midpoint (a degenerate tree could
		// hide behind a shallow midpoint), and prove sub-linearity at scale.
		int maxV = 0;
		for( int k = 0; k < N; ++k ) {
			int vk = 0; Cst::DocFindByName( doc, "sphere_geometry/s" + std::to_string(k), &vk );
			if( vk > maxV ) maxV = vk;
		}
		std::snprintf( m, sizeof(m), "N=%d: worst-case name lookup over all keys = %d <= bound %d", N, maxV, bound );
		Check( maxV > 0 && maxV <= bound, m );
		std::snprintf( m, sizeof(m), "N=%d: name index sub-linear at scale (not a degenerate list)", N );
		Check( N < 64 || maxV * 2 < N, m );
	}

	// ============================================================
	// [side-map] identity is a SEPARATE side-map: a value edit changes the green
	// node at a slot, yet the NodeId at that slot persists (id is NOT content).
	// ============================================================
	{
		const std::string scene = SceneN( 8 );
		Cst::Document doc = Cst::ParseToCst( scene );
		const int i4 = ChunkIndexAt( doc, scene, "name s4" );
		Cst::NodeId id4 = Cst::DocNodeIdAt( doc, i4 );
		Check( id4 != 0, "[side-map] the chunk at the slot has a NodeId" );

		Cst::Document doc2 = Cst::DocReplaceItem( doc, i4, MakeSphere( "s4", "9.9" ) );   // same name, NEW green node
		Check( Cst::SerializeCst(doc2) != scene, "[side-map] the value edit changed the document bytes (green node differs)" );
		Check( Cst::DocNodeIdAt( doc2, i4 ) == id4, "[side-map] yet the NodeId at the slot persists -> identity is a side-map, not green-derived" );
		Check( Cst::DocFindByName( doc2, "sphere_geometry/s4" ) == id4, "[side-map] the name index still maps s4 to the same id" );

		// siblings keep their ids too (only the edited slot's green node changed)
		const int i3 = ChunkIndexAt( doc, scene, "name s3" );
		Cst::NodeId id3 = Cst::DocNodeIdAt( doc, i3 );
		Check( Cst::DocNodeIdAt( doc2, i3 ) == id3, "[side-map] a sibling's NodeId is unchanged by the edit" );
	}

	// ============================================================
	// [insert] insert shifts positions; the NodeId moves WITH its item. A durable
	// NodeId ref still resolves; the inserted item gets a fresh id.
	// ============================================================
	{
		const std::string scene = SceneN( 8 );
		Cst::Document doc = Cst::ParseToCst( scene );
		const int i4 = ChunkIndexAt( doc, scene, "name s4" );
		Cst::NodeId id4 = Cst::DocNodeIdAt( doc, i4 );
		const Cst::NodeId freshExpected = doc.nextId;

		Cst::Document doc2 = Cst::DocInsertItem( doc, 0, MakeSphere( "ins", "0.5" ) );   // insert at the very front
		Check( Cst::DocItemCount(doc2) == Cst::DocItemCount(doc) + 1, "[insert] item count grows by one" );
		Check( Cst::DocNodeIdAt( doc2, i4 + 1 ) == id4, "[insert] s4 shifted to index+1, carrying its NodeId (position moved, identity did not)" );

		Cst::NodeRef it; int pos = Cst::DocIndexOfNodeId( doc2, id4, &it );
		Check( pos == i4 + 1 && it, "[insert] durable NodeId ref resolves to the shifted position" );
		Check( Cst::DocFindByName( doc2, "sphere_geometry/s4" ) == id4, "[insert] name index survived the insert (s4 -> same id)" );
		Check( Cst::DocFindByName( doc2, "sphere_geometry/ins" ) != 0, "[insert] the inserted chunk is findable by name" );

		Cst::NodeId insId = Cst::DocNodeIdAt( doc2, 0 );
		Check( insId == freshExpected, "[insert] the inserted item got a fresh id (== old nextId)" );
		Check( Cst::DocIndexOfNodeId( doc, insId, nullptr ) == -1, "[insert] that fresh id did not exist in the old document" );
	}

	// ============================================================
	// [erase] erase shifts positions down; the NodeId moves with its item; the
	// name index drops the erased name.
	// ============================================================
	{
		const std::string scene = SceneN( 8 );
		Cst::Document doc = Cst::ParseToCst( scene );
		const int i5 = ChunkIndexAt( doc, scene, "name s5" );
		Cst::NodeId id5 = Cst::DocNodeIdAt( doc, i5 );
		const int i0 = ChunkIndexAt( doc, scene, "name s0" );
		Cst::NodeId id0 = Cst::DocNodeIdAt( doc, i0 );

		Cst::Document doc2 = Cst::DocEraseItem( doc, i0 );   // erase chunk s0
		Check( Cst::DocItemCount(doc2) == Cst::DocItemCount(doc) - 1, "[erase] item count shrinks by one" );
		Check( Cst::DocNodeIdAt( doc2, i5 - 1 ) == id5, "[erase] s5 shifted down by one, carrying its NodeId" );
		Check( Cst::DocFindByName( doc2, "sphere_geometry/s5" ) == id5, "[erase] name index survived the erase (s5 -> same id)" );
		Check( Cst::DocFindByName( doc2, "sphere_geometry/s0" ) == 0, "[erase] the erased chunk's name no longer resolves" );
		Check( Cst::DocIndexOfNodeId( doc2, id0, nullptr ) == -1, "[erase] the erased item's id is gone from the side-map" );
	}

	// ============================================================
	// [rename] a STRUCTURED rename (DocReplaceItem with a new name) PRESERVES the
	// NodeId and re-keys the name index (identity != name).
	// ============================================================
	{
		const std::string scene = SceneN( 4 );
		Cst::Document doc = Cst::ParseToCst( scene );
		const int i2 = ChunkIndexAt( doc, scene, "name s2" );
		Cst::NodeId id2 = Cst::DocNodeIdAt( doc, i2 );

		Cst::Document doc2 = Cst::DocReplaceItem( doc, i2, MakeSphere( "renamed", "0.102" ) );
		Check( Cst::DocNodeIdAt( doc2, i2 ) == id2, "[rename] structured rename keeps the NodeId at the slot" );
		Check( Cst::DocFindByName( doc2, "sphere_geometry/s2" ) == 0, "[rename] the old name no longer resolves" );
		Check( Cst::DocFindByName( doc2, "sphere_geometry/renamed" ) == id2, "[rename] the new name resolves to the SAME id" );
	}

	// ============================================================
	// [within-chunk] resolve a byte offset to the innermost Param-in-chunk.
	// ============================================================
	{
		const std::string scene = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.6\n}\n";
		Cst::Document doc = Cst::ParseToCst( scene );
		Cst::NodeRef chunk; int v = 0;

		Cst::NodeRef pr = Cst::DocParamAtByteOffset( doc, scene.find("0.6"), &chunk, &v );
		Check( pr && pr->kind == Cst::NodeKind::Param && pr->role == "radius", "[within] offset in the radius value -> radius Param" );
		Check( chunk && chunk->kind == Cst::NodeKind::Chunk && chunk->role == "sphere_geometry", "[within] the enclosing chunk is returned" );

		Cst::NodeRef pn = Cst::DocParamAtByteOffset( doc, scene.find("name s") + 1, &chunk, &v );
		Check( pn && pn->kind == Cst::NodeKind::Param && pn->role == "name", "[within] offset in the name parameter -> name Param" );

		Cst::NodeRef pk = Cst::DocParamAtByteOffset( doc, scene.find("sphere_geometry"), &chunk, &v );
		Check( !pk && chunk && chunk->role == "sphere_geometry", "[within] offset on the keyword -> null Param but chunk set" );

		Cst::NodeRef ph = Cst::DocParamAtByteOffset( doc, 0, &chunk, &v );
		Check( !ph && !chunk, "[within] offset in the header stray -> null (not a chunk param)" );
	}

	// ============================================================
	// [reparse] free-form reparse re-matches identity by content-key.
	// ============================================================
	{
		const std::string base = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.6\n}\n";
		Cst::Document old = Cst::ParseToCst( base );
		Cst::NodeId idS = Cst::DocFindByName( old, "sphere_geometry/s" );
		Check( idS != 0, "[reparse] baseline name resolves" );

		// value edit via reparse: id persists, nothing invalidated, bytes updated
		const std::string edited = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.66\n}\n";
		std::vector<Cst::NodeId> inv;
		Cst::Document neu = Cst::DocReparse( old, edited, &inv );
		Check( Cst::DocFindByName( neu, "sphere_geometry/s" ) == idS, "[reparse] value edit: the chunk keeps its NodeId" );
		Check( inv.empty(), "[reparse] value edit: nothing invalidated" );
		Check( Cst::SerializeCst( neu ) == edited, "[reparse] value edit: the new text round-trips" );

		// rename via reparse: lineage SURVIVES (D9/D44 best-effort) -- the unique
		// chunk keeps its id; only the name-path key moves.
		const std::string renamed = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s2\nradius 0.6\n}\n";
		std::vector<Cst::NodeId> inv2;
		Cst::Document neu2 = Cst::DocReparse( old, renamed, &inv2 );
		Check( Cst::DocFindByName( neu2, "sphere_geometry/s" ) == 0, "[reparse] rename: the old name no longer resolves" );
		Check( Cst::DocFindByName( neu2, "sphere_geometry/s2" ) == idS, "[reparse] rename: the unique chunk KEEPS its id (lineage survives rename, D9/D44)" );
		Check( inv2.empty(), "[reparse] rename: nothing invalidated (lineage carried, not delete+add)" );
		Check( Cst::DocResolveNodeId( neu2, idS ) != nullptr, "[reparse] rename: the carried id resolves to the renamed node" );

		// reorder of distinct chunks via reparse: ids carried by content-key, not position
		const std::string two     = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname a\nradius 0.1\n}\nsphere_geometry\n{\nname b\nradius 0.2\n}\n";
		const std::string swapped = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname b\nradius 0.2\n}\nsphere_geometry\n{\nname a\nradius 0.1\n}\n";
		Cst::Document od = Cst::ParseToCst( two );
		Cst::NodeId idA = Cst::DocFindByName( od, "sphere_geometry/a" );
		Cst::NodeId idB = Cst::DocFindByName( od, "sphere_geometry/b" );
		std::vector<Cst::NodeId> inv3;
		Cst::Document rd = Cst::DocReparse( od, swapped, &inv3 );
		Check( Cst::DocFindByName( rd, "sphere_geometry/a" ) == idA && Cst::DocFindByName( rd, "sphere_geometry/b" ) == idB,
		       "[reparse] reorder: ids matched by content-key, not by position" );
		Check( inv3.empty(), "[reparse] reorder: nothing invalidated" );
	}

	// ============================================================
	// [dup] duplicate name-paths must not corrupt the name index under edits
	// (a degenerate scene the derive layer rejects, but the CST holds losslessly).
	// ============================================================
	{
		const std::string scene = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.1\n}\nsphere_geometry\n{\nname s\nradius 0.2\n}\n";
		Cst::Document doc = Cst::ParseToCst( scene );
		const int iA = ChunkIndexAt( doc, scene, "0.1" );
		const int iB = ChunkIndexAt( doc, scene, "0.2" );
		Cst::NodeId idA = Cst::DocNodeIdAt( doc, iA );
		Cst::NodeId idB = Cst::DocNodeIdAt( doc, iB );
		Check( idA != 0 && idB != 0 && idA != idB, "[dup] two same-named chunks get distinct NodeIds" );
		int occ = 0;
		Check( Cst::DocFindByName( doc, "sphere_geometry/s", nullptr, &occ ) == 0 && occ == 2, "[dup] find REFUSES an ambiguous duplicate name (0, occurrences=2)" );
		Check( Cst::DocResolveNodeId( doc, idA ) && Cst::DocResolveNodeId( doc, idB ), "[dup] both duplicate chunks remain resolvable by durable NodeId" );

		Cst::Document e1 = Cst::DocEraseItem( doc, iA );
		Check( Cst::DocFindByName( e1, "sphere_geometry/s" ) == idB, "[dup] erase first twin: survivor still resolves (no silent corruption)" );
		Cst::Document e2 = Cst::DocEraseItem( doc, iB );
		Check( Cst::DocFindByName( e2, "sphere_geometry/s" ) == idA, "[dup] erase second twin: first survives" );

		Cst::Document r1 = Cst::DocReplaceItem( doc, iA, MakeSphere( "q", "0.1" ) );
		Check( Cst::DocFindByName( r1, "sphere_geometry/s" ) == idB, "[dup] rename first twin away: the other s still resolves" );
		Check( Cst::DocFindByName( r1, "sphere_geometry/q" ) == idA, "[dup] rename first twin away: new name resolves to its id" );
	}
	{
		// rename INTO an existing name must not hijack the original's binding
		const std::string scene = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname a\nradius 0.1\n}\nsphere_geometry\n{\nname b\nradius 0.2\n}\n";
		Cst::Document doc = Cst::ParseToCst( scene );
		const int iA = ChunkIndexAt( doc, scene, "0.1" );
		Cst::NodeId idB = Cst::DocFindByName( doc, "sphere_geometry/b" );
		Cst::NodeId idA = Cst::DocNodeIdAt( doc, iA );
		Cst::Document r = Cst::DocReplaceItem( doc, iA, MakeSphere( "b", "0.1" ) );   // a -> b (now two b's)
		int occB = 0; Cst::DocFindByName( r, "sphere_geometry/b", nullptr, &occB );
		Check( occB == 2 && Cst::DocFindByName( r, "sphere_geometry/b" ) == 0, "[dup] rename-into-existing: b is now ambiguous -> refused (no silent hijack)" );
		Check( Cst::DocFindByName( r, "sphere_geometry/a" ) == 0, "[dup] rename-into-existing: the old name a is gone" );
		Check( Cst::DocResolveNodeId( r, idB ) && Cst::DocResolveNodeId( r, idA ), "[dup] rename-into-existing: both b chunks resolvable by NodeId" );
	}

	// ============================================================
	// [reparse-ambig] D15: reorder follows CONTENT; genuinely-ambiguous rows are
	// INVALIDATED, never position-remapped onto an unrelated row.
	// ============================================================
	{
		const std::string two     = "RISE ASCII SCENE 7\nsphere_geometry\n{\nradius 0.1\n}\nsphere_geometry\n{\nradius 0.2\n}\n";
		const std::string swapped = "RISE ASCII SCENE 7\nsphere_geometry\n{\nradius 0.2\n}\nsphere_geometry\n{\nradius 0.1\n}\n";
		Cst::Document od = Cst::ParseToCst( two );
		Cst::NodeId id01 = Cst::DocNodeIdAt( od, ChunkIndexAt( od, two, "0.1" ) );
		Cst::NodeId id02 = Cst::DocNodeIdAt( od, ChunkIndexAt( od, two, "0.2" ) );
		std::vector<Cst::NodeId> inv;
		Cst::Document rd = Cst::DocReparse( od, swapped, &inv );
		Check( Cst::DocNodeIdAt( rd, ChunkIndexAt( rd, swapped, "0.1" ) ) == id01, "[reparse-ambig] unnamed reorder: id follows the 0.1 content, not the slot" );
		Check( Cst::DocNodeIdAt( rd, ChunkIndexAt( rd, swapped, "0.2" ) ) == id02, "[reparse-ambig] unnamed reorder: id follows the 0.2 content" );
		Check( inv.empty(), "[reparse-ambig] unnamed distinct-content reorder: nothing invalidated" );

		const std::string bothEdited = "RISE ASCII SCENE 7\nsphere_geometry\n{\nradius 0.11\n}\nsphere_geometry\n{\nradius 0.22\n}\n";
		std::vector<Cst::NodeId> inv2;
		Cst::Document rd2 = Cst::DocReparse( od, bothEdited, &inv2 );
		bool inv01 = std::find( inv2.begin(), inv2.end(), id01 ) != inv2.end();
		bool inv02 = std::find( inv2.begin(), inv2.end(), id02 ) != inv2.end();
		Check( inv01 && inv02, "[reparse-ambig] both unnamed edited: both old ids INVALIDATED (D15), not position-remapped" );
		Cst::NodeId nid = Cst::DocNodeIdAt( rd2, ChunkIndexAt( rd2, bothEdited, "0.11" ) );
		Check( nid != 0 && nid != id01 && nid != id02, "[reparse-ambig] ambiguous rows get FRESH ids" );
	}
	{
		// mixed named reparse: one value-edited (unique-key pass), one unchanged (full pass)
		const std::string two    = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname a\nradius 0.1\n}\nsphere_geometry\n{\nname b\nradius 0.2\n}\n";
		const std::string edited = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname a\nradius 0.99\n}\nsphere_geometry\n{\nname b\nradius 0.2\n}\n";
		Cst::Document od = Cst::ParseToCst( two );
		Cst::NodeId idA = Cst::DocFindByName( od, "sphere_geometry/a" );
		Cst::NodeId idB = Cst::DocFindByName( od, "sphere_geometry/b" );
		std::vector<Cst::NodeId> inv;
		Cst::Document rd = Cst::DocReparse( od, edited, &inv );
		Check( Cst::DocFindByName( rd, "sphere_geometry/a" ) == idA, "[reparse-ambig] mixed: value-edited named chunk keeps id (unique-key pass)" );
		Check( Cst::DocFindByName( rd, "sphere_geometry/b" ) == idB, "[reparse-ambig] mixed: unchanged sibling keeps id (full-content pass)" );
		Check( inv.empty(), "[reparse-ambig] mixed: nothing invalidated" );
	}

	// ============================================================
	// [reverse] durable NodeId -> current node in counted O(log N) (the reverse
	// index), surviving value edits / erase (P1-2).
	// ============================================================
	{
		const std::string scene = SceneN( 64 );
		Cst::Document doc = Cst::ParseToCst( scene );
		const int i30 = ChunkIndexAt( doc, scene, "name s30" );
		Cst::NodeId id30 = Cst::DocNodeIdAt( doc, i30 );
		int rv = 0;
		Cst::NodeRef n = Cst::DocResolveNodeId( doc, id30, &rv );
		Check( n && n->kind == Cst::NodeKind::Chunk && n->role == "sphere_geometry", "[reverse] DocResolveNodeId returns the chunk for a live id" );
		Check( rv > 0 && rv <= 3 * ( CeilLog2(64) + 1 ), "[reverse] reverse lookup is counted O(log N), not an O(N) scan" );
		Check( Cst::DocResolveNodeId( doc, 999999 ) == nullptr, "[reverse] an unknown id resolves to null" );

		Cst::Document e = Cst::DocReplaceItem( doc, i30, MakeSphere( "s30", "9.9" ) );
		Cst::NodeRef n2 = Cst::DocResolveNodeId( e, id30 );
		Check( n2 && n2 != n, "[reverse] after a value edit, the durable id resolves to the NEW node" );
		Cst::Document del = Cst::DocEraseItem( doc, i30 );
		Check( Cst::DocResolveNodeId( del, id30 ) == nullptr, "[reverse] after erasing its item, the id resolves to null" );
	}

	// ============================================================
	// [reparse-swap] a PARTIAL edit of byte-identical duplicates must invalidate
	// BOTH (no silent id swap among indistinguishable rows) -- P1-3.
	// ============================================================
	{
		const std::string two    = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.1\n}\nsphere_geometry\n{\nname s\nradius 0.1\n}\n";
		Cst::Document od = Cst::ParseToCst( two );
		Cst::NodeRef it; size_t st = 0; int vv = 0;
		const int iFirst  = Cst::DocItemAtByteOffset( od, two.find ( "sphere_geometry" ), &it, &st, &vv );
		const int iSecond = Cst::DocItemAtByteOffset( od, two.rfind( "sphere_geometry" ), &it, &st, &vv );
		Cst::NodeId idF = Cst::DocNodeIdAt( od, iFirst );
		Cst::NodeId idS2 = Cst::DocNodeIdAt( od, iSecond );
		Check( idF != 0 && idS2 != 0 && idF != idS2, "[reparse-swap] the two identical chunks have distinct ids" );
		// edit ONLY the first chunk (0.1 -> 0.2); the second is unchanged
		const std::string edited = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.2\n}\nsphere_geometry\n{\nname s\nradius 0.1\n}\n";
		std::vector<Cst::NodeId> inv;
		Cst::Document rd = Cst::DocReparse( od, edited, &inv );
		bool invF = std::find( inv.begin(), inv.end(), idF ) != inv.end();
		bool invS = std::find( inv.begin(), inv.end(), idS2 ) != inv.end();
		Check( invF && invS, "[reparse-swap] partial edit of identical duplicates INVALIDATES both (no id swap)" );
		Check( !Cst::DocResolveNodeId( rd, idF ) && !Cst::DocResolveNodeId( rd, idS2 ), "[reparse-swap] neither old id survives in the reverse index" );
	}

	// ============================================================
	// [reparse-cost] DocReparse matching is O(M+N) (linear old-item touches), not
	// O(M*N) -- the committed anti-quadratic gate (P1-5).
	// ============================================================
	{
		for( int N : { 64, 512 } ) {
			const std::string sc = SceneN( N );
			Cst::Document doc = Cst::ParseToCst( sc );
			const std::string needle = "radius 0." + std::to_string( 100 + N/2 );   // unique to the middle chunk
			std::string s2 = sc; size_t pos = s2.find( needle ); s2.replace( pos, needle.size(), "radius 9.999" );
			const unsigned long before = Cst::DebugReparseOldVisits();
			std::vector<Cst::NodeId> inv;
			Cst::Document rd = Cst::DocReparse( doc, s2, &inv );
			const unsigned long touches = Cst::DebugReparseOldVisits() - before;
			const int O = Cst::DocItemCount( doc ), Mm = Cst::DocItemCount( rd );
			char mm[128];
			std::snprintf( mm, sizeof(mm), "[reparse-cost] N=%d: old touches %lu <= 5*(O+M)=%d (linear, not O(M*N)=%d)", N, touches, 5*(O+Mm), O*Mm );
			Check( touches <= (unsigned long)( 5 * (O + Mm) ), mm );
			Check( inv.empty(), "[reparse-cost] the value edit kept every id (lineage)" );
			std::printf( "  reparse N=%4d  oldVisits=%lu  5*(O+M)=%d  O*M=%d\n", N, touches, 5*(O+Mm), O*Mm );
		}
	}

	// ============================================================
	// [param] per-occurrence PARAM identity (P1-1): a parameter has its own
	// durable NodeId -- returned by the within-chunk descent, resolvable via the
	// reverse index, stable across a value edit, dropped on erase.
	// ============================================================
	{
		const std::string scene = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.6\n}\n";
		Cst::Document doc = Cst::ParseToCst( scene );
		Cst::NodeId chunkId = 0, radiusId = 0; Cst::NodeRef chunk; int v = 0;
		Cst::NodeRef pr = Cst::DocParamAtByteOffset( doc, scene.find("0.6"), &chunk, &v, &radiusId, &chunkId );
		Check( pr && pr->role == "radius", "[param] within-chunk descent finds the radius Param" );
		Check( chunkId != 0 && radiusId != 0 && radiusId != chunkId, "[param] the param has its own NodeId, distinct from the chunk's" );
		Check( Cst::DocResolveNodeId( doc, radiusId ) == pr, "[param] the param NodeId resolves to the param node (reverse index covers params)" );
		Check( Cst::DocParamId( doc, chunkId, "radius" ) == radiusId, "[param] DocParamId(chunkId, role) resolves to the same id" );
		Cst::NodeId nameId = 0; Cst::DocParamAtByteOffset( doc, scene.find("name s") + 1, &chunk, &v, &nameId, nullptr );
		Check( nameId != 0 && nameId != radiusId, "[param] a different param (name) has a different NodeId" );

		const int ci = ChunkIndexAt( doc, scene, "name s" );
		Cst::Document e = Cst::DocReplaceItem( doc, ci, MakeSphere( "s", "0.66" ) );
		const std::string es = Cst::SerializeCst( e );
		Cst::NodeId radiusId2 = 0; Cst::NodeRef pr2 = Cst::DocParamAtByteOffset( e, es.find("0.66"), &chunk, &v, &radiusId2, nullptr );
		Check( radiusId2 == radiusId, "[param] value edit keeps the radius param NodeId (stable identity)" );
		Check( pr2 && pr2 != pr && Cst::DocResolveNodeId( e, radiusId ) == pr2, "[param] the param id now resolves to the NEW (edited) param node" );

		Cst::Document del = Cst::DocEraseItem( doc, ci );
		Check( Cst::DocResolveNodeId( del, radiusId ) == nullptr && Cst::DocResolveNodeId( del, nameId ) == nullptr, "[param] erasing the chunk drops its param ids" );
	}
	{
		// param ids survive a reparse value edit (carried with their chunk)
		const std::string base   = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.6\n}\n";
		const std::string edited = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.66\n}\n";
		Cst::Document doc = Cst::ParseToCst( base );
		Cst::NodeId chunkId = 0, radiusId = 0; Cst::NodeRef chunk; int v = 0;
		Cst::DocParamAtByteOffset( doc, base.find("0.6"), &chunk, &v, &radiusId, &chunkId );
		std::vector<Cst::NodeId> inv;
		Cst::Document rd = Cst::DocReparse( doc, edited, &inv );
		Check( Cst::DocParamId( rd, chunkId, "radius" ) == radiusId, "[param-reparse] value edit via reparse keeps the param NodeId" );
		Check( Cst::DocResolveNodeId( rd, radiusId ) != nullptr, "[param-reparse] the carried param id resolves in the new doc" );
	}

	// ============================================================
	// [id-pos] durable NodeId -> document position is O(log N) and COUNTED (P1-A):
	// the order-maintenance label makes DocIndexOfNodeId a label lookup + rank,
	// so the end-to-end edit-by-NodeId path is O(log N), not an O(N) scan.
	// ============================================================
	{
		for( int N : { 8, 64, 512 } ) {
			const std::string scene = SceneN( N );
			Cst::Document doc = Cst::ParseToCst( scene );
			int maxV = 0; bool allOk = true;
			for( int k = 0; k < N; ++k ) {
				const int ci = ChunkIndexAt( doc, scene, "name s" + std::to_string(k) );
				Cst::NodeId id = Cst::DocNodeIdAt( doc, ci );
				int vv = 0; int idx = Cst::DocIndexOfNodeId( doc, id, nullptr, &vv );
				if( idx != ci ) allOk = false;
				if( vv > maxV ) maxV = vv;
			}
			char m[128]; const int bound = 5 * ( CeilLog2(N) + 2 );
			std::snprintf( m, sizeof(m), "[id-pos] N=%d: every durable id resolves to its current index", N );
			Check( allOk, m );
			std::snprintf( m, sizeof(m), "[id-pos] N=%d: id->position worst-case visits %d <= bound %d (O(log N))", N, maxV, bound );
			Check( maxV > 0 && maxV <= bound, m );
			std::snprintf( m, sizeof(m), "[id-pos] N=%d: id->position is sub-linear (not an O(N) scan)", N );
			Check( N < 64 || maxV * 2 < N, m );
			std::printf( "  id-pos N=%4d  maxVisits=%d  bound=%d\n", N, maxV, bound );
		}
	}
	{
		// after an insert shifts positions, the durable id resolves O(log N) to its
		// NEW index, and editing there is end-to-end edit-by-NodeId.
		const std::string scene = SceneN( 16 );
		Cst::Document doc = Cst::ParseToCst( scene );
		const int ci = ChunkIndexAt( doc, scene, "name s9" );
		Cst::NodeId id9 = Cst::DocNodeIdAt( doc, ci );
		Cst::Document ins = Cst::DocInsertItem( doc, 0, MakeSphere( "front", "0.1" ) );
		int vv = 0; int idx = Cst::DocIndexOfNodeId( ins, id9, nullptr, &vv );
		Check( idx == ci + 1, "[id-pos] after an insert, the durable id resolves to the shifted index" );
		Check( vv > 0 && vv <= 5 * ( CeilLog2(20) + 2 ), "[id-pos] the post-shift resolution is still O(log N)" );
		Cst::Document e = Cst::DocReplaceItem( ins, idx, MakeSphere( "s9", "9.9" ) );
		Check( Cst::DocNodeIdAt( e, idx ) == id9, "[id-pos] edit at the resolved index keeps the durable id (end-to-end edit-by-id)" );
	}
	{
		// many same-spot inserts exhaust a label gap -> reflow; id<->position stays correct.
		Cst::Document doc = Cst::ParseToCst( "RISE ASCII SCENE 7\nsphere_geometry\n{\nname a\nradius 0.1\n}\n" );
		std::vector<Cst::NodeId> ids;
		for( int k = 0; k < 80; ++k ) { doc = Cst::DocInsertItem( doc, 1, MakeSphere( "x" + std::to_string(k), "0.5" ) ); ids.push_back( Cst::DocNodeIdAt( doc, 1 ) ); }
		bool ok = true;
		for( Cst::NodeId id : ids ) { int idx = Cst::DocIndexOfNodeId( doc, id, nullptr ); if( idx < 0 || idx >= Cst::DocItemCount(doc) || Cst::DocNodeIdAt( doc, idx ) != id ) ok = false; }
		Check( ok, "[id-pos] after label reflow (80 same-spot inserts), every durable id round-trips id<->position" );
	}

	// ============================================================
	// [param-repeat] repeated same-role params get DISTINCT per-occurrence ids,
	// and erase cleans them all -- no overwrite/orphan (P1-B).
	// ============================================================
	{
		const std::string scene = "RISE ASCII SCENE 7\nsdf_geometry\n{\nname d\npart aaa\npart bbb\n}\n";
		Cst::Document doc = Cst::ParseToCst( scene );
		Cst::NodeId chunkId = 0, p0 = 0, p1 = 0; Cst::NodeRef chunk; int v = 0;
		Cst::DocParamAtByteOffset( doc, scene.find("aaa"), &chunk, &v, &p0, &chunkId );
		Cst::DocParamAtByteOffset( doc, scene.find("bbb"), &chunk, &v, &p1, nullptr );
		Check( p0 != 0 && p1 != 0 && p0 != p1, "[param-repeat] two same-role params resolve to DISTINCT ids" );
		Check( Cst::DocParamId( doc, chunkId, "part", 0 ) == p0 && Cst::DocParamId( doc, chunkId, "part", 1 ) == p1, "[param-repeat] occurrence index distinguishes them" );
		Check( Cst::DocResolveNodeId( doc, p0 ) && Cst::DocResolveNodeId( doc, p1 ) && Cst::DocResolveNodeId( doc, p0 ) != Cst::DocResolveNodeId( doc, p1 ), "[param-repeat] each resolves to its own node" );
		const int ci = ChunkIndexAt( doc, scene, "name d" );
		Cst::Document del = Cst::DocEraseItem( doc, ci );
		Check( !Cst::DocResolveNodeId( del, p0 ) && !Cst::DocResolveNodeId( del, p1 ), "[param-repeat] erase cleans BOTH repeated-param ids (no orphan)" );
	}

	// ============================================================
	// [param-invalidate] reparse reports PARAM ids that died, not just chunk ids (P1-C).
	// ============================================================
	{
		const std::string two = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname a\nradius 0.1\n}\nsphere_geometry\n{\nname b\nradius 0.2\n}\n";
		Cst::Document doc = Cst::ParseToCst( two );
		Cst::NodeId aChunk = 0, aRadius = 0; Cst::NodeRef chunk; int v = 0;
		Cst::DocParamAtByteOffset( doc, two.find("0.1"), &chunk, &v, &aRadius, &aChunk );
		Cst::NodeId aName = Cst::DocParamId( doc, aChunk, "name" );
		Check( aRadius != 0 && aName != 0, "[param-invalidate] chunk a params have ids" );
		const std::string justB = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname b\nradius 0.2\n}\n";
		std::vector<Cst::NodeId> inv;
		Cst::Document rd = Cst::DocReparse( doc, justB, &inv );
		bool invR = std::find( inv.begin(), inv.end(), aRadius ) != inv.end();
		bool invN = std::find( inv.begin(), inv.end(), aName ) != inv.end();
		Check( invR && invN, "[param-invalidate] removing chunk a reports its PARAM ids invalidated (not just the chunk id)" );
		Check( !Cst::DocResolveNodeId( rd, aRadius ), "[param-invalidate] the dead param id no longer resolves" );
	}
	{
		// removing ONE param from a CARRIED chunk invalidates just that param id
		const std::string base = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\nradius 0.6\n}\n";
		Cst::Document doc = Cst::ParseToCst( base );
		Cst::NodeId sChunk = 0, sRadius = 0; Cst::NodeRef chunk; int v = 0;
		Cst::DocParamAtByteOffset( doc, base.find("0.6"), &chunk, &v, &sRadius, &sChunk );
		const std::string noRadius = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname s\n}\n";
		std::vector<Cst::NodeId> inv;
		Cst::Document rd = Cst::DocReparse( doc, noRadius, &inv );
		Check( Cst::DocFindByName( rd, "sphere_geometry/s" ) != 0, "[param-invalidate] the chunk itself is carried" );
		Check( std::find( inv.begin(), inv.end(), sRadius ) != inv.end(), "[param-invalidate] the removed param id is invalidated though its chunk survived" );
	}

	// ============================================================
	// [reflow] windowed label reflow: TINY in the common/sparse case, but the
	// fixed-density scheme can grow to Theta(N) under an adversarial DENSE pattern.
	// The gate asserts (a) the sparse case is small, (b) CORRECTNESS holds even
	// when the dense adversary blows the window up -- it does NOT claim window<<N
	// in the dense case (that claim was false; see ReflowWindow's cost note).
	// ============================================================
	{
		char m[160];
		// (a) common/sparse: a shallow same-spot pile -> tiny window
		{
			Cst::Document doc = Cst::ParseToCst( SceneN( 512 ) );
			const int mid = Cst::DocItemCount( doc ) / 2;
			unsigned long maxReflow = 0;
			for( int k = 0; k < 50; ++k ) {
				unsigned long b = Cst::DebugReflowLabelWrites();
				doc = Cst::DocInsertItem( doc, mid, MakeSphere( "z" + std::to_string(k), "0.5" ) );
				maxReflow = std::max( maxReflow, Cst::DebugReflowLabelWrites() - b );
			}
			std::snprintf( m, sizeof(m), "[reflow] sparse case: worst window %lu is small (<< N=%d)", maxReflow, Cst::DocItemCount(doc) );
			Check( maxReflow * 4 < (unsigned long)Cst::DocItemCount(doc), m );
			std::printf( "  reflow sparse: worst window=%lu  N=%d\n", maxReflow, Cst::DocItemCount(doc) );
		}
		// (b) adversarial dense front-pile (repeated inserts at index 1): the window
		// genuinely reaches Theta(N) -- we PROVE the blowup (window > N/4), require it
		// stays <= N, and require id<->position stays correct despite the large window
		// (the honest contract: Theta(N) worst-case is real; the asymptotic fix is
		// Bender level-scaled order-maintenance, deferred).
		{
			Cst::Document doc = Cst::ParseToCst( SceneN( 256 ) );
			unsigned long maxReflow = 0;
			for( int k = 0; k < 2000; ++k ) {
				unsigned long b = Cst::DebugReflowLabelWrites();
				doc = Cst::DocInsertItem( doc, 1, MakeSphere( "f" + std::to_string(k), "0.5" ) );
				maxReflow = std::max( maxReflow, Cst::DebugReflowLabelWrites() - b );
			}
			const int N = Cst::DocItemCount( doc );
			Check( maxReflow <= (unsigned long)N, "[reflow] dense adversary: window stays bounded by N (no over-write)" );
			Check( maxReflow * 4 > (unsigned long)N, "[reflow] dense adversary: window reaches Theta(N) (> N/4) -- the disclosed worst case, witnessed" );
			bool ok = true;   // CORRECTNESS holds even when the window is large
			for( int idx = 0; idx < N; ++idx ) { Cst::NodeId id = Cst::DocNodeIdAt( doc, idx ); if( id && Cst::DocIndexOfNodeId( doc, id, nullptr ) != idx ) ok = false; }
			Check( ok, "[reflow] dense adversary: id<->position round-trips for every item (correct despite large window)" );
			std::printf( "  reflow dense:  worst window=%lu  N=%d  (Theta(N) worst-case, witnessed)\n", maxReflow, N );
		}
	}

	// ============================================================
	// [param-shift] inserting/removing a REPEATED param keeps the others' lineage
	// (P1-C: content-matched, never position-remapped onto an unrelated value).
	// ============================================================
	{
		const std::string scene = "RISE ASCII SCENE 7\nsdf_geometry\n{\nname d\npart aaa\npart bbb\n}\n";
		Cst::Document doc = Cst::ParseToCst( scene );
		Cst::NodeId chunkId = 0, idA = 0, idB = 0; Cst::NodeRef chunk; int v = 0;
		Cst::DocParamAtByteOffset( doc, scene.find("aaa"), &chunk, &v, &idA, &chunkId );
		Cst::DocParamAtByteOffset( doc, scene.find("bbb"), &chunk, &v, &idB, nullptr );
		const int ci = ChunkIndexAt( doc, scene, "name d" );

		// structured whole-chunk replace inserting `part ccc` BEFORE aaa/bbb
		std::vector<Cst::NodeId> inv;
		Cst::Document e = Cst::DocReplaceItem( doc, ci, FirstChunk("sdf_geometry\n{\nname d\npart ccc\npart aaa\npart bbb\n}\n"), nullptr, &inv );
		Check( Cst::DocParamId( e, chunkId, "part", 1 ) == idA && Cst::DocParamId( e, chunkId, "part", 2 ) == idB, "[param-shift] aaa/bbb keep their ids when a part is inserted before them" );
		Cst::NodeId nC = Cst::DocParamId( e, chunkId, "part", 0 );
		Check( nC != 0 && nC != idA && nC != idB, "[param-shift] the inserted part gets a FRESH id (no remap onto a sibling)" );
		Check( inv.empty(), "[param-shift] a pure insert invalidates nothing" );

		// remove aaa -> bbb keeps its id, aaa is invalidated (not shifted onto bbb)
		std::vector<Cst::NodeId> inv2;
		Cst::Document r = Cst::DocReplaceItem( doc, ci, FirstChunk("sdf_geometry\n{\nname d\npart bbb\n}\n"), nullptr, &inv2 );
		Check( Cst::DocParamId( r, chunkId, "part", 0 ) == idB, "[param-shift] removing aaa keeps bbb id (no shift onto bbb)" );
		Check( std::find( inv2.begin(), inv2.end(), idA ) != inv2.end(), "[param-shift] the removed part id is reported invalidated" );

		// same insert-before via REPARSE: lineage preserved by content match
		std::vector<Cst::NodeId> inv3;
		Cst::Document rp = Cst::DocReparse( doc, "RISE ASCII SCENE 7\nsdf_geometry\n{\nname d\npart ccc\npart aaa\npart bbb\n}\n", &inv3 );
		Check( Cst::DocParamId( rp, chunkId, "part", 1 ) == idA && Cst::DocParamId( rp, chunkId, "part", 2 ) == idB, "[param-shift] reparse insert-before keeps aaa/bbb ids by content" );
		Check( inv3.empty(), "[param-shift] reparse insert-before invalidates nothing" );
	}

	// ============================================================
	// [param-ambig] BYTE-IDENTICAL repeated params are genuinely ambiguous: a
	// count-changing edit invalidates them rather than guessing which survived (P1-B).
	// ============================================================
	{
		const std::string scene = "RISE ASCII SCENE 7\nsdf_geometry\n{\nname d\npart aaa\npart aaa\n}\n";
		Cst::Document doc = Cst::ParseToCst( scene );
		const int ci = ChunkIndexAt( doc, scene, "name d" );
		Cst::NodeId chunkId = Cst::DocNodeIdAt( doc, ci );
		Cst::NodeId A = Cst::DocParamId( doc, chunkId, "part", 0 );
		Cst::NodeId B = Cst::DocParamId( doc, chunkId, "part", 1 );
		Check( A != 0 && B != 0 && A != B, "[param-ambig] two identical parts get distinct ids at parse" );
		std::vector<Cst::NodeId> inv;
		Cst::Document e = Cst::DocReplaceItem( doc, ci, FirstChunk("sdf_geometry\n{\nname d\npart bbb\npart aaa\n}\n"), nullptr, &inv );
		Cst::NodeId nBbb = Cst::DocParamId( e, chunkId, "part", 0 );
		Check( nBbb != A && nBbb != B, "[param-ambig] the new bbb does NOT inherit an identical-aaa id (no per-occurrence guess)" );
		Check( std::find(inv.begin(),inv.end(),A) != inv.end() && std::find(inv.begin(),inv.end(),B) != inv.end(), "[param-ambig] both ambiguous identical-aaa ids are invalidated" );
		Check( !Cst::DocResolveNodeId(e,A) && !Cst::DocResolveNodeId(e,B), "[param-ambig] neither old identical id resolves" );
	}

	// ============================================================
	// [param-scale] param matching is O(P), not O(P^2), for large repeated groups (P1-C).
	// ============================================================
	{
		for( int P : { 32, 256 } ) {
			std::string chunkSrc = "sdf_geometry\n{\nname d\n";
			for( int k = 0; k < P; ++k ) chunkSrc += "cp v" + std::to_string(k) + "\n";
			chunkSrc += "}\n";
			const std::string scene = "RISE ASCII SCENE 7\n" + chunkSrc;
			Cst::Document doc = Cst::ParseToCst( scene );
			const int ci = ChunkIndexAt( doc, scene, "name d" );
			std::string editedSrc = "sdf_geometry\n{\nname d\n";
			for( int k = 0; k < P; ++k ) editedSrc += ( k == P/2 ? std::string("cp ZZZ\n") : "cp v" + std::to_string(k) + "\n" );
			editedSrc += "}\n";
			const unsigned long before = Cst::DebugParamMatchVisits();
			std::vector<Cst::NodeId> inv;
			Cst::Document e = Cst::DocReplaceItem( doc, ci, FirstChunk( editedSrc ), nullptr, &inv );
			const unsigned long touches = Cst::DebugParamMatchVisits() - before;
			char m[128];
			std::snprintf( m, sizeof(m), "[param-scale] P=%d: match touches %lu <= 4*P=%d (O(P), not O(P^2)=%d)", P, touches, 4*P, P*P );
			Check( touches <= (unsigned long)(4*P), m );
			Check( inv.empty(), "[param-scale] editing one distinct cp among many keeps its id (unambiguous remainder, no invalidation)" );
			std::printf( "  param-scale P=%4d  touches=%lu  4P=%d  P^2=%d\n", P, touches, 4*P, P*P );
		}
	}

	// ============================================================
	// [trivia] a pure append must NOT spuriously invalidate existing trivia ids:
	// trivia carries greedily by content, not all-or-nothing on a count change.
	// ============================================================
	{
		const std::string old3 = SceneN( 3 );
		Cst::Document doc = Cst::ParseToCst( old3 );
		Cst::NodeId idS1 = Cst::DocFindByName( doc, "sphere_geometry/s1" );
		Check( idS1 != 0, "[trivia] baseline chunk resolves" );
		const std::string new4 = SceneN( 4 );           // old3 + one appended chunk (one more "\n" trivia)
		std::vector<Cst::NodeId> inv;
		Cst::Document rd = Cst::DocReparse( doc, new4, &inv );
		Check( Cst::DocFindByName( rd, "sphere_geometry/s1" ) == idS1, "[trivia] append keeps existing chunk ids" );
		Check( inv.empty(), "[trivia] a pure append invalidates NOTHING (no spurious trivia-id invalidation)" );
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

} // namespace Suite_CstIdentityTest

// ============================================================================
//  Sub-suite: CstIncrementalSafetyTest (from CstIncrementalSafetyTest.cpp)
// ============================================================================
namespace Suite_CstIncrementalSafetyTest {
//////////////////////////////////////////////////////////////////////
//
//  CstIncrementalSafetyTest.cpp - regression coverage for the slice-0 safety
//  guards of DeriveToJobIncremental (docs/agentic-redesign/21-stable-apply-and-
//  resolver.md). The bulk review found nine P1s in the original drop/re-add apply;
//  slice 0 made it SAFE by REFUSING what it cannot reverse + aborting on a failed
//  drop. The cost suite only exercised the happy path, so a regression could
//  silently re-open a hole -- this suite locks the refusals + the abort in.
//
//  Each refusal returns 0 + a diagnostic and mutates NOTHING (caller falls back to
//  a full re-derive; D51: never a silent partial undo).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

// Derive `scene`, then run DeriveToJobIncremental over the closure of the chunk
// named `keyword/name`; return the applied count + diagnostics + the pre/post dump.
struct IncResult { int applied; size_t diagCount; std::string dumpBefore, dumpAfter; size_t closureSize; };
static IncResult RunInc( const std::string& scene, const char* findKey, NodeId* outId = nullptr )
{
	Document doc = ParseToCst( scene );
	NodeId id = DocFindByName( doc, findKey );
	if( outId ) *outId = id;
	Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
	std::string before = DumpJob( *j );
	std::vector<NodeId> closure = DocEditClosure( doc, id );
	std::vector<std::string> di;
	int applied = DeriveToJobIncremental( doc, *j, closure, &di );
	std::string after = DumpJob( *j );
	IncResult r{ applied, di.size(), before, after, closure.size() };
	j->release();
	return r;
}

int Run()
{
	std::printf( "CstIncrementalSafetyTest -- slice-0 refusal/abort guards\n" );

	// Positive control: a clean single-manager value edit (geometry radius) is
	// ACCEPTED and applies the whole closure.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		IncResult r = RunInc( s, "sphere_geometry/g" );
		Check( r.applied == (int)r.closureSize && r.applied > 0, "clean geometry value edit ACCEPTED (applied == closure)" );
	}

	// Painter closure -> REFUSED (func2d dual-registration).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		IncResult r = RunInc( s, "uniformcolor_painter/p" );
		Check( r.applied == 0 && r.diagCount > 0, "painter closure REFUSED (applied 0 + diagnosed)" );
		Check( r.dumpBefore == r.dumpAfter, "painter refusal mutated NOTHING" );
	}

	// DL-164 structural guard (docs/DEBT_LEDGER.md residual, added by the DL-25 review):
	// an expression_painter/scalar_painter's `sample(name)`/`sample_scalar(name)` resolves
	// its bound IPainter*/IScalarPainter* ONCE at attach time and holds it under a RAW
	// addref (ExpressionPainter.h's BoundPainterRefs) -- no re-resolution hook exists. That
	// is safe TODAY only because EVERY Painter-category chunk (this switch's `default` arm,
	// just above) is refused from this incremental path and always falls back to a full
	// DeriveToJob, which rebuilds BoundPainterRefs from scratch. If a future change ever
	// widens this switch to admit ChunkCategory::Painter, an in-place re-Finalize of a
	// SAMPLED painter chunk would leave every OTHER chunk's already-resolved sample()/
	// sample_scalar() pointer referencing the OLD (possibly freed) painter object --
	// silently, since a raw addref does not detect its target's replacement. This case
	// pins the refusal specifically for a chunk that USES sample() -- not just an ordinary
	// painter -- so a future incremental-Painter change trips this test and must address
	// BindPainterRefs' doc comment before it can pass.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname rock\ncolor 0.5 0.5 0.5\n}\n"
			"expression_painter\n{\nname wet\nexpr sample(rock)\n}\n"
			"lambertian_material\n{\nname m\nreflectance wet\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		IncResult r = RunInc( s, "expression_painter/wet" );
		Check( r.applied == 0 && r.diagCount > 0,
		       "DL-164: a sample()-using expression_painter's closure is REFUSED by the incremental path (applied 0 + diagnosed)" );
		Check( r.dumpBefore == r.dumpAfter, "DL-164: the refusal mutated NOTHING" );
	}
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"scalar_painter\n{\nname rough\nvalue 0.3\n}\n"
			"scalar_painter\n{\nname wetrough\nexpression sample_scalar(rough)\n}\n"
			"ggx_material\n{\nname m\nrd rough\nalphax wetrough\nalphay wetrough\n}\n";
		IncResult r = RunInc( s, "scalar_painter/wetrough" );
		Check( r.applied == 0 && r.diagCount > 0,
		       "DL-164: a sample_scalar()-using scalar_painter's closure is REFUSED by the incremental path (applied 0 + diagnosed)" );
		Check( r.dumpBefore == r.dumpAfter, "DL-164: the refusal mutated NOTHING (scalar pipe)" );
	}

	// translucent_material closure -> REFUSED (reads ambient painter-colour cache).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"translucent_material\n{\nname tm\nref p\ntau p\n}\n";
		Document doc = ParseToCst( s );
		NodeId id = DocFindByName( doc, "translucent_material/tm" );
		// translucent's Finalize may fail without a fully-valid scene; the refusal is
		// pre-apply (by keyword), so test the refusal directly on the closure.
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		std::vector<NodeId> closure; closure.push_back( id );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( doc, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "translucent_material closure REFUSED (applied 0 + diagnosed)" );
		j->release();
	}

	// gltf_import (a bulk importer: one chunk spawns many entries) -> REFUSED. It has
	// no `name` param; locate its chunk by ROLE (a hardcoded index would land on a
	// header trivia node) and pass its NodeId as a hand-built closure. Today the
	// name-empty guard catches it first (it is unnamed); the gltf_import keyword guard
	// is the durable refusal that also protects a future NAMED bulk importer -- the
	// point verified here is it never half-drops.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"gltf_import\n{\nfile nonexistent.gltf\n}\n";
		Document doc = ParseToCst( s );
		NodeId id = 0;
		for( int i = 0, n = DocItemCount( doc ); i < n; ++i ) {
			const NodeId cid = DocNodeIdAt( doc, i );
			NodeRef nd = DocResolveNodeId( doc, cid );
			if( nd && nd->kind == NodeKind::Chunk && nd->role == "gltf_import" ) { id = cid; break; }
		}
		Check( id != 0, "gltf_import chunk located by role" );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		std::vector<NodeId> closure; closure.push_back( id );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( doc, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "gltf_import (bulk importer) REFUSED (applied 0 + diagnosed)" );
		j->release();
	}

	// A document with an Animation-category chunk -> ANY incremental REFUSED (the
	// static graph cannot trace timeline String references).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n"
			"animation\n{\nname anim\n}\n";
		Document doc = ParseToCst( s );
		NodeId animId = DocFindByName( doc, "animation/anim" );
		if( animId != 0 ) {
			NodeId gid = DocFindByName( doc, "sphere_geometry/g" );
			Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
			std::vector<NodeId> closure = DocEditClosure( doc, gid );
			std::vector<std::string> di;
			int applied = DeriveToJobIncremental( doc, *j, closure, &di );
			Check( applied == 0 && !di.empty(), "incremental REFUSED when the document has an animation chunk" );
			j->release();
		} else {
			std::printf( "  (skip animation: chunk did not parse in this build)\n" );
		}
	}

	// Abort-on-failed-drop: rename a geometry in the document, then incrementally
	// apply the renamed closure to a Job that still has the OLD name -> the drop of
	// the new name finds nothing -> ABORT (return 0 + diagnostic), no silent re-add.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const std::string before = DumpJob( *j );
		NodeId gid = DocFindByName( doc, "sphere_geometry/g" );
		Document docR = DocRename( doc, gid, "grenamed" );
		// closure of the renamed geometry on docR (its name is now grenamed, but the
		// Job still has g); the preflight finds "grenamed" absent -> refuse ATOMICALLY.
		std::vector<NodeId> closure = DocEditClosure( docR, gid );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( docR, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "abort-on-stale-closure: renamed closure name absent in Job -> applied 0 + diagnosed" );
		Check( DumpJob( *j ) == before, "abort-on-stale-closure: REFUSED atomically -- nothing mutated (review P1.7)" );
		j->release();
	}

	// override_object present -> ANY incremental REFUSED (its String target reference is
	// invisible to the static graph, so editing the target would erase the override; P1.3).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\nposition 0 0 0\n}\n"
			"override_object\n{\nname o\nposition 5 0 0\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		Check( j->GetObjectOverrideCount() > 0, "override_object: the derive recorded the override (NoteObjectOverride)" );
		NodeId gid = DocFindByName( doc, "sphere_geometry/g" );
		std::vector<NodeId> closure = DocEditClosure( doc, gid );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( doc, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "incremental REFUSED when the doc has an override_object (P1.3)" );
		j->release();
	}

	// A value edit introducing a DANGLING reference -> REFUSED atomically (whole-plan
	// preflight; nothing mutated -- review P1.7).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const std::string before = DumpJob( *j );
		const NodeId mId = DocFindByName( doc, "lambertian_material/m" );
		Document docD = DocSetParamValue( doc, mId, "reflectance", 0, "nosuchpainter" );
		std::vector<NodeId> closure = DocEditClosure( docD, mId );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( docD, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "dangling-reference edit REFUSED (preflight; P1.7)" );
		Check( DumpJob( *j ) == before, "dangling-reference edit refused ATOMICALLY -- nothing mutated (P1.7)" );
		j->release();
	}

	// A dangling reference edit (ior -> a non-existent name) must refuse atomically.  Historical:
	// ior was {Painter,Function} and this guarded the P1.7 "Function-gap" -- the preflight must
	// check EVERY referenceCategory, else a Function-named ior would pass a Painter-only
	// preflight, get dropped, then fail to re-Finalize -> permanently gone.  Workstream #2 made
	// ior {Painter} (the engine resolves it via scalar-then-colour painter, NEVER a Function),
	// so the gap is gone for ior; "nosuchfunc" is now caught by the Painter preflight.  The
	// all-categories preflight loop (Cst.cpp ~1335) still stands for any future multi-cat slot.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"perfectrefractor_material\n{\nname glass\nrefractance p\nior 1.5\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial glass\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const std::string before = DumpJob( *j );
		const bool hadGlass = j->GetMaterials() && j->GetMaterials()->GetItem( "glass" ) != 0;
		const NodeId mId = DocFindByName( doc, "perfectrefractor_material/glass" );
		Document docD = DocSetParamValue( doc, mId, "ior", 0, "nosuchfunc" );
		std::vector<NodeId> closure = DocEditClosure( docD, mId );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( docD, *j, closure, &di );
		const bool stillGlass = j->GetMaterials() && j->GetMaterials()->GetItem( "glass" ) != 0;
		Check( hadGlass, "dangling-ior: precondition -- glass material derived" );
		Check( applied == 0 && !di.empty(), "dangling-ior: dangling ior ref REFUSED (preflight checks the Painter managers -- ior is now {Painter})" );
		Check( stillGlass && DumpJob( *j ) == before, "dangling-ior: refused ATOMICALLY -- the material is NOT dropped (review P1.7 Function-gap)" );
		j->release();
	}

	// ROLLBACK (review #1, Part A): a value edit that PASSES the preflight but FAILS the
	// re-Finalize must leave the Job UNMUTATED.  A NUMERIC in a pure-painter slot is the
	// canonical case: `reflectance 0.5` looks like a literal to the preflight (skipped), so
	// the material is dropped -- then AddMaterial cannot resolve "0.5" as a painter and the
	// re-Finalize fails.  Without the rollback the material would be permanently gone; with
	// it, the captured original is restored and DumpJob is byte-identical to pre-edit.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const std::string before = DumpJob( *j );
		const IMaterial* preMat = j->GetMaterials() ? j->GetMaterials()->GetItem( "m" ) : 0;
		const NodeId mId = DocFindByName( doc, "lambertian_material/m" );
		Document docD = DocSetParamValue( doc, mId, "reflectance", 0, "0.5" );   // numeric in a pure-painter slot
		std::vector<NodeId> closure = DocEditClosure( docD, mId );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( docD, *j, closure, &di );
		const IMaterial* postMat = j->GetMaterials() ? j->GetMaterials()->GetItem( "m" ) : 0;
		Check( applied == 0 && !di.empty(), "rollback: numeric-in-painter-slot re-Finalize FAILS (applied 0 + diagnosed)" );
		Check( postMat != 0, "rollback: the material is RESTORED, not left dropped (review #1 Part A)" );
		Check( postMat == preMat, "rollback: the ORIGINAL material instance is restored (capture-and-restore)" );
		Check( DumpJob( *j ) == before, "rollback: Job byte-identical to pre-edit -- atomic on the Finalize-failure path" );
		j->release();
	}

	// INTERLEAVING (review #1 -> workstream #3): a closure where an OBJECT and a later non-object
	// ENTITY both consume the edited chunk used to be REFUSED (the entity-only rollback could not
	// restore a re-pointed object if the later entity failed).  Workstream #3 sorts the apply
	// ENTITIES-FIRST so objects are re-pointed LAST -- a failure is always at an entity before any
	// object is touched -- so the closure now APPLIES.  `base` is referenced by BOTH object `o`
	// and (later) luminaire material `lum`; closure(base) = [base, o, lum], applied entities-first.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname base\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial base\n}\n"
			"lambertian_luminaire_material\n{\nname lum\nexitance p\nmaterial base\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const std::string before = DumpJob( *j );
		const NodeId baseId = DocFindByName( doc, "lambertian_material/base" );
		std::vector<NodeId> closure = DocEditClosure( doc, baseId );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( doc, *j, closure, &di );
		Check( closure.size() >= 3, "interleaving: closure(base) includes base + o + lum" );
		Check( applied >= 3, "interleaving: object-before-later-entity closure now APPLIES entities-first (was refused; workstream #3)" );
		Check( DumpJob( *j ) == before, "interleaving: re-applying the closure with unchanged values is idempotent (consistent re-derive)" );
		j->release();
	}

	// INTERLEAVING -- a REAL value edit through the interleaved closure matches a FULL derive
	// (proves entities-first is CORRECT, not merely non-crashing -- the idempotent re-apply above
	// would pass for any successful apply; this pins the actual result to the ground truth).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"uniformcolor_painter\n{\nname p2\ncolor 0.1 0.2 0.3\n}\n"
			"lambertian_material\n{\nname base\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial base\n}\n"
			"lambertian_luminaire_material\n{\nname lum\nexitance p\nmaterial base\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const NodeId baseId = DocFindByName( doc, "lambertian_material/base" );
		Document docE = DocSetParamValue( doc, baseId, "reflectance", 0, "p2" );   // re-point base.reflectance p -> p2
		std::vector<NodeId> closure = DocEditClosure( docE, baseId );
		std::vector<std::string> di; int applied = DeriveToJobIncremental( docE, *j, closure, &di );
		Job* jFull = new Job(); std::vector<std::string> dF; DeriveToJob( docE, *jFull, &dF );   // ground truth
		Check( applied >= 3, "interleaving-edit: a real value edit through the interleaved closure APPLIES" );
		Check( DumpJob( *j ) == DumpJob( *jFull ), "interleaving-edit: incremental result == full derive of the edited doc (entities-first is correct)" );
		j->release(); jFull->release();
	}

	// INTERLEAVING -- a re-Finalize FAILURE through the interleaved closure rolls back ATOMICALLY:
	// `o` is never stranded, because entities-first re-points `o` only after every entity succeeds,
	// so a base/lum failure leaves `o` untouched (the exact reason the refusal could be removed).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname base\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial base\n}\n"
			"lambertian_luminaire_material\n{\nname lum\nexitance p\nmaterial base\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const std::string before = DumpJob( *j );
		const NodeId baseId = DocFindByName( doc, "lambertian_material/base" );
		Document docD = DocSetParamValue( doc, baseId, "reflectance", 0, "0.5" );   // numeric in a pure-painter slot -> re-Finalize fails
		std::vector<NodeId> closure = DocEditClosure( docD, baseId );
		std::vector<std::string> di; int applied = DeriveToJobIncremental( docD, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "interleaving-fail: a re-Finalize failure in the interleaved closure is refused" );
		Check( DumpJob( *j ) == before, "interleaving-fail: rolled back ATOMICALLY -- base+lum restored, object o never stranded" );
		j->release();
	}

	// OBJECT NUMERIC (review #1, 2nd pass): a numeric in an object reference slot bypasses the
	// preflight literal-skip; interior_medium is applied by a SEPARATE SetObjectInteriorMedium
	// AFTER AddObject re-points (and MOVES) the object, so without the refusal the object would
	// be half-mutated + the TLAS left stale. The preflight now REFUSES it atomically.
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"homogeneous_medium\n{\nname med\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\ninterior_medium med\nposition 0 0 0\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const std::string before = DumpJob( *j );
		const NodeId oId = DocFindByName( doc, "standard_object/o" );
		Document docM = DocSetParamValue( doc, oId, "position", 0, "5 0 0" );       // moves the object
		docM = DocSetParamValue( docM, oId, "interior_medium", 0, "0.5" );          // numeric -> post-AddObject failure
		std::vector<NodeId> closure = DocEditClosure( docM, oId );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( docM, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "object-numeric: numeric interior_medium (post-AddObject) REFUSED (applied 0 + diagnosed, review #1)" );
		Check( DumpJob( *j ) == before, "object-numeric: refused ATOMICALLY -- object NOT moved, TLAS untouched (nothing mutated)" );
		j->release();
	}

	// OBJECT VECTOR ARITY UNDER A PARENT CHAIN (DL-32 round-2 review, P2-2).
	// Cst.cpp's rollback design (the "PART A" comment block above the entity
	// capture loop, and the "Objects are NOT captured" comment on it) argues
	// atomicity from "a failure can only occur at an entity, BEFORE any
	// object is touched" -- entities are captured/restored on a re-Finalize
	// failure; objects are not, because the slot-precise preflight validates
	// every object's REFERENCE param before any mutation, and the
	// entities-first sort means no object is reached until every entity has
	// already succeeded.
	//
	// DL-32 round 2 added a SECOND way an object's OWN Finalize can fail: a
	// wrong-arity position/orientation/quaternion/scale/matrix.  The
	// preflight does not see it (it only validates Reference-kind params),
	// and unlike a Finalize() `return false`, `ParseStateBag::GetVec3` does
	// NOT abort the caller -- it zero-fills the output and only LATCHES
	// `HadHardError()`, so the object's own Finalize keeps running and calls
	// `pJob.AddObject(...)` with the zero-filled value BEFORE the apply loop
	// notices the latch and gives up.  That mutation is never undone: only
	// non-object entities are captured/restored.
	//
	// Grounded in what the closure actually contains (checked below, not
	// assumed): editing `parentObj` closes over {parentObj, childObj} --
	// both objects, no entities (an object's dependents, via `parent`, are
	// only ever OTHER objects) -- sorted entities-first-then-by-document-
	// index, so parentObj (declared first) is always processed before
	// childObj.  The loop breaks at parentObj, so childObj's own Finalize is
	// NEVER called -- its own `position` param is never touched.
	//
	// Measured anyway: childObj's WORLD bbox is corrupted too.
	// `DeriveToJobIncremental`'s failure branch still calls
	// `pJob.ComposeObjectHierarchy()` (kept for a different reason -- the 87
	// step 2 "detached child" self-heal) before returning 0, and that call
	// recomposes EVERY child's world transform from its parent's CURRENT
	// (now zero-filled) local transform.  So the "leaves every sibling
	// object untouched" reading of the old comment is FALSE for a parent
	// chain: the API reports the edit as refused (applied 0 + a diagnostic,
	// matching the documented contract for every OTHER refusal in this
	// suite), but the live Job is left with BOTH the edited parent and every
	// descendant showing a wrong world transform, and nothing here triggers
	// a corrective full re-derive.
	//
	// Filed as DL-156 (docs/DEBT_LEDGER.md) -- fix recipe: extend `ObjState`
	// to also snapshot each closure object's pre-edit LOCAL transform, add
	// an object-transform rollback that restores it before
	// `ComposeObjectHierarchy()` runs on the failure path, mirroring
	// `rollbackEntities()`.  This test PINS the CONFIRMED-CURRENT (not yet
	// fixed) behaviour, both so a future change cannot make it worse
	// unnoticed and so a future fix is caught (these two assertions will
	// need to flip when DL-156 closes).
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname parentObj\ngeometry g\nposition 5 0 0\n}\n"
			"standard_object\n{\nname childObj\ngeometry g\nparent parentObj\nposition 1 0 0\n}\n";
		Document doc = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		Check( d0.empty(), "arity-parent-chain: baseline scene derives cleanly" );
		const std::string before = DumpJob( *j );
		Check( before.find( "parentObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[4 -1 -1 .. 6 1 1]" ) != std::string::npos,
		       "arity-parent-chain: baseline parentObj bbox is centred at its authored position (5,0,0)" );
		Check( before.find( "childObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[5 -1 -1 .. 7 1 1]" ) != std::string::npos,
		       "arity-parent-chain: baseline childObj bbox is centred at parent+local (5,0,0)+(1,0,0)=(6,0,0)" );
		const NodeId pId = DocFindByName( doc, "standard_object/parentObj" );
		Document docM = DocSetParamValue( doc, pId, "position", 0, "-4 4" );   // wrong arity: 2 tokens, not 3
		std::vector<NodeId> closure = DocEditClosure( docM, pId );
		Check( closure.size() == 2, "arity-parent-chain: closure is exactly {parentObj, childObj} -- no entities" );
		std::vector<std::string> di;
		int applied = DeriveToJobIncremental( docM, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "arity-parent-chain: malformed parent position REFUSED (applied 0 + diagnosed)" );
		const std::string after = DumpJob( *j );
		Check( after == before,
		       "arity-parent-chain: DL-156 -- atomic refusal: dump after == dump before (neither parent nor child moved)" );
		Check( after.find( "parentObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[4 -1 -1 .. 6 1 1]" ) != std::string::npos,
		       "arity-parent-chain: DL-156 -- parentObj bbox is unchanged at authored position (5,0,0)" );
		Check( after.find( "childObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[5 -1 -1 .. 7 1 1]" ) != std::string::npos,
		       "arity-parent-chain: DL-156 -- childObj bbox is unchanged at parent+local (6,0,0)" );

		// DL-156: matrix-arity case. A malformed 12-token matrix (needs 16) on parentObj is refused
		// before mutation, leaving parent and child bboxes unchanged.
		{
			Document docMat = DocSetOrAddParamValue( doc, pId, "matrix", 0, "1 0 0 0  0 1 0 0  0 0 1 0" ); // 12 tokens, not 16
			std::vector<NodeId> closureMat = DocEditClosure( docMat, pId );
			std::vector<std::string> diMat;
			int appliedMat = DeriveToJobIncremental( docMat, *j, closureMat, &diMat );
			Check( appliedMat == 0 && !diMat.empty(), "arity-parent-chain: malformed parent matrix REFUSED (applied 0 + diagnosed)" );
			const std::string afterMat = DumpJob( *j );
			Check( afterMat == before, "arity-parent-chain: malformed matrix refusal mutated NOTHING" );
			Check( afterMat.find( "parentObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[4 -1 -1 .. 6 1 1]" ) != std::string::npos,
			       "arity-parent-chain: parentObj bbox unchanged after malformed matrix refusal" );
			Check( afterMat.find( "childObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[5 -1 -1 .. 7 1 1]" ) != std::string::npos,
			       "arity-parent-chain: childObj bbox unchanged after malformed matrix refusal" );
		}

		// DL-156: quaternion-arity case. A malformed 5-token quaternion (needs 4) on parentObj is refused
		// before mutation, leaving parent and child bboxes unchanged.
		{
			Document docQuat = DocSetOrAddParamValue( doc, pId, "quaternion", 0, "0 0 0 1 0" ); // 5 tokens, not 4
			std::vector<NodeId> closureQuat = DocEditClosure( docQuat, pId );
			std::vector<std::string> diQuat;
			int appliedQuat = DeriveToJobIncremental( docQuat, *j, closureQuat, &diQuat );
			Check( appliedQuat == 0 && !diQuat.empty(), "arity-parent-chain: malformed parent quaternion REFUSED (applied 0 + diagnosed)" );
			const std::string afterQuat = DumpJob( *j );
			Check( afterQuat == before, "arity-parent-chain: malformed quaternion refusal mutated NOTHING" );
			Check( afterQuat.find( "parentObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[4 -1 -1 .. 6 1 1]" ) != std::string::npos,
			       "arity-parent-chain: parentObj bbox unchanged after malformed quaternion refusal" );
			Check( afterQuat.find( "childObj geometry=g material=(none) modifier=(none) shader=(none) radiance_map=(none) interior_medium=(none) visible=1 bbox=[5 -1 -1 .. 7 1 1]" ) != std::string::npos,
			       "arity-parent-chain: childObj bbox unchanged after malformed quaternion refusal" );
		}
		j->release();
	}

	// OPTIONAL-SLOT REMOVAL (workstream #3): removing radiance_map from a stable object CLEARS it in
	// place and matches a FULL derive of the edited doc (a fresh object has the slot unset).
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\nradiance_map p\n}\n" );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const NodeId oId = DocFindByName( doc, "standard_object/o" );
		Document docE = DocSetParamValue( doc, oId, "radiance_map", 0, "none" );
		std::vector<NodeId> closure = DocEditClosure( docE, oId );
		std::vector<std::string> di; int applied = DeriveToJobIncremental( docE, *j, closure, &di );
		Job* jFull = new Job(); std::vector<std::string> dF; DeriveToJob( docE, *jFull, &dF );
		IObjectPriv* o = j->GetObjects() ? j->GetObjects()->GetItem( "o" ) : 0;
		Check( applied >= 1, "removal radiance_map: edit applies in place (not refused)" );
		Check( o && o->GetRadianceMap() == 0, "removal radiance_map: slot CLEARED" );
		Check( DumpJob( *j ) == DumpJob( *jFull ), "removal radiance_map: incremental == full derive of the edited doc" );
		j->release(); jFull->release();
	}

	// OPTIONAL-SLOT REMOVAL (workstream #3): removing a modifier from a stable object CLEARS
	// it in place and matches a FULL derive of the edited doc (a fresh object has the slot
	// unset).  This block was added in the relief-modifier arc as the twin of an identical
	// one over `bumpmap_modifier`; that chunk was REMOVED 2026-09-06
	// (docs/RELIEF_MODIFIER_DESIGN.md 7.5) and its block went with it, leaving this one as
	// the modifier-slot removal check.  `height` is a SCALAR-painter reference (a colour
	// painter is refused there), hence the dedicated scalar_painter.
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"scalar_painter\n{\nname h\nvalue 0.1\n}\n"
			"relief_modifier\n{\nname r\nheight h\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\nmodifier r\n}\n" );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const NodeId oId = DocFindByName( doc, "standard_object/o" );
		Document docE = DocSetParamValue( doc, oId, "modifier", 0, "none" );
		std::vector<NodeId> closure = DocEditClosure( docE, oId );
		std::vector<std::string> di; int applied = DeriveToJobIncremental( docE, *j, closure, &di );
		Job* jFull = new Job(); std::vector<std::string> dF; DeriveToJob( docE, *jFull, &dF );
		IObjectPriv* o = j->GetObjects() ? j->GetObjects()->GetItem( "o" ) : 0;
		Check( applied >= 1, "removal relief_modifier: edit applies in place (not refused)" );
		Check( o && o->GetModifier() == 0, "removal relief_modifier: slot CLEARED" );
		Check( DumpJob( *j ) == DumpJob( *jFull ), "removal relief_modifier: incremental == full derive of the edited doc" );
		j->release(); jFull->release();
	}

	// OPTIONAL-SLOT REMOVAL (workstream #3): removing interior_medium from a stable object CLEARS it in
	// place and matches a FULL derive of the edited doc (a fresh object has the slot unset).
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"homogeneous_medium\n{\nname med\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\ninterior_medium med\n}\n" );
		Job* j = new Job(); std::vector<std::string> d0; DeriveToJob( doc, *j, &d0 );
		const NodeId oId = DocFindByName( doc, "standard_object/o" );
		Document docE = DocSetParamValue( doc, oId, "interior_medium", 0, "none" );
		std::vector<NodeId> closure = DocEditClosure( docE, oId );
		std::vector<std::string> di; int applied = DeriveToJobIncremental( docE, *j, closure, &di );
		Job* jFull = new Job(); std::vector<std::string> dF; DeriveToJob( docE, *jFull, &dF );
		IObjectPriv* o = j->GetObjects() ? j->GetObjects()->GetItem( "o" ) : 0;
		Check( applied >= 1, "removal interior_medium: edit applies in place (not refused)" );
		Check( o && o->GetInteriorMedium() == 0, "removal interior_medium: slot CLEARED" );
		Check( DumpJob( *j ) == DumpJob( *jFull ), "removal interior_medium: incremental == full derive of the edited doc" );
		j->release(); jFull->release();
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstIncrementalSafetyTest

// ============================================================================
//  Sub-suite: CstMaintainedGraphTest (from CstMaintainedGraphTest.cpp)
// ============================================================================
namespace Suite_CstMaintainedGraphTest {
//////////////////////////////////////////////////////////////////////
//
//  CstMaintainedGraphTest.cpp - slice 5 of docs/agentic-redesign/21-stable-apply-
//  and-resolver.md: the MAINTAINED-GRAPH closure primitive.  BuildReferenceGraph now
//  computes a reverse adjacency (`dependents`) in its single pass, so a caller holding
//  a (cached, stamp-validated) graph finds an edit's closure via
//  DocEditClosure(changedChunkId, graph) -- a pure O(closure . log N) reverse-BFS with
//  no document re-trace.  Locks in:
//    [equivalence] the (id, graph) overload yields the SAME closure as the from-scratch
//                  (doc, id) overload, across transitive / shared / multi-dependent /
//                  self-reference / leaf seeds.
//    [reuse]       one BuildReferenceGraph serves many closure queries (the holder
//                  amortises the O(N log N) trace over all edits between rebuilds).
//    [stamp-reuse] a graph-NEUTRAL edit (a non-reference value) leaves the stamp stable,
//                  so reusing the OLD graph on the edited doc still yields the correct
//                  closure; a graph-CHANGING edit (a reference re-point / rename) moves
//                  the stamp -- a STAMP-GATED holder would rebuild (the actual
//                  MaintainedReferenceGraph instead decides the edit class from the edit and
//                  updates a reference edit INCREMENTALLY; see [maintained-incremental]).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

// Closures are returned in unspecified order; compare as SETS.
static bool SameClosure( std::vector<NodeId> a, std::vector<NodeId> b )
{
	std::sort( a.begin(), a.end() );
	std::sort( b.begin(), b.end() );
	return a == b;
}

// Full graph equivalence: stamp (exact) + dependents (exact set-map) + edges (order-insensitive).
static bool SameGraph( const ReferenceGraph& a, const ReferenceGraph& b )
{
	if( a.stamp != b.stamp || a.dependents != b.dependents ) return false;
	std::vector<std::pair<NodeId,NodeId> > ea, eb;
	for( const ReferenceUse& e : a.edges ) ea.push_back( std::make_pair( e.sourceValueNodeId, e.targetNodeId ) );
	for( const ReferenceUse& e : b.edges ) eb.push_back( std::make_pair( e.sourceValueNodeId, e.targetNodeId ) );
	std::sort( ea.begin(), ea.end() ); std::sort( eb.begin(), eb.end() );
	return ea == eb;
}

int Run()
{
	std::printf( "CstMaintainedGraphTest -- slice 5 (maintained-graph closure: equivalence / reuse / stamp)\n" );

	// painter p -> material m (+ m2) -> geometry g -> object o; o2 also -> m (shared).
	const std::string scene =
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
		"lambertian_material\n{\nname m\nreflectance p\n}\n"
		"lambertian_material\n{\nname m2\nreflectance p\n}\n"
		"sphere_geometry\n{\nname g\nradius 1\n}\n"
		"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n"
		"standard_object\n{\nname o2\ngeometry g\nmaterial m\n}\n";

	// [equivalence] the (id, graph) overload == the from-scratch (doc, id) overload, for
	// every seed shape (transitive painter, shared material, geometry, leaf object).
	{
		Document doc = ParseToCst( scene );
		const ReferenceGraph g = BuildReferenceGraph( doc );
		const char* seeds[] = { "uniformcolor_painter/p", "lambertian_material/m",
			"lambertian_material/m2", "sphere_geometry/g", "standard_object/o" };
		bool allEq = true;
		for( const char* s : seeds ) {
			const NodeId id = DocFindByName( doc, s );
			if( !SameClosure( DocEditClosure( id, g ), DocEditClosure( doc, id ) ) ) allEq = false;
		}
		Check( allEq, "(id, graph) closure == (doc, id) closure for transitive/shared/geometry/leaf seeds" );

		// Concrete shapes: painter p reaches p + both materials + both objects (transitive);
		// shared g reaches g + both objects; leaf o reaches just o.
		Check( DocEditClosure( DocFindByName( doc, "uniformcolor_painter/p" ), g ).size() == 5, "closure(painter p) = {p, m, m2, o, o2} = 5 (transitive over the graph)" );
		Check( DocEditClosure( DocFindByName( doc, "sphere_geometry/g" ), g ).size() == 3, "closure(geometry g) = {g, o, o2} = 3 (shared by both objects)" );
		Check( DocEditClosure( DocFindByName( doc, "lambertian_material/m" ), g ).size() == 3, "closure(material m) = {m, o, o2} = 3" );
		Check( DocEditClosure( DocFindByName( doc, "standard_object/o" ), g ).size() == 1, "closure(object o) = {o} = 1 (a leaf -- nothing references it)" );
	}

	// [self-reference] a scalar_painter whose graph references itself must not loop or
	// inflate the closure -- the from-scratch path excludes self-edges, the graph path
	// must match.
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"scalar_painter\n{\nname s\nfile noise.dat\nmultiply s s\n}\n" );
		const ReferenceGraph g = BuildReferenceGraph( doc );
		const NodeId sid = DocFindByName( doc, "scalar_painter/s" );
		if( sid != 0 ) {
			Check( SameClosure( DocEditClosure( sid, g ), DocEditClosure( doc, sid ) ), "self-reference: (id, graph) == (doc, id)" );
			Check( DocEditClosure( sid, g ).size() == 1, "self-reference closure = {s} (the self-edge is excluded, no inflation/loop)" );
		} else {
			std::printf( "  (skip self-reference: scalar_painter did not parse in this build)\n" );
		}
	}

	// [reuse] ONE BuildReferenceGraph serves many closure queries (the holder amortises
	// the O(N log N) trace) -- every query matches its from-scratch closure.
	{
		Document doc = ParseToCst( scene );
		const ReferenceGraph g = BuildReferenceGraph( doc );
		std::vector<NodeRef> dummy;   // (no-op: just exercise repeated queries on ONE graph)
		bool allEq = true;
		for( int rep = 0; rep < 3; ++rep )
			for( const char* s : { "uniformcolor_painter/p", "lambertian_material/m", "sphere_geometry/g", "standard_object/o2" } ) {
				const NodeId id = DocFindByName( doc, s );
				if( !SameClosure( DocEditClosure( id, g ), DocEditClosure( doc, id ) ) ) allEq = false;
			}
		Check( allEq, "reuse: 12 closure queries over ONE cached graph all match from-scratch" );
	}

	// [stamp-reuse] the holder's reuse rule: reuse the cached graph iff the doc's stamp is
	// unchanged.  A graph-NEUTRAL edit (sphere radius -- a non-reference value) keeps the
	// stamp stable, so reusing the OLD graph on the edited doc yields the correct closure.
	{
		Document doc = ParseToCst( scene );
		const ReferenceGraph g0 = BuildReferenceGraph( doc );
		const NodeId gid = DocFindByName( doc, "sphere_geometry/g" );

		// graph-NEUTRAL edit: sphere radius.  Stamp stable -> the OLD graph is still valid,
		// and the closure over g0 on the edited doc matches a from-scratch closure.
		Document docR = DocSetParamValue( doc, gid, "radius", 0, "2" );
		Check( BuildReferenceGraph( docR ).stamp == g0.stamp, "graph-neutral edit (radius): stamp STABLE -> cached graph reusable" );
		Check( SameClosure( DocEditClosure( gid, g0 ), DocEditClosure( docR, gid ) ), "reuse-on-stable-stamp: old graph yields the correct closure on the edited doc" );

		// graph-CHANGING edit: re-point o2's material m -> m2.  Stamp moves -> a STAMP-GATED holder
		// MUST rebuild (the actual MaintainedReferenceGraph updates incrementally -- see [maintained]);
		// the rebuilt graph yields the new closure (m's dependents shrink).
		const NodeId o2 = DocFindByName( doc, "standard_object/o2" );
		Document docP = DocSetParamValue( doc, o2, "material", 0, "m2" );
		const ReferenceGraph g1 = BuildReferenceGraph( docP );
		Check( g1.stamp != g0.stamp, "graph-changing edit (reference re-point): stamp MOVES -> rebuild signalled" );
		Check( DocEditClosure( DocFindByName( docP, "lambertian_material/m" ), g1 ).size() == 2, "after re-point, closure(m) = {m, o} = 2 (o2 no longer depends on m)" );
		Check( DocEditClosure( DocFindByName( docP, "lambertian_material/m2" ), g1 ).size() == 2, "after re-point, closure(m2) = {m2, o2} = 2 (o2 now depends on m2)" );
	}

	// [stamp-nodeid] (review P1.5) erase + reinsert a byte-IDENTICAL chunk -> a NEW NodeId
	// with the SAME content.  The graph's edges/dependents are NodeId-KEYED, so a holder
	// reusing the old graph on the new doc would walk a DEAD NodeId.  The stamp must MOVE.
	// Red-proven by folding each chunk's NodeId into the stamp; without it (content-only),
	// this would be a false-stable.
	{
		Document d = ParseToCst( scene );
		const NodeId mId = DocFindByName( d, "lambertian_material/m" );
		const unsigned long long s0 = BuildReferenceGraph( d ).stamp;
		NodeRef mNode;
		const int idx = DocIndexOfNodeId( d, mId, &mNode );
		Check( idx >= 0 && mNode, "stamp-nodeid: located the chunk to erase+reinsert" );
		Document d1 = DocEraseItem( d, idx );
		Document d2 = DocInsertItem( d1, idx, mNode );   // identical content, NEW NodeId
		Check( DocFindByName( d2, "lambertian_material/m" ) != mId, "stamp-nodeid: the reinserted chunk has a NEW NodeId" );
		Check( BuildReferenceGraph( d2 ).stamp != s0, "stamp-nodeid: erase+reinsert-IDENTICAL MOVES the stamp (NodeId folded -- no false-stable, review P1.5)" );
	}

	// [maintained] (review P1.6) the holder keeps the graph in sync from the EDIT (O(log N)
	// decision), not by recomputing the stamp: a non-reference value edit REUSES the graph
	// (no rebuild), a reference / cp edit updates INCREMENTALLY (#4b), a name edit REBUILDS;
	// the closure stays correct either way.
	{
		Document d = ParseToCst( scene );
		MaintainedReferenceGraph mg( d );
		// non-reference value edit (sphere radius): graph REUSED, no rebuild.
		mg.SetParamValue( DocFindByName( mg.Doc(), "sphere_geometry/g" ), "radius", 0, "2" );
		Check( !mg.LastEditRebuilt(), "maintained: non-reference value edit (radius) REUSES the graph (no rebuild)" );
		{ const NodeId gid = DocFindByName( mg.Doc(), "sphere_geometry/g" );
		  Check( SameClosure( mg.EditClosure( gid ), DocEditClosure( mg.Doc(), gid ) ), "maintained: closure correct after a REUSED edit" ); }
		// reference re-point (object material m -> m2): graph updated INCREMENTALLY (#4b), no rebuild.
		mg.SetParamValue( DocFindByName( mg.Doc(), "standard_object/o" ), "material", 0, "m2" );
		Check( !mg.LastEditRebuilt(), "maintained: reference re-point (material) updates INCREMENTALLY (no rebuild, #4b)" );
		Check( SameGraph( mg.Graph(), BuildReferenceGraph( mg.Doc() ) ), "maintained: incremental reference re-point == from-scratch (stamp + dependents + edges)" );
		{ const NodeId mid2 = DocFindByName( mg.Doc(), "lambertian_material/m2" );
		  Check( SameClosure( mg.EditClosure( mid2 ), DocEditClosure( mg.Doc(), mid2 ) ), "maintained: closure correct after an INCREMENTAL edit" ); }
		// name edit (rename via value): graph REBUILT.
		mg.SetParamValue( DocFindByName( mg.Doc(), "lambertian_material/m2" ), "name", 0, "mRenamed" );
		Check( mg.LastEditRebuilt(), "maintained: a `name` edit REBUILDS the graph" );
	}

	// [maintained-cp] (review #2, 2nd pass) a piecewise_linear_function2d.cp edit carries a
	// TRACED Function1D ref even though `cp` is a String param -- the maintained graph must
	// update INCREMENTALLY on it (cp is a traced Function1D ref; #4b) and the closure must reflect it.
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname f1\ncp 0 0\ncp 1 1\n}\n"
			"piecewise_linear_function\n{\nname f2\ncp 0 0\ncp 1 1\n}\n"
			"piecewise_linear_function2d\n{\nname p2\ncp 0.0 f1\n}\n" );
		MaintainedReferenceGraph mg( d );
		const NodeId p2 = DocFindByName( mg.Doc(), "piecewise_linear_function2d/p2" );
		mg.SetParamValue( p2, "cp", 0, "0.0 f2" );   // re-point the cp's Function1D f1 -> f2
		Check( !mg.LastEditRebuilt(), "maintained-cp: a plf2d cp edit updates INCREMENTALLY (cp's traced Function1D ref, #4b)" );
		Check( SameGraph( mg.Graph(), BuildReferenceGraph( mg.Doc() ) ), "maintained-cp: incremental cp edit == from-scratch" );
		const NodeId f2 = DocFindByName( mg.Doc(), "piecewise_linear_function/f2" );
		bool f2HasP2 = false; for( NodeId n : mg.EditClosure( f2 ) ) if( n == p2 ) f2HasP2 = true;
		Check( f2HasP2, "maintained-cp: after the edit, closure(f2) includes the plf2d (new cp ref traced)" );
	}

	// [stamp-reorder] (review P1) the COMMUTATIVE stamp (#4a) must still reflect ORDER-SENSITIVE
	// resolution: namespace lookup is FIRST-WINS on duplicate definitions, so swapping two same-
	// named producers flips the resolved edge -- and the stamp MUST move even though the per-chunk
	// content SUM is identical (SAME NodeIds, reordered).  Without folding the RESOLVED TARGET
	// NodeId into the consumer's per-chunk stamp, the sum is stable -> false "graph unchanged" -> a
	// stamp-gated holder reuses a stale dependency.  DocReparse carries the duplicate producers'
	// NodeIds BY CONTENT, so the reordered reparse is the EXACT same-NodeId reorder (two independent
	// parses would differ trivially by NodeId and not isolate the bug).
	{
		auto resolvedTarget = []( const ReferenceGraph& g, NodeId src ) -> NodeId {
			for( const ReferenceUse& e : g.edges ) if( e.sourceValueNodeId == src ) return e.targetNodeId;
			return 0;
		};
		const std::string s1 =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"sphere_geometry\n{\nname g\nradius 2\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		const std::string s2 =   // the two same-named producers SWAPPED (radius 2 first)
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 2\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";
		Document d1 = ParseToCst( s1 );
		Document d2 = DocReparse( d1, s2 );   // lineage carries g{r1}/g{r2} NodeIds BY CONTENT -> reordered, SAME NodeIds
		ReferenceGraph g1 = BuildReferenceGraph( d1 );
		ReferenceGraph g2 = BuildReferenceGraph( d2 );
		const NodeId og1 = DocParamId( d1, DocFindByName( d1, "standard_object/o" ), "geometry", 0 );
		const NodeId og2 = DocParamId( d2, DocFindByName( d2, "standard_object/o" ), "geometry", 0 );
		const NodeId t1 = resolvedTarget( g1, og1 );
		const NodeId t2 = resolvedTarget( g2, og2 );
		Check( t1 != 0 && t2 != 0 && t1 != t2, "stamp-reorder: swapping duplicate producers CHANGED the resolved object->geometry edge (first-wins)" );
		Check( g1.stamp != g2.stamp, "stamp-reorder: the stamp MOVED with the resolved edge (folds the resolved target NodeId -- review P1)" );
	}

	// [stamp-alias] (review P1, 2nd) the painter same-name ALIAS (PASS A mutual dependents) must be
	// ORDER-INSENSITIVE: for >=3 same-named MIXED-kind painters the OLD first-seen alias linked a
	// different SET depending on declaration order, while the commutative stamp stayed put -> same
	// stamp, DIFFERENT graph (closure).  The fix links ALL cross-kind same-name pairs (a function of
	// the chunk SET), so a reorder leaves the closure -- and the stamp -- unchanged.  DocReparse
	// carries the 3 painters' NodeIds BY CONTENT (distinct content), giving the exact same-NodeId
	// reorder (two independent parses would differ trivially by NodeId).
	{
		const std::string sA =
			"RISE ASCII SCENE 7\n"
			"scalar_painter\n{\nname q\nfile noise.dat\n}\n"
			"uniformcolor_painter\n{\nname q\ncolor 0.5 0.5 0.5\n}\n"
			"uniformcolor_painter\n{\nname q\ncolor 0.7 0.7 0.7\n}\n";
		const std::string sB =   // the scalar moved AFTER the first colour (reorder; SAME chunk set)
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname q\ncolor 0.5 0.5 0.5\n}\n"
			"scalar_painter\n{\nname q\nfile noise.dat\n}\n"
			"uniformcolor_painter\n{\nname q\ncolor 0.7 0.7 0.7\n}\n";
		Document dA = ParseToCst( sA );
		Document dB = DocReparse( dA, sB );   // carries scalar/colour0.5/colour0.7 NodeIds BY CONTENT -> reordered, SAME NodeIds
		const ReferenceGraph gA = BuildReferenceGraph( dA );
		const ReferenceGraph gB = BuildReferenceGraph( dB );
		const NodeId sqA = DocFindByName( dA, "scalar_painter/q" );
		const NodeId sqB = DocFindByName( dB, "scalar_painter/q" );
		if( sqA != 0 && sqB != 0 ) {
			const size_t clA = DocEditClosure( sqA, gA ).size();
			const size_t clB = DocEditClosure( sqB, gB ).size();
			Check( gA.stamp == gB.stamp, "stamp-alias: reorder of >=3 same-named painters -> stamp stable (same chunk SET)" );
			Check( clA == clB && clA == 3, "stamp-alias: closure(scalar q) = {scalar, 2 colours} = 3 in BOTH orders -> alias is ORDER-INSENSITIVE (same stamp => same graph)" );
		} else {
			std::printf( "  (skip stamp-alias: scalar_painter did not parse in this build)\n" );
		}
	}

	// [maintained-incremental] (#4b) a sequence of reference + cp edits each updates the held graph
	// INCREMENTALLY (LastEditRebuilt false) with the result EQUAL to a from-scratch BuildReferenceGraph
	// (stamp + dependents + edges); a NAME edit falls back to a full REBUILD.  The cost counter proves
	// the incremental edit does EXACTLY 1 ComputeChunkRefs call (vs N for a rebuild); that one call is O(this chunk's refs . log N).
	{
		MaintainedReferenceGraph mg( ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p1\ncolor 0.1 0.1 0.1\n}\n"
			"uniformcolor_painter\n{\nname p2\ncolor 0.2 0.2 0.2\n}\n"
			"lambertian_material\n{\nname m\nreflectance p1\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n" ) );
		const NodeId mId = DocFindByName( mg.Doc(), "lambertian_material/m" );
		// (a) reference re-point p1 -> p2: incremental, exactly 1 ComputeChunkRefs, == from-scratch.
		const unsigned long b1 = DebugChunkRefsComputed();
		mg.SetParamValue( mId, "reflectance", 0, "p2" );
		Check( !mg.LastEditRebuilt(), "incremental: reflectance re-point did NOT rebuild" );
		Check( DebugChunkRefsComputed() - b1 == 1, "incremental: reflectance re-point did EXACTLY 1 ComputeChunkRefs (1 call, not N)" );
		Check( SameGraph( mg.Graph(), BuildReferenceGraph( mg.Doc() ) ), "incremental: reflectance re-point graph == from-scratch" );
		// (b) reference -> none (drop the edge): incremental, the dependent is removed.
		mg.SetParamValue( mId, "reflectance", 0, "none" );
		Check( !mg.LastEditRebuilt() && SameGraph( mg.Graph(), BuildReferenceGraph( mg.Doc() ) ), "incremental: reflectance -> none drops the edge, == from-scratch" );
		// (c) none -> reference (add the edge back): incremental, correct.
		mg.SetParamValue( mId, "reflectance", 0, "p1" );
		Check( !mg.LastEditRebuilt() && SameGraph( mg.Graph(), BuildReferenceGraph( mg.Doc() ) ), "incremental: reflectance none -> p1 re-adds the edge, == from-scratch" );
		// (d) a NAME edit rebuilds (the namespace changes) -> ComputeChunkRefs runs for every chunk.
		const unsigned long b2 = DebugChunkRefsComputed();
		mg.SetParamValue( DocFindByName( mg.Doc(), "uniformcolor_painter/p1" ), "name", 0, "p1b" );
		Check( mg.LastEditRebuilt(), "rebuild: a name edit rebuilds" );
		Check( DebugChunkRefsComputed() - b2 >= 3, "rebuild: a name edit re-runs ComputeChunkRefs for EVERY chunk (>=3, not 1)" );
		Check( SameGraph( mg.Graph(), BuildReferenceGraph( mg.Doc() ) ), "rebuild: the rebuilt graph == from-scratch" );
	}

	// [maintained-incremental-cost] (#4b cost gate) the incremental reference edit's ComputeChunkRefs
	// count is invariant to document SIZE -- 1 at a small doc AND at a 50x-larger doc -- the committed
	// proof the maintained reference edit is O(this chunk's refs . log N), not O(N).
	{
		auto sceneOfN = []( int extra ) {
			std::string sc = "RISE ASCII SCENE 7\n"
				"uniformcolor_painter\n{\nname p1\ncolor 0.1 0.1 0.1\n}\n"
				"uniformcolor_painter\n{\nname p2\ncolor 0.2 0.2 0.2\n}\n"
				"lambertian_material\n{\nname m\nreflectance p1\n}\n";
			for( int i = 0; i < extra; ++i ) {                 // unrelated filler producers (grow N)
				char nm[32]; std::snprintf( nm, sizeof(nm), "f%d", i );
				sc += std::string("uniformcolor_painter\n{\nname ") + nm + "\ncolor 0.5 0.5 0.5\n}\n";
			}
			return sc;
		};
		unsigned long deltaSmall = 0, deltaLarge = 0;
		for( int pass = 0; pass < 2; ++pass ) {
			MaintainedReferenceGraph mg( ParseToCst( sceneOfN( pass == 0 ? 4 : 200 ) ) );
			const NodeId mId = DocFindByName( mg.Doc(), "lambertian_material/m" );
			const unsigned long b = DebugChunkRefsComputed();
			mg.SetParamValue( mId, "reflectance", 0, "p2" );
			( pass == 0 ? deltaSmall : deltaLarge ) = DebugChunkRefsComputed() - b;
		}
		Check( deltaSmall == 1 && deltaLarge == 1, "cost: an incremental reference edit does 1 ComputeChunkRefs at BOTH N+4 and N+200 (1 call, invariant to N)" );
	}

	// [maintained-alias-rebuild] (#4b) a reference edit on an ALIAS-involved painter (a same-name
	// colour+scalar pair) falls back to a full REBUILD -- its dependents entry is shared with the
	// painter same-name alias and can't be incrementally distinguished -- and the rebuild is correct.
	{
		MaintainedReferenceGraph mg( ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname base\ncolor 0.3 0.3 0.3\n}\n"
			"uniformcolor_painter\n{\nname base2\ncolor 0.7 0.7 0.7\n}\n"
			"function2d_painter\n{\nname x\nfunction2d base\n}\n"
			"scalar_painter\n{\nname x\nfile noise.dat\n}\n" ) );
		const NodeId fx = DocFindByName( mg.Doc(), "function2d_painter/x" );   // colour painter x, has a function2d ref
		const NodeId sx = DocFindByName( mg.Doc(), "scalar_painter/x" );       // scalar painter x -> alias(x,x)
		if( fx != 0 && sx != 0 ) {
			mg.SetParamValue( fx, "function2d", 0, "base2" );   // reference edit on the ALIAS-involved painter x
			Check( mg.LastEditRebuilt(), "alias: a reference edit on an ALIAS-involved painter REBUILDS (conservative guard, #4b)" );
			Check( SameGraph( mg.Graph(), BuildReferenceGraph( mg.Doc() ) ), "alias: the conservative rebuild is correct (== from-scratch)" );
		} else {
			std::printf( "  (skip maintained-alias-rebuild: function2d_painter/scalar_painter did not parse)\n" );
		}
	}

	// [vitreous-enamel surfaces] the enamel merge's new reference edges are graph-
	// visible and dimension-precise: homogeneous_medium.absorption_spectral /
	// .scattering_spectral -> Function1D curve, standard_object.modifier ->
	// glint_modifier, and object.interior_medium -> the medium.  Editing the curve
	// must pull the medium AND (transitively) the object into the closure; editing
	// the modifier must pull the object.
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname curve\ncp 400 0.5\ncp 700 1.5\n}\n"
			"homogeneous_medium\n{\nname med\nabsorption 0.1 0.1 0.1\nscattering 0.0 0.0 0.0\nphase isotropic\nabsorption_spectral curve\nscattering_spectral curve\n}\n"
			"glint_modifier\n{\nname gl\ndensity 100\ncoverage 0.3\nfill 0.5\nspread 8\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial m\nmodifier gl\ninterior_medium med\n}\n" );
		const ReferenceGraph g = BuildReferenceGraph( doc );
		const NodeId curve = DocFindByName( doc, "piecewise_linear_function/curve" );
		const NodeId gl    = DocFindByName( doc, "glint_modifier/gl" );
		if( curve != 0 && gl != 0 ) {
			Check( SameClosure( DocEditClosure( curve, g ), DocEditClosure( doc, curve ) ), "enamel: (id, graph) == (doc, id) for the spectral curve seed" );
			Check( DocEditClosure( curve, g ).size() == 3, "enamel: closure(curve) = {curve, med, o} = 3 (medium via absorption/scattering_spectral, object via interior_medium)" );
			Check( DocEditClosure( gl, g ).size() == 2, "enamel: closure(glint gl) = {gl, o} = 2 (object via the modifier slot)" );
		} else {
			std::printf( "  (skip vitreous-enamel surfaces: glint_modifier / piecewise_linear_function did not parse)\n" );
		}
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstMaintainedGraphTest

// ============================================================================
//  Sub-suite: CstOverrideParamEditTest (from CstOverrideParamEditTest.cpp)
// ============================================================================
namespace Suite_CstOverrideParamEditTest {
//////////////////////////////////////////////////////////////////////
//
//  CstOverrideParamEditTest.cpp - Job::ApplyCstParamEdit vs `override_object`
//
//  THE BUG THIS FILE EXISTS FOR.  A `override_object` chunk is applied AFTER the chunk that
//  created the object and REPLACES the transform fields it names.  Job::ApplyCstParamEditImpl_
//  -- the route a TYPED param edit takes (properties panel, agent `set_param`) -- resolved the
//  BASE chunk and wrote there, while the two whole-pose routes beside it
//  (ApplyCstObjectMatrixEdit, ApplyCstObjectComponentsEdit) walk to the override first.  So a
//  typed `position` on an object carrying a same-named override landed on a chunk that no
//  longer decides anything: the full re-derive re-applied the override straight over it, the
//  call returned 2 (SUCCESS), nothing was logged, and the object did not move.
//
//  WHY EVERY ASSERTION HERE READS THE OBJECT, NOT THE RETURN CODE.  The return code is 2 with
//  the bug and 2 without it -- that is precisely what kept the defect invisible.  An `rc >= 1`
//  assertion is green in both worlds and pins nothing.  Each case below therefore reads the
//  object's world bounding box after the edit and asserts where it actually IS.  (The rc is
//  still asserted, explicitly labelled as the assertion that CANNOT catch this, so a future
//  reader does not mistake it for the guard.)
//
//  SCOPE PINS.  Beyond the walk itself, the cases fix the two boundaries a later change is most
//  likely to blur:
//    * a `scale` on the override is LIVE (its per-field branch applies position, orientation and
//      scale INDEPENDENTLY), so a typed `position` must not silently un-scale the object.  This is
//      deliberately the OPPOSITE of what ApplyCstObjectComponentsEdit does: that route strips
//      `scale` for reasons that belong to ITS caller (inputs come from DecomposeRigid, which admits
//      only unit columns and has already folded any sign flip into the orientation it writes), and
//      a typed single-param edit has neither property;
//    * the rule is scoped to TRANSFORM params on OBJECT-category chunks.  A `position` on an
//      omni_light, and a non-transform param on an overridden object, must both be untouched --
//      an override_object has no `material` param, so a walk that fired there would write a line
//      the derive rejects.
//
//  `override_object` is a legacy chunk: nothing in the editor or the agent surface emits one,
//  and a single scene in the tree (scenes/Tests/ChunkCoverage/cc_override_object.RISEscene)
//  contains one.  This is correctness debt on a rarely-walked path, which is exactly the kind
//  that stays broken -- hence a test that reads the geometry.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

static const std::string HDR = "RISE ASCII SCENE 7\n";

// Geometry + material the bodies below reference.  `m2` exists only so the non-transform
// control has somewhere to re-point.
static std::string Scene( const std::string& body )
{
	return HDR
		+ "sphere_geometry\n{\nname geo\nradius 1\n}\n"
		// Deliberately NOT cube-shaped: a rotation has to be visible in the world bounding box,
		// and a symmetric shape hides one.  Long on z, short on x.
		+ "box_geometry\n{\nname boxg\nwidth 1\nheight 1\ndepth 4\n}\n"
		+ "uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
		+ "uniformcolor_painter\n{\nname p2\ncolor 0.25 0.25 0.25\n}\n"
		+ "lambertian_material\n{\nname m\nreflectance p\n}\n"
		+ "lambertian_material\n{\nname m2\nreflectance p2\n}\n"
		+ body;
}

// Job::ApplyCstParamEdit reads the RETAINED CST head, which only LoadAsciiSceneViaCst installs
// -- and that takes a FILENAME.  Per-process name so two copies of this binary cannot clobber
// each other's fixture mid-load.
static std::string WriteTempScene( const char* name, const std::string& text )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir.back() != '/' ) dir += '/';
	const std::string path = dir + std::to_string( (long)getpid() ) + "_" + name;
	std::ofstream f( path.c_str(), std::ios::binary | std::ios::trunc );
	f << text;
	f.close();
	return path;
}

static IObject* Obj( Job* j, const char* name )
{
	return ( j && j->GetObjects() ) ? j->GetObjects()->GetItem( name ) : 0;
}

// x of an object's world bounding-box centre.  IObject exposes IBasicTransform, not the composed
// matrix, so a TRANSLATION is read as a bbox shift.  A missing object answers a value no
// assertion below can accidentally satisfy.
static double CenterX( IObject* o )
{
	if( !o ) return -1.0e30;
	const BoundingBox bb = o->getBoundingBox();
	return ( bb.ll.x + bb.ur.x ) * 0.5;
}

// Width of an object's world bounding box -- the SCALE probe (a unit sphere is 2 wide, and 4
// once a `scale 2 2 2` is live).  Same missing-object sentinel discipline as CenterX.
static double Width( IObject* o )
{
	if( !o ) return -1.0e30;
	const BoundingBox bb = o->getBoundingBox();
	return bb.ur.x - bb.ll.x;
}

static bool Near( double a, double b ) { return std::fabs( a - b ) < 1e-6; }

// Load a fixture through the CST so the Job carries a retained head.  Caller releases.
static Job* LoadFixture( const char* name, const std::string& scene, bool* outLoaded )
{
	const std::string path = WriteTempScene( name, scene );
	Job* j = new Job();
	const bool loaded = j->LoadAsciiSceneViaCst( path.c_str() );
	if( outLoaded ) *outLoaded = loaded;
	std::remove( path.c_str() );
	return j;
}

int Run()
{
	std::printf( "CstOverrideParamEditTest -- a typed transform edit vs a same-named override_object\n" );

	// ------------------------------------------------------------------ the regression itself
	// Base says x=0, the override says x=3, so the object sits at x=3 and the override is what
	// decides.  A typed `position 5 0 0` must put it at x=5.  With the write landing on the base
	// chunk it stays at x=3 -- while the call still answers 2.
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_position.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 2 1\n}\n" ), &loaded );
		Check( loaded, "position: the base-plus-override fixture loads with a retained CST head" );
		if( loaded ) {
			Check( Near( CenterX( Obj( j, "X" ) ), 3.0 ),
			       "position: (precondition) the OVERRIDE decides the pose -- the object is at x=3, not the base's 0" );
			const int rc = j->ApplyCstParamEdit( "X", "standard_object", "position", 0, "5 0 0" );
			// This one is GREEN WITH THE BUG.  Kept, and labelled, because "the panel reported
			// success" is half the defect -- but it is not the guard.
			Check( rc >= 1, "position: the edit reports success (this assertion CANNOT catch the bug -- rc is 2 either way)" );
			// THE GUARD.  Red without the owner walk: the base chunk gets `position 5 0 0`, the
			// re-derive re-applies `position 3 2 1` on top, and the object never left x=3.
			Check( Near( CenterX( Obj( j, "X" ) ), 5.0 ),
			       "position: ... and the object really MOVED to x=5 -- the write reached the override_object, not the chunk under it" );
		}
		j->release();
	}

	// The agent-facing twin shares the impl, so it must take the same walk.  Pinned separately
	// because it reaches ApplyCstParamEditImpl_ through a different entry point (and with the
	// full-derivability gate on, which re-derives the WHOLE edited document first).
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_checked.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 2 1\n}\n" ), &loaded );
		Check( loaded, "checked: the fixture loads" );
		if( loaded ) {
			Check( j->ApplyCstParamEditChecked( "X", "standard_object", "position", 0, "5 0 0" ) >= 1,
			       "checked: the gated agent edit reports success" );
			Check( Near( CenterX( Obj( j, "X" ) ), 5.0 ),
			       "checked: ... and the object really MOVED to x=5 -- the gate did not cost the walk" );
		}
		j->release();
	}

	// ------------------------------------------------------------------ the scale asymmetry
	// The override carries a `scale` ALONGSIDE its position; its per-field branch applies the two
	// INDEPENDENTLY, so the scale is live on the object being edited.  A typed `position` must
	// move it without un-scaling it.  Red if `scale` is ever added to the per-field strip list.
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_scale.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 2 1\nscale 2 2 2\n}\n" ), &loaded );
		Check( loaded, "scale: the override-with-scale fixture loads" );
		if( loaded ) {
			Check( Near( Width( Obj( j, "X" ) ), 4.0 ),
			       "scale: (precondition) the override's `scale 2 2 2` is live -- the unit sphere is 4 wide" );
			Check( j->ApplyCstParamEdit( "X", "standard_object", "position", 0, "5 0 0" ) >= 1,
			       "scale: the position edit reports success" );
			Check( Near( CenterX( Obj( j, "X" ) ), 5.0 ),
			       "scale: ... the object moved to x=5" );
			Check( Near( Width( Obj( j, "X" ) ), 4.0 ),
			       "scale: ... and is STILL 4 wide -- a translate must not silently un-scale the object" );
		}
		j->release();
	}

	// ------------------------------------------------------------------ the masking strip
	// An override that carries a `matrix` takes the whole-matrix branch of its Finalize, which
	// ignores the per-field values outright -- so routing the write there is not enough on its
	// own: the masking param has to go, or the edit is a silent no-op ON the override instead of
	// a silent revert UNDER it.  Matrix below is a pure translate to x=3 (column-major).
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_matrix.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nmatrix 1 0 0 0 0 1 0 0 0 0 1 0 3 0 0 1\n}\n" ), &loaded );
		Check( loaded, "matrix-mask: the override-with-matrix fixture loads" );
		if( loaded ) {
			Check( Near( CenterX( Obj( j, "X" ) ), 3.0 ),
			       "matrix-mask: (precondition) the override's `matrix` decides the pose -- x=3" );
			Check( j->ApplyCstParamEdit( "X", "standard_object", "position", 0, "5 0 0" ) >= 1,
			       "matrix-mask: the position edit reports success" );
			Check( Near( CenterX( Obj( j, "X" ) ), 5.0 ),
			       "matrix-mask: ... and the object really MOVED to x=5 -- the outranking `matrix` was stripped from the owner" );
		}
		j->release();
	}

	// A `quaternion` outranks Euler but NOT position/scale, so the strip is per-role rather than one
	// list: a typed `orientation` must clear it (the typed Euler IS the replacement rotation), while
	// the position case above must not.  The override rotates the 1x1x4 box 90 degrees about Y, which
	// swings its long axis into x; clearing the quaternion swings it back.
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_orientation.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry boxg\nmaterial m\n}\n"
			  "override_object\n{\nname X\nquaternion 0 0.70710678118654752 0 0.70710678118654752\n}\n" ), &loaded );
		Check( loaded, "orientation: the override-with-quaternion fixture loads" );
		if( loaded ) {
			Check( Near( Width( Obj( j, "X" ) ), 4.0 ),
			       "orientation: (precondition) the override's quaternion is live -- the long axis is on x, width 4" );
			Check( j->ApplyCstParamEdit( "X", "standard_object", "orientation", 0, "0 0 0" ) >= 1,
			       "orientation: the orientation edit reports success" );
			Check( Near( Width( Obj( j, "X" ) ), 1.0 ),
			       "orientation: ... and the box really UN-ROTATED to width 1 -- the outranking `quaternion` was stripped" );
		}
		j->release();
	}

	// ------------------------------------------------------------------ LAST override wins
	// Two same-named overrides: the SECOND is applied last and decides.  The walk must land on
	// that one, not on the first it happens to find.
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_last.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 0 0\n}\n"
			  "override_object\n{\nname X\nposition 7 0 0\n}\n" ), &loaded );
		Check( loaded, "last-wins: the two-override fixture loads" );
		if( loaded ) {
			Check( Near( CenterX( Obj( j, "X" ) ), 7.0 ),
			       "last-wins: (precondition) the LAST override decides -- x=7" );
			Check( j->ApplyCstParamEdit( "X", "standard_object", "position", 0, "5 0 0" ) >= 1,
			       "last-wins: the position edit reports success" );
			Check( Near( CenterX( Obj( j, "X" ) ), 5.0 ),
			       "last-wins: ... and the object is at x=5 -- the write reached the LAST override, not the first" );
		}
		j->release();
	}

	// ------------------------------------------------------------------ controls: what must NOT change
	// No override in the document: the write stays on the base chunk and still moves the object.
	// The plain path the walk must not disturb.
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_plain.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n" ), &loaded );
		Check( loaded, "control-plain: the no-override fixture loads" );
		if( loaded ) {
			Check( j->ApplyCstParamEdit( "X", "standard_object", "position", 0, "5 0 0" ) >= 1,
			       "control-plain: the position edit on an un-overridden object reports success" );
			Check( Near( CenterX( Obj( j, "X" ) ), 5.0 ),
			       "control-plain: ... and the object moved to x=5 (the base chunk still owns its own pose)" );
		}
		j->release();
	}

	// A NON-transform param on an overridden object must still land on the BASE chunk: an
	// override_object declares only a transform, so a walk that fired for `material` would write
	// a param the derive rejects.  Read through DumpJob, which prints each object's material.
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_binding.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 2 1\n}\n" ), &loaded );
		Check( loaded, "control-binding: the fixture loads" );
		if( loaded ) {
			Check( j->ApplyCstParamEdit( "X", "standard_object", "material", 0, "m2" ) >= 1,
			       "control-binding: a `material` edit on an overridden object reports success" );
			const std::string dump = DumpJob( *j );
			Check( dump.find( "material=m2" ) != std::string::npos,
			       "control-binding: ... and it really re-bound -- a non-transform role is not walked to the override" );
			Check( Near( CenterX( Obj( j, "X" ) ), 3.0 ),
			       "control-binding: ... and the override still owns the pose (x=3, undisturbed)" );
		}
		j->release();
	}

	// `position` is an omni_light param too, and nothing in a light chunk outranks it -- so the rule
	// is scoped by the chunk's DESCRIPTOR CATEGORY, not by the role name alone.  This fixture is
	// built so that dropping the category gate MISBEHAVES VISIBLY rather than merely doing nothing:
	// the light shares its name with an overridden object, so a walk that fired on the light chunk
	// would write the LIGHT's position onto the OBJECT's override_object -- moving the object the
	// user never touched, and leaving the light where it was.  The object's own pose is therefore
	// the probe.  (Resolution stays unambiguous: the kind `light` narrows three same-named chunks
	// to the one omni_light.)
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_light.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 2 1\n}\n"
			  "omni_light\n{\nname X\nposition 0 0 0\npower 100\ncolor 1 1 1\n}\n" ), &loaded );
		Check( loaded, "control-light: the same-named light-plus-overridden-object fixture loads" );
		if( loaded ) {
			Check( Near( CenterX( Obj( j, "X" ) ), 3.0 ),
			       "control-light: (precondition) the object sits at its override's x=3" );
			Check( j->ApplyCstParamEdit( "X", "light", "position", 0, "4 0 0" ) >= 1,
			       "control-light: a `position` edit on the omni_light still applies" );
			Check( Near( CenterX( Obj( j, "X" ) ), 3.0 ),
			       "control-light: ... and the OBJECT did not move -- a light's position is never walked to an override_object" );
		}
		j->release();
	}

	// ------------------------------------------------------------------ the lockstep partners
	// THE WALK IS A RULE, NOT A LINE OF CODE.  Three sites resolve the same edit -- the write, the
	// agent's prior-value capture, and the Undo of an inserted param -- and they must agree.  A write
	// that walks while the other two do not does not fix the silent failure, it moves it into the
	// history: Undo would remove a param from a chunk that never got one and report success, leaving
	// the transform it was meant to revert live on the object.  Hence Cst::DocTransformOwnerId, and
	// hence these two cases.
	//
	// The Undo twin, driven through Job::ApplyCstParamRemoveChecked (what SceneEditController's
	// SetAgentCstParam Undo arm calls).  Removing the override's `position` must drop the object back
	// to the BASE chunk's x=0 -- with the remove landing on the base instead, the override survives
	// untouched and the object never moves off x=3.
	{
		bool loaded = false;
		Job* j = LoadFixture( "cst_override_param_remove.RISEscene", Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 2 1\n}\n" ), &loaded );
		Check( loaded, "undo-twin: the fixture loads" );
		if( loaded ) {
			Check( Near( CenterX( Obj( j, "X" ) ), 3.0 ), "undo-twin: (precondition) the override holds the object at x=3" );
			Check( j->ApplyCstParamRemoveChecked( "X", "standard_object", "position", 0 ) >= 1,
			       "undo-twin: the param remove reports success" );
			Check( Near( CenterX( Obj( j, "X" ) ), 0.0 ),
			       "undo-twin: ... and the object really FELL BACK to the base chunk's x=0 -- the remove came off the override" );
		}
		j->release();
	}

	// The rule itself, read directly.  These pin the branches the whole-Job cases above cannot reach
	// cheaply -- in particular the capture side, which lives behind a private SceneEditController
	// method but resolves through exactly this function.
	{
		const std::string scene = Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n"
			  "override_object\n{\nname X\nposition 3 0 0\n}\n"
			  "override_object\n{\nname X\nposition 7 0 0\n}\n"
			  "omni_light\n{\nname L\nposition 0 0 0\npower 1\ncolor 1 1 1\n}\n" );
		const Document d = ParseToCst( scene );
		const NodeId base  = DocFindByNameAnyRole( d, "X", nullptr, "standard_object", false );
		const NodeId light = DocFindByNameAnyRole( d, "L", nullptr, "light", false );
		Check( base != 0 && light != 0, "rule: (precondition) the base object and the light both resolve" );

		bool isTransform = false;
		const NodeId owner = DocTransformOwnerId( d, base, "position", &isTransform );
		Check( isTransform, "rule: `position` on a standard_object IS an object-transform edit" );
		Check( owner != base, "rule: ... and it resolves to the override, not the base chunk" );
		const NodeRef ownerRef = DocResolveNodeId( d, owner );
		Check( ownerRef && ownerRef->role == "override_object", "rule: ... the owner is an override_object" );
		Check( ParamValueAsParsed( ownerRef, "position" ).find( "7" ) != std::string::npos,
		       "rule: ... and it is the LAST one (x=7), the one whose value the derive keeps" );

		// Addressed directly: answer itself.  Redirecting a caller that named a specific override to a
		// DIFFERENT override would be a fresh misdirection, not a fix.
		Check( DocTransformOwnerId( d, owner, "position" ) == owner,
		       "rule: an override_object addressed directly is never redirected" );

		// Non-transform role, and non-object chunk: unchanged, and NOT flagged as an object transform.
		bool bindingIsTransform = true;
		Check( DocTransformOwnerId( d, base, "material", &bindingIsTransform ) == base,
		       "rule: a non-transform role stays on the chunk the caller addressed" );
		Check( !bindingIsTransform, "rule: ... and is not reported as an object-transform edit" );

		bool lightIsTransform = true;
		Check( DocTransformOwnerId( d, light, "position", &lightIsTransform ) == light,
		       "rule: a light's `position` stays on the light -- nothing in a light chunk outranks it" );
		Check( !lightIsTransform, "rule: ... and is not reported as an object-transform edit" );
	}

	// An object with NO override: the answer is the chunk itself, but it IS an object transform -- the
	// caller still needs the precedence rules to apply to its write.  Split out because conflating the
	// two would silently disable the masking strip on every un-overridden object.
	{
		const Document d = ParseToCst( Scene(
			  "standard_object\n{\nname X\ngeometry geo\nmaterial m\nposition 0 0 0\n}\n" ) );
		const NodeId base = DocFindByNameAnyRole( d, "X", nullptr, "standard_object", false );
		bool isTransform = false;
		Check( base != 0 && DocTransformOwnerId( d, base, "position", &isTransform ) == base,
		       "rule: an un-overridden object keeps its own chunk as the owner" );
		Check( isTransform,
		       "rule: ... but it is STILL an object-transform edit (the precedence rules apply to the base too)" );
	}

	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstOverrideParamEditTest

// ============================================================================
//  Sub-suite: CstRenameTest (from CstRenameTest.cpp)
// ============================================================================
namespace Suite_CstRenameTest {
//////////////////////////////////////////////////////////////////////
//
//  CstRenameTest.cpp - slice 2 of docs/agentic-redesign/21-stable-apply-and-
//  resolver.md: ATOMIC rename on the shared reference graph. Locks in:
//    [atomic]      every referrer is rewritten (rewrite-all, no partial rename),
//                  including a tuple-reference token (CstEditReparseTest covers the
//                  tuple case); the target's NodeId is preserved.
//    [collision]   a rename that would collide -- with another same-category chunk
//                  OR with a runtime default (`none` / `Default*`) -- is REFUSED
//                  atomically (document returned unchanged) (P1.7).
//    [validation]  an empty new name is refused; a no-op rename is a no-op.
//    [animation]   a rename is refused when the document has any animation/timeline
//                  (its String element/animation references are invisible to the
//                  static graph and could be left dangling) (P1.8 / timeline).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }
static bool Has( const std::string& s, const char* n ) { return s.find( n ) != std::string::npos; }

int Run()
{
	std::printf( "CstRenameTest -- slice 2 (atomic rename: rewrite-all / collision / validation / animation)\n" );

	const std::string twoRef =
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
		"lambertian_material\n{\nname m1\nreflectance p\n}\n"
		"lambertian_material\n{\nname m2\nreflectance p\n}\n";

	// [atomic] rename a painter referenced by TWO materials -> BOTH referrers rewritten.
	{
		Document d = ParseToCst( twoRef );
		const NodeId p = DocFindByName( d, "uniformcolor_painter/p" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, p, "p2", &diags );
		const std::string out = SerializeCst( d2 );
		Check( DocFindByName( d2, "uniformcolor_painter/p2" ) == p, "target painter renamed p->p2, NodeId preserved" );
		Check( !Has( out, "reflectance p\n" ), "no referrer left pointing at the old name (no partial rename)" );
		Check( Has( out, "reflectance p2\n" ), "referrers rewritten to the new name" );
		Check( diags.empty(), "clean rename: no diagnostics" );
		// every other byte is untouched (only the name + the two referrers changed).
		Check( Has( out, "name m1" ) && Has( out, "name m2" ) && Has( out, "color 0.5 0.5 0.5" ), "unrelated content untouched" );
	}

	// [collision vs runtime default] rename a material to `none` -> REFUSED, unchanged.
	{
		Document d = ParseToCst( "RISE ASCII SCENE 7\nlambertian_material\n{\nname m\nreflectance none\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId m = DocFindByName( d, "lambertian_material/m" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, m, "none", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before, "rename material -> 'none' (runtime default) REFUSED, document unchanged" );
	}

	// [collision vs CST chunk] rename m1 -> m2 (existing same-category name) -> REFUSED.
	{
		Document d = ParseToCst( twoRef );
		const std::string before = SerializeCst( d );
		const NodeId m1 = DocFindByName( d, "lambertian_material/m1" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, m1, "m2", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before, "rename into an existing same-category name REFUSED, unchanged" );
	}

	// [validation] empty new name -> refused; no-op rename -> unchanged, no diag.
	{
		Document d = ParseToCst( "RISE ASCII SCENE 7\nlambertian_material\n{\nname m\nreflectance none\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId m = DocFindByName( d, "lambertian_material/m" );
		std::vector<std::string> de;
		Document d2 = DocRename( d, m, "", &de );
		Check( !de.empty() && SerializeCst( d2 ) == before, "empty new name REFUSED, unchanged" );
		std::vector<std::string> dn;
		Document d3 = DocRename( d, m, "m", &dn );
		Check( dn.empty() && SerializeCst( d3 ) == before, "no-op rename (same name) -> unchanged, no diagnostic" );
	}

	// [animation guard] rename refused when the document has an animation chunk.
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"lambertian_material\n{\nname m\nreflectance none\n}\n"
			"animation\n{\nname anim\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId m = DocFindByName( d, "lambertian_material/m" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, m, "m9", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before, "rename REFUSED when an animation/timeline is present (untraceable String refs)" );
	}

	// [override guard] (review P1.3) rename refused when the doc has an override_object
	// (its String target reference cannot be rewritten -> would dangle).
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nposition 0 0 0\n}\n"
			"override_object\n{\nname o\nposition 5 0 0\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId g = DocFindByName( d, "sphere_geometry/g" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, g, "g2", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before, "rename REFUSED when an override_object is present (untraceable String target ref, P1.3)" );
	}

	// [painter conflation] (review P1.4) renaming a painter whose name is in BOTH the
	// colour and scalar managers is refused (the (category,name) graph cannot disambiguate).
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"scalar_painter\n{\nname p\nfile noise.dat\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId pc = DocFindByName( d, "uniformcolor_painter/p" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, pc, "p2", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before, "rename REFUSED for a painter conflated across colour+scalar managers (P1.4)" );
	}

	// [piecewise_linear_function2d guard] (review #2) rename refused when the doc has a
	// piecewise_linear_function2d: its `cp` entries embed Function1D references that ARE traced
	// for closure (review #2, 2nd pass), but they are opaque String tokens, not rewritable
	// Reference params, so the rename cannot substitute the new name -> refuse.
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"piecewise_linear_function2d\n{\nname f2\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId g = DocFindByName( d, "sphere_geometry/g" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, g, "g2", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before, "rename REFUSED when a piecewise_linear_function2d is present (cp Function1D refs traced for closure but String tokens the rename can't rewrite, #2)" );
	}

	// [function 1D/2D conflation] (review #3) rename refused for a Function chunk whose name
	// has another Function-namespace producer (a 1D + 2D pair).
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname fx\n}\n"
			"piecewise_linear_function2d\n{\nname fx\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId f1 = DocFindByName( d, "piecewise_linear_function/fx" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, f1, "fy", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before, "rename REFUSED for a Function name with both a 1D and 2D producer (#3)" );
	}

	// [plf1d colour rename] (review #3a) a piecewise_linear_function referenced from a colour
	// slot (reflectance) -- via its dual-register into the colour painter manager -- is now a
	// traced edge, so renaming it REWRITES the referrer (no dangling, no false refusal).
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname fx\ncp 0 0\ncp 1 1\n}\n"
			"lambertian_material\n{\nname m\nreflectance fx\n}\n" );
		const NodeId fx = DocFindByName( d, "piecewise_linear_function/fx" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, fx, "fx2", &diags );
		const std::string out = SerializeCst( d2 );
		Check( diags.empty() && Has( out, "reflectance fx2\n" ) && !Has( out, "reflectance fx\n" ), "plf1d colour rename: reflectance referrer REWRITTEN fx->fx2, none dangling (review #3a)" );
	}

	// [plf1d+colour-painter conflation] (review #3a) when a plf1d and a colour painter share a
	// name, (Painter,name) is ambiguous -> renaming EITHER is refused (the #3 funcProducers
	// guard counts both, since a colour painter is itself a Function-namespace producer).
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname x\ncp 0 0\ncp 1 1\n}\n"
			"uniformcolor_painter\n{\nname x\ncolor 0.5 0.5 0.5\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId plf = DocFindByName( d, "piecewise_linear_function/x" );
		const NodeId pnt = DocFindByName( d, "uniformcolor_painter/x" );
		std::vector<std::string> dp, dc;
		Document dpr = DocRename( d, plf, "y", &dp );
		Document dcr = DocRename( d, pnt, "y", &dc );
		Check( !dp.empty() && SerializeCst( dpr ) == before, "plf1d+painter conflation: renaming the plf1d REFUSED (review #3a)" );
		Check( !dc.empty() && SerializeCst( dcr ) == before, "plf1d+painter conflation: renaming the colour painter REFUSED (review #3a)" );
	}

	// [DL-164 sample() rewrite] renaming a colour painter named ONLY inside an
	// expression_painter's `expr sample(rock)` body must REWRITE that call in place --
	// unlike the piecewise_linear_function2d `cp` precedent (a String token the rename
	// refuses to touch), a sample() reference's identifier has a well-defined byte range
	// and IS rewritable.
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname rock\ncolor 0.5 0.5 0.5\n}\n"
			"expression_painter\n{\nname wet\nexpr sample(rock)\n}\n" );
		const NodeId rock = DocFindByName( d, "uniformcolor_painter/rock" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, rock, "stone", &diags );
		const std::string out = SerializeCst( d2 );
		Check( DocFindByName( d2, "uniformcolor_painter/stone" ) == rock, "DL-164: target painter renamed rock->stone, NodeId preserved" );
		Check( diags.empty(), "DL-164: clean rename: no diagnostics" );
		Check( Has( out, "expr sample(stone)" ), "DL-164: MONEY ASSERTION -- sample(rock) REWRITTEN to sample(stone) in the expr body" );
		Check( !Has( out, "sample(rock)" ), "DL-164: no partial rename -- the old name is not left behind anywhere in the body" );

		// [round-trip] the renamed document must still LOAD through the real production
		// path (Job::LoadAsciiSceneViaCst), not merely re-tokenise -- a rewrite that
		// produced syntactically-plausible but semantically-broken text (e.g. clobbering
		// neighbouring characters) would still parse as a String param and only fail here.
		const std::string pathStr = RISE::TestSupport::ScratchPath( "dl164_renametest_roundtrip.RISEscene" );
		const char* path = pathStr.c_str();
		{ std::ofstream o( path ); o << out; }
		Job* j = new Job();
		const bool loaded = j->LoadAsciiSceneViaCst( path );
		std::remove( path );
		Check( loaded, "DL-164: the renamed document round-trips through Job::LoadAsciiSceneViaCst (still loads)" );
		j->release();
	}

	// [DL-164 sample_scalar() rewrite] the SCALAR pipe's own call, inside a
	// scalar_painter's `expression` field, rewrites the same way.
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"scalar_painter\n{\nname rough\nvalue 0.3\n}\n"
			"scalar_painter\n{\nname wetrough\nexpression sample_scalar(rough)\n}\n" );
		const NodeId rough = DocFindByName( d, "scalar_painter/rough" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, rough, "roughwet", &diags );
		const std::string out = SerializeCst( d2 );
		Check( diags.empty() && Has( out, "expression sample_scalar(roughwet)" ) && !Has( out, "sample_scalar(rough)\n" ),
		       "DL-164: sample_scalar(rough) REWRITTEN to sample_scalar(roughwet)" );
	}

	// [DL-164 P1.4 guard still governs a same-name colour+scalar pair] a colour painter
	// and a scalar painter sharing the SAME name are ALREADY refused by the pre-existing
	// P1.4 conflation guard above (the two live in separate managers, but the (Painter,
	// name) rename-rewrite path cannot disambiguate a plain Reference to it) -- confirm
	// the new dimension-precise sample()/sample_scalar() sub-namespace does not bypass
	// that guard by making the rename LOOK safe when it is not.
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname x\ncolor 0.1 0.2 0.3\n}\n"
			"scalar_painter\n{\nname x\nvalue 0.4\n}\n"
			"expression_painter\n{\nname usesColor\nexpr sample(x)\n}\n"
			"scalar_painter\n{\nname usesScalar\nexpression sample_scalar(x)\n}\n" );
		const std::string before = SerializeCst( d );
		const NodeId colourX = DocFindByName( d, "uniformcolor_painter/x" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, colourX, "y", &diags );
		Check( !diags.empty() && SerializeCst( d2 ) == before,
		       "DL-164: a same-name colour+scalar pair is still REFUSED by the P1.4 guard, unchanged by the new sub-namespace" );
	}

	// [DL-164 exact-identifier match, not substring] renaming `rock` must not touch a
	// DIFFERENT painter whose name merely CONTAINS `rock` as a substring (`rockbed`) --
	// the rewrite goes through the SAME tokenizer the compiler uses (Tok::Ident equality),
	// never a naive string search-and-replace.
	{
		Document d = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname rock\ncolor 0.5 0.5 0.5\n}\n"
			"uniformcolor_painter\n{\nname rockbed\ncolor 0.2 0.2 0.2\n}\n"
			"expression_painter\n{\nname mixed\nexpr mix(sample(rock), sample(rockbed), 0.5)\n}\n" );
		const NodeId rock = DocFindByName( d, "uniformcolor_painter/rock" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, rock, "stone", &diags );
		const std::string out = SerializeCst( d2 );
		Check( diags.empty() && Has( out, "sample(stone)" ) && Has( out, "sample(rockbed)" ) && !Has( out, "sample(rock)" ),
		       "DL-164: MONEY ASSERTION -- exact-identifier rewrite touches sample(rock) but leaves sample(rockbed) byte-exact" );
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstRenameTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "CstIdentityTest") == 0) {
		++ran;
		std::printf("\n--- [CstIdentityTest] ---\n");
		const int rc = Suite_CstIdentityTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstIdentityTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstIncrementalSafetyTest") == 0) {
		++ran;
		std::printf("\n--- [CstIncrementalSafetyTest] ---\n");
		const int rc = Suite_CstIncrementalSafetyTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstIncrementalSafetyTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstMaintainedGraphTest") == 0) {
		++ran;
		std::printf("\n--- [CstMaintainedGraphTest] ---\n");
		const int rc = Suite_CstMaintainedGraphTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstMaintainedGraphTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstOverrideParamEditTest") == 0) {
		++ran;
		std::printf("\n--- [CstOverrideParamEditTest] ---\n");
		const int rc = Suite_CstOverrideParamEditTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstOverrideParamEditTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstRenameTest") == 0) {
		++ran;
		std::printf("\n--- [CstRenameTest] ---\n");
		const int rc = Suite_CstRenameTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstRenameTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== CstIdentityAndGraphSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
