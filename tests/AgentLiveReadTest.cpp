//////////////////////////////////////////////////////////////////////
//
//  AgentLiveReadTest.cpp - doc 93 P4 (Part A): a harness session is served on
//    the endpoint's thread while the window's main thread commits, and a commit
//    frees the retained CST Document and rebuilds every manager.  So no verb a
//    harness can reach may read live Job state without the controller's commit
//    lock.
//
//    Sections
//      1. The audit, which is also the regression mechanism: every verb routable
//         for GuiFull and for GuiReview is called over a session the product's own
//         factory built, with Job::LiveReadProbe reporting each accessor that
//         hands out live state.  An accessor reached while nobody holds the
//         commit lock fails the verb.  A routable verb with no call here fails
//         too, so a new verb cannot skip the audit.
//         An unlocked accessor is also given the worst timing at once -- the
//         window commits while the reader holds what it read -- so under ASan a
//         regression is a use-after-free at the exact read.
//      2. render_job_start, which section 1's simulated scene refuses earlier.
//      3. insert_chunks / propose_patches report their OWN last commit.
//      4. environment_scene never replaces a dome someone else bound meanwhile.
//      5. A completion of exactly the chunk limit plus stray braces is applied.
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentHarnessEndpoint.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Job.h"
#include "../src/Library/SceneEditor/SceneEditController.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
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
	"uniformcolor_painter\n{\n\tname pnt_cloth\n\tcolor 0.6 0.2 0.2\n}\n\n"
	"lambertian_material\n{\n\tname mat_cloth\n\treflectance pnt_cloth\n}\n\n"
	"uniformcolor_painter\n{\n\tname pnt_rust\n\tcolor 0.6 0.4 0.2\n}\n\n"
	"pbr_metallic_roughness_material\n{\n\tname mat_gloss\n\tbase_color pnt_rust\n\troughness 0.4\n\tmetallic 0.0\n}\n\n"
	"sphere_geometry\n{\n\tname ball\n\tradius 0.5\n}\n\n"
	"sdf_geometry\n{\n\tname blob\n\tpart sphere union 0 0 0 0 0 0 0 1 1 1 0.3 0 0 0\n\tpart sphere smin 0.3 0.3 0 0 0 0 0 1 1 1 0.03 0 0 0\n}\n\n"
	"standard_object\n{\n\tname ball_obj\n\tgeometry ball\n\tmaterial mat_grey\n}\n\n"
	"standard_object\n{\n\tname cloth_obj\n\tgeometry ball\n\tmaterial mat_cloth\n\tposition 1.5 0 0\n}\n\n"
	"standard_object\n{\n\tname gloss_obj\n\tgeometry ball\n\tmaterial mat_gloss\n\tposition -1.5 0 0\n}\n\n"
	"standard_object\n{\n\tname blob_obj\n\tgeometry blob\n\tmaterial mat_grey\n\tposition 0 1 0\n}\n\n"
	"omni_light\n{\n\tname lamp\n\tposition 2 3 4\n\tcolor 1 1 1\n\tpower 40\n}\n\n"
	"cloth_simulation\n{\n\tname flag\n\tvertices_u 9\n\tvertices_v 9\n\tframes 3\n\tsubsteps 4\n"
	"\torigin -0.5 1 0.5\n\tcache caches/flag\n\tpin u0v0\n\tpin u1v0\n}\n"
	"\nsimulated_mesh_geometry\n{\n\tname flag_mesh\n\tsource flag.surface\n\tdouble_sided TRUE\n}\n"
	"\nstandard_object\n{\n\tname flag_obj\n\tgeometry flag_mesh\n\tmaterial mat_grey\n}\n";

static std::string ScratchDir()
{
	static std::string dir;
	if( dir.empty() ) {
		dir = TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		dir += std::to_string( TestSupport::CurrentProcessId() ) + "_liveread";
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

static JsonValue Parse( const std::string& text )
{
	JsonValue v; std::string err;
	if( !JsonParse( text, v, err ) ) { Check( false, "test JSON parses: " + text + ": " + err ); return JsonValue::MakeObject(); }
	return v;
}

//! One tools/call: the inner result, or {"error":<text>} for a protocol / tool error.
static JsonValue Tool( AgentMcpAdapter& a, const std::string& tool, const JsonValue& args )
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
	JsonValue env, inner; std::string err;
	JsonParse( line, env, err );
	JsonValue failed = JsonValue::MakeObject();
	if( env.has( "error" ) ) { failed.set( "error", JsonValue::MakeString( JsonSerialize( env.get( "error" ) ) ) ); return failed; }
	const JsonValue& content = env.get( "result" ).get( "content" );
	const std::string text = content.size() ? content.at( content.size() - 1 ).get( "text" ).asString() : std::string();
	if( env.get( "result" ).get( "isError" ).asBool( false ) ) { failed.set( "error", JsonValue::MakeString( text ) ); return failed; }
	JsonParse( text, inner, err );
	return inner;
}

static JsonValue Obj() { return JsonValue::MakeObject(); }
static JsonValue With( JsonValue o, const char* k, const std::string& v ) { o.set( k, JsonValue::MakeString( v ) ); return o; }
static std::string Head( const JsonValue& r ) { return JsonSerialize( r.get( "headVersion" ) ); }

//! A controller whose render pass is a short cancellable sleep.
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

//! An open window: the product's endpoint over a live scene.  Adapter() is what
//! a connecting client gets, driven here on the test's own thread.
struct Window
{
	Job*                 job = nullptr;
	TestController*      controller = nullptr;
	AgentHarnessEndpoint endpoint;
	AgentSession*        last = nullptr;
	std::string          path;

	~Window()
	{
		endpoint.Stop();
		if( controller ) { controller->Stop(); delete controller; }
		if( job ) job->release();
	}
	bool Open( const std::string& scene, HarnessAccess access )
	{
		path = scene;
		job = new Job();
		if( !job->LoadAsciiSceneViaCst( scene.c_str() ) ) return false;
		controller = new TestController( *job );
		controller->Start();
		AgentHarnessEndpoint::SceneSnapshot s;
		s.job = job; s.controller = controller; s.scenePath = path;
		endpoint.AttachScene( s );
		endpoint.ForTest_SetSessionHook( [this]( AgentSession& a ) { a.SetSessionLabel( "harness:audit#1" ); last = &a; } );
		// Doc 94 Q5: the window takes a view request at once, on the calling thread (here: the audit's).
		endpoint.SetViewRequestHook( [this]( std::uint64_t id ) { endpoint.RunViewRequest( id, std::string(), true ); } );
		AgentHarnessEndpoint::StartOptions opt;
		opt.recordDir = ScratchDir() + "/rec";
		std::filesystem::create_directories( opt.recordDir );
		std::filesystem::permissions( opt.recordDir, std::filesystem::perms::owner_all );
		std::string error;
		const bool started = endpoint.Start( access, opt, error );
		if( !started ) std::printf( "  endpoint: %s\n", error.c_str() );
		return started;
	}
	std::unique_ptr<AgentMcpAdapter> Adapter() { return endpoint.CreateAdapter( "audit" ); }
};

//! The window's user changes something (its own undo step, on its own thread).
static bool UserEdit( SceneEditController* c, const char* target, const char* kind, const char* param, const std::string& value )
{
	for( int i = 0; i < 400; ++i ) {
		const SceneEditController::AgentCommitResult r =
			c->ApplyAgentParamEdit( String( target ), String( kind ), String( param ), String( value.c_str() ), nullptr );
		if( r.applied ) return true;
		if( !r.retriable ) { std::printf( "  user edit refused: %s\n", r.message.c_str() ); return false; }
		std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
	}
	return false;
}

//////////////////////////////////////////////////////////////////////
// The probe
//////////////////////////////////////////////////////////////////////

static std::atomic<SceneEditController*>             g_window( nullptr );
static std::mutex                                    g_seenMutex;
static std::map<std::string, std::set<std::string> > g_unlocked;   //!< call label -> accessors reached unlocked
static std::string                                   g_label;
static std::atomic<long>                             g_probed( 0 );

static std::atomic<const Job*>                       g_job( nullptr );

static void Probe( const Job* job, const char* accessor )
{
	SceneEditController* c = g_window.load();
	if( !c || job != g_job.load() ) return;   // a staging Job (a dry run) is nobody else's
	++g_probed;
	if( c->ForTest_CommitLockHeld() ) return;
	{
		std::lock_guard<std::mutex> lk( g_seenMutex );
		if( !g_unlocked[g_label].insert( accessor ).second ) return;
	}
	// The worst timing, every time: the window commits while the reader holds what
	// it just read.  Under ASan the reader's next step is the use-after-free.  An
	// insert, because it always rebuilds the managers (a parameter edit may not).
	static std::atomic<int> n( 0 );
	const std::string chunk = "uniformcolor_painter\n{\n\tname probe_" + std::to_string( ++n ) + "\n\tcolor 0.5 0.5 0.5\n}\n";
	std::thread window( [c, &chunk]() {
		for( int i = 0; i < 400; ++i ) {
			if( !c->ApplyAgentInsertChunk( String( chunk.c_str() ), nullptr ).retriable ) return;
			std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
		}
	} );
	window.join();
}

struct ProbeScope
{
	ProbeScope( const Job* j, SceneEditController* c ) { g_unlocked.clear(); g_job.store( j ); g_window.store( c ); Job::LiveReadProbe::sHook.store( &Probe ); }
	~ProbeScope() { Job::LiveReadProbe::sHook.store( nullptr ); g_window.store( nullptr ); }
};

//////////////////////////////////////////////////////////////////////
// 1. The audit
//////////////////////////////////////////////////////////////////////

struct AuditCall
{
	const char* tool;
	const char* args;
	bool        mustWork;   //!< the call must reach its successful path, or it audits nothing
	const char* answer;     //!< a clean-room verb: answer its tickets with this ("" = none)
	const char* expect = nullptr;   //!< text the result must hold (GuiFull), to pin the path the call is here for
};

static const AuditCall kAudit[] = {
	{ "read_document",   "{}", true, "" },
	{ "read_document",   "{\"outline\":true}", true, "" },
	{ "read_document",   "{\"chunks\":[\"ball\"]}", true, "" },
	{ "read_schema",     "{\"keyword\":\"sphere_geometry\"}", true, "" },
	{ "read_skill",      "{}", true, "" },
	{ "read_skill",      "{\"name\":\"tool:render\"}", true, "" },
	{ "validate",        "{}", true, "" },
	{ "render",          "{\"imageMaxEdge\":32}", true, "" },
	{ "render",          "{\"quality\":\"draft\"}", true, "" },
	{ "render",          "{\"mode\":\"objectmap\"}", true, "" },
	{ "render",          "{\"isolate\":\"ball_obj\"}", true, "" },
	{ "render",          "{\"zoom\":\"ball_obj\"}", true, "" },
	{ "render",          "{\"light\":\"lamp\"}", true, "" },
	{ "set_render_anchor", "{}", true, "" },
	{ "read_image",      "{}", true, "" },
	{ "read_viewport",   "{}", false, "" },
	{ "query_object_at", "{\"x\":16,\"y\":12}", true, "" },
	{ "scene_inventory", "{}", true, "" },
	{ "set_reference_image", "{\"name\":\"ref\",\"path\":\"missing.png\"}", false, "" },
	{ "compare_to_reference", "{\"name\":\"ref\"}", false, "" },
	{ "imagine_scene",   "{\"description\":\"d\",\"imagePath\":\"missing.png\"}", false, "" },
	{ "insert_chunk",    "{\"chunkText\":\"sphere_geometry\\n{\\n\\tname extra_a\\n\\tradius 0.2\\n}\\n\"}", true, "" },
	{ "insert_chunk",    "{\"chunkText\":\"sphere_geometry\\n{\\n\\tname extra_bad\\n\\tno_such 0.2\\n}\\n\"}", false, "" },
	{ "insert_chunk",    "{\"chunkText\":\"standard_object\\n{\\n\\tname extra_obj\\n\\tgeometry extra_a\\n\\tmaterial mat_grey\\n\\tposition 0 -1 0\\n}\\n\"}", true, "" },
	{ "insert_chunks",   "{\"chunks\":[\"sphere_geometry\\n{\\n\\tname extra_c\\n\\tradius 0.2\\n}\\n\",\"sphere_geometry\\n{\\n\\tname extra_c\\n\\tradius 0.3\\n}\\n\"]}", false, "" },
	{ "propose_patch",   "{\"target\":\"lamp\",\"param\":\"power\",\"value\":\"41\"}", true, "" },
	{ "propose_patch",   "{\"target\":\"lamp\",\"param\":\"no_such\",\"value\":\"41\"}", false, "" },
	{ "propose_patch",   "{\"target\":\"cam\",\"kind\":\"pinhole_camera\",\"param\":\"fov\",\"value\":\"41\"}", true, "" },
	{ "propose_patches", "{\"patches\":[{\"target\":\"lamp\",\"param\":\"power\",\"value\":\"42\"},{\"target\":\"nobody\",\"param\":\"power\",\"value\":\"1\"}]}", false, "" },
	{ "remove_chunk",    "{\"target\":\"extra_a\"}", false, "" },          // still referenced
	{ "remove_chunk",    "{\"target\":\"extra_obj\"}", true, "" },
	{ "remove_chunks",   "{\"targets\":[\"extra_a\",\"ball\"]}", false, "" },
	{ "remove_chunks",   "{\"targets\":[\"extra_a\"]}", true, "" },
	{ "list_proposals",  "{}", true, "" },
	{ "insert_material_scaffold", "{\"family\":\"rough_stone\",\"name\":\"st\",\"tone\":\"0.5 0.5 0.5\",\"wear\":0.5,\"scale\":1}", true, "" },
	{ "insert_geometry_scaffold", "{\"family\":\"blended_vessel\",\"name\":\"vs\",\"size\":0.5,\"detail\":0.3,\"aspect\":1.2}", true, "" },
	{ "replace_geometry_scaffold", "{\"target\":\"gloss_obj\",\"family\":\"blended_vessel\",\"name\":\"rp\",\"size\":0.5,\"detail\":0.3,\"aspect\":1.2}", true, "" },
	{ "collapse_to_instances", "{}", false, "" },
	{ "vary_material",   "{\"material\":\"mat_gloss\"}", true, "" },
	{ "vary_material",   "{}", false, "" },
	{ "fix_blend_scale", "{}", true, "" },
	{ "add_wear",        "{\"material\":\"mat_grey\"}", true, "" },
	{ "add_wetness",     "{\"material\":\"mat_grey\"}", true, "" },
	{ "make_fabric",     "{\"material\":\"mat_cloth\",\"fabric\":\"cotton\"}", true, "" },
	{ "add_fuzz",        "{}", true, "" },
	{ "build_element",   "{\"element\":\"lantern\",\"height\":0.8,\"pieces\":[\"body\"]}", true,
		"uniformcolor_painter\n{\n\tname lantern_pnt\n\tcolor 0.7 0.6 0.2\n}\n"
		"lambertian_material\n{\n\tname lantern_mat\n\treflectance lantern_pnt\n}\n"
		"box_geometry\n{\n\tname lantern_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n"
		"standard_object\n{\n\tname lantern_body\n\tgeometry lantern_geo\n\tmaterial lantern_mat\n\tposition 0 0.4 0\n}\n" },
	{ "light_scene",     "{}", true,
		"rect_light\n{\n\tname window_light\n\tcenter -2 1 0\n\tsize 1 1\n\tfacing 1 0 0\n\tcolor 1 1 1\n\texitance 12\n}\n" },
	{ "populate_scene",  "{}", true,
		"standard_object\n{\n\tname ball_two\n\tgeometry ball\n\tmaterial mat_grey\n\tposition 1.2 0 -0.5\n}\n"
		"standard_object\n{\n\tname ball_bad\n\tgeometry no_such\n\tmaterial mat_grey\n}\n" },
	{ "environment_scene", "{}", true,
		"uniformcolor_painter\n{\n\tname dome_sky\n\tcolor 0.3 0.4 0.6\n}\n" },
	{ "frame_scene",     "{}", true,
		"pinhole_camera\n{\n\tname cam\n\tlocation 0 1 6\n\tlookat 0 0.2 0\n\tup 0 1 0\n\tfov 35\n}\n" },
	// Doc 93 P4: the staged build, and the reads only an open plan reaches.
	{ "file_build_plan", "{\"elements\":[{\"element\":\"crate\",\"pieces\":[\"box\"],\"construction\":[\"primitive\"],\"outline\":\"0 0; 1 0; 1 1; 0 1\"}]}", true, "" },
	{ "insert_chunk",    "{\"chunkText\":\"standard_object\\n{\\n\\tname crate_obj\\n\\tgeometry ball\\n\\tmaterial mat_grey\\n\\tposition 0.6 1.7 2\\n\\tscale 0.2 0.2 0.2\\n}\\n\"}", true, "" },
	{ "render",          "{}", true, "", "PLAN ELEMENTS UNDER 1%" },   // the census reads the camera for this sentence
	{ "finish_element",  "{}", true, "" },
	{ "reopen_element",  "{\"element\":\"crate\"}", true, "" },
	{ "build_element",   "{\"element\":\"crate\",\"height\":0.8}", true,
		"box_geometry\n{\n\tname crate_geo\n\twidth 0.4\n\theight 0.8\n\tdepth 0.4\n}\n" },
	{ "place_element",   "{\"element\":\"crate\",\"position\":\"0.1 0 0\"}", true, "" },
	{ "render",          "{\"isolate\":\"crate_obj\",\"target\":\"crate\"}", true, "" },
	{ "sim_list",        "{}", true, "" },
	{ "sim_status",      "{}", true, "" },
	{ "sim_status",      "{\"jobId\":99999}", true, "" },
	{ "sim_wait",        "{\"jobId\":99999,\"timeoutMs\":1}", true, "" },
	{ "sim_cache",       "{}", true, "" },
	{ "sim_param_get",   "{\"simulation\":\"flag\"}", true, "" },
	{ "sim_param_get",   "{\"simulation\":\"flag\",\"param\":\"frames\"}", true, "" },
	{ "sim_param_set",   "{\"simulation\":\"flag\",\"param\":\"frames\",\"value\":\"4\"}", true, "" },
	{ "sim_param_set",   "{\"simulation\":\"flag\",\"param\":\"pin\",\"value\":\"u0v1\",\"occurrence\":1}", true, "" },
	{ "sim_live_start",  "{\"simulation\":\"flag\"}", true, "" },   // doc 93 P5: its setup runs on another thread
	{ "propose_patch",   "{\"target\":\"lamp\",\"param\":\"power\",\"value\":\"42\"}", true, "" },   // under the run
	{ "sim_list",        "{}", true, "" },
	{ "sim_seek",        "{\"time\":0.0}", true, "" },
	{ "sim_live_stop",   "{\"simulation\":\"flag\"}", true, "" },
	{ "sim_bake",        "{\"simulation\":\"no_such\"}", false, "" },   // refused after everything it reads
	{ "sim_cancel",      "{\"simulation\":\"flag\"}", false, "" },
	{ "render_job_start", "{\"width\":16,\"height\":16,\"samples\":1}", false, "" },
	{ "render_job_status", "{}", true, "" },
	{ "render_job_wait",  "{\"jobId\":\"none\",\"timeoutMs\":1}", true, "" },
	{ "render_job_cancel", "{\"jobId\":\"none\"}", true, "" },
	{ "revert_to_revision", "{\"revision\":1}", true, "" },
	// Doc 94 Q1/Q3: the window's state, its log, and the shared history.
	{ "app_state",       "{}", true, "", "\"surface\":\"window\"" },
	{ "read_log",        "{}", true, "" },
	{ "read_log",        "{\"since\":0,\"limit\":5}", true, "" },
	{ "undo",            "{}", true, "", "\"undone\"" },
	{ "redo",            "{}", true, "", "\"redone\"" },
	// Doc 94 Q4: the window's transport (the play reads whether the scene animates, the answer the range).
	{ "timeline",        "{\"action\":\"seek\",\"time\":0.0}", true, "", "\"changed\":true" },
	{ "timeline",        "{\"action\":\"play\",\"fps\":30}", true, "", "\"owner\":\"you\"" },
	{ "timeline",        "{\"action\":\"pause\"}", true, "" },
	{ "timeline",        "{\"action\":\"stop\"}", true, "", "\"animated\":true" },
	{ "save_scene",      "{}", true, "" },
	{ "save_scene",      "{\"copyTo\":\"copy.RISEscene\"}", true, "" },
	{ "save_scene",      "{}", true, "" },
	// Doc 94 Q2: the window's scene.  This window takes no scene requests (no host hook), so each is
	// refused after everything the session reads for it (the jail; never the live scene).
	{ "open_scene",      "{\"path\":\"copy.RISEscene\"}", false, "" },
	{ "open_scene",      "{\"path\":\"missing.RISEscene\"}", false, "" },
	{ "new_scene",       "{\"path\":\"q2_new.RISEscene\"}", false, "" },
	{ "close_scene",     "{}", false, "" },
	// Doc 94 Q5: the window's view and selection.  This window runs a view request at once, on the calling
	// thread (its hook plays the main queue), so the audit sees the window's part too.
	{ "view",            "{\"action\":\"free_fly\"}", true, "", "\"source\":\"free_fly\"" },
	{ "view",            "{\"action\":\"free_fly\",\"camera\":{\"location\":\"0 2 6\",\"lookat\":\"0 0 0\"}}", true, "" },
	{ "view",            "{\"action\":\"axis\",\"axis\":\"-z\"}", true, "" },
	{ "view",            "{\"action\":\"set_home\"}", true, "" },
	{ "view",            "{\"action\":\"home\"}", true, "" },
	{ "view",            "{\"action\":\"named_capture\",\"name\":\"aud\"}", true, "" },
	{ "view",            "{\"action\":\"named_restore\",\"name\":\"aud\"}", true, "" },
	{ "view",            "{\"action\":\"named_update\",\"name\":\"aud\"}", true, "" },
	{ "view",            "{\"action\":\"named_promote\",\"name\":\"aud\",\"cameraName\":\"aud_cam\"}", true, "", "\"camera\":\"aud_cam\"" },
	{ "view",            "{\"action\":\"named_delete\",\"name\":\"aud\"}", true, "" },
	{ "view",            "{\"action\":\"mode\",\"mode\":\"normals\"}", false, "" },   // no interactive renderer here
	{ "view",            "{\"action\":\"scene_camera\"}", true, "" },
	{ "select",          "{\"category\":\"light\",\"name\":\"lamp\"}", true, "" },
	{ "select",          "{\"category\":\"camera\",\"name\":\"cam\"}", true, "" },
	{ "select",          "{}", true, "" },
	// Doc 94 Q7: the canvas's gates (resolve by name, legality, cycle, ownership) and its three edits.
	{ "graph",           "{\"action\":\"check\",\"target\":\"mat_cloth\",\"slot\":\"reflectance\",\"source\":\"pnt_grey\"}", true, "" },
	{ "graph",           "{\"action\":\"check\",\"target\":\"mat_cloth\",\"slot\":\"reflectance\",\"source\":\"nowhere\"}", false, "" },
	{ "graph",           "{\"action\":\"connect\",\"target\":\"mat_cloth\",\"slot\":\"reflectance\",\"source\":\"pnt_grey\"}", true, "" },
	{ "graph",           "{\"action\":\"duplicate\",\"target\":\"pnt_rust\"}", true, "" },
	{ "graph",           "{\"action\":\"delete\",\"target\":\"pnt_rust\"}", false, "" },
	{ "graph",           "{\"action\":\"delete\",\"target\":\"pnt_cloth\",\"cascade\":true}", true, "" },
};

//! Run every call for `access`'s class and fail each one that read live state without the lock.
static void RunAudit( const std::string& scene, HarnessAccess access, const char* cls )
{
	std::printf( "=== 1. live reads, every verb routable for %s ===\n", cls );
	Window w;
	Check( w.Open( scene, access ), std::string( "1 (premise) the window opens: " ) + cls );
	ProbeScope probe( w.job, w.controller );
	g_probed.store( 0 );
	const auto run = [&]( const std::string& label, const std::function<void()>& body ) {
		{ std::lock_guard<std::mutex> lk( g_seenMutex ); g_label = label; }
		body();
		std::lock_guard<std::mutex> lk( g_seenMutex );
		std::string names;
		for( const std::string& a : g_unlocked[label] ) names += ( names.empty() ? "" : ", " ) + a;
		Check( names.empty(), std::string( "1 " ) + cls + ": " + label + " reads live scene state without the commit lock: " + names );
	};
	std::unique_ptr<AgentMcpAdapter> a;
	run( "connecting (session construction)", [&]() { a = w.Adapter(); } );
	if( !a ) return;

	JsonValue env; std::string err;
	run( "tools/list", [&]() { JsonParse( a->HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}" ), env, err ); } );
	std::set<std::string> listed, covered;
	for( std::size_t i = 0; i < env.get( "result" ).get( "tools" ).size(); ++i )
		listed.insert( env.get( "result" ).get( "tools" ).at( i ).get( "name" ).asString() );
	run( "resources/read (the scene)", [&]() {
		a->HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/read\",\"params\":{\"uri\":\"rise://scene/document\"}}" ); } );

	for( const AuditCall& c : kAudit ) {
		const std::string tool = c.tool;
		if( !listed.count( tool ) ) continue;
		covered.insert( tool );
		const std::string label = tool + c.args;
		JsonValue r;
		run( label, [&]() {
			r = Tool( *a, tool, Parse( c.args ) );
			for( int step = 0; *c.answer && step < 3 && r.get( "needsCompletion" ).asBool( false ) && !r.get( "optional" ).asBool( false ); ++step )
				r = Tool( *a, tool, With( With( Obj(), "ticket", r.get( "ticket" ).asString() ), "completion",
				                          r.get( "step" ).asString() == "sources" ? std::string( "a window on the left\n" ) : std::string( c.answer ) ) );
		} );
		if( c.mustWork && access == HarnessAccess::Full ) {
			const bool bad = r.has( "error" ) || ( r.has( "ok" ) && !r.get( "ok" ).asBool( false ) ) ||
			                 ( r.has( "applied" ) && r.get( "applied" ).isBool() && !r.get( "applied" ).asBool( false ) );
			Check( !bad, "1 (premise) " + label + " reached its successful path: " + JsonSerialize( r ).substr( 0, 300 ) );
			if( c.expect ) Check( JsonSerialize( r ).find( c.expect ) != std::string::npos, "1 (premise) " + label + " holds `" + c.expect + "`: " + JsonSerialize( r ).substr( 0, 1500 ) );
		}
	}
	for( const std::string& t : listed )
		Check( covered.count( t ) == 1, std::string( "1 " ) + cls + ": " + t + " is routable, so it needs a call in this audit" );
	Check( g_probed.load() > 50, "1 (premise) the probe saw the reads (" + std::to_string( g_probed.load() ) + ")" );
}

//! The scene without its simulation (render_job_start refuses an unbaked one).
static std::string PlainScene()
{
	const std::string t = kSceneText;
	return t.substr( 0, t.find( "cloth_simulation" ) );
}

static std::string DocText( Window& w )
{
	bool has = false; std::string text; RISE::Cst::CstHeadVersion v;
	w.controller->ReadAgentSceneSnapshot( has, text, v );
	return text;
}

static std::string HeadNow( Window& w )
{
	const RISE::Cst::CstHeadVersion v = w.controller->ReadAgentHeadVersion();
	JsonValue o = Obj();
	o.set( "uuid", JsonValue::MakeNumber( static_cast<double>( v.uuid ) ) );
	o.set( "revision", JsonValue::MakeNumber( static_cast<double>( v.revision ) ) );
	return JsonSerialize( o );
}

//////////////////////////////////////////////////////////////////////
// 2. render_job_start's identity strings
//////////////////////////////////////////////////////////////////////

static void TestRenderJobIdentity( const std::string& scene )
{
	std::printf( "=== 2. render_job_start reads the scene identity under the lock ===\n" );
	Window w;
	Check( w.Open( scene, HarnessAccess::Full ), "2 (premise) the window opens" );
	std::unique_ptr<AgentMcpAdapter> a = w.Adapter();
	ProbeScope probe( w.job, w.controller );
	{ std::lock_guard<std::mutex> lk( g_seenMutex ); g_label = "job"; }
	const long before = g_probed.load();
	// Refused by the job manager, after everything the verb reads.
	const JsonValue r = Tool( *a, "render_job_start", Parse( "{\"width\":16,\"height\":16,\"samples\":1,\"output\":\"../out.png\"}" ) );
	Check( !r.get( "ok" ).asBool( true ) && g_probed.load() > before, "2 (premise) the call ran to the job manager: " + JsonSerialize( r ).substr( 0, 200 ) );
	std::lock_guard<std::mutex> lk( g_seenMutex );
	std::string names;
	for( const std::string& n : g_unlocked["job"] ) names += n + " ";
	Check( names.empty(), "2 render_job_start reads live scene state without the commit lock: " + names );
}

//////////////////////////////////////////////////////////////////////
// 3. A batch reports its own last commit
//////////////////////////////////////////////////////////////////////

static const char* const kThreeChunks =
	"\"chunks\":[\"sphere_geometry\\n{\\n\\tname b1\\n\\tradius 0.2\\n}\\n\",\"sphere_geometry\\n{\\n\\tname b2\\n\\tradius 0.2\\n}\\n\","
	"\"sphere_geometry\\n{\\n\\tname b3\\n\\tradius 0.2\\n}\\n\"]";
static const char* const kThreePatches =
	"\"patches\":[{\"target\":\"ball\",\"param\":\"radius\",\"value\":\"0.51\"},{\"target\":\"ball\",\"param\":\"radius\",\"value\":\"0.52\"},"
	"{\"target\":\"ball\",\"param\":\"radius\",\"value\":\"0.53\"}]";

static void TestBatchHeads( const std::string& scene )
{
	std::printf( "=== 3. a batch never vouches for someone else's edit ===\n" );
	for( const char* verb : { "insert_chunks", "propose_patches" } )
	for( int when = 0; when < 4; ++when )   // 0 quiet, 1 between two of its commits, 2 before its only commit, 3 after its last
	{
		static const char* const kWhen[] = { "with nobody else editing", "with an edit between two of its commits",
		                                     "with an edit before its only commit", "with an edit after its last commit" };
		const std::string L = std::string( "3 " ) + verb + " " + kWhen[when] + ": ";
		Window w;
		Check( w.Open( scene, HarnessAccess::Full ), L + "(premise) the window opens" );
		std::unique_ptr<AgentMcpAdapter> a = w.Adapter();
		SceneEditController* c = w.controller;
		int edits = 0;
		const auto user = [c, &edits]() { if( edits++ == 0 ) UserEdit( c, "lamp", "omni_light", "power", "77" ); };
		// insert_chunks makes one commit; a chunk that is refused and a spent isolation budget make it one per chunk.
		const bool perChunk = when == 1 && std::string( verb ) == "insert_chunks";
		if( perChunk ) { w.job->ForTest_SetCstBatchIsolationBudget( 1 ); w.last->ForTest_SetAfterOwnCommit( user ); }
		else if( when == 1 || when == 2 ) w.last->ForTest_SetAfterDeferHook( [user]( std::size_t ) { user(); } );
		if( when == 3 ) w.last->ForTest_SetAfterBatchCommit( user );
		// With a base the first patch commits on its own, so propose_patches makes two commits.
		std::string list = std::string( verb ) == "insert_chunks" ? kThreeChunks : kThreePatches;
		if( perChunk ) list.insert( list.size() - 1, ",\"sphere_geometry\\n{\\n\\tname b4\\n\\tradius x\\n}\\n\"" );
		const std::string args = "{" + list +
			( when == 2 ? std::string() : ",\"baseHeadVersion\":" + HeadNow( w ) ) + "}";
		const JsonValue r = Tool( *a, verb, Parse( args ) );
		w.last->ForTest_SetAfterDeferHook( std::function<void( std::size_t )>() );
		w.last->ForTest_SetAfterBatchCommit( std::function<void()>() );
		w.last->ForTest_SetAfterOwnCommit( std::function<void()>() );
		const JsonValue& results = r.get( "results" );
		Check( r.get( "applied" ).asNumber() == 3 && results.size() == ( perChunk ? 4u : 3u ), L + "(premise) all three landed: " + JsonSerialize( r ).substr( 0, 300 ) );
		Check( edits == 0 || when != 0, L + "(premise) the edit happened when it should" );
		const std::string told = Head( results.at( 2 ) );
		bool same = true;
		for( std::size_t i = 0; i < results.size(); ++i ) same = same && Head( results.at( i ) ) == told;
		Check( same, L + "every element reports one head" );
		if( when == 0 ) { Check( told == HeadNow( w ), L + "it is the current head" ); }
		else Check( told != HeadNow( w ), L + "the version reported is not the one that holds the user's edit" );
		// The guarded edit the version is for.
		const JsonValue g = Tool( *a, "propose_patch", Parse( "{\"target\":\"lamp\",\"param\":\"power\",\"value\":\"5\",\"baseHeadVersion\":" + told + "}" ) );
		Check( g.get( "status" ).asString() == ( when == 0 ? "applied" : "conflict" ), L + "a patch guarded by it is " + g.get( "status" ).asString() );
		if( when != 0 ) Check( DocText( w ).find( "power 77" ) != std::string::npos, L + "the user's edit is still there" );
	}
}

//////////////////////////////////////////////////////////////////////
// 4. environment_scene and a dome someone else bound
//////////////////////////////////////////////////////////////////////

static void TestEnvironmentBinding( const std::string& scene )
{
	std::printf( "=== 4. environment_scene never replaces a dome bound meanwhile ===\n" );
	const char* const answer = "uniformcolor_painter\n{\n\tname dome_sky\n\tcolor 0.3 0.4 0.6\n}\n";
	for( int when = 0; when < 4; ++when )   // 0 quiet, 1 before the report, 2 inside the binding batch, 3 an unrelated edit
	{
		static const char* const kWhen[] = { "with nobody else editing", "bound before RISE's own binding",
		                                     "bound while RISE's binding is prepared", "with an unrelated edit" };
		const std::string L = std::string( "4 " ) + kWhen[when] + ": ";
		Window w;
		Check( w.Open( scene, HarnessAccess::Full ), L + "(premise) the window opens" );
		std::unique_ptr<AgentMcpAdapter> a = w.Adapter();
		SceneEditController* c = w.controller;
		int edits = 0;
		const auto bind = [c, &edits]() { if( edits++ == 0 ) UserEdit( c, "", "pathtracing_pel_rasterizer", "radiance_map", "pnt_rust" ); };
		const auto dim  = [c, &edits]() { if( edits++ == 0 ) UserEdit( c, "lamp", "omni_light", "power", "77" ); };
		const JsonValue asked = Tool( *a, "environment_scene", Obj() );
		if( when == 1 ) w.last->ForTest_SetBeforeHandoffReport( bind );
		if( when == 3 ) w.last->ForTest_SetBeforeHandoffReport( dim );
		if( when == 2 ) w.last->ForTest_SetBeforeHandoffReport( [&]() { w.last->ForTest_SetAfterDeferHook( [bind]( std::size_t ) { bind(); } ); } );
		const JsonValue r = Tool( *a, "environment_scene", With( With( Obj(), "ticket", asked.get( "ticket" ).asString() ), "completion", std::string( answer ) ) );
		w.last->ForTest_SetBeforeHandoffReport( std::function<void()>() );
		w.last->ForTest_SetAfterDeferHook( std::function<void( std::size_t )>() );
		const std::string doc = DocText( w );
		const std::string told = JsonSerialize( r );
		Check( r.get( "ok" ).asBool( false ) && doc.find( "name dome_sky" ) != std::string::npos, L + "(premise) the painter landed: " + told.substr( 0, 300 ) );
		const bool ours  = doc.find( "radiance_map dome_sky" ) != std::string::npos;
		const bool users = doc.find( "radiance_map pnt_rust" ) != std::string::npos;
		if( when == 0 ) { Check( ours, L + "the painter is bound as the dome" ); continue; }
		Check( edits >= 1, L + "(premise) the edit happened" );
		Check( !ours, L + "RISE did not write its own binding" );
		if( when != 3 ) Check( users, L + "the dome the user bound is still bound" );
		Check( told.find( "someone else" ) != std::string::npos && told.find( "radiance_map" ) != std::string::npos,
		       L + "the result says why, and how to bind it: " + told.substr( 0, 1500 ) );
		Check( r.get( "documentMoved" ).asBool( false ), L + "the result says the document moved" );
	}
}

//////////////////////////////////////////////////////////////////////
// 5. The chunk limit and stray braces
//////////////////////////////////////////////////////////////////////

static void TestChunkLimit( const std::string& scene )
{
	std::printf( "=== 5. the chunk limit counts chunks ===\n" );
	struct Case { std::size_t chunks; std::size_t braces; bool refused; const char* label; };
	const std::size_t N = AgentSession::kHandoffMaxChunks;
	const Case cases[] = {
		{ N,     AgentSession::kHandoffMaxProblems,      false, "exactly the limit, then as many stray braces as are reported" },
		{ N,     AgentSession::kHandoffMaxProblems + 40, false, "exactly the limit, then many more" },
		{ N + 1, 0,                                      true,  "one chunk too many" },
		{ N + 1, AgentSession::kHandoffMaxProblems + 1,  true,  "one chunk too many after the stray braces" },
	};
	for( const Case& k : cases )
	{
		const std::string L = std::string( "5 " ) + k.label + ": ";
		Window w;
		Check( w.Open( scene, HarnessAccess::Full ), L + "(premise) the window opens" );
		std::unique_ptr<AgentMcpAdapter> a = w.Adapter();
		const JsonValue asked = Tool( *a, "build_element", Parse( "{\"element\":\"many\",\"height\":1}" ) );
		std::string text;
		for( std::size_t i = 0; i < k.chunks; ++i ) {
			if( i == N ) text += std::string( k.braces, '}' ) + "\n";   // the braces come before the last one
			text += "uniformcolor_painter\n{\n\tname many_p" + std::to_string( i ) + "\n\tcolor 0.5 0.5 0.5\n}\n";
		}
		if( k.chunks <= N ) text += std::string( k.braces, '}' ) + "\n";
		const std::string before = DocText( w );
		const JsonValue r = Tool( *a, "build_element", With( With( Obj(), "ticket", asked.get( "ticket" ).asString() ), "completion", text ) );
		if( k.refused ) {
			Check( r.get( "refusal" ).asString() == "too_many_chunks" && DocText( w ) == before, L + "refused whole: " + JsonSerialize( r ).substr( 0, 200 ) );
			continue;
		}
		Check( !r.has( "refusal" ) && r.get( "ok" ).asBool( false ) && r.get( "chunksExtracted" ).asNumber() == static_cast<double>( N ),
		       L + "applied: " + JsonSerialize( r ).substr( 0, 200 ) );
		Check( DocText( w ).find( "name many_p" + std::to_string( N - 1 ) + "\n" ) != std::string::npos, L + "the last chunk landed" );
	}
}

int main()
{
	std::printf( "=== AgentLiveReadTest ===\n" );
	const std::string scene = WriteScene( "liveread.RISEscene", kSceneText );
	RunAudit( scene, HarnessAccess::Full, "GuiFull" );
	WriteScene( "liveread.RISEscene", kSceneText );
	RunAudit( scene, HarnessAccess::Review, "GuiReview" );
	const std::string plain = WriteScene( "plain.RISEscene", PlainScene() );
	TestRenderJobIdentity( plain );
	TestBatchHeads( plain );
	TestEnvironmentBinding( plain );
	TestChunkLimit( plain );
	std::error_code ec;
	std::filesystem::remove_all( ScratchDir(), ec );
	std::printf( "AgentLiveReadTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}
