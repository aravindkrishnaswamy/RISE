//////////////////////////////////////////////////////////////////////
//
//  AgentStagedBuildTest.cpp - doc 93 P4 (Part B): the staged build
//    (file_build_plan, finish_element, reopen_element, place_element) offered to
//    an external harness over MCP.
//
//    Sections
//      1. The whole flow, headless and in a window: file a plan, build two
//         elements by hand-off, finish, reopen, place, then the four
//         scene-wide passes.  In the window every commit is a labelled undo
//         step, and the document equals the in-app one.
//      2. Nothing is compelled: every construction refusal the in-app session
//         fires stays silent for an external one, with a plan, without one,
//         and whatever the session's mode.
//      3. The life of a plan: filing again, ending, the user's edits, undo and
//         redo, revert_to_revision, new_scene, a scene switch and a revoke.
//      4. Two clients of one window have two plans.
//      5. The window commits at the worst moment, or is busy.
//      6. Bounds: plan inputs, response size, one image, UTF-8.
//      7. Visibility.
//      8. An element's root object lands in the commit of its first object, or
//         not at all: the caller's baseHeadVersion, refused objects, composites,
//         the per-element fallback.  Scene-wide passes belong to no element.  A
//         root an earlier plan left is reported, and so is all it moves.
//         A batch, its per-element fallback and a session without a plan give
//         the same verdicts; composites of any shape are never refused because
//         of the plan.
//      9. Answers a harness can act on: a banned chunk does not take the rest of
//         an answer with it, and a refusal says why instead of "see log".
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentDiagnostic.h"
#include "../src/Library/Agent/AgentHarnessEndpoint.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Job.h"
#include "../src/Library/SceneEditor/SceneEditController.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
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
	"pinhole_camera\n{\n\tname cam\n\tlocation 0 0.5 4\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_grey\n\tcolor 0.5 0.5 0.5\n}\n\n"
	"lambertian_material\n{\n\tname mat_grey\n\treflectance pnt_grey\n}\n\n"
	"sphere_geometry\n{\n\tname ball\n\tradius 0.5\n}\n\n"
	"standard_object\n{\n\tname ball_obj\n\tgeometry ball\n\tmaterial mat_grey\n\tposition 0 -2 0\n}\n\n"
	"omni_light\n{\n\tname lamp\n\tposition 2 3 4\n\tcolor 1 1 1\n\tpower 40\n}\n";

static std::string ScratchDir()
{
	static std::string dir;
	if( dir.empty() ) {
		dir = TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		dir += std::to_string( TestSupport::CurrentProcessId() ) + "_staged";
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

static JsonValue Parse( const std::string& text )
{
	JsonValue v; std::string err;
	if( !JsonParse( text, v, err ) ) { Check( false, "test JSON parses: " + text.substr( 0, 200 ) + ": " + err ); return JsonValue::MakeObject(); }
	return v;
}

struct Reply
{
	JsonValue   r = JsonValue::MakeObject();   //!< the inner result, or {"error":<text>}
	std::size_t images = 0;
	std::size_t textBytes = 0;                  //!< the response line without its image blocks
	std::string line;
};

static Reply Call( AgentMcpAdapter& a, const std::string& tool, const JsonValue& args )
{
	JsonValue p = JsonValue::MakeObject();
	p.set( "name", JsonValue::MakeString( tool ) );
	p.set( "arguments", args );
	JsonValue req = JsonValue::MakeObject();
	req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	req.set( "id", JsonValue::MakeNumber( 1 ) );
	req.set( "method", JsonValue::MakeString( "tools/call" ) );
	req.set( "params", p );
	Reply out;
	out.line = a.HandleLine( JsonSerialize( req ) );
	out.textBytes = out.line.size();
	JsonValue env; std::string err;
	JsonParse( out.line, env, err );
	if( env.has( "error" ) ) { out.r.set( "error", JsonValue::MakeString( JsonSerialize( env.get( "error" ) ) ) ); return out; }
	const JsonValue& content = env.get( "result" ).get( "content" );
	std::string text;
	for( std::size_t i = 0; i < content.size(); ++i ) {
		if( content.at( i ).get( "type" ).asString() == "image" ) { ++out.images; out.textBytes -= content.at( i ).get( "data" ).asString().size(); }
		else text = content.at( i ).get( "text" ).asString();
	}
	if( env.get( "result" ).get( "isError" ).asBool( false ) ) { out.r.set( "error", JsonValue::MakeString( text ) ); return out; }
	JsonParse( text, out.r, err );
	return out;
}

static JsonValue Tool( AgentMcpAdapter& a, const std::string& tool, const JsonValue& args ) { return Call( a, tool, args ).r; }
static JsonValue Tool( AgentMcpAdapter& a, const std::string& tool, const std::string& args ) { return Call( a, tool, Parse( args ) ).r; }
static JsonValue Obj() { return JsonValue::MakeObject(); }
static JsonValue With( JsonValue o, const char* k, const std::string& v ) { o.set( k, JsonValue::MakeString( v ) ); return o; }
static std::string Show( const JsonValue& v ) { return JsonSerialize( v ).substr( 0, 400 ); }
static bool Has( const std::string& t, const std::string& s ) { return t.find( s ) != std::string::npos; }
static bool Lists( const JsonValue& arr, const std::string& name )
{
	for( std::size_t i = 0; i < arr.size(); ++i ) if( arr.at( i ).asString() == name ) return true;
	return false;
}

static JsonValue Insert( AgentMcpAdapter& a, const std::string& chunk ) { return Tool( a, "insert_chunk", With( Obj(), "chunkText", chunk ) ); }

//! Start a clean-room verb and answer it (light_scene: both steps).
static JsonValue Run( AgentMcpAdapter& a, const std::string& verb, const JsonValue& args, const std::string& answer )
{
	JsonValue r = Tool( a, verb, args );
	for( int step = 0; step < 3 && r.get( "needsCompletion" ).asBool( false ) && !r.get( "optional" ).asBool( false ); ++step )
		r = Tool( a, verb, With( With( Obj(), "ticket", r.get( "ticket" ).asString() ), "completion",
		                         r.get( "step" ).asString() == "sources" ? std::string( "a window on the left\n" ) : answer ) );
	return r;
}

static std::string Element( const std::string& p )
{
	return "uniformcolor_painter\n{\n\tname " + p + "_pnt\n\tcolor 0.7 0.6 0.2\n}\n"
		"lambertian_material\n{\n\tname " + p + "_mat\n\treflectance " + p + "_pnt\n}\n"
		"box_geometry\n{\n\tname " + p + "_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n"
		"standard_object\n{\n\tname " + p + "_body\n\tgeometry " + p + "_geo\n\tmaterial " + p + "_mat\n\tposition 0 0.4 0\n}\n";
}

static const char* const kPlan =
	"{\"elements\":[{\"element\":\"lantern\",\"pieces\":[\"body\",\"handle\"],\"construction\":[\"primitive\"],\"outline\":\"0 0; 1 0; 1 2; 0 2\"},"
	"{\"element\":\"stool\",\"pieces\":[\"seat\"],\"construction\":\"primitive\",\"outline\":\"0 0; 2 0; 2 1; 0 1\",\"view\":\"side\"}]}";
static const char* const kLights =
	"rect_light\n{\n\tname window_light\n\tcenter -2 1 0\n\tsize 1 1\n\tfacing 1 0 0\n\tcolor 1 1 1\n\texitance 12\n}\n";
static const char* const kPopulation =
	"standard_object\n{\n\tname ball_two\n\tgeometry ball\n\tmaterial mat_grey\n\tposition 1.2 0 -0.5\n}\n";
static const char* const kDome = "uniformcolor_painter\n{\n\tname dome_sky\n\tcolor 0.3 0.4 0.6\n}\n";
static const char* const kCamera =
	"pinhole_camera\n{\n\tname cam\n\tlocation 0 1 6\n\tlookat 0 0.2 0\n\tup 0 1 0\n\tfov 35\n}\n";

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

struct Rig
{
	Job*            job = nullptr;
	TestController* controller = nullptr;
	std::string     path;
	std::vector<std::unique_ptr<AgentMcpAdapter> > harnesses;
	std::vector<AgentSession*>                     sessions;

	~Rig()
	{
		harnesses.clear();
		if( controller ) { controller->Stop(); delete controller; }
		if( job ) job->release();
	}
	bool Load( const std::string& p, bool live )
	{
		path = p;
		job = new Job();
		if( !job->LoadAsciiSceneViaCst( p.c_str() ) ) return false;
		if( live ) { controller = new TestController( *job ); controller->Start(); }
		return true;
	}
	std::unique_ptr<AgentSession> Session( AgentSession::AgentSessionMode mode = AgentSession::AgentSessionMode::Refining )
	{
		return AgentSession::WrapJobWithSessionMode( job, mode, AgentAuthority::Owner, std::shared_ptr<AgentImageCache>(), controller );
	}
	AgentMcpAdapter& Harness( AgentSession::AgentSessionMode mode = AgentSession::AgentSessionMode::Refining,
	                          std::shared_ptr<const ICstCommitVeto> veto = std::shared_ptr<const ICstCommitVeto>(),
	                          AgentAutonomy autonomy = AgentAutonomy::Commit )
	{
		std::unique_ptr<AgentSession> s = Session( mode );
		s->SetDeclaredScenePath( controller ? path : std::string() );
		if( !controller ) { s = Session( mode ); }
		if( controller ) s->SetSessionLabel( "harness:claude-code#" + std::to_string( harnesses.size() + 1 ) );
		if( veto ) s->SetHostCommitVeto( veto );
		sessions.push_back( s.get() );
		harnesses.push_back( std::unique_ptr<AgentMcpAdapter>( new AgentMcpAdapter( std::move( s ), autonomy,
			controller ? McpSessionClass::GuiFull : McpSessionClass::Headless ) ) );
		return *harnesses.back();
	}
	std::string Doc() const { return DocText( job ); }
};

static bool UserEdit( SceneEditController* c, const char* target, const char* kind, const char* param, const std::string& value )
{
	for( int i = 0; i < 400; ++i ) {
		const SceneEditController::AgentCommitResult r =
			c->ApplyAgentParamEdit( String( target ), String( kind ), String( param ), String( value.c_str() ), nullptr );
		if( r.applied ) return true;
		if( !r.retriable ) return false;
		std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
	}
	return false;
}

static bool Undo( SceneEditController* c )
{
	for( int i = 0; i < 400; ++i ) { if( c->Undo() ) return true; std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); }
	return false;
}
static bool Redo( SceneEditController* c )
{
	for( int i = 0; i < 400; ++i ) { if( c->Redo() ) return true; std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); }
	return false;
}

//! The text of the chunk `kind` named `name`, or "".
static std::string ChunkOf( const std::string& doc, const std::string& kind, const std::string& name )
{
	for( std::size_t at = doc.find( kind + "\n{" ); at != std::string::npos; at = doc.find( kind + "\n{", at + 1 ) ) {
		const std::string body = doc.substr( at, doc.find( "\n}", at ) - at );
		if( Has( body + "\n", "name " + name + "\n" ) ) return body + "\n";
	}
	return std::string();
}

//////////////////////////////////////////////////////////////////////
// 1. The whole flow
//////////////////////////////////////////////////////////////////////

static void TestFlow( const std::string& scene, bool live )
{
	const std::string L = live ? "1 window: " : "1 headless: ";
	std::printf( "=== 1. the whole flow (%s) ===\n", live ? "GuiFull" : "Headless" );
	Rig rig;
	Check( rig.Load( scene, live ), L + "(premise) the scene loads" );
	AgentMcpAdapter& h = rig.Harness();
	AgentSession* s = rig.sessions[0];
	const std::string original = rig.Doc();

	// File.
	const Reply filed = Call( h, "file_build_plan", Parse( kPlan ) );
	const JsonValue& f = filed.r;
	Check( f.get( "filed" ).asBool( false ) && f.get( "activeElement" ).asString() == "lantern" && f.get( "phase" ).asString() == "pieces",
	       L + "filing makes the first element active: " + Show( f ) );
	Check( f.get( "elements" ).size() == 2 && f.get( "elements" ).at( 0 ).get( "prefix" ).asString() == "lantern_" &&
	       f.get( "elements" ).at( 0 ).get( "rootObject" ).asString() == "lantern_element_root" &&
	       f.get( "elements" ).at( 1 ).get( "view" ).asString() == "side" && f.get( "elements" ).at( 1 ).get( "pointCount" ).asNumber() == 4,
	       L + "the response gives what the caller does not know: prefixes, root objects, what the outlines measured" );
	Check( f.get( "next" ).size() >= 3 && filed.images == 1, L + "... the calls that follow, and one image of the outlines" );
	Check( rig.Doc() == original, L + "filing changes nothing in the document" );

	// Build element 1 by hand-off, in the plan's terms.
	const JsonValue asked = Tool( h, "build_element", std::string( "{\"element\":\"lantern\",\"height\":0.8}" ) );
	const std::string prompt = asked.get( "prompt" ).asString();
	Check( asked.get( "needsCompletion" ).asBool( false ) && Has( prompt, "handle" ) && Has( prompt, "0 0; 1 0; 1 2; 0 2" ),
	       L + "build_element's prompt carries the plan's pieces and outline" );
	const JsonValue wrong = Tool( h, "build_element", std::string( "{\"element\":\"stool\",\"height\":0.5}" ) );
	Check( !wrong.get( "ok" ).asBool( true ) && Has( wrong.get( "message" ).asString(), "reopen_element" ),
	       L + "an element that is not active is not built, and the message names the way: " + Show( wrong ) );
	const JsonValue b1 = Tool( h, "build_element", With( With( Obj(), "ticket", asked.get( "ticket" ).asString() ), "completion", Element( "lantern" ) ) );
	Check( b1.get( "ok" ).asBool( false ) && b1.get( "landed" ).size() == 4, L + "the answer lands: " + Show( b1 ) );
	Check( s->ChunkElement( "lantern_body" ) == "lantern" && Has( ChunkOf( rig.Doc(), "standard_object", "lantern_body" ), "parent lantern_element_root" ),
	       L + "its chunks are recorded against the element and its object hangs under the root" );

	// Finish: facts and one image.
	const Reply fin = Call( h, "finish_element", Obj() );
	Check( fin.r.get( "ok" ).asBool( false ) && fin.r.get( "element" ).asString() == "lantern" && fin.r.get( "nextElement" ).asString() == "stool" &&
	       Lists( fin.r.get( "chunks" ), "lantern_body" ) && Lists( fin.r.get( "piecesNamed" ), "body" ) && Lists( fin.r.get( "piecesNotNamed" ), "handle" ),
	       L + "finish_element reports the element and opens the next: " + Show( fin.r ) );
	Check( fin.r.get( "rendered" ).asBool( false ) && fin.r.get( "isolate" ).asString() == "lantern_body" && fin.images == 1,
	       L + "... with one image of it alone" );
	Check( !Has( fin.r.get( "message" ).asString(), "refused" ), L + "... and no talk of refusals" );

	// Element 2 by hand, with ordinary verbs.
	JsonValue chunks = JsonValue::MakeArray();
	chunks.push_back( JsonValue::MakeString( "box_geometry\n{\n\tname stool_geo\n\twidth 1\n\theight 0.5\n\tdepth 1\n}\n" ) );
	chunks.push_back( JsonValue::MakeString( "standard_object\n{\n\tname stool_seat\n\tgeometry stool_geo\n\tmaterial mat_grey\n\tposition 0 0.25 0\n}\n" ) );
	JsonValue ic = Obj(); ic.set( "chunks", chunks );
	Check( Tool( h, "insert_chunks", ic ).get( "applied" ).asNumber() == 2 && s->ChunkElement( "stool_seat" ) == "stool" &&
	       Has( ChunkOf( rig.Doc(), "standard_object", "stool_seat" ), "parent stool_element_root" ),
	       L + "chunks inserted by hand belong to the active element too" );
	const JsonValue fin2 = Tool( h, "finish_element", Obj() );
	Check( fin2.get( "ok" ).asBool( false ) && !fin2.has( "nextElement" ) && fin2.get( "phase" ).asString() == "compose",
	       L + "after the last element the plan is done: " + Show( fin2 ) );
	Check( !Tool( h, "finish_element", Obj() ).get( "ok" ).asBool( true ), L + "finishing again does nothing and says so" );

	// Reopen, add, finish.
	const JsonValue re = Tool( h, "reopen_element", std::string( "{\"element\":\"lantern\"}" ) );
	Check( re.get( "ok" ).asBool( false ) && re.get( "phase" ).asString() == "pieces" && Lists( re.get( "unfinished" ), "lantern" ) && Lists( re.get( "chunks" ), "lantern_body" ),
	       L + "reopen_element goes back: " + Show( re ) );
	Check( Insert( h, "standard_object\n{\n\tname lantern_handle\n\tgeometry lantern_geo\n\tmaterial lantern_mat\n\tposition 0 1 0\n\tscale 0.2 0.2 0.2\n}\n" ).get( "applied" ).asBool( false ) &&
	       s->ChunkElement( "lantern_handle" ) == "lantern", L + "a chunk added then is the reopened element's" );
	const JsonValue fin3 = Tool( h, "finish_element", Obj() );
	Check( Lists( fin3.get( "piecesNamed" ), "handle" ) && fin3.get( "phase" ).asString() == "compose", L + "and finishing it again sees the new piece" );
	Check( !Tool( h, "reopen_element", std::string( "{\"element\":\"ladder\"}" ) ).get( "ok" ).asBool( true ), L + "an element not in the plan cannot be reopened" );

	// Place.
	const std::string beforePlace = rig.Doc();
	const std::size_t activity = live ? rig.controller->ListAgentActivity( 0 ).size() : 0;
	const JsonValue pl = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 -0.5\",\"scale\":\"2\",\"orientation\":\"0 90 0\"}" ) );
	Check( pl.get( "ok" ).asBool( false ) && pl.get( "status" ).asString() == "applied" && pl.get( "root" ).asString() == "lantern_element_root" &&
	       Lists( pl.get( "objects" ), "lantern_body" ) && Lists( pl.get( "objects" ), "lantern_handle" ), L + "place_element moves the whole element: " + Show( pl ) );
	const std::string root = ChunkOf( rig.Doc(), "standard_object", "lantern_element_root" );
	Check( Has( root, "position 1 0 -0.5" ) && Has( root, "scale 2 2 2" ) && Has( root, "orientation 0 90 0" ), L + "by its root object alone: " + root );
	Check( pl.get( "bbox" ).get( "min" ).size() == 3 && pl.get( "bbox" ).get( "min" ).at( 0 ).asNumber() > 0.5, L + "and reports the box in the world" );
	{
		const RISE::Cst::CstHeadVersion v = rig.job->GetCstHeadVersion();
		Check( pl.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( v.revision ), L + "with the head it left" );
	}
	if( live ) {
		Check( rig.controller->ListAgentActivity( 0 ).size() == activity + 1, L + "one commit, in the activity feed" );
		Check( Has( rig.controller->UndoLabel().c_str(), "claude-code: place_element" ), L + "labelled (" + std::string( rig.controller->UndoLabel().c_str() ) + ")" );
		Check( Undo( rig.controller ) && rig.Doc() == beforePlace, L + "one undo takes the placement back" );
		Check( Redo( rig.controller ) && Has( rig.Doc(), "position 1 0 -0.5" ), L + "and redo puts it back" );
	}
	const std::string placed = rig.Doc();
	Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 -0.5\",\"scale\":\"2\",\"orientation\":\"0 90 0\"}" ) );
	Check( rig.Doc() == placed, L + "placing it there again changes nothing" );
	Check( Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"2 0 0\",\"baseHeadVersion\":{\"uuid\":1,\"revision\":1}}" ) ).get( "status" ).asString() == "conflict" &&
	       rig.Doc() == placed, L + "a stale baseHeadVersion is a conflict" );
	Check( !Tool( h, "place_element", std::string( "{\"element\":\"ladder\",\"position\":\"0 0 0\"}" ) ).get( "ok" ).asBool( true ), L + "an element not in the plan is not placed" );

	// The first full-frame render after the last element is the render anchor, as in-app.
	Check( !s->HasRenderAnchor(), L + "(premise) no render has become the anchor" );
	Tool( h, "render", std::string( "{\"imageMaxEdge\":32}" ) );
	Check( s->HasRenderAnchor(), L + "the first whole render after the last element becomes the anchor" );

	// The four scene-wide passes, with the plan finished.
	Check( Run( h, "light_scene", Obj(), kLights ).get( "ok" ).asBool( false ) && Has( rig.Doc(), "name window_light" ), L + "light_scene runs" );
	Check( Run( h, "populate_scene", Obj(), kPopulation ).get( "ok" ).asBool( false ) && Has( rig.Doc(), "name ball_two" ), L + "populate_scene runs" );
	Check( Run( h, "environment_scene", Obj(), kDome ).get( "ok" ).asBool( false ) && Has( rig.Doc(), "radiance_map dome_sky" ), L + "environment_scene runs" );
	Check( Run( h, "frame_scene", Obj(), kCamera ).get( "ok" ).asBool( false ) && Has( rig.Doc(), "0 1 6" ), L + "frame_scene runs" );
	Check( s->ChunkElement( "ball_two" ).empty() && s->ChunkElement( "window_light" ).empty() && !Has( ChunkOf( rig.Doc(), "standard_object", "ball_two" ), "parent" ),
	       L + "what they add belongs to no element once every element is finished" );
	const JsonValue shot = Tool( h, "render", std::string( "{\"isolate\":\"lantern_body\",\"target\":\"lantern\",\"imageMaxEdge\":64}" ) );
	Check( shot.get( "ok" ).asBool( true ) && shot.has( "target" ) && shot.get( "target" ).get( "element" ).asString() == "lantern",
	       L + "render{target} compares with the filed outline: " + Show( shot ) );

	// End.
	const std::string built = rig.Doc();
	const JsonValue end = Tool( h, "file_build_plan", std::string( "{\"elements\":[]}" ) );
	Check( end.get( "ended" ).asBool( false ) && !end.get( "filed" ).asBool( true ) && end.get( "phase" ).asString() == "plan" && !s->BuildPlanFiled(),
	       L + "an empty list ends the plan: " + Show( end ) );
	Check( rig.Doc() == built, L + "and leaves the scene" );
	Check( !Tool( h, "file_build_plan", std::string( "{\"elements\":[]}" ) ).get( "ended" ).asBool( true ), L + "ending twice says there was none" );
	Check( !Tool( h, "finish_element", Obj() ).get( "ok" ).asBool( true ), L + "nothing is left to finish" );
	Check( Insert( h, "standard_object\n{\n\tname loose\n\tgeometry ball\n\tmaterial mat_grey\n}\n" ).get( "applied" ).asBool( false ) &&
	       s->ChunkElement( "loose" ).empty() && !Has( ChunkOf( rig.Doc(), "standard_object", "loose" ), "parent" ), L + "a chunk inserted now belongs to no element" );
	const JsonValue direct = Tool( h, "build_element", std::string( "{\"element\":\"jug\",\"height\":0.3,\"pieces\":[\"body\"]}" ) );
	Check( direct.get( "needsCompletion" ).asBool( false ), L + "and build_element takes its description in the call again" );
}

//! The document the staged flow leaves is the one the in-app verbs leave.
static void TestSameDocumentAsInApp( const std::string& scene )
{
	Rig app;
	app.Load( scene, false );
	std::unique_ptr<AgentSession> s = app.Session();
	std::vector<AgentSession::AgentBuildPlanEntry> plan( 1 );
	plan[0].element = "lantern"; plan[0].pieces.push_back( "body" ); plan[0].construction.push_back( "primitive" ); plan[0].outline = "0 0; 1 0; 1 2; 0 2";
	s->FileBuildPlan( plan );
	s->InsertChunk( "box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n" );
	s->InsertChunk( "standard_object\n{\n\tname lantern_body\n\tgeometry lantern_geo\n\tmaterial mat_grey\n}\n" );
	s->FinishElement();
	s->PlaceElement( "lantern", "1 0 0", "2", "0 45 0" );

	Rig ext;
	ext.Load( scene, false );
	AgentMcpAdapter& h = ext.Harness();
	Tool( h, "file_build_plan", std::string( "{\"elements\":[{\"element\":\"lantern\",\"pieces\":[\"body\"],\"construction\":[\"primitive\"],\"outline\":\"0 0; 1 0; 1 2; 0 2\"}]}" ) );
	Insert( h, "box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n" );
	Insert( h, "standard_object\n{\n\tname lantern_body\n\tgeometry lantern_geo\n\tmaterial mat_grey\n}\n" );
	Tool( h, "finish_element", Obj() );
	Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\",\"scale\":\"2\",\"orientation\":\"0 45 0\"}" ) );
	Check( ext.Doc() == app.Doc() && Has( ext.Doc(), "position 1 0 0" ), "1 the staged document equals the in-app one" );
}

//////////////////////////////////////////////////////////////////////
// 2. Nothing is compelled
//////////////////////////////////////////////////////////////////////

struct Step { const char* what; std::function<JsonValue( AgentMcpAdapter& )> run; };

//! Every call that a construction refusal intercepts in-app, in an order that
//! arms each one.  `staged` files a plan first and walks it.
static std::vector<std::pair<std::string, JsonValue> > Battery( AgentMcpAdapter& a, bool staged, bool armAll )
{
	std::vector<std::pair<std::string, JsonValue> > out;
	const auto note = [&]( const char* what, const JsonValue& r ) { out.push_back( std::make_pair( std::string( what ), r ) ); };
	const auto patch = [&]( const char* t, const char* p, const char* v ) {
		return Tool( a, "propose_patch", With( With( With( Obj(), "target", t ), "param", p ), "value", v ) ); };
	if( !staged ) {
		note( "geometry with no plan filed", Insert( a, "sphere_geometry\n{\n\tname free_geo\n\tradius 0.2\n}\n" ) );
		note( "a scaffold with no plan filed", Tool( a, "insert_geometry_scaffold",
			std::string( "{\"family\":\"blended_vessel\",\"name\":\"vs\",\"size\":0.5,\"detail\":0.3,\"aspect\":1.2}" ) ) );
		note( "a light", Insert( a, kLights ) );
		note( "a camera edit", patch( "cam", "fov", "41" ) );
		note( "a render", Tool( a, "render", std::string( "{\"quality\":\"draft\"}" ) ) );
		note( "removing an object", Tool( a, "remove_chunk", std::string( "{\"target\":\"ball_obj\"}" ) ) );
		return out;
	}
	Tool( a, "file_build_plan", std::string( kPlan ) );
	note( "the first geometry by hand, though a clean room is available", Insert( a, "box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n" ) );
	if( armAll ) for( int i = 0; i < 3; ++i ) Insert( a, "box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n" );
	Tool( a, "finish_element", Obj() );
	note( "editing another element's chunk", patch( "lantern_geo", "width", "0.5" ) );
	note( "removing another element's chunk", Tool( a, "remove_chunk", std::string( "{\"target\":\"lantern_geo\"}" ) ) );
	Insert( a, "box_geometry\n{\n\tname stool_geo\n\twidth 1\n\theight 0.5\n\tdepth 1\n}\n" );
	Insert( a, "standard_object\n{\n\tname stool_seat\n\tgeometry stool_geo\n\tmaterial mat_grey\n}\n" );
	Tool( a, "finish_element", Obj() );
	note( "new geometry after the last element", Insert( a, "sphere_geometry\n{\n\tname late_geo\n\tradius 0.2\n}\n" ) );
	note( "a light by hand before light_scene", Insert( a, kLights ) );
	note( "a camera edit before frame_scene", patch( "cam", "fov", "41" ) );
	note( "a camera by hand before frame_scene", Insert( a, "pinhole_camera\n{\n\tname second\n\tlocation 0 1 6\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 35\n}\n" ) );
	note( "a render before populate_scene", Tool( a, "render", std::string( "{\"quality\":\"draft\"}" ) ) );
	note( "frame_scene before populate_scene", Tool( a, "frame_scene", Obj() ) );
	note( "removing a finished element's object", Tool( a, "remove_chunk", std::string( "{\"target\":\"stool_seat\"}" ) ) );
	return out;
}

static bool Worked( const JsonValue& r )
{
	if( r.has( "error" ) ) return false;
	if( r.has( "needsCompletion" ) ) return true;
	if( r.has( "applied" ) ) return r.get( "applied" ).isBool() ? r.get( "applied" ).asBool( false ) : r.get( "applied" ).asNumber() > 0;
	return r.get( "ok" ).asBool( true );
}

static void TestNothingCompelled( const std::string& scene )
{
	std::printf( "=== 2. nothing is compelled ===\n" );
	for( const bool live : { false, true } )
	for( const bool staged : { false, true } )
	for( const bool building : { false, true } )
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness( building ? AgentSession::AgentSessionMode::Building : AgentSession::AgentSessionMode::Refining );
		// A completer makes the clean-room refusals eligible; no external session has
		// one, which must not be the only thing standing between it and a refusal.
		AgentSession::AgentTextCompleter c;
		c.supported = true; c.providerName = "mock"; c.modelId = "m";
		c.complete = []( const std::string& ) { return AgentSession::AgentTextCompletionOutcome(); };
		rig.sessions[0]->SetTextCompleter( c );
		const std::string L = std::string( "2 " ) + ( live ? "GuiFull" : "Headless" ) + ( staged ? ", with a plan" : ", without a plan" ) +
			( building ? ", session unpinned: " : ": " );
		for( const auto& r : Battery( h, staged, false ) ) {
			Check( Worked( r.second ), L + r.first + " goes through: " + Show( r.second ) );
			Check( !Has( JsonSerialize( r.second ), "stops intercepting" ) && !Has( JsonSerialize( r.second ), "stopped intercepting" ), L + r.first + " spends no refusal" );
		}
		const AgentSession* s = rig.sessions[0];
		Check( s->BuildPlanGateRefusalCount() == 0 && s->BuildPhaseRefusalCount() == 0 && !s->BuildPlanGateGaveUp() && !s->BuildPhaseGaveUp(),
		       L + "no gate counted anything" );
	}
	// The control: the same calls in-app, in a session that is building, are
	// refused -- so the battery does reach the gates.
	std::size_t refused = 0;
	for( const bool staged : { false, true } )
	{
		Rig rig;
		rig.Load( scene, false );
		std::unique_ptr<AgentSession> s = rig.Session( AgentSession::AgentSessionMode::Building );
		AgentSession::AgentTextCompleter c;
		c.supported = true; c.providerName = "mock"; c.modelId = "m";
		c.complete = []( const std::string& ) { return AgentSession::AgentTextCompletionOutcome(); };
		s->SetTextCompleter( c );
		AgentMcpAdapter a( std::move( s ), AgentAutonomy::Commit, McpSessionClass::InProcess );
		for( const auto& r : Battery( a, staged, false ) ) if( !Worked( r.second ) ) ++refused;
	}
	Check( refused >= 4, "2 (control) in-app, a building session is refused in this battery (" + std::to_string( refused ) + " times)" );
}

//////////////////////////////////////////////////////////////////////
// 3. The life of a plan
//////////////////////////////////////////////////////////////////////

static void TestLifecycle( const std::string& scene )
{
	std::printf( "=== 3. the life of a plan ===\n" );
	// Filing again, finishing, reopening and ending retire open tickets.
	{
		const char* const kChange[] = { "file_build_plan", "finish_element", "reopen_element", "ending" };
		for( const char* change : kChange )
		for( const char* verb : { "build_element", "environment_scene" } )
		{
			const std::string L = std::string( "3 " ) + change + " with a " + verb + " ticket open: ";
			Rig rig;
			rig.Load( scene, false );
			AgentMcpAdapter& h = rig.Harness();
			Tool( h, "file_build_plan", std::string( kPlan ) );
			const JsonValue ask = Tool( h, verb, std::string( verb ) == "build_element" ? Parse( "{\"element\":\"lantern\",\"height\":1}" ) : Obj() );
			const std::string change1 = change;
			if( change1 == "file_build_plan" ) Tool( h, "file_build_plan", std::string( kPlan ) );
			else if( change1 == "finish_element" ) Tool( h, "finish_element", Obj() );
			else if( change1 == "reopen_element" ) Tool( h, "reopen_element", std::string( "{\"element\":\"stool\"}" ) );
			else Tool( h, "file_build_plan", std::string( "{\"elements\":[]}" ) );
			const std::string before = rig.Doc();
			const JsonValue r = Tool( h, verb, With( With( Obj(), "ticket", ask.get( "ticket" ).asString() ), "completion",
			                                         std::string( verb ) == "build_element" ? Element( "lantern" ) : std::string( kDome ) ) );
			Check( ask.get( "needsCompletion" ).asBool( false ) && r.get( "refusal" ).asString() == "plan_changed" && rig.Doc() == before,
			       L + "its answer would go to the wrong element, so it is refused: " + Show( r ) );
		}
		// Reopening the element that is already active changes nothing, so a ticket stands.
		Rig rig;
		rig.Load( scene, false );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		const JsonValue ask = Tool( h, "build_element", std::string( "{\"element\":\"lantern\",\"height\":1}" ) );
		Tool( h, "reopen_element", std::string( "{\"element\":\"lantern\"}" ) );
		Check( Tool( h, "build_element", With( With( Obj(), "ticket", ask.get( "ticket" ).asString() ), "completion", Element( "lantern" ) ) ).get( "ok" ).asBool( false ),
		       "3 reopening the active element keeps its ticket" );
	}
	// Filing again replaces; a bad filing changes nothing.
	{
		Rig rig;
		rig.Load( scene, false );
		AgentMcpAdapter& h = rig.Harness();
		AgentSession* s = rig.sessions[0];
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, "box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n" );
		Tool( h, "finish_element", Obj() );
		const JsonValue bad = Tool( h, "file_build_plan", std::string( "{\"elements\":[{\"element\":\"x\",\"pieces\":[\"a\"],\"construction\":[\"primitive\"],\"outline\":\"0 0; 1 1\"}]}" ) );
		Check( bad.has( "error" ) && s->ActiveElement() == "stool" && s->ChunkElement( "lantern_geo" ) == "lantern", "3 a filing that is refused leaves the plan as it was" );
		const std::string doc = rig.Doc();
		const JsonValue again = Tool( h, "file_build_plan", std::string( "{\"elements\":[{\"element\":\"crate\",\"pieces\":[\"a\"],\"construction\":[\"primitive\"],\"outline\":\"0 0; 1 0; 1 1\"}]}" ) );
		Check( again.get( "replacedPreviousPlan" ).asBool( false ) && s->ActiveElement() == "crate" && s->BuildPlan().size() == 1 &&
		       s->ChunkElement( "lantern_geo" ).empty() && rig.Doc() == doc, "3 filing again replaces the plan and its records, not the scene" );
	}
	// The user's undo, redo and removals.
	{
		Rig rig;
		rig.Load( scene, true );
		AgentMcpAdapter& h = rig.Harness();
		AgentSession* s = rig.sessions[0];
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Check( Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) ).get( "ok" ).asBool( false ), "3 (premise) the lantern is built" );
		Check( Insert( h, "standard_object\n{\n\tname lantern_handle\n\tgeometry lantern_geo\n\tmaterial lantern_mat\n\tposition 0 1 0\n}\n" ).get( "applied" ).asBool( false ), "3 (premise) and a handle" );
		const std::string full = rig.Doc();
		Check( Undo( rig.controller ) && !Has( rig.Doc(), "lantern_handle" ), "3 (premise) the user undoes the handle" );
		const JsonValue fin = Tool( h, "finish_element", Obj() );
		Check( fin.get( "ok" ).asBool( false ) && !Lists( fin.get( "chunks" ), "lantern_handle" ) && Lists( fin.get( "missingChunks" ), "lantern_handle" ) &&
		       Lists( fin.get( "chunks" ), "lantern_body" ) && Lists( fin.get( "piecesNotNamed" ), "handle" ),
		       "3 an undone chunk is not reported as the element's, and is named: " + Show( fin ) );
		Check( s->ActiveElement() == "stool", "3 an undo leaves the plan and its active element alone" );
		Check( Redo( rig.controller ) && rig.Doc() == full, "3 (premise) the user redoes it" );
		const JsonValue re = Tool( h, "reopen_element", std::string( "{\"element\":\"lantern\"}" ) );
		Check( Lists( re.get( "chunks" ), "lantern_handle" ) && !re.has( "missingChunks" ), "3 after a redo it counts again: " + Show( re ) );
		const JsonValue pl = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) );
		Check( pl.get( "ok" ).asBool( false ) && Lists( pl.get( "objects" ), "lantern_handle" ), "3 and is placed with the element" );
		// The user moves the root, then the harness places it: absolute, and guarded when asked.
		const JsonValue head = pl.get( "headVersion" );
		Check( UserEdit( rig.controller, "lantern_element_root", "standard_object", "position", "9 9 9" ), "3 (premise) the user moves the root" );
		JsonValue guarded = Parse( "{\"element\":\"lantern\",\"position\":\"2 0 0\"}" );
		guarded.set( "baseHeadVersion", head );
		Check( Tool( h, "place_element", guarded ).get( "status" ).asString() == "conflict" && Has( rig.Doc(), "position 9 9 9" ),
		       "3 a placement guarded by the head it knew does not overwrite the user's move" );
		Check( Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"2 0 0\"}" ) ).get( "ok" ).asBool( false ) && !Has( rig.Doc(), "position 9 9 9" ),
		       "3 an unguarded one is absolute" );
		// The user deletes the whole element.
		JsonValue rm = Obj(), names = JsonValue::MakeArray();
		for( const char* n : { "lantern_handle", "lantern_body", "lantern_element_root" } ) names.push_back( JsonValue::MakeString( n ) );
		rm.set( "targets", names );
		std::unique_ptr<AgentSession> user = rig.Session();
		std::vector<std::string> gone; gone.push_back( "lantern_handle" ); gone.push_back( "lantern_body" ); gone.push_back( "lantern_element_root" );
		Check( user->RemoveChunks( gone ).applied, "3 (premise) someone removes the element's objects" );
		const JsonValue none = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"0 0 0\"}" ) );
		Check( !none.get( "ok" ).asBool( true ) && Has( none.get( "message" ).asString(), "root" ), "3 an element whose root is gone is not placed, and the message says why: " + Show( none ) );
		const JsonValue empty = Tool( h, "finish_element", Obj() );
		Check( empty.get( "ok" ).asBool( false ) && !empty.get( "rendered" ).asBool( true ) && empty.get( "missingChunks" ).size() == 3, "3 finishing it still works: " + Show( empty ) );
	}
	// revert_to_revision.
	{
		Rig rig;
		rig.Load( scene, false );
		AgentMcpAdapter& h = rig.Harness();
		AgentSession* s = rig.sessions[0];
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, "box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n" );
		const double with = static_cast<double>( rig.job->GetCstHeadVersion().revision );
		Tool( h, "revert_to_revision", std::string( "{\"revision\":1}" ) );
		Check( !Has( rig.Doc(), "lantern_geo" ) && s->ActiveElement() == "lantern" && s->BuildPlanFiled(), "3 revert_to_revision takes the chunk out and leaves the plan" );
		Tool( h, "revert_to_revision", std::string( "{\"revision\":" ) + std::to_string( static_cast<int>( with ) ) + "}" );
		Check( Has( rig.Doc(), "lantern_geo" ) && s->ChunkElement( "lantern_geo" ) == "lantern", "3 reverting the revert brings its record back" );
		Tool( h, "revert_to_revision", std::string( "{\"revision\":1}" ) );
		Tool( h, "file_build_plan", std::string( "{\"elements\":[{\"element\":\"crate\",\"pieces\":[\"a\"],\"construction\":[\"primitive\"],\"outline\":\"0 0; 1 0; 1 1\"}]}" ) );
		Tool( h, "revert_to_revision", std::string( "{\"revision\":" ) + std::to_string( static_cast<int>( with ) ) + "}" );
		Check( Has( rig.Doc(), "lantern_geo" ) && s->ChunkElement( "lantern_geo" ).empty(), "3 a record of a plan that was replaced does not come back with the chunk" );
	}
	// new_scene: a fresh session, so no plan, and it says so.
	{
		const std::string dir = ScratchDir() + "/proj";
		std::filesystem::create_directories( dir );
		const std::string path = dir + "/start.RISEscene";
		{ std::ofstream f( path.c_str(), std::ios::binary ); f << kSceneText; }
		std::unique_ptr<AgentSession> s = AgentSession::LoadFromFile( path, AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining );
		AgentMcpAdapter h( std::move( s ), AgentAutonomy::Commit, McpSessionClass::Headless );
		Tool( h, "file_build_plan", std::string( kPlan ) );
		const JsonValue ask = Tool( h, "build_element", std::string( "{\"element\":\"lantern\",\"height\":1}" ) );
		const JsonValue ns = Tool( h, "new_scene", std::string( "{\"path\":\"other.RISEscene\",\"discardUnsaved\":true}" ) );
		Check( ns.get( "ok" ).asBool( false ) && Has( ns.get( "message" ).asString(), "build plan was dropped" ), "3 new_scene drops the plan and says so: " + Show( ns ) );
		Check( !Tool( h, "finish_element", Obj() ).get( "ok" ).asBool( true ), "3 there is no plan in the new scene" );
		Check( Tool( h, "build_element", With( With( Obj(), "ticket", ask.get( "ticket" ).asString() ), "completion", Element( "lantern" ) ) ).get( "refusal" ).asString() == "unknown_ticket",
		       "3 nor the old ticket" );
		// Still an external session: no plan is demanded over the empty starter.
		Check( Insert( h, "sphere_geometry\n{\n\tname first\n\tradius 0.2\n}\n" ).get( "applied" ).asBool( false ), "3 and geometry goes in without one" );
		const JsonValue none = Tool( h, "file_build_plan", std::string( "{\"elements\":[]}" ) );
		Check( !none.has( "error" ) && !none.get( "ended" ).asBool( true ), "3 and the verbs keep their external form: " + Show( none ) );
	}
}

//! What ends a session in the window ends its plan: a scene switch, a change of
//! access, a revoke.  Through the product's endpoint.
static void TestWindowEndsPlans( const std::string& scene )
{
	const auto run = [&]( const char* how, const std::function<void( AgentHarnessEndpoint&, const AgentHarnessEndpoint::SceneSnapshot& )>& act ) {
		const std::string L = std::string( "3 " ) + how + ": ";
		Rig rig;
		rig.Load( scene, true );
		AgentHarnessEndpoint ep;
		AgentHarnessEndpoint::SceneSnapshot snap;
		snap.job = rig.job; snap.controller = rig.controller; snap.scenePath = rig.path;
		ep.AttachScene( snap );
		AgentHarnessEndpoint::StartOptions opt;
		opt.recordDir = ScratchDir() + "/rec";
		std::filesystem::create_directories( opt.recordDir );
		std::filesystem::permissions( opt.recordDir, std::filesystem::perms::owner_all );
		std::string error;
		Check( ep.Start( HarnessAccess::Full, opt, error ), L + "(premise) the endpoint starts: " + error );
		std::unique_ptr<AgentMcpAdapter> a = ep.CreateAdapter( "client" );
		Tool( *a, "file_build_plan", std::string( kPlan ) );
		const JsonValue ask = Tool( *a, "build_element", std::string( "{\"element\":\"lantern\",\"height\":1}" ) );
		Insert( *a, Element( "lantern" ).substr( 0, Element( "lantern" ).find( "lambertian_material" ) ) );
		const std::string before = rig.Doc();
		act( ep, snap );
		// The old session, if a call was already in flight: its latch ends every commit.
		const JsonValue pl = Tool( *a, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) );
		const JsonValue ob = Insert( *a, "standard_object\n{\n\tname lantern_body\n\tgeometry ball\n\tmaterial mat_grey\n}\n" );
		( void )ask;
		if( std::string( how ) != "a scene switch" )
			Check( !pl.get( "ok" ).asBool( true ) && !ob.get( "applied" ).asBool( true ) && rig.Doc() == before, L + "the old session commits nothing more, the element's root included: " + Show( ob ) );
		a.reset();
		// A client that connects again starts without a plan.
		if( ep.IsRunning() ) {
			std::unique_ptr<AgentMcpAdapter> b = ep.CreateAdapter( "client" );
			const JsonValue fin = Tool( *b, "finish_element", Obj() );
			Check( !fin.get( "ok" ).asBool( false ), L + "the session that follows has no plan: " + Show( fin ) );
		}
		ep.Stop();
	};
	run( "a scene switch", []( AgentHarnessEndpoint& ep, const AgentHarnessEndpoint::SceneSnapshot& s ) { ep.AttachScene( s ); } );
	run( "a change of access", []( AgentHarnessEndpoint& ep, const AgentHarnessEndpoint::SceneSnapshot& ) { ep.SetAccess( HarnessAccess::Review ); } );
	run( "a revoke", []( AgentHarnessEndpoint& ep, const AgentHarnessEndpoint::SceneSnapshot& ) { ep.Stop(); } );

	// A revoke that lands while place_element is preparing its commit.
	{
		std::shared_ptr<HarnessRevocationLatch> latch = std::make_shared<HarnessRevocationLatch>();
		Rig rig;
		rig.Load( scene, true );
		AgentMcpAdapter& h = rig.Harness( AgentSession::AgentSessionMode::Refining, latch );
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) );
		const std::string before = rig.Doc();
		rig.sessions[0]->ForTest_SetAfterDeferHook( [latch]( std::size_t ) { latch->Revoke(); } );
		const JsonValue pl = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) );
		rig.sessions[0]->ForTest_SetAfterDeferHook( std::function<void( std::size_t )>() );
		Check( !pl.get( "ok" ).asBool( true ) && rig.Doc() == before && Has( pl.get( "message" ).asString(), "did nothing" ) &&
		       Has( pl.get( "message" ).asString(), "revoked" ), "3 a revoke racing a placement wins, and the message says so: " + Show( pl ) );
		const Reply fin = Call( h, "finish_element", Obj() );
		Check( fin.r.get( "ok" ).asBool( false ) && rig.Doc() == before, "3 and finishing changes no document" );
	}
}

//////////////////////////////////////////////////////////////////////
// 4. Two clients
//////////////////////////////////////////////////////////////////////

static void TestTwoSessions( const std::string& scene )
{
	std::printf( "=== 4. two clients, two plans ===\n" );
	Rig rig;
	rig.Load( scene, true );
	AgentMcpAdapter& a = rig.Harness();
	AgentMcpAdapter& b = rig.Harness();
	AgentSession* sa = rig.sessions[0];
	AgentSession* sb = rig.sessions[1];
	Tool( a, "file_build_plan", std::string( kPlan ) );
	Check( !sb->BuildPlanFiled() && !Tool( b, "finish_element", Obj() ).get( "ok" ).asBool( true ), "4 one client's plan is not the other's" );
	Check( Insert( b, "standard_object\n{\n\tname theirs\n\tgeometry ball\n\tmaterial mat_grey\n\tposition 3 0 0\n}\n" ).get( "applied" ).asBool( false ) &&
	       !Has( ChunkOf( rig.Doc(), "standard_object", "theirs" ), "parent" ) && sa->ChunkElement( "theirs" ).empty(),
	       "4 what the other client inserts joins no element of the first" );
	Tool( b, "file_build_plan", std::string( "{\"elements\":[{\"element\":\"crate\",\"pieces\":[\"a\"],\"construction\":[\"primitive\"],\"outline\":\"0 0; 1 0; 1 1\"}]}" ) );
	Check( sa->ActiveElement() == "lantern" && sb->ActiveElement() == "crate", "4 each has its own active element" );
	Check( Run( a, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) ).get( "ok" ).asBool( false ) &&
	       Run( b, "build_element", Parse( "{\"element\":\"crate\",\"height\":0.8}" ), Element( "crate" ) ).get( "ok" ).asBool( false ), "4 both build" );
	Check( sa->ElementChunks( "crate" ).empty() && sb->ElementChunks( "lantern" ).empty() && sa->ElementChunks( "lantern" ).size() == 5 && sb->ElementChunks( "crate" ).size() == 5,
	       "4 and each records only its own" );
	Check( !Tool( b, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) ).get( "ok" ).asBool( true ), "4 neither places the other's element" );
	Tool( b, "file_build_plan", std::string( "{\"elements\":[]}" ) );
	Check( sa->BuildPlanFiled() && Tool( a, "finish_element", Obj() ).get( "ok" ).asBool( false ), "4 ending one leaves the other" );
}

//////////////////////////////////////////////////////////////////////
// 5. The window, at the worst moment
//////////////////////////////////////////////////////////////////////

static void TestWindowRaces( const std::string& scene )
{
	std::printf( "=== 5. the window commits or is busy ===\n" );
	// finish_element walks a copy while the window frees the original (ASan: a
	// raw walk is a use-after-free).
	{
		Rig rig;
		rig.Load( scene, true );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) );
		int walks = 0;
		SceneEditController* c = rig.controller;
		rig.sessions[0]->ForTest_SetAfterHeadCopy( [&walks, c]() { ++walks; UserEdit( c, "lamp", "omni_light", "power", std::to_string( 50 + walks ) ); } );
		const Reply fin = Call( h, "finish_element", Obj() );
		const JsonValue re = Tool( h, "reopen_element", std::string( "{\"element\":\"lantern\"}" ) );
		rig.sessions[0]->ForTest_SetAfterHeadCopy( std::function<void()>() );
		Check( fin.r.get( "ok" ).asBool( false ) && fin.images == 1 && walks >= 2 && Lists( re.get( "chunks" ), "lantern_body" ),
		       "5 finish_element and reopen_element read copies of the document (" + std::to_string( walks ) + ")" );
	}
	// A co-edit between place_element's look and its commit.
	{
		Rig rig;
		rig.Load( scene, true );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) );
		SceneEditController* c = rig.controller;
		int edits = 0;
		rig.sessions[0]->ForTest_SetAfterDeferHook( [c, &edits]( std::size_t ) {
			if( edits++ == 0 ) UserEdit( c, "lantern_element_root", "standard_object", "position", "7 0 0" ); } );
		const JsonValue pl = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) );
		rig.sessions[0]->ForTest_SetAfterDeferHook( std::function<void( std::size_t )>() );
		Check( edits >= 1 && pl.get( "status" ).asString() == "conflict" && !pl.get( "ok" ).asBool( true ) && Has( rig.Doc(), "position 7 0 0" ),
		       "5 an edit that lands while a placement is prepared is kept, and the placement says conflict: " + Show( pl ) );
		Check( pl.get( "headVersion" ).get( "revision" ).asNumber() < static_cast<double>( rig.job->GetCstHeadVersion().revision ),
		       "5 the version it reports is not the one that holds the edit" );
		Check( Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) ).get( "ok" ).asBool( false ), "5 calling again places it" );
	}
	// An edit open in the window.
	{
		Rig rig;
		rig.Load( scene, true );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) );
		Check( rig.controller->BeginTransaction(), "5 (premise) the user opens an edit" );
		const std::string before = rig.Doc();
		const JsonValue fin = Tool( h, "finish_element", Obj() );
		Check( !fin.get( "ok" ).asBool( true ) && fin.get( "retriable" ).asBool( false ) && rig.sessions[0]->ActiveElement() == "lantern",
		       "5 finish_element during an open edit changes nothing and can be retried: " + Show( fin ) );
		const JsonValue pl = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) );
		Check( !pl.get( "ok" ).asBool( true ) && pl.get( "retriable" ).asBool( false ) && rig.Doc() == before, "5 so does place_element: " + Show( pl ) );
		rig.controller->EndTransaction();
		Check( Tool( h, "finish_element", Obj() ).get( "ok" ).asBool( false ) &&
		       Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"1 0 0\"}" ) ).get( "ok" ).asBool( false ), "5 both work once it closes" );
	}
}

//////////////////////////////////////////////////////////////////////
// 6. Bounds
//////////////////////////////////////////////////////////////////////

static bool ValidUtf8( const std::string& t )
{
	for( std::size_t i = 0; i < t.size(); ) {
		const unsigned char c = static_cast<unsigned char>( t[i] );
		const std::size_t len = c < 0x80 ? 1 : ( c >= 0xC2 && c < 0xE0 ) ? 2 : ( c >= 0xE0 && c < 0xF0 ) ? 3 : ( c >= 0xF0 && c < 0xF5 ) ? 4 : 0;
		if( len == 0 || i + len > t.size() ) return false;
		for( std::size_t k = 1; k < len; ++k ) if( ( static_cast<unsigned char>( t[i + k] ) & 0xC0 ) != 0x80 ) return false;
		i += len;
	}
	return true;
}

static JsonValue Entry( const std::string& name, const std::vector<std::string>& pieces, const std::string& outline = "0 0; 1 0; 1 2; 0 2" )
{
	JsonValue e = With( With( Obj(), "element", name ), "outline", outline );
	JsonValue p = JsonValue::MakeArray(), c = JsonValue::MakeArray();
	for( const std::string& s : pieces ) p.push_back( JsonValue::MakeString( s ) );
	c.push_back( JsonValue::MakeString( "primitive" ) );
	e.set( "pieces", p );
	e.set( "construction", c );
	return e;
}

static JsonValue Plan( const std::vector<JsonValue>& entries )
{
	JsonValue a = JsonValue::MakeArray(), o = Obj();
	for( const JsonValue& e : entries ) a.push_back( e );
	o.set( "elements", a );
	return o;
}

static void TestBounds( const std::string& scene )
{
	std::printf( "=== 6. bounds ===\n" );
	const std::size_t kCap = 40960;   // the external line cap (36 KB budget + envelope), as AgentReadValidateTest asserts
	Rig rig;
	rig.Load( scene, false );
	AgentMcpAdapter& h = rig.Harness();
	AgentSession* s = rig.sessions[0];
	const auto refused = [&]( const JsonValue& plan, const std::string& want, const std::string& what ) {
		const JsonValue r = Tool( h, "file_build_plan", plan );
		Check( r.has( "error" ) && Has( r.get( "error" ).asString(), want ) && !s->BuildPlanFiled(), "6 " + what + " is refused: " + Show( r ) );
	};
	const std::vector<std::string> one( 1, "a" );
	refused( Obj(), "0 0; 1 0; 1 2; 0 2", "no `elements` (and the error gives the outline grammar with an example)" );
	refused( Plan( { Entry( "x", one, "0 0; 1 1" ) } ), "polygon", "a two-point outline (likewise)" );
	refused( Plan( { Entry( "x", one, "0 0; banana; 1 1" ) } ), "e.g.", "an outline that is not numbers (likewise)" );
	refused( Plan( { Entry( std::string( 129, 'n' ), one ) } ), "at most 128", "a long element name" );
	refused( Plan( { Entry( "x", std::vector<std::string>( 1, std::string( 257, 'p' ) ) ) } ), "at most 256", "a long piece name" );
	refused( Plan( { Entry( "x", std::vector<std::string>( 33, "p" ) ) } ), "at most 32", "too many pieces" );
	refused( Plan( { Entry( "x", one, "0 0; 1 0; 1 " + std::string( 17000, '1' ) ) } ), "outline", "an outline of 17 KB" );
	refused( Plan( { With( Entry( "x", one ), "note", std::string( 2001, 'n' ) ) } ), "at most 2000", "a long note" );
	refused( Plan( std::vector<JsonValue>( 65, Entry( "x", one ) ) ), "at most 64", "too many elements" );
	refused( Plan( { Entry( "Lamp", one ), Entry( "lamp!", one ) } ), "prefix", "two names with one prefix" );
	refused( Plan( { Entry( "x", std::vector<std::string>( 1, "caf\xC3" ) ) } ), "UTF-8", "text that is not UTF-8" );
	{
		std::vector<JsonValue> big;
		for( int i = 0; i < 64; ++i ) big.push_back( Entry( "e" + std::to_string( i ), std::vector<std::string>( 32, std::string( 200, 'p' ) ) ) );
		refused( Plan( big ), "at most 262144", "a plan of 400 KB" );
	}
	// The largest plan that is accepted: names as long as allowed, dense in what
	// JSON escapes and in multi-byte characters.
	std::vector<JsonValue> entries;
	for( int i = 0; i < 64; ++i ) {
		std::string name = "e" + std::to_string( i );
		while( name.size() + 4 <= 128 ) name += ( name.size() % 2 ) ? "\xE2\x98\x83" : "\"";
		entries.push_back( With( Entry( name, std::vector<std::string>( 10, "\xE2\x98\x83\"\\ piece" ) ), "note", "\xE2\x98\x83" ) );
	}
	const Reply big = Call( h, "file_build_plan", Plan( entries ) );
	Check( big.r.get( "filed" ).asBool( false ) && s->BuildPlan().size() == 64, "6 a plan at the limits is filed: " + Show( big.r ) );
	Check( big.textBytes <= kCap && ValidUtf8( big.line ) && big.images == 1, "6 its response fits (" + std::to_string( big.textBytes ) + " bytes), is UTF-8 and carries one image" );
	Check( big.r.get( "elements" ).size() + static_cast<std::size_t>( big.r.get( "elementsOmitted" ).asNumber() ) == 64 && big.r.get( "elementCount" ).asNumber() == 64,
	       "6 nothing is left out without a count (" + std::to_string( big.r.get( "elements" ).size() ) + " listed)" );
	const Reply missing = Call( h, "reopen_element", With( Obj(), "element", "nobody" ) );
	Check( !missing.r.get( "ok" ).asBool( true ) && missing.textBytes <= kCap && ValidUtf8( missing.line ), "6 a list of 64 long names fits (" + std::to_string( missing.textBytes ) + ")" );

	// An element with hundreds of chunks with long names.
	Tool( h, "file_build_plan", Plan( { Entry( "many", one ) } ) );
	JsonValue chunks = JsonValue::MakeArray();
	for( int i = 0; i < 400; ++i )
		chunks.push_back( JsonValue::MakeString( "uniformcolor_painter\n{\n\tname many_" + std::to_string( i ) + std::string( 160, 'x' ) + "\n\tcolor 0.5 0.5 0.5\n}\n" ) );
	JsonValue ic = Obj(); ic.set( "chunks", chunks );
	Check( Tool( h, "insert_chunks", ic ).get( "applied" ).asNumber() == 400, "6 (premise) 400 chunks land" );
	const Reply fin = Call( h, "finish_element", Obj() );
	Check( fin.r.get( "ok" ).asBool( false ) && fin.textBytes <= kCap &&
	       fin.r.get( "chunks" ).size() + static_cast<std::size_t>( fin.r.get( "chunksOmitted" ).asNumber() ) == 400,
	       "6 finish_element's report fits too, and counts what it leaves out (" + std::to_string( fin.textBytes ) + " bytes, " + std::to_string( fin.r.get( "chunks" ).size() ) + " listed)" );
	const Reply re = Call( h, "reopen_element", With( Obj(), "element", "many" ) );
	Check( re.r.get( "ok" ).asBool( false ) && re.textBytes <= kCap, "6 and reopen_element's (" + std::to_string( re.textBytes ) + ")" );
}

//////////////////////////////////////////////////////////////////////
// 7. Visibility
//////////////////////////////////////////////////////////////////////

static void TestVisibility( const std::string& scene )
{
	std::printf( "=== 7. visibility ===\n" );
	struct Row { const char* label; McpSessionClass cls; AgentAutonomy autonomy; bool listed; };
	const Row rows[] = {
		{ "Headless/Commit", McpSessionClass::Headless, AgentAutonomy::Commit, true },
		{ "Headless/Read", McpSessionClass::Headless, AgentAutonomy::Read, true },
		{ "Headless/Propose", McpSessionClass::Headless, AgentAutonomy::Propose, false },
		{ "GuiFull/Commit", McpSessionClass::GuiFull, AgentAutonomy::Commit, true },
		{ "GuiFull/Propose", McpSessionClass::GuiFull, AgentAutonomy::Propose, false },
		{ "GuiReview/Propose", McpSessionClass::GuiReview, AgentAutonomy::Propose, false } };
	for( const Row& row : rows )
	{
		AgentMcpAdapter a( AgentSession::LoadFromFile( scene, AgentAuthority::Owner, AgentSession::AgentSessionMode::Refining ), row.autonomy, row.cls );
		JsonValue env; std::string err;
		JsonParse( a.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}" ), env, err );
		const JsonValue& tools = env.get( "result" ).get( "tools" );
		std::set<std::string> listed;
		bool target = false, note = false, compulsion = false;
		for( std::size_t i = 0; i < tools.size(); ++i ) {
			const std::string name = tools.at( i ).get( "name" ).asString(), text = JsonSerialize( tools.at( i ) );
			listed.insert( name );
			if( name == "render" ) target = tools.at( i ).get( "inputSchema" ).get( "properties" ).has( "target" );
			if( name == "place_element" ) note = Has( tools.at( i ).get( "description" ).asString(), "[REFUSED: read-only session]" );
			if( name == "file_build_plan" || name == "finish_element" || name == "reopen_element" || name == "place_element" )
				compulsion = compulsion || Has( text, "geometry is refused" ) || Has( text, "element is refused" ) || Has( text, "up to 3 times" );
		}
		const std::string L = std::string( "7 " ) + row.label + ": ";
		for( const char* v : { "file_build_plan", "finish_element", "reopen_element", "place_element" } ) {
			Check( ( listed.count( v ) == 1 ) == row.listed, L + v + ( row.listed ? " is listed" : " is hidden" ) );
			const bool unroutable = Has( Tool( a, v, Obj() ).get( "error" ).asString(), "-32601" );
			Check( unroutable == !row.listed, L + v + " is routable exactly when listed" );
		}
		Check( target == row.listed, L + "render's `target` goes with the plan that gives it meaning" );
		Check( note == ( row.listed && row.autonomy == AgentAutonomy::Read ), L + "place_element carries the read-only note only under Read" );
		Check( !compulsion, L + "no text speaks of refusals that never happen" );
		if( row.autonomy == AgentAutonomy::Read ) {
			Check( Tool( a, "file_build_plan", std::string( kPlan ) ).get( "filed" ).asBool( false ) && Tool( a, "finish_element", Obj() ).get( "ok" ).asBool( false ),
			       L + "a plan may be filed and walked (it changes no document), as in-app under Read" );
			Check( Tool( a, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"0 0 0\"}" ) ).has( "error" ), L + "place_element is refused" );
			const JsonValue filed = Tool( a, "file_build_plan", std::string( kPlan ) );
			bool callable = filed.get( "next" ).size() > 0;
			for( std::size_t i = 0; i < filed.get( "next" ).size(); ++i ) {
				const std::string step = filed.get( "next" ).at( i ).asString();
				for( const char* v : { "build_element", "insert_chunks", "place_element", "light_scene" } ) callable = callable && !Has( step, v );
			}
			Check( callable && Has( filed.get( "message" ).asString(), "read-only" ), L + "the answer to a plan offers only what may be called: " + Show( filed.get( "next" ) ) );
		}
	}
}

//////////////////////////////////////////////////////////////////////
// 8. The element root lands with its first object
//////////////////////////////////////////////////////////////////////

static const char* const kGeo = "box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n";
static std::string ObjectText( const std::string& name, const std::string& geometry )
{
	return "standard_object\n{\n\tname " + name + "\n\tgeometry " + geometry + "\n\tmaterial mat_grey\n}\n";
}
static const char* const kCsg =
	"csg_object\n{\n\tname lantern_cut\n\tobja lantern_a\n\tobjb lantern_b\n\toperation subtraction\n\tmaterial mat_grey\n}\n";

static JsonValue HeadOf( const Rig& rig )
{
	const RISE::Cst::CstHeadVersion v = rig.job->GetCstHeadVersion();
	JsonValue h = Obj();
	h.set( "uuid", JsonValue::MakeNumber( static_cast<double>( v.uuid ) ) );
	h.set( "revision", JsonValue::MakeNumber( static_cast<double>( v.revision ) ) );
	return h;
}
static double Rev( const JsonValue& head ) { return head.get( "revision" ).asNumber(); }
static JsonValue Chunks( const std::vector<std::string>& texts )
{
	JsonValue arr = JsonValue::MakeArray(), o = Obj();
	for( const std::string& t : texts ) arr.push_back( JsonValue::MakeString( t ) );
	o.set( "chunks", arr );
	return o;
}
static JsonValue Based( JsonValue o, const JsonValue& head ) { o.set( "baseHeadVersion", head ); return o; }
static const char* const kRoot = "name lantern_element_root";

static void TestRootWithFirstObject( const std::string& scene, bool live )
{
	const std::string L = live ? "8 window: " : "8 headless: ";
	std::printf( "=== 8. the root lands with its first object (%s) ===\n", live ? "GuiFull" : "Headless" );

	// One object, one batch, one composite; each guarded by a fresh and by a stale base.
	enum { Single, Batch, Composite };
	const char* const kWhat[] = { "a first object", "a batch", "a composite" };
	for( int what = Single; what <= Composite; ++what )
	{
		const std::string W = L + kWhat[what] + ": ";
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, kGeo );
		if( what == Composite )
			Check( Tool( h, "insert_chunks", Chunks( { ObjectText( "lantern_a", "lantern_geo" ), ObjectText( "lantern_b", "ball" ) } ) ).get( "applied" ).asNumber() == 2 &&
			       Has( ChunkOf( rig.Doc(), "standard_object", "lantern_a" ), "parent lantern_element_root" ), W + "(premise) its operands hang under the root" );
		const JsonValue stale = Parse( "{\"uuid\":1,\"revision\":1}" );
		const std::string before = rig.Doc();
		const double      rev    = Rev( HeadOf( rig ) );
		const std::size_t feed   = live ? rig.controller->ListAgentActivity( 0 ).size() : 0;
		const auto insert = [&]( const JsonValue& base ) {
			if( what == Single ) return Tool( h, "insert_chunk", Based( With( Obj(), "chunkText", ObjectText( "lantern_body", "lantern_geo" ) ), base ) );
			if( what == Composite ) return Tool( h, "insert_chunk", Based( With( Obj(), "chunkText", kCsg ), base ) );
			return Tool( h, "insert_chunks", Based( Chunks( { ObjectText( "lantern_body", "lantern_geo" ), ObjectText( "lantern_top", "ball" ) } ), base ) );
		};
		const JsonValue no = insert( stale );
		const JsonValue first = what == Batch ? no.get( "results" ).at( 0 ) : no;
		Check( first.get( "status" ).asString() == "conflict" && Rev( first.get( "headVersion" ) ) == rev && rig.Doc() == before && Rev( HeadOf( rig ) ) == rev,
		       W + "a stale base is a conflict and writes nothing, not even the root: " + Show( no ) );
		if( what == Batch ) Check( no.get( "applied" ).asNumber() == 0 && no.get( "results" ).at( 1 ).get( "status" ).asString() == "conflict", W + "for every chunk of the call" );
		if( live ) Check( rig.controller->ListAgentActivity( 0 ).size() == feed, W + "and leaves no undo step or activity entry" );

		const JsonValue yes = insert( HeadOf( rig ) );
		const bool landed = what == Batch ? yes.get( "applied" ).asNumber() == 2 : yes.get( "applied" ).asBool( false );
		const std::string after = rig.Doc();
		Check( landed, W + "the current head as base is no conflict with the session's own root: " + Show( yes ) );
		Check( Rev( HeadOf( rig ) ) == rev + 1, W + "everything is one commit" );
		Check( what == Composite
			? ( Has( ChunkOf( after, "csg_object", "lantern_cut" ), "parent lantern_element_root" ) &&
			    !Has( ChunkOf( after, "standard_object", "lantern_a" ), "parent lantern" ) && !Has( ChunkOf( after, "standard_object", "lantern_b" ), "parent lantern" ) )
			: ( Has( after, kRoot ) && Has( ChunkOf( after, "standard_object", "lantern_body" ), "parent lantern_element_root" ) ),
			W + "the object hangs under the root (and a composite's operands no longer do)" );
		Check( rig.sessions[0]->ChunkElement( "lantern_element_root" ) == "lantern", W + "the root is recorded as the element's" );
		if( live ) {
			Check( rig.controller->ListAgentActivity( 0 ).size() == feed + 1, W + "with one activity entry" );
			Check( !Has( rig.controller->UndoLabel().c_str(), "element_root" ), W + "named for what was asked (" + std::string( rig.controller->UndoLabel().c_str() ) + ")" );
			Check( Undo( rig.controller ) && rig.Doc() == before, W + "one undo takes all of it back" );
			Check( Redo( rig.controller ) && rig.Doc() == after, W + "and redo puts it back" );
		}
	}

	// An object that is refused takes its root (and a composite's detach) with it.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, kGeo );
		const std::string before = rig.Doc();
		const double      rev    = Rev( HeadOf( rig ) );
		const JsonValue bad = Insert( h, ObjectText( "lantern_body", "no_such_geometry" ) );
		Check( !bad.get( "applied" ).asBool( true ) && Has( bad.get( "message" ).asString(), "head unchanged" ) && rig.Doc() == before && Rev( HeadOf( rig ) ) == rev &&
		       bad.get( "issues" ).at( 0 ).get( "value" ).asString() == "no_such_geometry", L + "a refused first object leaves no root, as its message says: " + Show( bad ) );
		const JsonValue batch = Tool( h, "insert_chunks", Chunks( { ObjectText( "lantern_body", "no_such_geometry" ), ObjectText( "lantern_top", "also_missing" ) } ) );
		Check( batch.get( "applied" ).asNumber() == 0 && rig.Doc() == before && Rev( HeadOf( rig ) ) == rev, L + "nor does a batch of refused objects: " + Show( batch ) );
		const JsonValue part = Tool( h, "insert_chunks", Chunks( { ObjectText( "lantern_body", "no_such_geometry" ), ObjectText( "lantern_top", "ball" ) } ) );
		Check( part.get( "applied" ).asNumber() == 1 && Has( rig.Doc(), kRoot ) && Has( ChunkOf( rig.Doc(), "standard_object", "lantern_top" ), "parent lantern_element_root" ) &&
		       !Has( rig.Doc(), "lantern_body" ), L + "one that lands brings it: " + Show( part ) );
		Insert( h, ObjectText( "lantern_a", "lantern_geo" ) );
		Insert( h, ObjectText( "lantern_b", "ball" ) );
		const std::string operands = rig.Doc();
		std::string broken = kCsg;
		broken.replace( broken.find( "mat_grey" ), 8, "no_such_mat" );
		Check( !Insert( h, broken ).get( "applied" ).asBool( true ) && rig.Doc() == operands, L + "a refused composite leaves its operands where they were" );
	}

	// A hand-off whose whole answer is refused leaves nothing either.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		const std::string before = rig.Doc();
		const JsonValue r = Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), ObjectText( "lantern_body", "no_such_geometry" ) );
		Check( r.get( "landed" ).size() == 0 && r.get( "rejected" ).size() == 1 && rig.Doc() == before && Rev( HeadOf( rig ) ) == 1,
		       L + "a build_element that lands nothing leaves the document as it was: " + Show( r ) );
	}

	// The per-element fallback (the batch would take too long to isolate).
	for( const bool guarded : { false, true } )
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, kGeo );
		rig.job->ForTest_SetCstBatchIsolationBudget( 1 );
		const std::string before = rig.Doc();
		JsonValue args = Chunks( { ObjectText( "lantern_x", "missing_one" ), ObjectText( "lantern_a", "lantern_geo" ), ObjectText( "lantern_y", "missing_two" ),
		                           ObjectText( "lantern_b", "ball" ), kCsg } );
		if( guarded ) args = Based( args, HeadOf( rig ) );
		const JsonValue r = Tool( h, "insert_chunks", args );
		const std::string doc = rig.Doc();
		Check( r.get( "applied" ).asNumber() == 3 && Has( doc, kRoot ) && Has( ChunkOf( doc, "csg_object", "lantern_cut" ), "parent lantern_element_root" ) &&
		       !Has( ChunkOf( doc, "standard_object", "lantern_a" ), "parent lantern" ) && rig.sessions[0]->ChunkElement( "lantern_element_root" ) == "lantern",
		       L + std::string( guarded ? "guarded, " : "" ) + "element by element the result is the same: " + Show( r ) );
		const JsonValue& lost = r.get( "results" ).at( 0 );
		Check( lost.get( "status" ).asString() == "rejected" && lost.get( "issues" ).at( 0 ).get( "value" ).asString() == "missing_one", L + "and the first refused object still says why: " + Show( lost ) );
		Check( r.get( "results" ).at( 4 ).get( "headVersion" ).get( "revision" ).asNumber() == Rev( HeadOf( rig ) ), L + "with the head it left" );
		const double rev = Rev( HeadOf( rig ) );
		Tool( h, "reopen_element", std::string( "{\"element\":\"stool\"}" ) );
		const JsonValue none = Tool( h, "insert_chunks", Chunks( { ObjectText( "stool_x", "missing_one" ), ObjectText( "stool_y", "missing_two" ) } ) );
		Check( none.get( "applied" ).asNumber() == 0 && rig.Doc() == doc && Rev( HeadOf( rig ) ) == rev, L + "and refused objects leave no root there either: " + Show( none ) );
	}

	// A scene-wide pass in the middle of an element adds to the scene, not to it.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		AgentSession* s = rig.sessions[0];
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) );
		Check( Run( h, "light_scene", Obj(), kLights ).get( "ok" ).asBool( false ) && Run( h, "populate_scene", Obj(), kPopulation ).get( "ok" ).asBool( false ) &&
		       Run( h, "environment_scene", Obj(), kDome ).get( "ok" ).asBool( false ) && Run( h, "frame_scene", Obj(), kCamera ).get( "ok" ).asBool( false ),
		       L + "(premise) the four passes run while the lantern is active" );
		const std::string doc = rig.Doc();
		Check( s->ActiveElement() == "lantern" && Has( doc, "ball_two" ) && Has( doc, "window_light" ) && Has( doc, "dome_sky" ) &&
		       !Has( ChunkOf( doc, "standard_object", "ball_two" ), "parent" ) && !Has( ChunkOf( doc, "rect_light", "window_light" ), "parent" ),
		       L + "what they add does not hang under the element's root" );
		Check( s->ChunkElement( "ball_two" ).empty() && s->ChunkElement( "window_light" ).empty() && s->ChunkElement( "dome_sky" ).empty() && s->ChunkElement( "cam" ).empty(),
		       L + "and is not recorded as the element's" );
		Insert( h, ObjectText( "lantern_top", "ball" ) );
		Check( s->ChunkElement( "lantern_top" ) == "lantern" && Has( ChunkOf( rig.Doc(), "standard_object", "lantern_top" ), "parent lantern_element_root" ),
		       L + "the next object inserted by hand is the element's again" );
		const JsonValue fin = Tool( h, "finish_element", Obj() );
		Check( !Lists( fin.get( "chunks" ), "ball_two" ) && Lists( fin.get( "chunks" ), "lantern_top" ), L + "finish_element counts neither" );
	}

	// A name used before: its root is where it was put.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		const JsonValue fresh = Tool( h, "file_build_plan", std::string( kPlan ) );
		Check( !fresh.get( "elements" ).at( 0 ).has( "existingRoot" ) && !Has( fresh.get( "message" ).asString(), "existingRoot" ), L + "a new name has no root to report" );
		Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) );
		Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"3 0 0\"}" ) );
		const JsonValue again = Tool( h, "file_build_plan", std::string( kPlan ) );
		const JsonValue& root = again.get( "elements" ).at( 0 ).get( "existingRoot" );
		Check( Has( root.get( "stands" ).asString(), "position 3 0 0" ) && root.get( "objects" ).asNumber() == 1 && Has( again.get( "message" ).asString(), "\"lantern\"" ) &&
		       !again.get( "elements" ).at( 1 ).has( "existingRoot" ), L + "filing the name again says where its root stands and what it carries: " + Show( again.get( "elements" ) ) );
		Insert( h, ObjectText( "lantern_top", "ball" ) );
		const JsonValue pl = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"0 0 0\"}" ) );
		Check( pl.get( "ok" ).asBool( false ) && Lists( pl.get( "objects" ), "lantern_body" ) && Lists( pl.get( "objects" ), "lantern_top" ) && pl.get( "objects" ).size() == 2 &&
		       Has( pl.get( "message" ).asString(), "carries 2 objects" ) && !Has( pl.get( "message" ).asString(), "recorded against" ),
		       L + "place_element reports every object it moves, the earlier plan's too: " + Show( pl ) );
		Check( pl.get( "bbox" ).get( "max" ).at( 1 ).asNumber() > 0.7, L + "and the box is theirs" );
	}

	// The window commits while a guarded insert is being prepared.
	if( live )
	{
		Rig rig;
		rig.Load( scene, true );
		AgentMcpAdapter& h = rig.Harness();
		SceneEditController* c = rig.controller;
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, kGeo );
		int edits = 0;
		const auto user = [c, &edits]( std::size_t ) { if( edits++ == 0 ) UserEdit( c, "lamp", "omni_light", "power", "77" ); };
		for( const bool batch : { false, true } )
		{
			edits = 0;
			UserEdit( c, "lamp", "omni_light", "power", "40" );
			const JsonValue head = HeadOf( rig );
			rig.sessions[0]->ForTest_SetAfterDeferHook( user );
			const JsonValue r = batch
				? Tool( h, "insert_chunks", Based( Chunks( { ObjectText( "lantern_body", "lantern_geo" ), ObjectText( "lantern_top", "ball" ) } ), head ) ).get( "results" ).at( 1 )
				: Tool( h, "insert_chunk", Based( With( Obj(), "chunkText", ObjectText( "lantern_body", "lantern_geo" ) ), head ) );
			rig.sessions[0]->ForTest_SetAfterDeferHook( std::function<void( std::size_t )>() );
			Check( edits >= 1 && r.get( "status" ).asString() == "conflict" && Has( rig.Doc(), "power 77" ) && !Has( rig.Doc(), kRoot ) && !Has( rig.Doc(), "lantern_body" ),
			       L + std::string( batch ? "a batch" : "an object" ) + " guarded by the head it knew does not land on the user's edit: " + Show( r ) );
			Check( Rev( r.get( "headVersion" ) ) == Rev( HeadOf( rig ) ), L + "and is told the head to re-read" );
		}
		// Unguarded it lands, and reports the last head it knew.
		edits = 0;
		UserEdit( c, "lamp", "omni_light", "power", "40" );
		const double known = Rev( HeadOf( rig ) );
		rig.sessions[0]->ForTest_SetAfterDeferHook( user );
		const JsonValue r = Insert( h, ObjectText( "lantern_body", "lantern_geo" ) );
		rig.sessions[0]->ForTest_SetAfterDeferHook( std::function<void( std::size_t )>() );
		Check( r.get( "applied" ).asBool( false ) && Has( rig.Doc(), "power 77" ) && Has( rig.Doc(), kRoot ) && Rev( r.get( "headVersion" ) ) == known,
		       L + "an unguarded one lands, and its version does not cover the edit it was not told of: " + Show( r ) );
	}
}

static std::string CsgText( const std::string& name, const std::string& a, const std::string& b, const std::string& material = "mat_grey", const std::string& extra = "" )
{
	return "csg_object\n{\n\tname " + name + "\n\tobja " + a + "\n\tobjb " + b + "\n\toperation subtraction\n\tmaterial " + material + "\n" + extra + "}\n";
}

static std::multiset<std::string> ChunkSet( const std::string& doc )
{
	std::multiset<std::string> out;
	std::size_t at = 0;
	for( std::size_t end = doc.find( "\n}", at ); end != std::string::npos; end = doc.find( "\n}", at ) ) {
		std::string c = doc.substr( at, end - at );
		c.erase( 0, c.find_first_not_of( " \n\t" ) == std::string::npos ? 0 : c.find_first_not_of( " \n\t" ) );
		out.insert( c );
		at = end + 2;
	}
	return out;
}

//! "applied" or the refusal's issues, per chunk.
static std::vector<std::string> Verdicts( const JsonValue& r )
{
	std::vector<std::string> out;
	const JsonValue& results = r.get( "results" );
	for( std::size_t i = 0; i < results.size(); ++i ) {
		const JsonValue& c = results.at( i );
		std::string v = c.get( "applied" ).asBool( false ) ? "applied" : c.get( "status" ).asString();
		if( v != "applied" ) for( std::size_t k = 0; k < c.get( "issues" ).size(); ++k )
			v += " " + c.get( "issues" ).at( k ).get( "reason" ).asString() + "=" + c.get( "issues" ).at( k ).get( "value" ).asString();
		out.push_back( v );
	}
	return out;
}

static std::string Join( const std::vector<std::string>& v )
{
	std::string out;
	for( const std::string& s : v ) out += "[" + s + "]";
	return out;
}

static void TestCompositesAndVerdicts( const std::string& scene, bool live )
{
	const std::string L = live ? "8 window: " : "8 headless: ";
	std::printf( "=== 8. composites, and one verdict on every path (%s) ===\n", live ? "GuiFull" : "Headless" );
	const std::string a = ObjectText( "lantern_a", "lantern_geo" ), b = ObjectText( "lantern_b", "ball" ), c = ObjectText( "lantern_c", "ball" );
	const std::string pnt = "uniformcolor_painter\n{\n\tname lantern_pnt\n\tcolor 0.5 0.4 0.3\n}\n";
	const std::string bad = ObjectText( "lantern_bad", "missing_geo" );
	std::string rooted = ObjectText( "lantern_rooted", "ball" ), child = ObjectText( "lantern_child", "ball" );
	rooted.insert( rooted.size() - 2, "\tparent lantern_element_root\n" );
	child.insert( child.size() - 2, "\tparent lantern_a\n" );
	const std::string light = "rect_light\n{\n\tname lantern_glow\n\tcenter 0 1 0\n\tsize 0.1 0.1\n\tfacing 0 -1 0\n\tcolor 1 1 1\n\texitance 3\n\tparent lantern_element_root\n}\n";
	struct Shape { const char* what; std::vector<std::string> chunks; std::size_t lands; bool namesRoot; };
	const Shape shapes[] = {
		{ "a good composite after a bad one on the same operands", { pnt, a, b, CsgText( "lantern_x", "lantern_a", "lantern_b", "missing_mat" ), CsgText( "lantern_y", "lantern_a", "lantern_b" ) }, 4, false },
		{ "a good composite before a bad one on the same operands", { pnt, a, b, CsgText( "lantern_y", "lantern_a", "lantern_b" ), CsgText( "lantern_x", "lantern_a", "lantern_b", "missing_mat" ) }, 4, false },
		{ "one shared operand", { a, b, c, CsgText( "lantern_x", "lantern_a", "lantern_b", "missing_mat" ), CsgText( "lantern_y", "lantern_b", "lantern_c" ) }, 4, false },
		{ "only a bad composite", { pnt, a, b, CsgText( "lantern_x", "lantern_a", "lantern_b", "missing_mat" ) }, 3, false },
		{ "a composite of a composite", { a, b, c, CsgText( "lantern_x", "lantern_a", "lantern_b" ), CsgText( "lantern_y", "lantern_x", "lantern_c" ) }, 5, false },
		{ "a bad inner composite", { a, b, c, CsgText( "lantern_x", "lantern_a", "lantern_b", "missing_mat" ), CsgText( "lantern_y", "lantern_x", "lantern_c" ) }, 3, false },
		{ "a bad outer composite beside a good one", { a, b, c, CsgText( "lantern_x", "lantern_a", "lantern_b" ), CsgText( "lantern_y", "lantern_x", "lantern_c", "missing_mat" ), CsgText( "lantern_z", "lantern_x", "lantern_c" ) }, 5, false },
		{ "a composite that names no parent on purpose", { a, b, CsgText( "lantern_x", "lantern_a", "lantern_b", "mat_grey", "\tparent none\n" ), bad }, 3, false },
		{ "a composite before its operands", { CsgText( "lantern_x", "lantern_a", "lantern_b" ), a, b }, 3, false },
		{ "an object that names the root, after a refused one", { pnt, bad, rooted }, 2, true },
		{ "an object that names the root, before a refused one", { rooted, bad }, 1, true },
		{ "a light that names the root, after a refused object", { bad, light }, 1, true },
		{ "an object under another", { a, bad, child }, 2, false },
		{ "nothing good", { bad, CsgText( "lantern_x", "lantern_bad", "lantern_bad" ) }, 0, false } };
	for( const Shape& shape : shapes )
	{
		enum { Whole, OneByOne, NoPlan, Paths };
		std::vector<std::string> verdicts[Paths];
		std::multiset<std::string> docs[Paths];
		std::string shown;
		for( int path = 0; path < Paths; ++path ) {
			Rig rig;
			rig.Load( scene, live );
			AgentMcpAdapter& h = rig.Harness();
			if( path != NoPlan ) Tool( h, "file_build_plan", std::string( kPlan ) );
			Insert( h, kGeo );
			if( path == OneByOne ) rig.job->ForTest_SetCstBatchIsolationBudget( 0 );
			const JsonValue r = Tool( h, "insert_chunks", Chunks( shape.chunks ) );
			verdicts[path] = Verdicts( r );
			docs[path] = ChunkSet( rig.Doc() );
			if( path == Whole ) shown = JsonSerialize( r ).substr( 0, 900 );
		}
		const std::size_t landed = static_cast<std::size_t>( std::count( verdicts[Whole].begin(), verdicts[Whole].end(), "applied" ) );
		Check( landed == shape.lands, L + shape.what + ": " + std::to_string( landed ) + " land, not " + std::to_string( shape.lands ) + ": " + shown );
		bool reasons = true;
		for( const std::string& v : verdicts[Whole] ) reasons = reasons && ( v == "applied" || Has( v, "=" ) );
		Check( reasons, L + shape.what + ": every refusal says why: " + shown );
		Check( !Has( Join( verdicts[Whole] ) + Join( verdicts[OneByOne] ), "element_root" ), L + shape.what + ": and none blames the root object RISE makes" );
		Check( verdicts[OneByOne] == verdicts[Whole] && docs[OneByOne] == docs[Whole], L + shape.what + ": element by element the verdicts and the document are the same" );
		if( !shape.namesRoot ) Check( verdicts[NoPlan] == verdicts[Whole], L + shape.what + ": and the verdicts are those of a session without a plan: " + Join( verdicts[NoPlan] ) + " vs " + Join( verdicts[Whole] ) );
	}

	// Doc 93 P6: a composite sent before its operands is refused.  The operands were left unparented while it
	// stood in the batch, so they hang under no root, and the note on each used to say they were an operand of
	// a composite that never landed.  It now says what is true and what to do; doing it works: the corrected
	// composite, sent again, is an object of the element, parented to its root, and place_element moves it.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, kGeo );
		const JsonValue r = Tool( h, "insert_chunks", Chunks( { CsgText( "lantern_x", "lantern_a", "lantern_b", "missing_mat" ), a, b } ) );
		const JsonValue& res = r.get( "results" );
		Check( res.size() == 3 && !res.at( 0 ).get( "applied" ).asBool( true ) && res.at( 1 ).get( "applied" ).asBool( false ) && res.at( 2 ).get( "applied" ).asBool( false ),
		       L + "a refused composite before its operands: the composite is refused, the operands land: " + Show( r ) );
		for( int i = 1; i <= 2; ++i ) {
			const std::string msg = res.at( i ).get( "message" ).asString();
			Check( !Has( msg, "so it was not parented" ) && Has( msg, "which was refused" ) && Has( msg, "hangs under no root object" ) &&
			       Has( msg, "Send a corrected `lantern_x` again" ) && Has( msg, "`lantern_element_root`" ),
			       L + "operand " + std::to_string( i ) + " says it is outside the element and what to do: " + msg );
		}
		const JsonValue again = Insert( h, CsgText( "lantern_x", "lantern_a", "lantern_b" ) );
		Check( again.get( "applied" ).asBool( false ) && Has( ChunkOf( rig.Doc(), "csg_object", "lantern_x" ), "parent lantern_element_root" ),
		       L + "the corrected composite lands under the element's root: " + Show( again ) );
		const JsonValue placed = Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"2 0 0\"}" ) );
		Check( placed.get( "ok" ).asBool( false ) && placed.get( "objects" ).size() >= 1,
		       L + "place_element now has something to move: " + Show( placed ) );
		// ... and a composite that DID land keeps the old note.
		Rig good;
		good.Load( scene, live );
		AgentMcpAdapter& g = good.Harness();
		Tool( g, "file_build_plan", std::string( kPlan ) );
		Insert( g, kGeo );
		const JsonValue gr = Tool( g, "insert_chunks", Chunks( { CsgText( "lantern_x", "lantern_a", "lantern_b" ), a, b } ) );
		Check( Has( gr.get( "results" ).at( 1 ).get( "message" ).asString(), "It is an operand of `lantern_x`, so it was not parented to the element's root object." ),
		       L + "an operand of a composite that landed keeps its note: " + Show( gr ) );
		// ... also when a same-named duplicate of the composite is refused beside the one that landed.
		Rig dup;
		dup.Load( scene, live );
		AgentMcpAdapter& d = dup.Harness();
		Tool( d, "file_build_plan", std::string( kPlan ) );
		Insert( d, kGeo );
		const JsonValue dr = Tool( d, "insert_chunks", Chunks( { CsgText( "lantern_x", "lantern_a", "lantern_b" ), a, b, CsgText( "lantern_x", "lantern_a", "lantern_b" ) } ) );
		const JsonValue& dres = dr.get( "results" );
		Check( dres.size() == 4 && dr.get( "applied" ).asNumber() == 3 && Has( ChunkOf( dup.Doc(), "csg_object", "lantern_x" ), "operation subtraction" ) &&
		       Has( dres.at( 1 ).get( "message" ).asString(), "It is an operand of `lantern_x`, so it was not parented" ) &&
		       !Has( dres.at( 1 ).get( "message" ).asString(), "which was refused" ),
		       L + "a refused duplicate of the composite does not make its landed twin's operands orphans: " + Show( dr ) );
	}

	// The same shape as a build_element answer.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		const JsonValue r = Run( h, "build_element", Parse( "{\"element\":\"lantern\",\"height\":0.8}" ), Element( "lantern" ) + b +
			CsgText( "lantern_x", "lantern_body", "lantern_b", "missing_mat" ) + CsgText( "lantern_y", "lantern_body", "lantern_b" ) );
		Check( r.get( "landed" ).size() == 6 && r.get( "rejected" ).size() == 1 && Has( rig.Doc(), "name lantern_y" ), L + "a build_element answer with one bad composite lands the rest: " + Show( r ) );
		Check( r.get( "rootObject" ).asString() == "lantern_element_root" && !r.get( "rootReused" ).asBool( true ) && r.get( "rootTransform" ).get( "position" ).asString() == "0 0 0",
		       L + "and names the element's root object under a plan too" );
	}

	// Composites the plan used to cost something, one call each.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Insert( h, kGeo );
		for( const char* n : { "lantern_a", "lantern_b", "lantern_c", "lantern_d", "lantern_e", "lantern_f", "lantern_g", "lantern_h" } ) Insert( h, ObjectText( n, "ball" ) );
		const auto parent = [&]( const char* kind, const char* name ) {
			const std::string t = ChunkOf( rig.Doc(), kind, name );
			const std::size_t at = t.find( "parent " );
			return at == std::string::npos ? std::string() : t.substr( at + 7, t.find( '\n', at ) - at - 7 );
		};
		const JsonValue inner = Insert( h, CsgText( "lantern_in", "lantern_a", "lantern_b" ) );
		const JsonValue outer = Insert( h, CsgText( "lantern_out", "lantern_in", "lantern_c" ) );
		Check( inner.get( "applied" ).asBool( false ) && outer.get( "applied" ).asBool( false ) && parent( "csg_object", "lantern_in" ) == "none" &&
		       parent( "csg_object", "lantern_out" ) == "lantern_element_root", L + "a composite is taken as an operand: " + Show( outer ) );

		// Re-pointing an operand.
		const double rev = Rev( HeadOf( rig ) );
		const std::string before = rig.Doc();
		const JsonValue re = Tool( h, "propose_patch", std::string( "{\"target\":\"lantern_out\",\"param\":\"objb\",\"value\":\"lantern_d\"}" ) );
		Check( re.get( "applied" ).asBool( false ) && parent( "standard_object", "lantern_d" ) == "none" && Rev( HeadOf( rig ) ) == rev + 1, L + "an operand is replaced by another object of the element, in one commit: " + Show( re ) );
		if( live ) Check( Undo( rig.controller ) && rig.Doc() == before && Redo( rig.controller ), L + "and one undo takes both back" );
		JsonValue guarded = Parse( "{\"patches\":[{\"target\":\"lantern_out\",\"param\":\"obja\",\"value\":\"lantern_e\"},{\"target\":\"ball\",\"kind\":\"sphere_geometry\",\"param\":\"radius\",\"value\":\"0.4\"}]}" );
		const std::string held = rig.Doc();
		const JsonValue no = Tool( h, "propose_patches", Based( guarded, Parse( "{\"uuid\":1,\"revision\":1}" ) ) );
		Check( no.get( "results" ).at( 0 ).get( "status" ).asString() == "conflict" && no.get( "results" ).at( 1 ).get( "status" ).asString() == "conflict" && rig.Doc() == held, L + "with a stale base nothing of it is written: " + Show( no ) );
		const JsonValue yes = Tool( h, "propose_patches", Based( guarded, HeadOf( rig ) ) );
		Check( yes.get( "applied" ).asNumber() == 2 && parent( "standard_object", "lantern_e" ) == "none", L + "with the current one both land: " + Show( yes ) );
		const std::string kept = rig.Doc();
		Check( !Tool( h, "propose_patches", std::string( "{\"patches\":[{\"target\":\"lantern_in\",\"param\":\"obja\",\"value\":\"lantern_f\",\"occurrence\":5}]}" ) ).get( "results" ).at( 0 ).get( "applied" ).asBool( true ) &&
		       rig.Doc() == kept, L + "a refused re-point leaves the operand where it was" );

		// After the element is finished, and placed: the composite takes the operands' place under their root.
		Tool( h, "finish_element", Obj() );
		Tool( h, "finish_element", Obj() );
		Tool( h, "place_element", std::string( "{\"element\":\"lantern\",\"position\":\"2 0 0\"}" ) );
		const JsonValue late = Insert( h, CsgText( "late_cut", "lantern_g", "lantern_h" ) );
		Check( late.get( "applied" ).asBool( false ) && parent( "csg_object", "late_cut" ) == "lantern_element_root" && rig.sessions[0]->ChunkElement( "late_cut" ).empty(),
		       L + "a composite of a finished element's objects stands where they stood: " + Show( late ) );
	}

	// A root named by the author is made for the first object that names it.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		Tool( h, "file_build_plan", std::string( kPlan ) );
		Check( Insert( h, rooted ).get( "applied" ).asBool( false ) && Has( rig.Doc(), kRoot ), L + "naming the element's root object as `parent` works for the first object too" );
	}
}

//! P3-1: finish_element in the chat reads the retained document in place, as before.
static void TestInAppFinishTakesNoCopy( const std::string& scene )
{
	Rig rig;
	rig.Load( scene, true );
	for( const bool external : { false, true } )
	{
		std::unique_ptr<AgentSession> s = rig.Session();
		if( external ) s->SetExternalHarness();
		int copies = 0;
		s->ForTest_SetAfterHeadCopy( [&copies]() { ++copies; } );
		std::vector<AgentSession::AgentBuildPlanEntry> plan( 1 );
		plan[0].element = "lantern"; plan[0].pieces.push_back( "body" ); plan[0].construction.push_back( "primitive" ); plan[0].outline = "0 0; 1 0; 1 2; 0 2";
		Check( s->FileBuildPlan( plan ).ok, "8 (premise) a plan is filed" );
		copies = 0;
		Check( s->FinishElement().ok && ( copies > 0 ) == external, std::string( "8 finish_element copies the document " ) + ( external ? "for an external session" : "only for an external session" ) +
		       " (" + std::to_string( copies ) + ")" );
	}
}

//////////////////////////////////////////////////////////////////////
// 9. Answers a harness can act on
//////////////////////////////////////////////////////////////////////

static const JsonValue* RejectedNamed( const JsonValue& r, const std::string& name )
{
	const JsonValue& rej = r.get( "rejected" );
	for( std::size_t i = 0; i < rej.size(); ++i ) if( rej.at( i ).get( "name" ).asString() == name ) return &rej.at( i );
	return nullptr;
}

static void TestUsableAnswers( const std::string& scene, bool live )
{
	const std::string L = live ? "9 window: " : "9 headless: ";
	std::printf( "=== 9. answers a harness can act on (%s) ===\n", live ? "GuiFull" : "Headless" );

	// One banned chunk does not take the answer with it.
	const std::string ambient = "ambient_light\n{\n\tname lantern_amb\n\tpower 1.0\n\tcolor 1 1 1\n}\n";
	const std::string ambientDome = "ambient_light\n{\n\tname dome_amb\n\tpower 1.0\n\tcolor 1 1 1\n}\n";
	const struct { const char* verb; const char* args; std::string good, bad; const char* badName; const char* goodName; } answers[] = {
		{ "build_element", "{\"element\":\"lantern\",\"height\":0.8,\"pieces\":[\"body\"]}", Element( "lantern" ), ambient, "lantern_amb", "lantern_body" },
		{ "light_scene", "{}", kLights, ambient, "lantern_amb", "window_light" },
		{ "populate_scene", "{}", kPopulation, ambient, "lantern_amb", "ball_two" },
		{ "environment_scene", "{}", kDome, ambientDome, "dome_amb", "dome_sky" } };
	for( const auto& c : answers )
	for( const bool first : { true, false } )
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		const JsonValue r = Run( h, c.verb, Parse( c.args ), first ? c.bad + c.good : c.good + c.bad );
		const JsonValue* rej = RejectedNamed( r, c.badName );
		Check( Has( rig.Doc(), std::string( "name " ) + c.goodName ) && !Has( rig.Doc(), "ambient_light" ), L + c.verb + " lands the rest of an answer with an ambient_light in it: " + Show( r ) );
		Check( rej && Has( rej->get( "reason" ).asString(), "ambient_light" ) && !Has( rej->get( "reason" ).asString(), "NOTHING" ) && r.get( "rejected" ).size() == 1,
		       L + c.verb + " names the one it left out, and why: " + ( rej ? Show( *rej ) : std::string( "(none)" ) ) );
	}

	// Why an insert was refused, in the message and as an issue.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		const struct { const char* chunk; const char* param; const char* value; const char* reason; const char* says; } cases[] = {
			{ "box_geometry\n{\n\tname ball\n\twidth 1\n\theight 1\n\tdepth 1\n}\n", "name", "ball", "duplicate_name", "duplicate geometry name" },
			{ "perfectreflector_material\n{\n\tname mat_grey\n\treflectance pnt_grey\n}\n", "name", "mat_grey", "duplicate_name", "duplicate material name" },
			{ "checker_painter\n{\n\tname pnt_grey\n\tcolora pnt_grey\n\tcolorb pnt_grey\n\tsize 0.1\n}\n", "name", "pnt_grey", "duplicate_name", "duplicate painter name" },
			{ "sphere_geometry\n{\n\tname s1\n\tradius abc\n}\n", "radius", "abc", "invalid_value", "expects finite numeric" },
			{ "uniformcolor_painter\n{\n\tname p1\n\tcolor 1 2\n}\n", "color", "1 2", "invalid_value", "expects exactly 3" },
			{ "omni_light\n{\n\tname l1\n\tposition 0 x 0\n\tcolor 1 1 1\n\tpower 1\n}\n", "position", "0 x 0", "invalid_value", "expects" } };
		for( const auto& c : cases )
		{
			const bool light = Has( c.chunk, "omni_light" );
			JsonValue one = Insert( h, c.chunk );
			if( light ) one = Insert( h, c.chunk );   // the first answers the zero-area confirmation
			const JsonValue batch = Tool( h, "insert_chunks", Chunks( { "sphere_geometry\n{\n\tname fine\n\tradius 1\n}\n", c.chunk } ) );
			Tool( h, "remove_chunk", std::string( "{\"target\":\"fine\"}" ) );
			for( const JsonValue& r : { one, batch.get( "results" ).at( 1 ) } ) {
				const JsonValue& issue = r.get( "issues" ).at( 0 );
				Check( !r.get( "applied" ).asBool( true ) && Has( r.get( "message" ).asString(), c.says ) && !Has( r.get( "message" ).asString(), "see log" ) &&
				       issue.get( "reason" ).asString() == c.reason && issue.get( "param" ).asString() == c.param && issue.get( "value" ).asString() == c.value,
				       L + c.reason + " (" + c.param + " " + c.value + "): " + JsonSerialize( r ) );
			}
		}
		const JsonValue dangling = Insert( h, "lambertian_material\n{\n\tname m1\n\treflectance nothere\n}\n" );
		Check( !Has( dangling.get( "message" ).asString(), "see log" ) && dangling.get( "issues" ).at( 0 ).get( "reason" ).asString() == "unresolved_reference", L + "a dangling reference: " + Show( dangling ) );
		const JsonValue checked = Tool( h, "validate", With( Obj(), "text", std::string( kSceneText ) + "\nbox_geometry\n{\n\tname ball\n\twidth 1\n\theight 1\n\tdepth 1\n}\n" ) );
		Check( Has( JsonSerialize( checked ), "duplicate geometry name" ) && !Has( JsonSerialize( checked ), "see log" ), L + "validate says it too: " + Show( checked ) );

		// validate's codes and positions do not depend on how the reason is worded.
		{
			std::unique_ptr<AgentSession> chat = rig.Session();
			for( const char* chunk : { "sphere_geometry\n{\n\tname v1\n\tradius 1\n\tradiuss 2\n}\n", "sphere_geometry\n{\n\tname v1\n\tradius abc\n}\n",
			                           "sphere_geometry\n{\n\tname v1\n\tradius\n}\n", "uniformcolor_painter\n{\n\tname v1\n\tcolor 1 2\n}\n",
			                           "box_geometry\n{\n\tname ball\n\twidth 1\n\theight 1\n\tdepth 1\n}\n", "no_such_chunk\n{\n\tname v1\n}\n" } )
			{
				const std::string text = std::string( kSceneText ) + "\n" + chunk;
				const std::vector<AgentDiagnostic> inApp = AgentSession::ValidateText( text, false );
				const JsonValue ext = Tool( h, "validate", With( Obj(), "text", text ) ).get( "diagnostics" );
				bool same = !inApp.empty() && ext.size() == inApp.size();
				for( std::size_t i = 0; same && i < inApp.size(); ++i )
					same = ext.at( i ).get( "code" ).asString() == inApp[i].code && ext.at( i ).get( "offset" ).asNumber() == static_cast<double>( inApp[i].offset ) &&
					       ext.at( i ).get( "length" ).asNumber() == static_cast<double>( inApp[i].length );
				Check( same, L + "validate classifies it as in the chat (" + ( inApp.empty() ? std::string( "nothing" ) : inApp[0].code ) + "): " + JsonSerialize( ext ).substr( 0, 300 ) );
			}
			const JsonValue typo = Tool( h, "validate", With( Obj(), "text", std::string( kSceneText ) + "\nsphere_geometry\n{\n\tname v1\n\tradius 1\n\tradiuss 2\n}\n" ) ).get( "diagnostics" ).at( 0 );
			Check( typo.get( "code" ).asString() == AgentDiagnosticCode::UNKNOWN_PARAMETER && typo.get( "offset" ).asNumber() > 0 && typo.get( "length" ).asNumber() == 7, L + "a misspelled parameter is UNKNOWN_PARAMETER, at its place: " + Show( typo ) );
		}

		// One name, two chunks.
		Insert( h, "standard_object\n{\n\tname ball\n\tgeometry ball\n\tmaterial mat_grey\n}\n" );
		const JsonValue twin = Tool( h, "propose_patch", std::string( "{\"target\":\"ball\",\"param\":\"radius\",\"value\":\"0.6\"}" ) );
		Check( twin.get( "issues" ).at( 0 ).get( "reason" ).asString() == "ambiguous_target" && Lists( twin.get( "issues" ).at( 0 ).get( "suggestions" ), "sphere_geometry" ) &&
		       Lists( twin.get( "issues" ).at( 0 ).get( "suggestions" ), "standard_object" ) && Has( twin.get( "message" ).asString(), "`kind`" ) && !Has( twin.get( "message" ).asString(), "does not name any" ),
		       L + "a name two chunks share asks for `kind`: " + Show( twin ) );
		Check( Tool( h, "propose_patch", std::string( "{\"target\":\"ball\",\"kind\":\"sphere_geometry\",\"param\":\"radius\",\"value\":\"0.6\"}" ) ).get( "applied" ).asBool( false ), L + "... which settles it" );
		Tool( h, "remove_chunk", std::string( "{\"target\":\"ball\",\"kind\":\"standard_object\"}" ) );
		for( const char* t : { "m", "f", "film_grain_x", "ras", "campfire" } ) {
			const std::string m = Tool( h, "propose_patch", With( With( With( Obj(), "target", t ), "param", "width" ), "value", "1" ) ).get( "message" ).asString();
			Check( Has( m, "has no name" ) == ( std::string( t ) == "film_grain_x" ), L + "the hint about unnamed chunks needs a whole word, not `" + t + "`: " + m.substr( 0, 200 ) );
		}
		Check( Has( Tool( h, "propose_patch", std::string( "{\"target\":\"film\",\"param\":\"width\",\"value\":\"40\"}" ) ).get( "message" ).asString(), "kind \"film\"" ), L + "`film` gets it" );

		// A patch that matches nothing.
		const JsonValue lost = Tool( h, "propose_patch", std::string( "{\"target\":\"bal\",\"kind\":\"sphere_geometry\",\"param\":\"radius\",\"value\":\"1\"}" ) );
		Check( lost.get( "issues" ).at( 0 ).get( "reason" ).asString() == "unknown_target" && Lists( lost.get( "issues" ).at( 0 ).get( "suggestions" ), "ball" ) &&
		       Has( lost.get( "message" ).asString(), "did you mean 'ball'" ) && !Has( lost.get( "message" ).asString(), "output path" ), L + "a target that is not there is named, with what is close: " + Show( lost ) );
		const JsonValue two = Tool( h, "propose_patches", std::string( "{\"patches\":[{\"target\":\"bal\",\"param\":\"radius\",\"value\":\"1\"},{\"target\":\"ball\",\"param\":\"radius\",\"value\":\"0.6\"}]}" ) );
		Check( two.get( "applied" ).asNumber() == 1 && Has( JsonSerialize( two.get( "results" ).at( 0 ) ), "did you mean 'ball'" ), L + "in a batch too, without stopping the rest: " + Show( two ) );
		const JsonValue param = Tool( h, "propose_patch", std::string( "{\"target\":\"ball\",\"param\":\"radiuss\",\"value\":\"1\"}" ) );
		Check( param.get( "issues" ).at( 0 ).get( "reason" ).asString() == "unknown_param" && Lists( param.get( "issues" ).at( 0 ).get( "suggestions" ), "radius" ), L + "and a parameter: " + Show( param ) );
		Check( !Has( Tool( h, "propose_patch", std::string( "{\"target\":\"camera\",\"param\":\"fov\",\"value\":\"30\"}" ) ).get( "message" ).asString(), "has no name" ), L + "a named camera needs no hint" );
	}
	// The camera has no name.
	{
		std::string text = kSceneText;
		text.erase( text.find( "\tname cam\n" ), 10 );
		Rig rig;
		rig.Load( WriteScene( "unnamed.RISEscene", text ), live );
		AgentMcpAdapter& h = rig.Harness();
		const JsonValue r = Tool( h, "propose_patch", std::string( "{\"target\":\"camera\",\"param\":\"fov\",\"value\":\"30\"}" ) );
		Check( Has( r.get( "message" ).asString(), "has no name: address it with target \"\" and kind \"pinhole_camera\"" ), L + "an unnamed camera is addressed by kind, and the refusal says how: " + Show( r ) );
		Check( Tool( h, "propose_patch", std::string( "{\"target\":\"\",\"kind\":\"pinhole_camera\",\"param\":\"fov\",\"value\":\"30\"}" ) ).get( "applied" ).asBool( false ), L + "... and that works" );
	}
	// light_scene measures what it built first.
	{
		std::string text = kSceneText;
		for( int i = 0; i < 20; ++i )
			text += "\nomni_light\n{\n\tname old_" + std::to_string( i ) + "\n\tposition 2 3 4\n\tcolor 1 1 1\n\tpower 4\n}\n";
		Rig rig;
		rig.Load( WriteScene( "manylights.RISEscene", text ), live );
		AgentMcpAdapter& h = rig.Harness();
		const JsonValue r = Run( h, "light_scene", Obj(), kLights );
		bool soloed = false;
		std::size_t measured = 0;
		const JsonValue& con = r.get( "contributions" );
		for( std::size_t i = 0; i < con.size(); ++i ) {
			if( con.at( i ).get( "soloed" ).asBool( false ) ) { ++measured; soloed = soloed || con.at( i ).get( "name" ).asString() == "window_light"; }
		}
		Check( Lists( r.get( "landed" ), "window_light" ) && soloed && measured == 16, L + "past the cap, the light this call built is measured: " + std::to_string( measured ) + " measured" );
		Check( Has( r.get( "message" ).asString(), "the ones it built first" ), L + "and the message says which were chosen" );
	}
	// add_wetness with nothing to list.
	{
		Rig rig;
		rig.Load( scene, live );
		AgentMcpAdapter& h = rig.Harness();
		const JsonValue r = Tool( h, "add_wetness", std::string( "{\"material\":\"mat_grey\"}" ) );
		const std::string m = r.get( "message" ).asString();
		Check( r.get( "applied" ).asBool( false ) && r.get( "wrappedInCoat" ).asBool( false ) && Has( m, "is now wet; " ) && !Has( m, ": ;" ), L + "add_wetness's message reads: " + m.substr( 0, 120 ) );
	}
}

int main()
{
	std::printf( "=== AgentStagedBuildTest ===\n" );
	const std::string scene = WriteScene( "staged.RISEscene", kSceneText );
	TestFlow( scene, false );
	TestFlow( scene, true );
	TestSameDocumentAsInApp( scene );
	TestNothingCompelled( scene );
	TestLifecycle( scene );
	TestWindowEndsPlans( scene );
	TestTwoSessions( scene );
	TestWindowRaces( scene );
	TestBounds( scene );
	TestVisibility( scene );
	TestRootWithFirstObject( scene, false );
	TestRootWithFirstObject( scene, true );
	TestCompositesAndVerdicts( scene, false );
	TestCompositesAndVerdicts( scene, true );
	TestInAppFinishTakesNoCopy( scene );
	TestUsableAnswers( scene, false );
	TestUsableAnswers( scene, true );
	std::error_code ec;
	std::filesystem::remove_all( ScratchDir(), ec );
	std::printf( "AgentStagedBuildTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}
