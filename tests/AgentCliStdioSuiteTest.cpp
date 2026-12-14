//////////////////////////////////////////////////////////////////////
//
//  AgentCliStdioSuiteTest.cpp
//  Consolidated agent CLI stdio and MCP stdio smoke tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Agent/Json.h"
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>
#include "TestTempDir.h"

// ============================================================================
//  Sub-suite: AgentStdioSmokeTest (from AgentStdioSmokeTest.cpp)
// ============================================================================
namespace Suite_AgentStdioSmokeTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentStdioSmokeTest.cpp - Facet 5 (agentic surface) slice 0c: the
//    CLI-transport regression guard for clean stdout.
//
//  The in-process AgentFirstSliceTest drives AgentRpcDispatcher directly,
//  so it CANNOT catch stdout poisoning -- the banner, the RISE_MEDIA_PATH
//  warning, and the GlobalLog console sink only touch stdout in the REAL
//  `rise` process.  This test spawns the ACTUAL `./bin/rise --agent-stdio
//  <scene>` binary (fork + two pipes + execl), pipes two JSON-RPC request
//  lines to its stdin, and asserts on its stdout:
//
//    * the FIRST stdout line parses as a valid JSON-RPC 2.0 envelope --
//      i.e. NOT the ASCII banner, NOT the RISE_MEDIA_PATH warning, NOT a
//      GlobalLog line.  (This is exactly what a stdout-poisoning bug would
//      break: a client reads the banner as its first "frame".)
//    * each of the two response lines parses and carries the matching id.
//    * the child exits 0 on stdin EOF.
//
//  The child's stderr is redirected to /dev/null so ONLY stdout is judged
//  (warnings/events legitimately go to stderr in agent mode).  One of the
//  two requests is a `render` (which emits eLog_Event during a render), so
//  the test proves stdout stays clean across a scene LOAD *and* a render.
//
//  POSIX-only (fork/pipe/execl).  On Windows the whole body compiles to a
//  trivial pass -- run_all_tests.ps1 is a separate harness.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Agent;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

#ifndef _WIN32

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

// The same inline native-v7 scene the in-process test uses (kept tiny: 4
// spp, 16x16, OIDN off), written to a temp path so the child can load it
// with NO RISE_MEDIA_PATH.
static const char* const kScene =
	"RISE ASCII SCENE 7\n"
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
	"film\n{\n\twidth 16\n\theight 16\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.5 0.5 0.5\n}\n\n"
	"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
	"sphere_geometry\n{\n\tname sph\n\tradius 0.8\n}\n\n"
	"standard_object\n{\n\tname obj_sph\n\tgeometry sph\n\tmaterial mat_diffuse\n}\n";

// Split the child's stdout blob into newline-delimited lines.
static void SplitLines( const std::string& blob, std::vector<std::string>& out )
{
	std::string cur;
	for( char c : blob ) {
		if( c == '\n' ) { out.push_back( cur ); cur.clear(); }
		else cur += c;
	}
	if( !cur.empty() ) out.push_back( cur );
}

int Run()
{
	std::printf( "=== AgentStdioSmokeTest (Facet 5 slice 0c: real CLI stdout is clean) ===\n" );

	// The binary is invoked relative to the test's cwd (run_all_tests.sh runs
	// from the repo root, so ./bin/rise resolves).  A missing binary is a HARD
	// FAIL, not a silent skip -- skipping would mask the very bug this guards.
	const char* kBin = "./bin/rise";
	{
		std::ifstream probe( kBin, std::ios::binary );
		Check( probe.good(), std::string( "rise binary exists at " ) + kBin );
		if( !probe.good() ) {
			std::printf( "  (build the CLI with `make -C build/make/rise all` before running this test)\n" );
			std::printf( "=== AgentStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
			return 1;
		}
	}

	// Write the scene to a temp path.
	std::string scenePath;
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		scenePath = dir + "rise_agent_stdio_smoke.RISEscene";
		std::ofstream f( scenePath.c_str(), std::ios::binary );
		Check( (bool)f, "wrote the smoke scene to a temp file" );
		f << kScene;
		f.close();
	}

	// Two request lines: read_document (proves stdout is clean across a scene
	// LOAD, the load-emits-log case) + render (emits eLog_Event -> the stronger
	// check that a render's logging does not leak to stdout).
	const std::string requests =
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"read_document\",\"params\":{}}\n"
		"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"render\",\"params\":{}}\n";

	int inPipe[2]  = { -1, -1 };   // parent writes -> child stdin
	int outPipe[2] = { -1, -1 };   // child stdout -> parent reads
	Check( pipe( inPipe ) == 0, "created stdin pipe" );
	Check( pipe( outPipe ) == 0, "created stdout pipe" );
	if( inPipe[0] < 0 || outPipe[0] < 0 ) {
		std::printf( "=== AgentStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
		return 1;
	}

	const pid_t pid = fork();
	Check( pid >= 0, "fork() succeeded" );
	if( pid < 0 ) {
		std::printf( "=== AgentStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
		return 1;
	}

	if( pid == 0 ) {
		// ---- child ----
		dup2( inPipe[0], STDIN_FILENO );
		dup2( outPipe[1], STDOUT_FILENO );
		// Redirect stderr to /dev/null so ONLY stdout is judged.
		const int devnull = open( "/dev/null", O_WRONLY );
		if( devnull >= 0 ) dup2( devnull, STDERR_FILENO );
		close( inPipe[0] );  close( inPipe[1] );
		close( outPipe[0] ); close( outPipe[1] );
		if( devnull >= 0 ) close( devnull );
		// Ensure RISE_MEDIA_PATH is unset so we exercise the no-media path.
		unsetenv( "RISE_MEDIA_PATH" );
		execl( kBin, kBin, "--agent-stdio", scenePath.c_str(), (char*)nullptr );
		// execl only returns on failure.
		_exit( 127 );
	}

	// ---- parent ----
	close( inPipe[0] );
	close( outPipe[1] );

	// Write the requests, then close stdin to signal EOF (clean exit).
	const ssize_t wrote = write( inPipe[1], requests.data(), requests.size() );
	Check( wrote == (ssize_t)requests.size(), "wrote both request lines to child stdin" );
	close( inPipe[1] );

	// Drain the child's stdout to EOF.
	std::string stdoutBlob;
	{
		char buf[4096];
		ssize_t n;
		while( ( n = read( outPipe[0], buf, sizeof( buf ) ) ) > 0 )
			stdoutBlob.append( buf, (size_t)n );
	}
	close( outPipe[0] );

	// Reap the child and check its exit status.
	int status = 0;
	waitpid( pid, &status, 0 );
	Check( WIFEXITED( status ) && WEXITSTATUS( status ) == 0,
	       "child exited 0 on stdin EOF" );

	// Split stdout into lines and assert cleanliness.
	std::vector<std::string> lines;
	SplitLines( stdoutBlob, lines );
	Check( lines.size() >= 2, "child emitted at least 2 stdout lines (one per request)" );

	// (1) The FIRST stdout line must be a valid JSON-RPC envelope -- NOT the
	// banner, NOT the warning, NOT a log line.  This is what a stdout-poison
	// bug would break.
	if( !lines.empty() ) {
		JsonValue env; std::string err;
		const bool ok = JsonParse( lines[0], env, err );
		Check( ok, "FIRST stdout line parses as JSON (no banner/warning/log ahead of it)" );
		Check( ok && env.isObject() && env.get( "jsonrpc" ).asString() == "2.0",
		       "FIRST stdout line is a JSON-RPC 2.0 envelope (stdout is clean from byte 0)" );
		Check( ok && env.get( "id" ).asNumber( -999 ) == 1.0,
		       "FIRST response echoes id==1 (read_document)" );
	}

	// (2) The second response line parses and carries id==2 (render).
	if( lines.size() >= 2 ) {
		JsonValue env; std::string err;
		const bool ok = JsonParse( lines[1], env, err );
		Check( ok, "SECOND stdout line parses as JSON" );
		Check( ok && env.get( "id" ).asNumber( -999 ) == 2.0,
		       "SECOND response echoes id==2 (render)" );
	}

	std::remove( scenePath.c_str() );

	std::printf( "=== AgentStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

#else  // _WIN32

int Run()
{
	std::printf( "=== AgentStdioSmokeTest: POSIX-only (fork/pipe/execl); trivially passing on Windows ===\n" );
	(void)g_pass; (void)g_fail;
	return 0;
}

#endif

} // namespace Suite_AgentStdioSmokeTest

// ============================================================================
//  Sub-suite: AgentMcpStdioSmokeTest (from AgentMcpStdioSmokeTest.cpp)
// ============================================================================
namespace Suite_AgentMcpStdioSmokeTest {
//////////////////////////////////////////////////////////////////////
//
//  AgentMcpStdioSmokeTest.cpp - Secure-MCP slice 1: the CLI-transport
//    regression guard for `rise --agent-stdio --mcp <scene>`.
//
//  Mirrors AgentStdioSmokeTest.cpp's fork/pipe/execl pattern exactly, but
//  drives the MCP envelope instead of raw JSON-RPC: spawns the ACTUAL
//  `./bin/rise --agent-stdio --mcp <scene>` binary, pipes
//  initialize -> notifications/initialized -> tools/list -> one
//  tools/call through its stdin, and asserts on its stdout:
//
//    * the FIRST stdout line parses as a valid JSON-RPC 2.0 envelope
//      (NOT the banner / RISE_MEDIA_PATH warning / a GlobalLog line) --
//      same stdout-poisoning guard as the raw-JSON-RPC smoke test.
//    * the initialize response carries the expected id and a
//      protocolVersion/capabilities/serverInfo shape.
//    * notifications/initialized produces NO stdout line at all (the
//      line count check below accounts for exactly 3 response lines for
//      4 REQUEST lines sent -- the notification is the one with no
//      response).
//    * tools/list lists the 29 tools.
//    * the tools/call response carries the matching id.
//    * the child exits 0 on stdin EOF.
//
//  The child's stderr is redirected to /dev/null so ONLY stdout is
//  judged.  POSIX-only (fork/pipe/execl); on Windows the whole body
//  compiles to a trivial pass, matching AgentStdioSmokeTest.cpp.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Agent;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

#ifndef _WIN32

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

#include <sys/stat.h>   // doc 92 S8: mkdir for the empty record directory

// Same tiny inline native-v7 scene the raw-JSON-RPC stdio smoke test uses.
static const char* const kScene =
	"RISE ASCII SCENE 7\n"
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
	"film\n{\n\twidth 16\n\theight 16\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.5 0.5 0.5\n}\n\n"
	"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
	"sphere_geometry\n{\n\tname sph\n\tradius 0.8\n}\n\n"
	"standard_object\n{\n\tname obj_sph\n\tgeometry sph\n\tmaterial mat_diffuse\n}\n";

static void SplitLines( const std::string& blob, std::vector<std::string>& out )
{
	std::string cur;
	for( char c : blob ) {
		if( c == '\n' ) { out.push_back( cur ); cur.clear(); }
		else cur += c;
	}
	if( !cur.empty() ) out.push_back( cur );
}

// S2 (doc 92): spawn the real binary with `args`, feed it `requests`, return its
// stdout lines.  The child keeps the PROCESS-DEFAULT build-plan gate (ON).
static bool SpawnRise( const char* kBin, const std::vector<std::string>& args,
                       const std::string& requests, std::vector<std::string>& outLines, int& exitCode )
{
	int inPipe[2] = { -1, -1 }, outPipe[2] = { -1, -1 };
	if( pipe( inPipe ) != 0 || pipe( outPipe ) != 0 ) return false;
	const pid_t pid = fork();
	if( pid < 0 ) return false;
	if( pid == 0 ) {
		dup2( inPipe[0], STDIN_FILENO );
		dup2( outPipe[1], STDOUT_FILENO );
		const int devnull = open( "/dev/null", O_WRONLY );
		if( devnull >= 0 ) dup2( devnull, STDERR_FILENO );
		close( inPipe[0] );  close( inPipe[1] );
		close( outPipe[0] ); close( outPipe[1] );
		if( devnull >= 0 ) close( devnull );
		unsetenv( "RISE_MEDIA_PATH" );
		std::vector<char*> argv;
		argv.push_back( const_cast<char*>( kBin ) );
		for( const std::string& a : args ) argv.push_back( const_cast<char*>( a.c_str() ) );
		argv.push_back( nullptr );
		execv( kBin, argv.data() );
		_exit( 127 );
	}
	close( inPipe[0] );
	close( outPipe[1] );
	const ssize_t wrote = write( inPipe[1], requests.data(), requests.size() );
	(void)wrote;
	close( inPipe[1] );
	std::string blob;
	char buf[4096];
	ssize_t n;
	while( ( n = read( outPipe[0], buf, sizeof( buf ) ) ) > 0 ) blob.append( buf, (size_t)n );
	close( outPipe[0] );
	int status = 0;
	waitpid( pid, &status, 0 );
	exitCode = WIFEXITED( status ) ? WEXITSTATUS( status ) : -1;
	SplitLines( blob, outLines );
	return true;
}

// S2 (doc 92): headless MCP sessions pin REFINING; raw --agent-stdio does not.
static void RunS2StarterChecks( const char* kBin )
{
	const std::string starter = "scenes/Templates/empty_starter.RISEscene";
	const std::string insertText = "sphere_geometry\\n{\\n\\tname s2_sph\\n\\tradius 0.5\\n}\\n";
	const std::string mcpInit =
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{}}}\n"
		"{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
	const std::string mcpInsert = mcpInit +
		"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"insert_chunk\",\"arguments\":{\"chunkText\":\"" + insertText + "\"}}}\n";

	// (a) --agent-stdio --mcp with commit autonomy: the insert lands, no file_build_plan.
	{
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, { "--agent-stdio", "--mcp", "--agent-autonomy=commit", starter }, mcpInsert, lines, rc );
		Check( ran && rc == 0 && lines.size() == 2, "S2 --agent-stdio --mcp on empty_starter answers initialize + insert_chunk" );
		if( lines.size() == 2 ) {
			Check( lines[1].find( "file_build_plan" ) == std::string::npos,
			       "S2 headless MCP insert_chunk is NOT refused with the build-plan text" );
			Check( lines[1].find( "\"isError\":false" ) != std::string::npos &&
			       lines[1].find( "applied\\\":true" ) != std::string::npos,
			       "S2 headless MCP insert_chunk{sphere_geometry} on empty_starter applies" );
		}
	}
	// (b) raw --agent-stdio (no --mcp): UNCHANGED -- the build-plan gate still refuses.
	{
		const std::string raw =
			"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"insert_chunk\",\"params\":{\"chunkText\":\"" + insertText + "\"}}\n";
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, { "--agent-stdio", "--agent-autonomy=commit", starter }, raw, lines, rc );
		Check( ran && rc == 0 && lines.size() == 1, "S2 raw --agent-stdio on empty_starter answers insert_chunk" );
		if( lines.size() == 1 )
			Check( lines[0].find( "file_build_plan" ) != std::string::npos,
			       "S2 raw --agent-stdio (no --mcp) is UNCHANGED: insert_chunk still refused naming file_build_plan" );
	}
}

// Doc 92 S8: the `rise mcp` subcommand (headless --scene, and proxy mode
// with no RISE window), through the REAL binary.
static void RunS8McpSubcommandChecks( const char* kBin )
{
	const std::string starter = "scenes/Templates/empty_starter.RISEscene";
	const std::string insertText = "sphere_geometry\\n{\\n\\tname s8_sph\\n\\tradius 0.5\\n}\\n";
	const std::string init =
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{}}}\n"
		"{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
	const std::string insert = init +
		"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"insert_chunk\",\"arguments\":{\"chunkText\":\"" + insertText + "\"}}}\n";

	// (a) `rise mcp --scene <file>`: clean stdout, Headless instructions, commits by default.
	{
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, { "mcp", "--scene", starter }, insert, lines, rc );
		Check( ran && rc == 0 && lines.size() == 2, "S8 `rise mcp --scene` answers initialize + insert_chunk and exits 0" );
		if( lines.size() == 2 ) {
			JsonValue env; std::string err;
			Check( JsonParse( lines[0], env, err ) && env.get( "id" ).asNumber( -1 ) == 1.0 &&
			       env.get( "result" ).get( "instructions" ).asString().find( "headless" ) != std::string::npos,
			       "S8 `rise mcp --scene`: the first stdout line is the initialize response (Headless class)" );
			Check( lines[1].find( "\"isError\":false" ) != std::string::npos && lines[1].find( "applied\\\":true" ) != std::string::npos,
			       "S8 `rise mcp --scene` commits by default: insert_chunk applies" );
		}
	}
	// (a2) `rise mcp --new <file>` is headless too: a render, which logs, leaves stdout to the protocol.
	for( const bool joined : { false, true } ) {
		std::string file = RISE::TestSupport::ScratchBaseDir();
		if( !file.empty() && file.back() != '/' ) file += '/';
		file += "rise_cli_new_" + std::to_string( (long)getpid() ) + ( joined ? "b" : "a" ) + ".RISEscene";
		std::remove( file.c_str() );
		const std::string req = insert +
			"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"render\",\"arguments\":{\"width\":32,\"height\":24,\"samples\":1}}}\n";
		std::vector<std::string> args = { "mcp" };
		if( joined ) args.push_back( "--new=" + file ); else { args.push_back( "--new" ); args.push_back( file ); }
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, args, req, lines, rc );
		std::remove( file.c_str() );
		std::string stray;
		for( const std::string& l : lines ) { JsonValue env; std::string err; if( !JsonParse( l, env, err ) && stray.empty() ) stray = l; }
		Check( ran && rc == 0 && lines.size() == 3 && stray.empty(),
		       std::string( "`rise mcp --new" ) + ( joined ? "=" : " " ) + "<file>` with a render writes protocol frames only (" +
		       std::to_string( lines.size() ) + " lines; first stray: " + stray.substr( 0, 120 ) + ")" );
	}
	// (b) --read-only refuses the same insert.
	{
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, { "mcp", "--scene", starter, "--read-only" }, insert, lines, rc );
		Check( ran && rc == 0 && lines.size() == 2 && lines[1].find( "\"isError\":true" ) != std::string::npos,
		       "S8 `rise mcp --scene --read-only` refuses insert_chunk" );
		Check( lines.size() == 2 && lines[1].find( "relaunch without --read-only" ) != std::string::npos &&
		       lines[1].find( "--agent-autonomy=commit" ) == std::string::npos,
		       "S12 `rise mcp --read-only` refusal says to relaunch without --read-only, not the --agent-stdio flag" );
	}
	// (b2) `--agent-stdio --mcp` (default Read) keeps the --agent-autonomy wording.
	{
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, { "--agent-stdio", "--mcp", starter }, insert, lines, rc );
		Check( ran && lines.size() == 2 && lines[1].find( "relaunch with --agent-autonomy=commit" ) != std::string::npos &&
		       lines[1].find( "--read-only" ) == std::string::npos,
		       "S12 `--agent-stdio --mcp` Read refusal still says relaunch with --agent-autonomy=commit" );
	}
	// (c) a bad argument exits 2 with nothing on stdout.
	{
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, { "mcp", "--bogus" }, "", lines, rc );
		Check( ran && rc == 2 && lines.empty(), "S8 `rise mcp --bogus` exits 2 and writes nothing to stdout" );
	}
	// (d) proxy mode with no RISE window (an empty private record directory).
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		dir += "rise_s8_cli_records_" + std::to_string( (long)getpid() );
		mkdir( dir.c_str(), 0700 );
		setenv( "RISE_HARNESS_DIR", dir.c_str(), 1 );
		const std::string req = init +
			"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"read_document\",\"arguments\":{}}}\n";
		std::vector<std::string> lines; int rc = -1;
		const bool ran = SpawnRise( kBin, { "mcp" }, req, lines, rc );
		unsetenv( "RISE_HARNESS_DIR" );
		rmdir( dir.c_str() );
		Check( ran && rc == 0 && lines.size() == 2, "S8 `rise mcp` with no window answers initialize + one call" );
		if( lines.size() == 2 ) {
			Check( lines[0].find( "\"listChanged\":true" ) != std::string::npos,
			       "S8 `rise mcp` waiting mode answers initialize locally (tools.listChanged)" );
			Check( lines[1].find( "\"isError\":true" ) != std::string::npos &&
			       lines[1].find( "Open RISE, then Settings" ) != std::string::npos,
			       "S8 `rise mcp` waiting mode: a tool call returns 'Open RISE, then Settings -> Harness access.'" );
		}
	}
}

int Run()
{
	std::printf( "=== AgentMcpStdioSmokeTest (Secure-MCP slice 1: real CLI --mcp stdout is clean) ===\n" );

	const char* kBin = "./bin/rise";
	{
		std::ifstream probe( kBin, std::ios::binary );
		Check( probe.good(), std::string( "rise binary exists at " ) + kBin );
		if( !probe.good() ) {
			std::printf( "  (build the CLI with `make -C build/make/rise all` before running this test)\n" );
			std::printf( "=== AgentMcpStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
			return 1;
		}
	}

	std::string scenePath;
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		scenePath = dir + "rise_agent_mcp_stdio_smoke.RISEscene";
		std::ofstream f( scenePath.c_str(), std::ios::binary );
		Check( (bool)f, "wrote the smoke scene to a temp file" );
		f << kScene;
		f.close();
	}

	// Four request lines: initialize, notifications/initialized (a TRUE
	// notification -- no "id" field at all, so it must produce NO response
	// line), tools/list, and one tools/call (read_document -- cheap,
	// exercises the wrapped-dispatcher round trip without a render).
	const std::string requests =
		"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{}}}\n"
		"{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\",\"params\":{}}\n"
		"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}\n"
		"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"read_document\",\"arguments\":{}}}\n";

	int inPipe[2]  = { -1, -1 };
	int outPipe[2] = { -1, -1 };
	Check( pipe( inPipe ) == 0, "created stdin pipe" );
	Check( pipe( outPipe ) == 0, "created stdout pipe" );
	if( inPipe[0] < 0 || outPipe[0] < 0 ) {
		std::printf( "=== AgentMcpStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
		return 1;
	}

	const pid_t pid = fork();
	Check( pid >= 0, "fork() succeeded" );
	if( pid < 0 ) {
		std::printf( "=== AgentMcpStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
		return 1;
	}

	if( pid == 0 ) {
		// ---- child ----
		dup2( inPipe[0], STDIN_FILENO );
		dup2( outPipe[1], STDOUT_FILENO );
		const int devnull = open( "/dev/null", O_WRONLY );
		if( devnull >= 0 ) dup2( devnull, STDERR_FILENO );
		close( inPipe[0] );  close( inPipe[1] );
		close( outPipe[0] ); close( outPipe[1] );
		if( devnull >= 0 ) close( devnull );
		unsetenv( "RISE_MEDIA_PATH" );
		execl( kBin, kBin, "--agent-stdio", "--mcp", scenePath.c_str(), (char*)nullptr );
		_exit( 127 );
	}

	// ---- parent ----
	close( inPipe[0] );
	close( outPipe[1] );

	const ssize_t wrote = write( inPipe[1], requests.data(), requests.size() );
	Check( wrote == (ssize_t)requests.size(), "wrote all 4 request lines to child stdin" );
	close( inPipe[1] );

	std::string stdoutBlob;
	{
		char buf[4096];
		ssize_t n;
		while( ( n = read( outPipe[0], buf, sizeof( buf ) ) ) > 0 )
			stdoutBlob.append( buf, (size_t)n );
	}
	close( outPipe[0] );

	int status = 0;
	waitpid( pid, &status, 0 );
	Check( WIFEXITED( status ) && WEXITSTATUS( status ) == 0,
	       "child exited 0 on stdin EOF" );

	std::vector<std::string> lines;
	SplitLines( stdoutBlob, lines );

	// Exactly 3 response lines for 4 REQUEST lines sent: the notification
	// (notifications/initialized) produces NONE.  This is the key MCP-vs-
	// raw-JSON-RPC behavioural difference this smoke test exists to catch
	// at the REAL CLI/process boundary (the in-process test already covers
	// it against the adapter directly; this proves the stdio LOOP in
	// commandconsole.cpp actually skips writing a line for an empty
	// HandleLine return, rather than emitting a blank line onto the
	// protocol pipe).
	Check( lines.size() == 3,
	       "child emitted EXACTLY 3 stdout lines for 4 requests (the notification produced none)" );

	// (1) The FIRST stdout line must be a valid JSON-RPC envelope -- NOT
	// the banner, NOT the warning, NOT a log line.
	if( !lines.empty() ) {
		JsonValue env; std::string err;
		const bool ok = JsonParse( lines[0], env, err );
		Check( ok, "FIRST stdout line parses as JSON (no banner/warning/log ahead of it)" );
		Check( ok && env.isObject() && env.get( "jsonrpc" ).asString() == "2.0",
		       "FIRST stdout line is a JSON-RPC 2.0 envelope (stdout is clean from byte 0)" );
		Check( ok && env.get( "id" ).asNumber( -999 ) == 1.0,
		       "FIRST response echoes id==1 (initialize)" );
		Check( ok && !env.has( "error" ), "initialize response is a success" );
		Check( ok && env.get( "result" ).get( "protocolVersion" ).asString() == "2025-03-26",
		       "initialize response carries protocolVersion 2025-03-26" );
		Check( ok && env.get( "result" ).get( "serverInfo" ).get( "name" ).asString() == "rise",
		       "initialize response carries serverInfo.name == \"rise\"" );
		{
			const std::string ins = ok ? env.get( "result" ).get( "instructions" ).asString() : std::string();
			Check( !ins.empty() && ins.size() <= 1200 && ins.find( "headless" ) != std::string::npos,
			       "S1 initialize carries the Headless-class instructions (<= 1200 bytes)" );
		}
	}

	// (2) The SECOND response line is tools/list (id==2), NOT the
	// notification (which produced no line at all).
	if( lines.size() >= 2 ) {
		JsonValue env; std::string err;
		const bool ok = JsonParse( lines[1], env, err );
		Check( ok, "SECOND stdout line parses as JSON" );
		Check( ok && env.get( "id" ).asNumber( -999 ) == 2.0,
		       "SECOND response echoes id==2 (tools/list -- the notification in between produced no line)" );
		if( ok ) {
			const JsonValue& tools = env.get( "result" ).get( "tools" );
			Check( tools.isArray() && tools.size() == 58,
			       "tools/list response lists exactly the 58 routable Headless verbs (doc 92 S3's 37 + S10 save_scene/new_scene + the S11 render jobs + doc 93 P2's five clean-room verbs + P3's three image verbs + P1's sim_bake + P4's four staged-build verbs + doc 94's app_state/read_log)" );
			bool hasHidden = false, hasAppState = false;
			for( std::size_t i = 0; tools.isArray() && i < tools.size(); ++i ) {
				const std::string n = tools.at( i ).get( "name" ).asString();
				if( n == "resolve_proposal" || n == "list_proposals" || n == "undo" || n == "redo" || n == "timeline" ) hasHidden = true;
				if( n == "app_state" ) hasAppState = true;
			}
			Check( !hasHidden, "Headless tools/list hides resolve_proposal, list_proposals, undo, redo and timeline" );
			Check( hasAppState, "Headless tools/list lists app_state (doc 94 Q1)" );
		}
	}

	// (3) The THIRD response line is the tools/call (id==3).
	if( lines.size() >= 3 ) {
		JsonValue env; std::string err;
		const bool ok = JsonParse( lines[2], env, err );
		Check( ok, "THIRD stdout line parses as JSON" );
		Check( ok && env.get( "id" ).asNumber( -999 ) == 3.0,
		       "THIRD response echoes id==3 (tools/call)" );
		if( ok ) {
			Check( !env.has( "error" ), "tools/call(read_document) response is a JSON-RPC success" );
			Check( !env.get( "result" ).get( "isError" ).asBool( true ),
			       "tools/call(read_document) response isError == false" );
		}
	}

	std::remove( scenePath.c_str() );

	RunS2StarterChecks( kBin );
	RunS8McpSubcommandChecks( kBin );

	std::printf( "=== AgentMcpStdioSmokeTest: %d passed, %d failed ===\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

#else  // _WIN32

int Run()
{
	std::printf( "=== AgentMcpStdioSmokeTest: POSIX-only (fork/pipe/execl); trivially passing on Windows ===\n" );
	(void)g_pass; (void)g_fail;
	return 0;
}

#endif

} // namespace Suite_AgentMcpStdioSmokeTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "AgentStdioSmokeTest") == 0) {
		++ran;
		std::printf("\n--- [AgentStdioSmokeTest] ---\n");
		const int rc = Suite_AgentStdioSmokeTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentStdioSmokeTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "AgentMcpStdioSmokeTest") == 0) {
		++ran;
		std::printf("\n--- [AgentMcpStdioSmokeTest] ---\n");
		const int rc = Suite_AgentMcpStdioSmokeTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite AgentMcpStdioSmokeTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== AgentCliStdioSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
