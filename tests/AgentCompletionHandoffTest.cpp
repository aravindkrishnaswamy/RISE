//////////////////////////////////////////////////////////////////////
//
//  AgentCompletionHandoffTest.cpp - doc 93 P2: the five clean-room verbs
//    (build_element, light_scene, populate_scene, environment_scene,
//    frame_scene) served to an external harness by HANDING OFF the
//    completion instead of calling a host AgentTextCompleter.
//
//    Two drivers of one implementation are compared throughout: the in-app
//    path (a raw AgentRpcDispatcher over a session with a canned completer)
//    and the hand-off path (an AgentMcpAdapter at Headless/Commit or
//    GuiFull, answering the prompts itself with the same canned text).
//
//    Sections
//      1. Parity, per verb: every prompt is byte-equal, nothing changes
//         before an answer, and the final documents are byte-equal -- on a
//         clean answer and on one that needs the repair step.  light_scene
//         hands off twice.
//      2. build_element without a plan: the call's own description gives the
//         document a one-element plan gives, with a root object to place.
//      3. The optional repair step: reported beside what landed; skippable;
//         the ticket goes stale when the harness fixes things itself.
//      4. Tickets: every refusal, none of which changes the document.
//      5. Paging: a prompt over the output budget is served whole, in pages.
//      6. GuiFull: labelled undo steps and activity (as many as in-app),
//         output-path containment (pre-check and commit veto), the revoke
//         veto, and a co-edit landing between the ticket check and the commit.
//      7. Visibility and the in-app path: no completer still answers with the
//         capability statement, and the hand-off names are not parameters.
//      8. Review fix round: the document walks of a report use a locked copy
//         (run this suite under ASan to see a live one freed); co-edits during
//         an answer are never absorbed into a repair ticket or a headVersion;
//         every response is bounded, says what it left out, starts with the
//         ticket and is valid UTF-8; a rebuilt element reports its reused
//         root; `busy` names its cause; answers are bounded and a revoke stops
//         one part-way; the house bans hold; the guides match the schemas.
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentHarnessEndpoint.h"   // HarnessRevocationLatch
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Job.h"
#include "../src/Library/SceneEditor/SceneEditController.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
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

//////////////////////////////////////////////////////////////////////
// Fixtures
//////////////////////////////////////////////////////////////////////

static const char* const kSceneText =
	"RISE ASCII SCENE 7\n\n"
	"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
	"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n"
	"film\n{\n\twidth 32\n\theight 24\n}\n\n"
	"pinhole_camera\n{\n\tlocation 0 0.5 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_grey\n\tcolor 0.5 0.5 0.5\n}\n\n"
	"lambertian_material\n{\n\tname mat_grey\n\treflectance pnt_grey\n}\n\n"
	"sphere_geometry\n{\n\tname ball\n\tradius 0.5\n}\n\n"
	"standard_object\n{\n\tname ball_obj\n\tgeometry ball\n\tmaterial mat_grey\n}\n\n"
	"omni_light\n{\n\tname lamp\n\tposition 2 3 4\n\tcolor 1 1 1\n\tpower 40\n}\n";

static std::string ScratchDir()
{
	static std::string dir;
	if( dir.empty() ) {
		dir = TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		dir += std::to_string( TestSupport::CurrentProcessId() ) + "_handoff";
		std::filesystem::create_directories( dir );
	}
	return dir;
}

static std::string WriteScene( const std::string& leaf, const std::string& text )
{
	const std::string p = ScratchDir() + "/" + leaf;
	std::ofstream f( p.c_str(), std::ios::binary );
	f << text;
	return p;
}

static std::string DocText( Job* job )
{
	const RISE::Cst::Document* d = job ? job->GetCstDocument() : nullptr;
	return d ? RISE::Cst::SerializeCst( *d ) : std::string();
}

//! One JSON-RPC call on a raw dispatcher (the in-app surface).
static JsonValue Rpc( AgentRpcDispatcher& d, const std::string& method, const JsonValue& params )
{
	JsonValue req = JsonValue::MakeObject();
	req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	req.set( "id", JsonValue::MakeNumber( 1 ) );
	req.set( "method", JsonValue::MakeString( method ) );
	req.set( "params", params );
	JsonValue env; std::string err;
	JsonParse( d.HandleLine( JsonSerialize( req ) ), env, err );
	return env;
}

//! One tools/call on an adapter: the parsed inner result (an object) -- or,
//! for a protocol / tool error, {"error":<text>}.
static std::string gLastLine;   //!< the last raw response line Tool() got
static JsonValue Tool( AgentMcpAdapter& a, const std::string& tool, const JsonValue& args, std::size_t* lineBytes = nullptr )
{
	JsonValue p = JsonValue::MakeObject();
	p.set( "name", JsonValue::MakeString( tool ) );
	p.set( "arguments", args );
	JsonValue req = JsonValue::MakeObject();
	req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	req.set( "id", JsonValue::MakeNumber( 1 ) );
	req.set( "method", JsonValue::MakeString( "tools/call" ) );
	req.set( "params", p );
	const std::string line = a.HandleLine( JsonSerialize( req ) );
	gLastLine = line;
	if( lineBytes ) *lineBytes = line.size();
	JsonValue env, inner; std::string err;
	JsonParse( line, env, err );
	JsonValue failed = JsonValue::MakeObject();
	if( env.has( "error" ) ) {
		failed.set( "error", JsonValue::MakeString( JsonSerialize( env.get( "error" ) ) ) );
		return failed;
	}
	const JsonValue& content = env.get( "result" ).get( "content" );
	const std::string text = content.size() ? content.at( content.size() - 1 ).get( "text" ).asString() : std::string();
	if( env.get( "result" ).get( "isError" ).asBool( false ) ) {
		failed.set( "error", JsonValue::MakeString( text ) );
		return failed;
	}
	JsonParse( text, inner, err );
	return inner;
}

static JsonValue Obj() { return JsonValue::MakeObject(); }
static JsonValue With( JsonValue o, const char* k, const std::string& v ) { o.set( k, JsonValue::MakeString( v ) ); return o; }
static JsonValue With( JsonValue o, const char* k, double v )             { o.set( k, JsonValue::MakeNumber( v ) ); return o; }

static JsonValue Answer( const std::string& ticket, const std::string& completion )
{
	return With( With( Obj(), "ticket", ticket ), "completion", completion );
}

//! A request for a completion, with its prompt joined from however many pages
//! it was served in.
struct Asked
{
	bool        asked = false;
	std::string ticket, step, prompt;
	std::size_t promptBytes = 0;
	std::size_t pages = 0;
	std::size_t largestLine = 0;
	JsonValue   first = JsonValue::MakeObject();
};

static Asked Ask( AgentMcpAdapter& a, const std::string& verb, const JsonValue& args )
{
	Asked r;
	std::size_t bytes = 0;
	r.first = Tool( a, verb, args, &bytes );
	r.largestLine = bytes;
	r.asked = r.first.get( "needsCompletion" ).asBool( false );
	if( !r.asked ) return r;
	r.ticket      = r.first.get( "ticket" ).asString();
	r.step        = r.first.get( "step" ).asString();
	r.promptBytes = static_cast<std::size_t>( r.first.get( "promptBytes" ).asNumber() );
	JsonValue page = r.first;
	for( ;; ) {
		++r.pages;
		r.prompt += page.get( "prompt" ).asString();
		if( !page.has( "next" ) || r.pages > 100 ) break;
		page = Tool( a, verb, With( With( Obj(), "ticket", r.ticket ), "promptOffset",
		                            page.get( "next" ).get( "promptOffset" ).asNumber() ), &bytes );
		if( bytes > r.largestLine ) r.largestLine = bytes;
	}
	return r;
}

static AgentSession::AgentTextCompleter Canned( const std::vector<std::string>& answers, std::vector<std::string>* prompts )
{
	AgentSession::AgentTextCompleter c;
	c.supported    = true;
	c.providerName = "mock";
	c.modelId      = "mock-1";
	std::shared_ptr<std::size_t> n = std::make_shared<std::size_t>( 0 );
	c.complete = [answers, prompts, n]( const std::string& prompt ) {
		AgentSession::AgentTextCompletionOutcome o;
		if( prompts ) prompts->push_back( prompt );
		if( *n >= answers.size() ) { o.error = "no canned answer left"; return o; }
		o.ok   = true;
		o.text = answers[ ( *n )++ ];
		return o;
	};
	return c;
}

//! A controller whose render pass is a short cancellable sleep: a real render
//! thread and a real commit mutex, no pixels.
class TestController : public SceneEditController
{
public:
	explicit TestController( IJobPriv& job ) : SceneEditController( job, 0 ) {}
protected:
	void DoOneRenderPass() override
	{
		for( int i = 0; i < 3 && !IsCancelRequested(); ++i )
			std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
	}
};

//! One loaded scene and one surface over it.
struct Rig
{
	Job*            job = nullptr;
	TestController* controller = nullptr;
	std::unique_ptr<AgentRpcDispatcher> inApp;
	std::unique_ptr<AgentMcpAdapter>    harness;

	~Rig() { Close(); }
	void Close()
	{
		inApp.reset();
		harness.reset();
		if( controller ) { controller->Stop(); delete controller; controller = nullptr; }
		if( job ) { job->release(); job = nullptr; }
	}
	bool Load( const std::string& path, bool live )
	{
		job = new Job();
		if( !job->LoadAsciiSceneViaCst( path.c_str() ) ) return false;
		if( live ) { controller = new TestController( *job ); controller->Start(); }
		return true;
	}
	std::unique_ptr<AgentSession> Session()
	{
		std::unique_ptr<AgentSession> s =
			AgentSession::WrapJobWithSessionMode( job, AgentSession::AgentSessionMode::Refining, AgentAuthority::Owner );
		if( controller ) s->AttachController( controller );
		return s;
	}
	AgentSession* InApp( const std::vector<std::string>& answers, std::vector<std::string>* prompts )
	{
		std::unique_ptr<AgentSession> s = Session();
		s->SetTextCompleter( Canned( answers, prompts ) );
		inApp.reset( new AgentRpcDispatcher( std::move( s ) ) );
		return inApp->Session();
	}
	AgentMcpAdapter& Harness( McpSessionClass cls, const std::string& scenePath,
	                          std::shared_ptr<const ICstCommitVeto> veto = std::shared_ptr<const ICstCommitVeto>(),
	                          AgentSession** outSession = nullptr )
	{
		std::unique_ptr<AgentSession> s = Session();
		s->SetDeclaredScenePath( scenePath );
		if( cls == McpSessionClass::GuiFull ) s->SetSessionLabel( "harness:claude-code#1" );
		if( veto ) s->SetHostCommitVeto( veto );
		if( outSession ) *outSession = s.get();
		harness.reset( new AgentMcpAdapter( std::move( s ), AgentAutonomy::Commit, cls ) );
		return *harness;
	}
	RISE::Cst::CstHeadVersion Head() const { return job->GetCstHeadVersion(); }
};

//////////////////////////////////////////////////////////////////////
// The canned answers
//////////////////////////////////////////////////////////////////////

static const char* const kElementGood =
	"uniformcolor_painter\n{\n\tname lantern_pnt\n\tcolor 0.7 0.6 0.2\n}\n"
	"lambertian_material\n{\n\tname lantern_mat\n\treflectance lantern_pnt\n}\n"
	"box_geometry\n{\n\tname lantern_body_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n"
	"standard_object\n{\n\tname lantern_body\n\tgeometry lantern_body_geo\n\tmaterial lantern_mat\n\tposition 0 0.4 0\n}\n";
//! The same element with one chunk whose name misses the prefix.
static const char* const kElementPartBad =
	"uniformcolor_painter\n{\n\tname lantern_pnt\n\tcolor 0.7 0.6 0.2\n}\n"
	"uniformcolor_painter\n{\n\tname glass_pnt\n\tcolor 0.9 0.9 1\n}\n"
	"lambertian_material\n{\n\tname lantern_mat\n\treflectance lantern_pnt\n}\n"
	"box_geometry\n{\n\tname lantern_body_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n"
	"standard_object\n{\n\tname lantern_body\n\tgeometry lantern_body_geo\n\tmaterial lantern_mat\n\tposition 0 0.4 0\n}\n";

static const char* const kSources = "a window on the left\n- a lamp on the table\n";
static const char* const kLightsGood =
	"rect_light\n{\n\tname window_light\n\tcenter -2 1 0\n\tsize 1 1\n\tfacing 1 0 0\n\tcolor 1 1 1\n\texitance 12\n}\n";
//! A zero-area light is refused once and lands when re-issued: the repair step.
static const char* const kLightsWithOmni =
	"rect_light\n{\n\tname window_light\n\tcenter -2 1 0\n\tsize 1 1\n\tfacing 1 0 0\n\tcolor 1 1 1\n\texitance 12\n}\n"
	"omni_light\n{\n\tname table_light\n\tposition 1 1 1\n\tcolor 1 0.9 0.7\n\tpower 8\n}\n";

static const char* const kPopulationGood =
	"standard_object\n{\n\tname ball_two\n\tgeometry ball\n\tmaterial mat_grey\n\tposition 1.2 0 -0.5\n}\n"
	"standard_object\n{\n\tname ball_three\n\tsource ball_obj\n\tposition -1.2 0 -0.5\n}\n";
static const char* const kPopulationPartBad =
	"standard_object\n{\n\tname ball_two\n\tgeometry ball\n\tmaterial mat_grey\n\tposition 1.2 0 -0.5\n}\n"
	"standard_object\n{\n\tname ball_three\n\tgeometry no_such_geometry\n\tmaterial mat_grey\n}\n";

static const char* const kEnvironmentGood =
	"uniformcolor_painter\n{\n\tname dome_base\n\tcolor 0.1 0.1 0.2\n}\n"
	"uniformcolor_painter\n{\n\tname dome_sky\n\tcolor 0.3 0.4 0.6\n}\n";
//! The dome is refused on the first answer (a geometry is not an environment
//! chunk), so the interim report binds the base painter and the repair re-binds.
static const char* const kEnvironmentPartBad =
	"uniformcolor_painter\n{\n\tname dome_base\n\tcolor 0.1 0.1 0.2\n}\n"
	"sphere_geometry\n{\n\tname dome_shell\n\tradius 50\n}\n";

static const char* const kFramingGood =
	"pinhole_camera\n{\n\tlocation 0 1 6\n\tlookat 0 0.2 0\n\tup 0 1 0\n\tfov 35\n}\n";
static const char* const kFramingBad = "film\n{\n\twidth 64\n\theight 64\n}\n";

struct VerbCase
{
	const char*              label;
	const char*              verb;
	std::vector<std::string> answers;
	std::vector<std::string> steps;
};

static JsonValue ArgsFor( const std::string& verb )
{
	JsonValue a = With( Obj(), "notes", "keep it calm" );
	if( verb == "build_element" ) a = With( With( a, "element", "lantern" ), "height", 0.8 );
	return a;
}

static AgentSession::AgentBuildPlanEntry LanternEntry( bool outline )
{
	AgentSession::AgentBuildPlanEntry e;
	e.element = "lantern";
	e.pieces.push_back( "body" );
	e.pieces.push_back( "handle" );
	e.construction.push_back( "primitive" );
	if( outline ) e.outline = "0 0; 1 0; 1 2; 0 2";
	return e;
}

//////////////////////////////////////////////////////////////////////
// 1. Parity
//////////////////////////////////////////////////////////////////////

static void TestParity( const std::string& scenePath )
{
	std::printf( "=== 1. parity with the in-app completer ===\n" );
	const std::vector<VerbCase> cases = {
		{ "build_element, clean",        "build_element",     { kElementGood },                           { "build" } },
		{ "build_element, repaired",     "build_element",     { kElementPartBad, kElementGood },          { "build", "repair" } },
		{ "light_scene, clean",          "light_scene",       { kSources, kLightsGood },                  { "sources", "build" } },
		{ "light_scene, repaired",       "light_scene",       { kSources, kLightsWithOmni, kLightsWithOmni }, { "sources", "build", "repair" } },
		{ "populate_scene, clean",       "populate_scene",    { kPopulationGood },                        { "build" } },
		{ "populate_scene, repaired",    "populate_scene",    { kPopulationPartBad, kPopulationGood },    { "build", "repair" } },
		{ "environment_scene, clean",    "environment_scene", { kEnvironmentGood },                       { "build" } },
		{ "environment_scene, repaired", "environment_scene", { kEnvironmentPartBad, kEnvironmentGood },  { "build", "repair" } },
		{ "frame_scene, clean",          "frame_scene",       { kFramingGood },                           { "build" } },
		{ "frame_scene, repaired",       "frame_scene",       { kFramingBad, kFramingGood },              { "build", "repair" } } };

	for( const VerbCase& c : cases )
	{
		const std::string L = std::string( "1 " ) + c.label + ": ";
		const bool build = std::string( c.verb ) == "build_element";

		// The in-app path.
		Rig app;
		Check( app.Load( scenePath, false ), L + "the in-app scene loads" );
		std::vector<std::string> prompts;
		AgentSession* appSession = app.InApp( c.answers, &prompts );
		if( build )
			Check( appSession->FileBuildPlan( std::vector<AgentSession::AgentBuildPlanEntry>( 1, LanternEntry( true ) ) ).ok,
			       L + "the in-app plan files" );
		const std::string original = DocText( app.job );
		const JsonValue appResult = Rpc( *app.inApp, c.verb, ArgsFor( c.verb ) ).get( "result" );
		Check( appResult.get( "ok" ).asBool( false ) && prompts.size() == c.answers.size(),
		       L + "the in-app pass spends every canned answer (" + std::to_string( prompts.size() ) + "): " +
		       appResult.get( "message" ).asString().substr( 0, 300 ) );
		Check( DocText( app.job ) != original, L + "(premise) the in-app pass changed the document" );

		// The hand-off path, answering with the same text.
		Rig ext;
		Check( ext.Load( scenePath, false ), L + "the harness scene loads" );
		AgentSession* extSession = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath, nullptr, &extSession );
		if( build )
			Check( extSession->FileBuildPlan( std::vector<AgentSession::AgentBuildPlanEntry>( 1, LanternEntry( true ) ) ).ok,
			       L + "the harness plan files" );
		const std::string           before     = DocText( ext.job );
		const RISE::Cst::CstHeadVersion headBefore = ext.Head();
		Asked     ask = Ask( h, c.verb, ArgsFor( c.verb ) );
		JsonValue result = ask.first;
		for( std::size_t i = 0; i < c.answers.size(); ++i )
		{
			const std::string S = L + "step " + std::to_string( i + 1 ) + " ";
			Check( ask.asked && ask.step == c.steps[i], S + "asks for `" + c.steps[i] + "` (got `" + ask.step + "`): " +
			       JsonSerialize( ask.first ).substr( 0, 300 ) );
			Check( i < prompts.size() && ask.prompt == prompts[i] && ask.promptBytes == prompts[i].size(),
			       S + "PROMPT is byte-identical to the one the in-app provider gets (" +
			       std::to_string( ask.prompt.size() ) + " bytes)" );
			if( c.steps[i] != "repair" )
				Check( DocText( ext.job ) == before && ext.Head() == headBefore, S + "nothing is changed before the answer" );
			if( !ask.asked ) break;
			const bool last = ( i + 1 == c.answers.size() );
			if( last ) result = Tool( h, c.verb, Answer( ask.ticket, c.answers[i] ) );
			else       ask = Ask( h, c.verb, Answer( ask.ticket, c.answers[i] ) );
		}
		Check( result.get( "ok" ).asBool( false ) && !result.has( "needsCompletion" ),
		       L + "the last answer finishes the pass: " + JsonSerialize( result ).substr( 0, 300 ) );
		Check( DocText( ext.job ) == DocText( app.job ), L + "MONEY: both paths leave the SAME document" );
		Check( !result.has( "provider" ) && !result.has( "model" ), L + "no provider is named: the harness's model answered" );
		for( const char* k : { "landed", "created", "rejected", "retryRan", "retrySucceeded", "completions", "boundPainter",
		                       "bindingApplied", "action", "paramsApplied", "coveredAfter", "bbox", "sources", "contributions" } )
			Check( JsonSerialize( result.get( k ) ) == JsonSerialize( appResult.get( k ) ),
			       L + "`" + k + "` reports the same: " + JsonSerialize( result.get( k ) ) + " vs " + JsonSerialize( appResult.get( k ) ) );
		Check( extSession->HandoffTicketCount() == 0, L + "no ticket is left over" );
	}
}

//////////////////////////////////////////////////////////////////////
// 2. build_element with no plan filed
//////////////////////////////////////////////////////////////////////

static void TestDirectElement( const std::string& scenePath )
{
	std::printf( "=== 2. build_element described in the call ===\n" );
	Rig app;
	app.Load( scenePath, false );
	std::vector<std::string> prompts;
	AgentSession* s = app.InApp( { kElementGood }, &prompts );
	s->FileBuildPlan( std::vector<AgentSession::AgentBuildPlanEntry>( 1, LanternEntry( true ) ) );
	Rpc( *app.inApp, "build_element", ArgsFor( "build_element" ) );

	Rig ext;
	ext.Load( scenePath, false );
	AgentSession* es = nullptr;
	AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath, nullptr, &es );
	JsonValue args = ArgsFor( "build_element" );
	JsonValue pieces = JsonValue::MakeArray();
	pieces.push_back( JsonValue::MakeString( "body" ) );
	pieces.push_back( JsonValue::MakeString( "handle" ) );
	args.set( "pieces", pieces );
	args.set( "construction", JsonValue::MakeString( "primitive" ) );
	const std::string before = DocText( ext.job );
	const Asked ask = Ask( h, "build_element", args );
	Check( ask.asked, "2 with no plan filed build_element hands off: " + JsonSerialize( ask.first ).substr( 0, 200 ) );
	// The plan's required outline is the only thing the call does not carry.
	std::string expected = prompts.empty() ? std::string() : prompts[0];
	const std::size_t o0 = expected.find( "OUTLINE SKETCH" ), o1 = expected.find( "REQUESTED HEIGHT" );
	if( o0 != std::string::npos && o1 != std::string::npos ) expected.erase( o0, o1 - o0 );
	Check( !expected.empty() && ask.prompt == expected, "2 the prompt is the plan-based one without its outline block" );
	Check( es->BuildPlan().empty() && !es->BuildPlanFiled() && es->BuildPhase() == AgentSession::AgentBuildPhase::Plan &&
	       DocText( ext.job ) == before, "2 the description files no plan and changes nothing" );

	const JsonValue r = Tool( h, "build_element", Answer( ask.ticket, kElementGood ) );
	Check( r.get( "ok" ).asBool( false ) && DocText( ext.job ) == DocText( app.job ),
	       "2 MONEY: the document equals the plan-based build's: " + r.get( "message" ).asString().substr( 0, 200 ) );
	Check( r.get( "rootObject" ).asString() == "lantern_element_root" &&
	       r.get( "message" ).asString().find( "place_element" ) == std::string::npos,
	       "2 the result names the root object to place, not the hidden place_element" );
	Check( std::fabs( r.get( "bbox" ).get( "height" ).asNumber() - 0.8 ) < 1e-6, "2 the realised height is measured" );
	Check( es->BuildPlan().empty() && es->BuildPhase() == AgentSession::AgentBuildPhase::Plan &&
	       es->ChunkElement( "lantern_body" ).empty(), "2 the one-element plan was scratch: nothing of it is left in the session" );

	// The root really is the handle.
	JsonValue patch = With( With( With( With( Obj(), "target", "lantern_element_root" ), "kind", "standard_object" ), "param", "position" ), "value", "3 0 0" );
	Tool( h, "propose_patch", patch );
	const IObject* body = ext.job->GetObjects()->GetItem( "lantern_body" );
	Check( body && std::fabs( body->getBoundingBox().ll.x - 2.8 ) < 1e-6, "2 moving the root moves the element" );

	// Parameter errors are -32602 and start nothing.
	JsonValue bad = args;
	bad.set( "construction", JsonValue::MakeString( "knitting" ) );
	Check( Tool( h, "build_element", bad ).get( "error" ).asString().find( "-32602" ) != std::string::npos, "2 an unknown construction method is -32602" );
	Check( Tool( h, "build_element", With( Obj(), "element", "x" ) ).get( "error" ).asString().find( "height" ) != std::string::npos,
	       "2 a fresh call without height is -32602" );
	Check( Tool( h, "build_element", With( With( Obj(), "element", std::string( 129, 'x' ) ), "height", 1.0 ) ).get( "error" ).asString()
	       .find( "128" ) != std::string::npos, "2 an over-long element name is -32602" );
	Check( es->HandoffTicketCount() == 0, "2 none of them issued a ticket" );

	// With a plan filed the plan describes the element.
	es->FileBuildPlan( std::vector<AgentSession::AgentBuildPlanEntry>( 1, LanternEntry( true ) ) );
	Check( Tool( h, "build_element", args ).get( "error" ).asString().find( "plan is filed" ) != std::string::npos,
	       "2 with a plan filed, repeating pieces is refused rather than ignored" );
	const Asked planned = Ask( h, "build_element", ArgsFor( "build_element" ) );
	Check( planned.asked && planned.prompt.find( "OUTLINE SKETCH" ) != std::string::npos, "2 with a plan filed, the plan's entry is used" );
}

//////////////////////////////////////////////////////////////////////
// 3. The optional repair step
//////////////////////////////////////////////////////////////////////

static void TestRepairStep( const std::string& scenePath )
{
	std::printf( "=== 3. the optional repair step ===\n" );
	Rig ext;
	ext.Load( scenePath, false );
	AgentSession* es = nullptr;
	AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath, nullptr, &es );
	const Asked first = Ask( h, "populate_scene", Obj() );
	const JsonValue interim = Tool( h, "populate_scene", Answer( first.ticket, kPopulationPartBad ) );
	Check( interim.get( "needsCompletion" ).asBool( false ) && interim.get( "optional" ).asBool( false ) &&
	       interim.get( "step" ).asString() == "repair", "3 a rejected chunk offers the optional repair step" );
	Check( interim.get( "ok" ).asBool( false ) && interim.get( "created" ).size() == 1 && interim.get( "rejected" ).size() == 1 &&
	       !interim.get( "retryRan" ).asBool( true ), "3 the same response reports what landed and what did not: " +
	       interim.get( "message" ).asString().substr( 0, 200 ) );
	Check( DocText( ext.job ).find( "ball_two" ) != std::string::npos && DocText( ext.job ).find( "ball_three" ) == std::string::npos,
	       "3 what landed stays, what was rejected did not land" );
	Check( interim.get( "prompt" ).asString().find( "PARTLY REJECTED" ) != std::string::npos ||
	       interim.has( "next" ), "3 the repair prompt quotes the rejection" );
	Check( interim.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( ext.Head().revision ),
	       "3 the repair ticket is bound to the head this answer left" );

	// The harness ignores it and fixes the scene with an ordinary verb.
	const JsonValue fix = Tool( h, "insert_chunk", With( Obj(), "chunkText",
		"standard_object\n{\n\tname ball_three\n\tgeometry ball\n\tmaterial mat_grey\n\tposition -1 0 0\n}\n" ) );
	Check( fix.get( "applied" ).asBool( false ), "3 an ordinary verb fixes it instead" );
	const std::string fixed = DocText( ext.job );
	const JsonValue stale = Tool( h, "populate_scene", Answer( interim.get( "ticket" ).asString(), kPopulationGood ) );
	Check( stale.get( "refusal" ).asString() == "head_moved" && DocText( ext.job ) == fixed, "3 the repair ticket is stale then" );

	// environment_scene: the interim report binds the dome it has; the repair re-binds.
	const Asked e1 = Ask( h, "environment_scene", Obj() );
	const JsonValue e2 = Tool( h, "environment_scene", Answer( e1.ticket, kEnvironmentPartBad ) );
	Check( e2.get( "bindingApplied" ).asBool( false ) && e2.get( "boundPainter" ).asString() == "dome_base" &&
	       e2.get( "needsCompletion" ).asBool( false ), "3 the interim environment is usable as it stands" );
	const std::uint64_t revAfterInterim = ext.Head().revision;
	const JsonValue e3 = Tool( h, "environment_scene", Answer( e2.get( "ticket" ).asString(), "dome please\n" ) );
	Check( e3.get( "ok" ).asBool( false ) && e3.get( "retryRan" ).asBool( false ) && e3.get( "boundPainter" ).asString() == "dome_base" &&
	       e3.get( "bindingApplied" ).asBool( false ) && ext.Head().revision == revAfterInterim,
	       "3 a repair that lands nothing keeps the binding and does not write it twice" );
	Check( !e3.has( "needsCompletion" ), "3 there is no second repair" );
}

//////////////////////////////////////////////////////////////////////
// 4. Tickets
//////////////////////////////////////////////////////////////////////

static void TestTickets( const std::string& scenePath )
{
	std::printf( "=== 4. tickets ===\n" );
	Rig ext;
	ext.Load( scenePath, false );
	AgentSession* es = nullptr;
	AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath, nullptr, &es );
	const std::string before = DocText( ext.job );
	const auto refused = [&]( const JsonValue& r, const char* why, const std::string& what ) {
		Check( !r.get( "ok" ).asBool( true ) && r.get( "refusal" ).asString() == why && !r.get( "message" ).asString().empty(),
		       "4 " + what + " is refused as " + why + ": " + JsonSerialize( r ).substr( 0, 240 ) );
		Check( DocText( ext.job ) == before, "4 ... and " + what + " changes nothing" );
	};

	refused( Tool( h, "populate_scene", Answer( "ho_00000000000000000000000000000000", kPopulationGood ) ), "unknown_ticket", "an unknown ticket" );

	const JsonValue notesArg = With( Obj(), "notes", "two more" );
	const Asked a = Ask( h, "populate_scene", notesArg );
	Check( a.asked && a.ticket.size() > 30, "4 (premise) a ticket is issued" );
	refused( Tool( h, "light_scene", Answer( a.ticket, kPopulationGood ) ), "wrong_verb", "a ticket sent to another verb" );
	refused( Tool( h, "populate_scene", With( Answer( a.ticket, kPopulationGood ), "notes", "five more" ) ), "arguments_changed", "a changed argument" );
	refused( Tool( h, "populate_scene", Answer( a.ticket, " \n\t" ) ), "completion_empty", "an empty completion" );
	refused( Tool( h, "populate_scene", Answer( a.ticket, std::string( AgentSession::kHandoffMaxCompletionBytes + 1, 'x' ) ) ),
	         "completion_too_large", "an over-long completion" );
	Check( Tool( h, "populate_scene", With( With( Obj(), "ticket", a.ticket ), "promptOffset", 0.0 ) ).get( "prompt" ).asString().size() > 0 &&
	       Ask( h, "populate_scene", With( Obj(), "ticket", a.ticket ) ).prompt == a.prompt, "4 the ticket alone re-reads its prompt" );

	// Shape errors are -32602.
	Check( Tool( h, "populate_scene", With( Obj(), "completion", "x" ) ).get( "error" ).asString().find( "-32602" ) != std::string::npos,
	       "4 a completion without a ticket is -32602" );
	JsonValue both = Answer( a.ticket, "x" );
	both.set( "promptOffset", JsonValue::MakeNumber( 1 ) );
	Check( Tool( h, "populate_scene", both ).get( "error" ).asString().find( "-32602" ) != std::string::npos, "4 completion + promptOffset is -32602" );
	Check( Tool( h, "populate_scene", With( With( Obj(), "ticket", a.ticket ), "promptOffset", 99999999.0 ) ).get( "error" ).asString()
	       .find( "-32602" ) != std::string::npos, "4 a promptOffset past the end is -32602" );
	Check( DocText( ext.job ) == before, "4 none of those changed anything" );

	// After all those refusals the ticket is still good -- once.
	const JsonValue ok = Tool( h, "populate_scene", With( Answer( a.ticket, kPopulationGood ), "notes", "two more" ) );
	Check( ok.get( "ok" ).asBool( false ) && ok.get( "created" ).size() == 2, "4 a refused call does not spend the ticket (and repeating the same notes is fine)" );
	const std::string after = DocText( ext.job );
	const JsonValue again = Tool( h, "populate_scene", Answer( a.ticket, kPopulationGood ) );
	Check( again.get( "refusal" ).asString() == "ticket_used" && DocText( ext.job ) == after, "4 a ticket works once" );

	// The head moved.
	const Asked m = Ask( h, "frame_scene", Obj() );
	Tool( h, "propose_patch", With( With( With( Obj(), "target", "ball" ), "param", "radius" ), "value", "0.6" ) );
	const std::string moved = DocText( ext.job );
	const JsonValue mv = Tool( h, "frame_scene", Answer( m.ticket, kFramingGood ) );
	Check( mv.get( "refusal" ).asString() == "head_moved" && mv.get( "status" ).asString() == "conflict" && DocText( ext.job ) == moved,
	       "4 a ticket whose head moved is refused and changes nothing" );
	Check( Tool( h, "frame_scene", Answer( m.ticket, kFramingGood ) ).get( "refusal" ).asString() == "head_moved", "4 ... and stays refused" );

	// light_scene's second step is bound to the same head as the first.
	const Asked l1 = Ask( h, "light_scene", Obj() );
	const Asked l2 = Ask( h, "light_scene", Answer( l1.ticket, kSources ) );
	Check( l2.asked && l2.step == "build" && l2.ticket != l1.ticket && DocText( ext.job ) == moved, "4 light_scene's `sources` answer changes nothing and issues a new ticket" );
	Tool( h, "propose_patch", With( With( With( Obj(), "target", "ball" ), "param", "radius" ), "value", "0.7" ) );
	const std::string moved2 = DocText( ext.job );
	Check( Tool( h, "light_scene", Answer( l2.ticket, kLightsGood ) ).get( "refusal" ).asString() == "head_moved" && DocText( ext.job ) == moved2,
	       "4 an edit between light_scene's two answers makes the second stale" );

	// Bounded: the oldest goes first.
	std::vector<std::string> ids;
	for( std::size_t i = 0; i <= AgentSession::kHandoffMaxTickets; ++i ) ids.push_back( Ask( h, "populate_scene", Obj() ).ticket );
	Check( es->HandoffTicketCount() == AgentSession::kHandoffMaxTickets, "4 a session keeps a bounded number of tickets" );
	Check( Tool( h, "populate_scene", Answer( ids[0], kPopulationGood ) ).get( "refusal" ).asString() == "ticket_expired", "4 the evicted one says it expired" );
	Check( Ask( h, "populate_scene", With( Obj(), "ticket", ids[1] ) ).asked, "4 the next one is still good" );

	// Per session: another session over the same Job does not know it.
	{
		std::unique_ptr<AgentSession> s2 = ext.Session();
		s2->SetDeclaredScenePath( scenePath );
		AgentMcpAdapter other( std::move( s2 ), AgentAutonomy::Commit, McpSessionClass::Headless );
		Check( Tool( other, "populate_scene", Answer( ids[1], kPopulationGood ) ).get( "refusal" ).asString() == "unknown_ticket" && DocText( ext.job ) == moved2,
		       "4 a ticket is good only in the session that issued it" );
	}
	// Re-arming the output paths drops them.
	es->ArmOutputPathContainment();
	Check( Tool( h, "populate_scene", Answer( ids[1], kPopulationGood ) ).get( "refusal" ).asString() == "unknown_ticket" && DocText( ext.job ) == moved2,
	       "4 re-arming the root drops outstanding tickets" );
	// new_scene swaps the session (only a session loaded from a file has it).
	AgentMcpAdapter cli( AgentSession::LoadFromFile( scenePath, AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining ),
	                     AgentAutonomy::Commit, McpSessionClass::Headless );
	const Asked n = Ask( cli, "populate_scene", Obj() );
	const JsonValue ns = Tool( cli, "new_scene", With( [&]{ JsonValue o = Obj(); o.set( "discardUnsaved", JsonValue::MakeBool( true ) ); return o; }(), "path", "handoff_new.RISEscene" ) );
	Check( n.asked && ns.get( "ok" ).asBool( false ), "4 (premise) new_scene switches: " + JsonSerialize( ns ).substr( 0, 200 ) );
	Check( Tool( cli, "populate_scene", Answer( n.ticket, kPopulationGood ) ).get( "refusal" ).asString() == "unknown_ticket", "4 new_scene drops outstanding tickets" );
}

//////////////////////////////////////////////////////////////////////
// 5. Paging
//////////////////////////////////////////////////////////////////////

static void TestPaging( const std::string& scenePath )
{
	std::printf( "=== 5. prompt sizes and paging ===\n" );
	Rig ext;
	ext.Load( scenePath, false );
	AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
	// Text whose every escape quadruples or splits: the page budget is measured
	// on the wire, and a page never splits a UTF-8 sequence.
	std::string hostile;
	for( int i = 0; i < 200; ++i ) hostile += "\"\\\xC3\xA9\xE2\x82\xAC\n";
	JsonValue build = With( With( With( Obj(), "element", "lantern" ), "height", 0.8 ), "notes", hostile );
	JsonValue cons = JsonValue::MakeArray();
	cons.push_back( JsonValue::MakeString( "chain" ) );
	cons.push_back( JsonValue::MakeString( "sweep" ) );
	build.set( "construction", cons );

	std::vector<std::pair<std::string, Asked> > asked;
	asked.push_back( std::make_pair( "build_element", Ask( h, "build_element", build ) ) );
	const Asked src = Ask( h, "light_scene", Obj() );
	asked.push_back( std::make_pair( "light_scene sources", src ) );
	asked.push_back( std::make_pair( "light_scene build", Ask( h, "light_scene", Answer( src.ticket, kSources ) ) ) );
	asked.push_back( std::make_pair( "populate_scene", Ask( h, "populate_scene", Obj() ) ) );
	asked.push_back( std::make_pair( "environment_scene", Ask( h, "environment_scene", Obj() ) ) );
	asked.push_back( std::make_pair( "frame_scene", Ask( h, "frame_scene", Obj() ) ) );
	bool paged = false;
	for( const std::pair<std::string, Asked>& p : asked ) {
		const Asked& a = p.second;
		std::printf( "    %-20s prompt %6zu bytes, %zu page(s), largest response line %6zu bytes\n",
		             p.first.c_str(), a.prompt.size(), a.pages, a.largestLine );
		Check( a.asked && a.prompt.size() == a.promptBytes && a.promptBytes > 0, "5 " + p.first + ": the pages join to the whole prompt (" +
		       std::to_string( a.prompt.size() ) + " of " + std::to_string( a.promptBytes ) + ")" );
		Check( a.largestLine <= 40960, "5 " + p.first + ": no response is over the 40 KB output cap (" + std::to_string( a.largestLine ) + ")" );
		paged = paged || a.pages > 1;
	}
	Check( paged, "5 (premise) at least one prompt needed more than one page" );
	const Asked& b = asked[0].second;
	Check( b.prompt.find( hostile.substr( 0, 1200 ) ) != std::string::npos, "5 escape-dense, multi-byte notes survive paging intact" );
	const std::size_t mid = b.prompt.find( "\xE2\x82\xAC" ) + 1;
	const std::string again = Ask( h, "build_element", build ).ticket;   // the first one has been evicted by now
	Check( Tool( h, "build_element", With( With( Obj(), "ticket", again ), "promptOffset", static_cast<double>( mid ) ) ).get( "error" ).asString()
	       .find( "-32602" ) != std::string::npos, "5 an offset inside a UTF-8 sequence is -32602" );
}

//////////////////////////////////////////////////////////////////////
// 6. GuiFull
//////////////////////////////////////////////////////////////////////

static std::size_t UndoAll( SceneEditController* c, Job* job, const std::string& target )
{
	std::size_t n = 0;
	while( DocText( job ) != target && n < 50 ) {
		bool done = false;
		for( int i = 0; i < 400 && !done; ++i ) {
			done = c->Undo();
			if( !done ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		}
		if( !done ) return 999;
		++n;
	}
	return n;
}

static void TestGuiFull( const std::string& scenePath )
{
	std::printf( "=== 6. GuiFull: undo, attribution, containment, revoke ===\n" );
	const std::vector<VerbCase> cases = {
		{ "", "build_element",     { kElementGood },            {} },
		{ "", "light_scene",       { kSources, kLightsGood },   {} },
		{ "", "populate_scene",    { kPopulationGood },         {} },
		{ "", "environment_scene", { kEnvironmentGood },        {} },
		{ "", "frame_scene",       { kFramingGood },            {} } };
	for( const VerbCase& c : cases )
	{
		const std::string L = std::string( "6 " ) + c.verb + ": ";
		Rig app;
		app.Load( scenePath, true );
		AgentSession* s = app.InApp( c.answers, nullptr );
		if( std::string( c.verb ) == "build_element" )
			s->FileBuildPlan( std::vector<AgentSession::AgentBuildPlanEntry>( 1, LanternEntry( true ) ) );
		const std::string original = DocText( app.job );
		Rpc( *app.inApp, c.verb, ArgsFor( c.verb ) );
		const std::string appDoc = DocText( app.job );
		const std::size_t appSteps = UndoAll( app.controller, app.job, original );

		Rig ext;
		ext.Load( scenePath, true );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath );
		Asked ask = Ask( h, c.verb, ArgsFor( c.verb ) );
		Check( ext.controller->ListAgentActivity( 0 ).empty() && DocText( ext.job ) == original, L + "handing off leaves no edit and no activity entry" );
		JsonValue r;
		for( std::size_t i = 0; i < c.answers.size() && ask.asked; ++i ) {
			if( i + 1 < c.answers.size() ) ask = Ask( h, c.verb, Answer( ask.ticket, c.answers[i] ) );
			else r = Tool( h, c.verb, Answer( ask.ticket, c.answers[i] ) );
		}
		Check( r.get( "ok" ).asBool( false ) && DocText( ext.job ) == appDoc && appDoc != original,
		       L + "commits live, to the document the in-app pass leaves: " + JsonSerialize( r ).substr( 0, 200 ) );
		const std::vector<SceneEditController::AgentActivityEntry> act = ext.controller->ListAgentActivity( 0 );
		bool labelled = !act.empty();
		for( const SceneEditController::AgentActivityEntry& e : act )
			labelled = labelled && std::string( e.label.c_str() ) == "harness:claude-code#1" && std::string( e.verb.c_str() ) == c.verb;
		Check( labelled, L + "every commit is in the activity feed under the client and the verb" );
		Check( std::string( ext.controller->UndoLabel().c_str() ).find( std::string( "claude-code: " ) + c.verb ) == 0,
		       L + "the undo step is labelled (" + std::string( ext.controller->UndoLabel().c_str() ) + ")" );
		const std::size_t steps = UndoAll( ext.controller, ext.job, original );
		// build_element's root object is part of the commit it is needed for (doc 93 P4); in-app it is one of its own.
		const bool element = std::string( c.verb ) == "build_element";
		Check( ( element ? steps == 1 : steps == appSteps ) && steps == act.size() && steps >= 1 && steps <= 4,
		       L + ( element ? "undone by one Undo step (" : "undone by exactly as many Undo steps as in-app (" ) + std::to_string( steps ) + " vs " + std::to_string( appSteps ) + ")" );
	}

	// Output-path containment: build_element is the pass that admits a chunk
	// kind with an output path.
	const std::string escape =
		"fire_simulation\n{\n\tname lantern_fire\n\tcache ../../handoff_escape\n}\n" + std::string( kElementGood );
	for( int prechecks = 1; prechecks >= 0; --prechecks )
	{
		const std::string L = std::string( "6 containment (" ) + ( prechecks ? "pre-check" : "commit veto alone" ) + "): ";
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		es->ForTest_SetOutputPathPrechecks( prechecks != 0 );
		const std::string before = DocText( ext.job );
		const Asked ask = Ask( h, "build_element", ArgsFor( "build_element" ) );
		const JsonValue r = Tool( h, "build_element", Answer( ask.ticket, escape ) );
		const std::string after = DocText( ext.job );
		Check( after.find( "handoff_escape" ) == std::string::npos, L + "a path outside the root never reaches the document" );
		Check( JsonSerialize( r.get( "rejected" ) ).find( prechecks ? "output" : "refused at commit" ) != std::string::npos,
		       L + "and the result says why: " + JsonSerialize( r.get( "rejected" ) ).substr( 0, 300 ) );
		( void )before;
	}

	// Revoke: the latch fires after the hand-off; the answer commits nothing.
	{
		std::shared_ptr<HarnessRevocationLatch> latch = std::make_shared<HarnessRevocationLatch>();
		Rig ext;
		ext.Load( scenePath, true );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, latch );
		const std::string before = DocText( ext.job );
		const RISE::Cst::CstHeadVersion head = ext.Head();
		const Asked ask = Ask( h, "build_element", ArgsFor( "build_element" ) );
		latch->Revoke();
		const JsonValue r = Tool( h, "build_element", Answer( ask.ticket, kElementGood ) );
		Check( ask.asked && DocText( ext.job ) == before && ext.Head() == head && ext.controller->ListAgentActivity( 0 ).empty(),
		       "6 a revoke between the hand-off and the answer commits nothing" );
		Check( JsonSerialize( r ).find( "revoked" ) != std::string::npos, "6 ... and the result says so: " + JsonSerialize( r ).substr( 0, 240 ) );
	}

	// An edit open in the window: refused as busy, and the ticket survives.
	for( const VerbCase& c : cases )
	{
		const std::string L = std::string( "6 busy, " ) + c.verb + ": ";
		Rig ext;
		ext.Load( scenePath, true );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath );
		const std::string before = DocText( ext.job );
		Asked ask = Ask( h, c.verb, ArgsFor( c.verb ) );
		for( std::size_t i = 0; i + 1 < c.answers.size() && ask.asked; ++i ) ask = Ask( h, c.verb, Answer( ask.ticket, c.answers[i] ) );
		Check( ask.asked && ext.controller->BeginTransaction(), L + "(premise) a ticket is out and a transaction opens" );
		const JsonValue r = Tool( h, c.verb, Answer( ask.ticket, c.answers.back() ) );
		Check( r.get( "refusal" ).asString() == "busy" && r.get( "retriable" ).asBool( false ) && DocText( ext.job ) == before,
		       L + "an answer during an open edit is refused as busy: " + JsonSerialize( r ).substr( 0, 200 ) );
		if( std::string( c.verb ) != "build_element" )   // its prompt reads nothing live
			Check( Tool( h, c.verb, ArgsFor( c.verb ) ).get( "refusal" ).asString() == "busy", L + "so is a fresh start" );
		ext.controller->EndTransaction();
		Check( Tool( h, c.verb, Answer( ask.ticket, c.answers.back() ) ).get( "ok" ).asBool( false ) && DocText( ext.job ) != before,
		       L + "the same ticket works once the edit is closed" );
	}

	// A co-edit landing after the ticket check, before this answer's commit.
	{
		Rig ext;
		ext.Load( scenePath, false );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath, nullptr, &es );
		const Asked ask = Ask( h, "populate_scene", Obj() );
		// Deterministic: the session's test seam runs a competing edit between the
		// version check and the first commit.
		Job* job = ext.job;
		es->ForTest_SetBeforeHandoffCommit( [job]() {
			job->ApplyCstParamEditChecked( "ball", "sphere_geometry", "radius", 0, "0.65" );
		} );
		const JsonValue r = Tool( h, "populate_scene", Answer( ask.ticket, kPopulationGood ) );
		es->ForTest_SetBeforeHandoffCommit( std::function<void()>() );
		Check( r.get( "refusal" ).asString() == "head_moved", "6 an edit that lands after the ticket check still refuses the answer: " + JsonSerialize( r ).substr( 0, 200 ) );
		Check( DocText( ext.job ).find( "0.65" ) != std::string::npos && DocText( ext.job ).find( "ball_two" ) == std::string::npos,
		       "6 ... the co-edit stays and the answer lands nothing" );
	}
}

//////////////////////////////////////////////////////////////////////
// 7. Visibility, and the in-app path
//////////////////////////////////////////////////////////////////////

static void TestVisibilityAndInApp( const std::string& scenePath )
{
	std::printf( "=== 7. visibility and the in-app path ===\n" );
	static const char* const kVerbs[] = { "build_element", "light_scene", "populate_scene", "environment_scene", "frame_scene" };
	struct Case { const char* label; McpSessionClass cls; AgentAutonomy aut; bool listed; };
	const Case cases[] = {
		{ "Headless/Commit",   McpSessionClass::Headless,  AgentAutonomy::Commit,  true },
		{ "GuiFull/Commit",    McpSessionClass::GuiFull,   AgentAutonomy::Commit,  true },
		{ "Headless/Read",     McpSessionClass::Headless,  AgentAutonomy::Read,    true },
		{ "Headless/Propose",  McpSessionClass::Headless,  AgentAutonomy::Propose, false },
		{ "GuiReview/Propose", McpSessionClass::GuiReview, AgentAutonomy::Propose, false } };
	for( const Case& c : cases ) {
		AgentMcpAdapter a( nullptr, c.aut, c.cls );
		JsonValue env; std::string err;
		JsonParse( a.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}" ), env, err );
		const JsonValue& tools = env.get( "result" ).get( "tools" );
		for( const char* v : kVerbs ) {
			const JsonValue* t = nullptr;
			for( std::size_t i = 0; i < tools.size(); ++i ) if( tools.at( i ).get( "name" ).asString() == v ) t = &tools.at( i );
			Check( ( t != nullptr ) == c.listed, std::string( "7 " ) + c.label + ( c.listed ? " lists " : " hides " ) + v );
			if( !t ) continue;
			const JsonValue& props = t->get( "inputSchema" ).get( "properties" );
			Check( props.has( "ticket" ) && props.has( "completion" ) && props.has( "promptOffset" ) && !t->get( "inputSchema" ).has( "required" ),
			       std::string( "7 " ) + c.label + " " + v + " documents the hand-off parameters and requires none" );
		}
	}
	// Read refuses them at dispatch.
	{
		Rig r;
		r.Load( scenePath, false );
		std::unique_ptr<AgentSession> s = r.Session();
		s->SetDeclaredScenePath( scenePath );
		AgentMcpAdapter ro( std::move( s ), AgentAutonomy::Read, McpSessionClass::Headless );
		Check( Tool( ro, "light_scene", Obj() ).get( "error" ).asString().find( "-32011" ) != std::string::npos, "7 a read-only session is refused, not handed a prompt" );
	}
	// In-app: the InProcess surface is untouched.
	{
		Rig r;
		r.Load( scenePath, false );
		const std::string before = DocText( r.job );
		r.harness.reset( new AgentMcpAdapter( r.Session(), AgentAutonomy::Commit, McpSessionClass::InProcess ) );
		for( const char* v : { "light_scene", "populate_scene", "environment_scene", "frame_scene" } ) {
			const JsonValue x = Tool( *r.harness, v, With( With( Obj(), "ticket", "abc" ), "completion", "def" ) );
			Check( !x.get( "ok" ).asBool( true ) && x.get( "capabilityRefusal" ).asBool( false ) && !x.has( "needsCompletion" ) && !x.has( "headVersion" ),
			       std::string( "7 in-app without a completer, " ) + v + " still states the missing capability" );
		}
		Check( DocText( r.job ) == before, "7 ... and changes nothing" );
		JsonValue env; std::string err;
		JsonParse( r.harness->HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}" ), env, err );
		const std::string list = JsonSerialize( env );
		Check( list.find( "needsCompletion" ) == std::string::npos && list.find( "promptOffset" ) == std::string::npos,
		       "7 the InProcess tool text does not mention the hand-off" );
	}
	// A completer on an external session is never called.
	{
		Rig r;
		r.Load( scenePath, false );
		std::vector<std::string> prompts;
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = r.Harness( McpSessionClass::Headless, scenePath, nullptr, &es );
		es->SetTextCompleter( Canned( { kPopulationGood }, &prompts ) );
		Check( Ask( h, "populate_scene", Obj() ).asked && prompts.empty(), "7 an external class never spends a provider completion, even if one were installed" );
	}
	// The in-app call caps bound provider spending, not hand-offs.
	{
		Rig r;
		r.Load( scenePath, false );
		AgentMcpAdapter& h = r.Harness( McpSessionClass::Headless, scenePath );
		bool all = true;
		for( int i = 0; i <= AgentSession::kEnvironmentSceneMaxPerSession; ++i ) all = all && Ask( h, "environment_scene", Obj() ).asked;
		Check( all, "7 the per-session provider cap does not limit hand-offs" );
	}
}

//////////////////////////////////////////////////////////////////////
// 8. The review fix round
//////////////////////////////////////////////////////////////////////

static void CoEdit( SceneEditController* c, const char* target, const char* kind, const char* param, const std::string& value )
{
	for( int i = 0; i < 400; ++i ) {
		const SceneEditController::AgentCommitResult r =
			c->ApplyAgentParamEdit( String( target ), String( kind ), String( param ), String( value.c_str() ), nullptr );
		if( r.applied || !r.retriable ) return;
		std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
	}
}

static std::string Head( const JsonValue& r ) { return JsonSerialize( r.get( "headVersion" ) ); }

//! 8.1 (P1): no walk of the retained Document outside the commit lock.
static void TestReadsUseACopy( const std::string& scenePath )
{
	std::printf( "=== 8.1 document walks use a locked copy ===\n" );
	{
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		const Asked a1 = Ask( h, "light_scene", Obj() );
		const Asked a2 = Ask( h, "light_scene", Answer( a1.ticket, kSources ) );
		int walks = 0;
		TestController* c = ext.controller;
		es->ForTest_SetAfterHeadCopy( [&walks, c]() {
			// The commit that frees the Document the copy came from, in the middle
			// of the walk.  Run under ASan this is a use-after-free on a raw pointer.
			++walks;
			CoEdit( c, "lamp", "omni_light", "power", std::to_string( 40 + walks ) );
		} );
		const JsonValue r = Tool( h, "light_scene", Answer( a2.ticket, kLightsGood ) );
		es->ForTest_SetAfterHeadCopy( std::function<void()>() );
		Check( r.get( "ok" ).asBool( false ) && walks >= 1, "8.1 light_scene records its solo measurements from a copy of the document (" +
		       std::to_string( walks ) + " walk(s))" );
		Check( es->LightSoloMeasurements().count( "window_light" ) == 1 && es->LightSoloMeasurements().count( "lamp" ) == 1,
		       "8.1 ... and they are recorded although the document was replaced mid-walk" );
		Check( r.get( "documentMoved" ).asBool( false ), "8.1 ... and the co-edit is reported" );
	}
	{
		// The other raw walk the audit found: the camera-patch note, live once
		// frame_scene has measured a baseline.
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		Tool( h, "frame_scene", Answer( Ask( h, "frame_scene", Obj() ).ticket, kFramingGood ) );
		int walks = 0;
		TestController* c = ext.controller;
		es->ForTest_SetAfterHeadCopy( [&walks, c]() { ++walks; CoEdit( c, "lamp", "omni_light", "power", std::to_string( 40 + walks ) ); } );
		const JsonValue r = Tool( h, "frame_scene", Answer( Ask( h, "frame_scene", Obj() ).ticket, kFramingGood ) );
		es->ForTest_SetAfterHeadCopy( std::function<void()>() );
		Check( r.get( "ok" ).asBool( false ) && walks >= 1, "8.1 a camera patch resolves its target on a copy too (" + std::to_string( walks ) + ")" );
	}
	// All five, with the window's thread committing throughout the answer.
	for( const char* verb : { "build_element", "light_scene", "populate_scene", "environment_scene", "frame_scene" } )
	{
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		const std::string v = verb;
		Asked a;
		std::atomic<bool> go( false ), stop( false );
		std::atomic<int> edits( 0 );
		TestController* c = ext.controller;
		std::thread window( [&]() {
			while( !stop.load() ) {
				if( !go.load() ) { std::this_thread::sleep_for( std::chrono::microseconds( 200 ) ); continue; }
				CoEdit( c, "lamp", "omni_light", "power", std::to_string( 41 + edits.load() % 50 ) );
				++edits;
			}
		} );
		const char* const good = v == "build_element" ? kElementGood : v == "light_scene" ? kLightsGood :
			v == "populate_scene" ? kPopulationGood : v == "environment_scene" ? kEnvironmentGood : kFramingGood;
		// While a prompt is being measured and composed ...
		go.store( true );
		for( int i = 0; i < 3; ++i ) Ask( h, v, ArgsFor( v ) );
		go.store( false );
		std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );   // let the last edit finish
		// ... while an answer is judged and inserted (the first commit then refuses it) ...
		a = Ask( h, v, ArgsFor( v ) );
		if( v == "light_scene" ) a = Ask( h, v, Answer( a.ticket, kSources ) );
		es->ForTest_SetBeforeHandoffCommit( [&go, &edits]() {
			const int from = edits.load();
			go.store( true );
			for( int i = 0; i < 1000 && edits.load() < from + 1; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		} );
		Check( Tool( h, v, Answer( a.ticket, good ) ).get( "refusal" ).asString() == "head_moved", "8.1 " + v + " is refused while the window commits" );
		es->ForTest_SetBeforeHandoffCommit( std::function<void()>() );
		go.store( false );
		std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
		// ... and while its report is measured.
		a = Ask( h, v, ArgsFor( v ) );
		if( v == "light_scene" ) a = Ask( h, v, Answer( a.ticket, kSources ) );
		edits.store( 0 );
		es->ForTest_SetBeforeHandoffReport( [&go, &edits]() {
			go.store( true );
			for( int i = 0; i < 1000 && edits.load() < 2; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		} );
		const JsonValue r = Tool( h, v, Answer( a.ticket, good ) );
		stop.store( true );
		window.join();
		es->ForTest_SetBeforeHandoffReport( std::function<void()>() );
		Check( r.get( "ok" ).asBool( false ) && r.get( "documentMoved" ).asBool( false ) && edits.load() >= 2,
		       "8.1 " + v + " reports while the window commits (" + std::to_string( edits.load() ) + " edits): " + JsonSerialize( r ).substr( 0, 160 ) );
	}
}

//! 8.2: a co-edit is never absorbed.
static void TestCoEditsAreNotAbsorbed( const std::string& scenePath )
{
	std::printf( "=== 8.2 co-edits during an answer ===\n" );
	const auto guarded = []( AgentMcpAdapter& h, const JsonValue& head ) {
		JsonValue p = With( With( With( Obj(), "target", "ball" ), "param", "radius" ), "value", "0.61" );
		p.set( "baseHeadVersion", head );
		return Tool( h, "propose_patch", p ).get( "status" ).asString();
	};
	{
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		const Asked a = Ask( h, "frame_scene", Obj() );
		TestController* c = ext.controller;
		es->ForTest_SetBeforeHandoffReport( [c]() { CoEdit( c, "", "camera", "fov", "77" ); } );
		const JsonValue r = Tool( h, "frame_scene", Answer( a.ticket, kFramingBad ) );
		es->ForTest_SetBeforeHandoffReport( std::function<void()>() );
		Check( DocText( ext.job ).find( "77" ) != std::string::npos, "8.2 (premise) the user's fov landed while the answer was being reported" );
		Check( !r.has( "needsCompletion" ) && !r.has( "ticket" ) && r.get( "documentMoved" ).asBool( false ) &&
		       r.get( "message" ).asString().find( "no repair step is offered" ) != std::string::npos && es->HandoffTicketCount() == 0,
		       "8.2 MONEY: no repair ticket is offered over the user's edit, and the result says why: " + r.get( "message" ).asString() );
		Check( guarded( h, r.get( "headVersion" ) ) == "conflict", "8.2 the result's headVersion does not vouch for the edit: a guarded edit conflicts" );
	}
	{
		// Landed, then co-edited: the version is the pass's own, not the latest.
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		const Asked a = Ask( h, "populate_scene", Obj() );
		TestController* c = ext.controller;
		RISE::Cst::CstHeadVersion own;
		Job* job = ext.job;
		es->ForTest_SetBeforeHandoffReport( [c, job, &own]() { own = job->GetCstHeadVersion(); CoEdit( c, "lamp", "omni_light", "power", "55" ); } );
		const JsonValue r = Tool( h, "populate_scene", Answer( a.ticket, kPopulationPartBad ) );
		es->ForTest_SetBeforeHandoffReport( std::function<void()>() );
		Check( !r.has( "ticket" ) && r.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( own.revision ) &&
		       guarded( h, r.get( "headVersion" ) ) == "conflict", "8.2 headVersion is the one the pass's own last commit left" );
	}
	{
		// Between two commits of one pass: the refused chunk and a spent isolation budget
		// make it commit element by element, and an edit slips in after the first.
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		const Asked a = Ask( h, "build_element", ArgsFor( "build_element" ) );
		TestController* c = ext.controller;
		bool slipped = false;
		ext.job->ForTest_SetCstBatchIsolationBudget( 1 );
		es->ForTest_SetAfterOwnCommit( [c, &slipped]() {
			if( !slipped ) { slipped = true; CoEdit( c, "lamp", "omni_light", "power", "66" ); }
		} );
		// One chunk that InsertChunks itself refuses, so the report has a per-chunk entry.
		const JsonValue r = Tool( h, "build_element", Answer( a.ticket, std::string( kElementGood ) +
			"standard_object\n{\n\tname lantern_lost\n\tgeometry no_such_geometry\n\tmaterial lantern_mat\n}\n" ) );
		es->ForTest_SetAfterOwnCommit( std::function<void()>() );
		Check( slipped && r.get( "ok" ).asBool( false ) && r.get( "landed" ).size() == 4, "8.2 (premise) an edit slipped in between the pass's commits" );
		Check( !r.has( "ticket" ) && r.get( "chunkResults" ).size() == 1 && Head( r.get( "chunkResults" ).at( 0 ) ) == Head( r ),
		       "8.2 no repair is offered, and the per-chunk result's version is the safe one too: " + JsonSerialize( r.get( "chunkResults" ) ).substr( 0, 200 ) );
		Check( r.get( "documentMoved" ).asBool( false ) && Head( r ) == Head( a.first ),
		       "8.2 then even the pass's own last version contains it, so the ticket's is reported (" + Head( r ) + ")" );
		Check( guarded( h, r.get( "headVersion" ) ) == "conflict", "8.2 ... and a guarded edit conflicts" );
	}
	{
		// The quiet case: the version IS safe, and works.
		Rig ext;
		ext.Load( scenePath, true );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath );
		const JsonValue r = Tool( h, "populate_scene", Answer( Ask( h, "populate_scene", Obj() ).ticket, kPopulationGood ) );
		Check( !r.has( "documentMoved" ) && guarded( h, r.get( "headVersion" ) ) == "applied", "8.2 with no co-edit the headVersion is good as a baseHeadVersion" );
	}
	{
		// The head pin, live: an edit after the ticket check, before the first commit.
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		for( const char* verb : { "build_element", "populate_scene", "frame_scene" } ) {
			const std::string v = verb;
			const Asked a = Ask( h, v, ArgsFor( v ) );
			TestController* c = ext.controller;
			std::string after;
			Job* job = ext.job;
			es->ForTest_SetBeforeHandoffCommit( [c, job, &after, &v]() {
				CoEdit( c, "lamp", "omni_light", "power", std::to_string( 50 + v.size() ) );
				after = DocText( job );
			} );
			const JsonValue r = Tool( h, v, Answer( a.ticket, v == "build_element" ? kElementGood : v == "populate_scene" ? kPopulationGood : kFramingGood ) );
			es->ForTest_SetBeforeHandoffCommit( std::function<void()>() );
			Check( r.get( "refusal" ).asString() == "head_moved" && !r.has( "headVersion" ) && DocText( ext.job ) == after,
			       "8.2 GuiFull " + v + ": the commit itself refuses a head that moved, and only the user's edit is in: " + JsonSerialize( r ).substr( 0, 160 ) );
		}
	}
}

//! Every response: bounded, valid UTF-8, the ticket first, omissions counted.
static void CheckBounded( const JsonValue& r, const std::string& L )
{
	Check( gLastLine.size() <= 40960, L + ": the response is within the output budget (" + std::to_string( gLastLine.size() ) + " bytes)" );
	Check( IsValidUtf8( gLastLine ), L + ": the response is valid UTF-8" );
	if( r.has( "needsCompletion" ) ) {
		const std::vector<std::pair<std::string, JsonValue> >& m = r.members();
		Check( m.size() > 4 && m[0].first == "needsCompletion" && m[1].first == "ticket" && m[2].first == "step" &&
		       gLastLine.find( "ticket" ) < 400, L + ": ticket and step come first" );
	}
}

static void TestBoundedResponses( const std::string& scenePath )
{
	std::printf( "=== 8.3 bounded responses ===\n" );
	std::string manyAmbient, manyDistinct;
	for( int i = 0; i < 300; ++i )
		manyAmbient += "ambient_light\n{\n\tname lantern_amb" + std::to_string( i ) + "\n\tcolor 1 1 1\n\tpower 1\n}\n";
	for( int i = 0; i < 300; ++i )
		manyDistinct += "uniformcolor_painter\n{\n\tname wrong" + std::to_string( i ) + std::string( 60, 'q' ) + "\n\tcolor 1 1 1\n}\n";
	const std::string hugeName = "uniformcolor_painter\n{\n\tname " + std::string( 100000, 'n' ) + "\n\tcolor 1 1 1\n}\n";
	struct Case { const char* label; const char* verb; std::string text; std::size_t total; };
	const std::vector<Case> cases = {
		{ "300 chunks, one shared refusal", "build_element",     manyAmbient,  300 },
		{ "300 distinct refusals",          "build_element",     manyDistinct, 300 },
		{ "a 100 KB name",                  "build_element",     hugeName,       1 },
		{ "256 KB of }",                    "populate_scene",    std::string( 256 * 1024, '}' ), AgentSession::kHandoffMaxProblems + 1 },
		{ "256 KB of {}",                   "environment_scene", [] { std::string t; while( t.size() + 2 <= 256 * 1024 ) t += "{}"; return t; }(), AgentSession::kHandoffMaxProblems + 1 },
		{ "256 KB of {",                    "frame_scene",       std::string( 256 * 1024, '{' ), 2 } };
	for( const Case& c : cases )
	{
		const std::string L = std::string( "8.3 " ) + c.label;
		Rig ext;
		ext.Load( scenePath, false );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
		const std::string before = DocText( ext.job );
		const Asked a = Ask( h, c.verb, ArgsFor( c.verb ) );
		const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
		const JsonValue r = Tool( h, c.verb, Answer( a.ticket, c.text ) );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		std::printf( "    %-32s %6zu-byte answer -> %6zu-byte response, %.0f ms\n", c.label, c.text.size(), gLastLine.size(), ms );
		CheckBounded( r, L );
		const std::size_t omitted = r.has( "rejectedOmitted" ) ? static_cast<std::size_t>( r.get( "rejectedOmitted" ).asNumber() ) : 0;
		Check( r.get( "rejected" ).size() >= 1 && r.get( "rejected" ).size() + omitted == c.total, L + ": rejections shown + omitted = all (" +
		       std::to_string( r.get( "rejected" ).size() ) + " + " + std::to_string( omitted ) + " of " + std::to_string( c.total ) + ")" );
		Check( DocText( ext.job ) == before, L + ": nothing landed" );
		// The repair prompt is usable too: every page within budget.
		const Asked again = Ask( h, c.verb, With( Obj(), "ticket", r.get( "ticket" ).asString() ) );
		Check( again.asked && again.largestLine <= 40960 && again.promptBytes <= 128 * 1024,
		       L + ": the repair prompt pages within the budget (" + std::to_string( again.promptBytes ) + " bytes)" );
	}
	// The shared refusal is stated once.
	{
		Rig ext;
		ext.Load( scenePath, false );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
		std::string few;
		for( int i = 0; i < 6; ++i ) few += "ambient_light\n{\n\tname lantern_amb" + std::to_string( i ) + "\n\tcolor 1 1 1\n\tpower 1\n}\n";
		const JsonValue r = Tool( h, "build_element", Answer( Ask( h, "build_element", ArgsFor( "build_element" ) ).ticket, few ) );
		const JsonValue& rej = r.get( "rejected" );
		Check( rej.size() == 6 && rej.at( 0 ).get( "reason" ).asString().size() > 200 && rej.at( 5 ).get( "reason" ).asString() == "same as rejected[0]",
		       "8.3 a refusal shared by six chunks is stated once: " + rej.at( 5 ).get( "reason" ).asString() );
		Check( r.get( "chunkResults" ).at( 0 ).get( "message" ).asString() == "same as rejected[0]", "8.3 ... across the lists too" );
	}
	// A success with many chunks keeps its parallel lists aligned.
	{
		Rig ext;
		ext.Load( scenePath, false );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
		std::string many;
		for( int i = 0; i < 400; ++i )
			many += "uniformcolor_painter\n{\n\tname lantern_" + std::string( 80, 'p' ) + std::to_string( i ) + "\n\tcolor 1 1 1\n}\n";
		const JsonValue r = Tool( h, "build_element", Answer( Ask( h, "build_element", ArgsFor( "build_element" ) ).ticket, many ) );
		CheckBounded( r, "8.3 400 landed chunks" );
		Check( r.get( "landed" ).size() > 10 && r.get( "landed" ).size() == r.get( "landedKinds" ).size() &&
		       r.get( "landed" ).size() == r.get( "landedAttempts" ).size() &&
		       r.get( "landed" ).size() + static_cast<std::size_t>( r.get( "landedOmitted" ).asNumber() ) == 400,
		       "8.3 landed, its kinds and its attempts are cut together and counted (" + std::to_string( r.get( "landed" ).size() ) + ")" );
	}
}

static void TestUtf8( const std::string& scenePath )
{
	std::printf( "=== 8.4 UTF-8 ===\n" );
	// The helpers.
	Check( IsValidUtf8( "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80" ) && !IsValidUtf8( "\xC3" ) && !IsValidUtf8( "\xC0\x80" ) &&
	       !IsValidUtf8( "\xED\xA0\x80" ) && !IsValidUtf8( "\xF4\x90\x80\x80" ) && !IsValidUtf8( "a\xFF" ), "8.4 IsValidUtf8 follows RFC 3629" );
	Check( Utf8CutLength( "ab\xE2\x82\xAC", 3 ) == 2 && Utf8CutLength( "ab\xE2\x82\xAC", 4 ) == 2 && Utf8CutLength( "ab\xE2\x82\xAC", 5 ) == 5 &&
	       Utf8CutLength( "abcdef", 3 ) == 3, "8.4 Utf8CutLength never splits a sequence" );

	const std::string euro = "\xE2\x82\xAC";
	std::string notes = "x";                       // 1 + 3n: byte 2000 falls inside a character
	while( notes.size() < 2400 ) notes += euro;
	for( const char* verb : { "build_element", "light_scene", "populate_scene", "environment_scene", "frame_scene" } )
	{
		const std::string v = verb;
		JsonValue args = With( Obj(), "notes", notes );
		if( v == "build_element" ) args = With( With( args, "element", "lantern" ), "height", 0.8 );
		Rig app;
		app.Load( scenePath, false );
		std::vector<std::string> prompts;
		AgentSession* s = app.InApp( { "nothing\n" }, &prompts );
		if( v == "build_element" ) s->FileBuildPlan( std::vector<AgentSession::AgentBuildPlanEntry>( 1, LanternEntry( true ) ) );
		Rpc( *app.inApp, v, args );
		Check( !prompts.empty() && IsValidUtf8( prompts[0] ) && prompts[0].find( euro ) != std::string::npos,
		       "8.4 " + v + ": long notes are cut between characters in the in-app prompt" );
		Rig ext;
		ext.Load( scenePath, false );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
		const Asked a = Ask( h, v, args );
		Check( a.asked && IsValidUtf8( gLastLine ) && a.prompt.find( "\xEF\xBF\xBD" ) == std::string::npos, "8.4 " + v + ": and in the hand-off's, with nothing replaced" );
	}
	{
		// A 240-byte source line and a 400-byte excerpt, both cut inside a character.
		Rig ext;
		ext.Load( scenePath, false );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
		std::string line = "a ";
		while( line.size() < 400 ) line += euro;
		const Asked b = Ask( h, "light_scene", Answer( Ask( h, "light_scene", Obj() ).ticket, line + "\n" ) );
		Check( b.asked && IsValidUtf8( b.prompt ) && b.prompt.find( "\xEF\xBF\xBD" ) == std::string::npos && b.prompt.find( "a " + euro ) != std::string::npos,
		       "8.4 a long source line is cut between characters" );
		std::string prose = "ab";
		while( prose.size() < 900 ) prose += euro;
		const JsonValue r = Tool( h, "light_scene", Answer( b.ticket, prose ) );
		Check( IsValidUtf8( gLastLine ) && r.get( "message" ).asString().find( euro ) != std::string::npos &&
		       r.get( "message" ).asString().find( "\xEF\xBF\xBD" ) == std::string::npos, "8.4 the excerpt of a refused answer is cut between characters" );
	}
	{
		// Bytes that are not UTF-8: refused on the way in, replaced on the way out.
		std::string bad = kSceneText;
		const std::size_t at = bad.find( "name ball_obj" );
		bad.insert( at + std::string( "name ball_obj" ).size(), "\xFF\xE9" );
		const std::string p = WriteScene( "latin1.RISEscene", bad );
		Rig ext;
		Check( ext.Load( p, false ), "8.4 (premise) a scene whose object name is not UTF-8 loads" );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, p, nullptr, &es );
		for( const char* v : { "populate_scene", "frame_scene", "light_scene" } ) {
			const Asked a = Ask( h, v, Obj() );
			Check( a.asked && IsValidUtf8( gLastLine ) && IsValidUtf8( a.prompt ) && a.prompt.size() == a.promptBytes,
			       std::string( "8.4 " ) + v + " over a scene that is not UTF-8 still answers valid JSON" );
		}
		Tool( h, "read_document", Obj() );
		Check( IsValidUtf8( gLastLine ), "8.4 so does read_document" );
		const Asked a = Ask( h, "populate_scene", Obj() );
		const std::string before = DocText( ext.job );
		const JsonValue r = Tool( h, "populate_scene", Answer( a.ticket, "standard_object\n{\n\tname caf\xE9\n\tgeometry ball\n\tmaterial mat_grey\n}\n" ) );
		Check( r.get( "refusal" ).asString() == "invalid_utf8" && DocText( ext.job ) == before && IsValidUtf8( gLastLine ),
		       "8.4 a completion that is not UTF-8 is refused: " + JsonSerialize( r ).substr( 0, 160 ) );
		Check( Tool( h, "populate_scene", Answer( a.ticket, kPopulationGood ) ).get( "ok" ).asBool( false ), "8.4 ... and the ticket is still good" );
		Check( Tool( h, "frame_scene", With( Obj(), "notes", "caf\xE9" ) ).get( "error" ).asString().find( "-32602" ) != std::string::npos,
		       "8.4 notes that are not UTF-8 are -32602" );
	}
}

static void TestRebuiltElement( const std::string& scenePath )
{
	std::printf( "=== 8.5 rebuilding an element ===\n" );
	Rig ext;
	ext.Load( scenePath, false );
	AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
	const JsonValue first = Tool( h, "build_element", Answer( Ask( h, "build_element", ArgsFor( "build_element" ) ).ticket, kElementGood ) );
	Check( first.get( "rootObject" ).asString() == "lantern_element_root" && first.has( "rootReused" ) && !first.get( "rootReused" ).asBool( true ) &&
	       first.get( "rootTransform" ).get( "position" ).asString() == "0 0 0", "8.5 a first build reports a new root at the origin" );
	Tool( h, "propose_patch", With( With( With( With( Obj(), "target", "lantern_element_root" ), "kind", "standard_object" ), "param", "position" ), "value", "3 0 1" ) );
	JsonValue names = JsonValue::MakeArray();
	for( const char* n : { "lantern_body", "lantern_body_geo", "lantern_mat", "lantern_pnt" } ) names.push_back( JsonValue::MakeString( n ) );
	JsonValue rm = Obj();
	rm.set( "targets", names );
	Tool( h, "remove_chunks", rm );
	Check( DocText( ext.job ).find( "lantern_body" ) == std::string::npos && DocText( ext.job ).find( "lantern_element_root" ) != std::string::npos,
	       "8.5 (premise) the old build is gone and its moved root is not" );
	const JsonValue again = Tool( h, "build_element", Answer( Ask( h, "build_element", ArgsFor( "build_element" ) ).ticket, kElementGood ) );
	Check( again.get( "rootObject" ).asString() == "lantern_element_root" && again.get( "rootReused" ).asBool( false ) &&
	       again.get( "rootTransform" ).get( "position" ).asString() == "3 0 1" &&
	       again.get( "message" ).asString().find( "reused as it stands (position 3 0 1" ) != std::string::npos,
	       "8.5 MONEY: a rebuild says the root was reused and where it stands: " + JsonSerialize( again.get( "rootTransform" ) ) + " " + again.get( "message" ).asString() );
	const IObject* body = ext.job->GetObjects()->GetItem( "lantern_body" );
	Check( body && std::fabs( body->getBoundingBox().ll.x - 2.8 ) < 1e-6, "8.5 ... which is where the new objects are" );
	// Nothing lands: the root is still reported.
	const JsonValue none = Tool( h, "build_element", Answer( Ask( h, "build_element", ArgsFor( "build_element" ) ).ticket, kElementGood ) );
	Check( none.get( "landed" ).size() == 0 && none.get( "rootObject" ).asString() == "lantern_element_root" && none.get( "rootReused" ).asBool( false ),
	       "8.5 a rebuild over the old chunks lands nothing and still names the root" );
}

static void TestRefusalReasonsAndBounds( const std::string& scenePath )
{
	std::printf( "=== 8.6-8.10 bounds, busy, re-reads, revoke ===\n" );
	{
		Rig ext;
		ext.Load( scenePath, false );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath, nullptr, &es );
		const JsonValue r = Tool( h, "populate_scene", With( Obj(), "notes", std::string( AgentSession::kHandoffMaxNotesBytes + 1, 'n' ) ) );
		Check( r.get( "error" ).asString().find( "8192" ) != std::string::npos && es->HandoffTicketCount() == 0, "8.6 over-long notes are refused with the limit, and store nothing" );
		Check( Ask( h, "populate_scene", With( Obj(), "notes", std::string( AgentSession::kHandoffMaxNotesBytes, 'n' ) ) ).asked, "8.6 notes at the limit are fine" );

		// 8.8: the repair step keeps its wording on a re-read.
		const JsonValue interim = Tool( h, "populate_scene", Answer( Ask( h, "populate_scene", Obj() ).ticket, kPopulationPartBad ) );
		const JsonValue reread  = Tool( h, "populate_scene", With( Obj(), "ticket", interim.get( "ticket" ).asString() ) );
		Check( reread.get( "optional" ).asBool( false ) && reread.get( "nextStep" ).asString().find( "you may stop here" ) != std::string::npos &&
		       interim.get( "nextStep" ).asString().find( "you may stop here" ) != std::string::npos, "8.8 a re-read repair ticket is still optional and says so" );

		// 8.10: too many chunks.
		std::string many;
		for( std::size_t i = 0; i <= AgentSession::kHandoffMaxChunks; ++i )
			many += "standard_object\n{\n\tname m" + std::to_string( i ) + "\n\tgeometry ball\n\tmaterial mat_grey\n}\n";
		const std::string before = DocText( ext.job );
		const Asked a = Ask( h, "populate_scene", Obj() );
		const JsonValue t = Tool( h, "populate_scene", Answer( a.ticket, many ) );
		Check( t.get( "refusal" ).asString() == "too_many_chunks" && DocText( ext.job ) == before, "8.10 an answer over the chunk limit is refused whole" );
		Check( Ask( h, "populate_scene", With( Obj(), "ticket", a.ticket ) ).asked, "8.10 ... and its ticket is still good" );
	}
	// 8.7: busy names its cause.
	{
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, nullptr, &es );
		ext.controller->BeginTransaction();
		const JsonValue edit = Tool( h, "populate_scene", Obj() );
		ext.controller->EndTransaction();
		Check( edit.get( "refusal" ).asString() == "busy" && edit.get( "retriable" ).asBool( false ) &&
		       edit.get( "message" ).asString().find( "an edit or gesture is open" ) != std::string::npos, "8.7 an open edit: " + edit.get( "message" ).asString() );

		// A render takes the controller after the ticket check.
		const Asked a = Ask( h, "populate_scene", Obj() );
		std::atomic<bool> holding( false ), release( false );
		std::thread render;
		TestController* c = ext.controller;
		es->ForTest_SetBeforeHandoffCommit( [&]() {
			render = std::thread( [&]() {
				c->RunPreviewRenderParked( [&]() {
					holding.store( true );
					while( !release.load() ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
				} );
			} );
			while( !holding.load() ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		} );
		const JsonValue busy = Tool( h, "populate_scene", Answer( a.ticket, kPopulationGood ) );
		release.store( true );
		if( render.joinable() ) render.join();
		es->ForTest_SetBeforeHandoffCommit( std::function<void()>() );
		Check( busy.get( "refusal" ).asString() == "busy" && busy.get( "retriable" ).asBool( false ) &&
		       busy.get( "message" ).asString().find( "a render is running" ) != std::string::npos, "8.7 a running render: " + busy.get( "message" ).asString() );
		Check( Tool( h, "populate_scene", Answer( a.ticket, kPopulationGood ) ).get( "ok" ).asBool( false ), "8.7 ... and the ticket survived it" );

		ext.controller->Stop();
		const JsonValue gone = Tool( h, "populate_scene", Obj() );
		Check( gone.get( "refusal" ).asString() == "busy" && !gone.get( "retriable" ).asBool( true ) &&
		       gone.get( "message" ).asString().find( "being closed" ) != std::string::npos &&
		       gone.get( "message" ).asString().find( "retry" ) == std::string::npos, "8.7 a closing scene is not retriable: " + gone.get( "message" ).asString() );
	}
	// 8.10: a revoke stops a long answer where it stands.
	{
		std::shared_ptr<HarnessRevocationLatch> latch = std::make_shared<HarnessRevocationLatch>();
		Rig ext;
		ext.Load( scenePath, true );
		AgentSession* es = nullptr;
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::GuiFull, scenePath, latch, &es );
		std::string many;
		for( int i = 0; i < 400; ++i ) many += "uniformcolor_painter\n{\n\tname lantern_p" + std::to_string( i ) + "\n\tcolor 1 1 1\n}\n";
		const std::string before = DocText( ext.job );
		const Asked a = Ask( h, "build_element", ArgsFor( "build_element" ) );
		int prepared = 0;
		es->ForTest_SetAfterDeferHook( [&prepared, latch]( std::size_t i ) { ++prepared; if( i == 5 ) latch->Revoke(); } );
		const JsonValue r = Tool( h, "build_element", Answer( a.ticket, many ) );
		es->ForTest_SetAfterDeferHook( std::function<void( std::size_t )>() );
		Check( prepared == 6 && DocText( ext.job ) == before, "8.10 MONEY: a revoke at the 6th of 400 chunks stops the answer there (" + std::to_string( prepared ) + " prepared)" );
		Check( r.get( "refusal" ).asString() == "revoked", "8.10 ... and says so: " + JsonSerialize( r ).substr( 0, 200 ) );
	}
}

static void TestHouseBans( const std::string& scenePath )
{
	std::printf( "=== 8.11 house bans ===\n" );
	struct Ban { const char* label; const char* verb; const char* text; const char* never; const char* says; };
	const Ban bans[] = {
		{ "ambient_light", "light_scene", "ambient_light\n{\n\tname amb\n\tcolor 1 1 1\n\tpower 1\n}\n", "ambient_light", "ambient" },
		{ "ambient_light", "build_element", "ambient_light\n{\n\tname lantern_amb\n\tcolor 1 1 1\n\tpower 1\n}\n", "ambient_light", "ambient" },
		{ "a frozen chunk", "build_element", "isotropic_phong_material\n{\n\tname lantern_phong\n\trd pnt_grey\n\trs pnt_grey\n\tN 10\n}\n", "isotropic_phong_material", "frozen" },
		{ "a frozen chunk", "light_scene", "isotropic_phong_material\n{\n\tname lit_phong\n\trd pnt_grey\n\trs pnt_grey\n\tN 10\n}\n", "isotropic_phong_material", "frozen" },
		{ "a blocked rasterizer", "build_element", "bdpt_pel_rasterizer\n{\n\tname lantern_bdpt\n\tsamples 4\n}\n", "bdpt_pel_rasterizer", "SPECIALIZED rasterizer" },
		{ "a rasterizer", "light_scene", "pathtracing_pel_rasterizer\n{\n\tsamples 4096\n}\n", "4096", "rasterizer" },
		{ "a rasterizer", "environment_scene", "bdpt_pel_rasterizer\n{\n\tsamples 4\n}\n", "bdpt_pel_rasterizer", "rasterizer" } };
	for( const Ban& b : bans )
	{
		const std::string L = std::string( "8.11 " ) + b.verb + ", " + b.label;
		Rig ext;
		ext.Load( scenePath, false );
		AgentMcpAdapter& h = ext.Harness( McpSessionClass::Headless, scenePath );
		const std::string before = DocText( ext.job );
		Asked a = Ask( h, b.verb, ArgsFor( b.verb ) );
		if( std::string( b.verb ) == "light_scene" ) a = Ask( h, b.verb, Answer( a.ticket, kSources ) );
		const JsonValue r = Tool( h, b.verb, Answer( a.ticket, b.text ) );
		const JsonValue r2 = Tool( h, b.verb, Answer( r.get( "ticket" ).asString(), b.text ) );   // the repair step is no way round it
		Check( r.get( "rejected" ).size() == 1 && r.get( "rejected" ).at( 0 ).get( "reason" ).asString().find( b.says ) != std::string::npos,
		       L + " is refused: " + r.get( "rejected" ).at( 0 ).get( "reason" ).asString().substr( 0, 160 ) );
		Check( DocText( ext.job ) == before && DocText( ext.job ).find( b.never ) == std::string::npos && r2.get( "rejected" ).size() == 2,
		       L + " never lands, on the repair step either" );
	}
}

//! The guides' examples, checked against the advertised schemas: every
//! `verb{...}` in a "## Example" section uses known properties of the right type.
static void TestGuideExamples()
{
	std::printf( "=== 8.9 guide examples match the schemas ===\n" );
	AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, McpSessionClass::Headless );
	JsonValue env; std::string err;
	JsonParse( a.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}" ), env, err );
	const JsonValue& tools = env.get( "result" ).get( "tools" );
	std::size_t examples = 0;
	for( const char* verb : { "build_element", "light_scene", "populate_scene", "environment_scene", "frame_scene",
	                          "file_build_plan", "finish_element", "reopen_element", "place_element" } )   // the last four: doc 93 P4
	{
		const AgentSkillResult g = AgentSession::ReadSkill( std::string( "tool:" ) + verb );
		const std::size_t at = g.markdown.find( "## Example" );
		Check( g.ok && at != std::string::npos, std::string( "8.9 " ) + verb + " has an example" );
		if( at == std::string::npos ) continue;
		const std::string ex = g.markdown.substr( at );
		for( std::size_t i = 0; i < tools.size(); ++i ) {
			const std::string name = tools.at( i ).get( "name" ).asString();
			const JsonValue& props = tools.at( i ).get( "inputSchema" ).get( "properties" );
			for( std::size_t p = ex.find( "`" + name + "{" ); p != std::string::npos; p = ex.find( "`" + name + "{", p + 1 ) ) {
				++examples;
				std::size_t k = p + name.size() + 2;
				while( k < ex.size() && ex[k] != '}' ) {
					std::size_t e = k;
					while( e < ex.size() && ( std::isalnum( static_cast<unsigned char>( ex[e] ) ) || ex[e] == '_' ) ) ++e;
					const std::string key = ex.substr( k, e - k );
					Check( !key.empty() && props.has( key ), std::string( "8.9 " ) + verb + ": " + name + "." + key + " is a property" );
					if( key.empty() ) break;
					k = e;
					if( k < ex.size() && ex[k] == ':' ) {          // key:value (a bare key stands for "pass it on")
						const char c = ex[++k];
						const std::string want = props.get( key ).get( "type" ).asString();
						const std::string got  = c == '"' ? "string" : c == '[' ? "array" : c == '{' ? "object" : ( c == 't' || c == 'f' ) ? "boolean" : "number";
						Check( want == got, std::string( "8.9 " ) + verb + ": " + name + "." + key + " is written as its schema's " + want + " (" + got + ")" );
						int depth = 0;
						bool quoted = false;
						for( ; k < ex.size(); ++k ) {
							if( quoted ) { if( ex[k] == '\\' ) ++k; else if( ex[k] == '"' ) quoted = false; continue; }
							if( ex[k] == '"' ) quoted = true;
							else if( ex[k] == '[' || ex[k] == '{' ) ++depth;
							else if( ex[k] == ']' ) --depth;
							else if( depth == 0 && ( ex[k] == ',' || ex[k] == '}' ) ) break;
						}
					}
					while( k < ex.size() && ( ex[k] == ',' || ex[k] == ' ' ) ) ++k;
				}
			}
		}
	}
	Check( examples >= 12, "8.9 (premise) the examples were found (" + std::to_string( examples ) + ")" );
}

//////////////////////////////////////////////////////////////////////
// 9. An answer whose batch falls back to one commit per chunk
//////////////////////////////////////////////////////////////////////

//! Several broken chunks exhaust the batch's isolation budget, and every good
//! chunk is then its own commit.  Those commits are the pass's own: the head pin
//! must not take the second one for someone else's edit.
static void TestChunkByChunkLanding( const std::string& scenePath )
{
	std::printf( "=== 9. an answer that lands chunk by chunk ===\n" );
	const std::string broken = std::string( kElementGood ) +
		"standard_object\n{\n\tname lantern_ghost_a\n\tgeometry lantern_body_geo\n\tmaterial lantern_no_mat\n}\n"
		"standard_object\n{\n\tname lantern_ghost_b\n\tgeometry lantern_no_geo\n\tmaterial lantern_mat\n}\n";
	for( int c = 0; c < 4; ++c ) {
		const bool live = ( c & 1 ) != 0, rootThere = ( c & 2 ) != 0;   // a root left by an earlier attempt: no commit of this pass comes first
		const std::string L = std::string( live ? "9 GuiFull" : "9 Headless" ) + ( rootThere ? ", root already there: " : ": " );
		Rig ext;
		ext.Load( scenePath, live );
		ext.job->ForTest_SetCstBatchIsolationBudget( 0 );   // straight to the per-chunk fallback
		AgentMcpAdapter& h = ext.Harness( live ? McpSessionClass::GuiFull : McpSessionClass::Headless, scenePath );
		if( rootThere )
			Tool( h, "insert_chunk", With( Obj(), "chunkText", "standard_object\n{\n\tname lantern_element_root\n}\n" ) );
		const Asked q = Ask( h, "build_element", With( With( Obj(), "element", "lantern" ), "height", 0.8 ) );
		const JsonValue r = Tool( h, "build_element", Answer( q.ticket, broken ) );
		Check( r.get( "ok" ).asBool( false ) && r.get( "landed" ).size() == 4 && r.get( "rejected" ).size() == 2,
		       L + "every good chunk lands and only the broken ones are refused: " + JsonSerialize( r ).substr( 0, 300 ) );
		Check( !r.get( "documentMoved" ).asBool( false ) && r.get( "step" ).asString() == "repair" &&
		       r.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( ext.Head().revision ),
		       L + "nobody else edited, so the repair step is offered against the head the last chunk left" );
	}
}

int main()
{
	std::printf( "=== AgentCompletionHandoffTest ===\n" );
	const std::string scene = WriteScene( "handoff.RISEscene", kSceneText );
	TestParity( scene );
	TestDirectElement( scene );
	TestRepairStep( scene );
	TestTickets( scene );
	TestPaging( scene );
	TestGuiFull( scene );
	TestVisibilityAndInApp( scene );
	TestReadsUseACopy( scene );
	TestCoEditsAreNotAbsorbed( scene );
	TestBoundedResponses( scene );
	TestUtf8( scene );
	TestRebuiltElement( scene );
	TestRefusalReasonsAndBounds( scene );
	TestHouseBans( scene );
	TestGuideExamples();
	TestChunkByChunkLanding( scene );
	std::error_code ec;
	std::filesystem::remove_all( ScratchDir(), ec );
	std::printf( "AgentCompletionHandoffTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}
