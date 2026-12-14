//////////////////////////////////////////////////////////////////////
//
//  RenderJobManagerTest.cpp - doc 92 S11: production render jobs
//    (src/Library/Agent/RenderJobManager.h) and the render_job_* MCP
//    verbs.
//
//    The test binary is its own worker: `--render-job-worker <job.json>`
//    runs RunRenderJobWorker exactly as `rise --render-job` does, and
//    `--render-job-worker-delay <ms> <job.json>` sleeps first, so a test
//    can plant something at the delivery target while the job runs.
//
//    Covered: the snapshot rewrite (every output-path parameter moved into
//    the job directory, a simulation cache kept, fail-closed re-check);
//    the start/status/wait/cancel lifecycle; delivery under
//    <root>/rendered/ by O_EXCL that never overwrites, and refuses a
//    symlink, a hard link or a symlinked rendered/ planted mid-job; an
//    authored pattern outside the root writing nothing there; cancel,
//    manager destruction (app quit) and owner death each leaving no
//    process behind; the S9 requester hooks; the queue cap; a scene-
//    relative texture resolving from the original directory; through
//    AgentMcpAdapter: GuiReview hiding, the wait cap, the downscaled
//    preview image block within the wire budget, the incomplete-
//    simulation refusal, Read refusal, no-root refusal, and mean-
//    luminance parity with an in-process render.
//
//  Run from the repository root (RISE_MEDIA_PATH defaults to it).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Agent/RenderJobManager.h"
#include "../src/Library/Parsers/ChunkParserRegistry.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/Agent/Base64.h"
#include "../src/Library/Simulation/SimulationProcess.h"
#include "../src/Library/Simulation/SimulationWorker.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/SceneSimulation.h"
#include "../src/Library/Job.h"
#include <sstream>
#include "TestTempDir.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <unistd.h>

extern char** environ;

using namespace RISE;
using namespace RISE::Agent;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static int passCount = 0;
static int failCount = 0;

static void Check( bool cond, const std::string& name, const std::string& detail = std::string() )
{
	if( cond ) { ++passCount; std::cout << "  PASS: " << name << std::endl; }
	else {
		++failCount;
		std::cout << "  FAIL: " << name << ( detail.empty() ? std::string() : "  [" + detail + "]" ) << std::endl;
	}
}

static std::string Slurp( const fs::path& p )
{
	std::ifstream in( p, std::ios::binary );
	return std::string( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
}

static void Spit( const fs::path& p, const std::string& s )
{
	std::ofstream out( p, std::ios::binary | std::ios::trunc );
	out << s;
}

static std::size_t CountEntries( const fs::path& dir )
{
	std::error_code ec;
	std::size_t n = 0;
	for( fs::directory_iterator it( dir, ec ), end; !ec && it != end; it.increment( ec ) ) ++n;
	return n;
}

//! No process `pid` at all (ESRCH) -- not merely "not the one we started".
static bool ProcessGone( std::uint64_t pid )
{
	if( pid == 0 ) return true;
	return ::kill( static_cast<pid_t>( pid ), 0 ) != 0 && errno == ESRCH;
}

static bool WaitGone( std::uint64_t pid, int ms )
{
	for( int i = 0; i < ms / 20; ++i ) {
		if( ProcessGone( pid ) ) return true;
		std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
	}
	return ProcessGone( pid );
}

//! `ps -p <pid>` lists nothing (the orphan check the brief asks for).
static bool PsShowsNothing( std::uint64_t pid )
{
	const std::string cmd = "ps -p " + std::to_string( pid ) + " -o pid= >/dev/null 2>&1";
	return std::system( cmd.c_str() ) != 0;
}

static fs::path g_self, g_scratch, g_jobs;

static std::uint64_t ReadChildPid( const fs::path& f )
{
	for( int i = 0; i < 200; ++i ) {
		const std::string s = Slurp( f );
		if( !s.empty() && s.back() == '\n' ) return std::strtoull( s.c_str(), nullptr, 10 );
		std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
	}
	return 0;
}
static std::string g_shapes;   // scenes/Tests/Geometry/shapes.RISEscene

//! A fresh project directory holding shapes.RISEscene.
static fs::path MakeProject( const std::string& name, const std::string& sceneText = std::string() )
{
	const fs::path dir = g_scratch / name;
	std::error_code ec;
	fs::remove_all( dir, ec );
	fs::create_directories( dir, ec );
	Spit( dir / "shapes.RISEscene", sceneText.empty() ? g_shapes : sceneText );
	return dir;
}

static RenderJobRequest MakeRequest( const fs::path& proj, unsigned w = 64, unsigned h = 64, unsigned spp = 4 )
{
	RenderJobRequest r;
	r.sceneText = Slurp( proj / "shapes.RISEscene" );
	r.sceneFile = ( proj / "shapes.RISEscene" ).string();
	r.sceneDirectory = proj.string();
	r.projectRoot = proj.string();
	r.requester = "test";
	r.width = w;
	r.height = h;
	r.samples = spp;
	r.budget = kRenderJobMaxPixelSamples;   // the long fixtures (512^2 x 16384 spp) exceed the default
	return r;
}

static RenderJobManagerSettings Settings( unsigned delayMs = 0 )
{
	RenderJobManagerSettings s;
	if( delayMs ) s.workerCommand = { g_self.string(), "--render-job-worker-delay", std::to_string( delayMs ) };
	else s.workerCommand = { g_self.string(), "--render-job-worker" };
	s.jobsDirectory = g_jobs;
	s.pollMilliseconds = 30;
	return s;
}

static std::string Replace( std::string s, const std::string& from, const std::string& to )
{
	const std::size_t at = s.find( from );
	if( at != std::string::npos ) s.replace( at, from.size(), to );
	return s;
}

//------------------------------------------------------------------
// 1. The snapshot rewrite.
//------------------------------------------------------------------
static void TestRewrite()
{
	std::printf( "[1] snapshot rewrite\n" );
	const std::string job = ( g_scratch / "rwjob" ).string();
	RenderJobRewrite rw;
	rw.jobDirectory = job;
	rw.outputBase = job + "/out/render";
	rw.checkpointBase = job + "/ckpt/render";
	rw.format = "exr";
	rw.width = 320;
	rw.height = 200;
	rw.samples = 64;
	const std::string scene =
		"RISE ASCII SCENE 7\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 4\n}\n"
		"hyperspectral_radiometric_rasterizer\n{\n\toutput_prefix /outside/hs\n\tcheckpoint_prefix /outside/ck\n\toutput_prefix /outside/hs2\n}\n"
		"file_rasterizeroutput\n{\n\tpattern /outside/evil\n\ttype PNG\n\tbpp 8\n\texposure 1.5\n}\n"
		"file_rasterizeroutput\n{\n\tpattern rendered/second\n\ttype EXR\n\texr_compression zip\n\tcolor_space sRGB\n}\n"
		"film\n{\n\twidth 800\n\theight 600\n}\n"
		"pinhole_camera\n{\n\tlocation 0 0 5\n\tlookat 0 0 0\n}\n"
		"simulation_cache\n{\n\tname s\n\tcache /keep/this/cache\n}\n";
	std::string out, error;
	RenderJobRewriteReport report;
	const bool ok = RewriteRenderJobSnapshot( scene, rw, out, report, error );
	Check( ok, "rewrite succeeds", error );
	std::size_t outputs = 0;
	for( std::size_t at = out.find( "file_rasterizeroutput" ); at != std::string::npos; at = out.find( "file_rasterizeroutput", at + 1 ) ) ++outputs;
	Check( outputs == 1, "exactly one file_rasterizeroutput remains", std::to_string( outputs ) );
	Check( out.find( "pattern " + rw.outputBase + "\n" ) != std::string::npos, "its pattern is the absolute job-dir base" );
	Check( out.find( "/outside/" ) == std::string::npos, "no authored outside write location survives" );
	Check( out.find( "rendered/second" ) == std::string::npos, "the second authored output is gone" );
	Check( out.find( "output_prefix " + rw.outputBase ) != std::string::npos &&
	       out.find( "checkpoint_prefix " + rw.checkpointBase ) != std::string::npos,
	       "both hyperspectral prefixes (every occurrence) point into the job dir" );
	Check( out.find( "cache /keep/this/cache" ) != std::string::npos, "a simulation cache is kept (read, resolved as the original)" );
	Check( out.find( "type EXR" ) != std::string::npos && out.find( "exr_compression zip" ) != std::string::npos,
	       "the EXR output carries the same-type output's knobs" );
	Check( out.find( "color_space Rec709RGB_Linear" ) != std::string::npos && out.find( "color_space sRGB" ) == std::string::npos,
	       "an EXR job is written linear (the sRGB default is overridden)" );
	Check( out.find( "width 320" ) != std::string::npos && out.find( "height 200" ) != std::string::npos &&
	       report.width == 320 && report.height == 200, "the film is resized" );
	Check( out.find( "samples 64" ) != std::string::npos && out.find( "samples 4\n" ) == std::string::npos && report.samplesApplied,
	       "the rasterizer's samples are set" );
	// Every flagged value is inside the job dir (but the cache).
	for( const OutputPathValue& v : CollectOutputPathValuesInText( out ) ) {
		if( v.param == "cache" ) continue;
		Check( PathIsWithin( v.value, job ), "flagged " + v.keyword + "." + v.param + " is inside the job dir", v.value );
	}

	// No film: one is inserted before the camera.
	{
		const std::string noFilm = "RISE ASCII SCENE 7\npathtracing_pel_rasterizer\n{\n\tsamples 4\n}\npinhole_camera\n{\n\tlocation 0 0 5\n\tlookat 0 0 0\n}\n";
		std::string o;
		RenderJobRewriteReport r;
		rw.format = "png";
		Check( RewriteRenderJobSnapshot( noFilm, rw, o, r, error ), "a scene with no film rewrites", error );
		const std::size_t film = o.find( "film\n{\n\twidth 320" ), cam = o.find( "pinhole_camera" );
		Check( film != std::string::npos && cam != std::string::npos && film < cam, "a film chunk is inserted before the camera" );
		Check( o.find( "color_space Rec709RGB_Linear" ) == std::string::npos, "a PNG job keeps the LDR default colour space" );
	}
	// Refusals.
	{
		std::string o;
		RenderJobRewriteReport r;
		RenderJobRewrite bad = rw;
		bad.width = bad.height = 0;
		const std::string huge = "RISE ASCII SCENE 7\nfilm\n{\n\twidth 9000\n\theight 100\n}\n";
		Check( !RewriteRenderJobSnapshot( huge, bad, o, r, error ), "an authored film over 8192 with no size is refused", error );
		RenderJobRewrite spaced = rw;
		spaced.jobDirectory = "/tmp/has space/job";
		spaced.outputBase = spaced.jobDirectory + "/out/render";
		spaced.checkpointBase = spaced.jobDirectory + "/ckpt/render";
		Check( !RewriteRenderJobSnapshot( scene, spaced, o, r, error ), "a job dir that cannot be one scene token is refused", error );
		RenderJobRewrite fmt = rw;
		fmt.format = "gif";
		Check( !RewriteRenderJobSnapshot( scene, fmt, o, r, error ), "an unknown format is refused" );
		RenderJobRewrite big = rw;
		big.samples = kRenderJobMaxSamples + 1;
		Check( !RewriteRenderJobSnapshot( scene, big, o, r, error ), "samples over the maximum are refused" );
	}
}

//------------------------------------------------------------------
// 2. Lifecycle, delivery, and an outside pattern writing nothing.
//------------------------------------------------------------------
static void TestLifecycle()
{
	std::printf( "[2] start/status/wait lifecycle, delivery, outside pattern\n" );
	const fs::path outside = g_scratch / "outside2";
	std::error_code ec;
	fs::create_directories( outside, ec );
	// The authored pattern points OUTSIDE the root.
	const fs::path proj = MakeProject( "life",
		Replace( g_shapes, "pattern\t\t\t\trendered/shapes", "pattern\t\t\t\t" + ( outside / "evil" ).string() ) );
	Check( Slurp( proj / "shapes.RISEscene" ).find( ( outside / "evil" ).string() ) != std::string::npos,
	       "fixture: the scene's pattern names a location outside the root" );
	RenderJobManager m( Settings( 800 ) );   // the worker idles 0.8 s, so the running state can be inspected
	std::string id, error;
	const bool started = m.Start( MakeRequest( proj ), id, error );
	Check( started && id.rfind( "rj-", 0 ) == 0, "Start returns a job id", error );
	RenderJobInfo j;
	Check( m.Job( id, j ) && ( j.state == RenderJobState::Running || j.state == RenderJobState::Queued ),
	       "a fresh job is queued or running", RenderJobStateName( j.state ) );
	Check( m.ActiveCount() == 1, "it is active" );
	const fs::path jobDir = g_jobs / id;
	Check( fs::is_directory( jobDir ) || j.state != RenderJobState::Running, "its private job dir exists while it runs" );
	if( fs::is_directory( jobDir ) ) {
		struct stat st;
		Check( ::lstat( jobDir.c_str(), &st ) == 0 && ( st.st_mode & 077 ) == 0, "the job dir is owner-only (0700)" );
		const std::string snap = Slurp( jobDir / "scene.RISEscene" );
		Check( snap.find( ( outside / "evil" ).string() ) == std::string::npos && snap.find( "pattern " + jobDir.string() + "/out/render" ) != std::string::npos,
		       "the snapshot's pattern was rewritten into the job dir" );
		const std::string jj = Slurp( jobDir / "job.json" );
		Check( jj.find( "\"sceneDirectory\":\"" + proj.string() + "\"" ) != std::string::npos, "job.json carries the original scene dir" );
	}
	const bool done = m.Wait( id, 60000, j );
	Check( done && j.state == RenderJobState::Finished, "the job finishes", RenderJobStateName( j.state ) + std::string( " " ) + j.error );
	Check( j.outputs.size() >= 1 && j.outputs[0] == j.plannedOutput && j.plannedOutput.rfind( "rendered/shapes-" + id, 0 ) == 0,
	       "the primary output is rendered/<scene>-<id>.png", j.plannedOutput );
	for( const std::string& o : j.outputs ) Check( fs::is_regular_file( proj / o ) && fs::file_size( proj / o ) > 0, "delivered " + o );
	Check( CountEntries( outside ) == 0, "nothing was written at the authored outside pattern" );
	Check( !fs::exists( jobDir ), "the job dir is deleted on the terminal state" );
	Check( j.previewWidth == 64 && j.previewHeight == 64 && j.previewPng.size() > 8 && j.previewPng.compare( 1, 3, "PNG" ) == 0,
	       "a PNG preview of the frame (64 px <= 512) is kept" );
	Check( j.haveMean && j.meanLinear[0] > 0, "the worker reports the linear mean" );
	Check( j.progress == 1 && ProcessGone( j.pid ), "progress 1 and the worker is gone" );
	Check( m.ActiveCount() == 0, "nothing active afterwards" );
	std::string ce;
	Check( !m.Cancel( id, ce ), "a finished job cannot be cancelled" );
	Check( !m.Job( "rj-nope", j ), "an unknown id is not found" );
}

//------------------------------------------------------------------
// 3. Delivery is O_EXCL: early refusal, and mid-job plants refused.
//------------------------------------------------------------------
static void TestDeliveryRefusals()
{
	std::printf( "[3] O_EXCL delivery: never overwrites; symlink / hard link / symlinked rendered refused\n" );
	const fs::path outside = g_scratch / "outside3";
	std::error_code ec;
	fs::create_directories( outside, ec );
	const fs::path proj = MakeProject( "excl" );
	fs::create_directories( proj / "rendered", ec );

	// Early: an existing target refuses the start.
	Spit( proj / "rendered" / "final.png", "user data" );
	{
		RenderJobManager m( Settings() );
		RenderJobRequest r = MakeRequest( proj );
		r.output = "final.png";
		std::string id, error;
		Check( !m.Start( r, id, error ), "an existing rendered/final.png refuses the start", error );
		Check( Slurp( proj / "rendered" / "final.png" ) == "user data", "the existing file is untouched" );
		r.output = "../escape.png";
		Check( !m.Start( r, id, error ), "an output with `..` is refused", error );
		r.output = "final.exr";
		r.format = "png";
		Check( !m.Start( r, id, error ), "an output whose extension contradicts the format is refused", error );
	}

	RenderJobManager m( Settings( 1500 ) );
	auto plantAndRun = [&]( const std::string& output, const std::function<void()>& plant, RenderJobInfo& j ) {
		RenderJobRequest r = MakeRequest( proj );
		r.output = output;
		std::string id, error;
		if( !m.Start( r, id, error ) ) { Check( false, "start " + output, error ); return false; }
		plant();
		m.Wait( id, 60000, j );
		return true;
	};
	RenderJobInfo j;
	// A regular file planted while the job runs: never overwritten.
	if( plantAndRun( "late.png", [&] { Spit( proj / "rendered" / "late.png", "keep" ); }, j ) ) {
		Check( j.state == RenderJobState::Failed && j.error.find( "late.png" ) != std::string::npos,
		       "a file planted at the target mid-job fails the delivery", j.error );
		Check( Slurp( proj / "rendered" / "late.png" ) == "keep", "the planted file is never overwritten" );
		Check( j.outputs.empty(), "nothing is reported delivered" );
	}
	// A symlink to an outside (missing) file.
	if( plantAndRun( "sym.png", [&] { fs::create_symlink( outside / "victim.png", proj / "rendered" / "sym.png" ); }, j ) ) {
		Check( j.state == RenderJobState::Failed, "a symlink planted at the target is refused", j.error );
		Check( !fs::exists( outside / "victim.png" ), "nothing is written through the symlink" );
	}
	// A symlink to an outside EXISTING file.
	Spit( outside / "victim2.png", "outside data" );
	if( plantAndRun( "sym2.png", [&] { fs::create_symlink( outside / "victim2.png", proj / "rendered" / "sym2.png" ); }, j ) ) {
		Check( j.state == RenderJobState::Failed && Slurp( outside / "victim2.png" ) == "outside data",
		       "a symlink to an existing outside file is refused, the file untouched", j.error );
	}
	// A hard link to an outside file.
	Spit( outside / "hl_victim.png", "orig" );
	if( plantAndRun( "hl.png", [&] { fs::create_hard_link( outside / "hl_victim.png", proj / "rendered" / "hl.png" ); }, j ) ) {
		Check( j.state == RenderJobState::Failed && Slurp( outside / "hl_victim.png" ) == "orig",
		       "a hard link planted at the target is refused, the linked file untouched", j.error );
	}
	// rendered/ itself swapped for a symlink to an outside directory.
	{
		const fs::path proj2 = MakeProject( "excl2" );
		fs::create_directories( outside / "rdir", ec );
		RenderJobRequest r = MakeRequest( proj2 );
		std::string id, error;
		if( m.Start( r, id, error ) ) {
			fs::create_symlink( outside / "rdir", proj2 / "rendered" );
			m.Wait( id, 60000, j );
			Check( j.state == RenderJobState::Failed, "a symlinked rendered/ is refused at delivery", j.error );
			Check( CountEntries( outside / "rdir" ) == 0, "nothing lands in the symlink's target" );
		} else Check( false, "start for the symlinked rendered/ case", error );
	}
	Check( CountEntries( g_jobs ) == 0, "every refused job's directory was removed" );
}

//------------------------------------------------------------------
// 4. Cancel, app quit and owner death leave no process.
//------------------------------------------------------------------
static bool WaitRunning( RenderJobManager& m, const std::string& id, RenderJobInfo& j );

//! Doc 93 P3 review: a job delivers into the directory it was started for, not into whatever its name
//! means when the render ends; and Start honours the requesting session's own pin.
static void TestRootPin()
{
	std::printf( "[3b] the project root is pinned: at Start, and from Start to delivery\n" );
	std::error_code ec;
	const fs::path outside = g_scratch / "outside3b", moved = g_scratch / "pin_moved";
	fs::remove_all( moved, ec );
	fs::create_directories( outside, ec );
	const fs::path proj = MakeProject( "pin" );
	RenderJobManager m( Settings( 1500 ) );
	RenderJobRequest req = MakeRequest( proj );
	std::string id, error;
	req.projectRootPin = ProjectRootJail::PinRoot( proj.string(), error );
	Check( m.Start( req, id, error ), "a job starts on a pinned root", error );
	RenderJobInfo j;
	Check( WaitRunning( m, id, j ), "it runs" );
	fs::rename( proj, moved );
	fs::create_directory_symlink( outside, proj );
	Check( m.Wait( id, 60000, j ) && j.state == RenderJobState::Failed && j.error.find( "no longer the directory" ) != std::string::npos,
	       "the root swapped while it ran: delivery is refused", std::string( RenderJobStateName( j.state ) ) + " " + j.error );
	Check( CountEntries( outside ) == 0, "nothing was delivered into the directory that took its place" );
	std::string id2;
	Check( !m.Start( req, id2, error ) && error.find( "no longer the directory" ) != std::string::npos, "a new job on the swapped root is refused at Start", error );
	fs::remove( proj, ec );
	fs::rename( moved, proj, ec );
	Check( m.Start( req, id2, error ) && m.Wait( id2, 60000, j ) && j.state == RenderJobState::Finished, "with the directory back, a job starts and delivers", error + j.error );
}

static bool WaitRunning( RenderJobManager& m, const std::string& id, RenderJobInfo& j )
{
	for( int i = 0; i < 500; ++i ) {
		if( m.Job( id, j ) && j.state == RenderJobState::Running && j.pid != 0 && j.progress >= 0 ) {
			// Give the worker time to load (so the kill hits a render).
			std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
			return true;
		}
		std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
	}
	return false;
}

static void TestCancelAndOrphans()
{
	std::printf( "[4] cancel kills the worker; destruction (app quit) and owner death leave no orphan\n" );
	const fs::path proj = MakeProject( "cancel" );
	{
		RenderJobManager m( Settings() );
		std::string id, error;
		Check( m.Start( MakeRequest( proj, 512, 512, 16384 ), id, error ), "a long job starts", error );
		RenderJobInfo j;
		Check( WaitRunning( m, id, j ), "it is running with a pid" );
		const std::uint64_t pid = j.pid;
		Check( !ProcessGone( pid ), "the worker process exists" );
		const auto t0 = Clock::now();
		Check( m.Cancel( id, error ), "Cancel accepts it", error );
		Check( m.Job( id, j ) && ( j.state == RenderJobState::Cancelling || j.state == RenderJobState::Cancelled ), "it is cancelling" );
		Check( m.Wait( id, 10000, j ) && j.state == RenderJobState::Cancelled, "it ends cancelled", RenderJobStateName( j.state ) );
		Check( std::chrono::duration<double>( Clock::now() - t0 ).count() < 5, "promptly" );
		Check( WaitGone( pid, 2000 ) && PsShowsNothing( pid ), "the worker process is gone (ps -p lists nothing)" );
		Check( !fs::exists( g_jobs / id ), "its directory is removed" );
		Check( !fs::exists( proj / "rendered" ) || CountEntries( proj / "rendered" ) == 0, "a cancelled job delivers nothing" );
		// A queued job is cancelled at once (one running job per scene).
		std::string a, b;
		Check( m.Start( MakeRequest( proj, 512, 512, 16384 ), a, error ) && m.Start( MakeRequest( proj, 64, 64, 4 ), b, error ),
		       "two jobs on one scene", error );
		Check( m.Job( b, j ) && j.state == RenderJobState::Queued, "the second waits: one running job per scene" );
		Check( m.Cancel( b, error ) && m.Job( b, j ) && j.state == RenderJobState::Cancelled && j.pid == 0, "a queued job is cancelled at once" );
		RenderJobInfo ja;
		Check( WaitRunning( m, a, ja ), "the first runs" );
		Check( m.CancelAll() == 1 && m.Wait( a, 10000, ja ) && ja.state == RenderJobState::Cancelled, "CancelAll stops it" );
		Check( WaitGone( ja.pid, 2000 ), "and its process" );
	}
	// App quit: the destructor kills a live worker.
	{
		std::uint64_t pid = 0;
		std::string id;
		{
			RenderJobManager m( Settings() );
			std::string error;
			Check( m.Start( MakeRequest( proj, 512, 512, 16384 ), id, error ), "a long job for the quit case", error );
			RenderJobInfo j;
			Check( WaitRunning( m, id, j ), "running" );
			pid = j.pid;
		}
		Check( WaitGone( pid, 3000 ) && PsShowsNothing( pid ), "destroying the manager (app quit) killed the worker" );
		Check( !fs::exists( g_jobs / id ), "and removed its directory" );
	}
	// Owner death: a worker whose owner is gone exits on its own.
	{
		const fs::path dir = g_jobs / "rj-ownerdeath";
		std::error_code ec;
		fs::create_directories( dir / "out", ec );
		fs::create_directories( dir / "ckpt", ec );
		RenderJobRewrite rw;
		rw.jobDirectory = dir.string();
		rw.outputBase = ( dir / "out" / "render" ).string();
		rw.checkpointBase = ( dir / "ckpt" / "render" ).string();
		rw.format = "png";
		rw.width = 512; rw.height = 512; rw.samples = 16384;
		rw.budget = kRenderJobMaxPixelSamples;
		std::string snap, error;
		RenderJobRewriteReport report;
		Check( RewriteRenderJobSnapshot( g_shapes, rw, snap, report, error ), "owner-death fixture rewrites", error );
		Spit( dir / "scene.RISEscene", snap );
		// The "owner" is a short-lived child.
		std::uint64_t owner = 0;
		Check( Simulation::SpawnDetachedProcess( { "/bin/sleep", "1" }, dir / "owner.log", owner, error ), "spawn a short-lived owner", error );
		const std::uint64_t stamp = Simulation::ProcessStartStamp( owner );
		Spit( dir / "job.json", "{\"jobDir\":\"" + dir.string() + "\",\"scene\":\"" + ( dir / "scene.RISEscene" ).string() +
			"\",\"sceneFile\":\"\",\"sceneDirectory\":\"" + proj.string() + "\",\"ownerPid\":\"" + std::to_string( owner ) +
			"\",\"ownerStamp\":\"" + std::to_string( stamp ) + "\"}" );
		std::uint64_t worker = 0;
		const fs::path childFile = g_scratch / "child_ownerdeath.pid";
		::setenv( "RJ_CHILD_PID_FILE", childFile.c_str(), 1 );
		Check( Simulation::SpawnDetachedProcess( { g_self.string(), "--render-job-worker-child", ( dir / "job.json" ).string() },
			dir / "worker.log", worker, error ), "spawn a worker (with a helper child) owned by it", error );
		::unsetenv( "RJ_CHILD_PID_FILE" );
		int code = -1;
		bool notChild = false;
		for( int i = 0; i < 300 && !Simulation::ReapChildProcess( owner, code, notChild ); ++i )
			std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
		Check( !ProcessGone( worker ), "the worker outlives a live owner" );
		int wcode = -1;
		bool reaped = false;
		for( int i = 0; i < 250 && !reaped; ++i ) {
			reaped = Simulation::ReapChildProcess( worker, wcode, notChild );
			if( !reaped ) std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
		}
		Check( reaped && wcode == 3, "the worker exits (code 3) once its owner is gone", std::to_string( wcode ) );
		Check( PsShowsNothing( worker ), "no orphan worker remains" );
		const std::uint64_t child = ReadChildPid( childFile );
		Check( child != 0 && WaitGone( child, 3000 ) && PsShowsNothing( child ), "the worker's helper child died with it (process group)",
		       std::to_string( child ) );
		RenderJobManager sweeper( Settings() );   // construction (startup) sweeps
		Check( !fs::exists( dir ), "a dead owner's directory is swept when a manager starts" );
	}
}

//------------------------------------------------------------------
// 5. S9 hooks, the cap, and the scene directory.
//------------------------------------------------------------------
static void TestHooksCapAndSceneDir()
{
	std::printf( "[5] requester hooks (S9), the queue cap, scene-relative media\n" );
	{
		RenderJobManager m( Settings() );
		const fs::path p1 = MakeProject( "hook1" ), p2 = MakeProject( "hook2" );
		RenderJobRequest r1 = MakeRequest( p1, 512, 512, 16384 ), r2 = MakeRequest( p2, 512, 512, 16384 );
		r1.requester = "harness:claude-code#1";
		r2.requester = "harness:codex#2";
		std::string a, b, error;
		Check( m.Start( r1, a, error ) && m.Start( r2, b, error ), "two harness jobs on two scenes", error );
		RenderJobInfo ja, jb;
		Check( WaitRunning( m, a, ja ) && WaitRunning( m, b, jb ), "both run (one per scene, not one overall)" );
		Check( m.CancelByRequester( "harness:claude-code#1" ) == 1, "CancelByRequester stops exactly that session's job" );
		Check( m.Job( b, jb ) && jb.state == RenderJobState::Running, "the other session's job keeps running" );
		Check( m.CancelByRequesterPrefix( "harness:" ) == 1, "CancelByRequesterPrefix(\"harness:\") stops the rest (Revoke)" );
		Check( m.Wait( a, 10000, ja ) && m.Wait( b, 10000, jb ) && ja.state == RenderJobState::Cancelled && jb.state == RenderJobState::Cancelled,
		       "both end cancelled" );
		Check( WaitGone( ja.pid, 2000 ) && WaitGone( jb.pid, 2000 ), "no worker left" );
	}
	{
		RenderJobManager m( Settings( 4000 ) );
		std::vector<std::string> ids;
		std::string error;
		for( int i = 0; i < 4; ++i ) {
			std::string id;
			RenderJobRequest r = MakeRequest( MakeProject( "cap" + std::to_string( i ) ) );
			if( m.Start( r, id, error ) ) ids.push_back( id );
		}
		Check( ids.size() == 4, "four jobs are accepted", error );
		std::string id;
		Check( !m.Start( MakeRequest( MakeProject( "cap4" ) ), id, error ) && error.find( "4" ) != std::string::npos,
		       "a fifth is refused (cap 4)", error );
		Check( m.CancelAll() == 4, "CancelAll cancels the four" );
		for( const std::string& x : ids ) { RenderJobInfo j; m.Wait( x, 10000, j ); Check( j.state == RenderJobState::Cancelled, "cap job cancelled" ); }
	}
	// A texture named relative to the scene resolves from the ORIGINAL
	// directory (it is in neither the cwd nor RISE_MEDIA_PATH).
	{
		// Every material's reflectance becomes the texture, so whether it
		// loaded shows in the image (a missing PNG is a 0x0, black painter).
		std::string withTexture;
		{
			std::istringstream lines( g_shapes );
			std::string line;
			bool painted = false;
			while( std::getline( lines, line ) ) {
				if( !painted && line == "lambertian_material" ) {
					withTexture += "png_painter\n{\n\tname rj_tex\n\tfile rjtex_only_here.png\n}\n\n";
					painted = true;
				}
				withTexture += ( line.find( "reflectance" ) != std::string::npos ? std::string( "\treflectance\t\t\trj_tex" ) : line ) + "\n";
			}
		}
		RenderJobManager m( Settings() );
		const fs::path good = MakeProject( "tex_ok", withTexture );
		std::error_code ec;
		fs::copy_file( "textures/cel.png", good / "rjtex_only_here.png", ec );
		Check( !ec && !fs::exists( "rjtex_only_here.png" ), "fixture: the texture lives only in the project dir" );
		std::string id, error;
		RenderJobInfo j;
		Check( m.Start( MakeRequest( good, 64, 64, 16 ), id, error ) && m.Wait( id, 60000, j ) && j.state == RenderJobState::Finished,
		       "the textured scene renders", error + j.error );
		const double withTex = j.meanLinear[0] + j.meanLinear[1] + j.meanLinear[2];
		const fs::path bad = MakeProject( "tex_missing", withTexture );
		Check( m.Start( MakeRequest( bad, 64, 64, 16 ), id, error ) && m.Wait( id, 60000, j ) && j.state == RenderJobState::Finished,
		       "control: the same scene without the texture file renders", error + j.error );
		const double without = j.meanLinear[0] + j.meanLinear[1] + j.meanLinear[2];
		Check( withTex > 0.001 && withTex > 3 * without,
		       "a scene-relative texture resolves from the original scene dir (textured objects lit, the control dark)",
		       std::to_string( withTex ) + " vs " + std::to_string( without ) );
	}
	// No project root.
	{
		RenderJobManager m( Settings() );
		RenderJobRequest r = MakeRequest( MakeProject( "noroot" ) );
		r.projectRoot.clear();
		std::string id, error;
		Check( !m.Start( r, id, error ) && error.find( "save" ) != std::string::npos, "no project root: refused, save first", error );
	}
}

//------------------------------------------------------------------
// 6. Through the MCP adapter.
//------------------------------------------------------------------
static int g_id = 1000;

static JsonValue Call( AgentMcpAdapter& a, const std::string& tool, const JsonValue& args, std::string* rawLine = nullptr )
{
	JsonValue params = JsonValue::MakeObject();
	params.set( "name", JsonValue::MakeString( tool ) );
	params.set( "arguments", args );
	JsonValue r = JsonValue::MakeObject();
	r.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	r.set( "id", JsonValue::MakeNumber( ++g_id ) );
	r.set( "method", JsonValue::MakeString( "tools/call" ) );
	r.set( "params", params );
	const std::string line = a.HandleLine( JsonSerialize( r ) );
	if( rawLine ) *rawLine = line;
	JsonValue env;
	std::string err;
	JsonParse( line, env, err );
	return env;
}

//! The first text block of a tools/call result, parsed.
static JsonValue TextResult( const JsonValue& env )
{
	const JsonValue& content = env.get( "result" ).get( "content" );
	for( std::size_t i = 0; i < content.size(); ++i ) {
		if( content.at( i ).get( "type" ).asString() != "text" ) continue;
		JsonValue v;
		std::string err;
		JsonParse( content.at( i ).get( "text" ).asString(), v, err );
		return v;
	}
	return JsonValue();
}

static std::set<std::string> ToolNames( AgentMcpAdapter& a )
{
	JsonValue r = JsonValue::MakeObject();
	r.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
	r.set( "id", JsonValue::MakeNumber( ++g_id ) );
	r.set( "method", JsonValue::MakeString( "tools/list" ) );
	JsonValue env;
	std::string err;
	JsonParse( a.HandleLine( JsonSerialize( r ) ), env, err );
	std::set<std::string> names;
	const JsonValue& t = env.get( "result" ).get( "tools" );
	for( std::size_t i = 0; i < t.size(); ++i ) names.insert( t.at( i ).get( "name" ).asString() );
	return names;
}

static JsonValue Obj() { return JsonValue::MakeObject(); }

//! Doc 93 P5: the session may not have checked a simulation's cache (too large to configure there), so the
//! job's own process does, and fails rather than render one that is not current.
static void TestSimulationsInTheWorker()
{
	const std::string cloth = g_shapes + "\ncloth_simulation\n{\n\tname flag\n\tvertices_u 9\n\tvertices_v 9\n\tframes 2\n\tsubsteps 4\n"
		"\torigin -0.5 1 0.5\n\tcache caches/flag\n\tpin u0v0\n}\n";
	const fs::path proj = MakeProject( "simworker", cloth );
	const std::string file = ( proj / "shapes.RISEscene" ).string();
	std::unique_ptr<AgentSession> session = AgentSession::LoadFromFile( file );
	Check( session != nullptr, "loaded a scene with a cloth" );
	if( !session ) return;
	Job* job = dynamic_cast<Job*>( session->SimulationJob() );
	if( job ) job->SimulationGraph().ForTest_SetInteractiveLimits( 0, 0 );   // everything is too large here
	AgentMcpAdapter a( std::move( session ), AgentAutonomy::Commit, McpSessionClass::Headless );
	JsonValue args = Obj();
	args.set( "width", JsonValue::MakeNumber( 64 ) );
	args.set( "height", JsonValue::MakeNumber( 64 ) );
	args.set( "samples", JsonValue::MakeNumber( 1 ) );
	const auto run = [&]( std::string& state, std::string& error ) {
		const JsonValue st = TextResult( Call( a, "render_job_start", args ) );
		state = "refused"; error = st.get( "message" ).asString();
		if( !st.get( "ok" ).asBool() ) return;
		JsonValue w = Obj(), res;
		w.set( "jobId", st.get( "jobId" ) );
		w.set( "timeoutMs", JsonValue::MakeNumber( 25000 ) );
		for( int i = 0; i < 4 && !res.get( "completed" ).asBool( false ); ++i ) res = TextResult( Call( a, "render_job_wait", w ) );
		state = res.get( "job" ).get( "state" ).asString();
		error = res.get( "job" ).get( "error" ).asString();
	};
	const auto bake = [&]() {
		std::ostringstream out, err;
		const int rc = Simulation::WorkerMain( { "bake", file, "flag" }, out, err );
		Check( rc == 0, "the cloth is baked", out.str() + err.str() );
	};
	std::string state, error;
	run( state, error );
	Check( state == "refused" && error.find( "simulation `flag` is missing" ) == 0, "no cache: refused at once", state + " " + error );
	bake();
	std::error_code ec;
	fs::remove( proj / "caches" / "flag" / "rise-sim.scene.cbor", ec );   // the session cannot recognise it
	run( state, error );
	Check( state == "finished", "a cache the session could not check: the job does, and renders", state + " " + error );
	// The same cache, the document asking for something else.
	const JsonValue set = TextResult( Call( a, "sim_param_set", [] { JsonValue p = Obj();
		p.set( "simulation", JsonValue::MakeString( "flag" ) ); p.set( "param", JsonValue::MakeString( "substeps" ) );
		p.set( "value", JsonValue::MakeString( "5" ) ); return p; }() ) );
	Check( set.get( "applied" ).asBool( false ), "(premise) the cache is stale now", JsonSerialize( set ) );
	run( state, error );
	Check( state == "failed" && error.find( "simulation `flag` is stale" ) != std::string::npos && error.find( "bake it first" ) != std::string::npos,
	       "MONEY: the job fails and says why, instead of rendering a stale cache", state + " " + error );
}

static void TestThroughAdapter()
{
	std::printf( "[6] the render_job_* verbs through AgentMcpAdapter\n" );
	static const char* const kVerbs[] = { "render_job_start", "render_job_status", "render_job_wait", "render_job_cancel" };

	// Visibility per class.
	{
		AgentMcpAdapter review( nullptr, AgentAutonomy::Propose, McpSessionClass::GuiReview );
		const std::set<std::string> rv = ToolNames( review );
		for( const char* v : kVerbs ) {
			Check( rv.count( v ) == 0, std::string( "GuiReview hides " ) + v );
			const JsonValue env = Call( review, v, Obj() );
			Check( env.get( "error" ).get( "code" ).asNumber() == -32601, std::string( "GuiReview: " ) + v + " answers -32601" );
		}
		for( McpSessionClass cls : { McpSessionClass::Headless, McpSessionClass::GuiFull } ) {
			AgentMcpAdapter a( nullptr, AgentAutonomy::Commit, cls );
			const std::set<std::string> names = ToolNames( a );
			for( const char* v : kVerbs )
				Check( names.count( v ) == 1, std::string( cls == McpSessionClass::Headless ? "Headless" : "GuiFull" ) + " lists " + v );
		}
	}

	const fs::path proj = MakeProject( "mcp" );
	std::unique_ptr<AgentSession> s = AgentSession::LoadFromFile( ( proj / "shapes.RISEscene" ).string() );
	Check( s != nullptr, "loaded a session on the project scene" );
	if( !s ) return;
	AgentMcpAdapter a( std::move( s ), AgentAutonomy::Commit, McpSessionClass::Headless );
	Check( a.WaitCapMs() == 25000, "Headless waits are capped at 25 s" );

	// A finished job: the wait result carries the preview as an image block.
	{
		JsonValue args = Obj();
		args.set( "width", JsonValue::MakeNumber( 1024 ) );
		args.set( "height", JsonValue::MakeNumber( 512 ) );
		args.set( "samples", JsonValue::MakeNumber( 1 ) );
		const JsonValue st = TextResult( Call( a, "render_job_start", args ) );
		Check( st.get( "ok" ).asBool() && st.get( "jobId" ).isString(), "render_job_start{1024x512,1 spp} ok", JsonSerialize( st ) );
		const std::string id = st.get( "jobId" ).asString();
		Check( st.get( "job" ).get( "snapshotHeadVersion" ).get( "revision" ).asNumber() >= 1, "the job names its snapshot head version" );
		std::string line;
		JsonValue env;
		for( int i = 0; i < 20; ++i ) {
			JsonValue w = Obj();
			w.set( "jobId", JsonValue::MakeString( id ) );
			w.set( "timeoutMs", JsonValue::MakeNumber( 25000 ) );
			env = Call( a, "render_job_wait", w, &line );
			if( TextResult( env ).get( "completed" ).asBool() ) break;
		}
		const JsonValue res = TextResult( env );
		Check( res.get( "completed" ).asBool() && res.get( "job" ).get( "state" ).asString() == "finished", "render_job_wait completes finished",
		       JsonSerialize( res ) );
		const JsonValue& content = env.get( "result" ).get( "content" );
		std::string b64, text;
		for( std::size_t i = 0; i < content.size(); ++i ) {
			if( content.at( i ).get( "type" ).asString() == "image" ) b64 = content.at( i ).get( "data" ).asString();
			if( content.at( i ).get( "type" ).asString() == "text" ) text = content.at( i ).get( "text" ).asString();
		}
		std::vector<unsigned char> png;
		Check( !b64.empty() && Base64Decode( b64, png ) && png.size() > 24, "the result carries an image block" );
		if( png.size() > 24 ) {
			const unsigned w = ( unsigned( png[16] ) << 24 ) | ( unsigned( png[17] ) << 16 ) | ( unsigned( png[18] ) << 8 ) | png[19];
			const unsigned h = ( unsigned( png[20] ) << 24 ) | ( unsigned( png[21] ) << 16 ) | ( unsigned( png[22] ) << 8 ) | png[23];
			Check( w == 512 && h == 256, "the preview is downscaled to 512 px on the long edge (not the 1024 px file)",
			       std::to_string( w ) + "x" + std::to_string( h ) );
			Check( png.size() <= kRenderJobPreviewMaxBytes, "the preview fits its byte budget" );
		}
		Check( text.find( "<omitted: see image block>" ) != std::string::npos && text.size() < 36 * 1024,
		       "the text block omits the base64 and is under the 36 KB wire budget", std::to_string( text.size() ) );
		Check( line.size() < 512 * 1024, "the whole response line is bounded", std::to_string( line.size() ) );
		const JsonValue& outs = res.get( "job" ).get( "outputs" );
		Check( outs.size() >= 1 && fs::is_regular_file( proj / outs.at( 0 ).asString() ), "the output lands under <root>/rendered/",
		       JsonSerialize( outs ) );
		{
			std::error_code eec;
			const std::string root = res.get( "job" ).get( "root" ).asString();
			Check( root == proj.string() || ( !root.empty() && fs::equivalent( root, proj, eec ) ), "the result names the root", root );
		}
		// status by id also carries it; the list form never does.
		JsonValue q = Obj();
		q.set( "jobId", JsonValue::MakeString( id ) );
		const JsonValue senv = Call( a, "render_job_status", q );
		Check( senv.get( "result" ).get( "content" ).at( 0 ).get( "type" ).asString() == "image", "render_job_status{jobId} of a finished job shows the preview" );
		const JsonValue lenv = Call( a, "render_job_status", Obj() );
		Check( lenv.get( "result" ).get( "content" ).size() == 1 && TextResult( lenv ).get( "jobs" ).size() >= 1, "the list form is text only" );
	}

	// The wait cap: a long job; a 60 s wait returns at the cap.
	{
		a.SetWaitCapMs( 400 );
		JsonValue args = Obj();
		args.set( "width", JsonValue::MakeNumber( 512 ) );
		args.set( "height", JsonValue::MakeNumber( 512 ) );
		args.set( "samples", JsonValue::MakeNumber( 16384 ) );
		args.set( "pixelSampleBudget", JsonValue::MakeNumber( static_cast<double>( kRenderJobMaxPixelSamples ) ) );
		const JsonValue st = TextResult( Call( a, "render_job_start", args ) );
		const std::string id = st.get( "jobId" ).asString();
		Check( st.get( "ok" ).asBool(), "a long job starts over MCP", JsonSerialize( st ) );
		JsonValue w = Obj();
		w.set( "jobId", JsonValue::MakeString( id ) );
		w.set( "timeoutMs", JsonValue::MakeNumber( 60000 ) );
		const auto t0 = Clock::now();
		const JsonValue res = TextResult( Call( a, "render_job_wait", w ) );
		const double secs = std::chrono::duration<double>( Clock::now() - t0 ).count();
		Check( !res.get( "completed" ).asBool() && secs < 3.0, "render_job_wait{60000} returns at the session cap (0.4 s here)",
		       std::to_string( secs ) );
		a.SetWaitCapMs( 25000 );
		RenderJobInfo j;
		RenderJobManager::Instance().Job( id, j );
		JsonValue wc = Obj();   // render_job_cancel takes only the id (an external session refuses `timeoutMs`, doc 93 P6)
		wc.set( "jobId", JsonValue::MakeString( id ) );
		const JsonValue c = TextResult( Call( a, "render_job_cancel", wc ) );
		Check( c.get( "cancelled" ).asBool(), "render_job_cancel accepts it" );
		JsonValue w2 = Obj();
		w2.set( "jobId", JsonValue::MakeString( id ) );
		const JsonValue done = TextResult( Call( a, "render_job_wait", w2 ) );
		Check( done.get( "job" ).get( "state" ).asString() == "cancelled", "and it ends cancelled" );
		Check( WaitGone( j.pid, 2000 ), "its worker is gone" );
	}

	// Parity with an in-process render (renders are rand()-seeded: compare means).
	{
		JsonValue args = Obj();
		args.set( "width", JsonValue::MakeNumber( 64 ) );
		args.set( "height", JsonValue::MakeNumber( 64 ) );
		args.set( "samples", JsonValue::MakeNumber( 16 ) );
		const JsonValue rr = TextResult( Call( a, "render", args ) );
		const double inLum = 0.2126 * rr.get( "meanR" ).asNumber() + 0.7152 * rr.get( "meanG" ).asNumber() + 0.0722 * rr.get( "meanB" ).asNumber();
		const JsonValue st = TextResult( Call( a, "render_job_start", args ) );
		JsonValue w = Obj();
		w.set( "jobId", JsonValue::MakeString( st.get( "jobId" ).asString() ) );
		w.set( "timeoutMs", JsonValue::MakeNumber( 25000 ) );
		const JsonValue res = TextResult( Call( a, "render_job_wait", w ) );
		const JsonValue& m = res.get( "job" ).get( "meanLinear" );
		const double jobLum = 0.2126 * m.at( 0 ).asNumber() + 0.7152 * m.at( 1 ).asNumber() + 0.0722 * m.at( 2 ).asNumber();
		Check( inLum > 0 && std::fabs( jobLum - inLum ) <= 0.02 * inLum, "job mean luminance within 2% of an in-process render",
		       std::to_string( jobLum ) + " vs " + std::to_string( inLum ) );
	}

	// Refusals.
	{
		JsonValue bad = Obj();
		bad.set( "width", JsonValue::MakeNumber( 9000 ) );
		bad.set( "height", JsonValue::MakeNumber( 64 ) );
		Check( Call( a, "render_job_start", bad ).get( "result" ).get( "isError" ).asBool(), "width over 8192 is an invalid-params error" );
		JsonValue half = Obj();
		half.set( "width", JsonValue::MakeNumber( 64 ) );
		Check( Call( a, "render_job_start", half ).get( "result" ).get( "isError" ).asBool(), "width without height is refused" );

		// Read posture: start is refused (cancel too), status/wait are not.
		std::unique_ptr<AgentSession> rs = AgentSession::LoadFromFile( ( proj / "shapes.RISEscene" ).string() );
		AgentMcpAdapter ra( std::move( rs ), AgentAutonomy::Read, McpSessionClass::Headless );
		Check( Call( ra, "render_job_start", Obj() ).get( "result" ).get( "isError" ).asBool(), "Read: render_job_start is refused" );
		Check( !Call( ra, "render_job_status", Obj() ).get( "result" ).get( "isError" ).asBool(), "Read: render_job_status works" );

		// An unarmed (InProcess) session has no project root.
		std::unique_ptr<AgentSession> us = AgentSession::LoadFromFile( ( proj / "shapes.RISEscene" ).string() );
		AgentMcpAdapter ua( std::move( us ), AgentAutonomy::Commit, McpSessionClass::InProcess );
		const JsonValue u = TextResult( Call( ua, "render_job_start", Obj() ) );
		Check( !u.get( "ok" ).asBool( true ) && u.get( "message" ).asString().find( "save" ) != std::string::npos,
		       "a session with no project root is refused (save first)", JsonSerialize( u ) );

		TestSimulationsInTheWorker();
		// An incomplete simulation refuses the job.
		const fs::path sim = MakeProject( "sim", g_shapes + "\nsimulation_cache\n{\n\tname rj_sim\n\tcache caches/rj_sim\n}\n" );
		std::unique_ptr<AgentSession> ss = AgentSession::LoadFromFile( ( sim / "shapes.RISEscene" ).string() );
		Check( ss != nullptr, "loaded a scene with an unbaked simulation" );
		if( ss ) {
			AgentMcpAdapter sa( std::move( ss ), AgentAutonomy::Commit, McpSessionClass::Headless );
			const JsonValue r = TextResult( Call( sa, "render_job_start", Obj() ) );
			Check( !r.get( "ok" ).asBool( true ) && r.get( "message" ).asString().find( "rj_sim" ) != std::string::npos &&
			       r.get( "message" ).asString().find( "bake" ) != std::string::npos,
			       "an incomplete simulation refuses the job", JsonSerialize( r ) );
		}
	}
}

//------------------------------------------------------------------
// 7. The compute budget (S11 review P2-1).
//------------------------------------------------------------------
static RenderJobRewrite BudgetRewrite( unsigned w, unsigned h, unsigned spp )
{
	const std::string job = ( g_scratch / "budgetjob" ).string();
	RenderJobRewrite rw;
	rw.jobDirectory = job;
	rw.outputBase = job + "/out/render";
	rw.checkpointBase = job + "/ckpt/render";
	rw.format = "png";
	rw.width = w;
	rw.height = h;
	rw.samples = spp;
	return rw;
}

static std::string SceneWith( const std::string& rasterizer )
{
	return "RISE ASCII SCENE 7\n" + rasterizer +
		"film\n{\n\twidth 320\n\theight 200\n}\npinhole_camera\n{\n\tlocation 0 0 5\n\tlookat 0 0 0\n}\n";
}

static void TestBudget()
{
	std::printf( "[7] the compute budget: samples, cost knobs, unknown spp, pixel-sample total\n" );
	std::string out, error;
	RenderJobRewriteReport r;
	// An authored huge `samples`, with `samples` omitted: refused.
	const std::string huge = SceneWith( "pathtracing_pel_rasterizer\n{\n\tsamples 4000000000\n}\n" );
	Check( !RewriteRenderJobSnapshot( huge, BudgetRewrite( 0, 0, 0 ), out, r, error ) && error.find( "pass `samples`" ) != std::string::npos,
	       "an authored samples 4000000000 with samples omitted is refused", error );
	Check( RewriteRenderJobSnapshot( huge, BudgetRewrite( 0, 0, 64 ), out, r, error ) && out.find( "4000000000" ) == std::string::npos &&
	       r.samples == 64 && r.pixelSamples == 320ull * 200 * 64, "passing samples overrides it", error );
	// The descriptor default counts when samples are absent (pathtracing: 32).
	Check( RewriteRenderJobSnapshot( SceneWith( "pathtracing_pel_rasterizer\n{\n}\n" ), BudgetRewrite( 0, 0, 0 ), out, r, error ) &&
	       r.samples == 32, "absent samples count at the descriptor default", std::to_string( r.samples ) );
	// adaptive_max_samples clamped, and it enters the budget.
	{
		const std::string adaptive = SceneWith( "pathtracing_pel_rasterizer\n{\n\tsamples 16\n\tadaptive_max_samples 99999999\n}\n" );
		const bool ok = RewriteRenderJobSnapshot( adaptive, BudgetRewrite( 0, 0, 0 ), out, r, error );
		Check( ok && out.find( "adaptive_max_samples " + std::to_string( kRenderJobMaxSamples ) ) != std::string::npos &&
		       out.find( "99999999" ) == std::string::npos, "adaptive_max_samples is clamped to the job maximum", error );
		Check( r.effectiveSamples == kRenderJobMaxSamples && !r.clamped.empty(), "the adaptive ceiling is what the budget counts",
		       std::to_string( r.effectiveSamples ) );
	}
	// Training, spectral, SMS and photon knobs are clamped.
	{
		const std::string knobs = "RISE ASCII SCENE 7\n"
			"caustic_pel_photonmap\n{\n\tnum 999999999\n}\n"
			"bdpt_spectral_rasterizer\n{\n\tsamples 4\n\tpathguiding TRUE\n\tpathguiding_iterations 1000\n\tpathguiding_spp 1000\n"
			"\tspectral_samples 1000\n\tnum_wavelengths 100000\n\tprogressive_samples_per_pass 999999\n}\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tsms_photon_count 999999999\n}\n"
			"film\n{\n\twidth 64\n\theight 64\n}\n";
		const bool ok = RewriteRenderJobSnapshot( knobs, BudgetRewrite( 0, 0, 0 ), out, r, error );
		Check( ok, "a scene with every knob over its ceiling still rewrites (clamped)", error );
		for( const char* c : { "num 10000000", "pathguiding_iterations 16", "pathguiding_spp 64", "spectral_samples 64",
		                       "num_wavelengths 256", "sms_photon_count 10000000", "progressive_samples_per_pass 16384" } )
			Check( out.find( c ) != std::string::npos, std::string( "clamped: " ) + c );
		Check( r.effectiveSamples == ( 4ull + 16 * 64 ) * 64, "training passes and spectral samples enter the budget",
		       std::to_string( r.effectiveSamples ) );
	}
	// MLT is bounded through mutations_per_pixel.
	Check( RewriteRenderJobSnapshot( SceneWith( "mlt_rasterizer\n{\n\tmutations_per_pixel 999999\n\tchains 99999999\n}\n" ),
	                                 BudgetRewrite( 0, 0, 8 ), out, r, error ) &&
	       out.find( "mutations_per_pixel 8" ) != std::string::npos && out.find( "chains 65536" ) != std::string::npos,
	       "MLT: samples set mutations_per_pixel, chains clamped", error );
	// A rasterizer whose spp cannot be read is refused.
	Check( !RewriteRenderJobSnapshot( SceneWith( "pathtracing_pel_rasterizer\n{\n\tsamples lots\n}\n" ), BudgetRewrite( 0, 0, 0 ), out, r, error ) &&
	       error.find( "cannot be bounded" ) != std::string::npos, "a rasterizer whose samples cannot be read is refused", error );
	Check( !RewriteRenderJobSnapshot( SceneWith( "light_rr_threshold\n{\n\tthreshold 0.1\n}\n" ), BudgetRewrite( 0, 0, 4 ), out, r, error ),
	       "a scene with no rendering rasterizer is refused", error );
	// Every rasterizer the registry knows is bounded (a new one with no entry
	// in the job's table would be refused: this pins the table to the registry).
	{
		unsigned int rasterizers = 0;
		for( const RISE::ChunkParserEntry& e : RISE::CreateAllChunkParsers() ) {
			if( !e.parser || e.parser->Describe().category != ChunkCategory::Rasterizer || e.keyword == "light_rr_threshold" ) continue;
			++rasterizers;
			const bool ok = RewriteRenderJobSnapshot( SceneWith( e.keyword + "\n{\n}\n" ), BudgetRewrite( 0, 0, 4 ), out, r, error );
			Check( ok && r.samplesApplied, "rasterizer `" + e.keyword + "` is bounded by the job", error );
		}
		Check( rasterizers >= 13, "the registry sweep saw every rasterizer", std::to_string( rasterizers ) );
	}
	// The pixel-sample total.
	{
		const std::string pt = SceneWith( "pathtracing_pel_rasterizer\n{\n\tsamples 4\n}\n" );
		Check( !RewriteRenderJobSnapshot( pt, BudgetRewrite( 8192, 8192, 64 ), out, r, error ) &&
		       error.find( "budget" ) != std::string::npos, "8192x8192 at 64 spp is over the default budget", error );
		RenderJobRewrite big = BudgetRewrite( 8192, 8192, 64 );
		big.budget = kRenderJobMaxPixelSamples;
		Check( RewriteRenderJobSnapshot( pt, big, out, r, error ), "and allowed with a larger budget", error );
		big.budget = kRenderJobMaxPixelSamples + 1;
		Check( !RewriteRenderJobSnapshot( pt, big, out, r, error ), "a budget over the maximum is refused" );
		Check( RewriteRenderJobSnapshot( pt, BudgetRewrite( 1920, 1080, 256 ), out, r, error ) && r.pixelSamples == 1920ull * 1080 * 256,
		       "1920x1080 at 256 spp fits the default budget", error );
	}
	// The hyperspectral band count.
	{
		const std::string hs = SceneWith( "hyperspectral_radiometric_rasterizer\n{\n\toutput_prefix /x/hs\n\tlambda_begin 400\n\tlambda_end 700\n\tlambda_step 0.1\n}\n" );
		Check( !RewriteRenderJobSnapshot( hs, BudgetRewrite( 64, 64, 4 ), out, r, error ) && error.find( "1024" ) != std::string::npos,
		       "a 3001-band hyperspectral sweep is refused", error );
		const std::string ok = SceneWith( "hyperspectral_radiometric_rasterizer\n{\n\toutput_prefix /x/hs\n}\n" );
		Check( RewriteRenderJobSnapshot( ok, BudgetRewrite( 64, 64, 4 ), out, r, error ) && r.bands == 31 &&
		       r.effectiveSamples == 4 * 31 && r.estimatedBytes == 64ull * 64 * 31 * 4,
		       "the default 400-700/10 sweep is 31 bands, counted in the budget and the disk estimate", error );
	}
	// Through the manager: the authored-huge scene is refused at start.
	{
		RenderJobManager m( Settings() );
		const fs::path proj = MakeProject( "hugespp", Replace( g_shapes, "samples\t\t\t\t4", "samples\t\t\t\t4000000000" ) );
		RenderJobRequest req = MakeRequest( proj, 64, 64, 0 );
		req.budget = 0;
		std::string id;
		Check( Slurp( proj / "shapes.RISEscene" ).find( "4000000000" ) != std::string::npos, "fixture: the scene authors 4e9 samples" );
		Check( !m.Start( req, id, error ) && error.find( "samples" ) != std::string::npos, "Start refuses it with samples omitted", error );
		req.samples = 4;
		RenderJobInfo j;
		Check( m.Start( req, id, error ) && m.Wait( id, 60000, j ) && j.state == RenderJobState::Finished && j.samples == 4,
		       "and runs it with samples passed", error + j.error );
	}
}

//------------------------------------------------------------------
// 11. Doc 94 Q6: animation and region jobs (the window's Render
//     Animation and Render Region).
//------------------------------------------------------------------
//! shapes with a 3-frame animation that moves box0000 across the frame.
static std::string AnimatedShapes( unsigned frames = 3 )
{
	return g_shapes + "\nanimation_options\n{\n\ttime_start 0\n\ttime_end 1\n\tnum_frames " + std::to_string( frames ) + "\n}\n"
		"timeline\n{\n\telement_type object\n\telement box0000\n\tparam position\n\ttime 0\n\tvalue -4 4 0\n\ttime 1\n\tvalue 4 -4 0\n}\n";
}

static bool Has( const std::vector<std::string>& v, const std::string& s ) { return std::find( v.begin(), v.end(), s ) != v.end(); }

static void TestAnimationAndRegion()
{
	std::printf( "[11] doc 94 Q6: animation and region jobs\n" );
	std::string out, error;
	RenderJobRewriteReport r;
	// The rewrite: one file per frame, the budget over every frame, a region's own pixels.
	{
		const std::string pt = SceneWith( "pathtracing_pel_rasterizer\n{\n\tsamples 4\n}\n" );
		RenderJobRewrite rw = BudgetRewrite( 64, 64, 4 );
		rw.multiple = true;
		rw.frames = 3;
		Check( RewriteRenderJobSnapshot( pt, rw, out, r, error ) && out.find( "multiple TRUE" ) != std::string::npos &&
		       out.find( "multiple FALSE" ) == std::string::npos, "an animation job's output writes one file per frame", error );
		Check( r.framePixelSamples == 64ull * 64 * 4 && r.pixelSamples == 3ull * 64 * 64 * 4,
		       "the budget counts every frame", std::to_string( r.pixelSamples ) );
		rw.budget = 2ull * 64 * 64 * 4;
		Check( !RewriteRenderJobSnapshot( pt, rw, out, r, error ) && error.find( "for 3 frames" ) != std::string::npos &&
		       error.find( "fewer frames" ) != std::string::npos, "three frames over a two-frame budget are refused", error );
		RenderJobRewrite rg = BudgetRewrite( 64, 64, 4 );
		rg.regionX = 8; rg.regionY = 4; rg.regionW = 16; rg.regionH = 8;
		Check( RewriteRenderJobSnapshot( pt, rg, out, r, error ) && r.pixelSamples == 16ull * 8 * 4 &&
		       out.find( "multiple FALSE" ) != std::string::npos, "a region counts its own pixels", std::to_string( r.pixelSamples ) );
		rg.budget = 16ull * 8 * 4;   // the whole film would be over it
		Check( RewriteRenderJobSnapshot( pt, rg, out, r, error ), "a region fits a budget the whole film would not", error );
		for( const auto& bad : std::vector<std::vector<unsigned>>{ { 60, 0, 8, 8 }, { 0, 60, 8, 8 }, { 64, 0, 1, 1 }, { 0, 0, 0, 8 } } ) {
			RenderJobRewrite b = BudgetRewrite( 64, 64, 4 );
			b.regionX = bad[0]; b.regionY = bad[1]; b.regionW = bad[2]; b.regionH = bad[3];
			Check( !RewriteRenderJobSnapshot( pt, b, out, r, error ) && error.find( "not inside the 64x64 film" ) != std::string::npos,
			       "a region not inside the film is refused (" + std::to_string( bad[0] ) + "," + std::to_string( bad[1] ) + "," +
			       std::to_string( bad[2] ) + "," + std::to_string( bad[3] ) + ")", error );
		}
		rg = BudgetRewrite( 64, 64, 4 );
		rg.regionW = rg.regionH = 8;
		Check( !RewriteRenderJobSnapshot( SceneWith( "mlt_rasterizer\n{\n\tmutations_per_pixel 4\n}\n" ), rg, out, r, error ) &&
		       error.find( "does not honour a render region" ) != std::string::npos, "MONEY: a region for MLT (no region support) is refused", error );
		// The last rasterizer chunk is the one that renders.
		Check( RewriteRenderJobSnapshot( SceneWith( "mlt_rasterizer\n{\n\tmutations_per_pixel 4\n}\npathtracing_pel_rasterizer\n{\n\tsamples 4\n}\n" ),
		                                 rg, out, r, error ) && r.activeRasterizer == "pathtracing_pel_rasterizer",
		       "a region is judged by the active (last) rasterizer", error );
	}

	RenderJobManager m( Settings() );
	const fs::path proj = MakeProject( "anim", AnimatedShapes() );
	RenderJobRequest req = MakeRequest( proj, 32, 32, 1 );
	req.animation = true;
	req.frameStart = 0;
	req.frameEnd = 2;
	req.frameStep = 2;
	std::string id;
	RenderJobInfo j;
	Check( m.Start( req, id, error ), "an animation job starts", error );
	Check( m.Job( id, j ) && j.animation && j.framesTotal == 2 && j.plannedOutput == "rendered/shapes-" + id + "/frame####.png",
	       "it reports its frames and the frame-numbered output", j.plannedOutput );
	Check( m.Wait( id, 60000, j ) && j.state == RenderJobState::Finished, "the animation job finishes",
	       RenderJobStateName( j.state ) + std::string( " " ) + j.error + " " + j.log );
	const std::string f0 = "rendered/shapes-" + id + "/frame0000.png", f1 = "rendered/shapes-" + id + "/frame0001.png",
		f2 = "rendered/shapes-" + id + "/frame0002.png";
	Check( Has( j.outputs, f0 ) && Has( j.outputs, f2 ) && !Has( j.outputs, f1 ), "MONEY: frames 0 and 2 (step 2) are delivered, frame 1 is not",
	       [&] { std::string s; for( const auto& o : j.outputs ) s += o + " "; return s; }() );
	Check( j.framesDone == 2 && j.framesTotal == 2 && j.progress == 1, "progress reports 2 of 2 frames",
	       std::to_string( j.framesDone ) + "/" + std::to_string( j.framesTotal ) );
	Check( fs::is_regular_file( proj / f0 ) && fs::is_regular_file( proj / f2 ) && Slurp( proj / f0 ) != Slurp( proj / f2 ),
	       "MONEY: each frame renders its own scene time (the box moved between frame 0 and 2)" );
	// An open range: the job counts the animation's frames itself.
	req.frameStart = 1;
	req.frameEnd = -1;
	req.frameStep = 1;
	req.output = "walk.png";
	Check( m.Start( req, id, error ) && m.Wait( id, 60000, j ) && j.state == RenderJobState::Finished,
	       "frames from 1 to the end, named by output, finish", error + j.error );
	Check( Has( j.outputs, "rendered/walk0001.png" ) && Has( j.outputs, "rendered/walk0002.png" ) && !Has( j.outputs, "rendered/walk0000.png" ) &&
	       j.framesTotal == 2 && j.framesDone == 2, "the open range renders frames 1 and 2 as <output>NNNN", std::to_string( j.framesTotal ) );
	// The same output again: every frame file exists, so the start refuses.
	req.frameEnd = 2;
	Check( !m.Start( req, id, error ) && error.find( "walk0001.png" ) != std::string::npos, "an existing frame file refuses the start", error );
	// An open range whose files exist is caught at delivery, which copies none of them.
	req.output = "walk2.png";
	req.frameEnd = -1;
	Spit( proj / "rendered" / "walk20002.png", "planted" );
	Check( m.Start( req, id, error ) && m.Wait( id, 60000, j ) && j.state == RenderJobState::Failed &&
	       j.error.find( "walk20002.png" ) != std::string::npos && !fs::exists( proj / "rendered" / "walk20001.png" ) &&
	       Slurp( proj / "rendered" / "walk20002.png" ) == "planted",
	       "a planted frame file refuses the whole delivery: nothing is copied, nothing overwritten", j.error );
	// The worker checks the range against the scene's animation.
	req.output.clear();
	req.frameStart = 0;
	req.frameEnd = 5;
	Check( m.Start( req, id, error ) && m.Wait( id, 60000, j ) && j.state == RenderJobState::Failed &&
	       j.error.find( "has 3 frames" ) != std::string::npos, "a range past the animation fails and says how many frames it has", j.error );
	// ... and an open range against the budget, once it knows the count.
	req.frameEnd = -1;
	req.budget = 32ull * 32 * 1 * 2;   // two of the three frames
	Check( m.Start( req, id, error ), "an open range under a two-frame budget starts (the count is not known here)", error );
	Check( m.Wait( id, 60000, j ) && j.state == RenderJobState::Failed && j.error.find( "exceed the job's budget" ) != std::string::npos &&
	       j.outputs.empty(), "MONEY: the worker refuses the third frame's budget before rendering any", j.error );
	req.budget = kRenderJobMaxPixelSamples;
	// Review P2: an open range is held to the frame maximum by the worker, which alone can count it.
	{
		const fs::path longAnim = MakeProject( "longanim", AnimatedShapes( kRenderJobMaxFrames + 5 ) );
		RenderJobRequest lr = MakeRequest( longAnim, 16, 16, 1 );
		lr.animation = true;
		Check( m.Start( lr, id, error ) && m.Wait( id, 60000, j ) && j.state == RenderJobState::Failed &&
		       j.error.find( "at most " + std::to_string( kRenderJobMaxFrames ) ) != std::string::npos && j.outputs.empty(),
		       "an open range of more frames than the job maximum fails before rendering any", j.error );
	}
	// Refusals at the start.
	{
		RenderJobRequest bad = req;
		bad.region = true; bad.regionW = bad.regionH = 8;
		Check( !m.Start( bad, id, error ) && error.find( "not both" ) != std::string::npos, "frames and region together are refused", error );
		bad = req; bad.frameStep = 0;
		Check( !m.Start( bad, id, error ) && error.find( "step >= 1" ) != std::string::npos, "step 0 is refused", error );
		bad = req; bad.frameStart = 3; bad.frameEnd = 1;
		Check( !m.Start( bad, id, error ), "end before start is refused", error );
		bad = req; bad.frameStart = 0; bad.frameEnd = static_cast<int>( kRenderJobMaxFrames );
		Check( !m.Start( bad, id, error ) && error.find( "at most" ) != std::string::npos, "more than the frame maximum is refused", error );
	}
	// A region of one frame.
	{
		RenderJobRequest full = MakeRequest( proj, 32, 32, 2 ), part = full;
		part.region = true;
		part.regionX = 8; part.regionY = 8; part.regionW = 16; part.regionH = 16;
		RenderJobInfo jf, jp;
		std::string idf, idp;
		Check( m.Start( full, idf, error ) && m.Wait( idf, 60000, jf ) && jf.state == RenderJobState::Finished, "the full frame renders", error + jf.error );
		Check( m.Start( part, idp, error ) && m.Wait( idp, 60000, jp ) && jp.state == RenderJobState::Finished && !jp.outputs.empty(),
		       "a region job finishes", error + jp.error );
		Check( jp.region && jp.regionW == 16 && jp.pixelSamples == 16ull * 16 * 2, "it reports its region and counts its pixels",
		       std::to_string( jp.pixelSamples ) );
		const double lf = jf.meanLinear[0] + jf.meanLinear[1] + jf.meanLinear[2], lp = jp.meanLinear[0] + jp.meanLinear[1] + jp.meanLinear[2];
		Check( jf.haveMean && jp.haveMean && lp > 0 && lp < 0.75 * lf,
		       "MONEY: only the region is rendered (the rest of the frame is empty)", std::to_string( lp ) + " vs " + std::to_string( lf ) );
		// Doc 94 Q4 x Q6: a region renders at the job's scene time (the box crosses the frame between 0 and 1 s).
		{
			RenderJobRequest at0 = part, at1 = part;
			at0.regionX = at0.regionY = 0; at0.regionW = at0.regionH = 16;   // the top-left quarter: the box at t=0
			at1 = at0;
			at0.hasSceneTime = at1.hasSceneTime = true;
			at0.sceneTime = 0;
			at1.sceneTime = 1;
			RenderJobInfo j0, j1;
			std::string id0, id1;
			Check( m.Start( at0, id0, error ) && m.Wait( id0, 60000, j0 ) && j0.state == RenderJobState::Finished &&
			       m.Start( at1, id1, error ) && m.Wait( id1, 60000, j1 ) && j1.state == RenderJobState::Finished &&
			       j0.hasSceneTime && j1.hasSceneTime && j1.sceneTime == 1, "region jobs at scene times 0 and 1 finish", error + j0.error + j1.error );
			Check( j0.meanLinear[0] != j1.meanLinear[0] || j0.meanLinear[1] != j1.meanLinear[1],
			       "MONEY: a region renders at its job's scene time (the box left the region by t=1)",
			       std::to_string( j0.meanLinear[1] ) + " vs " + std::to_string( j1.meanLinear[1] ) );
			RenderJobRequest anim = MakeRequest( proj, 32, 32, 1 );
			anim.animation = true; anim.frameEnd = 0;
			anim.hasSceneTime = true; anim.sceneTime = 1;
			RenderJobInfo ja;
			std::string ida;
			Check( m.Start( anim, ida, error ) && m.Job( ida, ja ) && !ja.hasSceneTime, "an animation job takes no scene time (its frames have their own)", error );
			m.Wait( ida, 60000, ja );
		}
		part.regionX = 30;
		Check( !m.Start( part, idp, error ) && error.find( "not inside" ) != std::string::npos, "a region off the film is refused at the start", error );
		const fs::path mlt = MakeProject( "mltregion", Replace( g_shapes, "pathtracing_pel_rasterizer", "mlt_rasterizer" ) );
		RenderJobRequest mr = MakeRequest( mlt, 32, 32, 1 );
		mr.region = true; mr.regionW = mr.regionH = 8;
		Check( !m.Start( mr, idp, error ) && error.find( "does not honour a render region" ) != std::string::npos,
		       "a region of an MLT scene is refused at the start", error );
	}
}

static void TestAnimationThroughAdapter()
{
	std::printf( "[12] doc 94 Q6: frames and region through AgentMcpAdapter\n" );
	// The schema: both classes that list render jobs take frames and region, with integer members.
	for( McpSessionClass cls : { McpSessionClass::Headless, McpSessionClass::GuiFull } ) {
		AgentMcpAdapter l( nullptr, AgentAutonomy::Commit, cls );
		JsonValue r = JsonValue::MakeObject();
		r.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
		r.set( "id", JsonValue::MakeNumber( ++g_id ) );
		r.set( "method", JsonValue::MakeString( "tools/list" ) );
		JsonValue env;
		std::string err;
		JsonParse( l.HandleLine( JsonSerialize( r ) ), env, err );
		const JsonValue& tools = env.get( "result" ).get( "tools" );
		JsonValue props;
		for( std::size_t i = 0; i < tools.size(); ++i )
			if( tools.at( i ).get( "name" ).asString() == "render_job_start" ) props = tools.at( i ).get( "inputSchema" ).get( "properties" );
		const std::string c = cls == McpSessionClass::Headless ? "Headless" : "GuiFull";
		Check( props.get( "frames" ).get( "properties" ).get( "end" ).get( "type" ).asString() == "integer" &&
		       props.get( "region" ).get( "properties" ).get( "h" ).get( "type" ).asString() == "integer",
		       c + " lists render_job_start.frames{start,end,step} and .region{x,y,w,h}" );
	}
	const fs::path proj = MakeProject( "mcpanim", AnimatedShapes() );
	std::unique_ptr<AgentSession> s = AgentSession::LoadFromFile( ( proj / "shapes.RISEscene" ).string() );
	Check( s != nullptr, "loaded the animated scene" );
	if( !s ) return;
	AgentMcpAdapter a( std::move( s ), AgentAutonomy::Commit, McpSessionClass::Headless );
	const auto args = []( const JsonValue& extra ) {
		JsonValue o = Obj();
		o.set( "width", JsonValue::MakeNumber( 32 ) );
		o.set( "height", JsonValue::MakeNumber( 32 ) );
		o.set( "samples", JsonValue::MakeNumber( 1 ) );
		for( const auto& m : extra.members() ) o.set( m.first, m.second );
		return o;
	};
	const auto parse = []( const std::string& t ) { JsonValue v; std::string e; JsonParse( t, v, e ); return v; };
	// Strict members: unknown, missing and non-integer ones are -32602.
	for( const char* bad : { "{\"frames\":{\"start\":0,\"last\":1}}", "{\"region\":{\"x\":0,\"y\":0,\"w\":8}}",
	                         "{\"region\":{\"x\":0,\"y\":0,\"w\":8.5,\"h\":8}}", "{\"frames\":[0,1]}", "{\"frames\":{\"start\":-1}}" } ) {
		// The schema's strict walk answers in the envelope; the verb's own checks in an isError result.
		const JsonValue env = Call( a, "render_job_start", args( parse( bad ) ) );
		const double code = env.has( "error" ) ? env.get( "error" ).get( "code" ).asNumber() :
			env.get( "result" ).get( "isError" ).asBool( false ) ? TextResult( env ).get( "code" ).asNumber() : 0;
		Check( code == -32602, std::string( "render_job_start" ) + bad + " is -32602", JsonSerialize( env ) );
	}
	const JsonValue st = TextResult( Call( a, "render_job_start", args( parse( "{\"frames\":{\"start\":0,\"end\":1}}" ) ) ) );
	Check( st.get( "ok" ).asBool( false ) && st.get( "job" ).get( "frames" ).get( "total" ).asNumber() == 2 &&
	       st.get( "job" ).get( "frames" ).get( "step" ).asNumber() == 1, "render_job_start{frames} reports the frames it will render",
	       JsonSerialize( st ) );
	JsonValue res;
	for( int i = 0; i < 8 && !res.get( "completed" ).asBool( false ); ++i ) {
		JsonValue w = Obj();
		w.set( "jobId", st.get( "jobId" ) );
		w.set( "timeoutMs", JsonValue::MakeNumber( 25000 ) );
		res = TextResult( Call( a, "render_job_wait", w ) );
	}
	const JsonValue& job = res.get( "job" );
	Check( job.get( "state" ).asString() == "finished" && job.get( "frames" ).get( "done" ).asNumber() == 2 &&
	       job.get( "outputs" ).size() >= 2, "MONEY: the harness's animation job renders 2 of 2 frames and delivers them", JsonSerialize( res ) );
	const JsonValue rs = TextResult( Call( a, "render_job_start", args( parse( "{\"region\":{\"x\":4,\"y\":4,\"w\":8,\"h\":8}}" ) ) ) );
	Check( rs.get( "ok" ).asBool( false ) && rs.get( "job" ).get( "region" ).get( "w" ).asNumber() == 8 &&
	       rs.get( "job" ).get( "pixelSamples" ).asNumber() == 64, "render_job_start{region} is accepted and counts the region's pixels",
	       JsonSerialize( rs ) );
	const JsonValue both = TextResult( Call( a, "render_job_start",
		args( parse( "{\"frames\":{},\"region\":{\"x\":0,\"y\":0,\"w\":8,\"h\":8}}" ) ) ) );
	Check( !both.get( "ok" ).asBool( true ) && both.get( "message" ).asString().find( "not both" ) != std::string::npos,
	       "frames with region is refused (ok:false)", JsonSerialize( both ) );
	JsonValue w = Obj();
	w.set( "jobId", rs.get( "jobId" ) );
	w.set( "timeoutMs", JsonValue::MakeNumber( 25000 ) );
	res = TextResult( Call( a, "render_job_wait", w ) );
}

//------------------------------------------------------------------
// 8. Wall-clock limit, disk cap, process groups (P2-1, P3-1).
//------------------------------------------------------------------
static void TestLimitsAndProcessGroup()
{
	std::printf( "[8] wall-clock limit (timed_out), disk cap, process-group kill\n" );
	const fs::path proj = MakeProject( "limits" );
	{
		RenderJobManager m( Settings() );
		RenderJobRequest req = MakeRequest( proj, 512, 512, 16384 );
		req.timeLimitSeconds = 1;
		std::string id, error;
		Check( m.Start( req, id, error ), "a long job with a 1 s limit starts", error );
		RenderJobInfo j;
		Check( m.Wait( id, 15000, j ) && j.state == RenderJobState::TimedOut && std::string( RenderJobStateName( j.state ) ) == "timed_out",
		       "the limit expires: the job ends timed_out", RenderJobStateName( j.state ) );
		Check( j.error.find( "wall-clock" ) != std::string::npos && j.timeLimitSeconds == 1, "and says why", j.error );
		Check( WaitGone( j.pid, 3000 ) && !fs::exists( g_jobs / id ), "its worker and directory are gone" );
		req.timeLimitSeconds = kRenderJobMaxSeconds + 1;
		Check( !m.Start( req, id, error ), "a limit over the maximum is refused" );
	}
	{
		RenderJobManagerSettings s = Settings();
		s.maxJobBytes = 2000;
		RenderJobManager m( s );
		std::string id, error;
		Check( !m.Start( MakeRequest( proj ), id, error ) && error.find( "disk cap" ) != std::string::npos,
		       "an estimate over the disk cap refuses the start", error );
	}
	{
		RenderJobManagerSettings s = Settings( 2500 );
		s.maxJobBytes = 256 * 1024;
		RenderJobManager m( s );
		std::string id, error;
		Check( m.Start( MakeRequest( proj ), id, error ), "a small job starts under a 256 KiB cap", error );
		Spit( g_jobs / id / "out" / "filler.bin", std::string( 300 * 1024, 'x' ) );
		RenderJobInfo j;
		Check( m.Wait( id, 15000, j ) && j.state == RenderJobState::Failed && j.error.find( "disk cap" ) != std::string::npos,
		       "a job directory that grows past the cap fails the job", j.error );
		Check( WaitGone( j.pid, 3000 ), "and stops its worker" );
	}
	// Cancel and app quit take the worker's helper children too.
	{
		RenderJobManagerSettings s = Settings();
		s.workerCommand = { g_self.string(), "--render-job-worker-child" };
		const fs::path childFile = g_scratch / "child_cancel.pid";
		::setenv( "RJ_CHILD_PID_FILE", childFile.c_str(), 1 );
		std::uint64_t child = 0, worker = 0;
		{
			RenderJobManager m( s );
			std::string id, error;
			Check( m.Start( MakeRequest( proj, 512, 512, 16384 ), id, error ), "a worker with a helper child starts", error );
			RenderJobInfo j;
			Check( WaitRunning( m, id, j ), "running" );
			child = ReadChildPid( childFile );
			Check( child != 0 && !ProcessGone( child ), "its helper child runs" );
			Check( m.Cancel( id, error ) && m.Wait( id, 10000, j ) && j.state == RenderJobState::Cancelled, "cancel", error );
			Check( WaitGone( j.pid, 3000 ) && WaitGone( child, 3000 ) && PsShowsNothing( child ),
			       "cancel signals the process group: the helper child is gone too", std::to_string( child ) );
			fs::remove( childFile );
			Check( m.Start( MakeRequest( proj, 512, 512, 16384 ), id, error ) && WaitRunning( m, id, j ), "another one starts", error );
			worker = j.pid;
			child = ReadChildPid( childFile );
			Check( child != 0 && !ProcessGone( child ), "with its helper child" );
		}
		Check( WaitGone( worker, 3000 ) && WaitGone( child, 3000 ) && PsShowsNothing( child ),
		       "app quit (destruction) kills the helper child too", std::to_string( child ) );
		::unsetenv( "RJ_CHILD_PID_FILE" );
	}
}

//------------------------------------------------------------------
// 9. Jobs are scoped to the session that started them (P2-2).
//------------------------------------------------------------------
static void TestScoping()
{
	std::printf( "[9] each session sees, waits on and cancels only its own jobs\n" );
	const fs::path pa = MakeProject( "scopeA" ), pb = MakeProject( "scopeB" );
	std::unique_ptr<AgentSession> sa = AgentSession::LoadFromFile( ( pa / "shapes.RISEscene" ).string() );
	std::unique_ptr<AgentSession> sb = AgentSession::LoadFromFile( ( pb / "shapes.RISEscene" ).string() );
	if( !sa || !sb ) { Check( false, "loaded two sessions" ); return; }
	AgentMcpAdapter a( std::move( sa ), AgentAutonomy::Commit, McpSessionClass::Headless );
	AgentMcpAdapter b( std::move( sb ), AgentAutonomy::Commit, McpSessionClass::Headless );
	auto startLong = [&]( AgentMcpAdapter& ad ) {
		JsonValue args = Obj();
		args.set( "width", JsonValue::MakeNumber( 512 ) );
		args.set( "height", JsonValue::MakeNumber( 512 ) );
		args.set( "samples", JsonValue::MakeNumber( 16384 ) );
		args.set( "pixelSampleBudget", JsonValue::MakeNumber( static_cast<double>( kRenderJobMaxPixelSamples ) ) );
		return TextResult( Call( ad, "render_job_start", args ) ).get( "jobId" ).asString();
	};
	const std::string ida = startLong( a ), idb = startLong( b );
	Check( !ida.empty() && !idb.empty(), "each session starts a job" );
	auto listIds = [&]( AgentMcpAdapter& ad, std::string* text ) {
		const JsonValue env = Call( ad, "render_job_status", Obj() );
		if( text ) *text = env.get( "result" ).get( "content" ).at( 0 ).get( "text" ).asString();
		std::set<std::string> ids;
		const JsonValue res = TextResult( env );
		const JsonValue& jobs = res.get( "jobs" );
		for( std::size_t i = 0; i < jobs.size(); ++i ) ids.insert( jobs.at( i ).get( "jobId" ).asString() );
		return ids;
	};
	std::string textB;
	const std::set<std::string> la = listIds( a, nullptr ), lb = listIds( b, &textB );
	Check( la.count( ida ) && !la.count( idb ), "A lists its job and not B's", "ida=" + ida + " idb=" + idb );
	Check( lb.count( idb ) && !lb.count( ida ), "B lists its job and not A's" );
	Check( textB.find( pa.string() ) == std::string::npos, "B's listing never names A's root" );
	JsonValue q = Obj();
	q.set( "jobId", JsonValue::MakeString( ida ) );
	Check( !TextResult( Call( b, "render_job_status", q ) ).get( "found" ).asBool( true ), "B cannot read A's job by id" );
	JsonValue w = q;
	w.set( "timeoutMs", JsonValue::MakeNumber( 20000 ) );
	const auto t0 = Clock::now();
	const JsonValue bw = TextResult( Call( b, "render_job_wait", w ) );
	Check( !bw.get( "found" ).asBool( true ) && !bw.has( "job" ) &&
	       std::chrono::duration<double>( Clock::now() - t0 ).count() < 1.0, "B's wait on A's job is not-found, at once" );
	const JsonValue bc = TextResult( Call( b, "render_job_cancel", q ) );
	Check( !bc.get( "cancelled" ).asBool( true ) && !bc.get( "found" ).asBool( true ), "B cannot cancel A's job" );
	RenderJobInfo j;
	Check( RenderJobManager::Instance().Job( ida, j ) && !RenderJobTerminal( j.state ), "A's job is untouched" );
	// The in-app session (InProcess, Owner, unarmed) sees both.
	{
		std::unique_ptr<AgentSession> si = AgentSession::LoadFromFile( ( pa / "shapes.RISEscene" ).string() );
		AgentMcpAdapter in( std::move( si ), AgentAutonomy::Commit, McpSessionClass::InProcess );
		const std::set<std::string> li = listIds( in, nullptr );
		Check( li.count( ida ) && li.count( idb ), "the in-app session sees every job" );
	}
	Check( TextResult( Call( a, "render_job_cancel", q ) ).get( "cancelled" ).asBool(), "A cancels its own job" );
	JsonValue qb = Obj();
	qb.set( "jobId", JsonValue::MakeString( idb ) );
	Check( TextResult( Call( b, "render_job_cancel", qb ) ).get( "cancelled" ).asBool(), "B cancels its own job" );
	RenderJobInfo ja, jb;
	RenderJobManager::Instance().Wait( ida, 10000, ja );
	RenderJobManager::Instance().Wait( idb, 10000, jb );
	Check( ja.state == RenderJobState::Cancelled && jb.state == RenderJobState::Cancelled && WaitGone( ja.pid, 3000 ) && WaitGone( jb.pid, 3000 ),
	       "both end cancelled, no worker left" );
}


int main( int argc, char** argv )
{
	if( argc == 3 && std::strcmp( argv[1], "--render-job-worker" ) == 0 ) return RunRenderJobWorker( argv[2] );
	if( argc == 3 && std::strcmp( argv[1], "--render-job-worker-child" ) == 0 ) {
		pid_t child = 0;
		char* const args[] = { const_cast<char*>( "/bin/sleep" ), const_cast<char*>( "300" ), nullptr };
		if( posix_spawn( &child, "/bin/sleep", nullptr, nullptr, args, environ ) == 0 ) {
			if( const char* f = std::getenv( "RJ_CHILD_PID_FILE" ) ) Spit( f, std::to_string( child ) + "\n" );
		}
		return RunRenderJobWorker( argv[2] );
	}
	if( argc == 4 && std::strcmp( argv[1], "--render-job-worker-delay" ) == 0 ) {
		std::this_thread::sleep_for( std::chrono::milliseconds( std::atoi( argv[2] ) ) );
		return RunRenderJobWorker( argv[3] );
	}
	AgentSession::SetBuildPlanGateDefaultEnabled( false );
	std::printf( "=== RenderJobManagerTest (doc 92 S11) ===\n" );
	// run_all_tests.sh unsets RISE_MEDIA_PATH and runs from the repository
	// root; default it to that root (the render-job workers inherit it).
	if( !std::getenv( "RISE_MEDIA_PATH" ) ) {
		std::error_code cwdError;
		const fs::path root = fs::current_path( cwdError );
		if( cwdError ) { std::printf( "cannot read the working directory\n" ); return 1; }
		::setenv( "RISE_MEDIA_PATH", ( root.string() + "/" ).c_str(), 1 );
	}
	g_self = Simulation::CurrentExecutablePath();
	if( g_self.empty() ) g_self = fs::absolute( argv[0] );
	g_shapes = Slurp( "scenes/Tests/Geometry/shapes.RISEscene" );
	if( g_shapes.empty() ) { std::printf( "cannot read scenes/Tests/Geometry/shapes.RISEscene\n" ); return 1; }
	// Canonical (macOS /var -> /private/var): the jail resolves roots, and
	// the job dir must be one scene token.
	{
		const std::string base = RISE::TestSupport::ScratchRunDir( "rise_render_jobs_", "suite" );
		std::error_code ec;
		fs::create_directories( base, ec );
		g_scratch = fs::canonical( base, ec );
	}
	g_jobs = g_scratch / "jobs";
	{
		std::error_code ec;
		fs::create_directories( g_jobs, ec );
		fs::permissions( g_jobs, fs::perms::owner_all, fs::perm_options::replace, ec );
	}
	RenderJobManager::Instance().SetSettings( Settings() );

	TestRewrite();
	TestLifecycle();
	TestDeliveryRefusals();
	TestRootPin();
	TestCancelAndOrphans();
	TestHooksCapAndSceneDir();
	TestThroughAdapter();
	TestBudget();
	TestLimitsAndProcessGroup();
	TestScoping();
	TestAnimationAndRegion();
	TestAnimationThroughAdapter();

	RenderJobManager::Instance().CancelAll();
	std::printf( "=== RenderJobManagerTest: %d passed, %d failed ===\n", passCount, failCount );
	std::error_code ec;
	if( failCount == 0 ) fs::remove_all( g_scratch, ec );
	return failCount == 0 ? 0 : 1;
}
