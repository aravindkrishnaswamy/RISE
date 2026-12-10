//////////////////////////////////////////////////////////////////////
//
//  AgentExternalEvalTest.cpp - doc 92 S14: measuring an EXTERNAL harness
//    with the existing eval assets.
//
//  Covers:
//    * McpTrajectoryRecorder through AgentMcpAdapter: initialize clientInfo
//      lands on the session record; every tools/call is a `tool` record in
//      the ChatTrajectory schema (same keys the in-app loop writes); errors,
//      head revisions and wire bytes are recorded; no base64 run survives;
//      a bearer token / key handed to the recorder or typed into a call
//      NEVER appears in any emitted line.
//    * GradeScenario (`rise --agent-eval-grade`): a known-good final scene
//      passes, a known-bad one fails its document checkpoint, finalText is
//      n/a, the scene can come from a trajectory's document_snapshot, and a
//      trajectory checkpoint reads the MCP trajectory.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentEvalRunner.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentMcpStdioProxy.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/ChatTrajectory.h"
#include "../src/Library/Agent/Json.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Agent;

static int g_pass = 0, g_fail = 0;
static void Check( bool c, const std::string& w )
{
	if( c ) ++g_pass;
	else { ++g_fail; std::printf( "  FAIL: %s\n", w.c_str() ); }
}

static std::string Join( const std::string& name )
{
	std::string dir = RISE::TestSupport::ScratchBaseDir();
	if( !dir.empty() && dir.back() != '/' ) dir += '/';
	return dir + std::to_string( RISE::TestSupport::CurrentProcessId() ) + "_" + name;
}

static std::string WriteFile( const std::string& name, const std::string& text )
{
	const std::string path = Join( name );
	std::ofstream f( path.c_str(), std::ios::binary );
	f.write( text.data(), static_cast<std::streamsize>( text.size() ) );
	return path;
}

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

static std::string Req( double id, const std::string& method, const JsonValue& params )
{
	JsonValue r = JsonValue::MakeObject();
	r.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	r.set( "id", JsonValue::MakeNumber( id ) );
	r.set( "method", JsonValue::MakeString( method ) );
	r.set( "params", params );
	return JsonSerialize( r );
}

static std::string ReqToolCall( double id, const std::string& tool, const JsonValue& args )
{
	JsonValue p = JsonValue::MakeObject();
	p.set( "name", JsonValue::MakeString( tool ) );
	p.set( "arguments", args );
	return Req( id, "tools/call", p );
}

// The scene param_edit.json carries inline.
static std::string SceneText()
{
	AgentEvalScenario s; std::string err;
	if( !LoadEvalScenario( "evals/scenarios/param_edit.json", s, err ) ) return std::string();
	return s.sceneInline;
}

static std::vector<JsonValue> ParseLines( const std::vector<std::string>& lines )
{
	std::vector<JsonValue> out;
	for( const std::string& l : lines ) {
		JsonValue v; std::string e;
		if( JsonParse( l, v, e ) ) out.push_back( v );
	}
	return out;
}

static const char* const kToken = "tok0123456789abcdef0123456789abcdef";   // stands in for the harness bearer token

int main()
{
	AgentSession::SetBuildPlanGateDefaultEnabled( false );
	std::printf( "=== AgentExternalEvalTest (doc 92 S14) ===\n" );

	const std::string sceneText = SceneText();
	Check( !sceneText.empty(), "param_edit.json carries an inline scene" );
	const std::string scenePath = WriteFile( "s14_scene.RISEscene", sceneText );

	//------------------------------------------------------------------
	// Part A: server-side MCP trajectory.
	//------------------------------------------------------------------
	std::vector<std::string> lines;
	std::string finalDoc;
	uint64_t finalRev = 0;
	{
		std::unique_ptr<AgentSession> session = AgentSession::LoadFromFile( scenePath, AgentAuthority::Owner );
		Check( session != nullptr, "scene loads" );
		if( !session ) return 1;
		AgentSession* raw = session.get();
		AgentMcpAdapter adapter( std::move( session ), AgentAutonomy::Commit, McpSessionClass::Headless );

		ChatTrajectoryConfig cfg;
		cfg.traceId = "s14-test-trace";
		cfg.scenePath = scenePath;
		std::vector<std::string> secrets;
		secrets.push_back( kToken );
		std::shared_ptr<McpTrajectoryRecorder> rec( new McpTrajectoryRecorder(
			[&lines]( const std::string& l ) { lines.push_back( l ); }, cfg, secrets ) );
		adapter.SetTrajectory( rec );

		// initialize with a clientInfo.
		{
			JsonValue p = JsonValue::MakeObject();
			p.set( "protocolVersion", JsonValue::MakeString( "2025-06-18" ) );
			JsonValue ci = JsonValue::MakeObject();
			ci.set( "name", JsonValue::MakeString( "claude-code" ) );
			ci.set( "version", JsonValue::MakeString( "9.9.9" ) );
			p.set( "clientInfo", ci );
			adapter.HandleLine( Req( 1, "initialize", p ) );
		}
		adapter.HandleLine( Req( 2, "tools/list", JsonValue::MakeObject() ) );   // must NOT produce a record

		adapter.HandleLine( ReqToolCall( 3, "read_document", JsonValue::MakeObject() ) );
		{
			JsonValue a = JsonValue::MakeObject();
			a.set( "target", JsonValue::MakeString( "pnt_albedo" ) );
			a.set( "param", JsonValue::MakeString( "color" ) );
			a.set( "value", JsonValue::MakeString( "0.9 0.1 0.1" ) );
			adapter.HandleLine( ReqToolCall( 4, "propose_patch", a ) );
		}
		{   // a tool-execution error that echoes the token back, plus a bearer string and a base64 blob
			JsonValue a = JsonValue::MakeObject();
			a.set( "target", JsonValue::MakeString( std::string( "ghost_" ) + kToken ) );
			a.set( "param", JsonValue::MakeString( std::string( "Bearer " ) + kToken + " sk-abcdefghijklmnop" ) );
			a.set( "value", JsonValue::MakeString( std::string( 4000, 'A' ) ) );
			adapter.HandleLine( ReqToolCall( 5, "propose_patch", a ) );
		}
		adapter.HandleLine( ReqToolCall( 6, "no_such_tool", JsonValue::MakeObject() ) );   // protocol error, still a record
		adapter.HandleLine( ReqToolCall( 7, "propose_patch", JsonValue::MakeObject() ) );   // missing params: a tool-execution error

		finalDoc = raw->ReadDocument();
		finalRev = raw->HeadVersion().revision;
		rec->Finish( "mcp_closed", true, finalDoc, raw->HeadVersion().uuid, finalRev );
		rec->Finish( "mcp_closed", true, finalDoc, 1, 1 );   // idempotent: no second summary
	}

	const std::vector<JsonValue> recs = ParseLines( lines );
	Check( recs.size() == lines.size(), "every emitted trajectory line is valid JSON" );
	std::vector<JsonValue> tools;
	int nSession = 0, nSnapshot = 0, nSummary = 0;
	for( const JsonValue& v : recs ) {
		const std::string rt = v.get( "run_type" ).asString();
		if( rt == "session" ) ++nSession;
		else if( rt == "tool" ) tools.push_back( v );
		else if( rt == "document_snapshot" ) ++nSnapshot;
		else if( rt == "summary" ) ++nSummary;
	}
	Check( nSession == 1 && nSnapshot == 1 && nSummary == 1, "one session, one document_snapshot, one summary (Finish is idempotent)" );
	Check( tools.size() == 5, "tools/call -> 5 tool records (tools/list and initialize add none)" );
	if( tools.size() == 5 && nSession == 1 ) {
		const JsonValue& sess = recs.front();
		Check( sess.get( "run_type" ).asString() == "session", "the session record comes first" );
		Check( sess.get( "provider" ).asString() == "mcp", "session provider is mcp" );
		Check( sess.get( "mcp.client" ).get( "clientInfo" ).get( "name" ).asString() == "claude-code",
		       "initialize clientInfo is on the session record" );
		Check( sess.get( "gen_ai.request.model" ).asString() == "claude-code/9.9.9", "client name/version is the session model label" );

		// Same keys the in-app loop's tool records carry (census / checks read these).
		const char* const kKeys[] = { "name", "tool.call.id", "args", "jsonrpc.response", "latency_ms", "head_version_after", "error" };
		bool allKeys = true;
		for( const JsonValue& t : tools ) for( const char* k : kKeys ) if( !t.has( k ) ) allKeys = false;
		Check( allKeys, "tool records carry the in-app trajectory's keys" );

		Check( tools[0].get( "name" ).asString() == "read_document", "record 0 is read_document" );
		Check( tools[0].get( "jsonrpc.response" ).get( "result" ).get( "hasDocument" ).asBool( false ),
		       "result is an ordinary {result} envelope" );
		Check( tools[0].get( "mcp.response_bytes" ).asNumber( -1 ) > 0, "wire bytes recorded" );
		Check( tools[1].get( "name" ).asString() == "propose_patch" && !tools[1].get( "error" ).asBool( true ),
		       "applied propose_patch is not an error" );
		Check( tools[1].get( "head_version_after" ).asNumber( -1 ) >= 0, "applied patch records the head revision" );
		Check( tools[1].get( "jsonrpc.response" ).get( "result" ).get( "applied" ).asBool( false ), "applied:true in the envelope" );
		Check( tools[1].get( "args" ).get( "target" ).asString() == "pnt_albedo", "args recorded" );
		Check( !tools[2].get( "jsonrpc.response" ).get( "result" ).get( "applied" ).asBool( false ), "the ghost-target patch did not apply" );
		Check( tools[3].get( "error" ).asBool( false ), "an unknown tool is error:true" );
		Check( tools[4].get( "error" ).asBool( false ) && tools[4].get( "jsonrpc.response" ).has( "error" ),
		       "a tool-execution error is error:true with an {error} envelope" );
	}

	// Secrets never leave the recorder.
	bool tokenSeen = false, bearerSeen = false, skSeen = false;
	std::string all;
	for( const std::string& l : lines ) {
		all += l;
		if( l.find( kToken ) != std::string::npos ) tokenSeen = true;
		if( l.find( "Bearer tok" ) != std::string::npos ) bearerSeen = true;
		if( l.find( "sk-abcdefghijklmnop" ) != std::string::npos ) skSeen = true;
	}
	Check( !tokenSeen, "the harness token never appears in the trajectory" );
	Check( !bearerSeen && !skSeen, "Bearer / sk- shaped strings are redacted too" );
	Check( all.find( "[REDACTED]" ) != std::string::npos, "redaction left a marker" );
	Check( LongestBase64Run( all ) < 200, "no base64 payload survives in the trajectory (longest run " +
	       std::to_string( LongestBase64Run( all ) ) + ")" );
	Check( ElideBase64InJson( "{\"png_base64\":\"" + std::string( 2000, 'Q' ) + "\"}" ).find( "elided 2000" ) != std::string::npos,
	       "ElideBase64InJson replaces a long base64 value" );
	Check( ElideBase64InJson( "{\"text\":\"short run QQQQ\"}" ).find( "short run" ) != std::string::npos,
	       "ElideBase64InJson leaves ordinary text alone" );

	const std::string trajPath = WriteFile( "s14_traj.jsonl", [&]{ std::string s; for( const std::string& l : lines ) s += l + "\n"; return s; }() );

	//------------------------------------------------------------------
	// Part B: grading with no model.
	//------------------------------------------------------------------
	AgentEvalScenario scenario; std::string err;
	Check( LoadEvalScenario( "evals/scenarios/param_edit.json", scenario, err ), "param_edit.json loads (" + err + ")" );
	{
		// Add a trajectory checkpoint reading the MCP trajectory, and a finalText one (n/a).
		JsonValue traj = JsonValue::MakeObject();
		traj.set( "kind", JsonValue::MakeString( "trajectory" ) );
		JsonValue req = JsonValue::MakeArray();
		req.push_back( JsonValue::MakeString( "read_document" ) );
		req.push_back( JsonValue::MakeString( "propose_patch" ) );
		traj.set( "requiredToolInOrder", req );
		scenario.checkpoints.push_back( traj );
		JsonValue ft = JsonValue::MakeObject();
		ft.set( "kind", JsonValue::MakeString( "finalText" ) );
		JsonValue ca = JsonValue::MakeArray();
		ca.push_back( JsonValue::MakeString( "never said by anybody" ) );
		ft.set( "containsAll", ca );
		scenario.checkpoints.push_back( ft );
	}

	// Known good: the scene the session ended with (red albedo), from a file.
	const std::string goodScene = WriteFile( "s14_good.RISEscene", finalDoc );
	{
		const AgentEvalGradeResult g = GradeScenario( scenario, goodScene, trajPath );
		Check( g.ok, "grade(good file): ran (" + g.error + ")" );
		Check( g.check.allPassed, "grade(good file): every graded checkpoint passes" );
		for( const auto& c : g.check.checkpoints ) if( !c.passed ) std::printf( "    %s: %s\n", c.kind.c_str(), c.detail.c_str() );
		auto hasNa = [&]( const AgentEvalGradeResult& r, const std::string& k ) {
			for( const std::string& n : r.notApplicable ) if( n == k ) return true;
			return false;
		};
		Check( hasNa( g, "4:finalText" ), "finalText is reported n/a, not scored" );
		Check( hasNa( g, "2:trajectory.terminalStatus" ) && hasNa( g, "2:trajectory" ),
		       "a trajectory checkpoint with ONLY a terminalStatus is n/a as a whole" );
		Check( g.check.checkpoints.size() == 3, "grade(good file): only the 3 gradable checkpoints were scored" );
		Check( g.sceneSource == "file" && g.toolCalls == 5, "grade(good file): source + tool count" );
	}
	// Known good: the scene recovered from the trajectory's document_snapshot alone.
	{
		const AgentEvalGradeResult g = GradeScenario( scenario, std::string(), trajPath );
		Check( g.ok && g.check.allPassed, "grade(trajectory snapshot only): passes" );
		Check( g.sceneSource == "trajectory:document_snapshot", "grade(trajectory snapshot only): source is the snapshot" );
	}
	// Known bad: the untouched scene fails the albedo checkpoint.
	{
		const AgentEvalGradeResult g = GradeScenario( scenario, scenePath, trajPath );
		Check( g.ok, "grade(bad file): ran" );
		Check( !g.check.allPassed, "grade(bad file): the unedited scene FAILS" );
		bool docFailed = false;
		for( const auto& c : g.check.checkpoints ) if( c.kind == "document" && !c.passed ) docFailed = true;
		Check( docFailed, "grade(bad file): the document checkpoint is the one that fails" );
	}
	// Known bad: required chunk removed (the emitter painter the untouched checkpoint guards, edited).
	{
		std::string broken = finalDoc;
		const std::size_t at = broken.find( "color 1.0 1.0 1.0" );
		Check( at != std::string::npos, "fixture has the pnt_emit painter colour" );
		if( at != std::string::npos ) broken.replace( at, 17, "color 0.2 0.2 0.2" );
		const AgentEvalGradeResult g = GradeScenario( scenario, WriteFile( "s14_broken.RISEscene", broken ), trajPath );
		bool untouchedFailed = false;
		for( const auto& c : g.check.checkpoints ) if( c.kind == "untouched" && !c.passed ) untouchedFailed = true;
		Check( g.ok && untouchedFailed, "grade(missing required chunk): the untouched checkpoint fails" );
	}
	// No trajectory: a trajectory checkpoint reports it, the scene checks still grade.
	{
		const AgentEvalGradeResult g = GradeScenario( scenario, goodScene, std::string() );
		Check( g.ok && !g.check.allPassed, "grade(no trajectory): requiredToolInOrder cannot pass without one" );
		bool docOk = false;
		for( const auto& c : g.check.checkpoints ) if( c.kind == "document" && c.passed ) docOk = true;
		Check( docOk, "grade(no trajectory): the document checkpoint still grades" );
	}
	// Nothing to grade.
	{
		const AgentEvalGradeResult g = GradeScenario( scenario, std::string(), std::string() );
		Check( !g.ok && !g.error.empty(), "grade(no scene, no trajectory): a clear error" );
	}
	// A trajectory with no snapshot and no complete read_document: refuse, do not guess.
	{
		std::string noSnap;
		for( const std::string& l : lines ) if( l.find( "\"document_snapshot\"" ) == std::string::npos ) noSnap += l + "\n";
		// the read_document in this trajectory is BEFORE the head advance, so it is stale
		const AgentEvalGradeResult g = GradeScenario( scenario, std::string(), WriteFile( "s14_nosnap.jsonl", noSnap ) );
		Check( !g.ok, "grade(stale read_document, no snapshot): refuses instead of grading a stale scene" );
	}

	//------------------------------------------------------------------
	// Part C: review round (items 3, 4, P3s).
	//------------------------------------------------------------------
	{   // N/A trajectory fields: mixed checkpoint scores its real fields; an all-N/A one is n/a whole.
		AgentEvalScenario sc = scenario;
		sc.checkpoints = JsonValue::MakeArray();
		JsonValue mixed = JsonValue::MakeObject();
		mixed.set( "kind", JsonValue::MakeString( "trajectory" ) );
		mixed.set( "maxLlmCalls", JsonValue::MakeNumber( 0 ) );   // would FAIL if it were scored against 0 LLM calls? (0 <= 0) no: n/a regardless
		JsonValue req = JsonValue::MakeArray();
		req.push_back( JsonValue::MakeString( "read_document" ) );
		req.push_back( JsonValue::MakeString( "propose_patch" ) );
		mixed.set( "requiredToolInOrder", req );
		sc.checkpoints.push_back( mixed );
		JsonValue onlyNa = JsonValue::MakeObject();
		onlyNa.set( "kind", JsonValue::MakeString( "trajectory" ) );
		onlyNa.set( "maxLlmCalls", JsonValue::MakeNumber( 3 ) );
		onlyNa.set( "askUserMin", JsonValue::MakeNumber( 1 ) );   // would FAIL if scored (no ask_user records)
		onlyNa.set( "toolCallAfterUserTurn", JsonValue::MakeArray() );
		sc.checkpoints.push_back( onlyNa );
		const AgentEvalGradeResult g = GradeScenario( sc, goodScene, trajPath );
		auto has = [&]( const std::string& k ) { for( const std::string& n : g.notApplicable ) if( n == k ) return true; return false; };
		Check( g.ok && g.check.allPassed, "N/A fields: the real field passes and the N/A-only checkpoint does not fail the run" );
		Check( g.check.checkpoints.size() == 1, "N/A fields: only the mixed checkpoint is scored" );
		Check( has( "0:trajectory.maxLlmCalls" ) && !has( "0:trajectory" ), "mixed checkpoint: maxLlmCalls listed n/a, checkpoint still scored" );
		Check( has( "1:trajectory" ) && has( "1:trajectory.askUserMin" ) && has( "1:trajectory.maxLlmCalls" ) && has( "1:trajectory.toolCallAfterUserTurn" ),
		       "N/A-only checkpoint: listed whole, with each field" );
		// And the real field still bites: require a tool that never ran.
		JsonValue badReq = JsonValue::MakeArray();
		badReq.push_back( JsonValue::MakeString( "render_isolate" ) );
		JsonValue mixedBad = JsonValue::MakeObject();
		mixedBad.set( "kind", JsonValue::MakeString( "trajectory" ) );
		mixedBad.set( "maxLlmCalls", JsonValue::MakeNumber( 3 ) );
		mixedBad.set( "requiredToolInOrder", badReq );
		sc.checkpoints = JsonValue::MakeArray();
		sc.checkpoints.push_back( mixedBad );
		const AgentEvalGradeResult g2 = GradeScenario( sc, goodScene, trajPath );
		Check( g2.ok && !g2.check.allPassed, "mixed checkpoint: a failing REAL field still fails it" );
	}
	{   // Corrupt / missing scene file + good trajectory still grades (item 3).
		const std::string corrupt = WriteFile( "s14_corrupt.RISEscene", "not a RISE scene at all\n" );
		const AgentEvalGradeResult g = GradeScenario( scenario, corrupt, trajPath );
		Check( g.ok && g.check.allPassed, "corrupt sidecar + good trajectory: still grades and passes (" + g.error + ")" );
		Check( g.sceneSource == "trajectory:document_snapshot" && !g.note.empty(), "corrupt sidecar: falls back to the snapshot and says so" );
		const AgentEvalGradeResult g2 = GradeScenario( scenario, Join( "s14_no_such_scene.RISEscene" ), trajPath );
		Check( g2.ok && g2.sceneSource == "trajectory:document_snapshot" && !g2.note.empty(), "missing scene file: falls back to the trajectory" );
		const AgentEvalGradeResult g3 = GradeScenario( scenario, corrupt, std::string() );
		Check( !g3.ok && g3.error.find( "failed to load" ) != std::string::npos, "corrupt scene, no trajectory: an error that names the load failure" );
	}
	{   // Stale read_document rules (P3).
		auto toolRec = [&]( const std::string& name, const std::string& resultJson, long long head ) {
			JsonValue r = JsonValue::MakeObject();
			r.set( "run_type", JsonValue::MakeString( "tool" ) );
			r.set( "name", JsonValue::MakeString( name ) );
			JsonValue env; std::string e; JsonParse( "{\"result\":" + resultJson + "}", env, e );
			r.set( "jsonrpc.response", env );
			r.set( "head_version_after", JsonValue::MakeNumber( static_cast<double>( head ) ) );
			r.set( "error", JsonValue::MakeBool( false ) );
			return JsonSerialize( r ) + "\n";
		};
		JsonValue docRes = JsonValue::MakeObject();
		docRes.set( "document", JsonValue::MakeString( sceneText ) );
		JsonValue hv = JsonValue::MakeObject(); hv.set( "revision", JsonValue::MakeNumber( 1 ) );
		docRes.set( "headVersion", hv );
		const std::string readLine = toolRec( "read_document", JsonSerialize( docRes ), -1 );
		const std::string stale = readLine + toolRec( "propose_patch", "{\"applied\":true}", -1 );
		const std::string notStale = readLine + toolRec( "propose_patch", "{\"applied\":false,\"status\":\"rejected\"}", -1 );
		const AgentEvalGradeResult a = GradeScenario( scenario, std::string(), WriteFile( "s14_stale.jsonl", stale ) );
		Check( !a.ok, "an applied edit with no headVersion makes the earlier read_document stale (refuses)" );
		const AgentEvalGradeResult b = GradeScenario( scenario, std::string(), WriteFile( "s14_notstale.jsonl", notStale ) );
		Check( b.ok && b.sceneSource == "trajectory:read_document", "a rejected edit does not outdate the read_document" );
	}
	{   // Elision: data URIs and line-wrapped base64 (P3).
		std::string wrapped;
		for( int i = 0; i < 40; ++i ) wrapped += std::string( 76, 'Q' ) + "\n";
		const std::string e1 = ElideBase64InJson( "{\"v\":\"" + [&]{ std::string t; for( int i = 0; i < 40; ++i ) t += std::string( 76, 'Q' ) + "\\n"; return t; }() + "\"}" );
		Check( e1.find( "elided" ) != std::string::npos && LongestBase64Run( e1 ) < 100, "line-wrapped base64 is elided" );
		const std::string e2 = ElideBase64InJson( "{\"v\":\"see data:image/png;base64," + std::string( 3000, 'Z' ) + " end\"}" );
		Check( e2.find( "data:image/png;base64,<elided 3000 bytes base64>" ) != std::string::npos && e2.find( " end" ) != std::string::npos,
		       "a data URI payload inside text is elided, prefix and surroundings kept" );
		Check( ElideBase64InJson( "{\"v\":\"data:image/png;base64,QUJD\"}" ).find( "QUJD" ) != std::string::npos, "a tiny data URI is left alone" );
	}
	{   // Headless host: atomic sidecar (temp + rename), never a partial file, no leftover temp.
		const std::string dir = Join( "s14_host_dir" );
		std::filesystem::remove_all( dir );
		std::string sidecar, trajFile;
		{
			AgentMcpHeadlessHost host( scenePath, false, dir );
			JsonValue p = JsonValue::MakeObject();
			host.HandleLine( Req( 1, "initialize", p ) );
			host.HandleLine( ReqToolCall( 2, "read_document", JsonValue::MakeObject() ) );
			sidecar = host.SceneSidecarPath();
			trajFile = host.TrajectoryPath();
			Check( std::filesystem::exists( sidecar ), "sidecar exists after the scene loads" );
			JsonValue a = JsonValue::MakeObject();
			a.set( "target", JsonValue::MakeString( "pnt_albedo" ) );
			a.set( "param", JsonValue::MakeString( "color" ) );
			a.set( "value", JsonValue::MakeString( "0.9 0.1 0.1" ) );
			host.HandleLine( ReqToolCall( 3, "propose_patch", a ) );
			// Mid-session (no Finish yet): the sidecar already holds the edit and parses.
			std::unique_ptr<AgentSession> mid = AgentSession::LoadFromFile( sidecar, AgentAuthority::Owner );
			Check( mid != nullptr && mid->ReadDocument().find( "0.9 0.1 0.1" ) != std::string::npos,
			       "mid-session sidecar is a complete scene holding the edit" );
			Check( !std::filesystem::exists( sidecar + ".tmp" ), "no temp file left behind" );
		}
		Check( std::filesystem::exists( trajFile ), "trajectory file written" );
	}

	std::printf( "AgentExternalEvalTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}
