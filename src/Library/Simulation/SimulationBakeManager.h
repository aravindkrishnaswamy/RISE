// Simulation M5: the bake scheduler and monitor the apps and the agent use
// (docs/SIMULATION_SOLVER_CONTRACT.md).
//
// A bake is a separate `rise-sim` process (SimulationWorker.h) run on the
// scene FILE: `rise-sim bake <scene> <simulation> --no-upstream`, one
// process per simulation, so a bake survives the app quitting and never
// touches the loaded scene.  The manager
//   - queues requested simulations in dependency order (upstream first),
//   - starts them under the resource rules (one GPU-class bake at a time in
//     this manager, the machine-wide GPU lock taken by the worker itself,
//     a cap on concurrent CPU bakes, a memory budget over the solvers'
//     declared estimates),
//   - monitors each from its cache's rise-sim.status.cbor (a modest poll, no
//     busy loop) and reports state, progress, ETA, errors and the pid,
//   - stops (stop file + SIGINT -> checkpoint -> resumable), resumes,
//     cancels queued jobs,
//   - adopts workers already running for a scene's caches (verified by pid
//     AND process start stamp AND the cache writer lock, never by a pid
//     alone) and reports interrupted bakes as resumable.
//
// One process-wide instance (Instance()) with per-document use, like the
// render coordinator (docs/gui/RENDER_COORDINATOR.md §2.1): the resource
// rules are process- and machine-wide, so per-document managers would each
// need to coordinate anyway.  A document talks to it with a
// BakeSceneSnapshot (its scene path, whether it has unsaved changes, and its
// simulations' states); jobs are keyed by (scene path, simulation).
//
// Thread-safe.  Listeners run on the manager's monitor thread (or the
// calling thread of a request), never under the manager's lock.  Nothing
// here is solver-specific.
#ifndef RISE_SIMULATION_SIMULATION_BAKE_MANAGER_H
#define RISE_SIMULATION_SIMULATION_BAKE_MANAGER_H

#include "SceneSimulation.h"
#include "SimulationCache.h"   // DirectoryIdentity

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace RISE { namespace Simulation {

//! Limits on LABELLED bakes (BakeRequest::requester: ones an external agent
//! session asked for).  The user's own bakes have none of them.
//! Active at once, queued ones included, for ALL labels of one kind together
//! (the text before the first ':', so every "harness:..." session shares it and
//! a client that reconnects under a new label gets no new allowance).
constexpr unsigned kLabelledBakesAtOnce = 4;
constexpr unsigned kLabelledBakeWallSeconds = 6 * 60 * 60;               // then it stops at a checkpoint, resumable
constexpr std::uint64_t kLabelledBakeDiskBytes = std::uint64_t(32) << 30; // per bake, over the caches it writes; the same
constexpr unsigned kRevokeGraceSeconds = 30;                             // then a revoked worker this manager started is killed

enum class BakeJobState {
	Queued,        // waiting for its upstream, a CPU slot, this manager's GPU slot or memory (see waitingFor)
	WaitingForGpu, // the worker runs and waits for the machine-wide GPU lock
	Running,
	Stopping,      // stop requested; the worker checkpoints at its next safe point
	Stopped,       // stopped at a checkpoint, or interrupted: resumable when the cache is partial
	Finished,      // the cache is sealed (or was already complete)
	Failed,
	Cancelled      // removed from the queue before it started
};
//! "queued", "waiting-gpu", "running", "stopping", "stopped", "finished", "failed", "cancelled".
const char* BakeJobStateName(BakeJobState state);
bool BakeJobTerminal(BakeJobState state);

struct BakeJob {
	std::uint64_t id = 0;                 // unique in this process, increasing (the queue order)
	std::string requester;                // who asked (BakeRequest::requester); "" = the user or the app, or an adopted worker
	//! An adopted worker's own record of who asked.  It comes from a file in the
	//! cache directory, so it is only ever used to let a revoke stop the job
	//! (CancelByRequesterPrefix); it gives nobody the right to cancel it.
	std::string recordedRequester;
	std::string scene;                    // the scene file the worker bakes (canonical absolute path)
	std::string simulation, solverId;
	std::string backend;                  // Capabilities::backend as planned ("" = not stated)
	std::filesystem::path cacheDir;
	BakeJobState state = BakeJobState::Queued;
	bool resume = false;                  // runs `rise-sim resume`
	bool force = false;                   // runs `rise-sim bake --force`
	bool adopted = false;                 // a worker this manager did not start
	bool interrupted = false;             // the worker ended without a clean stop (killed, crashed, machine restarted)
	bool resumable = false;               // terminal with a partial cache of the current key: Resume continues it
	bool stoppable = true;                // false for an adopted worker that records no pid (an older rise-sim)
	bool cacheMissing = false;            // Finished or Stopped, but the cache was deleted from disk since (VerifyCaches); bake again
	std::vector<std::uint64_t> dependsOn; // jobs that must finish first (upstream simulations)
	std::string waitingFor;               // queued: why it has not started yet
	double simulatedTime = 0, endTime = 0;// solver time; end = last output time
	std::uint64_t framesWritten = 0, framesTotal = 0;
	double wallSeconds = 0;               // the worker's wall time over bake and resumes
	double etaSeconds = -1;               // remaining wall seconds, estimated from progress; -1 = unknown
	std::string detail;                   // the worker's detail (progress, waiting for the GPU, ...)
	std::string lastError;
	std::uint64_t pid = 0;                // the worker process (0 = not started, or unknown)
	int exitCode = -1;                    // a worker this manager started: its exit code (rise-sim's codes)
	std::uint64_t memoryEstimate = 0;     // declared peak bytes (0 = unknown)
	std::filesystem::path logFile;        // the worker's stdout/stderr (jobs this manager started)
	std::uint64_t changeCounter = 0;      // the manager's counter at this job's last change
};

//! What a document tells the manager about itself.
struct BakeSceneSnapshot {
	std::filesystem::path scene;          // its scene file; empty when it was never saved
	bool unsavedChanges = false;          // the document differs from that file
	//! ... and the file is not the one that was loaded or last saved: someone
	//! changed it on disk (filled in only when the bytes were compared).
	bool fileChangedOnDisk = false;
	std::vector<SceneSimulationStatus> simulations; // Job::DescribeSimulations of the loaded document, in dependency order
};

struct BakeRequest {
	std::vector<std::string> simulations; // the simulations to bake (their out-of-date upstreams are added)
	bool all = false;                     // every simulation with a solver
	bool staleOnly = false;               // with `all`: only those not complete with their current key ("bake all stale")
	bool force = false;                   // rebake the named ones even when complete (not their upstreams)
	//! Who asks, recorded on the jobs this request creates (doc 92 S7: an
	//! agent session's label, e.g. "harness:claude-code#1"; see
	//! CancelByRequesterPrefix).  "" = the user or the app.  An unlabelled
	//! request that finds a labelled job already active takes it over (its
	//! label is cleared): the user now wants that bake too.  A request that
	//! sets a label must also set `admit`: a labelled job without the caches it
	//! was admitted for is never started.
	std::string requester;
	//! Optional policy on WHERE the request may write: called for every
	//! simulation whose cache a new job would write (upstreams it adds and a
	//! group's members included), "" = allowed, else the refusal; one refusal
	//! refuses the whole request and queues nothing.  When set, the worker is
	//! CONFINED to the canonical directories `admit` was shown (--expect-cache,
	//! --expect-upstream): it writes no other, and refuses a scene file whose
	//! caches, group or upstreams have changed by the time the job starts.
	//! Such a request may not name a simulation the worker's command line
	//! could misread.  Runs under the manager's lock: it must not call the
	//! manager.
	std::function<std::string(const SceneSimulationStatus&)> admit;
	//! With `admit`: the project root it judges by, as the directory itself.  A
	//! root that was moved or replaced refuses the request, the start of its
	//! jobs (--expect-root) and every later write, the stop file's included.
	DirectoryIdentity root;
};

struct BakeEvent {
	enum class Kind { JobChanged, FramesLanded };
	Kind kind = Kind::JobChanged;
	BakeJob job;                          // after the change
	std::uint64_t changeCounter = 0;
};
using BakeListener = std::function<void(const BakeEvent&)>;

struct BakeManagerSettings {
	//! The worker's argv prefix (e.g. {"/path/rise-sim"}, or a test program
	//! and its worker flag).  Empty: SetWorkerOverride, then LocateWorker.
	std::vector<std::string> workerCommand;
	//! Passed to every worker as --gpu-lock; empty: the worker's own default
	//! (RISE_SIM_GPU_LOCK or DefaultGpuLockPath()).
	std::filesystem::path gpuLock;
	//! Job logs; empty: DefaultBakeStateDirectory().
	std::filesystem::path stateDirectory;
	unsigned maxCpuBakes = 2;             // concurrent bakes on a CPU backend (>= 1)
	//! Budget for the declared memory estimates of running bakes; 0 = half
	//! the physical memory (or unlimited where the platform cannot say).
	std::uint64_t memoryBudget = 0;
	unsigned pollMilliseconds = 250;      // monitor cadence (status records are small; >= 20)
	double checkpointSeconds = -1;        // < 0: the worker's default; else --checkpoint-seconds
	// The labelled-bake limits (tests lower them).
	unsigned labelledBakesAtOnce = kLabelledBakesAtOnce;
	double labelledWallSeconds = kLabelledBakeWallSeconds;
	std::uint64_t labelledDiskBytes = kLabelledBakeDiskBytes;
	double revokeGraceSeconds = kRevokeGraceSeconds;
};

class SimulationBakeManager {
public:
	//! The process-wide manager (GUI documents and agent sessions share it).
	static SimulationBakeManager& Instance();

	SimulationBakeManager();
	explicit SimulationBakeManager(const BakeManagerSettings& settings);
	//! Stops monitoring.  Workers keep running (a new manager adopts them).
	~SimulationBakeManager();
	SimulationBakeManager(const SimulationBakeManager&) = delete;
	SimulationBakeManager& operator=(const SimulationBakeManager&) = delete;

	BakeManagerSettings Settings() const;
	void SetSettings(const BakeManagerSettings& settings);
	//! The rise-sim executable to run ("" = search; see LocateWorker).
	void SetWorkerOverride(const std::string& path);
	//! The argv prefix a job would run with now, or false with the places searched.
	bool ResolveWorker(std::vector<std::string>& command, std::string& error) const;
	//! Search order: `override`, $RISE_SIM_WORKER, then beside the running
	//! executable: rise-sim, rise_sim, tools/rise_sim, ../tools/rise_sim
	//! (the make tree: bin/rise, bin/tests/*), ../Helpers/rise-sim and
	//! ../Resources/rise-sim (a macOS app bundle's Contents/MacOS), then $PATH.
	//! ".exe" is appended on Windows.
	static bool LocateWorker(const std::string& override, std::filesystem::path& found,
		std::vector<std::filesystem::path>* searched = nullptr);

	//! Adopts workers already running for the snapshot's caches and reports
	//! interrupted or stopped bakes as resumable jobs.  Idempotent; cheap
	//! (reads the status records of caches it has no job for).
	bool Attach(const BakeSceneSnapshot& scene, std::string& error);
	//! Queues bakes (see BakeRequest).  Save rule: the scene must have a file;
	//! every simulation whose key the document knows is baked with
	//! --expect-key, so the worker refuses (before touching the cache) when
	//! the file plans another key; with unsaved changes, a simulation whose
	//! key cannot be known yet (upstream not baked, key known only after a
	//! bake) is refused here, "save first".  An active job for the same
	//! simulation is reused.  `jobs` gets one id per simulation in the set,
	//! in queue order.
	bool RequestBake(const BakeSceneSnapshot& scene, const BakeRequest& request, std::vector<std::uint64_t>& jobs,
		std::string& error);
	//! Continues a stopped, interrupted or failed bake of the current key
	//! (`rise-sim resume`).
	bool Resume(const BakeSceneSnapshot& scene, const std::string& simulation, std::uint64_t& job, std::string& error);
	//! Doc 94 Q6: the same for a requester.  `policy.requester`, `admit` and `root`
	//! (nothing else of it is read) hold a resume to RequestBake's rules for a
	//! labelled bake: the cache must be admitted and is pinned as a literal
	//! (--expect-cache, --expect-upstream, --expect-root, with --expect-key or
	//! --expect-configuration), the shared labelled limit counts it, and a
	//! simulation that bakes only in a coupled run is refused (bake the run).  The
	//! confined worker then refuses, writing nothing, a cache that is not a
	//! partial one of the key the file plans.
	bool Resume(const BakeSceneSnapshot& scene, const std::string& simulation, const BakeRequest& policy, std::uint64_t& job,
		std::string& error);
	//! A queued job is cancelled; a running one is asked to stop at its next
	//! safe point (stop file, and SIGINT on POSIX): it checkpoints and ends
	//! Stopped, resumable.  `kill` ends the process at once (no checkpoint:
	//! a resume continues from the last periodic checkpoint) -- only on an
	//! explicit request, and for an adopted worker only when the process its
	//! record names is a rise-sim of this user (else refused; the same test
	//! guards the SIGINT).  With `onlyRequester`, a job with any other requester
	//! label is refused exactly like an unknown id (checked under the lock).
	bool Stop(std::uint64_t job, bool kill, std::string& error, const std::string* onlyRequester = nullptr);
	//! The active job of (scene, simulation), stopped as Stop does.
	bool StopSimulation(const std::string& scene, const std::string& simulation, bool kill, std::uint64_t* job,
		std::string& error, const std::string* onlyRequester = nullptr);
	//! Cancels every queued job of `scene` ("" = every scene); the count.
	unsigned CancelQueued(const std::string& scene);
	//! Doc 92 S9: stops every active job whose requester starts with `prefix`
	//! (non-empty; "harness:" is what a revoke passes): queued ones are
	//! cancelled, running ones checkpoint and end Stopped (resumable), also
	//! one whose worker is still starting, and one adopted from another
	//! process whose status record carries such a label.  A worker THIS MANAGER
	//! STARTED that has not stopped after the grace period
	//! (kRevokeGraceSeconds) is killed with its process group by the monitor; a
	//! manager that is gone by then kills nothing (the worker still stops at
	//! its next safe point).  An adopted one is never killed here: its record
	//! is a file that may name any process, so it gets the stop file, and
	//! SIGINT only when the process it names really is a rise-sim of this user.
	//! A bake being stopped this way cannot be joined (RequestBake refuses).
	//! Non-blocking; the count.
	unsigned CancelByRequesterPrefix(const std::string& prefix);

	std::vector<BakeJob> Jobs(const std::string& scene = std::string()) const; // "" = every scene; id order
	bool Job(std::uint64_t id, BakeJob& job) const;
	//! The newest job of (scene, simulation).
	bool LatestJob(const std::string& scene, const std::string& simulation, BakeJob& job) const;
	//! Blocks up to `timeoutMs` for the job to reach a terminal state; true
	//! when it did (or was already).  `job` gets its state either way.
	bool Wait(std::uint64_t id, unsigned timeoutMs, BakeJob& job) const;

	//! Bumped on every change (state, progress, frames); for a GUI's ~2 Hz poll.
	std::uint64_t ChangeCounter() const { return counter_.load(); }
	//! Bumped when new frames land in a cache of `scene` (a controller compares
	//! it with what it last refreshed; SceneEditController::RefreshSimulationFrames).
	std::uint64_t FramesGeneration(const std::string& scene) const;
	std::uint64_t AddListener(BakeListener listener);
	//! After it returns, the listener is not called again (unless it is the
	//! caller: a listener may remove itself).
	void RemoveListener(std::uint64_t id);

	//! A cheap existence check (one stat of the manifest, nothing opened or
	//! verified) of the cache each finished or stopped job last produced: one
	//! something other than this manager deleted is marked `cacheMissing`
	//! (not resumable, a lastError says so), the change counter and the
	//! scene's frames generation move, so a document refreshes its status
	//! ("missing") and drops the frames it still shows.  The monitor does this
	//! about once a second, Attach (a panel refresh) at once.  Returns how many
	//! jobs it marked.  Never touches a cache a job is writing.
	unsigned VerifyCaches();
	//! Runs one monitor pass now (tests; the monitor thread does this on its cadence).
	void PollNow();
	//! The key a scene path is filed under (canonical absolute).
	static std::string SceneKey(const std::filesystem::path& scene);

private:
	struct Entry;
	struct Pending;
	using Lock = std::unique_lock<std::mutex>;
	void EnsureMonitor_(Lock& lock);
	void MonitorLoop_();
	void Tick_(Lock& lock, std::vector<BakeEvent>& events);
	void Update_(Entry& e, std::vector<BakeEvent>& events, bool framesLanded = false);
	bool StartJob_(Entry& e, std::string& error);
	void Finalize_(Entry& e, bool haveExit, int exitCode, std::vector<BakeEvent>& events);
	void ReadProgress_(Entry& e, std::vector<BakeEvent>& events);
	bool AttachLocked_(const BakeSceneSnapshot& scene, std::vector<BakeEvent>& events);
	Entry* Active_(const std::string& scene, const std::string& simulation);
	Entry& NewEntry_(const std::string& scene, const SceneSimulationStatus& s);
	bool WriteStopFile_(const Entry& e, std::string& error) const;
	bool MaySignal_(const Entry& e) const;
	void Interrupt_(Entry& e);
	bool StopLocked_(Entry& e, bool kill, std::vector<BakeEvent>& events, std::string& error);
	void Dispatch_(std::vector<BakeEvent>& events);
	unsigned VerifyCachesLocked_(std::vector<BakeEvent>& events);
	std::chrono::steady_clock::time_point lastVerify_{};
	std::uint64_t MemoryBudget_() const;

	mutable std::mutex mutex_;
	mutable std::condition_variable changed_;   // jobs changed (Wait)
	std::condition_variable wake_;              // monitor wake-up
	BakeManagerSettings settings_;
	std::string workerOverride_;
	std::map<std::uint64_t, std::unique_ptr<Entry>> jobs_;
	std::map<std::string, std::uint64_t> framesGeneration_;
	std::atomic<std::uint64_t> counter_{0};
	std::thread monitor_;
	bool quit_ = false;

	std::mutex listenerMutex_;
	std::recursive_mutex dispatchMutex_;      // held while listeners run (recursive: a listener may remove itself)
	std::map<std::uint64_t, BakeListener> listeners_;
	std::uint64_t nextListener_ = 1;
};

} }
#endif
