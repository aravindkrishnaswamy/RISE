//////////////////////////////////////////////////////////////////////
//
//  AgentHarnessEndpointTest.cpp - doc 92 S8: the app-level harness
//    endpoint, its discovery record, and `rise mcp` (proxy + headless).
//
//    Sections
//      1. Discovery record: atomic temp+rename write, 0600 file in a 0700
//         directory, refusal of a record that is not 0600 / not ours / a
//         symlink, refusal of a group- or world-writable directory,
//         stale-record rejection (dead pid, recycled pid = wrong stamp,
//         zero stamp) with deletion, removal on Stop.
//      2. Endpoint: no-scene sessions answer "no scene is open in RISE";
//         AttachScene drops sessions (404) and rewrites the record;
//         DetachScene drains a blocked in-flight call without any help
//         from the calling ("main") thread.
//      3. Proxy over a real endpoint: waiting mode, waiting -> attach with
//         tools/list_changed, Mcp-Session-Id carriage, read-safe replay
//         after a scene switch, a mutating call after a switch returns the
//         reset error and is NOT applied, and a lost mutating response
//         returns "outcome unknown" (against a fake upstream).
//      4. Headless `rise mcp --scene`: lazy load, read-only, bad file;
//         argument parsing.
//      7. S7 declared scene path (untitled starter, Save-As re-attach).
//      8. S9 Full control: GuiFull visibility (resolve_proposal /
//         list_proposals unroutable), commits as ONE labelled undo step each
//         (insert, patch, sim_param_set), the activity feed (and that its
//         poll never waits on the controller mutex), the output-path veto on
//         the committing thread, Review <-> Full (generation, record,
//         list_changed, reset rule), waiting -> Full, and THE REVOKE RACE: an
//         insert accepted for dispatch when the user revokes never lands.
//      9. S9 re-arm on identity change: after a Save-As the old sessions
//         cannot commit (identity pin); the re-attach re-arms on the new file.
//     10. S11 render jobs: Revoke cancels the jobs harness sessions started.
//     11. Doc 93 P3: a reference image and the scene target belong to one
//         client session of one grant, and Review routes none of their verbs.
//     12. Doc 93 P1 simulation bakes: Revoke stops the harness-started ones
//         only (a real rise-sim worker: this program re-run with
//         --rise-sim-worker).
//     13. Doc 93 P5 live simulation: a harness's live run ends with its
//         session (revoke, Review, scene switch, DELETE), never the user's;
//         refusals, takeover, activity and coalescing, no undo records, a
//         revoke during a setup or a long solver step, a render in the way,
//         and access changes during every verb; edits under a harness's and
//         under the user's run, the size limits, idle expiry, and the window's
//         playhead poll (13a).
//     14. Doc 94 Q1/Q3: app_state (every field, before and after the window
//         publishes, behind a render, headless), read_log (tail, cursor,
//         clear, bounds), undo / redo of the shared history (a harness's step
//         and the user's, labels, activity, every refusal, the revision ring,
//         stale bases and tickets, the selection left to the window, a revoke
//         race, Revoke re-applies nothing), visibility per class.
//
//    POSIX only (fork, sockets, file modes); trivially passes on Windows.
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/AgentAppState.h"
#include "../src/Library/Agent/AgentDiscoveryRecord.h"
#include "../src/Library/Agent/AgentHarnessEndpoint.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentMcpStdioProxy.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Agent/RenderJobManager.h"
#include "../src/Library/Job.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/SceneEditor/LiveSimulation.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Geometry/SimulatedMeshGeometry.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/SimulationBakeManager.h"
#include "../src/Library/Simulation/SimulationProcess.h"
#include "../src/Library/Simulation/SimulationWorker.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fstream>
#include <iterator>
#include <filesystem>
#include <climits>
#include <cmath>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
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

#ifndef _WIN32

#include <arpa/inet.h>
#include <csignal>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

//////////////////////////////////////////////////////////////////////
// Fixtures
//////////////////////////////////////////////////////////////////////

static std::string MakeDir( const std::string& leaf )
{
	std::string base = RISE::TestSupport::ScratchBaseDir();
	if( !base.empty() && base.back() != '/' ) base += '/';
	const std::string d = base + std::to_string( (long)getpid() ) + "_" + leaf;
	mkdir( d.c_str(), 0700 );
	return d;
}

static std::string WriteFile( const std::string& path, const std::string& text )
{
	std::ofstream f( path.c_str(), std::ios::binary );
	f << text;
	return path;
}

static std::string SceneText( const char* marker )
{
	return std::string(
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise false\n}\n\n"
		"film\n{\n\twidth 16\n\theight 16\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\n\tname pnt_albedo\n\tcolor 0.5 0.5 0.5\n}\n\n"
		"lambertian_material\n{\n\tname mat_diffuse\n\treflectance pnt_albedo\n}\n\n"
		"sphere_geometry\n{\n\tname " ) + marker + "\n\tradius 0.8\n}\n\n"
		"standard_object\n{\n\tname obj_sph\n\tgeometry " + marker + "\n\tmaterial mat_diffuse\n}\n";
}

//! A controller whose render pass is a short cancellable sleep (the same
//! fixture AgentLoopbackHttpTest uses): a real render thread and mMutex.
class TestController : public SceneEditController
{
public:
	explicit TestController( IJobPriv& job ) : SceneEditController( job, 0 ) {}
	std::function<void()> mOnHarnessRunBuilt;   //!< doc 93 P5: between a run's setup and its attach
	std::function<void()> mOnHarnessStopAdmitted;   //!< doc 94 Q4: between a stop's checks and what it ends
	std::function<void()> mOnConsumerAdopted;   //!< ... and between taking a rebuilt consumer and showing the run in it
protected:
	void ForTest_OnConsumerAdopted() override { if( mOnConsumerAdopted ) mOnConsumerAdopted(); }
	void ForTest_OnHarnessRunBuilt() override { if( mOnHarnessRunBuilt ) mOnHarnessRunBuilt(); }
	void ForTest_OnHarnessStopAdmitted() override { if( mOnHarnessStopAdmitted ) mOnHarnessStopAdmitted(); }
	void DoOneRenderPass() override
	{
		for( int i = 0; i < 5; ++i ) {
			if( IsCancelRequested() ) return;
			std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
		}
	}
};

struct LiveScene
{
	std::string     path;
	Job*            job = nullptr;
	TestController* controller = nullptr;

	bool Open( const std::string& p, bool asTheApp = false )
	{
		path = p;
		job = new Job();
		// Doc 94 Q2 follow-up P2: the app loads through LoadAsciiSceneAuto (RISEBridge.loadAsciiScene); the
		// stand-in window (Q2Host) does the same, so the load identity it checks is the app route's.
		if( !( asTheApp ? job->LoadAsciiSceneAuto( p.c_str() ) : job->LoadAsciiSceneViaCst( p.c_str() ) ) ) return false;
		controller = new TestController( *job );
		controller->Start();
		return true;
	}
	void Close()
	{
		if( controller ) { controller->Stop(); delete controller; controller = nullptr; }
		if( job ) { job->release(); job = nullptr; }
	}
	AgentHarnessEndpoint::SceneSnapshot Snapshot() const
	{
		AgentHarnessEndpoint::SceneSnapshot s;
		s.job = job;
		s.controller = controller;
		s.scenePath = path;
		return s;
	}
	std::size_t Proposals() const { return controller ? controller->ListProposals().size() : 0; }
};

//////////////////////////////////////////////////////////////////////
// Raw HTTP client (for endpoint-level checks)
//////////////////////////////////////////////////////////////////////

struct HttpResp
{
	int         status = 0;
	std::string sessionId;
	std::string body;
};

//! Doc 94 Q2 review P1-2: an independent scan of JSON text for an object that holds a key twice (strict
//! clients reject such a message; RISE's own parser would silently take the last).  Every response this test
//! reads goes through it, and so does each tool result's text when that is JSON.
static int g_wireBodies = 0, g_wireDuplicates = 0;
static std::string g_wireDuplicateExample;
namespace JsonDup
{
	static void Ws( const std::string& t, std::size_t& i ) { while( i < t.size() && std::isspace( (unsigned char)t[i] ) ) ++i; }
	static bool Str( const std::string& t, std::size_t& i, std::string* out )
	{
		if( i >= t.size() || t[i] != '"' ) return false;
		const std::size_t s = ++i;
		while( i < t.size() && t[i] != '"' ) { if( t[i] == '\\' ) ++i; ++i; }
		if( i >= t.size() ) return false;
		if( out ) *out = t.substr( s, i - s );
		++i;
		return true;
	}
	static bool Value( const std::string& t, std::size_t& i, bool& dup, std::string& key, int depth );
	static bool Value( const std::string& t, std::size_t& i, bool& dup, std::string& key, int depth )
	{
		if( depth > 200 ) return false;
		Ws( t, i );
		if( i >= t.size() ) return false;
		if( t[i] == '{' ) {
			++i;
			std::set<std::string> seen;
			Ws( t, i );
			if( i < t.size() && t[i] == '}' ) { ++i; return true; }
			for( ;; ) {
				Ws( t, i );
				std::string k;
				if( !Str( t, i, &k ) ) return false;
				if( !seen.insert( k ).second && !dup ) { dup = true; key = k; }
				Ws( t, i );
				if( i >= t.size() || t[i] != ':' ) return false;
				++i;
				if( !Value( t, i, dup, key, depth + 1 ) ) return false;
				Ws( t, i );
				if( i < t.size() && t[i] == ',' ) { ++i; continue; }
				if( i < t.size() && t[i] == '}' ) { ++i; return true; }
				return false;
			}
		}
		if( t[i] == '[' ) {
			++i;
			Ws( t, i );
			if( i < t.size() && t[i] == ']' ) { ++i; return true; }
			for( ;; ) {
				if( !Value( t, i, dup, key, depth + 1 ) ) return false;
				Ws( t, i );
				if( i < t.size() && t[i] == ',' ) { ++i; continue; }
				if( i < t.size() && t[i] == ']' ) { ++i; return true; }
				return false;
			}
		}
		if( t[i] == '"' ) return Str( t, i, nullptr );
		while( i < t.size() && t[i] != ',' && t[i] != '}' && t[i] != ']' && !std::isspace( (unsigned char)t[i] ) ) ++i;
		return true;
	}
	//! True when `t` parses as JSON and some object in it holds a key twice.
	static bool HasDuplicate( const std::string& t, std::string& key )
	{
		std::size_t i = 0;
		bool dup = false;
		return Value( t, i, dup, key, 0 ) && dup;
	}
}

static void CheckWireForDuplicates( const std::string& body );

static HttpResp Post( unsigned short port, const std::string& token, const std::string& sid, const std::string& body )
{
	HttpResp r;
	const int s = socket( AF_INET, SOCK_STREAM, 0 );
	if( s < 0 ) return r;
	struct timeval tv; tv.tv_sec = 20; tv.tv_usec = 0;
	setsockopt( s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof( tv ) );
	struct sockaddr_in a; std::memset( &a, 0, sizeof( a ) );
	a.sin_family = AF_INET; a.sin_port = htons( port );
	inet_pton( AF_INET, "127.0.0.1", &a.sin_addr );
	if( connect( s, (struct sockaddr*)&a, sizeof( a ) ) != 0 ) { close( s ); return r; }
	std::string req = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + token + "\r\n";
	if( !sid.empty() ) req += "Mcp-Session-Id: " + sid + "\r\n";
	req += "Content-Length: " + std::to_string( body.size() ) + "\r\n\r\n" + body;
	send( s, req.data(), req.size(), 0 );
	std::string raw; char buf[4096]; ssize_t n;
	while( ( n = recv( s, buf, sizeof( buf ), 0 ) ) > 0 ) raw.append( buf, (size_t)n );
	close( s );
	const size_t he = raw.find( "\r\n\r\n" );
	if( he == std::string::npos ) return r;
	r.status = std::atoi( raw.c_str() + raw.find( ' ' ) + 1 );
	const std::string head = raw.substr( 0, he );
	const size_t k = head.find( "Mcp-Session-Id: " );
	if( k != std::string::npos ) r.sessionId = head.substr( k + 16, head.find( "\r\n", k ) - k - 16 );
	r.body = raw.substr( he + 4 );
	CheckWireForDuplicates( r.body );
	return r;
}

static void CheckWireForDuplicates( const std::string& body )
{
	if( body.empty() || body[0] != '{' ) return;
	++g_wireBodies;
	std::string key;
	bool dup = JsonDup::HasDuplicate( body, key );
	// The text a tool returns is itself JSON for most verbs: check that too.
	JsonValue env; std::string e;
	if( !dup && JsonParse( body, env, e ) ) {
		const JsonValue& c = env.get( "result" ).get( "content" );
		for( std::size_t i = 0; c.isArray() && i < c.size() && !dup; ++i ) {
			const std::string t = c.at( i ).get( "text" ).asString();
			if( !t.empty() && t[0] == '{' ) dup = JsonDup::HasDuplicate( t, key );
		}
	}
	if( dup ) {
		++g_wireDuplicates;
		if( g_wireDuplicateExample.empty() ) g_wireDuplicateExample = "`" + key + "` in " + body.substr( 0, 200 );
	}
}

static const char* const kInit =
	"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\","
	"\"capabilities\":{},\"clientInfo\":{\"name\":\"s8test\"}}}";

static std::string Call( int id, const std::string& tool, const std::string& argsJson = "{}" )
{
	return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string( id ) + ",\"method\":\"tools/call\",\"params\":{\"name\":\"" +
	       tool + "\",\"arguments\":" + argsJson + "}}";
}

static std::string InsertArgs( const char* name )
{
	return std::string( "{\"chunkText\":\"sphere_geometry\\n{\\n\\tname " ) + name + "\\n\\tradius 0.25\\n}\\n\"}";
}

static bool IsToolError( const std::string& line )
{
	JsonValue v; std::string e;
	return JsonParse( line, v, e ) && v.get( "result" ).get( "isError" ).asBool( false );
}

static bool IsToolOk( const std::string& line )
{
	JsonValue v; std::string e;
	return JsonParse( line, v, e ) && v.has( "result" ) && !v.get( "result" ).get( "isError" ).asBool( true );
}

static std::vector<std::string> ListDir( const std::string& dir )
{
	std::vector<std::string> out;
	if( DIR* d = opendir( dir.c_str() ) ) {
		while( struct dirent* e = readdir( d ) ) {
			const std::string n( e->d_name );
			if( n != "." && n != ".." ) out.push_back( n );
		}
		closedir( d );
	}
	return out;
}

static std::uint64_t DeadPid()
{
	const pid_t p = fork();
	if( p == 0 ) _exit( 0 );
	int st = 0;
	waitpid( p, &st, 0 );
	return (std::uint64_t)p;
}

//////////////////////////////////////////////////////////////////////
// 1. Discovery record
//////////////////////////////////////////////////////////////////////

static void TestDiscoveryRecord()
{
	std::printf( "=== 1. discovery record ===\n" );
	const std::string dir = MakeDir( "s8_records" ) + "/harness";
	const std::uint64_t me = RISE::Simulation::CurrentProcessId();
	const std::uint64_t myStamp = RISE::Simulation::ProcessStartStamp( me );
	Check( myStamp != 0, "this process has a start stamp" );

	AgentDiscoveryRecord r;
	r.pid = me; r.startStamp = myStamp; r.port = 4242; r.token = "tok-abc"; r.mode = "review";
	r.scene = "/x/a.RISEscene"; r.appVersion = "1.2.3"; r.generation = 7;
	std::string err;
	Check( WriteDiscoveryRecord( dir, r, err ), "write a record (creates the directory) : " + err );
	const std::string path = HarnessRecordPath( dir, me );
	struct stat st;
	Check( stat( dir.c_str(), &st ) == 0 && ( st.st_mode & 0777 ) == 0700, "the record directory is 0700" );
	Check( stat( path.c_str(), &st ) == 0 && ( st.st_mode & 07777 ) == 0600, "the record file is 0600" );
	const ino_t firstInode = st.st_ino;
	{
		const std::vector<std::string> names = ListDir( dir );
		Check( names.size() == 1 && names[0] == std::to_string( (unsigned long long)me ) + ".json",
		       "exactly <pid>.json in the directory (no temp file left behind)" );
	}
	{
		AgentDiscoveryRecord back; std::string why;
		Check( ReadDiscoveryRecordFile( path, back, why ) == DiscoveryReadResult::Ok, "own record reads back Ok: " + why );
		Check( back.port == 4242 && back.token == "tok-abc" && back.scene == "/x/a.RISEscene" &&
		       back.startStamp == myStamp && back.mode == "review" && back.appVersion == "1.2.3" &&
		       back.generation == 7,
		       "every field round-trips (startStamp exactly, as a string; generation)" );
	}
	// Rewrite: a NEW inode replaces the old one (temp + rename, never in place).
	r.scene = "/x/b.RISEscene";
	Check( WriteDiscoveryRecord( dir, r, err ), "rewrite the record" );
	Check( stat( path.c_str(), &st ) == 0 && st.st_ino != firstInode && ( st.st_mode & 07777 ) == 0600,
	       "a rewrite renames a fresh 0600 inode over the old file (atomic, not in place)" );
	Check( ListDir( dir ).size() == 1, "still exactly one file after the rewrite" );

	// P2-3: an EXISTING directory is never chmod-ed: one that is not already
	// private is refused (e.g. RISE_HARNESS_DIR=$HOME, typically 0755).
	{
		chmod( dir.c_str(), 0755 );
		std::string werr;
		Check( !WriteDiscoveryRecord( dir, r, werr ) && werr.find( "not private" ) != std::string::npos,
		       "the writer refuses an existing 0755 directory with an error" );
		Check( stat( dir.c_str(), &st ) == 0 && ( st.st_mode & 0777 ) == 0755,
		       "and leaves its mode alone (no silent chmod)" );
		std::string notes;
		Check( ListLiveDiscoveryRecords( dir, notes ).empty() && notes.find( "not private" ) != std::string::npos,
		       "the reader refuses a 0755 directory too" );
		const std::string homeLike = MakeDir( "s8_homelike" );
		chmod( homeLike.c_str(), 0755 );
		Check( !WriteDiscoveryRecord( homeLike, r, werr ) && stat( homeLike.c_str(), &st ) == 0 &&
		       ( st.st_mode & 0777 ) == 0755 && ListDir( homeLike ).empty(),
		       "a $HOME-like existing directory is refused untouched (nothing written)" );
		chmod( dir.c_str(), 0700 );
		// A leaf RISE creates itself is made 0700 whatever the umask.
		const mode_t old = umask( 0 );
		const std::string fresh = MakeDir( "s8_fresh" ) + "/a/b";
		Check( WriteDiscoveryRecord( fresh, r, werr ) && stat( fresh.c_str(), &st ) == 0 && ( st.st_mode & 0777 ) == 0700,
		       "a leaf directory the writer creates is 0700 even under umask 0" );
		umask( old );
	}

	// Mode refusal.
	{
		chmod( path.c_str(), 0644 );
		AgentDiscoveryRecord back; std::string why;
		Check( ReadDiscoveryRecordFile( path, back, why ) == DiscoveryReadResult::Insecure, "a 0644 record is refused" );
		std::string notes;
		Check( ListLiveDiscoveryRecords( dir, notes ).empty() && notes.find( "0600" ) != std::string::npos,
		       "the lister skips it and says why" );
		chmod( path.c_str(), 0600 );
	}
	// Owner refusal (the seam makes our own files look like another user's).
	{
		ForTest_SetExpectedOwnerUid( (long)geteuid() + 1 );
		AgentDiscoveryRecord back; std::string why;
		Check( ReadDiscoveryRecordFile( path, back, why ) == DiscoveryReadResult::Insecure &&
		       why.find( "not owned" ) != std::string::npos, "a record not owned by the current user is refused" );
		std::string notes;
		Check( ListLiveDiscoveryRecords( dir, notes ).empty() && notes.find( "not owned" ) != std::string::npos,
		       "a directory not owned by the current user yields nothing" );
		std::string werr;
		Check( !WriteDiscoveryRecord( dir, r, werr ), "the writer refuses a directory it does not own" );
		ForTest_SetExpectedOwnerUid( -1 );
	}
	// Group/world-writable directory refusal (reader).
	{
		chmod( dir.c_str(), 0777 );
		std::string notes;
		Check( ListLiveDiscoveryRecords( dir, notes ).empty() && notes.find( "not private" ) != std::string::npos,
		       "a group/world-writable directory is refused by the reader" );
		chmod( dir.c_str(), 0700 );
		Check( ListLiveDiscoveryRecords( dir, notes ).size() == 1, "and accepted again once private" );
	}
	// Symlink refusal.
	{
		const std::string link = HarnessRecordPath( dir, 999999 );
		symlink( path.c_str(), link.c_str() );
		AgentDiscoveryRecord back; std::string why;
		Check( ReadDiscoveryRecordFile( link, back, why ) == DiscoveryReadResult::Insecure, "a symlinked record is refused" );
		unlink( link.c_str() );
	}
	// Stale: a dead pid.
	{
		AgentDiscoveryRecord d = r;
		d.pid = DeadPid();
		d.startStamp = myStamp;
		Check( WriteDiscoveryRecord( dir, d, err ), "write a dead pid's record" );
		const std::string dp = HarnessRecordPath( dir, d.pid );
		AgentDiscoveryRecord back; std::string why;
		Check( ReadDiscoveryRecordFile( dp, back, why ) == DiscoveryReadResult::Stale, "a dead pid's record is stale" );
		Check( access( dp.c_str(), F_OK ) != 0, "and deleted" );
	}
	// Stale: a recycled pid (this live pid, another start stamp).
	{
		AgentDiscoveryRecord d = r;
		d.startStamp = myStamp + 1;
		Check( WriteDiscoveryRecord( dir, d, err ), "write a recycled-pid record (live pid, wrong stamp)" );
		AgentDiscoveryRecord back; std::string why;
		Check( ReadDiscoveryRecordFile( path, back, why ) == DiscoveryReadResult::Stale,
		       "a live pid with a mismatched start stamp is stale (recycled pid)" );
		Check( access( path.c_str(), F_OK ) != 0, "and deleted" );
	}
	// Stale: stamp 0 must never mean "any process with this pid".
	{
		AgentDiscoveryRecord d = r;
		d.startStamp = 0;
		Check( WriteDiscoveryRecord( dir, d, err ), "write a zero-stamp record" );
		AgentDiscoveryRecord back; std::string why;
		Check( ReadDiscoveryRecordFile( path, back, why ) == DiscoveryReadResult::Stale, "a zero stamp is never trusted" );
	}
	Check( RemoveDiscoveryRecord( dir, me ), "remove is idempotent" );
}

//////////////////////////////////////////////////////////////////////
// 2. Endpoint
//////////////////////////////////////////////////////////////////////

static void TestEndpoint( const std::string& scenePathA, const std::string& scenePathB )
{
	std::printf( "=== 2. endpoint ===\n" );
	const std::string dir = MakeDir( "s8_endpoint" );
	LiveScene A, B;
	Check( A.Open( scenePathA ) && B.Open( scenePathB ), "two live scenes (job + controller)" );

	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = dir;
	opt.appVersion = "test";
	std::string err;
	Check( ep.Start( HarnessAccess::Review, opt, err ), "Start(Review) with no scene: " + err );
	const std::string recPath = ep.RecordPath();
	AgentDiscoveryRecord rec; std::string why;
	Check( ReadDiscoveryRecordFile( recPath, rec, why ) == DiscoveryReadResult::Ok && rec.port == ep.Port() &&
	       rec.token == ep.Token() && rec.mode == "review" && rec.scene.empty(),
	       "the record names the port, token, mode, and no scene" );

	// No scene: sessions exist, tools say so.
	HttpResp init = Post( ep.Port(), ep.Token(), "", kInit );
	Check( init.status == 200 && !init.sessionId.empty(), "initialize with no scene mints a session" );
	HttpResp rd = Post( ep.Port(), ep.Token(), init.sessionId, Call( 2, "read_document" ) );
	Check( rd.status == 200 && IsToolError( rd.body ) && rd.body.find( "no scene is open in RISE" ) != std::string::npos,
	       "with no scene every tool call answers 'no scene is open in RISE'" );

	// AttachScene: old sessions 404, record rewritten.
	ep.AttachScene( A.Snapshot() );
	Check( ep.SessionCount() == 0, "AttachScene drops every session" );
	HttpResp stale = Post( ep.Port(), ep.Token(), init.sessionId, Call( 3, "read_document" ) );
	Check( stale.status == 404, "the old session id gets 404 after a scene change" );
	Check( ReadDiscoveryRecordFile( recPath, rec, why ) == DiscoveryReadResult::Ok && rec.scene == scenePathA,
	       "the record is rewritten with the new scene" );
	init = Post( ep.Port(), ep.Token(), "", kInit );
	rd = Post( ep.Port(), ep.Token(), init.sessionId, Call( 4, "read_document" ) );
	Check( IsToolOk( rd.body ) && rd.body.find( "s8_marker_a" ) != std::string::npos, "a new session reads scene A" );

	// DetachScene drains a blocked call without the calling thread's help.
	{
		std::atomic<bool> armed( true ), entered( false );
		std::atomic<long long> callDoneNs( 0 );
		AgentHarnessEndpoint* epp = &ep;
		ep.ForTest_SetDispatchHook( [&armed, &entered, epp]() {
			if( !armed.exchange( false ) ) return;
			entered.store( true );
			// Block until DetachScene is waiting on us, then a little longer.
			for( int i = 0; i < 500 && !epp->ForTest_IsDetaching(); ++i )
				std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
			std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );
		} );
		HttpResp blocked;
		const std::string sid = init.sessionId;
		std::thread client( [&]() {
			blocked = Post( ep.Port(), ep.Token(), sid, Call( 5, "read_document" ) );
			callDoneNs.store( std::chrono::steady_clock::now().time_since_epoch().count() );
		} );
		for( int i = 0; i < 500 && !entered.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		Check( entered.load(), "a call is in flight (hook entered)" );
		const unsigned int cancels0 = A.controller->ForTest_GetAgentCancelRequestCount();
		const auto t0 = std::chrono::steady_clock::now();
		ep.DetachScene();   // this thread does nothing else while it waits
		const long long detachDoneNs = std::chrono::steady_clock::now().time_since_epoch().count();
		const double waitedMs = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		client.join();
		Check( blocked.status == 200 && IsToolOk( blocked.body ) && blocked.body.find( "s8_marker_a" ) != std::string::npos,
		       "the in-flight call completed normally on the OLD scene" );
		Check( waitedMs >= 100.0, "DetachScene waited for the in-flight call" );
		Check( waitedMs < 5000.0, "and the wait was bounded" );
		Check( callDoneNs.load() == 0 || detachDoneNs + 50000000LL >= callDoneNs.load() - 50000000LL,
		       "DetachScene returned no earlier than the call's dispatch finished" );
		Check( ep.SessionCount() == 0, "DetachScene dropped every session" );
		Check( A.controller->ForTest_GetAgentCancelRequestCount() > cancels0,
		       "with a harness call in flight, the swap cancels the agent render (bounding the wait)" );
		ep.ForTest_SetDispatchHook( std::function<void()>() );
	}
	init = Post( ep.Port(), ep.Token(), "", kInit );
	rd = Post( ep.Port(), ep.Token(), init.sessionId, Call( 6, "read_document" ) );
	Check( rd.body.find( "no scene is open in RISE" ) != std::string::npos, "after DetachScene: no-scene answers again" );

	const unsigned short port = ep.Port();
	ep.Stop();
	Check( access( recPath.c_str(), F_OK ) != 0, "Stop removes the record" );
	Check( Post( port, "x", "", kInit ).status == 0, "Stop closes the port" );
	Check( ep.Start( HarnessAccess::Review, opt, err ) && ep.Port() == port, "a restart this launch reuses the port (sticky)" );
	ep.Stop();
	A.Close();
	B.Close();
}

//////////////////////////////////////////////////////////////////////
// 2b. RISE-HMAC on the server
//////////////////////////////////////////////////////////////////////

static std::string RawRequest( unsigned short port, const std::string& req )
{
	const int s = socket( AF_INET, SOCK_STREAM, 0 );
	if( s < 0 ) return std::string();
	struct timeval tv; tv.tv_sec = 10; tv.tv_usec = 0;
	setsockopt( s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof( tv ) );
	struct sockaddr_in a; std::memset( &a, 0, sizeof( a ) );
	a.sin_family = AF_INET; a.sin_port = htons( port );
	inet_pton( AF_INET, "127.0.0.1", &a.sin_addr );
	if( connect( s, (struct sockaddr*)&a, sizeof( a ) ) != 0 ) { close( s ); return std::string(); }
	send( s, req.data(), req.size(), 0 );
	std::string raw; char buf[4096]; ssize_t n;
	while( ( n = recv( s, buf, sizeof( buf ), 0 ) ) > 0 ) raw.append( buf, (size_t)n );
	close( s );
	return raw;
}

static void TestHmacScheme()
{
	std::printf( "=== 2b. RISE-HMAC ===\n" );
	// RFC 4231 test case 2.
	Check( AgentLoopbackHttpServer::HmacSha256Hex( "Jefe", "what do ya want for nothing?" ) ==
	       "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
	       "HMAC-SHA256 matches RFC 4231 test case 2" );
	// RFC 4231 test case 6 (a key longer than the block is hashed first).
	Check( AgentLoopbackHttpServer::HmacSha256Hex( std::string( 131, '\xaa' ),
	           "Test Using Larger Than Block-Size Key - Hash Key First" ) ==
	       "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54",
	       "HMAC-SHA256 matches RFC 4231 test case 6 (long key)" );

	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "s8_hmac" );
	std::string err;
	Check( ep.Start( HarnessAccess::Review, opt, err ), "endpoint for the HMAC checks" );
	const std::string nonce = AgentLoopbackHttpServer::RandomHex( 16 );
	auto req = [&]( const std::string& auth ) {
		const std::string body = kInit;
		return "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: " + auth +
		       "\r\nContent-Length: " + std::to_string( body.size() ) + "\r\n\r\n" + body;
	};
	const std::string good = RawRequest( ep.Port(),
		req( "RISE-HMAC nonce=" + nonce + ", mac=" + AgentLoopbackHttpServer::ClientMac( ep.Token(), nonce ) ) );
	const size_t he = good.find( "\r\n\r\n" );
	const size_t k = good.find( "X-RISE-Proof: " );
	const std::string proof = k == std::string::npos ? std::string() : good.substr( k + 14, 64 );
	Check( good.compare( 0, 12, "HTTP/1.1 200" ) == 0 && good.find( "Bearer" ) == std::string::npos,
	       "a RISE-HMAC request is accepted (the token itself never sent)" );
	std::string goodSid;
	{
		const size_t s1 = good.find( "Mcp-Session-Id: " );
		if( s1 != std::string::npos && s1 < he ) goodSid = good.substr( s1 + 16, good.find( "\r\n", s1 ) - s1 - 16 );
	}
	Check( he != std::string::npos && !goodSid.empty() &&
	       AgentLoopbackHttpServer::VerifyServerProof( ep.Token(), nonce, 200, goodSid, good.substr( he + 4 ), proof ),
	       "its response carries a valid X-RISE-Proof over the nonce, status, session id and body" );
	Check( !AgentLoopbackHttpServer::VerifyServerProof( ep.Token(), nonce, 404, goodSid, good.substr( he + 4 ), proof ) &&
	       !AgentLoopbackHttpServer::VerifyServerProof( ep.Token(), nonce, 200, "other", good.substr( he + 4 ), proof ),
	       "the proof does not verify for another status or another session id" );
	const std::string bad = RawRequest( ep.Port(),
		req( "RISE-HMAC nonce=" + nonce + ", mac=" + AgentLoopbackHttpServer::ClientMac( "wrong", nonce ) ) );
	Check( bad.compare( 0, 12, "HTTP/1.1 401" ) == 0 && bad.find( "X-RISE-Proof" ) == std::string::npos,
	       "a wrong RISE-HMAC mac is 401 with no proof" );
	const std::string bearer = RawRequest( ep.Port(), req( "Bearer " + ep.Token() ) );
	Check( bearer.compare( 0, 12, "HTTP/1.1 200" ) == 0 && bearer.find( "X-RISE-Proof" ) == std::string::npos,
	       "Bearer clients still work (no proof requested, none sent)" );
	ep.Stop();
}

//////////////////////////////////////////////////////////////////////
// 3. Proxy
//////////////////////////////////////////////////////////////////////

//! A fake upstream for the proxy.  It answers initialize (with session id
//! "fake-session") and notifications, and -- per mode -- tool calls:
//!   Lost     read the call, then vanish without answering;
//!   Busy     503 for the first `busyFirst` calls, then a 200 result;
//!   Forged   a 200 result WITHOUT a proof (a squatter that got lucky).
//! `prove` false: nothing it sends carries X-RISE-Proof (a port squatter).
struct FakeUpstream
{
	enum class ToolMode { Lost, Busy, Forged };
	int fd = -1;
	unsigned short port = 0;
	std::string token = "fake";
	bool prove = true;
	ToolMode toolMode = ToolMode::Lost;
	std::atomic<int> busyFirst{ 0 };
	std::atomic<bool> stop{ false };
	std::atomic<int> toolCalls{ 0 };
	std::atomic<int> requests{ 0 };
	std::atomic<bool> sawToken{ false };   //!< the token ever appeared on the wire
	std::thread th;

	bool Start()
	{
		fd = socket( AF_INET, SOCK_STREAM, 0 );
		int one = 1; setsockopt( fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof( one ) );
		struct sockaddr_in a; std::memset( &a, 0, sizeof( a ) );
		a.sin_family = AF_INET; a.sin_port = 0; inet_pton( AF_INET, "127.0.0.1", &a.sin_addr );
		if( bind( fd, (struct sockaddr*)&a, sizeof( a ) ) != 0 || listen( fd, 8 ) != 0 ) return false;
		socklen_t len = sizeof( a ); getsockname( fd, (struct sockaddr*)&a, &len );
		port = ntohs( a.sin_port );
		th = std::thread( [this]() { Loop(); } );
		return true;
	}
	//! "status": sign as 503, send as 200.  "session": sign the real session
	//! id, send another.  Either is a response altered after signing.
	std::string tamper;
	void Respond( int c, const char* status, const std::string& extra, const std::string& body, const std::string& nonce )
	{
		int code = std::atoi( status );
		std::string sid;
		{
			const size_t k = extra.find( "Mcp-Session-Id: " );
			if( k != std::string::npos ) sid = extra.substr( k + 16, extra.find( "\r\n", k ) - k - 16 );
		}
		const int signedCode = ( tamper == "status" && code == 200 ) ? 503 : code;
		std::string sent = extra;
		if( tamper == "session" && !sid.empty() ) sent = "Mcp-Session-Id: someone-elses-session\r\n";
		std::string resp = std::string( "HTTP/1.1 " ) + status + "\r\n" + sent;
		if( prove && !nonce.empty() )
			resp += std::string( AgentLoopbackHttpServer::kProofHeader ) + ": " +
			        AgentLoopbackHttpServer::ServerProof( token, nonce, signedCode, sid, body ) + "\r\n";
		resp += "Content-Length: " + std::to_string( body.size() ) + "\r\nConnection: close\r\n\r\n" + body;
		send( c, resp.data(), resp.size(), 0 );
	}
	void Loop()
	{
		while( !stop.load() ) {
			const int c = accept( fd, nullptr, nullptr );
			if( c < 0 ) break;
			std::string raw; char buf[4096];
			for( ;; ) {
				const size_t he = raw.find( "\r\n\r\n" );
				if( he != std::string::npos ) {
					const size_t cl = raw.find( "Content-Length: " );
					const size_t need = he + 4 + ( cl == std::string::npos ? 0 : (size_t)std::atoi( raw.c_str() + cl + 16 ) );
					if( raw.size() >= need ) break;
				}
				const ssize_t n = recv( c, buf, sizeof( buf ), 0 );
				if( n <= 0 ) break;
				raw.append( buf, (size_t)n );
			}
			++requests;
			if( raw.find( token ) != std::string::npos ) sawToken.store( true );
			std::string nonce;
			{
				const size_t k = raw.find( "nonce=" );
				if( k != std::string::npos ) nonce = raw.substr( k + 6, raw.find( ',', k ) - k - 6 );
			}
			if( raw.compare( 0, 7, "DELETE " ) == 0 ) {
				Respond( c, "200 OK", "", "", nonce );
			} else if( raw.find( "\"initialize\"" ) != std::string::npos ) {
				const std::string body = "{\"jsonrpc\":\"2.0\",\"id\":\"rise-mcp-proxy-initialize\",\"result\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"rise\",\"version\":\"0\"}}}";
				Respond( c, "200 OK", "Mcp-Session-Id: fake-session\r\n", body, nonce );
			} else if( raw.find( "\"tools/call\"" ) != std::string::npos ) {
				const int k = ++toolCalls;
				const size_t ip = raw.find( "\"id\":" );
				const std::string idv = ip == std::string::npos ? "0" : raw.substr( ip + 5, raw.find_first_of( ",}", ip + 5 ) - ip - 5 );
				const std::string ok = "{\"jsonrpc\":\"2.0\",\"id\":" + idv +
					",\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"fake-result\"}],\"isError\":false}}";
				if( toolMode == ToolMode::Busy && k <= busyFirst ) Respond( c, "503 Service Unavailable", "", "busy", nonce );
				else if( toolMode == ToolMode::Busy ) Respond( c, "200 OK", "", ok, nonce );
				else if( toolMode == ToolMode::Forged ) {
					const std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string( ok.size() ) +
						"\r\nConnection: close\r\n\r\n" + ok;
					send( c, resp.data(), resp.size(), 0 );
				}
				// Lost: read it, then vanish without answering.
			} else {
				Respond( c, "202 Accepted", "", "", nonce );
			}
			close( c );
		}
	}
	void Stop()
	{
		stop.store( true );
		shutdown( fd, SHUT_RDWR );
		close( fd );
		if( th.joinable() ) th.join();
	}
};

static bool WriteRecordFor( const std::string& dir, std::uint64_t pid, unsigned short port, const std::string& token,
                            const std::string& scene, std::uint64_t generation = 0 )
{
	AgentDiscoveryRecord d;
	d.pid = pid;
	d.startStamp = RISE::Simulation::ProcessStartStamp( pid );
	d.port = port; d.token = token; d.mode = "review"; d.scene = scene; d.generation = generation;
	std::string err;
	return WriteDiscoveryRecord( dir, d, err );
}

static std::string InitWithId( int id )
{
	return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string( id ) + ",\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\","
	       "\"capabilities\":{},\"clientInfo\":{\"name\":\"s8test\"}}}";
}

//! Doc 92 S8 review round: reset-pending, identity, selection, HMAC, busy.
//! `otherPid` is a live child process standing in for a second RISE window.
static void TestProxyReview( const std::string& scenePathA, const std::string& scenePathB, std::uint64_t otherPid )
{
	std::printf( "=== 3b. proxy review fixes ===\n" );
	const std::uint64_t me = RISE::Simulation::CurrentProcessId();
	LiveScene A, B;
	Check( A.Open( scenePathA ) && B.Open( scenePathB ), "two live scenes" );
	AgentHarnessEndpoint ep1, ep2;
	AgentHarnessEndpoint::StartOptions o1, o2;
	o1.recordDir = MakeDir( "s8r_ep1" );
	o2.recordDir = MakeDir( "s8r_ep2" );
	std::string err;
	ep1.AttachScene( A.Snapshot() );
	ep2.AttachScene( B.Snapshot() );
	Check( ep1.Start( HarnessAccess::Review, o1, err ) && ep2.Start( HarnessAccess::Review, o2, err ),
	       "two endpoints (two 'windows')" );
	std::vector<std::string> out;

	// --- P2-2: waiting initialize is posture-neutral.
	{
		McpSubcommandOptions wo;
		wo.recordDir = MakeDir( "s8r_empty" );
		AgentMcpStdioProxy w( wo );
		out = w.HandleLine( kInit );
		Check( out.size() == 1 && out[0].find( "FULL CONTROL" ) == std::string::npos &&
		       out[0].find( "Posture: not yet known" ) != std::string::npos,
		       "waiting initialize carries posture-neutral instructions, not FULL CONTROL" );
	}

	// --- P1: A->B absorbed by a non-read_document read, then a mutate.
	{
		const std::string dir = o1.recordDir;   // ep1's own record
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		p.HandleLine( kInit );
		out = p.HandleLine( Call( 2, "read_document" ) );
		Check( p.IsAttached() && !p.ResetPending() && IsToolOk( out.back() ), "attached to window 1 on scene A" );
		const std::size_t beforeB = B.Proposals();
		ep1.AttachScene( B.Snapshot() );
		out = p.HandleLine( Call( 3, "list_proposals" ) );
		Check( !out.empty() && IsToolOk( out.back() ) && p.ResetPending(),
		       "a scene switch absorbed by list_proposals leaves the reset pending" );
		out = p.HandleLine( Call( 4, "insert_chunk", InsertArgs( "p1_after_list" ) ) );
		Check( out.size() == 1 && IsToolError( out[0] ) &&
		       out[0].find( "the RISE session was reset (scene s8_scene_b" ) != std::string::npos,
		       "P1: the next mutating call returns the reset error naming scene B" );
		Check( B.Proposals() == beforeB, "P1: and nothing was staged on scene B" );
		out = p.HandleLine( Call( 5, "scene_inventory" ) );
		out = p.HandleLine( Call( 6, "insert_chunk", InsertArgs( "p1_after_inventory" ) ) );
		Check( out.size() == 1 && IsToolError( out[0] ) && B.Proposals() == beforeB,
		       "another read that is not read_document does not clear it" );
		out = p.HandleLine( Call( 7, "read_document" ) );
		Check( !p.ResetPending(), "a successful read_document clears it" );
		out = p.HandleLine( Call( 8, "insert_chunk", InsertArgs( "p1_after_read" ) ) );
		Check( out.size() == 1 && IsToolOk( out[0] ) && B.Proposals() == beforeB + 1, "then the edit is staged on B" );

		// 404 path: the record is unchanged but the session was evicted.
		for( int i = 0; i < 4; ++i ) Post( ep1.Port(), ep1.Token(), "", kInit );
		const std::size_t before = B.Proposals();
		out = p.HandleLine( Call( 9, "insert_chunk", InsertArgs( "p1_evicted" ) ) );
		Check( out.size() == 1 && IsToolError( out[0] ) && out[0].find( "was reset" ) != std::string::npos &&
		       B.Proposals() == before,
		       "an evicted session (same record, upstream 404) gives the reset error and is not replayed" );
		p.Close();
		ep1.AttachScene( A.Snapshot() );
	}

	// --- P1: re-attach to a DIFFERENT process is a reset too; the previous pid
	// is preferred while it lives.
	{
		const std::string dir = MakeDir( "s8r_two" );
		Check( WriteRecordFor( dir, me, ep1.Port(), ep1.Token(), scenePathA ), "record for window 1 (this pid)" );
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		p.HandleLine( kInit );
		out = p.HandleLine( Call( 2, "read_document" ) );
		Check( p.Target().pid == me && IsToolOk( out.back() ), "attached to window 1" );
		// Window 2 (newer process) appears; window 1 switches generation.
		Check( WriteRecordFor( dir, otherPid, ep2.Port(), ep2.Token(), scenePathB ), "record for window 2 (child pid)" );
		Check( WriteRecordFor( dir, me, ep1.Port(), ep1.Token(), scenePathA, 5 ), "window 1's record changes generation" );
		out = p.HandleLine( Call( 3, "list_proposals" ) );
		Check( p.Target().pid == me && p.ResetPending(),
		       "re-attach prefers the previous pid while it lives (and the generation change is a reset)" );
		p.HandleLine( Call( 4, "read_document" ) );
		// Window 1 goes away: the next read lands on window 2.
		RemoveDiscoveryRecord( dir, me );
		out = p.HandleLine( Call( 5, "list_proposals" ) );
		Check( p.Target().pid == otherPid && p.ResetPending(), "window 1 gone: re-attached to window 2, reset pending" );
		const std::size_t beforeB = B.Proposals();
		out = p.HandleLine( Call( 6, "insert_chunk", InsertArgs( "other_process" ) ) );
		Check( out.size() == 1 && IsToolError( out[0] ) && out[0].find( "s8_scene_b" ) != std::string::npos &&
		       B.Proposals() == beforeB,
		       "a mutate after re-attaching to another process returns the reset error, nothing staged" );
		p.Close();
	}

	// --- P2-4: --pid / --match select among several live records.
	{
		const std::string dir = MakeDir( "s8r_select" );
		Check( WriteRecordFor( dir, me, ep1.Port(), ep1.Token(), "/w/alpha_s8_scene_a.RISEscene" ) &&
		       WriteRecordFor( dir, otherPid, ep2.Port(), ep2.Token(), "/w/beta_s8_scene_b.RISEscene" ),
		       "two live records" );
		auto readVia = [&]( McpSubcommandOptions po, std::uint64_t& pid, std::string& notes ) -> std::string {
			po.recordDir = dir;
			AgentMcpStdioProxy p( po );
			p.HandleLine( kInit );
			const std::vector<std::string> r = p.HandleLine( Call( 2, "read_document" ) );
			pid = p.IsAttached() ? p.Target().pid : 0;
			notes = p.TakeNotes();
			p.Close();
			return r.empty() ? std::string() : r.back();
		};
		std::uint64_t pid = 0; std::string notes;
		McpSubcommandOptions byPid; byPid.pid = otherPid;
		std::string r = readVia( byPid, pid, notes );
		Check( pid == otherPid && r.find( "s8_marker_b" ) != std::string::npos, "--pid selects window 2 (scene B)" );
		McpSubcommandOptions byMatch; byMatch.match = "alpha";
		r = readVia( byMatch, pid, notes );
		Check( pid == me && r.find( "s8_marker_a" ) != std::string::npos, "--match alpha selects window 1 (scene A)" );
		McpSubcommandOptions none;
		r = readVia( none, pid, notes );
		Check( pid == otherPid && notes.find( "2 RISE windows" ) != std::string::npos,
		       "no selector: the newest process wins, with a note" );
		McpSubcommandOptions nobody; nobody.pid = 1;
		r = readVia( nobody, pid, notes );
		Check( pid == 0 && r.find( "Open RISE" ) != std::string::npos, "--pid naming no live record waits" );
	}

	// --- P3: DELETE on repeated initialize and on Close (stdin EOF).
	{
		McpSubcommandOptions po;
		po.recordDir = o2.recordDir;
		AgentMcpStdioProxy p( po );
		ep2.AttachScene( B.Snapshot() );   // empty the session table
		p.HandleLine( kInit );
		p.HandleLine( Call( 2, "read_document" ) );
		Check( ep2.SessionCount() == 1, "one upstream session" );
		p.HandleLine( InitWithId( 3 ) );
		Check( ep2.SessionCount() == 1, "a repeated initialize DELETEs the old upstream session" );
		p.Close();
		Check( ep2.SessionCount() == 0, "Close (stdin EOF) DELETEs the upstream session" );
	}

	// --- P2-1: target validation and endpoint authentication.
	{
		// (a) A squatter on the record's port: no proof -> never used, never sees the token.
		FakeUpstream squat;
		squat.prove = false;
		squat.token = ep1.Token();
		Check( squat.Start(), "squatter listening" );
		const std::string dir = MakeDir( "s8r_squat" );
		Check( WriteRecordFor( dir, me, squat.port, ep1.Token(), scenePathA ), "record naming the squatted port" );
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		out = p.HandleLine( kInit );
		Check( !p.IsAttached() && out.size() == 1 && out[0].find( "Posture: not yet known" ) != std::string::npos,
		       "HMAC: a server without a valid X-RISE-Proof is not attached to" );
		out = p.HandleLine( Call( 2, "read_document" ) );
		Check( out.size() == 1 && IsToolError( out[0] ) && out[0].find( "fake-result" ) == std::string::npos,
		       "and nothing it says reaches the harness" );
		Check( squat.requests.load() > 0 && !squat.sawToken.load(), "the token never went on the wire" );
		Check( p.TakeNotes().find( "did not prove" ) != std::string::npos, "the note says why" );
		p.Close();
		squat.Stop();
	}
	{
		// (b) Proves initialize, then forges a tool result without a proof.
		FakeUpstream forger;
		forger.toolMode = FakeUpstream::ToolMode::Forged;
		Check( forger.Start(), "forger listening" );
		const std::string dir = MakeDir( "s8r_forge" );
		Check( WriteRecordFor( dir, me, forger.port, forger.token, "/x/forge.RISEscene" ), "forger record" );
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		p.HandleLine( kInit );
		out = p.HandleLine( Call( 2, "read_document" ) );
		Check( out.size() == 1 && out[0].find( "fake-result" ) == std::string::npos &&
		       out[0].find( "did not prove it is RISE" ) != std::string::npos,
		       "HMAC: a tool result without a valid proof is rejected, not relayed" );
		p.Close();
		forger.Stop();
	}
	{
		// (c) The record's port changes under an attached proxy: the old port is
		// never used again; the new one must prove itself.
		FakeUpstream squat;
		squat.prove = false;
		Check( squat.Start(), "second squatter listening" );
		const std::string dir = MakeDir( "s8r_port" );
		Check( WriteRecordFor( dir, me, ep1.Port(), ep1.Token(), scenePathA ), "record for window 1" );
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		p.HandleLine( kInit );
		out = p.HandleLine( Call( 2, "read_document" ) );
		Check( p.IsAttached() && IsToolOk( out.back() ), "attached to window 1" );
		Check( WriteRecordFor( dir, me, squat.port, ep1.Token(), scenePathA ), "the record now names another port" );
		const std::size_t beforeA = A.Proposals();
		out = p.HandleLine( Call( 3, "insert_chunk", InsertArgs( "port_moved" ) ) );
		Check( out.size() == 1 && IsToolError( out[0] ) && A.Proposals() == beforeA,
		       "a port mismatch with the record: the cached port is not used, nothing staged" );
		Check( !p.IsAttached() && !squat.sawToken.load(), "and the unproven new port is not attached to" );
		p.Close();
		squat.Stop();
	}

	// --- Hardening: a response altered after signing is rejected.
	for( const char* how : { "status", "session" } ) {
		FakeUpstream alt;
		alt.tamper = how;
		alt.toolMode = FakeUpstream::ToolMode::Busy;   // tool calls answer 200 (busyFirst 0)
		Check( alt.Start(), std::string( "tampering fake listening (" ) + how + ")" );
		const std::string dir = MakeDir( std::string( "s8r_tamper_" ) + how );
		Check( WriteRecordFor( dir, me, alt.port, alt.token, "/x/tamper.RISEscene" ), "tampering fake record" );
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		out = p.HandleLine( kInit );
		const bool attached = p.IsAttached();
		std::vector<std::string> call = p.HandleLine( Call( 2, "read_document" ) );
		Check( !attached && call.size() == 1 && call[0].find( "fake-result" ) == std::string::npos,
		       std::string( "a response whose " ) + how + " was altered after signing is rejected" );
		p.Close();
		alt.Stop();
	}

	// --- P3: a 503 is retried with a short backoff.
	{
		FakeUpstream busy;
		busy.toolMode = FakeUpstream::ToolMode::Busy;
		busy.busyFirst = 2;
		Check( busy.Start(), "busy fake listening" );
		const std::string dir = MakeDir( "s8r_busy" );
		Check( WriteRecordFor( dir, me, busy.port, busy.token, "/x/busy.RISEscene" ), "busy record" );
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		p.SetBusyBackoffMs( 10 );
		p.HandleLine( kInit );
		out = p.HandleLine( Call( 2, "read_document" ) );
		Check( out.size() == 1 && out[0].find( "fake-result" ) != std::string::npos && busy.toolCalls.load() == 3,
		       "two 503s are retried and the third answer is relayed" );
		busy.busyFirst = 100;
		out = p.HandleLine( Call( 3, "read_document" ) );
		Check( out.size() == 1 && out[0].find( "switching scenes" ) != std::string::npos,
		       "a 503 that persists ends in 'switching scenes; retry' (not 'no window')" );
		p.Close();
		busy.Stop();
	}

	// --- P3: Off / a scene swap with NO harness call in flight cancels nothing.
	{
		const unsigned int c0 = A.controller->ForTest_GetAgentCancelRequestCount();
		ep1.DetachScene();
		ep1.AttachScene( A.Snapshot() );
		ep1.Stop();
		Check( A.controller->ForTest_GetAgentCancelRequestCount() == c0,
		       "with no harness call in flight, a swap or Off does not cancel the (shared) agent render" );
	}

	ep2.Stop();
	A.Close();
	B.Close();
}

static void TestProxy( const std::string& scenePathA, const std::string& scenePathB )
{
	std::printf( "=== 3. proxy ===\n" );
	const std::string dir = MakeDir( "s8_proxy" );
	McpSubcommandOptions popt;
	popt.recordDir = dir;

	// A stale record must be ignored (and swept).
	{
		AgentDiscoveryRecord d;
		d.pid = DeadPid(); d.startStamp = 12345; d.port = 1; d.token = "t";
		std::string err;
		WriteDiscoveryRecord( dir, d, err );
	}

	AgentMcpStdioProxy proxy( popt );
	proxy.SetCallTimeoutMs( 20000 );

	// --- waiting mode
	std::vector<std::string> out = proxy.HandleLine( kInit );
	Check( out.size() == 1 && out[0].find( "\"listChanged\":true" ) != std::string::npos &&
	       out[0].find( "\"serverInfo\"" ) != std::string::npos,
	       "waiting: initialize answers locally and advertises tools.listChanged" );
	Check( !proxy.IsAttached(), "waiting: not attached (the dead pid's record was ignored)" );
	Check( ListDir( dir ).empty(), "waiting: the stale record was deleted" );
	out = proxy.HandleLine( "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}" );
	Check( out.empty(), "a client notification produces no output" );
	out = proxy.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
	{
		JsonValue v; std::string e;
		// The waiting adapter is GuiFull/Commit (widest attachable set); compare
		// against that class's own list rather than a literal count.
		AgentMcpAdapter ref( std::unique_ptr<AgentSession>(), AgentAutonomy::Commit, McpSessionClass::GuiFull );
		AgentMcpAdapter headless( std::unique_ptr<AgentSession>(), AgentAutonomy::Commit, McpSessionClass::Headless );
		JsonValue rv, hv; std::string re;
		const char* const list = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}";
		const bool refOk = JsonParse( ref.HandleLine( list ), rv, re ) && JsonParse( headless.HandleLine( list ), hv, re );
		// Doc 94 Q3: GuiFull now lists more tools than Headless (undo, redo), so the two are told apart by
		// size and by a GuiFull-only name rather than by which is smaller.
		Check( refOk && out.size() == 1 && JsonParse( out[0], v, e ) &&
		       v.get( "result" ).get( "tools" ).size() == rv.get( "result" ).get( "tools" ).size() &&
		       v.get( "result" ).get( "tools" ).size() != hv.get( "result" ).get( "tools" ).size() &&
		       out[0].find( "\"name\":\"undo\"" ) != std::string::npos &&
		       out[0].find( "\"open_scene\"" ) != std::string::npos &&
		       JsonSerialize( hv ).find( "\"open_scene\"" ) == std::string::npos,
		       "waiting: tools/list comes from the null-session GuiFull adapter (the S3 external set)" );
	}
	out = proxy.HandleLine( Call( 3, "read_document" ) );
	Check( out.size() == 1 && IsToolError( out[0] ) &&
	       out[0].find( "Open RISE, then Settings" ) != std::string::npos,
	       "waiting: a tool call with no window returns 'Open RISE, then Settings -> Harness access.'" );

	// --- a window appears: waiting -> attach
	LiveScene A, B;
	Check( A.Open( scenePathA ) && B.Open( scenePathB ), "two live scenes" );
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = dir;
	std::string err;
	ep.AttachScene( A.Snapshot() );
	Check( ep.Start( HarnessAccess::Review, opt, err ), "endpoint started in Review on scene A" );

	out = proxy.HandleLine( Call( 4, "read_document" ) );
	Check( proxy.IsAttached(), "waiting -> attach on the next request" );
	Check( out.size() == 2 && out[0].find( "notifications/tools/list_changed" ) != std::string::npos,
	       "attaching to a Review window changes the tool set: list_changed precedes the response" );
	Check( !out.empty() && IsToolOk( out.back() ) && out.back().find( "s8_marker_a" ) != std::string::npos,
	       "the call is forwarded and reads scene A" );
	const std::string sid1 = proxy.SessionId();
	Check( !sid1.empty() && ep.SessionCount() == 1, "one upstream session, its id held by the proxy" );

	// Session-id carriage: a second call reuses the session (a missing id is 400).
	out = proxy.HandleLine( Call( 5, "read_document" ) );
	Check( out.size() == 1 && IsToolOk( out[0] ) && ep.SessionCount() == 1 && proxy.SessionId() == sid1,
	       "a second call carries Mcp-Session-Id (same session, no new one)" );
	out = proxy.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/list\"}" );
	Check( out.size() == 1 && out[0].find( "\"tools\"" ) != std::string::npos, "tools/list is forwarded" );

	// --- scene switch: a read-safe call is replayed (initialize only, then retried once).
	ep.AttachScene( B.Snapshot() );
	out = proxy.HandleLine( Call( 7, "read_document" ) );
	Check( out.size() == 1 && IsToolOk( out[0] ) && out[0].find( "s8_marker_b" ) != std::string::npos,
	       "after a scene switch a read-safe call is retried once and reads scene B" );
	Check( proxy.SessionId() != sid1 && !proxy.SessionId().empty(), "a new upstream session replaced the old one" );

	// --- scene switch: a mutating call is NOT replayed.
	const std::size_t beforeA = A.Proposals();
	ep.AttachScene( A.Snapshot() );
	out = proxy.HandleLine( Call( 8, "insert_chunk", InsertArgs( "s8_after_switch" ) ) );
	Check( out.size() == 1 && IsToolError( out[0] ) &&
	       out[0].find( "the RISE session was reset (scene " ) != std::string::npos &&
	       out[0].find( "s8_scene_a" ) != std::string::npos &&
	       out[0].find( "call read_document before editing" ) != std::string::npos,
	       "after a switch a mutating call returns the reset error naming the new scene" );
	Check( A.Proposals() == beforeA, "and it was NOT applied (no proposal staged on scene A)" );
	out = proxy.HandleLine( Call( 9, "read_document" ) );
	Check( out.size() == 1 && IsToolOk( out[0] ), "read_document after the reset" );
	out = proxy.HandleLine( Call( 10, "insert_chunk", InsertArgs( "s8_after_read" ) ) );
	Check( out.size() == 1 && IsToolOk( out[0] ) && A.Proposals() == beforeA + 1,
	       "then the edit goes through (staged as a Review proposal)" );
	// The same scene re-pushed (a reload): the record is unchanged, so only the
	// upstream 404 reveals the reset -- the mutating call is still not replayed.
	{
		const std::size_t before = A.Proposals();
		ep.AttachScene( A.Snapshot() );
		out = proxy.HandleLine( Call( 12, "insert_chunk", InsertArgs( "s8_after_reload" ) ) );
		Check( out.size() == 1 && IsToolError( out[0] ) &&
		       out[0].find( "the RISE session was reset (scene s8_scene_a" ) != std::string::npos,
		       "a reload (same record, session gone: 404) also returns the reset error for a mutating call" );
		Check( A.Proposals() == before, "and the call was NOT replayed into the new session" );
	}
	{
		const std::vector<SceneEditController::AgentProposal> ps = A.controller->ListProposals();
		Check( !ps.empty() && std::string( ps.back().sessionLabel.c_str() ).find( "harness:s8test#" ) == 0,
		       "the proposal carries the harness:<client>#k label" );
	}

	// --- the window goes away: back to waiting.
	ep.Stop();
	out = proxy.HandleLine( Call( 11, "read_document" ) );
	Check( out.size() == 1 && IsToolError( out[0] ) && out[0].find( "Open RISE" ) != std::string::npos,
	       "after Stop a read call finds no window" );
	A.Close();
	B.Close();

	// --- lost response (fake upstream, separate directory).
	{
		const std::string fdir = MakeDir( "s8_fake" );
		FakeUpstream fake;
		Check( fake.Start(), "fake upstream listening" );
		AgentDiscoveryRecord d;
		d.pid = RISE::Simulation::CurrentProcessId();
		d.startStamp = RISE::Simulation::ProcessStartStamp( d.pid );
		d.port = fake.port; d.token = "fake"; d.mode = "review"; d.scene = "/x/fake.RISEscene";
		Check( WriteDiscoveryRecord( fdir, d, err ), "fake record written" );
		McpSubcommandOptions fo;
		fo.recordDir = fdir;
		AgentMcpStdioProxy p2( fo );
		p2.SetCallTimeoutMs( 5000 );
		out = p2.HandleLine( kInit );
		Check( p2.IsAttached() && p2.SessionId() == "fake-session", "attached to the fake upstream" );
		out = p2.HandleLine( Call( 2, "insert_chunk", InsertArgs( "lost" ) ) );
		Check( out.size() == 1 && IsToolError( out[0] ) && out[0].find( "outcome unknown" ) != std::string::npos &&
		       out[0].find( "read_document" ) != std::string::npos,
		       "a mutating call whose response is lost returns 'outcome unknown; call read_document'" );
		Check( fake.toolCalls.load() == 1, "and it was sent exactly once (never replayed)" );
		out = p2.HandleLine( Call( 3, "read_document" ) );
		Check( out.size() == 1 && out[0].find( "outcome unknown" ) == std::string::npos && fake.toolCalls.load() == 3,
		       "a lost read-safe response is retried once after re-initializing (not reported as outcome unknown)" );
		fake.Stop();
	}
}

//////////////////////////////////////////////////////////////////////
// 4. Headless + arguments
//////////////////////////////////////////////////////////////////////

static void TestHeadless( const std::string& scenePathA )
{
	std::printf( "=== 4. headless + arguments ===\n" );
	{
		AgentMcpHeadlessHost h( scenePathA, false );
		const std::string init = h.HandleLine( kInit );
		Check( init.find( "\"protocolVersion\"" ) != std::string::npos && !h.SceneLoaded(),
		       "initialize answers before the scene loads (lazy)" );
		h.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		Check( !h.SceneLoaded(), "tools/list does not load the scene either" );
		const std::string rd = h.HandleLine( Call( 3, "read_document" ) );
		Check( h.SceneLoaded() && IsToolOk( rd ) && rd.find( "s8_marker_a" ) != std::string::npos,
		       "the first tool call loads the scene" );
		const std::string ins = h.HandleLine( Call( 4, "insert_chunk", InsertArgs( "headless_sph" ) ) );
		Check( IsToolOk( ins ) && ins.find( "applied\\\":true" ) != std::string::npos,
		       "headless defaults to Commit: insert_chunk applies" );
	}
	{
		AgentMcpHeadlessHost h( scenePathA, true );
		h.HandleLine( kInit );
		const std::string ins = h.HandleLine( Call( 2, "insert_chunk", InsertArgs( "ro_sph" ) ) );
		Check( IsToolError( ins ), "--read-only refuses insert_chunk" );
	}
	{
		AgentMcpHeadlessHost h( "/nonexistent/s8.RISEscene", false );
		h.HandleLine( kInit );
		const std::string rd = h.HandleLine( Call( 2, "read_document" ) );
		Check( !h.SceneLoaded() && IsToolError( rd ) && rd.find( "could not load scene" ) != std::string::npos,
		       "a scene that fails to load makes every tool call say why" );
		Check( h.TakeNotes().find( "could not load scene" ) != std::string::npos, "and notes it for stderr" );
	}
	{
		McpSubcommandOptions o; std::string e;
		Check( ParseMcpSubcommandArgs( {}, o, e ) && o.scenePath.empty(), "`rise mcp` parses as proxy mode" );
		Check( ParseMcpSubcommandArgs( { "--scene", "a.RISEscene", "--read-only" }, o, e ) &&
		       o.scenePath == "a.RISEscene" && o.readOnly, "`--scene <file> --read-only` parses" );
		Check( ParseMcpSubcommandArgs( { "--pid=12", "--match", "foo" }, o, e ) && o.pid == 12 && o.match == "foo",
		       "`--pid=N --match S` parses" );
		Check( !ParseMcpSubcommandArgs( { "--read-only" }, o, e ), "--read-only without --scene is refused" );
		Check( !ParseMcpSubcommandArgs( { "--scene", "a", "--pid", "3" }, o, e ), "--scene with --pid is refused" );
		Check( !ParseMcpSubcommandArgs( { "--bogus" }, o, e ), "an unknown argument is refused" );
		Check( !ParseMcpSubcommandArgs( { "--pid", "x" }, o, e ), "a non-numeric --pid is refused" );
	}
}

//////////////////////////////////////////////////////////////////////
// 7. Doc 92 S7 round 3 (P2-b): the endpoint roots output-path
//    containment at the scene path the host DECLARES.  The GUI's untitled
//    starter is loaded from the app bundle, so its Job load identity names
//    the bundle; the host declares "" for it.  Save-As re-attaches with the
//    new path (RenderViewModel.reattachHarnessScene).
//////////////////////////////////////////////////////////////////////

static std::string FileOutputArgs( const std::string& pattern )
{
	return "{\"chunkText\":\"file_rasterizeroutput\\n{\\n\\tpattern " + pattern + "\\n\\ttype PNG\\n}\\n\"}";
}

static void TestS7DeclaredScenePath( const std::string& starterPath )
{
	std::printf( "=== 7. S7 declared scene path (untitled starter, Save-As re-attach) ===\n" );
	const std::string dir = MakeDir( "s7_declared" );
	LiveScene S;
	Check( S.Open( starterPath ), "the 'bundle' starter opens (job + controller)" );
	char rp[PATH_MAX];
	const std::string starterDir = ::realpath( std::filesystem::path( starterPath ).parent_path().c_str(), rp )
		? std::string( rp ) : std::filesystem::path( starterPath ).parent_path().string();

	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = dir;
	opt.appVersion = "test";
	std::string err;
	Check( ep.Start( HarnessAccess::Review, opt, err ), "Start(Review): " + err );

	// Untitled: the host declares "".
	AgentHarnessEndpoint::SceneSnapshot untitled = S.Snapshot();
	untitled.scenePath.clear();
	ep.AttachScene( untitled );
	HttpResp init = Post( ep.Port(), ep.Token(), "", kInit );
	HttpResp r1 = Post( ep.Port(), ep.Token(), init.sessionId,
		Call( 2, "insert_chunk", FileOutputArgs( starterDir + "/rendered/in_bundle" ) ) );
	Check( r1.body.find( "is not an output location" ) != std::string::npos,
	       "untitled: an in-'bundle' rendered/ pattern is refused at staging (" + r1.body.substr( 0, 160 ) + ")" );
	HttpResp r2 = Post( ep.Port(), ep.Token(), init.sessionId,
		Call( 3, "insert_chunk", "{\"chunkText\":\"simulation_cache\\n{\\n\\tname s7u\\n\\tcache caches/s7u\\n}\\n\"}" ) );
	Check( r2.body.find( "is not an output location" ) != std::string::npos,
	       "untitled: a relative cache is refused at staging" );
	Check( S.Proposals() == 0, "untitled: nothing was staged" );

	// Save-As: the host re-attaches with the new path; the new root applies.
	const std::string newDir = MakeDir( "s7_saved_as" );
	const std::string newCanon = ::realpath( newDir.c_str(), rp ) ? std::string( rp ) : newDir;
	AgentHarnessEndpoint::SceneSnapshot saved = S.Snapshot();
	saved.scenePath = newDir + "/scene.RISEscene";
	ep.AttachScene( saved );
	init = Post( ep.Port(), ep.Token(), "", kInit );
	HttpResp r3 = Post( ep.Port(), ep.Token(), init.sessionId,
		Call( 4, "insert_chunk", FileOutputArgs( newCanon + "/rendered/after_save_as" ) ) );
	Check( r3.body.find( "staged" ) != std::string::npos && S.Proposals() == 1,
	       "after Save-As: a pattern under the NEW root's rendered/ stages (" + r3.body.substr( 0, 160 ) + ")" );
	HttpResp r4 = Post( ep.Port(), ep.Token(), init.sessionId,
		Call( 5, "insert_chunk", FileOutputArgs( starterDir + "/rendered/in_bundle" ) ) );
	Check( r4.body.find( "is not an output location" ) != std::string::npos && S.Proposals() == 1,
	       "after Save-As: the old ('bundle') location is refused" );
	ep.Stop();
	S.Close();
}

//////////////////////////////////////////////////////////////////////
// 8. Doc 92 S9: Full control
//////////////////////////////////////////////////////////////////////

static const char* const kInitClaude =
	"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\","
	"\"capabilities\":{},\"clientInfo\":{\"name\":\"claude-code\"}}}";

static std::string DocText( Job* job )
{
	return ( job && job->GetCstDocument() ) ? RISE::Cst::SerializeCst( *job->GetCstDocument() ) : std::string();
}

//! The controller's undo label, retried: UndoLabel() only try-locks (it answers "" while a render pass
//! holds the controller mutex).
static std::string UndoLabelOf( SceneEditController* c )
{
	for( int i = 0; i < 400; ++i ) {
		const String l = c->UndoLabel();
		if( l.size() > 1 ) return std::string( l.c_str() );
		std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
	}
	return std::string();
}

//! The same for the redo: non-blocking, so "" may only mean a pass was starting.
static std::string RedoLabelOf( SceneEditController* c )
{
	for( int i = 0; i < 400; ++i ) {
		const String l = c->RedoLabel();
		if( l.size() > 1 ) return std::string( l.c_str() );
		std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
	}
	return std::string();
}

static bool UndoOnce( SceneEditController* c )
{
	for( int i = 0; i < 400; ++i ) {
		if( c->Undo() ) return true;
		std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
	}
	return false;
}

//! Independent of the code under test: is `t` well-formed UTF-8 (no split or stray bytes)?
static bool IsWellFormedUtf8( const std::string& t )
{
	std::size_t i = 0;
	while( i < t.size() ) {
		const unsigned char c = (unsigned char)t[i];
		const std::size_t len = c < 0x80 ? 1 : ( c & 0xE0 ) == 0xC0 ? 2 : ( c & 0xF0 ) == 0xE0 ? 3 : ( c & 0xF8 ) == 0xF0 ? 4 : 0;
		if( len == 0 || i + len > t.size() ) return false;
		for( std::size_t k = 1; k < len; ++k ) if( ( (unsigned char)t[i + k] & 0xC0 ) != 0x80 ) return false;
		i += len;
	}
	return true;
}

static bool HasMethodNotFound( const std::string& body )
{
	return body.find( "\"error\"" ) != std::string::npos && body.find( "-32601" ) != std::string::npos;
}

static std::string S9SceneText()
{
	return SceneText( "s9_marker" ) +
		"\ncloth_simulation\n{\n\tname flag\n\tvertices_u 9\n\tvertices_v 9\n\tframes 3\n\tsubsteps 4\n"
		"\torigin -0.5 1 0.5\n\tcache caches/flag\n\tpin u0v0\n\tpin u1v0\n}\n";
}

static void TestS9FullControl( const std::string& scenePath )
{
	std::printf( "=== 8. S9 full control ===\n" );
	const std::string dir = MakeDir( "s9_full" );
	LiveScene S;
	Check( S.Open( scenePath ), "S9 the scene (with a cloth simulation) opens" );
	if( !S.job ) return;

	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = dir;
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "S9 Start(Full): " + err );
	Check( ep.Access() == HarnessAccess::Full && ep.SessionClass() == McpSessionClass::GuiFull,
	       "S9 the endpoint serves GuiFull" );
	AgentDiscoveryRecord rec; std::string why;
	Check( ReadDiscoveryRecordFile( ep.RecordPath(), rec, why ) == DiscoveryReadResult::Ok && rec.mode == "full",
	       "S9 the record says mode full" );

	HttpResp init = Post( ep.Port(), ep.Token(), "", kInitClaude );
	Check( init.status == 200 && init.body.find( "FULL CONTROL" ) != std::string::npos &&
	       init.body.find( "can undo it" ) != std::string::npos,
	       "S9 initialize carries the FULL CONTROL instructions (undo stated)" );
	const std::string sid = init.sessionId;

	// --- visibility: resolve_proposal and list_proposals are neither listed nor routable.
	{
		HttpResp tl = Post( ep.Port(), ep.Token(), sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		Check( tl.status == 200 && tl.body.find( "\"insert_chunk\"" ) != std::string::npos,
		       "S9 GuiFull tools/list lists the commit verbs" );
		Check( tl.body.find( "\"resolve_proposal\"" ) == std::string::npos &&
		       tl.body.find( "\"list_proposals\"" ) == std::string::npos,
		       "S9 GuiFull tools/list hides resolve_proposal and list_proposals" );
		HttpResp rp = Post( ep.Port(), ep.Token(), sid, Call( 3, "resolve_proposal", "{\"id\":1,\"approve\":true}" ) );
		Check( HasMethodNotFound( rp.body ), "S9 resolve_proposal is unroutable for GuiFull (-32601): " + rp.body.substr( 0, 160 ) );
		HttpResp lp = Post( ep.Port(), ep.Token(), sid, Call( 4, "list_proposals" ) );
		Check( HasMethodNotFound( lp.body ), "S9 list_proposals is unroutable for GuiFull (-32601)" );
		// S7 as built: sim_bake and the (own-bakes-only) sim_cancel are shown.
		for( const char* simBake : { "sim_bake", "sim_cancel" } ) {
			Check( tl.body.find( std::string( "\"" ) + simBake + "\"" ) != std::string::npos,
			       std::string( "S7 GuiFull tools/list shows " ) + simBake );
			HttpResp sb = Post( ep.Port(), ep.Token(), sid, Call( 4, simBake, "{\"jobId\":1}" ) );
			Check( !HasMethodNotFound( sb.body ), std::string( "S7 " ) + simBake + " is routable for GuiFull" );
		}
		// Doc 93 P5: so are the live-simulation verbs (section 13 has what they may do).
		for( const char* simCtl : { "sim_live_start", "sim_live_stop", "sim_seek" } ) {
			Check( tl.body.find( std::string( "\"" ) + simCtl + "\"" ) != std::string::npos,
			       std::string( "P5 GuiFull tools/list shows " ) + simCtl );
			HttpResp sc = Post( ep.Port(), ep.Token(), sid, Call( 4, simCtl, "{}" ) );
			Check( !HasMethodNotFound( sc.body ), std::string( "P5 " ) + simCtl + " is routable for GuiFull" );
		}
	}

	// --- commits: each one lands, is ONE labelled undo step, and is in the activity feed.
	const std::size_t act0 = S.controller->ListAgentActivity( 0 ).size();
	{
		HttpResp r = Post( ep.Port(), ep.Token(), sid, Call( 5, "insert_chunk",
			"{\"chunkText\":\"sphere_geometry\\n{\\n\\tname s9_ball\\n\\tradius 0.3\\n}\\n\"}" ) );
		Check( IsToolOk( r.body ) && DocText( S.job ).find( "s9_ball" ) != std::string::npos && S.Proposals() == 0,
		       "S9 a GuiFull insert COMMITS (nothing staged): " + r.body.substr( 0, 200 ) );
		const std::string ul = UndoLabelOf( S.controller );
		Check( ul == "claude-code: insert_chunk sphere_geometry s9_ball",
		       "S9 the insert's undo label names the client and the verb (" + ul + ")" );
	}
	{
		HttpResp r = Post( ep.Port(), ep.Token(), sid, Call( 6, "propose_patch",
			"{\"target\":\"s9_ball\",\"param\":\"radius\",\"value\":\"0.45\"}" ) );
		Check( IsToolOk( r.body ) && DocText( S.job ).find( "radius 0.45" ) != std::string::npos,
		       "S9 a GuiFull propose_patch commits: " + r.body.substr( 0, 200 ) );
		const std::string ul = UndoLabelOf( S.controller );
		Check( ul == "claude-code: propose_patch s9_ball.radius", "S9 the patch's undo label (" + ul + ")" );
	}
	{
		HttpResp r = Post( ep.Port(), ep.Token(), sid, Call( 7, "sim_param_set",
			"{\"simulation\":\"flag\",\"param\":\"frames\",\"value\":\"5\"}" ) );
		Check( IsToolOk( r.body ) && DocText( S.job ).find( "frames 5" ) != std::string::npos,
		       "S9 a GuiFull sim_param_set commits: " + r.body.substr( 0, 200 ) );
		const std::string ul = UndoLabelOf( S.controller );
		Check( ul == "claude-code: sim_param_set flag.frames",
		       "S9 sim_param_set is attributed to sim_param_set, not the patch it runs (" + ul + ")" );
	}
	{
		const std::vector<SceneEditController::AgentActivityEntry> act = S.controller->ListAgentActivity( 0 );
		Check( act.size() == act0 + 3, "S9 the activity feed recorded exactly the three edits (" +
		       std::to_string( act.size() - act0 ) + ")" );
		if( act.size() >= 3 ) {
			const auto& a = act[ act.size() - 3 ];
			const auto& b = act[ act.size() - 2 ];
			const auto& c = act[ act.size() - 1 ];
			Check( a.label.compare( 0, 20, "harness:claude-code#" ) == 0 && a.verb == "insert_chunk" &&
			       a.summary == "sphere_geometry s9_ball" && a.undoLabel == "claude-code: insert_chunk sphere_geometry s9_ball",
			       "S9 activity entry 1 = the insert (" + a.label + " " + a.verb + " " + a.summary + ")" );
			Check( b.verb == "propose_patch" && b.summary == "s9_ball.radius", "S9 activity entry 2 = the patch" );
			Check( c.verb == "sim_param_set" && c.summary == "flag.frames", "S9 activity entry 3 = sim_param_set" );
			Check( a.seq < b.seq && b.seq < c.seq && a.headRevision < b.headRevision && b.headRevision < c.headRevision,
			       "S9 entries are ordered by seq and head revision" );
			Check( S.controller->ListAgentActivity( b.seq ).size() == 1, "S9 ListAgentActivity(sinceSeq) pages" );
		}
	}
	// One Cmd-Z per edit, newest first.
	{
		Check( UndoOnce( S.controller ) && DocText( S.job ).find( "frames 3" ) != std::string::npos &&
		       DocText( S.job ).find( "radius 0.45" ) != std::string::npos,
		       "S9 one Undo reverts ONLY the sim_param_set" );
		Check( UndoLabelOf( S.controller ) == "claude-code: propose_patch s9_ball.radius", "S9 ... and the next undo label is the patch" );
		Check( UndoOnce( S.controller ) && DocText( S.job ).find( "radius 0.45" ) == std::string::npos &&
		       DocText( S.job ).find( "s9_ball" ) != std::string::npos,
		       "S9 the second Undo reverts ONLY the patch" );
		Check( UndoOnce( S.controller ) && DocText( S.job ).find( "s9_ball" ) == std::string::npos,
		       "S9 the third Undo removes the inserted sphere" );
		const String redo = S.controller->RedoLabel();
		Check( std::string( redo.c_str() ).empty() || std::string( redo.c_str() ) == "claude-code: insert_chunk sphere_geometry s9_ball",
		       "S9 the redo label keeps the attribution (" + std::string( redo.c_str() ) + ")" );
	}

	// --- S9 review (P3): harness-authored label text is sanitized and cut on code points.
	{
		const std::string rlo = "\xE2\x80\xAE";              // U+202E RIGHT-TO-LEFT OVERRIDE
		const std::string e   = "\xC3\xA9";                  // U+00E9, two bytes
		std::string many; for( int i = 0; i < 70; ++i ) many += e;   // 140 bytes
		Check( SceneEditController::SanitizeAgentLabelText( "a" + rlo + "b\x01" "c\x7F" "d", 96 ) == "abcd",
		       "S9 sanitize drops the bidi override and C0/DEL controls" );
		Check( SceneEditController::SanitizeAgentLabelText( "x\xC2\x85y\xE2\x80\x8Fz\xE2\x81\xA6w\xE2\x80\xA8v", 96 ) == "xyzwv",
		       "S9 sanitize drops a C1 control, LRM, LRI and LINE SEPARATOR" );
		Check( SceneEditController::SanitizeAgentLabelText( "ok\xFF\xC3", 96 ) == "ok", "S9 sanitize drops invalid / truncated UTF-8" );
		// Two ASCII bytes first, so a byte cut at 93 would split an "é" (odd offset).
		const std::string cut = SceneEditController::SanitizeAgentLabelText( "st" + many, 96 );
		bool boundary = cut.size() <= 96 && cut.size() >= 3 && cut.compare( cut.size() - 3, 3, "..." ) == 0;
		for( std::size_t i = 2; boundary && i + 3 < cut.size(); i += 2 )   // "st" then whole "é" pairs
			boundary = ( (unsigned char)cut[i] == 0xC3 && (unsigned char)cut[i + 1] == 0xA9 );
		Check( boundary && IsWellFormedUtf8( cut ) && ( cut.size() - 5 ) % 2 == 0, "S9 a long multibyte summary is cut on a code-point boundary (" +
		       std::to_string( cut.size() ) + " bytes)" );

		// End to end: chunk names carrying a bidi override and a long multibyte run.
		auto insertNamed = [&]( int id, const std::string& jsonName ) {
			return Post( ep.Port(), ep.Token(), sid, Call( id, "insert_chunk",
				"{\"chunkText\":\"sphere_geometry\\n{\\n\\tname " + jsonName + "\\n\\tradius 0.1\\n}\\n\"}" ) );
		};
		HttpResp b1 = insertNamed( 30, "s9_bidi\\u202Eevil" );
		const std::string l1 = UndoLabelOf( S.controller );
		Check( IsToolOk( b1.body ) && l1 == "claude-code: insert_chunk sphere_geometry s9_bidievil",
		       "S9 a bidi override in a chunk name never reaches the undo label (" + l1 + ")" );
		std::string jsonMany; for( int i = 0; i < 70; ++i ) jsonMany += "\\u00e9";
		HttpResp b2 = insertNamed( 31, "s9x_" + jsonMany );   // odd prefix: a byte cut would split an "é"
		const std::vector<SceneEditController::AgentActivityEntry> act = S.controller->ListAgentActivity( 0 );
		const std::string l2 = UndoLabelOf( S.controller );
		const std::string& sum = act.empty() ? std::string() : act.back().summary;
		Check( IsToolOk( b2.body ) && !sum.empty() && sum.size() <= 96 && sum.compare( sum.size() - 3, 3, "..." ) == 0 &&
		       IsWellFormedUtf8( sum ) && IsWellFormedUtf8( l2 ) && l2 == act.back().undoLabel,
		       "S9 a long multibyte chunk name gives a valid-UTF-8, truncated summary and label (" + std::to_string( sum.size() ) + " bytes)" );
		UndoOnce( S.controller );
		UndoOnce( S.controller );
	}

	// --- the activity poll never waits on the controller mutex.
	{
		std::atomic<bool> holding( false ), release( false );
		std::thread holder( [&]() {
			S.controller->RunPreviewRenderParked( [&]() {
				holding.store( true );
				for( int i = 0; i < 2000 && !release.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
			} );
		} );
		for( int i = 0; i < 1000 && !holding.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		Check( holding.load(), "S9 (premise) a parked render holds the controller mutex" );
		std::atomic<bool> listed( false );
		std::thread poller( [&]() { ( void )S.controller->ListAgentActivity( 0 ); listed.store( true ); } );
		for( int i = 0; i < 200 && !listed.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		Check( listed.load(), "S9 ListAgentActivity returns while a render holds the controller mutex" );
		release.store( true );
		holder.join();
		poller.join();
	}

	// --- the output-path commit veto is installed on the thread that commits (pre-checks off).
	{
		ep.ForTest_SetSessionHook( []( AgentSession& s ) { s.ForTest_SetOutputPathPrechecks( false ); } );
		ep.SetAccess( HarnessAccess::Review );
		ep.SetAccess( HarnessAccess::Full );   // fresh sessions see the hook
		HttpResp i2 = Post( ep.Port(), ep.Token(), "", kInitClaude );
		const std::string before = DocText( S.job );
		HttpResp r = Post( ep.Port(), ep.Token(), i2.sessionId, Call( 8, "insert_chunk", FileOutputArgs( "/tmp/rise_s9_escape/out" ) ) );
		Check( DocText( S.job ) == before && DocText( S.job ).find( "rise_s9_escape" ) == std::string::npos,
		       "S9 with the pre-checks off, the commit VETO alone stops a GuiFull direct commit outside the root" );
		Check( r.body.find( "refused at commit" ) != std::string::npos, "S9 ... and says so: " + r.body.substr( 0, 240 ) );
		ep.ForTest_SetSessionHook( std::function<void( AgentSession& )>() );
	}

	// --- Review <-> Full: sessions rebuilt, generation bumped, record rewritten, `rise mcp` sees list_changed.
	{
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		p.HandleLine( kInitClaude );
		std::vector<std::string> out = p.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		Check( p.IsAttached() && !out.empty() && out.back().find( "\"resolve_proposal\"" ) == std::string::npos,
		       "S9 the proxy attached to the Full window" );
		p.HandleLine( Call( 3, "read_document" ) );
		const std::uint64_t g0 = ep.ForTest_Generation();
		HttpResp oldInit = Post( ep.Port(), ep.Token(), "", kInitClaude );
		Check( ep.SetAccess( HarnessAccess::Review ) && ep.Access() == HarnessAccess::Review &&
		       ep.ForTest_Generation() == g0 + 1, "S9 Full -> Review switches in place and bumps the generation" );
		Check( ReadDiscoveryRecordFile( ep.RecordPath(), rec, why ) == DiscoveryReadResult::Ok && rec.mode == "review",
		       "S9 the record now says review" );
		Check( Post( ep.Port(), ep.Token(), oldInit.sessionId, Call( 9, "read_document" ) ).status == 404,
		       "S9 a session from before the switch gets 404" );
		out = p.HandleLine( Call( 10, "scene_inventory" ) );
		bool sawChanged = false;
		for( const std::string& l : out ) if( l.find( "notifications/tools/list_changed" ) != std::string::npos ) sawChanged = true;
		Check( sawChanged, "S9 the proxy emits tools/list_changed on Full -> Review" );
		const std::size_t before = S.Proposals();
		p.HandleLine( Call( 11, "read_document" ) );
		out = p.HandleLine( Call( 12, "insert_chunk", InsertArgs( "s9_after_review" ) ) );
		Check( S.Proposals() == before + 1 && DocText( S.job ).find( "s9_after_review" ) == std::string::npos,
		       "S9 after Full -> Review an insert is STAGED, not committed" );
		Check( ep.SetAccess( HarnessAccess::Full ) && ReadDiscoveryRecordFile( ep.RecordPath(), rec, why ) == DiscoveryReadResult::Ok &&
		       rec.mode == "full", "S9 Review -> Full" );
		out = p.HandleLine( Call( 13, "scene_inventory" ) );
		sawChanged = false;
		for( const std::string& l : out ) if( l.find( "notifications/tools/list_changed" ) != std::string::npos ) sawChanged = true;
		Check( sawChanged, "S9 the proxy emits tools/list_changed on Review -> Full" );
		out = p.HandleLine( Call( 14, "insert_chunk", InsertArgs( "s9_after_full_reset" ) ) );
		Check( !out.empty() && out.back().find( "was reset" ) != std::string::npos,
		       "S9 the first mutation after a posture switch gets the S8 reset error" );
		p.Close();
	}

	// --- waiting mode -> a Full window: the waiting tool list IS the GuiFull list (no list_changed).
	{
		ep.Stop();
		McpSubcommandOptions po;
		po.recordDir = dir;
		AgentMcpStdioProxy p( po );
		std::vector<std::string> out = p.HandleLine( kInitClaude );
		Check( !p.IsAttached() && !out.empty() && out[0].find( "Posture: not yet known" ) != std::string::npos,
		       "S9 with no window the proxy waits, posture-neutral" );
		p.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		Check( ep.Start( HarnessAccess::Full, opt, err ), "S9 the window comes up in Full" );
		out = p.HandleLine( Call( 3, "read_document" ) );
		bool sawChanged = false;
		for( const std::string& l : out ) if( l.find( "notifications/tools/list_changed" ) != std::string::npos ) sawChanged = true;
		Check( p.IsAttached() && !sawChanged && IsToolOk( out.back() ),
		       "S9 waiting -> Full attaches with no list_changed (same tool set)" );
		out = p.HandleLine( Call( 4, "insert_chunk", InsertArgs( "s9_from_waiting" ) ) );
		Check( !out.empty() && IsToolOk( out.back() ) && DocText( S.job ).find( "s9_from_waiting" ) != std::string::npos,
		       "S9 ... and edits commit" );
		p.Close();
	}

	// --- THE REVOKE RACE: a mutation already accepted for dispatch when the user revokes never lands.
	auto raceRevoke = [&]( const char* name, bool viaStop ) {
		if( !ep.IsRunning() ) Check( ep.Start( HarnessAccess::Full, opt, err ), "S9 restart Full" );
		else if( ep.Access() != HarnessAccess::Full ) ep.SetAccess( HarnessAccess::Full );
		HttpResp i3 = Post( ep.Port(), ep.Token(), "", kInitClaude );
		std::atomic<bool> armed( true ), entered( false );
		AgentHarnessEndpoint* epp = &ep;
		ep.ForTest_SetDispatchHook( [&armed, &entered, epp]() {
			if( !armed.exchange( false ) ) return;
			entered.store( true );
			// Hold the accepted request until the revoke has begun (the latch fired).
			for( int i = 0; i < 1000 && !epp->ForTest_IsRevoking(); ++i )
				std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		} );
		HttpResp raced;
		std::thread client( [&]() {
			raced = Post( ep.Port(), ep.Token(), i3.sessionId, Call( 20, "insert_chunk", InsertArgs( name ) ) );
		} );
		for( int i = 0; i < 1000 && !entered.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		Check( entered.load(), std::string( "S9 (premise) the racing insert was accepted for dispatch: " ) + name );
		if( viaStop ) ep.Stop(); else ep.SetAccess( HarnessAccess::Review );
		client.join();
		ep.ForTest_SetDispatchHook( std::function<void()>() );
		Check( DocText( S.job ).find( name ) == std::string::npos,
		       std::string( "S9 MONEY: the insert racing " ) + ( viaStop ? "Revoke (Off)" : "Full -> Review" ) +
		       " did NOT land (" + raced.body.substr( 0, 200 ) + ")" );
	};
	const std::size_t proposalsBefore = S.Proposals();
	raceRevoke( "s9_race_stop", true );
	Check( !ep.IsRunning() && access( ep.RecordPath().c_str(), F_OK ) != 0, "S9 revoke stopped the endpoint" );
	raceRevoke( "s9_race_review", false );
	Check( S.Proposals() == proposalsBefore, "S9 the raced inserts were not staged either" );
	// Doc 93 P2: the same for a clean-room hand-off.  The ticket dies with its session, and an answer
	// already accepted for dispatch when the user revokes commits nothing.
	{
		const char* const kStart  = "{\"element\":\"p2cart\",\"height\":1}";
		const auto answerArgs = []( const std::string& ticket ) {
			return "{\"ticket\":\"" + ticket + "\",\"completion\":\"sphere_geometry\\n{\\n\\tname p2cart_ball\\n\\tradius 0.25\\n}\\n\"}";
		};
		const auto field = []( const std::string& body, const char* key ) {
			JsonValue env, inner; std::string e;
			JsonParse( body, env, e );
			JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
			return inner.get( key ).asString();
		};
		ep.SetAccess( HarnessAccess::Full );
		const std::string s1 = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const std::string t1 = field( Post( ep.Port(), ep.Token(), s1, Call( 30, "build_element", kStart ) ).body, "ticket" );
		Check( !t1.empty(), "P2 a GuiFull build_element hands its completion off" );
		ep.SetAccess( HarnessAccess::Review );
		ep.SetAccess( HarnessAccess::Full );
		Check( Post( ep.Port(), ep.Token(), s1, Call( 31, "build_element", answerArgs( t1 ) ) ).status == 404, "P2 after a revoke the old session is gone" );
		const std::string s2 = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		Check( field( Post( ep.Port(), ep.Token(), s2, Call( 32, "build_element", answerArgs( t1 ) ) ).body, "refusal" ) == "unknown_ticket",
		       "P2 and its ticket is unknown to the next one" );
		const std::string t2 = field( Post( ep.Port(), ep.Token(), s2, Call( 33, "build_element", kStart ) ).body, "ticket" );
		std::atomic<bool> armed( true ), entered( false );
		AgentHarnessEndpoint* epp = &ep;
		ep.ForTest_SetDispatchHook( [&armed, &entered, epp]() {
			if( !armed.exchange( false ) ) return;
			entered.store( true );
			for( int i = 0; i < 1000 && !epp->ForTest_IsRevoking(); ++i )
				std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		} );
		HttpResp raced;
		std::thread client( [&]() { raced = Post( ep.Port(), ep.Token(), s2, Call( 34, "build_element", answerArgs( t2 ) ) ); } );
		for( int i = 0; i < 1000 && !entered.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		Check( !t2.empty() && entered.load(), "P2 (premise) the answer was accepted for dispatch" );
		ep.SetAccess( HarnessAccess::Review );
		client.join();
		ep.ForTest_SetDispatchHook( std::function<void()>() );
		Check( DocText( S.job ).find( "p2cart" ) == std::string::npos, "P2 MONEY: an answer racing the revoke commits nothing (" + raced.body.substr( 0, 200 ) + ")" );
		ep.SetAccess( HarnessAccess::Full );
		const std::string s3 = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const std::string t3 = field( Post( ep.Port(), ep.Token(), s3, Call( 35, "build_element", kStart ) ).body, "ticket" );
		Post( ep.Port(), ep.Token(), s3, Call( 36, "build_element", answerArgs( t3 ) ) );
		Check( DocText( S.job ).find( "p2cart_ball" ) != std::string::npos, "P2 (control) an unraced answer lands" );
	}
	// A control: without a revoke the same insert lands (the hook alone does not refuse it).
	{
		ep.SetAccess( HarnessAccess::Full );
		HttpResp i4 = Post( ep.Port(), ep.Token(), "", kInitClaude );
		Post( ep.Port(), ep.Token(), i4.sessionId, Call( 21, "insert_chunk", InsertArgs( "s9_race_control" ) ) );
		Check( DocText( S.job ).find( "s9_race_control" ) != std::string::npos, "S9 (control) an unraced insert lands" );
	}

	// --- the revoke hook runs on Stop and on leaving Full.
	{
		int hooks = 0;
		ep.SetRevokeHook( [&hooks]() { ++hooks; } );
		ep.SetAccess( HarnessAccess::Review );
		ep.SetAccess( HarnessAccess::Full );
		ep.Stop();
		Check( hooks == 2, "S9 the revoke hook ran on Full -> Review and on Off (" + std::to_string( hooks ) + ")" );
		ep.SetRevokeHook( std::function<void()>() );
	}
	S.Close();
}

//! Doc 92 S9: re-arm on identity change.  A Save-As moves the Job's identity; until the host re-attaches,
//! every commit by a session armed on the OLD directory is refused (the identity pin), and the re-attach
//! re-arms root, scene directory and baseline on the new file.
static void TestS9ReArm( const std::string& scenePath )
{
	std::printf( "=== 9. S9 re-arm on identity change ===\n" );
	LiveScene S;
	Check( S.Open( scenePath ), "S9-R the scene opens" );
	if( !S.job ) return;
	char rp[PATH_MAX];
	const std::string oldCanon = ::realpath( std::filesystem::path( scenePath ).parent_path().c_str(), rp )
		? std::string( rp ) : std::filesystem::path( scenePath ).parent_path().string();
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "s9_rearm" );
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "S9-R Start(Full)" );
	HttpResp init = Post( ep.Port(), ep.Token(), "", kInitClaude );
	HttpResp ok0 = Post( ep.Port(), ep.Token(), init.sessionId, Call( 2, "insert_chunk", FileOutputArgs( oldCanon + "/rendered/s9_before" ) ) );
	Check( IsToolOk( ok0.body ) && DocText( S.job ).find( "rendered/s9_before" ) != std::string::npos,
	       "S9-R before the Save-As a pattern under the old root's rendered/ commits" );

	// Save-As to another directory (the controller's own save re-anchors the Job's identity).
	const std::string newDir = MakeDir( "s9_rearm_saved" );
	const std::string newCanon = ::realpath( newDir.c_str(), rp ) ? std::string( rp ) : newDir;
	const std::string newPath = newDir + "/scene.RISEscene";
	( void )S.controller->RequestSave( newPath );
	Check( S.job->GetCstLoadFileIdentity().filePath == newPath, "S9-R (premise) the save moved the Job's identity" );
	Check( std::filesystem::path( S.job->GetSimulationSceneDirectory() ) == std::filesystem::path( newDir ).lexically_normal() ||
	       S.job->GetSimulationSceneDirectory() == newCanon,
	       "S9-R the Save-As re-anchored the simulation scene directory (" + S.job->GetSimulationSceneDirectory() + ")" );

	// Between the save and the re-attach: the OLD session's commits are refused by the identity pin.
	HttpResp stale = Post( ep.Port(), ep.Token(), init.sessionId, Call( 3, "insert_chunk", InsertArgs( "s9_stale_session" ) ) );
	Check( DocText( S.job ).find( "s9_stale_session" ) == std::string::npos &&
	       stale.body.find( "another directory" ) != std::string::npos,
	       "S9-R before re-attach, a session armed on the old directory cannot commit: " + stale.body.substr( 0, 240 ) );

	// The host re-attaches (RenderViewModel.reattachHarnessScene): new root, scene directory, baseline.
	AgentHarnessEndpoint::SceneSnapshot saved = S.Snapshot();
	saved.scenePath = newPath;
	ep.AttachScene( saved );
	init = Post( ep.Port(), ep.Token(), "", kInitClaude );
	// (One unnamed file_rasterizeroutput per scene: re-point the existing one.)
	auto patchPattern = [&]( int id, const std::string& value ) {
		return Post( ep.Port(), ep.Token(), init.sessionId, Call( id, "propose_patch",
			"{\"target\":\"\",\"kind\":\"file_rasterizeroutput\",\"param\":\"pattern\",\"value\":\"" + value + "\"}" ) );
	};
	HttpResp r1 = patchPattern( 4, newCanon + "/rendered/s9_after" );
	Check( IsToolOk( r1.body ) && DocText( S.job ).find( "rendered/s9_after" ) != std::string::npos,
	       "S9-R after re-attach a pattern under the NEW root's rendered/ commits: " + r1.body.substr( 0, 200 ) );
	HttpResp r2 = patchPattern( 5, oldCanon + "/rendered/s9_old_again" );
	Check( DocText( S.job ).find( "s9_old_again" ) == std::string::npos && r2.body.find( "is not an output location" ) != std::string::npos,
	       "S9-R after re-attach the OLD root's rendered/ is refused (the baseline is the new file's)" );
	ep.Stop();
	S.Close();
	std::error_code ec;
	std::filesystem::remove_all( newDir, ec );
}

//! Doc 93 P3: references and the scene target belong to ONE client session of ONE grant.  A second client
//! does not see them, an access change (the revoke path) drops them, and Review never serves the verbs.
static void TestP3ReferenceLifetime( const std::string& scenePath )
{
	std::printf( "=== 11. doc 93 P3 reference and target lifetime ===\n" );
	const std::string img = std::filesystem::path( scenePath ).parent_path().string() + "/ref.png";
	WriteFile( img, RISE::TestSupport::SolidPng( 24, 24, 90, 90, 90 ) );
	LiveScene S;
	Check( S.Open( scenePath ), "P3 the scene opens" );
	if( !S.job ) return;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "p3_refs" );
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "P3 Start(Full)" );
	const std::size_t act0 = S.controller->ListAgentActivity( 0 ).size();
	const std::string doc0 = DocText( S.job );

	const std::string reg = Call( 2, "set_reference_image", "{\"name\":\"a\",\"path\":\"ref.png\"}" );
	const std::string cmp = Call( 3, "compare_to_reference", "{\"reference\":\"a\",\"visual\":false}" );
	const std::string img1 = Call( 4, "imagine_scene", "{\"description\":\"d\",\"imagePath\":\"ref.png\"}" );
	const std::string shot = Call( 5, "render", "{\"samples\":1,\"width\":24,\"height\":24}" );
	auto noReference = []( const HttpResp& r ) {
		return IsToolError( r.body ) && r.body.find( "no reference image is registered" ) != std::string::npos;
	};

	const std::string sid1 = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	HttpResp r = Post( ep.Port(), ep.Token(), sid1, reg );
	Check( IsToolOk( r.body ) && r.body.find( "registered" ) != std::string::npos, "P3 GuiFull registers a reference: " + r.body.substr( 0, 240 ) );
	r = Post( ep.Port(), ep.Token(), sid1, cmp );
	Check( IsToolOk( r.body ) && r.body.find( "rmse" ) != std::string::npos, "P3 GuiFull compares: " + r.body.substr( 0, 200 ) );
	r = Post( ep.Port(), ep.Token(), sid1, img1 );
	Check( IsToolOk( r.body ) && r.body.find( "\"type\":\"image\"" ) != std::string::npos, "P3 GuiFull sets a scene target" );
	Check( Post( ep.Port(), ep.Token(), sid1, shot ).body.find( "sceneTarget" ) != std::string::npos, "P3 its renders carry the target" );
	Check( DocText( S.job ) == doc0 && S.controller->ListAgentActivity( 0 ).size() == act0,
	       "P3 none of it edits the document or adds an activity entry" );

	const std::string sid2 = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	Check( sid2 != sid1 && noReference( Post( ep.Port(), ep.Token(), sid2, cmp ) ), "P3 another client session does not see the reference" );
	Check( Post( ep.Port(), ep.Token(), sid2, shot ).body.find( "sceneTarget" ) == std::string::npos, "P3 nor the target" );

	Check( ep.SetAccess( HarnessAccess::Review ), "P3 Full -> Review" );
	const std::string sidR = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	for( const std::string& call : { reg, cmp, img1 } )
		Check( HasMethodNotFound( Post( ep.Port(), ep.Token(), sidR, call ).body ), "P3 Review routes none of the three (-32601)" );
	Check( ep.SetAccess( HarnessAccess::Full ), "P3 Review -> Full" );
	Check( !IsToolOk( Post( ep.Port(), ep.Token(), sid1, cmp ).body ), "P3 the old client session is gone after the change" );
	const std::string sid3 = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	Check( noReference( Post( ep.Port(), ep.Token(), sid3, cmp ) ), "P3 a fresh grant starts with no reference" );
	Check( Post( ep.Port(), ep.Token(), sid3, shot ).body.find( "sceneTarget" ) == std::string::npos, "P3 and no target" );
	ep.Stop();
	S.Close();
}

//! Doc 92 S11 + S9: Revoke cancels the render jobs harness sessions started (Full -> Review and Off), and
//! leaves other requesters' jobs alone.  The worker is the real `bin/rise --render-job`.
static std::string RenderJobIdFrom( const std::string& body )
{
	JsonValue v, inner; std::string e;
	if( !JsonParse( body, v, e ) ) return std::string();
	const std::string text = v.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString();
	if( !JsonParse( text, inner, e ) ) return std::string();
	return inner.get( "jobId" ).asString();
}

static bool WaitJobRunning( const std::string& id, RenderJobInfo& j )
{
	for( int i = 0; i < 1000; ++i ) {
		if( RenderJobManager::Instance().Job( id, j ) && j.state == RenderJobState::Running && j.pid != 0 ) return true;
		if( RenderJobManager::Instance().Job( id, j ) && RenderJobTerminal( j.state ) ) return false;
		std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
	}
	return false;
}

static bool PidGone( std::uint64_t pid )
{
	if( pid <= 1 ) return false;
	for( int i = 0; i < 300; ++i ) {
		if( kill( static_cast<pid_t>( pid ), 0 ) != 0 && errno == ESRCH ) {
			const std::string cmd = "ps -p " + std::to_string( pid ) + " -o pid= >/dev/null 2>&1";
			return std::system( cmd.c_str() ) != 0;
		}
		std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
	}
	return false;
}

static void TestS11RevokeCancelsRenderJobs( const std::string& scenePath )
{
	std::printf( "=== 10. S11 render jobs: Revoke cancels harness-started jobs ===\n" );
	LiveScene S;
	Check( S.Open( scenePath ), "S11 the scene opens" );
	if( !S.job ) return;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "s11_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "S11 Start(Full): " + err );
	const std::string longJob = "{\"width\":512,\"height\":512,\"samples\":16384,\"pixelSampleBudget\":17179869184}";

	// A job of another requester (an in-app / headless session) must survive the revoke.
	std::string bystander;
	{
		RenderJobRequest r;
		std::ifstream in( scenePath.c_str(), std::ios::binary );
		r.sceneText.assign( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
		// Its own scene file (one RUNNING job per scene), in the same directory.
		r.sceneFile = WriteFile( scenePath + ".bystander.RISEscene", r.sceneText );
		r.sceneDirectory = r.projectRoot = scenePath.substr( 0, scenePath.rfind( '/' ) );
		r.requester = "session-bystander";
		r.width = r.height = 512;
		r.samples = 16384;
		r.budget = kRenderJobMaxPixelSamples;
		Check( RenderJobManager::Instance().Start( r, bystander, err ), "S11 a non-harness job starts: " + err );
	}

	auto startFromHarness = [&]( int id ) {
		HttpResp init = Post( ep.Port(), ep.Token(), "", kInitClaude );
		HttpResp st = Post( ep.Port(), ep.Token(), init.sessionId, Call( id, "render_job_start", longJob ) );
		return RenderJobIdFrom( st.body );
	};
	for( int round = 0; round < 2; ++round ) {
		const bool viaStop = round == 1;
		if( !ep.IsRunning() ) Check( ep.Start( HarnessAccess::Full, opt, err ), "S11 restart Full: " + err );
		if( ep.Access() != HarnessAccess::Full ) ep.SetAccess( HarnessAccess::Full );
		const std::string id = startFromHarness( 40 + round );
		if( id.empty() ) std::printf( "  (render_job_start answered no jobId)\n" );
		RenderJobInfo j;
		Check( !id.empty() && WaitJobRunning( id, j ), std::string( "S11 a GuiFull session's render job runs (" ) +
		       ( viaStop ? "Off" : "Full -> Review" ) + ")" );
		Check( j.requester.rfind( "harness:", 0 ) == 0, "S11 its requester is the harness session label: " + j.requester );
		const std::uint64_t pid = j.pid;
		if( viaStop ) ep.Stop(); else ep.SetAccess( HarnessAccess::Review );
		Check( RenderJobManager::Instance().Wait( id, 10000, j ) && j.state == RenderJobState::Cancelled,
		       std::string( "S11 " ) + ( viaStop ? "Off (Stop)" : "Full -> Review" ) + " cancelled the job: " +
		       RenderJobStateName( j.state ) );
		Check( pid != 0 && PidGone( pid ), "S11 and its worker process is gone (no orphan)" );
	}
	RenderJobInfo b;
	Check( RenderJobManager::Instance().Job( bystander, b ) && !RenderJobTerminal( b.state ),
	       "S11 the non-harness job was not touched by either revoke" );
	RenderJobManager::Instance().Cancel( bystander, err );
	RenderJobManager::Instance().Wait( bystander, 10000, b );
	Check( b.state == RenderJobState::Cancelled && PidGone( b.pid ), "S11 (cleanup) the bystander is cancelled" );
	if( ep.IsRunning() ) ep.Stop();
	S.Close();
}

//! Doc 92 S7 + S9: Revoke stops the simulation bakes harness sessions started (Full -> Review and Off) and
//! leaves the user's running.  The worker is the real `rise-sim` main, run by re-executing this program.
static void TestS7RevokeStopsBakes( const std::string& scenePath )
{
	std::printf( "=== 12. P1 simulation bakes: Revoke stops harness-started bakes ===\n" );
	using namespace RISE::Simulation;
	SimulationBakeManager& bakes = SimulationBakeManager::Instance();
	{
		const std::string state = MakeDir( "s7_bake_state" );
		BakeManagerSettings st;
		st.workerCommand = { CurrentExecutablePath().string(), "--rise-sim-worker" };
		st.gpuLock = state + "/gpu.lock";
		st.stateDirectory = state;
		st.pollMilliseconds = 40;
		st.checkpointSeconds = 0;
		st.maxCpuBakes = 4;
		bakes.SetSettings( st );
	}
	LiveScene S;
	Check( S.Open( scenePath ), "S7-B the scene opens" );
	if( !S.job ) return;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "s7_bake_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );

	auto waitRunning = [&]( std::uint64_t id, BakeJob& j ) {
		for( int i = 0; i < 2000; ++i ) {
			if( bakes.Job( id, j ) && j.state == BakeJobState::Running && j.framesWritten >= 1 ) return true;
			if( bakes.Job( id, j ) && BakeJobTerminal( j.state ) ) return false;
			std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
		}
		return false;
	};
	// The user's own bake (the app asks with no requester).
	std::uint64_t user = 0;
	BakeJob j;
	{
		BakeSceneSnapshot snap;
		BakeRequest r;
		r.simulations.push_back( "user_cloth" );
		std::vector<std::uint64_t> ids;
		Check( S.controller->GetSimulationBakeSnapshot( snap, true, err ) && bakes.RequestBake( snap, r, ids, err ) && ids.size() == 1,
		       "S7-B the user's bake is queued: " + err );
		if( !ids.empty() ) user = ids[0];
		Check( waitRunning( user, j ), "S7-B the user's bake runs: " + j.lastError );
	}
	std::size_t activity = S.controller->ListAgentActivity( 0 ).size();
	for( int round = 0; round < 2; ++round ) {
		const bool viaStop = round == 1;
		const std::string how = viaStop ? "Off (Stop)" : "Full -> Review";
		if( !ep.IsRunning() ) Check( ep.Start( HarnessAccess::Full, opt, err ), "S7-B Start(Full): " + err );
		if( ep.Access() != HarnessAccess::Full ) ep.SetAccess( HarnessAccess::Full );
		HttpResp init = Post( ep.Port(), ep.Token(), "", kInitClaude );
		HttpResp st = Post( ep.Port(), ep.Token(), init.sessionId, Call( 50 + round, "sim_bake", "{\"simulation\":\"harness_cloth\"}" ) );
		JsonValue v, inner; std::string e;
		JsonParse( st.body, v, e );
		JsonParse( v.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		const std::uint64_t id = static_cast<std::uint64_t>( inner.get( "jobId" ).asNumber() );
		Check( inner.get( "ok" ).asBool() && waitRunning( id, j ), "S7-B a GuiFull session's bake runs (" + how + "): " + st.body.substr( 0, 300 ) );
		Check( j.requester.rfind( "harness:claude-code#", 0 ) == 0, "S7-B its requester is the harness session label: " + j.requester );
		const std::uint64_t pid = j.pid;
		HttpResp foreign = Post( ep.Port(), ep.Token(), init.sessionId, Call( 60 + round, "sim_cancel",
			"{\"jobId\":" + std::to_string( user ) + ",\"kill\":true}" ) );
		Check( foreign.body.find( "started by this session" ) != std::string::npos, "S7-B sim_cancel refuses the user's job: " + foreign.body.substr( 0, 240 ) );
		{
			const std::vector<SceneEditController::AgentActivityEntry> act = S.controller->ListAgentActivity( 0 );
			Check( act.size() == activity + 1 && act.back().verb == "sim_bake" && act.back().summary == "harness_cloth" &&
			       act.back().label == j.requester && act.back().undoLabel.empty(),
			       "S7-B the bake is in the Harness activity list, and the refused cancel is not" );
			activity = act.size();
		}
		if( viaStop ) ep.Stop(); else ep.SetAccess( HarnessAccess::Review );
		Check( bakes.Wait( id, 15000, j ) && j.state == BakeJobState::Stopped && j.resumable,
		       "S7-B " + how + " stopped the harness's bake at a checkpoint: " + BakeJobStateName( j.state ) );
		Check( pid != 0 && PidGone( pid ), "S7-B and its worker process is gone" );
		Check( bakes.Job( user, j ) && j.state == BakeJobState::Running, "S7-B the user's bake still runs after " + how + ": " + BakeJobStateName( j.state ) );
	}
	// Its own cancel is listed too; and a file changed on disk behind a clean window refuses the bake.
	{
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		HttpResp init = Post( ep.Port(), ep.Token(), "", kInitClaude );
		HttpResp st = Post( ep.Port(), ep.Token(), init.sessionId, Call( 70, "sim_bake", "{\"simulation\":\"harness_cloth\"}" ) );
		HttpResp can = Post( ep.Port(), ep.Token(), init.sessionId, Call( 71, "sim_cancel", "{\"simulation\":\"harness_cloth\"}" ) );
		std::vector<SceneEditController::AgentActivityEntry> act = S.controller->ListAgentActivity( 0 );
		Check( act.size() == activity + 2 && act.back().verb == "sim_cancel" && act.back().summary == "harness_cloth",
		       "S7-B the harness's own cancel is in the activity list: " + can.body.substr( 0, 240 ) );
		BakeJob own;
		if( bakes.LatestJob( SimulationBakeManager::SceneKey( scenePath ), "harness_cloth", own ) ) bakes.Wait( own.id, 15000, own );

		Check( !S.controller->HasUnsavedChanges(), "S7-B (premise) the window's document is clean" );
		{ std::ofstream f( scenePath.c_str(), std::ios::binary | std::ios::app ); f << "\n# changed outside RISE\n"; }
		st = Post( ep.Port(), ep.Token(), init.sessionId, Call( 72, "sim_bake", "{\"simulation\":\"harness_cloth\"}" ) );
		Check( st.body.find( "changed on disk" ) != std::string::npos, "S7-B a file changed on disk behind a clean window refuses the bake: " + st.body.substr( 0, 300 ) );
		Check( S.controller->ListAgentActivity( 0 ).size() == act.size(), "S7-B a refused bake is not in the activity list" );
	}
	bakes.Stop( user, true, err );
	Check( bakes.Wait( user, 15000, j ), "S7-B (cleanup) the user's bake is stopped" );
	if( ep.IsRunning() ) ep.Stop();
	S.Close();
}

//////////////////////////////////////////////////////////////////////
// 13. Doc 93 P5: live simulation under Full control
//////////////////////////////////////////////////////////////////////

//! Three interactive cloths, each with its mesh and object: `flag` (fast), `other` (fast) and `slow`,
//! whose every output frame sleeps 1.5 s INSIDE the solver step, where no stop request reaches it.
static std::string P5SceneText()
{
	const auto cloth = []( const char* name, const char* x, const char* pace ) {
		const std::string n( name );
		return "\ncloth_simulation\n{\n\tname " + n + "\n\tmode interactive\n\tvertices_u 9\n\tvertices_v 9\n\tframes 1801\n"
			"\torigin " + x + " 1 0.5\n\tpace_ms " + pace + "\n\tpin u0v0\n\tpin u1v0\n}\n"
			"\nsimulated_mesh_geometry\n{\n\tname " + n + "_mesh\n\tsource " + n + ".surface\n\tdouble_sided TRUE\n}\n"
			"\nstandard_object\n{\n\tname " + n + "_obj\n\tgeometry " + n + "_mesh\n\tmaterial mat_diffuse\n}\n";
	};
	return SceneText( "p5_marker" ) + cloth( "flag", "-0.5", "0" ) + cloth( "other", "1.5", "0" ) + cloth( "slow", "3.5", "1500" );
}

//! Doc 93 P5: the window asks twice a second whether its playhead must show something else.  The library
//! decides, and what it does by itself is no undo step: a poll that recorded one undid the user's Undo.
static void TestP5WindowPoll( const std::string& scenePath )
{
	std::printf( "=== 13a. P5 the window's playhead poll ===\n" );
	LiveScene S;
	Check( S.Open( scenePath ), "P5 poll: the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	const auto poll = [&]( double shown ) {
		SceneEditController::PlayheadPoll p;
		for( int i = 0; i < 20 && !p.moved; ++i ) { p = C.PollPlayhead( shown ); std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); }
		return p;
	};
	const auto depth = [&]() { return C.Editor().History().UndoDepth(); };
	const auto redos = [&]() { return C.Editor().History().RedoDepth(); };

	// The repro: range 0 .. 10, the playhead at 8, time_end set to 5, Cmd-Z.
	Check( C.OnTimeScrubBegin() && C.OnTimeScrub( 8.0 ) && C.OnTimeScrubEnd(), "P5 poll: the user drags to 8" );
	Check( !poll( 8.0 ).moved, "P5 poll: nothing to show" );
	const unsigned int d0 = depth();
	const SceneEditController::AgentCommitResult r =
		C.ApplyAgentParamEdit( String( "" ), String( "animation_options" ), String( "time_end" ), String( "5" ), nullptr );
	double a0 = 0, a1 = 0; unsigned int an = 0;
	const auto readRange = [&]() {   // non-blocking: false while a pass starts or ends
		for( int i = 0; i < 2000 && !C.GetAnimationOptions( a0, a1, an ); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
	};
	readRange();
	Check( r.applied && a1 == 5.0 && depth() == d0 + 1, "P5 poll: (premise) the user shortens the timeline: " + std::string( r.message.c_str() ) );
	SceneEditController::PlayheadPoll p = poll( 8.0 );
	Check( p.moved && p.time == 5.0 && C.Editor().LastSceneTime() == 5.0, "P5 poll: the playhead comes back inside it: " + std::to_string( p.time ) );
	Check( depth() == d0 + 1, "P5 poll MONEY: which is no undo step: " + std::to_string( depth() - d0 ) );
	Check( UndoOnce( S.controller ), "P5 poll: Cmd-Z" );
	readRange();
	Check( a1 == 10.0, "P5 poll MONEY: undoes the user's edit: " + std::to_string( a1 ) );
	for( int i = 0; i < 5; ++i ) Check( !poll( 5.0 ).moved, "P5 poll: and the next polls leave it alone" );
	Check( depth() == d0 && redos() == 1, "P5 poll MONEY: the redo is still there" );
	Check( C.Redo(), "P5 poll: redo" );
	readRange();
	Check( a1 == 5.0, "P5 poll: works" );
	// Back past the drag and forward again: the redo of the drag puts the scene at 8, past the end.
	Check( UndoOnce( S.controller ) && UndoOnce( S.controller ) && C.Editor().LastSceneTime() != 5.0, "P5 poll: (premise) the drag is undone too" );
	const double undone = C.Editor().LastSceneTime();
	const unsigned int redo0 = redos();
	p = poll( 5.0 );
	Check( p.moved && p.time == undone && redos() == redo0, "P5 poll: the playhead follows the undo: " + std::to_string( p.time ) );
	Check( C.Redo() && C.Redo() && C.Editor().LastSceneTime() == 8.0, "P5 poll: (premise) redone, the viewport shows 8 with the timeline ending at 5" );
	p = poll( undone );
	Check( p.moved && p.time == 5.0 && C.Editor().LastSceneTime() == 5.0,
	       "P5 poll MONEY: the viewport and the playhead agree after a redo: " + std::to_string( p.time ) + " / " + std::to_string( C.Editor().LastSceneTime() ) );
	Check( !poll( 5.0 ).moved && depth() == d0 + 1, "P5 poll: once, and with no undo step" );
	UndoOnce( S.controller );

	// The user's undo of a drag moves the scene time, which the window does not see by itself.
	Check( C.OnTimeScrubBegin() && C.OnTimeScrub( 2.0 ) && C.OnTimeScrubEnd() && !poll( 2.0 ).moved && UndoOnce( S.controller ) && C.Editor().LastSceneTime() != 2.0,
	       "P5 poll: (premise) an undone drag" );
	const unsigned int redo1 = redos();
	p = poll( 2.0 );
	Check( p.moved && p.time == C.Editor().LastSceneTime() && redo1 > 0 && redos() == redo1, "P5 poll: the playhead follows it, and the redo is still there" );
	Check( !poll( p.time ).moved, "P5 poll: once" );

	// A harness's seek is, once.
	Check( C.HarnessSeek( "harness:t#1", 3.0 ).ok, "P5 poll: a harness seeks" );
	p = poll( 2.0 );
	Check( p.moved && p.time == 3.0 && !p.harnessPlays, "P5 poll: the window shows it: " + std::to_string( p.time ) );
	Check( !poll( 3.0 ).moved && redos() == redo1, "P5 poll: once, and the redo is still there" );

	// Not under the user's hand.
	C.HarnessSeek( "harness:t#1", 4.0 );
	Check( C.OnTimeScrubBegin() && C.OnTimeScrub( 1.0 ) && !poll( 99.0 ).moved && C.Editor().LastSceneTime() == 1.0, "P5 poll: not during a drag" );
	C.OnTimeScrubEnd();
	S.Close();
}

static void TestP5LiveSimulation( const std::string& scenePath )
{
	std::printf( "=== 13. P5 live simulation: a harness's playback ends with it, the user's is the user's ===\n" );
	using Clock = std::chrono::steady_clock;
	const auto msSince = []( Clock::time_point t0 ) {
		return std::chrono::duration<double, std::milli>( Clock::now() - t0 ).count();
	};
	const auto sleepMs = []( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); };
	const auto waitFor = [&]( const std::function<bool()>& done, int ms ) {
		const Clock::time_point t0 = Clock::now();
		while( !done() ) { if( msSince( t0 ) > ms ) return false; std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); }
		return true;
	};
	{ std::string e; RISE::Simulation::RegisterBuiltinSolvers( e ); }

	LiveScene S;
	Check( S.Open( scenePath ), "P5 the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "p5_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "P5 Start(Full): " + err );

	int id = 100;
	struct Client { std::string sid; };
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		return Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const auto call = [&]( const std::string& sid, const std::string& verb, const std::string& args ) {
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) );
		JsonValue env, inner; std::string e;
		JsonParse( h.body, env, e );
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		return inner;
	};
	const auto ok = []( const JsonValue& v ) { return v.get( "ok" ).asBool( false ); };
	//! A start, retried while the previous run's solver is still finishing its step (what the refusal asks for).
	const auto startLive = [&]( const std::string& sid, const std::string& args ) {
		JsonValue v;
		for( int i = 0; i < 500; ++i ) {
			v = call( sid, "sim_live_start", args );
			if( v.get( "message" ).asString().find( "still finishing" ) == std::string::npos ) break;
			sleepMs( 20 );
		}
		return v;
	};
	const auto msg = []( const JsonValue& v ) { return JsonSerialize( v ).substr( 0, 300 ); };
	const auto playing = [&]() { Implementation::PlaybackStatus st; C.GetPlaybackStatus( st ); return st.playing; };
	const auto flagArgs = std::string( "{\"simulation\":\"flag\"}" ), slowArgs = std::string( "{\"simulation\":\"slow\"}" );
	//! Nothing of a harness's is left: no run, no clock, no owner, and the mesh shows what it did before.
	const auto clean = [&]() {
		auto* mesh = dynamic_cast<Implementation::SimulatedMeshGeometry*>( S.job->GetGeometries()->GetItem( "flag_mesh" ) );
		return C.LiveSimulationCount() == 0 && !playing() && C.HarnessPlaybackOwner().empty() && mesh && !mesh->HasSource() && mesh->Hidden();
	};
	const auto userDetach = [&]() {
		C.PlaybackPause();
		std::string e;
		for( const char* s : { "flag", "other", "slow" } ) C.LiveSimulationDetachSimulation( s, e );
	};

	// --- start, seek, stop by one harness session; the activity list; no undo step, and redo survives.
	{
		const std::string sid = connect();
		C.PlaybackSeek( 0.3 );   // where the user has the playhead
		Post( ep.Port(), ep.Token(), sid, Call( ++id, "insert_chunk", InsertArgs( "p5_redo" ) ) );
		Check( UndoOnce( S.controller ), "P5 (premise) a redo is pending" );
		const std::string undo0 = UndoLabelOf( S.controller ), redo0 = RedoLabelOf( S.controller );
		const unsigned int depth0 = C.Editor().History().UndoDepth();
		const std::size_t act0 = C.ListAgentActivity( 0 ).size();
		const JsonValue st = startLive( sid, flagArgs );
		Check( ok( st ) && st.get( "playing" ).asBool() && st.get( "supported" ).asBool() && C.LiveSimulationCount() == 1 && playing(),
		       "P5 a harness starts a live run and it plays: " + msg( st ) );
		Check( C.HarnessPlaybackOwner().compare( 0, 20, "harness:claude-code#" ) == 0, "P5 it is recorded as that client's: " + C.HarnessPlaybackOwner() );
		Implementation::LiveSimulationStatus ls;
		Check( waitFor( [&]() { return C.GetLiveSimulationStatus( "flag_mesh", ls ) && ls.framesPublished >= 20; }, 20000 ) &&
		       waitFor( [&]() { return C.Editor().LastSceneTime() > 0.2; }, 20000 ), "P5 the solver publishes and the playhead moves" );
		// An edit that does not touch the run's setup leaves it playing.
		const JsonValue other = call( sid, "propose_patch", "{\"target\":\"p5_marker\",\"param\":\"radius\",\"value\":\"0.7\"}" );
		Check( other.get( "applied" ).asBool( false ) && C.LiveSimulationCount() == 1 && playing() && !other.has( "liveSimulation" ),
		       "P5 an unrelated edit leaves the run playing: " + msg( other ) );
		// One that does ends it, and says so in its own result and in the activity list.
		const JsonValue edited = call( sid, "sim_param_set", "{\"simulation\":\"flag\",\"param\":\"gravity\",\"value\":\"0 -5 0\"}" );
		Check( edited.get( "applied" ).asBool( false ) && clean() &&
		       edited.get( "liveSimulation" ).asString() == "live run of `flag` stopped: its setup changed; call sim_live_start again",
		       "P5 an edit of the run's setup ends it and says so: " + msg( edited ) );
		Check( C.LiveNotice( "flag" ) == "the harness's live run of `flag` stopped: an edit changed its setup", "P5 MONEY: and its row in the panel: " + C.LiveNotice( "flag" ) );
		Check( !call( sid, "sim_list", "{}" ).has( "liveSimulation" ), "P5 once" );
		Check( C.Editor().History().UndoDepth() == depth0 + 2, "P5 and each edit is ONE undo step: " + std::to_string( C.Editor().History().UndoDepth() - depth0 ) );
		Check( UndoOnce( S.controller ) && UndoOnce( S.controller ), "P5 (cleanup) undo them" );
		const std::string undo1 = UndoLabelOf( S.controller ), redo1 = RedoLabelOf( S.controller );
		Check( ok( startLive( sid, flagArgs ) ) && C.LiveNotice( "flag" ).empty(), "P5 it starts again, and the row says nothing" );
		const JsonValue again = call( sid, "sim_live_start", flagArgs ), second = call( sid, "sim_live_start", "{\"simulation\":\"other\"}" );
		Check( !ok( again ) && !ok( second ) && second.get( "message" ).asString().find( "one live run is the limit" ) != std::string::npos &&
		       C.LiveSimulationCount() == 1, "P5 one live run at a time: " + msg( second ) );
		JsonValue seek;
		const std::size_t actSeek = C.ListAgentActivity( 0 ).size();
		for( int i = 0; i < 40; ++i ) seek = call( sid, "sim_seek", "{\"time\":" + std::to_string( 0.001 * ( i + 1 ) ) + "}" );
		Check( ok( seek ) && seek.get( "playing" ).asBool() && std::fabs( seek.get( "time" ).asNumber() - 0.04 ) < 1e-6, "P5 it seeks its own run: " + msg( seek ) );
		{
			const auto act = C.ListAgentActivity( 0 );
			Check( act.size() == actSeek + 1 && act.back().verb == "sim_seek" && act.back().count == 40 && act.back().group != act.back().seq &&
			       act.back().summary == "to 0.04 s (40 calls)" && act.back().undoLabel.empty(),
			       "P5 forty seeks are one activity entry: " + std::to_string( act.size() - actSeek ) + " " + act.back().summary );
		}
		const JsonValue wrong = call( sid, "sim_live_stop", "{\"simulation\":\"other\"}" );
		Check( !ok( wrong ) && C.LiveSimulationCount() == 1, "P5 stopping a simulation that does not run is refused: " + msg( wrong ) );
		// Past the scene's own timeline (0 .. 1 s: the simulation was never baked).
		Check( waitFor( [&]() { return C.GetLiveSimulationStatus( "flag_mesh", ls ) && ls.framesPublished >= 100; }, 60000 ), "P5 (premise) three seconds are simulated" );
		call( sid, "sim_seek", "{\"time\":2.5}" );
		Check( waitFor( [&]() { return C.Editor().LastSceneTime() > 2.4; }, 10000 ), "P5 (premise) the playhead is past the scene's own timeline" );
		const JsonValue stop = call( sid, "sim_live_stop", flagArgs );
		Check( ok( stop ) && clean(), "P5 it stops its own run: " + msg( stop ) );
		Check( C.Editor().LastSceneTime() == 0.3, "P5 and the playhead is where the user had it: " + std::to_string( C.Editor().LastSceneTime() ) );
		// Nothing plays: the playhead may be moved (the user sees it move), within the timeline.
		const JsonValue idle = call( sid, "sim_seek", "{\"time\":0.5}" );
		Check( ok( idle ) && !idle.get( "playing" ).asBool( true ) && std::fabs( C.Editor().LastSceneTime() - 0.5 ) < 1e-9, "P5 with nothing playing a seek moves the playhead: " + msg( idle ) );
		const JsonValue far = call( sid, "sim_seek", "{\"time\":1e9}" );
		double a0 = 0, a1 = 0; unsigned int an = 0;
		for( int i = 0; i < 2000 && !C.GetAnimationOptions( a0, a1, an ); ++i ) sleepMs( 1 );
		Check( ok( far ) && std::fabs( far.get( "time" ).asNumber() - a1 ) < 1e-9 && a1 < 100, "P5 clamped to the timeline: " + msg( far ) );
		Check( UndoLabelOf( S.controller ) == undo1 && redo1 == RedoLabelOf( S.controller ) && !redo1.empty(),
		       "P5 live playback, stop and seeks leave the undo and redo stacks alone (" + undo1 + " / " + redo1 + ")" );
		Check( undo0 == undo1 && !redo0.empty(), "P5 (premise) the stacks are back where they were" );
		Check( C.Editor().History().UndoDepth() == depth0, "P5 no undo record was pushed: " + std::to_string( C.Editor().History().UndoDepth() ) );
		std::string verbs;
		const auto act = C.ListAgentActivity( 0 );
		for( std::size_t i = act0; i < act.size(); ++i ) verbs += act[i].verb + ":" + act[i].summary + ";";
		Check( verbs == "sim_live_start:flag;propose_patch:p5_marker.radius;sim_param_set:flag.gravity;"
		       "sim_live_stop:flag: live run stopped, its setup changed;sim_live_start:flag;sim_live_stop:flag;sim_seek:to 1 s (43 calls);",
		       "P5 every accepted call is listed, no refused one: " + verbs );
		for( int i = 0; i < 5; ++i ) { startLive( sid, flagArgs ); call( sid, "sim_live_stop", flagArgs ); }
		const auto pairs = C.ListAgentActivity( 0 );
		Check( pairs.size() == act.size() && pairs.back().verb == "sim_live_stop" && pairs.back().count == 6 && pairs[pairs.size() - 2].count == 6,
		       "P5 repeated starts and stops are one entry each: " + std::to_string( pairs.size() - act.size() ) + " " + pairs.back().summary );
		const std::string label = act.back().label;
		Check( label == act[act0].label && act[act0].label.compare( 0, 20, "harness:claude-code#" ) == 0, "P5 with the client's name" );
		// Two clients seeking in turn are two entries, not a flood.
		const std::string sid2 = connect();
		const std::size_t n0 = C.ListAgentActivity( 0 ).size();
		for( int i = 0; i < 10; ++i ) { call( sid, "sim_seek", "{\"time\":0.1}" ); call( sid2, "sim_seek", "{\"time\":0.2}" ); }
		Check( C.ListAgentActivity( 0 ).size() == n0 + 1, "P5 two clients seeking in turn: one entry each" );
		// A label names one session, also after Off.
		ep.Stop();
		call( connect(), "sim_seek", "{\"time\":0.1}" );
		bool reused = false;
		const auto all = C.ListAgentActivity( 0 );
		for( std::size_t i = 0; i + 1 < all.size(); ++i ) reused = reused || all[i].label == all.back().label;
		Check( !reused, "P5 a session after Off has a label of its own: " + all.back().label );
	}

	// --- an edit that is not a parameter's, and an edit of the user's.
	{
		const std::string sid = connect();
		Check( ok( startLive( sid, flagArgs ) ), "P5 (premise) a run before its consumer is removed" );
		const JsonValue gone = call( sid, "remove_chunk", "{\"target\":\"flag_obj\"}" );
		Check( gone.get( "applied" ).asBool( false ) && gone.get( "rawCode" ).asNumber() == 2 && C.LiveSimulationCount() == 1 && playing() && !gone.has( "liveSimulation" ),
		       "P5 an edit that rebuilds the scene but not the run's setup leaves it playing: " + msg( gone ) );
		{
			auto* mesh = dynamic_cast<Implementation::SimulatedMeshGeometry*>( S.job->GetGeometries()->GetItem( "flag_mesh" ) );
			Check( mesh && mesh->HasSource() && mesh->Source().Live() && !mesh->Hidden(), "P5 in the rebuilt consumer" );
		}
		const JsonValue gone2 = call( sid, "remove_chunk", "{\"target\":\"flag_mesh\"}" );
		Check( gone2.get( "applied" ).asBool( false ) && C.LiveSimulationCount() == 0 && gone2.has( "liveSimulation" ),
		       "P5 removing its consumer ends it, in that call: " + msg( gone2 ) );
		Check( UndoOnce( S.controller ) && UndoOnce( S.controller ), "P5 (cleanup) undo them" );
		Check( ok( startLive( sid, flagArgs ) ), "P5 (premise) a run before the user's edit" );
		const Clock::time_point t0 = Clock::now();
		Check( C.ApplyAgentParamEdit( String( "flag" ), String( "" ), String( "gravity" ), String( "0 -4 0" ), nullptr ).applied && clean(),
		       "P5 the user's edit of the setup ends the harness's run" );
		const double ms = msSince( t0 );
		const JsonValue next = call( sid, "sim_list", "{}" );
		Check( next.get( "liveSimulation" ).asString().find( "stopped" ) != std::string::npos && ms < 1000,
		       "P5 and the harness learns it from its next call (" + std::to_string( ms ) + " ms): " + next.get( "liveSimulation" ).asString() );
		UndoOnce( S.controller );
	}

	// --- an edit that makes the run's simulation coupled (Phase 0 slice 1f: live playback refuses a coupled
	// simulation) ends it, and says why and what to do instead: a new start would be refused for the same reason.
	{
		const std::string sid = connect();
		Check( ok( startLive( sid, flagArgs ) ), "P5 coupled: (premise) a harness's run" );
		const JsonValue grouped = call( sid, "insert_chunk",
			"{\"chunkText\":\"simulation_group\\n{\\n\\tname p5_pair\\n\\tmembers flag\\n\\tmembers other\\n}\\n\"}" );
		const std::string why = grouped.get( "liveSimulation" ).asString();
		Check( grouped.get( "applied" ).asBool( false ) && clean() &&
		       why.find( "live run of `flag` stopped: `flag` is a member of simulation_group `p5_pair`" ) == 0 &&
		       why.find( "bake `p5_pair` with sim_bake" ) != std::string::npos && why.find( "sim_live_start again" ) == std::string::npos,
		       "P5 coupled MONEY: grouping the run's simulation ends it and says why: " + msg( grouped ) );
		Check( C.LiveNotice( "flag" ).find( "member of simulation_group `p5_pair`" ) != std::string::npos,
		       "P5 coupled: and its row in the panel: " + C.LiveNotice( "flag" ) );
		const JsonValue refused = startLive( sid, flagArgs );
		Check( !ok( refused ) && refused.get( "message" ).asString().find( "member of simulation_group `p5_pair`" ) != std::string::npos &&
		       refused.get( "message" ).asString().find( "with sim_bake" ) != std::string::npos && C.LiveSimulationCount() == 0,
		       "P5 coupled: a new start is refused for the same reason: " + msg( refused ) );
		Check( UndoOnce( S.controller ), "P5 coupled: (cleanup) undo the group" );
		const JsonValue back = startLive( sid, flagArgs );
		Check( ok( back ), "P5 coupled: uncoupled again, it starts: " + msg( back ) );
		Check( ok( call( sid, "sim_live_stop", flagArgs ) ) && clean(), "P5 coupled: (cleanup) its own stop" );
	}

	// --- no edit sets a solver up while the harness's run is attached: `slow` needs 1.5 s.
	{
		const std::string sid = connect();
		Check( ok( startLive( sid, slowArgs ) ), "P5 (premise) the slow run" );
		sleepMs( 200 );
		Clock::time_point t0 = Clock::now();
		C.ApplyAgentParamEdit( String( "p5_marker" ), String( "" ), String( "radius" ), String( "0.6" ), nullptr );
		double ms = msSince( t0 );
		Check( ms < 700 && C.LiveSimulationCount() == 1, "P5 MONEY: the user's unrelated edit took " + std::to_string( ms ) + " ms" );
		t0 = Clock::now();
		UndoOnce( S.controller );
		ms = msSince( t0 );
		Check( ms < 700 && C.LiveSimulationCount() == 1, "P5 MONEY: and its undo " + std::to_string( ms ) + " ms" );
		t0 = Clock::now();
		const JsonValue edit = call( sid, "sim_param_set", "{\"simulation\":\"slow\",\"param\":\"gravity\",\"value\":\"0 -5 0\"}" );
		ms = msSince( t0 );
		Check( ms < 700 && edit.has( "liveSimulation" ) && C.LiveSimulationCount() == 0,
		       "P5 MONEY: the harness's edit of the setup took " + std::to_string( ms ) + " ms, with no setup and no wait for the step: " + msg( edit ) );
		UndoOnce( S.controller );
	}
	// The same for the user's own run: an unrelated edit is free, their own edit restarts it as before, and a
	// harness's edit restarts it on another thread.
	{
		std::string e;
		const std::string sid = connect();
		Check( C.LiveSimulationAttachSimulation( "slow", e ), "P5 (premise) the user's slow run: " + e );
		const auto key = [&]() {
			Implementation::LiveSimulationStatus st;
			for( int i = 0; i < 4000 && !C.GetLiveSimulationStatus( "slow_mesh", st ); ++i ) sleepMs( 1 );
			return st.cacheKey;
		};
		const std::string key0 = key();
		Clock::time_point t0 = Clock::now();
		C.ApplyAgentParamEdit( String( "p5_marker" ), String( "" ), String( "radius" ), String( "0.6" ), nullptr );
		double ms = msSince( t0 );
		Check( ms < 700 && key() == key0, "P5 the user's unrelated edit does not touch their own run either: " + std::to_string( ms ) + " ms" );
		t0 = Clock::now();
		Check( C.ApplyAgentParamEdit( String( "slow" ), String( "" ), String( "gravity" ), String( "0 -3 0" ), nullptr ).applied, "P5 the user edits its setup" );
		ms = msSince( t0 );
		Check( ms < 700, "P5 MONEY: a setup of 1.5 s does not hold their edit either: " + std::to_string( ms ) + " ms" );
		Check( waitFor( [&]() { return key() != key0; }, 20000 ) && C.LiveSimulationCount() == 1, "P5 and the run follows it" );
		const std::string key1 = key();
		t0 = Clock::now();
		const JsonValue edit = call( sid, "sim_param_set", "{\"simulation\":\"slow\",\"param\":\"gravity\",\"value\":\"0 -2 0\"}" );
		ep.SetAccess( HarnessAccess::Review );
		ms = msSince( t0 );
		Check( edit.get( "applied" ).asBool( false ) && ms < 700, "P5 MONEY: a harness's edit under the user's run, and a revoke after it, took " + std::to_string( ms ) + " ms" );
		// While that run is being set up on another thread: the user's next edits and their Stop.
		sleepMs( 200 );
		for( int i = 0; i < 2; ++i ) {
			t0 = Clock::now();
			C.ApplyAgentParamEdit( String( "p5_marker" ), String( "" ), String( "radius" ), String( i ? "0.8" : "0.7" ), nullptr );
			ms = msSince( t0 );
			std::printf( "    (the user's edit during a restart after a harness's: %.0f ms)\n", ms );
			Check( ms < 700, "P5 MONEY: the user's unrelated edit meanwhile took " + std::to_string( ms ) + " ms" );
		}
		Check( waitFor( [&]() { return key() != key1; }, 20000 ) && C.LiveSimulationCount() == 1, "P5 and the user's run follows the harness's edit" );
		const std::string sid3 = connect();
		const std::string key2 = key();
		call( sid3, "sim_param_set", "{\"simulation\":\"slow\",\"param\":\"gravity\",\"value\":\"0 -1 0\"}" );
		sleepMs( 200 );
		t0 = Clock::now();
		userDetach();
		ms = msSince( t0 );
		Check( ms < 700 && C.LiveSimulationCount() == 0, "P5 MONEY: the user's Stop during such a setup took " + std::to_string( ms ) + " ms" );
		sleepMs( 1800 );
		Check( C.LiveSimulationCount() == 0 && key2 != key1, "P5 and the run does not come back" );
		for( int i = 0; i < 6; ++i ) UndoOnce( S.controller );
	}
	// A harness cannot make the user's run too large to set up in reasonable time: it ends instead.
	{
		std::string e;
		const std::string sid = connect();
		Check( C.LiveSimulationAttachSimulation( "flag", e ), "P5 (premise) the user's run: " + e );
		const JsonValue grown = call( sid, "sim_param_set", "{\"simulation\":\"flag\",\"param\":\"vertices_v\",\"value\":\"2000\"}" );
		Check( grown.get( "applied" ).asBool( false ) && waitFor( [&]() { return C.LiveSimulationCount() == 0; }, 10000 ),
		       "P5 a harness's edit that takes the user's run over the limits ends it: " + msg( grown ) );
		userDetach();
		UndoOnce( S.controller );
	}

	// --- what is too large is refused before a solver is asked.
	{
		const std::string sid = connect();
		const auto refusedSize = [&]( const std::string& what, const std::string& want ) {
			const Clock::time_point t0 = Clock::now();
			const JsonValue v = startLive( sid, flagArgs );
			const double ms = msSince( t0 );
			Check( !ok( v ) && v.get( "message" ).asString().find( want ) != std::string::npos && v.get( "message" ).asString().find( "sim_bake" ) != std::string::npos &&
			       !v.get( "retriable" ).asBool( true ) && ms < 700, "P5 " + what + " is refused, at once (" + std::to_string( ms ) + " ms): " + msg( v ) );
		};
		C.ApplyAgentParamEdit( String( "flag" ), String( "" ), String( "vertices_v" ), String( "2000" ), nullptr );
		refusedSize( "18,000 vertices", "18000 vertices" );
		UndoOnce( S.controller );
		C.ApplyAgentParamEdit( String( "flag" ), String( "" ), String( "pace_ms" ), String( "10000" ), nullptr );
		refusedSize( "a setup of 10 s", "10.0 s to set up" );
		UndoOnce( S.controller );
		C.ApplyAgentParamEdit( String( "flag" ), String( "" ), String( "frames" ), String( "1000000" ), nullptr );
		refusedSize( "a run that would fill memory with frames", "the limits are 2 s and 1 GiB" );
		UndoOnce( S.controller );
		Check( ok( startLive( sid, flagArgs ) ), "P5 (control) the original is not" );
		call( sid, "sim_live_stop", flagArgs );
	}

	// --- every way the session ends stops its playback.
	const auto drop = [&]( const std::string& sid ) {
		RawRequest( ep.Port(), "DELETE /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + ep.Token() +
			"\r\nMcp-Session-Id: " + sid + "\r\nContent-Length: 0\r\n\r\n" );
	};
	for( const std::string how : { "Full -> Review", "Off", "scene detach", "session DELETE" } ) {
		const std::string sid = connect();
		const JsonValue st = startLive( sid, flagArgs );
		Check( ok( st ) && playing(), "P5 (premise) a live run plays before " + how + ": " + msg( st ) );
		sleepMs( 60 );
		if( how == "Full -> Review" ) ep.SetAccess( HarnessAccess::Review );
		else if( how == "Off" ) ep.Stop();
		else if( how == "scene detach" ) ep.DetachScene();
		else drop( sid );
		Check( clean(), "P5 MONEY: " + how + " stopped the harness's playback and put the viewport back" );
		if( how == "scene detach" ) ep.AttachScene( S.Snapshot() );
	}

	// A client that dies sends nothing: the endpoint itself looks for the expired session.
	{
		static std::atomic<std::int64_t> now( 1000 );
		ep.Stop();
		ep.ForTest_SetSessionExpiry( []() -> std::int64_t { return now.load(); }, 20 );
		const std::string sid = connect();
		Check( ok( startLive( sid, flagArgs ) ), "P5 (premise) a run of a client about to die" );
		sleepMs( 100 );
		Check( C.LiveSimulationCount() == 1, "P5 (premise) not expired yet" );
		now.store( 1000 + 31LL * 60 * 1000 );
		Check( waitFor( clean, 3000 ) && ep.SessionCount() == 0, "P5 MONEY: an idle session expires with no request, and its run with it" );
		ep.Stop();
		ep.ForTest_SetSessionExpiry( nullptr, 5000 );
	}

	// --- the user's playback: no harness verb touches it, and no revoke does.
	{
		const std::string sid = connect();
		const auto refusedAll = [&]( const std::string& state ) {
			const JsonValue a = call( sid, "sim_live_start", flagArgs ), b = call( sid, "sim_live_stop", flagArgs ), c = call( sid, "sim_seek", "{\"time\":0.25}" );
			Check( !ok( a ) && a.get( "message" ).asString().find( "the user" ) != std::string::npos, "P5 " + state + ": sim_live_start is refused: " + msg( a ) );
			Check( !ok( b ) && b.get( "message" ).asString().find( "the user" ) != std::string::npos, "P5 " + state + ": sim_live_stop is refused: " + msg( b ) );
			Check( !ok( c ) && c.get( "message" ).asString().find( "the user" ) != std::string::npos, "P5 " + state + ": sim_seek is refused: " + msg( c ) );
		};
		const std::size_t act0 = C.ListAgentActivity( 0 ).size();
		C.PlaybackSeek( 0.0 );
		Check( C.PlaybackPlay( 30.0, true ) && playing(), "P5 (premise) the user plays" );
		refusedAll( "while the user plays" );
		Check( playing() && C.ListAgentActivity( 0 ).size() == act0, "P5 the user still plays, and no refused call is listed" );
		ep.SetAccess( HarnessAccess::Review );
		Check( playing(), "P5 MONEY: a revoke leaves the user's playback running" );
		C.PlaybackPause();
	}
	{
		std::string e;
		const std::string sid = connect();
		const auto refused = [&]( const char* verb, const std::string& args ) {
			const JsonValue v = call( sid, verb, args );
			Check( !ok( v ) && v.get( "message" ).asString().find( "the user" ) != std::string::npos, std::string( "P5 refused on the user's run: " ) + verb + " " + msg( v ) );
		};
		Check( C.LiveSimulationAttachSimulation( "flag", e ), "P5 (premise) the user has a live run attached, paused: " + e );
		const double t0 = C.Editor().LastSceneTime();
		refused( "sim_live_start", flagArgs );
		refused( "sim_live_start", "{\"simulation\":\"other\"}" );
		refused( "sim_live_stop", flagArgs );
		refused( "sim_seek", "{\"time\":0.0}" );
		Check( C.LiveSimulationCount() == 1 && C.Editor().LastSceneTime() == t0, "P5 the user's run is as it was" );
		ep.Stop();
		Check( C.LiveSimulationCount() == 1, "P5 MONEY: Off leaves the user's live run attached" );
		userDetach();
	}
	{
		const std::string sid = connect();
		Check( C.OnTimeScrubBegin() && C.OnTimeScrub( 0.3 ), "P5 (premise) the user is dragging the playhead" );
		const JsonValue a = call( sid, "sim_seek", "{\"time\":0.9}" ), b = call( sid, "sim_live_start", flagArgs );
		Check( !ok( a ) && !ok( b ) && a.get( "message" ).asString().find( "scrubbing" ) != std::string::npos && C.Editor().LastSceneTime() == 0.3,
		       "P5 a harness does not move the playhead under the user's drag: " + msg( a ) );
		// Held still: after 1.5 s the watchdog closes the drag's undo group.  It is a drag all the same.
		// (An open group's top record is a "Set Time"; the label is read under the controller's lock.)
		Check( UndoLabelOf( S.controller ) != "Scrub" && waitFor( [&]() { return UndoLabelOf( S.controller ) == "Scrub"; }, 15000 ),
		       "P5 (premise) the watchdog closed the group: " + UndoLabelOf( S.controller ) );
		const unsigned int depth = C.Editor().History().UndoDepth();
		const JsonValue held = call( sid, "sim_seek", "{\"time\":0.9}" );
		Check( !ok( held ) && held.get( "message" ).asString().find( "scrubbing" ) != std::string::npos && C.Editor().LastSceneTime() == 0.3,
		       "P5 nor under a drag held still: " + msg( held ) );
		for( int i = 0; i < 5; ++i ) C.OnTimeScrub( 0.3 + 0.01 * i );
		C.OnTimeScrubEnd();
		Check( UndoOnce( S.controller ) && C.Editor().History().UndoDepth() == depth, "P5 and the rest of the drag is one undo step" );
		Check( ok( call( sid, "sim_seek", "{\"time\":0.9}" ) ), "P5 (control) after the drag it may" );
	}
	// The user's Live is still setting up (1.5 s): the harness does not get in between.
	{
		const std::string sid = connect();
		bool attached = false;
		std::thread user( [&]() { std::string e; attached = C.LiveSimulationAttachSimulation( "slow", e ); } );
		sleepMs( 300 );
		const JsonValue a = call( sid, "sim_live_start", flagArgs ), b = call( sid, "sim_seek", "{\"time\":0.9}" );
		Check( !ok( a ) && !ok( b ) && a.get( "message" ).asString().find( "starting or changing a live run" ) != std::string::npos,
		       "P5 a start while the user's run is set up is refused: " + msg( a ) );
		user.join();
		Check( attached && C.LiveSimulationCount() == 1 && C.HarnessPlaybackOwner().empty(), "P5 and only the user's run is there" );
		userDetach();
	}

	// --- takeover: whichever control the user touches, the run is theirs from then on.
	{
		// `plays`: what the action leaves the clock doing; -1 = either (a Reset pauses the solver for a moment,
		// and a clock already at its latest frame may take that for the end of the run).
		struct Take { const char* what; std::function<void()> act; int plays; unsigned int attached; };
		const Take takes[] = {
			{ "play", [&]() { C.PlaybackPlay( 0, true ); }, 1, 1 },
			{ "pause", [&]() { C.PlaybackPause(); }, 0, 1 },
			{ "seek", [&]() { C.PlaybackSeek( 0.0 ); }, 1, 1 },
			{ "scrub", [&]() { C.OnTimeScrubBegin(); C.OnTimeScrub( 0.0 ); C.OnTimeScrubEnd(); }, 0, 1 },
			{ "Live", [&]() { std::string e; C.LiveSimulationAttachSimulation( "flag", e ); }, 1, 1 },
			{ "Reset", [&]() { std::string e; C.LiveSimulationReset( "flag_mesh", e ); }, -1, 1 },
			{ "Stop live", [&]() { std::string e; C.LiveSimulationDetach( "flag_mesh", e ); }, -1, 0 } };
		for( const Take& t : takes ) {
			const std::string sid = connect();
			Check( ok( startLive( sid, flagArgs ) ), std::string( "P5 (premise) a run to take over by " ) + t.what );
			t.act();
			Check( C.HarnessPlaybackOwner().empty() && C.LiveSimulationCount() == t.attached && ( t.plays < 0 || playing() == ( t.plays == 1 ) ),
			       std::string( "P5 the user's " ) + t.what + " takes the run over" );
			const JsonValue stop = call( sid, "sim_live_stop", flagArgs ), seek = call( sid, "sim_seek", "{\"time\":0.1}" );
			Check( !ok( stop ) && !ok( seek ), std::string( "P5 the harness that started it can no longer stop or move it (" ) + t.what + "): " + msg( stop ) );
			ep.SetAccess( HarnessAccess::Review );
			Check( C.LiveSimulationCount() == t.attached && ( t.plays < 0 || playing() == ( t.plays == 1 ) ), std::string( "P5 MONEY: nor does a revoke stop it (" ) + t.what + ")" );
			userDetach();
		}
	}

	// A run taken over is the user's in every way: their Reset moves the playhead with an undo record again.
	{
		const std::string sid = connect();
		Check( ok( startLive( sid, flagArgs ) ) && waitFor( [&]() { return C.Editor().LastSceneTime() > 0.1; }, 10000 ), "P5 (premise) a run to take over" );
		C.PlaybackPause();
		const unsigned int depth = C.Editor().History().UndoDepth();
		std::string e;
		Check( C.LiveSimulationReset( "flag_mesh", e ) && C.Editor().LastSceneTime() == 0.0 && C.Editor().History().UndoDepth() == depth + 1,
		       "P5 the user's Reset of it is recorded: " + std::to_string( C.Editor().History().UndoDepth() - depth ) );
		userDetach();
	}

	// --- another harness session is as foreign as the user.
	{
		const std::string a = connect(), b = connect();
		Check( ok( startLive( a, flagArgs ) ), "P5 (premise) session A runs live" );
		const JsonValue s1 = call( b, "sim_live_stop", flagArgs ), s2 = call( b, "sim_seek", "{\"time\":0.0}" ), s3 = call( b, "sim_live_start", flagArgs );
		Check( !ok( s1 ) && !ok( s2 ) && !ok( s3 ) && s1.get( "message" ).asString().find( "another harness session" ) != std::string::npos,
		       "P5 session B can neither stop, move nor replace A's run: " + msg( s1 ) );
		drop( b );
		Check( C.LiveSimulationCount() == 1 && playing(), "P5 B's end leaves A's run" );
		drop( a );
		Check( clean(), "P5 A's end stops it" );
	}

	// --- a render owns the scene: the verbs refuse, and a revoke returns at once and finishes afterwards.
	{
		const std::string sid = connect();
		Check( ok( startLive( sid, flagArgs ) ), "P5 (premise) a run attached before a render" );
		std::atomic<bool> rendering( false ), release( false );
		std::thread render( [&]() {
			C.RunPreviewRenderParked( [&]() {
				rendering.store( true );
				waitFor( [&]() { return release.load(); }, 20000 );
			} );
		} );
		Check( waitFor( [&]() { return rendering.load(); }, 10000 ), "P5 (premise) a render owns the scene" );
		const JsonValue seek = call( sid, "sim_seek", "{\"time\":0.0}" ), stop = call( sid, "sim_live_stop", flagArgs );
		Check( !ok( seek ) && !ok( stop ) && stop.get( "retriable" ).asBool() && stop.get( "message" ).asString().find( "render owns" ) != std::string::npos,
		       "P5 refused behind a render, retriable: " + msg( stop ) );
		const Clock::time_point t0 = Clock::now();
		ep.SetAccess( HarnessAccess::Review );
		const double ms = msSince( t0 );
		Check( ms < 1000 && !playing(), "P5 a revoke does not wait for the render, and the clock is stopped: " + std::to_string( ms ) + " ms" );
		Check( C.LiveSimulationCount() == 1, "P5 (premise) the run could not be detached under the render" );
		release.store( true );
		render.join();
		Check( waitFor( clean, 5000 ), "P5 MONEY: it is detached as soon as the render ends" );
	}

	// --- a solver step does not hold a revoke: `slow` sleeps 1.5 s inside each step.
	{
		const std::string sid = connect();
		const JsonValue st = startLive( sid, slowArgs );
		Check( ok( st ), "P5 (premise) the slow run plays: " + msg( st ) );
		const JsonValue ahead = call( sid, "sim_seek", "{\"time\":0.9}" );
		Check( ok( ahead ) && ahead.get( "playing" ).asBool() && ahead.get( "time" ).asNumber() < 0.1, "P5 a seek past the latest frame answers the time it went to: " + msg( ahead ) );
		sleepMs( 300 );   // well inside a step
		const Clock::time_point t0 = Clock::now();
		ep.SetAccess( HarnessAccess::Review );
		const double ms = msSince( t0 );
		Check( ms < 700 && C.LiveSimulationCount() == 0 && !playing(), "P5 MONEY: a revoke in the middle of a 1.5 s solver step took " + std::to_string( ms ) + " ms" );
		// The step is still finishing, detached: a new start says so instead of piling up solvers.
		const JsonValue again = call( connect(), "sim_live_start", flagArgs );
		Check( !ok( again ) && again.get( "retriable" ).asBool() && again.get( "message" ).asString().find( "still finishing" ) != std::string::npos,
		       "P5 solvers do not pile up: " + msg( again ) );
		sleepMs( 1700 );
		ep.SetAccess( HarnessAccess::Review );
	}

	// --- a revoke racing a start: the setup (1.5 s here) is abandoned, and nothing appears afterwards.
	for( const std::string how : { "Full -> Review", "Off", "scene detach" } ) {
		const std::string sid = connect();
		std::atomic<bool> entered( false );
		ep.ForTest_SetDispatchHook( [&entered]() { entered.store( true ); } );
		JsonValue started;
		std::thread client( [&]() { started = startLive( sid, slowArgs ); } );
		Check( waitFor( [&]() { return entered.load(); }, 10000 ), "P5 (premise) the start was accepted for dispatch" );
		sleepMs( 200 );
		const Clock::time_point t0 = Clock::now();
		if( how == "Full -> Review" ) ep.SetAccess( HarnessAccess::Review );
		else if( how == "Off" ) ep.Stop();
		else ep.DetachScene();
		const double ms = msSince( t0 );
		client.join();
		Check( ms < 700, "P5 MONEY: " + how + " during a start took " + std::to_string( ms ) + " ms" );
		Check( !ok( started ), "P5 the raced start is refused: " + msg( started ) );
		sleepMs( 1700 );
		Check( clean(), "P5 MONEY: and its run never appears (" + how + ")" );
		ep.ForTest_SetDispatchHook( std::function<void()>() );
		if( how == "scene detach" ) ep.AttachScene( S.Snapshot() );
	}

	// --- the user acts while a harness's run is being set up: theirs wins.  A seek leaves nothing behind to
	// see afterwards; that it happened is enough.
	for( const bool play : { true, false } ) {
		const std::string what = play ? "play" : "seek", sid = connect();
		C.PlaybackSeek( 0.0 );
		std::atomic<bool> entered( false );
		ep.ForTest_SetDispatchHook( [&entered]() { entered.store( true ); } );
		JsonValue started;
		std::thread client( [&]() { started = startLive( sid, slowArgs ); } );
		waitFor( [&]() { return entered.load(); }, 10000 );
		sleepMs( 200 );
		Check( play ? C.PlaybackPlay( 30.0, true ) : C.PlaybackSeek( 0.4 ), "P5 (premise) the user acts during the setup: " + what );
		client.join();
		ep.ForTest_SetDispatchHook( std::function<void()>() );
		Check( !ok( started ) && C.LiveSimulationCount() == 0 && playing() == play && started.get( "message" ).asString().find( "meanwhile" ) != std::string::npos,
		       "P5 the start gives way to the user's " + what + ": " + msg( started ) );
		Check( play || C.Editor().LastSceneTime() == 0.4, "P5 and their playhead stays where they put it" );
		C.PlaybackPause();
		sleepMs( 1700 );
		Check( C.LiveSimulationCount() == 0, "P5 and its run never appears (" + what + ")" );
	}

	// And in the instant between the setup and the attach: they act, and leave nothing to see.
	{
		const std::string sid = connect();
		S.controller->mOnHarnessRunBuilt = [&C]() { C.PlaybackSeek( 0.4 ); };
		const JsonValue v = startLive( sid, flagArgs );
		S.controller->mOnHarnessRunBuilt = std::function<void()>();
		Check( !ok( v ) && C.LiveSimulationCount() == 0 && C.Editor().LastSceneTime() == 0.4 && v.get( "message" ).asString().find( "meanwhile" ) != std::string::npos,
		       "P5 a user action after the setup refuses the start: " + msg( v ) );
	}

	// --- no deadlock: an access change, a scene swap and the user's own controls during each verb, many times.
	// (Each endpoint start is a fresh rate-limit window, and the client paces itself inside it: a call
	// the limiter refuses never reaches the controller and would prove nothing.)
	ep.Stop();
	connect();
	{
		std::atomic<bool> stop( false );
		std::atomic<int> calls( 0 ), started( 0 );
		std::thread client( [&]() {
			const char* const verbs[] = { "sim_live_start", "sim_seek", "sim_live_stop" };
			const std::string args[] = { flagArgs, "{\"time\":0.02}", flagArgs };
			std::string sid;
			for( int i = 0; !stop.load(); ++i ) {
				if( sid.empty() ) sid = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
				const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( 5000 + i, verbs[i % 3], args[i % 3] ) );
				if( h.status != 200 ) sid.clear();
				else if( h.body.find( "rate" ) == std::string::npos ) {
					++calls;
					if( i % 3 == 0 && h.body.find( "\\\"playing\\\":true" ) != std::string::npos ) ++started;
				}
				std::this_thread::sleep_for( std::chrono::milliseconds( 4 ) );
			}
		} );
		std::atomic<bool> finished( false );
		std::thread watchdog( [&]() {
			for( int i = 0; i < 1200 && !finished.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
			if( !finished.load() ) { std::printf( "  FAIL: P5 DEADLOCK between a live verb and the window\n" ); std::fflush( stdout ); std::_Exit( 1 ); }
		} );
		double worst = 0;
		for( int i = 0; i < 60 || ( started.load() <= 5 && i < 600 ); ++i ) {   // longer where the client is slow (sanitizers)
			sleepMs( 5 + ( i * 7 ) % 40 );
			const Clock::time_point t0 = Clock::now();
			switch( i % 5 ) {
			case 0: ep.SetAccess( HarnessAccess::Review ); break;
			case 1: ep.SetAccess( HarnessAccess::Full ); break;
			case 2: ep.AttachScene( S.Snapshot() ); break;
			case 3: C.PlaybackPlay( 0, true ); userDetach(); break;
			default: ep.DetachScene(); ep.AttachScene( S.Snapshot() ); break;
			}
			worst = std::max( worst, msSince( t0 ) );
		}
		stop.store( true );
		client.join();
		finished.store( true );
		watchdog.join();
		std::printf( "    (%d calls served, %d runs started; the window's longest wait %.0f ms)\n", calls.load(), started.load(), worst );
		Check( started.load() > 5, "P5 (premise) live runs were started under the storm: " + std::to_string( started.load() ) );
		Check( calls.load() > 20 && worst < 3000, "P5 no access change, swap or control waited long: " + std::to_string( worst ) + " ms" );
		ep.SetAccess( HarnessAccess::Review );
		userDetach();
		Check( clean(), "P5 and nothing is left running" );
	}
	ep.Stop();
	ep.Start( HarnessAccess::Review, opt, err );

	// --- Review has none of the three.
	{
		ep.SetAccess( HarnessAccess::Review );
		const std::string sid = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const HttpResp tl = Post( ep.Port(), ep.Token(), sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		for( const char* v : { "sim_live_start", "sim_live_stop", "sim_seek" } )
			Check( tl.body.find( std::string( "\"" ) + v + "\"" ) == std::string::npos &&
			       HasMethodNotFound( Post( ep.Port(), ep.Token(), sid, Call( ++id, v, flagArgs ) ).body ), std::string( "P5 Review hides " ) + v );
	}
	// The scene closes with a run attached and playing, the endpoint told first (the GUI's order).
	{
		const std::string sid = connect();
		Check( ok( startLive( sid, slowArgs ) ), "P5 (premise) a run plays when the scene closes" );
		ep.DetachScene();
		const Clock::time_point t0 = Clock::now();
		S.Close();
		const double ms = msSince( t0 );
		Check( ms < 3000, "P5 the scene closes after the solver's step (1.5 s): " + std::to_string( ms ) + " ms" );
		ep.Stop();
	}
	// And with a setup a revoke has just abandoned: within what the size limit lets be set up at all.
	{
		Check( S.Open( scenePath ), "P5 (premise) the scene opens again" );
		ep.AttachScene( S.Snapshot() );
		const std::string sid = connect();
		std::thread client( [&]() { call( sid, "sim_live_start", slowArgs ); } );
		sleepMs( 300 );
		Clock::time_point t0 = Clock::now();
		ep.DetachScene();
		const double detach = msSince( t0 );
		client.join();
		t0 = Clock::now();
		S.Close();
		const double ms = msSince( t0 );
		std::printf( "    (a 1.5 s setup abandoned: detach %.0f ms, close %.0f ms)\n", detach, ms );
		Check( detach < 700 && ms < 1000 * SceneEditController::kHarnessSetupSeconds + 1000, "P5 closing with an abandoned setup took " + std::to_string( ms ) + " ms" );
		ep.Stop();
	}
}

//! Doc 94 Q6: the Simulations panel's Reset and Record for a harness: sim_live_start{reset} and {record}.
static void TestQ6LiveResetRecord( const std::string& dir )
{
	std::printf( "=== 13d. Q6 live Reset and Record under the P5 rules ===\n" );
	using Clock = std::chrono::steady_clock;
	const auto sleepMs = []( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); };
	const auto waitFor = [&]( const std::function<bool()>& done, int ms ) {
		const Clock::time_point t0 = Clock::now();
		while( !done() ) {
			if( std::chrono::duration<double, std::milli>( Clock::now() - t0 ).count() > ms ) return false;
			sleepMs( 2 );
		}
		return true;
	};
	{ std::string e; RISE::Simulation::RegisterBuiltinSolvers( e ); }
	const std::string outside = MakeDir( "q6_outside" );
	const auto cloth = []( const std::string& name, const std::string& x, const std::string& cache,
		const std::string& frames = "121", const std::string& pace = "20" ) {
		return "\ncloth_simulation\n{\n\tname " + name + "\n\tmode interactive\n\tvertices_u 9\n\tvertices_v 9\n\tframes " + frames + "\n"
			"\torigin " + x + " 1 0.5\n\tpace_ms " + pace + "\n\tpin u0v0\n\tpin u1v0\n\tcache " + cache + "\n}\n"
			"\nsimulated_mesh_geometry\n{\n\tname " + name + "_mesh\n\tsource " + name + ".surface\n\tdouble_sided TRUE\n}\n"
			"\nstandard_object\n{\n\tname " + name + "_obj\n\tgeometry " + name + "_mesh\n\tmaterial mat_diffuse\n}\n";
	};
	const std::string scenePath = WriteFile( dir + "/q6_scene.RISEscene", SceneText( "q6_marker" ) +
		cloth( "flag", "-0.5", "caches/flag" ) + cloth( "out", "1.5", outside + "/out" ) +
		cloth( "slowrec", "3.5", "caches/slowrec", "4", "400" ) );
	LiveScene S;
	Check( S.Open( scenePath ), "Q6 live: the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q6_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q6 live: Start(Full): " + err );
	int id = 600;
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		return Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const auto call = [&]( const std::string& sid, const std::string& verb, const std::string& args ) {
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) );
		JsonValue env, inner; std::string e;
		JsonParse( h.body, env, e );
		if( env.has( "error" ) ) return env;
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		return inner;
	};
	const auto ok = []( const JsonValue& v ) { return v.get( "ok" ).asBool( false ); };
	const auto startLive = [&]( const std::string& sid, const std::string& args ) {
		JsonValue v;
		for( int i = 0; i < 500; ++i ) {
			v = call( sid, "sim_live_start", args );
			if( v.get( "message" ).asString().find( "still finishing" ) == std::string::npos ) break;
			sleepMs( 20 );
		}
		return v;
	};
	const auto msg = []( const JsonValue& v ) { return JsonSerialize( v ).substr( 0, 300 ); };
	const auto playing = [&]() { Implementation::PlaybackStatus st; C.GetPlaybackStatus( st ); return st.playing; };
	const auto published = [&]() {
		Implementation::LiveSimulationStatus ls;
		for( int i = 0; i < 2000 && !C.GetLiveSimulationStatus( "flag_mesh", ls ); ++i ) sleepMs( 1 );
		return ls;
	};
	const std::string flag = "{\"simulation\":\"flag\"}", reset = "{\"simulation\":\"flag\",\"reset\":true}",
		record = "{\"simulation\":\"flag\",\"record\":true}";
	const std::string root = std::filesystem::canonical( dir ).string(), cache = root + "/caches/flag";
	const auto cacheFrames = [&]() {
		RISE::Simulation::BakeSceneSnapshot snap;
		std::string e;
		C.GetSimulationBakeSnapshot( snap, true, e, false );
		for( const auto& s : snap.simulations ) if( s.name == "flag" ) return static_cast<std::uint64_t>( s.framesAvailable );
		return std::uint64_t( 0 );
	};

	const std::string sid = connect();
	C.PlaybackSeek( 0.3 );   // where the user has the playhead
	// Reset needs a run of the caller's own.
	JsonValue r = call( sid, "sim_live_start", reset );
	Check( !ok( r ) && r.get( "message" ).asString().find( "nothing to reset" ) != std::string::npos && C.LiveSimulationCount() == 0,
	       "Q6 reset with no run of yours is refused: " + msg( r ) );
	// Reset: the run starts again from its first frame and is still the caller's.
	Check( ok( startLive( sid, flag ) ) && waitFor( [&]() { return published().framesPublished >= 30; }, 20000 ), "Q6 (premise) the harness's run plays" );
	const std::string owner = C.HarnessPlaybackOwner();
	const std::size_t act0 = C.ListAgentActivity( 0 ).size();
	r = startLive( sid, reset );
	const std::uint64_t after = published().framesPublished;
	Check( ok( r ) && r.get( "playing" ).asBool() && playing() && C.LiveSimulationCount() == 1 && C.HarnessPlaybackOwner() == owner && after < 20,
	       "Q6 MONEY: reset restarts the caller's run from its first frame, still its own (" + std::to_string( after ) + " frames): " + msg( r ) );
	{
		const auto act = C.ListAgentActivity( 0 );
		Check( act.size() > act0 && act.back().verb == "sim_live_start" && act.back().summary == "flag (reset)" && act.back().undoLabel.empty(),
		       "Q6 the reset is in the Harness activity list: " + ( act.empty() ? std::string() : act.back().summary ) );
	}
	r = call( sid, "sim_live_start", "{\"simulation\":\"out\",\"reset\":true}" );
	Check( !ok( r ) && r.get( "message" ).asString().find( "`flag` does" ) != std::string::npos && C.LiveSimulationCount() == 1 && playing(),
	       "Q6 reset of another simulation is refused; the run plays on: " + msg( r ) );
	r = call( sid, "sim_live_start", "{\"simulation\":\"out\",\"record\":true}" );
	Check( !ok( r ) && r.get( "message" ).asString().find( "only inside " + root + "/caches/" ) != std::string::npos &&
	       !std::filesystem::exists( outside + "/out" ) && C.LiveSimulationCount() == 1,
	       "Q6 MONEY: record into a cache outside <root>/caches/ is refused and creates nothing: " + msg( r ) );
	// Record: the caller's attached run restarts, writing its frames to its cache inside <root>/caches/.
	Check( !std::filesystem::exists( cache ), "Q6 (premise) no cache yet" );
	r = startLive( sid, record );
	Check( ok( r ) && r.get( "recording" ).asBool() && r.get( "cache" ).asString() == "caches/flag" && published().recording &&
	       C.HarnessPlaybackOwner() == owner, "Q6 record restarts the caller's run, recording to caches/flag: " + msg( r ) );
	Check( waitFor( [&]() { return std::filesystem::exists( cache + "/manifest.cbor" ) && cacheFrames() >= 10; }, 20000 ),
	       "Q6 MONEY: the recorded frames land in <root>/caches/flag (" + std::to_string( cacheFrames() ) + ")" );
	Check( C.ListAgentActivity( 0 ).back().summary == "flag (recording)", "Q6 the record is in the activity list: " + C.ListAgentActivity( 0 ).back().summary );
	r = call( sid, "sim_live_start", record );
	Check( !ok( r ) && r.get( "message" ).asString().find( "already records" ) != std::string::npos && published().recording,
	       "Q6 recording a run that already records is refused (its writer holds the cache): " + msg( r ) );
	r = call( sid, "sim_live_stop", flag );
	Check( ok( r ) && C.LiveSimulationCount() == 0 && C.HarnessPlaybackOwner().empty() && std::filesystem::exists( cache + "/manifest.cbor" ),
	       "Q6 its stop ends the run; what it recorded stays: " + msg( r ) );
	Check( std::fabs( C.Editor().LastSceneTime() - 0.3 ) < 1e-9, "Q6 MONEY: after a reset and a record the playhead is where the user had it: " +
	       std::to_string( C.Editor().LastSceneTime() ) );
	// The 1 GiB cap holds for a recording run: it stops at the (lowered) limit, the cache partial.
	{
		C.ForTest_SetHarnessStoreBytes( 64 * 1024 );
		r = startLive( sid, record );
		Check( ok( r ) && r.get( "recording" ).asBool(), "Q6 (premise) a fresh recording run under a 64 KiB store: " + msg( r ) );
		Check( waitFor( [&]() { return C.LiveNotice( "flag" ).find( "1 GiB live limit" ) != std::string::npos; }, 20000 ),
		       "Q6 MONEY: a harness's recording run stops at the store limit: " + C.LiveNotice( "flag" ) );
		const std::uint64_t n = published().framesPublished;
		sleepMs( 200 );
		Check( published().framesPublished == n && n < 121 && cacheFrames() <= n, "Q6 and records no further (" + std::to_string( n ) + " frames)" );
		C.ForTest_SetHarnessStoreBytes( SceneEditController::kHarnessRunBytes );
		Check( ok( call( sid, "sim_live_stop", flag ) ) && C.LiveSimulationCount() == 0, "Q6 (cleanup) stop it" );
	}
	// Once the user takes a run over, a harness can neither reset nor record it.
	{
		Check( ok( startLive( sid, flag ) ), "Q6 (premise) a harness's run" );
		C.PlaybackPause();   // the user's pause: the run is theirs now
		const JsonValue a = call( sid, "sim_live_start", reset ), b = call( sid, "sim_live_start", record );
		Check( !ok( a ) && !ok( b ) && a.get( "message" ).asString().find( "the user has `flag`" ) != std::string::npos &&
		       C.LiveSimulationCount() == 1 && !published().recording, "Q6 MONEY: the user's run cannot be reset or recorded by a harness: " + msg( a ) );
		std::string e;
		C.LiveSimulationDetachSimulation( "flag", e );
	}
	// The controller records only where the scene's cache resolves now (the literal the session judged).
	{
		SceneEditController::HarnessLiveOptions o;
		o.record = root + "/caches/not_flag";
		SceneEditController::HarnessPlaybackResult res;
		for( int i = 0; i < 500; ++i ) {
			res = C.HarnessLiveStart( "harness:q6-direct#1", "flag", 0, o );
			if( res.message.find( "still finishing" ) == std::string::npos ) break;
			sleepMs( 20 );
		}
		Check( !res.ok && res.message.find( "now resolves to" ) != std::string::npos && !std::filesystem::exists( o.record ) &&
		       C.LiveSimulationCount() == 0, "Q6 MONEY: a record directory the scene's cache does not resolve to is refused, nothing created: " +
		       res.message );
	}
	// Review P1: a record refused or abandoned after its setup leaves the cache there exactly as it was.
	{
		const auto state = [&]( const std::string& name ) {
			RISE::Simulation::BakeSceneSnapshot snap;
			std::string e;
			C.GetSimulationBakeSnapshot( snap, true, e, false );
			for( const auto& s : snap.simulations ) if( s.name == name )
				return std::string( RISE::Simulation::SceneSimulationStateName( s.state ) ) + " frames=" + std::to_string( s.framesAvailable );
			return std::string( "?" );
		};
		const auto manifest = []( const std::string& path ) {
			std::ifstream f( path + "/manifest.cbor", std::ios::binary );
			return std::string( ( std::istreambuf_iterator<char>( f ) ), std::istreambuf_iterator<char>() );
		};
		// A complete recording of `flag` (a harness recording that ran to its end).
		r = startLive( sid, record );
		Check( ok( r ) && waitFor( [&]() { return state( "flag" ) == "complete frames=121"; }, 30000 ),
		       "Q6 P1 (premise) a recording runs to its end and is sealed: " + state( "flag" ) );
		Check( ok( call( sid, "sim_live_stop", flag ) ), "Q6 P1 (premise) stopped" );
		const std::string before = manifest( cache );
		// The reviewer's repro: the user scrubs while the record is being set up.
		S.controller->mOnHarnessRunBuilt = [&C]() { C.PlaybackSeek( 0.4 ); };
		r = startLive( sid, record );
		S.controller->mOnHarnessRunBuilt = std::function<void()>();
		sleepMs( 300 );
		Check( !ok( r ) && r.get( "message" ).asString().find( "nothing was started" ) != std::string::npos && C.LiveSimulationCount() == 0,
		       "Q6 P1 (premise) the user's scrub during the setup refuses the record: " + msg( r ) );
		Check( state( "flag" ) == "complete frames=121" && manifest( cache ) == before && !before.empty(),
		       "Q6 P1 MONEY: a record refused by the user's takeover leaves the complete cache untouched: " + state( "flag" ) );
		// Abandoned at the setup deadline (a 4-frame cloth at 400 ms a step, the deadline lowered to 100 ms).
		const std::string slowRecord = "{\"simulation\":\"slowrec\",\"record\":true}";
		Check( ok( startLive( sid, slowRecord ) ) && waitFor( [&]() { return state( "slowrec" ) == "complete frames=4"; }, 30000 ),
		       "Q6 P1 (premise) slowrec recorded to its end: " + state( "slowrec" ) );
		call( sid, "sim_live_stop", "{\"simulation\":\"slowrec\"}" );
		const std::string slowBefore = manifest( root + "/caches/slowrec" );
		C.ForTest_SetHarnessBuildWaitMs( 100 );
		r = startLive( sid, slowRecord );
		C.ForTest_SetHarnessBuildWaitMs( 0 );
		Check( !ok( r ) && r.get( "message" ).asString().find( "to set up" ) != std::string::npos,
		       "Q6 P1 (premise) the record is abandoned at its deadline: " + msg( r ) );
		JsonValue after;
		waitFor( [&]() { after = call( sid, "sim_live_start", flag ); return ok( after ); }, 10000 );   // the abandoned setup has ended
		call( sid, "sim_live_stop", flag );
		Check( state( "slowrec" ) == "complete frames=4" && manifest( root + "/caches/slowrec" ) == slowBefore && !slowBefore.empty(),
		       "Q6 P1 MONEY: a record abandoned at its setup deadline leaves the complete cache untouched: " + state( "slowrec" ) );
	}
	// A revoke ends a recording run like any other.
	{
		Check( ok( startLive( sid, record ) ), "Q6 (premise) a recording run" );
		ep.SetAccess( HarnessAccess::Review );
		Check( waitFor( [&]() { return C.LiveSimulationCount() == 0 && C.HarnessPlaybackOwner().empty(); }, 5000 ), "Q6 a revoke ends a recording run" );
	}
	// Review lists neither.
	{
		const std::string rsid = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const HttpResp tl = Post( ep.Port(), ep.Token(), rsid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		Check( tl.body.find( "\"sim_live_start\"" ) == std::string::npos, "Q6 Review hides sim_live_start (and so reset and record)" );
	}
	ep.DetachScene();
	S.Close();
	ep.Stop();
}

//! Doc 93 P5: what a harness's live run may keep in memory is a hard limit; the user's run has none, and a
//! harness's edit ends it only when the edit made it larger.
static void TestP5Memory( const std::string& scenePath )
{
	std::printf( "=== 13c. P5 memory: the live limit, and the user's own run ===\n" );
	const auto sleepMs = []( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); };
	const auto waitFor = [&]( const std::function<bool()>& done, int ms ) {
		for( int i = 0; i < ms / 5; ++i ) { if( done() ) return true; sleepMs( 5 ); }
		return done();
	};
	LiveScene S;
	Check( S.Open( scenePath ), "P5m the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "p5m_record" );
	opt.appVersion = "test";
	std::string err, sid;
	int id = 100;
	ep.AttachScene( S.Snapshot() );
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		sid = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const auto call = [&]( const std::string& verb, const std::string& args ) {
		JsonValue env, inner; std::string e;
		JsonParse( Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) ).body, env, e );
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		return inner;
	};
	const auto start = [&]() {
		JsonValue v;
		for( int i = 0; i < 500; ++i ) {
			v = call( "sim_live_start", "{\"simulation\":\"flag\"}" );
			if( v.get( "message" ).asString().find( "still finishing" ) == std::string::npos ) break;
			sleepMs( 20 );
		}
		return v.get( "ok" ).asBool( false );
	};
	const auto status = [&]( const char* mesh = "flag_mesh" ) {
		Implementation::LiveSimulationStatus st;
		for( int i = 0; i < 4000 && !C.GetLiveSimulationStatus( mesh, st ); ++i ) sleepMs( 1 );
		return st;
	};
	const std::string reached = "live run of `flag` stopped: it reached the 1 GiB live limit; use sim_bake";

	// `flag` stores 4 to 5 kB a frame, 1801 frames: 2 MB holds about a quarter of them.
	constexpr std::uint64_t cap = 2000000;
	C.ForTest_SetHarnessStoreBytes( cap );
	connect();
	const std::size_t act0 = C.ListAgentActivity( 0 ).size();
	Check( start(), "P5m a harness's run starts" );
	Check( C.LiveNotice( "flag" ).empty(), "P5m (premise) nothing to tell yet" );
	Check( waitFor( [&]() { return !status().playing; }, 120000 ), "P5m the run stops by itself" );
	Implementation::LiveSimulationStatus st = status();
	Check( !st.finished && st.framesPublished > 50 && st.storedBytes <= cap && st.storedBytes > cap * 9 / 10 && C.LiveSimulationCount() == 1,
	       "P5m MONEY: it stored no more than its limit: " + std::to_string( st.storedBytes ) + " bytes, " + std::to_string( st.framesPublished ) + " frames" );
	Check( C.LiveNotice( "flag" ) == reached, "P5m MONEY: the panel has the reason: " + C.LiveNotice( "flag" ) );
	{
		const auto act = C.ListAgentActivity( 0 );
		Check( act.size() == act0 + 2 && act.back().verb == "sim_live_stop" && act.back().summary == "flag: live run stopped, it reached the 1 GiB live limit" &&
		       act.back().label.compare( 0, 20, "harness:claude-code#" ) == 0, "P5m MONEY: so has the activity list: " + act.back().summary );
	}
	Check( waitFor( [&]() { Implementation::PlaybackStatus p; C.GetPlaybackStatus( p ); return !p.playing; }, 120000 ), "P5m and playback ends at the last frame it has" );
	const JsonValue seek = call( "sim_seek", "{\"time\":2.0}" );
	Check( seek.get( "liveSimulation" ).asString() == reached, "P5m MONEY: the harness's next call says it: " + JsonSerialize( seek ).substr( 0, 300 ) );
	{
		auto* mesh = dynamic_cast<Implementation::SimulatedMeshGeometry*>( S.job->GetGeometries()->GetItem( "flag_mesh" ) );
		Check( seek.get( "ok" ).asBool( false ) && C.Editor().LastSceneTime() == 2.0 && mesh && mesh->HasSource() && mesh->Source().Live() && !mesh->Hidden(),
		       "P5m what it stored can still be looked at: " + std::to_string( C.Editor().LastSceneTime() ) );
	}
	Check( !call( "sim_list", "{}" ).has( "liveSimulation" ), "P5m once" );
	Check( call( "sim_live_stop", "{\"simulation\":\"flag\"}" ).get( "ok" ).asBool( false ) && C.LiveNotice( "flag" ).empty() && C.LiveSimulationCount() == 0,
	       "P5m and the harness can end it" );

	// Taken over, before and after it reached the limit: the user's runs have none.
	for( const bool after : { false, true } ) {
		const std::string when = after ? "after" : "before";
		connect();
		Check( start(), "P5m a run to take over " + when + " the limit" );
		if( after ) Check( waitFor( [&]() { return !status().playing; }, 120000 ), "P5m (premise) it has reached it" );
		const std::uint64_t had = status().storedBytes;
		C.PlaybackPlay( 0, true );
		Check( waitFor( [&]() { return status().storedBytes > 2 * cap; }, 60000 ), "P5m MONEY: the user's play " + when + " the limit goes on past it (" +
		       std::to_string( had ) + " -> " + std::to_string( status().storedBytes ) + " bytes)" );
		ep.SetAccess( HarnessAccess::Review );
		C.PlaybackPause();
		std::string e;
		C.LiveSimulationDetachSimulation( "flag", e );
		Check( C.LiveSimulationCount() == 0 && C.LiveNotice( "flag" ).empty(), "P5m and it is theirs to end" );
	}
	C.ForTest_SetHarnessStoreBytes( SceneEditController::kHarnessRunBytes );

	// The user's own run, far over what a harness may start (its frames alone are estimated at 1.3 GB).
	{
		std::string e;
		connect();
		for( const auto& p : { std::make_pair( "vertices_u", "60" ), std::make_pair( "vertices_v", "60" ), std::make_pair( "frames", "10000" ) } )
			Check( C.ApplyAgentParamEdit( String( "flag" ), String( "" ), String( p.first ), String( p.second ), nullptr ).applied, "P5m (premise) the user's flag is large" );
		Check( !start(), "P5m (premise) too large for a harness" );
		Check( C.LiveSimulationAttachSimulation( "flag", e ), "P5m (premise) the user runs it live: " + e );
		const std::string key0 = status().cacheKey;
		call( "sim_param_set", "{\"simulation\":\"flag\",\"param\":\"gravity\",\"value\":\"0 -3 0\"}" );
		Check( waitFor( [&]() { return C.LiveSimulationCount() == 0 || status().cacheKey != key0; }, 20000 ) && C.LiveSimulationCount() == 1 && C.LiveNotice( "flag" ).empty(),
		       "P5m MONEY: a harness's edit that does not enlarge it restarts it, as before: " + C.LiveNotice( "flag" ) );
		const std::size_t act1 = C.ListAgentActivity( 0 ).size();
		const JsonValue grown = call( "sim_param_set", "{\"simulation\":\"flag\",\"param\":\"frames\",\"value\":\"20000\"}" );
		Check( waitFor( [&]() { return C.LiveSimulationCount() == 0 && !C.LiveNotice( "flag" ).empty(); }, 20000 ), "P5m one that does ends it" );
		const std::string notice = C.LiveNotice( "flag" );
		Check( notice.find( "live run of `flag` stopped: a harness's edit made it too large to restart by itself, 3600 vertices, 20000 frames: " ) == 0 &&
		       notice.find( " GiB (limit 1 GiB)" ) != std::string::npos && notice.find( "Live runs it all the same" ) != std::string::npos && notice.find( "sim_bake" ) == std::string::npos, "P5m MONEY: and the panel says why: " + notice );
		const auto act = C.ListAgentActivity( 0 );
		Check( act.size() == act1 + 2 && act.back().verb == "sim_live_stop" && act.back().summary.find( "flag: user's live run ended at 3600 vertices, 20000 frames: " ) == 0 &&
		       act.back().summary.find( " GiB (limit 1 GiB)" ) != std::string::npos, "P5m MONEY: and the activity list, sizes and all: " + act.back().summary );
		const JsonValue next = call( "sim_list", "{}" );
		Check( ( grown.has( "liveSimulation" ) ? grown : next ).get( "liveSimulation" ).asString() == notice, "P5m and the harness learns it, from that call or the next" );
		Check( C.LiveSimulationAttachSimulation( "flag", e ) && C.LiveNotice( "flag" ).empty(), "P5m Live runs it all the same: " + e );
		C.LiveSimulationDetachSimulation( "flag", e );
	}
	// The user's edit and a harness's in one restart (`slow` takes 1.5 s to set up).  400,000 frames are 1.3 GB,
	// over a harness's limit: what counts is whose edit made them so many.
	{
		const auto user = [&]( const char* param, const char* value ) {
			return C.ApplyAgentParamEdit( String( "slow" ), String( "" ), String( param ), String( value ), nullptr ).applied; };
		const auto harness = [&]( const char* param, const char* value, bool batch = false ) {
			const std::string patch = std::string( "{\"target\":\"slow\",\"param\":\"" ) + param + "\",\"value\":\"" + value + "\"}";
			return batch ? call( "propose_patches", "{\"patches\":[" + patch + "]}" ) : call( "propose_patch", patch ); };
		struct Case { const char* what; bool userFirst, userEnlarges, batch; };
		for( const Case& c : { Case{ "the user enlarges it, then a harness edits something else", true, true, false },
		                       Case{ "a harness edits something else, then the user enlarges it", false, true, false },
		                       Case{ "the user edits something else, then a harness enlarges it", true, false, false },
		                       Case{ "a harness enlarges it (in a batch), then the user edits something else", false, false, true } } ) {
			std::string e;
			connect();
			Check( user( "frames", "1801" ) && user( "gravity", "0 -9 0" ) && C.LiveSimulationAttachSimulation( "slow", e ), "P5m (premise) the user's slow run: " + e );
			const std::string key0 = status( "slow_mesh" ).cacheKey;
			const std::size_t act0 = C.ListAgentActivity( 0 ).size();
			for( const bool byUser : { c.userFirst, !c.userFirst } ) {
				const bool enlarge = byUser == c.userEnlarges;
				const char* const param = enlarge ? "frames" : "gravity";
				const char* const value = enlarge ? "400000" : "0 -2 0";
				if( byUser ) Check( user( param, value ), "P5m (premise) the user's edit" );
				else {
					const JsonValue r = harness( param, value, c.batch );
					Check( JsonSerialize( r ).find( "\"applied\":true" ) != std::string::npos, "P5m (premise) the harness's edit: " + JsonSerialize( r ).substr( 0, 200 ) );
				}
				sleepMs( 200 );   // well inside the restart the first one asked for
			}
			if( c.userEnlarges ) {
				// Two setups of 1.5 s at most; the run that stays has both edits.
				std::string key = key0;
				for( int i = 0; i < 400 && C.LiveSimulationCount() == 1; ++i ) {
					const Implementation::LiveSimulationStatus st2 = status( "slow_mesh" );
					if( st2.framesTotal == 400000 && i > 80 ) { key = st2.cacheKey; break; }
					sleepMs( 50 );
				}
				Check( C.LiveSimulationCount() == 1 && key != key0 && status( "slow_mesh" ).framesTotal == 400000 && C.LiveNotice( "slow" ).empty(),
				       std::string( "P5m MONEY: " ) + c.what + ": their run goes on: " + C.LiveNotice( "slow" ) );
			} else {
				Check( waitFor( [&]() { return C.LiveSimulationCount() == 0 && !C.LiveNotice( "slow" ).empty(); }, 20000 ) &&
				       C.LiveNotice( "slow" ).find( "a harness's edit made it too large" ) != std::string::npos && C.LiveNotice( "slow" ).find( "400000 frames" ) != std::string::npos,
				       std::string( "P5m MONEY: " ) + c.what + ": the run ends, with the reason: " + C.LiveNotice( "slow" ) );
				const auto list = C.ListAgentActivity( 0 );
				Check( list.size() > act0 && list.back().verb == "sim_live_stop" && list.back().summary.find( "400000 frames" ) != std::string::npos, "P5m and the activity list has it: " + list.back().summary );
			}
			C.LiveSimulationDetachSimulation( "slow", e );
		}
		user( "frames", "1801" );
	}
	// Their own edit that stops a run leaves the reason too.
	{
		std::string e;
		Check( C.LiveSimulationAttachSimulation( "other", e ), "P5m (premise) a run of the user's: " + e );
		const auto edit = C.ApplyAgentParamEdit( String( "other" ), String( "" ), String( "pin" ), String( "u9v9" ), nullptr );
		if( edit.applied ) Check( waitFor( [&]() { return !C.LiveNotice( "other" ).empty(); }, 10000 ), "P5m an edit that no longer configures says why: " + C.LiveNotice( "other" ) );
		C.LiveSimulationDetachSimulation( "other", e );
	}
	// Stopped and started again while a restart is set up elsewhere (1.5 s): that run is left alone.
	{
		std::string e;
		connect();
		Check( C.LiveSimulationAttachSimulation( "slow", e ), "P5m (premise) the user's slow run: " + e );
		call( "sim_param_set", "{\"simulation\":\"slow\",\"param\":\"gravity\",\"value\":\"0 -2 0\"}" );
		sleepMs( 200 );
		Check( C.LiveSimulationDetachSimulation( "slow", e ) && C.LiveSimulationAttachSimulation( "slow", e ), "P5m they stop it and start it again: " + e );
		const std::uint64_t run = status( "slow_mesh" ).id;
		sleepMs( 4000 );
		Check( run != 0 && status( "slow_mesh" ).id == run && C.LiveSimulationCount() == 1, "P5m the new run is not restarted" );
		C.LiveSimulationDetachSimulation( "slow", e );
	}
	ep.DetachScene();
	S.Close();
	ep.Stop();
}

//! Doc 93 P5: what a harness can make expensive in an application's own process.  `heavy`: cheap to set up,
//! minutes a step (the solver's iteration settings); `big`: too large to configure for a status.
static void TestP5Expensive( const std::string& dir )
{
	std::printf( "=== 13b. P5 expensive steps and large simulations do not hold the window ===\n" );
	using Clock = std::chrono::steady_clock;
	const auto msSince = []( Clock::time_point t0 ) { return std::chrono::duration<double, std::milli>( Clock::now() - t0 ).count(); };
	const auto sleepMs = []( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); };
	const auto scene = []( const std::string& size, const std::string& extra ) {
		return SceneText( "p5_marker" ) + "\ncloth_simulation\n{\n\tname heavy\n\tmode interactive\n\tvertices_u " + size + "\n\tvertices_v " + size +
			"\n\tframes 31\n\torigin -0.5 1 0.5\n\tpin u0v0\n\tpin u1v0\n" + extra + "}\n"
			"\nsimulated_mesh_geometry\n{\n\tname heavy_mesh\n\tsource heavy.surface\n\tdouble_sided TRUE\n}\n"
			"\nstandard_object\n{\n\tname heavy_obj\n\tgeometry heavy_mesh\n\tmaterial mat_diffuse\n}\n";
	};
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "p5x_record" );
	opt.appVersion = "test";
	std::string err, sid;
	int id = 100;
	const auto call = [&]( const std::string& verb, const std::string& args ) {
		JsonValue env, inner; std::string e;
		JsonParse( Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) ).body, env, e );
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		return inner;
	};
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		sid = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const std::string heavy = "{\"simulation\":\"heavy\"}";
	for( const std::string solver : { "pcg", "direct" } ) {
		const std::string path = WriteFile( dir + "/p5_heavy_" + solver + ".RISEscene", scene( "151", "\tsubsteps 1\n\tnewton_iterations 1000\n"
			"\tcg_iterations 1000000\n\tnewton_tolerance 1e-30\n\tcg_tolerance 1e-30\n\tlinear_solver " + solver + "\n" ) );
		LiveScene S;
		Check( S.Open( path ), "P5x the scene opens: " + solver );
		if( !S.job ) return;
		SceneEditController& C = *S.controller;
		ep.AttachScene( S.Snapshot() );
		connect();
		const auto inStep = [&]( const std::string& what ) {   // the run is there, and its first step is not done
			const JsonValue st = call( "sim_live_start", heavy );
			sleepMs( 400 );
			Implementation::LiveSimulationStatus ls;
			for( int i = 0; i < 2000 && !C.GetLiveSimulationStatus( "heavy_mesh", ls ); ++i ) sleepMs( 1 );
			Check( st.get( "ok" ).asBool( false ) && ls.playing && ls.framesPublished == 1, "P5x (premise) " + solver + ", inside a step: " + what + " " +
			       JsonSerialize( st ).substr( 0, 200 ) + " frames " + std::to_string( ls.framesPublished ) );
		};
		inStep( "a revoke" );
		Clock::time_point t0 = Clock::now();
		ep.SetAccess( HarnessAccess::Review );
		double ms = msSince( t0 );
		Check( ms < 1000 && C.LiveSimulationCount() == 0, "P5x a revoke took " + std::to_string( ms ) + " ms" );
		connect();
		JsonValue again;
		t0 = Clock::now();
		for( int i = 0; i < 500; ++i ) {
			again = call( "sim_live_start", heavy );
			if( again.get( "message" ).asString().find( "still finishing" ) == std::string::npos ) break;
			sleepMs( 20 );
		}
		ms = msSince( t0 );
		Check( again.get( "ok" ).asBool( false ) && ms < 5000, "P5x MONEY: the solver left its step, so a run can start again after " + std::to_string( ms ) + " ms" );
		// The user takes it over and presses Reset, then Stop.
		sleepMs( 300 );
		std::string e;
		t0 = Clock::now();
		Check( C.LiveSimulationReset( "heavy_mesh", e ), "P5x the user's Reset: " + e );
		ms = msSince( t0 );
		Check( ms < 6000, "P5x MONEY: which took " + std::to_string( ms ) + " ms" );
		C.PlaybackPlay( 0, true );
		sleepMs( 300 );
		t0 = Clock::now();
		Check( C.LiveSimulationDetach( "heavy_mesh", e ), "P5x the user's Stop: " + e );
		ms = msSince( t0 );
		Check( ms < 6000, "P5x MONEY: which took " + std::to_string( ms ) + " ms" );
		C.PlaybackPause();
		inStep( "closing the scene" );
		ep.DetachScene();
		t0 = Clock::now();
		S.Close();
		ms = msSince( t0 );
		std::printf( "    (%s: the scene closed in %.0f ms)\n", solver.c_str(), ms );
		Check( ms < 5000, "P5x MONEY: the scene closes in the middle of a step that takes minutes: " + std::to_string( ms ) + " ms" );
		ep.Stop();
	}
	// A baked simulation, a harness's live run over it, an edit that rebuilds the scene, and a render that
	// gets in just before the run is shown in the rebuilt mesh: that mesh keeps its baked cache.
	{
		const std::string path = WriteFile( dir + "/p5_baked.RISEscene", scene( "9", "\tcache caches/p5_baked\n" ) );
		std::ostringstream out, errs;
		Check( RISE::Simulation::WorkerMain( { "bake", path, "heavy" }, out, errs ) == 0, "P5x (premise) the cloth is baked: " + errs.str() );
		LiveScene S;
		Check( S.Open( path ), "P5x the scene opens: baked" );
		if( !S.job ) return;
		SceneEditController& C = *S.controller;
		const auto mesh = [&]() { return dynamic_cast<Implementation::SimulatedMeshGeometry*>( S.job->GetGeometries()->GetItem( "heavy_mesh" ) ); };
		Check( mesh() && mesh()->HasSource() && !mesh()->Source().Live(), "P5x (premise) the mesh shows its cache" );
		ep.AttachScene( S.Snapshot() );
		connect();
		Check( call( "sim_live_start", heavy ).get( "ok" ).asBool( false ) && mesh()->Source().Live(), "P5x (premise) then the live run" );
		std::atomic<bool> rendering( false ), release( false );
		std::thread render;
		S.controller->mOnConsumerAdopted = [&]() {
			if( render.joinable() ) return;
			render = std::thread( [&]() {
				C.RunPreviewRenderParked( [&]() {
					rendering.store( true );
					for( int i = 0; i < 10000 && !release.load(); ++i ) sleepMs( 2 );
				} );
			} );
			for( int i = 0; i < 5000 && !rendering.load(); ++i ) sleepMs( 2 );
		};
		const JsonValue gone = call( "remove_chunk", "{\"target\":\"heavy_obj\"}" );
		Check( gone.get( "applied" ).asBool( false ) && rendering.load(), "P5x (premise) the render got in: " + JsonSerialize( gone ).substr( 0, 200 ) );
		release.store( true );
		if( render.joinable() ) render.join();
		S.controller->mOnConsumerAdopted = std::function<void()>();
		for( int i = 0; i < 5000 && C.LiveSimulationCount() > 0; ++i ) sleepMs( 2 );
		Check( C.LiveSimulationCount() == 0 && mesh() && mesh()->HasSource() && !mesh()->Source().Live(),
		       "P5x MONEY: the run ended and the rebuilt mesh still shows its baked cache" );
		ep.DetachScene();
		S.Close();
		ep.Stop();
	}
	// 160,000 vertices: under the limits, configured once (it took 48 s), also while a revoke waits.
	{
		const std::string path = WriteFile( dir + "/p5_160k.RISEscene", scene( "400", "" ) );
		LiveScene S;
		Check( S.Open( path ), "P5x the scene opens: 160,000 vertices" );
		if( !S.job ) return;
		ep.AttachScene( S.Snapshot() );
		connect();
		std::atomic<bool> entered( false );
		ep.ForTest_SetDispatchHook( [&entered]() { entered.store( true ); } );
		JsonValue list;
		std::thread client( [&]() { list = call( "sim_list", "{}" ); } );
		for( int i = 0; i < 5000 && !entered.load(); ++i ) sleepMs( 1 );
		Clock::time_point t0 = Clock::now();
		ep.SetAccess( HarnessAccess::Review );
		const double revoke = msSince( t0 );
		client.join();
		ep.ForTest_SetDispatchHook( std::function<void()>() );
		std::vector<RISE::Simulation::SceneSimulationStatus> rows;
		std::string e;
		t0 = Clock::now();
		for( int i = 0; i < 2000 && !S.controller->GetSimulations( rows, e ); ++i ) sleepMs( 1 );
		const double panel = msSince( t0 );
		std::printf( "    (160,000 vertices: a revoke during the first sim_list %.0f ms, the panel's refresh after it %.0f ms)\n", revoke, panel );
		Check( revoke < 30000 && panel < 30000 && rows.size() == 1 && !rows[0].notEvaluated && !rows[0].expectedKey.empty(),
		       "P5x 160,000 vertices are evaluated, quickly enough: " + std::to_string( revoke ) + " / " + std::to_string( panel ) + " ms " + e );
		ep.DetachScene();
		S.Close();
		ep.Stop();
	}
	// 250,000 vertices: over the limits in which an application configures a solver for a status.
	{
		const std::string path = WriteFile( dir + "/p5_big.RISEscene", scene( "500", "" ) );
		LiveScene S;
		Check( S.Open( path ), "P5x the scene opens: big" );
		if( !S.job ) return;
		SceneEditController& C = *S.controller;
		ep.AttachScene( S.Snapshot() );
		connect();
		const std::uint64_t configured = S.job->SimulationGraph().ConfigureCount();
		std::vector<RISE::Simulation::SceneSimulationStatus> rows;
		std::string e;
		Clock::time_point t0 = Clock::now();
		for( int i = 0; i < 2000 && !C.GetSimulations( rows, e ); ++i ) sleepMs( 1 );
		double ms = msSince( t0 );
		std::printf( "    (big: the panel's refresh %.0f ms)\n", ms );
		Check( ms < 1000 && rows.size() == 1 && rows[0].notEvaluated && rows[0].error.find( "too large to evaluate here" ) == 0,
		       "P5x MONEY: the Simulations panel's refresh took " + std::to_string( ms ) + " ms: " + ( rows.empty() ? e : rows[0].error ) );
		const auto timed = [&]( const std::string& verb, const std::string& args ) {
			t0 = Clock::now();
			const JsonValue r = call( verb, args );
			ms = msSince( t0 );
			std::printf( "    (big: %s %.0f ms)\n", verb.c_str(), ms );
			Check( ms < 1500, "P5x MONEY: " + verb + " took " + std::to_string( ms ) + " ms: " + JsonSerialize( r ).substr( 0, 200 ) );
			return r;
		};
		const JsonValue list = timed( "sim_list", "{}" );
		const JsonValue& row = list.get( "simulations" ).at( 0 );
		Check( row.get( "keyStatus" ).asString() == "unknown" && row.get( "state" ).asString() == "missing" && row.get( "error" ).asString().find( "sim_bake works it out" ) != std::string::npos,
		       "P5x sim_list says why the key is unknown: " + row.get( "error" ).asString() );
		timed( "sim_status", "{}" );
		timed( "sim_param_get", "{\"simulation\":\"heavy\",\"param\":\"frames\"}" );
		const JsonValue set = timed( "sim_param_set", "{\"simulation\":\"heavy\",\"param\":\"frames\",\"value\":\"30\"}" );
		Check( set.get( "applied" ).asBool( false ), "P5x its parameters are still checked and edited" );
		Check( !timed( "render_job_start", "{\"width\":16,\"height\":16,\"samples\":1}" ).get( "ok" ).asBool( true ), "P5x a render job without its cache is refused" );
		Check( !timed( "sim_live_start", heavy ).get( "ok" ).asBool( true ), "P5x and it is too large to run live" );
		Check( S.job->SimulationGraph().ConfigureCount() == configured, "P5x no solver was configured" );
		t0 = Clock::now();
		std::thread client( [&]() { call( "sim_list", "{}" ); } );
		sleepMs( 5 );
		ep.SetAccess( HarnessAccess::Review );
		ms = msSince( t0 );
		client.join();
		std::printf( "    (big: a revoke during sim_list %.0f ms)\n", ms );
		Check( ms < 1500, "P5x MONEY: a revoke during sim_list took " + std::to_string( ms ) + " ms" );
		ep.DetachScene();
		S.Close();
		ep.Stop();
	}
}

//////////////////////////////////////////////////////////////////////
// 14. Doc 94 Q2: open_scene / new_scene / close_scene in the window
//////////////////////////////////////////////////////////////////////

//! The tool's own JSON (the text of a tools/call result).
static JsonValue ToolJson( const std::string& body )
{
	JsonValue env, inner; std::string e;
	if( !JsonParse( body, env, e ) ) return inner;
	const JsonValue& c = env.get( "result" ).get( "content" );
	if( c.isArray() && c.size() > 0 ) JsonParse( c.at( 0 ).get( "text" ).asString(), inner, e );
	return inner;
}

static std::string ToolText( const std::string& body )
{
	JsonValue env; std::string e;
	if( !JsonParse( body, env, e ) ) return std::string();
	const JsonValue& c = env.get( "result" ).get( "content" );
	return ( c.isArray() && c.size() > 0 ) ? c.at( 0 ).get( "text" ).asString() : std::string();
}

//! Stands in for the window's main thread: the endpoint's scene-request hook posts here, and an accepted
//! request is carried out the way RenderViewModel does (DetachScene, tear the scene down, load the new file,
//! AttachScene; SceneLoadFailed when it does not load).
struct Q2Host
{
	AgentHarnessEndpoint& ep;
	LiveScene*            scene = nullptr;   //!< the window's scene (owned)
	std::mutex            mu;
	std::condition_variable cv;
	std::vector<std::uint64_t> queue;
	bool                  stop = false;
	std::thread           th;
	// Policy (set by the test between calls).
	std::atomic<bool>     silent{ false };   //!< never answer
	std::atomic<int>      loadDelayMs{ 0 };  //!< how long "loading" the new file takes
	std::atomic<bool>     editorTextDirty{ false };      //!< the window's scene editor holds unapplied text
	std::atomic<bool>     editorTextUnreported{ false }; //!< the window has not reported its editor
	std::string           refusal;           //!< the window refuses (guarded by mu)
	bool                  retriable = true;
	// What happened.
	std::atomic<int>      posted{ 0 }, accepted{ 0 }, done{ 0 };
	std::vector<std::uint64_t> unanswered;   //!< ids left by `silent` (guarded by mu)
	std::vector<SceneEditController::AgentActivityEntry> closedFeed;   //!< the feed of the last scene closed
	std::atomic<bool>     closedPlaysHarness{ false };   //!< doc 94 Q4: the old scene, after the detach, before its close
	std::atomic<double>   closedTime{ -1 };

	explicit Q2Host( AgentHarnessEndpoint& e ) : ep( e )
	{
		ep.SetSceneRequestHook( [this]( std::uint64_t id ) {
			++posted;
			std::lock_guard<std::mutex> lk( mu );
			queue.push_back( id );
			cv.notify_all();
		} );
		th = std::thread( [this]() { Run(); } );
	}
	~Q2Host()
	{
		{ std::lock_guard<std::mutex> lk( mu ); stop = true; }
		cv.notify_all();
		th.join();
		ep.SetSceneRequestHook( AgentHarnessEndpoint::SceneRequestHook() );
	}
	void Run()
	{
		for( ;; ) {
			std::uint64_t id = 0;
			std::string refuse;
			{
				std::unique_lock<std::mutex> lk( mu );
				cv.wait( lk, [this]() { return stop || !queue.empty(); } );
				if( stop ) return;
				id = queue.front();
				queue.erase( queue.begin() );
				if( silent.load() ) { unanswered.push_back( id ); continue; }
				refuse = refusal;
			}
			// The window pushes its scene editor's state the moment it changes (pushHarnessEditorTextDirty); a
			// stand-in window reports "nothing unapplied" unless a test says otherwise.
			if( scene && !editorTextUnreported.load() ) scene->controller->SetHostEditorTextDirty( editorTextDirty.load() );
			AgentHarnessEndpoint::SceneRequestInfo info;
			if( !ep.DecideSceneRequest( id, refuse, retriable, info ) ) continue;
			++accepted;
			// As RenderViewModel: detach first, then tear the old scene down.
			ep.DetachScene();
			if( scene ) {
				closedPlaysHarness.store( scene->controller->HarnessPlaysTimeline() );
				closedTime.store( static_cast<double>( scene->controller->Editor().LastSceneTime() ) );
				if( info.kind == AgentHarnessEndpoint::SceneRequestKind::Close )
					closedFeed = scene->controller->ListAgentActivity( 0 );
				scene->Close();
				delete scene;
				scene = nullptr;
			}
			if( info.kind != AgentHarnessEndpoint::SceneRequestKind::Close ) {
				if( loadDelayMs.load() > 0 ) std::this_thread::sleep_for( std::chrono::milliseconds( loadDelayMs.load() ) );
				LiveScene* next = new LiveScene();
				if( next->Open( info.path, /*asTheApp=*/true ) ) { scene = next; ep.AttachScene( scene->Snapshot() ); }
				else { next->Close(); delete next; ep.SceneLoadFailed(); }
			}
			++done;
		}
	}
	bool WaitDone( int n )
	{
		for( int i = 0; i < 2000 && done.load() < n; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		return done.load() >= n;
	}
};

//! Doc 94 Q2 re-review P1: run once, between the window's read of a scene file and its load-identity record
//! (Job::ForTest_SetAfterSceneReadHook).
static std::function<void()> g_afterSceneRead;
static void AfterSceneReadTrampoline( const char* )
{
	std::function<void()> f;
	f.swap( g_afterSceneRead );
	if( f ) f();
}

static void TestQ2WindowScene( const std::string& root )
{
	std::printf( "=== 14. doc 94 Q2 open / new / close the window's scene ===\n" );
	char rp[PATH_MAX];
	const std::string canonRoot = ::realpath( root.c_str(), rp ) ? std::string( rp ) : root;
	const std::string pathA = WriteFile( root + "/a.RISEscene", SceneText( "q2_marker_a" ) );
	mkdir( ( root + "/sub" ).c_str(), 0700 );
	WriteFile( root + "/sub/b.RISEscene", SceneText( "q2_marker_b" ) );
	WriteFile( root + "/garbage.RISEscene", "this is not a scene\n" );
	WriteFile( root + "/notascene.txt", SceneText( "q2_txt" ) );
	const std::string outside = MakeDir( "q2_outside" );
	WriteFile( outside + "/o.RISEscene", SceneText( "q2_outside_marker" ) );
	( void )symlink( ( outside + "/o.RISEscene" ).c_str(), ( root + "/link.RISEscene" ).c_str() );
	( void )symlink( outside.c_str(), ( root + "/linkdir" ).c_str() );
	( void )link( ( root + "/a.RISEscene" ).c_str(), ( root + "/hard.RISEscene" ).c_str() );

	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q2_rec" );
	std::string err;
	LiveScene* first = new LiveScene();
	Check( first->Open( pathA ), "Q2 (premise) scene a opens" );
	ep.AttachScene( first->Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q2 Start(Full): " + err );
	const auto post = [&]( const std::string& sid, int id, const std::string& tool, const std::string& args ) {
		return Post( ep.Port(), ep.Token(), sid, Call( id, tool, args ) );
	};
	std::string x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;

	// --- no host hook: the verb says so (it is routable, never -32601).
	{
		HttpResp r = post( x, 2, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		Check( !HasMethodNotFound( r.body ) && !ToolJson( r.body ).get( "ok" ).asBool( true ) &&
		       ToolText( r.body ).find( "takes no scene requests" ) != std::string::npos,
		       "Q2 with no host hook open_scene is refused, not unknown: " + r.body.substr( 0, 200 ) );
	}

	Q2Host host( ep );
	host.scene = first;

	// --- the surface: listed for GuiFull, new_scene without discardUnsaved (strict arguments refuse it).
	{
		HttpResp tl = Post( ep.Port(), ep.Token(), x, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}" );
		JsonValue v; std::string e; JsonParse( tl.body, v, e );
		bool open = false, close = false, discard = true;
		const JsonValue& tools = v.get( "result" ).get( "tools" );
		for( std::size_t i = 0; i < tools.size(); ++i ) {
			const std::string n = tools.at( i ).get( "name" ).asString();
			open  = open  || n == "open_scene";
			close = close || n == "close_scene";
			if( n == "new_scene" ) discard = tools.at( i ).get( "inputSchema" ).get( "properties" ).has( "discardUnsaved" );
		}
		Check( open && close && !discard, "Q2 GuiFull lists open_scene, close_scene and new_scene without discardUnsaved" );
		HttpResp d = post( x, 4, "new_scene", "{\"path\":\"n.RISEscene\",\"discardUnsaved\":true}" );
		Check( d.body.find( "-32602" ) != std::string::npos && host.posted.load() == 0,
		       "Q2 new_scene{discardUnsaved} is -32602 under Full control, and nothing reached the window" );
	}

	// --- the jail: refused in the session, before the window is asked.
	{
		const char* const bad[][2] = {
			{ "../a.RISEscene", "a `..` component" }, { "/etc/a.txt", "an absolute path that is not a scene" },
			{ "link.RISEscene", "a symbolic link to a file outside the root" },
			{ "linkdir/o.RISEscene", "a path through a symlinked directory" },
			{ "hard.RISEscene", "a hard-linked file" }, { "notascene.txt", "a file that is not .RISEscene" },
			{ "missing.RISEscene", "a missing file" }, { "dir.RISEscene", "a directory" } };
		mkdir( ( root + "/dir.RISEscene" ).c_str(), 0700 );
		int id = 10;
		for( const auto& b : bad ) {
			HttpResp r = post( x, id++, "open_scene", std::string( "{\"path\":\"" ) + b[0] + "\"}" );
			const JsonValue j = ToolJson( r.body );
			Check( j.has( "ok" ) && !j.get( "ok" ).asBool( true ) && !j.get( "retriable" ).asBool( true ),
			       std::string( "Q2 open_scene refuses " ) + b[1] + ": " + ToolText( r.body ).substr( 0, 160 ) );
		}
		Check( host.posted.load() == 0, "Q2 no jail refusal reached the window" );
		HttpResp n = post( x, id++, "new_scene", "{\"path\":\"a.RISEscene\"}" );
		Check( !ToolJson( n.body ).get( "ok" ).asBool( true ) && ToolText( n.body ).find( "already exists" ) != std::string::npos,
		       "Q2 new_scene refuses an existing file" );
		n = post( x, id++, "new_scene", "{\"path\":\"linkdir/n.RISEscene\"}" );
		Check( !ToolJson( n.body ).get( "ok" ).asBool( true ) && !std::filesystem::exists( outside + "/n.RISEscene" ),
		       "Q2 new_scene refuses a path through a symlinked directory (nothing written outside)" );
	}

	std::string y = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;   // a second client

	// --- unsaved changes: refused, nothing discarded, nobody dropped.
	{
		HttpResp ins = post( x, 30, "insert_chunk", InsertArgs( "q2_unsaved" ) );
		Check( IsToolOk( ins.body ) && host.scene->controller->HasUnsavedChanges(), "Q2 (premise) a harness edit leaves the window unsaved" );
		HttpResp r = post( x, 31, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		const JsonValue j = ToolJson( r.body );
		Check( !j.get( "ok" ).asBool( true ) && !j.get( "retriable" ).asBool( true ) &&
		       ToolText( r.body ).find( "unsaved changes" ) != std::string::npos && ToolText( r.body ).find( "save_scene" ) != std::string::npos,
		       "Q2 MONEY: open_scene is refused while the window has unsaved changes, and says save_scene: " + ToolText( r.body ).substr( 0, 240 ) );
		for( const char* t : { "close_scene", "new_scene" } ) {
			HttpResp q = post( x, 32, t, std::string( t ) == "new_scene" ? "{\"path\":\"q2_new.RISEscene\"}" : "{}" );
			Check( !ToolJson( q.body ).get( "ok" ).asBool( true ) && ToolText( q.body ).find( "unsaved changes" ) != std::string::npos,
			       std::string( "Q2 " ) + t + " is refused while the window has unsaved changes" );
		}
		Check( !std::filesystem::exists( root + "/q2_new.RISEscene" ), "Q2 a refused new_scene wrote no file" );
		Check( host.accepted.load() == 0 && DocText( host.scene->job ).find( "q2_unsaved" ) != std::string::npos,
		       "Q2 the unsaved edit is still there; nothing was opened" );
		Check( IsToolOk( post( y, 33, "read_document", "{}" ).body ), "Q2 the other client is still connected" );
		HttpResp s = post( x, 34, "save_scene", "{}" );
		Check( ToolJson( s.body ).get( "ok" ).asBool( false ) && !host.scene->controller->HasUnsavedChanges(), "Q2 save_scene clears it" );
	}

	// --- unsaved text in the scene editor: the SAME definition app_state reports (SceneEditController::UnsavedReasons).
	{
		host.scene->controller->SetHostEditorTextDirty( true );
		host.editorTextDirty = true;
		const JsonValue as = ToolJson( post( x, 35, "app_state", "{}" ).body );
		HttpResp r = post( x, 36, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		Check( as.get( "scene" ).get( "unsavedChanges" ).asBool( false ) &&
		       JsonSerialize( as.get( "scene" ).get( "unsavedReasons" ) ) == "[\"editorText\"]" &&
		       !ToolJson( r.body ).get( "ok" ).asBool( true ) && !ToolJson( r.body ).get( "retriable" ).asBool( true ) &&
		       ToolText( r.body ).find( "scene editor" ) != std::string::npos,
		       "Q1+Q2 unapplied editor text: app_state says unsavedReasons [editorText], and open_scene is refused for it: " +
		       ToolText( r.body ).substr( 0, 240 ) );
		host.editorTextDirty = false;
		host.scene->controller->SetHostEditorTextDirty( false );
	}

	// --- the window refuses (a dialog, say): retriable, nothing changes.
	{
		{ std::lock_guard<std::mutex> lk( host.mu ); host.refusal = "the user is in a dialog"; }
		HttpResp r = post( x, 40, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		Check( !ToolJson( r.body ).get( "ok" ).asBool( true ) && ToolJson( r.body ).get( "retriable" ).asBool( false ) &&
		       ToolText( r.body ).find( "dialog" ) != std::string::npos, "Q2 the window's own refusal is passed on, retriable" );
		{ std::lock_guard<std::mutex> lk( host.mu ); host.refusal.clear(); }
	}

	// --- a gesture (an open transaction): retriable.
	{
		Check( host.scene->controller->BeginTransaction(), "Q2 (premise) a transaction opens" );
		HttpResp r = post( x, 41, "close_scene", "{}" );
		Check( !ToolJson( r.body ).get( "ok" ).asBool( true ) && ToolJson( r.body ).get( "retriable" ).asBool( false ) &&
		       ToolText( r.body ).find( "middle of an edit" ) != std::string::npos,
		       "Q2 refused (retriable) while the user is in the middle of an edit: " + ToolText( r.body ).substr( 0, 200 ) );
		host.scene->controller->EndTransaction();
		Check( host.accepted.load() == 0, "Q2 still nothing accepted" );
	}

	// --- the bounded wait: a window that never answers; then the late decision does nothing.
	{
		host.silent = true;
		ep.ForTest_SetSceneRequestWaitMs( 300 );
		const auto t0 = std::chrono::steady_clock::now();
		HttpResp r = post( x, 42, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		Check( !ToolJson( r.body ).get( "ok" ).asBool( true ) && ToolJson( r.body ).get( "retriable" ).asBool( false ) &&
		       ToolText( r.body ).find( "did not take the request" ) != std::string::npos && ms < 3000,
		       "Q2 an unanswered request is refused after the bounded wait (" + std::to_string( (int)ms ) + " ms)" );
		std::uint64_t late = 0;
		{ std::lock_guard<std::mutex> lk( host.mu ); if( !host.unanswered.empty() ) late = host.unanswered.back(); }
		AgentHarnessEndpoint::SceneRequestInfo info;
		Check( late != 0 && !ep.DecideSceneRequest( late, std::string(), false, info ),
		       "Q2 the window's late decision on an abandoned request does nothing" );
		host.silent = false;
		ep.ForTest_SetSceneRequestWaitMs( 20000 );
	}

	// --- review P3: while a host-thread entry that takes the session lock runs, a new request is refused at
	//     once (it never starts waiting, so that entry never waits behind it).
	{
		host.silent = true;
		ep.ForTest_SetSceneRequestWaitMs( 3000 );
		const int posted0 = host.posted.load();
		ep.ForTest_BlockSceneRequests( true );
		const auto t0 = std::chrono::steady_clock::now();
		HttpResp r = post( x, 44, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		ep.ForTest_BlockSceneRequests( false );
		Check( ms < 1000 && host.posted.load() == posted0 && ToolJson( r.body ).get( "retriable" ).asBool( false ) &&
		       ToolText( r.body ).find( "a test holds the block" ) != std::string::npos,
		       "Q2 review P3: a request while a host-thread entry holds the block is refused at once (" +
		       std::to_string( (int)ms ) + " ms) and never reaches the window: " + ToolText( r.body ).substr( 0, 160 ) );
		host.silent = false;
		ep.ForTest_SetSceneRequestWaitMs( 20000 );
	}

	// --- a host-thread entry abandons a waiting request first: no wait behind it.
	{
		host.silent = true;
		const int posted0 = host.posted.load();
		HttpResp r;
		std::thread client( [&]() { r = post( x, 43, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" ); } );
		for( int i = 0; i < 400 && host.posted.load() <= posted0; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
		const auto t0 = std::chrono::steady_clock::now();
		ep.SetAccess( HarnessAccess::Review );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		client.join();
		Check( ms < 2000 && ToolText( r.body ).find( "harness access changed" ) != std::string::npos,
		       "Q2 an access change abandons the waiting request at once (" + std::to_string( (int)ms ) + " ms, not the 20 s wait): " +
		       r.body.substr( 0, 200 ) );
		host.silent = false;
		ep.SetAccess( HarnessAccess::Full );
		x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		y = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		ep.ForTest_SetSceneRequestWaitMs( 5000 );
	}

	// --- open: the calling session goes on on the new scene; the other is dropped; nothing stale applies.
	{
		JsonValue doc = ToolJson( post( x, 50, "read_document", "{}" ).body );
		const JsonValue hvA = doc.get( "headVersion" );
		JsonValue ticket = ToolJson( post( x, 51, "light_scene", "{}" ).body );
		Check( ticket.get( "needsCompletion" ).asBool( false ) && !ticket.get( "ticket" ).asString().empty(),
		       "Q2 (premise) a hand-off ticket on scene a" );
		AgentDiscoveryRecord rec0; std::string why;
		ReadDiscoveryRecordFile( ep.RecordPath(), rec0, why );
		const std::size_t accepted0 = host.accepted.load();
		// Doc 94 Q4: the asking session moved the old scene's playhead; the switch gives it back first.
		Check( host.scene->controller->PlaybackSeek( 0.25 ), "Q2+Q4 (premise) the user's playhead on scene a at 0.25" );
		const JsonValue sk = ToolJson( post( x, 57, "timeline", "{\"action\":\"seek\",\"time\":0.75}" ).body );
		Check( sk.get( "ok" ).asBool( false ) && sk.get( "restoreTime" ).asNumber( -1 ) == 0.25, "Q2+Q4 (premise) the harness seeks scene a to 0.75: " + JsonSerialize( sk ).substr( 0, 200 ) );
		HttpResp r = post( x, 52, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		const JsonValue j = ToolJson( r.body );
		Check( j.get( "ok" ).asBool( false ) && j.get( "status" ).asString() == "opened" &&
		       j.get( "path" ).asString() == canonRoot + "/sub/b.RISEscene",
		       "Q2 open_scene is accepted: " + ToolText( r.body ).substr( 0, 240 ) );
		Check( host.WaitDone( (int)accepted0 + 1 ) && host.scene && host.scene->path == canonRoot + "/sub/b.RISEscene",
		       "Q2 the window opened sub/b" );
		Check( host.closedTime.load() == 0.25 && !host.closedPlaysHarness.load(),
		       "Q2+Q4 MONEY: the switch ended the kept session's hold on the old scene: its playhead was back at the user's 0.25 (" +
		       std::to_string( host.closedTime.load() ) + ") before it closed" );
		const JsonValue tb = ToolJson( post( x, 58, "timeline", "{\"action\":\"stop\"}" ).body );
		Check( tb.get( "ok" ).asBool( false ) && !tb.get( "changed" ).asBool( true ) && !tb.has( "restoreTime" ),
		       "Q2+Q4 on the new scene the session holds nothing of the old one's: " + JsonSerialize( tb ).substr( 0, 200 ) );
		HttpResp rd = post( x, 53, "read_document", "{}" );
		Check( rd.status == 200 && IsToolOk( rd.body ) && rd.body.find( "q2_marker_b" ) != std::string::npos,
		       "Q2 MONEY: the SAME session id reads the new scene: " + rd.body.substr( 0, 160 ) );
		const JsonValue hvB = ToolJson( rd.body ).get( "headVersion" );
		Check( JsonSerialize( hvB ) != JsonSerialize( hvA ), "Q2 the new scene has another headVersion" );
		Check( j.has( "headVersion" ) && JsonSerialize( j.get( "headVersion" ) ) == JsonSerialize( hvB ),
		       "Q2 MONEY: the open_scene answer waited for the load and carries the new scene's headVersion (" +
		       JsonSerialize( j.get( "headVersion" ) ) + " vs " + JsonSerialize( hvB ) + ")" );
		Check( post( y, 54, "read_document", "{}" ).status == 404, "Q2 the other client's session was dropped (404: re-initialize)" );
		HttpResp stale = post( x, 55, "propose_patch",
			"{\"target\":\"pnt_albedo\",\"param\":\"color\",\"value\":\"0.1 0.1 0.1\",\"baseHeadVersion\":" + JsonSerialize( hvA ) + "}" );
		Check( ToolJson( stale.body ).get( "status" ).asString() == "conflict" &&
		       DocText( host.scene->job ).find( "0.1 0.1 0.1" ) == std::string::npos,
		       "Q2 a baseHeadVersion from the old scene is a conflict on the new one: " + ToolText( stale.body ).substr( 0, 160 ) );
		HttpResp t = post( x, 56, "light_scene", "{\"ticket\":\"" + ticket.get( "ticket" ).asString() + "\",\"completion\":\"rect_light\\n{\\n\\tname q2_l\\n}\\n\"}" );
		Check( ToolText( t.body ).find( "unknown_ticket" ) != std::string::npos && DocText( host.scene->job ).find( "q2_l" ) == std::string::npos,
		       "Q2 a hand-off ticket from the old scene is refused (unknown_ticket): " + ToolText( t.body ).substr( 0, 160 ) );
		// Doc 94 Q1 merge: app_state reports the scene Q2 opened, and that the window has not published its part yet.
		{
			const JsonValue as = ToolJson( post( x, 59, "app_state", "{}" ).body );
			bool notYet = false;
			for( std::size_t i = 0; i < as.get( "unavailable" ).size(); ++i )
				notYet = notYet || as.get( "unavailable" ).at( i ).asString().find( "has not published" ) != std::string::npos;
			Check( as.get( "scene" ).get( "path" ).asString() == canonRoot + "/sub/b.RISEscene" && notYet &&
			       JsonSerialize( as.get( "scene" ).get( "headVersion" ) ) == JsonSerialize( hvB ),
			       "Q1+Q2 app_state reports the opened scene (path, headVersion) and that the window has not published "
			       "for it yet: " + JsonSerialize( as ).substr( 0, 300 ) );
			const JsonValue u = ToolJson( post( x, 59, "undo", "{}" ).body );
			Check( !u.get( "ok" ).asBool( true ) && u.get( "reason" ).asString() == "nothing_to_undo" &&
			       DocText( host.scene->job ).find( "q2_marker_b" ) != std::string::npos,
			       "Q1+Q3 undo after an open refuses cleanly: the old scene's history went with it: " + JsonSerialize( u ).substr( 0, 200 ) );
		}
		const std::vector<SceneEditController::AgentActivityEntry> act = host.scene->controller->ListAgentActivity( 0 );
		Check( !act.empty() && act.front().verb == "open_scene" && act.front().summary == "sub/b.RISEscene" &&
		       act.front().label.compare( 0, 20, "harness:claude-code#" ) == 0,
		       "Q2 the Harness activity list of the new scene shows the open_scene" );
		AgentDiscoveryRecord rec1;
		ReadDiscoveryRecordFile( ep.RecordPath(), rec1, why );
		Check( rec1.generation > rec0.generation && rec1.scene == canonRoot + "/sub/b.RISEscene",
		       "Q2 the record names the new scene (other clients re-attach)" );
		// The root stays the user's: a copy lands at the root, and the parent scene can be opened again.
		HttpResp c = post( x, 57, "save_scene", "{\"copyTo\":\"q2_copy.RISEscene\"}" );
		Check( ToolJson( c.body ).get( "path" ).asString() == canonRoot + "/q2_copy.RISEscene",
		       "Q2 the root did not narrow to sub/: copyTo lands at the root: " + ToolText( c.body ).substr( 0, 200 ) );
	}
	{
		const std::size_t accepted0 = host.accepted.load();
		HttpResp r = post( x, 60, "open_scene", "{\"path\":\"a.RISEscene\"}" );
		Check( ToolJson( r.body ).get( "ok" ).asBool( false ) && host.WaitDone( (int)accepted0 + 1 ) &&
		       IsToolOk( post( x, 61, "read_document", "{}" ).body ) && host.scene && host.scene->path == canonRoot + "/a.RISEscene",
		       "Q2 MONEY: back to the parent folder's scene (the jail is the user's root, not the harness-opened scene's folder)" );
	}

	// --- new_scene in the window.
	{
		const std::size_t accepted0 = host.accepted.load();
		HttpResp r = post( x, 70, "new_scene", "{\"path\":\"made/q2_new.RISEscene\"}" );
		Check( ToolJson( r.body ).get( "ok" ).asBool( false ) && ToolJson( r.body ).get( "status" ).asString() == "created" &&
		       host.WaitDone( (int)accepted0 + 1 ) && std::filesystem::exists( root + "/made/q2_new.RISEscene" ),
		       "Q2 new_scene creates the file and the window opens it: " + ToolText( r.body ).substr( 0, 200 ) );
		HttpResp rd = post( x, 71, "read_document", "{}" );
		Check( IsToolOk( rd.body ) && rd.body.find( "pinhole_camera" ) != std::string::npos && rd.body.find( "q2_marker" ) == std::string::npos,
		       "Q2 the session reads the new starter scene" );
		Check( host.scene && host.scene->controller->ListAgentActivity( 0 ).front().verb == "new_scene", "Q2 the activity list shows new_scene" );
	}

	// --- a file that does not load: the session is told, and the window has no scene.
	{
		const std::size_t accepted0 = host.accepted.load();
		HttpResp r = post( x, 75, "open_scene", "{\"path\":\"garbage.RISEscene\"}" );
		Check( host.WaitDone( (int)accepted0 + 1 ) && !host.scene, "Q2 (premise) the window accepted the unloadable file and failed to load it" );
		Check( !ToolJson( r.body ).get( "ok" ).asBool( true ) && ToolJson( r.body ).get( "status" ).asString() == "load_failed",
		       "Q2 the open_scene answer is the load error (it waited for the load): " + ToolText( r.body ).substr( 0, 200 ) );
		HttpResp rd = post( x, 76, "read_document", "{}" );
		Check( rd.status == 200 && IsToolError( rd.body ) && rd.body.find( "could not load" ) != std::string::npos,
		       "Q2 the kept session says the load failed: " + rd.body.substr( 0, 200 ) );
		// The user opens a scene again (a user attach: its folder is the root).
		LiveScene* user = new LiveScene();
		user->Open( pathA );
		host.scene = user;
		ep.AttachScene( user->Snapshot() );
		x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	}

	// --- close_scene.
	{
		const std::size_t accepted0 = host.accepted.load();
		HttpResp r = post( x, 80, "close_scene", "{}" );
		Check( ToolJson( r.body ).get( "ok" ).asBool( false ) && ToolJson( r.body ).get( "status" ).asString() == "closed" &&
		       host.WaitDone( (int)accepted0 + 1 ) && !host.scene,
		       "Q2 close_scene clears the window: " + ToolText( r.body ).substr( 0, 200 ) );
		bool listed = false;
		for( const auto& e : host.closedFeed ) listed = listed || ( e.verb == "close_scene" );
		Check( listed, "Q2 the closed scene's activity list shows close_scene" );
		HttpResp rd = post( x, 81, "read_document", "{}" );
		Check( rd.status == 200 && IsToolError( rd.body ) && rd.body.find( "close_scene closed" ) != std::string::npos,
		       "Q2 the same session answers that the scene was closed" );
		// Follow-up ruling 2: the empty window still takes open_scene, rooted at the last pinned folder.
		{
			const JsonValue as = ToolJson( post( x, 82, "app_state", "{}" ).body );
			Check( as.get( "ok" ).asBool( false ) && !as.get( "scene" ).get( "open" ).asBool( true ) &&
			       as.get( "scene" ).get( "path" ).asString().empty() && as.get( "canOpen" ).asBool( false ) &&
			       as.get( "projectRoot" ).asString() == canonRoot && !as.get( "window" ).get( "available" ).asBool( true ),
			       "Q1+Q2 app_state in the emptied window: no scene, the root open_scene would use, canOpen: " +
			       JsonSerialize( as ).substr( 0, 300 ) );
			HttpResp lg = post( x, 82, "read_log", "{}" );
			Check( IsToolOk( lg.body ) && ToolJson( lg.body ).has( "lines" ), "Q1+Q2 read_log answers in the emptied window" );
			HttpResp un = post( x, 82, "undo", "{}" );
			Check( IsToolError( un.body ) && un.body.find( "close_scene closed" ) != std::string::npos,
			       "Q1+Q3 undo in the emptied window answers that the scene was closed" );
			// Doc 94 Q4: listed, so routable; like undo it says there is no scene (no playhead to move).
			HttpResp tq = post( x, 82, "timeline", "{\"action\":\"seek\",\"time\":1}" );
			Check( !HasMethodNotFound( tq.body ) && IsToolError( tq.body ) && tq.body.find( "close_scene closed" ) != std::string::npos,
			       "Q2+Q4 timeline in the emptied window is routable and answers that the scene was closed: " + tq.body.substr( 0, 200 ) );
		}
		HttpResp sk = post( x, 82, "read_skill", "{\"name\":\"tool:open_scene\"}" );
		Check( IsToolOk( sk.body ) && sk.body.find( "# open_scene" ) != std::string::npos, "Q2 an empty window still serves read_skill" );
		HttpResp cl = post( x, 83, "close_scene", "{}" );
		Check( !ToolJson( cl.body ).get( "ok" ).asBool( true ) || IsToolError( cl.body ), "Q2 close_scene in an empty window is refused" );
		const std::size_t accepted1 = host.accepted.load();
		HttpResp op = post( x, 84, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		Check( ToolJson( op.body ).get( "status" ).asString() == "opened" && host.WaitDone( (int)accepted1 + 1 ) &&
		       host.scene && host.scene->path == canonRoot + "/sub/b.RISEscene" &&
		       post( x, 85, "read_document", "{}" ).body.find( "q2_marker_b" ) != std::string::npos,
		       "Q2 MONEY: after its own close_scene the same session opens a scene into the empty window: " + ToolText( op.body ).substr( 0, 200 ) );
		// The user's own Clear Scene (a user detach): a NEW client can open into the empty window, same root.
		ep.DetachScene();
		if( host.scene ) { host.scene->Close(); delete host.scene; host.scene = nullptr; }
		const std::string z = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const std::size_t accepted2 = host.accepted.load();
		HttpResp nz = post( z, 86, "new_scene", "{\"path\":\"made/q2_empty.RISEscene\"}" );
		Check( ToolJson( nz.body ).get( "status" ).asString() == "created" && ToolJson( nz.body ).has( "headVersion" ) &&
		       host.WaitDone( (int)accepted2 + 1 ) && host.scene && host.scene->path == canonRoot + "/made/q2_empty.RISEscene",
		       "Q2 MONEY: after the user's Clear Scene a client creates a scene in the empty window (root kept): " + ToolText( nz.body ).substr( 0, 200 ) );
		x = z;
	}

	// --- the load wait: bounded ("opening" when it runs out), and cut short by an access change.
	{
		ep.ForTest_SetSceneLoadWaitMs( 300 );
		host.loadDelayMs = 1500;
		const std::size_t accepted0 = host.accepted.load();
		const auto t0 = std::chrono::steady_clock::now();
		HttpResp r = post( x, 87, "open_scene", "{\"path\":\"a.RISEscene\"}" );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		Check( ToolJson( r.body ).get( "ok" ).asBool( false ) && ToolJson( r.body ).get( "status" ).asString() == "opening" &&
		       ToolText( r.body ).find( "app_state" ) != std::string::npos && ms < 1400,
		       "Q2 a load that outlasts the wait answers status opening and says to poll app_state (" + std::to_string( (int)ms ) + " ms): " +
		       ToolText( r.body ).substr( 0, 200 ) );
		Check( host.WaitDone( (int)accepted0 + 1 ) && post( x, 88, "read_document", "{}" ).body.find( "q2_marker_a" ) != std::string::npos,
		       "Q2 ... and the session reads the scene once it has loaded" );
		ep.ForTest_SetSceneLoadWaitMs( 30000 );
		host.loadDelayMs = 4000;
		const std::size_t accepted1 = host.accepted.load();
		HttpResp w;
		std::thread client( [&]() { w = post( x, 89, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" ); } );
		for( int i = 0; i < 400 && host.accepted.load() <= (int)accepted1; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
		const auto t1 = std::chrono::steady_clock::now();
		ep.SetAccess( HarnessAccess::Review );
		client.join();
		const double cut = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t1 ).count();
		Check( cut < 2000 && ToolJson( w.body ).get( "status" ).asString() == "opening" &&
		       ToolText( w.body ).find( "harness access changed" ) != std::string::npos,
		       "Q2 MONEY: an access change ends the load wait at once (" + std::to_string( (int)cut ) + " ms, not the 30 s wait): " +
		       ToolText( w.body ).substr( 0, 200 ) );
		host.WaitDone( (int)accepted1 + 1 );
		host.loadDelayMs = 0;
		ep.SetAccess( HarnessAccess::Full );
		x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	}

	// --- Review P1-1: a folder swapped for a symlink while the window loads.  The window loads a file outside the
	//     root; the arrival is checked against what the jail checked, and fails closed (no session on it; the
	//     user's root unchanged).  Both orders: the swap during the load, and with a cancel of the request between.
	{
		const std::string outsideDir = MakeDir( "q2_swap_outside" );
		WriteFile( outsideDir + "/b.RISEscene", SceneText( "q2_swapped_outside" ) );
		const auto swapIn = [&]() {
			( void )std::rename( ( root + "/sub" ).c_str(), ( root + "/sub_real" ).c_str() );
			( void )symlink( outsideDir.c_str(), ( root + "/sub" ).c_str() );
		};
		const auto swapOut = [&]() {
			( void )unlink( ( root + "/sub" ).c_str() );
			( void )std::rename( ( root + "/sub_real" ).c_str(), ( root + "/sub" ).c_str() );
		};
		for( int order = 0; order < 2; ++order ) {
			const char* tag = order == 0 ? "swap during the load" : "swap after a cancel";
			host.loadDelayMs = 400;
			const std::size_t accepted0 = host.accepted.load();
			HttpResp w;
			std::thread client( [&]() { w = post( x, 95 + order, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" ); } );
			for( int i = 0; i < 400 && host.accepted.load() <= (int)accepted0; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
			if( order == 1 ) ep.SetAccess( HarnessAccess::Review );   // the request is cancelled; the window still loads
			swapIn();
			client.join();
			Check( host.WaitDone( (int)accepted0 + 1 ) && host.scene &&
			       DocText( host.scene->job ).find( "q2_swapped_outside" ) != std::string::npos,
			       std::string( "Q2 P1-1 (premise, " ) + tag + ") the window loaded the file outside the root" );
			if( order == 0 )
				Check( !ToolJson( w.body ).get( "ok" ).asBool( true ) && ToolJson( w.body ).get( "status" ).asString() == "load_failed" &&
				       ToolText( w.body ).find( "not the file that was checked" ) != std::string::npos,
				       std::string( "Q2 P1-1 (" ) + tag + ") the open_scene answer says the loaded file is not the checked one: " +
				       ToolText( w.body ).substr( 0, 200 ) );
			if( order == 1 ) {
				ep.SetAccess( HarnessAccess::Full );
				x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
			}
			HttpResp rd = post( x, 97, "read_document", "{}" );
			Check( IsToolError( rd.body ) && rd.body.find( "q2_swapped_outside" ) == std::string::npos &&
			       rd.body.find( "no harness session works on the scene" ) != std::string::npos,
			       std::string( "Q2 P1-1 MONEY (" ) + tag + "): no session reads the outside file: " + rd.body.substr( 0, 200 ) );
			HttpResp cp = post( x, 98, "save_scene", "{\"copyTo\":\"q2_swap_copy.RISEscene\"}" );
			Check( !IsToolOk( cp.body ) && !std::filesystem::exists( outsideDir + "/q2_swap_copy.RISEscene" ) &&
			       !std::filesystem::exists( root + "/q2_swap_copy.RISEscene" ),
			       std::string( "Q2 P1-1 MONEY (" ) + tag + "): nothing can be saved from it, inside the root or out" );
			// The user's root is unchanged: `b.RISEscene` (which exists only in the outside folder) is not under it,
			// and a.RISEscene, at the root, opens.
			HttpResp nb = post( x, 99, "open_scene", "{\"path\":\"b.RISEscene\"}" );
			Check( !ToolJson( nb.body ).get( "ok" ).asBool( true ) && ToolText( nb.body ).find( "does not exist" ) != std::string::npos,
			       std::string( "Q2 P1-1 MONEY (" ) + tag + "): the root did not move to the outside folder: " + ToolText( nb.body ).substr( 0, 200 ) );
			swapOut();
			host.loadDelayMs = 0;
			const std::size_t accepted1 = host.accepted.load();
			HttpResp na = post( x, 100, "open_scene", "{\"path\":\"a.RISEscene\"}" );
			Check( ToolJson( na.body ).get( "status" ).asString() == "opened" && host.WaitDone( (int)accepted1 + 1 ) &&
			       post( x, 101, "read_document", "{}" ).body.find( "q2_marker_a" ) != std::string::npos,
			       std::string( "Q2 P1-1 (" ) + tag + ") the session opens a checked scene again under the unchanged root" );
		}

		// Re-review P1: the folder put back after the window read the outside file and BEFORE it recorded what it
		// read.  A second stat by path would then name the checked file; the identity now comes from the descriptor
		// the bytes were read through.  Deterministic: the swap-back runs in Job's after-read hook.
		{
			Job::ForTest_SetAfterSceneReadHook( &AfterSceneReadTrampoline );
			g_afterSceneRead = [&]() { swapOut(); };
			host.loadDelayMs = 300;
			const std::size_t accepted0 = host.accepted.load();
			HttpResp w;
			std::thread client( [&]() { w = post( x, 102, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" ); } );
			for( int i = 0; i < 400 && host.accepted.load() <= (int)accepted0; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
			swapIn();   // after the jail's check, before the window reads
			client.join();
			host.loadDelayMs = 0;
			Job::ForTest_SetAfterSceneReadHook( nullptr );
			g_afterSceneRead = nullptr;
			Check( host.WaitDone( (int)accepted0 + 1 ) && host.scene &&
			       DocText( host.scene->job ).find( "q2_swapped_outside" ) != std::string::npos &&
			       std::filesystem::is_directory( root + "/sub" ) && !std::filesystem::is_symlink( root + "/sub" ),
			       "Q2 re-review P1 (premise, swap put back after the read) the window read the outside file, and the folder is back" );
			Check( !ToolJson( w.body ).get( "ok" ).asBool( true ) && ToolJson( w.body ).get( "status" ).asString() == "load_failed",
			       "Q2 re-review P1 MONEY (swap put back after the read): the load identity is the file READ, so the arrival "
			       "check fails closed: " + ToolText( w.body ).substr( 0, 200 ) );
			HttpResp rd = post( x, 103, "read_document", "{}" );
			Check( IsToolError( rd.body ) && rd.body.find( "q2_swapped_outside" ) == std::string::npos,
			       "Q2 re-review P1 MONEY (swap put back after the read): no session reads the outside content" );
			HttpResp cp = post( x, 104, "save_scene", "{\"copyTo\":\"q2_swapback_copy.RISEscene\"}" );
			Check( !IsToolOk( cp.body ) && !std::filesystem::exists( root + "/q2_swapback_copy.RISEscene" ),
			       "Q2 re-review P1 MONEY (swap put back after the read): nothing of it is saved inside the root" );
			swapOut();
			const std::size_t accepted1 = host.accepted.load();
			HttpResp na = post( x, 105, "open_scene", "{\"path\":\"a.RISEscene\"}" );
			Check( ToolJson( na.body ).get( "status" ).asString() == "opened" && host.WaitDone( (int)accepted1 + 1 ),
			       "Q2 re-review P1 (swap put back after the read) a checked scene opens again" );
		}

		// Re-review P1, the reviewer's FIFO variant: the swapped-in leaf is a FIFO.  A reader by path would block on
		// it until the attacker had written the outside scene and put the folder back; the load now opens without
		// blocking, sees a FIFO through the descriptor and refuses to read it.  (A writer thread plays the attacker:
		// it writes the outside scene once a reader is there, puts the folder back, then closes.)
		{
			const std::string fifoDir = MakeDir( "q2_fifo_outside" );
			( void )mkfifo( ( fifoDir + "/b.RISEscene" ).c_str(), 0600 );
			const auto fifoIn = [&]() {
				( void )std::rename( ( root + "/sub" ).c_str(), ( root + "/sub_real" ).c_str() );
				( void )symlink( fifoDir.c_str(), ( root + "/sub" ).c_str() );
			};
			std::signal( SIGPIPE, SIG_IGN );
			host.loadDelayMs = 300;
			const std::size_t accepted0 = host.accepted.load();
			HttpResp w;
			std::thread client( [&]() { w = post( x, 106, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" ); } );
			for( int i = 0; i < 400 && host.accepted.load() <= (int)accepted0; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
			fifoIn();
			std::thread attacker( [&]() {
				const std::string outsideText = SceneText( "q2_fifo_outside_marker" );
				for( int i = 0; i < 1500; ++i ) {
					const int fd = ::open( ( fifoDir + "/b.RISEscene" ).c_str(), O_WRONLY | O_NONBLOCK );
					if( fd < 0 ) { std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); continue; }
					( void )!::write( fd, outsideText.data(), outsideText.size() );
					swapOut();
					::close( fd );
					return;
				}
				swapOut();   // no reader ever came: just put the folder back
			} );
			client.join();
			attacker.join();
			host.loadDelayMs = 0;
			Check( host.WaitDone( (int)accepted0 + 1 ) &&
			       !ToolJson( w.body ).get( "ok" ).asBool( true ) && ToolJson( w.body ).get( "status" ).asString() == "load_failed",
			       "Q2 re-review P1 MONEY (FIFO leaf): the window refuses to read a FIFO, so nothing loads: " + ToolText( w.body ).substr( 0, 200 ) );
			HttpResp rd = post( x, 107, "read_document", "{}" );
			Check( !( IsToolOk( rd.body ) && rd.body.find( "q2_fifo_outside_marker" ) != std::string::npos ),
			       "Q2 re-review P1 MONEY (FIFO leaf): no session reads what the FIFO carried" );
			swapOut();
			const std::size_t accepted1 = host.accepted.load();
			HttpResp na = post( x, 108, "open_scene", "{\"path\":\"a.RISEscene\"}" );
			Check( ToolJson( na.body ).get( "status" ).asString() == "opened" && host.WaitDone( (int)accepted1 + 1 ),
			       "Q2 re-review P1 (FIFO leaf) a checked scene opens again" );
			std::error_code fec;
			std::filesystem::remove_all( fifoDir, fec );
		}
		std::error_code sec;
		std::filesystem::remove_all( outsideDir, sec );
	}

	// --- Revoke after an open: the window keeps what it shows; the next grant has no root on it.
	{
		LiveScene* user = new LiveScene();
		user->Open( pathA );
		host.scene = user;
		ep.AttachScene( user->Snapshot() );
		x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		// A window that has not reported its scene editor for this scene yet: RISE cannot tell, so it waits.
		host.editorTextUnreported = true;
		HttpResp unk = post( x, 89, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		host.editorTextUnreported = false;
		Check( !ToolJson( unk.body ).get( "ok" ).asBool( true ) && ToolJson( unk.body ).get( "retriable" ).asBool( false ) &&
		       ToolText( unk.body ).find( "has not reported its scene editor" ) != std::string::npos,
		       "Q1+Q2 an editor the window has not reported yet refuses, retriable: " + ToolText( unk.body ).substr( 0, 200 ) );
		const std::size_t accepted0 = host.accepted.load();
		HttpResp r = post( x, 90, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" );
		Check( ToolJson( r.body ).get( "ok" ).asBool( false ) && host.WaitDone( (int)accepted0 + 1 ), "Q2 (premise) opened sub/b" );
		// A Revoke during a load answers the waiting call at once.
		host.loadDelayMs = 3000;
		const std::size_t accepted1 = host.accepted.load();
		HttpResp w;
		std::thread client( [&]() { w = post( x, 92, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" ); } );
		for( int i = 0; i < 400 && host.accepted.load() <= (int)accepted1; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
		const auto t1 = std::chrono::steady_clock::now();
		ep.Stop();
		const double cut = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t1 ).count();
		client.join();
		Check( cut < 2000 && ToolText( w.body ).find( "turned off" ) != std::string::npos,
		       "Q2 MONEY: Revoke during a load returns at once and answers the waiting call (" + std::to_string( (int)cut ) + " ms): " +
		       ToolText( w.body ).substr( 0, 160 ) );
		host.WaitDone( (int)accepted1 + 1 );
		host.loadDelayMs = 0;
		Check( host.scene && host.scene->path == canonRoot + "/sub/b.RISEscene", "Q2 Revoke does not reopen the old scene" );
		Check( ep.Start( HarnessAccess::Full, opt, err ), "Q2 Full again" );
		x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		HttpResp back = post( x, 91, "open_scene", "{\"path\":\"a.RISEscene\"}" );
		Check( !ToolJson( back.body ).get( "ok" ).asBool( true ) && ToolText( back.body ).find( "no project root" ) != std::string::npos,
		       "Q2 review P1-1: after a Revoke a harness-opened scene has NO root (never its own folder): " +
		       ToolText( back.body ).substr( 0, 200 ) );
		HttpResp cp = post( x, 94, "save_scene", "{\"copyTo\":\"q2_after_revoke.RISEscene\"}" );
		Check( !ToolJson( cp.body ).get( "ok" ).asBool( true ) && !std::filesystem::exists( root + "/sub/q2_after_revoke.RISEscene" ),
		       "Q2 review P1-1: ... and nothing can be written beside it" );
		// Revoke clears the pin: an empty window after a Revoke has no root until the user opens a scene.
		ep.DetachScene();
		if( host.scene ) { host.scene->Close(); delete host.scene; host.scene = nullptr; }
		ep.Stop();
		Check( ep.Start( HarnessAccess::Full, opt, err ), "Q2 Full again, empty window" );
		x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		HttpResp none = post( x, 93, "open_scene", "{\"path\":\"a.RISEscene\"}" );
		Check( !ToolJson( none.body ).get( "ok" ).asBool( true ) && ToolText( none.body ).find( "open a scene first" ) != std::string::npos,
		       "Q2 after a Revoke an empty window has no root: open_scene says the user must open a scene first: " +
		       ToolText( none.body ).substr( 0, 200 ) );
	}

	ep.Stop();
	host.ep.SetSceneRequestHook( AgentHarnessEndpoint::SceneRequestHook() );
	if( host.scene ) { ep.DetachScene(); host.scene->Close(); delete host.scene; host.scene = nullptr; }
	std::error_code ec;
	std::filesystem::remove_all( outside, ec );
	std::filesystem::remove_all( root, ec );
}

//! Doc 94 Q2 follow-ups: Job reads a scene once, through one descriptor, on the app's route (LoadAsciiSceneAuto).
static std::string g_appendOnRead;
static void AppendWhileRead( const char* path )
{
	std::ofstream f( path, std::ios::binary | std::ios::app );
	f << g_appendOnRead;
}

static void TestQ2SceneReadOnce( const std::string& dir )
{
	std::printf( "=== 14d. doc 94 Q2: one read of a scene file ===\n" );
	const std::string good = WriteFile( dir + "/good.RISEscene", SceneText( "q2r_marker" ) );
	{
		Job* j = new Job();
		Check( j->LoadAsciiSceneAuto( good.c_str() ), "Q2r a regular scene loads through LoadAsciiSceneAuto" );
		struct stat st;
		Check( ::stat( good.c_str(), &st ) == 0 && j->GetCstLoadFileIdentity().captured &&
		       (std::uint64_t)j->GetCstLoadFileIdentity().fileId == (std::uint64_t)st.st_ino &&
		       j->GetCstLoadFileIdentity().sizeBytes == (long long)st.st_size,
		       "Q2r the load identity is the file read (inode and size)" );
		j->release();
	}
	{
		const std::string fifo = dir + "/fifo.RISEscene";
		( void )mkfifo( fifo.c_str(), 0600 );
		Job* j = new Job();
		const auto t0 = std::chrono::steady_clock::now();
		const bool loaded = j->LoadAsciiSceneAuto( fifo.c_str() );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		Check( !loaded && ms < 2000, "Q2r a FIFO is refused at once, never waited on (" + std::to_string( (int)ms ) + " ms)" );
		j->release();
	}
	{
		Job* j = new Job();
		Check( !j->LoadAsciiSceneAuto( ( dir + "/sub_dir_not_a_file" ).c_str() ), "Q2r a missing file is refused" );
		j->release();
	}
	{
		// Written while it is read: refused, so the save guard's baseline is always the bytes read.
		const std::string grow = WriteFile( dir + "/grow.RISEscene", SceneText( "q2r_grow" ) );
		g_appendOnRead = "\n# appended while the scene was read\n";
		Job::ForTest_SetAfterSceneReadHook( &AppendWhileRead );
		Job* j = new Job();
		const bool loaded = j->LoadAsciiSceneAuto( grow.c_str() );
		Job::ForTest_SetAfterSceneReadHook( nullptr );
		Check( !loaded, "Q2r a file that changed while it was read is refused" );
		j->release();
	}
}

//! Doc 94 Q2 follow-up: a window that has shown no scene in this app run has no root, so an empty-window
//! open_scene / new_scene is refused before the window is asked; the tool list stays the GuiFull list.
static void TestQ2NoRootAtLaunch( const std::string& root )
{
	std::printf( "=== 14c. doc 94 Q2 empty window at launch ===\n" );
	WriteFile( root + "/a.RISEscene", SceneText( "q2n_marker" ) );
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q2n_rec" );
	std::string err;
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q2n Start(Full) with no scene" );
	Q2Host host( ep );
	AgentDiscoveryRecord rec; std::string why;
	Check( ReadDiscoveryRecordFile( ep.RecordPath(), rec, why ) == DiscoveryReadResult::Ok && rec.scene.empty() && rec.mode == "full",
	       "Q2n the record names no scene" );
	const std::string x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	HttpResp tl = Post( ep.Port(), ep.Token(), x, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
	AgentMcpAdapter ref( std::unique_ptr<AgentSession>(), AgentAutonomy::Commit, McpSessionClass::GuiFull );
	const std::string refList = ref.HandleLine( "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
	Check( tl.body == refList, "Q2n an empty window lists exactly the GuiFull tools (advertised <=> routable unchanged)" );
	for( const char* t : { "open_scene", "new_scene" } ) {
		HttpResp r = Post( ep.Port(), ep.Token(), x, Call( 3, t, "{\"path\":\"a.RISEscene\"}" ) );
		Check( !HasMethodNotFound( r.body ) && !ToolJson( r.body ).get( "ok" ).asBool( true ) &&
		       ToolText( r.body ).find( "open a scene first" ) != std::string::npos,
		       std::string( "Q2n MONEY: " ) + t + " in a window that has shown no scene is refused (no root): " + ToolText( r.body ).substr( 0, 200 ) );
	}
	HttpResp rd = Post( ep.Port(), ep.Token(), x, Call( 4, "read_document" ) );
	Check( IsToolError( rd.body ) && rd.body.find( "no scene is open" ) != std::string::npos, "Q2n read_document says no scene is open" );
	Check( host.posted.load() == 0, "Q2n nothing reached the window" );
	ep.Stop();
}

//! Doc 94 root approval (follow-up, 2026-12-12; owner ruling "Harness asks, I approve"): an absolute open_scene /
//! new_scene path no granted root contains records ONE folder request the user answers in the window (here: the
//! test, through the host-thread API no MCP verb reaches); the call answers at once.
static std::string JStr( const std::string& s ) { return JsonSerialize( JsonValue::MakeString( s ) ); }

static void TestQ2RootApproval( const std::string& base )
{
	std::printf( "=== 14e. doc 94 root approval ===\n" );
	char rp[PATH_MAX];
	const std::string canonBase = ::realpath( base.c_str(), rp ) ? std::string( rp ) : base;
	for( const char* d : { "/proj", "/proj/sub", "/other", "/wide", "/wide/inner", "/third" } ) mkdir( ( base + d ).c_str(), 0700 );
	const std::string pathA = WriteFile( base + "/proj/a.RISEscene", SceneText( "q2ra_marker_a" ) );
	const std::string pathB = WriteFile( base + "/proj/sub/b.RISEscene", SceneText( "q2ra_marker_b" ) );
	const std::string pathC = WriteFile( base + "/other/c.RISEscene", SceneText( "q2ra_marker_c" ) );
	WriteFile( base + "/third/t.RISEscene", SceneText( "q2ra_marker_t" ) );
	const std::string canonProj = canonBase + "/proj", canonOther = canonBase + "/other", canonWide = canonBase + "/wide";

	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q2ra_rec" );
	std::string err;
	Check( ep.Start( HarnessAccess::Full, opt, err ), "RA Start(Full) with no scene: " + err );
	Q2Host host( ep );
	std::atomic<int> hooks{ 0 };
	ep.SetRootRequestHook( [&hooks]() { ++hooks; } );
	const auto post = [&]( const std::string& sid, int id, const std::string& tool, const std::string& args ) {
		return Post( ep.Port(), ep.Token(), sid, Call( id, tool, args ) );
	};
	const auto pathArgs = []( const std::string& p, const std::string& root = std::string() ) {
		return "{\"path\":" + JStr( p ) + ( root.empty() ? std::string() : ",\"root\":" + JStr( root ) ) + "}";
	};
	std::string x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	AgentHarnessEndpoint::RootRequestInfo pending;

	// --- the schema: open_scene and new_scene take `root` under Full control.
	{
		HttpResp tl = Post( ep.Port(), ep.Token(), x, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		JsonValue v; std::string e; JsonParse( tl.body, v, e );
		int withRoot = 0;
		const JsonValue& tools = v.get( "result" ).get( "tools" );
		for( std::size_t i = 0; i < tools.size(); ++i ) {
			const std::string n = tools.at( i ).get( "name" ).asString();
			if( ( n == "open_scene" || n == "new_scene" ) && tools.at( i ).get( "inputSchema" ).get( "properties" ).has( "root" ) ) ++withRoot;
		}
		Check( withRoot == 2, "RA GuiFull open_scene and new_scene list `root`" );
	}

	// --- a relative path with no root: today's refusal (nothing to resolve it against), no request.
	{
		HttpResp r = post( x, 3, "open_scene", "{\"path\":\"a.RISEscene\"}" );
		Check( !ToolJson( r.body ).get( "ok" ).asBool( true ) && !ToolJson( r.body ).get( "retriable" ).asBool( true ) &&
		       ToolText( r.body ).find( "open a scene first" ) != std::string::npos && !ep.PendingRootRequest( pending ) && hooks.load() == 0,
		       "RA a relative path with no root is refused as before, and asks nobody: " + ToolText( r.body ).substr( 0, 200 ) );
	}

	// --- MONEY: no root + an absolute path -> awaiting_approval at once; nothing opens.
	{
		HttpResp r = post( x, 4, "open_scene", pathArgs( pathA ) );
		const JsonValue j = ToolJson( r.body );
		Check( !j.get( "ok" ).asBool( true ) && j.get( "retriable" ).asBool( false ) &&
		       j.get( "status" ).asString() == "awaiting_approval" && ToolText( r.body ).find( canonProj ) != std::string::npos &&
		       ToolText( r.body ).find( "Call open_scene again" ) != std::string::npos,
		       "RA MONEY: open_scene of an absolute path with no root answers awaiting_approval naming the folder: " +
		       ToolText( r.body ).substr( 0, 300 ) );
		Check( host.posted.load() == 0 && hooks.load() == 1, "RA nothing reached the window's scene hook; the root-request hook ran once" );
		Check( ep.PendingRootRequest( pending ) && pending.folder == canonProj && pending.label.rfind( "harness:claude-code", 0 ) == 0 &&
		       pending.kind == AgentHarnessEndpoint::SceneRequestKind::Open,
		       "RA the window sees the pending request: the scene's resolved folder and the session's label (" + pending.folder + ", " + pending.label + ")" );
		const JsonValue as = ToolJson( post( x, 5, "app_state", "{}" ).body );
		Check( as.get( "rootRequest" ).get( "state" ).asString() == "waiting" && as.get( "rootRequest" ).get( "folder" ).asString() == canonProj &&
		       !as.get( "canOpen" ).asBool( true ),
		       "RA app_state (no scene) reports rootRequest waiting, and canOpen stays false" );
		HttpResp again = post( x, 6, "open_scene", pathArgs( pathA ) );
		Check( ToolJson( again.body ).get( "status" ).asString() == "awaiting_approval" && hooks.load() == 1,
		       "RA the same call again is still awaiting, and asks the user no second time" );
	}

	// --- one at a time: another folder while one is pending is refused, retriable.
	{
		HttpResp r = post( x, 7, "open_scene", pathArgs( pathC ) );
		const JsonValue j = ToolJson( r.body );
		AgentHarnessEndpoint::RootRequestInfo still;
		Check( !j.get( "ok" ).asBool( true ) && j.get( "retriable" ).asBool( false ) && !j.has( "status" ) &&
		       ToolText( r.body ).find( "another folder request is waiting for the user" ) != std::string::npos &&
		       hooks.load() == 1 && ep.PendingRootRequest( still ) && still.id == pending.id,
		       "RA a second request while one is pending is refused (retriable) and the first stays: " + ToolText( r.body ).substr( 0, 200 ) );
	}

	// --- never the filesystem root or the home folder (no prompt).
	{
		const char* const home = std::getenv( "HOME" );
		std::vector<std::pair<std::string, std::string>> broad;
		broad.push_back( { "/q2ra_x.RISEscene", "the filesystem root" } );
		if( home && *home ) broad.push_back( { std::string( home ) + "/q2ra_x.RISEscene", "the home folder" } );
		broad.push_back( { pathA, "a `root` of /" } );
		int id = 10;
		for( std::size_t i = 0; i < broad.size(); ++i ) {
			const bool rootArg = i + 1 == broad.size();
			HttpResp r = post( x, id++, "new_scene", rootArg ? pathArgs( broad[i].first, "/" ) : pathArgs( broad[i].first ) );
			const JsonValue j = ToolJson( r.body );
			Check( !j.get( "ok" ).asBool( true ) && !j.get( "retriable" ).asBool( true ) && !j.has( "status" ) &&
			       ToolText( r.body ).find( "never asks the user to allow" ) != std::string::npos && hooks.load() == 1,
			       "RA " + broad[i].second + " is refused outright, without a prompt: " + ToolText( r.body ).substr( 0, 200 ) );
		}
		Check( home && *home, "RA (premise) HOME is set, so the home-folder row ran" );
	}

	// --- `root` must be absolute and contain the scene; it goes with an absolute path.
	{
		const char* const bad[][3] = {
			{ "a", "", "relative" }, { "b", "proj", "relative root" }, { "c", "", "not containing" } };
		int id = 20;
		for( const auto& b : bad ) {
			std::string args;
			if( b[0][0] == 'a' ) args = pathArgs( "a.RISEscene", canonProj );
			else if( b[0][0] == 'b' ) args = pathArgs( pathA, "proj" );
			else args = pathArgs( pathA, canonOther );
			HttpResp r = post( x, id++, "open_scene", args );
			const JsonValue j = ToolJson( r.body );
			Check( !j.get( "ok" ).asBool( true ) && !j.get( "retriable" ).asBool( true ) && !j.has( "status" ) && hooks.load() == 1,
			       std::string( "RA a `root` that is " ) + b[2] + " is refused: " + ToolText( r.body ).substr( 0, 200 ) );
		}
		HttpResp n = post( x, id++, "new_scene", pathArgs( base + "/proj/x.txt" ) );
		Check( !ToolJson( n.body ).get( "ok" ).asBool( true ) && ToolText( n.body ).find( "not a .RISEscene" ) != std::string::npos &&
		       hooks.load() == 1, "RA a file that cannot be a scene is refused before anyone is asked" );
	}

	// --- MONEY: Allow -> the retry opens through the Q2 flow.
	{
		Check( !ep.AnswerRootRequest( pending.id + 1000, true ), "RA an answer to an unknown request does nothing" );
		Check( ep.AnswerRootRequest( pending.id, true ), "RA the user's Allow is taken" );
		AgentHarnessEndpoint::RootRequestInfo none;
		Check( !ep.PendingRootRequest( none ) && !ep.AnswerRootRequest( pending.id, false ), "RA after Allow nothing is pending (a second answer does nothing)" );
		const JsonValue as = ToolJson( post( x, 30, "app_state", "{}" ).body );
		Check( as.get( "canOpen" ).asBool( false ) && as.get( "projectRoot" ).asString() == canonProj && !as.has( "rootRequest" ),
		       "RA app_state (no scene) now says canOpen under the allowed folder" );
		HttpResp r = post( x, 31, "open_scene", pathArgs( pathA ) );
		Check( ToolJson( r.body ).get( "ok" ).asBool( false ) && host.WaitDone( 1 ) && host.scene &&
		       DocText( host.scene->job ).find( "q2ra_marker_a" ) != std::string::npos,
		       "RA MONEY: after Allow the identical open_scene opens the scene in the window: " + ToolText( r.body ).substr( 0, 240 ) );
		HttpResp rd = post( x, 32, "read_document", "{}" );
		Check( IsToolOk( rd.body ) && rd.body.find( "q2ra_marker_a" ) != std::string::npos, "RA the asking session goes on in the scene it opened" );
	}

	// --- an absolute path under the root needs no request.
	{
		HttpResp r = post( x, 40, "open_scene", pathArgs( pathB ) );
		Check( ToolJson( r.body ).get( "ok" ).asBool( false ) && host.WaitDone( 2 ) && hooks.load() == 1 &&
		       DocText( host.scene->job ).find( "q2ra_marker_b" ) != std::string::npos,
		       "RA an absolute path inside the allowed folder opens with no request: " + ToolText( r.body ).substr( 0, 200 ) );
	}

	// --- MONEY: outside the current root (a session over an open scene) -> a request; Deny -> declined once.
	{
		HttpResp r = post( x, 50, "open_scene", pathArgs( pathC ) );
		Check( ToolJson( r.body ).get( "status" ).asString() == "awaiting_approval" && hooks.load() == 2 &&
		       ep.PendingRootRequest( pending ) && pending.folder == canonOther,
		       "RA MONEY: a session over an open scene asking for a path outside its root makes a request: " + ToolText( r.body ).substr( 0, 200 ) );
		const JsonValue as = ToolJson( post( x, 51, "app_state", "{}" ).body );
		Check( as.get( "rootRequest" ).get( "state" ).asString() == "waiting" && as.get( "rootRequest" ).get( "folder" ).asString() == canonOther,
		       "RA app_state over a scene reports the waiting request" );
		Check( ep.AnswerRootRequest( pending.id, false ), "RA the user's Deny is taken" );
		const JsonValue as2 = ToolJson( post( x, 52, "app_state", "{}" ).body );
		Check( as2.get( "rootRequest" ).get( "state" ).asString() == "declined", "RA app_state reports the request declined" );
		HttpResp d = post( x, 53, "open_scene", pathArgs( pathC ) );
		const JsonValue j = ToolJson( d.body );
		Check( !j.get( "ok" ).asBool( true ) && !j.get( "retriable" ).asBool( true ) && j.get( "status" ).asString() == "declined" &&
		       host.done.load() == 2 && DocText( host.scene->job ).find( "q2ra_marker_b" ) != std::string::npos,
		       "RA MONEY: after Deny the retry answers declined (not retriable) and nothing opened: " + ToolText( d.body ).substr( 0, 200 ) );
		const JsonValue as3 = ToolJson( post( x, 54, "app_state", "{}" ).body );
		HttpResp again = post( x, 55, "open_scene", pathArgs( pathC ) );
		Check( !as3.has( "rootRequest" ) && ToolJson( again.body ).get( "status" ).asString() == "awaiting_approval" && hooks.load() == 3,
		       "RA declined is said once: then cleared, and asking again is a new request" );
	}

	// --- expiry: an unanswered request goes after kRootRequestExpiryMs.
	{
		ep.ForTest_SetRootRequestExpiryMs( 50 );
		std::this_thread::sleep_for( std::chrono::milliseconds( 120 ) );
		AgentHarnessEndpoint::RootRequestInfo none;
		Check( !ep.PendingRootRequest( none ) && !ToolJson( post( x, 60, "app_state", "{}" ).body ).has( "rootRequest" ) &&
		       !ep.AnswerRootRequest( pending.id, true ),
		       "RA an expired request is gone (the window drops it; a late Allow does nothing)" );
		ep.ForTest_SetRootRequestExpiryMs( AgentHarnessEndpoint::kRootRequestExpiryMs );
		HttpResp r = post( x, 61, "open_scene", pathArgs( pathC ) );
		Check( ToolJson( r.body ).get( "status" ).asString() == "awaiting_approval" && hooks.load() == 4 && ep.PendingRootRequest( pending ),
		       "RA after expiry the same call asks again" );
	}

	// --- Revoke clears it (and the granted root).
	{
		ep.Stop();
		AgentHarnessEndpoint::RootRequestInfo none;
		Check( !ep.PendingRootRequest( none ) && !ep.AnswerRootRequest( pending.id, true ), "RA Revoke clears the pending request" );
	}

	// --- new_scene with a broader `root`: missing directories under it are made once the user allows it.
	{
		Check( ep.Start( HarnessAccess::Full, opt, err ), "RA Start(Full) again: " + err );
		x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const std::string fresh = base + "/wide/inner/new/n.RISEscene";
		HttpResp m = post( x, 70, "new_scene", pathArgs( fresh ) );
		Check( !ToolJson( m.body ).get( "ok" ).asBool( true ) && !ToolJson( m.body ).get( "retriable" ).asBool( true ) &&
		       ToolText( m.body ).find( "pass `root`" ) != std::string::npos && !ep.PendingRootRequest( pending ),
		       "RA new_scene in a missing folder without `root` is refused and says to pass `root`: " + ToolText( m.body ).substr( 0, 240 ) );
		HttpResp r = post( x, 71, "new_scene", pathArgs( fresh, base + "/wide" ) );
		Check( ToolJson( r.body ).get( "status" ).asString() == "awaiting_approval" && ep.PendingRootRequest( pending ) &&
		       pending.folder == canonWide && pending.kind == AgentHarnessEndpoint::SceneRequestKind::New,
		       "RA new_scene with `root` asks for that folder: " + ToolText( r.body ).substr( 0, 200 ) );
		Check( !std::filesystem::exists( fresh ), "RA nothing is written while the user is asked" );
		Check( ep.AnswerRootRequest( pending.id, true ), "RA Allow" );
		HttpResp c = post( x, 72, "new_scene", pathArgs( fresh, base + "/wide" ) );
		Check( ToolJson( c.body ).get( "ok" ).asBool( false ) && host.WaitDone( 3 ) && std::filesystem::exists( fresh ),
		       "RA after Allow new_scene creates the file under the allowed folder and the window opens it: " + ToolText( c.body ).substr( 0, 200 ) );
		// Leaving Full clears a pending request too.
		HttpResp t = post( x, 73, "open_scene", pathArgs( base + "/third/t.RISEscene" ) );
		Check( ToolJson( t.body ).get( "status" ).asString() == "awaiting_approval" && ep.PendingRootRequest( pending ), "RA (premise) a request is pending" );
		Check( ep.SetAccess( HarnessAccess::Review ), "RA (premise) Full -> Review" );
		AgentHarnessEndpoint::RootRequestInfo none;
		Check( !ep.PendingRootRequest( none ), "RA leaving Full clears the pending request" );
	}

	ep.Stop();
	ep.SetRootRequestHook( AgentHarnessEndpoint::RootRequestHook() );
	if( host.scene ) { ep.DetachScene(); host.scene->Close(); delete host.scene; host.scene = nullptr; }
	std::error_code ec;
	std::filesystem::remove_all( base, ec );
}

//! Doc 94 root approval, review follow-ups: a call in flight across Full -> Review leaves no request; volume roots
//! refused by identity; a closed session's request goes; firmlink spellings of an allowed folder ask nothing.
static void TestQ2RootApprovalFollowups( const std::string& base )
{
	std::printf( "=== 14f. doc 94 root approval, review follow-ups ===\n" );
	char rp[PATH_MAX];
	const std::string canonBase = ::realpath( base.c_str(), rp ) ? std::string( rp ) : base;
	for( const char* d : { "/proj", "/proj/sub", "/other" } ) mkdir( ( base + d ).c_str(), 0700 );
	const std::string pathA = WriteFile( base + "/proj/a.RISEscene", SceneText( "q2rf_marker_a" ) );
	WriteFile( base + "/proj/sub/b.RISEscene", SceneText( "q2rf_marker_b" ) );
	const std::string pathC = WriteFile( base + "/other/c.RISEscene", SceneText( "q2rf_marker_c" ) );

	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q2rf_rec" );
	// RA1: hold ONE armed dispatch until the endpoint is detaching (an access change has begun).
	std::atomic<bool> armed{ false }, inHook{ false };
	ep.ForTest_SetDispatchHook( [&]() {
		if( !armed.exchange( false ) ) return;
		inHook = true;
		for( int i = 0; i < 4000 && !ep.ForTest_IsDetaching(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
	} );
	std::string err;
	Check( ep.Start( HarnessAccess::Full, opt, err ), "RF Start(Full): " + err );
	Q2Host host( ep );
	const auto post = [&]( const std::string& sid, int id, const std::string& tool, const std::string& args ) {
		return Post( ep.Port(), ep.Token(), sid, Call( id, tool, args ) );
	};
	const auto pathArgs = []( const std::string& p, const std::string& root = std::string() ) {
		return "{\"path\":" + JStr( p ) + ( root.empty() ? std::string() : ",\"root\":" + JStr( root ) ) + "}";
	};
	AgentHarnessEndpoint::RootRequestInfo pending;

	// --- RA1 (follow-up 1): an open_scene in flight when Full -> Review begins records no request that outlives it.
	{
		const std::string x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		HttpResp r;
		armed = true;
		std::thread t( [&]() { r = post( x, 2, "open_scene", pathArgs( pathA ) ); } );
		for( int i = 0; i < 4000 && !inHook.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		Check( inHook.load(), "RA1 (premise) the open_scene is in flight" );
		Check( ep.SetAccess( HarnessAccess::Review ), "RA1 (premise) Full -> Review while it is in flight" );
		t.join();
		const bool left = ep.PendingRootRequest( pending );
		Check( !left && ToolJson( r.body ).get( "status" ).asString() != "awaiting_approval",
		       "RA1 MONEY: a call in flight across leaving Full leaves no folder request (and is not told it awaits one): " +
		       ToolText( r.body ).substr( 0, 200 ) );
		Check( !ep.AnswerRootRequest( left ? pending.id : 1, true ), "RA1 in Review no answer is taken" );
		Check( ep.SetAccess( HarnessAccess::Full ), "RA1 back to Full" );
	}

	// --- RA3 (follow-up 3): a request whose session closes is cleared (nobody is waiting on it).
	{
		const std::string y = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		HttpResp r = post( y, 10, "open_scene", pathArgs( pathC ) );
		Check( ToolJson( r.body ).get( "status" ).asString() == "awaiting_approval" && ep.PendingRootRequest( pending ),
		       "RA3 (premise) a request is pending" );
		RawRequest( ep.Port(), "DELETE /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + ep.Token() +
			"\r\nMcp-Session-Id: " + y + "\r\nContent-Length: 0\r\n\r\n" );
		AgentHarnessEndpoint::RootRequestInfo none;
		Check( !ep.PendingRootRequest( none ), "RA3 the asking session's DELETE clears its request" );
	}

	const std::string x = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	// macOS firmlinks: the scratch folder is the same directory spelled under the data volume's mount point.
	struct stat viaData, direct;
	const std::string data = "/System/Volumes/Data";
	const bool firmlinks = ::stat( ( data + canonBase ).c_str(), &viaData ) == 0 && ::stat( canonBase.c_str(), &direct ) == 0 &&
	                       viaData.st_dev == direct.st_dev && viaData.st_ino == direct.st_ino;

	// --- RA2 (follow-up 2): a volume's mount point is refused by identity, whatever it contains.
	if( firmlinks ) {
		HttpResp r = post( x, 20, "open_scene", pathArgs( data + canonBase + "/proj/a.RISEscene", data ) );
		const JsonValue j = ToolJson( r.body );
		Check( !j.get( "ok" ).asBool( true ) && !j.get( "retriable" ).asBool( true ) && !j.has( "status" ) &&
		       ToolText( r.body ).find( "never asks the user to allow" ) != std::string::npos && !ep.PendingRootRequest( pending ),
		       "RA2 MONEY: `root` " + data + " (a mount point holding the home folder) is refused without a prompt: " +
		       ToolText( r.body ).substr( 0, 220 ) );
	}
	else std::printf( "  (RA2/RA4 skipped: no /System/Volumes/Data firmlink volume here)\n" );

	// --- RA4 (follow-up 4): an allowed folder spelled through its firmlink opens without asking again.
	{
		HttpResp r = post( x, 30, "open_scene", pathArgs( pathA ) );
		Check( ToolJson( r.body ).get( "status" ).asString() == "awaiting_approval" && ep.PendingRootRequest( pending ) &&
		       ep.AnswerRootRequest( pending.id, true ), "RA4 (premise) the project folder is asked for and allowed" );
		if( firmlinks ) {
			const std::string spelled = data + canonBase + "/proj/sub/b.RISEscene";
			struct stat a, b;
			const bool sameFile = ::stat( spelled.c_str(), &a ) == 0 && ::stat( ( canonBase + "/proj/sub/b.RISEscene" ).c_str(), &b ) == 0 &&
			                      a.st_dev == b.st_dev && a.st_ino == b.st_ino;
			Check( sameFile, "RA4 (premise) " + spelled + " is the same file by identity" );
			HttpResp o = post( x, 31, "open_scene", pathArgs( spelled ) );
			AgentHarnessEndpoint::RootRequestInfo none;
			Check( ToolJson( o.body ).get( "ok" ).asBool( false ) && !ep.PendingRootRequest( none ) && host.WaitDone( 1 ) &&
			       host.scene && DocText( host.scene->job ).find( "q2rf_marker_b" ) != std::string::npos,
			       "RA4 MONEY: the allowed folder spelled through " + data + " opens with no second request: " +
			       ToolText( o.body ).substr( 0, 220 ) );
		}
	}

	ep.Stop();
	ep.ForTest_SetDispatchHook( std::function<void()>() );
	if( host.scene ) { ep.DetachScene(); host.scene->Close(); delete host.scene; host.scene = nullptr; }
	std::error_code ec;
	std::filesystem::remove_all( base, ec );
}

//! Doc 94 Q2 through `rise mcp`: the proxy whose client asked keeps its session across the switch (no reset);
//! another client's proxy re-attaches with the reset rule.
static void TestQ2Proxy( const std::string& root )
{
	std::printf( "=== 14b. doc 94 Q2 through rise mcp ===\n" );
	const std::string pathA = WriteFile( root + "/a.RISEscene", SceneText( "q2p_marker_a" ) );
	mkdir( ( root + "/sub" ).c_str(), 0700 );
	WriteFile( root + "/sub/b.RISEscene", SceneText( "q2p_marker_b" ) );
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q2p_rec" );
	std::string err;
	LiveScene* first = new LiveScene();
	Check( first->Open( pathA ), "Q2p (premise) scene a opens" );
	ep.AttachScene( first->Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q2p Start(Full)" );
	Q2Host host( ep );
	host.scene = first;

	McpSubcommandOptions popt;
	popt.recordDir = opt.recordDir;
	AgentMcpStdioProxy me( popt ), other( popt );
	for( AgentMcpStdioProxy* p : { &me, &other } ) {
		p->SetCallTimeoutMs( 20000 );
		p->HandleLine( kInitClaude );
		p->HandleLine( "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}" );
		std::vector<std::string> o = p->HandleLine( Call( 2, "read_document" ) );
		Check( !o.empty() && o.back().find( "q2p_marker_a" ) != std::string::npos, "Q2p (premise) a proxy reads scene a" );
	}
	const std::string sid = me.SessionId();
	std::vector<std::string> o = me.HandleLine( Call( 3, "open_scene", "{\"path\":\"sub/b.RISEscene\"}" ) );
	for( const std::string& line : o ) CheckWireForDuplicates( line );   // through the proxy too (review P1-2)
	Check( o.size() == 1 && ToolJson( o[0] ).get( "ok" ).asBool( false ) && host.WaitDone( 1 ),
	       "Q2p open_scene through the proxy is accepted and the window opens sub/b" );
	o = me.HandleLine( Call( 4, "insert_chunk", InsertArgs( "q2p_after" ) ) );
	Check( o.size() == 1 && IsToolOk( o[0] ) && me.SessionId() == sid && !me.ResetPending() &&
	       host.scene && DocText( host.scene->job ).find( "q2p_after" ) != std::string::npos,
	       "Q2p MONEY: the asking client goes on in the same session on the new scene, with no reset: " +
	       ( o.empty() ? std::string() : o.back().substr( 0, 200 ) ) );
	o = other.HandleLine( Call( 5, "insert_chunk", InsertArgs( "q2p_other" ) ) );
	Check( !o.empty() && o.back().find( "was reset" ) != std::string::npos &&
	       DocText( host.scene->job ).find( "q2p_other" ) == std::string::npos,
	       "Q2p another client is reset (re-read before editing), and its edit did not land" );
	ep.Stop();
	if( host.scene ) { ep.DetachScene(); host.scene->Close(); delete host.scene; host.scene = nullptr; }
	std::error_code ec;
	std::filesystem::remove_all( root, ec );
}

//////////////////////////////////////////////////////////////////////
// 15. Doc 94 Q1/Q3: app_state, read_log, undo, redo
//////////////////////////////////////////////////////////////////////

static std::string QSceneText()
{
	return SceneText( "q_marker" ) +
		"\nanimation_options\n{\n\ttime_start 0\n\ttime_end 10\n\tnum_frames 101\n}\n"
		"\ntimeline\n{\n\telement_type object\n\telement obj_sph\n\tparam position\n\n\ttime 0\n\tvalue 0 0 0\n\n\ttime 10\n\tvalue 0.2 0 0\n}\n";
}

static void TestQ1Q3( const std::string& scenePath )
{
	std::printf( "=== 14. Doc 94 Q1/Q3: app_state, read_log, undo, redo ===\n" );
	LiveScene S;
	Check( S.Open( scenePath ), "Q the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	const std::string dir = scenePath.substr( 0, scenePath.rfind( '/' ) );
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q Start(Full): " + err );
	int id = 500;
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		return Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const auto call = [&]( const std::string& sid, const std::string& verb, const std::string& args ) {
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) );
		JsonValue env, inner; std::string e;
		JsonParse( h.body, env, e );
		if( env.has( "error" ) ) { inner = JsonValue::MakeObject(); inner.set( "rpcError", env.get( "error" ) ); return inner; }
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		if( env.get( "result" ).get( "isError" ).asBool( false ) ) { JsonValue w = JsonValue::MakeObject(); w.set( "rpcError", inner ); return w; }
		return inner;
	};
	const auto msg = []( const JsonValue& v ) { return JsonSerialize( v ).substr( 0, 400 ); };
	const auto ok = []( const JsonValue& v ) { return v.get( "ok" ).asBool( false ); };
	const auto rev = [&]() { return S.job->GetCstHeadVersion().revision; };
	const auto depth = [&]() { return C.Editor().History().UndoDepth(); };
	const auto redos = [&]() { return C.Editor().History().RedoDepth(); };
	std::string sid = connect();

	// --- Q3 on a fresh history: nothing to undo or redo.
	{
		const std::uint64_t r0 = rev();
		const JsonValue u = call( sid, "undo", "{}" ), r = call( sid, "redo", "{}" );
		Check( !ok( u ) && u.get( "reason" ).asString() == "nothing_to_undo" && !u.get( "retriable" ).asBool( true ) &&
		       !ok( r ) && r.get( "reason" ).asString() == "nothing_to_redo" && rev() == r0 && depth() == 0,
		       "Q3 a fresh history: nothing_to_undo, nothing_to_redo, nothing changed: " + msg( u ) + " " + msg( r ) );
		Check( C.ListAgentActivity( 0 ).empty(), "Q3 a refused step is not in the activity list" );
	}

	// --- Q1 app_state, before the window has published anything.
	{
		const JsonValue a = call( sid, "app_state", "{}" );
		const JsonValue& sc = a.get( "scene" );
		Check( ok( a ) && a.get( "surface" ).asString() == "window", "Q1 app_state answers for the window: " + msg( a ) );
		Check( sc.get( "path" ).asString() == scenePath && !sc.get( "untitled" ).asBool( true ) && !sc.get( "unsavedChanges" ).asBool( true ),
		       "Q1 scene: the declared path, titled, no unsaved changes" );
		Check( sc.get( "headVersion" ).get( "uuid" ).asNumber() == static_cast<double>( S.job->GetCstHeadVersion().uuid ) &&
		       sc.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( rev() ),
		       "Q1 scene.headVersion is the head" );
		Check( a.get( "history" ).get( "undo" ).has( "available" ) && !a.get( "history" ).get( "undo" ).get( "available" ).asBool( true ) &&
		       !a.get( "history" ).get( "redo" ).get( "available" ).asBool( true ), "Q1 history: nothing to undo or redo yet" );
		const JsonValue& t = a.get( "timeline" );
		Check( t.get( "present" ).asBool() && t.get( "start" ).asNumber( -1 ) == 0 && t.get( "end" ).asNumber() == 10 &&
		       t.get( "frames" ).asNumber() == 101 && !t.get( "playing" ).asBool( true ) && t.get( "owner" ).asString() == "none" &&
		       t.get( "liveRuns" ).size() == 0, "Q1 timeline: range, frames, not playing, owned by nobody: " + msg( t ) );
		const JsonValue& v = a.get( "viewport" );
		Check( v.get( "renderMode" ).asString() == "preview" && !v.get( "xray" ).asBool( true ) && v.get( "layout" ).asString() == "single" &&
		       v.get( "panes" ).size() == 1 && v.get( "panes" ).at( 0 ).get( "camera" ).asString() == "scene_camera" &&
		       v.get( "namedViews" ).size() == 0, "Q1 viewport: preview, no x-ray, one pane on the scene camera: " + msg( v ) );
		Check( !a.has( "selection" ) && !a.has( "recentFiles" ) && !a.get( "viewport" ).has( "tool" ) &&
		       JsonSerialize( a.get( "unavailable" ) ).find( "has not published" ) != std::string::npos,
		       "Q1 the window's own parts are absent until it publishes, and `unavailable` says so" );
		Check( sc.get( "unsavedReasons" ).size() == 0 &&
		       JsonSerialize( a.get( "unavailable" ) ).find( "scene editor's text" ) != std::string::npos,
		       "Q1 before the window reports its scene editor, unsavedChanges says it cannot include that text" );
		Check( !a.get( "render" ).get( "sceneOwnedByRender" ).asBool( true ) && a.get( "render" ).get( "yourJobs" ).isObject(),
		       "Q1 render: no render owns the scene; yourJobs is a count" );
	}

	// --- the window publishes (its poll, on its own thread: here the test thread is the window).
	SceneEditController::HostWindowState host;
	host.renderState = "rendering";
	host.renderTitle = "Rendering frame";
	host.renderProgress = 0.5;
	host.renderElapsedSeconds = 3;
	host.renderEtaSeconds = 12;
	host.recentFiles = { dir + "/sub/inside.RISEscene", "/Users/someone/elsewhere/private_project.RISEscene" };
	host.historyNotice = "Undo refused: the batch's inverse would not derive";
	host.simulationsMessage = "stop refused";
	host.simulationIssues.push_back( { "flag", "failed", "solver failed: NaN", "" } );
	C.SetSelection( SceneEditController::Category::Object, String( "obj_sph" ) );
	C.SetTool( SceneEditController::Tool::OrbitCamera );
	C.PublishHostWindowState( host );
	{
		const JsonValue a = call( sid, "app_state", "{}" );
		Check( a.get( "selection" ).get( "category" ).asString() == "object" && a.get( "selection" ).get( "name" ).asString() == "obj_sph",
		       "Q1 selection: what the inspector shows: " + msg( a.get( "selection" ) ) );
		Check( a.get( "viewport" ).get( "tool" ).asString() == "orbit", "Q1 viewport.tool: the navigation tool" );
		const JsonValue& r = a.get( "render" );
		Check( r.get( "state" ).asString() == "rendering" && r.get( "progress" ).asNumber() == 0.5 && r.get( "etaSeconds" ).asNumber() == 12 &&
		       r.get( "elapsedSeconds" ).asNumber() == 3 && r.get( "title" ).asString() == "Rendering frame" && !r.get( "paused" ).asBool( true ),
		       "Q1 render: the window's own render as its top bar shows it: " + msg( r ) );
		const JsonValue& f = a.get( "recentFiles" );
		Check( f.size() == 2 && f.at( 0 ).get( "path" ).asString() == "sub/inside.RISEscene" && f.at( 0 ).get( "insideRoot" ).asBool() &&
		       f.at( 1 ).get( "name" ).asString() == "private_project.RISEscene" && !f.at( 1 ).get( "insideRoot" ).asBool( true ) &&
		       !f.at( 1 ).has( "path" ), "Q1 recentFiles: inside the root by relative path, outside it by name only: " + msg( f ) );
		Check( JsonSerialize( a ).find( "/Users/someone" ) == std::string::npos, "Q1 MONEY: no absolute path outside the project root is sent" );
		const JsonValue& n = a.get( "notices" );
		Check( n.get( "history" ).asString() == host.historyNotice && n.get( "simulations" ).asString() == "stop refused" &&
		       n.get( "simulationRows" ).size() == 1 && n.get( "simulationRows" ).at( 0 ).get( "name" ).asString() == "flag" &&
		       n.get( "simulationRows" ).at( 0 ).get( "error" ).asString() == "solver failed: NaN",
		       "Q1 notices: the alert, the panel message and the failing row: " + msg( n ) );
		Check( a.get( "windowAgeMs" ).asNumber( -1 ) >= 0 && !a.has( "unavailable" ), "Q1 everything was read; windowAgeMs says how old the poll is" );
	}
	C.SetTool( SceneEditController::Tool::Select );

	// --- review P2-1: the scene editor's unapplied text is unsaved work too, as the window's own prompt says.
	{
		C.SetHostEditorTextDirty( true );   // the window's main thread, the moment the editor's text changes
		const JsonValue a = call( sid, "app_state", "{}" );
		const JsonValue& sc = a.get( "scene" );
		Check( sc.get( "unsavedChanges" ).asBool() && sc.get( "unsavedReasons" ).size() == 1 &&
		       sc.get( "unsavedReasons" ).at( 0 ).asString() == "editorText",
		       "Q1 MONEY: unapplied scene-editor text makes the scene unsaved, and says which: " + msg( sc ) );
		C.SetHostEditorTextDirty( false );
		const JsonValue b = call( sid, "app_state", "{}" );
		Check( !b.get( "scene" ).get( "unsavedChanges" ).asBool( true ) && b.get( "scene" ).get( "unsavedReasons" ).size() == 0,
		       "Q1 ... and clean again when the editor is" );
	}

	// --- review P3: viewport.renderMode is the PRIMARY pane's.
	{
		const bool laid = C.SetViewportLayout( SceneEditController::ViewportLayout::TwoH ) && C.SetPaneRenderMode( 1, "normals" ) &&
		                  C.SetPrimaryPane( 1 );
		Check( laid, "Q1 (premise) two panes, the second showing normals and primary" );
		const JsonValue v = call( sid, "app_state", "{}" ).get( "viewport" );
		Check( v.get( "renderMode" ).asString() == "normals" && v.get( "primaryPane" ).asNumber() == 1 && v.get( "layout" ).asString() == "two" &&
		       v.get( "panes" ).size() == 2 && v.get( "panes" ).at( 0 ).get( "mode" ).asString() == "preview" &&
		       v.get( "panes" ).at( 1 ).get( "mode" ).asString() == "normals",
		       "Q1 viewport.renderMode is the primary pane's mode, not pane 0's: " + msg( v ) );
		C.SetPrimaryPane( 0 );
		C.SetViewportLayout( SceneEditController::ViewportLayout::Single );
	}

	// --- read_log: the drawer's lines, with a cursor.
	{
		GlobalLog()->PrintEx( eLog_Warning, "q-log warning one" );
		GlobalLog()->PrintEx( eLog_Info, "q-log info is not in the drawer" );
		GlobalLog()->PrintEx( eLog_Error, "q-log error two\n" );
		const JsonValue a = call( sid, "read_log", "{\"limit\":2}" );
		const JsonValue& l = a.get( "lines" );
		Check( ok( a ) && l.size() == 2 && l.at( 0 ).get( "text" ).asString() == "q-log warning one" && l.at( 0 ).get( "level" ).asString() == "warning" &&
		       l.at( 1 ).get( "text" ).asString() == "q-log error two" && l.at( 1 ).get( "level" ).asString() == "error" &&
		       l.at( 1 ).get( "seq" ).asNumber() > l.at( 0 ).get( "seq" ).asNumber() && l.at( 0 ).get( "timeMs" ).asNumber() > 0,
		       "Q1 read_log: the drawer's last lines, oldest first, info left out: " + msg( a ) );
		const double next = a.get( "next" ).asNumber();
		Check( next == l.at( 1 ).get( "seq" ).asNumber() && !a.get( "more" ).asBool( true ), "Q1 read_log: next is the last seq; nothing more" );
		const JsonValue none = call( sid, "read_log", "{\"since\":" + std::to_string( (long long)next ) + "}" );
		Check( none.get( "lines" ).size() == 0 && none.get( "next" ).asNumber() == next, "Q1 read_log{since:next}: nothing new" );
		GlobalLog()->PrintEx( eLog_Event, "q-log event three" );
		const JsonValue more = call( sid, "read_log", "{\"since\":" + std::to_string( (long long)next ) + "}" );
		Check( more.get( "lines" ).size() == 1 && more.get( "lines" ).at( 0 ).get( "text" ).asString() == "q-log event three" &&
		       more.get( "lines" ).at( 0 ).get( "level" ).asString() == "event", "Q1 read_log tails: only the new line: " + msg( more ) );
		const JsonValue paged = call( sid, "read_log", "{\"since\":" + std::to_string( (long long)( next - 2 ) ) + ",\"limit\":1}" );
		Check( paged.get( "lines" ).size() == 1 && paged.get( "more" ).asBool() && paged.get( "lines" ).at( 0 ).get( "seq" ).asNumber() == next - 1,
		       "Q1 read_log{since,limit}: oldest first, more:true when lines wait: " + msg( paged ) );
		AgentLogRing::Instance().MarkCleared();
		const JsonValue cleared = call( sid, "read_log", "{}" );
		Check( cleared.get( "lines" ).size() == 0, "Q1 read_log after the user cleared the drawer: empty, as the drawer is" );
		GlobalLog()->PrintEx( eLog_Warning, "q-log after the clear" );
		Check( call( sid, "read_log", "{}" ).get( "lines" ).size() == 1, "Q1 ... and new lines show" );
		// Review P2-2: a cursor older than the clear starts at the clear -- never a line the drawer no longer shows.
		const JsonValue zero = call( sid, "read_log", "{\"since\":0,\"limit\":200}" );
		Check( zero.get( "lines" ).size() == 1 && zero.get( "lines" ).at( 0 ).get( "text" ).asString() == "q-log after the clear" &&
		       JsonSerialize( zero ).find( "q-log warning one" ) == std::string::npos && !zero.has( "missed" ),
		       "Q1 MONEY: read_log{since:0} after a clear returns only what the drawer shows: " + msg( zero ) );
		const JsonValue overLimit = call( sid, "read_log", "{\"limit\":201}" );
		Check( overLimit.has( "rpcError" ) && overLimit.get( "rpcError" ).get( "code" ).asNumber() == -32602,
		       "Q1 read_log{limit:201} is -32602, as the schema's 1-200 says" );
		const JsonValue bad = call( sid, "read_log", "{\"since\":-1}" );
		Check( bad.has( "rpcError" ) && bad.get( "rpcError" ).get( "code" ).asNumber() == -32602, "Q1 read_log{since:-1} is -32602" );
		const JsonValue badLimit = call( sid, "read_log", "{\"limit\":0}" );
		Check( badLimit.has( "rpcError" ), "Q1 read_log{limit:0} is -32602" );
		// The ring is bounded, and says what a reader missed.
		const JsonValue first = call( sid, "read_log", "{\"since\":0,\"limit\":1}" );
		for( std::size_t i = 0; i < AgentLogRing::kCapacity + 10; ++i ) AgentLogRing::Instance().Append( eLog_Warning, "q-log flood" );
		const JsonValue flooded = call( sid, "read_log", "{\"since\":" + std::to_string( (long long)first.get( "next" ).asNumber() ) + ",\"limit\":200}" );
		Check( flooded.get( "missed" ).asNumber() > 0 && flooded.get( "lines" ).size() == 200 && flooded.get( "more" ).asBool(),
		       "Q1 read_log: the ring keeps the last lines and counts what a slow reader missed: " + JsonSerialize( flooded.get( "missed" ) ) );
		std::string longLine( 5000, 'x' );
		AgentLogRing::Instance().Append( eLog_Warning, longLine.c_str() );
		const JsonValue tail = call( sid, "read_log", "{\"limit\":200}" );
		std::size_t total = 0;
		for( std::size_t i = 0; i < tail.get( "lines" ).size(); ++i ) total += tail.get( "lines" ).at( i ).get( "text" ).asString().size();
		Check( tail.get( "lines" ).at( tail.get( "lines" ).size() - 1 ).get( "text" ).asString().size() <= 1000 && total <= 24 * 1024,
		       "Q1 read_log is bounded: a line at 1,000 bytes, an answer at 24 KB (" + std::to_string( total ) + ")" );
		AgentLogRing::Instance().MarkCleared();
	}

	// --- Q3 undo / redo of a harness's own edit.
	const std::string label = "claude-code: insert_chunk sphere_geometry q_ball";
	{
		const JsonValue ins = call( sid, "insert_chunk", InsertArgs( "q_ball" ) );
		Check( DocText( S.job ).find( "q_ball" ) != std::string::npos, "Q3 (premise) the harness inserts q_ball: " + msg( ins ) );
		const JsonValue a = call( sid, "app_state", "{}" );
		Check( a.get( "history" ).get( "undo" ).get( "label" ).asString() == label && a.get( "history" ).get( "undo" ).get( "available" ).asBool() &&
		       a.get( "scene" ).get( "unsavedChanges" ).asBool() && a.get( "scene" ).get( "unsavedReasons" ).size() == 1 &&
		       a.get( "scene" ).get( "unsavedReasons" ).at( 0 ).asString() == "edits", "Q1 history.undo is the Edit menu's label, and the scene is unsaved: " + msg( a.get( "history" ) ) );
		const std::uint64_t before = rev();
		const std::size_t act0 = C.ListAgentActivity( 0 ).size();
		const JsonValue u = call( sid, "undo", "{}" );
		Check( ok( u ) && u.get( "undone" ).asString() == label && DocText( S.job ).find( "q_ball" ) == std::string::npos,
		       "Q3 undo takes the step back, and names it: " + msg( u ) );
		Check( u.get( "redo" ).get( "available" ).asBool() && u.get( "redo" ).get( "label" ).asString() == label &&
		       u.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( rev() ) && rev() > before,
		       "Q3 undo: the redo is the step, the head moved on" );
		Check( std::string( C.RedoLabel().c_str() ) == label || RedoLabelOf( S.controller ) == label, "Q3 MONEY: the window's Edit menu offers the same redo" );
		const std::vector<SceneEditController::AgentActivityEntry> act = C.ListAgentActivity( 0 );
		Check( act.size() == act0 + 1 && act.back().verb == "undo" && act.back().summary == label &&
		       act.back().label.compare( 0, 20, "harness:claude-code#" ) == 0 && act.back().undoLabel.empty() &&
		       act.back().headRevision == rev(), "Q3 MONEY: the undo is in the Harness activity list under the client's name" );
		const JsonValue r = call( sid, "redo", "{}" );
		Check( ok( r ) && r.get( "redone" ).asString() == label && DocText( S.job ).find( "q_ball" ) != std::string::npos &&
		       r.get( "undo" ).get( "label" ).asString() == label && !r.get( "redo" ).get( "available" ).asBool( true ),
		       "Q3 redo brings it back: " + msg( r ) );
		const std::vector<SceneEditController::AgentActivityEntry> act2 = C.ListAgentActivity( 0 );
		Check( act2.size() == act0 + 2 && act2.back().verb == "redo" && act2.back().summary == label, "Q3 the redo is listed too" );
		Check( UndoLabelOf( S.controller ) == label, "Q3 the step keeps its author's label after the round trip" );
	}

	// --- ruling 3: a harness may undo the USER's edit; the user's Cmd-Z then redoes nothing of the harness's.
	{
		const SceneEditController::AgentCommitResult u =
			C.ApplyAgentParamEdit( String( "q_ball" ), String( "" ), String( "radius" ), String( "0.4" ), nullptr );
		const std::string userLabel = UndoLabelOf( S.controller );
		Check( u.applied && DocText( S.job ).find( "radius 0.4" ) != std::string::npos && userLabel != label,
		       "Q3 (premise) the user edits q_ball (" + userLabel + ")" );
		const JsonValue h = call( sid, "undo", "{}" );
		Check( ok( h ) && h.get( "undone" ).asString() == userLabel && DocText( S.job ).find( "radius 0.4" ) == std::string::npos,
		       "Q3 MONEY: the harness undoes the user's step, by its label: " + msg( h ) );
		Check( C.Redo() && DocText( S.job ).find( "radius 0.4" ) != std::string::npos, "Q3 the user's Shift-Cmd-Z brings their step back" );
	}

	// --- refusals: nothing changes, and each says why.
	//! One call that must be refused for `reason`, changing nothing (the state is read right before it).
	const auto refused = [&]( const char* verb, const char* reason, bool retriable, const std::string& what ) {
		const std::uint64_t r0 = rev(); const unsigned d0 = depth(), rd0 = redos();
		const std::string doc0 = DocText( S.job );
		const JsonValue v = call( sid, verb, "{}" );
		Check( !ok( v ) && v.get( "reason" ).asString() == reason && v.get( "retriable" ).asBool( !retriable ) == retriable &&
		       !v.get( "message" ).asString().empty() && rev() == r0 && depth() == d0 && redos() == rd0 && DocText( S.job ) == doc0,
		       "Q3 " + what + ": refused (" + reason + "), nothing changed: " + JsonSerialize( v ).substr( 0, 300 ) );
	};
	{
		refused( "redo", "nothing_to_redo", false, "redo with an empty redo stack" );
		C.BeginPropertyScrub();
		refused( "undo", "user_gesture", true, "undo while the user scrubs a property" );
		C.EndPropertyScrub();
		Check( C.OnTimeScrubBegin(), "Q3 (premise) the user grabs the playhead" );
		refused( "undo", "user_gesture", true, "undo while the user drags the playhead" );
		C.OnTimeScrubEnd();
	}
	{
		// A pointer drag in the viewport (an orbit), held.
		C.SetTool( SceneEditController::Tool::OrbitCamera );
		C.OnPointerDown( Point2( 4, 4 ) );
		C.OnPointerMove( Point2( 6, 5 ) );
		Check( C.ForTest_PointerDown(), "Q3 (premise) the user is dragging" );
		refused( "undo", "user_gesture", true, "undo during a viewport drag" );
		C.OnPointerUp( Point2( 6, 5 ) );
		C.SetTool( SceneEditController::Tool::Select );
	}
	{
		Check( C.PlaybackPlay( 30, /*loop=*/true ), "Q3 (premise) the user plays the timeline" );
		const JsonValue a = call( sid, "app_state", "{}" );
		Check( a.get( "timeline" ).get( "playing" ).asBool() && a.get( "timeline" ).get( "owner" ).asString() == "user" &&
		       a.get( "timeline" ).get( "loop" ).asBool() && a.get( "timeline" ).get( "fps" ).asNumber() > 0,
		       "Q1 timeline while the user plays: owner user, looping: " + msg( a.get( "timeline" ) ) );
		refused( "undo", "playing", true, "undo while the timeline plays" );
		C.PlaybackPause();
	}
	{
		std::atomic<bool> rendering( false ), release( false );
		std::thread render( [&]() {
			C.RunPreviewRenderParked( [&]() {
				rendering.store( true );
				for( int i = 0; i < 10000 && !release.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
			} );
		} );
		for( int i = 0; i < 5000 && !rendering.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
		Check( rendering.load(), "Q3 (premise) a render owns the scene" );
		const auto t0 = std::chrono::steady_clock::now();
		refused( "undo", "render_owns_scene", true, "undo behind a render" );
		const JsonValue a = call( sid, "app_state", "{}" );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		Check( a.get( "render" ).get( "sceneOwnedByRender" ).asBool() && !a.has( "history" ) && !a.get( "scene" ).has( "headVersion" ) &&
		       JsonSerialize( a.get( "unavailable" ) ).find( "render owns the scene" ) != std::string::npos && ms < 1000,
		       "Q1 app_state behind a render: answers at once, says what it could not read: " + msg( a ) );
		release.store( true );
		render.join();
	}
	// The step refused by the window itself (a batch whose inverse would not derive) is covered by the
	// controller's own suite (the notice); here: the transaction gate.
	{
		Check( C.BeginTransaction(), "Q3 (premise) a transaction is open" );
		refused( "undo", "transaction_open", true, "undo inside an open transaction" );
		C.EndTransaction();
	}

	// --- the harness's revision ring survives a shared undo; stale bases and tickets still refuse.
	{
		const JsonValue ins = call( sid, "insert_chunk", InsertArgs( "q_ring" ) );
		const double withRing = ins.get( "headVersion" ).get( "revision" ).asNumber();
		Check( DocText( S.job ).find( "q_ring" ) != std::string::npos && withRing == static_cast<double>( rev() ), "Q3 (premise) q_ring inserted at " + msg( ins.get( "headVersion" ) ) );
		// The undo comes straight after the insert: nothing else recorded the head it starts from.
		const JsonValue u = call( sid, "undo", "{}" );
		Check( ok( u ) && DocText( S.job ).find( "q_ring" ) == std::string::npos, "Q3 undo takes q_ring back" );
		const std::string base = "{\"uuid\":" + std::to_string( S.job->GetCstHeadVersion().uuid ) + ",\"revision\":" + std::to_string( (long long)withRing ) + "}";
		const JsonValue conflict = call( sid, "propose_patch", "{\"target\":\"q_ball\",\"param\":\"radius\",\"value\":\"0.3\",\"baseHeadVersion\":" + base + "}" );
		Check( conflict.get( "status" ).asString() == "conflict" && DocText( S.job ).find( "radius 0.3" ) == std::string::npos,
		       "Q3 an edit based on the head before the undo conflicts: " + msg( conflict ) );
		const JsonValue back = call( sid, "revert_to_revision", "{\"revision\":" + std::to_string( (long long)withRing ) + "}" );
		Check( back.get( "applied" ).asBool() && DocText( S.job ).find( "q_ring" ) != std::string::npos,
		       "Q3 MONEY: revert_to_revision returns to the head the undo started from (the undo recorded it): " + msg( back ) );
		const JsonValue ticket = call( sid, "build_element", "{\"element\":\"qcart\",\"height\":1}" );
		Check( !ticket.get( "ticket" ).asString().empty(), "Q3 (premise) a hand-off ticket bound to this head" );
		const JsonValue u2 = call( sid, "undo", "{}" );
		Check( ok( u2 ) && DocText( S.job ).find( "q_ring" ) == std::string::npos && u2.get( "undone" ).asString().find( "revert_to_revision" ) != std::string::npos,
		       "Q3 and the revert is itself one step the harness can undo: " + msg( u2 ) );
		const std::string answer = "{\"ticket\":\"" + ticket.get( "ticket" ).asString() +
			"\",\"completion\":\"sphere_geometry\\n{\\n\\tname qcart_ball\\n\\tradius 0.25\\n}\\n\"}";
		const JsonValue stale = call( sid, "build_element", answer );
		Check( stale.get( "refusal" ).asString() == "head_moved" && DocText( S.job ).find( "qcart_ball" ) == std::string::npos,
		       "Q3 a ticket issued before the undo is refused (head_moved): " + msg( stale ) );
	}

	// --- a harness's undo leaves the selection to the window's next poll.
	{
		C.SetSelection( SceneEditController::Category::Object, String( "obj_sph" ) );
		const JsonValue ins = call( sid, "insert_chunk", "{\"chunkText\":\"standard_object\\n{\\n\\tname q_obj\\n\\tgeometry q_ball\\n\\tmaterial mat_diffuse\\n}\\n\"}" );
		Check( ins.get( "status" ).asString() == "applied", "Q3 (premise) the harness adds q_obj: " + msg( ins ) );
		C.SetSelection( SceneEditController::Category::Object, String( "q_obj" ) );
		C.PublishHostWindowState( host );
		const JsonValue u = call( sid, "undo", "{}" );
		Check( ok( u ) && std::string( C.GetSelectionName().c_str() ) == "q_obj", "Q3 the undo removed q_obj; the selection is the window's to clear" );
		for( int i = 0; i < 200 && std::string( C.GetSelectionName().c_str() ) == "q_obj"; ++i ) {
			C.PublishHostWindowState( host );
			std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
		}
		Check( std::string( C.GetSelectionName().c_str() ).empty(), "Q3 the window's next poll drops the selection of the gone object" );
		Check( call( sid, "app_state", "{}" ).get( "selection" ).get( "name" ).asString().empty(), "Q1 ... and app_state shows no selection" );
	}

	// --- nothing to undo.
	{
		// Every step undoes, including inserts recorded before the revert_to_revision and the orbit drag above
		// re-parsed the document (the stale-index Cmd-Z, fixed in this round).
		for( int i = 0; i < 100 && depth() > 0; ++i ) {
			const JsonValue u = call( sid, "undo", "{}" );
			if( !ok( u ) ) { Check( false, "Q3 every step of the history undoes: " + msg( u ) ); break; }
		}
		Check( depth() == 0, "Q3 MONEY: the whole history undoes (no step stuck behind a re-parse)" );
		refused( "undo", "nothing_to_undo", false, "undo with nothing left" );
	}

	// --- Revoke: an undo accepted for dispatch when the user revokes does not land; Revoke re-applies nothing.
	{
		Check( call( sid, "redo", "{}" ).get( "ok" ).asBool() && call( sid, "redo", "{}" ).get( "ok" ).asBool(), "Q3 (premise) two steps redone" );
		const std::uint64_t r0 = rev(); const unsigned d0 = depth(), rd0 = redos();
		std::atomic<bool> armed( true ), entered( false );
		AgentHarnessEndpoint* epp = &ep;
		ep.ForTest_SetDispatchHook( [&armed, &entered, epp]() {
			if( !armed.exchange( false ) ) return;
			entered.store( true );
			for( int i = 0; i < 1000 && !epp->ForTest_IsRevoking(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		} );
		HttpResp raced;
		std::thread client( [&]() { raced = Post( ep.Port(), ep.Token(), sid, Call( ++id, "undo", "{}" ) ); } );
		for( int i = 0; i < 1000 && !entered.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		Check( entered.load(), "Q3 (premise) the undo was accepted for dispatch" );
		ep.SetAccess( HarnessAccess::Review );
		client.join();
		ep.ForTest_SetDispatchHook( std::function<void()>() );
		Check( rev() == r0 && depth() == d0 && redos() == rd0 && raced.body.find( "revoked" ) != std::string::npos,
		       "Q3 MONEY: an undo racing the revoke changes nothing (" + raced.body.substr( 0, 200 ) + ")" );
		sid = connect();
		const JsonValue u = call( sid, "undo", "{}" );
		Check( ok( u ), "Q3 (premise) a new session's undo lands" );
		const std::uint64_t r1 = rev(); const unsigned d1 = depth(), rd1 = redos();
		ep.SetAccess( HarnessAccess::Review );
		Check( rev() == r1 && depth() == d1 && redos() == rd1, "Q3 MONEY: Revoke re-applies nothing: the undone step waits on the redo stack for the user" );
		Check( C.Redo() && redos() < rd1 && UndoLabelOf( S.controller ) == u.get( "undone" ).asString(),
		       "Q3 ... and the user's Shift-Cmd-Z brings it back" );
		sid = connect();
	}

	// --- review P3: the output-path jail holds for a shared undo.  The user adds a simulation that caches outside
	// the project root after this session armed, then removes it; the harness's undo would bring it back.
	{
		const std::string outside = "/tmp/q_outside_" + std::to_string( (long)getpid() ) + "/q_out";
		const std::string chunk = "cloth_simulation\n{\n\tname q_out\n\tvertices_u 5\n\tvertices_v 5\n\tframes 3\n\tsubsteps 2\n"
			"\torigin 0 1 0\n\tcache " + outside + "\n\tpin u0v0\n}\n";
		const SceneEditController::AgentCommitResult ins = C.ApplyAgentInsertChunk( String( chunk.c_str() ), nullptr );
		Check( ins.applied, "Q3 (premise) the user adds a simulation caching outside the project root: " + std::string( ins.message.c_str() ) );
		const SceneEditController::AgentCommitResult rem = C.ApplyAgentRemoveChunk( String( "q_out" ), String(), nullptr );
		Check( rem.applied && DocText( S.job ).find( "q_out" ) == std::string::npos, "Q3 (premise) ... and removes it" );
		refused( "undo", "output_path", false, "MONEY: an undo that would bring back an output path outside the root" );
		Check( UndoOnce( S.controller ) && DocText( S.job ).find( outside ) != std::string::npos,
		       "Q3 the user's own Cmd-Z is not jailed: it brings the simulation back" );
		const JsonValue r = call( sid, "redo", "{}" );
		Check( ok( r ) && DocText( S.job ).find( "q_out" ) == std::string::npos, "Q3 the harness's redo (which removes it) is allowed: " + msg( r ) );
	}

	// --- a step the window itself refuses: the harness gets the user's notice, with its reason (not "see log").
	{
		C.Editor().PushAgentChunkCrudEdit( /*isInsert*/ false, String( "q_ghost" ), String( "lambertian_material" ),
			String( "lambertian_material\n{\nname q_ghost\nreflectance no_such_painter\n}\n" ), 0, false );
		const JsonValue u = call( sid, "undo", "{}" );
		Check( !ok( u ) && u.get( "reason" ).asString() == "refused" && !u.get( "retriable" ).asBool( true ) &&
		       u.get( "message" ).asString().find( "was refused and nothing changed" ) != std::string::npos &&
		       u.get( "message" ).asString().find( "would not derive" ) != std::string::npos,
		       "Q3 a step the window refuses answers with the user's notice and its reason: " + msg( u ) );
	}

	// --- GuiReview sees none of the four; GuiFull lists all four.
	{
		HttpResp tl = Post( ep.Port(), ep.Token(), sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		for( const char* v : { "\"app_state\"", "\"read_log\"", "\"undo\"", "\"redo\"" } )
			Check( tl.body.find( v ) != std::string::npos, std::string( "Q GuiFull lists " ) + v );
		ep.SetAccess( HarnessAccess::Review );
		const std::string rs = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		HttpResp rl = Post( ep.Port(), ep.Token(), rs, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		for( const char* v : { "app_state", "read_log", "undo", "redo" } ) {
			Check( rl.body.find( std::string( "\"" ) + v + "\"" ) == std::string::npos, std::string( "Q GuiReview does not list " ) + v );
			const std::string body = Post( ep.Port(), ep.Token(), rs, Call( 900, v, "{}" ) ).body;
			Check( HasMethodNotFound( body ), std::string( "Q GuiReview: " ) + v + " is -32601: " + body.substr( 0, 200 ) );
		}
	}
	ep.Stop();
	S.Close();

	// --- review P3: a closing scene says so (not retriable), instead of "render owns the scene".
	{
		LiveScene T;
		Check( T.Open( scenePath ), "Q (premise) another window opens" );
		if( T.controller ) {
			T.controller->PrepareForDestruction();
			SceneEditController::HarnessAppStateRead st;
			T.controller->ReadHarnessAppState( st, 50 );
			Check( st.sceneClosing && !st.sceneRead && st.sceneReason == "the scene is closing", "Q1 app_state of a closing scene: " + st.sceneReason );
			const SceneEditController::HarnessHistoryResult h = T.controller->HarnessUndoRedo( false,
				SceneEditController::AgentEditAttribution( String( "harness:t#1" ), String( "undo" ) ), std::function<bool()>() );
			Check( !h.ok && h.reason == "scene_closing" && !h.retriable, "Q3 undo of a closing scene: scene_closing, not retriable: " + h.reason );
			T.Close();
		}
	}

	// --- headless: the scene part only.
	{
		AgentMcpAdapter h( AgentSession::LoadFromFile( scenePath ), AgentAutonomy::Commit, McpSessionClass::Headless );
		const auto hcall = [&]( const std::string& verb, const std::string& args ) {
			JsonValue env, inner; std::string e;
			JsonParse( h.HandleLine( Call( ++id, verb, args ) ), env, e );
			if( env.has( "error" ) ) { inner = JsonValue::MakeObject(); inner.set( "rpcError", env.get( "error" ) ); return inner; }
			JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
			return inner;
		};
		JsonValue a = hcall( "app_state", "{}" );
		Check( ok( a ) && a.get( "surface" ).asString() == "headless" && a.get( "scene" ).get( "path" ).asString() == scenePath &&
		       !a.get( "scene" ).get( "unsavedChanges" ).asBool( true ) && a.get( "scene" ).get( "headVersion" ).get( "uuid" ).asNumber() > 0 &&
		       !a.get( "window" ).get( "available" ).asBool( true ) && !a.has( "history" ) && !a.has( "timeline" ),
		       "Q1 headless app_state: the scene part, and no window: " + msg( a ) );
		hcall( "insert_chunk", InsertArgs( "q_headless" ) );
		a = hcall( "app_state", "{}" );
		Check( a.get( "scene" ).get( "unsavedChanges" ).asBool() && a.get( "scene" ).get( "unsavedReasons" ).size() == 1 &&
		       a.get( "scene" ).get( "unsavedReasons" ).at( 0 ).asString() == "edits",
		       "Q1 headless: an edit makes it unsaved (the document against its file), reason edits" );
		Check( ok( hcall( "read_log", "{}" ) ), "Q1 headless read_log answers" );
		for( const char* v : { "undo", "redo" } ) {
			const JsonValue r = hcall( v, "{}" );
			Check( r.has( "rpcError" ) && r.get( "rpcError" ).get( "code" ).asNumber() == -32601, std::string( "Q3 headless: " ) + v + " is not routable" );
		}
	}
}

//! Doc 94 Q4: a sphere that leaves the frame between 0 and 10 s, a light, and an interactive cloth whose
//! simulated mesh makes the scene render through the prepared path (the one that posed everything at the
//! animation's start).
static std::string Q4SceneText( bool withCloth )
{
	std::string t = SceneText( "q4_marker" ) +
		"\nomni_light\n{\n\tname q4_light\n\tpower 400\n\tcolor 1 1 1\n\tposition 0 0 3\n}\n"
		"\nanimation_options\n{\n\ttime_start 0\n\ttime_end 10\n\tnum_frames 101\n}\n"
		"\ntimeline\n{\n\telement_type object\n\telement obj_sph\n\tparam position\n\n\ttime 0\n\tvalue 0 0 0\n\n\ttime 10\n\tvalue 3 0 0\n}\n";
	if( withCloth )
		t += "\ncloth_simulation\n{\n\tname flag\n\tmode interactive\n\tvertices_u 9\n\tvertices_v 9\n\tframes 1801\n"
			"\torigin -0.5 1 0.5\n\tpace_ms 0\n\tpin u0v0\n\tpin u1v0\n}\n"
			"\nsimulated_mesh_geometry\n{\n\tname flag_mesh\n\tsource flag.surface\n\tdouble_sided TRUE\n}\n"
			"\nstandard_object\n{\n\tname flag_obj\n\tgeometry flag_mesh\n\tmaterial mat_diffuse\n}\n";
	return t;
}

static void TestQ4( const std::string& scenePath, const std::string& jobScenePath )
{
	std::printf( "=== 16. Doc 94 Q4: timeline transport ===\n" );
	using Clock = std::chrono::steady_clock;
	const auto waitFor = [&]( const std::function<bool()>& done, int ms ) {
		const Clock::time_point t0 = Clock::now();
		while( !done() ) {
			if( std::chrono::duration<double, std::milli>( Clock::now() - t0 ).count() > ms ) return false;
			std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
		}
		return true;
	};
	{ std::string e; RISE::Simulation::RegisterBuiltinSolvers( e ); }
	LiveScene S;
	Check( S.Open( scenePath ), "Q4 the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q4_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q4 Start(Full): " + err );
	int id = 700;
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		return Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const auto call = [&]( const std::string& sid, const std::string& verb, const std::string& args ) {
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) );
		JsonValue env, inner; std::string e;
		JsonParse( h.body, env, e );
		if( env.has( "error" ) ) { inner = JsonValue::MakeObject(); inner.set( "rpcError", env.get( "error" ) ); return inner; }
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		if( env.get( "result" ).get( "isError" ).asBool( false ) ) { JsonValue w = JsonValue::MakeObject(); w.set( "rpcError", inner ); return w; }
		return inner;
	};
	const auto tl = [&]( const std::string& sid, const std::string& args ) { return call( sid, "timeline", args ); };
	const auto msg = []( const JsonValue& v ) { return JsonSerialize( v ).substr( 0, 400 ); };
	const auto ok = []( const JsonValue& v ) { return v.get( "ok" ).asBool( false ); };
	const auto now = [&]() { return static_cast<double>( C.Editor().LastSceneTime() ); };
	const auto playing = [&]() { Implementation::PlaybackStatus st; C.GetPlaybackStatus( st ); return st.playing; };
	const auto depth = [&]() { return C.Editor().History().UndoDepth(); };
	const auto redos = [&]() { return C.Editor().History().RedoDepth(); };
	const auto near = []( double a, double b ) { return std::fabs( a - b ) < 1e-9; };
	//! The window's poll (the test thread is the window): what its transport would show.
	const auto poll = [&]( double shown ) {
		SceneEditController::PlayheadPoll p;
		for( int i = 0; i < 20 && !p.moved && !p.harnessPlays; ++i ) { p = C.PollPlayhead( shown ); std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); }
		return p;
	};
	const auto timelineRows = [&]() {
		std::vector<SceneEditController::AgentActivityEntry> rows;
		for( const auto& e : C.ListAgentActivity( 0 ) ) if( e.verb == "timeline" ) rows.push_back( e );
		return rows;
	};

	std::string sid = connect();

	// --- the user's stacks: one undo step of the harness's, and a redo pending.  Nothing below may touch them.
	Check( C.PlaybackSeek( 2.0 ) && near( now(), 2.0 ), "Q4 (premise) the user has the playhead at 2 s" );
	Post( ep.Port(), ep.Token(), sid, Call( ++id, "insert_chunk", InsertArgs( "q4_redo" ) ) );
	Post( ep.Port(), ep.Token(), sid, Call( ++id, "insert_chunk", InsertArgs( "q4_undo" ) ) );
	Check( UndoOnce( S.controller ), "Q4 (premise) a redo is pending" );
	const std::string undo0 = UndoLabelOf( S.controller ), redo0 = RedoLabelOf( S.controller );
	const unsigned int depth0 = depth(), redos0 = redos();
	const auto stacksUntouched = [&]( const std::string& what ) {
		Check( depth() == depth0 && redos() == redos0 && UndoLabelOf( S.controller ) == undo0 && RedoLabelOf( S.controller ) == redo0,
		       "Q4 MONEY: " + what + " leaves the undo and redo stacks alone (" + std::to_string( depth() ) + "/" + std::to_string( redos() ) + ")" );
	};

	// --- seek with nothing playing: the user's playhead moves, and the status comes back in the same answer.
	{
		const JsonValue s = tl( sid, "{\"action\":\"seek\",\"time\":6}" );
		Check( ok( s ) && s.get( "changed" ).asBool() && s.get( "action" ).asString() == "seek" && near( s.get( "time" ).asNumber(), 6 ) &&
		       !s.get( "playing" ).asBool( true ) && s.get( "owner" ).asString() == "none" && near( s.get( "restoreTime" ).asNumber( -1 ), 2 ) &&
		       s.get( "start" ).asNumber( -1 ) == 0 && s.get( "end" ).asNumber() == 10 && s.get( "frames" ).asNumber() == 101 &&
		       s.get( "animated" ).asBool() && near( now(), 6 ), "Q4 seek moves the playhead and answers the timeline: " + msg( s ) );
		const SceneEditController::PlayheadPoll p = poll( 2.0 );
		Check( p.moved && near( p.time, 6 ), "Q4 the window's transport shows it" );
		const std::size_t rows0 = timelineRows().size();
		JsonValue last;
		for( int i = 0; i < 12; ++i ) last = tl( sid, "{\"action\":\"seek\",\"time\":" + std::to_string( 3 + 0.25 * i ) + "}" );
		const auto rows = timelineRows();
		Check( ok( last ) && rows.size() == rows0 && rows.back().count == 13 && rows.back().summary == "seek to 5.75 s (13 calls)" &&
		       rows.back().label.compare( 0, 20, "harness:claude-code#" ) == 0 && rows.back().undoLabel.empty(),
		       "Q4 MONEY: a run of seeks is ONE activity row: " + ( rows.empty() ? std::string() : rows.back().summary ) );
		const JsonValue far = tl( sid, "{\"action\":\"seek\",\"time\":1e9}" );
		Check( ok( far ) && near( far.get( "time" ).asNumber(), 10 ) && near( far.get( "restoreTime" ).asNumber( -1 ), 2 ),
		       "Q4 clamped to the timeline; the restore time is still the user's: " + msg( far ) );
		stacksUntouched( "seeks" );
	}

	// --- play / pause / play / stop.
	{
		JsonValue p = tl( sid, "{\"action\":\"seek\",\"time\":1}" );
		p = tl( sid, "{\"action\":\"play\",\"fps\":20}" );
		Check( ok( p ) && p.get( "playing" ).asBool() && p.get( "owner" ).asString() == "you" && p.get( "fps" ).asNumber() == 20 &&
		       !p.get( "loop" ).asBool( true ) && playing(), "Q4 play: the clock runs, it is yours: " + msg( p ) );
		const JsonValue a = call( sid, "app_state", "{}" );
		Check( a.get( "timeline" ).get( "owner" ).asString() == "you" && a.get( "timeline" ).get( "playing" ).asBool(),
		       "Q4 app_state says whose playback it is: " + msg( a.get( "timeline" ) ) );
		const SceneEditController::PlayheadPoll w = poll( 1.0 );
		Check( w.harnessPlays && C.HarnessPlaysTimeline() && !C.HarnessDrivesPlayback(),
		       "Q4 the window's transport adopts it (as it does a harness's live run), without taking it over" );
		Check( waitFor( [&]() { return now() > 1.5; }, 10000 ), "Q4 the playhead moves" );
		const JsonValue pause = tl( sid, "{\"action\":\"pause\"}" );
		const double at = now();
		Check( ok( pause ) && pause.get( "changed" ).asBool() && !pause.get( "playing" ).asBool( true ) && !playing() &&
		       pause.get( "owner" ).asString() == "none" && near( pause.get( "time" ).asNumber(), at ),
		       "Q4 pause stops it where it is: " + msg( pause ) );
		std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
		Check( near( now(), at ), "Q4 and it stays there" );
		const JsonValue again = tl( sid, "{\"action\":\"pause\"}" );
		Check( ok( again ) && !again.get( "changed" ).asBool( true ) && again.has( "note" ), "Q4 pausing nothing is a no-op: " + msg( again ) );
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":9.5}" ) ), "Q4 (premise) near the end" );
		const JsonValue looped = tl( sid, "{\"action\":\"play\",\"fps\":50,\"loop\":true}" );
		Check( ok( looped ) && looped.get( "loop" ).asBool() && playing(), "Q4 play, looping: " + msg( looped ) );
		Check( waitFor( [&]() { return now() < at; }, 20000 ), "Q4 it wraps at the end" );
		const JsonValue stop = tl( sid, "{\"action\":\"stop\"}" );
		Check( ok( stop ) && stop.get( "changed" ).asBool() && !playing() && near( now(), 2.0 ) && !stop.has( "restoreTime" ) &&
		       near( stop.get( "time" ).asNumber(), 2.0 ), "Q4 MONEY: stop puts the playhead back where the user had it: " + msg( stop ) );
		Check( poll( 7.0 ).moved && near( now(), 2.0 ), "Q4 and the window shows it" );
		const JsonValue stop2 = tl( sid, "{\"action\":\"stop\"}" );
		Check( ok( stop2 ) && !stop2.get( "changed" ).asBool( true ) && near( now(), 2.0 ), "Q4 a second stop changes nothing" );
		stacksUntouched( "play, pause, play and stop" );
		std::string verbs;
		for( const auto& r : timelineRows() ) verbs += r.summary + ";";
		Check( verbs.find( "pause at " ) != std::string::npos && verbs.find( ";play at 50 fps, looping (2 calls);stop, playhead at 2 s;" ) != std::string::npos,
		       "Q4 the activity list names each action: " + verbs );
	}

	// --- refusals.  `refused` asserts nothing changed (time, playing, stacks).
	const auto refused = [&]( const std::string& sidUsed, const std::string& args, const char* reason, bool retriable, const std::string& what ) {
		const bool wasPlaying = playing();
		const double t0 = now();
		const JsonValue v = tl( sidUsed, args );
		Check( !ok( v ) && v.get( "reason" ).asString() == reason && v.get( "retriable" ).asBool( !retriable ) == retriable &&
		       !v.get( "message" ).asString().empty() && v.has( "owner" ) && ( wasPlaying || near( now(), t0 ) ),
		       "Q4 " + what + ": refused (" + reason + "): " + msg( v ) );
		return v;
	};
	{
		Check( C.PlaybackPlay( 30, /*loop=*/true ), "Q4 (premise) the user plays the timeline" );
		for( const char* args : { "{\"action\":\"seek\",\"time\":4}", "{\"action\":\"pause\"}", "{\"action\":\"stop\"}", "{\"action\":\"play\"}" } ) {
			const JsonValue v = refused( sid, args, "user_playing", false, std::string( "MONEY: the user's playback: " ) + args );
			Check( v.get( "message" ).asString().find( "ask them" ) != std::string::npos && v.get( "owner" ).asString() == "user" && playing(),
			       std::string( "Q4 ... it says to ask them, and the user's playback goes on: " ) + args );
		}
		C.PlaybackPause();
		Check( C.OnTimeScrubBegin(), "Q4 (premise) the user grabs the playhead" );
		refused( sid, "{\"action\":\"seek\",\"time\":4}", "user_scrubbing", true, "a seek while the user drags the playhead" );
		refused( sid, "{\"action\":\"play\"}", "user_scrubbing", true, "a play while the user drags the playhead" );
		C.OnTimeScrubEnd();
		std::atomic<bool> rendering( false ), release( false );
		std::thread render( [&]() {
			C.RunPreviewRenderParked( [&]() {
				rendering.store( true );
				for( int i = 0; i < 10000 && !release.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
			} );
		} );
		Check( waitFor( [&]() { return rendering.load(); }, 10000 ), "Q4 (premise) a render owns the scene" );
		const JsonValue v = refused( sid, "{\"action\":\"play\"}", "render_owns_scene", true, "play while a render owns the scene" );
		Check( v.has( "unavailable" ) && !v.has( "start" ), "Q4 ... and the range is said to be unread, not invented: " + msg( v ) );
		refused( sid, "{\"action\":\"seek\",\"time\":4}", "render_owns_scene", true, "seek while a render owns the scene" );
		release.store( true );
		render.join();
		// Another harness session's playback.
		const std::string other = connect();
		Check( ok( tl( other, "{\"action\":\"play\",\"fps\":10,\"loop\":true}" ) ), "Q4 (premise) another session plays" );
		const JsonValue o = refused( sid, "{\"action\":\"seek\",\"time\":4}", "another_harness", true, "a seek while another harness session plays" );
		Check( o.get( "owner" ).asString() == "harness" && o.get( "ownerName" ).asString() == "claude-code",
		       "Q4 ... and owner says another harness's, by name: " + msg( o ) );
		refused( sid, "{\"action\":\"pause\"}", "another_harness", true, "a pause of another session's playback" );
		Check( ok( tl( other, "{\"action\":\"stop\"}" ) ) && !playing(), "Q4 (cleanup) it stops its own" );
	}
	// Arguments: -32602, nothing done.
	{
		const double t0 = now();
		for( const char* args : { "{}", "{\"action\":\"rewind\"}", "{\"action\":\"seek\"}", "{\"action\":\"seek\",\"time\":\"4\"}",
		                          "{\"action\":\"play\",\"time\":4}", "{\"action\":\"pause\",\"fps\":5}", "{\"action\":\"stop\",\"loop\":true}",
		                          "{\"action\":\"play\",\"fps\":0}", "{\"action\":\"play\",\"fps\":2000}", "{\"action\":\"play\",\"loop\":1}",
		                          "{\"action\":\"seek\",\"time\":4,\"speed\":2}" } ) {
			const JsonValue v = tl( sid, args );
			Check( v.get( "rpcError" ).get( "code" ).asNumber() == -32602 && near( now(), t0 ) && !playing(),
			       std::string( "Q4 invalid arguments are -32602: " ) + args + " -> " + msg( v ) );
		}
	}

	// --- the user takes over: their pause, their play, their scrub.  Nothing of the harness's is restored after.
	{
		const double from = now();
		Check( ok( tl( sid, "{\"action\":\"play\",\"fps\":10,\"loop\":true}" ) ), "Q4 (premise) the harness plays" );
		// Its clock has the playhead (nothing to compare a restore against): only the takeover keeps it the user's.
		Check( waitFor( [&]() { return std::fabs( now() - from ) > 0.15; }, 10000 ), "Q4 (premise) the harness's playback moves the playhead" );
		Check( C.PlaybackPause(), "Q4 the user presses the transport's button (pause: the window's stopPreviewPlay)" );
		const double pausedAt = now();
		const JsonValue st0 = tl( sid, "{\"action\":\"stop\"}" );
		Check( ok( st0 ) && !st0.get( "changed" ).asBool( true ) && near( now(), pausedAt ) && !near( now(), from ),
		       "Q4 MONEY: once the user paused it, stop does not take their playhead back to where the harness started: " + msg( st0 ) );
		const JsonValue a = call( sid, "app_state", "{}" );
		Check( !playing() && a.get( "timeline" ).get( "owner" ).asString() == "none" && !C.HarnessPlaysTimeline(),
		       "Q4 the playback is the user's (stopped): " + msg( a.get( "timeline" ) ) );
		Check( C.PlaybackPlay( 30, true ), "Q4 the user plays again" );
		refused( sid, "{\"action\":\"pause\"}", "user_playing", false, "MONEY: after the takeover the harness may not pause it" );
		C.PlaybackPause();
		const double userAt = now();
		const JsonValue st = tl( sid, "{\"action\":\"stop\"}" );
		Check( ok( st ) && !st.get( "changed" ).asBool( true ) && near( now(), userAt ) && !st.has( "restoreTime" ),
		       "Q4 MONEY: after the takeover stop restores nothing: the playhead is where the user left it: " + msg( st ) );
		// A seek, then the user's scrub: the lease is gone.
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":9}" ) ), "Q4 (premise) the harness seeks" );
		Check( C.OnTimeScrubBegin() && C.OnTimeScrub( 7.0 ) && C.OnTimeScrubEnd(), "Q4 the user drags to 7" );
		const JsonValue st2 = tl( sid, "{\"action\":\"stop\"}" );
		Check( ok( st2 ) && near( now(), 7.0 ) && !st2.has( "restoreTime" ), "Q4 after the user's scrub, stop leaves their playhead: " + msg( st2 ) );
	}

	// --- session end restores: revoke (Off), Full -> Review, DELETE, and a render in the way.
	{
		Check( C.PlaybackSeek( 2.0 ) && near( now(), 2.0 ), "Q4 (premise) the user puts the playhead at 2 s" );
		const unsigned int d0 = depth(), r0 = redos();
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":6}" ) ) && near( now(), 6 ), "Q4 (premise) the harness seeks to 6" );
		ep.Stop();
		Check( near( now(), 2.0 ), "Q4 MONEY: revoke (Off) puts the playhead back where the user had it: " + std::to_string( now() ) );
		Check( poll( 6.0 ).moved && depth() == d0 && redos() == r0, "Q4 the window shows it; no undo step, the redo kept" );

		sid = connect();
		Check( ok( tl( sid, "{\"action\":\"play\",\"fps\":10,\"loop\":true}" ) ) && playing(), "Q4 (premise) a harness plays" );
		ep.SetAccess( HarnessAccess::Review );
		Check( !playing() && near( now(), 2.0 ) && !C.HarnessPlaysTimeline(),
		       "Q4 MONEY: Full -> Review stops its playback and restores the playhead: " + std::to_string( now() ) );

		sid = connect();
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":8}" ) ), "Q4 (premise) a harness seeks to 8" );
		const std::string del = RawRequest( ep.Port(), "DELETE /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + ep.Token() +
			"\r\nMcp-Session-Id: " + sid + "\r\nContent-Length: 0\r\n\r\n" );
		Check( del.compare( 0, 12, "HTTP/1.1 200" ) == 0 || del.compare( 0, 12, "HTTP/1.1 204" ) == 0, "Q4 (premise) the client ends its session: " + del.substr( 0, 40 ) );
		Check( waitFor( [&]() { return near( now(), 2.0 ); }, 5000 ), "Q4 MONEY: the session's end (DELETE) restores the playhead: " + std::to_string( now() ) );

		// A render owns the scene when the session ends: restored when it is over.
		sid = connect();
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":5}" ) ), "Q4 (premise) a harness seeks to 5" );
		std::atomic<bool> rendering( false ), release( false );
		std::thread render( [&]() {
			C.RunPreviewRenderParked( [&]() {
				rendering.store( true );
				for( int i = 0; i < 10000 && !release.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
			} );
		} );
		Check( waitFor( [&]() { return rendering.load(); }, 10000 ), "Q4 (premise) a render owns the scene" );
		const Clock::time_point t0 = Clock::now();
		ep.Stop();
		const double stopMs = std::chrono::duration<double, std::milli>( Clock::now() - t0 ).count();
		Check( stopMs < 3000 && near( now(), 5.0 ), "Q4 a revoke behind a render does not wait for it (" + std::to_string( stopMs ) + " ms)" );
		release.store( true );
		render.join();
		Check( waitFor( [&]() { return near( now(), 2.0 ); }, 5000 ), "Q4 MONEY: ... and the playhead is restored when the render ends: " + std::to_string( now() ) );
	}

	// --- the P5 timeline-undo case with a harness in it: the user at 8, the end set to 5, Cmd-Z, Redo kept.
	{
		sid = connect();
		Check( C.OnTimeScrubBegin() && C.OnTimeScrub( 8.0 ) && C.OnTimeScrubEnd(), "Q4 (premise) the user drags to 8" );
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":3}" ) ), "Q4 (premise) a harness seeks to 3" );
		const unsigned int d0 = depth();
		const SceneEditController::AgentCommitResult r =
			C.ApplyAgentParamEdit( String( "" ), String( "animation_options" ), String( "time_end" ), String( "5" ), nullptr );
		Check( r.applied && depth() == d0 + 1, "Q4 (premise) the user shortens the timeline to 5" );
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":4}" ) ), "Q4 the harness seeks again, inside it" );
		ep.Stop();
		double a0 = 0, a1 = 0; unsigned int an = 0;
		const auto readRange = [&]() { for( int i = 0; i < 2000 && !C.GetAnimationOptions( a0, a1, an ); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) ); };
		Check( near( now(), 5.0 ) && depth() == d0 + 1, "Q4 MONEY: the user's 8, clamped to the shortened timeline, and no undo step: " + std::to_string( now() ) );
		Check( UndoOnce( S.controller ), "Q4 Cmd-Z" );
		readRange();
		Check( a1 == 10.0 && redos() == 1, "Q4 MONEY: it undoes the user's edit, and the redo is there" );
		for( int i = 0; i < 5; ++i ) C.PollPlayhead( now() );
		Check( redos() == 1 && C.Redo(), "Q4 MONEY: the window's polls keep it; Redo works" );
		readRange();
		Check( a1 == 5.0, "Q4 ... the timeline ends at 5 again" );
		UndoOnce( S.controller );
		readRange();
		// Something other than the harness moved the playhead after its seek: it stays.
		sid = connect();
		Check( C.PlaybackSeek( 2.0 ), "Q4 (premise) the user at 2" );
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":9}" ) ), "Q4 (premise) a harness seeks to 9" );
		const SceneEditController::AgentCommitResult r2 =
			C.ApplyAgentParamEdit( String( "" ), String( "animation_options" ), String( "time_end" ), String( "8" ), nullptr );
		Check( r2.applied && poll( 9.0 ).moved && near( now(), 8.0 ), "Q4 (premise) the user's edit shortens the timeline; the window's poll clamps the playhead to 8" );
		ep.Stop();
		Check( near( now(), 8.0 ), "Q4 the playhead something else moved after the harness's seek is not restored: " + std::to_string( now() ) );
		UndoOnce( S.controller );
		readRange();
		Check( a1 == 10.0, "Q4 (cleanup) the timeline is 0 .. 10 again" );
	}

	// --- review P1-2: a harness's play that ran to its end, then the user's Cmd-Z: the playhead stays the user's.
	{
		sid = connect();
		Check( C.PlaybackSeek( 1.0 ) && C.OnTimeScrubBegin() && C.OnTimeScrub( 8.0 ) && C.OnTimeScrubEnd() && near( now(), 8.0 ),
		       "Q4 (premise) the user at 1, then drags to 8" );
		Check( ok( tl( sid, "{\"action\":\"play\",\"fps\":100}" ) ), "Q4 (premise) the harness plays, no loop" );
		Check( waitFor( [&]() { return !playing(); }, 20000 ) && near( now(), 10.0 ), "Q4 (premise) its clock stops by itself at the end" );
		Check( UndoOnce( S.controller ) && near( now(), 1.0 ), "Q4 (premise) the user's Cmd-Z takes the drag back: the playhead at 1" );
		ep.Stop();
		Check( near( now(), 1.0 ), "Q4 MONEY: revoke after the harness's playback ran to its end leaves the user's Cmd-Z alone: " + std::to_string( now() ) );
		// The same, with nothing of the user's in between: back where the user had it.
		sid = connect();
		Check( ok( tl( sid, "{\"action\":\"play\",\"fps\":100}" ) ) && waitFor( [&]() { return !playing(); }, 20000 ) && near( now(), 10.0 ),
		       "Q4 (premise) the harness plays to the end again" );
		ep.Stop();
		Check( near( now(), 1.0 ), "Q4 ... and with nothing in between the revoke restores the user's 1: " + std::to_string( now() ) );
	}

	// --- review P3: a harness's looping playback follows an edited range (the window's poll).
	{
		sid = connect();
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":4}" ) ) && ok( tl( sid, "{\"action\":\"play\",\"fps\":20,\"loop\":true}" ) ),
		       "Q4 (premise) the harness plays from 4, looping" );
		const SceneEditController::AgentCommitResult r =
			C.ApplyAgentParamEdit( String( "" ), String( "animation_options" ), String( "time_end" ), String( "5" ), nullptr );
		Check( r.applied && playing(), "Q4 (premise) the user shortens the timeline to 5 while it plays" );
		Implementation::PlaybackStatus st;
		for( int i = 0; i < 200; ++i ) {   // the window's poll never waits: a busy scene is tried at the next one
			C.PollPlayhead( now() );
			C.GetPlaybackStatus( st );
			if( st.end == 5.0 ) break;
			std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		}
		Check( st.playing && st.end == 5.0, "Q4 the window's poll gives the harness's clock the new range: end " + std::to_string( st.end ) );
		double highest = 0;
		const bool wrapped = waitFor( [&]() { highest = std::max( highest, now() ); return highest >= 4.5 && now() < 1.0; }, 8000 );
		Check( wrapped && highest <= 5.0 + 1e-9, "Q4 MONEY: it wraps at the new end, never past it (highest " + std::to_string( highest ) + ")" );
		Check( ok( tl( sid, "{\"action\":\"stop\"}" ) ), "Q4 (cleanup) stop" );
		UndoOnce( S.controller );
		ep.Stop();
	}

	// --- review P3: a render that claims the scene between stop's checks and what it ends: ok, pending, finished after.
	{
		sid = connect();
		Check( C.PlaybackSeek( 2.0 ) && ok( tl( sid, "{\"action\":\"seek\",\"time\":6}" ) ) &&
		       ok( tl( sid, "{\"action\":\"play\",\"fps\":10,\"loop\":true}" ) ), "Q4 (premise) the user at 2; the harness seeks to 6 and plays" );
		std::atomic<bool> rendering( false ), release( false );
		std::thread render;
		S.controller->mOnHarnessStopAdmitted = [&]() {
			render = std::thread( [&]() {
				C.RunPreviewRenderParked( [&]() {
					rendering.store( true );
					for( int i = 0; i < 10000 && !release.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
				} );
			} );
			waitFor( [&]() { return rendering.load(); }, 10000 );
		};
		const JsonValue st = tl( sid, "{\"action\":\"stop\"}" );
		S.controller->mOnHarnessStopAdmitted = nullptr;
		Check( rendering.load(), "Q4 (premise) the render claimed the scene inside the stop" );
		Check( ok( st ) && st.get( "pending" ).asBool() && st.get( "changed" ).asBool() && !playing() && !C.HarnessPlaysTimeline() &&
		       st.has( "note" ), "Q4 MONEY: stop answers ok with what is pending (the playback is stopped; the rest waits for the render): " + msg( st ) );
		release.store( true );
		if( render.joinable() ) render.join();
		Check( waitFor( [&]() { return near( now(), 2.0 ); }, 5000 ), "Q4 MONEY: ... and finishes when the render ends: the user's 2 again: " + std::to_string( now() ) );
		const JsonValue again = tl( sid, "{\"action\":\"stop\"}" );
		Check( ok( again ) && !again.get( "changed" ).asBool( true ) && !again.has( "restoreTime" ), "Q4 nothing of the harness's is left" );
		ep.Stop();
	}

	// --- renders follow the playhead (the prepared path: the scene has a simulated mesh).
	{
		sid = connect();
		const auto mean = [&]( const JsonValue& r ) { return r.get( "meanR" ).asNumber( -1 ) + r.get( "meanG" ).asNumber( -1 ) + r.get( "meanB" ).asNumber( -1 ); };
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":0}" ) ), "Q4 (premise) seek to 0" );
		const JsonValue r0 = call( sid, "render", "{}" );
		Check( ok( tl( sid, "{\"action\":\"seek\",\"time\":10}" ) ), "Q4 (premise) seek to 10: the sphere has left the frame" );
		const JsonValue r10 = call( sid, "render", "{}" );
		Check( mean( r0 ) > 0.01 && mean( r10 ) >= 0 && mean( r10 ) < 0.25 * mean( r0 ),
		       "Q4 MONEY: render draws the moment the playhead shows (" + std::to_string( mean( r0 ) ) + " at 0, " +
		       std::to_string( mean( r10 ) ) + " at 10): " + msg( r10 ) );
		Check( near( now(), 10.0 ), "Q4 and leaves the playhead where it was" );
		ep.Stop();
	}

	// --- with the harness's own live run: one clock.
	{
		sid = connect();
		Check( C.PlaybackSeek( 2.0 ), "Q4 (premise) the user at 2" );
		JsonValue st;
		for( int i = 0; i < 500; ++i ) {
			st = call( sid, "sim_live_start", "{\"simulation\":\"flag\"}" );
			if( st.get( "message" ).asString().find( "still finishing" ) == std::string::npos ) break;
			std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
		}
		Check( ok( st ) && C.LiveSimulationCount() == 1, "Q4 (premise) the harness runs `flag` live: " + msg( st ) );
		const JsonValue pause = tl( sid, "{\"action\":\"pause\"}" );
		Check( ok( pause ) && !playing() && C.LiveSimulationCount() == 1 && pause.get( "liveRun" ).asString() == "flag" &&
		       pause.get( "owner" ).asString() == "you", "Q4 pause halts the run's clock; the run stays, yours: " + msg( pause ) );
		const JsonValue looped = tl( sid, "{\"action\":\"play\",\"loop\":true}" );
		Check( !ok( looped ) && looped.get( "reason" ).asString() == "live_run_plays_once" && !looped.get( "retriable" ).asBool( true ),
		       "Q4 a live run plays once: loop refused: " + msg( looped ) );
		const JsonValue resume = tl( sid, "{\"action\":\"play\"}" );
		Check( ok( resume ) && playing() && resume.get( "owner" ).asString() == "you", "Q4 play resumes it: " + msg( resume ) );
		const JsonValue seek = tl( sid, "{\"action\":\"seek\",\"time\":0.05}" );
		Check( ok( seek ) && seek.get( "playing" ).asBool(), "Q4 seek moves its clock: " + msg( seek ) );
		const JsonValue stop = tl( sid, "{\"action\":\"stop\"}" );
		Check( ok( stop ) && C.LiveSimulationCount() == 0 && !playing() && near( now(), 2.0 ) && C.HarnessPlaybackOwner().empty(),
		       "Q4 MONEY: stop ends its live run too, and the playhead is the user's again: " + msg( stop ) );
		ep.Stop();
		// Review P3: a live run's end clamps the playhead into a shortened timeline; the lease goes on from there.
		sid = connect();
		Check( C.PlaybackSeek( 2.0 ) && ok( tl( sid, "{\"action\":\"seek\",\"time\":9}" ) ), "Q4 (premise) the user at 2; the harness seeks to 9" );
		for( int i = 0; i < 500; ++i ) {
			st = call( sid, "sim_live_start", "{\"simulation\":\"flag\"}" );
			if( st.get( "message" ).asString().find( "still finishing" ) == std::string::npos ) break;
			std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
		}
		Check( ok( st ), "Q4 (premise) and starts `flag` live there: " + msg( st ) );
		const SceneEditController::AgentCommitResult shorter =
			C.ApplyAgentParamEdit( String( "" ), String( "animation_options" ), String( "time_end" ), String( "5" ), nullptr );
		Check( shorter.applied && C.LiveSimulationCount() == 1, "Q4 (premise) the user shortens the timeline to 5; the run goes on" );
		const JsonValue liveStop = call( sid, "sim_live_stop", "{\"simulation\":\"flag\"}" );
		Check( ok( liveStop ) && near( now(), 5.0 ), "Q4 (premise) the run's end puts the playhead back at 9, clamped to 5: " + std::to_string( now() ) );
		ep.Stop();
		Check( near( now(), 2.0 ), "Q4 MONEY: the clamp was the harness's own: the session's end still gives the user their 2: " + std::to_string( now() ) );
		UndoOnce( S.controller );
	}
	S.Close();

	// --- nothing to play; the library's answer.
	{
		LiveScene T;
		Check( T.Open( jobScenePath + ".still.RISEscene" ), "Q4 (premise) a scene with no animation" );
		if( T.controller ) {
			const SceneEditController::HarnessPlaybackResult r =
				T.controller->HarnessTimeline( "harness:t#1", SceneEditController::HarnessTransport::Play, 0, 0, false );
			Check( !r.ok && r.reason == "no_animation" && !r.retriable && !T.controller->HarnessPlaysTimeline(),
			       "Q4 play with nothing to play: no_animation, not retriable: " + r.reason + " " + r.message + ( r.ok ? " (ok)" : "" ) );
			T.Close();
		}
	}

	// --- render jobs render at the window's playhead (bin/rise --render-job).
	{
		LiveScene J;
		Check( J.Open( jobScenePath ), "Q4 (premise) a scene for render jobs (no simulation: jobs play only baked ones)" );
		if( !J.controller ) return;
		AgentHarnessEndpoint jep;
		jep.AttachScene( J.Snapshot() );
		Check( jep.Start( HarnessAccess::Full, opt, err ), "Q4 Start(Full) for jobs: " + err );
		const std::string jsid = Post( jep.Port(), jep.Token(), "", kInitClaude ).sessionId;
		const auto jcall = [&]( const std::string& verb, const std::string& args ) {
			const HttpResp h = Post( jep.Port(), jep.Token(), jsid, Call( ++id, verb, args ) );
			JsonValue env, inner; std::string e;
			JsonParse( h.body, env, e );
			JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
			return inner;
		};
		const auto jobAt = [&]( double t, RenderJobInfo& j ) {
			jcall( "timeline", "{\"action\":\"seek\",\"time\":" + std::to_string( t ) + "}" );
			const JsonValue s = jcall( "render_job_start", "{\"width\":16,\"height\":16,\"samples\":4}" );
			const std::string jid = s.get( "jobId" ).asString();
			const bool done = !jid.empty() && RenderJobManager::Instance().Wait( jid, 60000, j ) && j.state == RenderJobState::Finished;
			return std::make_pair( done, s );
		};
		RenderJobInfo j0, j10;
		const auto a = jobAt( 0, j0 );
		const auto b = jobAt( 10, j10 );
		Check( a.first && b.first && j0.haveMean && j10.haveMean, "Q4 (premise) both jobs finish: " + msg( a.second ) + " " + msg( b.second ) );
		Check( near( b.second.get( "job" ).get( "sceneTime" ).asNumber( -1 ), 10 ) && j10.hasSceneTime && near( j10.sceneTime, 10 ),
		       "Q4 a window's job records the playhead it renders at: " + msg( b.second.get( "job" ) ) );
		const double m0 = j0.meanLinear[0] + j0.meanLinear[1] + j0.meanLinear[2];
		const double m10 = j10.meanLinear[0] + j10.meanLinear[1] + j10.meanLinear[2];
		Check( m0 > 0.01 && m10 < 0.25 * m0, "Q4 MONEY: render_job_start renders the moment the playhead shows (" +
		       std::to_string( m0 ) + " at 0, " + std::to_string( m10 ) + " at 10)" );
		// The playhead outside the timeline the snapshot describes (the end shortened, no poll since): clamped.
		{
			jcall( "timeline", "{\"action\":\"seek\",\"time\":8}" );
			const SceneEditController::AgentCommitResult r =
				J.controller->ApplyAgentParamEdit( String( "" ), String( "animation_options" ), String( "time_end" ), String( "5" ), nullptr );
			const JsonValue s = jcall( "render_job_start", "{\"width\":16,\"height\":16,\"samples\":1}" );
			Check( r.applied && J.controller->Editor().LastSceneTime() == 8.0 && near( s.get( "job" ).get( "sceneTime" ).asNumber( -1 ), 5 ),
			       "Q4 a job's playhead is clamped to the timeline of its snapshot: " + msg( s.get( "job" ) ) );
			RenderJobInfo jc;
			RenderJobManager::Instance().Wait( s.get( "jobId" ).asString(), 60000, jc );
			UndoOnce( J.controller );
		}
		// A scene with keyframes only renders through Rasterize(): the scrub already posed it at the playhead.
		{
			const auto mean = [&]( const JsonValue& r ) { return r.get( "meanR" ).asNumber( -1 ) + r.get( "meanG" ).asNumber( -1 ) + r.get( "meanB" ).asNumber( -1 ); };
			jcall( "timeline", "{\"action\":\"seek\",\"time\":0}" );
			const JsonValue r0 = jcall( "render", "{}" );
			jcall( "timeline", "{\"action\":\"seek\",\"time\":10}" );
			const JsonValue r10 = jcall( "render", "{}" );
			Check( mean( r0 ) > 0.01 && mean( r10 ) >= 0 && mean( r10 ) < 0.25 * mean( r0 ),
			       "Q4 render of a keyframed-only scene follows the playhead too (" + std::to_string( mean( r0 ) ) + " at 0, " +
			       std::to_string( mean( r10 ) ) + " at 10)" );
		}
		jep.Stop();
		J.Close();
	}
}

//////////////////////////////////////////////////////////////////////
// 17. Doc 94 Q5: view and select, on the window's main thread
//////////////////////////////////////////////////////////////////////

static std::string Q5SceneText()
{
	// A second, named camera (the first is the active one: the document's first camera).
	// An animation (the merge with Q4: the playhead lease beside the view lease).
	return SceneText( "q5_marker" ) +
		"\npinhole_camera\n{\n\tname cam_side\n\tlocation 3.5 0 0\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 50.0\n}\n"
		"\nanimation_options\n{\n\ttime_start 0\n\ttime_end 10\n\tnum_frames 101\n}\n"
		"\ntimeline\n{\n\telement_type object\n\telement obj_sph\n\tparam position\n\n\ttime 0\n\tvalue 0 0 0\n\n\ttime 10\n\tvalue 0.2 0 0\n}\n";
}

//! The stand-in window: its own thread plays the GUI's main thread.  The hook (serve thread, must not block)
//! queues the request id; the window runs it with RunViewRequest, as RenderViewModel does on the main queue.
struct Q5Window
{
	AgentHarnessEndpoint&    ep;
	std::mutex               m;
	std::condition_variable  cv;
	std::deque<std::uint64_t> queue;
	bool                     stop = false;
	bool                     paused = false;    //!< a busy window: requests wait in the queue
	std::string              refusal;
	std::atomic<int>         ran{ 0 };
	std::atomic<int>         changed{ 0 };
	std::atomic<int>         late{ 0 };         //!< runs that found the request gone (abandoned)
	std::thread::id          windowThread;
	std::thread              t;
	explicit Q5Window( AgentHarnessEndpoint& e ) : ep( e ) {}
	void Start()
	{
		ep.SetViewRequestHook( [this]( std::uint64_t id ) {
			std::lock_guard<std::mutex> lk( m );
			queue.push_back( id );
			cv.notify_all();
		} );
		t = std::thread( [this]() {
			windowThread = std::this_thread::get_id();
			std::unique_lock<std::mutex> lk( m );
			for( ;; ) {
				cv.wait( lk, [this]() { return stop || ( !paused && !queue.empty() ); } );
				if( stop ) return;
				const std::uint64_t id = queue.front();
				queue.pop_front();
				const std::string why = refusal;
				lk.unlock();
				const bool did = ep.RunViewRequest( id, why, true );
				++ran;
				if( did ) ++changed;
				lk.lock();
			}
		} );
	}
	void Pause( bool on ) { std::lock_guard<std::mutex> lk( m ); paused = on; cv.notify_all(); }
	//! Let the queued (abandoned) requests run now; count the ones that did nothing.
	void Drain()
	{
		for( ;; ) {
			std::uint64_t id = 0;
			{
				std::lock_guard<std::mutex> lk( m );
				if( queue.empty() ) return;
				id = queue.front();
				queue.pop_front();
			}
			if( !ep.RunViewRequest( id, std::string(), true ) ) ++late;
		}
	}
	void Stop()
	{
		{
			std::lock_guard<std::mutex> lk( m );
			stop = true;
			cv.notify_all();
		}
		if( t.joinable() ) t.join();
		ep.SetViewRequestHook( AgentHarnessEndpoint::ViewRequestHook() );
	}
};

static void TestQ5View( const std::string& scenePath )
{
	std::printf( "=== 17. Doc 94 Q5: view, select, the view lease ===\n" );
	LiveScene S;
	Check( S.Open( scenePath ), "Q5 the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q5_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q5 Start(Full): " + err );
	Q5Window W( ep );
	W.Start();
	int id = 700;
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		return Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const auto call = [&]( const std::string& sid, const std::string& verb, const std::string& args ) {
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) );
		JsonValue env, inner; std::string e;
		JsonParse( h.body, env, e );
		if( env.has( "error" ) ) { inner = JsonValue::MakeObject(); inner.set( "rpcError", env.get( "error" ) ); return inner; }
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		if( env.get( "result" ).get( "isError" ).asBool( false ) ) { JsonValue w = JsonValue::MakeObject(); w.set( "rpcError", inner ); return w; }
		return inner;
	};
	const auto drop = [&]( const std::string& sid ) {
		RawRequest( ep.Port(), "DELETE /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer " + ep.Token() +
			"\r\nMcp-Session-Id: " + sid + "\r\nContent-Length: 0\r\n\r\n" );
	};
	const auto msg = []( const JsonValue& v ) { return JsonSerialize( v ).substr( 0, 400 ); };
	const auto ok = []( const JsonValue& v ) { return v.get( "ok" ).asBool( false ); };
	const auto invalid = []( const JsonValue& v ) {
		const std::string t = JsonSerialize( v );
		return v.has( "rpcError" ) && ( t.find( "-32602" ) != std::string::npos || t.find( "Invalid params" ) != std::string::npos );
	};
	const auto near3 = []( const JsonValue& a, double x, double y, double z ) {
		return a.size() == 3 && std::fabs( a.at( 0 ).asNumber() - x ) < 1e-6 && std::fabs( a.at( 1 ).asNumber() - y ) < 1e-6 &&
		       std::fabs( a.at( 2 ).asNumber() - z ) < 1e-6;
	};
	// Read under the scene lock (the window's getters try-lock and answer "no" while a pass holds it: under load
	// that made a check read a held pose as absent).
	const auto pose = [&]( unsigned int pane, CameraSnapshot& out ) {
		int kind = 0; bool posed = false; std::string mode;
		return C.ForTest_HarnessViewPane( pane, kind, posed, out, mode ) && posed;
	};
	const auto freeFly = [&]( unsigned int pane ) { CameraSnapshot s; return pose( pane, s ); };
	const auto paneKind = [&]( unsigned int pane ) {
		int kind = -1; bool posed = false; std::string mode; CameraSnapshot s;
		C.ForTest_HarnessViewPane( pane, kind, posed, s, mode );
		return kind;
	};
	const auto paneMode = [&]( unsigned int pane ) {
		int kind = -1; bool posed = false; std::string mode; CameraSnapshot s;
		C.ForTest_HarnessViewPane( pane, kind, posed, s, mode );
		return mode;
	};
	const auto rev = [&]() { return S.job->GetCstHeadVersion().revision; };
	SceneEditController::HostWindowState host;
	const auto poll = [&]() { C.PublishHostWindowState( host ); };   // the window's half-second poll (its thread: here the test's)
	poll();
	const std::string sceneCam = S.job->GetActiveCameraName();
	std::string otherCam;
	for( unsigned int i = 0; i < C.CategoryEntityCount( SceneEditController::Category::Camera ); ++i ) {
		const std::string n( C.CategoryEntityName( SceneEditController::Category::Camera, i ).c_str() );
		if( n != sceneCam ) otherCam = n;
	}
	Check( !otherCam.empty() && !sceneCam.empty(), "Q5 (premise) two scene cameras: active '" + sceneCam + "', other '" + otherCam + "'" );
	const bool sideActive = sceneCam == "cam_side";
	const double seed[3] = { sideActive ? 3.5 : 0.0, 0.0, sideActive ? 0.0 : 3.5 };   // the active camera's location
	std::string sid = connect();

	// --- tools/list: GuiFull lists both.
	{
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		Check( h.body.find( "\"name\":\"view\"" ) != std::string::npos && h.body.find( "\"name\":\"select\"" ) != std::string::npos,
		       "Q5 GuiFull lists view and select" );
	}

	// --- refusals before any change: nothing changed, and no lease was taken by a refusal that is not the view's.
	{
		const JsonValue h = call( sid, "view", "{\"action\":\"home\"}" );
		Check( !ok( h ) && h.get( "reason" ).asString() == "no_home" && !h.get( "retriable" ).asBool( true ),
		       "Q5 home with no home view set: no_home, not retriable: " + msg( h ) );
		const JsonValue p = call( sid, "view", "{\"action\":\"free_fly\",\"pane\":1}" );
		Check( !ok( p ) && p.get( "reason" ).asString() == "no_such_pane" && !freeFly( 0 ),
		       "Q5 a pane the layout does not show: no_such_pane: " + msg( p ) );
		const JsonValue sc = call( sid, "view", "{\"action\":\"scene_camera\",\"pane\":0,\"name\":\"cam_side\"}" );
		Check( !ok( sc ) && sc.get( "reason" ).asString() == "refused" && sc.get( "message" ).asString().find( "select" ) != std::string::npos,
		       "Q5 pane 0 is not bound to a named scene camera (it shows the active one; select changes it): " + msg( sc ) );
	}
	// --- strict arguments.
	{
		Check( invalid( call( sid, "view", "{}" ) ), "Q5 view{} (no action) is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"fly\"}" ) ), "Q5 an unknown action is -32602" );
		const JsonValue x = call( sid, "view", "{\"action\":\"home\",\"name\":\"x\"}" );
		Check( invalid( x ) && JsonSerialize( x ).find( "does not belong" ) != std::string::npos,
		       "Q5 MONEY: an argument that does not belong to the action is -32602 and says which it takes: " + msg( x ) );
		Check( invalid( call( sid, "view", "{\"action\":\"axis\"}" ) ), "Q5 axis without axis is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"axis\",\"axis\":\"up\"}" ) ), "Q5 a bad axis is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"mode\",\"mode\":\"objectmap\"}" ) ), "Q5 a mode the viewport does not offer is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"mode\"}" ) ), "Q5 mode with neither mode nor xray is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"free_fly\",\"pane\":9}" ) ), "Q5 pane 9 is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"1 2\"}}" ) ), "Q5 a two-number location is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"fovv\":30}}" ) ), "Q5 an unknown key inside camera is -32602" );
		Check( invalid( call( sid, "view", "{\"action\":\"named_capture\"}" ) ), "Q5 named_capture without name is -32602" );
		Check( invalid( call( sid, "select", "{\"category\":\"rasterizer\",\"name\":\"x\"}" ) ), "Q5 select of a rasterizer is -32602 (it activates; not a view)" );
		Check( invalid( call( sid, "select", "{\"category\":\"object\"}" ) ), "Q5 select with a category and no name is -32602" );
		Check( !freeFly( 0 ) && C.ListAgentActivity( 0 ).empty(), "Q5 nothing changed and nothing is in the activity list" );
	}

	// --- free_fly: from what the pane shows, then at a pose.
	{
		const JsonValue f = call( sid, "view", "{\"action\":\"free_fly\"}" );
		Check( ok( f ) && freeFly( 0 ) && f.get( "viewportCamera" ).get( "source" ).asString() == "free_fly" &&
		       f.get( "viewport" ).get( "panes" ).at( 0 ).get( "camera" ).asString() == "free_fly" && f.get( "pane" ).asNumber( -1 ) == 0,
		       "Q5 free_fly: the pane is free-flying; the answer carries the pane's camera and app_state's viewport: " + msg( f ) );
		Check( near3( f.get( "viewportCamera" ).get( "location" ), seed[0], seed[1], seed[2] ), "Q5 ... seeded from the scene camera's pose" );
		const JsonValue p = call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"4 2 6\",\"lookat\":\"0 0.5 0\",\"fov\":30}}" );
		CameraSnapshot s;
		Check( ok( p ) && pose( 0, s ) && s.location[0] == 4 && s.location[1] == 2 && s.location[2] == 6 && s.lookat[1] == 0.5 &&
		       std::fabs( s.fov * 180.0 / 3.14159265358979323846 - 30 ) < 1e-9,
		       "Q5 MONEY: free_fly at a pose: the window's free-fly pose IS that pose: " + msg( p ) );
		const JsonValue& vc = p.get( "viewportCamera" );
		Check( near3( vc.get( "location" ), 4, 2, 6 ) && std::fabs( vc.get( "fov" ).asNumber() - 30 ) < 1e-9 &&
		       vc.get( "cameraArgument" ).get( "location" ).asString() == "4 2 6",
		       "Q5 the answer's viewportCamera is that pose, with a cameraArgument: " + msg( vc ) );
		// Parts left out keep the pane's view: only fov.
		const JsonValue q = call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"fov\":45}}" );
		Check( ok( q ) && pose( 0, s ) && s.location[0] == 4 && s.location[2] == 6 && std::fabs( s.fov * 180.0 / 3.14159265358979323846 - 45 ) < 1e-9,
		       "Q5 free_fly with only fov keeps the location: " + msg( q ) );
		const JsonValue bad = call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"1 1 1\",\"lookat\":\"1 1 1\"}}" );
		Check( !ok( bad ) && bad.get( "reason" ).asString() == "refused" && pose( 0, s ) && s.location[0] == 4,
		       "Q5 a degenerate pose is refused and changes nothing: " + msg( bad ) );
		// The cameraArgument passes straight to render{camera}: the render and the viewport are the same view.
		const JsonValue r = call( sid, "render", "{\"width\":16,\"height\":16,\"quality\":\"draft\",\"camera\":" +
		                          JsonSerialize( q.get( "viewportCamera" ).get( "cameraArgument" ) ) + "}" );
		Check( r.get( "sameView" ).asBool( false ), "Q5 MONEY: render{camera: viewportCamera.cameraArgument} is sameView:true: " +
		       msg( r.get( "renderCamera" ) ) + " / " + msg( r.get( "viewportCamera" ) ) );
	}

	// --- axis, home, set_home, scene_camera.
	{
		const JsonValue a = call( sid, "view", "{\"action\":\"axis\",\"axis\":\"+y\"}" );
		CameraSnapshot s;
		Check( ok( a ) && pose( 0, s ) && s.location[1] > s.lookat[1] + 1 && std::fabs( s.location[0] - s.lookat[0] ) < 1e-9 &&
		       std::fabs( s.location[2] - s.lookat[2] ) < 1e-9, "Q5 axis +y looks straight down the y axis: " + msg( a ) );
		const JsonValue h = call( sid, "view", "{\"action\":\"set_home\"}" );
		Check( ok( h ) && C.HasHomeView(), "Q5 set_home sets the home view: " + msg( h ) );
		const CameraSnapshot home = s;
		call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"-3 1 2\",\"lookat\":\"0 0 0\"}}" );
		const JsonValue g = call( sid, "view", "{\"action\":\"home\"}" );
		Check( ok( g ) && pose( 0, s ) && s.location[0] == home.location[0] && s.location[1] == home.location[1] &&
		       s.location[2] == home.location[2], "Q5 home goes back to it: " + msg( g ) );
		const JsonValue sc = call( sid, "view", "{\"action\":\"scene_camera\"}" );
		Check( ok( sc ) && !freeFly( 0 ) && sc.get( "viewportCamera" ).get( "source" ).asString() == "scene_camera" &&
		       near3( sc.get( "viewportCamera" ).get( "location" ), seed[0], seed[1], seed[2] ), "Q5 scene_camera returns pane 0 to the scene camera: " + msg( sc ) );
	}

	// --- named views: capture, restore (render{view} agrees), update, the user's own refused, promote (undoable), delete.
	{
		call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"2 3 4\",\"lookat\":\"0 0 0\"}}" );
		const JsonValue c = call( sid, "view", "{\"action\":\"named_capture\",\"name\":\"q5_wide\"}" );
		Check( ok( c ) && C.NamedViewCount() == 1 && JsonSerialize( c.get( "viewport" ).get( "namedViews" ) ).find( "q5_wide" ) != std::string::npos,
		       "Q5 named_capture saves the view; app_state's namedViews lists it: " + msg( c ) );
		const JsonValue again = call( sid, "view", "{\"action\":\"named_capture\",\"name\":\"q5_wide\"}" );
		Check( !ok( again ) && again.get( "reason" ).asString() == "name_taken" && C.NamedViewCount() == 1, "Q5 a taken name is refused" );
		// Q8: the viewport block names the views THIS session captured; capture takes a pane (default 0).
		Check( JsonSerialize( c.get( "viewport" ).get( "namedViewsMine" ) ).find( "q5_wide" ) != std::string::npos,
		       "Q8 namedViewsMine lists the view this session captured: " + msg( c.get( "viewport" ) ) );
		const JsonValue badPane = call( sid, "view", "{\"action\":\"named_capture\",\"pane\":3,\"name\":\"q8_p3\"}" );
		Check( !ok( badPane ) && badPane.get( "reason" ).asString() == "no_such_pane" && C.NamedViewCount() == 1,
		       "Q8 named_capture{pane} past the layout is no_such_pane, nothing captured: " + msg( badPane ) );
		const JsonValue p0 = call( sid, "view", "{\"action\":\"named_capture\",\"pane\":0,\"name\":\"q8_p0\"}" );
		Check( ok( p0 ) && C.NamedViewCount() == 2 && p0.get( "pane" ).asNumber() == 0, "Q8 named_capture{pane:0} captures pane 0: " + msg( p0 ) );
		Check( ok( call( sid, "view", "{\"action\":\"named_delete\",\"name\":\"q8_p0\"}" ) ) && C.NamedViewCount() == 1, "Q8 (cleanup) the extra view is deleted" );
		call( sid, "view", "{\"action\":\"scene_camera\"}" );
		const JsonValue r = call( sid, "view", "{\"action\":\"named_restore\",\"name\":\"q5_wide\"}" );
		CameraSnapshot s;
		Check( ok( r ) && pose( 0, s ) && s.location[0] == 2 && s.location[1] == 3 && s.location[2] == 4,
		       "Q5 named_restore on pane 0 is the panel's restore (free-fly at the view's pose): " + msg( r ) );
		const JsonValue rv = call( sid, "render", "{\"width\":16,\"height\":16,\"quality\":\"draft\",\"view\":\"q5_wide\"}" );
		Check( rv.get( "renderCamera" ).get( "view" ).asString() == "q5_wide" && rv.get( "sameView" ).asBool( false ),
		       "Q5 MONEY: render{view} takes the name view{named_capture} made, and draws the view named_restore shows (sameView): " +
		       msg( rv.get( "renderCamera" ) ) );
		Check( C.CaptureNamedView( String( "users_own" ) ), "Q5 (premise) the user captures a view of their own" );
		const JsonValue uu = call( sid, "view", "{\"action\":\"named_update\",\"name\":\"users_own\"}" );
		const JsonValue ud = call( sid, "view", "{\"action\":\"named_delete\",\"name\":\"users_own\"}" );
		Check( !ok( uu ) && uu.get( "reason" ).asString() == "user_view" && !ok( ud ) && ud.get( "reason" ).asString() == "user_view" &&
		       C.NamedViewCount() == 2, "Q5 MONEY: the user's own named view is neither overwritten nor deleted (it has no undo): " + msg( ud ) );
		call( sid, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"5 5 5\",\"lookat\":\"0 0 0\"}}" );
		const JsonValue up = call( sid, "view", "{\"action\":\"named_update\",\"name\":\"q5_wide\"}" );
		CameraSnapshot vp;
		Check( ok( up ) && C.FindNamedViewPose( String( "q5_wide" ), vp ) && vp.location[0] == 5, "Q5 named_update re-captures a harness's view: " + msg( up ) );
		// Promote: a document edit, one undo step attributed to the client.
		const std::uint64_t r0 = rev();
		const unsigned int d0 = C.Editor().History().UndoDepth();
		const JsonValue pr = call( sid, "view", "{\"action\":\"named_promote\",\"name\":\"q5_wide\",\"cameraName\":\"cam_q5\"}" );
		const std::string doc = DocText( S.job );
		Check( ok( pr ) && pr.get( "camera" ).asString() == "cam_q5" && rev() > r0 && C.Editor().History().UndoDepth() == d0 + 1 &&
		       doc.find( "cam_q5" ) != std::string::npos && S.job->GetActiveCameraName() == "cam_q5",
		       "Q5 MONEY: named_promote writes a camera chunk to the document, makes it active, one undo step: " + msg( pr ) );
		Check( pr.get( "undo" ).get( "label" ).asString().find( "claude-code" ) != std::string::npos &&
		       pr.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( rev() ),
		       "Q5 the step is labelled with the client's name; headVersion is the head: " + msg( pr.get( "undo" ) ) );
		const JsonValue u = call( sid, "undo", "{}" );
		Check( ok( u ) && DocText( S.job ).find( "cam_q5" ) == std::string::npos && S.job->GetActiveCameraName() == sceneCam,
		       "Q5 MONEY: undo takes the promoted camera back, and the active camera with it: " + msg( u ) );
		call( sid, "redo", "{}" );
		Check( DocText( S.job ).find( "cam_q5" ) != std::string::npos, "Q5 ... and redo brings it back" );
		call( sid, "undo", "{}" );
		const JsonValue de = call( sid, "view", "{\"action\":\"named_delete\",\"name\":\"q5_wide\"}" );
		Check( ok( de ) && C.NamedViewCount() == 1 && !C.FindNamedViewPose( String( "q5_wide" ), vp ), "Q5 named_delete removes a harness's view: " + msg( de ) );
		const JsonValue nf = call( sid, "view", "{\"action\":\"named_restore\",\"name\":\"q5_wide\"}" );
		Check( !ok( nf ) && nf.get( "reason" ).asString() == "not_found", "Q5 a view that is gone: not_found" );
		call( sid, "view", "{\"action\":\"scene_camera\"}" );
	}

	// --- per pane: two panes; pane 1's mode, a named scene camera, a named view.
	{
		Check( C.SetViewportLayout( SceneEditController::ViewportLayout::TwoH ), "Q5 (premise) two panes" );
		const JsonValue m = call( sid, "view", "{\"action\":\"mode\",\"pane\":1,\"mode\":\"normals\"}" );
		Check( ok( m ) && std::string( C.GetPaneRenderMode( 1 ) ) == "normals" && m.get( "viewport" ).get( "panes" ).at( 1 ).get( "mode" ).asString() == "normals",
		       "Q5 mode on pane 1: the pane shows normals: " + msg( m ) );
		const JsonValue x = call( sid, "view", "{\"action\":\"mode\",\"xray\":true}" );
		Check( !ok( x ) && x.get( "reason" ).asString() == "refused" && !x.get( "retriable" ).asBool( true ),
		       "Q5 x-ray in a viewport with no interactive renderer (this fixture) is refused, as the user's toggle is: " + msg( x ) );
		const JsonValue sc = call( sid, "view", "{\"action\":\"scene_camera\",\"pane\":1,\"name\":\"" + otherCam + "\"}" );
		Check( ok( sc ) && sc.get( "viewportCamera" ).get( "name" ).asString() == otherCam &&
		       sc.get( "viewport" ).get( "panes" ).at( 1 ).get( "cameraName" ).asString() == otherCam,
		       "Q5 scene_camera binds pane 1 to a named scene camera: " + msg( sc ) );
		const JsonValue nf = call( sid, "view", "{\"action\":\"scene_camera\",\"pane\":1,\"name\":\"nope\"}" );
		Check( !ok( nf ) && nf.get( "reason" ).asString() == "not_found", "Q5 an unknown scene camera: not_found" );
		call( sid, "view", "{\"action\":\"free_fly\",\"pane\":0,\"camera\":{\"location\":\"1 2 3\",\"lookat\":\"0 0 0\"}}" );
		call( sid, "view", "{\"action\":\"named_capture\",\"name\":\"q5_pane\"}" );
		const JsonValue nv = call( sid, "view", "{\"action\":\"named_restore\",\"pane\":1,\"name\":\"q5_pane\"}" );
		Check( ok( nv ) && nv.get( "viewportCamera" ).get( "source" ).asString() == "named_view" &&
		       nv.get( "viewportCamera" ).get( "name" ).asString() == "q5_pane",
		       "Q5 named_restore on pane 1 binds it to the view (it follows the view): " + msg( nv ) );
		const JsonValue f1 = call( sid, "view", "{\"action\":\"free_fly\",\"pane\":1}" );
		Check( ok( f1 ) && f1.get( "viewportCamera" ).get( "source" ).asString() == "free_fly" && f1.get( "pane" ).asNumber() == 1 &&
		       near3( f1.get( "viewportCamera" ).get( "location" ), 1, 2, 3 ), "Q5 free_fly on pane 1 starts from the view it showed: " + msg( f1 ) );
		call( sid, "view", "{\"action\":\"named_delete\",\"name\":\"q5_pane\"}" );
	}

	// --- select.
	{
		const JsonValue o = call( sid, "select", "{\"category\":\"object\",\"name\":\"obj_sph\"}" );
		const JsonValue a = call( sid, "app_state", "{}" );
		Check( ok( o ) && o.get( "selection" ).get( "name" ).asString() == "obj_sph" &&
		       C.GetSelectionCategory() == SceneEditController::Category::Object &&
		       a.get( "selection" ).get( "category" ).asString() == "object" && a.get( "selection" ).get( "name" ).asString() == "obj_sph",
		       "Q5 MONEY: select picks the object; app_state shows it at once (the inspector's selection): " + msg( a.get( "selection" ) ) );
		const JsonValue nf = call( sid, "select", "{\"category\":\"object\",\"name\":\"nothing_here\"}" );
		Check( !ok( nf ) && nf.get( "reason" ).asString() == "not_found" && C.GetSelectionName() == String( "obj_sph" ),
		       "Q5 an unknown entity: not_found, the selection stays" );
		const JsonValue cam = call( sid, "select", "{\"category\":\"camera\",\"name\":\"" + otherCam + "\"}" );
		Check( ok( cam ) && S.job->GetActiveCameraName() == otherCam && cam.get( "viewportCamera" ).get( "available" ).asBool(),
		       "Q5 a camera pick makes it the active camera, as the outliner does: " + msg( cam ) );
		const JsonValue clr = call( sid, "select", "{}" );
		Check( ok( clr ) && C.GetSelectionCategory() == SceneEditController::Category::None &&
		       call( sid, "app_state", "{}" ).get( "selection" ).get( "category" ).asString() == "none", "Q5 select{} clears the selection" );
	}

	// --- the activity list: a run of view calls by one session is one row; select is its own; the promote has its step's row.
	{
		const std::vector<SceneEditController::AgentActivityEntry> act = C.ListAgentActivity( 0 );
		int views = 0, selects = 0, promotes = 0;
		unsigned int viewCount = 0;
		for( const SceneEditController::AgentActivityEntry& e : act ) {
			if( e.verb == "view" && e.label.find( "claude-code" ) != std::string::npos && e.headRevision == 0 ) {
				++views;
				viewCount = std::max( viewCount, e.count );
			}
			if( e.verb == "select" ) ++selects;
			if( e.verb == "view" && !e.undoLabel.empty() && e.summary.find( "named_promote" ) != std::string::npos ) ++promotes;
		}
		Check( views >= 1 && views <= 4 && viewCount >= 5 && selects >= 1 && promotes == 1,
		       "Q5 MONEY: the view calls are in the Harness activity list, grouped (" + std::to_string( views ) + " rows, the largest " +
		       std::to_string( viewCount ) + " calls), selects apart, the promote as its step: " + std::to_string( act.size() ) + " entries" );
	}

	// --- refusals while the user is in the middle of something: nothing changes.
	{
		Check( C.SetViewportLayout( SceneEditController::ViewportLayout::Single ), "Q5 (premise) one pane again" );
		call( sid, "view", "{\"action\":\"scene_camera\"}" );
		const auto refused = [&]( const char* reason, const std::string& what ) {
			const JsonValue v = call( sid, "view", "{\"action\":\"free_fly\"}" );
			Check( !ok( v ) && v.get( "reason" ).asString() == reason && v.get( "retriable" ).asBool() && ( std::string( reason ) == "render_owns_scene" || !freeFly( 0 ) ),   // behind the render the scene lock is the render's
			       "Q5 " + what + ": refused (" + reason + "), nothing changed: " + msg( v ) );
		};
		C.SetTool( SceneEditController::Tool::OrbitCamera );
		C.OnPointerDown( Point2( 4, 4 ) );
		C.OnPointerMove( Point2( 6, 5 ) );
		Check( C.ForTest_PointerDown(), "Q5 (premise) the user is dragging" );
		refused( "user_gesture", "MONEY: a view change during the user's orbit drag" );
		C.OnPointerUp( Point2( 6, 5 ) );
		C.SetTool( SceneEditController::Tool::Select );
		C.BeginPropertyScrub();
		refused( "user_gesture", "a view change while the user scrubs a property" );
		C.EndPropertyScrub();
		Check( C.BeginTransaction(), "Q5 (premise) a transaction is open" );
		refused( "transaction_open", "a view change inside an open transaction" );
		C.EndTransaction();
		std::atomic<bool> rendering( false ), release( false );
		std::thread render( [&]() {
			C.RunPreviewRenderParked( [&]() {
				rendering.store( true );
				for( int i = 0; i < 10000 && !release.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
			} );
		} );
		for( int i = 0; i < 5000 && !rendering.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
		Check( rendering.load(), "Q5 (premise) a render owns the scene" );
		refused( "render_owns_scene", "a view change behind a render" );
		const JsonValue sel = call( sid, "select", "{\"category\":\"object\",\"name\":\"obj_sph\"}" );
		Check( !ok( sel ) && sel.get( "reason" ).asString() == "render_owns_scene", "Q5 select behind a render: render_owns_scene" );
		release.store( true );
		render.join();
		W.refusal = "the user is answering a dialog in the RISE window";
		const JsonValue d = call( sid, "view", "{\"action\":\"free_fly\"}" );
		W.refusal.clear();
		Check( !ok( d ) && d.get( "reason" ).asString() == "window_busy" && d.get( "message" ).asString().find( "dialog" ) != std::string::npos &&
		       !freeFly( 0 ), "Q5 the window's own refusal reaches the harness: " + msg( d ) );
	}

	// --- the main-thread request: a busy window, a request not taken in time, a late run that does nothing.
	{
		ep.ForTest_SetViewRequestWaitMs( 400 );
		W.Pause( true );
		const auto t0 = std::chrono::steady_clock::now();
		const JsonValue v = call( sid, "view", "{\"action\":\"free_fly\"}" );
		const double ms = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - t0 ).count();
		Check( !ok( v ) && v.get( "reason" ).asString() == "window_busy" && v.get( "retriable" ).asBool() && ms < 3000 && !freeFly( 0 ),
		       "Q5 MONEY: a window that does not take the request in time: window_busy, bounded (" + std::to_string( (int)ms ) +
		       " ms), and NOTHING changed (the endpoint never applies it itself): " + msg( v ) );
		const int late0 = W.late.load();
		W.Drain();
		W.Pause( false );
		Check( W.late.load() == late0 + 1 && !freeFly( 0 ), "Q5 MONEY: the window's late run of an abandoned request does nothing" );
		ep.ForTest_SetViewRequestWaitMs( 20000 );
		const auto cancelledBy = [&]( const std::string& how, const std::function<void()>& act ) {
			const std::string s2 = connect();
			W.Pause( true );
			JsonValue answer;
			double took = 0;
			std::thread caller( [&]() {
				const auto c0 = std::chrono::steady_clock::now();
				answer = call( s2, "view", "{\"action\":\"free_fly\"}" );
				took = std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - c0 ).count();
			} );
			for( int i = 0; i < 2000; ++i ) {
				{
					std::lock_guard<std::mutex> lk( W.m );
					if( !W.queue.empty() ) break;
				}
				std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
			}
			act();
			caller.join();
			const int lateBefore = W.late.load();
			W.Drain();
			W.Pause( false );
			Check( !ok( answer ) && answer.get( "reason" ).asString() == "window_busy" && took < 5000 && !freeFly( 0 ) &&
			       W.late.load() == lateBefore + 1,
			       "Q5 MONEY: " + how + " abandons a waiting view request at once (" + std::to_string( (int)took ) +
			       " ms, not the 20 s wait); its late run does nothing: " + msg( answer ) );
		};
		cancelledBy( "an access change (Full -> Review)", [&]() { ep.SetAccess( HarnessAccess::Review ); } );
		cancelledBy( "Revoke (Stop)", [&]() { ep.Stop(); } );
		cancelledBy( "a scene switch", [&]() { ep.AttachScene( S.Snapshot() ); } );
		ep.ForTest_SetViewRequestWaitMs( AgentHarnessEndpoint::kViewRequestWaitMs );
		sid = connect();
	}

	// --- GuiReview: not offered.
	{
		ep.SetAccess( HarnessAccess::Review );
		const std::string rs = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const HttpResp h = Post( ep.Port(), ep.Token(), rs, Call( ++id, "view", "{\"action\":\"free_fly\"}" ) );
		Check( HasMethodNotFound( h.body ) && !freeFly( 0 ), "Q5 a Review session cannot call view (-32601)" );
		sid = connect();
	}

	// --- THE VIEW LEASE.
	poll();   // the sessions above ended: any view they borrowed is given back now
	{
		// The user's view: the scene camera on pane 0 (the active one), no home view.  A fresh controller state.
		Check( !freeFly( 0 ) && !C.ForTest_HarnessViewLeaseHeld(), "Q5 (premise) no lease; pane 0 on the scene camera (free-fly " + std::to_string( freeFly( 0 ) ) + ", lease " + std::to_string( C.ForTest_HarnessViewLeaseHeld() ) + ", pending " + std::to_string( C.ForTest_HarnessViewRestorePending() ) + ")" );
		const std::string userCam = S.job->GetActiveCameraName();
		const bool userHome = C.HasHomeView();
		// 1. A session changes the view, then ends (DELETE): the window's next poll gives the user's view back.
		const std::string s1 = connect();
		call( s1, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"7 1 1\",\"lookat\":\"0 0 0\"}}" );
		call( s1, "view", "{\"action\":\"set_home\"}" );
		call( s1, "select", "{\"category\":\"camera\",\"name\":\"" + std::string( userCam == otherCam ? sceneCam : otherCam ) + "\"}" );
		Check( freeFly( 0 ) && C.HasHomeView() && S.job->GetActiveCameraName() != userCam && C.ForTest_HarnessViewLeaseHeld(),
		       "Q5 (premise) the harness changed the view: free-fly, a home view, another active camera; the lease is held" );
		drop( s1 );
		Check( C.ForTest_HarnessViewRestorePending() && freeFly( 0 ), "Q5 the session's end asks for the restore; the window has not polled yet" );
		const std::uint64_t serial = C.HarnessViewSerial();
		poll();
		Check( !freeFly( 0 ) && C.HasHomeView() == userHome && S.job->GetActiveCameraName() == userCam &&
		       !C.ForTest_HarnessViewLeaseHeld() && C.HarnessViewSerial() > serial,
		       "Q5 MONEY: at the window's next poll the user's view is back (pane 0 on the scene camera, the home view as it was, the user's "
		       "active camera), and the window is told to re-read it" );
		// 2. The user moves the view after the harness: that part is theirs and stays; the parts the user did not
		//    touch (here the home view, and pane 1's mode once the user shows it) go back.
		const std::string s2 = connect();
		call( s2, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"0 5 5\",\"lookat\":\"0 0 0\"}}" );
		call( s2, "view", "{\"action\":\"set_home\"}" );
		Check( C.HasHomeView() != userHome, "Q5 (premise) the harness set a home view" );
		CameraSnapshot userPose;
		Check( pose( 0, userPose ), "Q5 (premise) free-fly" );
		userPose.location[0] = 9; userPose.location[1] = 9; userPose.location[2] = 9;
		Check( C.SetViewportPose( userPose, 0 ), "Q5 (premise) the user flies the view somewhere else" );
		drop( s2 );
		poll();
		CameraSnapshot now;
		Check( pose( 0, now ) && now.location[0] == 9 && !C.ForTest_HarnessViewLeaseHeld(),
		       "Q5 MONEY: a view the user moved after the harness stays theirs: that part is not put back" );
		Check( C.HasHomeView() == userHome, "Q5 MONEY: ... and the part the user did not touch (the home view) is given back" );
		// 3. A user change between two harness changes is the view given back.
		Check( C.ExitFreeFly( 0 ), "Q5 (premise) the user goes back to the scene camera" );
		const std::string s3 = connect();
		call( s3, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"1 1 6\",\"lookat\":\"0 0 0\"}}" );
		CameraSnapshot mid;
		pose( 0, mid );
		mid.location[0] = -6; mid.location[1] = 0; mid.location[2] = 1;
		Check( C.SetViewportPose( mid, 0 ), "Q5 (premise) the user flies the view to (-6, 0, 1) in between" );
		call( s3, "view", "{\"action\":\"axis\",\"axis\":\"+x\"}" );
		drop( s3 );
		poll();
		Check( pose( 0, now ) && now.location[0] == -6 && now.location[2] == 1,
		       "Q5 MONEY: the view given back is the one the user set last, not the one before the harness's first change" );
		Check( C.ExitFreeFly( 0 ), "Q5 (premise) the user goes back to the scene camera" );
		// 4. Revoke gives the view back too.
		const std::string s4 = connect();
		call( s4, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"2 2 2\",\"lookat\":\"0 0 0\"}}" );
		ep.Stop();
		poll();
		Check( !freeFly( 0 ) && !C.ForTest_HarnessViewLeaseHeld(), "Q5 MONEY: Revoke gives the user's view back at the next poll" );
		// 5. Two sessions hold it: the first one's end gives nothing back; the last one's does.
		const std::string a1 = connect(), a2 = connect();
		call( a1, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"3 0 3\",\"lookat\":\"0 0 0\"}}" );
		call( a2, "view", "{\"action\":\"axis\",\"axis\":\"-z\"}" );
		drop( a1 );
		poll();
		Check( freeFly( 0 ) && C.ForTest_HarnessViewLeaseHeld(), "Q5 another session still holds the view: nothing is put back yet" );
		drop( a2 );
		poll();
		Check( !freeFly( 0 ) && !C.ForTest_HarnessViewLeaseHeld(), "Q5 the last holder's end gives the view back" );
		// 7. Review P1: a pane the user set up after a layout switch is theirs, not "given back".
		{
			const std::string s7 = connect();
			call( s7, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"4 4 4\",\"lookat\":\"0 0 0\"}}" );
			Check( C.SetViewportLayout( SceneEditController::ViewportLayout::Quad ), "Q5 (premise) the user switches to four panes" );
			CameraSnapshot mine;
			Check( C.PaneEnterFreeFly( 2 ) && pose( 2, mine ), "Q5 (premise) the user puts pane 2 into free-fly" );
			mine.location[0] = 11; mine.location[1] = 12; mine.location[2] = 13;
			Check( C.SetViewportPose( mine, 2 ), "Q5 (premise) ... at (11, 12, 13)" );
			drop( s7 );
			poll();
			CameraSnapshot p2;
			Check( pose( 2, p2 ) && p2.location[0] == 11 && p2.location[1] == 12 && p2.location[2] == 13,
			       "Q5 MONEY (review P1): ending the session leaves the pane the user set up after a layout switch as they set it" );
			Check( !freeFly( 0 ), "Q5 ... while pane 0, which the harness changed, is given back" );
			Check( C.PaneExitFreeFly( 2 ) && C.SetViewportLayout( SceneEditController::ViewportLayout::Single ), "Q5 (premise) back to one pane" );
		}
		// 8. Review P2: a hidden pane the harness changed is given back too (the user hid it, did not change it).
		{
			Check( C.SetViewportLayout( SceneEditController::ViewportLayout::TwoH ), "Q5 (premise) two panes" );
			const int kind0 = paneKind( 1 );
			const std::string mode0 = paneMode( 1 );
			const std::string s8 = connect();
			call( s8, "view", "{\"action\":\"mode\",\"pane\":1,\"mode\":\"wireframe\"}" );
			const JsonValue f = call( s8, "view", "{\"action\":\"free_fly\",\"pane\":1,\"camera\":{\"location\":\"0 6 0.1\",\"lookat\":\"0 0 0\"}}" );
			Check( ok( f ) && paneMode( 1 ) == "wireframe" && freeFly( 1 ), "Q5 (premise) the harness set pane 1: wireframe, free-fly" );
			Check( C.SetViewportLayout( SceneEditController::ViewportLayout::Single ), "Q5 (premise) the user hides pane 1" );
			drop( s8 );
			poll();
			Check( paneKind( 1 ) == kind0 && paneMode( 1 ) == mode0 && !freeFly( 1 ),
			       "Q5 MONEY (review P2): a hidden pane the harness changed is given back (mode " + paneMode( 1 ) + ", was " + mode0 + ")" );
			Check( C.SetViewportLayout( SceneEditController::ViewportLayout::TwoH ) && paneMode( 1 ) == mode0 && !freeFly( 1 ),
			       "Q5 ... and shows the user's view when the user shows it again" );
			Check( C.SetViewportLayout( SceneEditController::ViewportLayout::Single ), "Q5 (premise) back to one pane" );
		}
		// 9. Review P2: a harness may overwrite or remove only the views its own session captured, and not one the
		//    user updated since.
		{
			const std::string sa = connect(), sb = connect();
			const JsonValue cap = call( sa, "view", "{\"action\":\"named_capture\",\"name\":\"q5_a\"}" );
			const JsonValue ub = call( sb, "view", "{\"action\":\"named_update\",\"name\":\"q5_a\"}" );
			const JsonValue db = call( sb, "view", "{\"action\":\"named_delete\",\"name\":\"q5_a\"}" );
			CameraSnapshot va;
			Check( ok( cap ) && !ok( ub ) && ub.get( "reason" ).asString() == "not_yours" && !ok( db ) &&
			       db.get( "reason" ).asString() == "not_yours" && C.FindNamedViewPose( String( "q5_a" ), va ),
			       "Q5 MONEY (review P2): another session's capture is not yours to update or delete: " + msg( db ) );
			const JsonValue ua = call( sa, "view", "{\"action\":\"named_update\",\"name\":\"q5_a\"}" );
			Check( ok( ua ), "Q5 the capturing session updates its own view: " + msg( ua ) );
			unsigned int idx = 0;
			for( unsigned int i = 0; i < C.NamedViewCount(); ++i ) {
				char n[256];
				if( C.NamedViewName( i, n, sizeof( n ) ) && std::string( n ) == "q5_a" ) idx = i;
			}
			Check( C.UpdateNamedView( idx ), "Q5 (premise) the user updates q5_a in the Named Views panel" );
			const JsonValue da = call( sa, "view", "{\"action\":\"named_delete\",\"name\":\"q5_a\"}" );
			Check( !ok( da ) && da.get( "reason" ).asString() == "user_view" && C.FindNamedViewPose( String( "q5_a" ), va ),
			       "Q5 MONEY (review P2): a view the user updated is theirs now: " + msg( da ) );
			drop( sa ); drop( sb );
			poll();
		}
		// 10. Merged with Q4: one session's end gives back both what it borrowed, the view and the playhead.
		{
			const double t0 = static_cast<double>( C.Editor().LastSceneTime() );
			const std::string s10 = connect();
			const JsonValue sk = call( s10, "timeline", "{\"action\":\"seek\",\"time\":6.5}" );
			call( s10, "view", "{\"action\":\"free_fly\",\"camera\":{\"location\":\"3 3 3\",\"lookat\":\"0 0 0\"}}" );
			Check( ok( sk ) && freeFly( 0 ) && std::fabs( static_cast<double>( C.Editor().LastSceneTime() ) - 6.5 ) < 1e-6,
			       "Q4+Q5 (premise) the session moved the playhead and the view: " + msg( sk ) );
			drop( s10 );
			poll();
			bool back = false;
			for( int i = 0; i < 2500 && !back; ++i ) {
				back = std::fabs( static_cast<double>( C.Editor().LastSceneTime() ) - t0 ) < 1e-6;
				if( !back ) std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
			}
			Check( back && !freeFly( 0 ), "Q4+Q5 MONEY: the session's end gives back the playhead (" +
			       std::to_string( static_cast<double>( C.Editor().LastSceneTime() ) ) + ", was " + std::to_string( t0 ) + ") and the view" );
		}
		// 6. Named views and the selection are not the lease's: a harness's captured view stays.
		const std::string s6 = connect();
		call( s6, "view", "{\"action\":\"named_capture\",\"name\":\"q5_kept\"}" );
		call( s6, "select", "{\"category\":\"object\",\"name\":\"obj_sph\"}" );
		drop( s6 );
		poll();
		CameraSnapshot kept;
		Check( C.FindNamedViewPose( String( "q5_kept" ), kept ) && C.GetSelectionName() == String( "obj_sph" ) && !C.ForTest_HarnessViewLeaseHeld(),
		       "Q5 a captured named view and the selection are not taken back (no lease was taken for them)" );
		sid = connect();
	}

	W.Stop();
	ep.Stop();
	ep.DetachScene();
	S.Close();
}

//////////////////////////////////////////////////////////////////////
// 18. Doc 94 Q7: graph (check, connect, duplicate, delete)
//////////////////////////////////////////////////////////////////////

//! Painters and materials to wire: a solely-owned chain (blend_owned under blend_outer under mat_one), a painter
//! two materials share (blend_shared), a scalar slot (mat_four.alphax), and a name two kinds declare (twin).
static std::string Q7SceneText()
{
	return SceneText( "q7_marker" ) +
		"\nuniformcolor_painter\n{\n\tname pnt_red\n\tcolor 1 0 0\n}\n"
		"\nuniformcolor_painter\n{\n\tname pnt_green\n\tcolor 0 1 0\n}\n"
		"\nuniformcolor_painter\n{\n\tname pnt_blue\n\tcolor 0 0 1\n}\n"
		"\nuniformcolor_painter\n{\n\tname pnt_white\n\tcolor 1 1 1\n}\n"
		"\nuniformcolor_painter\n{\n\tname pnt_mask\n\tcolor 0.5 0.5 0.5\n}\n"
		"\nscalar_painter\n{\n\tname scal_rough\n\tvalue 0.3\n}\n"
		"\nblend_painter\n{\n\tname blend_owned\n\tcolora pnt_red\n\tcolorb pnt_green\n\tmask pnt_mask\n}\n"
		"\nblend_painter\n{\n\tname blend_outer\n\tcolora blend_owned\n\tcolorb pnt_white\n\tmask pnt_mask\n}\n"
		"\nblend_painter\n{\n\tname blend_shared\n\tcolora pnt_green\n\tcolorb pnt_blue\n\tmask pnt_mask\n}\n"
		"\nlambertian_material\n{\n\tname mat_one\n\treflectance blend_outer\n}\n"
		"\nlambertian_material\n{\n\tname mat_two\n\treflectance blend_shared\n}\n"
		"\nlambertian_material\n{\n\tname mat_three\n\treflectance blend_shared\n}\n"
		"\nggx_material\n{\n\tname mat_four\n\trd pnt_white\n\talphax scal_rough\n\talphay scal_rough\n}\n"
		"\nuniformcolor_painter\n{\n\tname twin\n\tcolor 0.2 0.2 0.2\n}\n"
		"\nlambertian_material\n{\n\tname twin\n\treflectance pnt_red\n}\n"
		"\nstandard_object\n{\n\tname obj_one\n\tgeometry q7_marker\n\tmaterial mat_one\n}\n"
		"\nstandard_object\n{\n\tname obj_two\n\tgeometry q7_marker\n\tmaterial mat_two\n}\n"
		"\nstandard_object\n{\n\tname obj_three\n\tgeometry q7_marker\n\tmaterial mat_three\n}\n"
		"\nstandard_object\n{\n\tname obj_four\n\tgeometry q7_marker\n\tmaterial mat_four\n}\n"
		"\nlambertian_material\n{\n\tname mat_early\n\treflectance pnt_white\n}\n"
		"\nuniformcolor_painter\n{\n\tname pnt_late\n\tcolor 0.1 0.1 0.1\n}\n";
}

static void TestQ7Graph( const std::string& scenePath )
{
	std::printf( "=== 18. Doc 94 Q7: graph ===\n" );
	LiveScene S;
	Check( S.Open( scenePath ), "Q7 the scene opens" );
	if( !S.job ) return;
	SceneEditController& C = *S.controller;
	AgentHarnessEndpoint ep;
	AgentHarnessEndpoint::StartOptions opt;
	opt.recordDir = MakeDir( "q7_record" );
	opt.appVersion = "test";
	std::string err;
	ep.AttachScene( S.Snapshot() );
	Check( ep.Start( HarnessAccess::Full, opt, err ), "Q7 Start(Full): " + err );
	int id = 900;
	const auto connect = [&]() {
		if( !ep.IsRunning() ) ep.Start( HarnessAccess::Full, opt, err );
		ep.SetAccess( HarnessAccess::Full );
		return Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
	};
	const auto call = [&]( const std::string& sid, const std::string& verb, const std::string& args ) {
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( ++id, verb, args ) );
		JsonValue env, inner; std::string e;
		JsonParse( h.body, env, e );
		if( env.has( "error" ) ) { inner = JsonValue::MakeObject(); inner.set( "rpcError", env.get( "error" ) ); return inner; }
		JsonParse( env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString(), inner, e );
		if( env.get( "result" ).get( "isError" ).asBool( false ) ) { JsonValue w = JsonValue::MakeObject(); w.set( "rpcError", inner ); return w; }
		return inner;
	};
	const auto msg = []( const JsonValue& v ) { return JsonSerialize( v ).substr( 0, 500 ); };
	const auto ok = []( const JsonValue& v ) { return v.get( "ok" ).asBool( false ); };
	const auto invalid = []( const JsonValue& v ) {
		const std::string t = JsonSerialize( v );
		return v.has( "rpcError" ) && ( t.find( "-32602" ) != std::string::npos || t.find( "Invalid params" ) != std::string::npos );
	};
	const auto rev = [&]() { return S.job->GetCstHeadVersion().revision; };
	const auto depth = [&]() { return C.Editor().History().UndoDepth(); };
	const auto doc = [&]() { return DocText( S.job ); };
	std::string sid = connect();

	{
		const HttpResp h = Post( ep.Port(), ep.Token(), sid, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}" );
		Check( h.body.find( "\"name\":\"graph\"" ) != std::string::npos, "Q7 GuiFull lists graph" );
	}

	// --- check: legal, and it changes nothing at all.
	{
		const std::string before = doc();
		const std::uint64_t r0 = rev(); const unsigned d0 = depth();
		const std::size_t act0 = C.ListAgentActivity( 0 ).size();
		const JsonValue c = call( sid, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_white\"}" );
		Check( ok( c ) && c.get( "category" ).asString() == "painter" && c.get( "sourceCategory" ).asString() == "painter",
		       "Q7 check of a legal wire: ok, kinds found by name: " + msg( c ) );
		Check( doc() == before && rev() == r0 && depth() == d0 && C.ListAgentActivity( 0 ).size() == act0,
		       "Q7 MONEY: check changes nothing: bytes, head, history, Harness activity" );
		Check( !c.has( "undo" ), "Q7 check reports no undo step (there is none)" );
	}

	// --- the refusals, each one the canvas's own, each leaving everything where it was.
	const auto refused = [&]( const char* what, const std::string& args, const char* reason, const char* in ) {
		const std::string before = doc();
		const std::uint64_t r0 = rev(); const unsigned d0 = depth();
		const std::size_t act0 = C.ListAgentActivity( 0 ).size();
		for( const char* action : { "check", "connect" } ) {
			std::string a = args;
			a.insert( 1, std::string( "\"action\":\"" ) + action + "\"," );
			const JsonValue v = call( sid, "graph", a );
			Check( !ok( v ) && v.get( "reason" ).asString() == reason && v.get( "message" ).asString().find( in ) != std::string::npos,
			       std::string( "Q7 " ) + action + " " + what + ": refused as " + reason + " naming '" + in + "': " + msg( v ) );
			Check( doc() == before && rev() == r0 && depth() == d0 && C.ListAgentActivity( 0 ).size() == act0,
			       std::string( "Q7 MONEY: " ) + action + " " + what + " changes nothing (bytes, head, history, activity)" );
		}
	};
	refused( "a cycle", "{\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"blend_outer\"}", "cycle", "cycle" );
	refused( "a type mismatch (a colour into a scalar slot)", "{\"target\":\"mat_four\",\"slot\":\"alphax\",\"source\":\"pnt_red\"}", "illegal", "alphax" );
	refused( "a slot the node does not have", "{\"target\":\"blend_owned\",\"slot\":\"sparkle\",\"source\":\"pnt_red\"}", "illegal", "sparkle" );
	refused( "a node used by two materials", "{\"target\":\"blend_shared\",\"slot\":\"colora\",\"source\":\"pnt_white\"}", "shared", "blend_shared" );
	refused( "a source that does not exist", "{\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"nowhere\"}", "unresolved", "nowhere" );
	refused( "a target that does not exist", "{\"target\":\"nowhere\",\"slot\":\"colora\",\"source\":\"pnt_red\"}", "unresolved", "nowhere" );
	{
		const JsonValue v = call( sid, "graph", "{\"action\":\"check\",\"target\":\"blend_shared\",\"slot\":\"colora\",\"source\":\"pnt_white\"}" );
		bool two = false;
		for( std::size_t i = 0; i < v.get( "owners" ).size(); ++i ) two = two || v.get( "owners" ).at( i ).asString() == "mat_three";
		Check( v.get( "owners" ).size() == 2 && two && v.get( "message" ).asString().find( "Duplicate" ) != std::string::npos,
		       "Q7 the shared refusal names its owners and the Duplicate way out, as the canvas's: " + msg( v ) );
		const JsonValue sc = call( sid, "graph", "{\"action\":\"check\",\"target\":\"mat_four\",\"slot\":\"alphax\",\"source\":\"pnt_red\"}" );
		Check( sc.get( "canInsertScalarAdapter" ).asBool( false ), "Q7 a colour painter into a scalar slot offers the scalar_painter adapter: " + msg( sc ) );
	}
	{
		// A name two kinds declare is refused until the category says which.
		const std::string before = doc();
		const JsonValue v = call( sid, "graph", "{\"action\":\"check\",\"target\":\"twin\",\"slot\":\"reflectance\",\"source\":\"pnt_white\"}" );
		Check( !ok( v ) && v.get( "reason" ).asString() == "ambiguous" && v.get( "message" ).asString().find( "material" ) != std::string::npos,
		       "Q7 an ambiguous name is refused naming the kinds: " + msg( v ) );
		const JsonValue w = call( sid, "graph", "{\"action\":\"check\",\"target\":\"twin\",\"category\":\"material\",\"slot\":\"reflectance\",\"source\":\"pnt_white\"}" );
		Check( ok( w ) && w.get( "category" ).asString() == "material", "Q7 ... and the category settles it: " + msg( w ) );
		Check( doc() == before, "Q7 (neither touched the scene)" );
	}

	// --- a wire the canvas's gates accept but the scene's declaration order cannot hold: check cannot see it,
	// the commit refuses it (the canvas behaves the same), and nothing changes.
	{
		const std::string before = doc();
		const JsonValue c = call( sid, "graph", "{\"action\":\"check\",\"target\":\"mat_early\",\"slot\":\"reflectance\",\"source\":\"pnt_late\"}" );
		const JsonValue v = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"mat_early\",\"slot\":\"reflectance\",\"source\":\"pnt_late\"}" );
		Check( ok( c ) && !ok( v ) && v.get( "reason" ).asString() == "refused" && v.get( "message" ).asString().find( "derive" ) != std::string::npos && doc() == before,
		       "Q7 a source declared after its target: check passes the canvas's gates, connect is refused at the derive, nothing changed: " + msg( v ) );
	}

	// --- strict arguments.
	{
		const std::string before = doc();
		Check( invalid( call( sid, "graph", "{\"action\":\"delete\",\"target\":\"blend_owned\",\"slot\":\"colora\"}" ) ), "Q7 delete{slot} is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_red\",\"cascade\":true}" ) ), "Q7 check{cascade} is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_red\",\"baseHeadVersion\":{\"uuid\":1,\"revision\":1}}" ) ), "Q7 check{baseHeadVersion} is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"duplicate\",\"target\":\"blend_owned\",\"source\":\"pnt_red\"}" ) ), "Q7 duplicate{source} is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"connect\",\"target\":\"blend_owned\",\"source\":\"pnt_red\"}" ) ), "Q7 connect without a slot is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"connect\",\"target\":\"blend_owned\",\"slot\":\"colora\"}" ) ), "Q7 connect without a source is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"wire\",\"target\":\"blend_owned\"}" ) ), "Q7 an unknown action is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_red\",\"category\":\"widget\"}" ) ), "Q7 an unknown category is -32602" );
		Check( invalid( call( sid, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_red\",\"extra\":1}" ) ), "Q7 an undeclared argument is -32602" );
		Check( doc() == before, "Q7 (no -32602 changed the scene)" );
	}

	// --- connect: one labelled, attributed step; undo and redo byte for byte.
	std::string wired;
	{
		const std::string before = doc();
		const std::uint64_t r0 = rev(); const unsigned d0 = depth();
		const std::size_t act0 = C.ListAgentActivity( 0 ).size();
		const JsonValue v = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_white\"}" );
		Check( ok( v ), "Q7 connect lands: " + msg( v ) );
		wired = doc();
		Check( wired != before && wired.find( "name blend_owned\n\tcolora pnt_white" ) != std::string::npos, "Q7 the slot now names pnt_white" );
		// Only that line differs from the document before.
		std::string back = wired;
		const std::size_t at = back.find( "colora pnt_white" );
		if( at != std::string::npos ) back.replace( at, 16, "colora pnt_red" );
		Check( back == before, "Q7 MONEY: exactly one line changed" );
		Check( rev() > r0 && depth() == d0 + 1 && v.get( "headVersion" ).get( "revision" ).asNumber() == static_cast<double>( rev() ),
		       "Q7 connect: one new step, the head moved and is reported" );
		const std::string label = "claude-code: graph connect blend_owned.colora";
		Check( v.get( "undo" ).get( "label" ).asString() == label && UndoLabelOf( S.controller ) == label,
		       "Q7 MONEY: the step is labelled with the client and the action, in the Edit menu too: " + UndoLabelOf( S.controller ) );
		const std::vector<SceneEditController::AgentActivityEntry> act = C.ListAgentActivity( 0 );
		Check( act.size() == act0 + 1 && act.back().verb == "graph connect" && act.back().summary == "blend_owned.colora" &&
		       act.back().undoLabel == label && act.back().label.compare( 0, 20, "harness:claude-code#" ) == 0 &&
		       act.back().headRevision == rev(), "Q7 MONEY: it is in the Harness activity list under the client's name" );
		Check( C.Undo() && doc() == before, "Q7 MONEY: undo restores the document byte for byte" );
		Check( C.Redo() && doc() == wired, "Q7 ... and redo brings the connection back byte for byte" );
		Check( C.Undo() && doc() == before, "Q7 (back to the start)" );
		// The harness's own undo takes it back too.
		C.Redo();
		const JsonValue u = call( sid, "undo", "{}" );
		Check( ok( u ) && u.get( "undone" ).asString() == label && doc() == before, "Q7 the harness's undo names the same step: " + msg( u ) );
		call( sid, "redo", "{}" );
		Check( doc() == wired, "Q7 (wired again)" );
	}

	// --- a stale baseHeadVersion conflicts, changing nothing.
	{
		const std::string before = doc();
		const JsonValue v = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"blend_outer\",\"slot\":\"colorb\",\"source\":\"pnt_blue\","
			"\"baseHeadVersion\":{\"uuid\":" + std::to_string( S.job->GetCstHeadVersion().uuid ) + ",\"revision\":1}}" );
		Check( !ok( v ) && v.get( "reason" ).asString() == "conflict" && doc() == before, "Q7 a stale baseHeadVersion is a conflict, nothing changed: " + msg( v ) );
		const JsonValue w = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"blend_outer\",\"slot\":\"colorb\",\"source\":\"pnt_blue\","
			"\"baseHeadVersion\":{\"uuid\":" + std::to_string( S.job->GetCstHeadVersion().uuid ) + ",\"revision\":" + std::to_string( rev() ) + "}}" );
		Check( ok( w ) && doc().find( "colorb pnt_blue" ) != std::string::npos, "Q7 ... and the current head lands it: " + msg( w ) );
		C.Undo();
	}

	// --- the shared way out: duplicate, re-point the other user, repeat.
	{
		const std::string before = doc();
		const unsigned d0 = depth();
		const JsonValue d = call( sid, "graph", "{\"action\":\"duplicate\",\"target\":\"blend_shared\"}" );
		const std::string copy = d.get( "newName" ).asString();
		Check( ok( d ) && !copy.empty() && copy != "blend_shared" && depth() == d0 + 1, "Q7 duplicate lands, names the copy: " + msg( d ) );
		const std::string after = doc();
		const std::size_t o = after.find( "name blend_shared\n" ), cpy = after.find( "name " + copy + "\n" ), consumer = after.find( "name mat_two\n" );
		Check( o != std::string::npos && cpy != std::string::npos && consumer != std::string::npos && o < cpy && cpy < consumer,
		       "Q7 the copy sits right after the original, before its users" );
		Check( d.get( "undo" ).get( "label" ).asString() == "claude-code: graph duplicate " + copy, "Q7 duplicate's step is labelled: " + msg( d.get( "undo" ) ) );
		const std::vector<SceneEditController::AgentActivityEntry> act = C.ListAgentActivity( 0 );
		Check( !act.empty() && act.back().verb == "graph duplicate" && act.back().summary == copy &&
		       act.back().label.compare( 0, 20, "harness:claude-code#" ) == 0, "Q7 duplicate is in the Harness activity list" );
		const JsonValue re = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"mat_three\",\"slot\":\"reflectance\",\"source\":\"" + copy + "\"}" );
		Check( ok( re ), "Q7 mat_three re-points at the copy: " + msg( re ) );
		const JsonValue again = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"blend_shared\",\"slot\":\"colora\",\"source\":\"pnt_white\"}" );
		Check( ok( again ), "Q7 MONEY: the edit that was refused as shared now lands: " + msg( again ) );
		for( int i = 0; i < 3; ++i ) C.Undo();
		Check( doc() == before && depth() == d0, "Q7 MONEY: undoing the three steps restores the document byte for byte" );
		Check( C.Redo() && C.Redo() && C.Redo() && doc().find( "colora pnt_white" ) != std::string::npos, "Q7 (and redo brings them back)" );
		for( int i = 0; i < 3; ++i ) C.Undo();
		const std::string once = doc();
		const JsonValue dd = call( sid, "graph", "{\"action\":\"duplicate\",\"target\":\"blend_shared\"}" );
		Check( C.Undo() && doc() == once && ok( dd ), "Q7 duplicate undoes in one step, byte for byte" );
		const JsonValue nope = call( sid, "graph", "{\"action\":\"duplicate\",\"target\":\"obj_one\"}" );
		Check( !ok( nope ) && doc() == once, "Q7 a node the canvas cannot duplicate (an object) is refused, changing nothing: " + msg( nope ) );
	}

	// --- delete: still referenced, then the lone node, then a cascade in one step.
	{
		const std::string before = doc();
		const unsigned d0 = depth();
		const JsonValue still = call( sid, "graph", "{\"action\":\"delete\",\"target\":\"blend_outer\"}" );
		bool names = false;
		for( std::size_t i = 0; i < still.get( "referrers" ).size(); ++i ) names = names || still.get( "referrers" ).at( i ).asString().find( "mat_one" ) != std::string::npos;
		Check( !ok( still ) && still.get( "reason" ).asString() == "still_referenced" && names && doc() == before && depth() == d0,
		       "Q7 delete of a node still used is refused naming its users, changing nothing: " + msg( still ) );
		// Free blend_outer: point mat_one elsewhere, then take it (and what only it used) away.
		const JsonValue free = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"mat_one\",\"slot\":\"reflectance\",\"source\":\"pnt_red\"}" );
		Check( ok( free ) && free.get( "nowUnreferenced" ).size() >= 1, "Q7 rewiring mat_one away reports what it orphaned: " + msg( free ) );
		const std::string freed = doc();
		const unsigned d1 = depth();
		const JsonValue one = call( sid, "graph", "{\"action\":\"delete\",\"target\":\"blend_outer\"}" );
		Check( ok( one ) && one.get( "removed" ).size() == 1 && doc().find( "name blend_outer" ) == std::string::npos &&
		       doc().find( "name blend_owned" ) != std::string::npos && depth() == d1 + 1,
		       "Q7 delete removes the node only (blend_owned stays as an orphan): " + msg( one ) );
		Check( one.get( "undo" ).get( "label" ).asString() == "claude-code: graph delete blend_outer", "Q7 delete's step is labelled: " + msg( one.get( "undo" ) ) );
		{
			const std::vector<SceneEditController::AgentActivityEntry> act = C.ListAgentActivity( 0 );
			Check( !act.empty() && act.back().verb == "graph delete" && act.back().label.compare( 0, 20, "harness:claude-code#" ) == 0,
			       "Q7 delete is in the Harness activity list" );
		}
		Check( C.Undo() && doc() == freed, "Q7 MONEY: delete undoes byte for byte" );
		const JsonValue casc = call( sid, "graph", "{\"action\":\"delete\",\"target\":\"blend_outer\",\"cascade\":true}" );
		Check( ok( casc ) && casc.get( "removed" ).size() == 2 && doc().find( "name blend_owned" ) == std::string::npos &&
		       doc().find( "name pnt_white" ) != std::string::npos && depth() == d1 + 1,
		       "Q7 cascade removes the node and the one only it used, in one step, keeping what others use: " + msg( casc ) );
		Check( C.Undo() && doc() == freed, "Q7 MONEY: the cascade undoes in one step, byte for byte" );
		// A cascade never sweeps a node another material uses: blend_shared stays when mat_two goes.
		const JsonValue obj = call( sid, "graph", "{\"action\":\"delete\",\"target\":\"obj_two\"}" );
		const JsonValue cs = call( sid, "graph", "{\"action\":\"delete\",\"target\":\"mat_two\",\"cascade\":true}" );
		Check( ok( obj ) && ok( cs ) && cs.get( "removed" ).size() == 1 && doc().find( "name mat_two" ) == std::string::npos &&
		       doc().find( "name blend_shared" ) != std::string::npos,
		       "Q7 a cascade never takes a node another material uses: " + msg( cs ) );
		for( int i = 0; i < 3; ++i ) C.Undo();
		Check( doc() == before && depth() == d0, "Q7 (the delete steps all undo, byte for byte)" );
	}

	// --- revoke: a graph edit accepted for dispatch when the user revokes does not land.
	{
		const std::string before = doc();
		const std::uint64_t r0 = rev(); const unsigned d0 = depth();
		std::atomic<bool> armed( true ), entered( false );
		AgentHarnessEndpoint* epp = &ep;
		ep.ForTest_SetDispatchHook( [&armed, &entered, epp]() {
			if( !armed.exchange( false ) ) return;
			entered.store( true );
			for( int i = 0; i < 1000 && !epp->ForTest_IsRevoking(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		} );
		HttpResp raced;
		std::thread client( [&]() { raced = Post( ep.Port(), ep.Token(), sid, Call( ++id, "graph",
			"{\"action\":\"connect\",\"target\":\"blend_owned\",\"slot\":\"colorb\",\"source\":\"pnt_blue\"}" ) ); } );
		for( int i = 0; i < 1000 && !entered.load(); ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		Check( entered.load(), "Q7 (premise) the graph call was accepted for dispatch" );
		ep.SetAccess( HarnessAccess::Review );
		client.join();
		ep.ForTest_SetDispatchHook( std::function<void()>() );
		Check( rev() == r0 && depth() == d0 && doc() == before && raced.body.find( "revoked" ) != std::string::npos,
		       "Q7 MONEY: a graph edit racing the revoke changes nothing (" + raced.body.substr( 0, 200 ) + ")" );
		sid = connect();
	}

	// --- a render that owns the scene refuses at once; the user's open edit refuses and says retry.
	{
		const std::string before = doc();
		Check( C.BeginTransaction(), "Q7 (premise) a transaction is open" );
		const JsonValue v = call( sid, "graph", "{\"action\":\"connect\",\"target\":\"blend_owned\",\"slot\":\"colorb\",\"source\":\"pnt_blue\"}" );
		Check( !ok( v ) && v.get( "retriable" ).asBool( false ) && v.get( "reason" ).asString() == "busy" && doc() == before,
		       "Q7 an open transaction refuses the edit, retriable, changing nothing: " + msg( v ) );
		const JsonValue c = call( sid, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colorb\",\"source\":\"pnt_blue\"}" );
		Check( ok( c ), "Q7 ... while check still answers: " + msg( c ) );
		C.EndTransaction();
	}

	// --- review P1: a harness's delete, connect and duplicate against the user's playhead scrub.  The documented
	// lock order is mLiveMutex before mRenderAdmissionMutex; a delete that measured live runs under admission
	// deadlocked with a scrub for good.  Bounded: a watchdog fails the run (and exits) rather than hanging.
	// Fairness, both ways (doc 94 Q7 flake, 2026-12-12): the scrub re-takes the scene locks back to back and
	// the platform's mutexes are not fair, so until every harness call that may edit held a turn the scrub
	// gives way to (SceneEditController::HarnessEditTurn, taken in AgentRpcDispatcher), a call could wait out
	// the client's 20 s while the drag went on.  Each case asks for edits that LAND and stops there (the old
	// two-second hammer met the mutating-verb rate limit, 600 a minute, and refused the later cases outright):
	// the graph's delete once, connect (alternating its source, so every other call changes the slot) and
	// duplicate five times each; and, for the turn's other users, a propose_patch (alternating the value) and
	// an insert_chunk (a new name each call) five times each.
	struct ScrubCase { const char* verb; std::string a; std::string b; long want; bool numbered; };
	const std::string insertHead = "{\"chunkText\":\"sphere_geometry\\n{\\n\\tname q7_scrub_", insertTail = "\\n\\tradius 0.25\\n}\\n\"}";
	const std::vector<ScrubCase> scrubCases = {
		{ "graph", "{\"action\":\"delete\",\"target\":\"pnt_late\"}", "{\"action\":\"delete\",\"target\":\"pnt_late\"}", 1, false },
		{ "graph", "{\"action\":\"connect\",\"target\":\"blend_owned\",\"slot\":\"colorb\",\"source\":\"pnt_blue\"}",
		           "{\"action\":\"connect\",\"target\":\"blend_owned\",\"slot\":\"colorb\",\"source\":\"pnt_red\"}", 5, false },
		{ "graph", "{\"action\":\"duplicate\",\"target\":\"pnt_blue\"}", "{\"action\":\"duplicate\",\"target\":\"pnt_blue\"}", 5, false },
		{ "propose_patch", "{\"target\":\"scal_rough\",\"param\":\"value\",\"value\":\"0.4\"}",
		                   "{\"target\":\"scal_rough\",\"param\":\"value\",\"value\":\"0.5\"}", 5, false },
		{ "insert_chunk", insertHead, insertTail, 5, true } };
	for( const ScrubCase& k : scrubCases ) {
		const std::string args = std::string( k.verb ) + " " + ( k.numbered ? k.a + "N" + k.b : k.a );
		std::atomic<bool> stop( false );
		std::atomic<long> ops( 0 ), scrubs( 0 );
		std::atomic<long long> longestStepMs( 0 );
		std::thread scrubber( [&]() {
			double t = 0;
			while( !stop.load() ) {
				const std::chrono::steady_clock::time_point s0 = std::chrono::steady_clock::now();
				C.OnTimeScrub( t );
				const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - s0 ).count();
				if( ms > longestStepMs.load() ) longestStepMs = ms;
				t += 0.01; if( t > 1 ) t = 0; ++scrubs;
			}
		} );
		std::thread watchdog( [&]() {
			long last = -1; int still = 0;
			while( !stop.load() ) {
				std::this_thread::sleep_for( std::chrono::seconds( 1 ) );
				const long now = ops.load() + scrubs.load();
				if( now == last ) {
					if( ++still >= 15 ) {
						std::printf( "  FAIL: Q7 DEADLOCK: %s against a playhead scrub, no progress for 15 s\n", args.c_str() );
						std::fflush( stdout );
						_exit( 3 );
					}
				}
				else still = 0;
				last = now;
			}
		} );
		for( int i = 0; i < 1000 && scrubs.load() == 0; ++i ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
		std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) );
		const long long aloneStepMs = longestStepMs.exchange( 0 );   // the scrub's own step, no harness calling
		const long scrubs0 = scrubs.load();
		long landed = 0;
		long long longestCallMs = 0;
		const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
		while( landed < k.want && ops.load() < 40 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds( 30 ) ) {
			const std::chrono::steady_clock::time_point c0 = std::chrono::steady_clock::now();
			const std::string callArgs = k.numbered ? k.a + std::to_string( ops.load() ) + k.b : ops.load() % 2 ? k.b : k.a;
			const HttpResp h = Post( ep.Port(), ep.Token(), sid, Call( ++id, k.verb, callArgs ) );
			longestCallMs = std::max<long long>( longestCallMs,
				std::chrono::duration_cast<std::chrono::milliseconds>( std::chrono::steady_clock::now() - c0 ).count() );
			// (graph answers ok:false as a result, the document verbs as a tool error; the scrub's own "Set Time"
			// steps sit above these edits: no undo here)
			if( std::string( k.verb ) == "graph" ? h.body.find( "\\\"ok\\\":true" ) != std::string::npos : IsToolOk( h.body ) ) ++landed;
			++ops;
		}
		const long scrubsDuring = scrubs.load() - scrubs0;
		stop = true;
		scrubber.join(); watchdog.join();
		// Taking turns, in the scrub's own unit: a call waits for at most the step in progress (plus its own
		// edit and the wire), and a step for at most one edit.  Without the turn the longest call here was
		// up to ~60 steps (250-2500 ms against ~40 ms steps, and now and then past the client's 20 s); with
		// it, about one.  The 250 ms floors keep a loaded machine's scheduling noise out of it.
		const long long stepMs = longestStepMs.load();
		Check( scrubs0 > 0 && landed == k.want && scrubsDuring > 0 &&
		       longestCallMs <= 4 * std::max( stepMs, aloneStepMs ) + 250 && stepMs <= aloneStepMs + longestCallMs + 250,
		       std::string( "Q7 MONEY: a harness edit and a scrub take turns (" ) + std::to_string( landed ) + " of " + std::to_string( k.want ) +
		       " landed in " + std::to_string( ops.load() ) + " calls, longest " + std::to_string( longestCallMs ) + " ms; " +
		       std::to_string( scrubsDuring ) + " scrub steps meanwhile, longest " + std::to_string( stepMs ) + " ms, " +
		       std::to_string( aloneStepMs ) + " ms alone): " + args );
	}

	// --- Review access and headless do not have it.
	{
		ep.SetAccess( HarnessAccess::Review );
		const std::string rsid = Post( ep.Port(), ep.Token(), "", kInitClaude ).sessionId;
		const JsonValue v = call( rsid, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_red\"}" );
		Check( v.has( "rpcError" ), "Q7 a Review session cannot call graph: " + msg( v ) );
		sid = connect();
		AgentMcpAdapter h( AgentSession::LoadFromFile( scenePath ), AgentAutonomy::Commit, McpSessionClass::Headless );
		JsonValue env; std::string e;
		JsonParse( h.HandleLine( Call( ++id, "graph", "{\"action\":\"check\",\"target\":\"blend_owned\",\"slot\":\"colora\",\"source\":\"pnt_red\"}" ) ), env, e );
		Check( env.has( "error" ) && env.get( "error" ).get( "code" ).asNumber() == -32601, "Q7 headless: graph is not routable" );
	}
}

int main( int argc, char** argv )
{
	if( argc >= 2 && std::string( argv[1] ) == "--rise-sim-worker" ) {
		std::string error;
		RISE::Simulation::RegisterBuiltinSolvers( error );
		return RISE::Simulation::WorkerMain( argc - 1, argv + 1 );
	}
	AgentSession::SetBuildPlanGateDefaultEnabled( false );
	// Doc 92 S11: render jobs (the endpoint cancels them on revoke) live in a private scratch jobs dir,
	// never the user's ~/Library/Caches/RISE/render-jobs.
	{
		const std::string jobs = MakeDir( "s11_render_jobs" );
		chmod( jobs.c_str(), 0700 );
		setenv( "RISE_RENDER_JOBS_DIR", jobs.c_str(), 1 );
	}
	const std::string sdir = MakeDir( "s8_scenes" );
	const std::string a = WriteFile( sdir + "/s8_scene_a.RISEscene", SceneText( "s8_marker_a" ) );
	const std::string b = WriteFile( sdir + "/s8_scene_b.RISEscene", SceneText( "s8_marker_b" ) );

	// A live child process standing in for a second RISE window (its pid and
	// start stamp make a live record).  Forked before any thread exists.
	const pid_t other = fork();
	if( other == 0 ) { for( ;; ) pause(); }

	// `--live` (a development aid, e.g. under ThreadSanitizer): section 13 alone.
	const auto liveSection = []() {
		const std::string p5dir = MakeDir( "p5_scenes" );
		TestP5WindowPoll( WriteFile( p5dir + "/p5_poll.RISEscene", SceneText( "p5_poll_marker" ) +
			"\nanimation_options\n{\n\ttime_start 0\n\ttime_end 10\n\tnum_frames 101\n}\n"
			"\ntimeline\n{\n\telement_type object\n\telement obj_sph\n\tparam position\n\n\ttime 0\n\tvalue 0 0 0\n\n\ttime 10\n\tvalue 0.2 0 0\n}\n" ) );
		TestP5LiveSimulation( WriteFile( p5dir + "/p5_scene.RISEscene", P5SceneText() ) );
		TestP5Memory( WriteFile( p5dir + "/p5_memory.RISEscene", P5SceneText() ) );
		TestP5Expensive( p5dir );
		TestQ6LiveResetRecord( MakeDir( "q6_live" ) );
	};
	const auto qSection = []() {
		const std::string qdir = MakeDir( "q_scenes" );
		TestQ1Q3( WriteFile( qdir + "/q_scene.RISEscene", QSceneText() ) );
	};
	const auto q4Section = []() {
		const std::string q4dir = MakeDir( "q4_scenes" );
		const std::string jobs = WriteFile( q4dir + "/q4_jobs.RISEscene", Q4SceneText( false ) );
		WriteFile( jobs + ".still.RISEscene", SceneText( "q4_still" ) );
		TestQ4( WriteFile( q4dir + "/q4_scene.RISEscene", Q4SceneText( true ) ), jobs );
	};
	// `--q5` (a development aid): section 17 alone.
	if( argc >= 2 && std::string( argv[1] ) == "--q5" ) {
		TestQ5View( WriteFile( MakeDir( "q5_scenes" ) + "/q5_scene.RISEscene", Q5SceneText() ) );
		if( other > 1 ) { kill( other, SIGKILL ); int st = 0; waitpid( other, &st, 0 ); }
		Check( g_wireDuplicates == 0 && g_wireBodies > 20, "P1-2 no response (or tool result text) carried a JSON key twice (" + std::to_string( g_wireBodies ) + " checked; " + g_wireDuplicateExample + ")" );
		std::printf( "\nAgentHarnessEndpointTest --q5: %d passed, %d failed\n", g_pass, g_fail );
		return g_fail == 0 ? 0 : 1;
	}
	// `--q7` (a development aid): section 18 alone.
	if( argc >= 2 && std::string( argv[1] ) == "--q7" ) {
		TestQ7Graph( WriteFile( MakeDir( "q7_scenes" ) + "/q7_scene.RISEscene", Q7SceneText() ) );
		if( other > 1 ) { kill( other, SIGKILL ); int st = 0; waitpid( other, &st, 0 ); }
		Check( g_wireDuplicates == 0 && g_wireBodies > 20, "P1-2 no response (or tool result text) carried a JSON key twice (" + std::to_string( g_wireBodies ) + " checked; " + g_wireDuplicateExample + ")" );
		std::printf( "\nAgentHarnessEndpointTest --q7: %d passed, %d failed\n", g_pass, g_fail );
		return g_fail == 0 ? 0 : 1;
	}
	// `--q4` (a development aid): section 16 alone.
	if( argc >= 2 && std::string( argv[1] ) == "--q4" ) {
		q4Section();
		if( other > 1 ) { kill( other, SIGKILL ); int st = 0; waitpid( other, &st, 0 ); }
		Check( g_wireDuplicates == 0 && g_wireBodies > 50, "P1-2 no response (or tool result text) carried a JSON key twice (" + std::to_string( g_wireBodies ) + " checked; " + g_wireDuplicateExample + ")" );
		std::printf( "\nAgentHarnessEndpointTest --q4: %d passed, %d failed\n", g_pass, g_fail );
		return g_fail == 0 ? 0 : 1;
	}
	if( argc >= 2 && std::string( argv[1] ) == "--q2" ) {   // section 14 alone (a development aid)
		TestQ2WindowScene( MakeDir( "q2_root" ) );
		TestQ2Proxy( MakeDir( "q2p_root" ) );
		TestQ2NoRootAtLaunch( MakeDir( "q2n_root" ) );
		TestQ2RootApproval( MakeDir( "q2ra_root" ) );
		TestQ2RootApprovalFollowups( MakeDir( "q2rf_root" ) );
		TestQ2SceneReadOnce( MakeDir( "q2r_files" ) );
		if( other > 1 ) { kill( other, SIGKILL ); int st = 0; waitpid( other, &st, 0 ); }
		Check( g_wireDuplicates == 0 && g_wireBodies > 50, "P1-2 no response (or tool result text) carried a JSON key twice (" + std::to_string( g_wireBodies ) + " checked; " + g_wireDuplicateExample + ")" );
		std::printf( "\nAgentHarnessEndpointTest --q2: %d passed, %d failed\n", g_pass, g_fail );
		return g_fail == 0 ? 0 : 1;
	}
	// `--q` (a development aid): section 15 alone.
	if( argc >= 2 && std::string( argv[1] ) == "--q" ) {
		qSection();
		if( other > 1 ) { kill( other, SIGKILL ); int st = 0; waitpid( other, &st, 0 ); }
		Check( g_wireDuplicates == 0 && g_wireBodies > 20, "P1-2 no response (or tool result text) carried a JSON key twice (" + std::to_string( g_wireBodies ) + " checked; " + g_wireDuplicateExample + ")" );
		std::printf( "\nAgentHarnessEndpointTest --q: %d passed, %d failed\n", g_pass, g_fail );
		return g_fail == 0 ? 0 : 1;
	}
	if( argc >= 2 && std::string( argv[1] ) == "--live" ) {
		liveSection();
		if( other > 1 ) { kill( other, SIGKILL ); int st = 0; waitpid( other, &st, 0 ); }
		std::printf( "\nAgentHarnessEndpointTest --live: %d passed, %d failed\n", g_pass, g_fail );
		return g_fail == 0 ? 0 : 1;
	}

	TestDiscoveryRecord();
	TestEndpoint( a, b );
	TestHmacScheme();
	TestProxy( a, b );
	TestProxyReview( a, b, (std::uint64_t)other );
	TestHeadless( a );
	{
		const std::string bdir = MakeDir( "s7_bundle_resources" );
		TestS7DeclaredScenePath( WriteFile( bdir + "/empty_starter.RISEscene", SceneText( "s7_starter" ) ) );
	}
	{
		const std::string s9dir = MakeDir( "s9_scenes" );
		TestS9FullControl( WriteFile( s9dir + "/s9_scene.RISEscene", S9SceneText() ) );
		const std::string s9rdir = MakeDir( "s9_rearm_scenes" );
		TestS9ReArm( WriteFile( s9rdir + "/s9_rearm.RISEscene", SceneText( "s9_rearm_marker" ) ) );
	}
	{
		const std::string p3dir = MakeDir( "p3_scenes" );
		TestP3ReferenceLifetime( WriteFile( p3dir + "/p3_scene.RISEscene", SceneText( "p3_marker" ) ) );
	}
	{
		const std::string s11dir = MakeDir( "s11_scenes" );
		TestS11RevokeCancelsRenderJobs( WriteFile( s11dir + "/s11_scene.RISEscene", SceneText( "s11_marker" ) ) );
	}
	{
		const std::string s7dir = MakeDir( "s7_bake_scenes" );
		auto cloth = []( const char* name, const char* origin ) {
			return std::string( "\ncloth_simulation\n{\n\tname " ) + name + "\n\tvertices_u 9\n\tvertices_v 9\n\tframes 200\n\tsubsteps 4\n"
				"\tpace_ms 100\n\torigin " + origin + "\n\tcache caches/" + name + "\n\tpin u0v0\n\tpin u1v0\n}\n";
		};
		TestS7RevokeStopsBakes( WriteFile( s7dir + "/s7_bake.RISEscene", SceneText( "s7_bake_marker" ) +
			cloth( "harness_cloth", "-0.5 1 0.5" ) + cloth( "user_cloth", "0.6 1 0.5" ) ) );
	}
	TestQ2WindowScene( MakeDir( "q2_root" ) );
	TestQ2Proxy( MakeDir( "q2p_root" ) );
	TestQ2NoRootAtLaunch( MakeDir( "q2n_root" ) );
	TestQ2RootApproval( MakeDir( "q2ra_root" ) );
	TestQ2RootApprovalFollowups( MakeDir( "q2rf_root" ) );
	TestQ2SceneReadOnce( MakeDir( "q2r_files" ) );
	liveSection();
	qSection();
	q4Section();
	TestQ5View( WriteFile( MakeDir( "q5_scenes" ) + "/q5_scene.RISEscene", Q5SceneText() ) );
	TestQ7Graph( WriteFile( MakeDir( "q7_scenes" ) + "/q7_scene.RISEscene", Q7SceneText() ) );

	if( other > 1 ) {   // fork() may have failed: kill( -1 ) is everyone
		kill( other, SIGKILL );
		int st = 0;
		waitpid( other, &st, 0 );
	}

	Check( g_wireDuplicates == 0 && g_wireBodies > 200, "P1-2 no response (or tool result text) carried a JSON key twice (" + std::to_string( g_wireBodies ) + " checked; " + g_wireDuplicateExample + ")" );
	std::printf( "\nAgentHarnessEndpointTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

#else

int main()
{
	std::printf( "AgentHarnessEndpointTest: POSIX-only; trivially passing on Windows\n" );
	return 0;
}

#endif
