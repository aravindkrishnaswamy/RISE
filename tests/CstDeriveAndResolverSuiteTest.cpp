//////////////////////////////////////////////////////////////////////
//
//  CstDeriveAndResolverSuiteTest.cpp
//  Consolidated CST derive contracts, golden, resolver, and stable-apply tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Cst/Cst.h"
#include "CstRenderEquivalence.h"      // Job, IObject/manager interfaces, DumpJob
#include <string>
#include <vector>
#include "CstRenderEquivalence.h"          // DumpJob (the canonical equivalence metric)
#include "../src/Library/Cst/Cst.h"        // ParseToCst / DeriveToJob
#include "../tools/CstMigrator.h"          // Migrate / ReadFile (the oracle's CST-side pipeline)
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <map>
#if defined( _WIN32 )
	#include <direct.h>
#else
	#include <unistd.h>
#endif
#include "CstRenderEquivalence.h"      // Job, IObject/manager interfaces
#include "../src/Library/Parsers/ChunkParserRegistry.h"   // CreateAllChunkParsers -- [func2d-registry-invariant]
#include "CstRenderEquivalence.h"      // Job, DumpJob, managers

// ============================================================================
//  Sub-suite: CstDeriveContractsTest (from CstDeriveContractsTest.cpp)
// ============================================================================
namespace Suite_CstDeriveContractsTest {
//////////////////////////////////////////////////////////////////////
//
//  CstDeriveContractsTest.cpp - CST-ONLY DeriveToJob contract coverage
//  recovered from the two tests Slice 6c-3b deleted with the legacy-vs-CST
//  equivalence oracle (CstDescriptorBindTest.cpp, CstDeriveDifferentialTest.cpp).
//
//  WHY THIS EXISTS
//  ---------------
//  6c-3b retired the legacy parser and the DumpJob-equivalence oracle, and in
//  doing so DELETED CstDescriptorBindTest + CstDeriveDifferentialTest wholesale.
//  Most of those two suites was the legacy arm (ParseLegacy(...) == CST derive) --
//  correctly retired.  But each held CST-ONLY blocks that never touched the
//  legacy parser and cover LIVE DeriveToJob contracts nothing else covers.  The
//  surviving golden (CstDeriveGoldenTest) captures only scenes that derive
//  CLEANLY, in a FRESH Job per scene -- so it structurally cannot exercise
//  (a) the refuse-all rejection path, nor (b) cross-derive parse-state reset.
//  This file recovers exactly those two CST-only contracts, [refuse-all] and
//  [statelessness] below.  Two LATER blocks, [apply-continuation] and
//  [scalar-pipe-default], are NOT recovered from the deleted originals -- they
//  are NEW regression coverage added by the 2026-08-28 bug-fix wave for
//  DeriveToJob's PASS-2 continue-past-failure change and the four
//  ISCALARPAINTER-class `"none"`-default fixes, added here because this file
//  is already the home for CST-only DeriveToJob apply-loop contracts nothing
//  else covers:
//
//    * [refuse-all]  DeriveToJob's PASS-1 structural rejection (Cst.cpp,
//      `DeriveToJob`'s PASS-1 chunk-validation loop: `if( !diags.empty() )
//      return 0;   // refuse-all: a malformed scene applies NOTHING` -- a
//      symbol/comment anchor rather than a line number, which has already
//      drifted once).  A malformed
//      chunk -- unknown chunk type, unknown parameter, non-finite value
//      (radius nan), non-numeric value (radius abc), or a value-less line
//      (radius with no value) -- refuses the WHOLE document and applies
//      NOTHING, so even a VALID sibling chunk in the same document is not
//      applied.  Recovered from CstDescriptorBindTest's `[validate]` block.
//
//    * [statelessness]  DeriveToJob calls ClearChunkParserState() at its start
//      (Cst.cpp, the `ClearChunkParserState();` call at the top of `DeriveToJob`
//      -- a symbol anchor rather than a line number, which has already drifted
//      once), resetting the chunk parsers' file-scope state BETWEEN
//      consecutive derives -- the redesign runs DeriveToJob repeatedly, once per
//      edit, in the SAME process.  Two file-scope leaks are guarded: the
//      uniformcolor_painter colour cache (translucent_material's energy-
//      conservation check reads it -> a leak injects spurious energy-auto-scaled
//      painters) and the camera name-dedup set (an unnamed camera auto-names
//      `default`; a leaked dedup set renames the second to `default_1`).
//      Recovered from CstDescriptorBindTest's `[state-isolation]` block and
//      CstDeriveDifferentialTest's `[cross]` / NoLeak cases.  The golden's
//      fresh-Job-per-scene shape never exercises this.
//
//  All legacy `ParseLegacy(...)` / DumpJob-equivalence arms of the originals are
//  deliberately NOT recovered -- they are the retired oracle.  Only the CST-only
//  contract assertions survive here, at the originals' full strength.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

// Derive a scene through the CST path (ParseToCst -> DeriveToJob) into `job`.
static int DeriveCst( const std::string& scene, Job& job, std::vector<std::string>* diags = nullptr )
{
	Document d = ParseToCst( scene );
	return DeriveToJob( d, job, diags );
}

// Dump a scene derived through the CST path (fresh Job each call).
static std::string DumpCst( const std::string& scene )
{
	Job* j = new Job();
	std::vector<std::string> diags;
	DeriveCst( scene, *j, &diags );
	std::string s = DumpJob( *j );
	j->release();
	return s;
}

static const std::string HDR = "RISE ASCII SCENE 7\n";

int Run()
{
	std::printf( "CstDeriveContractsTest -- CST-only DeriveToJob contracts (refuse-all + cross-derive statelessness)\n" );

	//----------------------------------------------------------------------
	// [refuse-all] descriptor-driven PASS-1 validation refuses a malformed scene
	// and applies NOTHING (refuse-all boundary) -- even a VALID sibling chunk in
	// the same document.  Recovered from CstDescriptorBindTest `[validate]`.
	//
	// A fresh Job is NOT empty: InitializeContainers() seeds "none" defaults in
	// some managers.  Refuse-all means the counts stay at this baseline.
	//----------------------------------------------------------------------
	std::printf( "[refuse-all] a malformed scene is refused whole -- applies NOTHING\n" );
	int baseGeo, basePnt;
	{ Job* b = new Job(); baseGeo = b->GetGeometries()->getItemCount(); basePnt = b->GetPainters()->getItemCount(); b->release(); }
	auto RefusesApplyingNothing = [&]( const std::string& s, const char* what ) {
		Job* j = new Job(); std::vector<std::string> diags; int n = DeriveCst( s, *j, &diags );
		bool refused = ( n == 0 ) && !diags.empty()
			&& j->GetGeometries()->getItemCount() == baseGeo
			&& j->GetPainters()->getItemCount()  == basePnt;   // valid sibling NOT applied
		Check( refused, what );
		j->release();
	};

	// unknown parameter, WITH a valid sibling painter that must NOT be applied
	// (the refuse-all boundary: a whole document is refused, not just the bad chunk).
	RefusesApplyingNothing(
		HDR +
		"sphere_geometry\n{\nname s\nradius 1\nbogus 5\n}\n"
		"uniformcolor_painter\n{\nname p\ncolor 1 1 1\n}\n",
		"unknown parameter -> refuse-all (the valid sibling painter is NOT applied)" );
	// unknown chunk type, WITH a valid sibling geometry after it.
	RefusesApplyingNothing(
		HDR +
		"not_a_real_chunk\n{\nname x\n}\n"
		"sphere_geometry\n{\nname s\nradius 1\n}\n",
		"unknown chunk type -> refuse-all" );
	// non-finite numeric value.
	RefusesApplyingNothing(
		HDR +
		"sphere_geometry\n{\nname s\nradius nan\n}\n",
		"non-finite numeric value (nan) -> refuse-all" );
	// non-numeric value for a numeric param.
	RefusesApplyingNothing(
		HDR +
		"sphere_geometry\n{\nname s\nradius abc\n}\n",
		"non-numeric value for a numeric param (abc) -> refuse-all" );
	// value-less parameter line (a key with no value).
	RefusesApplyingNothing(
		HDR +
		"sphere_geometry\n{\nname s\nradius\n}\n",
		"value-less parameter line (radius, no value) -> refuse-all" );

	// SELF-PROVING control: the SAME sibling document, but with the malformed
	// chunk made VALID, MUST apply cleanly (both chunks).  This flips every
	// refuse-all assertion above: if the derive did NOT actually refuse malformed
	// input, this control could not distinguish it.  Here `radius 1` (valid)
	// replaces `bogus 5` / `radius nan` / etc., and both entities appear.
	{
		Job* j = new Job(); std::vector<std::string> diags;
		int n = DeriveCst(
			HDR +
			"sphere_geometry\n{\nname s\nradius 1\n}\n"
			"uniformcolor_painter\n{\nname p\ncolor 1 1 1\n}\n", *j, &diags );
		Check( n == 2 && diags.empty()
			&& j->GetGeometries()->getItemCount() == baseGeo + 1
			&& j->GetPainters()->getItemCount()  == basePnt + 1,
			"self-proving control: the same document, all-valid, applies BOTH chunks (geometry + painter)" );
		j->release();
	}

	//----------------------------------------------------------------------
	// [statelessness] DeriveToJob resets the chunk parsers' cross-chunk parse
	// state at its start (ClearChunkParserState, Cst.cpp:1380), so a prior derive
	// does not leak into the next.  The golden never exercises this -- it builds
	// a fresh Job per scene.  The redesign runs DeriveToJob REPEATEDLY in one
	// process (once per edit), so consecutive derives in the SAME process MUST be
	// stateless.  Recovered from CstDescriptorBindTest `[state-isolation]` +
	// CstDeriveDifferentialTest `[cross]` / NoLeak.
	//----------------------------------------------------------------------
	std::printf( "[statelessness] a prior derive does not leak parse state into the next\n" );

	// (a) painter-colour cache leak (the round-4 repro).  Scene A defines a
	// painter `bright` whose colour, used as both ref+tau, would violate energy
	// conservation (0.9 + 0.9 > 1.0) and inject an energy-auto-scaled painter.
	// Scene B references `bright` via ref+tau but NEVER defines it.  If A's
	// colour cache leaked into B, B's translucent_material energy check would see
	// `bright` and inject a `t_auto_ref` painter that a clean derive of B never
	// makes.
	{
		const std::string a = HDR + "uniformcolor_painter\n{\nname bright\ncolor 0.9 0.9 0.9\n}\n";
		const std::string b = HDR + "translucent_material\n{\nname t\nref bright\ntau bright\n}\n";
		// Fresh derive of B (no pollution) -- the reference state.
		const std::string fresh = DumpCst( b );
		// Pollute the parser state with A, then derive B in the SAME process.
		Job* pollute = new Job(); std::vector<std::string> pd; DeriveCst( a, *pollute, &pd );   // writes the painter-colour cache
		Job* cj = new Job(); std::vector<std::string> cd; DeriveCst( b, *cj, &cd );             // must NOT see `bright` leaked from A
		const std::string after = DumpJob( *cj );
		Check( after == fresh, "deriving B after A matches a fresh derive of B (no leaked painter-colour cache)" );
		if( after != fresh ) std::printf( "    fresh=[%s]\n    after=[%s]\n", fresh.c_str(), after.c_str() );
		Check( after.find( "t_auto_ref" ) == std::string::npos, "no spurious energy-auto-scaled painter (t_auto_ref) leaked from A into B" );
		pollute->release(); cj->release();
	}

	// (b) camera name-dedup leak.  Two UNNAMED cameras auto-name `default`; if
	// the dedup set leaked across derives, the second would collide and rename to
	// `default_1`.  Scene A has one unnamed camera; scene B has one unnamed
	// camera.  A clean, stateless derive of B names its camera `default` -- NOT
	// `default_1`.  DumpJob surfaces camera names in its `cameras:` section, so a
	// dedup leak is directly observable.
	{
		const std::string a = HDR + "pinhole_camera\n{\nlocation 1 1 1\nlookat 0 0 0\n}\n";
		const std::string b = HDR + "pinhole_camera\n{\nlocation 2 2 2\nlookat 0 0 0\n}\n";
		const std::string fresh = DumpCst( b );
		Job* pollute = new Job(); std::vector<std::string> pd; DeriveCst( a, *pollute, &pd );   // dedup set sees `default`
		Job* cj = new Job(); std::vector<std::string> cd; DeriveCst( b, *cj, &cd );             // must still name its camera `default`
		const std::string after = DumpJob( *cj );
		Check( after == fresh, "deriving unnamed-camera B after unnamed-camera A matches a fresh derive of B (no leaked camera name-dedup)" );
		if( after != fresh ) std::printf( "    fresh=[%s]\n    after=[%s]\n", fresh.c_str(), after.c_str() );
		Check( after.find( "  default_1" ) == std::string::npos, "camera not renamed default -> default_1 (dedup set did not leak A->B)" );
		Check( after.find( "  default" ) != std::string::npos, "the unnamed camera IS present as `default` after a prior derive" );
		pollute->release(); cj->release();
	}

	// (c) camera name-dedup within a SINGLE derive still dedups (the reset clears
	// state BETWEEN derives, it must not disable in-scene dedup).  Two unnamed
	// cameras in ONE scene -> default + default_1.  This proves the reset targets
	// cross-derive leakage, not the legitimate same-document dedup -- so the
	// [statelessness] guard is not vacuously satisfied by disabling dedup entirely.
	{
		const std::string two = HDR +
			"pinhole_camera\n{\nlocation 1 1 1\nlookat 0 0 0\n}\n"
			"pinhole_camera\n{\nlocation 2 2 2\nlookat 0 0 0\n}\n";
		const std::string dump = DumpCst( two );
		Check( dump.find( "  default" ) != std::string::npos && dump.find( "  default_1" ) != std::string::npos,
			"in-scene dedup intact: two unnamed cameras in ONE derive -> default + default_1 (reset is cross-derive only)" );
	}

	//----------------------------------------------------------------------
	// [apply-continuation] bug-fix wave 2026-08-28: a PASS-2 (apply-time,
	// Finalize) failure used to `break` DeriveToJob's apply loop, silently
	// dropping every LATER chunk with no diagnostic of its own -- one bad
	// chunk could make an unrelated sibling three lines down look like it
	// had vanished from the scene.  DeriveToJob now keeps going: every
	// pending chunk still gets its own attempt and (on failure) its own
	// named diagnostic, and the overall derive still fails whenever
	// anything failed (every real caller gates on `diags.empty()`).
	//----------------------------------------------------------------------
	std::printf( "[apply-continuation] a PASS-2 apply failure does not hide later chunks\n" );

	// (a) TWO independent apply-time failures (unresolved painter reference --
	// PASS-1 cannot see this; the param is a syntactically-valid string, just
	// not the name of anything) bracket a perfectly valid THIRD chunk.  Before
	// the fix this scene reported exactly ONE diagnostic (`bad_a`'s) and
	// `should_apply` was never even attempted.  After the fix: both failures
	// are each individually diagnosed, `should_apply` DID apply, and the
	// derive still fails overall.
	{
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR +
			"lambertian_material\n{\nname bad_a\nreflectance does_not_exist_a\n}\n"
			"uniformcolor_painter\n{\nname should_apply\ncolor 0.5 0.2 0.9\n}\n"
			"lambertian_material\n{\nname bad_b\nreflectance does_not_exist_b\n}\n",
			*j, &diags );
		Check( n == 1, "exactly the one valid chunk (the painter) applied" );
		Check( !diags.empty(), "the overall derive still reports failure" );
		// Each failing chunk's own diagnostic names its KEYWORD, not its
		// instance name (`ResolveOrDiagnoseScalar`'s name-carrying message
		// goes to the log, not the `diags` vector) -- so the proof that
		// BOTH failures were reached, not just the first, is that a
		// `lambertian_material` diagnostic appears TWICE.  Matches on the
		// KEYWORD prefix only, not the current "apply failed" wording, so a
		// future improvement that gives this chunk a more specific message
		// (via g_cstFinalizeDiagSink) does not make this count silently
		// drop to zero and fail claiming continuation broke.
		int perChunkFailures = 0;
		for( const std::string& d : diags )
			if( d.rfind( "lambertian_material: ", 0 ) == 0 ) ++perChunkFailures;
		Check( perChunkFailures == 2,
			"BOTH failing chunks (bad_a AND bad_b) are individually diagnosed -- "
			"bad_b was reached at all, proving the loop did not stop at bad_a" );
		Check( j->GetPainters() && j->GetPainters()->GetItem( "should_apply" ) != 0,
			"the chunk AFTER the first failure applied anyway (continuation, not silent drop)" );
		// The summary ("N of M chunk(s) failed...") is a LOG-ONLY line
		// (GlobalLog, not `diags`) precisely so a structured consumer of
		// `diags` (e.g. AgentSession::ValidateText, which maps every entry
		// to a localized AgentDiagnostic) never sees an aggregate entry
		// with no chunk to name and no offset to localize -- so `diags`
		// here must hold EXACTLY the two per-chunk failures, nothing more.
		Check( diags.size() == 2, "diags holds exactly the two per-chunk failures -- no extra aggregate entry polluting a structured consumer" );
		j->release();
	}

	// (b) SELF-PROVING control: the same three-chunk shape but with BOTH
	// references resolved -- all three chunks must apply and diags must be
	// empty, so (a) is not vacuously passing because nothing here can ever
	// derive cleanly.
	{
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR +
			"uniformcolor_painter\n{\nname refl_a\ncolor 0.1 0.1 0.1\n}\n"
			"lambertian_material\n{\nname ok_a\nreflectance refl_a\n}\n"
			"uniformcolor_painter\n{\nname should_apply2\ncolor 0.5 0.2 0.9\n}\n"
			"uniformcolor_painter\n{\nname refl_b\ncolor 0.2 0.2 0.2\n}\n"
			"lambertian_material\n{\nname ok_b\nreflectance refl_b\n}\n",
			*j, &diags );
		Check( n == 5 && diags.empty(), "self-proving control: the same shape, all-valid, applies every chunk with no diagnostics" );
		j->release();
	}

	//----------------------------------------------------------------------
	// [scalar-pipe-default] bug-fix wave 2026-08-28: four Scalar-pipe
	// parameters (polished_material::tau, dielectric_material::tau,
	// translucent_material::ext, generic_human_tissue_material::g) used to
	// default straight to the `none` painter name, which resolves ONLY in
	// the colour-painter manager -- so a BARE chunk (the parameter simply
	// omitted, the common case for an author who has not yet decided a
	// value) hard-failed to apply at all, with a diagnostic that reads like
	// a reference problem rather than a missing-default one.  Each now
	// defaults to the numeric literal `0.0`, which reproduces the pre-
	// ISCALARPAINTER-refactor behaviour bit-for-bit (the historical `none`
	// IPainter default WAS RISEPel(0,0,0), i.e. literal zero on every
	// channel) -- see docs/ISCALARPAINTER_REFACTOR.md and the comments at
	// each Finalize site in ChunkParserRegistry.cpp.
	//----------------------------------------------------------------------
	std::printf( "[scalar-pipe-default] a bare chunk with tau/ext/g omitted parses and applies\n" );
	{
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR +
			"uniformcolor_painter\n{\nname pm_refl\ncolor 0.6 0.6 0.6\n}\n"
			"polished_material\n{\nname pm_bare\nreflectance pm_refl\n}\n",
			*j, &diags );
		Check( n == 2 && diags.empty(), "bare polished_material (no tau) derives cleanly" );
		Check( j->GetMaterials() && j->GetMaterials()->GetItem( "pm_bare" ) != 0, "...and the material is actually registered" );
		j->release();
	}
	{
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst( HDR + "dielectric_material\n{\nname dm_bare\n}\n", *j, &diags );
		Check( n == 1 && diags.empty(), "bare dielectric_material (no tau) derives cleanly" );
		Check( j->GetMaterials() && j->GetMaterials()->GetItem( "dm_bare" ) != 0, "...and the material is actually registered" );
		j->release();
	}
	{
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst( HDR + "translucent_material\n{\nname tm_bare\n}\n", *j, &diags );
		Check( n == 1 && diags.empty(), "bare translucent_material (no ext) derives cleanly" );
		Check( j->GetMaterials() && j->GetMaterials()->GetItem( "tm_bare" ) != 0, "...and the material is actually registered" );
		j->release();
	}
	{
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst( HDR + "generic_human_tissue_material\n{\nname ght_bare\n}\n", *j, &diags );
		Check( n == 1 && diags.empty(), "bare generic_human_tissue_material (no g) derives cleanly" );
		Check( j->GetMaterials() && j->GetMaterials()->GetItem( "ght_bare" ) != 0, "...and the material is actually registered" );
		j->release();
	}

	//----------------------------------------------------------------------
	// [expression-diag-sink] bug-fix wave 2026-08-30: BuildExpressionProgramFromChunkFields
	// (ExpressionPainter.h) already produced a SPECIFIC compiler diagnostic
	// (e.g. "expression_painter `name`: def `wear`: unknown function
	// `saturate`") on a bad `def`/`expr` body, but only via GlobalLog() --
	// it never populated g_cstFinalizeDiagSink, so DeriveToJob's apply loop
	// (Cst.cpp) fell through to the GENERIC "<keyword>: apply failed (e.g.
	// unresolved reference); see log" diagnostic for EVERY expression
	// compile failure, indistinguishable across unknown-function /
	// unknown-variable / bad-occlusion-radius. Fixed by threading the
	// specific text through an optional `outError` out-param at all THREE
	// call sites (Job::AddExpressionPainter for expression_painter,
	// ChunkParserRegistry.cpp's scalar_painter{expression} Finalize, and
	// its expression_function2d Finalize). This block proves each of the
	// three failure classes reaches `diags` with the SPECIFIC compiler
	// text, not the generic fallback, for all three chunk kinds that share
	// the builder.
	//----------------------------------------------------------------------
	std::printf( "[expression-diag-sink] a bad expression body's SPECIFIC compiler diagnostic reaches diags, not the generic apply-failed fallback\n" );
	{
		// Asserts `diags` holds exactly one entry, that it does NOT contain
		// the generic apply-failed fallback text, and that it DOES contain
		// `needle` (the specific compiler text this fix threads through).
		auto CheckSpecificDiag = [&]( const std::string& scene, const char* needle, const char* what ) {
			Job* j = new Job(); std::vector<std::string> diags;
			const int n = DeriveCst( HDR + scene, *j, &diags );
			bool ok = ( n == 0 ) && diags.size() == 1
				&& diags[0].find( "apply failed" ) == std::string::npos
				&& diags[0].find( needle ) != std::string::npos;
			Check( ok, what );
			if( !ok ) std::printf( "    diag=[%s]\n", diags.empty() ? "<none>" : diags[0].c_str() );
			j->release();
		};

		// expression_painter: unknown function / unknown variable / bad occlusion radius.
		CheckSpecificDiag(
			"expression_painter\n{\nname bad_unknownfn_pnt\ndef wear saturate(u,0.0,1.0)\nexpr wear\n}\n",
			"unknown function `saturate`", "expression_painter: unknown function reaches diags with specific text" );
		CheckSpecificDiag(
			"expression_painter\n{\nname bad_unknownvar_pnt\ndef wear nonexistent_var_xyz\nexpr wear\n}\n",
			"unknown variable `nonexistent_var_xyz`", "expression_painter: unknown variable reaches diags with specific text" );
		CheckSpecificDiag(
			"expression_painter\n{\nname bad_occl_pnt\ndef wear occlusion(0)\nexpr wear\n}\n",
			"occlusion() radius must be > 0", "expression_painter: bad occlusion(0) radius reaches diags with specific text" );

		// scalar_painter { expression ... }: same three, same shared builder.
		CheckSpecificDiag(
			"scalar_painter\n{\nname bad_unknownfn_sp\ndef wear saturate(u,0.0,1.0)\nexpression wear\n}\n",
			"unknown function `saturate`", "scalar_painter{expression}: unknown function reaches diags with specific text" );
		CheckSpecificDiag(
			"scalar_painter\n{\nname bad_unknownvar_sp\ndef wear nonexistent_var_xyz\nexpression wear\n}\n",
			"unknown variable `nonexistent_var_xyz`", "scalar_painter{expression}: unknown variable reaches diags with specific text" );
		CheckSpecificDiag(
			"scalar_painter\n{\nname bad_occl_sp\ndef wear occlusion(0)\nexpression wear\n}\n",
			"occlusion() radius must be > 0", "scalar_painter{expression}: bad occlusion(0) radius reaches diags with specific text" );

		// expression_function2d: unknown function / unknown variable are the
		// same diagnostics as the two 3D-context surfaces above (the shared
		// builder doesn't distinguish). occlusion() is DIFFERENT here by
		// design -- expression_function2d is a frozen UV-only surface (see
		// ExpressionEval.h's EnableContextVars doc comment) and rejects
		// occlusion()/thickness() BEFORE the radius is even inspected, with
		// its own dedicated "needs the 3D surface context" diagnostic
		// rather than "radius must be > 0" -- still a SPECIFIC compiler
		// text, not the generic apply-failed fallback, which is what this
		// block is proving.
		CheckSpecificDiag(
			"expression_function2d\n{\nname bad_unknownfn_fn2d\ndef wear saturate(u,0.0,1.0)\nexpr wear\n}\n",
			"unknown function `saturate`", "expression_function2d: unknown function reaches diags with specific text" );
		CheckSpecificDiag(
			"expression_function2d\n{\nname bad_unknownvar_fn2d\ndef wear nonexistent_var_xyz\nexpr wear\n}\n",
			"unknown variable `nonexistent_var_xyz`", "expression_function2d: unknown variable reaches diags with specific text" );
		CheckSpecificDiag(
			"expression_function2d\n{\nname bad_occl_fn2d\ndef wear occlusion(0)\nexpr wear\n}\n",
			"needs the 3D surface context", "expression_function2d: occlusion() (UV-only surface) reaches diags with specific text" );

		// Self-proving control: the SAME expression_painter shape with a
		// valid def/expr derives cleanly, so the checks above are not
		// vacuously passing because every expression chunk fails to parse.
		{
			Job* j = new Job(); std::vector<std::string> diags;
			const int n = DeriveCst(
				HDR + "expression_painter\n{\nname good_pnt\ndef wear clamp(u,0.0,1.0)\nexpr wear\n}\n",
				*j, &diags );
			Check( n == 1 && diags.empty(), "self-proving control: a valid expression_painter derives cleanly" );
			j->release();
		}
	}

	//----------------------------------------------------------------------
	// [chunk-brace-formatting] task_7f42984d: a chunk written with its `{` (and/or
	// `}`) sharing a line with the keyword or a parameter -- e.g.
	// `standard_object { name x geometry g material m }` all on one line -- used
	// to be SILENTLY ACCEPTED and silently WRONG: ParseChunk's per-param
	// same-line value-collection loop (Cst.cpp) has no newline to stop at, so it
	// swallows every token after the first param's name as MORE pvalue tokens of
	// THAT param. The chunk keeps its keyword but loses every param after the
	// first -- a `standard_object` derived this way has no `geometry`/`material`
	// at all, and Finalize used to emit an object with neither, silently, with
	// zero diagnostics (the reported bug: a showcase scene's wall objects
	// vanished with no error). ChunkBraceViolations (Cst.cpp, ResolveChunkParams)
	// now hard-rejects BOTH malformed forms at PASS-1, before any param is ever
	// read off such a chunk, with a diagnostic naming the exact source line and
	// quoting the documented rule text verbatim ("chunk braces must be on their
	// own lines" -- CLAUDE.md / docs/SCENE_CONVENTIONS.md / Parsers/README.md).
	//
	// RED-PROVEN: with ChunkBraceViolations' body replaced by
	// `openSameLine = closeSameLine = false;` (i.e. the check disabled), every
	// `Check` in this block that expects a brace-formatting diagnostic FAILS --
	// the [open-brace-glued] and [close-brace-trailing] cases instead derive
	// "successfully" with `wall`'s object missing its geometry/material params
	// exactly as the original report described, proving this block is not
	// tautological.  Restoring ChunkBraceViolations makes the whole file pass
	// again.
	//----------------------------------------------------------------------
	std::printf( "[chunk-brace-formatting] a brace not on its own line is a hard PASS-1 error naming the line + rule\n" );
	{
		// (a) THE REPORTED BUG'S EXACT SHAPE: the whole chunk on one line. Both the
		// opening `{` and the closing `}` share a line with other content, so BOTH
		// sub-checks fire; either is sufficient to refuse the whole derive. HDR is
		// one line ("RISE ASCII SCENE 7\n"), so the chunk -- and every brace in it
		// -- starts on line 2.
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR + "standard_object { name wall geometry plane_g material wall_m }\n",
			*j, &diags );
		Check( n == 0, "single-line chunk (open+close both glued): refused (n == 0)" );
		bool sawRuleOnLine2 = false;
		for( const std::string& d : diags )
			if( d.find( "chunk braces must be on their own lines" ) != std::string::npos && d.find( "line 2" ) != std::string::npos )
				sawRuleOnLine2 = true;
		Check( sawRuleOnLine2, "single-line chunk: a diagnostic quotes the rule text AND names line 2" );
		Check( j->GetObjects() == nullptr || j->GetObjects()->GetItem( "wall" ) == 0,
			"single-line chunk: `wall` was NOT silently created with missing geometry/material" );
		j->release();
	}
	{
		// (b) [open-brace-glued] `keyword {` sharing the keyword's line, but the
		// body (and the closing `}`) correctly on their own lines afterward --
		// the "with or without the `}`" case from the task: this form does NOT
		// lose any param (every param still gets its own line), but it still
		// violates the documented convention and must still hard-error, not
		// silently accept a second brace syntax. Chunk starts line 2; `{` is on
		// line 2 too (glued).
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR + "standard_object {\nname wall2\ngeometry plane_g\nmaterial wall_m\n}\n",
			*j, &diags );
		Check( n == 0, "open-brace-glued chunk (well-formed body otherwise): refused (n == 0)" );
		bool sawRuleOnLine2 = false;
		for( const std::string& d : diags )
			if( d.find( "chunk braces must be on their own lines" ) != std::string::npos && d.find( "line 2" ) != std::string::npos )
				sawRuleOnLine2 = true;
		Check( sawRuleOnLine2, "open-brace-glued chunk: a diagnostic quotes the rule text AND names line 2 (the `{`'s line)" );
		j->release();
	}
	{
		// (c) [close-brace-trailing] the sibling case named in the task: `{` alone
		// on its own line (well-formed opening), but the closing `}` trails the
		// LAST parameter's line instead of getting its own. This does NOT lose
		// data (Tokenize splits `}` as its own token even glued to `wall_m`, so
		// ParseChunk never swallows it as a pvalue) but it is still the same
		// documented-convention violation and must still hard-error for
		// consistency -- accepting it would let scenes drift onto a second,
		// undocumented brace syntax. Lines: kw=2, `{`=3, name=4, geometry=5,
		// `material wall_m }`=6 (the `}` shares line 6).
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR + "standard_object\n{\nname wall3\ngeometry plane_g\nmaterial wall_m }\n",
			*j, &diags );
		Check( n == 0, "close-brace-trailing chunk (well-formed opening otherwise): refused (n == 0)" );
		bool sawRuleOnLine6 = false;
		for( const std::string& d : diags )
			if( d.find( "chunk braces must be on their own lines" ) != std::string::npos && d.find( "line 6" ) != std::string::npos )
				sawRuleOnLine6 = true;
		Check( sawRuleOnLine6, "close-brace-trailing chunk: a diagnostic quotes the rule text AND names line 6 (the `}`'s line)" );
		j->release();
	}
	{
		// (d) refuse-all boundary applies here too, exactly as for every other
		// PASS-1 violation ([refuse-all] above): a VALID sibling chunk sharing the
		// document with a single-line chunk is NOT applied either -- the existing
		// documented policy ("if ANY chunk fails validation, apply NOTHING") is
		// unchanged by this fix, just extended to cover one more violation kind.
		int baseGeo;
		{ Job* b = new Job(); baseGeo = b->GetGeometries()->getItemCount(); b->release(); }
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR +
			"sphere_geometry\n{\nname plane_g\nradius 1\n}\n"
			"standard_object { name wall geometry plane_g material wall_m }\n",
			*j, &diags );
		Check( n == 0 && !diags.empty()
			&& j->GetGeometries()->getItemCount() == baseGeo,
			"refuse-all: a single-line chunk refuses the WHOLE document -- the valid sibling geometry is NOT applied" );
		j->release();
	}
	{
		// (e) SELF-PROVING control: the identical two-chunk document, with the
		// `standard_object` reformatted to the canonical multi-line form (braces
		// each on their own line, one param per line) -- both chunks MUST apply,
		// so (a)-(d) are not vacuously passing because this shape can never
		// derive cleanly for some unrelated reason (e.g. a bad geometry/material
		// reference).
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR +
			"sphere_geometry\n{\nname plane_g\nradius 1\n}\n"
			"lambertian_material\n{\nname wall_m\nreflectance none\n}\n"
			"standard_object\n{\nname wall\ngeometry plane_g\nmaterial wall_m\n}\n",
			*j, &diags );
		Check( n == 3 && diags.empty(), "self-proving control: the same chunks, canonically formatted, derive cleanly (all 3 apply)" );
		Check( j->GetObjects() && j->GetObjects()->GetItem( "wall" ) != 0, "...and `wall` the object actually exists" );
		j->release();
	}
	{
		// (f) [open-brace-content] REVIEW_CHIP1 P1 follow-up: `{` correctly on
		// its OWN line (kw and `{` do NOT share a line -- the ORIGINAL
		// ChunkBraceViolations already accepted this much) but content follows
		// `{` on `{`'s own line instead of the body starting on the line after --
		// `kw\n{ name x geometry g material m\n}`. Before the follow-up fix this
		// shape reported ZERO violations (kw/`{` differ in line; `}` is alone on
		// its own line) while ParseChunk's same-line value loop still swallowed
		// `geometry`/`material` into `name`'s value -- the exact "vanished wall
		// objects, zero diagnostics" defect survived under this one disguise.
		// Lines: kw=2, `{ name wall geometry plane_g material wall_m`=3, `}`=4.
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR + "standard_object\n{ name wall geometry plane_g material wall_m\n}\n",
			*j, &diags );
		Check( n == 0, "open-brace-content chunk (content glued to `{`'s own line): refused (n == 0)" );
		bool sawRuleOnLine3 = false;
		for( const std::string& d : diags )
			if( d.find( "chunk braces must be on their own lines" ) != std::string::npos && d.find( "line 3" ) != std::string::npos )
				sawRuleOnLine3 = true;
		Check( sawRuleOnLine3, "open-brace-content chunk: a diagnostic quotes the rule text AND names line 3 (the `{`'s line)" );
		Check( j->GetObjects() == nullptr || j->GetObjects()->GetItem( "wall" ) == 0,
			"open-brace-content chunk: `wall` was NOT silently created with missing geometry/material" );
		j->release();
	}
	{
		// (g) [close-brace-content] the DOCUMENT-level mirror of (f): `}`
		// correctly closes its own chunk's body with nothing preceding it on its
		// line, but the NEXT top-level chunk's keyword is glued directly onto
		// that same line with no separating newline --
		// `sphere_geometry\n{\n...\n}lambertian_material\n{\n...\n}`. This isn't a
		// silent-data-loss shape the way (f) is (ParseToCst's top-level loop
		// still finds the next chunk correctly regardless of the missing
		// newline), but it's the same documented "each of `{` and `}` must be on
		// its own line" violation, so it must still hard-refuse for consistency
		// -- accepting it would let scenes drift onto an undocumented second
		// brace-adjacency convention. The second chunk is a self-contained
		// `lambertian_material` (no reference to resolve) so the ONLY diagnostic
		// in play is the brace one. Lines: sphere_geometry=2, `{`=3,
		// `name plane_g`=4, `radius 1`=5, `}lambertian_material`=6 (the `}`
		// shares line 6 with the next chunk's keyword).
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst(
			HDR + "sphere_geometry\n{\nname plane_g\nradius 1\n}lambertian_material\n{\nname wall_m\nreflectance none\n}\n",
			*j, &diags );
		Check( n == 0, "close-brace-content chunk (next keyword glued to `}`'s line): refused (n == 0)" );
		bool sawRuleOnLine6 = false;
		for( const std::string& d : diags )
			if( d.find( "chunk braces must be on their own lines" ) != std::string::npos && d.find( "line 6" ) != std::string::npos )
				sawRuleOnLine6 = true;
		Check( sawRuleOnLine6, "close-brace-content chunk: a diagnostic quotes the rule text AND names line 6 (the `}`'s line)" );
		j->release();
	}
	{
		// (h) [empty-one-line-chunk] POLICY DECISION: an empty chunk whose `{`
		// and `}` both sit on ONE line together -- `kw\n{ }\n` -- is a violation
		// too. Neither brace is "on its own line" when they share a line with
		// EACH OTHER, even though no param is at risk of being swallowed (there
		// is none). Accepting this shape would carve out a silent exception to
		// "each of `{` and `}` must be on its own line" for the empty case only,
		// which the documented rule (docs/SCENE_CONVENTIONS.md #0,
		// src/Library/Parsers/README.md) does not carve out -- so both braces
		// fire (openSameLine via forward-of-`{`, closeSameLine via
		// backward-of-`}`), both naming the shared line. Lines:
		// sphere_geometry=2, `{ }`=3.
		Job* j = new Job(); std::vector<std::string> diags;
		const int n = DeriveCst( HDR + "sphere_geometry\n{ }\n", *j, &diags );
		Check( n == 0, "empty one-line chunk `{ }`: refused (n == 0)" );
		bool sawRuleOnLine3 = false;
		for( const std::string& d : diags )
			if( d.find( "chunk braces must be on their own lines" ) != std::string::npos && d.find( "line 3" ) != std::string::npos )
				sawRuleOnLine3 = true;
		Check( sawRuleOnLine3, "empty one-line chunk `{ }`: a diagnostic quotes the rule text AND names line 3 (the shared line)" );
		j->release();
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstDeriveContractsTest

// ============================================================================
//  Sub-suite: CstDeriveGoldenTest (from CstDeriveGoldenTest.cpp)
// ============================================================================
namespace Suite_CstDeriveGoldenTest {
//////////////////////////////////////////////////////////////////////
//
//  CstDeriveGoldenTest.cpp - the CST-ONLY drift-catching safety net for the
//  Model-B P5 CST cutover (Slice 6c-1).
//
//  WHY THIS EXISTS
//  ---------------
//  Today CstCorpusEquivalenceTest is the ORACLE that proves CST-derive matches
//  the LEGACY parser: for every corpus scene it asserts
//      DumpJob(legacy-parse) == DumpJob(CST-derive).
//  Slice 6c DELETES the legacy parser, so that cross-check disappears.  BEFORE
//  legacy is deleted, this test captures the CURRENT CST-derived state of the
//  corpus as a committed GOLDEN reference (tests/data/cst_derive_golden.txt) and
//  provides a CST-ONLY regression that detects future CST-derive drift WITHOUT
//  needing the legacy parser.  Because the equivalence oracle currently passes,
//  today's CST-derive == legacy -- so today's CST-derive IS the validated golden.
//
//  The two tests are complementary and BOTH run now:
//    - CstCorpusEquivalenceTest : legacy-vs-CST  (validates the golden == legacy)
//    - CstDeriveGoldenTest       : CST-vs-golden  (catches CST-derive drift)
//  6c deletes the former; this one survives as the safety net.
//
//  GOLDEN FORMAT (tests/data/cst_derive_golden.txt)
//  ------------------------------------------------
//  One line per covered scene, sorted by repo-relative path:
//      <repo-relative-path>  <sha256-of-canonical-DumpJob>  <dump-bytes>  <dump-lines>
//  The digest is the primary drift signal; the byte/line counts are diagnostic
//  breadcrumbs (a size change localizes WHAT drifted before you re-derive).  The
//  CST-derive pipeline is IDENTICAL to the equivalence oracle's CST side:
//      Migrate(text) -> ParseToCst -> DeriveToJob -> DumpJob
//  so the captured golden is exactly the legacy-validated CST state.
//
//  COVERAGE
//  --------
//  Only TRACKED, non-Internal (scenes/Internal is gitignored) *.RISEscene files
//  that CST-derive CLEANLY are captured.  A scene is SKIPPED when:
//    (a) its derive produces the empty-job dump (a negative test the CST rejects,
//        or a scene that derives to nothing), OR
//    (b) its derive emits ANY diagnostic (a chunk failed to apply -- typically a
//        media-missing mesh/texture, e.g. pr.RISEscene's missing chair.rawmesh), OR
//    (c) its TEXT references an ABSOLUTE filesystem path or a GITIGNORED asset
//        folder (SceneIsMachineSpecific below) -- e.g. the sponza_new* scenes
//        read models/gltf/, which each machine copies from a shared store.
//        (c) exists because (b) alone is machine-DEPENDENT for such scenes: on
//        a machine that has the asset they derive cleanly and would either bake
//        that machine's state into a golden generated there or report as
//        spurious UNCOVERED against a golden generated elsewhere.  The classifier skips them symmetrically
//        on every machine, in generate AND in verify's coverage sweep.
//  Case (b) matters for TRUST + PORTABILITY: legacy hard-fails those same scenes
//  (no legacy dump was ever produced -> the CST derive was NEVER validated by the
//  oracle), and a partial media-dependent derive would bake a machine-specific
//  state into the golden.  So the golden covers exactly the scenes that derive
//  cleanly AND were legacy-validated -- mirroring the oracle's legacy-fail skip.
//  The generator reports covered vs skipped (empty / diag / machine-specific)
//  with reasons.
//
//  CROSS-PLATFORM DIGESTS (2026-08-18): DumpJob prints numerics at %.9g, not
//  lossless %.17g, precisely so ONE committed golden verifies on macOS
//  (-ffast-math), Windows, and Linux (strict IEEE) alike -- see the comment on
//  DumpJob in CstRenderEquivalence.h for the noise-floor analysis and the
//  residual rounding-boundary caveat.
//
//  REGENERATE (after an INTENTIONAL derive change -- reviewer must eyeball the diff)
//  --------------------------------------------------------------------------------
//      export RISE_MEDIA_PATH="$(pwd)/"                 # media root = repo root
//      make -C build/make/rise ../../../bin/tests/CstDeriveGoldenTest
//      ./bin/tests/CstDeriveGoldenTest --generate        # rewrites tests/data/cst_derive_golden.txt
//      git diff tests/data/cst_derive_golden.txt         # REVIEW every changed digest before commit
//  Run from the REPO ROOT (cwd) so repo-root-relative includes/media resolve.
//
//  VERIFY (the CST-only regression, the default mode)
//  --------------------------------------------------
//      export RISE_MEDIA_PATH="$(pwd)/"
//      ./bin/tests/CstDeriveGoldenTest                   # re-derives each golden scene, asserts digest ==
//  A mismatch fails naming the SCENE PATH so a future CST-derive regression is
//  caught + localized.  VERIFY ALSO asserts COVERAGE COMPLETENESS against the live
//  tracked corpus (mirroring what the legacy oracle did by enumerating the corpus):
//    - UNCOVERED: a corpus scene that CST-derives CLEANLY but is missing from the
//      golden fails (a new mis-deriving scene can't slip in silently).  The known
//      legacy-fails (media-missing / negative / non-native) derive empty or emit a
//      diagnostic, so they auto-skip -- no hardcoded skip list.
//    - STALE: a manifest entry for a scene no longer in the corpus fails (the
//      manifest can't rot).
//  So adding / removing a scene, or a scene's derive-status flipping, all force a
//  golden regenerate.
//
//  SUITE BEHAVIOUR (run_all_tests.sh runs this bare, with NO RISE_MEDIA_PATH)
//  -------------------------------------------------------------------------
//  Like CstCorpusEquivalenceTest, this is a MANUAL / opt-in gate: loading the
//  corpus needs the media root.  Run BARE (no args, no RISE_MEDIA_PATH) it SKIPS
//  with a clear message and returns success -- it does NOT hard-fail the plain
//  suite.  It ACTUALLY runs + verifies when the media root is present (either
//  RISE_MEDIA_PATH is set, or a probe derive of the first golden scene produces a
//  non-empty job).  See the run_all_tests.sh report for the skip/verify split.
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

//////////////////////////////////////////////////////////////////////
// Self-contained SHA-256 (test-only; avoids a src/Library dependency + a
// 5-build-project edit).  Standard FIPS-180-4 implementation over a byte string.
//////////////////////////////////////////////////////////////////////
namespace {

struct Sha256 {
	uint32_t h[8];
	uint64_t totalLen;
	uint8_t  buf[64];
	size_t   bufLen;

	static uint32_t Rotr( uint32_t x, uint32_t n ) { return ( x >> n ) | ( x << ( 32 - n ) ); }

	Sha256() { Reset(); }
	void Reset() {
		h[0]=0x6a09e667u; h[1]=0xbb67ae85u; h[2]=0x3c6ef372u; h[3]=0xa54ff53au;
		h[4]=0x510e527fu; h[5]=0x9b05688cu; h[6]=0x1f83d9abu; h[7]=0x5be0cd19u;
		totalLen = 0; bufLen = 0;
	}

	void Block( const uint8_t* p ) {
		static const uint32_t k[64] = {
			0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
			0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
			0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
			0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
			0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
			0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
			0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
			0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u };
		uint32_t w[64];
		for( int i = 0; i < 16; ++i )
			w[i] = ( (uint32_t)p[i*4] << 24 ) | ( (uint32_t)p[i*4+1] << 16 ) | ( (uint32_t)p[i*4+2] << 8 ) | (uint32_t)p[i*4+3];
		for( int i = 16; i < 64; ++i ) {
			uint32_t s0 = Rotr(w[i-15],7) ^ Rotr(w[i-15],18) ^ ( w[i-15] >> 3 );
			uint32_t s1 = Rotr(w[i-2],17) ^ Rotr(w[i-2],19)  ^ ( w[i-2] >> 10 );
			w[i] = w[i-16] + s0 + w[i-7] + s1;
		}
		uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
		for( int i = 0; i < 64; ++i ) {
			uint32_t S1 = Rotr(e,6) ^ Rotr(e,11) ^ Rotr(e,25);
			uint32_t ch = ( e & f ) ^ ( ~e & g );
			uint32_t t1 = hh + S1 + ch + k[i] + w[i];
			uint32_t S0 = Rotr(a,2) ^ Rotr(a,13) ^ Rotr(a,22);
			uint32_t maj = ( a & b ) ^ ( a & c ) ^ ( b & c );
			uint32_t t2 = S0 + maj;
			hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
		}
		h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
	}

	void Update( const void* data, size_t len ) {
		const uint8_t* p = (const uint8_t*)data;
		totalLen += len;
		while( len ) {
			size_t take = 64 - bufLen; if( take > len ) take = len;
			std::memcpy( buf + bufLen, p, take );
			bufLen += take; p += take; len -= take;
			if( bufLen == 64 ) { Block( buf ); bufLen = 0; }
		}
	}

	std::string HexDigest() {
		uint64_t bitLen = totalLen * 8;
		uint8_t pad = 0x80; Update( &pad, 1 );
		uint8_t zero = 0x00;
		while( bufLen != 56 ) Update( &zero, 1 );
		uint8_t lenBytes[8];
		for( int i = 0; i < 8; ++i ) lenBytes[i] = (uint8_t)( bitLen >> ( 56 - i*8 ) );
		Update( lenBytes, 8 );
		char out[65];
		for( int i = 0; i < 8; ++i )
			std::snprintf( out + i*8, 9, "%08x", h[i] );
		return std::string( out, 64 );
	}
};

std::string Sha256Hex( const std::string& s ) {
	Sha256 sh; sh.Update( s.data(), s.size() ); return sh.HexDigest();
}

char* GetWorkingDirectory( char* path, size_t size )
{
#if defined( _WIN32 )
	return _getcwd( path, static_cast<int>( size ) );
#else
	return getcwd( path, size );
#endif
}

int SetEnvironmentIfUnset( const char* name, const char* value )
{
	if( std::getenv( name ) ) {
		return 0;
	}
#if defined( _WIN32 )
	return _putenv_s( name, value );
#else
	return setenv( name, value, 0 );
#endif
}

FILE* OpenReadPipe( const char* command )
{
#if defined( _WIN32 )
	return _popen( command, "r" );
#else
	return popen( command, "r" );
#endif
}

int ClosePipe( FILE* pipe )
{
#if defined( _WIN32 )
	return _pclose( pipe );
#else
	return pclose( pipe );
#endif
}

//////////////////////////////////////////////////////////////////////
// Corpus enumeration -- TRACKED, non-Internal (scenes/Internal is gitignored)
// *.RISEscene, sorted by path.  Uses `git ls-files` so the golden covers exactly
// the committed corpus (the equivalence oracle's raw `find` would also pick up
// the gitignored Internal scenes + any untracked scratch scene).
//
// FIX 2 (deterministic order): the paths are sorted IN-PROCESS with std::sort
// (byte / std::string ordering), NOT by a shell `sort` inside popen -- a shell
// `sort` is LC_COLLATE-dependent, so a differently-collated machine reorders the
// generated manifest lines (a spurious git diff that reads like drift; digests
// are unaffected).  std::string's operator< is a locale-independent byte compare,
// which matches `LC_ALL=C sort` -- the order the committed golden was written in.
//////////////////////////////////////////////////////////////////////
std::vector<std::string> EnumerateCorpus() {
	std::vector<std::string> paths;
	FILE* pp = OpenReadPipe( "git ls-files \"scenes/*.RISEscene\"" );
	if( !pp ) return paths;
	char line[8192];
	while( std::fgets( line, sizeof(line), pp ) ) {
		std::string s( line );
		while( !s.empty() && ( s.back()=='\n' || s.back()=='\r' ) ) s.pop_back();
		if( !s.empty() && s.rfind( "scenes/Internal/", 0 ) != 0 ) paths.push_back( s );
	}
	ClosePipe( pp );
	std::sort( paths.begin(), paths.end() );   // locale-independent byte order (== LC_ALL=C)
	return paths;
}

// A scene whose text references an ABSOLUTE filesystem path, or an asset folder
// this repository gitignores, is machine-specific BY CONSTRUCTION: whether it
// derives depends on which machine runs the test (the sponza_new* scenes read
// models/gltf/, copied per machine from the shared store in
// docs/LARGE_ASSETS.md -- they emit a media-missing diagnostic without it but
// derive CLEANLY on a machine that has it, showing up there as 4 UNCOVERED).
// Such a derive can never be portably captured in the golden, so both the
// generator and the verify coverage sweep skip it -- classified by the PROPERTY (such a path in the
// scene source), not by scene name, preserving the no-hardcoded-skip-list rule.
// Matches a drive-letter absolute ("C:/", "C:\") or a POSIX user-area absolute
// ("/Users/", "/home/", "/Volumes/") or a gitignored asset folder (keep
// kIgnoredAssets equal to the /models entries in .gitignore) at a token
// boundary.  A false positive
// (say, a comment quoting such a path) merely excludes that scene from golden
// coverage on every machine symmetrically -- visible in the --generate diff.
bool SceneIsMachineSpecific( const std::string& scenePath ) {
	const std::string text = ReadFile( scenePath );
	for( size_t i = 0; i + 2 < text.size(); ++i ) {
		const bool atBoundary = ( i == 0 ) || std::isspace( (unsigned char)text[i-1] );
		if( !atBoundary ) continue;
		if( std::isalpha( (unsigned char)text[i] ) && text[i+1] == ':'
		    && ( text[i+2] == '/' || text[i+2] == '\\' ) )
			return true;
		if( text[i] == '/' ) {
			static const char* kUserAreas[] = { "/Users/", "/home/", "/Volumes/" };
			for( const char* p : kUserAreas )
				if( text.compare( i, std::strlen( p ), p ) == 0 ) return true;
		}
		static const char* kIgnoredAssets[] = { "models/gltf/", "models/risemesh/internal/" };
		for( const char* p : kIgnoredAssets )
			if( text.compare( i, std::strlen( p ), p ) == 0 ) return true;
	}
	return false;
}

// A build compiled with NO_TIFF_SUPPORT (the Windows library and test builds)
// has a TIFF reader that loads nothing and only logs, so a scene reading a TIFF
// derives a texture-less painter there -- a different dump from the golden,
// which is recorded on a TIFF-capable build -- with no derive diagnostic to
// classify it by.  Classified by the PROPERTY (a `.tif` / `.tiff` file
// reference in the scene source), like SceneIsMachineSpecific; only the
// verify loop skips it, and only in such a build.
#ifdef NO_TIFF_SUPPORT
bool SceneReadsTiff( const std::string& scenePath ) {
	std::string text = ReadFile( scenePath );
	for( char& c : text ) c = static_cast<char>( std::tolower( (unsigned char)c ) );
	for( size_t p = text.find( ".tif" ); p != std::string::npos; p = text.find( ".tif", p + 1 ) ) {
		size_t e = p + 4;
		if( e < text.size() && text[e] == 'f' ) ++e;
		if( e >= text.size() || std::isspace( (unsigned char)text[e] ) || text[e] == '"' ) return true;
	}
	return false;
}
#endif

// The CST-derive pipeline -- IDENTICAL to the equivalence oracle's CST side, so
// the golden captured here is exactly the legacy-validated CST state.
// Returns the canonical DumpJob string; `outDiagCount` (optional) receives the
// number of DERIVE diagnostics (a non-zero count means a chunk failed to apply --
// typically a media-missing mesh/texture the derive could not load).
std::string DeriveDump( const std::string& path, size_t* outDiagCount = nullptr ) {
	const std::string text = ReadFile( path );
	Job* jC = new Job();
	std::vector<std::string> diags;
	Document d = ParseToCst( Migrate( text ) );
	DeriveToJob( d, *jC, &diags );
	std::string dump = DumpJob( *jC );
	jC->release();
	if( outDiagCount ) *outDiagCount = diags.size();
	return dump;
}

// The DumpJob of an EMPTY job (all managers empty, no film/lights/media) is a
// stable fingerprint of "this scene derived to nothing" -- used to skip scenes
// the CST could not derive (media-missing mesh/texture, or a non-derived
// construct).  Computed once from a fresh empty Job so it tracks any future
// DumpJob format change automatically.
const std::string& EmptyDump() {
	static const std::string e = []{ Job* j = new Job(); std::string s = DumpJob( *j ); j->release(); return s; }();
	return e;
}

const char* kGoldenPath = "tests/data/cst_derive_golden.txt";

struct GoldenEntry { std::string path, digest; long bytes, lines; };

std::vector<GoldenEntry> ReadGolden() {
	std::vector<GoldenEntry> out;
	std::ifstream f( kGoldenPath );
	if( !f ) return out;
	std::string line;
	while( std::getline( f, line ) ) {
		if( line.empty() || line[0] == '#' ) continue;
		std::istringstream is( line );
		GoldenEntry e; e.bytes = 0; e.lines = 0;
		if( is >> e.path >> e.digest >> e.bytes >> e.lines ) out.push_back( e );
	}
	return out;
}

long CountLines( const std::string& s ) {
	long n = 0; for( char c : s ) if( c == '\n' ) ++n; return n;
}

void CollectChunkKeywords( const SeqRef& s, std::set<std::string>& out ) {
	if( !s ) return;
	CollectChunkKeywords( s->left, out );
	if( s->item && s->item->kind == NodeKind::Chunk && !s->item->role.empty() ) {
		out.insert( s->item->role );
	}
	CollectChunkKeywords( s->right, out );
}

bool HasHeavyKeyword( const std::set<std::string>& kws ) {
	static const char* kHeavy[] = {
		"gltf_import", "3ds_geometry", "rawmesh_geometry", "rawmesh2_geometry",
		"obj_geometry", "ply_geometry", "displaced_geometry"
	};
	for( const char* k : kHeavy ) {
		if( kws.count( k ) ) return true;
	}
	return false;
}

std::string TestSubdirOf( const std::string& path ) {
	const std::string prefix = "scenes/Tests/";
	if( path.rfind( prefix, 0 ) != 0 ) return std::string();
	const size_t slash = path.find( '/', prefix.size() );
	if( slash == std::string::npos ) return prefix;
	return path.substr( 0, slash + 1 );
}

//////////////////////////////////////////////////////////////////////
// GENERATE mode: re-derive the whole corpus, capture the golden manifest.
//////////////////////////////////////////////////////////////////////
int Generate() {
	// Media root defaults to the repo-root cwd (matches the oracle's setenv) so
	// relative includes/media resolve during the derive.
	char cwd[4096];
	if( GetWorkingDirectory( cwd, sizeof(cwd) ) ) SetEnvironmentIfUnset( "RISE_MEDIA_PATH", ( std::string(cwd) + "/" ).c_str() );

	std::vector<std::string> paths = EnumerateCorpus();
	if( paths.empty() ) { std::printf( "GENERATE: no corpus scenes found (run from repo root; `git ls-files` must see scenes/)\n" ); return 2; }

	std::vector<GoldenEntry> entries;
	int covered = 0, skippedEmpty = 0, skippedDiag = 0, skippedMachine = 0;
	const std::string& empty = EmptyDump();
	for( const std::string& path : paths ) {
		if( SceneIsMachineSpecific( path ) ) { ++skippedMachine; std::printf( "  SKIP (machine-specific -- references an absolute path or a gitignored asset folder) %s\n", path.c_str() ); continue; }
		size_t diagCount = 0;
		const std::string dump = DeriveDump( path, &diagCount );
		if( diagCount > 0 ) { ++skippedDiag; std::printf( "  SKIP (derive diagnostic -- media-missing / chunk-apply-fail) %s\n", path.c_str() ); continue; }
		if( dump == empty ) { ++skippedEmpty; std::printf( "  SKIP (empty derive -- negative test or non-derived) %s\n", path.c_str() ); continue; }
		GoldenEntry e; e.path = path; e.digest = Sha256Hex( dump ); e.bytes = (long)dump.size(); e.lines = CountLines( dump );
		entries.push_back( e ); ++covered;
	}

	std::ofstream o( kGoldenPath, std::ios::binary | std::ios::trunc );
	if( !o ) { std::printf( "GENERATE: cannot open %s for write (is tests/data/ present?)\n", kGoldenPath ); return 2; }
	o << "# CST-derive golden manifest -- Model-B P5 Slice 6c-1 (pre-legacy-delete safety net).\n";
	o << "# Regenerate:  export RISE_MEDIA_PATH=\"$(pwd)/\" && ./bin/tests/CstDeriveGoldenTest --generate\n";
	o << "# Then REVIEW git diff before commit -- an unexpected digest change is a CST-derive regression.\n";
	o << "# Columns:  <repo-relative-path>  <sha256(DumpJob)>  <dump-bytes>  <dump-lines>\n";
	for( const GoldenEntry& e : entries )
		o << e.path << "  " << e.digest << "  " << e.bytes << "  " << e.lines << "\n";
	o.flush();

	std::printf( "\n=== GENERATE: %d covered, %d skipped-diag (media-missing), %d skipped-empty, %d skipped-machine-specific (of %zu tracked non-Internal scenes) -> %s ===\n",
		covered, skippedDiag, skippedEmpty, skippedMachine, paths.size(), kGoldenPath );
	return 0;
}

//////////////////////////////////////////////////////////////////////
// VERIFY mode (default: stratified keyword/directory subset + full-corpus
// CST parse & manifest completeness; --full: derives and digest-checks
// every golden scene).
//////////////////////////////////////////////////////////////////////
int Verify( bool fullCorpus ) {
	std::vector<GoldenEntry> golden = ReadGolden();
	if( golden.empty() ) {
		std::printf( "CstDeriveGoldenTest: SKIP -- no golden manifest at %s (run from repo root; --generate to create it).\n", kGoldenPath );
		return 0;   // suite-safe: a missing manifest is not a suite failure
	}

	// Media gate: loading the corpus needs the media root.  Mirror
	// CstCorpusEquivalenceTest's degrade-to-skip so the plain suite (no
	// RISE_MEDIA_PATH) does not hard-fail.  We probe the FIRST golden scene: if
	// it derives to the empty job (media unreachable), SKIP the whole test.  If
	// RISE_MEDIA_PATH is already set, default it to the cwd so relative media
	// resolves; the probe still guards the case where even that is wrong.
	char cwd[4096];
	if( GetWorkingDirectory( cwd, sizeof(cwd) ) ) SetEnvironmentIfUnset( "RISE_MEDIA_PATH", ( std::string(cwd) + "/" ).c_str() );

	{
		const std::string probe = DeriveDump( golden.front().path );
		if( probe == EmptyDump() ) {
			std::printf( "CstDeriveGoldenTest: SKIP -- corpus/media unavailable (probe scene '%s' derived empty).\n"
				"  This is a MANUAL gate: run from repo root with the media corpus present:\n"
				"    export RISE_MEDIA_PATH=\"$(pwd)/\" && ./bin/tests/CstDeriveGoldenTest\n",
				golden.front().path.c_str() );
			return 0;   // suite-safe skip; it MUST actually verify when media IS present
		}
	}

	// Index the manifest by path for the completeness cross-check (FIX 1) and to
	// keep the existing per-scene DRIFT check.
	std::set<std::string> goldenPaths;
	for( const GoldenEntry& e : golden ) goldenPaths.insert( e.path );

	std::vector<bool> deriveSelected( golden.size(), fullCorpus );
	int parseFail = 0;
	if( !fullCorpus ) {
		// Cheap ParseToCst completeness check on ALL golden scenes + greedy
		// stratified selection covering every chunk keyword present in the
		// corpus and every scenes/Tests/<subdir>/ directory using the smallest
		// representative scenes first.
		std::vector<std::set<std::string> > sceneKeywords( golden.size() );
		std::vector<bool> isHeavy( golden.size(), false );
		for( size_t i = 0; i < golden.size(); ++i ) {
			const std::string text = ReadFile( golden[i].path );
			const Document d = ParseToCst( Migrate( text ) );
			if( DocItemCount( d ) <= 0 ) {
				++parseFail;
				std::printf( "PARSE_FAIL %s -- empty CST in golden scene\n", golden[i].path.c_str() );
				continue;
			}
			CollectChunkKeywords( d.items, sceneKeywords[i] );
			isHeavy[i] = HasHeavyKeyword( sceneKeywords[i] ) || golden[i].bytes > 200000;
		}

		std::vector<size_t> order( golden.size() );
		for( size_t i = 0; i < golden.size(); ++i ) order[i] = i;
		std::sort( order.begin(), order.end(), [&]( size_t a, size_t b ) {
			if( isHeavy[a] != isHeavy[b] ) return !isHeavy[a];
			if( golden[a].bytes != golden[b].bytes ) return golden[a].bytes < golden[b].bytes;
			return golden[a].path < golden[b].path;
		} );

		std::set<std::string> coveredKeywords;
		std::set<std::string> coveredSubdirs;
		size_t selectedCount = 0;
		for( size_t idx : order ) {
			bool addsCoverage = false;
			for( const std::string& kw : sceneKeywords[idx] ) {
				if( !coveredKeywords.count( kw ) ) { addsCoverage = true; break; }
			}
			const std::string subdir = TestSubdirOf( golden[idx].path );
			if( !subdir.empty() && !coveredSubdirs.count( subdir ) ) {
				addsCoverage = true;
			}
			if( addsCoverage ) {
				deriveSelected[idx] = true;
				++selectedCount;
				coveredKeywords.insert( sceneKeywords[idx].begin(), sceneKeywords[idx].end() );
				if( !subdir.empty() ) coveredSubdirs.insert( subdir );
			}
		}
		for( size_t idx : order ) {
			if( selectedCount >= 50 ) break;
			if( deriveSelected[idx] || isHeavy[idx] ) continue;
			if( TestSubdirOf( golden[idx].path ).empty() ) continue;
			deriveSelected[idx] = true;
			++selectedCount;
		}
		std::printf( "CstDeriveGoldenTest: stratified mode -- %zu of %zu golden scenes selected for full derive+digest "
			"(covering %zu chunk keywords, %zu Tests subdirs; all %zu parsed via ParseToCst). Pass --full for all.\n",
			selectedCount, golden.size(), coveredKeywords.size(), coveredSubdirs.size(), golden.size() );
		std::fflush( stdout );
	}

	int ok = 0, fail = parseFail;
	for( size_t i = 0; i < golden.size(); ++i ) {
		if( !deriveSelected[i] ) continue;
		const GoldenEntry& e = golden[i];
#ifdef NO_TIFF_SUPPORT
		if( SceneReadsTiff( e.path ) ) {
			std::printf( "  SKIP (this build has no TIFF reader -- NO_TIFF_SUPPORT) %s\n", e.path.c_str() );
			continue;
		}
#endif
		const std::string dump = DeriveDump( e.path );
		const std::string digest = Sha256Hex( dump );
		if( digest == e.digest ) { ++ok; }
		else {
			++fail;
			std::printf( "DRIFT %s\n    golden digest=%s (%ld bytes, %ld lines)\n    derived digest=%s (%zu bytes, %ld lines)\n",
				e.path.c_str(), e.digest.c_str(), e.bytes, e.lines, digest.c_str(), dump.size(), CountLines( dump ) );
		}
		std::fflush( stdout );
	}

	//////////////////////////////////////////////////////////////////////
	// FIX 1 -- COVERAGE COMPLETENESS.  ReadGolden() only enumerates the MANIFEST,
	// so a scene ADDED to the tracked corpus after this commit -- even one that
	// CST-derives WRONG -- escapes the digest loop (it is not in the golden, stays
	// green).  Once the legacy oracle (which enumerated the LIVE corpus) is deleted,
	// nothing catches such a new mis-deriving scene.  Close it by ALSO enumerating
	// the live tracked corpus (the SAME way the generator does) and asserting:
	//   (a) UNCOVERED: every scene that CST-derives CLEANLY (non-empty, no derive
	//       diagnostic -- i.e. would be captured by --generate) MUST be present in
	//       the golden.  The 7 known legacy-fails (media-missing / negative /
	//       non-native) derive empty or emit a diagnostic and are skipped here --
	//       exactly as they are excluded from the golden -- with NO hardcoded skip
	//       list; the derive status auto-classifies them.
	//   (b) STALE: every manifest entry must correspond to a scene STILL tracked in
	//       the corpus, so a removed scene forces a golden update (the manifest
	//       can't rot).
	// Net: adding a scene, removing a scene, or a scene's derive-status flipping all
	// force a golden regenerate.
	//////////////////////////////////////////////////////////////////////
	int uncovered = 0, stale = 0;
	std::vector<std::string> corpus = EnumerateCorpus();
	std::set<std::string> corpusSet( corpus.begin(), corpus.end() );

	// (a) UNCOVERED -- a cleanly-deriving corpus scene missing from the manifest.
	for( const std::string& path : corpus ) {
		if( goldenPaths.count( path ) ) continue;   // already covered (digest-checked above)
		if( SceneIsMachineSpecific( path ) ) continue;   // machine-specific: excluded from golden on EVERY machine (see the classifier's doc)
		size_t diagCount = 0;
		const std::string dump = DeriveDump( path, &diagCount );
		if( diagCount > 0 || dump == EmptyDump() ) continue;   // legacy-fail: excluded from golden, correctly skipped
		++uncovered; ++fail;
		std::printf( "UNCOVERED %s -- a scene that CST-derives is not in the golden; regenerate after verifying its derive is correct\n", path.c_str() );
		std::fflush( stdout );
	}

	// (b) STALE -- a manifest entry for a scene no longer in the corpus.
	for( const std::string& path : goldenPaths ) {
		if( corpusSet.count( path ) ) continue;
		++stale; ++fail;
		std::printf( "STALE %s -- golden entry for a scene no longer in the corpus\n", path.c_str() );
		std::fflush( stdout );
	}

	std::printf( "\n=== CstDeriveGoldenTest: %d MATCH, %d DRIFT (of %zu golden scenes); coverage: %zu corpus scenes, %d UNCOVERED, %d STALE ===\n",
		ok, fail - uncovered - stale, golden.size(), corpus.size(), uncovered, stale );
	if( fail ) std::printf( "  A DRIFT/UNCOVERED/STALE is a CST-derive or coverage regression.  If INTENTIONAL, review + regenerate: ./bin/tests/CstDeriveGoldenTest --generate\n" );
	return fail ? 1 : 0;
}

} // namespace

int Run(int argc, char** argv) {
	if( argc > 1 && std::strcmp( argv[1], "--generate" ) == 0 ) return Generate();
	// --dump <scene>: print ONE scene's canonical DumpJob text to stdout.
	// The digests this test compares are opaque, so a cross-platform DRIFT
	// (macOS builds -ffast-math, Windows/Linux strict IEEE -- see DumpJob's
	// comment in CstRenderEquivalence.h) is undiagnosable from the manifest
	// alone.  Run this on both machines and diff the output to see WHICH
	// field diverged, and by how much.
	if( argc > 2 && std::strcmp( argv[1], "--dump" ) == 0 ) {
		char cwd[4096];
		if( GetWorkingDirectory( cwd, sizeof(cwd) ) )
			SetEnvironmentIfUnset( "RISE_MEDIA_PATH", ( std::string(cwd) + "/" ).c_str() );
		std::size_t diagCount = 0;
		const std::string dump = DeriveDump( argv[2], &diagCount );
		std::fputs( dump.c_str(), stdout );
		std::fprintf( stderr, "(derive diagnostics: %zu)\n", diagCount );
		return 0;
	}
	bool fullCorpus = false;
	for( int i = 1; i < argc; ++i ) {
		if( std::strcmp( argv[i], "--full" ) == 0 ) {
			fullCorpus = true;
		}
	}
	return Verify( fullCorpus );
}

} // namespace Suite_CstDeriveGoldenTest

// ============================================================================
//  Sub-suite: CstResolverTest (from CstResolverTest.cpp)
// ============================================================================
namespace Suite_CstResolverTest {
//////////////////////////////////////////////////////////////////////
//
//  CstResolverTest.cpp - slice 1 of docs/agentic-redesign/21-stable-apply-and-
//  resolver.md: the shared resolver (BuildReferenceGraph). Locks in the four
//  properties that make it the AUTHORITATIVE graph rename + closure consume:
//    [consistency] its edges agree with what the derivation actually binds
//                  (no drift between the resolver and the derive -- P1.8).
//    [stamp]       a conservative fingerprint: every graph-changing edit moves it
//                  (a reference re-point / rename) and is STABLE otherwise (a
//                  non-reference value edit) -- so a cached graph's staleness is
//                  detectable in O(1) (P1.8 unstamped).
//    [namespace]   the runtime defaults (the `none` material/painter) are in the
//                  derivation namespace (P1.8 coarser-namespace) -- and stay in
//                  present in the engine (a listed default renamed/removed in
//                  Job.cpp fails this test; a Job-side addition is not auto-caught).
//    [ref-or-literal] a reference-kind value that is a pure NUMBER is a literal
//                  (e.g. ggx `roughness 0.5`), not a dangling reference -- not an
//                  edge, not a false diagnostic (P1.8 ref-or-literal).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }

static bool HasEdge( const ReferenceGraph& g, NodeId src, NodeId tgt )
{
	for( const ReferenceUse& e : g.edges ) if( e.sourceValueNodeId == src && e.targetNodeId == tgt ) return true;
	return false;
}

static bool DiagsMention( const std::vector<std::string>& d, const char* needle )
{
	for( const std::string& s : d ) if( s.find( needle ) != std::string::npos ) return true;
	return false;
}

int Run()
{
	std::printf( "CstResolverTest -- slice 1 (shared resolver: consistency / stamp / namespace / ref-or-literal)\n" );

	const std::string scene =
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
		"lambertian_material\n{\nname m\nreflectance p\n}\n"
		"lambertian_material\n{\nname m2\nreflectance p\n}\n"
		"sphere_geometry\n{\nname g\nradius 1\n}\n"
		"standard_object\n{\nname o\ngeometry g\nmaterial m\n}\n";

	//----------------------------------------------------------------------
	// [consistency] the graph's edges agree with the derivation's bindings.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst( scene );
		const NodeId pid = DocFindByName( doc, "uniformcolor_painter/p" );
		const NodeId mid = DocFindByName( doc, "lambertian_material/m" );
		const NodeId gid = DocFindByName( doc, "sphere_geometry/g" );
		const NodeId oid = DocFindByName( doc, "standard_object/o" );
		const NodeId oMat  = DocParamId( doc, oid, "material", 0 );
		const NodeId oGeom = DocParamId( doc, oid, "geometry", 0 );
		const NodeId mRefl = DocParamId( doc, mid, "reflectance", 0 );

		std::vector<std::string> diags;
		ReferenceGraph gph = BuildReferenceGraph( doc, &diags );
		Check( HasEdge( gph, oMat,  mid ), "graph: object.material -> material m" );
		Check( HasEdge( gph, oGeom, gid ), "graph: object.geometry -> geometry g" );
		Check( HasEdge( gph, mRefl, pid ), "graph: material.reflectance -> painter p" );
		Check( diags.empty(), "graph: no dangling-reference diagnostics on a clean scene" );

		// derive, and confirm the ENGINE bound the object exactly where the graph says.
		Job* j = new Job(); std::vector<std::string> dd; DeriveToJob( doc, *j, &dd );
		IObject* o = j->GetObjects() ? j->GetObjects()->GetItem( "o" ) : 0;
		const IMaterial* mPtr = j->GetMaterials()  ? j->GetMaterials()->GetItem( "m" )  : 0;
		const IGeometry* gPtr = j->GetGeometries() ? j->GetGeometries()->GetItem( "g" ) : 0;
		Check( o && mPtr && o->GetMaterial() == mPtr, "derive: object o bound to material m (matches graph edge)" );
		Check( o && gPtr && o->GetGeometry() == gPtr, "derive: object o bound to geometry g (matches graph edge)" );
		j->release();
	}

	//----------------------------------------------------------------------
	// [drift] EVERY object->material/geometry edge is cross-verified against the
	// derive's ACTUAL binding (the drift guard, slice 5): if BuildReferenceGraph
	// resolved a name differently than the derive does, this fails. Painter / other
	// edges are existence-checked only (a material does not expose its painters for a
	// pointer cross-check) -- so this is a drift DETECTOR on the tested scenes, not an
	// exhaustive structural every-edge proof.
	//----------------------------------------------------------------------
	{
		const std::string s2 =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m1\nreflectance p\n}\n"
			"lambertian_material\n{\nname m2\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g1\nradius 1\n}\n"
			"sphere_geometry\n{\nname g2\nradius 2\n}\n"
			"standard_object\n{\nname oa\ngeometry g1\nmaterial m1\n}\n"
			"standard_object\n{\nname ob\ngeometry g2\nmaterial m2\n}\n";
		Document doc = ParseToCst( s2 );
		ReferenceGraph g = BuildReferenceGraph( doc );
		Job* j = new Job(); std::vector<std::string> dd; DeriveToJob( doc, *j, &dd );
		struct Ob { const char* o; const char* m; const char* gm; };
		const Ob obs[] = { { "oa", "m1", "g1" }, { "ob", "m2", "g2" } };
		bool allMatch = true;
		for( const Ob& ob : obs ) {
			const NodeId oid = DocFindByName( doc, ( std::string( "standard_object/" ) + ob.o ).c_str() );
			const NodeId mid = DocFindByName( doc, ( std::string( "lambertian_material/" ) + ob.m ).c_str() );
			const NodeId gid = DocFindByName( doc, ( std::string( "sphere_geometry/" ) + ob.gm ).c_str() );
			if( !HasEdge( g, DocParamId( doc, oid, "material", 0 ), mid ) ) allMatch = false;
			if( !HasEdge( g, DocParamId( doc, oid, "geometry", 0 ), gid ) ) allMatch = false;
			IObject* o = j->GetObjects() ? j->GetObjects()->GetItem( ob.o ) : 0;
			const IMaterial* mp = j->GetMaterials()  ? j->GetMaterials()->GetItem( ob.m )  : 0;
			const IGeometry* gp = j->GetGeometries() ? j->GetGeometries()->GetItem( ob.gm ) : 0;
			if( !( o && mp && o->GetMaterial() == mp ) ) allMatch = false;
			if( !( o && gp && o->GetGeometry() == gp ) ) allMatch = false;
		}
		Check( allMatch, "drift: EVERY object->material/geometry graph edge matches the derive's actual binding (by pointer), across multiple objects" );
		j->release();
	}

	//----------------------------------------------------------------------
	// [stamp] conservative fingerprint: every graph-changing edit moves it (the
	// load-bearing direction); it may also move on a graph-neutral edit (safe).
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst( scene );
		const unsigned long long s0 = BuildReferenceGraph( doc ).stamp;

		// a NON-reference value edit (sphere radius) cannot change the graph -> stable.
		Document docR = DocSetParamValue( doc, DocFindByName( doc, "sphere_geometry/g" ), "radius", 0, "2" );
		Check( BuildReferenceGraph( docR ).stamp == s0, "stamp STABLE across a non-reference value edit (radius)" );

		// a reference RE-POINT (object.material m -> m2) changes the graph -> stamp moves.
		Document docP = DocSetParamValue( doc, DocFindByName( doc, "standard_object/o" ), "material", 0, "m2" );
		Check( BuildReferenceGraph( docP ).stamp != s0, "stamp CHANGES on a reference re-point (object.material m->m2)" );

		// a RENAME (material m -> mx, referrers rewritten) changes the graph -> stamp moves.
		Document docN = DocRename( doc, DocFindByName( doc, "lambertian_material/m" ), "mx" );
		Check( BuildReferenceGraph( docN ).stamp != s0, "stamp CHANGES on a rename (material m->mx)" );

		// re-stamping the SAME document is deterministic.
		Check( BuildReferenceGraph( doc ).stamp == s0, "stamp deterministic (same doc -> same stamp)" );
	}

	//----------------------------------------------------------------------
	// [namespace] the runtime defaults are in the engine's namespace + in sync.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst( "RISE ASCII SCENE 7\n" );   // empty scene: only the engine defaults
		Job* j = new Job(); std::vector<std::string> dd; DeriveToJob( doc, *j, &dd );
		Check( j->GetMaterials() && j->GetMaterials()->GetItem( "none" ) != 0, "runtime default present: material 'none' (resolver namespace in sync)" );
		Check( j->GetPainters()  && j->GetPainters()->GetItem( "none" )  != 0, "runtime default present: painter 'none' (resolver namespace in sync)" );
		// Guard RuntimeDefaultDefs's shader ops: each listed op must be PRESENT in a
		// freshly-derived Job, so a Job.cpp default RENAMED or REMOVED (relative to the
		// list below) fails here. (A Job-side ADDITION, or a drop from RuntimeDefaultDefs
		// alone, is not auto-caught -- the latter surfaces as a dangling diagnostic only
		// when a scene references the now-unseeded default.)
		const char* shops[] = { "DefaultReflection", "DefaultRefraction", "DefaultEmission",
			"DefaultDirectLighting", "DefaultCausticPelPhotonMap", "DefaultCausticSpectralPhotonMap",
			"DefaultGlobalPelPhotonMap", "DefaultGlobalSpectralPhotonMap", "DefaultTranslucentPelPhotonMap",
			"DefaultShadowPhotonMap", "DefaultPathTracing" };
		bool allShops = j->GetShaderOps() != 0;
		for( const char* s : shops ) if( !( j->GetShaderOps() && j->GetShaderOps()->GetItem( s ) ) ) allShops = false;
		Check( allShops, "runtime defaults present: all 11 Default* shader ops (RuntimeDefaultDefs in sync with Job.cpp)" );
		j->release();
	}

	//----------------------------------------------------------------------
	// [ref-or-literal] a numeric value in a reference-kind slot is a LITERAL.
	//----------------------------------------------------------------------
	{
		// pbr_metallic_roughness_material.roughness is ValueKind::Reference but "can be
		// a painter ref OR a scalar string"; `roughness 0.5` is a literal, not a
		// dangling reference.
		Document doc = ParseToCst( "RISE ASCII SCENE 7\npbr_metallic_roughness_material\n{\nname gx\nroughness 0.5\n}\n" );
		std::vector<std::string> diags;
		ReferenceGraph gph = BuildReferenceGraph( doc, &diags );
		Check( !DiagsMention( diags, "roughness" ) && !DiagsMention( diags, "0.5" ), "ref-or-literal: numeric `roughness 0.5` is NOT a false dangling reference" );
		const NodeId gxRough = DocParamId( doc, DocFindByName( doc, "pbr_metallic_roughness_material/gx" ), "roughness", 0 );
		bool edgeFromRough = false;
		for( const ReferenceUse& e : gph.edges ) if( e.sourceValueNodeId == gxRough ) edgeFromRough = true;
		Check( !edgeFromRough, "ref-or-literal: numeric `roughness 0.5` produces NO edge" );

		// control: a NON-numeric unresolved reference IS a dangling diagnostic (a name
		// pointing at nothing) -- in a ref-or-literal slot too.
		Document doc2 = ParseToCst( "RISE ASCII SCENE 7\npbr_metallic_roughness_material\n{\nname gx\nroughness nosuchpainter\n}\n" );
		std::vector<std::string> diags2;
		BuildReferenceGraph( doc2, &diags2 );
		Check( DiagsMention( diags2, "nosuchpainter" ), "control: a non-numeric unresolved reference (a name) IS diagnosed dangling" );

		// An inline multi-number literal (`scattering 1 2 3`, the `r g b` form some
		// scalar slots accept) is also a literal -- entirely numeric tokens -> NOT a
		// dangling reference. (This is why LooksNumeric checks every token, not just
		// the first -- a per-slot ref-or-literal flag could not have covered it.)
		Document doc4 = ParseToCst( "RISE ASCII SCENE 7\ntranslucent_material\n{\nname tm\nscattering 1 2 3\n}\n" );
		std::vector<std::string> diags4;
		BuildReferenceGraph( doc4, &diags4 );
		Check( !DiagsMention( diags4, "scattering" ), "ref-or-literal: inline `scattering 1 2 3` is NOT a false dangling reference" );

		// A pure number in a PURE-reference slot (`reflectance 0.5`) is NOT a dangling
		// reference -- a number is never a name. It is a TYPE MISMATCH, which the full
		// DeriveToJob refuses at apply time (verified below); the static reference-graph
		// pass deliberately does not double-report it. (This replaced the fragile
		// per-slot ref-or-literal flag, which under-flagged ~30 real scalar slots.)
		Document doc3 = ParseToCst( "RISE ASCII SCENE 7\nlambertian_material\n{\nname m\nreflectance 0.5\n}\n" );
		std::vector<std::string> diags3;
		BuildReferenceGraph( doc3, &diags3 );
		Check( !DiagsMention( diags3, "reflectance" ), "numeric `reflectance 0.5` is NOT a dangling reference (a number is not a name)" );
		Job* jt = new Job(); std::vector<std::string> dt; int applied = DeriveToJob( doc3, *jt, &dt ); jt->release();
		Check( applied == 0 && !dt.empty(), "the type mismatch `reflectance 0.5` IS caught by the full DeriveToJob (refused at apply time)" );
	}

	//----------------------------------------------------------------------
	// [conflation] (review P1.4) scalar + colour painters share ChunkCategory::Painter
	// but live in SEPARATE managers; the (category,name) defs key cannot tell them apart.
	// A same-named pair must be FLAGGED (the edge to that name is imprecise) rather than
	// silently resolved to one.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"scalar_painter\n{\nname p\nfile noise.dat\n}\n" );
		std::vector<std::string> diags;
		BuildReferenceGraph( doc, &diags );
		Check( DiagsMention( diags, "colour and scalar" ), "conflation: a same-named colour+scalar painter is FLAGGED by the resolver (review P1.4)" );

		// control: distinct painter names -> NO conflation diagnostic.
		Document docOk = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname pc\ncolor 0.5 0.5 0.5\n}\n"
			"scalar_painter\n{\nname ps\nfile noise.dat\n}\n" );
		std::vector<std::string> diagsOk;
		BuildReferenceGraph( docOk, &diagsOk );
		Check( !DiagsMention( diagsOk, "colour and scalar" ), "conflation control: distinct painter names -> no false flag" );
	}

	//----------------------------------------------------------------------
	// [function2d-ref] (review P1.4 sibling) a colour painter (e.g. expression_function2d,
	// ChunkCategory::Painter) ALSO registers in the Function-2D manager, so a {Function}
	// reference to it (scalar_painter.function2d) must RESOLVE -- not be a false dangling
	// with a missed closure/rename edge.  The resolver seeds (Function, name) for such
	// painters to match the derive (pFunc2DManager->GetItem).
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"expression_function2d\n{\nname noise\nexpr u*v\n}\n"
			"scalar_painter\n{\nname disp\nfunction2d noise\n}\n" );
		std::vector<std::string> diags;
		ReferenceGraph g = BuildReferenceGraph( doc, &diags );
		Check( !DiagsMention( diags, "noise" ), "function2d-ref: a {Function} reference to a dual-registered painter is NOT a false dangling (P1.4 sibling)" );
		const NodeId noiseId = DocFindByName( doc, "expression_function2d/noise" );
		Check( noiseId != 0 && DocEditClosure( noiseId, g ).size() == 2, "function2d-ref: closure(noise) = {noise, disp} = 2 (the dual-register edge is traced)" );
		Check( !DiagsMention( diags, "dimension-precisely" ), "function2d-ref control: a single Function producer is NOT flagged as a 1D/2D conflation" );
	}

	//----------------------------------------------------------------------
	// [func-conflation] (review #3) Function1D and Function2D producers share
	// ChunkCategory::Function but use TYPED lookups in the derive; the (Function,name)
	// graph cannot disambiguate them, so a same-named 1D + 2D pair must be FLAGGED.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname fx\n}\n"
			"piecewise_linear_function2d\n{\nname fx\n}\n" );
		std::vector<std::string> diags;
		BuildReferenceGraph( doc, &diags );
		Check( DiagsMention( diags, "dimension-precisely" ), "func-conflation: same-named 1D + 2D function FLAGGED by the resolver (review #3)" );
	}

	//----------------------------------------------------------------------
	// [plf1d-colour] (review #3a) a piecewise_linear_function dual-registers into the COLOUR
	// painter manager (Job::AddPiecewiseLinearFunction), so reflectance <plf1d> is a valid
	// engine binding -- the graph must trace it (else closure/rename miss the referrer).
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname fx\ncp 0 0\ncp 1 1\n}\n"
			"lambertian_material\n{\nname m\nreflectance fx\n}\n" );
		std::vector<std::string> diags;
		ReferenceGraph g = BuildReferenceGraph( doc, &diags );
		const NodeId fxId = DocFindByName( doc, "piecewise_linear_function/fx" );
		Check( fxId != 0 && DocEditClosure( fxId, g ).size() == 2, "plf1d-colour: closure(fx) = {fx, m} = 2 (the reverse dual-register edge is traced)" );
		Check( !DiagsMention( diags, "reflectance -> 'fx'" ) && !DiagsMention( diags, "unresolved" ), "plf1d-colour: reflectance->plf1d is NOT a false dangling" );
	}

	//----------------------------------------------------------------------
	// [plf1d-painter-conflation] (review #3a) a plf1d and a colour painter sharing a name
	// both seed (Painter, name); the (category,name) graph cannot disambiguate -> FLAG it.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname x\ncp 0 0\ncp 1 1\n}\n"
			"uniformcolor_painter\n{\nname x\ncolor 0.5 0.5 0.5\n}\n" );
		std::vector<std::string> diags;
		BuildReferenceGraph( doc, &diags );
		Check( DiagsMention( diags, "share this name" ), "plf1d-painter-conflation: same-named plf1d + colour painter FLAGGED (review #3a)" );
	}

	//----------------------------------------------------------------------
	// [func-precise] (review #3, 2nd pass) a function1d consumer binds the same-named
	// Function1D, NOT the Function2D -- closure follows the dimension-precise edge.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname x\ncp 0 0\ncp 1 1\n}\n"
			"piecewise_linear_function2d\n{\nname x\n}\n"
			"scalar_painter\n{\nname sp\nfunction1d x\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId f1 = DocFindByName( doc, "piecewise_linear_function/x" );
		const NodeId f2 = DocFindByName( doc, "piecewise_linear_function2d/x" );
		const NodeId sp = DocFindByName( doc, "scalar_painter/sp" );
		std::vector<NodeId> c1 = DocEditClosure( f1, g );
		std::vector<NodeId> c2 = DocEditClosure( f2, g );
		bool f1HasSp = false; for( NodeId n : c1 ) if( n == sp ) f1HasSp = true;
		bool f2HasSp = false; for( NodeId n : c2 ) if( n == sp ) f2HasSp = true;
		Check( f1 && f2 && sp && f1HasSp, "func-precise: closure(Function1D x) INCLUDES the scalar_painter.function1d consumer" );
		Check( !f2HasSp, "func-precise: closure(Function2D x) does NOT include the function1d consumer (no misbind)" );
	}

	//----------------------------------------------------------------------
	// [cp-closure] (review #2, 2nd pass) a piecewise_linear_function2d cp row embeds a
	// Function1D name; editing that Function1D must include the Function2D in the closure.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname f1\ncp 0 0\ncp 1 1\n}\n"
			"piecewise_linear_function2d\n{\nname f2\ncp 0.0 f1\ncp 1.0 f1\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId f1 = DocFindByName( doc, "piecewise_linear_function/f1" );
		const NodeId f2 = DocFindByName( doc, "piecewise_linear_function2d/f2" );
		std::vector<NodeId> c1 = DocEditClosure( f1, g );
		bool hasF2 = false; for( NodeId n : c1 ) if( n == f2 ) hasF2 = true;
		Check( f1 && f2 && hasF2, "cp-closure: closure(Function1D f1) INCLUDES the piecewise_linear_function2d that references it via cp (review #2)" );
	}

	//----------------------------------------------------------------------
	// [painter-alias] (review P1.4, 2nd pass) a colour painter and a scalar painter sharing a
	// name: the (Painter,name) edge first-wins to ONE, so a consumer the engine binds to the
	// OTHER (here scalar_painter.base, a scalar slot) would be MISSED from that painter's
	// closure.  The conservative alias makes editing EITHER include the consumer (superset).
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname x\ncolor 0.5 0.5 0.5\n}\n"
			"scalar_painter\n{\nname x\nvalue 0.3\n}\n"
			"scalar_painter\n{\nname sp\nbase x\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId colourX = DocFindByName( doc, "uniformcolor_painter/x" );
		const NodeId scalarX = DocFindByName( doc, "scalar_painter/x" );
		const NodeId sp = DocFindByName( doc, "scalar_painter/sp" );
		bool scalarReachesSp = false; for( NodeId n : DocEditClosure( scalarX, g ) ) if( n == sp ) scalarReachesSp = true;
		bool colourReachesSp = false; for( NodeId n : DocEditClosure( colourX, g ) ) if( n == sp ) colourReachesSp = true;
		Check( colourX && scalarX && sp && scalarReachesSp, "painter-alias: closure(scalar x) reaches the scalar consumer (alias rescues the first-wins miss, P1.4)" );
		Check( colourReachesSp, "painter-alias: closure(colour x) also reaches it (superset, never misses)" );
	}

	//----------------------------------------------------------------------
	// [transfer-precise] (review #3, 2nd-pass sibling) directvolumerendering transfer_red is
	// Function1D-only in the engine; it must bind the same-named Function1D, not a colour painter.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname t\ncolor 1 0 0\n}\n"
			"piecewise_linear_function\n{\nname t\ncp 0 0\ncp 1 1\n}\n"
			"directvolumerendering_shader\n{\nname dvr\ntransfer_red t\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId plf = DocFindByName( doc, "piecewise_linear_function/t" );
		const NodeId colour = DocFindByName( doc, "uniformcolor_painter/t" );
		const NodeId dvr = DocFindByName( doc, "directvolumerendering_shader/dvr" );
		bool plfHasDvr = false; for( NodeId n : DocEditClosure( plf, g ) ) if( n == dvr ) plfHasDvr = true;
		bool colourHasDvr = false; for( NodeId n : DocEditClosure( colour, g ) ) if( n == dvr ) colourHasDvr = true;
		Check( plf && colour && dvr && plfHasDvr, "transfer-precise: closure(Function1D t) INCLUDES the directvolumerendering consumer" );
		Check( !colourHasDvr, "transfer-precise: closure(colour t) does NOT (transfer_red binds Function1D, not the painter)" );
	}

	//----------------------------------------------------------------------
	// [transfer-spectral] (review #3, 2nd-pass sibling) the spectral-DVR transfer_spectral is
	// Function2D-only in the engine; with a same-named 1D+2D pair it must bind the Function2D.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname s\ncp 0 0\ncp 1 1\n}\n"
			"piecewise_linear_function2d\n{\nname s\n}\n"
			"spectraldirectvolumerendering_shader\n{\nname sdvr\ntransfer_spectral s\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId f1 = DocFindByName( doc, "piecewise_linear_function/s" );
		const NodeId f2 = DocFindByName( doc, "piecewise_linear_function2d/s" );
		const NodeId sdvr = DocFindByName( doc, "spectraldirectvolumerendering_shader/sdvr" );
		bool f2HasSdvr = false; for( NodeId n : DocEditClosure( f2, g ) ) if( n == sdvr ) f2HasSdvr = true;
		bool f1HasSdvr = false; for( NodeId n : DocEditClosure( f1, g ) ) if( n == sdvr ) f1HasSdvr = true;
		Check( f1 && f2 && sdvr && f2HasSdvr, "transfer-spectral: closure(Function2D s) INCLUDES the spectral-DVR consumer" );
		Check( !f1HasSdvr, "transfer-spectral: closure(Function1D s) does NOT (transfer_spectral binds Function2D)" );
	}

	//----------------------------------------------------------------------
	// [painter-decl-func2d] (review #3, 3rd-pass exhaustive table) displaced_geometry.displacement
	// is declared Function2D-piped with `referenceCategories = {Painter, Function}` (since
	// 2026-09-06 -- until then it was declared {Painter} ONLY with no `pipe` at all, even though
	// the engine has always bound it via pFunc2DManager, Function2D, which holds plf2d).  It must
	// reach a piecewise_linear_function2d target in closure -- the coarse (Painter,name) key a
	// name-list special case used to paper over would have missed it (plf2d is not in the painter
	// managers); the fixed descriptor now reaches it through the (Function,name) half of its own
	// declared categories, via FunctionSubNamespace's pipe-based general rule.
	//
	// A THIRD consumer, `bumpmap_modifier.function`, used to be checked here; that chunk was
	// REMOVED 2026-09-06 (docs/RELIEF_MODIFIER_DESIGN.md 7.5) and its `function` entry left
	// Cst.cpp's FunctionSubNamespace with it.  Its coverage moved to [relief-modifier-scalar]
	// below, which is the same declared-category-vs-resolving-manager shape one manager over.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function2d\n{\nname d2\n}\n"
			"sphere_geometry\n{\nname base\nradius 1\n}\n"
			"displaced_geometry\n{\nname disp\nbase_geometry base\ndisplacement d2\n}\n"
			"composite_function2d_painter\n{\nname comp\nchild_a d2\nchild_b d2\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId d2 = DocFindByName( doc, "piecewise_linear_function2d/d2" );
		const NodeId disp = DocFindByName( doc, "displaced_geometry/disp" );
		const NodeId comp = DocFindByName( doc, "composite_function2d_painter/comp" );
		bool hasDisp = false, hasComp = false;
		for( NodeId n : DocEditClosure( d2, g ) ) { if( n == disp ) hasDisp = true; if( n == comp ) hasComp = true; }
		Check( d2 && disp && hasDisp, "painter-decl-func2d: closure(Function2D d2) INCLUDES displaced_geometry.displacement (review #3 table)" );
		Check( comp && hasComp, "painter-decl-func2d: ...and composite_function2d_painter.child_a/child_b" );
	}

	//----------------------------------------------------------------------
	// [relief-modifier-scalar] (relief-modifier arc, Phase 3) the new-modifier
	// twin of [painter-decl-func2d] above: `relief_modifier.height` is
	// declared {Painter} but resolved through the SCALAR painter manager
	// (ParameterPipe::Scalar) rather than the colour-painter manager --
	// exactly the same "declared-category vs. resolving-manager" shape the
	// removed bumpmap_modifier.function/Function2D edge had, one manager over.
	// Closure of the scalar_painter must include the relief_modifier naming it.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"scalar_painter\n{\nname h\nexpression 0.1*P.x\n}\n"
			"relief_modifier\n{\nname r\nheight h\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId h = DocFindByName( doc, "scalar_painter/h" );
		const NodeId r = DocFindByName( doc, "relief_modifier/r" );
		bool hasR = false; for( NodeId n : DocEditClosure( h, g ) ) if( n == r ) hasR = true;
		Check( h && r && hasR, "relief-modifier-scalar: closure(scalar_painter h) INCLUDES relief_modifier.height" );
	}

	//----------------------------------------------------------------------
	// [displaced-height-scalar] (2026-09-06) `displaced_geometry` now declares
	// BOTH height routes, and they resolve through DIFFERENT managers:
	//   `displacement` -> Function2D, via Cst.cpp's FunctionSubNamespace,
	//                     keyed on the param's DECLARED `ParameterPipe::
	//                     Function2D` (since 2026-09-06; formerly a literal
	//                     `paramName == "displacement"` case) -- `height` is
	//                     untouched by it because it declares Scalar pipe;
	//   `height`       -> the scalar painter manager, via the standing
	//                     ParameterPipe::Scalar closure -- no new special
	//                     case, which is the claim under test here.
	// Both edges must exist SIMULTANEOUSLY from ONE displaced_geometry, and a
	// RENAME of either target must rewrite its own line and leave the other's
	// alone -- the sharpest available check that the two slots resolve
	// independently rather than one capturing the other.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function2d\n{\nname d2\n}\n"
			"scalar_painter\n{\nname hs\nexpression 0.1*Po.x\n}\n"
			"sphere_geometry\n{\nname base\nradius 1\n}\n"
			// Two SEPARATE displaced geometries: the engine refuses both slots
			// on ONE chunk (mutually exclusive), so the resolver's two edges
			// are exercised on a scene the derive also accepts.
			"displaced_geometry\n{\nname viafunc\nbase_geometry base\ndisplacement d2\n}\n"
			"displaced_geometry\n{\nname viafield\nbase_geometry base\nheight hs\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId d2       = DocFindByName( doc, "piecewise_linear_function2d/d2" );
		const NodeId hs       = DocFindByName( doc, "scalar_painter/hs" );
		const NodeId viafunc  = DocFindByName( doc, "displaced_geometry/viafunc" );
		const NodeId viafield = DocFindByName( doc, "displaced_geometry/viafield" );
		const NodeId pDisp    = DocParamId( doc, viafunc,  "displacement", 0 );
		const NodeId pHeight  = DocParamId( doc, viafield, "height",       0 );
		Check( d2 && hs && viafunc && viafield && pDisp && pHeight,
			"displaced-height-scalar: scene parsed (plf2d d2, scalar_painter hs, both displaced_geometry forms)" );
		Check( HasEdge( g, pDisp, d2 ),
			"displaced-height-scalar: `displacement` still resolves to the Function2D (now via the pipe-based general rule, not a name-list case)" );
		Check( HasEdge( g, pHeight, hs ),
			"displaced-height-scalar: `height` resolves to the scalar_painter through the EXISTING scalar closure (no new special case)" );
	}

	//----------------------------------------------------------------------
	// [displacement-dimension-precise] (2026-09-06) the actual RED-PROOF
	// case for the pipe-based FunctionSubNamespace rule replacing the old
	// `paramName == "displacement"` name list: a same-named Function1D +
	// Function2D pair, exactly [func-precise] above but through
	// `displaced_geometry.displacement`.  This is the ONE scenario that
	// distinguishes the pipe-based dimension-precise resolution from the
	// COARSE `{Painter, Function}` referenceCategories fallback that ALSO
	// landed this workstream (item 1 above) -- widening referenceCategories
	// alone is already enough to find a NON-COLLIDING same-name target (as
	// [displaced-height-scalar] and [painter-decl-func2d] exercise, both
	// with only a single same-named producer in scene), because
	// `piecewise_linear_function` ALSO dual-registers into `(Painter,name)`
	// (review #3a, "plf1d-painter-conflation" above) -- so with NO
	// pipe-based routing, the coarse fallback (`for (rc : referenceCategories)`,
	// Painter checked before Function) finds the 1D producer's
	// Painter-dual-registration FIRST. That is the WRONG target, not "no
	// edge": deleting FunctionSubNamespace's `pd->semantics.pipe ==
	// ParameterPipe::Function2D` line does NOT make this test vacuously
	// pass by finding nothing -- it makes `displacement s` bind the
	// Function1D `s` instead of the Function2D `s`, which the two Checks
	// below catch precisely.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function\n{\nname s\ncp 0 0\ncp 1 1\n}\n"
			"piecewise_linear_function2d\n{\nname s\n}\n"
			"sphere_geometry\n{\nname base\nradius 1\n}\n"
			"displaced_geometry\n{\nname disp\nbase_geometry base\ndisplacement s\n}\n" );
		ReferenceGraph g = BuildReferenceGraph( doc, 0 );
		const NodeId f1    = DocFindByName( doc, "piecewise_linear_function/s" );
		const NodeId f2    = DocFindByName( doc, "piecewise_linear_function2d/s" );
		const NodeId disp  = DocFindByName( doc, "displaced_geometry/disp" );
		const NodeId pDisp = disp ? DocParamId( doc, disp, "displacement", 0 ) : 0;
		Check( f1 && f2 && disp && pDisp,
			"displacement-dimension-precise: scene parsed (plf1d s, plf2d s, displaced_geometry disp)" );
		Check( HasEdge( g, pDisp, f2 ),
			"displacement-dimension-precise: `displacement s` resolves to the Function2D `s`" );
		Check( !HasEdge( g, pDisp, f1 ),
			"displacement-dimension-precise MONEY: ...and NOT the Function1D `s` -- the red-proof case "
			"for the pipe-based FunctionSubNamespace rule (a coarse referenceCategories fallback alone "
			"would bind the wrong one here)" );
	}

	//----------------------------------------------------------------------
	// [displaced-height-rename] the rename half of the case above, on a
	// document WITHOUT a piecewise_linear_function2d -- whose `cp` entries
	// embed Function1D names as String tokens and therefore make DocRename
	// refuse ANY rename in the whole document (review #2).  Here the
	// Function2D side is an `expression_function2d` (a Painter-category chunk
	// that dual-registers into the Function2D manager), so both routes are
	// renameable and each rewrites ONLY its own line.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"expression_function2d\n{\nname fuv\nexpr u*v\n}\n"
			"scalar_painter\n{\nname hs\nexpression 0.1*Po.x\n}\n"
			"sphere_geometry\n{\nname base\nradius 1\n}\n"
			"displaced_geometry\n{\nname viafunc\nbase_geometry base\ndisplacement fuv\n}\n"
			"displaced_geometry\n{\nname viafield\nbase_geometry base\nheight hs\n}\n" );
		const NodeId fuv      = DocFindByName( doc, "expression_function2d/fuv" );
		const NodeId hs       = DocFindByName( doc, "scalar_painter/hs" );
		const NodeId viafunc  = DocFindByName( doc, "displaced_geometry/viafunc" );
		const NodeId viafield = DocFindByName( doc, "displaced_geometry/viafield" );
		Check( fuv && hs && viafunc && viafield,
			"displaced-height-rename: scene parsed (expression_function2d fuv, scalar_painter hs, both displaced_geometry forms)" );

		Document docH = DocRename( doc, hs, "hs2" );
		Check( ParamValueAtOccurrence( DocResolveNodeId( docH, viafield ), "height", 0 ) == "hs2",
			"displaced-height-rename: renaming the scalar_painter REWRITES displaced_geometry.height" );
		Check( ParamValueAtOccurrence( DocResolveNodeId( docH, viafunc ), "displacement", 0 ) == "fuv",
			"displaced-height-rename: ...and leaves the sibling `displacement` line untouched" );

		Document docD = DocRename( doc, fuv, "fuvx" );
		Check( ParamValueAtOccurrence( DocResolveNodeId( docD, viafunc ), "displacement", 0 ) == "fuvx",
			"displaced-height-rename: control -- renaming the Function2D rewrites `displacement`" );
		Check( ParamValueAtOccurrence( DocResolveNodeId( docD, viafield ), "height", 0 ) == "hs",
			"displaced-height-rename: control -- ...and leaves `height` untouched" );
	}

	//----------------------------------------------------------------------
	// [ior-phantom] (workstream #2) ior/film_ior resolve scalar-painter ->
	// colour-painter -> numeric, NEVER a Function (Job::ResolveOrDiagnoseScalar
	// consults no Function manager).  The descriptor over-declared
	// {Painter,Function}, so ior naming a Function-CATEGORY chunk (a plf2d --
	// NOT a colour painter, unlike expression_function2d whose category IS
	// Painter) traced a phantom edge the engine treats as dangling.  Now
	// {Painter}: the phantom is gone.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"piecewise_linear_function2d\n{\nname f\n}\n"   // Function-category, not a colour painter
			"ggx_material\n{\nname m\nior f\n}\n" );
		const NodeId fid  = DocFindByName( doc, "piecewise_linear_function2d/f" );
		const NodeId mid  = DocFindByName( doc, "ggx_material/m" );
		const NodeId mIor = DocParamId( doc, mid, "ior", 0 );
		ReferenceGraph g = BuildReferenceGraph( doc );
		Check( fid && mid && mIor, "ior-phantom: scene parsed (plf2d f + ggx m.ior f)" );
		Check( !HasEdge( g, mIor, fid ), "ior-phantom: ior naming a Function2D produces NO edge (engine never resolves ior via Function)" );
		bool clHasMat = false; for( NodeId n : DocEditClosure( fid, g ) ) if( n == mid ) clHasMat = true;
		Check( !clHasMat, "ior-phantom: editing the Function2D does NOT re-derive the ior material" );
	}

	//----------------------------------------------------------------------
	// [modifier-stack-repeatable-rename] (Phase 2, docs/RELIEF_MODIFIER_DESIGN.md
	// section 4) modifier_stack's `modifier` param is a repeatable Reference on
	// {Modifier}, exactly like standard_shader's `shaderop` on {ShaderOp} -- prove
	// the SAME generic per-occurrence-NodeId machinery that already renames
	// shaderop referrers correctly also covers modifier_stack, with NO Cst.cpp
	// change: ComputeChunkRefs iterates every Param child by (role, occurrence),
	// so each repeated `modifier` line gets its own edge keyed by its OWN
	// DocParamId, and DocRename rewrites each referrer edge at its recorded
	// (chunk, role, occ) independently -- a rename of ONE member therefore
	// rewrites ONLY that occurrence's line, leaving a sibling occurrence naming a
	// DIFFERENT modifier untouched.
	//----------------------------------------------------------------------
	{
		Document doc = ParseToCst(
			"RISE ASCII SCENE 7\n"
			"relief_modifier\n{\nname r1\nheight 0.1\n}\n"
			"glint_modifier\n{\nname g1\n}\n"
			"modifier_stack\n{\nname finish\nmodifier r1\nmodifier g1\n}\n" );

		const NodeId r1Id = DocFindByName( doc, "relief_modifier/r1" );
		const NodeId g1Id = DocFindByName( doc, "glint_modifier/g1" );
		const NodeId stackId = DocFindByName( doc, "modifier_stack/finish" );
		Check( r1Id != 0 && g1Id != 0 && stackId != 0,
		       "modifier-stack-rename: scene parsed (r1, g1, finish{modifier r1, modifier g1})" );

		ReferenceGraph g = BuildReferenceGraph( doc );
		const NodeId occ0 = DocParamId( doc, stackId, "modifier", 0 );
		const NodeId occ1 = DocParamId( doc, stackId, "modifier", 1 );
		Check( HasEdge( g, occ0, r1Id ) && HasEdge( g, occ1, g1Id ),
		       "modifier-stack-rename: BOTH repeatable `modifier` occurrences resolve as graph edges (r1 at occ0, g1 at occ1)" );

		Document docN = DocRename( doc, r1Id, "r1x" );
		ReferenceGraph gN = BuildReferenceGraph( docN );
		Check( gN.stamp != g.stamp, "modifier-stack-rename: renaming r1 moves the graph stamp" );

		NodeRef stackChunk = DocResolveNodeId( docN, stackId );
		Check( stackChunk.get() != 0, "modifier-stack-rename: the stack chunk survives the rename (NodeId preserved, D44)" );
		const std::string v0 = ParamValueAtOccurrence( stackChunk, "modifier", 0 );
		const std::string v1 = ParamValueAtOccurrence( stackChunk, "modifier", 1 );
		Check( v0 == "r1x", "modifier-stack-rename: occurrence 0 (`modifier r1`) IS rewritten to `r1x`" );
		Check( v1 == "g1", "modifier-stack-rename: occurrence 1 (`modifier g1`) is UNCHANGED by renaming r1" );

		// control: renaming g1 instead rewrites ONLY occurrence 1, leaving
		// occurrence 0 (still naming r1) untouched -- proves the rewrite is
		// addressed by occurrence, not "first repeated param wins" or
		// "rewrite every occurrence with this role".
		Document docG = DocRename( doc, g1Id, "g1x" );
		NodeRef stackChunkG = DocResolveNodeId( docG, stackId );
		Check( ParamValueAtOccurrence( stackChunkG, "modifier", 0 ) == "r1",
		       "modifier-stack-rename: control -- renaming g1 leaves occurrence 0 (`r1`) untouched" );
		Check( ParamValueAtOccurrence( stackChunkG, "modifier", 1 ) == "g1x",
		       "modifier-stack-rename: control -- occurrence 1 IS rewritten to `g1x`" );
	}

	//----------------------------------------------------------------------
	// [func2d-registry-invariant] (2026-09-06, the pipe-based-resolver
	// follow-up to [painter-decl-func2d] / [displaced-height-scalar] above)
	// proves the CLAIM those two cases only ever demonstrated on FIVE
	// hardcoded names: that Cst.cpp's FunctionSubNamespace resolves a
	// Function2D-piped parameter through the DECLARATION
	// (`ParameterPipe::Function2D`), not a name list, so a brand-new such
	// parameter needs NO Cst.cpp edit to close correctly. This test walks
	// the LIVE chunk-parser registry (CreateAllChunkParsers -- no hardcoded
	// param list of its own) and, for every Reference parameter any
	// descriptor declares Function2D-piped, builds a minimal one-chunk scene
	// wiring a piecewise_linear_function2d into it and checks the resolver
	// graph connects the edge. Today that is exactly the five parameters
	// this workstream audited (scalar_painter.function2d,
	// function2d_painter.function2d, sdf_geometry.heightfield_function,
	// displaced_geometry.displacement, composite_function2d_painter.child_a
	// and .child_b -- six params, five chunk kinds); the point of walking
	// the registry rather than asserting on those names is that a SIXTH
	// chunk kind declaring a NEW Function2D-piped parameter tomorrow is
	// covered here automatically, with no edit to this test either.
	// ParseToCst does not enforce a chunk's OTHER `required` fields (that is
	// a DeriveToJob/Finalize-time check), so a minimal `name X\n<param>
	// f2dx` block is a fully valid CST chunk for this purpose even when the
	// real chunk (e.g. displaced_geometry) also needs a `base_geometry`.
	//----------------------------------------------------------------------
	{
		const std::vector<ChunkParserEntry> parsers = CreateAllChunkParsers();
		int walked = 0;
		for( size_t e = 0; e < parsers.size(); ++e ) {
			if( !parsers[e].parser ) continue;
			const ChunkDescriptor& d = parsers[e].parser->Describe();
			for( size_t k = 0; k < d.parameters.size(); ++k ) {
				const ParameterDescriptor& p = d.parameters[k];
				if( p.semantics.pipe != ParameterPipe::Function2D ) continue;
				if( p.kind != ValueKind::Reference ) continue;   // no tuple-typed Function2D-pipe param exists today; guard anyway
				++walked;

				const std::string scene =
					std::string( "RISE ASCII SCENE 7\n" ) +
					"piecewise_linear_function2d\n{\nname f2dx\n}\n" +
					d.keyword + "\n{\nname target\n" + p.name + " f2dx\n}\n";
				Document doc = ParseToCst( scene );
				ReferenceGraph g = BuildReferenceGraph( doc, 0 );
				const NodeId f2dx   = DocFindByName( doc, "piecewise_linear_function2d/f2dx" );
				const NodeId target = DocFindByName( doc, d.keyword + "/target" );
				const NodeId pParam = target ? DocParamId( doc, target, p.name, 0 ) : 0;
				const std::string what = "func2d-registry-invariant: " + d.keyword + "." + p.name +
					" (declared ParameterPipe::Function2D) resolves to a piecewise_linear_function2d target";
				Check( f2dx && target && pParam && HasEdge( g, pParam, f2dx ), what.c_str() );
			}
		}
		// Sanity floor: fail loudly if the registry walk itself found nothing (e.g. a future
		// refactor renamed `semantics.pipe` and silently emptied this loop) rather than passing
		// vacuously.
		Check( walked >= 5,
			"func2d-registry-invariant: the registry walk found at least the 5 known Function2D-piped "
			"parameters (would be 0 and pass vacuously if the pipe check itself were broken)" );
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstResolverTest

// ============================================================================
//  Sub-suite: CstStableApplyTest (from CstStableApplyTest.cpp)
// ============================================================================
namespace Suite_CstStableApplyTest {
//////////////////////////////////////////////////////////////////////
//
//  CstStableApplyTest.cpp - slice 3 of docs/agentic-redesign/21-stable-apply-and-
//  resolver.md: STABLE-OBJECT in-place incremental apply.  Objects are re-pointed
//  in place (their address -- which the top-level BVH stores raw -- survives the
//  edit), only non-object entities are recreated, and the TLAS is invalidated only
//  for a genuinely SPATIAL edit.  Locks in (Root A; P1.1/P1.2):
//
//    [re-point]    a value edit keeps every object's ADDRESS stable (re-pointed, not
//                  dropped/recreated) -> the TLAS pointers stay valid (no P1.1 UAF).
//    [non-spatial] a material/painter value edit leaves every object's bbox identical
//                  -> the TLAS is NOT invalidated (spatial generation unchanged): the
//                  "non-spatial edit skips the TLAS" result (P1.2 dissolved).
//    [spatial]     a geometry-extent or object-transform edit changes an object's bbox
//                  -> the TLAS IS invalidated (generation advances).
//    [equivalence] the re-pointed Job is byte-identical (DumpJob) to a fresh full
//                  derive of the edited document (the re-point is correct, not just
//                  address-stable).
//    [removal]     an optional-slot REMOVAL (material/modifier/shader/radiance_map/
//                  interior_medium -> "none") is now APPLIED in place: a re-point cannot
//                  clear a slot the chunk omits, so the apply CLEARS it explicitly
//                  (workstream #3), matching a full derive of the edited doc.
//    [csg]         a csg_object re-points in place too (op / slot / operand-INTERNAL edits); an
//                  operand-REFERENCE change (obja/objb -> a different object) is REFUSED (full derive).
//    [refusals]    an Object chunk that is NEITHER standard_object NOR csg_object falls back
//                  to a full derive (D51: never a silent partial / stale binding).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;
using namespace risequiv;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const char* w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w ); } }
static bool bbeq( const BoundingBox& a, const BoundingBox& b )
{
	return a.ll.x == b.ll.x && a.ll.y == b.ll.y && a.ll.z == b.ll.z
	    && a.ur.x == b.ur.x && a.ur.y == b.ur.y && a.ur.z == b.ur.z;
}

static const char* BASE =
	"RISE ASCII SCENE 7\n"
	"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
	"uniformcolor_painter\n{\nname p2\ncolor 0.2 0.2 0.2\n}\n"
	"lambertian_material\n{\nname m\nreflectance p\n}\n"
	"sphere_geometry\n{\nname g\nradius 1\n}\n"
	"standard_object\n{\nname o\ngeometry g\nmaterial m\nposition 0 0 0\n}\n";

int Run()
{
	std::printf( "CstStableApplyTest -- slice 3 (stable-object in-place apply)\n" );

	// ---- [non-spatial] material reflectance p -> p2: re-point, bbox stable, TLAS kept.
	{
		Document d0 = ParseToCst( BASE );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		IObjectManager* om = j->GetObjects();
		IObjectPriv* oBefore = om->GetItem( "o" );
		const BoundingBox bbBefore = oBefore->getBoundingBox();
		const unsigned long long genBefore = om->GetSpatialStructureGeneration();
		const unsigned int lgBefore = j->GetLightTopologyGeneration();
		const IMaterial* matBefore = oBefore->GetMaterial();

		const NodeId mId = DocFindByName( d0, "lambertian_material/m" );
		Document d1 = DocSetParamValue( d0, mId, "reflectance", 0, "p2" );
		std::vector<NodeId> closure = DocEditClosure( d1, mId );
		std::vector<std::string> di;
		const int applied = DeriveToJobIncremental( d1, *j, closure, &di );

		IObjectPriv* oAfter = om->GetItem( "o" );
		Check( applied == (int)closure.size() && applied > 0, "non-spatial: whole closure applied" );
		Check( oAfter == oBefore, "non-spatial: object RE-POINTED in place (address stable, no UAF)" );
		Check( bbeq( bbBefore, oAfter->getBoundingBox() ), "non-spatial: object bbox unchanged" );
		Check( om->GetSpatialStructureGeneration() == genBefore, "non-spatial: TLAS NOT invalidated (spatial generation unchanged)" );
		const IMaterial* matNow = j->GetMaterials() ? j->GetMaterials()->GetItem( "m" ) : 0;
		Check( matNow != 0 && oAfter->GetMaterial() == matNow, "non-spatial: object re-pointed to the LIVE material m (not dangling at the freed one -- P1.1)" );
		Check( matNow != matBefore, "non-spatial: the material WAS recreated (new address); the stable object re-points to it" );
		Check( j->GetLightTopologyGeneration() == lgBefore, "non-spatial non-emissive: light-gen NOT bumped (no false bump)" );

		Job* jf = new Job(); std::vector<std::string> df; DeriveToJob( d1, *jf, &df );
		Check( DumpJob( *j ) == DumpJob( *jf ), "non-spatial: re-pointed Job == fresh full derive of the edited doc" );
		jf->release(); j->release();
	}

	// ---- [light-gen: emitter REMOVAL] switch object o's material from an emissive
	//      luminaire to a non-emissive material: the object stays (re-pointed) but the
	//      emitter set CHANGED, so light-gen must bump (the post-edit material no longer
	//      emits -- a post-only check would MISS it; red-proven by the wasEmissive fix).
	{
		const std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 1 1 1\n}\n"
			"lambertian_material\n{\nname base\nreflectance p\n}\n"
			"lambertian_luminaire_material\n{\nname lum\nexitance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial lum\nposition 0 0 0\n}\n";
		Document d0 = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		IObjectManager* om = j->GetObjects();
		IObjectPriv* oBefore = om->GetItem( "o" );
		const unsigned int lgBefore = j->GetLightTopologyGeneration();
		const bool emittedBefore = oBefore && oBefore->GetMaterial() && oBefore->GetMaterial()->GetEmitter() != 0;

		const NodeId oId = DocFindByName( d0, "standard_object/o" );
		Document d1 = DocSetParamValue( d0, oId, "material", 0, "base" );
		std::vector<NodeId> closure = DocEditClosure( d1, oId );
		std::vector<std::string> di;
		const int applied = DeriveToJobIncremental( d1, *j, closure, &di );

		IObjectPriv* oAfter = om->GetItem( "o" );
		Check( emittedBefore, "emitter-removal: precondition -- object started emissive" );
		Check( applied > 0 && oAfter == oBefore, "emitter-removal: object re-pointed in place (address stable)" );
		Check( oAfter->GetMaterial() && oAfter->GetMaterial()->GetEmitter() == 0, "emitter-removal: object now bound to the non-emissive material" );
		Check( j->GetLightTopologyGeneration() != lgBefore, "emitter-removal: light-gen BUMPED (pre-edit emission caught -- wasEmissive)" );
		j->release();
	}

	// ---- [light-gen: emitter REMOVAL via slot clear] remove object o's emissive material
	//      (material -> none): the slot is CLEARED in place (workstream #3) so o ends with a null
	//      material and the emitter set CHANGED -> light-gen must bump.  Exercises the clear-loop-
	//      before-invariant-pass path: the post-clear material is null, but the pre-edit
	//      wasEmissive snapshot fires the bump (a removal a post-only check would miss).
	{
		const std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 1 1 1\n}\n"
			"lambertian_luminaire_material\n{\nname lum\nexitance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o\ngeometry g\nmaterial lum\nposition 0 0 0\n}\n";
		Document d0 = ParseToCst( s );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		IObjectManager* om = j->GetObjects();
		IObjectPriv* oBefore = om->GetItem( "o" );
		const unsigned int lgBefore = j->GetLightTopologyGeneration();
		const bool emittedBefore = oBefore && oBefore->GetMaterial() && oBefore->GetMaterial()->GetEmitter() != 0;
		const NodeId oId = DocFindByName( d0, "standard_object/o" );
		Document d1 = DocSetParamValue( d0, oId, "material", 0, "none" );
		std::vector<NodeId> closure = DocEditClosure( d1, oId );
		std::vector<std::string> di;
		const int applied = DeriveToJobIncremental( d1, *j, closure, &di );
		IObjectPriv* oAfter = om->GetItem( "o" );
		Check( emittedBefore, "emitter-removal-clear: precondition -- object started emissive" );
		Check( applied > 0 && oAfter == oBefore, "emitter-removal-clear: object re-pointed in place (address stable)" );
		Check( oAfter && oAfter->GetMaterial() == 0, "emitter-removal-clear: material slot CLEARED (null)" );
		Check( j->GetLightTopologyGeneration() != lgBefore, "emitter-removal-clear: light-gen BUMPED (wasEmissive caught the removal)" );
		j->release();
	}

	// ---- [spatial: geometry] radius 1 -> 2: re-point, bbox CHANGES, TLAS invalidated.
	{
		Document d0 = ParseToCst( BASE );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		IObjectManager* om = j->GetObjects();
		IObjectPriv* oBefore = om->GetItem( "o" );
		const BoundingBox bbBefore = oBefore->getBoundingBox();
		const unsigned long long genBefore = om->GetSpatialStructureGeneration();

		const NodeId gId = DocFindByName( d0, "sphere_geometry/g" );
		Document d1 = DocSetParamValue( d0, gId, "radius", 0, "2" );
		std::vector<NodeId> closure = DocEditClosure( d1, gId );
		std::vector<std::string> di;
		const int applied = DeriveToJobIncremental( d1, *j, closure, &di );

		IObjectPriv* oAfter = om->GetItem( "o" );
		Check( applied == (int)closure.size() && applied > 0, "spatial-geom: whole closure applied" );
		Check( oAfter == oBefore, "spatial-geom: object RE-POINTED in place (address stable)" );
		Check( !bbeq( bbBefore, oAfter->getBoundingBox() ), "spatial-geom: object bbox CHANGED (radius 1->2)" );
		Check( om->GetSpatialStructureGeneration() == genBefore + 1 /* exactly-once; NOTE: generations draw from a PROCESS-WIDE counter (2026-07-16), so this holds only while nothing else constructs an ObjectManager or invalidates spatially between capture and check -- true single-threaded here */, "spatial-geom: TLAS invalidated exactly once" );

		Job* jf = new Job(); std::vector<std::string> df; DeriveToJob( d1, *jf, &df );
		Check( DumpJob( *j ) == DumpJob( *jf ), "spatial-geom: re-pointed Job == fresh full derive" );
		jf->release(); j->release();
	}

	// ---- [spatial: transform] object position 0 0 0 -> 5 0 0: re-point, bbox CHANGES.
	{
		Document d0 = ParseToCst( BASE );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		IObjectManager* om = j->GetObjects();
		IObjectPriv* oBefore = om->GetItem( "o" );
		const BoundingBox bbBefore = oBefore->getBoundingBox();
		const unsigned long long genBefore = om->GetSpatialStructureGeneration();

		const NodeId oId = DocFindByName( d0, "standard_object/o" );
		Document d1 = DocSetParamValue( d0, oId, "position", 0, "5 0 0" );
		std::vector<NodeId> closure = DocEditClosure( d1, oId );
		std::vector<std::string> di;
		const int applied = DeriveToJobIncremental( d1, *j, closure, &di );

		IObjectPriv* oAfter = om->GetItem( "o" );
		Check( applied == (int)closure.size() && applied > 0, "spatial-xform: closure applied" );
		Check( oAfter == oBefore, "spatial-xform: object RE-POINTED in place (address stable)" );
		Check( !bbeq( bbBefore, oAfter->getBoundingBox() ), "spatial-xform: object bbox CHANGED (moved +5 X)" );
		Check( om->GetSpatialStructureGeneration() == genBefore + 1, "spatial-xform: TLAS invalidated exactly once" );

		Job* jf = new Job(); std::vector<std::string> df; DeriveToJob( d1, *jf, &df );
		Check( DumpJob( *j ) == DumpJob( *jf ), "spatial-xform: re-pointed Job == fresh full derive" );
		jf->release(); j->release();
	}

	// ---- [removal applied] material m -> none on object o: the in-place re-point cannot clear a
	//      slot the chunk omits, so the apply CLEARS it explicitly (workstream #3) -> the result
	//      matches a full derive of the edited doc (material "none" -> a null material slot).
	{
		Document d0 = ParseToCst( BASE );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		const NodeId oId = DocFindByName( d0, "standard_object/o" );
		Document d1 = DocSetParamValue( d0, oId, "material", 0, "none" );
		std::vector<NodeId> closure = DocEditClosure( d1, oId );
		std::vector<std::string> di;
		const int applied = DeriveToJobIncremental( d1, *j, closure, &di );
		Job* jf = new Job(); std::vector<std::string> df; DeriveToJob( d1, *jf, &df );
		Check( applied >= 1, "removal: material -> none now APPLIES in place (clears the slot; workstream #3)" );
		Check( DumpJob( *j ) == DumpJob( *jf ), "removal: incremental == full derive of the edited doc" );
		IObjectPriv* oRm = j->GetObjects() ? j->GetObjects()->GetItem( "o" ) : 0;
		Check( oRm && oRm->GetMaterial() == 0, "removal: material slot CLEARED (null), matching the full derive" );
		jf->release(); j->release();
	}

	// ---- [csg re-point] csg_object is now re-pointed IN PLACE (workstream #3): AddCSGObject repoint
	//      re-points op (SetOperation) + slots + the SAME operands (AssignObjects).  An operand-
	//      REFERENCE change (obja/objb -> a different object) is REFUSED (re-binding would un-hide a
	//      possibly-shared dropped operand).  The cases below cover the applied edits + the refusals.
	const std::string csgScene =
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
		"uniformcolor_painter\n{\nname p2\ncolor 0.1 0.2 0.3\n}\n"
		"lambertian_material\n{\nname m\nreflectance p\n}\n"
		"lambertian_material\n{\nname m2\nreflectance p2\n}\n"
		"sphere_geometry\n{\nname g\nradius 1\n}\n"
		"standard_object\n{\nname o1\ngeometry g\nmaterial m\nposition -1 0 0\n}\n"
		"standard_object\n{\nname o2\ngeometry g\nmaterial m\nposition 1 0 0\n}\n"
		"standard_object\n{\nname o3\ngeometry g\nmaterial m\nposition 0 2 0\n}\n"
		"csg_object\n{\nname c\nobja o1\nobjb o2\noperation union\nmaterial m\n}\n";
	{   // [csg apply] unchanged closure -> applies in place, idempotent (was REFUSED pre-#3)
		Document d0 = ParseToCst( csgScene );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		const std::string before = DumpJob( *j );
		const NodeId cId = DocFindByName( d0, "csg_object/c" );
		std::vector<NodeId> closure; closure.push_back( cId );
		std::vector<std::string> di; const int applied = DeriveToJobIncremental( d0, *j, closure, &di );
		Check( cId != 0 && applied >= 1, "csg: csg_object closure now APPLIES in place (re-pointed; workstream #3)" );
		Check( DumpJob( *j ) == before, "csg: re-applying the unchanged closure is idempotent" );
		j->release();
	}
	{   // [csg op-change] union -> subtraction: SetOperation re-sets the op (subtraction excludes
	    //   operand B, so the CSG bbox SHRINKS -- observable in DumpJob; a no-op SetOperation would FAIL)
		Document d0 = ParseToCst( csgScene );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		const NodeId cId = DocFindByName( d0, "csg_object/c" );
		Document d1 = DocSetParamValue( d0, cId, "operation", 0, "subtraction" );
		std::vector<NodeId> closure; closure.push_back( cId );
		std::vector<std::string> di; const int applied = DeriveToJobIncremental( d1, *j, closure, &di );
		Job* jf = new Job(); std::vector<std::string> df; DeriveToJob( d1, *jf, &df );
		Check( applied >= 1, "csg op-change: applies in place" );
		Check( DumpJob( *j ) == DumpJob( *jf ), "csg op-change: incremental == full derive (SetOperation + bbox)" );
		jf->release(); j->release();
	}
	{   // [csg operand-ref refused] (review #3c) obja o1 -> o3 is an operand-REFERENCE change:
		//   re-binding (AssignObjects) un-hides the dropped operand, which DIVERGES from a full derive
		//   if that operand is shared with another CSG.  So an operand-ref change is REFUSED -> full
		//   derive (op / slot / operand-INTERNAL edits keep the same operand pointer and stay incremental).
		Document d0 = ParseToCst( csgScene );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		const std::string before = DumpJob( *j );
		const NodeId cId = DocFindByName( d0, "csg_object/c" );
		Document d1 = DocSetParamValue( d0, cId, "obja", 0, "o3" );
		std::vector<NodeId> closure; closure.push_back( cId );
		std::vector<std::string> di; const int applied = DeriveToJobIncremental( d1, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "csg operand-ref change: REFUSED -> full derive (would un-hide a possibly-shared operand)" );
		Check( DumpJob( *j ) == before, "csg operand-ref change: refusal mutated NOTHING" );
		j->release();
	}
	{   // [csg shared-operand-ref refused] (review #3c -- the canonical bug case) two CSGs SHARE
		//   operand o2; dropping it from c (objb o2 -> o3) would un-hide o2 even though c2 still uses
		//   it (a full derive keeps it hidden).  The operand-ref refusal protects this -> full derive.
		const std::string shared =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\nname p\ncolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\nname m\nreflectance p\n}\n"
			"sphere_geometry\n{\nname g\nradius 1\n}\n"
			"standard_object\n{\nname o1\ngeometry g\nmaterial m\nposition -1 0 0\n}\n"
			"standard_object\n{\nname o2\ngeometry g\nmaterial m\nposition 1 0 0\n}\n"
			"standard_object\n{\nname o3\ngeometry g\nmaterial m\nposition 0 2 0\n}\n"
			"csg_object\n{\nname c\nobja o1\nobjb o2\noperation union\nmaterial m\n}\n"
			"csg_object\n{\nname c2\nobja o3\nobjb o2\noperation union\nmaterial m\n}\n";   // o2 SHARED
		Document d0 = ParseToCst( shared );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		const std::string before = DumpJob( *j );
		const NodeId cId = DocFindByName( d0, "csg_object/c" );
		Document d1 = DocSetParamValue( d0, cId, "objb", 0, "o3" );   // drop the SHARED operand o2 from c
		std::vector<NodeId> closure; closure.push_back( cId );
		std::vector<std::string> di; const int applied = DeriveToJobIncremental( d1, *j, closure, &di );
		Check( applied == 0 && !di.empty(), "csg shared-operand-ref: REFUSED (re-bind would un-hide o2, still c2's operand)" );
		Check( DumpJob( *j ) == before, "csg shared-operand-ref: refusal mutated NOTHING" );
		j->release();
	}
	{   // [csg operand-internal] o1.material m -> m2: editing an OPERAND pulls the parent CSG into the
		//   closure (obja edge); o1 re-pointed in place (address stable), CSG re-binds the same operand
		Document d0 = ParseToCst( csgScene );
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		const NodeId o1Id = DocFindByName( d0, "standard_object/o1" );
		Document d1 = DocSetParamValue( d0, o1Id, "material", 0, "m2" );
		std::vector<NodeId> closure = DocEditClosure( d1, o1Id );
		std::vector<std::string> di; const int applied = DeriveToJobIncremental( d1, *j, closure, &di );
		Job* jf = new Job(); std::vector<std::string> df; DeriveToJob( d1, *jf, &df );
		Check( closure.size() >= 2 && applied >= 2, "csg operand-internal: o1 + parent CSG both in the closure and applied" );
		Check( DumpJob( *j ) == DumpJob( *jf ), "csg operand-internal: incremental == full derive" );
		jf->release(); j->release();
	}

	// ---- [matrix->Euler re-point] (review P1.1) re-pointing an object from MATRIX form to
	//      EULER form must NOT compose the stale stacked matrix with the new component
	//      transform.  Not reachable via the value-edit incremental (it needs a structural
	//      matrix->Euler change), so exercise the engine re-point path directly.
	{
		Document d0 = ParseToCst( BASE );   // object o, sphere g radius 1, material m, position 0 0 0
		Job* j = new Job(); std::vector<std::string> d; DeriveToJob( d0, *j, &d );
		IObjectManager* om = j->GetObjects();
		j->SetIncrementalRepointMode( true );
		RadianceMapConfig rmc;               // name == "none"
		double z3[3] = { 0, 0, 0 }, one3[3] = { 1, 1, 1 };
		// Re-point o with a MATRIX that translates +10 in X (column-major: element 12 = tx).
		double mtx[16] = { 1,0,0,0,  0,1,0,0,  0,0,1,0,  10,0,0,1 };
		j->AddObjectMatrix( "o", "g", "m", 0, 0, rmc, mtx, true, true );
		const BoundingBox bbMatrix = om->GetItem( "o" )->getBoundingBox();
		// Now re-point o with EULER position (5,0,0): the stale [translate(10)] on the
		// stack must be CLEARED, giving x~5 -- NOT composed to x~15.
		double pos5[3] = { 5, 0, 0 };
		j->AddObject( "o", "g", "m", 0, 0, rmc, pos5, z3, one3, true, true );
		j->SetIncrementalRepointMode( false );
		const BoundingBox bbEuler = om->GetItem( "o" )->getBoundingBox();
		const double cxMatrix = ( bbMatrix.ll.x + bbMatrix.ur.x ) * 0.5;
		const double cxEuler  = ( bbEuler.ll.x  + bbEuler.ur.x  ) * 0.5;
		Check( cxMatrix > 9.0 && cxMatrix < 11.0, "matrix->Euler: matrix form placed o at x~10" );
		Check( cxEuler > 4.0 && cxEuler < 6.0, "matrix->Euler: Euler re-point places o at x~5 (stale matrix CLEARED, not composed to ~15; review P1.1)" );
		j->release();
	}

	std::printf( "%d passed, %d failed.\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CstStableApplyTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "CstDeriveGoldenTest") == 0) {
		++ran;
		std::printf("\n--- [CstDeriveGoldenTest] ---\n");
		const int rc = Suite_CstDeriveGoldenTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstDeriveGoldenTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstDeriveContractsTest") == 0) {
		++ran;
		std::printf("\n--- [CstDeriveContractsTest] ---\n");
		const int rc = Suite_CstDeriveContractsTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstDeriveContractsTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstResolverTest") == 0) {
		++ran;
		std::printf("\n--- [CstResolverTest] ---\n");
		const int rc = Suite_CstResolverTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstResolverTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CstStableApplyTest") == 0) {
		++ran;
		std::printf("\n--- [CstStableApplyTest] ---\n");
		const int rc = Suite_CstStableApplyTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CstStableApplyTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== CstDeriveAndResolverSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
