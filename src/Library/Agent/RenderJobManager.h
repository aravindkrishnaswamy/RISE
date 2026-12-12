//////////////////////////////////////////////////////////////////////
//
//  RenderJobManager.h - doc 92 S11: production render jobs (real
//    resolution and samples, out of process), modelled on the
//    simulation bake manager (Simulation/SimulationBakeManager.h).
//
//    A job renders a SNAPSHOT of the session's head in a separate `rise`
//    process (`rise --render-job <job.json>`, RunRenderJobWorker below),
//    so a long render neither blocks the MCP endpoint nor exceeds a
//    client's tool timeout: the harness polls render_job_status / waits
//    in bounded render_job_wait calls (the transport's wait cap).
//
//    OUTPUT CONTAINMENT (doc 92 §3.4, the S11 review P1)
//      * Every job gets a PRIVATE per-user directory
//        `<jobs dir>/<id>/` (0700; the jobs dir itself must be a real,
//        owner-only directory -- an existing looser one is refused, never
//        chmod-ed).  It holds the snapshot, job.json, the worker's
//        status.json and log, and the worker's output.
//      * The snapshot is REWRITTEN before the worker sees it
//        (RewriteRenderJobSnapshot): every `file_rasterizeroutput` is
//        replaced by exactly ONE whose `pattern` is an ABSOLUTE path in the
//        job directory, and every other scene-named write location (the
//        ParameterDescriptor::outputPath inventory of S7) is pointed into
//        the job directory too -- except a simulation `cache`, which jobs
//        only READ (they refuse to start while any simulation is
//        incomplete) and which must resolve exactly as the original
//        scene's (the worker pins the original simulation identity,
//        IJobPriv::PinSimulationSceneIdentity, and adds the original scene
//        directory to the media search path).  The rewritten text is
//        re-checked: an output value outside the job directory refuses the
//        job (fail closed, including any FUTURE flagged parameter).
//      * The worker never opens a path under the project root.  On success
//        the MANAGER copies each output into `<root>/rendered/` through
//        ProjectRootJail (O_EXCL | O_NOFOLLOW create, one openat per
//        component): a symlink or hard link planted at the target, or a
//        symlinked `rendered/`, is refused and the job reports it.  Nothing
//        is ever overwritten.  The job directory is deleted on every
//        terminal state.
//
//    LIFECYCLE
//      * Process-wide (Instance()), a monitor thread, one RUNNING job per
//        scene, at most `maxActive` (4) queued-or-running jobs.
//      * Each job carries its requester (the session label).  S9's Revoke
//        cancels harness-started jobs with CancelByRequester /
//        CancelByRequesterPrefix.  A closed MCP session does NOT cancel its
//        jobs (doc 92 §3.3: jobs survive harness restarts; the proxy
//        DELETEs its session on stdin EOF).
//      * App quit: the destructor kills every live worker and removes its
//        directory.  If this process dies without running it, the worker
//        notices (it watches its owner's pid AND start stamp, so a recycled
//        pid does not keep it alive) and exits; the next manager sweeps the
//        directories no live manager holds (each job dir has an owner lock).
//        There is no adoption: a job never outlives its manager.
//
//    Thread-safe.  POSIX only; on Windows (unmaintained) Start refuses.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_RENDERJOBMANAGER_
#define RISE_AGENT_RENDERJOBMANAGER_

#include "ProjectRootJail.h"   // JailRootPin (held by value)

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace RISE
{
	namespace Agent
	{
		//! Bounds of a production render job (doc 92 S11).
		static const unsigned int kRenderJobMinEdge     = 16;
		static const unsigned int kRenderJobMaxEdge     = 8192;
		static const unsigned int kRenderJobMaxSamples  = 16384;
		static const unsigned int kRenderJobMaxActive   = 4;
		//! The compute budget (S11 review P2-1): width x height x effective
		//! samples per pixel (samples, or adaptive_max_samples when larger,
		//! plus path-guiding training passes, times spectral_samples, times
		//! the hyperspectral band count).  1920x1080 at 256 spp is ~5.3e8.
		static const unsigned long long kRenderJobDefaultPixelSamples = 1ull << 30;   //!< 1,073,741,824
		static const unsigned long long kRenderJobMaxPixelSamples     = 1ull << 34;   //!< 17,179,869,184
		//! Wall-clock limit per job (from when its worker starts).
		static const unsigned int kRenderJobDefaultSeconds = 2 * 60 * 60;
		static const unsigned int kRenderJobMaxSeconds     = 24 * 60 * 60;
		//! Disk cap of one job directory (refused up front when the estimate
		//! exceeds it; the job fails when its directory grows past it).
		static const unsigned long long kRenderJobDefaultMaxBytes = 8ull << 30;
		//! The preview the result carries: long edge, and an encoded-size
		//! budget the worker steps down to (never the full image inline).
		//! Doc 94 Q6: frames an animation job may render (the window's
		//! Render Animation renders the active animation's frames).
		static const unsigned int kRenderJobMaxFrames = 10000;
		static const unsigned int kRenderJobPreviewEdge     = 512;
		static const unsigned int kRenderJobPreviewMaxBytes = 256 * 1024;

		enum class RenderJobState
		{
			Queued,
			Running,
			Cancelling,   //!< cancel requested; the worker is being stopped
			Delivering,   //!< the worker finished; its output is being copied into the root
			Finished,     //!< rendered and delivered under <root>/rendered/
			Failed,
			Cancelled,
			TimedOut      //!< its wall-clock limit expired; the worker was stopped (terminal)
		};
		//! "queued", "running", "cancelling", "delivering", "finished", "failed", "cancelled", "timed_out".
		const char* RenderJobStateName( RenderJobState state );
		bool RenderJobTerminal( RenderJobState state );

		//! What a session asks for.
		struct RenderJobRequest
		{
			std::string   sceneText;        //!< the snapshot: the head's canonical text
			std::string   sceneFile;        //!< the simulation identity file (IJobPriv::GetSimulationSceneIdentity)
			std::string   sceneDirectory;   //!< the original scene's directory (caches, media search path)
			std::string   projectRoot;      //!< where the result is delivered (<root>/rendered/...)
			JailRootPin   projectRootPin;   //!< the identity projectRoot must have (unset = whatever it names at Start)
			std::string   requester;        //!< the requesting session's label
			std::string   output;           //!< root-relative under rendered/ ("" = rendered/<scene>-<id>.<ext>)
			std::string   format;           //!< png (default), exr, hdr, tif
			unsigned int  width = 0, height = 0;   //!< both 0 = the scene's film
			unsigned int  samples = 0;             //!< 0 = authored
			unsigned long long budget = 0;         //!< pixel-sample budget; 0 = kRenderJobDefaultPixelSamples
			unsigned int  timeLimitSeconds = 0;    //!< 0 = kRenderJobDefaultSeconds
			std::uint64_t snapshotUuid = 0, snapshotRevision = 0;
			//! Doc 94 Q6: an animation job renders frames [frameStart, frameEnd]
			//! every frameStep of the scene's active animation (the window's Render
			//! Animation; frameEnd -1 = its last frame), one file per frame,
			//! `<stem>NNNN.<ext>`.  The budget covers every frame.
			bool          animation = false;
			int           frameStart = 0, frameEnd = -1, frameStep = 1;
			//! Doc 94 Q6: a region job renders film pixels [x, x+w) x [y, y+h) of
			//! the job's film (the window's Render Region; RasterizeRegion), the
			//! rest of the image left empty.  Only for a rasterizer that honours
			//! regions.  Not with `animation`.
			bool          region = false;
			unsigned int  regionX = 0, regionY = 0, regionW = 0, regionH = 0;
			//! Doc 94 Q4: the scene time to render (a window's playhead); false = the animation's start.
			bool          hasSceneTime = false;
			double        sceneTime = 0;
		};

		//! A job as reported.
		struct RenderJobInfo
		{
			std::string    id;
			RenderJobState state = RenderJobState::Queued;
			std::string    requester;
			std::string    sceneFile;
			std::string    projectRoot;
			std::string    format;
			unsigned int   width = 0, height = 0, samples = 0;   //!< effective (samples 0 = authored, unknown)
			bool           samplesApplied = false;
			std::uint64_t  snapshotUuid = 0, snapshotRevision = 0;
			bool           hasSceneTime = false;  //!< doc 94 Q4: rendered at sceneTime (else the animation's start)
			double         sceneTime = 0;
			double         progress = 0;          //!< 0..1
			double         etaSeconds = -1;       //!< -1 = unknown
			double         elapsedSeconds = 0;
			std::string    plannedOutput;         //!< root-relative primary output
			std::vector<std::string> outputs;     //!< root-relative delivered files
			std::vector<std::string> skipped;     //!< worker outputs not delivered (not an image type)
			std::string    previewPng;            //!< the downscaled preview (finished jobs)
			unsigned int   previewWidth = 0, previewHeight = 0;
			bool           haveMean = false;
			double         meanLinear[3] = { 0, 0, 0 };   //!< the rendered image's linear channel means (finished jobs)
			std::string    error;
			std::uint64_t  pid = 0;
			std::string    log;                   //!< the worker log's last line (failed jobs)
			unsigned long long pixelSamples = 0;  //!< the budgeted cost (width x height x effective spp)
			unsigned int   timeLimitSeconds = 0;  //!< the wall-clock limit
			std::vector<std::string> clamped;     //!< cost knobs the snapshot clamped
			//! Doc 94 Q6 (RenderJobRequest): the frame range asked for, and the
			//! worker's count (framesTotal 0 until it has read the animation).
			bool           animation = false;
			int            frameStart = 0, frameEnd = -1, frameStep = 1;
			unsigned int   framesDone = 0, framesTotal = 0;
			bool           region = false;
			unsigned int   regionX = 0, regionY = 0, regionW = 0, regionH = 0;
		};

		struct RenderJobManagerSettings
		{
			//! The worker's argv prefix; the job.json path is appended.
			//! Empty: LocateWorker() + "--render-job".
			std::vector<std::string> workerCommand;
			//! Where job directories live; empty: DefaultRenderJobsDirectory().
			std::filesystem::path    jobsDirectory;
			unsigned int pollMilliseconds = 100;   //!< monitor cadence (>= 20)
			unsigned int maxActive = kRenderJobMaxActive;
			unsigned int killGraceMilliseconds = 1500;   //!< SIGINT, then SIGKILL after this
			unsigned long long maxJobBytes = kRenderJobDefaultMaxBytes;   //!< disk cap per job directory
		};

		//! The snapshot rewrite (pure; RenderJobManager::Start runs it).
		struct RenderJobRewrite
		{
			std::string  outputBase;       //!< ABSOLUTE, no extension: the file output pattern
			std::string  checkpointBase;   //!< ABSOLUTE: hyperspectral checkpoint prefix
			std::string  jobDirectory;     //!< ABSOLUTE: every rewritten value must land inside it
			std::string  format;           //!< png, exr, hdr, tif
			unsigned int width = 0, height = 0, samples = 0;
			unsigned long long budget = 0;   //!< 0 = kRenderJobDefaultPixelSamples
			//! Doc 94 Q6: one file per frame (`multiple TRUE`), and the frame count
			//! the budget is multiplied by (0 = not known yet: per frame here, the
			//! worker checks the total).
			bool         multiple = false;
			unsigned long long frames = 0;
			//! Doc 94 Q6: a region inside the film (w 0 = the whole film); the
			//! budget counts its pixels only.
			unsigned int regionX = 0, regionY = 0, regionW = 0, regionH = 0;
		};
		struct RenderJobRewriteReport
		{
			unsigned int width = 0, height = 0;   //!< effective film dims
			bool         samplesApplied = false;
			unsigned int samples = 0;                  //!< the largest per-rasterizer samples per pixel
			unsigned long long effectiveSamples = 0;   //!< per pixel, counting adaptive / training / spectral / bands
			unsigned long long pixelSamples = 0;       //!< width x height x effectiveSamples
			unsigned long long bands = 0;              //!< hyperspectral wavelengths (0 = none)
			unsigned long long estimatedBytes = 0;     //!< output size estimate
			std::vector<std::string> clamped;          //!< "keyword.param->max" per clamped knob
			std::vector<std::string> rewritten;   //!< "keyword.param" per rewritten value
			std::string  activeRasterizer;             //!< the last rasterizer chunk that renders (the derive's last wins)
			unsigned long long framePixelSamples = 0;  //!< one frame's (or the region's) pixel-samples
		};
		//! Rewrite `text` for a job (see the file header).  False with `error`
		//! when it cannot be contained or bounded.
		bool RewriteRenderJobSnapshot( const std::string& text, const RenderJobRewrite& rw,
		                               std::string& out, RenderJobRewriteReport& report, std::string& error );

		//! `~/Library/Caches/RISE/render-jobs` (Linux `$XDG_CACHE_HOME/rise/render-jobs`).
		std::filesystem::path DefaultRenderJobsDirectory();

		//! The worker body: `rise --render-job <job.json>`.  Exit 0 = rendered.
		int RunRenderJobWorker( const std::string& jobJsonPath );

		class RenderJobManager
		{
		public:
			static RenderJobManager& Instance();

			RenderJobManager();
			explicit RenderJobManager( const RenderJobManagerSettings& settings );
			//! Kills every live worker and removes its directory (app quit
			//! leaves no orphan process and no stray directory).
			~RenderJobManager();
			RenderJobManager( const RenderJobManager& ) = delete;
			RenderJobManager& operator=( const RenderJobManager& ) = delete;

			RenderJobManagerSettings Settings() const;
			void SetSettings( const RenderJobManagerSettings& settings );

			//! `rise` beside the running executable (bin/rise, a bundle's
			//! Contents/MacOS/rise; ../rise from bin/tests), or $RISE_RENDER_WORKER.
			static bool LocateWorker( std::filesystem::path& found, std::vector<std::filesystem::path>* searched = nullptr );

			//! Validates, rewrites and queues a job.  False with `error` (a
			//! sentence the harness can act on); nothing is left behind.
			bool Start( const RenderJobRequest& request, std::string& id, std::string& error );

			bool Job( const std::string& id, RenderJobInfo& job ) const;
			//! "" = every job; newest last.
			std::vector<RenderJobInfo> Jobs( const std::string& requester = std::string() ) const;
			//! Blocks up to `timeoutMs` for a terminal state; true when reached.
			bool Wait( const std::string& id, unsigned int timeoutMs, RenderJobInfo& job ) const;

			//! A queued job is cancelled at once; a running one is interrupted
			//! (SIGINT, then SIGKILL after the grace) and ends `cancelled`.
			bool Cancel( const std::string& id, std::string& error );
			//! Doc 92 S9 hooks: cancel every queued or running job of one
			//! requester (a session label), or of every requester whose label
			//! starts with `prefix` ("harness:" = every harness session).
			//! Returns how many were cancelled.  Non-blocking.
			unsigned int CancelByRequester( const std::string& requester );
			unsigned int CancelByRequesterPrefix( const std::string& prefix );
			unsigned int CancelAll();

			//! One monitor pass now (tests).
			void PollNow();
			//! Removes job directories no live manager holds (their owner lock
			//! is free and their worker is gone).  Returns how many.
			unsigned int SweepStaleDirectories();
			//! Live (queued, running or cancelling) jobs.
			unsigned int ActiveCount() const;

		private:
			struct Entry;
			using Lock = std::unique_lock<std::mutex>;
			void EnsureMonitor_( Lock& lock );
			void MonitorLoop_();
			void Tick_( Lock& lock );
			bool StartWorker_( Entry& e, std::string& error );
			void Finish_( Entry& e, bool haveExit, int exitCode );
			void DeliverPending_( Lock& lock );   //!< copies finished outputs into their roots, UNLOCKED
			void ReadStatus_( Entry& e );
			void Remove_( Entry& e );
			bool CancelLocked_( Entry& e );
			void Changed_();
			std::filesystem::path JobsDirectory_() const;

			mutable std::mutex              mutex_;
			mutable std::condition_variable changed_;
			std::condition_variable         wake_;
			RenderJobManagerSettings        settings_;
			std::map<std::uint64_t, std::unique_ptr<Entry>> jobs_;   //!< by queue order
			std::uint64_t                   nextOrder_ = 1;
			std::thread                     monitor_;
			bool                            quit_ = false;
			bool                            swept_ = false;
		};
	}
}

#endif
