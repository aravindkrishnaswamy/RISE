//////////////////////////////////////////////////////////////////////
//
//  AgentMcpAdapterTest.cpp - Secure-MCP slice 1: in-process test of the
//    MCP envelope adapter (AgentMcpAdapter) over the SAME agent verbs
//    AgentFirstSliceTest drives via the raw JSON-RPC dispatcher.
//
//  Drives AgentMcpAdapter::HandleLine directly (no subprocess, no LLM):
//    * initialize handshake -> protocolVersion/capabilities/serverInfo.
//    * notifications/initialized -> RED-PROVED silent (empty response).
//    * tools/list -> every dispatcher verb present (the count tracks the
//      verb surface; see kExpectedNames below); spot-check 4 schemas' required
//      fields + a description contains a known AgentRpc.h gotcha string.
//    * tools/call happy path: read_document, render (sync), read_image,
//      and a plain render{imageMaxEdge} (each an MCP image content block
//      with valid base64 PNG, since the 2026-08-11 unification onto the
//      shared ChatToolResultCarriesImage predicate).
//    * tools/call tool-execution error: propose_patch on a nonexistent
//      entity -> isError:true, NOT a protocol error -- RED-PROVED against
//      a naive "always protocol error" implementation.
//    * tools/call protocol error: unknown tool name -> JSON-RPC error.
//    * tools/call STRUCTURAL: every name tools/list advertises is a name
//      tools/call routes (no -32601) -- the invariant coupling the adapter's
//      two independent tool lists, added 2026-08-19 after build_element and
//      place_element were found advertised but unroutable.
//    * malformed line -> -32700.
//    * batch (array) envelope -> a clean rejection, not a crash.
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentChatCodecs.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Agent/Base64.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <map>
#include <regex>
#include <set>
#include <string>
// Round-8 review P2: per-process temp filenames -- see WriteTemp below.
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>			// getpid()
#endif
#include <vector>
#include "TestImageBytes.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Agent;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

// Same tiny inline native-v7 scene the other agentic-surface tests use.
// Longest run of base64-alphabet characters in `text` (a duplicated PNG in a
// text block shows up as a run of tens of thousands).
static std::size_t LongestBase64Run( const std::string& text )
{
	std::size_t best = 0, cur = 0;
	for( char c : text ) {
		const bool b64 = ( c >= 'A' && c <= 'Z' ) || ( c >= 'a' && c <= 'z' ) ||
		                 ( c >= '0' && c <= '9' ) || c == '+' || c == '/' || c == '=';
		if( b64 ) { if( ++cur > best ) best = cur; } else cur = 0;
	}
	return best;
}

// S1 (doc 92): every text block of an image-bearing result must be free of the
// duplicated PNG, while the image block itself still carries it.
static void CheckNoBase64InText( const JsonValue& content, const std::string& who )
{
	bool sawImage = false, sawText = false;
	for( std::size_t i = 0; i < content.size(); ++i ) {
		const JsonValue& block = content.at( i );
		const std::string type = block.get( "type" ).asString();
		if( type == "image" ) sawImage = true;
		if( type == "text" ) {
			sawText = true;
			Check( LongestBase64Run( block.get( "text" ).asString() ) <= 64,
			       who + ": text block carries no base64 run longer than 64 chars" );
		}
	}
	Check( sawImage && sawText, who + ": result has both an image block and a text block" );
}

static const char* const kScene =
	"RISE ASCII SCENE 7\n"
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 8\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
	"film\n{\n\twidth 24\n\theight 24\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.5 0.5 0.5\n}\n\n"
	"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
	"sphere_geometry\n{\n\tname sph\n\tradius 0.8\n}\n\n"
	"standard_object\n{\n\tname obj_sph\n\tgeometry sph\n\tmaterial mat_diffuse\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_emit\n\tcolor 1.0 1.0 1.0\n}\n\n"
	"lambertian_luminaire_material\n{\n\tname mat_emit\n\texitance pnt_emit\n\tscale 30.0\n\tmaterial none\n}\n\n"
	"clippedplane_geometry\n{\n\tname quad_emit\n\tpta -0.6 0.6 3.5\n\tptb 0.6 0.6 3.5\n\tptc 0.6 -0.6 3.5\n\tptd -0.6 -0.6 3.5\n}\n\n"
	"standard_object\n{\n\tname obj_emit\n\tgeometry quad_emit\n\tmaterial mat_emit\n}\n";

static std::string WriteTemp( const char* name, const std::string& text )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir.back() != '/' ) dir += '/';
	// Round-8 review P2, reason CORRECTED in round 10: per-process filename.
	// The round-8 comment justified this by asserting that run_all_tests.sh
	// runs the suite in PARALLEL.  It did not then (Phase 3 was a sequential
	// loop).  Since 2026-11-17 the runners do run DIFFERENT tests side by
	// side, but each gets its own TMPDIR, so that alone never needed a
	// per-process name either.  The real justification is that
	// nothing stops two copies of THIS binary from running at once: a
	// developer runs it by hand while the suite runs, a stray earlier run
	// has not exited yet, or a repeat-run loop (`for i in $(seq 8); do
	// ./bin/tests/<name> & done` -- the usual way to chase a suspected
	// flake) launches several at once.  With a FIXED temp name those
	// processes clobber each other's scene file mid-load, which surfaces as
	// a bogus "the test is flaky / there is a race" failure -- that already
	// cost a reviewer hours once.  The pid prefix makes the path unique per
	// process.
	std::string path = dir + std::to_string( (long)getpid() ) + "_" + name;
	std::ofstream f( path.c_str(), std::ios::binary );
	if( !f ) return std::string();
	f.write( text.data(), (std::streamsize)text.size() );
	f.close();
	return path;
}

// Build an MCP/JSON-RPC request line for `method` with `params` under `id`.
static std::string Req( double id, const std::string& method, const JsonValue& params )
{
	JsonValue r = JsonValue::MakeObject();
	r.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	r.set( "id", JsonValue::MakeNumber( id ) );
	r.set( "method", JsonValue::MakeString( method ) );
	r.set( "params", params );
	return JsonSerialize( r );
}

// Build a `tools/call {name,arguments}` request line.
static std::string ReqToolCall( double id, const std::string& toolName, const JsonValue& arguments )
{
	JsonValue params = JsonValue::MakeObject();
	params.set( "name", JsonValue::MakeString( toolName ) );
	params.set( "arguments", arguments );
	return Req( id, "tools/call", params );
}

static JsonValue ParseResponse( const std::string& line, double expectId )
{
	JsonValue env; std::string err;
	const bool ok = JsonParse( line, env, err );
	Check( ok, "response line parses as JSON (" + ( ok ? std::string("ok") : err ) + ")" );
	if( !ok ) return JsonValue::MakeNull();
	Check( env.isObject(), "response is a JSON object" );
	Check( env.get( "jsonrpc" ).asString() == "2.0", "response carries jsonrpc==2.0" );
	Check( env.get( "id" ).asNumber( -999 ) == expectId, "response echoes the request id" );
	return env;
}

			// LITERAL expected sets (deliberately NOT derived from the
// implementation's own exception list, so a wrong entry there fails).
static const std::set<std::string> kExpectReadOnly = {
	"read_document", "read_schema", "read_skill", "validate", "render",
	"render_status", "render_wait", "sim_list", "sim_status", "sim_wait",
	"render_job_status", "render_job_wait",   // doc 92 S11
	"sim_cache", "sim_param_get", "read_image", "read_viewport", "query_object_at",
	"scene_inventory", "compare_to_reference", "list_proposals",
	"app_state", "read_log" };   // doc 94 Q1
static const std::set<std::string> kExpectDestructive = {
	"remove_chunk", "remove_chunks", "revert_to_revision", "save_scene",
	"propose_patch", "propose_patches", "place_element", "replace_geometry_scaffold",
	"collapse_to_instances", "vary_material", "fix_blend_scale", "add_wear",
	"add_wetness", "make_fabric", "frame_scene", "sim_param_set", "sim_bake",
	"resolve_proposal", "new_scene", "close_scene",
	"undo", "redo",     // doc 94 Q3: they rewrite the shared history; Q2: close_scene ends what the window shows
	"graph" };          // doc 94 Q7: delete and rewire edit what the canvas shows

//----------------------------------------------------------------------
// Doc 93 P3: images a harness supplies as files -- set_reference_image,
// compare_to_reference and imagine_scene, end to end over MCP.  (POSIX:
// the project root jail refuses everything on Windows.)
//----------------------------------------------------------------------
#ifndef _WIN32

//! One tools/call, unpacked: the result object (parsed back from the text
//! block), whether it was a tool error, its raw text, and any image block.
struct ToolReply
{
	bool        protocolError = false;
	bool        isError = false;
	std::string text;
	JsonValue   json;
	std::string imageB64;
};

static ToolReply CallTool( AgentMcpAdapter& a, const std::string& tool, const std::string& argsJson )
{
	static double id = 20000;
	id += 1;
	JsonValue args; std::string err;
	Check( JsonParse( argsJson, args, err ), "P3 test arguments parse: " + argsJson );
	const JsonValue env = ParseResponse( a.HandleLine( ReqToolCall( id, tool, args ) ), id );
	ToolReply r;
	if( env.has( "error" ) ) { r.protocolError = true; r.text = JsonSerialize( env.get( "error" ) ); return r; }
	r.isError = env.get( "result" ).get( "isError" ).asBool( true );
	const JsonValue& content = env.get( "result" ).get( "content" );
	for( std::size_t i = 0; i < content.size(); ++i ) {
		if( content.at( i ).get( "type" ).asString() == "image" ) r.imageB64 = content.at( i ).get( "data" ).asString();
		else r.text = content.at( i ).get( "text" ).asString();
	}
	JsonParse( r.text, r.json, err );
	return r;
}

static std::string Field( const ToolReply& r, const char* f ) { return r.json.get( f ).asString(); }

static void TestP3ImageFiles()
{
	namespace fs = std::filesystem;
	using namespace RISE::TestSupport;
	std::printf( "[93-P3] images supplied as files: set_reference_image, compare_to_reference, imagine_scene\n" );

	std::error_code ec;
	const fs::path base = fs::path( ScratchTestRoot( "rise_mcp_p3_" ) );
	fs::remove_all( base, ec );
	const fs::path root = base / "project", outside = base / "outside";
	fs::create_directories( root / "refs" );
	fs::create_directories( outside );
	auto put = []( const fs::path& p, const std::string& b ) { std::ofstream( p, std::ios::binary ).write( b.data(), (std::streamsize)b.size() ); };
	// Render jobs, should one start, stay out of the user's cache folder.
	fs::create_directories( base / "jobs" );
	fs::permissions( base / "jobs", fs::perms::owner_all );
	setenv( "RISE_RENDER_JOBS_DIR", ( base / "jobs" ).string().c_str(), 1 );
	put( root / "scene.RISEscene", kScene );
	put( root / "refs" / "grey.png", SolidPng( 24, 24, 128, 128, 128 ) );
	put( root / "refs" / "red.png", SolidPng( 24, 24, 255, 0, 0 ) );
	put( root / "refs" / "wide.png", SolidPng( 1024, 512, 10, 200, 30 ) );
	put( root / "refs" / "photo.jpg", SmallJpeg() );
	put( root / "refs" / "photo_named.png", SmallJpeg() );
	put( root / "refs" / "notes.png", "TOP-SECRET-NOTES this is not a picture" );
	put( outside / "secret.png", SolidPng( 24, 24, 1, 2, 3 ) );
	fs::create_symlink( outside / "secret.png", root / "refs" / "link.png" );

	std::unique_ptr<AgentSession> owned = AgentSession::LoadFromFile( ( root / "scene.RISEscene" ).string(),
		AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining );
	Check( owned != nullptr, "P3 the fixture loads" );
	if( !owned ) return;
	// A provider that must never be reached from an external session.
	int providerCalls = 0;
	{
		AgentSession::AgentImageGenerator gen;
		gen.supported = true; gen.providerName = "gemini"; gen.modelId = "must-not-run";
		gen.generate = [&providerCalls]( const std::string& ) { ++providerCalls; return AgentSession::AgentImageGenOutcome(); };
		owned->SetImageGenerator( std::move( gen ) );
	}
	AgentMcpAdapter a( std::move( owned ), AgentAutonomy::Commit, McpSessionClass::Headless );
	const std::string before = CallTool( a, "read_document", "{}" ).text;

	// --- nothing registered: compare says what to call, even for a malformed call.
	for( const char* args : { "{\"reference\":\"photo\"}", "{}" } ) {
		const ToolReply r = CallTool( a, "compare_to_reference", args );
		Check( !r.protocolError && r.isError && r.text.find( "set_reference_image" ) != std::string::npos,
		       "P3 compare_to_reference with no reference names set_reference_image (" + r.text.substr( 0, 160 ) + ")" );
	}

	// --- register, compare.
	ToolReply r = CallTool( a, "set_reference_image", "{\"name\":\"grey\",\"path\":\"refs/grey.png\"}" );
	Check( !r.isError && r.json.get( "ok" ).asBool( false ) && Field( r, "status" ) == "registered" &&
	       r.json.get( "width" ).asNumber() == 24 && r.json.get( "references" ).size() == 1 && r.imageB64.empty(),
	       "P3 a PNG under the root registers (" + r.text.substr( 0, 200 ) + ")" );
	r = CallTool( a, "compare_to_reference", "{\"reference\":\"grey\"}" );
	const double greyRmse = r.json.get( "rmse" ).asNumber( -1 );
	Check( !r.isError && greyRmse >= 0 && r.json.get( "width" ).asNumber() == 24 && !r.imageB64.empty(),
	       "P3 compare_to_reference measures against it and returns the composite image block (" + r.text.substr( 0, 200 ) + ")" );
	r = CallTool( a, "compare_to_reference", "{\"reference\":\"nope\"}" );
	Check( r.isError && r.text.find( "grey" ) != std::string::npos, "P3 an unknown name lists the registered ones" );

	// --- replace: same name, different picture, different measurement; a failed replace keeps it.
	r = CallTool( a, "set_reference_image", "{\"name\":\"grey\",\"path\":\"refs/red.png\"}" );
	Check( Field( r, "status" ) == "replaced" && r.json.get( "references" ).size() == 1, "P3 the same name replaces" );
	const double redRmse = CallTool( a, "compare_to_reference", "{\"reference\":\"grey\",\"visual\":false}" ).json.get( "rmse" ).asNumber( -1 );
	Check( redRmse >= 0 && redRmse != greyRmse, "P3 the replaced picture is the one measured" );
	r = CallTool( a, "set_reference_image", "{\"name\":\"grey\",\"path\":\"refs/notes.png\"}" );
	Check( !r.json.get( "ok" ).asBool( true ) && Field( r, "reason" ) == "not_an_image" && r.text.find( "SECRET" ) == std::string::npos,
	       "P3 a non-image is refused by content, quoting none of it (" + r.text + ")" );
	Check( CallTool( a, "compare_to_reference", "{\"reference\":\"grey\",\"visual\":false}" ).json.get( "rmse" ).asNumber( -1 ) == redRmse,
	       "P3 a failed replacement keeps the earlier picture" );

	// --- a JPEG, by content whatever its name; and a large picture reduced to the preview cap.
	r = CallTool( a, "set_reference_image", "{\"name\":\"jpg\",\"path\":\"refs/photo.jpg\"}" );
	Check( r.json.get( "ok" ).asBool( false ) && r.json.get( "width" ).asNumber() == 32 && r.json.get( "height" ).asNumber() == 16,
	       "P3 a JPEG registers (" + r.text.substr( 0, 200 ) + ")" );
	Check( !CallTool( a, "compare_to_reference", "{\"reference\":\"jpg\"}" ).isError, "P3 a JPEG reference compares" );
	Check( CallTool( a, "set_reference_image", "{\"name\":\"jpg\",\"path\":\"refs/photo_named.png\"}" ).json.get( "ok" ).asBool( false ),
	       "P3 a JPEG named .png is still read as the JPEG it is" );
	r = CallTool( a, "set_reference_image", "{\"name\":\"wide\",\"path\":\"" + ( fs::canonical( root ) / "refs" / "wide.png" ).string() + "\"}" );
	Check( r.json.get( "ok" ).asBool( false ) && r.json.get( "sourceWidth" ).asNumber() == 1024 &&
	       r.json.get( "width" ).asNumber() == AgentSession::kFileReferenceMaxEdge && r.json.get( "height" ).asNumber() == 128,
	       "P3 an absolute path under the root works, and the long edge is reduced to the preview cap (" + r.text.substr( 0, 240 ) + ")" );
	Check( CallTool( a, "compare_to_reference", "{\"reference\":\"wide\",\"visual\":false}" ).json.get( "width" ).asNumber() == 256,
	       "P3 the comparison renders at the reduced size, never the file's" );

	// --- the path jail, as the verb reports it.
	struct Bad { const char* path; const char* reason; };
	const std::string outsideAbs = ( outside / "secret.png" ).string();
	const Bad badPaths[] = { { "../outside/secret.png", "bad_path" }, { "~/x.png", "bad_path" }, { "refs/link.png", "symlink" },
	                         { "refs/none.png", "not_found" }, { "refs", "not_a_file" }, { outsideAbs.c_str(), "outside_root" },
	                         { "/no/such/place.png", "outside_root" } };
	for( const Bad& b : badPaths ) {
		for( const char* verb : { "set_reference_image", "imagine_scene" } ) {
			// Each verb gets only its own arguments: an external session refuses one the schema lacks (doc 93 P6).
			r = CallTool( a, verb, std::string( std::string( verb ) == "imagine_scene" ? "{\"description\":\"d\",\"" : "{\"name\":\"x\",\"" ) +
				( std::string( verb ) == "imagine_scene" ? "imagePath" : "path" ) + "\":\"" + b.path + "\"}" );
			Check( !r.json.get( "ok" ).asBool( true ) && Field( r, "reason" ) == b.reason,
			       std::string( "P3 " ) + verb + " refuses `" + b.path + "` as " + b.reason + " (" + r.text.substr( 0, 200 ) + ")" );
		}
	}

	// --- decode bombs and damaged files: a category, before any full decode.
	struct BadImage { const char* file; std::string bytes; const char* reason; };
	const BadImage badImages[] = {
		{ "bomb.png",      PngClaiming( 100000, 100000 ),                        "bad_dimensions" },
		{ "maxed.png",     PngClaiming( 0x7FFFFFFF, 0x7FFFFFFF ),                "bad_dimensions" },
		{ "over.png",      PngClaiming( 4097, 4096 ),                            "bad_dimensions" },
		{ "zero.png",      PngClaiming( 0, 64 ),                                 "bad_dimensions" },
		{ "tiny.png",      SolidPng( 8, 8, 1, 1, 1 ),                            "bad_dimensions" },
		{ "bomb.jpg",      JpegClaiming( 65000, 65000 ),                         "bad_dimensions" },
		{ "rescan.jpg",    BaselineRescanJpeg( 4096, 4096, 256 ),                "too_complex" },
		{ "flood.png",     FloodPng( 960 ),                                      "too_complex" },
		{ "strip.png",     PngClaiming( 1000001, 16 ),                           "bad_dimensions" },
		{ "cut.png",       SolidPng( 24, 24, 9, 9, 9 ).substr( 0, 400 ),         "decode_failed" },
		{ "short.png",     PngClaiming( 64, 64 ),                                "decode_failed" },
		{ "cut.jpg",       SmallJpeg().substr( 0, 260 ),                         "decode_failed" },
		{ "sig.png",       std::string( "\x89PNG\r\n\x1a\n", 8 ),                 "decode_failed" },
		{ "text.jpg",      "hello",                                              "not_an_image" },
		{ "empty.png",     "",                                                   "not_an_image" },
		{ "gif.png",       std::string( "GIF89a\x01\x00\x01\x00\x00\x00\x00;", 14 ), "not_an_image" } };
	for( const BadImage& b : badImages ) {
		put( root / "refs" / b.file, b.bytes );
		r = CallTool( a, "set_reference_image", std::string( "{\"name\":\"bad\",\"path\":\"refs/" ) + b.file + "\"}" );
		Check( !r.isError && !r.json.get( "ok" ).asBool( true ) && Field( r, "reason" ) == b.reason,
		       std::string( "P3 " ) + b.file + " is refused as " + b.reason + " (" + r.text.substr( 0, 240 ) + ")" );
	}
	// The reduced copy keeps 16 pixels too: under 16:1 for a reference, under 32:1 for a target.
	put( root / "refs" / "r16.png", SolidPng( 512, 32, 1, 1, 1 ) );
	put( root / "refs" / "r17.png", SolidPng( 1000, 33, 1, 1, 1 ) );
	put( root / "refs" / "r32.png", SolidPng( 1024, 32, 1, 1, 1 ) );
	Check( Field( CallTool( a, "set_reference_image", "{\"name\":\"bad\",\"path\":\"refs/r16.png\"}" ), "reason" ) == "bad_dimensions" &&
	       Field( CallTool( a, "imagine_scene", "{\"description\":\"d\",\"imagePath\":\"refs/r32.png\"}" ), "reason" ) == "bad_dimensions",
	       "P3 a 16:1 reference and a 32:1 target are refused as too narrow" );
	// A phone's motion photo: a JPEG with a payload after its end.
	put( root / "refs" / "motion.jpg", SmallJpeg() + std::string( 300000, '\xFF' ) + std::string( "\xFF\xDA\xFF\xDA", 4 ) );
	Check( CallTool( a, "set_reference_image", "{\"name\":\"jpg\",\"path\":\"refs/motion.jpg\"}" ).json.get( "ok" ).asBool( false ),
	       "P3 a JPEG with an appended payload registers" );
	// The pixel cap is inclusive, and a header at the cap still needs real pixels.
	put( root / "refs" / "atcap.png", PngClaiming( 4096, 4096 ) );
	Check( Field( CallTool( a, "set_reference_image", "{\"name\":\"bad\",\"path\":\"refs/atcap.png\"}" ), "reason" ) == "decode_failed",
	       "P3 4096x4096 passes the header cap (and then fails to decode: no pixels)" );
	// Ancillary chunks never reach libpng: an unknown CRITICAL chunk, which libpng refuses, is dropped with them.
	put( root / "refs" / "extra.png", SolidPng( 24, 24, 5, 5, 5, PngChunk( "zTXt", std::string( "k\0\0junk", 7 ) ) + PngChunk( "ABCD", "x" ) ) );
	Check( CallTool( a, "set_reference_image", "{\"name\":\"extra\",\"path\":\"refs/extra.png\"}" ).json.get( "ok" ).asBool( false ),
	       "P3 only the pixel-carrying PNG chunks reach the decoder" );
	// File size: refused from the size alone.
	put( root / "refs" / "big.png", "x" );
	fs::resize_file( root / "refs" / "big.png", AgentSession::kProjectImageMaxFileBytes + 1, ec );
	Check( Field( CallTool( a, "set_reference_image", "{\"name\":\"bad\",\"path\":\"refs/big.png\"}" ), "reason" ) == "too_large",
	       "P3 a file over the byte cap is too_large" );

	// --- names, count, remove, and call shape.
	for( const std::string& bad : { std::string( "" ), std::string( "a b" ), std::string( ".hid" ), std::string( "a/b" ), std::string( 65, 'n' ) } )
		Check( Field( CallTool( a, "set_reference_image", "{\"name\":\"" + bad + "\",\"path\":\"refs/grey.png\"}" ), "reason" ) == "bad_name",
		       "P3 reference name `" + bad + "` is refused" );
	for( const char* bad : { "{}", "{\"name\":\"a\"}", "{\"name\":\"a\",\"path\":\"refs/grey.png\",\"remove\":true}", "{\"name\":\"a\",\"path\":3}",
	                         "{\"name\":\"a\",\"remove\":1}", "{\"name\":7,\"path\":\"refs/grey.png\"}" } )
		Check( CallTool( a, "set_reference_image", bad ).text.find( "-32602" ) != std::string::npos, std::string( "P3 a wrongly shaped call is -32602: " ) + bad );
	// grey, jpg, wide, extra are registered: four more fill the set of eight.
	for( int i = 0; i < 4; ++i )
		Check( CallTool( a, "set_reference_image", "{\"name\":\"n" + std::to_string( i ) + "\",\"path\":\"refs/grey.png\"}" ).json.get( "ok" ).asBool( false ),
		       "P3 reference " + std::to_string( 5 + i ) + " of 8 registers" );
	r = CallTool( a, "set_reference_image", "{\"name\":\"ninth\",\"path\":\"refs/grey.png\"}" );
	Check( Field( r, "reason" ) == "too_many" && r.json.get( "references" ).size() == 8, "P3 a ninth reference is refused" );
	Check( Field( CallTool( a, "set_reference_image", "{\"name\":\"n0\",\"path\":\"refs/red.png\"}" ), "status" ) == "replaced",
	       "P3 a full set still replaces" );
	r = CallTool( a, "set_reference_image", "{\"name\":\"n0\",\"remove\":true}" );
	Check( Field( r, "status" ) == "removed" && r.json.get( "references" ).size() == 7, "P3 remove:true drops one" );
	Check( Field( CallTool( a, "set_reference_image", "{\"name\":\"n0\",\"remove\":true}" ), "reason" ) == "unknown_name", "P3 removing it twice says so" );

	// --- imagine_scene by file.
	r = CallTool( a, "imagine_scene", "{\"description\":\"a red sphere\"}" );
	Check( !r.isError && !r.json.get( "ok" ).asBool( true ) && r.json.get( "needsImage" ).asBool( false ) &&
	       Field( r, "message" ).find( "imagePath" ) != std::string::npos && !r.json.has( "provider" ) && !r.json.has( "model" ),
	       "P3 imagine_scene without imagePath explains how to supply one (" + r.text.substr( 0, 200 ) + ")" );
	r = CallTool( a, "render", "{\"samples\":1,\"imageMaxEdge\":24}" );
	Check( !r.json.has( "sceneTarget" ), "P3 no target yet: a render carries no sceneTarget" );
	r = CallTool( a, "imagine_scene", "{\"description\":\"a red sphere\",\"imagePath\":\"refs/wide.png\"}" );
	Check( r.json.get( "ok" ).asBool( false ) && r.json.get( "imagined" ).asBool( false ) && r.json.get( "width" ).asNumber() == 512 &&
	       r.json.get( "height" ).asNumber() == 256 && !r.imageB64.empty(),
	       "P3 imagine_scene{imagePath} sets the target and returns it as an image (" + r.text.substr( 0, 200 ) + ")" );
	Check( !r.json.has( "provider" ) && !r.json.has( "model" ) && r.text.find( "gemini" ) == std::string::npos && r.text.find( "provider" ) == std::string::npos,
	       "P3 nothing attributes the harness's picture to a provider" );
	r = CallTool( a, "render", "{\"samples\":1,\"imageMaxEdge\":24}" );
	const JsonValue st = r.json.get( "sceneTarget" );
	Check( st.isObject() && st.get( "targetWidth" ).asNumber() == 512 && st.get( "composite" ).asBool( false ) &&
	       st.get( "compositeWidth" ).asNumber() == 24 && st.get( "compositeHeight" ).asNumber() == 24 + 2 + 12 && !r.imageB64.empty(),
	       "P3 the next full-frame render shows the target above it (" + JsonSerialize( st ) + ")" );
	r = CallTool( a, "imagine_scene", "{\"description\":\"again\",\"imagePath\":\"refs/photo.jpg\"}" );
	Check( r.json.get( "replacedPreviousTarget" ).asBool( false ) && r.json.get( "width" ).asNumber() == 32, "P3 a second picture (a JPEG) replaces the target" );
	Check( CallTool( a, "imagine_scene", "{\"description\":\"d\",\"imagePath\":5}" ).text.find( "-32602" ) != std::string::npos, "P3 a non-string imagePath is -32602" );
	Check( Field( CallTool( a, "imagine_scene", "{\"description\":\"" + std::string( AgentSession::kImagineDescriptionMaxBytes + 1, 'd' ) + "\",\"imagePath\":\"refs/red.png\"}" ), "reason" ) == "bad_description",
	       "P3 an over-long description is refused" );
	Check( providerCalls == 0, "P3 an external session never reaches the installed provider" );
	Check( CallTool( a, "read_document", "{}" ).text == before, "P3 the document and its headVersion are untouched by all of it" );

	// --- the root is the directory this session was given, not its name.  Every verb that reads or
	// writes through the jail refuses once the directory is swapped out, and works once it is back.
	{
		const fs::path moved = base / "project_moved";
		fs::create_directories( outside / "refs" );
		put( outside / "refs" / "grey.png", SolidPng( 24, 24, 9, 9, 9 ) );
		put( outside / "scene.RISEscene", kScene );
		const std::string calls[][2] = {
			{ "set_reference_image", "{\"name\":\"grey\",\"path\":\"refs/grey.png\"}" },
			{ "imagine_scene", "{\"description\":\"d\",\"imagePath\":\"refs/grey.png\"}" },
			{ "save_scene", "{}" },
			{ "save_scene", "{\"copyTo\":\"copy.RISEscene\"}" },
			{ "new_scene", "{\"path\":\"fresh.RISEscene\",\"discardUnsaved\":true}" },
			{ "render_job_start", "{\"width\":16,\"height\":16,\"samples\":1}" } };
		auto outsideFiles = [&]() {
			std::size_t n = 0;
			for( const auto& e : fs::recursive_directory_iterator( outside ) ) { (void)e; ++n; }
			return n;
		};
		const std::size_t files0 = outsideFiles();
		fs::rename( root, moved );
		fs::create_directory_symlink( outside, root );
		for( const auto& call : calls ) {
			r = CallTool( a, call[0], call[1] );
			Check( !r.json.get( "ok" ).asBool( false ) && r.text.find( "no longer the directory" ) != std::string::npos,
			       "P3 root swapped for a symlink: " + call[0] + call[1] + " is refused (" + r.text.substr( 0, 260 ) + ")" );
		}
		Check( outsideFiles() == files0, "P3 nothing was written in the directory that took its place" );
		fs::remove( root );
		fs::rename( moved, root );
		Check( CallTool( a, "set_reference_image", "{\"name\":\"grey\",\"path\":\"refs/grey.png\"}" ).json.get( "ok" ).asBool( false ) &&
		       CallTool( a, "save_scene", "{\"copyTo\":\"copy.RISEscene\"}" ).json.get( "ok" ).asBool( false ),
		       "P3 with the directory back, reads and writes work again" );
	}

	// --- new_scene starts with neither.
	r = CallTool( a, "new_scene", "{\"path\":\"next.RISEscene\"}" );
	Check( r.json.get( "ok" ).asBool( false ) && Field( r, "message" ).find( "reference images" ) != std::string::npos,
	       "P3 new_scene says the references and target were dropped (" + r.text.substr( 0, 240 ) + ")" );
	Check( CallTool( a, "compare_to_reference", "{\"reference\":\"grey\"}" ).text.find( "no reference image is registered" ) != std::string::npos,
	       "P3 after new_scene no reference is registered" );
	Check( !CallTool( a, "render", "{\"samples\":1,\"width\":24,\"height\":24,\"imageMaxEdge\":24}" ).json.has( "sceneTarget" ), "P3 after new_scene there is no scene target" );

	auto open = [&]( AgentAuthority auth ) {
		return AgentSession::LoadFromFile( ( root / "scene.RISEscene" ).string(), auth, AgentSession::AgentSessionMode::Refining );
	};
	// --- an untitled window (declared scene path ""): refused, with what to do.
	{
		std::unique_ptr<AgentSession> u = open( AgentAuthority::Owner );
		u->SetDeclaredScenePath( "" );
		AgentMcpAdapter g( std::move( u ), AgentAutonomy::Commit, McpSessionClass::GuiFull );
		r = CallTool( g, "set_reference_image", "{\"name\":\"a\",\"path\":\"refs/grey.png\"}" );
		Check( Field( r, "reason" ) == "no_project_root" && Field( r, "message" ).find( "save the scene first" ) != std::string::npos,
		       "P3 an untitled scene refuses a reference and says to save first (" + r.text + ")" );
		Check( Field( CallTool( g, "imagine_scene", "{\"description\":\"d\",\"imagePath\":\"refs/grey.png\"}" ), "reason" ) == "no_project_root",
		       "P3 an untitled scene refuses a target image" );
	}
	// --- a read-only session may still look: all three are session state, not edits.
	{
		AgentMcpAdapter ro( open( AgentAuthority::Owner ), AgentAutonomy::Read, McpSessionClass::Headless );
		Check( CallTool( ro, "set_reference_image", "{\"name\":\"a\",\"path\":\"refs/grey.png\"}" ).json.get( "ok" ).asBool( false ) &&
		       !CallTool( ro, "compare_to_reference", "{\"reference\":\"a\"}" ).isError &&
		       CallTool( ro, "imagine_scene", "{\"description\":\"d\",\"imagePath\":\"refs/grey.png\"}" ).json.get( "ok" ).asBool( false ),
		       "P3 all three work under --read-only" );
	}
	// --- the in-app class: no new verb, no new parameter, and imagePath does nothing.
	{
		int calls = 0;
		std::unique_ptr<AgentSession> u = open( AgentAuthority::Owner );
		AgentSession::AgentImageGenerator gen;
		gen.supported = true; gen.providerName = "gemini"; gen.modelId = "m";
		gen.generate = [&calls]( const std::string& ) {
			++calls;
			AgentSession::AgentImageGenOutcome o;
			const std::string png = SolidPng( 32, 32, 7, 8, 9 );
			o.ok = true; o.bytes.assign( png.begin(), png.end() ); o.mimeType = "image/png";
			return o;
		};
		u->SetImageGenerator( std::move( gen ) );
		AgentMcpAdapter in( std::move( u ), AgentAutonomy::Commit, McpSessionClass::InProcess );
		Check( CallTool( in, "set_reference_image", "{\"name\":\"a\",\"path\":\"refs/grey.png\"}" ).text.find( "-32601" ) != std::string::npos,
		       "P3 InProcess does not route set_reference_image" );
		r = CallTool( in, "imagine_scene", "{\"description\":\"d\",\"imagePath\":\"refs/grey.png\"}" );
		Check( calls == 1 && Field( r, "provider" ) == "gemini" && r.json.get( "width" ).asNumber() == 32,
		       "P3 InProcess imagine_scene still asks the provider and ignores imagePath" );
		r = CallTool( in, "compare_to_reference", "{\"reference\":\"a\"}" );
		Check( r.isError && r.text.find( "unknown reference 'a'" ) != std::string::npos && r.text.find( "set_reference_image" ) == std::string::npos,
		       "P3 InProcess compare_to_reference keeps its own refusal text" );
		AgentRpcDispatcher raw( open( AgentAuthority::Owner ) );
		const std::string rr = raw.HandleLine( Req( 1, "set_reference_image", [] { JsonValue p = JsonValue::MakeObject();
			p.set( "name", JsonValue::MakeString( "a" ) ); p.set( "path", JsonValue::MakeString( "refs/grey.png" ) ); return p; }() ) );
		Check( rr.find( "\"unavailable\"" ) != std::string::npos, "P3 an unarmed session has no root to read from (" + rr.substr( 0, 200 ) + ")" );
	}
	// --- the advertised schema differs by class exactly as the behaviour does.
	for( McpSessionClass cls : { McpSessionClass::InProcess, McpSessionClass::Headless, McpSessionClass::GuiFull } ) {
		AgentMcpAdapter x( nullptr, AgentAutonomy::Commit, cls );
		const JsonValue env = ParseResponse( x.HandleLine( Req( 9700, "tools/list", JsonValue::MakeObject() ) ), 9700 );
		const JsonValue& t = env.get( "result" ).get( "tools" );
		for( std::size_t i = 0; i < t.size(); ++i )
			if( t.at( i ).get( "name" ).asString() == "imagine_scene" )
				Check( t.at( i ).get( "inputSchema" ).get( "properties" ).has( "imagePath" ) == ( cls != McpSessionClass::InProcess ),
				       "P3 imagePath is advertised to the external classes only" );
	}
	unsetenv( "RISE_RENDER_JOBS_DIR" );
	fs::remove_all( base, ec );
}
#endif

int main()
{
	// G2 (2026-08-10): the build-plan gate is ON by default in production (a
	// construction site nobody remembered to touch gets it -- the fail-safe
	// polarity).  This binary does not test the gate, and its fixtures insert
	// geometry directly, so opt OUT once here rather than at every session.
	// The gate's own coverage lives in AgentChunkCrudTest's G2 block, which
	// re-enables it explicitly per session.
	RISE::Agent::AgentSession::SetBuildPlanGateDefaultEnabled( false );
	std::printf( "=== AgentMcpAdapterTest (Secure-MCP slice 1: MCP envelope adapter) ===\n" );

	const std::string scenePath = WriteTemp( "rise_mcp_adapter_slice1.RISEscene", kScene );
	Check( !scenePath.empty(), "wrote the scene to a temp file" );

	std::unique_ptr<AgentSession> session = AgentSession::LoadFromFile( scenePath );
	Check( session != nullptr, "AgentSession::LoadFromFile loads the native-v7 scene" );
	if( !session ) { std::printf( "cannot continue without a session\n" ); return 1; }

	// Arc 77 Phase 2 (2026-08-11): install the HOST half of imagine_scene, the
	// same seam AgentEvalRunner fills from the live transport -- so the MCP
	// path below drives the identical session code a real provider does, with
	// no network and no key.  The canned image is minted as a real, decodable
	// PNG from a throwaway session's build-plan sketch composite (256x256),
	// which avoids adding a PNG encoder to this test.
	{
		std::vector<unsigned char> cannedPng;
		{
			std::unique_ptr<AgentSession> minter = AgentSession::LoadFromFile( scenePath );
			if( minter ) {
				std::vector<AgentSession::AgentBuildPlanEntry> parts;
				AgentSession::AgentBuildPlanEntry e;
				e.element = "canned"; e.construction.push_back( "primitive" ); e.outline = "0 0; 1 0; 1 1; 0 1";
				e.pieces.push_back( "piece" );
				parts.push_back( e );
				cannedPng = minter->FileBuildPlan( parts ).compositePng;
			}
		}
		Check( !cannedPng.empty(), "minted a canned target PNG for the imagine_scene MCP test" );
		AgentSession::AgentImageGenerator gen;
		gen.supported    = true;
		gen.providerName = "gemini";
		gen.modelId      = "test-image-model";
		gen.generate = [cannedPng]( const std::string& ) {
			AgentSession::AgentImageGenOutcome o;
			o.ok = true; o.bytes = cannedPng; o.mimeType = "image/png";
			return o;
		};
		session->SetImageGenerator( std::move( gen ) );
	}

	AgentMcpAdapter mcp( std::move( session ), RISE::Agent::AgentAutonomy::Commit, RISE::Agent::McpSessionClass::InProcess );

	//----------------------------------------------------------------------
	// initialize -- protocolVersion/capabilities/serverInfo.
	//----------------------------------------------------------------------
	std::printf( "[initialize] handshake\n" );
	{
		JsonValue params = JsonValue::MakeObject();
		params.set( "protocolVersion", JsonValue::MakeString( "2025-03-26" ) );
		params.set( "capabilities", JsonValue::MakeObject() );
		JsonValue clientInfo = JsonValue::MakeObject();
		clientInfo.set( "name", JsonValue::MakeString( "test-client" ) );
		clientInfo.set( "version", JsonValue::MakeString( "0.0.1" ) );
		params.set( "clientInfo", clientInfo );

		const std::string resp = mcp.HandleLine( Req( 1, "initialize", params ) );
		JsonValue env = ParseResponse( resp, 1 );
		Check( !env.has( "error" ), "initialize returns a success (not an error)" );
		const JsonValue& result = env.get( "result" );
		Check( result.get( "protocolVersion" ).asString() == "2025-03-26",
		       "initialize echoes the matching client protocolVersion 2025-03-26" );
		Check( result.get( "capabilities" ).isObject(), "initialize result carries a capabilities object" );
		Check( result.get( "capabilities" ).has( "tools" ), "capabilities advertises the 'tools' capability" );
		Check( result.get( "serverInfo" ).get( "name" ).asString() == "rise",
		       "serverInfo.name == \"rise\"" );
		Check( !result.get( "serverInfo" ).get( "version" ).asString().empty(),
		       "serverInfo.version is non-empty" );
	}
	{
		// An UNRECOGNIZED client protocolVersion -> the adapter reports its
		// OWN baseline, not the client's unrecognized string.
		JsonValue params = JsonValue::MakeObject();
		params.set( "protocolVersion", JsonValue::MakeString( "1999-01-01" ) );
		const std::string resp = mcp.HandleLine( Req( 2, "initialize", params ) );
		JsonValue env = ParseResponse( resp, 2 );
		Check( env.get( "result" ).get( "protocolVersion" ).asString() == "2025-06-18",
		       "initialize with an unrecognized client protocolVersion reports the adapter's latest (2025-06-18)" );
	}

	//----------------------------------------------------------------------
	// ping -- MCP spec: the server MUST respond with an empty object
	// result.  RED-PROVE: this fails without the handler (falls through to
	// the -32601 method-not-found fallback instead of a success envelope).
	//----------------------------------------------------------------------
	std::printf( "[ping] MUST respond with an empty object result\n" );
	{
		const std::string resp = mcp.HandleLine( Req( 4, "ping", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 4 );
		Check( !env.has( "error" ), "ping is a JSON-RPC success (not -32601 method-not-found)" );
		Check( env.has( "result" ), "ping response has a result field" );
		const JsonValue& result = env.get( "result" );
		Check( result.isObject(), "ping result is a JSON object" );
		Check( result.members().size() == 0, "ping result is EMPTY ({}), per the MCP spec" );
	}

	//----------------------------------------------------------------------
	// id:null -- a PRESENT-but-null `id` is a REQUEST (must be answered,
	// with `id` echoed back as null), NOT a notification.  This is the one
	// place a plausible future "fix" (treating any falsy/absent id as a
	// notification) would silently break the JSON-RPC/MCP spec: the
	// notification test above keys strictly on the ABSENCE of the `id`
	// field, and this test proves id:null is different from id-absent.
	//----------------------------------------------------------------------
	std::printf( "[id:null] a present-but-null id is a REQUEST, not a notification\n" );
	{
		JsonValue req = JsonValue::MakeObject();
		req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
		req.set( "id", JsonValue::MakeNull() );
		req.set( "method", JsonValue::MakeString( "tools/list" ) );
		req.set( "params", JsonValue::MakeObject() );
		const std::string resp = mcp.HandleLine( JsonSerialize( req ) );
		Check( !resp.empty(), "id:null tools/list gets a REAL response line (not silently dropped like a notification)" );

		JsonValue env; std::string perr;
		Check( JsonParse( resp, env, perr ), "id:null response parses as JSON" );
		Check( env.isObject(), "id:null response is a JSON object" );
		Check( env.get( "jsonrpc" ).asString() == "2.0", "id:null response carries jsonrpc==2.0" );
		Check( env.has( "id" ), "id:null response HAS an id field" );
		Check( env.get( "id" ).isNull(), "id:null response echoes id back as null (not omitted, not a fabricated number)" );
		Check( !env.has( "error" ), "id:null tools/list is a JSON-RPC success" );
		Check( env.get( "result" ).get( "tools" ).size() >= 40, "id:null tools/list result carries full agent tool set" );
	}
	{
		// Same id:null contract for `ping`, cross-checking both fixes
		// together: the response is a full envelope (not dropped), the id
		// is echoed as null, and the result is the mandated empty object.
		JsonValue req = JsonValue::MakeObject();
		req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
		req.set( "id", JsonValue::MakeNull() );
		req.set( "method", JsonValue::MakeString( "ping" ) );
		const std::string resp = mcp.HandleLine( JsonSerialize( req ) );
		Check( !resp.empty(), "id:null ping gets a REAL response line" );

		JsonValue env; std::string perr;
		Check( JsonParse( resp, env, perr ), "id:null ping response parses as JSON" );
		Check( env.has( "id" ) && env.get( "id" ).isNull(), "id:null ping response echoes id back as null" );
		Check( !env.has( "error" ), "id:null ping is a JSON-RPC success" );
		Check( env.get( "result" ).isObject() && env.get( "result" ).members().size() == 0,
		       "id:null ping result is the empty object" );
	}

	//----------------------------------------------------------------------
	// notifications/initialized -- RED-PROVE: must be SILENT (empty
	// response), which the harness distinguishes from "responds with
	// something".  A naive always-respond implementation would return a
	// non-empty JSON-RPC envelope here; we assert the fix directly.
	//----------------------------------------------------------------------
	std::printf( "[notifications/initialized] RED-PROVE: silent (no response line)\n" );
	{
		// A true notification: no "id" field at all.
		JsonValue noIdReq = JsonValue::MakeObject();
		noIdReq.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
		noIdReq.set( "method", JsonValue::MakeString( "notifications/initialized" ) );
		noIdReq.set( "params", JsonValue::MakeObject() );
		const std::string line = JsonSerialize( noIdReq );

		const std::string resp = mcp.HandleLine( line );
		Check( resp.empty(), "notifications/initialized (no id) yields an EMPTY response (true MCP notification silence)" );

		// RED-PROVE harness: manually verify the naive alternative WOULD
		// have produced a non-empty line by checking that a REQUEST with
		// the SAME method but WITH an id (which our adapter treats as an
		// ordinary request, not a notification, since a real id was
		// supplied) DOES get a response -- proving HandleLine's silence
		// above is a deliberate branch on id-absence, not just a
		// coincidental empty method-not-found body.
		const std::string reqWithId = Req( 3, "notifications/initialized", JsonValue::MakeObject() );
		const std::string respWithId = mcp.HandleLine( reqWithId );
		Check( !respWithId.empty(),
		       "RED-PROVE: the SAME method WITH an id gets a real response (proves silence above is keyed on id-absence, not a fluke)" );
		JsonValue env = ParseResponse( respWithId, 3 );
		Check( env.has( "error" ), "notifications/initialized WITH an id (not a real notification) errors as an unhandled method" );
	}
	{
		// A non-initialized notification: also silent (forward-compatible
		// posture for future notification methods).
		JsonValue noIdReq = JsonValue::MakeObject();
		noIdReq.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
		noIdReq.set( "method", JsonValue::MakeString( "notifications/some_future_thing" ) );
		const std::string resp = mcp.HandleLine( JsonSerialize( noIdReq ) );
		Check( resp.empty(), "an unrecognized notification (no id) is also silently dropped" );
	}

	//----------------------------------------------------------------------
	// tools/list -- all verbs present; spot-check schemas + descriptions.
	//----------------------------------------------------------------------
	std::printf( "[tools/list] all verbs; schema + description spot-checks\n" );
	JsonValue toolsList;
	{
		const std::string resp = mcp.HandleLine( Req( 10, "tools/list", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 10 );
		Check( !env.has( "error" ), "tools/list returns a success" );
		toolsList = env.get( "result" ).get( "tools" );
		Check( toolsList.isArray(), "tools/list result.tools is an array" );

		static const char* const kExpectedNames[] = {
			// S1 (2026-08-11): the two staged-build-protocol verbs.
			"finish_element", "reopen_element",
			// S2 (2026-08-11): the two CLEAN-ROOM construction verbs.  Being
			// listed here only proves they are ADVERTISED; the structural
			// sweep further below is what proves they are also ROUTABLE.
			"build_element", "place_element",
			"read_document", "read_schema", "read_skill", "validate",
			"propose_patch", "propose_patches", "insert_chunk", "insert_chunks",
			"insert_material_scaffold", "insert_geometry_scaffold",
			"replace_geometry_scaffold",   // R2 (2026-08-10): one-call form revision
			"remove_chunk",
			"remove_chunks",   // R1a (2026-08-09): the ATOMIC batch remove
			"collapse_to_instances",   // 88 step 2 (2026-08-19): the condition-C rewrite verb
			"vary_material",           // 88 S5 (2026-08-20): the condition-D rewrite verb
			"add_wear",                // GEOMETRY_SHADING_SIGNALS sec 11 (2026-08-30): the condition-L rewrite verb
			"add_wetness",             // WETNESS_COAT_DESIGN sec 6/13 (2026-08-31): the condition-P rewrite verb
			"make_fabric",             // CLOTH_FABRIC_DESIGN 9.7 (2026-09-02): the fabric conversion verb
			"add_fuzz",                // CLOTH_FABRIC_DESIGN Phase 3 (2026-09-03): the fuzz-shell verb
			"render", "render_status", "render_wait", "render_cancel",
			// Simulation M5 (2026-11-23): the bake and live-simulation verbs.
			"sim_list", "sim_status", "sim_wait", "sim_bake", "sim_cancel",
			"sim_live_start", "sim_live_stop", "sim_seek",
			// Doc 92 S11: production render jobs.
			"render_job_start", "render_job_status", "render_job_wait", "render_job_cancel",
			// Simulation GUI status pass (2026-11-26): cache locations, parameter schema, validated edit.
			"sim_cache", "sim_param_get", "sim_param_set",
			"read_image", "read_viewport", "query_object_at",
			"scene_inventory",   // Arc 80 (2026-08-12): the FORWARD "where is everything" inventory
			"light_scene",       // Arc 81 (2026-08-12): the clean-room lighting pass
			"populate_scene",    // Arc 82 (2026-08-12): the clean-room population pass
			"compare_to_reference",
			"imagine_scene",   // Arc 77 Phase 2 (2026-08-11): the whole-scene imagined target
			"set_render_anchor",   // Doc 90 slice R1 (2026-08-22): the iteration ratchet's verb
			"revert_to_revision",  // Doc 90 slice R2 (2026-08-23): the ratchet's way back (MUTATING)
			"list_proposals", "resolve_proposal"
		};
		for( const char* expected : kExpectedNames ) {
			bool found = false;
			for( std::size_t i = 0; i < toolsList.size(); ++i ) {
				if( toolsList.at( i ).get( "name" ).asString() == expected ) { found = true; break; }
			}
			Check( found, std::string( "tools/list includes '" ) + expected + "'" );
		}

		// Helper: find a tool by name.
		auto FindTool = [&]( const std::string& name ) -> JsonValue {
			for( std::size_t i = 0; i < toolsList.size(); ++i )
				if( toolsList.at( i ).get( "name" ).asString() == name ) return toolsList.at( i );
			return JsonValue::MakeNull();
		};

		// Spot-check 1: propose_patch requires target/param/value.
		{
			JsonValue tool = FindTool( "propose_patch" );
			Check( tool.isObject(), "found propose_patch tool" );
			const JsonValue& schema = tool.get( "inputSchema" );
			Check( schema.get( "type" ).asString() == "object", "propose_patch inputSchema.type == \"object\"" );
			const JsonValue& required = schema.get( "required" );
			Check( required.isArray(), "propose_patch inputSchema has a required array" );
			bool hasTarget = false, hasParam = false, hasValue = false;
			for( std::size_t i = 0; i < required.size(); ++i ) {
				const std::string r = required.at( i ).asString();
				if( r == "target" ) hasTarget = true;
				if( r == "param" )  hasParam  = true;
				if( r == "value" )  hasValue  = true;
			}
			Check( hasTarget && hasParam && hasValue,
			       "propose_patch inputSchema.required == {target,param,value}" );
		}

		// Spot-check 2: validate requires NOTHING -- `text` is OPTIONAL.
		// FIX 4: the no-argument form validates the CURRENT scene.  While
		// `text` was required, the model re-emitted the whole scene to check
		// its own three-parameter patch (measured: 6,369 output tokens / 27.8 s
		// in one GUI turn), so a schema that still marked it required would
		// re-create that turn even with the RPC side fixed.
		{
			JsonValue tool = FindTool( "validate" );
			Check( tool.isObject(), "found validate tool" );
			const JsonValue& schema = tool.get( "inputSchema" );
			const JsonValue& required = schema.get( "required" );
			Check( !required.isArray() || required.size() == 0,
			       "validate inputSchema declares NO required parameters (the no-arg form is legal)" );
			Check( schema.get( "properties" ).get( "text" ).isObject(),
			       "validate inputSchema still declares the optional text parameter" );
			const std::string desc = tool.get( "description" ).asString();
			Check( desc.find( "NO ARGUMENTS" ) != std::string::npos,
			       "validate description leads with the no-argument current-scene form" );
		}

		// Spot-check 2b (R1a, 2026-08-09): remove_chunks declares a REQUIRED
		// string-ARRAY `targets` (never a singular `target`), plus the shared
		// optional baseHeadVersion -- and its description teaches the four
		// contract clauses a model cannot infer from the schema: prefer ONE
		// batched call, all-or-nothing, intra-batch references resolve in any
		// order, and there is no per-target `kind`.
		{
			JsonValue tool = FindTool( "remove_chunks" );
			Check( tool.isObject(), "found remove_chunks tool" );
			const JsonValue& schema = tool.get( "inputSchema" );
			Check( schema.get( "type" ).asString() == "object", "remove_chunks inputSchema.type == \"object\"" );
			const JsonValue& required = schema.get( "required" );
			Check( required.isArray() && required.size() == 1 && required.at( 0 ).asString() == "targets",
			       "remove_chunks inputSchema.required == [\"targets\"]" );
			const JsonValue& props = schema.get( "properties" );
			Check( props.get( "targets" ).get( "type" ).asString() == "array" &&
			       props.get( "targets" ).get( "items" ).get( "type" ).asString() == "string",
			       "remove_chunks `targets` is an ARRAY OF STRINGS (not a singular string)" );
			Check( !props.has( "target" ), "remove_chunks declares NO singular `target` property" );
			Check( !props.has( "kind" ),
			       "remove_chunks declares NO per-target `kind` -- that disambiguator stays exclusive to the "
			       "singular remove_chunk (including the unnamed-camera case)" );
			Check( props.get( "baseHeadVersion" ).isObject(),
			       "remove_chunks takes the shared optional baseHeadVersion precondition" );
			const std::string desc = tool.get( "description" ).asString();
			Check( desc.find( "ALL-OR-NOTHING" ) != std::string::npos,
			       "remove_chunks description states the ALL-OR-NOTHING contract" );
			Check( desc.find( "Prefer ONE remove_chunks call" ) != std::string::npos,
			       "remove_chunks description states the cost fact (prefer one batched call)" );
			Check( desc.find( "ONE undo step" ) != std::string::npos,
			       "remove_chunks description states the one-bump / one-undo-step property" );
			Check( desc.find( "SAME BATCH" ) != std::string::npos && desc.find( "ANY order" ) != std::string::npos,
			       "remove_chunks description teaches that intra-batch references resolve in any order" );
			Check( desc.find( "deduped" ) != std::string::npos,
			       "remove_chunks description states the dedupe behaviour" );
			Check( desc.find( "singular remove_chunk with `kind`" ) != std::string::npos,
			       "remove_chunks description names the singular verb as the escape hatch for kind/camera" );
		}

		// Spot-check 3: render_status requires renderJobId.
		{
			JsonValue tool = FindTool( "render_status" );
			Check( tool.isObject(), "found render_status tool" );
			const JsonValue& required = tool.get( "inputSchema" ).get( "required" );
			Check( required.size() == 1 && required.at( 0 ).asString() == "renderJobId",
			       "render_status inputSchema.required == [\"renderJobId\"]" );
		}

		// Simulation M5: sim_wait requires jobId and states render_wait's clamp.
		{
			JsonValue tool = FindTool( "sim_wait" );
			Check( tool.isObject(), "found sim_wait tool" );
			const JsonValue& required = tool.get( "inputSchema" ).get( "required" );
			Check( required.size() == 1 && required.at( 0 ).asString() == "jobId",
			       "sim_wait inputSchema.required == [\"jobId\"]" );
			const std::string d = tool.get( "inputSchema" ).get( "properties" ).get( "timeoutMs" ).get( "description" ).asString();
			Check( d.find( "[0,60000]" ) != std::string::npos, "sim_wait timeoutMs states the [0,60000] clamp" );
			JsonValue bake = FindTool( "sim_bake" );
			Check( bake.isObject() && bake.get( "description" ).asString().find( "save first" ) != std::string::npos,
			       "sim_bake states the save rule" );
		}

		// Description gotcha spot-checks: a known AgentRpc.h documented
		// gotcha string must appear verbatim (or in close paraphrase we
		// control) somewhere in the tool's descriptive text. The
		// width/height pairing + clamp gotchas live on the NESTED
		// per-property descriptions (inputSchema.properties.width/height),
		// which is the more useful place for an MCP client to see them --
		// so we search the WHOLE serialized tool object (top-level
		// description + every nested property description), not just the
		// top-level description string.
		{
			JsonValue tool = FindTool( "render" );
			const std::string wholeTool = JsonSerialize( tool );
			Check( wholeTool.find( "Must be paired with" ) != std::string::npos,
			       "render tool documents the width/height MUST-BE-PAIRED gotcha (in the width/height property descriptions)" );
			Check( wholeTool.find( "CLAMPED" ) != std::string::npos,
			       "render tool documents the samples/width/height CLAMP semantics" );
			Check( wholeTool.find( "async" ) != std::string::npos,
			       "render tool documents that async submission is not exposed on this headless transport" );
		}
		{
			JsonValue tool = FindTool( "propose_patch" );
			const std::string desc = tool.get( "description" ).asString();
			Check( desc.find( "conflict" ) != std::string::npos,
			       "propose_patch description documents the baseHeadVersion conflict protocol" );
			Check( desc.find( "retriable" ) != std::string::npos,
			       "propose_patch description documents the retriable flag" );
		}
		{
			JsonValue tool = FindTool( "read_image" );
			const std::string desc = tool.get( "description" ).asString();
			Check( desc.find( "image content block" ) != std::string::npos,
			       "read_image description documents the MCP image content block mapping" );
		}
		// G3a (2026-08-10): the build-plan schema v2 on the MCP surface.
		// `outline` REQUIRED with no opt-out is the mechanism itself, so an
		// adapter that shipped it optional would turn the slice off for every
		// MCP client while the chat codecs still enforced it.
		{
			JsonValue tool = FindTool( "file_build_plan" );
			const JsonValue& items = tool.get( "inputSchema" ).get( "properties" )
			                             .get( "elements" ).get( "items" );
			const JsonValue& req = items.get( "required" );
			bool hasOutline = false, hasView = false;
			for( std::size_t i = 0; i < req.size(); ++i ) {
				if( req.at( i ).asString() == "outline" ) hasOutline = true;
				if( req.at( i ).asString() == "view" )    hasView = true;
			}
			Check( hasOutline, "G3a: the MCP file_build_plan schema marks `outline` REQUIRED" );
			// S1 (2026-08-11): `pieces` is REQUIRED with minItems 1, on the
			// same force-level argument -- the decomposition IS the artifact,
			// so an adapter that shipped it optional would turn the slice off
			// for every MCP client while the chat codecs still enforced it.
			{
				bool hasPieces = false;
				for( std::size_t i = 0; i < req.size(); ++i )
					if( req.at( i ).asString() == "pieces" ) hasPieces = true;
				Check( hasPieces, "S1: the MCP file_build_plan schema marks `pieces` REQUIRED" );
				const JsonValue& pp = items.get( "properties" ).get( "pieces" );
				Check( pp.get( "type" ).asString() == "array" && pp.get( "minItems" ).asNumber( -1 ) == 1.0,
				       "S1: `pieces` is an array with minItems 1" );
			}
			{
				bool hasElement = false;
				for( std::size_t i = 0; i < req.size(); ++i )
					if( req.at( i ).asString() == "element" ) hasElement = true;
				Check( hasElement, "S1: and `element` (the renamed `part`) is REQUIRED" );
			}
			Check( !hasView,   "G3a: and leaves `view` OPTIONAL (it defaults to front)" );
			const JsonValue& viewEnum = items.get( "properties" ).get( "view" ).get( "enum" );
			Check( viewEnum.isArray() && viewEnum.size() == 3 && viewEnum.at( 0 ).asString() == "front",
			       "G3a: `view` carries the closed front|side|top enum, derived from "
			       "kBuildPlanViewValues so it cannot drift" );
			Check( items.get( "properties" ).get( "outline" ).get( "description" )
			            .asString().find( "at least 3" ) != std::string::npos,
			       "G3a: and the outline description states the 3-point minimum the dispatcher enforces" );
		}
		// G3b (2026-08-10): the CONSUMING half of the same artifact -- an MCP
		// client that is told how to file a sketch and not how to consult it
		// has the target filed and never used, a named stop-rule condition in
		// the design doc (sec 11).  SourceHygieneTest pins the description's
		// six load-bearing facts against the chat codec's; this pins that the
		// property EXISTS on the generated schema at all.
		{
			JsonValue tool = FindTool( "render" );
			const JsonValue& props = tool.get( "inputSchema" ).get( "properties" );
			Check( props.has( "target" ), "G3b: the MCP render schema declares the `target` property" );
			Check( props.get( "target" ).get( "type" ).asString() == "string",
			       "G3b: and types it as a string" );
		}
		// Arc 77 Phase 2 (2026-08-11): imagine_scene must EXIST on the MCP
		// surface with its one required param.  SourceHygieneTest pins the
		// description's load-bearing sentences against the chat codec's
		// canonical copy; this pins that the tool and its schema are here at
		// all -- an MCP client told nothing about it cannot use the mechanism.
		{
			JsonValue tool = FindTool( "imagine_scene" );
			Check( tool.isObject(), "Arc77: tools/list declares imagine_scene" );
			const JsonValue& schema = tool.get( "inputSchema" );
			Check( schema.get( "properties" ).has( "description" ),
			       "Arc77: its schema declares the `description` property" );
			Check( schema.get( "properties" ).get( "description" ).get( "type" ).asString() == "string",
			       "Arc77: typed as a string" );
			const JsonValue& req = schema.get( "required" );
			bool requiresDescription = false;
			for( std::size_t i = 0; i < req.size(); ++i )
				if( req.at( i ).asString() == "description" ) requiresDescription = true;
			Check( requiresDescription,
			       "Arc77: and marks it REQUIRED -- an absent one is a -32602, so a schema that "
			       "left it optional would cost every MCP client a round trip to discover" );
		}
	}

	//----------------------------------------------------------------------
	// tools/call happy path: read_document.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] read_document happy path\n" );
	{
		const std::string resp = mcp.HandleLine( ReqToolCall( 20, "read_document", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 20 );
		Check( !env.has( "error" ), "tools/call(read_document) is a JSON-RPC success (not a protocol error)" );
		const JsonValue& result = env.get( "result" );
		Check( result.get( "isError" ).asBool( true ) == false, "tools/call(read_document) isError == false" );
		const JsonValue& content = result.get( "content" );
		Check( content.isArray() && content.size() >= 1, "tools/call(read_document) content is a non-empty array" );
		const std::string text = content.at( 0 ).get( "text" ).asString();
		Check( text.find( "sphere_geometry" ) != std::string::npos,
		       "tools/call(read_document) text content carries the expected 'sphere_geometry' chunk keyword" );
		Check( content.at( 0 ).get( "type" ).asString() == "text",
		       "tools/call(read_document) content block type == \"text\"" );
		// The BEHAVIOURAL half of the 2026-08-11 unification pin (the other
		// half is SourceHygieneTest's source-text parity check): a verb that
		// carries no pixels must emit NO image content block, whatever the
		// image branch is implemented with.  Scanning the WHOLE array, not
		// just block 0, is the point -- a predicate that wrongly admitted
		// read_document would append the image AHEAD of this text block and
		// the type check above would go red for the wrong reason, or behind
		// it and go unnoticed entirely.
		bool foundImage = false;
		for( std::size_t i = 0; i < content.size(); ++i )
			if( content.at( i ).get( "type" ).asString() == "image" ) foundImage = true;
		Check( !foundImage,
		       "tools/call(read_document) emits NO image content block -- a non-image verb never "
		       "acquires one, however the shared image predicate is rewritten" );
	}

	//----------------------------------------------------------------------
	// tools/call happy path: render (synchronous).
	//----------------------------------------------------------------------
	std::printf( "[tools/call] render (sync) happy path\n" );
	{
		const std::string resp = mcp.HandleLine( ReqToolCall( 21, "render", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 21 );
		Check( !env.has( "error" ), "tools/call(render) is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "tools/call(render) isError == false" );
		const std::string text = result.get( "content" ).at( 0 ).get( "text" ).asString();
		JsonValue renderResult; std::string perr;
		Check( JsonParse( text, renderResult, perr ), "tools/call(render) text content parses back to JSON" );
		Check( renderResult.get( "ok" ).asBool(), "tools/call(render) inner render result ok == true" );
		Check( renderResult.get( "width" ).asNumber() == 24.0, "tools/call(render) inner result width == 24" );
	}

	//----------------------------------------------------------------------
	// tools/call happy path: read_image -- MCP image content block with
	// valid base64 that decodes to a PNG header.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] read_image -> MCP image content block\n" );
	{
		const std::string resp = mcp.HandleLine( ReqToolCall( 22, "read_image", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 22 );
		Check( !env.has( "error" ), "tools/call(read_image) is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "tools/call(read_image) isError == false" );
		const JsonValue& content = result.get( "content" );
		Check( content.isArray() && content.size() >= 2,
		       "tools/call(read_image) content carries at least an image block + a text block" );

		bool foundImageBlock = false;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			if( block.get( "type" ).asString() == "image" ) {
				foundImageBlock = true;
				Check( block.get( "mimeType" ).asString() == "image/png",
				       "read_image image content block mimeType == \"image/png\"" );
				const std::string b64 = block.get( "data" ).asString();
				Check( !b64.empty(), "read_image image content block 'data' is non-empty base64" );
				std::vector<unsigned char> png;
				Check( Base64Decode( b64, png ), "read_image image content block base64 decodes cleanly" );
				Check( png.size() >= 8 &&
				       png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G' &&
				       png[4] == 0x0D && png[5] == 0x0A && png[6] == 0x1A && png[7] == 0x0A,
				       "read_image image content block decodes to the \\x89PNG signature" );
			}
		}
		Check( foundImageBlock, "tools/call(read_image) content includes a {type:\"image\"} block" );
		CheckNoBase64InText( content, "S1 read_image" );
		for( std::size_t i = 0; i < content.size(); ++i ) {
			if( content.at( i ).get( "type" ).asString() != "text" ) continue;
			const std::string text = content.at( i ).get( "text" ).asString();
			Check( text.find( "<omitted: see image block>" ) != std::string::npos &&
			       text.find( "byteLength" ) != std::string::npos,
			       "S1 read_image: text block keeps the metadata and names the omission placeholder" );
		}
	}

	//----------------------------------------------------------------------
	// G3a (2026-08-10): tools/call(file_build_plan) -- the composite SKETCH
	// PNG must ride back as a real MCP image content block, not merely as a
	// base64 string buried in the text block.  The whole point of the echo is
	// that the model SEES what it sketched; on this transport "sees" means an
	// image block, and a client is not required to know that some field of
	// some verb's JSON happens to be a picture.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] G3a file_build_plan -> MCP image content block (the sketch composite)\n" );
	{
		JsonValue entry = JsonValue::MakeObject();
		entry.set( "element",      JsonValue::MakeString( "wing" ) );
		// S1 (2026-08-11): `pieces` is a REQUIRED build-plan field.
		{
			JsonValue piecesArr = JsonValue::MakeArray();
			piecesArr.push_back( JsonValue::MakeString( "piece" ) );
			entry.set( "pieces", piecesArr );
		}
		entry.set( "construction", JsonValue::MakeString( "sweep" ) );
		entry.set( "outline",      JsonValue::MakeString( "0 0; 3 1; 2 2; -1 1.4" ) );
		JsonValue arr = JsonValue::MakeArray();
		arr.push_back( entry );
		JsonValue args = JsonValue::MakeObject();
		args.set( "elements", arr );

		const std::string resp = mcp.HandleLine( ReqToolCall( 23, "file_build_plan", args ) );
		JsonValue env = ParseResponse( resp, 23 );
		Check( !env.has( "error" ), "tools/call(file_build_plan) is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "tools/call(file_build_plan) isError == false" );
		const JsonValue& content = result.get( "content" );
		bool foundImage = false;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			if( block.get( "type" ).asString() != "image" ) continue;
			foundImage = true;
			std::vector<unsigned char> png;
			Check( Base64Decode( block.get( "data" ).asString(), png ) && png.size() >= 8 &&
			       png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G',
			       "G3a: the sketch composite decodes to the \\x89PNG signature" );
		}
		Check( foundImage,
		       "G3a MONEY ASSERTION: tools/call(file_build_plan) content includes a {type:\"image\"} "
		       "block -- the model SEES its own sketch on the MCP transport too" );
	}

	//----------------------------------------------------------------------
	// G3b (2026-08-10): tools/call(render {isolate, target}) -- the
	// [sketch | silhouette | overlay] composite must ALSO arrive as a real
	// MCP image content block, for exactly the reason the sketch does: the
	// composite is how the filed sketch re-enters the model's context at
	// consultation time (design doc sec 4.3), and a base64 field buried in a
	// text block is not something a client is required to recognize as a
	// picture.  Relies on the file_build_plan call above having filed "wing".
	//
	// The presence half is asserted here; the SCOPE half -- what a plain
	// `render` (no target) does and does not return -- is asserted just below
	// this block, now that the 2026-08-11 follow-up has landed and the scope
	// has flipped from "still excluded" to "now covered".
	//----------------------------------------------------------------------
	std::printf( "[tools/call] G3b render{isolate,target} -> MCP image content block (the comparison composite)\n" );
	{
		JsonValue args = JsonValue::MakeObject();
		args.set( "isolate", JsonValue::MakeString( "obj_sph" ) );
		args.set( "target",  JsonValue::MakeString( "wing" ) );
		args.set( "mode",    JsonValue::MakeString( "objectmap" ) );

		const std::string resp = mcp.HandleLine( ReqToolCall( 24, "render", args ) );
		JsonValue env = ParseResponse( resp, 24 );
		Check( !env.has( "error" ), "tools/call(render{target}) is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "tools/call(render{target}) isError == false" );
		const JsonValue& content = result.get( "content" );
		bool foundImage = false;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			if( block.get( "type" ).asString() != "image" ) continue;
			foundImage = true;
			std::vector<unsigned char> png;
			Check( Base64Decode( block.get( "data" ).asString(), png ) && png.size() >= 8 &&
			       png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G',
			       "G3b: the comparison composite decodes to the \\x89PNG signature" );
		}
		Check( foundImage,
		       "G3b MONEY ASSERTION: tools/call(render{isolate,target}) content includes a "
		       "{type:\"image\"} block -- the composite is the point of the call, so it cannot "
		       "arrive as text only" );
	}

	//----------------------------------------------------------------------
	// 2026-08-11: the tools/call image branch now routes through the SAME
	// ChatToolResultCarriesImage predicate the chat transports use (see
	// AgentMcpAdapter.cpp), rather than a private hardcoded verb list --
	// closing the gap where a plain render{imageMaxEdge} reached MCP
	// clients only as base64 text buried inside the serialized JSON.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] plain render{imageMaxEdge} -> MCP image content block (the 2026-08-11 gap closure)\n" );
	{
		JsonValue args = JsonValue::MakeObject();
		args.set( "imageMaxEdge", JsonValue::MakeNumber( 32 ) );
		const std::string resp = mcp.HandleLine( ReqToolCall( 25, "render", args ) );
		JsonValue env = ParseResponse( resp, 25 );
		Check( !env.has( "error" ), "tools/call(render{imageMaxEdge}) is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "tools/call(render{imageMaxEdge}) isError == false" );
		const JsonValue& content = result.get( "content" );
		bool foundImage = false, foundStats = false;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			const std::string type = block.get( "type" ).asString();
			if( type == "image" ) {
				foundImage = true;
				std::vector<unsigned char> png;
				Check( Base64Decode( block.get( "data" ).asString(), png ) && png.size() >= 8 &&
				       png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G' &&
				       png[4] == 0x0D && png[5] == 0x0A && png[6] == 0x1A && png[7] == 0x0A,
				       "plain render{imageMaxEdge}: image content block decodes to the \\x89PNG signature" );
			} else if( type == "text" ) {
				const std::string text = block.get( "text" ).asString();
				if( text.find( "byteLength" ) != std::string::npos ||
				    text.find( "imageWidth" ) != std::string::npos )
					foundStats = true;
			}
		}
		Check( foundImage,
		       "MONEY ASSERTION: tools/call(render{imageMaxEdge}) content includes a {type:\"image\"} "
		       "block -- the pre-existing render/MCP gap is closed, and this is the most-called verb "
		       "on the transport so it matters most" );
		Check( foundStats,
		       "tools/call(render{imageMaxEdge}) still carries a {type:\"text\"} block with the "
		       "render statistics (byteLength/imageWidth/...) alongside the image block" );
		CheckNoBase64InText( content, "S1 render{imageMaxEdge}" );
	}
	// Doc 91 V2 (2026-10-17): render{zoom} over the MCP transport -- the param
	// reaches the session, the `zoom` result block comes back in the text content,
	// and the conflict with `isolate` is a clean error, not a render.
	std::printf( "[tools/call] V2 render{zoom} -> the zoom block rides back; zoom+isolate is refused\n" );
	{
		JsonValue args = JsonValue::MakeObject();
		args.set( "zoom", JsonValue::MakeString( "obj_sph" ) );
		args.set( "imageMaxEdge", JsonValue::MakeNumber( 32 ) );
		const std::string resp = mcp.HandleLine( ReqToolCall( 9101, "render", args ) );
		JsonValue env = ParseResponse( resp, 9101 );
		Check( !env.has( "error" ), "tools/call(render{zoom}) is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "tools/call(render{zoom}) isError == false" );
		const JsonValue& content = result.get( "content" );
		bool sawZoom = false, sawImage = false;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			const std::string type = block.get( "type" ).asString();
			if( type == "image" ) sawImage = true;
			if( type == "text" && block.get( "text" ).asString().find( "\"zoom\"" ) != std::string::npos &&
			    block.get( "text" ).asString().find( "\"fovDegrees\"" ) != std::string::npos )
				sawZoom = true;
		}
		Check( sawZoom, "V2 the MCP text content carries the nested `zoom` object (fovDegrees ...)" );
		Check( sawImage, "V2 and the zoomed frame rides back as an image block" );

		JsonValue bad = JsonValue::MakeObject();
		bad.set( "zoom", JsonValue::MakeString( "obj_sph" ) );
		bad.set( "isolate", JsonValue::MakeString( "obj_sph" ) );
		const std::string badResp = mcp.HandleLine( ReqToolCall( 9102, "render", bad ) );
		JsonValue badEnv = ParseResponse( badResp, 9102 );
		const bool refused = badEnv.has( "error" ) || badEnv.get( "result" ).get( "isError" ).asBool( false );
		Check( refused, "V2 tools/call(render{zoom, isolate}) is refused (isError / JSON-RPC error), not rendered" );
	}
	std::printf( "[tools/call] a render WITHOUT imageMaxEdge still returns no image content block\n" );
	{
		// Pins that the unification did not WIDEN the statistics-only
		// render's response shape -- no imageMaxEdge means no png_base64 in
		// the inner result, so the shared predicate is false and this stays
		// a text-only reply, exactly as before 2026-08-11.
		const std::string resp = mcp.HandleLine( ReqToolCall( 28, "render", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 28 );
		// Assert the SUCCESS first.  Without this the check below passes
		// vacuously on a render that failed outright: JsonValue::get on a
		// missing key returns a null value, `content` would be empty, the
		// loop would not execute, and "no image block" would read GREEN over
		// a broken verb.
		Check( !env.has( "error" ), "tools/call(render) with no imageMaxEdge is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ),
		       "tools/call(render) with no imageMaxEdge isError == false" );
		const JsonValue& content = result.get( "content" );
		Check( content.isArray() && content.size() >= 1,
		       "tools/call(render) with no imageMaxEdge still returns a non-empty content array" );
		bool foundImage = false;
		for( std::size_t i = 0; i < content.size(); ++i )
			if( content.at( i ).get( "type" ).asString() == "image" ) foundImage = true;
		Check( !foundImage,
		       "tools/call(render) with no imageMaxEdge still returns no image content block -- "
		       "the statistics-only response shape is unchanged" );
		// ORDERING NOTE (Arc 77 Phase 2, 2026-08-11): this assertion was once
		// order-sensitive -- Phase 2 made a plain render carry the strip
		// unconditionally once a target existed.  Phase 2b sizes the composite
		// by `imageMaxEdge`, so "no imageMaxEdge means no image block" now
		// holds with or without a target, and the Phase 2b block further down
		// asserts exactly that on a session that HAS one.
	}

	//----------------------------------------------------------------------
	// Arc 77 Phase 2 (2026-08-11): tools/call(imagine_scene) -- the generated
	// scene target must arrive as a real MCP image content block, for the
	// same reason the sketch echo does: the model has to SEE its own
	// imagination for the loop to close at all.  And exactly ONE image block:
	// the adapter routes through the shared ChatToolResultCarriesImage
	// predicate over a single png_base64 field, so a second image here would
	// mean a duplicate key had been serialized upstream.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] Arc77 imagine_scene -> MCP image content block (the generated target)\n" );
	{
		JsonValue args = JsonValue::MakeObject();
		args.set( "description",
			JsonValue::MakeString( "a single grey sphere on a dark floor, lit from the front" ) );
		const std::string resp = mcp.HandleLine( ReqToolCall( 26, "imagine_scene", args ) );
		JsonValue env = ParseResponse( resp, 26 );
		Check( !env.has( "error" ), "tools/call(imagine_scene) is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "tools/call(imagine_scene) isError == false" );
		const JsonValue& content = result.get( "content" );
		int imageBlocks = 0;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			if( block.get( "type" ).asString() != "image" ) continue;
			++imageBlocks;
			std::vector<unsigned char> png;
			Check( Base64Decode( block.get( "data" ).asString(), png ) && png.size() >= 8 &&
			       png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G',
			       "Arc77: the generated scene target decodes to the \\x89PNG signature" );
		}
		Check( imageBlocks == 1,
		       "Arc77 MONEY ASSERTION: tools/call(imagine_scene) returns EXACTLY ONE "
		       "{type:\"image\"} block -- the model sees its own imagination, and the "
		       "exactly-one-png_base64 discipline holds through the MCP transport" );
	}

	//----------------------------------------------------------------------
	// Arc 77 Phase 2: and the render that FOLLOWS it carries the whole-scene
	// target -- the target-above-render composite, again exactly one image
	// block, plus the factual sceneTarget block in the text block.
	//
	// Phase 2b (2026-08-11): the composite is now sized by `imageMaxEdge`
	// (its render half is exactly the frame the same call would otherwise
	// have returned), so it rides only when an inline image was asked for --
	// both halves of that are asserted below.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] Arc77 render after imagine -> the target-above-render composite\n" );
	{
		JsonValue args = JsonValue::MakeObject();
		args.set( "imageMaxEdge", JsonValue::MakeNumber( 192 ) );
		const std::string resp = mcp.HandleLine( ReqToolCall( 27, "render", args ) );
		JsonValue env = ParseResponse( resp, 27 );
		Check( !env.has( "error" ), "tools/call(render) after an imagine is a JSON-RPC success" );
		const JsonValue& result = env.get( "result" );
		Check( !result.get( "isError" ).asBool( true ), "isError == false" );
		const JsonValue& content = result.get( "content" );
		int imageBlocks = 0;
		bool sawSceneTargetFacts = false;
		bool sawAnyScore = false;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			if( block.get( "type" ).asString() == "image" ) ++imageBlocks;
			if( block.get( "type" ).asString() == "text" ) {
				const std::string text = block.get( "text" ).asString();
				if( text.find( "\"sceneTarget\"" ) != std::string::npos ) sawSceneTargetFacts = true;
				if( text.find( "\"rmse\"" ) != std::string::npos ||
				    text.find( "renderMean" ) != std::string::npos ||
				    text.find( "targetMean" ) != std::string::npos )
					sawAnyScore = true;
			}
		}
		Check( imageBlocks == 1,
		       "Arc77 MONEY ASSERTION: a render{imageMaxEdge} on a session with a scene target "
		       "returns EXACTLY ONE image block -- the composite REPLACES the frame, never rides "
		       "alongside it" );
		Check( sawSceneTargetFacts,
		       "Arc77: and the serialized result carries the factual sceneTarget block" );
		Check( !sawAnyScore,
		       "Arc77 Phase 2b MONEY ASSERTION: and that block carries NO similarity score and no "
		       "per-channel means -- an RMSE over the full frame is a tone metric, and the live "
		       "run that shipped it measured the model answering with emissive_scale 25.0 and "
		       "light power 80.  The composite IMAGE is the comparison." );
	}

	//----------------------------------------------------------------------
	// Phase 2b: and the SAME render with no `imageMaxEdge` returns the facts
	// and NO image -- the composite is sized by that bound, so a call that
	// asked for no picture is not handed one (which is also exactly what a
	// pre-scene-target session did).
	//----------------------------------------------------------------------
	std::printf( "[tools/call] Arc77 Phase 2b render with NO imageMaxEdge -> facts, no image\n" );
	{
		const std::string resp = mcp.HandleLine(
			ReqToolCall( 28, "render", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 28 );
		Check( !env.has( "error" ), "tools/call(render) with no imageMaxEdge is a JSON-RPC success" );
		const JsonValue& content = env.get( "result" ).get( "content" );
		int imageBlocks = 0;
		bool sawSceneTargetFacts = false;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			const JsonValue& block = content.at( i );
			if( block.get( "type" ).asString() == "image" ) ++imageBlocks;
			if( block.get( "type" ).asString() == "text" &&
			    block.get( "text" ).asString().find( "\"sceneTarget\"" ) != std::string::npos )
				sawSceneTargetFacts = true;
		}
		Check( imageBlocks == 0,
		       "Arc77 Phase 2b: no inline image was requested, so none is returned -- the render "
		       "is never shown smaller (or larger) than the caller asked for because a target "
		       "exists" );
		Check( sawSceneTargetFacts,
		       "Arc77 Phase 2b: the sceneTarget facts still ride, so the model knows a target is "
		       "held even on a call it asked no picture of" );
	}

	//----------------------------------------------------------------------
	// propose_patch on a nonexistent entity: the WRAPPED verb reports this
	// as a JSON-RPC SUCCESS whose result carries applied=false/
	// status="rejected" (AgentRpc.cpp's ProposePatch contract: a rejected
	// edit is not a JSON-RPC error, it is an honest structured "no" so the
	// head-untouched guarantee is visible in the result). This adapter
	// performs ZERO param/result translation, so that stays isError:false
	// here too -- verified explicitly so a future edit doesn't quietly
	// start reinterpreting "applied:false" as a protocol/tool error.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] propose_patch(unknown entity) -> a SUCCESS result with applied:false (not isError)\n" );
	{
		JsonValue args = JsonValue::MakeObject();
		args.set( "target", JsonValue::MakeString( "this_entity_does_not_exist_anywhere" ) );
		args.set( "param",  JsonValue::MakeString( "radius" ) );
		args.set( "value",  JsonValue::MakeString( "1.0" ) );
		const std::string resp = mcp.HandleLine( ReqToolCall( 23, "propose_patch", args ) );
		JsonValue env = ParseResponse( resp, 23 );
		Check( !env.has( "error" ),
		       "tools/call(propose_patch, unknown entity) is a JSON-RPC SUCCESS envelope" );
		Check( env.has( "result" ), "tools/call(propose_patch, unknown entity) has a result field" );
		const JsonValue& result = env.get( "result" );
		Check( result.get( "isError" ).asBool( true ) == false,
		       "tools/call(propose_patch, unknown entity) isError == false (a rejected edit is a structured result, not a tool-execution error)" );
		const JsonValue& content = result.get( "content" );
		Check( content.isArray() && content.size() >= 1, "propose_patch(unknown entity) result carries content" );
		JsonValue inner; std::string perr;
		Check( JsonParse( content.at( 0 ).get( "text" ).asString(), inner, perr ),
		       "propose_patch(unknown entity) content text parses back to the inner AgentPatchResult JSON" );
		Check( inner.get( "applied" ).asBool( true ) == false,
		       "the inner AgentPatchResult reports applied == false for the unknown entity" );
		Check( inner.get( "status" ).asString() == "rejected",
		       "the inner AgentPatchResult reports status == \"rejected\"" );
	}

	//----------------------------------------------------------------------
	// tools/call TOOL-EXECUTION error: the wrapped verb itself returns a
	// genuine JSON-RPC error (validate with a NON-STRING 'text' -> the wrapped
	// dispatcher's own -32602) -> MCP isError:true, still a JSON-RPC SUCCESS
	// envelope at the tools/call layer (NOT a protocol error at THIS
	// layer -- the protocol-error cases are unknown tool name / malformed
	// tools/call shape, tested separately below). RED-PROVE: verify the
	// isError split is a real branch, not always-true or always-false, by
	// cross-checking against the propose_patch(unknown entity) case just
	// above (isError:false) and the unknown-tool-name case below (a REAL
	// JSON-RPC error, not isError:true) -- the three together prove the
	// split is keyed on the right condition (inner JSON-RPC error vs.
	// inner JSON-RPC success vs. this adapter's own protocol-layer error).
	//----------------------------------------------------------------------
	// (Pre-FIX-4 this used validate with NO arguments; that form is now the
	// legal current-scene check, so the exemplar is a non-string 'text',
	// which the verb still refuses with its own -32602.)
	std::printf( "[tools/call] tool-execution error (validate with a non-string 'text') -> isError:true\n" );
	{
		JsonValue badArgs = JsonValue::MakeObject();
		badArgs.set( "text", JsonValue::MakeNumber( 42.0 ) );
		const std::string resp = mcp.HandleLine( ReqToolCall( 24, "validate", badArgs ) );
		JsonValue env = ParseResponse( resp, 24 );
		Check( !env.has( "error" ),
		       "tools/call(validate, non-string text) is a JSON-RPC SUCCESS envelope (tool errors are not protocol errors)" );
		Check( env.has( "result" ), "tools/call(validate, non-string text) has a result field" );
		const JsonValue& result = env.get( "result" );
		Check( result.get( "isError" ).asBool( false ) == true,
		       "tools/call(validate, non-string text) isError == true (the wrapped verb's own -32602 becomes a tool-execution error)" );
		const JsonValue& content = result.get( "content" );
		Check( content.isArray() && content.size() >= 1, "tool-execution error result carries content" );
		const std::string text = content.at( 0 ).get( "text" ).asString();
		Check( text.find( "-32602" ) != std::string::npos || text.find( "text" ) != std::string::npos,
		       "tool-execution error content explains the failure (mentions the code or the missing field)" );
	}

	//----------------------------------------------------------------------
	// tools/call protocol error: unknown tool name -> a REAL JSON-RPC error
	// (method not found), NOT a success envelope with isError:true.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] protocol error: unknown tool name -> JSON-RPC error\n" );
	{
		const std::string resp = mcp.HandleLine( ReqToolCall( 26, "this_tool_does_not_exist", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 26 );
		Check( env.has( "error" ), "tools/call(unknown tool name) IS a JSON-RPC error envelope (protocol error, not tool error)" );
		Check( !env.has( "result" ), "tools/call(unknown tool name) has NO result field" );
		Check( env.get( "error" ).get( "code" ).asNumber() == -32601.0,
		       "tools/call(unknown tool name) -> error.code == -32601 (method not found)" );
	}

	//----------------------------------------------------------------------
	// STRUCTURAL INVARIANT: ADVERTISED IMPLIES ROUTABLE.
	//
	// Every name tools/list hands a client must be a name tools/call will
	// route.  The adapter keeps two independent lists -- BuildToolsList's
	// MakeTool calls and IsKnownToolName's kNames array -- and nothing but
	// this check couples them, so a verb can land advertised-but-unroutable
	// and no name-by-name test notices.  That is exactly what happened to
	// build_element and place_element, the two CLEAN-ROOM construction
	// verbs at the core of the staged build protocol: advertised from the
	// day they landed, absent from kNames, so every MCP client that listed
	// the tools and then called one got -32601 Unknown tool (found and
	// fixed 2026-08-19).  This loop is the structural guarantee that
	// replaces spotting it by eye -- it would have failed the day the
	// omission was introduced, and it fails for the NEXT such verb too.
	//
	// Driven against a NULL-session adapter at Read autonomy on purpose:
	// a mutating verb is refused by AgentRpc's autonomy gate and a
	// head-backed verb by its no-head guard, both BEFORE any execution, so
	// this sweep cannot render, hit a provider, or touch a document.  The
	// only thing under test is the name lookup: -32601 means the adapter
	// disowns a tool it just advertised, and EVERY other outcome (a
	// success, an isError:true tool error, an invalid-params error) proves
	// the name was recognized and dispatched.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] STRUCTURAL: every advertised tool is routable (no -32601)\n" );
	{
		std::unique_ptr<AgentSession> nullSession;
		AgentMcpAdapter probe( std::move( nullSession ), AgentAutonomy::Read, RISE::Agent::McpSessionClass::InProcess );

		JsonValue listEnv; std::string listErr;
		Check( JsonParse( probe.HandleLine( Req( 900, "tools/list", JsonValue::MakeObject() ) ),
		                  listEnv, listErr ),
		       "structural sweep: tools/list response parses" );
		const JsonValue advertised = listEnv.get( "result" ).get( "tools" );
		Check( advertised.isArray() && advertised.size() > 0,
		       "structural sweep: tools/list advertised a non-empty tool array (the sweep is not vacuous)" );

		std::size_t unroutable = 0;
		for( std::size_t i = 0; i < advertised.size(); ++i ) {
			const std::string name = advertised.at( i ).get( "name" ).asString();

			JsonValue env; std::string err;
			if( !JsonParse( probe.HandleLine(
			        ReqToolCall( 901.0 + static_cast<double>( i ), name, JsonValue::MakeObject() ) ),
			    env, err ) ) {
				++unroutable;
				Check( false, "advertised tool '" + name + "' returned an unparseable response" );
				continue;
			}

			// -32601 from tools/call can only come from IsKnownToolName
			// rejecting the name -- the method itself ("tools/call") was
			// recognized to get this far.
			const bool disowned = env.has( "error" ) &&
			                      env.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
			if( disowned ) ++unroutable;
			Check( !disowned,
			       "advertised tool '" + name + "' is ROUTABLE by tools/call (not -32601 Unknown tool)" );
		}
		Check( unroutable == 0,
		       "structural sweep: EVERY advertised tool is routable" );
	}

	//----------------------------------------------------------------------
	// The two CLEAN-ROOM construction verbs by name, so the regression that
	// motivated the sweep above is also pinned explicitly: a reader
	// grepping for build_element finds a test, not just a loop.  This one
	// runs against the LIVE session-backed adapter, which the sweep above
	// deliberately does not -- proving the names route on a real head too.
	// Safe and cheap regardless: both verbs validate their required params
	// (build_element needs element+height, place_element element+position)
	// and return -32602 BEFORE they reach AgentSession, so an empty
	// arguments object cannot start a provider request or touch a document.
	//----------------------------------------------------------------------
	std::printf( "[tools/call] build_element / place_element route (not -32601)\n" );
	{
		const char* const kCleanRoom[] = { "build_element", "place_element" };
		double id = 950;
		for( const char* verb : kCleanRoom ) {
			const std::string resp = mcp.HandleLine( ReqToolCall( id, verb, JsonValue::MakeObject() ) );
			JsonValue env = ParseResponse( resp, id );
			id += 1;
			const bool disowned = env.has( "error" ) &&
			                      env.get( "error" ).get( "code" ).asNumber( 0 ) == -32601.0;
			Check( !disowned,
			       std::string( "tools/call('" ) + verb + "') is NOT -32601 (the name is known to the adapter)" );
		}
	}
	{
		// Missing 'name' entirely -> -32602 Invalid params (still a
		// protocol-layer failure, before we even get to a tool lookup).
		JsonValue params = JsonValue::MakeObject();
		params.set( "arguments", JsonValue::MakeObject() );
		const std::string resp = mcp.HandleLine( Req( 27, "tools/call", params ) );
		JsonValue env = ParseResponse( resp, 27 );
		Check( env.get( "error" ).get( "code" ).asNumber() == -32602.0,
		       "tools/call with no 'name' -> error.code == -32602" );
	}

	//----------------------------------------------------------------------
	// Malformed line -> -32700.
	//----------------------------------------------------------------------
	std::printf( "[errors] malformed line -> -32700\n" );
	{
		const std::string resp = mcp.HandleLine( "{ not valid json at all " );
		JsonValue env; std::string err;
		Check( JsonParse( resp, env, err ), "the -32700 response is itself valid JSON" );
		Check( env.get( "error" ).get( "code" ).asNumber() == -32700.0,
		       "malformed line -> error.code == -32700" );
		Check( env.get( "id" ).isNull(), "malformed line -> id is null (un-attributable)" );
	}

	//----------------------------------------------------------------------
	// Batch (array) envelope -> a clean rejection, not a crash.  MCP
	// 2025-03-26 dropped JSON-RPC batching.
	//----------------------------------------------------------------------
	std::printf( "[errors] batch (array) envelope -> clean rejection\n" );
	{
		const std::string batchLine =
			"[" + ReqToolCall( 30, "read_document", JsonValue::MakeObject() ) + "," +
			      ReqToolCall( 31, "read_document", JsonValue::MakeObject() ) + "]";
		const std::string resp = mcp.HandleLine( batchLine );
		JsonValue env; std::string err;
		Check( JsonParse( resp, env, err ), "the batch-rejection response is itself valid JSON" );
		Check( env.has( "error" ), "a batch (array) envelope is rejected with an error, not silently processed" );
		Check( env.get( "id" ).isNull(), "batch envelope rejection -> id is null (no single id is determinable from an array)" );
		// RED-PROVE the adapter is still alive and correctly serving
		// requests after the batch rejection (no corrupted state). Use a
		// real MCP method (tools/call) -- "read_document" alone is an
		// AgentRpc-internal verb name, not a top-level MCP method.
		const std::string resp2 = mcp.HandleLine( ReqToolCall( 32, "read_document", JsonValue::MakeObject() ) );
		JsonValue env2 = ParseResponse( resp2, 32 );
		Check( !env2.has( "error" ), "the adapter still serves a normal request cleanly after a batch rejection" );
	}

	//----------------------------------------------------------------------
	// Unknown top-level METHOD (not tools/call, not initialize, not a
	// recognized MCP method) -> -32601, mirroring the underlying dispatcher.
	//----------------------------------------------------------------------
	std::printf( "[errors] unknown top-level method -> -32601\n" );
	{
		const std::string resp = mcp.HandleLine( Req( 33, "no_such_mcp_method", JsonValue::MakeObject() ) );
		JsonValue env = ParseResponse( resp, 33 );
		Check( env.get( "error" ).get( "code" ).asNumber() == -32601.0,
		       "unknown top-level method -> error.code == -32601" );
	}


	//----------------------------------------------------------------------
	// S1 (doc 92): protocol negotiation, batching under 2025-03-26,
	// `instructions`, and tool annotations.
	//----------------------------------------------------------------------
	std::printf( "[S1] protocol version echo table\n" );
	{
		struct Row { const char* ask; const char* answer; };
		static const Row kRows[] = {
			{ "2025-06-18", "2025-06-18" }, { "2025-03-26", "2025-03-26" },
			{ "2025-11-25", "2025-06-18" }, { "2024-11-05", "2024-11-05" },
			{ "1999-01-01", "2025-06-18" }
		};
		int id = 6000;
		for( const Row& r : kRows ) {
			JsonValue params = JsonValue::MakeObject();
			params.set( "protocolVersion", JsonValue::MakeString( r.ask ) );
			++id;
			JsonValue env = ParseResponse( mcp.HandleLine( Req( id, "initialize", params ) ), id );
			Check( env.get( "result" ).get( "protocolVersion" ).asString() == r.answer,
			       std::string( "S1 initialize(" ) + r.ask + ") answers " + r.answer );
		}
		// No protocolVersion at all -> latest.
		++id;
		JsonValue env = ParseResponse( mcp.HandleLine( Req( id, "initialize", JsonValue::MakeObject() ) ), id );
		Check( env.get( "result" ).get( "protocolVersion" ).asString() == "2025-06-18",
		       "S1 initialize without protocolVersion answers 2025-06-18" );
	}

	std::printf( "[S1] batch arrays are rejected under every protocol version\n" );
	{
		AgentMcpAdapter b( AgentSession::LoadFromFile( scenePath ), RISE::Agent::AgentAutonomy::Commit, RISE::Agent::McpSessionClass::InProcess );
		const std::string batch =
			"[" + ReqToolCall( 7001, "read_document", JsonValue::MakeObject() ) + "," +
			      Req( 7002, "ping", JsonValue::MakeObject() ) + "]";
		const char* const versions[] = { "", "2025-03-26", "2025-06-18", "2024-11-05" };
		int id = 7000;
		for( const char* v : versions ) {
			if( v[0] ) {
				JsonValue p = JsonValue::MakeObject();
				p.set( "protocolVersion", JsonValue::MakeString( v ) );
				b.HandleLine( Req( ++id, "initialize", p ) );
			}
			JsonValue env; std::string err;
			Check( JsonParse( b.HandleLine( batch ), env, err ) && env.isObject() &&
			       env.get( "error" ).get( "code" ).asNumber() == -32600.0,
			       std::string( "S1 a batch is rejected with -32600 (negotiated '" ) + v + "')" );
		}
		Check( !ParseResponse( b.HandleLine( Req( 7050, "ping", JsonValue::MakeObject() ) ), 7050 ).has( "error" ),
		       "S1 the adapter still serves normally after batch rejections" );
	}

	std::printf( "[S1] instructions: present, <= 1200 bytes, per class\n" );
	{
		const McpSessionClass classes[] = { McpSessionClass::InProcess, McpSessionClass::Headless,
		                                    McpSessionClass::GuiReview, McpSessionClass::GuiFull };
		std::string seen[4];
		int k = 0;
		for( McpSessionClass c : classes ) {
			AgentMcpAdapter a( std::unique_ptr<AgentSession>(), AgentAutonomy::Commit, c );
			JsonValue env = ParseResponse( a.HandleLine( Req( 7100 + k, "initialize", JsonValue::MakeObject() ) ), 7100 + k );
			const std::string ins = env.get( "result" ).get( "instructions" ).asString();
			Check( !ins.empty() && ins.size() <= 1200, "S1 instructions non-empty and <= 1200 bytes (class " + std::to_string( k ) + ")" );
			Check( ins == AgentMcpAdapter::InstructionsFor( c ), "S1 instructions match InstructionsFor (class " + std::to_string( k ) + ")" );
			Check( ins.find( "read_skill" ) != std::string::npos && ins.find( "baseHeadVersion" ) != std::string::npos,
			       "S1 instructions name the edit loop and read_skill (class " + std::to_string( k ) + ")" );
			seen[k++] = ins;
		}
		Check( seen[1] != seen[2] && seen[2] != seen[3] && seen[1] != seen[3],
		       "S1 Headless, GuiReview and GuiFull instructions differ (posture text)" );
		// The default-constructed adapter is InProcess.
		JsonValue env = ParseResponse( mcp.HandleLine( Req( 7200, "initialize", JsonValue::MakeObject() ) ), 7200 );
		Check( env.get( "result" ).get( "instructions" ).asString() == AgentMcpAdapter::InstructionsFor( McpSessionClass::InProcess ),
		       "S1 the default adapter class is InProcess" );
	}

	std::printf( "[S1] annotations on every tool; readOnlyHint == read-safe predicate\n" );
	{
		JsonValue env = ParseResponse( mcp.HandleLine( Req( 7300, "tools/list", JsonValue::MakeObject() ) ), 7300 );
		const JsonValue& tools = env.get( "result" ).get( "tools" );
		Check( tools.size() == 58, "S1 annotations loop covers all 58 tools" );
		for( std::size_t i = 0; i < tools.size(); ++i ) {
			const std::string name = tools.at( i ).get( "name" ).asString();
			const JsonValue& ann = tools.at( i ).get( "annotations" );
			Check( ann.isObject(), "S1 tool '" + name + "' carries annotations" );
			// (literal sets: kExpectReadOnly / kExpectDestructive, file scope above main)
			const bool changesState = ( kExpectReadOnly.count( name ) == 0 && AgentRpcVerbIsReadSafe( name ) );
			Check( ann.get( "readOnlyHint" ).asBool( false ) == ( kExpectReadOnly.count( name ) != 0 ),
			       "S1 tool '" + name + "' readOnlyHint matches the literal read-only list" );
			Check( ann.has( "openWorldHint" ) && !ann.get( "openWorldHint" ).asBool( true ),
			       "S1 tool '" + name + "' openWorldHint == false" );
			const bool destructive = ( kExpectDestructive.count( name ) != 0 );
			Check( ann.get( "destructiveHint" ).asBool( !destructive ) == destructive,
			       "S1 tool '" + name + "' destructiveHint is " + ( destructive ? "true" : "false" ) );
			if( AgentRpcVerbIsReadSafe( name ) && !changesState )
				Check( ann.get( "idempotentHint" ).asBool( false ), "S1 read verb '" + name + "' is idempotent" );
		}
		Check( !AgentRpcVerbIsReadSafe( "insert_chunk" ), "S1 sanity: insert_chunk is not read-safe" );
		// Session-state mutators are read-safe for AUTONOMY but not read-only HINTS.
		for( const char* v : { "set_render_anchor", "file_build_plan", "finish_element", "reopen_element", "imagine_scene", "render_cancel", "set_reference_image" } )
			Check( AgentRpcVerbIsReadSafe( v ), std::string( "S1 sanity: " ) + v + " is on the read-safe autonomy list" );
	}


	//----------------------------------------------------------------------
	// S2 (doc 92): a session PINNED to Refining authors an empty starter with
	// the build-plan gate ARMED (this binary opts out globally; re-arm here).
	//----------------------------------------------------------------------
	std::printf( "[S2] pinned-Refining session inserts into empty_starter without file_build_plan\n" );
	{
		std::ifstream in( "scenes/Templates/empty_starter.RISEscene", std::ios::binary );
		std::string starter( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
		Check( !starter.empty(), "S2 read scenes/Templates/empty_starter.RISEscene (run from the repo root)" );
		const std::string startPath = WriteTemp( "rise_mcp_adapter_s2_starter.RISEscene", starter );

		AgentSession::SetBuildPlanGateDefaultEnabled( true );
		JsonValue args = JsonValue::MakeObject();
		args.set( "chunkText", JsonValue::MakeString( "sphere_geometry\n{\n\tname s2_sph\n\tradius 0.5\n}\n" ) );

		// Control: the classified (unpinned) session is BUILDING and refuses.
		{
			std::unique_ptr<AgentSession> u = AgentSession::LoadFromFile( startPath );
			Check( u && u->SessionMode() == AgentSession::AgentSessionMode::Building,
			       "S2 control: an unpinned session over the starter is BUILDING" );
			// (InProcess: an external class never refuses for the sake of a plan, pinned or not --
			// doc 93 P4, AgentStagedBuildTest section 2.)
			AgentMcpAdapter a( std::move( u ), AgentAutonomy::Commit, McpSessionClass::InProcess );
			JsonValue env = ParseResponse( a.HandleLine( ReqToolCall( 8001, "insert_chunk", args ) ), 8001 );
			const std::string text = env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString();
			Check( text.find( "\"applied\":false" ) != std::string::npos && text.find( "file_build_plan" ) != std::string::npos,
			       "S2 control: the unpinned insert_chunk is refused naming file_build_plan" );
		}
		// The pin: REFINING, the insert lands.
		{
			std::unique_ptr<AgentSession> p = AgentSession::LoadFromFile(
				startPath, AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining );
			Check( p && p->SessionMode() == AgentSession::AgentSessionMode::Refining && p->StartedEmpty(),
			       "S2 the pinned session is REFINING and still reports StartedEmpty()" );
			AgentMcpAdapter a( std::move( p ), AgentAutonomy::Commit, McpSessionClass::Headless );
			JsonValue env = ParseResponse( a.HandleLine( ReqToolCall( 8002, "insert_chunk", args ) ), 8002 );
			const JsonValue& result = env.get( "result" );
			const std::string text = result.get( "content" ).at( 0 ).get( "text" ).asString();
			Check( !env.has( "error" ) && !result.get( "isError" ).asBool( true ) &&
			       text.find( "\"applied\":true" ) != std::string::npos,
			       "S2 the pinned session's insert_chunk{sphere_geometry} applies (" + text.substr( 0, 120 ) + ")" );
		}
		AgentSession::SetBuildPlanGateDefaultEnabled( false );
		std::remove( startPath.c_str() );
	}

	//----------------------------------------------------------------------
	// S3 (doc 92): tools/list diet.  Advertised <=> routable per session
	// class, a byte budget per class, and per-description caps.  InProcess
	// stays the long, unfiltered 54-tool list.
	//----------------------------------------------------------------------
	std::printf( "[Q2 review P1-2] JsonValue::set replaces: no key twice on the wire\n" );
	{
		JsonValue o = JsonValue::MakeObject();
		o.set( "ok", JsonValue::MakeBool( true ) );
		o.set( "status", JsonValue::MakeString( "opening" ) );
		o.set( "ok", JsonValue::MakeBool( false ) );
		o.set( "status", JsonValue::MakeString( "opened" ) );
		Check( JsonSerialize( o ) == "{\"ok\":false,\"status\":\"opened\"}",
		       "P1-2 a second set replaces in place (" + JsonSerialize( o ) + ")" );
		JsonValue parsed; std::string e;
		// A PARSED repeated key is kept as written, so a validator that must refuse it (HyLIoSResolvedExperiment)
		// still sees it; lookups and `set` act on the last occurrence.
		Check( JsonParse( "{\"a\":1,\"b\":2,\"a\":3}", parsed, e ) && parsed.members().size() == 3 &&
		       parsed.get( "a" ).asNumber() == 3.0,
		       "P1-2 a parsed repeated key is kept as written, and lookups take the last (" + JsonSerialize( parsed ) + ")" );
		parsed.set( "a", JsonValue::MakeNumber( 4 ) );
		Check( parsed.get( "a" ).asNumber() == 4.0 && JsonSerialize( parsed ) == "{\"a\":1,\"b\":2,\"a\":4}",
		       "P1-2 set on a parsed repeated key replaces the occurrence lookups return (" + JsonSerialize( parsed ) + ")" );
		JsonValue bigParsed;
		std::string bigText = "{";
		for( int i = 0; i < 40; ++i ) bigText += "\"k" + std::to_string( i ) + "\":" + std::to_string( i ) + ",";
		bigText += "\"k3\":333}";
		Check( JsonParse( bigText, bigParsed, e ) && bigParsed.members().size() == 41 && bigParsed.get( "k3" ).asNumber() == 333.0 &&
		       bigParsed.get( "k39" ).asNumber() == 39.0,
		       "P1-2 a large parsed object with a repeated key: kept as written, last wins" );
		bigParsed.set( "k3", JsonValue::MakeNumber( 7 ) );
		bigParsed.set( "fresh", JsonValue::MakeBool( true ) );
		Check( bigParsed.get( "k3" ).asNumber() == 7.0 && bigParsed.members().size() == 42 && bigParsed.get( "fresh" ).asBool( false ),
		       "P1-2 ... and set on it replaces the last occurrence and appends a new key once" );
		// Large objects (indexed): replace, copy-on-write, and no quadratic build.
		JsonValue big = JsonValue::MakeObject();
		const int n = 200000;
		const auto t0 = std::chrono::steady_clock::now();
		for( int i = 0; i < n; ++i ) big.set( "k" + std::to_string( i ), JsonValue::MakeNumber( i ) );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		std::printf( "    %d keys set one by one: %.1f ms\n", n, ms );
		Check( ms < 3000.0, "P1-2 building a 200,000-key object key by key stays linear (" + std::to_string( (int)ms ) + " ms)" );
		JsonValue copy = big;
		big.set( "k7", JsonValue::MakeString( "seven" ) );
		big.set( "extra", JsonValue::MakeBool( true ) );
		Check( big.members().size() == (std::size_t)n + 1 && big.get( "k7" ).asString() == "seven" &&
		       big.members()[7].first == "k7" && big.get( "k199999" ).asNumber() == 199999.0,
		       "P1-2 an indexed object replaces in place and appends a new key once" );
		Check( copy.members().size() == (std::size_t)n && copy.get( "k7" ).asNumber() == 7.0 && !copy.has( "extra" ),
		       "P1-2 a copy is untouched by the original's later sets (copy-on-write index)" );
		copy.set( "k8", JsonValue::MakeString( "eight" ) );
		Check( copy.get( "k8" ).asString() == "eight" && big.get( "k8" ).asNumber() == 8.0, "P1-2 ... and the other way round" );
	}

	std::printf( "[Q5] doc 94: view and select are GuiFull's; strict per-action arguments\n" );
	{
		struct Row { McpSessionClass cls; AgentAutonomy aut; bool listed; const char* label; };
		const Row rows[] = {
			{ McpSessionClass::GuiFull,   AgentAutonomy::Commit,  true,  "GuiFull/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Commit,  false, "Headless/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Read,    false, "Headless/Read" },
			{ McpSessionClass::Headless,  AgentAutonomy::Propose, false, "Headless/Propose" },
			{ McpSessionClass::GuiReview, AgentAutonomy::Propose, false, "GuiReview/Propose" },
			{ McpSessionClass::InProcess, AgentAutonomy::Commit,  false, "InProcess" } };
		for( const Row& w : rows ) {
			AgentMcpAdapter a( nullptr, w.aut, w.cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9070, "tools/list", JsonValue::MakeObject() ) ), 9070 );
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			bool view = false, select = false;
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				const std::string n = tools.at( i ).get( "name" ).asString();
				if( n != "view" && n != "select" ) continue;
				if( n == "view" ) view = true;
				else select = true;
				std::printf( "    %s %-8s %zu bytes\n", w.label, n.c_str(), JsonSerialize( tools.at( i ) ).size() );
				Check( !tools.at( i ).get( "annotations" ).get( "readOnlyHint" ).asBool( true ) &&
				       !tools.at( i ).get( "annotations" ).get( "destructiveHint" ).asBool( true ),
				       std::string( "Q5 " ) + w.label + " " + n + " is neither read-only nor destructive (the user's own views are never removed)" );
				if( n == "view" ) {
					const JsonValue& p = tools.at( i ).get( "inputSchema" ).get( "properties" );
					Check( p.has( "action" ) && p.get( "action" ).get( "enum" ).size() == 11 && p.has( "camera" ) && p.has( "pane" ) &&
					       p.get( "camera" ).get( "properties" ).has( "fov" ) && p.get( "axis" ).get( "enum" ).size() == 6,
					       "Q5 view's schema: action (11), pane, camera {location, lookat, up, fov}, axis (6)" );
					Check( p.get( "camera" ).get( "description" ).asString().find( "render{camera}" ) != std::string::npos,
					       "Q5 view.camera says it takes render{camera}'s form (not the render-only wildcard text)" );
				}
			}
			Check( view == w.listed && select == w.listed, std::string( "Q5 " ) + w.label + ( w.listed ? " lists view and select" : " hides view and select" ) );
		}
		// Strict arguments at the adapter: an undeclared key is -32602 before the dispatcher runs.
		AgentMcpAdapter g( nullptr, AgentAutonomy::Commit, McpSessionClass::GuiFull );
		JsonValue args = JsonValue::MakeObject();
		args.set( "action", JsonValue::MakeString( "home" ) );
		args.set( "zoom", JsonValue::MakeNumber( 2 ) );
		JsonValue r = ParseResponse( g.HandleLine( ReqToolCall( 9071, "view", args ) ), 9071 );
		Check( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32602 &&
		       r.get( "error" ).get( "message" ).asString().find( "zoom" ) != std::string::npos, "Q5 view{zoom} is -32602 (strict arguments)" );
		JsonValue nested = JsonValue::MakeObject();
		nested.set( "action", JsonValue::MakeString( "free_fly" ) );
		JsonValue cam = JsonValue::MakeObject();
		cam.set( "fovv", JsonValue::MakeNumber( 30 ) );
		nested.set( "camera", cam );
		JsonValue rn = ParseResponse( g.HandleLine( ReqToolCall( 9072, "view", nested ) ), 9072 );
		Check( rn.has( "error" ) && rn.get( "error" ).get( "message" ).asString().find( "camera.fovv" ) != std::string::npos,
		       "Q5 view{camera:{fovv}} names the nested path" );
	}

	std::printf( "[Q7] doc 94: graph is GuiFull's; strict per-action arguments\n" );
	{
		struct Row { McpSessionClass cls; AgentAutonomy aut; bool listed; const char* label; };
		const Row rows[] = {
			{ McpSessionClass::GuiFull,   AgentAutonomy::Commit,  true,  "GuiFull/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Commit,  false, "Headless/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Read,    false, "Headless/Read" },
			{ McpSessionClass::Headless,  AgentAutonomy::Propose, false, "Headless/Propose" },
			{ McpSessionClass::GuiReview, AgentAutonomy::Propose, false, "GuiReview/Propose" },
			{ McpSessionClass::InProcess, AgentAutonomy::Commit,  false, "InProcess" } };
		for( const Row& w : rows ) {
			AgentMcpAdapter a( nullptr, w.aut, w.cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9080, "tools/list", JsonValue::MakeObject() ) ), 9080 );
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			bool graph = false;
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				if( tools.at( i ).get( "name" ).asString() != "graph" ) continue;
				graph = true;
				std::printf( "    %s graph %zu bytes\n", w.label, JsonSerialize( tools.at( i ) ).size() );
				const JsonValue& p = tools.at( i ).get( "inputSchema" ).get( "properties" );
				Check( !tools.at( i ).get( "annotations" ).get( "readOnlyHint" ).asBool( true ) &&
				       tools.at( i ).get( "annotations" ).get( "destructiveHint" ).asBool( false ),
				       std::string( "Q7 " ) + w.label + " graph is destructive (delete) and not read-only" );
				Check( p.get( "action" ).get( "enum" ).size() == 4 && p.has( "target" ) && p.has( "slot" ) && p.has( "source" ) &&
				       p.has( "cascade" ) && p.has( "baseHeadVersion" ) && p.get( "category" ).get( "enum" ).size() == 8,
				       "Q7 graph's schema: action (4), target, slot, source, category (8), cascade, baseHeadVersion" );
			}
			Check( graph == w.listed, std::string( "Q7 " ) + w.label + ( w.listed ? " lists graph" : " hides graph" ) );
			if( !w.listed ) {
				JsonValue args = JsonValue::MakeObject();
				args.set( "action", JsonValue::MakeString( "check" ) );
				JsonValue c = ParseResponse( a.HandleLine( ReqToolCall( 9081, "graph", args ) ), 9081 );
				Check( c.has( "error" ) && c.get( "error" ).get( "code" ).asNumber() == -32601,
				       std::string( "Q7 " ) + w.label + ": a call to the hidden graph is -32601 (advertised <=> routable)" );
			}
		}
		// Strict arguments at the adapter: an undeclared key is -32602 before the dispatcher runs.
		AgentMcpAdapter g( nullptr, AgentAutonomy::Commit, McpSessionClass::GuiFull );
		JsonValue args = JsonValue::MakeObject();
		args.set( "action", JsonValue::MakeString( "delete" ) );
		args.set( "target", JsonValue::MakeString( "a" ) );
		args.set( "force", JsonValue::MakeBool( true ) );
		JsonValue r = ParseResponse( g.HandleLine( ReqToolCall( 9082, "graph", args ) ), 9082 );
		Check( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32602 &&
		       r.get( "error" ).get( "message" ).asString().find( "force" ) != std::string::npos, "Q7 graph{force} is -32602 (strict arguments)" );
	}

	std::printf( "[Q2] doc 94: the window's scene verbs are GuiFull's; new_scene has no discardUnsaved there\n" );
	{
		struct Row { McpSessionClass cls; AgentAutonomy aut; bool openClose; bool newScene; bool discard; const char* label; };
		const Row rows[] = {
			{ McpSessionClass::GuiFull,   AgentAutonomy::Commit,  true,  true,  false, "GuiFull/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Commit,  false, true,  true,  "Headless/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Read,    false, true,  true,  "Headless/Read" },
			{ McpSessionClass::Headless,  AgentAutonomy::Propose, false, false, false, "Headless/Propose" },
			{ McpSessionClass::GuiReview, AgentAutonomy::Propose, false, false, false, "GuiReview/Propose" },
			{ McpSessionClass::InProcess, AgentAutonomy::Commit,  false, false, false, "InProcess" } };
		for( const Row& w : rows ) {
			AgentMcpAdapter a( nullptr, w.aut, w.cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9050, "tools/list", JsonValue::MakeObject() ) ), 9050 );
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			bool open = false, close = false, nw = false, discard = false;
			int withRoot = 0;   // doc 94 root approval: `root` on open_scene / new_scene, GuiFull only
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				const std::string n = tools.at( i ).get( "name" ).asString();
				open = open || n == "open_scene";
				close = close || n == "close_scene";
				if( n == "new_scene" ) { nw = true; discard = tools.at( i ).get( "inputSchema" ).get( "properties" ).has( "discardUnsaved" ); }
				if( ( n == "new_scene" || n == "open_scene" ) && tools.at( i ).get( "inputSchema" ).get( "properties" ).has( "root" ) ) ++withRoot;
				if( ( n == "open_scene" || n == "close_scene" || n == "new_scene" ) && w.cls == McpSessionClass::GuiFull )
					std::printf( "    GuiFull %-12s %zu bytes\n", n.c_str(), JsonSerialize( tools.at( i ) ).size() );
				if( n == "open_scene" || n == "close_scene" )
					Check( !tools.at( i ).get( "annotations" ).get( "readOnlyHint" ).asBool( true ) &&
					       tools.at( i ).get( "annotations" ).get( "destructiveHint" ).asBool( false ) == ( n == "close_scene" ),
					       std::string( "Q2 " ) + w.label + " " + n + " is not read-only; only close_scene is destructive (it ends what the window shows)" );
			}
			Check( open == w.openClose && close == w.openClose, std::string( "Q2 " ) + w.label +
			       ( w.openClose ? " lists open_scene and close_scene" : " hides open_scene and close_scene" ) );
			Check( nw == w.newScene && discard == w.discard, std::string( "Q2 " ) + w.label + " new_scene " +
			       ( !w.newScene ? "hidden" : w.discard ? "listed with discardUnsaved" : "listed WITHOUT discardUnsaved" ) );
			Check( withRoot == ( w.cls == McpSessionClass::GuiFull ? 2 : 0 ), std::string( "RA " ) + w.label +
			       ( w.cls == McpSessionClass::GuiFull ? " open_scene and new_scene take `root`" : " lists no `root` (only a window asks its user for a folder)" ) );
		}
		{
			AgentMcpAdapter h( nullptr, AgentAutonomy::Commit, McpSessionClass::Headless );
			JsonValue hargs = JsonValue::MakeObject();
			hargs.set( "path", JsonValue::MakeString( "n.RISEscene" ) );
			hargs.set( "root", JsonValue::MakeString( "/" ) );
			JsonValue hr = ParseResponse( h.HandleLine( ReqToolCall( 9059, "new_scene", hargs ) ), 9059 );
			Check( hr.has( "error" ) && hr.get( "error" ).get( "code" ).asNumber() == -32602 &&
			       hr.get( "error" ).get( "message" ).asString().find( "root" ) != std::string::npos,
			       "RA Headless new_scene{root} is -32602 (a headless root is fixed; strict arguments)" );
		}
		AgentMcpAdapter g( nullptr, AgentAutonomy::Commit, McpSessionClass::GuiFull );
		JsonValue args = JsonValue::MakeObject();
		args.set( "path", JsonValue::MakeString( "n.RISEscene" ) );
		args.set( "discardUnsaved", JsonValue::MakeBool( true ) );
		JsonValue r = ParseResponse( g.HandleLine( ReqToolCall( 9060, "new_scene", args ) ), 9060 );
		Check( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32602 &&
		       r.get( "error" ).get( "message" ).asString().find( "discardUnsaved" ) != std::string::npos,
		       "Q2 GuiFull new_scene{discardUnsaved} is -32602 (strict arguments: the window never discards)" );
		JsonValue noPath = ParseResponse( g.HandleLine( ReqToolCall( 9061, "open_scene", JsonValue::MakeObject() ) ), 9061 );
		Check( noPath.has( "error" ) || noPath.get( "result" ).get( "isError" ).asBool( false ), "Q2 open_scene without a path is refused" );
	}

	std::printf( "[Q6] doc 94: frames/region on render_job_start, resume on sim_bake, reset/record on sim_live_start\n" );
	{
		struct Row { McpSessionClass cls; AgentAutonomy aut; bool jobs; bool bake; bool live; const char* label; };
		const Row rows[] = {
			{ McpSessionClass::GuiFull,   AgentAutonomy::Commit,  true,  true,  true,  "GuiFull/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Commit,  true,  true,  false, "Headless/Commit" },
			{ McpSessionClass::Headless,  AgentAutonomy::Read,    true,  true,  false, "Headless/Read" },
			{ McpSessionClass::InProcess, AgentAutonomy::Commit,  false, false, false, "InProcess" } };
		for( const Row& w : rows ) {
			AgentMcpAdapter a( nullptr, w.aut, w.cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9070, "tools/list", JsonValue::MakeObject() ) ), 9070 );
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			JsonValue job, bake, live;
			std::size_t q6Bytes = 0;
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				const std::string n = tools.at( i ).get( "name" ).asString();
				const JsonValue& p = tools.at( i ).get( "inputSchema" ).get( "properties" );
				if( n == "render_job_start" ) job = p;
				if( n == "sim_bake" ) bake = p;
				if( n == "sim_live_start" ) live = p;
				if( n == "render_job_start" || n == "sim_bake" || n == "sim_live_start" ) q6Bytes += JsonSerialize( tools.at( i ) ).size();
			}
			std::printf( "    %-16s render_job_start + sim_bake + sim_live_start: %zu bytes\n", w.label, q6Bytes );
			Check( job.has( "frames" ) == w.jobs && job.has( "region" ) == w.jobs, std::string( "Q6 " ) + w.label +
			       ( w.jobs ? " lists render_job_start.frames and .region" : " has no frames/region (the in-app schema)" ) );
			if( w.jobs )
				Check( job.get( "frames" ).get( "properties" ).get( "step" ).get( "type" ).asString() == "integer" &&
				       job.get( "region" ).get( "properties" ).members().size() == 4, std::string( "Q6 " ) + w.label + " frames/region members are integers" );
			Check( bake.has( "resume" ) == w.bake, std::string( "Q6 " ) + w.label + ( w.bake ? " lists sim_bake.resume" : " has no sim_bake.resume" ) );
			Check( live.has( "reset" ) == w.live && live.has( "record" ) == w.live, std::string( "Q6 " ) + w.label +
			       ( w.live ? " lists sim_live_start.reset and .record" : " has no sim_live_start.reset/.record (live Reset and Record need the window)" ) );
		}
		// Strict arguments: headless has no live Reset or Record, and a frames member it does not declare is refused.
		AgentMcpAdapter h( nullptr, AgentAutonomy::Commit, McpSessionClass::Headless );
		for( const char* k : { "reset", "record" } ) {
			JsonValue args = JsonValue::MakeObject();
			args.set( "simulation", JsonValue::MakeString( "flag" ) );
			args.set( k, JsonValue::MakeBool( true ) );
			JsonValue r = ParseResponse( h.HandleLine( ReqToolCall( 9071, "sim_live_start", args ) ), 9071 );
			Check( r.get( "error" ).get( "code" ).asNumber() == -32602 && r.get( "error" ).get( "message" ).asString().find( k ) != std::string::npos,
			       std::string( "Q6 Headless sim_live_start{" ) + k + "} is -32602" );
		}
		JsonValue frames = JsonValue::MakeObject();
		frames.set( "first", JsonValue::MakeNumber( 0 ) );
		JsonValue args = JsonValue::MakeObject();
		args.set( "frames", frames );
		JsonValue r = ParseResponse( h.HandleLine( ReqToolCall( 9072, "render_job_start", args ) ), 9072 );
		Check( r.get( "error" ).get( "code" ).asNumber() == -32602 && r.get( "error" ).get( "message" ).asString().find( "first" ) != std::string::npos,
		       "Q6 render_job_start{frames:{first}} is -32602 (nested strict arguments)" );
	}

	std::printf( "[S3] tools/list diet: advertised <=> routable, byte budgets, caps\n" );
	{
		static const char* const kAllTools[] = {
			"read_document", "read_schema", "read_skill", "validate", "file_build_plan",
			"finish_element", "reopen_element", "build_element", "place_element", "imagine_scene",
			"set_render_anchor", "propose_patch", "propose_patches", "insert_chunk", "insert_chunks",
			"insert_material_scaffold", "insert_geometry_scaffold", "replace_geometry_scaffold",
			"remove_chunk", "remove_chunks", "collapse_to_instances", "vary_material", "fix_blend_scale",
			"add_wear", "add_wetness", "make_fabric", "add_fuzz", "revert_to_revision", "render",
			"render_status", "render_wait", "render_cancel", "sim_list", "sim_status", "sim_wait",
			"sim_bake", "sim_cancel", "sim_live_start", "sim_live_stop", "sim_seek", "sim_cache",
			"sim_param_get", "sim_param_set", "read_image", "read_viewport", "query_object_at",
			"scene_inventory", "light_scene", "populate_scene", "environment_scene", "frame_scene",
			"compare_to_reference", "list_proposals", "resolve_proposal",
			"save_scene", "new_scene",   // doc 92 S10: external classes only (InProcess hides them)
			"render_job_start", "render_job_status", "render_job_wait", "render_job_cancel",     // doc 92 S11
			"set_reference_image",   // doc 93 P3: Headless/GuiFull only
			"open_scene", "close_scene",   // doc 94 Q2: GuiFull only
			"app_state", "read_log", "undo", "redo",   // doc 94 Q1/Q3: Headless+GuiFull / GuiFull only
			"view", "select",   // doc 94 Q5: GuiFull only
			"timeline",   // doc 94 Q4: GuiFull only
			"graph" };    // doc 94 Q7: GuiFull only
		const std::size_t kAllCount = sizeof( kAllTools ) / sizeof( kAllTools[0] );
		Check( kAllCount == 71, "S3 literal tool roster has 71 names (54 + the two S10 lifecycle verbs + the four S11 render-job verbs + P3's set_reference_image + doc 94's ten)" );

		struct ClassCase { const char* label; McpSessionClass cls; AgentAutonomy aut; std::size_t tools; std::size_t maxBytes; };
		const ClassCase cases[] = {
			// Doc 92 S10: +save_scene/new_scene headless, +save_scene GuiFull; both hidden under Propose.
			// Doc 93 P5: +3 live-simulation verbs in GuiFull (headless had them: they answer supported:false).
			// S11: +4 render-job verbs in Headless (every posture) and GuiFull; GuiReview hides them.
			// Doc 93 P2: +5 clean-room verbs (completion handed off) in Headless/Commit, GuiFull and
			// Headless/Read (with the read note); no Propose posture has them.  Budget raised to 62,000
			// by doc 93 decision 6.
			// Doc 93 P3: +set_reference_image, compare_to_reference and imagine_scene in Headless
			// (every posture: all three are read-safe) and GuiFull; GuiReview unchanged.  The byte
			// gate of those rows is doc 93 decision 6's.
			// Doc 93 P1: +sim_bake in Headless (every posture) and GuiFull, +sim_cancel in GuiFull.
			// Doc 93 P4: +4 staged-build verbs (and render's `target`) in Headless/Commit, GuiFull and
			// Headless/Read; no Propose posture has them.  Their gate is 68,000 (decision 6).
			// Doc 94 Q1/Q3: +app_state and read_log in every Headless posture and GuiFull; +undo and redo in
			// GuiFull only (the shared history is the window's).  GuiReview unchanged.
			// Doc 94 Q2: +new_scene (no discardUnsaved), open_scene and close_scene in GuiFull only.  Doc 94 owner-goal
			// decision (surface rules): driving the app adds window-only verbs; GuiFull's gate is 80,000; the Headless
			// gates stay 68,000.
			// Doc 94 Q5: +view and select in GuiFull only (the window's main-thread view state).
			{ "Headless/Commit",  McpSessionClass::Headless,  AgentAutonomy::Commit,  58, 68000 },
			// Doc 94 Q4: +timeline in GuiFull only (the window's transport).
			// Doc 94 Q7: +graph in GuiFull only (the canvas's rewire, duplicate and delete need the window's controller).
			{ "GuiFull/Commit",   McpSessionClass::GuiFull,   AgentAutonomy::Commit,  66, 80000 },
			{ "Headless/Read",    McpSessionClass::Headless,  AgentAutonomy::Read,    58, 68000 },
			{ "Headless/Propose", McpSessionClass::Headless,  AgentAutonomy::Propose, 41, 62000 },
			{ "GuiReview/Propose",McpSessionClass::GuiReview, AgentAutonomy::Propose, 22, 30000 } };

		for( const ClassCase& c : cases ) {
			AgentMcpAdapter a( nullptr, c.aut, c.cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9100, "tools/list", JsonValue::MakeObject() ) ), 9100 );
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			std::set<std::string> listed;
			std::size_t bytes = 0;
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				listed.insert( tools.at( i ).get( "name" ).asString() );
				bytes += JsonSerialize( tools.at( i ) ).size();
			}
			std::printf( "    %-18s %2zu tools %6zu bytes (budget %zu)\n", c.label, tools.size(), bytes, c.maxBytes );
			Check( tools.size() == c.tools, std::string( "S3 " ) + c.label + " advertises the expected tool count" );
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				const std::string n = tools.at( i ).get( "name" ).asString();
				const JsonValue& ann = tools.at( i ).get( "annotations" );
				Check( ann.get( "readOnlyHint" ).asBool( false ) == ( kExpectReadOnly.count( n ) != 0 ) &&
				       ann.get( "destructiveHint" ).asBool( false ) == ( kExpectDestructive.count( n ) != 0 ),
				       std::string( "S3 " ) + c.label + " '" + n + "' annotations match the literal lists" );
			}
			// Gemini-family harnesses (Gemini CLI, Antigravity) reject a nested OBJECT with no properties and
			// an ARRAY with no items; every argument schema below the root must say what it holds.
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				const std::string n = tools.at( i ).get( "name" ).asString();
				std::vector<std::pair<std::string, const JsonValue*> > stack;
				stack.push_back( std::make_pair( std::string(), &tools.at( i ).get( "inputSchema" ) ) );
				while( !stack.empty() ) {
					const std::string path = stack.back().first;
					const JsonValue* node = stack.back().second;
					stack.pop_back();
					const std::string type = node->get( "type" ).asString();
					const JsonValue* props = node->find( "properties" );
					if( !path.empty() && type == "object" )
						Check( props && props->members().size() > 0,
						       std::string( "Gemini " ) + c.label + " '" + n + "." + path + "' object declares its properties" );
					if( type == "array" )
						Check( node->find( "items" ) != nullptr,
						       std::string( "Gemini " ) + c.label + " '" + n + "." + path + "' array declares its items" );
					if( props )
						for( const auto& m : props->members() )
							stack.push_back( std::make_pair( path.empty() ? m.first : path + "." + m.first, &m.second ) );
					if( const JsonValue* items = node->find( "items" ) )
						stack.push_back( std::make_pair( path + "[]", items ) );
				}
			}
			if( c.cls == McpSessionClass::Headless && c.aut == AgentAutonomy::Propose ) {
				for( const char* h : { "propose_patch", "propose_patches", "insert_chunk", "insert_chunks", "remove_chunk", "remove_chunks" } )
					Check( listed.count( h ) == 0, std::string( "S3 Headless/Propose hides '" ) + h + "' (no queue to stage into)" );
			}
			if( c.cls == McpSessionClass::GuiFull )
				Check( listed.count( "resolve_proposal" ) == 0 && listed.count( "list_proposals" ) == 0,
				       "S9 GuiFull hides resolve_proposal and list_proposals (a harness never approves other harnesses' proposals)" );
			// Doc 92 S7 as built: a bake is confined to <root>/caches/ and stopped by Revoke, and GuiFull's
			// sim_cancel reaches only its own -- both shown to the commit classes, never to GuiReview.
			for( const char* simBake : { "sim_bake", "sim_cancel" } )
				Check( listed.count( simBake ) == ( c.cls == McpSessionClass::GuiReview ? 0u : 1u ),
				       std::string( "S7 " ) + c.label + ( c.cls == McpSessionClass::GuiReview ? " hides '" : " shows '" ) + simBake + "'" );
			// Doc 93 P5: a live run ends with its session and never touches the user's, so full control has the
			// live-simulation verbs; GuiReview, which may only stage, does not.
			for( const char* simCtl : { "sim_live_start", "sim_live_stop", "sim_seek" } )
				Check( listed.count( simCtl ) == ( c.cls == McpSessionClass::GuiReview ? 0u : 1u ),
				       std::string( "P5 " ) + c.label + ( c.cls == McpSessionClass::GuiReview ? " hides '" : " shows '" ) + simCtl + "'" );
			if( c.cls == McpSessionClass::Headless ) {
				for( std::size_t i = 0; i < tools.size(); ++i )
					if( tools.at( i ).get( "name" ).asString() == "render" )
						Check( !tools.at( i ).get( "inputSchema" ).get( "properties" ).has( "pinned" ),
						       std::string( "S3 " ) + c.label + " render drops `pinned` (no controller)" );
			}
			Check( bytes <= c.maxBytes, std::string( "S3 " ) + c.label + " tools/list is within its byte budget" );

			// advertised <=> routable (a hidden tool answers -32601; an advertised one never does)
			for( std::size_t i = 0; i < kAllCount; ++i ) {
				const std::string name = kAllTools[i];
				JsonValue r = ParseResponse( a.HandleLine( ReqToolCall( 9200 + static_cast<int>( i ), name, JsonValue::MakeObject() ) ),
				                             9200 + static_cast<int>( i ) );
				const bool methodNotFound = r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32601;
				Check( methodNotFound == ( listed.count( name ) == 0 ),
				       std::string( "S3 " ) + c.label + ": '" + name + "' is " +
				       ( listed.count( name ) ? "advertised and routable" : "hidden and answers -32601" ) );
			}

			// caps (description <= 400, property <= 120; render's `mode` is the one exception)
			if( c.aut == AgentAutonomy::Commit ) {
				for( std::size_t i = 0; i < tools.size(); ++i ) {
					const std::string name = tools.at( i ).get( "name" ).asString();
					Check( tools.at( i ).get( "description" ).asString().size() <= 400,
					       std::string( "S3 " ) + c.label + " '" + name + "' description <= 400 chars" );
					std::vector<std::pair<std::string, const JsonValue*> > stack;
					stack.push_back( std::make_pair( std::string(), &tools.at( i ).get( "inputSchema" ) ) );
					while( !stack.empty() ) {
						const std::string path = stack.back().first;
						const JsonValue* node = stack.back().second;
						stack.pop_back();
						if( const JsonValue* props = node->find( "properties" ) ) {
							for( const auto& m : props->members() ) {
								const std::string cp = path.empty() ? m.first : path + "." + m.first;
								const std::size_t len = m.second.get( "description" ).asString().size();
								const bool exempt = ( name == "render" && cp == "mode" );
								Check( exempt || len <= 120,
								       std::string( "S3 " ) + c.label + " '" + name + "." + cp + "' property description <= 120 chars (is " +
								       std::to_string( len ) + ")" );
								stack.push_back( std::make_pair( cp, &m.second ) );
							}
						}
						if( const JsonValue* items = node->find( "items" ) )
							stack.push_back( std::make_pair( path + "[]", items ) );
					}
				}
			}
		}

		// Spot checks per class.
		{
			auto listOf = []( McpSessionClass cls, AgentAutonomy aut, int id ) {
				AgentMcpAdapter a( nullptr, aut, cls );
				JsonValue env = ParseResponse( a.HandleLine( Req( id, "tools/list", JsonValue::MakeObject() ) ), id );
				std::map<std::string, std::string> m;
				const JsonValue& t = env.get( "result" ).get( "tools" );
				for( std::size_t i = 0; i < t.size(); ++i )
					m[ t.at( i ).get( "name" ).asString() ] = t.at( i ).get( "description" ).asString();
				return m;
			};
			const std::map<std::string, std::string> hl = listOf( McpSessionClass::Headless, AgentAutonomy::Commit, 9400 );
			for( const char* n : { "resolve_proposal", "list_proposals", "render_status",
			                       "render_wait", "render_cancel" } )
				Check( hl.count( n ) == 0, std::string( "S3 Headless hides '" ) + n + "'" );
			for( const char* n : { "build_element", "light_scene", "populate_scene", "environment_scene", "frame_scene",   // doc 93 P2
			                       "file_build_plan", "finish_element", "reopen_element", "place_element",                  // doc 93 P4
			                       "set_render_anchor", "revert_to_revision", "sim_list", "sim_bake", "sim_cancel", "add_wear", "render",
			                       "render_job_start", "render_job_status", "render_job_wait", "render_job_cancel" } )
				Check( hl.count( n ) == 1, std::string( "S3 Headless keeps '" ) + n + "'" );
			Check( hl.count( "render" ) && hl.at( "render" ).find( "256" ) != std::string::npos &&
			       hl.at( "render" ).find( "tool:render" ) != std::string::npos,
			       "S3 gotcha spot check: render keeps the 256 px cap and the tool: guide pointer" );
			Check( hl.count( "insert_chunk" ) && hl.at( "insert_chunk" ).find( "bdpt" ) != std::string::npos,
			       "S3 gotcha spot check: insert_chunk keeps the rasterizer allowlist" );
			Check( hl.count( "propose_patch" ) && hl.at( "propose_patch" ).find( "conflict" ) != std::string::npos,
			       "S3 gotcha spot check: propose_patch keeps the conflict protocol" );

			const std::map<std::string, std::string> rv = listOf( McpSessionClass::GuiReview, AgentAutonomy::Propose, 9401 );
			Check( rv.count( "list_proposals" ) == 1, "S3 GuiReview shows list_proposals" );
			for( const char* n : { "revert_to_revision", "add_wear", "make_fabric", "insert_geometry_scaffold",
			                       "collapse_to_instances", "vary_material", "sim_param_set", "sim_bake", "sim_cancel", "resolve_proposal",
			                       "render_job_start", "render_job_status", "render_job_wait", "render_job_cancel",
			                       "set_reference_image", "imagine_scene", "compare_to_reference",
			                       "file_build_plan", "finish_element", "reopen_element", "place_element" } )
				Check( rv.count( n ) == 0, std::string( "S3 GuiReview hides '" ) + n + "'" );
			for( const char* n : { "propose_patch", "insert_chunks", "remove_chunks", "set_render_anchor", "read_viewport", "sim_param_get" } )
				Check( rv.count( n ) == 1, std::string( "S3 GuiReview keeps '" ) + n + "'" );

			// The render schema has `target` where file_build_plan is (doc 93 P4), and kept `mode`.
			AgentMcpAdapter ra( nullptr, AgentAutonomy::Commit, McpSessionClass::Headless );
			JsonValue renv = ParseResponse( ra.HandleLine( Req( 9402, "tools/list", JsonValue::MakeObject() ) ), 9402 );
			const JsonValue& rt = renv.get( "result" ).get( "tools" );
			for( std::size_t i = 0; i < rt.size(); ++i ) {
				if( rt.at( i ).get( "name" ).asString() != "render" ) continue;
				const JsonValue& props = rt.at( i ).get( "inputSchema" ).get( "properties" );
				Check( props.has( "target" ) && props.has( "mode" ) && props.has( "imageMaxEdge" ),
				       "S3 external render schema has `target` and `mode`" );
				Check( props.get( "mode" ).get( "description" ).asString().find( "wireframe" ) != std::string::npos,
				       "S3 render's `mode` keeps its generated view-mode list" );
			}

			// Doc 93 P3: the list does not depend on session state.  compare_to_reference is listed
			// with no session and no reference (the rows above); only GuiReview still follows a
			// host-registered reference.
			std::ifstream in( "scenes/Templates/empty_starter.RISEscene", std::ios::binary );
			std::string starter( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
			const std::string path = WriteTemp( "rise_mcp_adapter_s3_starter.RISEscene", starter );
			std::unique_ptr<AgentSession> u = AgentSession::LoadFromFile( path, AgentAuthority::External );
			Check( u != nullptr, "S3 loaded a session for the reference-image check" );
			if( u ) {
				AgentSession* raw = u.get();
				AgentMcpAdapter a( std::move( u ), AgentAutonomy::Propose, McpSessionClass::GuiReview );
				auto has = [&]( int id ) {
					JsonValue env = ParseResponse( a.HandleLine( Req( id, "tools/list", JsonValue::MakeObject() ) ), id );
					const JsonValue& t = env.get( "result" ).get( "tools" );
					for( std::size_t i = 0; i < t.size(); ++i )
						if( t.at( i ).get( "name" ).asString() == "compare_to_reference" ) return true;
					return false;
				};
				Check( !has( 9403 ), "S3 GuiReview hides compare_to_reference with no host-registered reference" );
				AgentReferenceImage ref; ref.name = "view1"; ref.pngBytes = "x";
				raw->SetReferenceImages( std::vector<AgentReferenceImage>( 1, ref ) );
				Check( has( 9404 ), "S3 GuiReview shows compare_to_reference once the HOST registers one" );
			}
			std::remove( path.c_str() );
		}

		// InProcess: all 54, long descriptions, no pointer (annotations pinned by the literal lists, S1 loop).
		{
			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, McpSessionClass::InProcess );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9500, "tools/list", JsonValue::MakeObject() ) ), 9500 );
			const JsonValue& t = env.get( "result" ).get( "tools" );
			Check( t.size() == 58, "S3 InProcess still advertises all 58 tools" );
			bool longRender = false, anyPointer = false;
			for( std::size_t i = 0; i < t.size(); ++i ) {
				const std::string d = t.at( i ).get( "description" ).asString();
				if( t.at( i ).get( "name" ).asString() == "render" && d.size() > 4000 ) longRender = true;
				if( d.find( "More: read_skill" ) != std::string::npos ) anyPointer = true;
			}
			Check( longRender && !anyPointer, "S3 InProcess descriptions are the long originals (no tool: pointers)" );
		}
	}

	//----------------------------------------------------------------------
	// P6 (doc 93 decision 7): the parity pin.  Every tool the in-app agent has
	// (kToolDefs) is listed and routable for an external session that commits
	// (Headless/Commit and GuiFull/Commit), except the entries below, each with
	// a reason.  An exception that has become false fails too, so the list
	// cannot outlive the gap it records.
	//----------------------------------------------------------------------
	std::printf( "[P6] parity pin: the in-app tool table against the external surface\n" );
	{
		struct ParityException { const char* tool; bool headless; bool guiFull; const char* reason; };
		static const ParityException kExceptions[] = {
			{ "ask_user", true, true, "in-app only: it puts a question card in the chat panel; a harness talks to its own user" },
		};
		const std::vector<std::string> inApp = ChatToolNames();
		Check( inApp.size() >= 45, "P6 the in-app tool table is non-empty (" + std::to_string( inApp.size() ) + " tools)" );
		for( const ParityException& e : kExceptions ) {
			bool inTable = false;
			for( const std::string& n : inApp ) if( n == e.tool ) inTable = true;
			Check( inTable, std::string( "P6 exception '" ) + e.tool + "' names a tool the in-app table still has" );
			Check( e.reason && e.reason[0], std::string( "P6 exception '" ) + e.tool + "' carries a reason" );
		}
		int id = 9700;
		for( McpSessionClass cls : { McpSessionClass::Headless, McpSessionClass::GuiFull } ) {
			const bool full = ( cls == McpSessionClass::GuiFull );
			const std::string label = full ? "GuiFull/Commit" : "Headless/Commit";
			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( id, "tools/list", JsonValue::MakeObject() ) ), id );
			++id;
			std::set<std::string> listed;
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			for( std::size_t i = 0; i < tools.size(); ++i ) listed.insert( tools.at( i ).get( "name" ).asString() );
			for( const std::string& name : inApp ) {
				const ParityException* ex = nullptr;
				for( const ParityException& e : kExceptions )
					if( name == e.tool && ( full ? e.guiFull : e.headless ) ) ex = &e;
				JsonValue r = ParseResponse( a.HandleLine( ReqToolCall( id, name, JsonValue::MakeObject() ) ), id );
				++id;
				const bool routable = !( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32601 );
				const bool isListed = listed.count( name ) != 0;
				if( ex ) {
					Check( !routable && !isListed,
					       "P6 " + label + ": '" + name + "' is a listed exception (" + ex->reason + ") but is now listed or routable: "
					       "the exception is stale, delete it from kExceptions" );
				} else {
					Check( routable && isListed,
					       "P6 " + label + ": in-app tool '" + name + "' is listed and routable for an external session "
					       "(add it, or list it in kExceptions with a reason)" );
				}
			}
		}
	}

	//----------------------------------------------------------------------
	// P6: strict arguments.  An external class refuses an argument the listed
	// schema does not declare (-32602, nothing run); InProcess is unchanged.
	//----------------------------------------------------------------------
	std::printf( "[P6] strict arguments for external sessions\n" );
	{
		auto call = []( AgentMcpAdapter& a, int id, const std::string& tool, const std::string& argsJson ) {
			JsonValue args;
			std::string err;
			JsonParse( argsJson, args, err );
			return ParseResponse( a.HandleLine( ReqToolCall( id, tool, args ) ), id );
		};
		for( McpSessionClass cls : { McpSessionClass::Headless, McpSessionClass::GuiFull, McpSessionClass::GuiReview } ) {
			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, cls );
			const std::string who = cls == McpSessionClass::Headless ? "Headless" : cls == McpSessionClass::GuiFull ? "GuiFull" : "GuiReview";
			JsonValue r = call( a, 9900, "validate", "{\"document\":\"x\"}" );
			Check( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32602, "P6 " + who + ": validate{document} is -32602" );
			const std::string m = r.get( "error" ).get( "message" ).asString();
			Check( m.find( "'document'" ) != std::string::npos && m.find( "'text'" ) != std::string::npos &&
			       m.find( "Valid names: text" ) != std::string::npos,
			       "P6 " + who + ": the refusal names the argument, the closest valid one and the list (" + m + ")" );
			// `_meta` is the protocol's, not an argument of ours.
			r = call( a, 9901, "validate", "{\"_meta\":{\"progressToken\":1}}" );
			Check( !( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32602 ), "P6 " + who + ": `_meta` in arguments is accepted" );
			r = call( a, 9902, "scene_inventory", "{\"x\":1}" );
			Check( r.has( "error" ) && r.get( "error" ).get( "message" ).asString().find( "takes no arguments" ) != std::string::npos,
			       "P6 " + who + ": a verb with no arguments says so" );
			// nested: patches[] entries and file_build_plan elements[]
			r = call( a, 9903, "propose_patches", "{\"patches\":[{\"target\":\"a\",\"param\":\"b\",\"value\":\"c\",\"paramm\":\"d\"}]}" );
			Check( r.has( "error" ) && r.get( "error" ).get( "message" ).asString().find( "patches[0].paramm" ) != std::string::npos,
			       "P6 " + who + ": an unknown key inside patches[0] is named with its path" );
			if( cls != McpSessionClass::GuiReview ) {
				r = call( a, 9904, "file_build_plan", "{\"elements\":[{\"element\":\"a\",\"pieces\":[\"p\"],\"construction\":[\"lathe\"],\"outline\":\"0 0; 1 0; 1 1\",\"heigth\":2}]}" );
				Check( r.has( "error" ) && r.get( "error" ).get( "message" ).asString().find( "elements[0].heigth" ) != std::string::npos,
				       "P6 " + who + ": an unknown key inside elements[0] is named with its path" );
			}
			r = call( a, 9905, "render", "{\"camera\":{\"location\":\"0 0 5\",\"lookat\":\"0 0 0\",\"fovv\":40}}" );
			Check( r.has( "error" ) && r.get( "error" ).get( "message" ).asString().find( "camera.fovv" ) != std::string::npos &&
			       r.get( "error" ).get( "message" ).asString().find( "'fov'" ) != std::string::npos,
			       "P6 " + who + ": an unknown key inside render.camera is named, with the closest valid one" );
			r = call( a, 9906, "render", "{\"async\":true}" );
			Check( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32602,
			       "P6 " + who + ": render{async} is refused (async is not offered to external sessions)" );
		}
		// Every declared argument of every listed tool passes the check.  Each schema property is sent
		// by name (null; the dispatcher may refuse the VALUE, but 'unknown argument' would be a drift).
		for( McpSessionClass cls : { McpSessionClass::Headless, McpSessionClass::GuiFull, McpSessionClass::GuiReview } ) {
			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9910, "tools/list", JsonValue::MakeObject() ) ), 9910 );
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			int id = 9920;
			for( std::size_t i = 0; i < tools.size(); ++i ) {
				const std::string name = tools.at( i ).get( "name" ).asString();
				const JsonValue& props = tools.at( i ).get( "inputSchema" ).get( "properties" );
				for( const auto& p : props.members() ) {
					JsonValue args = JsonValue::MakeObject();
					args.set( p.first, JsonValue::MakeNull() );
					JsonValue r = ParseResponse( a.HandleLine( ReqToolCall( id, name, args ) ), id );
					++id;
					const bool unknown = r.has( "error" ) && r.get( "error" ).get( "message" ).asString().find( "unknown argument" ) != std::string::npos;
					Check( !unknown, "P6 '" + name + "." + p.first + "' is declared, so it is not refused as unknown" );
				}
			}
		}
		// The other direction: every argument a handler READS is declared.  The loop above proves a declared
		// argument is accepted; this proves there is no argument that works only because nobody refused it
		// (the failure that strictness would turn into a break).  Source level: for each verb block in the
		// handlers, the keys read from `params` (params.find/get/has("k"), Parse...(params, "k"),
		// ParseJobId(params)) must be among the properties some external class lists for that verb.
		{
			struct Reasoned { const char* verb; const char* key; const char* reason; };
			static const Reasoned kReadButNotListed[] = {
				{ "render", "async", "async submission is not offered to external sessions (the tool text says so); refused as unknown on purpose" },
				{ "replace_geometry_scaffold", "tone", "read only to refuse volume_bank with its real reason; accepted by the strict check for that" },
			};
			std::map<std::string, std::set<std::string> > listedProps;
			for( McpSessionClass cls : { McpSessionClass::Headless, McpSessionClass::GuiFull, McpSessionClass::GuiReview } )
				for( AgentAutonomy aut : { AgentAutonomy::Commit, AgentAutonomy::Read, AgentAutonomy::Propose } ) {
					AgentMcpAdapter a( nullptr, aut, cls );
					JsonValue env = ParseResponse( a.HandleLine( Req( 9930, "tools/list", JsonValue::MakeObject() ) ), 9930 );
					const JsonValue& tools = env.get( "result" ).get( "tools" );
					for( std::size_t i = 0; i < tools.size(); ++i )
						for( const auto& pm : tools.at( i ).get( "inputSchema" ).get( "properties" ).members() )
							listedProps[ tools.at( i ).get( "name" ).asString() ].insert( pm.first );
				}
			const std::regex blockStart( "^\\s*if\\(\\s*(?:m|method)\\s*==\\s*\"" );
			const std::regex quoted( "\"(\\w+)\"" );
			const std::regex readKey( "params\\s*\\.\\s*(?:find|get|has)\\s*\\(\\s*\"(\\w+)\"|Parse\\w*\\(\\s*params\\s*,\\s*\"(\\w+)\"" );
			std::size_t audited = 0, files = 0;
			for( const char* file : { "src/Library/Agent/AgentRpc.cpp", "src/Library/Agent/AgentSimulation.cpp", "src/Library/Agent/AgentSceneLifecycle.cpp",
			                          "src/Library/Agent/AgentAppState.cpp" } ) {   // doc 94 Q1/Q3
				std::ifstream in( file );
				if( !in ) { Check( false, std::string( "P6 source audit: cannot open " ) + file + " (run from the repository root)" ); continue; }
				++files;
				std::vector<std::string> lines;
				for( std::string l; std::getline( in, l ); ) lines.push_back( l );
				std::vector<std::string> verbs;
				std::set<std::string> keys;
				const auto close = [&]() {
					if( verbs.empty() ) return;
					bool known = false;
					std::set<std::string> allowed;
					for( const std::string& v : verbs ) if( listedProps.count( v ) ) { known = true; allowed.insert( listedProps[v].begin(), listedProps[v].end() ); }
					if( !known ) return;
					++audited;
					for( const std::string& k : keys ) {
						if( allowed.count( k ) ) continue;
						bool excused = false;
						for( const Reasoned& r : kReadButNotListed )
							for( const std::string& v : verbs ) excused = excused || ( v == r.verb && k == r.key );
						Check( excused, std::string( "P6 source audit: " ) + file + ": '" + verbs[0] + "' reads argument '" + k +
						       "' that no external class lists (add it to the schema, or to kReadButNotListed with a reason)" );
					}
				};
				for( const std::string& l : lines ) {
					if( std::regex_search( l, blockStart ) && l.find( "&&" ) == std::string::npos ) {
						close();
						verbs.clear(); keys.clear();
						for( std::sregex_iterator it( l.begin(), l.end(), quoted ), end; it != end; ++it ) verbs.push_back( ( *it )[1] );
						continue;
					}
					for( std::sregex_iterator it( l.begin(), l.end(), readKey ), end; it != end; ++it )
						keys.insert( ( *it )[1].matched ? ( *it )[1].str() : ( *it )[2].str() );
					if( l.find( "ParseJobId( params" ) != std::string::npos ) keys.insert( "jobId" );
				}
				close();
			}
			Check( files == 4 && audited >= 45, "P6 source audit: it read the four handler files and audited its verb blocks (" + std::to_string( audited ) + ")" );
			for( const Reasoned& r : kReadButNotListed ) {
				bool stillRead = false;   // an exception whose key is no longer read anywhere is stale
				for( const char* file : { "src/Library/Agent/AgentRpc.cpp" } ) {
					std::ifstream in( file );
					for( std::string l; std::getline( in, l ); )
						if( l.find( std::string( "params.find( \"" ) + r.key + "\" )" ) != std::string::npos ) stillRead = true;
				}
				Check( stillRead && r.reason[0], std::string( "P6 source audit: exception " ) + r.verb + "." + r.key + " is still read by a handler" );
			}
			// And the accepted-for-its-refusal pair really gets the verb's own reason, not 'unknown argument'.
			{
				AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, McpSessionClass::Headless );
				JsonValue r = call( a, 9940, "replace_geometry_scaffold", "{\"tone\":\"1 1 1\"}" );
				Check( !( r.has( "error" ) && r.get( "error" ).get( "message" ).asString().find( "unknown argument" ) != std::string::npos ),
				       "P6 replace_geometry_scaffold{tone} is not refused as an unknown argument" );
			}
		}
		// InProcess keeps the old behaviour: an unknown argument is ignored.
		{
			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, McpSessionClass::InProcess );
			JsonValue r = call( a, 9990, "validate", "{\"document\":\"x\"}" );
			Check( !( r.has( "error" ) && r.get( "error" ).get( "code" ).asNumber() == -32602 ), "P6 InProcess: validate{document} is not refused (in-app behaviour unchanged)" );
		}
	}

	//----------------------------------------------------------------------
	// P6: guidance parity.  The working-rules guide (skills/agent/working-with-rise.md) is
	// first in an external session's index, absent from the in-app one, pointed at by
	// `instructions` (still <= 1200 bytes) and by the rise_build_scene prompt, and it
	// names only tools an external session that commits can call.
	//----------------------------------------------------------------------
	std::printf( "[P6] guidance parity: the working guide\n" );
	{
		const std::string kGuide = "working-with-rise";
		for( McpSessionClass cls : { McpSessionClass::InProcess, McpSessionClass::Headless, McpSessionClass::GuiReview, McpSessionClass::GuiFull } ) {
			const bool external = cls != McpSessionClass::InProcess;
			const std::string who = external ? "external" : "InProcess";
			const std::string ins = AgentMcpAdapter::InstructionsFor( cls );
			std::printf( "    class %d instructions %zu bytes\n", static_cast<int>( cls ), ins.size() );
			Check( ins.size() <= 1200, "P6 " + who + " instructions stay within 1200 bytes (" + std::to_string( ins.size() ) + ")" );
			Check( ( ins.find( kGuide ) != std::string::npos ) == external, "P6 " + who + " instructions " + ( external ? "point at" : "do not mention" ) + " the guide" );

			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, cls );
			JsonValue env = ParseResponse( a.HandleLine( ReqToolCall( 9800, "read_skill", JsonValue::MakeObject() ) ), 9800 );
			const std::string idx = JsonSerialize( env );
			JsonValue idxObj;
			std::string perr;
			JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), idxObj, perr );
			const JsonValue& skills = idxObj.get( "skills" );
			const bool first = skills.size() > 0 && skills.at( 0 ).get( "name" ).asString() == kGuide;
			bool listed = false;
			for( std::size_t i = 0; i < skills.size(); ++i ) listed = listed || skills.at( i ).get( "name" ).asString() == kGuide;
			Check( first == external && listed == external, "P6 " + who + " read_skill index " + ( external ? "lists the guide first" : "does not list the guide" ) );

			JsonValue args = JsonValue::MakeObject();
			args.set( "name", JsonValue::MakeString( kGuide ) );
			env = ParseResponse( a.HandleLine( ReqToolCall( 9801, "read_skill", args ) ), 9801 );
			if( external ) {
				JsonValue g;
				JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), g, perr );
				const std::string md = g.get( "markdown" ).asString();
				Check( !md.empty() && !g.has( "truncated" ) && md.size() <= 8192, "P6 the guide comes back whole and is at most 8 KB (" + std::to_string( md.size() ) + ")" );
				Check( md.find( "## Your posture" ) != std::string::npos && md.find( "status:\"staged\"" ) != std::string::npos &&
				       md.find( "untitled scene has no project root" ) != std::string::npos && md.find( "STAGES" ) != std::string::npos,
				       "P6 the guide says what each posture does (applies, stages, refuses) and that an untitled scene has no root" );
				Check( md.find( "does not check the document's `RISE ASCII SCENE` header" ) != std::string::npos,
				       "P6 the guide does not overclaim what an empty diagnostics array covers" );
				Check( md.find( "provider" ) == std::string::npos && md.find( "API key" ) == std::string::npos &&
				       md.find( "in-app" ) == std::string::npos, "P6 the guide speaks of no provider, key or in-app agent" );
				// Every tool it names is one an external session that commits can call.
				std::set<std::string> routable;
				for( McpSessionClass c2 : { McpSessionClass::Headless, McpSessionClass::GuiFull } ) {
					AgentMcpAdapter b( nullptr, AgentAutonomy::Commit, c2 );
					JsonValue l = ParseResponse( b.HandleLine( Req( 9802, "tools/list", JsonValue::MakeObject() ) ), 9802 );
					std::set<std::string> here;
					const JsonValue& t = l.get( "result" ).get( "tools" );
					for( std::size_t i = 0; i < t.size(); ++i ) here.insert( t.at( i ).get( "name" ).asString() );
					if( routable.empty() ) routable = here;
					else { std::set<std::string> both; for( const std::string& n : routable ) if( here.count( n ) ) both.insert( n ); routable = both; }
				}
				std::vector<std::string> everyName = ChatToolNames();
				for( const char* extra : { "save_scene", "new_scene", "render_job_start", "render_job_status", "render_job_wait", "render_job_cancel",
				                           "set_reference_image", "list_proposals", "resolve_proposal", "render_status", "render_wait", "render_cancel" } )
					everyName.push_back( extra );
				for( const std::string& n : everyName ) {
					bool named = false;
					for( std::size_t at = md.find( n ); at != std::string::npos && !named; at = md.find( n, at + 1 ) ) {
						const auto word = []( char ch ) { return ( ch >= 'a' && ch <= 'z' ) || ch == '_'; };
						named = ( at == 0 || !word( md[at - 1] ) ) && ( at + n.size() >= md.size() || !word( md[at + n.size()] ) );
					}
					if( named ) Check( routable.count( n ) == 1, "P6 the guide names '" + n + "', which both Headless/Commit and GuiFull/Commit can call" );
				}
			} else {
				Check( env.has( "error" ) || env.get( "result" ).get( "isError" ).asBool( false ),
				       "P6 InProcess read_skill{working-with-rise} is an unknown skill" );
			}

			JsonValue pa = JsonValue::MakeObject();
			pa.set( "name", JsonValue::MakeString( "rise_build_scene" ) );
			JsonValue pargs = JsonValue::MakeObject();
			pargs.set( "description", JsonValue::MakeString( "a crate" ) );
			pa.set( "arguments", pargs );
			env = ParseResponse( a.HandleLine( Req( 9803, "prompts/get", pa ) ), 9803 );
			Check( ( JsonSerialize( env ).find( kGuide ) != std::string::npos ) == external,
			       "P6 " + who + " rise_build_scene prompt " + ( external ? "points at" : "does not mention" ) + " the guide" );

			env = ParseResponse( a.HandleLine( Req( 9804, "resources/list", JsonValue::MakeObject() ) ), 9804 );
			Check( ( JsonSerialize( env ).find( "rise://skills/" + kGuide ) != std::string::npos ) == external,
			       "P6 " + who + " resources/list " + ( external ? "lists" : "does not list" ) + " the guide" );
		}
		Check( AgentMcpAdapter::WaitingProxyInstructions().find( "Once a RISE window is attached, read_skill" ) != std::string::npos &&
		       AgentMcpAdapter::WaitingProxyInstructions().find( "FIRST read_skill" ) == std::string::npos,
		       "P6 the waiting proxy says to read the guide once a window is attached (it cannot be read yet)" );
		Check( AgentMcpAdapter::WaitingProxyInstructions().find( kGuide ) != std::string::npos &&
		       AgentMcpAdapter::WaitingProxyInstructions().size() <= 1200, "P6 the waiting proxy's instructions point at the guide, within 1200 bytes" );
	}

	//----------------------------------------------------------------------
	// S4 + S5 (doc 92): output-size fitness schemas, resources and prompts.
	//----------------------------------------------------------------------
	std::printf( "[S4/S5] paging schemas, resources, prompts\n" );
	{
		// S4: the schemas advertise the paging params in every class.
		for( McpSessionClass cls : { McpSessionClass::InProcess, McpSessionClass::Headless, McpSessionClass::GuiReview, McpSessionClass::GuiFull } ) {
			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, cls );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9600, "tools/list", JsonValue::MakeObject() ) ), 9600 );
			const JsonValue& t = env.get( "result" ).get( "tools" );
			bool sawDoc = false, sawSkill = false;
			for( std::size_t i = 0; i < t.size(); ++i ) {
				const std::string n = t.at( i ).get( "name" ).asString();
				const JsonValue& pr = t.at( i ).get( "inputSchema" ).get( "properties" );
				if( n == "read_document" ) {
					sawDoc = true;
					Check( pr.get( "outline" ).get( "type" ).asString() == "boolean" && pr.get( "chunks" ).get( "type" ).asString() == "array" &&
					       pr.get( "kinds" ).get( "type" ).asString() == "array", "S4 read_document advertises outline/chunks/kinds" );
					Check( !t.at( i ).get( "inputSchema" ).has( "required" ) || t.at( i ).get( "inputSchema" ).get( "required" ).size() == 0,
					       "S4 read_document's new params are all optional" );
				}
				if( n == "read_skill" ) {
					sawSkill = true;
					Check( pr.get( "section" ).get( "type" ).asString() == "string", "S4 read_skill advertises section" );
				}
			}
			Check( sawDoc && sawSkill, "S4 read_document and read_skill are listed" );
		}

		// S5: capabilities.
		{
			AgentMcpAdapter a( nullptr, AgentAutonomy::Read, McpSessionClass::Headless );
			JsonValue env = ParseResponse( a.HandleLine( Req( 9610, "initialize", JsonValue::MakeObject() ) ), 9610 );
			const JsonValue& caps = env.get( "result" ).get( "capabilities" );
			Check( caps.has( "tools" ) && caps.has( "resources" ) && caps.has( "prompts" ), "S5 capabilities declare tools, resources and prompts" );
			Check( !caps.get( "resources" ).has( "subscribe" ) && !caps.get( "resources" ).has( "listChanged" ) &&
			       !caps.get( "prompts" ).has( "listChanged" ), "S5 no subscribe / listChanged" );
		}

		AgentMcpAdapter a( nullptr, AgentAutonomy::Read, McpSessionClass::Headless );
		auto resRead = [&]( int id, const std::string& uri ) {
			JsonValue p = JsonValue::MakeObject();
			p.set( "uri", JsonValue::MakeString( uri ) );
			return ParseResponse( a.HandleLine( Req( id, "resources/read", p ) ), id );
		};
		int rid = 9700;

		// list
		{
			JsonValue env = ParseResponse( a.HandleLine( Req( rid, "resources/list", JsonValue::MakeObject() ) ), rid ); ++rid;
			const JsonValue& res = env.get( "result" ).get( "resources" );
			std::set<std::string> uris;
			for( std::size_t i = 0; i < res.size(); ++i ) {
				uris.insert( res.at( i ).get( "uri" ).asString() );
				Check( res.at( i ).get( "name" ).isString() && res.at( i ).get( "mimeType" ).isString(), "S5 every resource has a name and mimeType" );
			}
			Check( uris.count( "rise://skills/lighting-recipes" ) == 1 && uris.count( "rise://tools/render" ) == 1 &&
			       uris.count( "rise://scene/document" ) == 1, "S5 resources/list has skills, tool guides and the scene document" );
		}

		// read: a skill, a section, a tool guide, the (absent) scene
		{
			JsonValue env = resRead( rid++, "rise://skills/lighting-recipes" );
			Check( !env.has( "error" ) && env.get( "result" ).get( "contents" ).at( 0 ).get( "text" ).asString().rfind( "# Lighting Recipes", 0 ) == 0 &&
			       env.get( "result" ).get( "contents" ).at( 0 ).get( "uri" ).asString() == "rise://skills/lighting-recipes", "S5 reads a skill" );
			env = resRead( rid++, "rise://skills/lighting-recipes#three-point-lighting" );
			Check( !env.has( "error" ) && env.get( "result" ).get( "contents" ).at( 0 ).get( "text" ).asString().rfind( "## Three-point lighting", 0 ) == 0, "S5 reads a skill section by #fragment" );
			env = resRead( rid++, "rise://tools/render" );
			Check( !env.has( "error" ) && env.get( "result" ).get( "contents" ).at( 0 ).get( "text" ).asString().rfind( "# render", 0 ) == 0, "S5 reads a tool guide" );
			env = resRead( rid++, "rise://scene/document" );
			Check( !env.has( "error" ) && env.get( "result" ).get( "contents" ).at( 0 ).get( "text" ).asString().find( "no scene" ) != std::string::npos, "S5 reads the scene document (none loaded)" );
			env = resRead( rid++, "rise://skills/procedural-textures" );
			const std::string big = env.get( "result" ).get( "contents" ).at( 0 ).get( "text" ).asString();
			Check( !env.has( "error" ) && big.size() < 40 * 1024 && big.find( "\"truncated\":true" ) != std::string::npos,
			       "S5 a skill over the 40 KB guard comes back as its section index, not whole" );
		}

		// refusals: unknown -> -32602; every traversal shape -> -32602 AND says 'invalid' (the path check, not just the membership miss)
		{
			for( const char* bad : { "rise://skills/no-such-skill", "rise://skills/lighting-recipes.md", "rise://tools/no_such_verb", "rise://nope/x", "https://example.com/x", "rise://", "rise://skills", "rise://skills/",
			                         "rise://scene/other", "rise://scene/document#x", "rise://tools/render#x", "rise://skills/lighting-recipes#" } ) {
				JsonValue env = resRead( rid++, bad );
				Check( env.has( "error" ) && env.get( "error" ).get( "code" ).asNumber() == -32602, std::string( "S5 unknown URI '" ) + bad + "' is -32602" );
			}
			for( const char* bad : { "rise://skills/../x", "rise://skills/../../etc/passwd", "rise://skills/a/b", "rise://skills/..\\x", "rise://skills/..%2Fx",
			                         "rise://skills/%2e%2e/x", "rise://tools/../agent/hair-and-fur", "rise://tools/..",
			                         "rise://tools/render/x", "rise://tools/Render", "rise://tools/render.md", "rise://tools/re nder" } ) {
				JsonValue env = resRead( rid++, bad );
				const std::string msg = env.get( "error" ).get( "message" ).asString();
				Check( env.has( "error" ) && env.get( "error" ).get( "code" ).asNumber() == -32602, std::string( "S5 traversal URI '" ) + bad + "' is -32602" );
				Check( msg.find( "invalid" ) != std::string::npos || msg.find( "unknown resource" ) != std::string::npos,
				       std::string( "S5 traversal URI '" ) + bad + "' is refused by the name check, not by a lookup miss (" + msg + ")" );
			}
			// The two name-safety refusals specifically (the ones IsSafeSkillName / IsSafeToolVerb own).
			Check( resRead( rid++, "rise://skills/../x" ).get( "error" ).get( "message" ).asString().find( "invalid skill name" ) != std::string::npos,
			       "S5 a skill traversal is refused by IsSafeSkillName ('invalid skill name')" );
			Check( resRead( rid++, "rise://tools/../x" ).get( "error" ).get( "message" ).asString().find( "invalid tool guide name" ) != std::string::npos,
			       "S5 a tool traversal is refused by IsSafeToolVerb ('invalid tool guide name')" );
			JsonValue env = ParseResponse( a.HandleLine( Req( rid, "resources/read", JsonValue::MakeObject() ) ), rid ); ++rid;
			Check( env.has( "error" ) && env.get( "error" ).get( "code" ).asNumber() == -32602, "S5 resources/read without a uri is -32602" );
			JsonValue p = JsonValue::MakeObject();
			p.set( "uri", JsonValue::MakeNumber( 3 ) );
			env = ParseResponse( a.HandleLine( Req( rid, "resources/read", p ) ), rid ); ++rid;
			Check( env.has( "error" ) && env.get( "error" ).get( "code" ).asNumber() == -32602, "S5 a non-string uri is -32602" );
		}

		// the scene document resource over a real session
		{
			std::unique_ptr<AgentSession> sess = AgentSession::LoadFromFile( WriteTemp( "rise_mcp_adapter_s5_scene.RISEscene", kScene ) );
			Check( sess != nullptr, "S5 loaded a scene for the document resource" );
			if( sess ) {
				const std::string head = sess->ReadDocument();
				AgentMcpAdapter sa( std::move( sess ), AgentAutonomy::Read, McpSessionClass::Headless );
				JsonValue p = JsonValue::MakeObject();
				p.set( "uri", JsonValue::MakeString( "rise://scene/document" ) );
				JsonValue env = ParseResponse( sa.HandleLine( Req( rid, "resources/read", p ) ), rid ); ++rid;
				Check( !env.has( "error" ) && env.get( "result" ).get( "contents" ).at( 0 ).get( "text" ).asString() == head,
				       "S5 rise://scene/document is the head text when under the guard" );
			}
		}

		// P3: tool guides follow the tools this class routes; no skills/tool: alias
		{
			auto listUris = [&]( McpSessionClass cls, AgentAutonomy aut ) {
				AgentMcpAdapter x( nullptr, aut, cls );
				JsonValue env = ParseResponse( x.HandleLine( Req( 9990, "resources/list", JsonValue::MakeObject() ) ), 9990 );
				std::set<std::string> u;
				for( std::size_t i = 0; i < env.get( "result" ).get( "resources" ).size(); ++i )
					u.insert( env.get( "result" ).get( "resources" ).at( i ).get( "uri" ).asString() );
				return u;
			};
			const std::set<std::string> head = listUris( McpSessionClass::Headless, AgentAutonomy::Commit );
			const std::set<std::string> rev  = listUris( McpSessionClass::GuiReview, AgentAutonomy::Propose );
			const std::set<std::string> inp  = listUris( McpSessionClass::InProcess, AgentAutonomy::Commit );
			Check( head.count( "rise://tools/render" ) == 1 && head.count( "rise://tools/list_proposals" ) == 0 &&
			       head.count( "rise://tools/sim_bake" ) == 1 && rev.count( "rise://tools/sim_bake" ) == 0,
			       "P3 guides follow the routable tools (Headless: sim_bake, no list_proposals; Review: no sim_bake)" );
			for( const char* g : { "set_reference_image", "imagine_scene", "compare_to_reference" } )
				Check( head.count( std::string( "rise://tools/" ) + g ) == 1 && rev.count( std::string( "rise://tools/" ) + g ) == 0,
				       std::string( "93-P3 the " ) + g + " guide is served to Headless and not to GuiReview" );
			Check( rev.count( "rise://tools/list_proposals" ) == 1 && rev.count( "rise://tools/add_wear" ) == 0 && rev.count( "rise://tools/propose_patch" ) == 1,
			       "P3 GuiReview lists list_proposals and propose_patch but not add_wear" );
			Check( inp.count( "rise://tools/list_proposals" ) == 1 && inp.count( "rise://tools/add_wear" ) == 1, "P3 InProcess lists every guide" );
			JsonValue env = resRead( rid, "rise://tools/list_proposals" ); ++rid;
			Check( env.has( "error" ) && env.get( "error" ).get( "code" ).asNumber() == -32602, "P3 reading a hidden tool's guide is -32602" );
			env = resRead( rid, "rise://skills/tool:render" ); ++rid;
			Check( env.has( "error" ) && env.get( "error" ).get( "code" ).asNumber() == -32602, "P3 there is no rise://skills/tool:<verb> alias" );
		}

		// prompts
		{
			JsonValue env = ParseResponse( a.HandleLine( Req( rid, "prompts/list", JsonValue::MakeObject() ) ), rid ); ++rid;
			const JsonValue& pl = env.get( "result" ).get( "prompts" );
			Check( pl.size() == 2 && pl.at( 0 ).get( "name" ).asString() == "rise_build_scene" && pl.at( 1 ).get( "name" ).asString() == "rise_review_render",
			       "S5 prompts/list names the two prompts" );
			Check( pl.at( 0 ).get( "arguments" ).size() == 1 && pl.at( 0 ).get( "arguments" ).at( 0 ).get( "name" ).asString() == "description" &&
			       pl.at( 0 ).get( "arguments" ).at( 0 ).get( "required" ).asBool( false ) && pl.at( 1 ).get( "arguments" ).size() == 0,
			       "S5 rise_build_scene takes a required description; rise_review_render takes none" );
		}
		auto promptGet = [&]( int id, const std::string& name, const JsonValue& args, bool withArgs ) {
			JsonValue p = JsonValue::MakeObject();
			p.set( "name", JsonValue::MakeString( name ) );
			if( withArgs ) p.set( "arguments", args );
			return ParseResponse( a.HandleLine( Req( id, "prompts/get", p ) ), id );
		};
		{
			JsonValue args = JsonValue::MakeObject();
			args.set( "description", JsonValue::MakeString( "a lighthouse" ) );
			JsonValue env = promptGet( rid++, "rise_build_scene", args, true );
			const std::string txt = env.get( "result" ).get( "messages" ).at( 0 ).get( "content" ).get( "text" ).asString();
			Check( !env.has( "error" ) && env.get( "result" ).get( "messages" ).at( 0 ).get( "role" ).asString() == "user" &&
			       txt.find( "a lighthouse" ) != std::string::npos && txt.find( "base-centre" ) != std::string::npos &&
			       txt.find( "<element>_" ) != std::string::npos && txt.find( "local frame" ) != std::string::npos,
			       "S5 rise_build_scene carries the description and the clean-room recipe (local frame, base at origin, <element>_ prefix)" );

			JsonValue none = JsonValue::MakeObject();
			Check( promptGet( rid++, "rise_build_scene", none, true ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 rise_build_scene without a description is -32602" );
			Check( promptGet( rid++, "rise_build_scene", none, false ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 rise_build_scene with no arguments object is -32602" );
			JsonValue num = JsonValue::MakeObject(); num.set( "description", JsonValue::MakeNumber( 5 ) );
			Check( promptGet( rid++, "rise_build_scene", num, true ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 a non-string description is -32602" );
			JsonValue blank = JsonValue::MakeObject(); blank.set( "description", JsonValue::MakeString( "  \n " ) );
			Check( promptGet( rid++, "rise_build_scene", blank, true ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 a blank description is -32602" );
			JsonValue huge = JsonValue::MakeObject(); huge.set( "description", JsonValue::MakeString( std::string( 2001, 'x' ) ) );
			Check( promptGet( rid++, "rise_build_scene", huge, true ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 an over-long description is -32602" );
			JsonValue extra = JsonValue::MakeObject(); extra.set( "description", JsonValue::MakeString( "x" ) ); extra.set( "bogus", JsonValue::MakeString( "y" ) );
			Check( promptGet( rid++, "rise_build_scene", extra, true ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 an unknown argument is -32602" );
			Check( promptGet( rid++, "no_such_prompt", none, true ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 an unknown prompt is -32602" );

			// P2-3: the recipe follows what the session can do.
			{
				auto build = [&]( McpSessionClass cls, AgentAutonomy aut ) {
					AgentMcpAdapter x( nullptr, aut, cls );
					JsonValue p = JsonValue::MakeObject();
					p.set( "name", JsonValue::MakeString( "rise_build_scene" ) );
					p.set( "arguments", args );
					JsonValue e = ParseResponse( x.HandleLine( Req( 9991, "prompts/get", p ) ), 9991 );
					return e.get( "result" ).get( "messages" ).at( 0 ).get( "content" ).get( "text" ).asString();
				};
				const std::string commit = build( McpSessionClass::Headless, AgentAutonomy::Commit );
				const std::string read   = build( McpSessionClass::Headless, AgentAutonomy::Read );
				const std::string hprop  = build( McpSessionClass::Headless, AgentAutonomy::Propose );
				const std::string review = build( McpSessionClass::GuiReview, AgentAutonomy::Propose );
				// Doc 93 P4: the plan and the five passes are the recommended route for a session that
				// commits, offered as such, and no posture without them hears of them.  No longer than the
				// recipe it replaced, which was 1,851 bytes here (2,078 for the window).
				for( const char* v : { "file_build_plan", "build_element", "finish_element", "place_element", "light_scene",
				                       "populate_scene", "environment_scene", "frame_scene" } )
					for( const std::string* t : { &commit, &read, &hprop, &review } )
						Check( ( t->find( v ) != std::string::npos ) == ( t == &commit ), std::string( "P4 only the Commit recipe names " ) + v );
				for( const std::string* t : { &commit, &read, &hprop, &review } )
					Check( t->find( "its props)" ) != std::string::npos && t->find( "its props, the ground" ) == std::string::npos && t->find( "ground" ) != std::string::npos,
					       "P4 the ground is added to the whole scene, not declared as an element that may hold no ground" );
				Check( commit.find( "Nothing enforces it" ) != std::string::npos, "P4 the recipe says it is optional" );
				Check( commit.size() <= 1851, "P4 the Commit recipe is no longer than before (" + std::to_string( commit.size() ) + ")" );
				std::printf( "    rise_build_scene: Commit %zu, Read %zu, Headless/Propose %zu, Review %zu bytes\n",
				             commit.size(), read.size(), hprop.size(), review.size() );
				Check( commit.find( "revert_to_revision" ) != std::string::npos && commit.find( "insert_chunks" ) != std::string::npos &&
				       commit.find( "propose_patch" ) != std::string::npos && commit.find( "`position`" ) != std::string::npos,
				       "P2 the Commit recipe names insert_chunks, revert_to_revision and propose_patch on `position`" );
				for( const std::string* t : { &read, &hprop } ) {
					Check( t->find( "revert_to_revision" ) == std::string::npos && t->find( "cannot edit" ) != std::string::npos &&
					       t->find( "Do not call insert_chunks" ) != std::string::npos && t->find( "base-centre" ) != std::string::npos,
					       "P2 a read-only recipe (Read, Headless+Propose) says it cannot edit, offers no editing or revert verbs, keeps the clean-room rules" );
				}
				const std::string guiRead = build( McpSessionClass::GuiFull, AgentAutonomy::Read );
				Check( read.find( "--agent-autonomy=commit" ) != std::string::npos && guiRead.find( "--agent-autonomy" ) == std::string::npos &&
				       guiRead.find( "Harness access" ) != std::string::npos, "P3 the read-only recipe points a GUI session at Harness access, a headless one at --agent-autonomy" );
				Check( review.find( "STAGED" ) != std::string::npos && review.find( "revert_to_revision" ) == std::string::npos &&
				       review.find( "insert_chunks" ) != std::string::npos, "P2 the review recipe stages proposals and has no revert" );
				// Doc 92 S9: the GuiFull recipe says its edits are live undo steps in the user's window.
				const std::string full = build( McpSessionClass::GuiFull, AgentAutonomy::Commit );
				std::printf( "    rise_build_scene: GuiFull %zu bytes\n", full.size() );
				Check( full.size() <= 2078, "P4 nor the window's (" + std::to_string( full.size() ) + ")" );
				Check( full.find( "undo stack" ) != std::string::npos && commit.find( "undo stack" ) == std::string::npos &&
				       full.find( "insert_chunks" ) != std::string::npos,
				       "S9 the GuiFull recipe says each edit is a live undo step in the user's window (headless's does not)" );
			}

			JsonValue rv = promptGet( rid++, "rise_review_render", none, false );
			Check( !rv.has( "error" ) && rv.get( "result" ).get( "messages" ).at( 0 ).get( "content" ).get( "text" ).asString().find( "render" ) != std::string::npos,
			       "S5 rise_review_render works with no arguments" );
			Check( promptGet( rid++, "rise_review_render", args, true ).get( "error" ).get( "code" ).asNumber() == -32602, "S5 rise_review_render refuses arguments" );
		}
	}

	//----------------------------------------------------------------------
	// S7 (doc 92): every non-InProcess class is ARMED for output-path
	// containment by the adapter's constructor; InProcess is not.  The same
	// insert_chunk is refused on Headless / GuiFull and lands on InProcess.
	//----------------------------------------------------------------------
	std::printf( "[S7] the adapter arms output-path containment for non-InProcess classes only\n" );
	{
		JsonValue args = JsonValue::MakeObject();
		args.set( "chunkText", JsonValue::MakeString( "simulation_cache\n{\n\tname s7\n\tcache /tmp/rise_s7_mcp\n}\n" ) );
		const McpSessionClass classes[] = { McpSessionClass::Headless, McpSessionClass::GuiFull, McpSessionClass::InProcess };
		double id = 8100;
		for( const McpSessionClass cls : classes ) {
			const bool expectRefused = cls != McpSessionClass::InProcess;
			const std::string label = cls == McpSessionClass::Headless ? "Headless" : cls == McpSessionClass::GuiFull ? "GuiFull" : "InProcess";
			std::unique_ptr<AgentSession> s = AgentSession::LoadFromFile( scenePath );
			Check( s != nullptr, "S7 " + label + ": the fixture loads" );
			if( !s ) continue;
			AgentMcpAdapter a( std::move( s ), AgentAutonomy::Commit, cls );
			id += 1;
			JsonValue env = ParseResponse( a.HandleLine( ReqToolCall( id, "insert_chunk", args ) ), id );
			const std::string text = env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString();
			if( expectRefused )
				Check( text.find( "\"applied\":false" ) != std::string::npos && text.find( "is not an output location an external session may" ) != std::string::npos,
				       "S7 " + label + ": insert_chunk with `cache /tmp/...` is refused (" + text.substr( 0, 200 ) + ")" );
			else
				Check( text.find( "\"applied\":true" ) != std::string::npos,
				       "S7 InProcess control: the same insert applies exactly as before (" + text.substr( 0, 200 ) + ")" );
			// A contained cache lands in every class.
			JsonValue ok = JsonValue::MakeObject();
			ok.set( "chunkText", JsonValue::MakeString( "simulation_cache\n{\n\tname s7ok\n\tcache caches/s7ok\n}\n" ) );
			id += 1;
			JsonValue env2 = ParseResponse( a.HandleLine( ReqToolCall( id, "insert_chunk", ok ) ), id );
			const std::string text2 = env2.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString();
			Check( text2.find( "\"applied\":true" ) != std::string::npos,
			       "S7 " + label + ": a relative cache under the scene directory applies (" + text2.substr( 0, 200 ) + ")" );
		}
	}

#ifndef _WIN32
	TestP3ImageFiles();
#endif

	//----------------------------------------------------------------------
	// No-head bootstrap: an AgentMcpAdapter constructed with a NULL
	// session still speaks valid MCP (initialize/tools/list work; a
	// session-backed tools/call reports a TOOL-EXECUTION error, not a
	// protocol crash).
	//----------------------------------------------------------------------
	std::printf( "[no-head bootstrap] MCP adapter with a NULL session\n" );
	{
		std::unique_ptr<AgentSession> nullSession;
		AgentMcpAdapter nohead( std::move( nullSession ), RISE::Agent::AgentAutonomy::Commit, RISE::Agent::McpSessionClass::InProcess );

		const std::string initResp = nohead.HandleLine( Req( 40, "initialize", JsonValue::MakeObject() ) );
		JsonValue initEnv = ParseResponse( initResp, 40 );
		Check( !initEnv.has( "error" ), "no-head initialize still succeeds" );

		const std::string listResp = nohead.HandleLine( Req( 41, "tools/list", JsonValue::MakeObject() ) );
		JsonValue listEnv = ParseResponse( listResp, 41 );
		Check( listEnv.get( "result" ).get( "tools" ).size() == 58, "no-head tools/list still lists all 58 tools" );

		// A stateless tool (read_schema) works with no head.
		{
			JsonValue args = JsonValue::MakeObject();
			args.set( "keyword", JsonValue::MakeString( "sphere_geometry" ) );
			const std::string resp = nohead.HandleLine( ReqToolCall( 42, "read_schema", args ) );
			JsonValue env = ParseResponse( resp, 42 );
			Check( !env.has( "error" ), "no-head tools/call(read_schema) is a JSON-RPC success" );
			Check( !env.get( "result" ).get( "isError" ).asBool( true ),
			       "no-head tools/call(read_schema) isError == false (stateless tool works with no head)" );
		}

		// A head-backed tool (render) reports a TOOL-EXECUTION error
		// (isError:true), not a protocol crash.
		{
			const std::string resp = nohead.HandleLine( ReqToolCall( 43, "render", JsonValue::MakeObject() ) );
			JsonValue env = ParseResponse( resp, 43 );
			Check( !env.has( "error" ), "no-head tools/call(render) is still a JSON-RPC SUCCESS envelope" );
			Check( env.get( "result" ).get( "isError" ).asBool( false ) == true,
			       "no-head tools/call(render) isError == true (head required, reported as a tool error)" );
		}
	}

	std::printf( "=== AgentMcpAdapterTest: %d passed, %d failed ===\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}
