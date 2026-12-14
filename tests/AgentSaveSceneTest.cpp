//////////////////////////////////////////////////////////////////////
//
//  AgentSaveSceneTest.cpp - doc 92 S10: save_scene / new_scene, the
//    scene lifecycle verbs on ProjectRootJail's write half
//    (docs/agentic-redesign/92-external-harness-surface.md S10).
//
//    1. Visibility and annotations per session class (GuiReview hides
//       both; new_scene is headless only).
//    2. Headless in-place save, .harness-bak, the refreshed load identity,
//       "unchanged", and a stale baseHeadVersion conflict.
//    3. copyTo into the root, and every jail refusal: absolute, `..`, `~`,
//       a symlinked component, a leaf symlink, an existing file, a hard
//       link, a bad extension, a repeated copyTo.
//    4. The vetted-save rule: a document carrying an output location the
//       session did not vet is never written (planted by an UNARMED
//       session on the same Job; the armed session cannot plant one even
//       with its pre-checks off).
//    5. new_scene: creates, refuses an existing file, refuses while dirty,
//       re-arms (same root, new scene directory, fresh baseline).
//    6. `rise mcp --new` / `--root` and the argument rules.
//    7. A live controller (GUI): copyTo leaves the window's dirty state and
//       load identity alone; in place clears dirty; a stale base conflicts;
//       an untitled scene is refused.
//    8. The compiled-in starter equals scenes/Templates/empty_starter.
//
//    Run from the repo root (reads scenes/Templates/empty_starter).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentMcpStdioProxy.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/ProjectRootJail.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Job.h"
#include "../src/Library/SceneEditor/FileIdentity.h"
#include "../src/Library/SceneEditor/SaveEngine.h"
#include "../src/Library/SceneEditor/SceneEditController.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "TestTempDir.h"

#ifndef _WIN32
#include <unistd.h>
#endif

using namespace RISE;
using namespace RISE::Agent;
namespace fs = std::filesystem;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) { ++g_pass; std::printf( "  PASS: %s\n", w.c_str() ); }
	else    { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static const char* kScene =
	"RISE ASCII SCENE 7\n"
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 1\n}\n"
	"film\n{\n\twidth 32\n\theight 32\n}\n"
	"pinhole_camera\n{\n\tlocation 0 0 5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30\n}\n"
	"uniformcolor_painter\n{\n\tname s10_base\n\tcolor 0.5 0.5 0.5\n}\n";

static std::string Slurp( const std::string& p )
{
	std::ifstream in( p.c_str(), std::ios::binary );
	return std::string( std::istreambuf_iterator<char>( in ), std::istreambuf_iterator<char>() );
}

static void Spit( const std::string& p, const std::string& text )
{
	std::ofstream o( p.c_str(), std::ios::binary );
	o << text;
}

static std::string Canon( const std::string& p )
{
	std::error_code ec;
	const fs::path c = fs::weakly_canonical( fs::absolute( p ), ec );
	return ( ec ? fs::path( p ) : c ).string();
}

static bool Exists( const std::string& p )
{
	std::error_code ec;
	return fs::exists( fs::symlink_status( p, ec ) );
}

static std::string Call( int id, const std::string& tool, const JsonValue& args )
{
	JsonValue p = JsonValue::MakeObject();
	p.set( "name", JsonValue::MakeString( tool ) );
	p.set( "arguments", args );
	JsonValue r = JsonValue::MakeObject();
	r.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	r.set( "id", JsonValue::MakeNumber( id ) );
	r.set( "method", JsonValue::MakeString( "tools/call" ) );
	r.set( "params", p );
	return JsonSerialize( r );
}

static std::string ListReq( int id )
{
	return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string( id ) + ",\"method\":\"tools/list\"}";
}

//! A tools/call's result payload (the JSON in content[0].text); `isError` out.
static JsonValue ToolResult( const std::string& line, bool& isError, int* rpcErrorCode = nullptr )
{
	isError = true;
	JsonValue env; std::string e;
	if( !JsonParse( line, env, e ) ) return JsonValue::MakeNull();
	if( env.has( "error" ) ) {
		if( rpcErrorCode ) *rpcErrorCode = static_cast<int>( env.get( "error" ).get( "code" ).asNumber( 0 ) );
		return JsonValue::MakeNull();
	}
	const JsonValue& res = env.get( "result" );
	isError = res.get( "isError" ).asBool( true );
	const std::string text = res.get( "content" ).at( 0 ).get( "text" ).asString();
	JsonValue out;
	if( !JsonParse( text, out, e ) ) return JsonValue::MakeString( text );
	return out;
}

static JsonValue Tool( AgentMcpAdapter& a, const std::string& tool, const JsonValue& args, bool* isErrorOut = nullptr )
{
	static int id = 100;
	bool isError = true;
	JsonValue r = ToolResult( a.HandleLine( Call( ++id, tool, args ) ), isError );
	if( isErrorOut ) *isErrorOut = isError;
	return r;
}

static JsonValue Args() { return JsonValue::MakeObject(); }
static JsonValue Args( const char* k, const std::string& v )
{
	JsonValue o = JsonValue::MakeObject();
	o.set( k, JsonValue::MakeString( v ) );
	return o;
}

static JsonValue HeadVersionArg( const JsonValue& hv )
{
	JsonValue o = JsonValue::MakeObject();
	o.set( "baseHeadVersion", hv );
	return o;
}

static std::set<std::string> ToolNames( AgentMcpAdapter& a, JsonValue* toolsOut = nullptr )
{
	JsonValue env; std::string e;
	JsonParse( a.HandleLine( ListReq( 9 ) ), env, e );
	const JsonValue& tools = env.get( "result" ).get( "tools" );
	std::set<std::string> out;
	for( std::size_t i = 0; i < tools.size(); ++i ) out.insert( tools.at( i ).get( "name" ).asString() );
	if( toolsOut ) *toolsOut = tools;
	return out;
}

static std::unique_ptr<AgentSession> LoadHeadless( const std::string& path )
{
	return AgentSession::LoadFromFile( path, AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining );
}

//////////////////////////////////////////////////////////////////////
// 1. Visibility and annotations
//////////////////////////////////////////////////////////////////////

static void TestVisibility( const std::string& dir )
{
	std::printf( "=== 1. visibility and annotations ===\n" );
	const std::string scene = dir + "/vis.RISEscene";
	Spit( scene, kScene );
	{
		AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Commit, McpSessionClass::Headless );
		JsonValue tools;
		const std::set<std::string> names = ToolNames( a, &tools );
		Check( names.count( "save_scene" ) && names.count( "new_scene" ), "Headless/Commit advertises save_scene and new_scene" );
		for( std::size_t i = 0; i < tools.size(); ++i ) {
			const std::string n = tools.at( i ).get( "name" ).asString();
			if( n != "save_scene" && n != "new_scene" ) continue;
			const JsonValue& ann = tools.at( i ).get( "annotations" );
			Check( !ann.get( "readOnlyHint" ).asBool( true ), n + " readOnlyHint is false" );
			Check( ann.get( "destructiveHint" ).asBool( false ), n + " destructiveHint is true" );
			Check( !ann.get( "idempotentHint" ).asBool( true ), n + " idempotentHint is false (a repeated copyTo/new_scene is refused)" );
			Check( tools.at( i ).get( "description" ).asString().size() <= 400, n + " compact description <= 400 chars" );
		}
	}
	{
		AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Read, McpSessionClass::Headless );
		JsonValue tools;
		const std::set<std::string> names = ToolNames( a, &tools );
		Check( names.count( "save_scene" ) && names.count( "new_scene" ), "Headless/Read still advertises them (annotate, don't hide)" );
		bool noted = false;
		for( std::size_t i = 0; i < tools.size(); ++i )
			if( tools.at( i ).get( "name" ).asString() == "save_scene" )
				// Doc 92 S11 (byte budget): the external classes carry the read refusal as the short tag.
				noted = tools.at( i ).get( "description" ).asString().find( "[REFUSED: read-only session] " ) == 0;
		Check( noted, "Headless/Read annotates save_scene with the read refusal note" );
		bool isError = false;
		Tool( a, "save_scene", Args(), &isError );
		Check( isError, "Headless/Read refuses a save_scene call" );
	}
	{
		std::unique_ptr<AgentSession> s = AgentSession::LoadFromFile( scene, AgentAuthority::External );
		AgentMcpAdapter a( std::move( s ), AgentAutonomy::Propose, McpSessionClass::GuiReview );
		const std::set<std::string> names = ToolNames( a );
		Check( !names.count( "save_scene" ) && !names.count( "new_scene" ), "GuiReview hides save_scene and new_scene" );
		bool isError = false; int code = 0;
		ToolResult( a.HandleLine( Call( 5, "save_scene", Args() ) ), isError, &code );
		Check( code == -32601, "GuiReview: a save_scene call is unroutable (-32601)" );
		code = 0;
		ToolResult( a.HandleLine( Call( 6, "new_scene", Args( "path", "x.RISEscene" ) ) ), isError, &code );
		Check( code == -32601, "GuiReview: a new_scene call is unroutable (-32601)" );
	}
	{
		AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Commit, McpSessionClass::GuiFull );
		const std::set<std::string> names = ToolNames( a );
		Check( names.count( "save_scene" ) && names.count( "new_scene" ), "GuiFull advertises save_scene and (doc 94 Q2: it opens the file in the window) new_scene" );
	}
	{
		AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Propose, McpSessionClass::Headless );
		const std::set<std::string> names = ToolNames( a );
		Check( !names.count( "save_scene" ) && !names.count( "new_scene" ), "Headless/Propose hides both (the dispatcher refuses them)" );
	}
	{
		AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Commit, McpSessionClass::InProcess );
		const std::set<std::string> names = ToolNames( a );
		Check( !names.count( "save_scene" ) && !names.count( "new_scene" ), "InProcess (never armed) hides both" );
	}
	{
		// The session-level guard behind the visibility: an UNARMED session refuses.
		std::unique_ptr<AgentSession> s = LoadHeadless( scene );
		const AgentSession::AgentSaveSceneResult r = s->SaveScene( nullptr, "unarmed.RISEscene" );
		Check( !r.ok && !Exists( dir + "/unarmed.RISEscene" ), "an unarmed session refuses save_scene and writes nothing" );
	}
}

//////////////////////////////////////////////////////////////////////
// 2+3. Headless in place, copyTo, jail refusals
//////////////////////////////////////////////////////////////////////

static void TestHeadlessSave( const std::string& dir, const std::string& outside )
{
	std::printf( "=== 2. headless in-place save ===\n" );
	const std::string root = dir + "/proj";
	fs::create_directories( root );
	const std::string scene = root + "/scene.RISEscene";
	Spit( scene, kScene );
	const std::string original = Slurp( scene );
	AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Commit, McpSessionClass::Headless );
	AgentSession* s = a.Session();
	Check( s && s->ProjectRoot() == Canon( root ), "the headless session is armed on the scene's directory" );

	bool err = false;
	JsonValue r = Tool( a, "save_scene", Args(), &err );
	Check( !err && r.get( "ok" ).asBool( false ) && r.get( "status" ).asString() == "unchanged",
	       "save_scene on an unedited scene is `unchanged` (" + r.get( "message" ).asString() + ")" );
	Check( !Exists( scene + ".harness-bak" ), "and makes no backup" );

	JsonValue ins = Tool( a, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname s10_edit1\n\tcolor 0.1 0.2 0.3\n}\n" ) );
	Check( ins.get( "applied" ).asBool( false ), "(premise) an edit applies" );
	r = Tool( a, "save_scene", Args(), &err );
	Check( !err && r.get( "ok" ).asBool( false ) && r.get( "status" ).asString() == "saved" && !r.get( "copy" ).asBool( true ),
	       "MONEY: save_scene{} saves in place (" + r.get( "status" ).asString() + ": " + r.get( "message" ).asString() + ")" );
	Check( Slurp( scene ) == s->ReadDocument() && Slurp( scene ).find( "s10_edit1" ) != std::string::npos,
	       "the file now holds the head document" );
	Check( r.get( "backupCreated" ).asBool( false ) && Slurp( scene + ".harness-bak" ) == original,
	       "the first in-place save keeps the original bytes as <scene>.harness-bak" );
	Check( r.get( "backupPath" ).asString() == Canon( root ) + "/scene.RISEscene.harness-bak", "and reports its path" );

	Tool( a, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname s10_edit2\n\tcolor 0.3 0.2 0.1\n}\n" ) );
	r = Tool( a, "save_scene", Args(), &err );
	Check( r.get( "ok" ).asBool( false ) && r.get( "status" ).asString() == "saved",
	       "a second in-place save succeeds -- the load identity was refreshed, so our own write is not 'external' (" +
	       r.get( "message" ).asString() + ")" );
	Check( !r.get( "backupCreated" ).asBool( true ) && Slurp( scene + ".harness-bak" ) == original,
	       "the second save does not touch the backup (it still holds the original)" );
	Check( Slurp( scene ).find( "s10_edit2" ) != std::string::npos, "the second edit is on disk" );

	// A stale base: conflict, nothing written.
	{
		JsonValue rd = Tool( a, "read_document", Args() );
		JsonValue stale = rd.get( "headVersion" );
		Tool( a, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname s10_edit3\n\tcolor 0.3 0.3 0.1\n}\n" ) );
		const std::string before = Slurp( scene );
		r = Tool( a, "save_scene", HeadVersionArg( stale ), &err );
		Check( r.get( "ok" ).asBool( false ) && r.get( "status" ).asString() == "conflict" && Slurp( scene ) == before,
		       "MONEY: a stale baseHeadVersion is a conflict and writes nothing (" + r.get( "status" ).asString() + ")" );
		JsonValue c = HeadVersionArg( Tool( a, "read_document", Args() ).get( "headVersion" ) );
		c.set( "copyTo", JsonValue::MakeString( "stale_copy.RISEscene" ) );
		JsonValue okCopy = Tool( a, "save_scene", c );
		Check( okCopy.get( "status" ).asString() == "saved", "the current head as base saves (copyTo)" );
		JsonValue sc = HeadVersionArg( stale );
		sc.set( "copyTo", JsonValue::MakeString( "stale_copy2.RISEscene" ) );
		Check( Tool( a, "save_scene", sc ).get( "status" ).asString() == "conflict" && !Exists( root + "/stale_copy2.RISEscene" ),
		       "a stale base conflicts for copyTo too, creating nothing" );
	}

	std::printf( "=== 3. copyTo and the jail refusals ===\n" );
	const std::string loadedBefore = s->SimulationJob()->GetCstLoadFileIdentity().filePath;
	r = Tool( a, "save_scene", Args( "copyTo", "variants/gold.RISEscene" ), &err );
	Check( !err && r.get( "ok" ).asBool( false ) && r.get( "status" ).asString() == "saved" && r.get( "copy" ).asBool( false ),
	       "MONEY: copyTo writes a new file under the root (" + r.get( "message" ).asString() + ")" );
	Check( Slurp( root + "/variants/gold.RISEscene" ) == s->ReadDocument(), "the copy holds the head document (missing directory created)" );
	Check( r.get( "path" ).asString() == Canon( root ) + "/variants/gold.RISEscene", "and reports its absolute path" );
	Check( s->SimulationJob()->GetCstLoadFileIdentity().filePath == loadedBefore,
	       "copyTo does not re-root the session (the load identity still names the open scene)" );
	r = Tool( a, "save_scene", Args( "copyTo", "variants/gold.RISEscene" ) );
	Check( !r.get( "ok" ).asBool( true ), "a repeated copyTo is refused (the file exists): not idempotent" );

	auto refused = [&]( const std::string& copyTo, const std::string& mustNotExist, const std::string& what ) {
		const JsonValue rr = Tool( a, "save_scene", Args( "copyTo", copyTo ) );
		Check( !rr.get( "ok" ).asBool( true ) && ( mustNotExist.empty() || !Exists( mustNotExist ) ),
		       "copyTo refused: " + what + " (" + rr.get( "message" ).asString().substr( 0, 140 ) + ")" );
	};
	refused( outside + "/abs.RISEscene", outside + "/abs.RISEscene", "an absolute path outside the root" );
	refused( root + "/abs_in.RISEscene", root + "/abs_in.RISEscene", "an absolute path even inside the root" );
	refused( "../escape.RISEscene", dir + "/escape.RISEscene", "`..`" );
	refused( "variants/../../escape2.RISEscene", dir + "/escape2.RISEscene", "an embedded `..`" );
	refused( "~/escape3.RISEscene", "", "`~`" );
	refused( "notes.txt", root + "/notes.txt", "a non-.RISEscene extension" );
#ifndef _WIN32
	fs::create_directories( outside + "/linked" );
	::symlink( ( outside + "/linked" ).c_str(), ( root + "/linkdir" ).c_str() );
	refused( "linkdir/through.RISEscene", outside + "/linked/through.RISEscene", "a symlinked directory component" );
	::symlink( ( outside + "/leaf_target.RISEscene" ).c_str(), ( root + "/leaflink.RISEscene" ).c_str() );
	refused( "leaflink.RISEscene", outside + "/leaf_target.RISEscene", "a (dangling) leaf symlink" );
	Spit( root + "/existing.RISEscene", "USER DATA\n" );
	refused( "existing.RISEscene", "", "an existing file" );
	Check( Slurp( root + "/existing.RISEscene" ) == "USER DATA\n", "the existing file is untouched" );
	Spit( outside + "/hard_target.RISEscene", "OUTSIDE DATA\n" );
	::link( ( outside + "/hard_target.RISEscene" ).c_str(), ( root + "/hardlink.RISEscene" ).c_str() );
	refused( "hardlink.RISEscene", "", "a hard link to a file outside the root" );
	Check( Slurp( outside + "/hard_target.RISEscene" ) == "OUTSIDE DATA\n", "the hard link's outside target is untouched" );
#endif
}

//////////////////////////////////////////////////////////////////////
// 4. The vetted-save rule
//////////////////////////////////////////////////////////////////////

static void TestVettedSave( const std::string& dir, const std::string& outside )
{
	std::printf( "=== 4. only vetted documents are written ===\n" );
	const std::string root = dir + "/vet";
	fs::create_directories( root );
	const std::string scene = root + "/scene.RISEscene";
	Spit( scene, kScene );
	AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Commit, McpSessionClass::Headless );
	AgentSession* s = a.Session();
	const std::string escape = outside + "/s10_escape/out";
	const std::string chunk = "file_rasterizeroutput\n{\n\tpattern " + escape + "\n\ttype PNG\n}\n";

	// The armed session cannot plant it, even with its pre-checks off (the commit veto).
	s->ForTest_SetOutputPathPrechecks( false );
	const AgentChunkResult planted = s->InsertChunk( chunk );
	s->ForTest_SetOutputPathPrechecks( true );
	Check( !planted.applied && s->ReadDocument().find( escape ) == std::string::npos,
	       "(premise) the armed session cannot plant an escaping pattern even with its pre-checks off" );

	// An UNARMED session on the same Job (standing in for a user's own edit, or any path
	// the harness's veto never judged) can.
	std::unique_ptr<AgentSession> user = AgentSession::WrapJob( s->SimulationJob() );
	const AgentChunkResult up = user->InsertChunk( chunk );
	Check( up.applied && s->ReadDocument().find( escape ) != std::string::npos, "(premise) an unarmed edit plants it in the head" );
	const std::string diskBefore = Slurp( scene );
	bool err = false;
	JsonValue r = Tool( a, "save_scene", Args(), &err );
	Check( !r.get( "ok" ).asBool( true ) && r.get( "message" ).asString().find( "did not vet" ) != std::string::npos,
	       "MONEY: an in-place save of a document carrying an unvetted output path is refused (" +
	       r.get( "message" ).asString().substr( 0, 160 ) + ")" );
	Check( Slurp( scene ) == diskBefore && Slurp( scene ).find( escape ) == std::string::npos && !Exists( scene + ".harness-bak" ),
	       "the scene file is untouched and no backup was made" );
	r = Tool( a, "save_scene", Args( "copyTo", "planted_copy.RISEscene" ) );
	Check( !r.get( "ok" ).asBool( true ) && !Exists( root + "/planted_copy.RISEscene" ), "MONEY: copyTo refuses it too" );

	// A document whose only new output lies inside <root>/rendered saves (a fresh session).
	{
		const std::string scene2 = root + "/scene2.RISEscene";
		Spit( scene2, kScene );
		AgentMcpAdapter a2( LoadHeadless( scene2 ), AgentAutonomy::Commit, McpSessionClass::Headless );
		JsonValue ins = Tool( a2, "insert_chunk", Args( "chunkText",
			"file_rasterizeroutput\n{\n\tpattern " + Canon( root ) + "/rendered/s10/out\n\ttype PNG\n}\n" ) );
		Check( ins.get( "applied" ).asBool( false ), "(premise) an output inside <root>/rendered lands" );
		r = Tool( a2, "save_scene", Args() );
		Check( r.get( "ok" ).asBool( false ) && r.get( "status" ).asString() == "saved",
		       "a document whose only new output lies inside <root>/rendered saves (" + r.get( "message" ).asString() + ")" );
	}

	// The save-time check is LOCATION-only for caches: a cache the session vetted may since have
	// been baked into.  (Unit-level: CheckForSave vs the commit-time Check.)
	{
		OutputPathContext ctx;
		ctx.root = Canon( root );
		ctx.sceneDirectory = Canon( root );
		OutputPathCommitVeto veto( ctx, OutputPathKeyCounts() );
		fs::create_directories( root + "/caches/baked" );
		Spit( root + "/caches/baked/manifest.cbor", "x" );
		const RISE::Cst::Document doc = RISE::Cst::ParseToCst(
			"RISE ASCII SCENE 7\ncloth_simulation\n{\n\tname baked\n\tcache caches/baked\n}\n" );
		Check( !veto.Check( RISE::Cst::Document(), doc ).empty(), "(premise) a NEW value naming a non-empty cache is refused at commit" );
		Check( veto.CheckForSave( doc ).empty(), "the save-time check accepts an in-root cache that has been baked into" );
		const RISE::Cst::Document out = RISE::Cst::ParseToCst(
			"RISE ASCII SCENE 7\ncloth_simulation\n{\n\tname out\n\tcache " + outside + "/c\n}\n" );
		Check( !veto.CheckForSave( out ).empty(), "the save-time check refuses an out-of-root cache" );
		OutputPathKeyCounts base;
		for( const OutputPathValue& v : CollectOutputPathValues( out ) ) ++base[OutputPathValueKey( v )];
		OutputPathCommitVeto userVeto( ctx, base );
		Check( userVeto.CheckForSave( out ).empty(), "a baseline (user-authored) out-of-root value saves" );
	}
}

//////////////////////////////////////////////////////////////////////
// 5. new_scene
//////////////////////////////////////////////////////////////////////

static void TestNewScene( const std::string& dir )
{
	std::printf( "=== 5. new_scene ===\n" );
	const std::string root = dir + "/newproj";
	fs::create_directories( root );
	const std::string scene = root + "/first.RISEscene";
	Spit( scene, kScene );
	AgentMcpAdapter a( LoadHeadless( scene ), AgentAutonomy::Commit, McpSessionClass::Headless );
	const std::string rootCanon = Canon( root );
	const RISE::Cst::CstHeadVersion firstHead = a.Session()->HeadVersion();

	// A relative cache resolves against the scene's directory: accepted here (root/caches/x) ...
	const std::string cacheCandidate = std::string( kScene ) + "simulation_cache\n{\n\tname x\n\tcache caches/x\n}\n";
	Check( a.Session()->ForTest_CheckOutputPathDeltaForCandidate( cacheCandidate ).empty(),
	       "(premise) at the root scene, a relative `caches/x` is acceptable" );

	Tool( a, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname s10_dirty\n\tcolor 1 0 0\n}\n" ) );
	JsonValue r = Tool( a, "new_scene", Args( "path", "sub/second.RISEscene" ) );
	Check( !r.get( "ok" ).asBool( true ) && r.get( "message" ).asString().find( "unsaved" ) != std::string::npos &&
	       !Exists( root + "/sub/second.RISEscene" ), "new_scene is refused while the open scene has unsaved changes" );
	Check( a.Session()->ReadDocument().find( "s10_dirty" ) != std::string::npos, "and the session is unchanged" );

	r = Tool( a, "new_scene", Args( "path", "first.RISEscene" ) );
	Check( !r.get( "ok" ).asBool( true ), "new_scene refuses an existing file" );
	JsonValue disc = Args( "path", "../outside_new.RISEscene" );
	disc.set( "discardUnsaved", JsonValue::MakeBool( true ) );
	r = Tool( a, "new_scene", disc );
	Check( !r.get( "ok" ).asBool( true ) && !Exists( dir + "/outside_new.RISEscene" ), "new_scene refuses `..`" );
	JsonValue badT = Args( "path", "t.RISEscene" );
	badT.set( "template", JsonValue::MakeString( "fancy" ) );
	badT.set( "discardUnsaved", JsonValue::MakeBool( true ) );
	r = Tool( a, "new_scene", badT );
	Check( !r.get( "ok" ).asBool( true ) && !Exists( root + "/t.RISEscene" ), "new_scene refuses an unknown template" );

	JsonValue ok = Args( "path", "sub/second.RISEscene" );
	ok.set( "discardUnsaved", JsonValue::MakeBool( true ) );
	r = Tool( a, "new_scene", ok );
	Check( r.get( "ok" ).asBool( false ) && Exists( root + "/sub/second.RISEscene" ),
	       "MONEY: new_scene creates the file (missing directory made) (" + r.get( "message" ).asString() + ")" );
	Check( r.get( "path" ).asString() == rootCanon + "/sub/second.RISEscene" && r.get( "root" ).asString() == rootCanon,
	       "and reports the path and the unchanged root" );
	AgentSession* s2 = a.Session();
	Check( s2 && s2->ReadDocument().find( "s10_base" ) == std::string::npos &&
	       s2->ReadDocument().find( "pinhole_camera" ) != std::string::npos,
	       "the session switched to the new (starter) document" );
	Check( s2->HeadVersion().uuid != firstHead.uuid, "the new scene has a new head uuid" );
	Check( Slurp( root + "/sub/second.RISEscene" ) == s2->ReadDocument(), "the new file holds the starter as loaded" );
	Check( s2->OutputPathContainmentArmed() && s2->ProjectRoot() == rootCanon, "RE-ARMED on the same root" );
	Check( Canon( s2->SimulationJob()->GetCstLoadFileIdentity().filePath ) == rootCanon + "/sub/second.RISEscene",
	       "the load identity is the new file (a no-cache simulation keys on it, never the cwd)" );
	Check( !s2->ForTest_CheckOutputPathDeltaForCandidate( cacheCandidate ).empty(),
	       "MONEY: re-armed on the new scene directory -- a relative `caches/x` now resolves under sub/ and is refused" );
	JsonValue esc = Tool( a, "insert_chunk", Args( "chunkText", "file_rasterizeroutput\n{\n\tpattern /tmp/s10_new_escape/out\n\ttype PNG\n}\n" ) );
	Check( !esc.get( "applied" ).asBool( true ), "the new session refuses an escaping output (armed)" );
	Check( Slurp( scene ).find( "s10_dirty" ) == std::string::npos, "discardUnsaved dropped the old scene's edits (never saved)" );

	Tool( a, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname s10_new_edit\n\tcolor 0 1 0\n}\n" ) );
	r = Tool( a, "save_scene", Args() );
	Check( r.get( "status" ).asString() == "saved" && Slurp( root + "/sub/second.RISEscene" ).find( "s10_new_edit" ) != std::string::npos,
	       "save_scene{} on the new scene saves it in place" );
	Check( r.get( "backupCreated" ).asBool( false ) && Exists( root + "/sub/second.RISEscene.harness-bak" ),
	       "with its own first-save backup" );
	r = Tool( a, "save_scene", Args( "copyTo", "from_second.RISEscene" ) );
	Check( r.get( "status" ).asString() == "saved" && Exists( root + "/from_second.RISEscene" ),
	       "copyTo after new_scene is still relative to the ORIGINAL root" );
}

//////////////////////////////////////////////////////////////////////
// 6. rise mcp --new / --root
//////////////////////////////////////////////////////////////////////

static std::vector<std::string> RunMcp( const std::vector<std::string>& args, const std::vector<std::string>& lines,
                                        std::string& errText, int& rc )
{
	std::string input;
	for( const std::string& l : lines ) input += l + "\n";
	std::istringstream in( input );
	std::ostringstream out, err;
	rc = RunMcpSubcommand( args, in, out, err );
	errText = err.str();
	std::vector<std::string> outLines;
	std::istringstream o( out.str() );
	std::string l;
	while( std::getline( o, l ) ) outLines.push_back( l );
	return outLines;
}

static void TestRiseMcpNew( const std::string& dir )
{
	std::printf( "=== 6. rise mcp --new / --root ===\n" );
	const std::string init = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\"}}";
	const std::string root = dir + "/mcpnew";
	fs::create_directories( root );
	const std::string file = root + "/fresh.RISEscene";
	std::string errText; int rc = 0;
	std::vector<std::string> out = RunMcp( { "--new", file }, {
		init,
		Call( 2, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname mcp_new_p\n\tcolor 0 0 1\n}\n" ) ),
		Call( 3, "save_scene", Args() ),
		Call( 4, "save_scene", Args( "copyTo", "copy.RISEscene" ) ) }, errText, rc );
	Check( rc == 0 && out.size() == 4, "rise mcp --new runs (" + std::to_string( out.size() ) + " responses)" );
	bool e1 = true, e2 = true, e3 = true;
	JsonValue r2 = out.size() > 1 ? ToolResult( out[1], e1 ) : JsonValue::MakeNull();
	JsonValue r3 = out.size() > 2 ? ToolResult( out[2], e2 ) : JsonValue::MakeNull();
	JsonValue r4 = out.size() > 3 ? ToolResult( out[3], e3 ) : JsonValue::MakeNull();
	Check( !e1 && r2.get( "applied" ).asBool( false ), "MONEY: `rise mcp --new` creates the scene and commits an edit" );
	Check( !e2 && r3.get( "status" ).asString() == "saved" && Slurp( file ).find( "mcp_new_p" ) != std::string::npos,
	       "save_scene writes it in place" );
	Check( Slurp( file + ".harness-bak" ) == AgentSession::EmptyStarterSceneText() ||
	       Slurp( file + ".harness-bak" ).find( "RISE ASCII SCENE 7" ) == 0, "the backup holds the starter it was created from" );
	Check( !e3 && Exists( root + "/copy.RISEscene" ), "copyTo lands beside it (root = the file's directory)" );
	Check( errText.find( "created" ) != std::string::npos, "stderr notes the creation" );

	out = RunMcp( { "--new", file }, { init, Call( 2, "read_document", Args() ) }, errText, rc );
	bool e = false;
	JsonValue again = out.size() > 1 ? ToolResult( out[1], e ) : JsonValue::MakeNull();
	Check( e && again.asString().find( "already exists" ) != std::string::npos && again.asString().find( "--scene" ) != std::string::npos,
	       "a second `--new` on the same file refuses and points at --scene (" + again.asString().substr( 0, 160 ) + ")" );

	// --root: the new file deep under the root; the root, not the file's directory, is where copyTo lands.
	const std::string root3 = dir + "/mcproot";
	fs::create_directories( root3 );
	out = RunMcp( { "--new", root3 + "/a/b/deep.RISEscene", "--root", root3 }, {
		init, Call( 2, "save_scene", Args( "copyTo", "top.RISEscene" ) ) }, errText, rc );
	JsonValue r = out.size() > 1 ? ToolResult( out[1], e ) : JsonValue::MakeNull();
	Check( Exists( root3 + "/a/b/deep.RISEscene" ) && r.get( "status" ).asString() == "saved" && Exists( root3 + "/top.RISEscene" ),
	       "MONEY: --root: the scene is created under it (directories made) and copyTo is relative to the root" );
	out = RunMcp( { "--scene", root3 + "/a/b/deep.RISEscene", "--root", root3 }, {
		init, Call( 2, "save_scene", Args( "copyTo", "top2.RISEscene" ) ) }, errText, rc );
	r = out.size() > 1 ? ToolResult( out[1], e ) : JsonValue::MakeNull();
	Check( r.get( "status" ).asString() == "saved" && Exists( root3 + "/top2.RISEscene" ), "--scene with --root re-arms on the root" );
	out = RunMcp( { "--new", dir + "/elsewhere.RISEscene", "--root", root3 }, { init, Call( 2, "read_document", Args() ) }, errText, rc );
	r = out.size() > 1 ? ToolResult( out[1], e ) : JsonValue::MakeNull();
	Check( e && r.asString().find( "not inside the project root" ) != std::string::npos && !Exists( dir + "/elsewhere.RISEscene" ),
	       "a scene outside --root is refused and not created" );

	McpSubcommandOptions o; std::string err;
	Check( ParseMcpSubcommandArgs( { "--new", "x.RISEscene" }, o, err ) && o.createNew && o.scenePath == "x.RISEscene", "--new parses" );
	Check( ParseMcpSubcommandArgs( { "--new", "x.RISEscene", "--root", "/r" }, o, err ) && o.root == "/r", "--new --root parses" );
	Check( !ParseMcpSubcommandArgs( { "--new", "x.RISEscene", "--scene", "y.RISEscene" }, o, err ), "--new with --scene is refused" );
	Check( !ParseMcpSubcommandArgs( { "--new", "x.RISEscene", "--read-only" }, o, err ), "--new with --read-only is refused" );
	Check( !ParseMcpSubcommandArgs( { "--root", "/r" }, o, err ), "--root alone is refused (never a cwd root)" );
	Check( !ParseMcpSubcommandArgs( { "--new", "x.RISEscene", "--pid", "3" }, o, err ), "--new with --pid is refused" );
	Check( McpSubcommandUsage().find( "--new" ) != std::string::npos && McpSubcommandUsage().find( "--root" ) != std::string::npos,
	       "the usage names --new and --root" );
}

//////////////////////////////////////////////////////////////////////
// 7. A live controller (the GUI path)
//////////////////////////////////////////////////////////////////////

static void TestController( const std::string& dir )
{
	std::printf( "=== 7. live controller (GUI) ===\n" );
	const std::string root = dir + "/gui";
	fs::create_directories( root );
	const std::string scene = root + "/window.RISEscene";
	Spit( scene, kScene );
	const std::string original = Slurp( scene );
	Job* pJob = new Job();
	Check( pJob->LoadAsciiSceneViaCst( scene.c_str() ), "(premise) the GUI fixture loads" );
	{
		SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
		c.Start( /*suppressInitialRender=*/true );
		std::unique_ptr<AgentSession> s = AgentSession::WrapJobWithSessionMode( pJob,
			AgentSession::AgentSessionMode::Refining, AgentAuthority::Owner );
		s->AttachController( &c );
		s->SetDeclaredScenePath( scene );
		s->ArmOutputPathContainment();
		const std::string identityBefore = pJob->GetCstLoadFileIdentity().filePath;

		const AgentChunkResult ins = s->InsertChunk( "uniformcolor_painter\n{\n\tname s10_gui_edit\n\tcolor 0 1 1\n}\n" );
		Check( ins.applied && c.HasUnsavedChanges(), "(premise) an agent edit through the controller leaves the window dirty" );

		AgentSession::AgentSaveSceneResult r = s->SaveScene( nullptr, "gui_copy.RISEscene" );
		Check( r.ok && r.status == "saved" && Slurp( root + "/gui_copy.RISEscene" ).find( "s10_gui_edit" ) != std::string::npos,
		       "MONEY: GUI copyTo writes the head as a new file (" + r.message + ")" );
		Check( c.HasUnsavedChanges(), "MONEY: copyTo leaves the window DIRTY (it never went through RequestSave)" );
		Check( pJob->GetCstLoadFileIdentity().filePath == identityBefore && Slurp( scene ) == original,
		       "MONEY: copyTo leaves the load identity and the open file alone (never re-roots the window)" );

		RISE::Cst::CstHeadVersion stale = s->HeadVersion();
		stale.revision = stale.revision > 0 ? stale.revision - 1 : 7;
		r = s->SaveScene( &stale, "" );
		Check( r.ok && r.status == "conflict" && c.HasUnsavedChanges() && Slurp( scene ) == original,
		       "a stale base in the GUI is a conflict and writes nothing" );

		r = s->SaveScene( nullptr, "" );
		Check( r.ok && r.status == "saved" && !c.HasUnsavedChanges() &&
		       Slurp( scene ).find( "s10_gui_edit" ) != std::string::npos,
		       "GUI in-place save goes through RequestSave: written, and the window is clean (" + r.message + ")" );
		Check( r.backupCreated && Slurp( scene + ".harness-bak" ) == original, "with the first-save backup" );

		// RequestSave(path, expected) directly: a stale expected head refuses with conflict.
		s->InsertChunk( "uniformcolor_painter\n{\n\tname s10_gui_edit2\n\tcolor 1 1 0\n}\n" );
		const SaveResult sr = c.RequestSave( scene, &stale );
		Check( sr.status == SaveResult::Status::Refused && sr.conflict && c.HasUnsavedChanges() &&
		       Slurp( scene ).find( "s10_gui_edit2" ) == std::string::npos,
		       "RequestSave(path, staleExpected) refuses with conflict, writes nothing, keeps dirty" );
		const RISE::Cst::CstHeadVersion cur = s->HeadVersion();
		const SaveResult sr2 = c.RequestSave( scene, &cur );
		Check( sr2.status == SaveResult::Status::Saved && !c.HasUnsavedChanges(), "RequestSave(path, currentHead) saves" );

		// Fix round P3-1: a user Save-As landed before the harness re-attached (the declared path is
		// stale).  The in-place save must not become a Save-As back to the old path.
		{
			const std::string elsewhere = root + "/window_saved_as.RISEscene";
			s->InsertChunk( "uniformcolor_painter\n{\n\tname s10_gui_edit3\n\tcolor 1 0 1\n}\n" );
			const SaveResult ua = c.RequestSave( elsewhere );   // the user's Save-As
			Check( Succeeded( ua.status ) && Canon( pJob->GetCstLoadFileIdentity().filePath ) == Canon( elsewhere ),
			       "(premise) a user Save-As re-roots the window" );
			s->InsertChunk( "uniformcolor_painter\n{\n\tname s10_gui_edit4\n\tcolor 0 0 1\n}\n" );
			const std::string oldBefore = Slurp( scene ), newBefore = Slurp( elsewhere );
			r = s->SaveScene( nullptr, "" );
			Check( !r.ok && Slurp( scene ) == oldBefore && Slurp( elsewhere ) == newBefore &&
			       Canon( pJob->GetCstLoadFileIdentity().filePath ) == Canon( elsewhere ) && c.HasUnsavedChanges(),
			       "MONEY: an in-place save on the stale declared path is refused; neither file written, window not re-rooted (" +
			       r.message.substr( 0, 120 ) + ")" );
			const RISE::Cst::CstHeadVersion now = s->HeadVersion();
			const SaveResult direct = c.RequestSave( scene, &now );
			Check( direct.status == SaveResult::Status::Refused && !direct.conflict && Slurp( scene ) == oldBefore &&
			       Canon( pJob->GetCstLoadFileIdentity().filePath ) == Canon( elsewhere ),
			       "RequestSave(oldPath, &head) refuses under the mutex: the expected form is in place only" );
		}

		// Untitled (the host declares ""): no root, nothing to save in place.
		s->SetDeclaredScenePath( "" );
		s->ArmOutputPathContainment();
		r = s->SaveScene( nullptr, "" );
		Check( !r.ok && r.message.find( "untitled" ) != std::string::npos, "an untitled scene's in-place save is refused" );
		r = s->SaveScene( nullptr, "untitled_copy.RISEscene" );
		Check( !r.ok && !Exists( root + "/untitled_copy.RISEscene" ), "and its copyTo too (no project root)" );

		s->AttachController( nullptr );
		c.Stop();
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// 3b. The SaveEngine dirfd overload on its own (below the jail's look-
//     before-create): the EXCLUSIVE publish is what refuses a leaf that
//     appears between the check and the write.
//////////////////////////////////////////////////////////////////////

static void TestDirFdSaveEngine( const std::string& dir, const std::string& outside )
{
	std::printf( "=== 3b. SaveEngine (dirfd, leaf) ===\n" );
#ifndef _WIN32
	const std::string d = dir + "/dirfd";
	fs::create_directories( d );
	const RISE::Cst::Document doc = RISE::Cst::ParseToCst( kScene );
	std::string error;
	std::unique_ptr<ProjectRootJail> jail = ProjectRootJail::Open( d, error );
	Check( jail != nullptr, "(premise) the jail opens on the directory" );
	if( !jail ) return;
	JailTarget t;
	Check( jail->OpenForCreate( "new.RISEscene", { ".RISEscene" }, t, error ), "(premise) OpenForCreate on a new leaf" );
	{
		SaveEngine e( doc, t.dir.Get(), "new.RISEscene", d + "/new.RISEscene" );
		const SaveResult r = e.Save();
		Check( r.status == SaveResult::Status::Saved && Slurp( d + "/new.RISEscene" ) == RISE::Cst::SerializeCst( doc ),
		       "the dirfd overload writes a new file" );
	}
	Spit( d + "/raced.RISEscene", "RACED USER FILE\n" );   // appears after the jail's look
	{
		SaveEngine e( doc, t.dir.Get(), "raced.RISEscene", d + "/raced.RISEscene" );
		const SaveResult r = e.Save();
		Check( r.status == SaveResult::Status::Refused && Slurp( d + "/raced.RISEscene" ) == "RACED USER FILE\n",
		       "MONEY: an existing leaf is REFUSED by the exclusive publish, never replaced (" + r.errorMessage + ")" );
	}
	::symlink( ( outside + "/dirfd_target.RISEscene" ).c_str(), ( d + "/raced_link.RISEscene" ).c_str() );
	{
		SaveEngine e( doc, t.dir.Get(), "raced_link.RISEscene", d + "/raced_link.RISEscene" );
		const SaveResult r = e.Save();
		Check( r.status == SaveResult::Status::Refused && !Exists( outside + "/dirfd_target.RISEscene" ) &&
		       fs::is_symlink( fs::symlink_status( d + "/raced_link.RISEscene" ) ),
		       "MONEY: a leaf symlink raced in is refused: not followed, not replaced" );
	}
	bool tempsLeft = false;
	for( const auto& e : fs::directory_iterator( d ) )
		if( e.path().filename().string().find( ".rise-save-" ) != std::string::npos ) tempsLeft = true;
	Check( !tempsLeft, "no temporary is left behind" );
#endif
}

//////////////////////////////////////////////////////////////////////
// 9. Fix round P1: no in-place write without a backup THIS session made
//////////////////////////////////////////////////////////////////////

static const char* kPreciousScene =
	"RISE ASCII SCENE 7\n"
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 1\n}\n"
	"film\n{\n\twidth 32\n\theight 32\n}\n"
	"pinhole_camera\n{\n\tlocation 0 0 5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30\n}\n"
	"uniformcolor_painter\n{\n\tname user_precious_painter\n\tcolor 0.9 0.1 0.1\n}\n";

//! Does any regular file under `root` still hold `needle`?
static bool SomethingUnderHolds( const std::string& root, const std::string& needle )
{
	std::error_code ec;
	for( fs::recursive_directory_iterator it( root, ec ), end; !ec && it != end; it.increment( ec ) )
		if( fs::is_regular_file( it->symlink_status( ec ) ) && Slurp( it->path().string() ).find( needle ) != std::string::npos )
			return true;
	return false;
}

static void TestBackupRule( const std::string& dir )
{
	std::printf( "=== 9. P1: the in-place save always makes its own backup ===\n" );
	auto fixture = [&]( const std::string& name ) {
		const std::string root = dir + "/" + name;
		fs::create_directories( root );
		Spit( root + "/scene.RISEscene", kPreciousScene );
		return root;
	};
	JsonValue rmArgs = Args( "target", "user_precious_painter" );

	// (a) The reviewer's exact repro: remove, squat the backup name with copyTo, save in place.
	{
		const std::string root = fixture( "p1_repro" );
		AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		JsonValue rm = Tool( a, "remove_chunk", rmArgs );
		Check( rm.get( "applied" ).asBool( false ), "(premise) remove_chunk user_precious_painter applies" );
		JsonValue squat = Tool( a, "save_scene", Args( "copyTo", "scene.RISEscene.harness-bak/x.RISEscene" ) );
		Check( !squat.get( "ok" ).asBool( true ) && !Exists( root + "/scene.RISEscene.harness-bak" ),
		       "MONEY: copyTo into a `.harness-bak` directory is refused and creates nothing (" +
		       squat.get( "message" ).asString().substr( 0, 120 ) + ")" );
		JsonValue sv = Tool( a, "save_scene", Args() );
		Check( sv.get( "ok" ).asBool( false ) && sv.get( "backupCreated" ).asBool( false ),
		       "the in-place save then makes its backup (" + sv.get( "message" ).asString().substr( 0, 120 ) + ")" );
		Check( SomethingUnderHolds( root, "user_precious_painter" ),
		       "MONEY (exact repro): the removed chunk survives under the root (in the backup)" );
	}
	// The other squatting routes: new_scene and a case variant of the name.
	{
		const std::string root = fixture( "p1_routes" );
		AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		JsonValue ns = Args( "path", "scene.RISEscene.harness-bak/y.RISEscene" );
		ns.set( "discardUnsaved", JsonValue::MakeBool( true ) );
		JsonValue nr = Tool( a, "new_scene", ns );
		Check( !nr.get( "ok" ).asBool( true ) && !Exists( root + "/scene.RISEscene.harness-bak" ), "new_scene into a `.harness-bak` directory is refused" );
		JsonValue ci = Tool( a, "save_scene", Args( "copyTo", "SCENE.RISESCENE.HARNESS-BAK/x.RISEscene" ) );
		Check( !ci.get( "ok" ).asBool( true ) && !Exists( root + "/SCENE.RISESCENE.HARNESS-BAK" ),
		       "a case variant of the backup name is refused too" );
		JsonValue n1 = Tool( a, "save_scene", Args( "copyTo", "scene.RISEscene.harness-bak.1/x.RISEscene" ) );
		Check( !n1.get( "ok" ).asBool( true ) && !Exists( root + "/scene.RISEscene.harness-bak.1" ), "and a numbered backup name" );
	}

	// (b) A squatting DIRECTORY with the backup name (however it got there): the save does not take it
	// for a backup -- it makes `.harness-bak.1`.
	{
		const std::string root = fixture( "p1_dirsquat" );
		fs::create_directories( root + "/scene.RISEscene.harness-bak/inner" );
		AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		Tool( a, "remove_chunk", rmArgs );
		JsonValue sv = Tool( a, "save_scene", Args() );
		Check( sv.get( "ok" ).asBool( false ) && sv.get( "backupCreated" ).asBool( false ) &&
		       sv.get( "backupPath" ).asString() == Canon( root ) + "/scene.RISEscene.harness-bak.1" &&
		       Slurp( root + "/scene.RISEscene.harness-bak.1" ) == kPreciousScene,
		       "MONEY: a directory at <scene>.harness-bak is skipped; the backup is .harness-bak.1 and holds the original (" +
		       sv.get( "backupPath" ).asString() + ")" );
	}

	// (c) A case-variant squat (APFS is case-insensitive): never taken for the backup.
	{
		const std::string root = fixture( "p1_casesquat" );
		fs::create_directories( root + "/SCENE.risescene.HARNESS-BAK" );
		AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		Tool( a, "remove_chunk", rmArgs );
		JsonValue sv = Tool( a, "save_scene", Args() );
		const std::string bp = sv.get( "backupPath" ).asString();
		Check( sv.get( "ok" ).asBool( false ) && sv.get( "backupCreated" ).asBool( false ) && fs::is_regular_file( bp ) &&
		       Slurp( bp ) == kPreciousScene, "MONEY: a case-variant squat is not taken for the backup (" + bp + ")" );
	}

	// (d) A stale backup from an earlier session: kept, and THIS session makes its own.
	{
		const std::string root = fixture( "p1_stale" );
		Spit( root + "/scene.RISEscene.harness-bak", "OLDER BACKUP\n" );
		AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		Tool( a, "remove_chunk", rmArgs );
		JsonValue sv = Tool( a, "save_scene", Args() );
		Check( sv.get( "backupCreated" ).asBool( false ) && Slurp( root + "/scene.RISEscene.harness-bak" ) == "OLDER BACKUP\n" &&
		       Slurp( root + "/scene.RISEscene.harness-bak.1" ) == kPreciousScene,
		       "MONEY: a stale backup is kept untouched and this session backs up to .harness-bak.1" );
		// Later saves verify that exact file: replaced behind the session's back -> refused.
		Tool( a, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname s10_after\n\tcolor 0 0 0\n}\n" ) );
		fs::remove( root + "/scene.RISEscene.harness-bak.1" );
		Spit( root + "/scene.RISEscene.harness-bak.1", "SWAPPED\n" );
		const std::string before = Slurp( root + "/scene.RISEscene" );
		JsonValue sv2 = Tool( a, "save_scene", Args() );
		Check( !sv2.get( "ok" ).asBool( true ) && Slurp( root + "/scene.RISEscene" ) == before,
		       "a later save whose backup is no longer the file it wrote is refused" );
	}

	// (e) A backup that cannot be written refuses the save.
#ifndef _WIN32
	{
		const std::string root = fixture( "p1_readonly" );
		AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		Tool( a, "remove_chunk", rmArgs );
		fs::permissions( root, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace );
		JsonValue sv = Tool( a, "save_scene", Args() );
		fs::permissions( root, fs::perms::owner_all, fs::perm_options::replace );
		Check( !sv.get( "ok" ).asBool( true ) && sv.get( "message" ).asString().find( "backup" ) != std::string::npos &&
		       Slurp( root + "/scene.RISEscene" ) == kPreciousScene,
		       "MONEY: a backup-write failure refuses the save; the scene is untouched (" +
		       sv.get( "message" ).asString().substr( 0, 120 ) + ")" );

		const std::string root2 = fixture( "p1_alltaken" );
		fs::create_directories( root2 + "/scene.RISEscene.harness-bak" );
		for( int n = 1; n <= 32; ++n ) fs::create_directories( root2 + "/scene.RISEscene.harness-bak." + std::to_string( n ) );
		AgentMcpAdapter a2( LoadHeadless( root2 + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		Tool( a2, "remove_chunk", rmArgs );
		JsonValue sv2 = Tool( a2, "save_scene", Args() );
		Check( !sv2.get( "ok" ).asBool( true ) && Slurp( root2 + "/scene.RISEscene" ) == kPreciousScene,
		       "every backup name taken: the save is refused (bounded), the scene untouched" );
	}
#endif
}

//////////////////////////////////////////////////////////////////////
// 10. Fix round P3-2/P3-3: copyTo re-resolution; path hygiene
//////////////////////////////////////////////////////////////////////

static void TestCopyRelocationAndHygiene( const std::string& dir, const std::string& outside )
{
	std::printf( "=== 10. P3: copyTo relocation, created-path hygiene ===\n" );
	const std::string root = dir + "/reloc";
	fs::create_directories( root );
	// The user's scene carries a RELATIVE cache (baseline).
	Spit( root + "/scene.RISEscene", std::string( kScene ) + "simulation_cache\n{\n\tname c\n\tcache caches/c\n}\n" );
	AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
	Check( a.Session() != nullptr, "(premise) the relative-cache scene loads" );
	JsonValue r = Tool( a, "save_scene", Args( "copyTo", "sub/x.RISEscene" ) );
	Check( !r.get( "ok" ).asBool( true ) && !Exists( root + "/sub" ),
	       "MONEY: copyTo elsewhere refuses a baseline relative cache whose meaning would change, creating nothing (" +
	       r.get( "message" ).asString().substr( 0, 160 ) + ")" );
	{
		// Doc 93 P4: the message leads with the reason, and what it suggests works.
		const std::string m = r.get( "message" ).asString();
		Check( m.find( "copyTo refused: a copy in another folder would change where a relative path" ) == 0 &&
		       m.find( "(copyTo:\"x.RISEscene\")" ) != std::string::npos && m.find( "caches/c" ) != std::string::npos &&
		       m.find( "did not vet" ) == std::string::npos,
		       "a copy refused only for its folder says so first, and suggests one beside the original: " + m );
	}
	Check( Tool( a, "save_scene", Args( "copyTo", "x.RISEscene" ) ).get( "status" ).asString() == "saved", "the suggested copy saves" );
	r = Tool( a, "save_scene", Args( "copyTo", "beside.RISEscene" ) );
	Check( r.get( "status" ).asString() == "saved", "copyTo beside the open scene keeps the meaning and saves" );

	// Unit level: a NEW relative cache is judged against the copy's directory.
	{
		OutputPathContext ctx;
		ctx.root = Canon( root );
		ctx.sceneDirectory = Canon( root );
		OutputPathCommitVeto veto( ctx, OutputPathKeyCounts() );
		const RISE::Cst::Document doc = RISE::Cst::ParseToCst(
			"RISE ASCII SCENE 7\ncloth_simulation\n{\n\tname n\n\tcache caches/n\n}\n" );
		Check( veto.CheckForSave( doc ).empty() && veto.CheckForSave( doc, Canon( root ) ).empty(),
		       "a new relative cache saves in place / beside the scene" );
		Check( !veto.CheckForSave( doc, Canon( root ) + "/sub" ).empty(),
		       "MONEY: the same value written to root/sub resolves outside <root>/caches and is refused" );
		OutputPathKeyCounts base;
		for( const OutputPathValue& v : CollectOutputPathValues( doc ) ) ++base[OutputPathValueKey( v )];
		OutputPathContext sub = ctx;
		sub.sceneDirectory = Canon( root ) + "/sub";
		OutputPathCommitVeto userVeto( sub, base );
		Check( !userVeto.CheckForSave( doc, Canon( root ) ).empty(),
		       "a BASELINE relative cache copied to another directory is refused even when it would land in <root>/caches" );
		const RISE::Cst::Document absDoc = RISE::Cst::ParseToCst(
			"RISE ASCII SCENE 7\ncloth_simulation\n{\n\tname a\n\tcache " + Canon( root ) + "/caches/a\n}\n" );
		Check( veto.CheckForSave( absDoc, Canon( root ) + "/sub" ).empty(), "an absolute in-root cache is unaffected by where the copy goes" );
	}

	// P3-3: nothing is created by a refused call; hidden and output-named components are refused.
	const struct { const char* path; const char* leftover; const char* what; } bad[] = {
		{ "newdir/existing_dir_test.RISEscene", nullptr, "" },
		{ ".git/hooks/x.RISEscene", ".git", "a hidden (.git) component" },
		{ "sub/.claude/x.RISEscene", "sub", "a hidden component deeper down" },
		{ "render.png/x.RISEscene", "render.png", "a directory named like a .png output" },
		{ "a/b.RISEscene/x.RISEscene", "a", "a directory named like a scene" },
		{ "frames.EXR/x.RISEscene", "frames.EXR", "an output extension, case-insensitively" } };
	for( const auto& b : bad ) {
		if( !b.leftover ) continue;
		JsonValue rr = Tool( a, "save_scene", Args( "copyTo", b.path ) );
		Check( !rr.get( "ok" ).asBool( true ) && !Exists( root + "/" + b.leftover ),
		       std::string( "copyTo refused, nothing created: " ) + b.what );
	}
	// The leaf check comes BEFORE any directory is made: an existing leaf under a missing-then-made
	// path cannot exist, but an existing leaf under an existing parent must leave no new directory.
	fs::create_directories( root + "/keep" );
	Spit( root + "/keep/taken.RISEscene", "TAKEN\n" );
	JsonValue rr = Tool( a, "save_scene", Args( "copyTo", "keep/taken.RISEscene" ) );
	Check( !rr.get( "ok" ).asBool( true ) && Slurp( root + "/keep/taken.RISEscene" ) == "TAKEN\n", "an existing leaf is refused" );
#ifndef _WIN32
	::symlink( outside.c_str(), ( root + "/outlink" ).c_str() );
	rr = Tool( a, "save_scene", Args( "copyTo", "outlink/new1/x.RISEscene" ) );
	Check( !rr.get( "ok" ).asBool( true ) && !Exists( outside + "/new1" ),
	       "a symlinked component refuses before any directory is made (nothing created through it)" );
#endif
}

//////////////////////////////////////////////////////////////////////
// 11. Final polish: ASCII-only created names; the user's own save between
//     two harness saves is backed up
//////////////////////////////////////////////////////////////////////

static std::size_t EntryCount( const std::string& d )
{
	std::size_t n = 0;
	std::error_code ec;
	for( fs::recursive_directory_iterator it( d, ec ), end; !ec && it != end; it.increment( ec ) ) ++n;
	return n;
}

static void TestPolish( const std::string& dir )
{
	std::printf( "=== 11. final polish ===\n" );
	{
		const std::string root = dir + "/unicode";
		fs::create_directories( root );
		Spit( root + "/scene.RISEscene", kScene );
		AgentMcpAdapter a( LoadHeadless( root + "/scene.RISEscene" ), AgentAutonomy::Commit, McpSessionClass::Headless );
		const std::size_t before = EntryCount( root );
		const struct { const char* path; const char* what; } bad[] = {
			{ "scene.RISEscene.harness-ba\xE2\x84\xAA/x.RISEscene", "a Kelvin-sign K (folds to `.harness-bak` on APFS)" },
			{ "scene.RISEscene.harne\xC5\xBF\xC5\xBF-bak.1/x.RISEscene", "a long s (folds to `.harness-bak.1`)" },
			{ "cafe\xCC\x81/x.RISEscene", "an NFD (decomposed) name" },
			{ "caf\xC3\xA9.RISEscene", "a non-ASCII leaf" } };
		for( const auto& b : bad ) {
			JsonValue r = Tool( a, "save_scene", Args( "copyTo", b.path ) );
			Check( !r.get( "ok" ).asBool( true ) && r.get( "message" ).asString().find( "ASCII" ) != std::string::npos,
			       std::string( "MONEY: copyTo refuses " ) + b.what );
		}
		JsonValue ns = Args( "path", "scene.RISEscene.harness-ba\xE2\x84\xAA/y.RISEscene" );
		ns.set( "discardUnsaved", JsonValue::MakeBool( true ) );
		JsonValue nr = Tool( a, "new_scene", ns );
		Check( !nr.get( "ok" ).asBool( true ), "new_scene refuses the Kelvin-sign name too" );
		Check( EntryCount( root ) == before, "and nothing was created by any of them" );
		JsonValue sv = Tool( a, "insert_chunk", Args( "chunkText", "uniformcolor_painter\n{\n\tname s10_u\n\tcolor 0 0 0\n}\n" ) );
		sv = Tool( a, "save_scene", Args() );
		Check( sv.get( "ok" ).asBool( false ) && sv.get( "backupPath" ).asString() == Canon( root ) + "/scene.RISEscene.harness-bak",
		       "the in-place save still gets the plain backup name" );
	}

	// The user's own save between two harness saves (a full-control window).
	{
		const std::string root = dir + "/usersave";
		fs::create_directories( root );
		const std::string scene = root + "/window.RISEscene";
		Spit( scene, kScene );
		const std::string original = Slurp( scene );
		Job* pJob = new Job();
		Check( pJob->LoadAsciiSceneViaCst( scene.c_str() ), "(premise) the full-control fixture loads" );
		{
			SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
			c.Start( /*suppressInitialRender=*/true );
			std::unique_ptr<AgentSession> harness = AgentSession::WrapJobWithSessionMode( pJob,
				AgentSession::AgentSessionMode::Refining, AgentAuthority::Owner );
			harness->AttachController( &c );
			harness->SetDeclaredScenePath( scene );
			harness->ArmOutputPathContainment();
			std::unique_ptr<AgentSession> user = AgentSession::WrapJob( pJob );   // the user's own edits (unarmed)
			user->AttachController( &c );

			harness->InsertChunk( "uniformcolor_painter\n{\n\tname harness_one\n\tcolor 0 1 0\n}\n" );
			AgentSession::AgentSaveSceneResult r = harness->SaveScene( nullptr, "" );
			Check( r.ok && r.backupCreated && Slurp( scene + ".harness-bak" ) == original,
			       "harness save 1 backs up the pre-session file" );

			user->InsertChunk( "uniformcolor_painter\n{\n\tname user_saved_work\n\tcolor 1 1 0\n}\n" );
			const SaveResult us = c.RequestSave( scene );   // the user's Cmd-S
			const std::string userBytes = Slurp( scene );
			Check( Succeeded( us.status ) && userBytes.find( "user_saved_work" ) != std::string::npos,
			       "(premise) the user saves their own work in the window" );

			const AgentChunkResult rm = harness->RemoveChunk( "user_saved_work" );
			Check( rm.applied, "(premise) the harness removes the user's work" );
			r = harness->SaveScene( nullptr, "" );
			Check( r.ok && r.status == "saved" && r.backupCreated &&
			       r.backupPath == Canon( root ) + "/window.RISEscene.harness-bak.1" &&
			       Slurp( root + "/window.RISEscene.harness-bak.1" ) == userBytes,
			       "MONEY: harness save 2 first backs up the USER's saved version (" + r.backupPath + ")" );
			Check( Slurp( scene + ".harness-bak" ) == original, "the first backup is untouched" );

			harness->InsertChunk( "uniformcolor_painter\n{\n\tname harness_two\n\tcolor 0 0 1\n}\n" );
			r = harness->SaveScene( nullptr, "" );
			Check( r.ok && r.status == "saved" && !r.backupCreated && !Exists( root + "/window.RISEscene.harness-bak.2" ),
			       "harness save 3 over its own bytes makes no new backup" );

			user->AttachController( nullptr );
			harness->AttachController( nullptr );
			c.Stop();
		}
		pJob->release();
	}
}

//////////////////////////////////////////////////////////////////////

int main()
{
	std::printf( "=== AgentSaveSceneTest (doc 92 S10) ===\n" );
	AgentSession::SetBuildPlanGateDefaultEnabled( false );
	const std::string base = TestSupport::ScratchRunDir( "rise_s10_save_", "run" );
	fs::create_directories( base + "/work" );
	fs::create_directories( base + "/outside" );
	const std::string dir = Canon( base + "/work" );
	const std::string outside = Canon( base + "/outside" );

	// 8. The compiled-in starter is the canonical template.
	{
		const std::string canonical = Slurp( "scenes/Templates/empty_starter.RISEscene" );
		Check( !canonical.empty() && canonical == AgentSession::EmptyStarterSceneText(),
		       "the compiled-in empty starter equals scenes/Templates/empty_starter.RISEscene (run from the repo root)" );
	}

	TestVisibility( dir );
	TestHeadlessSave( dir, outside );
	TestDirFdSaveEngine( dir, outside );
	TestVettedSave( dir, outside );
	TestNewScene( dir );
	TestRiseMcpNew( dir );
	TestController( dir );
	TestBackupRule( dir );
	TestCopyRelocationAndHygiene( dir, outside );
	TestPolish( dir );

	std::error_code ec;
	fs::remove_all( base, ec );
	std::printf( "\nAgentSaveSceneTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}
