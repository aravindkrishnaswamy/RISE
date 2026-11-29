//////////////////////////////////////////////////////////////////////
//
//  DeprecationContractSuiteTest.cpp
//  Consolidated deprecated material warning and deprecated parameter contract tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Agent/SchemaGen.h"
#include "../src/Library/SceneEditor/ChunkDescriptorRegistry.h"
#include "../src/Library/Parsers/ChunkDescriptor.h"
#include "../src/Library/Parsers/ChunkParserRegistry.h"
#include "../src/Library/Interfaces/ILogPriv.h"
#include "../src/Library/Interfaces/ILogPrinter.h"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "CstRenderEquivalence.h"      // Job
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "TestTempDir.h"
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif
#include "../src/Library/Job.h"
#include "../src/Library/Agent/AgentSession.h"
#include <memory>

// ============================================================================
//  Sub-suite: DeprecatedMaterialWarningTest (from DeprecatedMaterialWarningTest.cpp)
// ============================================================================
namespace Suite_DeprecatedMaterialWarningTest {
//////////////////////////////////////////////////////////////////////
//
//  DeprecatedMaterialWarningTest.cpp - DL-323 follow-through
//    (debt-deprecate, 2026-10-02): the legacy non-physically-based
//    material chunks are DEPRECATED (not retrofitted) -- they keep
//    parsing, deriving and rendering exactly as before, and a scene load
//    logs ONE warning per deprecated chunk TYPE naming the modern
//    replacement.
//
//  What it pins
//  ------------
//    [registry]  legacy-deprecation Phase 1 (2026-10-09): the FROZEN set
//                (legacy, unsupported -- the seven legacy BRDF materials
//                promoted, plus the shader-op pipeline, photon maps, MLT,
//                composite, ...) and the DEPRECATED-only set are exactly
//                kLegacyTierTable's; frozen implies deprecated; each
//                carries a non-empty replacement hint (the seven materials'
//                name a registered SUPPORTED material keyword); their
//                descriptions are prefixed so every consumer of
//                `description` shows the notice.  translucent, the SSS
//                materials, the research skin models, datadriven, bezier
//                patch, the delta lights and pathtracing_shaderop are NOT
//                flagged.
//    [warn]      DeriveToJob called with warnDeprecated=true (only
//                Job::LoadAsciiSceneViaCst does) logs exactly ONE eLog_Warning per
//                deprecated keyword per derive (two schlick chunks -> one
//                warning that says "2 chunk(s)"), none for modern chunks,
//                and the deprecation never becomes a derive diagnostic
//                (the load still succeeds with zero diagnostics).  A
//                second derive on a fresh Job warns again (per LOAD).
//    [schema]    the agent's read_schema JSON carries
//                `"deprecated":true` + `"replacement"` for a deprecated
//                chunk and neither for a modern one.
//    [identity]  the chunk still derives into a real material (the
//                Job's material manager holds it) -- deprecation changed
//                no behaviour.  The bit-identical-render proof is
//                DeprecatedMaterialRenderIdentityTest.
//
//  Author: Claude (Sonnet 5.5)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); } }

//! Records (severity, text) of every message containing "DEPRECATED" or "UNSUPPORTED" (frozen).
class DeprecationLog : public virtual RISE::ILogPrinter, public virtual RISE::Implementation::Reference
{
public:
	DeprecationLog() {}
	void Print( const RISE::LogEvent& event ) override
	{
		const std::string msg( event.szMessage );
		if( msg.find( "DEPRECATED" ) != std::string::npos || msg.find( "UNSUPPORTED" ) != std::string::npos ) {
			std::lock_guard<std::mutex> lk( mMutex );
			mMsgs.push_back( msg );
			mTypes.push_back( event.eType );
		}
	}
	void Flush() override {}
	void Reset() { std::lock_guard<std::mutex> lk( mMutex ); mMsgs.clear(); mTypes.clear(); }
	//! Number of captured messages mentioning `needle`.
	int Count( const std::string& needle ) const
	{
		std::lock_guard<std::mutex> lk( mMutex );
		int n = 0;
		for( const std::string& m : mMsgs ) if( m.find( needle ) != std::string::npos ) ++n;
		return n;
	}
	size_t Total() const { std::lock_guard<std::mutex> lk( mMutex ); return mMsgs.size(); }
	//! First captured message mentioning `needle` ("" if none).
	std::string First( const std::string& needle ) const
	{
		std::lock_guard<std::mutex> lk( mMutex );
		for( const std::string& m : mMsgs ) if( m.find( needle ) != std::string::npos ) return m;
		return std::string();
	}
	bool AllWarnings() const
	{
		std::lock_guard<std::mutex> lk( mMutex );
		if( mTypes.empty() ) return false;
		for( RISE::LOG_ENUM t : mTypes ) if( t != RISE::eLog_Warning ) return false;
		return true;
	}
protected:
	~DeprecationLog() override {}
private:
	mutable std::mutex mMutex;
	std::vector<std::string> mMsgs;
	std::vector<RISE::LOG_ENUM> mTypes;
};

static const std::string HDR = "RISE ASCII SCENE 7\n";

static std::string Scene( const std::string& body ) { return HDR +
	"uniformcolor_painter\n{\nname pnt\ncolor 0.5 0.5 0.5\n}\n"
	"uniformcolor_painter\n{\nname pnt_t\ncolor 0.3 0.3 0.3\n}\n" + body; }

int Run()
{
	std::printf( "DeprecatedMaterialWarningTest (DL-323 follow-through + legacy Phase 1 tiers)\n" );

	//----------------------------------------------------------------------
	// [registry] structural deprecation/frozen invariants across every descriptor
	//----------------------------------------------------------------------
	std::printf( "[registry] structural deprecation and frozen invariants across all registered chunks\n" );
	size_t frozenCount = 0, deprecatedOnlyCount = 0, deprecatedMaterialCount = 0;
	for( const RISE::ChunkParserEntry& e : RISE::CreateAllChunkParsers() ) {
		const ChunkDescriptor& d = e.parser->Describe();
		if( d.frozen ) {
			++frozenCount;
			Check( d.deprecated, e.keyword + ": frozen implies deprecated" );
			Check( d.description.compare( 0, 19, "LEGACY, UNSUPPORTED" ) == 0, e.keyword + ": frozen description is prefixed with the notice" );
		} else if( d.deprecated ) {
			++deprecatedOnlyCount;
			Check( d.description.compare( 0, 10, "DEPRECATED" ) == 0, e.keyword + ": description is prefixed with the notice" );
		} else {
			Check( d.replacement.empty(), e.keyword + ": a supported chunk carries no replacement hint" );
		}
		if( d.deprecated ) {
			Check( !d.replacement.empty(), e.keyword + ": has a replacement hint" );
			if( d.category == ChunkCategory::Material ) {
				++deprecatedMaterialCount;
				// The hint must name a registered, SUPPORTED Material keyword.
				bool names = false;
				for( const String& m : AllKeywordsForCategory( ChunkCategory::Material ) ) {
					const ChunkDescriptor* md = DescriptorForKeyword( m );
					if( md && !md->deprecated && d.replacement.find( m.c_str() ) != std::string::npos ) { names = true; break; }
				}
				Check( names, e.keyword + ": replacement hint names a registered supported material keyword" );
			}
		}
	}
	Check( frozenCount > 0 && deprecatedOnlyCount > 0 && deprecatedMaterialCount > 0,
		"registry classifies frozen, deprecated-only, and legacy material chunks" );
	Check( RISE::DeprecatedChunkAliasReplacement( "mis_pathtracing_shaderop" ) != nullptr, "the mis_pathtracing_shaderop alias is deprecated by dispatch keyword" );
	Check( RISE::DeprecatedChunkAliasReplacement( "pathtracing_shaderop" ) == nullptr, "pathtracing_shaderop (infrastructure) is not" );
	// Representative anchors: legacy vs supported tiers.
	{
		const ChunkDescriptor* ct = DescriptorForKeyword( String( "cooktorrance_material" ) );
		const ChunkDescriptor* amb = DescriptorForKeyword( String( "ambient_light" ) );
		Check( ct && ct->frozen && ct->deprecated, "cooktorrance_material is frozen+deprecated" );
		Check( amb && amb->deprecated && !amb->frozen, "ambient_light is deprecated-only" );
	}
	for( const char* kw : { "ggx_material", "translucent_material", "coated_material",
	                        "pathtracing_pel_rasterizer", "bdpt_pel_rasterizer", "vcm_pel_rasterizer" } ) {
		const ChunkDescriptor* d = DescriptorForKeyword( String( kw ) );
		Check( d && !d->deprecated && !d->frozen, std::string( kw ) + ": SUPPORTED (neither deprecated nor frozen)" );
	}

	//----------------------------------------------------------------------
	// [warn] one warning per deprecated type per derive; never a diagnostic
	//----------------------------------------------------------------------
	std::printf( "[warn] DeriveToJob logs ONE warning per deprecated chunk type per load\n" );
	DeprecationLog* log = new DeprecationLog();
	RISE::GlobalLogPriv()->AddPrinter( log );
	log->release();   // AddPrinter addref'd; the log keeps it alive for the process

	const std::string mixed = Scene(
		"schlick_material\n{\nname s1\nrd pnt\nrs pnt\nroughness 0.2\n}\n"
		"schlick_material\n{\nname s2\nrd pnt\nrs pnt\nroughness 0.3\n}\n"
		"cooktorrance_material\n{\nname ct\nrd pnt\nrs pnt\nfacets 0.2\n}\n"
		"polished_material\n{\nname pm\nreflectance pnt\ntau 0.9\nior 1.5\n}\n"
		"ggx_material\n{\nname gg\nrd pnt\nrs pnt\nalphax 0.2\nalphay 0.2\n}\n"
		"translucent_material\n{\nname tr\nref pnt\ntau pnt_t\n}\n"
		"lambertian_material\n{\nname lb\nreflectance pnt\n}\n"
		"ambient_light\n{\nname amb\npower 0.1\ncolor 1 1 1\n}\n"
		"mis_pathtracing_shaderop\n{\nname ptop\n}\n" );

	for( int load = 0; load < 2; ++load ) {
		log->Reset();
		Job* j = new Job();
		std::vector<std::string> diags;
		Document d = ParseToCst( mixed );
		const int n = DeriveToJob( d, *j, &diags, nullptr, nullptr, /*warnDeprecated=*/true );
		const std::string tag = std::string( "load " ) + std::to_string( load + 1 ) + ": ";
		Check( n > 0 && diags.empty(), tag + "the scene loads cleanly with ZERO derive diagnostics (a deprecation is not a failure)" );
		Check( log->Count( "`schlick_material` is LEGACY and UNSUPPORTED" ) == 1, tag + "schlick_material (2 chunks) warns exactly once" );
		Check( log->First( "`schlick_material` is LEGACY and UNSUPPORTED" ).find( "2 chunk(s)" ) != std::string::npos, tag + "...and the warning counts both chunks" );
		Check( log->Count( "`cooktorrance_material` is LEGACY and UNSUPPORTED" ) == 1, tag + "cooktorrance_material warns exactly once" );
		Check( log->Count( "`polished_material` is LEGACY and UNSUPPORTED" ) == 1, tag + "polished_material warns exactly once" );
		Check( log->Count( "`ambient_light` is DEPRECATED" ) == 1, tag + "ambient_light (deprecated, not frozen) warns exactly once" );
		Check( log->Count( "`mis_pathtracing_shaderop` is DEPRECATED" ) == 1, tag + "the mis_pathtracing_shaderop alias warns by its own keyword" );
		Check( log->Count( "`pathtracing_shaderop` is" ) == 0, tag + "...and never as the supported pathtracing_shaderop" );
		Check( log->Total() == 5, tag + "exactly five legacy messages in total (no warning for ggx / translucent / lambertian)" );
		Check( log->AllWarnings(), tag + "every deprecation message is severity eLog_Warning" );
		Check( log->First( "`cooktorrance_material` is LEGACY and UNSUPPORTED" ).find( "ggx_material" ) != std::string::npos, tag + "the cooktorrance warning names ggx_material" );
		Check( log->First( "`polished_material` is LEGACY and UNSUPPORTED" ).find( "coated_material" ) != std::string::npos, tag + "the polished warning names coated_material" );
		// [identity] deprecation changed no behaviour: every chunk is a real, resolvable material.
		Check( j->GetMaterials()->GetItem( "s1" ) != nullptr && j->GetMaterials()->GetItem( "ct" ) != nullptr
			&& j->GetMaterials()->GetItem( "pm" ) != nullptr, tag + "the deprecated chunks still derive into real materials" );
		j->release();
	}

	// Only a REAL scene load warns.  A staging / dry-run / gate / re-derive (every other DeriveToJob caller:
	// the agent's throwaway-Job derives, Job::DeriveEditedCstDocument_, the full re-derives) passes the default
	// warnDeprecated = false and must stay silent, or the notice repeats on every agent edit.
	log->Reset();
	{
		Job* j = new Job();
		std::vector<std::string> diags;
		Document d = ParseToCst( mixed );
		const int n = DeriveToJob( d, *j, &diags );   // the default: a staging / dry-run derive
		Check( n > 0 && diags.empty(), "[staging] a default DeriveToJob of a deprecated-chunk scene derives cleanly" );
		Check( log->Total() == 0, "[staging] ...and logs NO deprecation message (warnDeprecated defaults off)" );
		j->release();
	}
	{
		// ...while the real load entry point still warns, once per type.
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
		const std::string path = dir + "deprecated_material_warning_" + std::to_string( (long)::getpid() ) + ".RISEscene";
		{ std::ofstream o( path.c_str(), std::ios::binary ); o << mixed; }
		Job* j = new Job();
		log->Reset();
		const bool ok = j->LoadAsciiSceneViaCst( path.c_str() );
		std::remove( path.c_str() );
		Check( ok, "[load] Job::LoadAsciiSceneViaCst of the deprecated-chunk scene succeeds" );
		Check( log->Count( "`schlick_material` is LEGACY and UNSUPPORTED" ) == 1 && log->Count( "`cooktorrance_material` is LEGACY and UNSUPPORTED" ) == 1
			&& log->Count( "`polished_material` is LEGACY and UNSUPPORTED" ) == 1 && log->Total() == 5,
			"[load] a real scene load warns exactly once per deprecated type" );
		// A later staging derive on the SAME loaded Job's document is still silent (the notice was given at load).
		log->Reset();
		Job* j2 = new Job();
		std::vector<std::string> diags2;
		Document d2 = ParseToCst( mixed );
		DeriveToJob( d2, *j2, &diags2 );
		Check( log->Total() == 0, "[load] a staging derive after the load stays silent" );
		j2->release();
		j->release();
	}

	log->Reset();
	{
		Job* j = new Job();
		std::vector<std::string> diags;
		Document d = ParseToCst( Scene(
			"ggx_material\n{\nname gg\nrd pnt\nrs pnt\nalphax 0.2\nalphay 0.2\n}\n"
			"translucent_material\n{\nname tr\nref pnt\ntau pnt_t\n}\n" ) );
		const int n = DeriveToJob( d, *j, &diags, nullptr, nullptr, true );
		Check( n > 0 && diags.empty(), "a scene of modern + no-replacement chunks loads cleanly" );
		Check( log->Total() == 0, "...and logs no deprecation message at all" );
		j->release();
	}

	//----------------------------------------------------------------------
	// [object-rmap] legacy-deprecation Phase 2 slice B1: a per-OBJECT
	// radiance_map is honoured only by the frozen legacy chain, so a scene that
	// sets one under a supported rasterizer gets ONE warning naming it (and the
	// rasterizer that ignores it); under a legacy pixel rasterizer, or with no
	// object map, nothing.  The derive itself is unchanged.
	//----------------------------------------------------------------------
	std::printf( "[object-rmap] per-object radiance_map under a supported rasterizer warns once\n" );
	{
		const std::string objs =
			"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n"
			"lambertian_material\n{\nname lb\nreflectance pnt\n}\n"
			"sphere_geometry\n{\nname sg\nradius 1\n}\n"
			"standard_object\n{\nname o1\ngeometry sg\nmaterial lb\nradiance_map pnt\n}\n"
			"standard_object\n{\nname o2\ngeometry sg\nmaterial lb\nradiance_map pnt\n}\n"
			"standard_object\n{\nname o3\ngeometry sg\nmaterial lb\n}\n";
		const char* needle = "set their own `radiance_map`";
		struct Case { const char* raster; bool rmaps; int expect; const char* what; };
		const Case cases[] = {
			{ "pathtracing_pel_rasterizer\n{\n}\n", true,  1, "PT + two object maps: one warning" },
			{ "vcm_pel_rasterizer\n{\n}\n",         true,  1, "VCM + object maps: one warning" },
			{ "pixelpel_rasterizer\n{\n}\n",        true,  0, "the legacy chain honours them: no object-map warning" },
			{ "pathtracing_pel_rasterizer\n{\n}\n", false, 0, "no object map: no warning" },
			// P2-1 (slice-B1 final review): non-rasterizer chunks of the Rasterizer
			// category must not count as a modern rasterizer, a rasterizer-level map is
			// supported, and the LAST declared rasterizer is the active one.
			{ "pixelpel_rasterizer\n{\n}\nlight_rr_threshold\n{\nthreshold 0.5\n}\n"
			  "file_rasterizeroutput\n{\npattern rendered/x\ntype PNG\n}\n",
			  true,  0, "legacy scene with light_rr_threshold / file_rasterizeroutput: no warning" },
			{ "pathtracing_pel_rasterizer\n{\nradiance_map pnt\n}\n", false, 0,
			  "only the rasterizer-level radiance_map: no warning" },
			{ "pathtracing_pel_rasterizer\n{\n}\npixelpel_rasterizer\n{\n}\n", true, 0,
			  "last declared (active) rasterizer is legacy: no warning" },
			{ "pixelpel_rasterizer\n{\n}\nvcm_pel_rasterizer\n{\n}\n", true, 1,
			  "last declared (active) rasterizer is VCM: one warning" },
		};
		for( const Case& c : cases ) {
			std::string body = objs;
			if( !c.rmaps ) {
				size_t at;
				while( ( at = body.find( "radiance_map pnt\n" ) ) != std::string::npos ) body.erase( at, 17 );
			}
			log->Reset();
			Job* j = new Job();
			std::vector<std::string> diags;
			Document d = ParseToCst( Scene( body + c.raster ) );
			const int n = DeriveToJob( d, *j, &diags, nullptr, nullptr, true );
			Check( n > 0 && diags.empty(), std::string( "[object-rmap] " ) + c.what + ": derives cleanly" );
			Check( log->Count( needle ) == c.expect, std::string( "[object-rmap] " ) + c.what );
			if( c.expect ) {
				const std::string m = log->First( needle );
				Check( m.find( "2 object(s)" ) != std::string::npos && m.find( "`o1`" ) != std::string::npos,
					std::string( "[object-rmap] " ) + c.what + ": counts both objects and names the first" );
				const std::string rs( c.raster );
				const size_t lastKw = rs.rfind( "_rasterizer\n{" );
				const size_t kwStart = rs.rfind( '\n', lastKw ) == std::string::npos ? 0 : rs.rfind( '\n', lastKw ) + 1;
				Check( m.find( "`" + rs.substr( kwStart, lastKw + 11 - kwStart ) + "`" ) != std::string::npos,
					std::string( "[object-rmap] " ) + c.what + ": names the rasterizer that ignores it" );
			}
			j->release();
		}
	}

	//----------------------------------------------------------------------
	// [schema] the agent's read_schema surface
	//----------------------------------------------------------------------
	std::printf( "[schema] read_schema carries the deprecation\n" );
	{
		const std::string ct = RISE::Agent::SchemaGenForChunk( "cooktorrance_material" );
		Check( ct.find( "\"deprecated\":true" ) != std::string::npos, "cooktorrance_material schema has \"deprecated\":true" );
		Check( ct.find( "\"replacement\":\"ggx_material" ) != std::string::npos, "...and a replacement hint starting at ggx_material" );
		const std::string gg = RISE::Agent::SchemaGenForChunk( "ggx_material" );
		Check( gg.find( "\"deprecated\":true" ) == std::string::npos && gg.find( "\"replacement\"" ) == std::string::npos,
			"ggx_material schema carries neither key" );
		Check( ct.find( "\"frozen\":true" ) != std::string::npos, "cooktorrance_material (promoted) schema has \"frozen\":true" );
		const std::string pp = RISE::Agent::SchemaGenForChunk( "pixelpel_rasterizer" );
		Check( pp.find( "\"frozen\":true" ) != std::string::npos && pp.find( "\"deprecated\":true" ) != std::string::npos,
			"pixelpel_rasterizer schema is frozen (and deprecated)" );
		const std::string am = RISE::Agent::SchemaGenForChunk( "ambient_light" );
		Check( am.find( "\"deprecated\":true" ) != std::string::npos && am.find( "\"frozen\"" ) == std::string::npos,
			"ambient_light schema is deprecated but NOT frozen" );
		Check( gg.find( "\"frozen\"" ) == std::string::npos, "ggx_material schema is not frozen" );
		const std::string tr = RISE::Agent::SchemaGenForChunk( "translucent_material" );
		Check( tr.find( "\"deprecated\":true" ) == std::string::npos, "translucent_material (no replacement) schema is not flagged" );
	}

	std::printf( "%d passed, %d failed\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

} // namespace Suite_DeprecatedMaterialWarningTest

// ============================================================================
//  Sub-suite: DeprecatedParameterTest (from DeprecatedParameterTest.cpp)
// ============================================================================
namespace Suite_DeprecatedParameterTest {
//////////////////////////////////////////////////////////////////////
//
//  DeprecatedParameterTest.cpp - Legacy-deprecation Phase 1 deferred
//    (docs/LEGACY_DEPRECATION_ASSESSMENT.md §10.1): parameter-level
//    ParameterDescriptor::deprecated flag, wired like the chunk-level
//    one: one warning per load, read_schema reports it, and the agent
//    refuses to insert it. Applied to the frozen per-object
//    radiance_map parameter.
//
//  Author: Gemini
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Cst;
using namespace RISE::Agent;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w ) { if( c ) ++g_pass; else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); } }

static const ParameterDescriptor* FindParam( const ChunkDescriptor& d, const std::string& name )
{
	for( const auto& p : d.parameters ) {
		if( p.name == name ) return &p;
	}
	return nullptr;
}

static std::string TempPath( const char* name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir.back() != '/' ) dir += '/';
	return dir + name;
}

static Job* LoadScene( const char* text, const std::string& path )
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

int Run()
{
	std::printf( "=== DeprecatedParameterTest ===\n" );

	// 1. Descriptor check
	std::printf( "[descriptor] ParameterDescriptor::deprecated flag on per-object radiance_map\n" );
	{
		const ChunkDescriptor* so = RISE::DescriptorForKeyword( String( "standard_object" ) );
		Check( so != nullptr, "standard_object descriptor exists" );
		if( so ) {
			const ParameterDescriptor* p = FindParam( *so, "radiance_map" );
			Check( p != nullptr, "standard_object has radiance_map parameter" );
			Check( p && p->deprecated, "standard_object.radiance_map is marked deprecated" );
			Check( p && p->replacement.find( "radiance_map" ) != std::string::npos, "standard_object.radiance_map has replacement hint" );
			const ParameterDescriptor* mat = FindParam( *so, "material" );
			Check( mat && !mat->deprecated, "standard_object.material is NOT deprecated" );
		}

		const ChunkDescriptor* csg = RISE::DescriptorForKeyword( String( "csg_object" ) );
		Check( csg != nullptr, "csg_object descriptor exists" );
		if( csg ) {
			const ParameterDescriptor* p = FindParam( *csg, "radiance_map" );
			Check( p != nullptr, "csg_object has radiance_map parameter" );
			Check( p && p->deprecated, "csg_object.radiance_map is marked deprecated" );
			Check( p && p->replacement.find( "radiance_map" ) != std::string::npos, "csg_object.radiance_map has replacement hint" );
		}

		const ChunkDescriptor* r = RISE::DescriptorForKeyword( String( "pathtracing_pel_rasterizer" ) );
		Check( r != nullptr, "pathtracing_pel_rasterizer descriptor exists" );
		if( r ) {
			const ParameterDescriptor* p = FindParam( *r, "radiance_map" );
			Check( p != nullptr, "pathtracing_pel_rasterizer has radiance_map parameter" );
			Check( p && !p->deprecated, "rasterizer radiance_map is NOT deprecated" );
		}
	}

	// 2. Schema check (read_schema)
	std::printf( "[schema] read_schema reports deprecated parameter and replacement\n" );
	{
		const std::string soSchema = SchemaGenForChunk( "standard_object" );
		Check( soSchema.find( "\"radiance_map\":" ) != std::string::npos, "standard_object schema mentions radiance_map" );
		// Check that radiance_map has "deprecated":true within its parameter definition
		const size_t pos = soSchema.find( "\"radiance_map\":" );
		if( pos != std::string::npos ) {
			const size_t endPos = soSchema.find( '}', pos );
			const std::string paramDef = soSchema.substr( pos, endPos - pos + 1 );
			Check( paramDef.find( "\"deprecated\":true" ) != std::string::npos, "standard_object.radiance_map has \"deprecated\":true in schema" );
			Check( paramDef.find( "\"replacement\":" ) != std::string::npos, "standard_object.radiance_map has \"replacement\" in schema" );
		}

		const std::string csgSchema = SchemaGenForChunk( "csg_object" );
		const size_t csgPos = csgSchema.find( "\"radiance_map\":" );
		if( csgPos != std::string::npos ) {
			const size_t endPos = csgSchema.find( '}', csgPos );
			const std::string paramDef = csgSchema.substr( csgPos, endPos - csgPos + 1 );
			Check( paramDef.find( "\"deprecated\":true" ) != std::string::npos, "csg_object.radiance_map has \"deprecated\":true in schema" );
		}

		const std::string rSchema = SchemaGenForChunk( "pathtracing_pel_rasterizer" );
		const size_t rPos = rSchema.find( "\"radiance_map\":" );
		if( rPos != std::string::npos ) {
			const size_t endPos = rSchema.find( '}', rPos );
			const std::string paramDef = rSchema.substr( rPos, endPos - rPos + 1 );
			Check( paramDef.find( "\"deprecated\":true" ) == std::string::npos, "rasterizer radiance_map does NOT have \"deprecated\":true" );
		}
	}

	// 3. Agent refusal check
	std::printf( "[agent] Agent refuses to insert deprecated parameters\n" );
	{
		std::string outKind, outName, outParam;
		const std::string clause1 = CheckDeprecatedParamBanForInsert(
			"standard_object {\nname o1\nmaterial lb\nradiance_map pnt\n}\n",
			&outKind, &outName, &outParam );
		Check( !clause1.empty(), "CheckDeprecatedParamBanForInsert rejects standard_object with radiance_map" );
		Check( outKind == "standard_object", "outKind is standard_object" );
		Check( outName == "o1", "outName is o1" );
		Check( outParam == "radiance_map", "outParam is radiance_map" );
		Check( clause1.find( "radiance_map" ) != std::string::npos, "refusal clause mentions radiance_map" );

		const std::string clauseClean = CheckDeprecatedParamBanForInsert(
			"standard_object {\nname o2\nmaterial lb\n}\n",
			&outKind, &outName, &outParam );
		Check( clauseClean.empty(), "CheckDeprecatedParamBanForInsert accepts standard_object without deprecated params" );

		const std::string clausePatch = CheckDeprecatedParamBanForPatch(
			"standard_object {\nname o1\nmaterial lb\n}\n",
			"o1", "standard_object", "radiance_map", "pnt" );
		Check( !clausePatch.empty(), "CheckDeprecatedParamBanForPatch rejects patching radiance_map on standard_object" );
		Check( clausePatch.find( "radiance_map" ) != std::string::npos, "patch refusal clause mentions radiance_map" );

		const std::string clausePatchClean = CheckDeprecatedParamBanForPatch(
			"standard_object {\nname o1\nmaterial lb\n}\n",
			"o1", "standard_object", "material", "lb2" );
		Check( clausePatchClean.empty(), "CheckDeprecatedParamBanForPatch accepts patching valid parameter" );
	}

	// 4. AgentSession execution check
	std::printf( "[session] AgentSession::InsertChunk and ProposePatch reject deprecated parameters\n" );
	{
		const std::string tmp = TempPath( "deprecated_param_test.RISEscene" );
		const char* baseScene =
			"RISE ASCII SCENE 7\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\toidn_denoise false\n}\n"
			"film\n{\n\twidth 16\n\theight 16\n}\n"
			"pinhole_camera\n{\n\tlocation 0 0 5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n"
			"uniformcolor_painter\n{\n\tname pnt\n\tcolor 0.5 0.5 0.5\n}\n"
			"lambertian_material\n{\n\tname lb\n\treflectance pnt\n}\n"
			"sphere_geometry\n{\n\tname sg\n\tradius 1.0\n}\n"
			"standard_object\n{\n\tname o1\n\tgeometry sg\n\tmaterial lb\n}\n";

		Job* pJob = LoadScene( baseScene, tmp );
		Check( pJob != nullptr, "base scene fixture loaded cleanly" );
		if( pJob ) {
			AgentSession::SetBuildPlanGateDefaultEnabled( false );
			std::unique_ptr<AgentSession> sess = AgentSession::WrapJob( pJob );
			Check( sess != nullptr, "AgentSession wraps the Job" );

			// insert_chunk with deprecated param
			AgentChunkResult r = sess->InsertChunk( "standard_object\n{\n\tname bad_obj\n\tgeometry sg\n\tmaterial lb\n\tradiance_map pnt\n}\n" );
			Check( !r.applied, "InsertChunk with radiance_map is not applied" );
			Check( r.status == "rejected", "InsertChunk with radiance_map status is rejected" );
			Check( r.message.find( "radiance_map" ) != std::string::npos, "InsertChunk refusal message names radiance_map" );

			// insert_chunk clean
			AgentChunkResult rGood = sess->InsertChunk( "standard_object\n{\n\tname good_obj\n\tgeometry sg\n\tmaterial lb\n}\n" );
			Check( rGood.applied, "InsertChunk without deprecated param is applied" );

			// propose_patch with deprecated param
			AgentSetPatch patch;
			patch.target = "o1";
			patch.kind   = "standard_object";
			patch.param  = "radiance_map";
			patch.value  = "pnt";
			AgentPatchResult pr = sess->ProposePatch( patch );
			Check( !pr.applied, "ProposePatch with radiance_map is not applied" );
			Check( pr.status == "rejected", "ProposePatch with radiance_map status is rejected" );
			Check( pr.message.find( "radiance_map" ) != std::string::npos, "ProposePatch refusal message names radiance_map" );

			// propose_patch clean
			patch.param = "casts_shadows";
			patch.value = "FALSE";
			AgentPatchResult prGood = sess->ProposePatch( patch );
			Check( prGood.applied, "ProposePatch with casts_shadows is applied" );

			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	std::printf( "%d passed, %d failed\n", g_pass, g_fail );
	return g_fail ? 1 : 0;
}

} // namespace Suite_DeprecatedParameterTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "DeprecatedMaterialWarningTest") == 0) {
		++ran;
		std::printf("\n--- [DeprecatedMaterialWarningTest] ---\n");
		const int rc = Suite_DeprecatedMaterialWarningTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite DeprecatedMaterialWarningTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "DeprecatedParameterTest") == 0) {
		++ran;
		std::printf("\n--- [DeprecatedParameterTest] ---\n");
		const int rc = Suite_DeprecatedParameterTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite DeprecatedParameterTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== DeprecationContractSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
