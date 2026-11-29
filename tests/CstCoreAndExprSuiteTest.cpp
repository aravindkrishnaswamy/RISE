//////////////////////////////////////////////////////////////////////
//
//  CstCoreAndExprSuiteTest.cpp
//  Consolidated CST expr, let, edit-reparse, and save-fidelity tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "CstRenderEquivalence.h"
#include "../src/Library/Cst/Cst.h"
#include <string>

// ============================================================================
//  Sub-suite: CstExprTest (from CstExprTest.cpp)
// ============================================================================
namespace Suite_CstExprTest {
//////////////////////////////////////////////////////////////////////
//
//  CstExprTest.cpp - Facet 1 / #5 slice 2: the expr(...) value sublanguage (D4).
//  An `expr( <arithmetic> )` param value is EVALUATED at derive time (via the shared
//  ExpressionProgram) to a numeric literal, so `radius expr(2+3)` derives identically
//  to `radius 5`.  Facet 1 owns the lossless representation + this canonical derive-time
//  evaluation; the editor's incremental traced-input invalidation (D4) is deferred
//  Facet-2 work.  There is NO legacy oracle (the v6 parser has no `expr()`), so the
//  derive is checked against the HAND-WRITTEN literal, not DumpLegacy.  Locks in:
//    [round-trip] an expr(...) value round-trips byte-for-byte (the lexer is exact).
//    [derive]     expr(...) evaluates to the SAME Job as the literal it folds to
//                 (arithmetic, a function, pow, a non-integer).
//    [refuse]     a malformed / non-single / non-finite expr applies NOTHING + diagnoses
//                 (refuse-all -- never a silent bad value).
//    [neutral]    a non-expr value is untouched (a plain literal still derives).
//
//////////////////////////////////////////////////////////////////////


using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

static const std::string HDR = "RISE ASCII SCENE 7\n";

// Derive a scene through the CST path (fresh Job each call); DumpJob + optional diagnostics.
static std::string DumpCst( const std::string& scene, std::vector<std::string>* outDiags = nullptr )
{
	Job* j = new Job();
	Document d = ParseToCst( scene );
	std::vector<std::string> diags;
	DeriveToJob( d, *j, &diags );
	if( outDiags ) *outDiags = diags;
	std::string s = DumpJob( *j );
	j->release();
	return s;
}

static std::string Sphere( const std::string& radius )
{
	return HDR + "sphere_geometry\n{\nname s\nradius " + radius + "\n}\n";
}

static bool DiagHas( const std::vector<std::string>& d, const char* sub )
{
	for( const std::string& s : d ) if( s.find( sub ) != std::string::npos ) return true;
	return false;
}

int Run()
{
	std::printf( "CstExprTest -- Facet 1 / #5 slice 2: expr(...) derive-time evaluation (D4)\n" );

	// [round-trip] expr(...) values round-trip byte-for-byte (concatenation-exact lexer), with or
	// without internal whitespace.
	{
		const std::string a = Sphere( "expr( 2 + 3 )" );
		const std::string b = Sphere( "expr(2+3)" );
		Check( SerializeCst( ParseToCst( a ) ) == a, "round-trip: expr( 2 + 3 ) preserved byte-for-byte" );
		Check( SerializeCst( ParseToCst( b ) ) == b, "round-trip: expr(2+3) (no spaces) preserved byte-for-byte" );
	}

	// [derive] expr evaluates to the SAME Job as the hand-written literal it folds to.
	const std::string lit5 = DumpCst( Sphere( "5" ) );
	Check( !lit5.empty() && lit5 != DumpCst( HDR ), "sanity: the literal sphere derives to a non-empty Job" );
	Check( DumpCst( Sphere( "expr(2+3)" ) )       == lit5,                       "derive: expr(2+3) == literal 5" );
	Check( DumpCst( Sphere( "expr( 2 + 3 )" ) )   == lit5,                       "derive: expr with whitespace == literal 5" );
	Check( DumpCst( Sphere( "expr(1 + 0.5*4)" ) ) == DumpCst( Sphere( "3" ) ),   "derive: expr(1 + 0.5*4) == literal 3 (precedence)" );
	Check( DumpCst( Sphere( "expr(sqrt(16))" ) )  == DumpCst( Sphere( "4" ) ),   "derive: expr(sqrt(16)) == literal 4 (function, nested parens)" );
	Check( DumpCst( Sphere( "expr(2^10)" ) )      == DumpCst( Sphere( "1024" ) ),"derive: expr(2^10) == literal 1024 (pow)" );
	Check( DumpCst( Sphere( "expr(1.0/4.0)" ) )   == DumpCst( Sphere( "0.25" ) ),"derive: expr(1.0/4.0) == literal 0.25 (non-integer, exact)" );

	// [refuse] a malformed / non-single / non-finite expr applies NOTHING + diagnoses (refuse-all).
	{
		std::vector<std::string> d;
		const std::string dump = DumpCst( Sphere( "expr(2 +)" ), &d );
		Check( !d.empty() && dump != lit5, "refuse: a malformed expr(2 +) applies NOTHING + diagnoses" );
	}
	{
		std::vector<std::string> d;
		const std::string dump = DumpCst( Sphere( "expr(2)+expr(3)" ), &d );
		Check( !d.empty() && dump != lit5, "refuse: expr(2)+expr(3) is NOT a single expr -> rejected, not mis-evaluated" );
	}
	{
		std::vector<std::string> d;
		DumpCst( Sphere( "expr(nope(1))" ), &d );   // unknown function -> compile error
		Check( !d.empty(), "refuse: an unknown function in expr(...) diagnoses + applies nothing" );
	}

	// [neutral] a non-expr value is untouched: a plain literal still derives (behavior-neutral).
	{
		std::vector<std::string> d;
		DumpCst( Sphere( "2.5" ), &d );
		Check( d.empty(), "neutral: a plain literal value derives with no diagnostics" );
	}
	// A reference value that merely STARTS with 'expr' but has no '(' is NOT intercepted (it needs the
	// paren) -- a material named 'expr' resolves normally.
	{
		const std::string scene = HDR
			+ "uniformcolor_painter\n{\nname expr\ncolor 0.5 0.5 0.5\n}\n"
			+ "lambertian_material\n{\nname m\nreflectance expr\n}\n";
		std::vector<std::string> d;
		DumpCst( scene, &d );
		Check( d.empty(), "neutral: a reference named 'expr' (no paren) is a normal token, not intercepted" );
	}

	// [refuse: non-finite] a DOMAIN-ERROR expr (log(-1) -> nan) is rejected AT THE EVAL BOUNDARY (not
	// only by the numeric descriptor), so it is caught even in a NON-numeric slot.  (The CST eval
	// boundary scans the formatted value independently; ExpressionProgram::IsFinite is now hardened too.)
	{
		std::vector<std::string> d;
		DumpCst( Sphere( "expr(log(-1))" ), &d );
		Check( DiagHas( d, "non-finite value" ), "refuse: a non-finite expr (numeric slot) is caught at the eval boundary" );
	}
	{
		// a STRING slot (name) has NO descriptor numeric check -- without the eval-boundary guard this
		// would SILENTLY bake an entity literally named "nan".
		std::vector<std::string> d;
		DumpCst( HDR + "sphere_geometry\n{\nname expr(log(-1))\nradius 1\n}\n", &d );
		Check( DiagHas( d, "non-finite value" ), "refuse: a non-finite expr in a STRING slot is rejected (no silent nan-named entity)" );
	}
	// [tuple slot] expr yields ONE scalar -- a per-component expr in a Vec3 slot is NOT a single expr
	// value, so it is passed through + rejected (per-component evaluation is out of scope).
	{
		std::vector<std::string> d;
		DumpCst( HDR + "uniformcolor_painter\n{\nname p\ncolor expr(0.1) expr(0.2) expr(0.3)\n}\n", &d );
		Check( !d.empty(), "tuple: per-component expr in a Vec3 (color) slot is rejected (expr is one scalar)" );
	}
	// [whitespace-heavy] interior spacing + nested parens evaluate the same.
	Check( DumpCst( Sphere( "expr(  sqrt( ( 4 ) * 4 )  )" ) ) == DumpCst( Sphere( "4" ) ), "derive: whitespace-heavy nested expr == literal 4" );

	// [P2-A, review round 1] the S1 texture-expressions VM added `time` (and
	// P/Po/N/fw) as parseable context-var names to ExpressionEval.h -- but
	// EvalExprBody (this surface's evaluator) does NOT opt in via
	// EnableContextVars, so `time` must stay exactly what it was before that
	// VM extension: an ordinary "unknown variable" compile error, refusing
	// the whole value (not silently folding to 0).
	{
		std::vector<std::string> d;
		const std::string dump = DumpCst( Sphere( "expr(time*2+1)" ), &d );
		Check( !d.empty() && dump != lit5, "refuse: `time` is still a hard unknown-variable error on the expr(...) surface (P2-A)" );
	}
	// [P2-A] a vec3-typed final expr is also rejected here -- this surface
	// only ever meant "compute one number"; `expr(vec3(...))` used to be
	// unreachable pre-S1 (there was no vec3 type at all) and must not start
	// silently deriving the .x component now that there is one.
	{
		std::vector<std::string> d;
		const std::string dump = DumpCst( Sphere( "expr(vec3(1,2,3))" ), &d );
		Check( !d.empty() && dump != lit5, "refuse: a vec3-typed expr(...) result is rejected, not silently .x-derived (P2-A)" );
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstExprTest

// ============================================================================
//  Sub-suite: CstLetTest (from CstLetTest.cpp)
// ============================================================================
namespace Suite_CstLetTest {
//////////////////////////////////////////////////////////////////////
//
//  CstLetTest.cpp - Facet 1 / #5 slice 3: document-level `let` constants (§2.6, the DEFINE
//  replacement).  `let { NAME value ... }` declares scene-global named constants used in
//  expr(...): `let { POWER 2.3 }` + `power expr( POWER )`.  A `let` chunk is NOT an engine
//  entity -- DeriveToJob collects its bindings + does NOT apply the chunk.  A binding is one
//  numeric literal or an expr(...) (which may reference EARLIER lets -- lexical document-order
//  scope).  `PI`/`E` are reserved built-in identifiers.  The editor's traced-input invalidation
//  is deferred (Facet-2), so the O(closure) incremental path does NOT carry lets -- a closure
//  expr referencing a let refuses + falls back to a full derive.  Locks in:
//    [round-trip] a let scene round-trips byte-for-byte.
//    [resolve]    expr(NAME) resolves to the let value; multi-let; let-referencing-let; PI/E.
//    [not-entity] a let chunk applies NOTHING to the Job.
//    [refuse]     a malformed literal binding / a forward let reference refuses.
//    [incremental] a closure expr referencing a let refuses -> full-derive fallback.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

static const std::string HDR = "RISE ASCII SCENE 7\n";

static std::string DumpCst( const std::string& scene, std::vector<std::string>* outDiags = nullptr )
{
	Job* j = new Job();
	Document d = ParseToCst( scene );
	std::vector<std::string> diags;
	DeriveToJob( d, *j, &diags );
	if( outDiags ) *outDiags = diags;
	std::string s = DumpJob( *j );
	j->release();
	return s;
}
static bool DiagHas( const std::vector<std::string>& d, const char* sub )
{
	for( const std::string& s : d ) if( s.find( sub ) != std::string::npos ) return true;
	return false;
}
static std::string Radius( const std::string& r ) { return HDR + "sphere_geometry\n{\nname s\nradius " + r + "\n}\n"; }

int Run()
{
	std::printf( "CstLetTest -- Facet 1 / #5 slice 3: let constants (§2.6)\n" );

	// [round-trip] a let chunk + consumer round-trips byte-for-byte (the CST parses let{} generically).
	{
		const std::string scene = HDR + "let\n{\nPOWER 2.3\n}\n" + "sphere_geometry\n{\nname s\nradius expr( POWER )\n}\n";
		Check( SerializeCst( ParseToCst( scene ) ) == scene, "round-trip: a let scene round-trips byte-for-byte" );
	}

	// [resolve] expr(NAME) resolves to the let binding.
	{
		const std::string letScene = HDR + "let\n{\nPOWER 2.3\n}\n" + "sphere_geometry\n{\nname s\nradius expr(POWER)\n}\n";
		std::vector<std::string> d;
		Check( DumpCst( letScene, &d ) == DumpCst( Radius( "2.3" ) ) && d.empty(), "resolve: radius expr(POWER) == literal 2.3" );
	}
	// [multi] two lets in one block, used in one expr.
	{
		const std::string s = HDR + "let\n{\nA 2\nB 3\n}\n" + "sphere_geometry\n{\nname s\nradius expr(A*B)\n}\n";
		Check( DumpCst( s ) == DumpCst( Radius( "6" ) ), "resolve: let{A 2 B 3} + expr(A*B) == 6" );
	}
	// [let-references-let] an expr-valued let may reference an EARLIER let (document-order scope).
	{
		const std::string s = HDR + "let\n{\nA 1\nB expr(A+1)\n}\n" + "sphere_geometry\n{\nname s\nradius expr(B*10)\n}\n";
		Check( DumpCst( s ) == DumpCst( Radius( "20" ) ), "resolve: let{A 1 B expr(A+1)} + expr(B*10) == 20 (let references earlier let)" );
	}
	// [PI/E built-ins] reserved identifiers resolve to M_PI / M_E (compute the literal the same way).
	{
		char piLit[64], eLit[64];
		std::snprintf( piLit, sizeof(piLit), "%.17g", 3.14159265358979323846 );
		std::snprintf( eLit,  sizeof(eLit),  "%.17g", 2.71828182845904523536 );
		Check( DumpCst( Radius( "expr(PI)" ) ) == DumpCst( Radius( piLit ) ), "resolve: expr(PI) == M_PI" );
		Check( DumpCst( Radius( "expr(E)"  ) ) == DumpCst( Radius( eLit  ) ), "resolve: expr(E) == M_E" );
		Check( DumpCst( Radius( "expr(PI*2)" ) ) == DumpCst( Radius( "expr(2*PI)" ) ), "resolve: PI is consistent (PI*2 == 2*PI)" );
	}

	// [not-entity] a let chunk applies NOTHING to the Job (a let-only scene == an empty scene).
	{
		std::vector<std::string> d;
		Check( DumpCst( HDR + "let\n{\nLZ 0.1\nPOWER 2.3\n}\n", &d ) == DumpCst( HDR ) && d.empty(),
		       "not-entity: a let chunk applies nothing (let-only scene == empty)" );
	}

	// [refuse] a malformed literal binding (non-numeric, non-expr) refuses (refuse-all).
	{
		std::vector<std::string> d;
		DumpCst( HDR + "let\n{\nX foo\n}\n" + Radius( "1" ).substr( HDR.size() ), &d );
		Check( DiagHas( d, "let.X" ), "refuse: a malformed literal let binding (X foo) diagnoses + refuses" );
	}
	// [refuse] a FORWARD let reference (B uses A defined later) -> document-order scope -> refuse.
	{
		std::vector<std::string> d;
		DumpCst( HDR + "let\n{\nB expr(A)\nA 1\n}\n" + "sphere_geometry\n{\nname s\nradius expr(B)\n}\n", &d );
		Check( DiagHas( d, "let.B" ), "refuse: a forward let reference (B before A) is out of scope -> refuses (let.B diagnosed)" );
	}

	// [reserved] a let may not bind a reserved expr identifier (u/v/i/j coordinate or pi/e/tau/PI/E
	// constant) -- u/v are pre-registered Builder slots a let would be SILENTLY clobbered into (0).
	{
		std::vector<std::string> d; DumpCst( HDR + "let\n{\nu 5\n}\n", &d );
		Check( DiagHas( d, "let.u" ), "reserved: a let named u (a query coordinate) is rejected (no silent clobber)" );
	}
	{
		std::vector<std::string> d; DumpCst( HDR + "let\n{\nPI 9\n}\n", &d );
		Check( DiagHas( d, "let.PI" ), "reserved: a let named PI is rejected (the built-in is un-shadowable)" );
	}
	{
		std::vector<std::string> d; DumpCst( HDR + "let\n{\npi 9\n}\n", &d );
		Check( DiagHas( d, "let.pi" ), "reserved: a let named pi is rejected (lowercase math constant un-shadowable too)" );
	}
	// [duplicate] a duplicate let name is last-wins (the later binding overwrites the slot).
	{
		const std::string s = HDR + "let\n{\nA 1\nA 2\n}\n" + "sphere_geometry\n{\nname s\nradius expr(A)\n}\n";
		Check( DumpCst( s ) == DumpCst( Radius( "2" ) ), "duplicate: a duplicate let name is last-wins (A 1 then A 2 -> 2)" );
	}
	// [value-less] a let binding with no value diagnoses.
	{
		std::vector<std::string> d; DumpCst( HDR + "let\n{\nX\n}\n", &d );
		Check( DiagHas( d, "let.X" ), "value-less: a let binding with no value diagnoses" );
	}

	// [incremental] a closure expr referencing a let refuses on the O(closure) path (no lets) ->
	// the caller full-derives.  A full derive of the SAME scene resolves it (verified above).
	{
		Document d = ParseToCst( HDR + "let\n{\nPOWER 2.3\n}\n" + "sphere_geometry\n{\nname s\nradius expr(POWER)\n}\n" );
		Job* j = new Job();
		std::vector<std::string> dd;
		DeriveToJob( d, *j, &dd );                                 // full derive: resolves POWER
		Check( dd.empty(), "incremental: the full derive of the let scene succeeds" );
		const NodeId sid = DocFindByName( d, "sphere_geometry/s" );
		std::vector<std::string> di;
		const int applied = DeriveToJobIncremental( d, *j, std::vector<NodeId>( 1, sid ), &di );
		Check( applied == 0 && !di.empty(), "incremental: a closure expr referencing a let refuses (applied=0) -> full-derive fallback" );
		j->release();
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstLetTest

// ============================================================================
//  Sub-suite: CstEditReparseTest (from CstEditReparseTest.cpp)
// ============================================================================
namespace Suite_CstEditReparseTest {
//////////////////////////////////////////////////////////////////////
//
//  CstEditReparseTest.cpp - transfer-gate item 7: exercise STRUCTURED edits
//  AND free-form REPARSES, including chunk identity + RENAME, end-to-end to the
//  derived Job.
//
//  Items 3/4 proved the edit/identity PRIMITIVES (DocReplaceItem/InsertItem/
//  EraseItem preserve identity exactly; DocReparse carries NodeIds best-effort).
//  Item 5 made the derive faithful; item 6 built the reference graph. Item 7 ties
//  them together: an edit must (a) preserve identity and (b) produce a Job
//  identical to a fresh parse of the edited text. The marquee is RENAME (D14):
//  changing a chunk's name preserves its NodeId (lineage, D44) and rewrites ALL its
//  referrers from the traced reference graph, so those references still resolve (a
//  tuple referrer's reference TOKEN is rewritten, other tokens intact -- slice 2; a
//  name collision is refused -- see [rename-tuple] / [rename-collision]).
//
//  This suite proves:
//    * [setparam]  a within-chunk value edit (DocSetParamValue) preserves the
//                  chunk's NodeId + the untouched params' ids, and the edited CST
//                  derives the same Job as a fresh parse of its serialization;
//    * [replace]   DocReplaceItem (whole-chunk) preserves the position's NodeId;
//    * [erase]     DocEraseItem drops a chunk; derive has one fewer;
//    * [insert]    DocInsertItem adds a chunk; derive has one more;
//    * [reparse]   DocReparse carries NodeIds across a free-form text change; the
//                  reparsed CST derives consistently;
//    * [rename]    DocRename preserves the chunk's NodeId (now addressed by the
//                  NEW name), rewrites the referrer (material.reflectance) from
//                  the traced graph, and the renamed scene still derives + the
//                  reference re-resolves to the same chunk;
//    * [rename-tuple] a tuple-reference referrer (advanced_shader.shaderop) is
//                  REWRITTEN at the reference token (slice 2 atomic rename), other
//                  tuple tokens intact;
//    * [rename-collision] renaming into an existing same-category name is refused
//                  ATOMICALLY (Document unchanged; the referrer is not re-targeted).
//
//////////////////////////////////////////////////////////////////////


using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

// A 4-chunk scene: painter -> material -> object, + geometry.
static std::string Scene()
{
	return
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname red\ncolor 0.2 0.4 0.6\n}\n"
		"lambertian_material\n{\nname redmat\nreflectance red\n}\n"
		"sphere_geometry\n{\nname ball\nradius 0.6\n}\n"
		"standard_object\n{\nname obj\ngeometry ball\nmaterial redmat\n}\n";
}

// Dump the Job a CST derives.
static std::string DeriveDump( const Document& d )
{
	Job* j = new Job(); std::vector<std::string> dg; DeriveToJob( d, *j, &dg );
	std::string s = DumpJob( *j ); j->release(); return s;
}
// The edit is END-TO-END FAITHFUL iff the edited CST derives the SAME Job as a
// fresh parse-then-derive of the edited document's serialization -- i.e. an
// in-place edit and a save->reload of that edit reach byte-identical Scenes.
// (Slice 6c-3b: this was compared against a fresh LEGACY parse of the
// serialization; the legacy oracle was retired, so the reference is now the CST
// LOAD path -- ParseToCst(SerializeCst(edited)) -> DeriveToJob -- which is
// exactly the save->reload path Model-B uses, and the property this test cares
// about.  CST-derive == legacy for these native scenes, so the check is
// unchanged in strength.)
static bool DeriveMatchesReparse( const Document& edited )
{
	const std::string viaReload = DeriveDump( ParseToCst( SerializeCst( edited ) ) );
	return DeriveDump( edited ) == viaReload;
}
// Build a standalone node from text's first top-level item (a chunk, or a
// trivia separator) -- for replace/insert.
static NodeRef ItemFromText( const std::string& text )
{
	Document d = ParseToCst( text );
	return DocResolveNodeId( d, DocNodeIdAt( d, 0 ) );
}

int Run()
{
	std::printf( "CstEditReparseTest -- transfer-gate item 7 (structured edits + reparse + rename)\n" );

	//----------------------------------------------------------------------
	std::printf( "[setparam] within-chunk value edit: NodeId preserved, derive faithful\n" );
	{
		Document d = ParseToCst( Scene() );
		const NodeId ball = DocFindByName( d, "sphere_geometry/ball" );
		const NodeId nameBefore = DocParamId( d, ball, "name" );
		Document d2 = DocSetParamValue( d, ball, "radius", 0, "0.9" );
		Check( d2.items.get() != d.items.get(), "edit produced a new Document (immutability)" );
		Check( SerializeCst( d ) == Scene(), "original Document unchanged (persistence)" );
		Check( DocFindByName( d2, "sphere_geometry/ball" ) == ball, "ball's NodeId preserved across the value edit (lineage)" );
		Check( DocParamId( d2, ball, "name" ) == nameBefore, "the untouched 'name' param keeps its NodeId" );
		Check( DocParamId( d2, ball, "radius" ) == DocParamId( d, ball, "radius" ), "the EDITED 'radius' param keeps its NodeId (value edit preserves param lineage)" );
		Check( SerializeCst( d2 ).find( "radius 0.9" ) != std::string::npos, "serialization shows the new value" );
		Check( DeriveDump( d2 ).find( "ball " + std::string("bsphere=") ) != std::string::npos, "derived geometry present" );
		Check( DeriveMatchesReparse( d2 ), "edited CST derives the same Job as a fresh parse of its text" );
		// the new radius actually took (bsphere == 0.9)
		char b[64]; std::snprintf( b, sizeof(b), "bsphere=%.9g", (double)(Scalar)0.9 );   // %.9g matches DumpJob (CstRenderEquivalence.h, cross-platform precision)
		Check( DeriveDump( d2 ).find( b ) != std::string::npos, "derived bsphere == 0.9 (the edit reached the engine)" );
	}

	//----------------------------------------------------------------------
	std::printf( "[replace] whole-chunk DocReplaceItem preserves the position's NodeId\n" );
	{
		Document d = ParseToCst( Scene() );
		const NodeId ball = DocFindByName( d, "sphere_geometry/ball" );
		NodeRef item; const int idx = DocIndexOfNodeId( d, ball, &item );
		Check( idx >= 0, "ball located by NodeId" );
		Document d2 = DocReplaceItem( d, idx, ItemFromText( "sphere_geometry\n{\nname ball\nradius 3\n}\n" ) );
		Check( DocFindByName( d2, "sphere_geometry/ball" ) == ball, "replaced chunk keeps the position's NodeId" );
		char b[64]; std::snprintf( b, sizeof(b), "bsphere=%.9g", (double)(Scalar)3 );   // %.9g matches DumpJob
		Check( DeriveDump( d2 ).find( b ) != std::string::npos && DeriveMatchesReparse( d2 ), "replace derives radius 3, faithfully" );
	}

	//----------------------------------------------------------------------
	std::printf( "[erase]/[insert] item count changes flow to the derived Job\n" );
	{
		Document d = ParseToCst( Scene() );
		const int n0 = DocItemCount( d );
		// erase the object chunk
		const NodeId obj = DocFindByName( d, "standard_object/obj" );
		NodeRef oi; const int oidx = DocIndexOfNodeId( d, obj, &oi );
		Document de = DocEraseItem( d, oidx );
		Check( DocItemCount( de ) == n0 - 1, "erase removes one top-level item" );
		Check( DocFindByName( de, "standard_object/obj" ) == 0, "erased object no longer addressable" );
		Check( DeriveMatchesReparse( de ), "post-erase CST derives faithfully (object gone)" );
		// insert a new geometry before the object's slot: a valid insert is the
		// chunk item PLUS a separator trivia item (inter-chunk newlines are their
		// own rope items), so the serialization stays well-formed.
		Document di = DocInsertItem( d,  oidx,     ItemFromText( "sphere_geometry\n{\nname ball2\nradius 1.5\n}" ) );
		di          = DocInsertItem( di, oidx + 1, ItemFromText( "\n" ) );
		Check( DocItemCount( di ) == n0 + 2, "insert adds the chunk + its separator (two items)" );
		Check( DocFindByName( di, "sphere_geometry/ball2" ) != 0, "inserted geometry addressable by name" );
		Check( DeriveMatchesReparse( di ), "inserted geometry derives faithfully (well-formed serialization)" );
	}

	//----------------------------------------------------------------------
	std::printf( "[reparse] free-form text change carries NodeIds; derive stays consistent\n" );
	{
		Document d = ParseToCst( Scene() );
		const NodeId red = DocFindByName( d, "uniformcolor_painter/red" );
		// change red's colour via a free-form reparse (value edit, name unchanged)
		std::string text = Scene();
		const size_t p = text.find( "color 0.2 0.4 0.6" );
		text.replace( p, std::string("color 0.2 0.4 0.6").size(), "color 0.9 0.1 0.1" );
		Document d2 = DocReparse( d, text );
		Check( DocFindByName( d2, "uniformcolor_painter/red" ) == red, "red's NodeId carried across the reparse (value edit keeps lineage)" );
		Check( SerializeCst( d2 ) == text, "reparsed Document serializes to the new text" );
		Check( DeriveMatchesReparse( d2 ), "reparsed CST derives faithfully" );
	}

	//----------------------------------------------------------------------
	std::printf( "[insert] DocSetOrAddParamValue inserts an absent param that re-lexes faithfully even when the closing brace shares the last param's line (no glue)\n" );
	{
		// lambertian_material's closing brace SHARES name's line.  This is a documented HARD
		// PARSE ERROR since task_7f42984d (ChunkBraceViolations / ResolveChunkParams in Cst.cpp
		// PASS-1 -- "chunk braces must be on their own lines"), but ParseToCst itself stays
		// permissive/lossless about it (see ChunkBraceViolations' header comment), so it still
		// parses into a tree here for the low-level CST-editing API (DocSetOrAddParamValue) to
		// operate on directly -- this block is about THAT function's behavior, not about whether
		// the raw text would load.  Inserting reflectance must put it on its OWN line, else the
		// relexer would swallow `reflectance grn` into name's value list -> save+reload derives a
		// different scene; the sibling chunks are canonically formatted so the derive checks below
		// (which DO run the whole document through DeriveToJob) are not vacuously refused for an
		// unrelated reason -- see the [chunk-brace-formatting] block in CstDeriveContractsTest.cpp
		// for the "whole document refuses" coverage this one deliberately does NOT re-test.
		const char* S =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname grn\ncolor 0 1 0\n}\n"
			"lambertian_material\n{\nname m }\n"            // brace shares name's line; reflectance defaulted
			"sphere_geometry\n{\nname s\nradius 1\n}\n"
			"standard_object\n{\nname obj\ngeometry s\nmaterial m\n}\n";
		Document d = ParseToCst( S );
		const NodeId m = DocFindByName( d, "lambertian_material/m" );
		Check( m != 0, "[insert] brace-sharing material located" );
		bool ins = false;
		Document d2 = DocSetOrAddParamValue( d, m, "reflectance", 0, "grn", &ins );
		Check( ins, "[insert] reflectance was inserted (absent in the source)" );
		// The save->reload path is ParseToCst (LoadAsciiSceneViaCst), NOT the legacy parser, so relex via the
		// CST and compare derives; a glued insert would fold `reflectance grn` into name's value list and diverge.
		Document d3 = ParseToCst( SerializeCst( d2 ) );
		Check( DeriveDump( d2 ) == DeriveDump( d3 ), "[insert] inserted param on a brace-sharing chunk re-lexes faithfully via the CST (save+reload matches -- no glue)" );
		Check( DeriveDump( d2 ).find( "grn" ) != std::string::npos, "[insert] the inserted reflectance reached the derived Job" );
	}

	//----------------------------------------------------------------------
	std::printf( "[rename] DocRename: NodeId lineage + referrer rewrite from the traced graph (D14)\n" );
	{
		Document d = ParseToCst( Scene() );
		const NodeId red    = DocFindByName( d, "uniformcolor_painter/red" );
		const NodeId redmat = DocFindByName( d, "lambertian_material/redmat" );
		// before: the painter is referred to by redmat.reflectance
		std::vector<ReferenceUse> before = TraceReferences( d );
		bool refBefore = false;
		for( const auto& u : before ) if( u.targetNodeId == red && u.sourceValueNodeId == DocParamId( d, redmat, "reflectance" ) ) refBefore = true;
		Check( refBefore, "before: redmat.reflectance -> red" );

		std::vector<std::string> diags;
		Document d2 = DocRename( d, red, "crimson", &diags );
		Check( diags.empty(), "rename reports no un-rewritable referrers" );
		// lineage: the SAME NodeId is now addressed by the new name; the old name is gone
		Check( DocFindByName( d2, "uniformcolor_painter/crimson" ) == red, "renamed chunk keeps its NodeId (now named crimson) -- lineage survives rename" );
		Check( DocFindByName( d2, "uniformcolor_painter/red" ) == 0, "old name no longer resolves" );
		// referrer rewritten: the reference still points at the same chunk, via the new name
		std::vector<ReferenceUse> after = TraceReferences( d2 );
		bool refAfter = false;
		for( const auto& u : after ) if( u.targetNodeId == red && u.sourceValueNodeId == DocParamId( d2, redmat, "reflectance" ) ) refAfter = true;
		Check( refAfter, "after: redmat.reflectance -> the SAME painter chunk, via 'crimson'" );
		Check( SerializeCst( d2 ).find( "name crimson" ) != std::string::npos
		    && SerializeCst( d2 ).find( "reflectance crimson" ) != std::string::npos, "both the name and the referrer rewritten in the text" );
		// the painter's old name line and the old reference are gone (NOT a bare
		// substring check -- the material 'redmat' legitimately contains 'red').
		Check( SerializeCst( d2 ).find( "name red\n" ) == std::string::npos
		    && SerializeCst( d2 ).find( "reflectance red\n" ) == std::string::npos, "no stale painter-name 'red' or reference to it remains" );
		// derive: the renamed scene still resolves (the material's painter exists under the new name)
		Check( DeriveMatchesReparse( d2 ), "renamed CST derives faithfully (reference resolves under the new name)" );
		// redmat's NodeId also survived (only a value was rewritten)
		Check( DocFindByName( d2, "lambertian_material/redmat" ) == redmat, "the referrer chunk (redmat) keeps its NodeId" );
	}

	//----------------------------------------------------------------------
	std::printf( "[rename-tuple] a tuple-reference referrer is REWRITTEN (ref token swapped, other tokens intact) -- slice 2 atomic rename\n" );
	{
		// advanced_shader.shaderop carries the reference as ONE token of a multi-token
		// value (`dl 0 1 +`). Slice 2's atomic rename rewrites the reference TOKEN
		// (dl -> dl2) while leaving the other tuple tokens (0 1 +) intact -- a complete
		// rename (no partial / dangling referrer), no diagnostic.
		const std::string s =
			"RISE ASCII SCENE 7\n"
			"directlighting_shaderop\n{\nname dl\n}\n"
			"advanced_shader\n{\nname sh\nshaderop dl 0 1 +\n}\n";
		Document d = ParseToCst( s );
		const NodeId dl = DocFindByName( d, "directlighting_shaderop/dl" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, dl, "dl2", &diags );
		const std::string out = SerializeCst( d2 );
		Check( DocFindByName( d2, "directlighting_shaderop/dl2" ) == dl, "the shader-op chunk is renamed, NodeId preserved" );
		Check( out.find( "shaderop dl2 0 1 +" ) != std::string::npos, "the tuple reference TOKEN is rewritten (dl -> dl2), other tokens (0 1 +) intact" );
		Check( out.find( "shaderop dl 0 1 +" ) == std::string::npos, "the old tuple reference (dl) is gone -- no dangling referrer" );
		Check( diags.empty(), "no diagnostic -- the tuple referrer was rewritten, not left partial" );
	}

	//----------------------------------------------------------------------
	std::printf( "[rename-collision] renaming to an existing same-category name is refused atomically\n" );
	{
		const std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname a\ncolor 1 0 0\n}\n"
			"uniformcolor_painter\n{\nname b\ncolor 0 1 0\n}\n"
			"lambertian_material\n{\nname m\nreflectance b\n}\n";
		Document d = ParseToCst( s );
		const NodeId b = DocFindByName( d, "uniformcolor_painter/b" );
		std::vector<std::string> diags;
		Document d2 = DocRename( d, b, "a", &diags );   // collide with painter 'a' (same category)
		Check( !diags.empty(), "collision is reported in diagnostics" );
		Check( d2.items.get() == d.items.get(), "refused ATOMICALLY: Document unchanged (no silent re-target of the referrer)" );
		Check( DocFindByName( d2, "uniformcolor_painter/b" ) == b, "'b' is still named 'b' (not renamed into the collision)" );
		// a NON-colliding rename of the same chunk still succeeds + rewrites the referrer
		std::vector<std::string> diags2;
		Document d3 = DocRename( d, b, "green", &diags2 );
		Check( diags2.empty() && DocFindByName( d3, "uniformcolor_painter/green" ) == b
		    && SerializeCst( d3 ).find( "reflectance green" ) != std::string::npos,
		       "a non-colliding rename of the same chunk succeeds + rewrites the referrer" );
		// renaming a chunk with NO name param is a DIAGNOSED no-op (not silent)
		Document dn = ParseToCst( "RISE ASCII SCENE 7\nsphere_geometry\n{\nradius 1\n}\n" );
		NodeId unnamed = 0;
		for( int i = 0; i < DocItemCount( dn ); ++i ) {
			NodeRef it = DocResolveNodeId( dn, DocNodeIdAt( dn, i ) );
			if( it && it->kind == NodeKind::Chunk ) { unnamed = DocNodeIdAt( dn, i ); break; }
		}
		std::vector<std::string> dgn;
		Document dn2 = DocRename( dn, unnamed, "x", &dgn );
		Check( unnamed != 0 && !dgn.empty() && dn2.items.get() == dn.items.get(), "renaming a name-less chunk is a diagnosed no-op (not silent)" );
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstEditReparseTest

// ============================================================================
//  Sub-suite: CstSaveFidelityTest (from CstSaveFidelityTest.cpp)
// ============================================================================
namespace Suite_CstSaveFidelityTest {
//////////////////////////////////////////////////////////////////////
//
//  CstSaveFidelityTest.cpp - P5 (save-as-CST) Slice 0 down-payment.
//
//  Pins the MINIMAL-DIFF-ON-EDIT property that Model-B P5 relies on: when a
//  value is edited (DocSetParamValue) and the document is re-serialized
//  (SerializeCst), the output is byte-identical to the original EXCEPT at the
//  edited value -- comments, indentation (tabs/spaces), blank lines, trailing
//  comments on the edited line, and every other parameter are preserved
//  verbatim (structural sharing).  This is the guarantee that lets "save =
//  SerializeCst(head)" replace the legacy SaveEngine's verbatim-except-the-
//  value byte-splice without regressing round-trip fidelity (G5 in
//  docs/agentic-redesign/10-scene-language-and-cst.md).
//
//  The ONE intentional normalization (F-P5.3): the edited value itself is
//  re-tokenized SINGLE-SPACED (WithParamValue, Cst.cpp), so a multi-token value
//  with custom internal alignment collapses to single spaces on edit.  Nothing
//  ELSE changes.  Case F below pins exactly that boundary.
//
//  Each case asserts SerializeCst(edited) == the original with ONLY the edited
//  value's bytes replaced -- the strongest (byte-exact) form of the property.
//
//  (The complementary load half -- text -> Migrate -> ParseToCst -> DeriveToJob
//  == legacy -- is already covered by CstDeriveDifferentialTest + the
//  CstCorpusEquivalenceTest corpus gate; Slice 0 adds only this save-fidelity
//  pin, which was the one missing piece.)
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;

namespace
{
	int s_pass = 0, s_fail = 0;
	void Check( bool ok, const char* what ) { if( ok ) ++s_pass; else { ++s_fail; std::printf( "  FAIL: %s\n", what ); } }

	// Edit the occ-th `role` value of the chunk named `catName` and return the re-serialized text.
	std::string EditOne( const std::string& text, const char* catName, const char* role, int occ, const std::string& nv )
	{
		Document d = ParseToCst( text );
		const NodeId id = DocFindByName( d, catName );
		if( id == 0 ) return std::string( "<name-not-found>" );
		return SerializeCst( DocSetParamValue( d, id, role, occ, nv ) );
	}

	// Original with the FIRST occurrence of `a` replaced by `b` -- the expected minimal-diff output.
	std::string Replace1( std::string s, const std::string& a, const std::string& b )
	{
		const size_t i = s.find( a );
		if( i != std::string::npos ) s.replace( i, a.size(), b );
		return s;
	}

	// Build a standalone item NodeRef from `src` (its first top-level item) -- the chunk
	// to splice in for the insert-then-remove round-trip cases.
	Cst::NodeRef FirstChunk( const std::string& src )
	{
		Document d = ParseToCst( src );
		NodeRef item; size_t start = 0; int v = 0;
		DocItemAtByteOffset( d, 0, &item, &start, &v );
		return item;
	}
}

int Run()
{
	std::printf( "=== CstSaveFidelityTest (P5 Slice 0: minimal-diff-on-edit) ===\n" );

	// A. Unedited round-trip is byte-exact (the SerializeCst(ParseToCst(t)) == t invariant, reaffirmed
	//    here on a comment+blank-line+tab scene so the edit cases below build on a proven baseline).
	{
		const std::string t =
			"RISE ASCII SCENE 7\n# header comment\nsphere_geometry\n{\n\tradius 1\n\n\tname s   # trailing\n}\n";
		Check( SerializeCst( ParseToCst( t ) ) == t, "A: unedited round-trip is byte-exact (comments/tabs/blank lines preserved)" );
	}

	// B. A scalar edit changes ONLY the edited value -- a leading comment, other params, and the
	//    surrounding structure are byte-identical.
	{
		const std::string t   = "RISE ASCII SCENE 7\nsphere_geometry\n{\n# a sphere\nradius 1\nname s\n}\n";
		const std::string exp = Replace1( t, "radius 1", "radius 2" );
		const std::string got = EditOne( t, "sphere_geometry/s", "radius", 0, "2" );
		Check( got == exp, "B: scalar edit is minimal-diff (only the edited value's bytes change)" );
		Check( got != t,   "B: the edit actually took effect (output differs from the original)" );
	}

	// C. A TRAILING COMMENT on the edited line survives the edit (the comment is sibling trivia, not
	//    part of the replaced value).
	{
		const std::string t   = "RISE ASCII SCENE 7\nsphere_geometry\n{\nradius 1   # the radius\nname s\n}\n";
		const std::string exp = Replace1( t, "radius 1", "radius 2" );   // -> "radius 2   # the radius"
		const std::string got = EditOne( t, "sphere_geometry/s", "radius", 0, "2" );
		Check( got == exp, "C: trailing comment on the edited line is preserved verbatim" );
		Check( got.find( "# the radius" ) != std::string::npos, "C: the comment text survives" );
	}

	// D. Leading indentation (a TAB) and an adjacent BLANK LINE are preserved across the edit.
	{
		const std::string t   = "RISE ASCII SCENE 7\nsphere_geometry\n{\n\tradius 1\n\n\tname s\n}\n";
		const std::string exp = Replace1( t, "radius 1", "radius 2" );
		const std::string got = EditOne( t, "sphere_geometry/s", "radius", 0, "2" );
		Check( got == exp, "D: tab indent + adjacent blank line preserved across the edit" );
	}

	// E. A MULTI-TOKEN value edit changes only that value's line; everything else is verbatim.
	{
		const std::string t   = "RISE ASCII SCENE 7\nuniformcolor_painter\n{\nname p\ncolor 1 0 0\n}\n";
		const std::string exp = Replace1( t, "color 1 0 0", "color 0.9 0.1 0.1" );
		const std::string got = EditOne( t, "uniformcolor_painter/p", "color", 0, "0.9 0.1 0.1" );
		Check( got == exp, "E: multi-token value edit is minimal-diff" );
	}

	// F. THE ONE NORMALIZATION (F-P5.3): editing a multi-token value re-tokenizes it SINGLE-SPACED,
	//    so custom internal alignment in the EDITED value collapses -- and nothing else moves.  Here
	//    the value is re-set to the same logical "1 0 0"; the 3-space gaps normalize to single spaces.
	{
		const std::string t   = "RISE ASCII SCENE 7\nuniformcolor_painter\n{\nname p\ncolor 1   0   0\n}\n";
		const std::string exp = Replace1( t, "color 1   0   0", "color 1 0 0" );
		const std::string got = EditOne( t, "uniformcolor_painter/p", "color", 0, "1 0 0" );
		Check( got == exp, "F: editing a multi-token value normalizes ITS internal spacing (single-spaced), nothing else" );
		Check( got != t,   "F: the normalization is observable (the edited value's gaps collapsed)" );
	}

	// ---- DocRemoveItem (inverse of DocInsertItem) ----

	// G. INSERT-THEN-REMOVE ROUND-TRIP: parse a doc, insert a new chunk at index i, then
	//    remove the SAME index -> SerializeCst is byte-identical to the original.  The
	//    insert/remove pair is an exact no-op on the serialized bytes.
	{
		const std::string t =
			"RISE ASCII SCENE 7\n"
			"sphere_geometry\n{\nname a\nradius 1\n}\n"
			"sphere_geometry\n{\nname b\nradius 2\n}\n";
		Document d0  = ParseToCst( t );
		Document ins = DocInsertItem( d0, 1, FirstChunk( "sphere_geometry\n{\nname mid\nradius 9\n}\n" ) );
		Check( SerializeCst( ins ).find( "name mid" ) != std::string::npos, "G: the insert actually took effect (chunk present after insert)" );
		int v = 0;
		Document rem = DocRemoveItem( ins, 1, &v );
		Check( SerializeCst( rem ) == t, "G: insert-then-remove round-trips byte-identically to the original" );
		Check( DocItemCount( rem ) == DocItemCount( d0 ), "G: item count restored after the round-trip" );
	}

	// H. SIBLING IDENTITY PRESERVED: removing a MIDDLE item leaves every OTHER item's
	//    NodeId UNCHANGED (only the removed item's id disappears).  Chunks are addressed
	//    by name (DocFindByName -> DocIndexOfNodeId), since the magic header "RISE ASCII
	//    SCENE 7" tokenizes into leading stray leaf items ahead of the chunks.
	{
		const std::string t =
			"RISE ASCII SCENE 7\n"
			"sphere_geometry\n{\nname a\nradius 1\n}\n"
			"sphere_geometry\n{\nname b\nradius 2\n}\n"
			"sphere_geometry\n{\nname c\nradius 3\n}\n";
		Document d   = ParseToCst( t );
		const int n  = DocItemCount( d );
		const NodeId idFirst = DocFindByName( d, "sphere_geometry/a" );
		const NodeId idMid   = DocFindByName( d, "sphere_geometry/b" );   // to be removed
		const NodeId idLast  = DocFindByName( d, "sphere_geometry/c" );
		Check( idFirst && idMid && idLast, "H: all three chunks resolve by name before the remove" );

		const NodeId idMidPosBefore = DocNodeIdAt( d, DocIndexOfNodeId( d, idMid, nullptr ) - 1 );   // the item just BEFORE "b"
		Document rem = DocRemoveItem( d, DocIndexOfNodeId( d, idMid, nullptr ) );                     // drop the middle chunk "b"
		Check( DocItemCount( rem ) == n - 1, "H: removing a middle item drops exactly one item" );
		Check( DocResolveNodeId( rem, idMid ) == nullptr, "H: the removed item's NodeId no longer resolves" );
		Check( DocFindByName( rem, "sphere_geometry/b" ) == 0, "H: the removed item's name no longer resolves" );
		Check( DocFindByName( rem, "sphere_geometry/a" ) == idFirst, "H: the sibling BEFORE the removed item keeps its NodeId" );
		Check( DocFindByName( rem, "sphere_geometry/c" ) == idLast,  "H: the sibling AFTER the removed item keeps its NodeId" );
		Check( DocResolveNodeId( rem, idFirst ) != nullptr && DocResolveNodeId( rem, idLast ) != nullptr, "H: both survivors still resolve" );
		Check( DocResolveNodeId( rem, idMidPosBefore ) != nullptr, "H: the item immediately preceding the removed one is untouched" );
	}

	// I. REMOVE A STANDALONE-AUTHORED CHUNK from a multi-chunk doc -> the remaining text is
	//    exactly the original with that chunk's own bytes excised (resolve by name, then
	//    remove by index).  The chunk item spans `keyword { ... }`; its trailing newline is
	//    a SEPARATE trivia leaf (the inter-chunk separator), so a single-item removal of the
	//    chunk leaves that separator behind -- the expected text below reflects exactly that
	//    (the AddCamera cutover removes the orphan separator as a second DocRemoveItem).
	{
		const std::string chunkBytes = "lambertian_material\n{\nname m\nreflectance p\n}";
		const std::string t =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			+ chunkBytes + "\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n";
		const std::string exp = Replace1( t, chunkBytes, "" );   // original minus exactly the chunk item's own bytes
		Document d   = ParseToCst( t );
		NodeRef  it  = NodeRef();
		const NodeId mid = DocFindByName( d, "lambertian_material/m" );
		const int    idx = DocIndexOfNodeId( d, mid, &it );
		Check( mid != 0 && idx >= 0, "I: the named chunk resolves to a top-level index" );
		Document rem = DocRemoveItem( d, idx );
		Check( SerializeCst( rem ) == exp, "I: removing a named chunk yields the original minus exactly that chunk item's bytes" );
		Check( SerializeCst( rem ).find( "reflectance p" ) == std::string::npos, "I: the removed chunk's content is gone" );
		Check( SerializeCst( rem ).find( "name p" ) != std::string::npos && SerializeCst( rem ).find( "name g" ) != std::string::npos, "I: the surviving chunks' content remains" );
	}

	// J. Out-of-range index is a no-op (mirrors DocInsertItem's bounds clamp).
	{
		const std::string t = "RISE ASCII SCENE 7\nsphere_geometry\n{\nname a\nradius 1\n}\n";
		Document d = ParseToCst( t );
		Check( SerializeCst( DocRemoveItem( d, -1 ) ) == t, "J: DocRemoveItem at index<0 is a no-op" );
		Check( SerializeCst( DocRemoveItem( d, DocItemCount(d) ) ) == t, "J: DocRemoveItem past the end is a no-op" );
	}

	// N. Repeatable `ar_layer` lines (the vitreous-enamel N-layer AR stack) round-trip
	//    byte-exactly, and an edit elsewhere in the same chunk leaves every ar_layer
	//    occurrence verbatim (repeatable params are ParamsList lines like any other --
	//    lock that in for the merge's new repeatable surface).
	{
		const std::string t =
			"RISE ASCII SCENE 7\nscalar_painter\n{\nname tau\nvalue 1.0\n}\n"
			"scalar_painter\n{\nname ior\nvalue 1.55\n}\n"
			"scalar_painter\n{\nname sc\nvalue 1000000\n}\n"
			"dielectric_material\n{\nname glass\ntau tau\nior ior\nscattering sc\n"
			"ar_layer 1.38 99.6 0.0   # MgF2\nar_layer 2.35 58.7 0.0   # ZrO2\n}\n";
		Check( SerializeCst( ParseToCst( t ) ) == t, "N: repeatable ar_layer round-trip is byte-exact" );
		const std::string exp = Replace1( t, "tau tau", "tau ior" );
		const std::string got = EditOne( t, "dielectric_material/glass", "tau", 0, "ior" );
		Check( got == exp, "N: editing a sibling param leaves both ar_layer lines (and comments) verbatim" );
		Check( got.find( "ar_layer 1.38 99.6 0.0   # MgF2" ) != std::string::npos &&
		       got.find( "ar_layer 2.35 58.7 0.0   # ZrO2" ) != std::string::npos, "N: both ar_layer occurrences survive" );
	}

	std::printf( "%d passed, %d failed.\n", s_pass, s_fail );
	return s_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstSaveFidelityTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "CstExprTest") == 0) {
		++ran;
		std::printf("\n--- [CstExprTest] ---\n");
		const int rc = Suite_CstExprTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstExprTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstLetTest") == 0) {
		++ran;
		std::printf("\n--- [CstLetTest] ---\n");
		const int rc = Suite_CstLetTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstLetTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstEditReparseTest") == 0) {
		++ran;
		std::printf("\n--- [CstEditReparseTest] ---\n");
		const int rc = Suite_CstEditReparseTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstEditReparseTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstSaveFidelityTest") == 0) {
		++ran;
		std::printf("\n--- [CstSaveFidelityTest] ---\n");
		const int rc = Suite_CstSaveFidelityTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstSaveFidelityTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== CstCoreAndExprSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
