// Simulation M5: the bake manager and the agent's simulation verbs
// (docs/SIMULATION_SOLVER_CONTRACT.md).  CPU only: cloth.shell and the reference
// solvers.  Every bake is a real separate worker process: this program
// re-runs itself as rise-sim (`--rise-sim-worker`, the library WorkerMain
// with the built-in and reference solvers registered), started by the
// manager's own spawn path.  Every worker this test sees is killed and reaped
// at the end, also when a check fails.
//
//   L  worker location: override, search, a missing override is an error
//   Q  queue order on a two-simulation chain (upstream first; the downstream waits for it)
//   G  GPU lock: two worker processes of a fake-GPU solver contend for one (private) lock;
//      a second manager adopts both, one waits ("waiting-gpu"), then runs; a stop while
//      waiting ends it stopped; this manager runs one GPU-class job at a time
//   S  stop -> stopped, resumable -> resume -> the sealed cache equals an uninterrupted bake;
//      change notifications fire as frames land
//   A  adoption: the manager object is destroyed and recreated while the worker keeps running
//   P  a stale pid (another process, a dead process, a live process without the cache lock)
//      is never adopted: the bake is reported interrupted and resumable
//   F  the save rule: no file; unsaved edits that change the key (the worker refuses, "save
//      first", the cache untouched); unsaved edits with a key not known yet (refused at once)
//   U  a simulation too large to evaluate in this process (doc 93 P5): no status configures it, a bake is
//      held to what the document states, its cache is recognised by its record, and nothing else is
//   V  agent verbs end to end over AgentRpc: sim_list, sim_bake, sim_wait, sim_status,
//      sim_cancel mid-bake, resume, live verbs headless, autonomy
//   H  external sessions (doc 92 S7/S9): sim_bake only inside <root>/caches/ and only from a saved
//      file, GuiFull sim_cancel reaches only its own bakes, CancelByRequesterPrefix (the revoke) stops
//      labelled bakes and no other, --expect-cache
//   C  write confinement in the cache layer: only the literal directories, judged on the open one
//   X  an external bake against a hostile scene file: an option-like name, a group, member or
//      upstream that changed while it was queued, a link planted while it was queued or running, a
//      file changed on disk; another scene's jobs are not found; Headless cancels only its own
//   K  a coupled bake: SIGINT while it starts; a leftover stop file, and one meant for this run
//   M  labelled bakes: four per requester, after the user's, wall-clock and disk limits, and the
//      end of a worker that ignores a revoke
//   Y  a confined bake's side output folder: no link, pipe or second hard link in it, at a resume and
//      while it runs; nothing the solver makes itself is refused; the cost of looking
//   Z  a forged status record: a revoke never signals the process it names, nor does an explicit kill
//   O  the confined options without --expect-cache, and a labelled job without its caches, are refused
//   W  the recorded requester: a revoke reaches an adopted bake, nobody gains a right to cancel it
//   R  a live controller through the C API: bake from the document, the job rows, the
//      change counter, and RefreshSimulationFrames binding an unbound consumer as frames
//      land and rebinding it after a rebake (a new epoch)
//   B  a rigid body follows its bake without reopening the scene: the object's transform
//      keyframes are re-derived from the cache (RefreshSimulationFrames), replacing the old
//      ones, and the scene is re-posed (a bake by the manager, a rebake as a new epoch)
//   D  a cache deleted outside the manager: preparing a frame fails with the reason, the manager
//      marks the job (cacheMissing, counter, frames generation), the status reads missing, the
//      refresh unbinds the consumer
#include "../src/Library/Simulation/SimulationBakeManager.h"
#include "../src/Library/Simulation/SimulationProcess.h"
#include "../src/Library/Simulation/SimulationWorker.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SceneSimulation.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Job.h"
#include "../src/Library/Agent/AgentSimulation.h"
#include "../src/Library/Agent/AgentMcpAdapter.h"
#include "../src/Library/Agent/AgentRpc.h"
#include "../src/Library/Agent/AgentSession.h"
#include "../src/Library/Agent/Json.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Geometry/SimulatedMeshGeometry.h"
#include "../src/Library/Interfaces/IAnimator.h"
#include "../src/Library/Interfaces/IObject.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Simulation/SimulationTransform.h"
#include "../src/Library/Rendering/InteractivePelRasterizer.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/RISE_API.h"
#include "SimulationReferenceSolvers.h"
#include "TestTempDir.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }

namespace {
using namespace RISE;
using namespace RISE::Simulation;
namespace fs = std::filesystem;
using V = RISECBOR64::Value;
using Clock = std::chrono::steady_clock;
int failures = 0, passes = 0;
fs::path g_self;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (condition) { ++passes; return; }
	++failures;
	std::cerr << "FAIL: " << what << (detail.empty() ? "" : " -- " + detail) << "\n";
}

// ---------------------------------------------------------------- the fake GPU solver
// test.advection_diffusion, declaring a backend that needs the GPU.
class FakeGpuSolver final : public ISimulationSolver {
public:
	static constexpr const char* Id = "test.fake_gpu";
	bool Configure(const V& parameters, const ISceneInputs& inputs, SolverDescription& d, std::string& error) override {
		if (!inner_.Configure(parameters, inputs, d, error)) return false;
		d.solverId = Id;
		d.capabilities.backends.push_back({"test-gpu", BackendStatus::Supported, true, "a fake GPU backend (tests)"});
		d.capabilities.backend = "test-gpu";
		return true;
	}
	bool Start(std::string& error) override { return inner_.Start(error); }
	bool Restore(const Bytes& state, std::string& error) override { return inner_.Restore(state, error); }
	bool Advance(const AdvanceRequest& request, IFrameSink& sink, IPortExchange* ports, IProgress* progress,
		AdvanceResult& result, std::string& error) override {
		return inner_.Advance(request, sink, ports, progress, result, error);
	}
	bool Checkpoint(Bytes& state, std::string& error) override { return inner_.Checkpoint(state, error); }
	SolverPosition Position() const override { return inner_.Position(); }
	void RequestStop() override { inner_.RequestStop(); }
private:
	Reference::AdvectionDiffusionSolver inner_;
};

// test.advection_diffusion with a side output it writes BY PATH, as the fire solver does: fixed names it truncates
// (one at Restore, one per step), a file per step in a folder, a file renamed into place.
class SideOutputSolver final : public ISimulationSolver {
public:
	static constexpr const char* Id = "test.side_output";
	bool Configure(const V& parameters, const ISceneInputs& inputs, SolverDescription& d, std::string& error) override {
		if (!inner_.Configure(parameters, inputs, d, error)) return false;
		d.solverId = Id;
		d.sideOutput = "legacy";
		return true;
	}
	bool SetSideOutputDirectory(const fs::path& directory, std::string&) override { side_ = directory; return true; }
	bool Start(std::string& error) override { Folders(); return inner_.Start(error); }
	bool Restore(const Bytes& state, std::string& error) override { Folders(); Put(side_/"restore.checkpoint"); return inner_.Restore(state, error); }
	bool Advance(const AdvanceRequest& request, IFrameSink& sink, IPortExchange* ports, IProgress* progress,
		AdvanceResult& result, std::string& error) override {
		Put(side_/"summary.txt");
		Put(side_/"frames"/(std::to_string(inner_.Position().nextIndex) + ".frame"));
		Put(side_/"manifest.tmp");
		std::error_code ec;
		fs::rename(side_/"manifest.tmp", side_/"manifest", ec);
		return inner_.Advance(request, sink, ports, progress, result, error);
	}
	bool Checkpoint(Bytes& state, std::string& error) override { return inner_.Checkpoint(state, error); }
	SolverPosition Position() const override { return inner_.Position(); }
	void RequestStop() override { inner_.RequestStop(); }
private:
	void Folders() { std::error_code ec; fs::create_directories(side_/"frames", ec); }
	static void Put(const fs::path& p) { std::ofstream f(p, std::ios::trunc); f << "solver output\n"; }
	Reference::AdvectionDiffusionSolver inner_;
	fs::path side_;
};

void RegisterTestSolvers()
{
	std::string error;
	RegisterBuiltinSolvers(error);
	Reference::RegisterReferenceSolvers();
	RegisterSolver(FakeGpuSolver::Id, []{ return std::unique_ptr<ISimulationSolver>(new FakeGpuSolver); }, error);
	RegisterSolver(SideOutputSolver::Id, []{ return std::unique_ptr<ISimulationSolver>(new SideOutputSolver); }, error);
}

// ---------------------------------------------------------------- processes

std::set<std::uint64_t> g_pids;

#ifndef _WIN32
// The only way this suite signals another process.  kill() takes 0 for "my own
// group" and -1 for "everyone": a job that never started has pid 0.
bool Signal(long pid, int signal)
{
	if (pid <= 1 || pid == static_cast<long>(::getpid())) {
		Check(false, "a signal needs the pid of a worker", std::to_string(pid));
		return false;
	}
	return ::kill(static_cast<pid_t>(pid), signal) == 0;
}
#endif

void TrackJobs(const SimulationBakeManager& m)
{
	for (const auto& j : m.Jobs()) if (j.pid) g_pids.insert(j.pid);
}

void KillAll()
{
#ifndef _WIN32
	for (const auto pid : g_pids) {
		if (pid <= 1) continue;
		if (Signal(static_cast<long>(pid), SIGKILL) || errno == ESRCH) {
			int status = 0;
			::waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
			for (int i = 0; i < 100 && ::waitpid(static_cast<pid_t>(pid), &status, WNOHANG) == 0; ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
#endif
	g_pids.clear();
}

bool WaitFor(const std::function<bool()>& condition, double seconds)
{
	const auto end = Clock::now() + std::chrono::duration<double>(seconds);
	while (Clock::now() < end) {
		if (condition()) return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return condition();
}

// ---------------------------------------------------------------- files and scenes

void WriteText(const fs::path& path, const std::string& text)
{
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	f << text;
}

Bytes ReadAll(const fs::path& path)
{
	std::ifstream f(path, std::ios::binary);
	return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

std::map<std::string, Bytes> Sealed(const fs::path& dir)
{
	std::map<std::string, Bytes> files;
	std::error_code ec;
	for (const auto& e : fs::directory_iterator(dir, ec)) {
		const auto name = e.path().filename().string();
		if (name == "manifest.cbor" || e.path().extension() == ".frame" || e.path().extension() == ".static")
			files[name] = ReadAll(e.path());
	}
	return files;
}

const char* const Header = "RISE ASCII SCENE 7\n";

std::string Camera()
{
	return "pinhole_camera\n{\n\tlocation\t0 1 3\n\tlookat\t0 0.5 0\n\tup\t0 1 0\n\tfov\t40\n}\n\n";
}

// A 9x9 sheet pinned at two corners; `extra` adds chunk lines.
std::string Cloth(const std::string& name, unsigned frames, const std::string& extra,
	const std::string& origin = "-0.5 1 0.5")
{
	// The tests look for caches beside the scene: name them (the default is the per-user folder).
	const std::string cache = extra.find("\tcache\t") == std::string::npos ? "\tcache\tcaches/" + name + "\n" : "";
	return "cloth_simulation\n{\n\tname\t" + name + "\n\tvertices_u\t9\n\tvertices_v\t9\n\tframes\t" +
		std::to_string(frames) + "\n\tsubsteps\t4\n\torigin\t" + origin + "\n\tpin\tu0v0\n\tpin\tu1v0\n" + cache + extra + "}\n\n";
}

std::string Consumer(const std::string& geometry, const std::string& source)
{
	return "simulated_mesh_geometry\n{\n\tname\t" + geometry + "\n\tsource\t" + source + "\n\tdouble_sided\tTRUE\n"
		"}\n\nstandard_object\n{\n\tname\tobj_" + geometry + "\n\tgeometry\t" + geometry + "\n}\n\n";
}

std::string Pace(unsigned ms) { return "\tpace_ms\t" + std::to_string(ms) + "\n"; }

struct Scene {
	IJobPriv* job = nullptr;
	Scene() = default;
	Scene(const Scene&) = delete;
	Scene& operator=(const Scene&) = delete;
	~Scene() { if (job) job->release(); }
};

bool Load(const fs::path& path, Scene& scene)
{
	if (!RISE_CreateJobPriv(&scene.job) || !scene.job) return false;
	return scene.job->LoadAsciiSceneViaCst(path.string().c_str());
}

// The headless agent path's snapshot (the serialized Document against the file).
BakeSceneSnapshot Snapshot(const fs::path& scenePath)
{
	BakeSceneSnapshot s;
	Scene scene;
	std::string error;
	if (!Load(scenePath, scene) || !Agent::AgentSimulationSnapshot(*scene.job, nullptr, s, error))
		Check(false, "snapshot of " + scenePath.string(), error);
	return s;
}

const SceneSimulationStatus* Find(const BakeSceneSnapshot& s, const std::string& name)
{
	for (const auto& x : s.simulations) if (x.name == name) return &x;
	return nullptr;
}

BakeManagerSettings Settings(const fs::path& root)
{
	BakeManagerSettings s;
	s.workerCommand = {g_self.string(), "--rise-sim-worker"};
	s.gpuLock = root/"gpu.lock";
	s.stateDirectory = root/"state";
	s.pollMilliseconds = 40;
	s.checkpointSeconds = 0;   // after every output index
	s.maxCpuBakes = 2;
	return s;
}

fs::path PrivateDir(const fs::path& root, const std::string& leaf)
{
	const fs::path dir = root/leaf;
	std::error_code ec;
	fs::create_directories(dir, ec);
	fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
	return dir;
}

BakeJob WaitJob(SimulationBakeManager& m, std::uint64_t id, double seconds)
{
	BakeJob j;
	m.Wait(id, static_cast<unsigned>(seconds * 1000), j);
	TrackJobs(m);
	return j;
}

std::string Describe(const BakeJob& j)
{
	return std::string(BakeJobStateName(j.state)) + " frames " + std::to_string(j.framesWritten) + "/" +
		std::to_string(j.framesTotal) + (j.lastError.empty() ? "" : " error: " + j.lastError) +
		(j.waitingFor.empty() ? "" : " waiting for " + j.waitingFor) + (j.logFile.empty() ? "" : " log " + j.logFile.string());
}

// ---------------------------------------------------------------- L

void TestLocate(const fs::path& root)
{
	std::printf("L: worker location\n");
	fs::path found;
	std::vector<fs::path> searched;
	Check(!SimulationBakeManager::LocateWorker((root/"no-such-rise-sim").string(), found, &searched) && searched.size() == 1,
		"a missing override is an error, not a fall back");
	Check(SimulationBakeManager::LocateWorker(g_self.string(), found) && found == fs::weakly_canonical(g_self),
		"an executable override is used");
	searched.clear();
	const bool any = SimulationBakeManager::LocateWorker("", found, &searched);
	bool besideTools = false;
	for (const auto& s : searched) besideTools = besideTools || s.string().find("tools/rise_sim") != std::string::npos;
	Check(besideTools, "the search looks in the make tree's bin/tools beside the running program");
	std::printf("   search from %s: %s\n", g_self.parent_path().string().c_str(), any ? found.string().c_str() : "(not built)");
	SimulationBakeManager m(Settings(root));
	std::vector<std::string> command;
	std::string error;
	Check(m.ResolveWorker(command, error) && command.size() == 2 && command[1] == "--rise-sim-worker",
		"the configured worker command wins", error);
}

// ---------------------------------------------------------------- Q

void TestQueueOrder(const fs::path& root)
{
	std::printf("Q: queue order on a two-simulation chain\n");
	const fs::path dir = PrivateDir(root, "chain");
	const fs::path scene = dir/"chain.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("upper", 6, Pace(60)) + Consumer("geo_upper", "upper.surface") +
		Cloth("lower", 4, "\tcollider_object\tobj_geo_upper\n", "-0.5 1.4 0.5") + Consumer("geo_lower", "lower.surface"));
	SimulationBakeManager m(Settings(root));
	std::vector<std::string> order;   // "<simulation> <state>" as observed by the listener
	std::mutex orderMutex;
	const auto listener = m.AddListener([&](const BakeEvent& e) {
		if (e.kind != BakeEvent::Kind::JobChanged) return;
		std::lock_guard<std::mutex> lk(orderMutex);
		const std::string s = e.job.simulation + " " + BakeJobStateName(e.job.state);
		if (order.empty() || order.back() != s) order.push_back(s);
	});
	const BakeSceneSnapshot snap = Snapshot(scene);
	BakeRequest request;
	request.simulations = {"lower"};
	std::vector<std::uint64_t> ids;
	std::string error;
	Check(m.RequestBake(snap, request, ids, error) && ids.size() == 2, "a bake of the downstream queues two jobs", error);
	if (ids.size() != 2) { m.RemoveListener(listener); return; }
	BakeJob up, down;
	m.Job(ids[0], up);
	m.Job(ids[1], down);
	Check(up.simulation == "upper" && down.simulation == "lower" && down.dependsOn == std::vector<std::uint64_t>{ids[0]},
		"upstream first; the downstream depends on it");
	Check(WaitFor([&] { m.Job(ids[1], down); return !down.waitingFor.empty(); }, 5) &&
		down.waitingFor.find("upstream simulation upper") != std::string::npos && down.state == BakeJobState::Queued,
		"while the upstream bakes, the downstream is queued waiting for it", Describe(down));
	up = WaitJob(m, ids[0], 30);
	down = WaitJob(m, ids[1], 30);
	Check(up.state == BakeJobState::Finished && down.state == BakeJobState::Finished, "both finish",
		Describe(up) + " | " + Describe(down));
	m.RemoveListener(listener);
	std::size_t upFinished = order.size(), downRunning = order.size();
	for (std::size_t i = 0; i < order.size(); ++i) {
		if (order[i] == "upper finished" && upFinished == order.size()) upFinished = i;
		if (order[i] == "lower running" && downRunning == order.size()) downRunning = i;
	}
	std::string seen;
	for (const auto& o : order) seen += o + "; ";
	Check(upFinished < downRunning && downRunning < order.size(), "the downstream starts only after the upstream finished", seen);
	const BakeSceneSnapshot after = Snapshot(scene);
	const auto* u = Find(after, "upper");
	const auto* l = Find(after, "lower");
	Check(u && l && u->state == SceneSimulationState::Complete && l->state == SceneSimulationState::Complete &&
		!l->upstreamOutOfDate, "both caches complete with their current keys");
	// Bake again: nothing to do.
	Check(m.RequestBake(after, request, ids, error) && ids.size() == 1, "an up-to-date request makes one job", error);
	if (!ids.empty()) {
		BakeJob j;
		m.Job(ids[0], j);
		Check(j.state == BakeJobState::Finished && j.detail == "up to date" && j.pid == 0, "an up-to-date simulation starts no worker");
	}
	TrackJobs(m);
}

// ---------------------------------------------------------------- G

std::vector<std::string> WorkerArgs(const std::vector<std::string>& rest)
{
	std::vector<std::string> a = {g_self.string(), "--rise-sim-worker"};
	a.insert(a.end(), rest.begin(), rest.end());
	return a;
}

void TestGpuLock(const fs::path& root)
{
	std::printf("G: GPU lock across processes, adoption of a waiting worker, GPU-class queue\n");
	const fs::path dir = PrivateDir(root, "gpu");
	const fs::path lock = dir/"private-gpu.lock";
	WriteText(dir/"params.json", "{\"frames\": 8, \"cells\": 8, \"pace_ms\": 120}");
	const fs::path c1 = dir/"one", c2 = dir/"two", c3 = dir/"three";
	std::uint64_t p1 = 0, p2 = 0, p3 = 0;
	std::string error;
	Check(SpawnDetachedProcess(WorkerArgs({"bake", FakeGpuSolver::Id, (dir/"params.json").string(), c1.string(),
		"--gpu-lock", lock.string(), "--checkpoint-seconds", "0"}), dir/"one.log", p1, error), "start worker one", error);
	g_pids.insert(p1);
	// Two waits on the lock, so they both start after one holds it.
	Check(WaitFor([&] { WorkerStatus s; std::string e; return ReadWorkerStatus(c1, s, e) && s.state == "running"; }, 60),
		"worker one runs (it holds the GPU lock)");
	Check(SpawnDetachedProcess(WorkerArgs({"bake", FakeGpuSolver::Id, (dir/"params.json").string(), c2.string(),
		"--gpu-lock", lock.string(), "--checkpoint-seconds", "0"}), dir/"two.log", p2, error), "start worker two", error);
	Check(SpawnDetachedProcess(WorkerArgs({"bake", FakeGpuSolver::Id, (dir/"params.json").string(), c3.string(),
		"--gpu-lock", lock.string(), "--checkpoint-seconds", "0"}), dir/"three.log", p3, error), "start worker three", error);
	g_pids.insert(p2);
	g_pids.insert(p3);
	WorkerStatus s2;
	Check(WaitFor([&] { std::string e; return ReadWorkerStatus(c2, s2, e) && s2.state == "waiting-gpu"; }, 60) &&
		s2.detail.find("held by pid " + std::to_string(p1)) != std::string::npos,
		"worker two waits for the GPU, naming the holder", s2.state + " / " + s2.detail);
	// Worker three starts alongside two; adoption reads each cache once, so wait for three to reach waiting-gpu too
	// (under load it can still be starting, "queued", when the manager looks).
	WorkerStatus s3;
	Check(WaitFor([&] { std::string e; return ReadWorkerStatus(c3, s3, e) && s3.state == "waiting-gpu"; }, 60),
		"worker three waits for the GPU", s3.state + " / " + s3.detail);
	// A second manager adopts the three bakes from their caches (as an app would at load).
	SimulationBakeManager m(Settings(root));
	BakeSceneSnapshot snap;
	snap.scene = dir/"gpu.RISEscene";   // adoption reads caches only
	for (const auto& c : {std::make_pair("one", c1), std::make_pair("two", c2), std::make_pair("three", c3)}) {
		SceneSimulationStatus s;
		s.name = c.first;
		s.solverId = FakeGpuSolver::Id;
		s.backend = "test-gpu";
		s.cacheDir = c.second;
		s.state = SceneSimulationState::Baking;
		snap.simulations.push_back(s);
	}
	Check(m.Attach(snap, error), "attach", error);
	const std::string key = SimulationBakeManager::SceneKey(snap.scene);
	BakeJob j1, j2, j3;
	Check(m.LatestJob(key, "one", j1) && m.LatestJob(key, "two", j2) && m.LatestJob(key, "three", j3) &&
		j1.adopted && j2.adopted && j1.pid == p1 && j2.pid == p2 && j1.state == BakeJobState::Running &&
		j2.state == BakeJobState::WaitingForGpu && j3.state == BakeJobState::WaitingForGpu,
		"adopted: one running, two and three waiting for the GPU", Describe(j1) + " | " + Describe(j2) + " | " + Describe(j3));
	// Stop three while it waits: it ends stopped (nothing ran, so nothing to checkpoint).
	Check(m.Stop(j3.id, false, error), "stop a waiting worker", error);
	j3 = WaitJob(m, j3.id, 10);
	Check(j3.state == BakeJobState::Stopped && !j3.interrupted, "a worker stopped while waiting for the GPU ends stopped",
		Describe(j3));
	// Exclusivity: two is never running while one runs.
	bool overlap = false;
	j1 = j2 = BakeJob();
	WaitFor([&] {
		m.Job(j1.id ? j1.id : 0, j1);
		BakeJob a, b;
		m.LatestJob(key, "one", a);
		m.LatestJob(key, "two", b);
		if (a.state == BakeJobState::Running && b.state == BakeJobState::Running) overlap = true;
		j1 = a; j2 = b;
		return BakeJobTerminal(a.state) && BakeJobTerminal(b.state);
	}, 30);
	Check(!overlap && j1.state == BakeJobState::Finished && j2.state == BakeJobState::Finished,
		"one finishes, then two runs and finishes; never both at once", Describe(j1) + " | " + Describe(j2));
	{
		WorkerStatus a, b;
		std::string e;
		Check(ReadWorkerStatus(c1, a, e) && ReadWorkerStatus(c2, b, e) && a.state == "finished" && b.state == "finished" &&
			b.wallSeconds > 0, "both caches report finished");
		std::string why;
		Check(InspectCache(c1, std::size_t(64) << 20, why) == CacheState::Complete &&
			InspectCache(c2, std::size_t(64) << 20, why) == CacheState::Complete, "both caches sealed");
	}

	// This manager runs one GPU-class job at a time (two cloth sims, here declared GPU).
	const fs::path sceneDir = PrivateDir(root, "gpuqueue");
	const fs::path scene = sceneDir/"pair.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("left", 5, Pace(50)) + Consumer("geo_left", "left.surface") +
		Cloth("right", 5, Pace(50), "0.6 1 0.5") + Consumer("geo_right", "right.surface"));
	BakeSceneSnapshot pair = Snapshot(scene);
	for (auto& s : pair.simulations) s.backend = "test-gpu";
	BakeRequest all;
	all.all = true;
	std::vector<std::uint64_t> ids;
	Check(m.RequestBake(pair, all, ids, error) && ids.size() == 2, "bake both", error);
	if (ids.size() == 2) {
		BakeJob second;
		Check(WaitFor([&] { m.Job(ids[1], second); return second.waitingFor.find("GPU slot") != std::string::npos; }, 5),
			"the second GPU-class job waits for this manager's GPU slot", Describe(second));
		const BakeJob a = WaitJob(m, ids[0], 30), b = WaitJob(m, ids[1], 30);
		Check(a.state == BakeJobState::Finished && b.state == BakeJobState::Finished, "both GPU-class jobs finish",
			Describe(a) + " | " + Describe(b));
	}
	TrackJobs(m);
}

// ---------------------------------------------------------------- S

void TestStopResume(const fs::path& root)
{
	std::printf("S: stop -> resumable -> resume equals an uninterrupted bake; change notification\n");
	const std::string text = std::string(Header) + Camera() + Cloth("flag", 12, Pace(70)) + Consumer("geo_flag", "flag.surface");
	const fs::path a = PrivateDir(root, "stop"), b = PrivateDir(root, "straight");
	WriteText(a/"flag.RISEscene", text);
	WriteText(b/"flag.RISEscene", text);
	SimulationBakeManager m(Settings(root));
	std::atomic<int> landed{0};
	std::atomic<std::uint64_t> landedFrames{0};
	const auto listener = m.AddListener([&](const BakeEvent& e) {
		if (e.kind == BakeEvent::Kind::FramesLanded && e.job.simulation == "flag") {
			++landed;
			landedFrames = e.job.framesWritten;
		}
	});
	const std::uint64_t counter0 = m.ChangeCounter();
	const std::string keyA = SimulationBakeManager::SceneKey(a/"flag.RISEscene");
	const std::uint64_t generation0 = m.FramesGeneration(keyA);
	BakeRequest request;
	request.simulations = {"flag"};
	std::vector<std::uint64_t> ids;
	std::string error;
	Check(m.RequestBake(Snapshot(a/"flag.RISEscene"), request, ids, error) && ids.size() == 1, "bake flag", error);
	if (ids.empty()) { m.RemoveListener(listener); return; }
	BakeJob j;
	Check(WaitFor([&] { m.Job(ids[0], j); return j.state == BakeJobState::Running && j.framesWritten >= 3; }, 20),
		"the bake runs and writes frames", Describe(j));
	Check(landed.load() >= 1 && landedFrames.load() >= 1 && m.FramesGeneration(keyA) > generation0 && m.ChangeCounter() > counter0,
		"frames-landed notifications fire while frames land (listener, frames generation, change counter)");
	Check(j.pid != 0 && j.etaSeconds >= 0 && j.endTime > 0, "the job reports its pid, an ETA and the end time", Describe(j));
	Check(m.Stop(ids[0], false, error), "stop", error);
	m.Job(ids[0], j);
	Check(j.state == BakeJobState::Stopping || j.state == BakeJobState::Stopped, "stopping", Describe(j));
	j = WaitJob(m, ids[0], 20);
	Check(j.state == BakeJobState::Stopped && j.resumable && !j.interrupted && j.exitCode == WorkerStopped &&
		j.framesWritten > 0 && j.framesWritten < 12, "stopped at a checkpoint, resumable", Describe(j));
	{
		const BakeSceneSnapshot snap = Snapshot(a/"flag.RISEscene");
		const auto* s = Find(snap, "flag");
		Check(s && s->state == SceneSimulationState::Partial, "the cache is partial with the current key");
		std::uint64_t resumed = 0;
		Check(m.Resume(snap, "flag", resumed, error), "resume", error);
		const BakeJob r = WaitJob(m, resumed, 30);
		Check(r.state == BakeJobState::Finished && r.resume && r.framesWritten == 12, "the resume finishes", Describe(r));
	}
	m.RemoveListener(listener);
	// The uninterrupted bake of the same scene in its own directory.
	Check(m.RequestBake(Snapshot(b/"flag.RISEscene"), request, ids, error) && ids.size() == 1, "uninterrupted bake", error);
	if (!ids.empty()) {
		const BakeJob u = WaitJob(m, ids[0], 30);
		Check(u.state == BakeJobState::Finished, "the uninterrupted bake finishes", Describe(u));
	}
	const auto sa = Sealed(a/"caches"/"flag"), sb = Sealed(b/"caches"/"flag");
	Check(sa.size() > 12 && sa == sb, "stopped and resumed equals uninterrupted, byte for byte (manifest, frames, statics)",
		std::to_string(sa.size()) + " vs " + std::to_string(sb.size()) + " files");
	TrackJobs(m);
}

// ---------------------------------------------------------------- A

void TestAdoption(const fs::path& root)
{
	std::printf("A: adoption after the manager is destroyed and recreated\n");
	const fs::path dir = PrivateDir(root, "adopt");
	const fs::path scene = dir/"flag.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 10, Pace(90)) + Consumer("geo_flag", "flag.surface"));
	std::uint64_t pid = 0;
	{
		std::unique_ptr<SimulationBakeManager> first(new SimulationBakeManager(Settings(root)));
		BakeRequest request;
		request.simulations = {"flag"};
		std::vector<std::uint64_t> ids;
		std::string error;
		Check(first->RequestBake(Snapshot(scene), request, ids, error) && ids.size() == 1, "bake", error);
		BakeJob j;
		Check(!ids.empty() && WaitFor([&] { first->Job(ids[0], j); return j.framesWritten >= 2; }, 20), "it runs", Describe(j));
		pid = j.pid;
		TrackJobs(*first);
	}   // the manager goes; the worker does not
	Check(pid != 0 && ProcessAlive(pid, 0), "the worker outlives its manager");
	SimulationBakeManager second(Settings(root));
	std::string error;
	Check(second.Attach(Snapshot(scene), error), "a new manager attaches the scene", error);
	BakeJob j;
	const std::string key = SimulationBakeManager::SceneKey(scene);
	Check(second.LatestJob(key, "flag", j) && j.adopted && j.pid == pid &&
		(j.state == BakeJobState::Running || j.state == BakeJobState::Finished), "the running bake is adopted with its pid",
		Describe(j));
	// Attach again: no second row.
	second.Attach(Snapshot(scene), error);
	Check(second.Jobs(key).size() == 1, "attaching again adds no job");
	j = WaitJob(second, j.id, 30);
	Check(j.state == BakeJobState::Finished && j.framesWritten == 10, "the adopted bake is followed to the end", Describe(j));
	std::string why;
	Check(InspectCache(dir/"caches"/"flag", std::size_t(64) << 20, why) == CacheState::Complete, "sealed");
}

// ---------------------------------------------------------------- P

bool WriteStatusRecord(const fs::path& cache, const std::string& state, std::uint64_t pid, std::uint64_t start,
	const std::string& host, const std::string& requester = std::string())
{
	Bytes bytes;
	std::string error;
	V::Members record{{"format", V::String("rise.sim.status.v1")}, {"state", V::String(state)},
		{"solver", V::String("cloth.shell")}, {"simulated", V::Float(0.1)}, {"end", V::Float(0.3)},
		{"frames", V::Unsigned(2)}, {"total", V::Unsigned(8)}, {"wall", V::Float(1.0)}, {"error", V::String("")},
		{"detail", V::String("")}, {"pid", V::Unsigned(pid)}, {"pid_start", V::Unsigned(start)},
		{"host", V::String(host)}};
	if (!requester.empty()) record.emplace_back("requester", V::String(requester));
	return RISECBOR64::Encode(V::MapValue(record), bytes, &error) && ReplaceFileDurably(cache, "rise-sim.status.cbor", bytes, error);
}

void TestStalePid(const fs::path& root)
{
	std::printf("P: a stale pid is never adopted\n");
	const fs::path dir = PrivateDir(root, "stale");
	const fs::path scene = dir/"flag.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 8, Pace(60)) + Consumer("geo_flag", "flag.surface"));
	const fs::path cache = dir/"caches"/"flag";
	{
		// A partial cache: bake and stop.
		SimulationBakeManager m(Settings(root));
		BakeRequest request;
		request.simulations = {"flag"};
		std::vector<std::uint64_t> ids;
		std::string error;
		Check(m.RequestBake(Snapshot(scene), request, ids, error) && ids.size() == 1, "bake", error);
		BakeJob j;
		if (!ids.empty()) {
			WaitFor([&] { m.Job(ids[0], j); return j.framesWritten >= 2; }, 20);
			m.Stop(ids[0], false, error);
			j = WaitJob(m, ids[0], 20);
		}
		Check(j.state == BakeJobState::Stopped, "a partial cache to test with", Describe(j));
		TrackJobs(m);
	}
	const std::string host = CurrentHostName();
	const std::uint64_t self = CurrentProcessId(), selfStart = ProcessStartStamp(self);
	// A dead process with its real start stamp.
	std::uint64_t dead = 0, deadStart = 0;
	{
		std::string error;
		Check(SpawnDetachedProcess(WorkerArgs({"status", cache.string()}), dir/"dead.log", dead, error), "a short process", error);
		deadStart = ProcessStartStamp(dead);
		int code = 0;
		bool notChild = false;
		WaitFor([&] { return ReapChildProcess(dead, code, notChild); }, 10);
	}
	struct Case { const char* what; std::uint64_t pid, start; };
	const Case cases[] = {
		{"a live process whose start stamp is not the record's (a recycled pid)", self, selfStart + 1},
		{"a process that is gone", dead, deadStart},
		{"a live process with the right stamp that does not hold the cache lock", self, selfStart},
	};
	for (const Case& c : cases) {
		Check(WriteStatusRecord(cache, "running", c.pid, c.start, host), "write a stale status record");
		SimulationBakeManager m(Settings(root));
		std::string error;
		m.Attach(Snapshot(scene), error);
		BakeJob j;
		const bool found = m.LatestJob(SimulationBakeManager::SceneKey(scene), "flag", j);
		Check(found && j.state == BakeJobState::Stopped && j.interrupted && j.resumable && j.pid == 0,
			std::string("not adopted, reported interrupted and resumable: ") + c.what, found ? Describe(j) : "no job");
		// Stop has nothing to signal.
		Check(!m.Stop(j.id, false, error), "an interrupted job cannot be stopped (nothing runs)");
	}
	// Resume the interrupted bake.
	SimulationBakeManager m(Settings(root));
	std::uint64_t resumed = 0;
	std::string error;
	Check(m.Resume(Snapshot(scene), "flag", resumed, error), "resume the interrupted bake", error);
	const BakeJob r = WaitJob(m, resumed, 30);
	Check(r.state == BakeJobState::Finished && r.framesWritten == 8, "it finishes", Describe(r));
}

// ---------------------------------------------------------------- F

void TestSaveRule(const fs::path& root)
{
	std::printf("F: the save rule\n");
	const fs::path dir = PrivateDir(root, "save");
	SimulationBakeManager m(Settings(root));
	BakeRequest request;
	request.simulations = {"flag"};
	std::vector<std::uint64_t> ids;
	std::string error;
	{
		BakeSceneSnapshot none;
		Check(!m.RequestBake(none, request, ids, error) && error.find("save the scene first") != std::string::npos,
			"a document without a file cannot bake", error);
	}
	const fs::path scene = dir/"flag.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 4, "") + Consumer("geo_flag", "flag.surface"));
	{
		// An unsaved edit that changes the key: the worker refuses before touching the cache.
		Scene s;
		Check(Load(scene, s), "load");
		Check(s.job->ApplyCstParamEdit("flag", "", "substeps", 0, "5") != 0 || true, "edit in memory");
		BakeSceneSnapshot snap;
		Check(Agent::AgentSimulationSnapshot(*s.job, nullptr, snap, error) && snap.unsavedChanges, "the snapshot sees unsaved changes",
			error);
		const auto* flag = Find(snap, "flag");
		const BakeSceneSnapshot disk = Snapshot(scene);
		const auto* onDisk = Find(disk, "flag");
		Check(flag && onDisk && !flag->expectedKey.empty() && flag->expectedKey != onDisk->expectedKey,
			"the edit changes the key the document expects");
		Check(m.RequestBake(snap, request, ids, error) && ids.size() == 1, "the request is queued (its key is known)", error);
		if (!ids.empty()) {
			const BakeJob j = WaitJob(m, ids[0], 20);
			Check(j.state == BakeJobState::Failed && j.lastError.rfind("save first", 0) == 0 &&
				j.lastError.find(kWorkerSceneMismatch) != std::string::npos, "the worker refuses: save first", Describe(j));
		}
		Check(!fs::exists(dir/"caches"/"flag"), "the cache was not touched");
	}
	{
		// A clean document bakes.
		Check(m.RequestBake(Snapshot(scene), request, ids, error) && ids.size() == 1, "clean: queued", error);
		if (!ids.empty()) {
			const BakeJob j = WaitJob(m, ids[0], 20);
			Check(j.state == BakeJobState::Finished, "clean: baked", Describe(j));
		}
	}
	{
		// Unsaved changes and a key not known yet (the upstream is not baked): refused at once.
		const fs::path chain = dir/"chain.RISEscene";
		WriteText(chain, std::string(Header) + Camera() + Cloth("upper", 4, "") + Consumer("geo_upper", "upper.surface") +
			Cloth("lower", 4, "\tcollider_object\tobj_geo_upper\n", "-0.5 1.4 0.5") + Consumer("geo_lower", "lower.surface"));
		Scene s;
		Check(Load(chain, s), "load chain");
		s.job->ApplyCstParamEdit("lower", "", "substeps", 0, "5");
		BakeSceneSnapshot snap;
		Agent::AgentSimulationSnapshot(*s.job, nullptr, snap, error);
		BakeRequest lower;
		lower.simulations = {"lower"};
		Check(snap.unsavedChanges && !m.RequestBake(snap, lower, ids, error) &&
			error.find("save the scene first") != std::string::npos && error.find("lower") != std::string::npos,
			"unsaved changes with a key not known yet: save first, at once", error);
		Check(!fs::exists(dir/"caches"/"upper"), "nothing was started");
	}
	TrackJobs(m);
}

// ---------------------------------------------------------------- B

// A simulation this process does not configure (too large; here the limit is zero): nothing is
// configured for a status, a bake still runs and is held to what the document states, and the cache
// it leaves is recognised.
void TestTooLargeToEvaluate(const fs::path& root)
{
	std::printf("U: a simulation too large to evaluate in this process\n");
	const fs::path dir = PrivateDir(root, "large");
	const fs::path scene = dir/"flag.RISEscene", cache = dir/"caches"/"flag";
	const auto text = [](unsigned substeps) {
		std::string cloth = Cloth("flag", 4, "");
		cloth.replace(cloth.find("substeps\t4"), 10, "substeps\t" + std::to_string(substeps));
		return std::string(Header) + Camera() + cloth + Consumer("geo_flag", "flag.surface") +
			Cloth("lower", 4, "\tcollider_object\tobj_geo_flag\n", "-0.5 1.4 0.5") + Consumer("geo_lower", "lower.surface");
	};
	WriteText(scene, text(4));
	SimulationBakeManager m(Settings(root));
	Scene s;
	Check(Load(scene, s), "load");
	Job* job = dynamic_cast<Job*>(s.job);
	if (!job) { Check(false, "a Job"); return; }
	job->SimulationGraph().ForTest_SetInteractiveLimits(0, 0);
	std::string error;
	BakeSceneSnapshot snap;
	const auto look = [&](const char* name = "flag") -> SceneSimulationStatus {
		snap = BakeSceneSnapshot();
		if (!Agent::AgentSimulationSnapshot(*s.job, nullptr, snap, error)) { Check(false, "snapshot", error); return {}; }
		const auto* f = Find(snap, name);
		return f ? *f : SceneSimulationStatus();
	};
	const auto show = [](const SceneSimulationStatus& f) {
		return std::string(SceneSimulationStateName(f.state)) + " key " + f.expectedKey.substr(0, 8) + " frames " +
			std::to_string(f.framesAvailable) + "/" + std::to_string(f.framesTotal) + " " + f.error; };
	const std::uint64_t configured = job->SimulationGraph().ConfigureCount();
	SceneSimulationStatus f = look();
	Check(f.state == SceneSimulationState::Missing && f.notEvaluated && f.expectedKey.empty() &&
		f.error.find("too large to evaluate here") == 0 && f.error.find("81 vertices") != std::string::npos &&
		f.error.find("sim_bake works it out") != std::string::npos, "not baked: missing, with the reason", show(f));
	Check(CompleteConfiguration(f.configuration), "what it states is known all the same", f.configuration);
	f = look("lower");
	Check(f.notEvaluated && f.state == SceneSimulationState::Missing && f.error.find("reads flag, which is too large") == 0 &&
		!CompleteConfiguration(f.configuration), "what reads it is not evaluated either", show(f));
	Check(job->SimulationGraph().ConfigureCount() == configured, "and no solver was configured");

	BakeRequest request;
	request.simulations = {"flag"};
	std::vector<std::uint64_t> ids;
	const auto bake = [&](const char* what) {
		BakeJob j;
		if (!m.RequestBake(snap, request, ids, error) || ids.size() != 1) { Check(false, what, error); return j; }
		j = WaitJob(m, ids[0], 30);
		return j;
	};
	// The document has an unsaved edit: the worker is given no key, and refuses all the same.
	s.job->ApplyCstParamEdit("flag", "", "substeps", 0, "5");
	look();
	BakeJob j = bake("an unsaved edit: queued (what it states is known)");
	Check(snap.unsavedChanges && j.state == BakeJobState::Failed && j.lastError.find(kWorkerSceneMismatch) != std::string::npos &&
		j.lastError.find("another configuration") != std::string::npos && !fs::exists(cache),
		"MONEY: without a key the worker still refuses a file that states something else, before it writes", Describe(j));
	{
		// An upstream neither baked nor known: save first, as for any unknown key.
		BakeRequest lower;
		lower.simulations = {"lower"};
		Check(!m.RequestBake(snap, lower, ids, error) && error.find("save the scene first") != std::string::npos,
			"unsaved, and what it states is not known completely: save first", error);
	}
	s.job->ApplyCstParamEdit("flag", "", "substeps", 0, "4");
	look();
	j = bake("the bake");
	Check(j.state == BakeJobState::Finished && j.framesWritten == 4, "it bakes in the worker", Describe(j));
	f = look();
	Check(f.state == SceneSimulationState::Complete && !f.notEvaluated && !f.expectedKey.empty() && f.expectedKey == f.cacheKey &&
		f.framesAvailable == 4 && f.framesTotal == 4 && f.error.empty(), "MONEY: and is recognised as current", show(f));
	{
		const BakeSceneSnapshot full = Snapshot(scene);
		Check(Find(full, "flag") && Find(full, "flag")->expectedKey == f.expectedKey, "with the key a configured solver gives");
	}
	Check(job->SimulationGraph().ConfigureCount() == configured, "still without configuring it");
	f = look("lower");
	Check(f.error.find("too large to evaluate here") == 0, "what reads it has only its own size left", show(f));

	// Another configuration is never taken for it.
	s.job->ApplyCstParamEdit("flag", "", "substeps", 0, "5");
	f = look();
	Check(f.state == SceneSimulationState::Unchecked && f.notEvaluated && f.expectedKey.empty() && !f.cacheKey.empty() &&
		f.framesAvailable == 4 && f.framesTotal == 4 && f.error.find("too large") == 0,
		"MONEY: after an edit the cache is `unchecked`, with its frames and the reason", show(f));
	s.job->ApplyCstParamEdit("flag", "", "substeps", 0, "4");

	// A cache without the record (an older bake): the worker says it is current, and writes the record.
	std::error_code ec;
	Check(fs::remove(cache/"rise-sim.scene.cbor", ec), "the bake left its record");
	Check(look().state == SceneSimulationState::Unchecked, "without it: unchecked");
	const auto sealed = Sealed(cache);
	j = bake("a bake of a cache that is current");
	Check(j.state == BakeJobState::Finished && Sealed(cache) == sealed, "the worker finds it up to date", Describe(j));
	Check(look().state == SceneSimulationState::Complete, "and it is recognised again", show(look()));

	{
		// Only what a scene input holds changed: the two digests in the refusal are that part's, and differ.
		const fs::path other = dir/"ball.RISEscene";
		WriteText(other, std::string(Header) + Camera() + "sphere_geometry\n{\n\tname\tball\n\tradius\t0.1\n}\n\n"
			"standard_object\n{\n\tname\tball_obj\n\tgeometry\tball\n\tposition\t0 0.3 0\n}\n\n" +
			Cloth("over", 4, "\tcollider_object\tball_obj\n") + Consumer("geo_over", "over.surface"));
		Scene t;
		Check(Load(other, t), "load the collider scene");
		Job* tj = dynamic_cast<Job*>(t.job);
		if (tj) tj->SimulationGraph().ForTest_SetInteractiveLimits(0, 0);
		t.job->ApplyCstParamEdit("ball", "", "radius", 0, "0.11");
		BakeSceneSnapshot s2;
		BakeRequest over;
		over.simulations = {"over"};
		Check(Agent::AgentSimulationSnapshot(*t.job, nullptr, s2, error) && m.RequestBake(s2, over, ids, error) && ids.size() == 1, "its bake is queued", error);
		const BakeJob k = ids.empty() ? BakeJob() : WaitJob(m, ids[0], 30);
		const auto a = k.lastError.find("other contents ("), b = k.lastError.find("the loaded document (");
		Check(k.state == BakeJobState::Failed && a != std::string::npos && b != std::string::npos &&
			k.lastError.substr(a + 16, 12) != k.lastError.substr(b + 21, 12), "a changed scene input is named, with two different digests", k.lastError);
	}

	// A record that lies about another cache's key vouches for nothing.
	Check(WriteSceneConfigurationRecord(cache, look().configuration, std::string(64, '0'), error), "a record of another key", error);
	Check(look().state == SceneSimulationState::Unchecked, "does not vouch for this cache", show(look()));
	// Resume asks the worker, which has nothing to do.
	std::uint64_t id = 0;
	Check(m.Resume(snap, "flag", id, error), "resume of an unchecked cache is the worker's to decide", error);
	Check(WaitJob(m, id, 30).state == BakeJobState::Finished && Sealed(cache) == sealed, "and leaves a complete one alone");
	TrackJobs(m);
}

// ---------------------------------------------------------------- V

using Agent::JsonValue;

JsonValue Call(Agent::AgentRpcDispatcher& rpc, const std::string& method, const JsonValue& params, bool* rpcError = nullptr)
{
	static double id = 1000;
	JsonValue req = JsonValue::MakeObject();
	req.set("jsonrpc", JsonValue::MakeString("2.0"));
	req.set("id", JsonValue::MakeNumber(++id));
	req.set("method", JsonValue::MakeString(method));
	req.set("params", params);
	JsonValue env;
	std::string error;
	Agent::JsonParse(rpc.HandleLine(Agent::JsonSerialize(req)), env, error);
	if (rpcError) *rpcError = env.has("error");
	return env.has("error") ? env.get("error") : env.get("result");
}

JsonValue Obj(std::initializer_list<std::pair<const char*, JsonValue>> members)
{
	JsonValue o = JsonValue::MakeObject();
	for (const auto& m : members) o.set(m.first, m.second);
	return o;
}

std::string State(const JsonValue& list, const std::string& name)
{
	const JsonValue& sims = list.get("simulations");
	for (std::size_t i = 0; i < sims.size(); ++i)
		if (sims.at(i).get("name").asString() == name) return sims.at(i).get("state").asString();
	return "?";
}

void TestAgentVerbs(const fs::path& root)
{
	std::printf("V: agent verbs end to end\n");
	SimulationBakeManager::Instance().SetSettings(Settings(root));
	const fs::path dir = PrivateDir(root, "agent");
	const fs::path scene = dir/"flag.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 6, "") + Consumer("geo_flag", "flag.surface") +
		Cloth("slow", 12, Pace(80), "0.6 1 0.5") + Consumer("geo_slow", "slow.surface"));
	std::unique_ptr<Agent::AgentSession> session = Agent::AgentSession::LoadFromFile(scene.string());
	Check(session != nullptr, "the agent session loads the scene");
	if (!session) return;
	Agent::AgentRpcDispatcher rpc(std::move(session), Agent::AgentAutonomy::Commit);
	using J = JsonValue;
	JsonValue list = Call(rpc, "sim_list", J::MakeObject());
	Check(list.get("ok").asBool() && list.get("simulations").size() == 2 && State(list, "flag") == "missing" &&
		!list.get("liveSupported").asBool() && !list.get("unsavedChanges").asBool(), "sim_list: two missing simulations, headless",
		Agent::JsonSerialize(list));
	JsonValue bake = Call(rpc, "sim_bake", Obj({{"simulation", J::MakeString("flag")}}));
	Check(bake.get("ok").asBool() && bake.get("jobId").asNumber() > 0, "sim_bake returns a job id", Agent::JsonSerialize(bake));
	const double flagJob = bake.get("jobId").asNumber();
	JsonValue wait;
	for (int i = 0; i < 6; ++i) {
		wait = Call(rpc, "sim_wait", Obj({{"jobId", J::MakeNumber(flagJob)}, {"timeoutMs", J::MakeNumber(10000)}}));
		if (wait.get("completed").asBool()) break;
	}
	Check(wait.get("completed").asBool() && wait.get("job").get("state").asString() == "finished" &&
		wait.get("job").get("framesWritten").asNumber() == 6, "sim_wait: finished, 6 frames", Agent::JsonSerialize(wait));
	JsonValue status = Call(rpc, "sim_status", Obj({{"jobId", J::MakeNumber(flagJob)}}));
	Check(status.get("found").asBool() && status.get("job").get("state").asString() == "finished" &&
		status.get("job").get("progress").asNumber() == 1.0, "sim_status: finished", Agent::JsonSerialize(status));
	list = Call(rpc, "sim_list", J::MakeObject());
	{
		const JsonValue& sims = list.get("simulations");
		bool ok = false;
		for (std::size_t i = 0; i < sims.size(); ++i)
			if (sims.at(i).get("name").asString() == "flag")
				ok = sims.at(i).get("state").asString() == "complete" && sims.at(i).get("keyStatus").asString() == "current" &&
					sims.at(i).get("job").get("state").asString() == "finished";
		Check(ok, "sim_list: flag complete, key current, its job finished", Agent::JsonSerialize(list));
	}
	// Cancel mid-bake, then resume through sim_bake.
	bake = Call(rpc, "sim_bake", Obj({{"simulation", J::MakeString("slow")}}));
	const double slowJob = bake.get("jobId").asNumber();
	Check(bake.get("ok").asBool() && slowJob > 0, "sim_bake slow", Agent::JsonSerialize(bake));
	Check(WaitFor([&] {
		status = Call(rpc, "sim_status", Obj({{"jobId", J::MakeNumber(slowJob)}}));
		return status.get("job").get("framesWritten").asNumber() >= 2;
	}, 20), "the slow bake writes frames", Agent::JsonSerialize(status));
	{
		wait = Call(rpc, "sim_wait", Obj({{"jobId", J::MakeNumber(slowJob)}, {"timeoutMs", J::MakeNumber(-5)}}));
		Check(!wait.get("completed").asBool() && wait.get("found").asBool(), "sim_wait timeoutMs clamps to 0 (a poll)");
	}
	JsonValue cancel = Call(rpc, "sim_cancel", Obj({{"jobId", J::MakeNumber(slowJob)}}));
	Check(cancel.get("cancelled").asBool(), "sim_cancel accepted", Agent::JsonSerialize(cancel));
	for (int i = 0; i < 3; ++i) {
		wait = Call(rpc, "sim_wait", Obj({{"jobId", J::MakeNumber(slowJob)}, {"timeoutMs", J::MakeNumber(10000)}}));
		if (wait.get("completed").asBool()) break;
	}
	Check(wait.get("job").get("state").asString() == "stopped" && wait.get("job").get("resumable").asBool() &&
		wait.get("job").get("framesWritten").asNumber() < 12, "cancelled mid-bake: stopped, resumable", Agent::JsonSerialize(wait));
	list = Call(rpc, "sim_list", J::MakeObject());
	Check(State(list, "slow") == "partial", "sim_list: slow is partial");
	bake = Call(rpc, "sim_bake", Obj({{"simulation", J::MakeString("slow")}}));
	const double resumeJob = bake.get("jobId").asNumber();
	Check(bake.get("ok").asBool() && resumeJob > slowJob, "sim_bake continues the partial cache", Agent::JsonSerialize(bake));
	for (int i = 0; i < 6; ++i) {
		wait = Call(rpc, "sim_wait", Obj({{"jobId", J::MakeNumber(resumeJob)}, {"timeoutMs", J::MakeNumber(10000)}}));
		if (wait.get("completed").asBool()) break;
	}
	Check(wait.get("job").get("state").asString() == "finished" && wait.get("job").get("framesWritten").asNumber() == 12,
		"the resumed bake finishes", Agent::JsonSerialize(wait));
	list = Call(rpc, "sim_list", J::MakeObject());
	Check(State(list, "slow") == "complete", "sim_list: slow complete");
	// Params, live verbs headless, unknown names.
	bool rpcError = false;
	Call(rpc, "sim_bake", J::MakeObject(), &rpcError);
	Check(rpcError, "sim_bake without simulation or all is an invalid-params error");
	Call(rpc, "sim_wait", J::MakeObject(), &rpcError);
	Check(rpcError, "sim_wait needs a jobId");
	JsonValue unknown = Call(rpc, "sim_bake", Obj({{"simulation", J::MakeString("nope")}}));
	Check(!unknown.get("ok").asBool() && unknown.get("message").asString().find("no simulation named") != std::string::npos,
		"an unknown simulation is an ok:false refusal", Agent::JsonSerialize(unknown));
	JsonValue live = Call(rpc, "sim_live_start", Obj({{"simulation", J::MakeString("flag")}}));
	Check(!live.get("ok").asBool() && live.has("supported") && !live.get("supported").asBool(),
		"sim_live_start headless: supported false", Agent::JsonSerialize(live));
	JsonValue seek = Call(rpc, "sim_seek", Obj({{"time", J::MakeNumber(0.1)}}));
	Check(!seek.get("supported").asBool(), "sim_seek headless: supported false");
	status = Call(rpc, "sim_status", J::MakeObject());
	Check(status.get("jobs").size() >= 3, "sim_status without a jobId lists the scene's jobs");
	// GUI status pass (2026-11-26): evidence, couplings, cache locations, parameter schema and a validated edit.
	{
		list = Call(rpc, "sim_list", J::MakeObject());
		const JsonValue& flagRow = list.get("simulations").at(0);
		Check(flagRow.has("evidenceScope") && flagRow.has("evidenceCases") && flagRow.has("fidelityLimit") &&
			flagRow.get("connections").isArray() && flagRow.get("meshConsumers").size() == 1 &&
			flagRow.get("meshConsumers").at(0).asString() == "geo_flag",
			"sim_list: evidence fields, connections and the mesh consumer are present", Agent::JsonSerialize(flagRow));
		const std::string label = flagRow.get("fidelity").asString();
		Check((label == "preview" || label == "predictive") && !flagRow.get("evidenceScope").asString().empty() &&
			(label == "predictive" || !flagRow.get("fidelityLimit").asString().empty()),
			"sim_list: a baked cloth carries its label with the sentence it covers (and why not predictive when preview)",
			Agent::JsonSerialize(flagRow));

		JsonValue cache = Call(rpc, "sim_cache", J::MakeObject(), &rpcError);
		bool cacheOk = !rpcError && cache.get("ok").asBool() && cache.get("simulations").size() == 2 &&
			!cache.get("cacheBase").asString().empty() && cache.get("trustedRoots").isArray();
		if (cacheOk) {
			const JsonValue& row = cache.get("simulations").at(0);
			cacheOk = row.get("cacheDir").asString() == (dir/"caches"/"flag").string() && row.get("exists").asBool() &&
				row.has("accepted") && row.has("defaultLocation") && !row.get("defaultLocation").asBool();
		}
		Check(cacheOk, "sim_cache: base, trusted roots and each simulation's directory, existence and acceptance", Agent::JsonSerialize(cache));

		JsonValue get = Call(rpc, "sim_param_get", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("substeps")}}), &rpcError);
		bool getOk = !rpcError && get.get("ok").asBool() && get.get("solver").asString() == "cloth.shell" &&
			get.get("parameters").size() == 1;
		if (getOk) {
			const JsonValue& p = get.get("parameters").at(0);
			getOk = p.get("type").asString() == "count" && p.get("set").asBool() && p.get("value").asString() == "4" &&
				p.get("minimum").asNumber() == 1 && p.get("default").asString() == "8" && p.get("keyed").asBool();
		}
		Check(getOk, "sim_param_get: substeps with its schema (count, range, default 8) and the chunk's value 4", Agent::JsonSerialize(get));
		get = Call(rpc, "sim_param_get", Obj({{"simulation", J::MakeString("flag")}}), &rpcError);
		bool pins = false;
		for (std::size_t i = 0; !rpcError && i < get.get("chunkFields").size(); ++i)
			if (get.get("chunkFields").at(i).get("name").asString() == "pin") pins = get.get("chunkFields").at(i).get("occurrences").size() == 2;
		Check(!rpcError && get.get("parameters").size() > 10 && pins, "sim_param_get: every parameter, and the pin field with its two occurrences");
		get = Call(rpc, "sim_param_get", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("nope")}}), &rpcError);
		Check(!rpcError && !get.get("ok").asBool() && get.get("message").asString().find("it has:") != std::string::npos,
			"sim_param_get: an unknown parameter is refused with the names that exist", Agent::JsonSerialize(get));
		get = Call(rpc, "sim_param_get", Obj({{"simulation", J::MakeString("ghost")}}), &rpcError);
		Check(!rpcError && !get.get("ok").asBool() && get.get("message").asString().find("simulations: flag, slow") != std::string::npos,
			"sim_param_get: an unknown simulation names the ones that exist", Agent::JsonSerialize(get));

		// Refusals leave the document alone.
		JsonValue set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("substeps")},
			{"value", J::MakeString("0")}}), &rpcError);
		Check(!rpcError && !set.get("applied").asBool() && !set.get("validated").asBool() &&
			set.get("message").asString().find("count in [1, 100000]") != std::string::npos,
			"sim_param_set: a value below the schema's range is refused, naming the range", Agent::JsonSerialize(set));
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("substeps")},
			{"value", J::MakeString("many")}}), &rpcError);
		Check(!rpcError && !set.get("applied").asBool() && !set.get("validated").asBool(), "sim_param_set: a non-number for a count is refused", Agent::JsonSerialize(set));
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("not_a_parameter")},
			{"value", J::MakeString("1")}}), &rpcError);
		Check(!rpcError && !set.get("applied").asBool() && set.get("message").asString().find("has no parameter") != std::string::npos,
			"sim_param_set: an unknown parameter is refused", Agent::JsonSerialize(set));
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("pin")},
			{"value", J::MakeString("u0v1")}, {"occurrence", J::MakeNumber(7)}}), &rpcError);
		Check(!rpcError && !set.get("applied").asBool() && set.get("message").asString().find("does not exist") != std::string::npos,
			"sim_param_set: an occurrence that does not exist is refused", Agent::JsonSerialize(set));
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}}), &rpcError);
		Check(rpcError, "sim_param_set without param and value is an invalid-params error");
		list = Call(rpc, "sim_list", J::MakeObject());
		Check(State(list, "flag") == "complete" && !list.get("unsavedChanges").asBool(), "refused edits changed nothing: flag still complete");

		// A valid edit: applied through propose_patch, the cache goes stale with the reason, no bake starts.
		JsonValue before = Call(rpc, "sim_status", J::MakeObject());
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("substeps")},
			{"value", J::MakeNumber(6)}}), &rpcError);
		Check(!rpcError && set.get("applied").asBool() && set.get("validated").asBool() && set.get("status").asString() == "applied",
			"sim_param_set: substeps 6 is applied", Agent::JsonSerialize(set));
		list = Call(rpc, "sim_list", J::MakeObject());
		Check(State(list, "flag") == "stale" && list.get("unsavedChanges").asBool() &&
			list.get("simulations").at(0).get("staleReason").asString() == "parameters changed (substeps)",
			"the edit marks the cache stale with its reason and the document dirty", Agent::JsonSerialize(list.get("simulations").at(0)));
		get = Call(rpc, "sim_param_get", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("substeps")}}));
		Check(get.get("parameters").at(0).get("value").asString() == "6", "sim_param_get reads the edited value");
		JsonValue after = Call(rpc, "sim_status", J::MakeObject());
		Check(after.get("jobs").size() == before.get("jobs").size(), "the edit started no bake");
		// An occurrence edit of a repeatable field, then the way back to the original value.
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("pin")},
			{"value", J::MakeString("u0v1")}, {"occurrence", J::MakeNumber(1)}}), &rpcError);
		Check(!rpcError && set.get("applied").asBool(), "sim_param_set: pin occurrence 1 is applied", Agent::JsonSerialize(set));
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("pin")},
			{"value", J::MakeString("u1v0")}, {"occurrence", J::MakeNumber(1)}}), &rpcError);
		set = Call(rpc, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("substeps")},
			{"value", J::MakeString("4")}}), &rpcError);
		list = Call(rpc, "sim_list", J::MakeObject());
		Check(State(list, "flag") == "complete", "editing back to the original values makes the cache current again", Agent::JsonSerialize(list.get("simulations").at(0)));
	}
	// Read autonomy: the reads work, a bake is refused.
	{
		std::unique_ptr<Agent::AgentSession> readOnly = Agent::AgentSession::LoadFromFile(scene.string());
		Agent::AgentRpcDispatcher reader(std::move(readOnly), Agent::AgentAutonomy::Read);
		JsonValue r = Call(reader, "sim_list", J::MakeObject(), &rpcError);
		Check(!rpcError && r.get("ok").asBool(), "sim_list works under read autonomy");
		r = Call(reader, "sim_bake", Obj({{"simulation", J::MakeString("flag")}}), &rpcError);
		Check(rpcError && r.get("code").asNumber() == -32011, "sim_bake is refused under read autonomy", Agent::JsonSerialize(r));
		r = Call(reader, "sim_param_get", Obj({{"simulation", J::MakeString("flag")}}), &rpcError);
		Check(!rpcError && r.get("ok").asBool(), "sim_param_get and sim_cache work under read autonomy");
		r = Call(reader, "sim_cache", J::MakeObject(), &rpcError);
		Check(!rpcError && r.get("ok").asBool(), "sim_cache works under read autonomy");
		r = Call(reader, "sim_param_set", Obj({{"simulation", J::MakeString("flag")}, {"param", J::MakeString("substeps")},
			{"value", J::MakeString("5")}}), &rpcError);
		Check(rpcError && r.get("code").asNumber() == -32011, "sim_param_set is refused under read autonomy", Agent::JsonSerialize(r));
	}
	TrackJobs(SimulationBakeManager::Instance());
}

// ---------------------------------------------------------------- H

// Calls one MCP tool and returns its JSON result (the first text block).
JsonValue Tool(Agent::AgentMcpAdapter& mcp, const std::string& name, const JsonValue& args)
{
	static double id = 9000;
	JsonValue params = Obj({{"name", JsonValue::MakeString(name)}, {"arguments", args}});
	JsonValue req = Obj({{"jsonrpc", JsonValue::MakeString("2.0")}, {"id", JsonValue::MakeNumber(++id)},
		{"method", JsonValue::MakeString("tools/call")}, {"params", params}});
	JsonValue env, out;
	std::string error;
	Agent::JsonParse(mcp.HandleLine(Agent::JsonSerialize(req)), env, error);
	if (env.has("error")) return env;
	const JsonValue& content = env.get("result").get("content");
	if (content.size() == 0 || !Agent::JsonParse(content.at(0).get("text").asString(), out, error)) return env;
	return out;
}

std::unique_ptr<Agent::AgentMcpAdapter> External(const fs::path& scene, const char* label, Agent::McpSessionClass cls,
	bool untitled = false)
{
	std::unique_ptr<Agent::AgentSession> session = Agent::AgentSession::LoadFromFile(scene.string());
	if (!session) { Check(false, "the external session loads " + scene.string()); return nullptr; }
	session->SetSessionLabel(label);
	if (untitled) session->SetDeclaredScenePath("");
	return std::unique_ptr<Agent::AgentMcpAdapter>(
		new Agent::AgentMcpAdapter(std::move(session), Agent::AgentAutonomy::Commit, cls));
}

std::string Without(std::string text, const std::string& line)
{
	const auto at = text.find(line);
	if (at != std::string::npos) text.erase(at, line.size());
	return text;
}

void TestExternalBakes(const fs::path& root)
{
	std::printf("H: external sessions: where they bake, whose bakes they stop, revoke\n");
	using J = JsonValue;
	SimulationBakeManager& m = SimulationBakeManager::Instance();
	m.SetSettings(Settings(root));
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "external"));
	const fs::path outside = fs::weakly_canonical(PrivateDir(root, "external-outside"));
	const std::string caches = (dir/"caches").string() + "/";
	const fs::path scene = dir/"ext.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("in", 3, "") +
		Cloth("out", 3, "\tcache\t" + (outside/"out").string() + "\n", "0.6 1 0.5") +
		Without(Cloth("none", 3, "", "1.7 1 0.5"), "\tcache\tcaches/none\n") +
		Cloth("upper", 3, "\tcache\t" + (outside/"upper").string() + "\n", "2.8 1 0.5") + Consumer("geo_upper", "upper.surface") +
		Cloth("lower", 3, "\tcollider_object\tobj_geo_upper\n", "2.8 1.4 0.5"));
	std::string error;
	std::vector<std::uint64_t> ids;

	// Where: only strictly inside <root>/caches/, judged on the directory the cache RESOLVED to.
	{
		auto mcp = External(scene, "harness:claude-code#1", Agent::McpSessionClass::Headless);
		if (!mcp) return;
		for (const char* bad : {"out", "none", "lower"}) {
			const JsonValue r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString(bad)}}));
			Check(r.has("ok") && !r.get("ok").asBool() && r.get("message").asString().find("only inside " + caches) != std::string::npos,
				std::string("external sim_bake of `") + bad + "` is refused, naming <root>/caches/", Agent::JsonSerialize(r));
		}
		Check(Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("lower")}})).get("message").asString().find("`upper`") != std::string::npos,
			"the refusal of `lower` names the upstream that would bake outside");
		JsonValue r = Tool(*mcp, "sim_bake", Obj({{"all", J::MakeBool(true)}}));
		Check(!r.get("ok").asBool() && m.Jobs(SimulationBakeManager::SceneKey(scene)).empty(),
			"a refused `all` queues nothing at all", Agent::JsonSerialize(r));
		Check(!fs::exists(outside/"out") && !fs::exists(outside/"upper") && !fs::exists(dir/"caches"), "and nothing was written");

		// What: the saved file.  Unsaved edits are refused, save_scene clears it.
		r = Tool(*mcp, "sim_param_set", Obj({{"simulation", J::MakeString("in")}, {"param", J::MakeString("substeps")}, {"value", J::MakeNumber(5)}}));
		Check(r.get("applied").asBool(), "the harness edits a solver parameter", Agent::JsonSerialize(r));
		r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("in")}}));
		Check(r.has("ok") && !r.get("ok").asBool() && r.get("message").asString().find("save_scene") != std::string::npos &&
			!fs::exists(dir/"caches"), "an external sim_bake with unsaved edits is refused at once: save_scene first", Agent::JsonSerialize(r));
		r = Tool(*mcp, "save_scene", J::MakeObject());
		Check(r.get("status").asString() == "saved", "save_scene", Agent::JsonSerialize(r));
		r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("in")}}));
		Check(r.get("ok").asBool() && SimulationBakeManager::SceneKey(r.get("scene").asString()) == scene.string(),
			"saved: the bake is accepted and names the file it runs from", Agent::JsonSerialize(r));
		const BakeJob j = WaitJob(m, static_cast<std::uint64_t>(r.get("jobId").asNumber()), 30);
		Check(j.state == BakeJobState::Finished && j.requester == "harness:claude-code#1" && fs::exists(dir/"caches"/"in"/"manifest.cbor"),
			"it finishes under <root>/caches/, labelled with the session", Describe(j) + " requester " + j.requester);
	}
	{
		auto mcp = External(scene, "harness:claude-code#2", Agent::McpSessionClass::GuiFull, /*untitled=*/true);
		if (!mcp) return;
		const JsonValue r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("in")}, {"force", J::MakeBool(true)}}));
		Check(r.has("ok") && !r.get("ok").asBool() && r.get("message").asString().find("no project root") != std::string::npos &&
			r.get("message").asString().find("<project root>/caches/") != std::string::npos,
			"an untitled scene (declared \"\") has no root: sim_bake is refused", Agent::JsonSerialize(r));
	}
	{
		// A group's worker writes its members' caches: each one is asked about (a hand-made snapshot; nothing starts).
		BakeSceneSnapshot s;
		s.scene = scene;
		SceneSimulationStatus member, group;
		member.name = "member"; member.keyword = "cloth_simulation"; member.solverId = "cloth.shell"; member.cacheDir = outside/"member";
		group.name = "grp"; group.keyword = kSimulationGroupKeyword; group.cacheDir = dir/"caches"/"grp"; group.upstream = {"member"};
		s.simulations = {member, group};
		BakeRequest request;
		request.simulations = {"member"};
		request.admit = [](const SceneSimulationStatus& x) { return x.name == "member" ? std::string("no: member") : std::string(); };
		Check(!m.RequestBake(s, request, ids, error) && error == "no: member", "a group member's cache is judged too", error);
	}

	// Whose: the user's bake and a harness's, both running.
	const fs::path two = dir/"two.RISEscene";
	WriteText(two, std::string(Header) + Camera() + Cloth("mine", 60, Pace(80)) + Cloth("theirs", 60, Pace(80), "0.6 1 0.5"));
	const std::string twoKey = SimulationBakeManager::SceneKey(two);
	auto userBake = [&](const char* name) {
		BakeRequest request;
		request.simulations = {name};
		Check(m.RequestBake(Snapshot(two), request, ids, error) && ids.size() == 1, std::string("the user bakes ") + name, error);
		return ids.empty() ? std::uint64_t(0) : ids[0];
	};
	auto running = [&](std::uint64_t id) {
		BakeJob j;
		const bool ok = WaitFor([&] { return m.Job(id, j) && j.state == BakeJobState::Running && j.framesWritten >= 1; }, 20);
		TrackJobs(m);
		return ok;
	};
	{
		auto mcp = External(two, "harness:claude-code#3", Agent::McpSessionClass::GuiFull);
		if (!mcp) return;
		const std::uint64_t user = userBake("theirs");
		JsonValue r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("mine")}}));
		const std::uint64_t mine = static_cast<std::uint64_t>(r.get("jobId").asNumber());
		Check(r.get("ok").asBool() && running(user) && running(mine), "a user bake and a harness bake run", Agent::JsonSerialize(r));
		for (const bool kill : {false, true}) {
			r = Tool(*mcp, "sim_cancel", Obj({{"jobId", J::MakeNumber(static_cast<double>(user))}, {"kill", J::MakeBool(kill)}}));
			Check(r.has("cancelled") && !r.get("cancelled").asBool() && !r.get("found").asBool() && !r.has("job"),
				"GuiFull sim_cancel refuses the user's job id like an unknown one", Agent::JsonSerialize(r));
		}
		r = Tool(*mcp, "sim_cancel", Obj({{"simulation", J::MakeString("theirs")}}));
		Check(r.has("cancelled") && !r.get("cancelled").asBool() && !r.get("found").asBool(), "... and by simulation name", Agent::JsonSerialize(r));
		r = Tool(*mcp, "sim_cancel", Obj({{"jobId", J::MakeNumber(1e9)}}));
		Check(r.has("cancelled") && !r.get("cancelled").asBool() && !r.get("found").asBool(), "... and an unknown id", Agent::JsonSerialize(r));
		r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("theirs")}}));
		BakeJob j;
		Check(r.get("ok").asBool() && static_cast<std::uint64_t>(r.get("jobId").asNumber()) == user && m.Job(user, j) && j.requester.empty(),
			"asking for a simulation the user is baking joins that job and does not take it over", Agent::JsonSerialize(r));
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		Check(m.Job(user, j) && j.state == BakeJobState::Running, "the user's bake is untouched", Describe(j));
		r = Tool(*mcp, "sim_cancel", Obj({{"jobId", J::MakeNumber(static_cast<double>(mine))}}));
		Check(r.get("cancelled").asBool() && r.get("found").asBool(), "it stops its own", Agent::JsonSerialize(r));
		j = WaitJob(m, mine, 20);
		Check(j.state == BakeJobState::Stopped && j.resumable, "its own bake is stopped, resumable", Describe(j));

		// Revoke: exactly the labelled ones.
		r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("mine")}}));
		const std::uint64_t again = static_cast<std::uint64_t>(r.get("jobId").asNumber());
		Check(r.get("ok").asBool() && again > mine && running(again), "the harness resumes it", Agent::JsonSerialize(r));
		Check(m.CancelByRequesterPrefix("") == 0, "an empty prefix names nobody");
		Check(m.CancelByRequesterPrefix("harness:") == 1, "revoke finds the one harness bake");
		j = WaitJob(m, again, 20);
		Check(j.state == BakeJobState::Stopped && j.resumable, "revoke stops the harness bake at a checkpoint", Describe(j));
		Check(m.Job(user, j) && j.state == BakeJobState::Running, "revoke leaves the user's bake running", Describe(j));

		// The user asks for a bake a harness started: it is the user's from then on.
		r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("mine")}}));
		const std::uint64_t shared = static_cast<std::uint64_t>(r.get("jobId").asNumber());
		Check(running(shared) && userBake("mine") == shared, "the user's request joins the running harness bake");
		r = Tool(*mcp, "sim_cancel", Obj({{"jobId", J::MakeNumber(static_cast<double>(shared))}}));
		Check(r.has("cancelled") && !r.get("cancelled").asBool(), "the harness can no longer cancel a bake the user joined", Agent::JsonSerialize(r));
		Check(m.CancelByRequesterPrefix("harness:") == 0, "a revoke no longer names it");
		m.Job(shared, j);
		Check(j.state == BakeJobState::Running && j.requester.empty(), "and it keeps running, as the user's", Describe(j));
		for (const std::uint64_t id : {shared, user}) { m.Stop(id, true, error); WaitJob(m, id, 20); }
	}
	{
		// A revoke just after the spawn: the worker has no cache directory for a stop file yet.
		fs::remove_all(dir/"caches"/"mine");
		BakeManagerSettings slowPoll = Settings(root);
		slowPoll.pollMilliseconds = 5000;   // only PollNow drives it
		SimulationBakeManager own(slowPoll);
		BakeRequest request;
		request.simulations = {"mine"};
		request.requester = "harness:x#1";
		request.admit = [](const SceneSimulationStatus&) { return std::string(); };
		Check(own.RequestBake(Snapshot(two), request, ids, error) && ids.size() == 1, "queue a harness bake", error);
		BakeJob j;
		Check(!ids.empty() && WaitFor([&] { own.Job(ids[0], j); if (j.pid == 0) own.PollNow(); own.Job(ids[0], j); return j.pid != 0; }, 10),
			"its worker is spawned", Describe(j));
		const bool noDirectory = !fs::exists(dir/"caches"/"mine");
		Check(own.CancelByRequesterPrefix("harness:") == 1 && own.Job(ids[0], j) &&
			(j.state == BakeJobState::Stopping || BakeJobTerminal(j.state)),
			std::string("a revoke reaches a worker that is still starting (cache directory ") + (noDirectory ? "absent)" : "present)"), Describe(j));
		WaitFor([&] { own.PollNow(); return own.Job(ids[0], j) && BakeJobTerminal(j.state); }, 20);
		TrackJobs(own);
		Check(j.state == BakeJobState::Stopped, "and it ends stopped", Describe(j));
	}
	{
		// The file's `cache` moves while the accepted job waits in the queue: the key does not cover it.
		const fs::path moved = dir/"moved.RISEscene";
		const std::string before = std::string(Header) + Camera() + Cloth("flag", 3, "\tcache\tcaches/moved\n");
		WriteText(moved, before);
		BakeManagerSettings one = Settings(root);
		one.maxCpuBakes = 1;
		SimulationBakeManager own(one);
		BakeRequest block;
		block.simulations = {"theirs"};
		std::vector<std::uint64_t> blocker;
		Check(own.RequestBake(Snapshot(two), block, blocker, error) && blocker.size() == 1 &&
			WaitFor([&] { BakeJob b; return own.Job(blocker[0], b) && b.state == BakeJobState::Running; }, 20), "a bake holds the CPU slot", error);
		TrackJobs(own);
		BakeRequest request;
		request.simulations = {"flag"};
		request.requester = "harness:x#2";
		request.admit = [](const SceneSimulationStatus&) { return std::string(); };
		Check(own.RequestBake(Snapshot(moved), request, ids, error) && ids.size() == 1, "the harness bake is queued", error);
		const BakeSceneSnapshot was = Snapshot(moved);
		WriteText(moved, std::string(Header) + Camera() + Cloth("flag", 3, "\tcache\t" + (outside/"moved").string() + "\n"));
		const BakeSceneSnapshot now = Snapshot(moved);
		Check(Find(was, "flag")->expectedKey == Find(now, "flag")->expectedKey && !Find(now, "flag")->expectedKey.empty(),
			"(premise) the key does not cover the cache directory");
		if (!blocker.empty()) own.Stop(blocker[0], true, error);
		const BakeJob j = ids.empty() ? BakeJob() : WaitJob(own, ids[0], 30);
		Check(j.state == BakeJobState::Failed && j.lastError.find(kWorkerSceneMismatch) != std::string::npos && !fs::exists(outside/"moved"),
			"the worker refuses a file that now names another cache directory, and writes nothing there", Describe(j));
	}
	TrackJobs(m);
}

// ---------------------------------------------------------------- X (doc 93 P1 fix round)

// A worker that never stops when asked: ignores SIGINT/SIGTERM and the stop file, starts a helper in its
// process group, and records both pids in <cwd-independent> argv: `--stub-worker <pid file>`.
int StubWorker(const char* pidFile)
{
#ifndef _WIN32
	::signal(SIGINT, SIG_IGN);
	::signal(SIGTERM, SIG_IGN);
	// Both end by themselves: nothing this suite starts may outlive a failure of it.  The helper stays after
	// its parent for a while on purpose (a revoke must reach the whole group), never for long.
	const pid_t helper = ::fork();
	if (helper == 0) { for (int i = 0, orphan = 0; i < 600 && orphan < 100; ++i) { ::usleep(100000); if (::getppid() == 1) ++orphan; } ::_exit(0); }
	{ std::ofstream f(pidFile, std::ios::trunc); f << ::getpid() << " " << helper << "\n"; }
	for (int i = 0; i < 600; ++i) ::usleep(100000);
#else
	(void)pidFile;
#endif
	return 1;
}

std::string GroupOf(const std::string& name, std::initializer_list<const char*> members, const std::string& cache)
{
	std::string s = "simulation_group\n{\n\tname\t" + name + "\n\tcache\t" + cache + "\n";
	for (const char* m : members) s += std::string("\tmembers\t") + m + "\n";
	return s + "}\n\n";
}

int RunWorker(const std::vector<std::string>& args, std::string& log)
{
	std::ostringstream out, err;
	const int rc = WorkerMain(args, out, err);
	log = out.str() + err.str();
	return rc;
}

// A request as an external session makes it, with the location policy open: what the WORKER enforces is under test.
BakeRequest ConfinedRequest(const char* name, const char* label = "harness:x#1")
{
	BakeRequest r;
	r.simulations = {name};
	r.requester = label;
	r.admit = [](const SceneSimulationStatus&) { return std::string(); };
	return r;
}

void TestConfinement(const fs::path& root)
{
	std::printf("C: write confinement (the cache layer)\n");
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "confine"));
	const fs::path a = dir/"caches"/"a", b = dir/"caches"/"b";
	std::error_code ec;
	std::string error;
	for (const fs::path& d : {a, b}) { fs::create_directories(d, ec); fs::permissions(d, fs::perms::owner_all, fs::perm_options::replace, ec); }
	fs::permissions(dir/"caches", fs::perms::owner_all, fs::perm_options::replace, ec);
	const Bytes bytes{'x'};
	Check(ReplaceFileDurably(b, "before", bytes, error), "unconfined: any cache directory", error);
	{
		CacheWriteConfinement confinement({a});
		Check(ReplaceFileDurably(a, "file", bytes, error), "confined: the literal may be written", error);
		Check(!ReplaceFileDurably(b, "file", bytes, error) && !fs::exists(b/"file"), "confined: a sidecar elsewhere is refused", error);
		Check(!RemoveSidecarFile(b, "before", error) && fs::exists(b/"before"), "confined: a removal elsewhere is refused", error);
		DurableSidecarWriter writer;
		Check(!writer.Begin(b, "stream", error), "confined: a streamed sidecar elsewhere is refused", error);
		Check(!CheckCacheLocation(dir/"caches"/"new", true, error) && !fs::exists(dir/"caches"/"new"), "confined: no directory is created elsewhere", error);
		Check(!CheckCacheWriteAllowed(b, error) && CheckCacheWriteAllowed(a, error), "confined: the explicit check agrees");
#ifndef _WIN32
		// The same path, now leading elsewhere through a link in its middle.
		fs::rename(dir/"caches", dir/"moved", ec);
		fs::create_directory_symlink(dir/"moved", dir/"caches", ec);
		Check(!ec && !ReplaceFileDurably(a, "late", bytes, error) && !fs::exists(dir/"moved"/"a"/"late"),
			"confined: a path that resolves elsewhere is refused though it spells the literal", error);
		fs::remove(dir/"caches", ec);
		fs::rename(dir/"moved", dir/"caches", ec);
		// The anchor: what is removed by relative name is inside the directory that was checked.
		fs::create_directories(a/"side", ec);
		fs::create_directories(dir/"victim"/"side", ec);
		const fs::path cwd = fs::current_path(ec);
		{
			CacheDirectoryAnchor anchor;
			Check(anchor.Enter(a, error) && anchor.Base().empty(), "confined: the anchor enters", error);
			fs::rename(a, dir/"a-was", ec);
			fs::create_directory_symlink(dir/"victim", a, ec);
			fs::remove_all(anchor.Base()/"side", ec);
		}
		Check(fs::exists(dir/"victim"/"side") && !fs::exists(dir/"a-was"/"side") && fs::current_path(ec) == cwd,
			"a swap under an anchored removal does not redirect it, and the working directory is restored");
#endif
	}
	Check(ReplaceFileDurably(b, "after", bytes, error) && !CacheWritesConfined(), "the confinement ends with its object", error);
}

void TestEscapes(const fs::path& root)
{
	std::printf("X: what a scene file may not do to a queued or running external bake\n");
	using J = JsonValue;
	SimulationBakeManager::Instance().SetSettings(Settings(root));
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "escape"));
	const fs::path outside = fs::weakly_canonical(PrivateDir(root, "escape-outside"));
	std::string error, log;
	std::error_code ec;
	std::vector<std::uint64_t> ids;
	BakeManagerSettings one = Settings(root);
	one.maxCpuBakes = 1;
	const fs::path blockScene = dir/"block.RISEscene";
	WriteText(blockScene, std::string(Header) + Camera() + Cloth("block", 200, Pace(50)));
	// Queues `request` behind a running bake, lets `change` happen, frees the slot and returns the job's end.
	const auto behind = [&](const fs::path& scene, const BakeRequest& request, const std::function<void()>& change) {
		SimulationBakeManager m(one);
		BakeRequest block;
		block.simulations = {"block"};
		std::vector<std::uint64_t> blocker, job;
		Check(m.RequestBake(Snapshot(blockScene), block, blocker, error) && blocker.size() == 1 &&
			WaitFor([&] { BakeJob b; return m.Job(blocker[0], b) && b.state == BakeJobState::Running; }, 20), "a bake holds the CPU slot", error);
		TrackJobs(m);
		if (blocker.empty()) return BakeJob();
		Check(m.RequestBake(Snapshot(scene), request, job, error) && job.size() == 1, "the external bake is queued", error);
		change();
		m.Stop(blocker[0], true, error);
		const BakeJob j = job.empty() ? BakeJob() : WaitJob(m, job[0], 30);
		WaitJob(m, blocker[0], 10);
		fs::remove_all(dir/"caches"/"block", ec);
		return j;
	};

	// 1. A simulation whose name reads as an option.
	{
		const fs::path scene = dir/"option.RISEscene";
		WriteText(scene, std::string(Header) + Camera() + Cloth("--all", 2, "\tcache\tcaches/x\n") +
			Cloth("precious", 2, "\tcache\t" + (outside/"precious").string() + "\n", "0.6 1 0.5"));
		auto mcp = External(scene, "harness:claude-code#1", Agent::McpSessionClass::Headless);
		if (!mcp) return;
		const JsonValue r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("--all")}, {"force", J::MakeBool(true)}}));
		Check(r.has("ok") && !r.get("ok").asBool() && r.get("message").asString().find("rename it") != std::string::npos,
			"an external bake of a simulation named `--all` is refused", Agent::JsonSerialize(r));
		// The user's own bake of it bakes it, and only it.
		SimulationBakeManager m(Settings(root));
		BakeRequest mine;
		mine.simulations = {"--all"};
		mine.force = true;
		Check(m.RequestBake(Snapshot(scene), mine, ids, error) && ids.size() == 1, "the user bakes `--all`", error);
		const BakeJob j = ids.empty() ? BakeJob() : WaitJob(m, ids[0], 30);
		Check(j.state == BakeJobState::Finished && fs::exists(dir/"caches"/"x"/"manifest.cbor") && !fs::exists(outside/"precious"),
			"the name reaches the worker as a name: the other simulation is not baked", Describe(j));
	}
	// 2. The scene gains a group around the queued simulation.
	{
		const fs::path scene = dir/"group.RISEscene";
		const std::string two = std::string(Header) + Camera() + Cloth("a", 2, "\tcache\tcaches/grp-a\n") +
			Cloth("precious", 2, "\tcache\t" + (outside/"precious").string() + "\n", "0.6 1 0.5");
		WriteText(scene, two);
		const BakeJob j = behind(scene, ConfinedRequest("a"), [&] {
			WriteText(scene, two + GroupOf("grp", {"a", "precious"}, "caches/grp"));
		});
		Check(j.state == BakeJobState::Failed && j.lastError.find(kWorkerSceneMismatch) != std::string::npos &&
			j.lastError.find("bakes as `grp`") != std::string::npos, "a group inserted while the bake was queued is a refusal", Describe(j));
		Check(!fs::exists(outside/"precious") && !fs::exists(dir/"caches"/"grp") && !fs::exists(dir/"caches"/"grp-a"),
			"and no directory was written, outside or inside");
		// The other way round: a requested group that lost or gained a member.
		WriteText(scene, two + Cloth("b", 2, "\tcache\tcaches/grp-b\n", "1.7 1 0.5") + GroupOf("grp", {"a", "b"}, "caches/grp"));
		const BakeJob g = behind(scene, ConfinedRequest("grp"), [&] {
			WriteText(scene, two + Cloth("b", 2, "\tcache\tcaches/grp-b\n", "1.7 1 0.5") + GroupOf("grp", {"a", "b", "precious"}, "caches/grp"));
		});
		Check(g.state == BakeJobState::Failed && g.lastError.find(kWorkerSceneMismatch) != std::string::npos && !fs::exists(outside/"precious"),
			"a requested group that gained a member is a refusal", Describe(g));
		// A member's configuration changed: the coupled path checks the key too.
		WriteText(scene, two + Cloth("b", 2, "\tcache\tcaches/grp-b\n", "1.7 1 0.5") + GroupOf("grp", {"a", "b"}, "caches/grp"));
		const BakeSceneSnapshot snap = Snapshot(scene);
		Check(Find(snap, "b") && !Find(snap, "b")->expectedKey.empty(), "(premise) a group member's key is known");
		const BakeJob k = behind(scene, ConfinedRequest("grp"), [&] {
			WriteText(scene, two + Cloth("b", 3, "\tcache\tcaches/grp-b\n", "1.7 1 0.5") + GroupOf("grp", {"a", "b"}, "caches/grp"));
		});
		Check(k.state == BakeJobState::Failed && k.lastError.find("plans key") != std::string::npos && !fs::exists(dir/"caches"/"grp-b"),
			"a changed group member fails its key check on the coupled path", Describe(k));
		const BakeJob fine = behind(scene, ConfinedRequest("grp"), [&] {});
		Check(fine.state == BakeJobState::Finished && fs::exists(dir/"caches"/"grp-a"/"manifest.cbor") && fs::exists(dir/"caches"/"grp-b"/"manifest.cbor"),
			"(control) an unchanged group bakes confined", Describe(fine));
	}
	// 3. A changed upstream.
	{
		const fs::path scene = dir/"upstream.RISEscene";
		const std::string base = std::string(Header) + Camera() + Cloth("up", 2, "") + Consumer("geo_up", "up.surface");
		WriteText(scene, base + Cloth("down", 2, "", "0.6 1 0.5"));
		const BakeJob j = behind(scene, ConfinedRequest("down"), [&] {
			WriteText(scene, base + Cloth("down", 2, "\tcollider_object\tobj_geo_up\n", "0.6 1 0.5"));
		});
		Check(j.state == BakeJobState::Failed && j.lastError.find("upstream simulations changed") != std::string::npos,
			"an upstream added while the bake was queued is a refusal", Describe(j));
	}
#ifndef _WIN32
	// 4. A symbolic link planted in the path after the request.
	{
		const fs::path scene = dir/"link.RISEscene";
		WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 3, "\tcache\tcaches/sub/flag\n"));
		const BakeJob j = behind(scene, ConfinedRequest("flag"), [&] {
			fs::create_directory_symlink(outside, dir/"caches"/"sub", ec);
			Check(!ec, "plant the link");
		});
		Check(j.state == BakeJobState::Failed && j.lastError.find(kWorkerSceneMismatch) != std::string::npos && !fs::exists(outside/"flag"),
			"a link planted while the bake was queued is a refusal; nothing is written through it", Describe(j));
		fs::remove(dir/"caches"/"sub", ec);
		// ... and while it runs: the payloads go through the opened directory, and the run is failed.
		WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 100, Pace(50) + "\tcache\tcaches/sub/flag\n"));
		SimulationBakeManager m(Settings(root));
		Check(m.RequestBake(Snapshot(scene), ConfinedRequest("flag"), ids, error) && ids.size() == 1, "a confined bake starts", error);
		BakeJob r;
		Check(!ids.empty() && WaitFor([&] { return m.Job(ids[0], r) && r.framesWritten >= 2; }, 20), "it writes frames", Describe(r));
		TrackJobs(m);
		fs::create_directory(outside/"flag", ec);
		fs::rename(dir/"caches"/"sub", dir/"caches"/"sub-was", ec);
		fs::create_directory_symlink(outside, dir/"caches"/"sub", ec);
		r = ids.empty() ? BakeJob() : WaitJob(m, ids[0], 20);
		Check((r.state == BakeJobState::Failed || r.state == BakeJobState::Stopped) && fs::is_empty(outside/"flag", ec),
			"a link swapped in mid-run ends the bake and receives nothing", Describe(r));
		// The manager's stop file obeys the same literal.
		fs::remove(dir/"caches"/"sub", ec);
		fs::rename(dir/"caches"/"sub-was", dir/"caches"/"sub", ec);
		const bool again = m.RequestBake(Snapshot(scene), ConfinedRequest("flag"), ids, error) && ids.size() == 1 &&
			WaitFor([&] { return m.Job(ids[0], r) && (BakeJobTerminal(r.state) || (r.state == BakeJobState::Running && r.pid != 0)); }, 20) &&
			!BakeJobTerminal(r.state);
		Check(again, "it bakes again", error + " " + Describe(r));
		TrackJobs(m);
		if (again && Signal(static_cast<long>(r.pid), SIGSTOP)) {   // so the worker itself cannot react first
			fs::rename(dir/"caches"/"sub", dir/"caches"/"sub-was", ec);
			fs::create_directory_symlink(outside, dir/"caches"/"sub", ec);
			m.CancelByRequesterPrefix("harness:");
			m.PollNow();
			Check(!fs::exists(outside/"flag"/kWorkerStopFileName), "the manager's stop file is not written through a planted link");
			Signal(static_cast<long>(r.pid), SIGCONT);
			WaitJob(m, ids[0], 20);
		}
		fs::remove(dir/"caches"/"sub", ec);
	}
#endif
#ifndef _WIN32
	// 4b. The project root replaced by another directory of the same name.
	{
		const fs::path project = dir/"project", other = dir/"project-other";
		for (const fs::path& p : {project, other}) {
			fs::create_directories(p/"caches", ec);
			for (const fs::path& q : {p, p/"caches"}) fs::permissions(q, fs::perms::owner_all, fs::perm_options::replace, ec);
			WriteText(p/"root.RISEscene", std::string(Header) + Camera() + Cloth("flag", 60, Pace(50) + "\tcache\tcaches/flag\n"));
		}
		const auto swap = [&] { fs::rename(project, dir/"project-was", ec); fs::rename(other, project, ec); };
		const auto back = [&] { fs::rename(project, other, ec); fs::rename(dir/"project-was", project, ec); };
		const auto identity = [](const fs::path& p) {
			DirectoryIdentity d;
			struct stat info{};
			if (::stat(p.c_str(), &info) == 0) { d.path = p; d.device = static_cast<std::uint64_t>(info.st_dev); d.inode = static_cast<std::uint64_t>(info.st_ino); }
			return d;
		};
		BakeRequest request = ConfinedRequest("flag");
		request.root = identity(project);
		Check(SameDirectory(request.root), "(premise) the root is itself");
		auto mcp = External(project/"root.RISEscene", "harness:claude-code#1", Agent::McpSessionClass::Headless);
		if (!mcp) return;
		swap();
		const JsonValue refused = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("flag")}}));
		Check(refused.has("ok") && !refused.get("ok").asBool() && refused.get("message").asString().find("replaced") != std::string::npos,
			"a session whose project root was replaced is refused, as its other writes are", Agent::JsonSerialize(refused));
		SimulationBakeManager m(Settings(root));
		Check(!m.RequestBake(Snapshot(project/"root.RISEscene"), request, ids, error) && m.Jobs().empty(), "and so is its request to the manager", error);
		back();
		const BakeJob j = behind(project/"root.RISEscene", request, swap);
		Check(j.state == BakeJobState::Failed && j.lastError.find("moved or replaced") != std::string::npos && fs::is_empty(project/"caches", ec),
			"a root replaced while the bake was queued is a refusal; the other directory is not written", Describe(j));
		back();
		Check(m.RequestBake(Snapshot(project/"root.RISEscene"), request, ids, error) && ids.size() == 1, "it bakes when the root is back", error);
		BakeJob r;
		Check(!ids.empty() && WaitFor([&] { return m.Job(ids[0], r) && (BakeJobTerminal(r.state) || r.framesWritten >= 2); }, 20) && !BakeJobTerminal(r.state), "it writes frames", Describe(r));
		TrackJobs(m);
		// The other project has a cache directory of that name.  The worker is held, so the manager acts first.
		fs::create_directory(other/"caches"/"flag", ec);
		const bool held = !BakeJobTerminal(r.state) && Signal(static_cast<long>(r.pid), SIGSTOP);
		swap();
		m.CancelByRequesterPrefix("harness:");
		m.PollNow();
		Check(held && fs::is_empty(project/"caches"/"flag", ec), "the manager's stop file does not go into the other directory either");
		if (held) Signal(static_cast<long>(r.pid), SIGCONT);
		r = ids.empty() ? BakeJob() : WaitJob(m, ids[0], 20);
		Check(BakeJobTerminal(r.state) && r.state != BakeJobState::Finished && fs::is_empty(project/"caches"/"flag", ec),
			"a root replaced while it runs ends the bake; the other directory is not written", Describe(r));
		back();
	}
#endif
	// 5. A file changed on disk behind the session.
	{
		const fs::path scene = dir/"changed.RISEscene";
		const std::string text = std::string(Header) + Camera() + Cloth("flag", 2, "\tcache\tcaches/changed\n");
		WriteText(scene, text);
		auto mcp = External(scene, "harness:claude-code#1", Agent::McpSessionClass::Headless);
		if (!mcp) return;
		WriteText(scene, text + Cloth("other", 2, "", "0.6 1 0.5"));
		const JsonValue r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("flag")}}));
		Check(r.has("ok") && !r.get("ok").asBool() && r.get("message").asString().find("changed on disk") != std::string::npos &&
			!fs::exists(dir/"caches"/"changed"), "a scene file changed on disk refuses the bake and says so", Agent::JsonSerialize(r));
	}
	// 6. Another scene's jobs do not exist for an external session; Headless cancels only its own.
	{
		SimulationBakeManager& m = SimulationBakeManager::Instance();
		BakeRequest mine;
		mine.simulations = {"block"};
		Check(m.RequestBake(Snapshot(blockScene), mine, ids, error) && ids.size() == 1, "the user bakes", error);
		const std::uint64_t user = ids.empty() ? 0 : ids[0];
		BakeJob j;
		Check(WaitFor([&] { return m.Job(user, j) && j.state == BakeJobState::Running && j.framesWritten >= 1; }, 20), "it runs", Describe(j));
		TrackJobs(m);
		auto here = External(blockScene, "", Agent::McpSessionClass::Headless);
		auto elsewhere = External(dir/"option.RISEscene", "", Agent::McpSessionClass::Headless);
		if (!here || !elsewhere) return;
		const J id = J::MakeNumber(static_cast<double>(user));
		JsonValue r = Tool(*here, "sim_cancel", Obj({{"jobId", id}, {"kill", J::MakeBool(true)}}));
		Check(r.has("cancelled") && !r.get("cancelled").asBool() && !r.get("found").asBool() &&
			r.get("message").asString().find("started by this session") != std::string::npos,
			"a Headless external session cannot cancel the user's bake", Agent::JsonSerialize(r));
		r = Tool(*here, "sim_status", Obj({{"jobId", id}}));
		Check(r.get("found").asBool(), "it can read the state of its own scene's bake", Agent::JsonSerialize(r));
		r = Tool(*elsewhere, "sim_status", Obj({{"jobId", id}}));
		Check(r.has("found") && !r.get("found").asBool() && !r.has("job"), "sim_status answers another scene's job as not found", Agent::JsonSerialize(r));
		r = Tool(*elsewhere, "sim_wait", Obj({{"jobId", id}, {"timeoutMs", J::MakeNumber(0)}}));
		Check(r.has("found") && !r.get("found").asBool() && !r.get("completed").asBool() && !r.has("job"), "and so does sim_wait", Agent::JsonSerialize(r));
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		Check(m.Job(user, j) && j.state == BakeJobState::Running, "the user's bake still runs", Describe(j));
		m.Stop(user, true, error);
		WaitJob(m, user, 10);
	}
}

void TestCoupledStops(const fs::path& root)
{
	std::printf("K: a coupled bake: SIGINT while it starts, a leftover stop file\n");
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "coupled"));
	const fs::path scene = dir/"pair.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("a", 3, "") + Cloth("b", 3, "", "0.6 1 0.5") + GroupOf("pair", {"a", "b"}, "caches/pair"));
	std::string log;
	std::error_code ec;
#ifndef _WIN32
	{
		// Repeated signals, ignored until the worker installs its handler: the first one it sees is early.
		const auto old = ::signal(SIGINT, SIG_IGN);
		std::atomic<bool> done{false};
		std::thread sender([&] { while (!done) { ::kill(::getpid(), SIGINT); std::this_thread::sleep_for(std::chrono::milliseconds(2)); } });
		const int rc = RunWorker({"bake", "--", scene.string(), "pair"}, log);
		done = true;
		sender.join();
		::signal(SIGINT, old);
		Check(rc == WorkerStopped, "SIGINT while a coupled bake starts stops it (no stop file is there to see)", log);
	}
	fs::remove_all(dir/"caches", ec);
#endif
	for (const char* where : {"pair", "a", "b"}) {
		for (const char* d : {"pair", "a", "b"}) {
			fs::create_directories(dir/"caches"/d, ec);
			fs::permissions(dir/"caches"/d, fs::perms::owner_all, fs::perm_options::replace, ec);
		}
		fs::permissions(dir/"caches", fs::perms::owner_all, fs::perm_options::replace, ec);
		const fs::path stop = dir/"caches"/where/kWorkerStopFileName;
		WriteText(stop, "stop\n");
		fs::last_write_time(stop, fs::file_time_type::clock::now() - std::chrono::hours(1), ec);
		int rc = RunWorker({"bake", "--", scene.string(), "pair"}, log);
		Check(rc == WorkerFinished && !fs::exists(stop), std::string("a stop file left in ") + where + "'s directory does not stop the next group bake", log);
		// One written since the worker started (here: dated ahead) is meant for this run.
		WriteText(stop, "stop\n");
		fs::last_write_time(stop, fs::file_time_type::clock::now() + std::chrono::hours(1), ec);
		rc = RunWorker({"bake", "--force", "--", scene.string(), "pair"}, log);
		Check(rc == WorkerStopped, std::string("a stop aimed at this run, in ") + where + "'s directory, is honoured", log);
		fs::remove_all(dir/"caches", ec);
	}
}

// A snapshot of `names`, each one job of its own on `backend`; nothing here is ever baked (the stub worker runs).
BakeSceneSnapshot Synthetic(const fs::path& scene, const fs::path& caches, std::initializer_list<const char*> names, const char* backend)
{
	BakeSceneSnapshot s;
	s.scene = scene;
	for (const char* n : names) {
		SceneSimulationStatus x;
		x.name = n; x.keyword = "cloth_simulation"; x.solverId = "cloth.shell"; x.backend = backend;
		x.cacheDir = caches/n;
		s.simulations.push_back(x);
	}
	return s;
}

void TestLimits(const fs::path& root)
{
	std::printf("M: limits on labelled bakes: how many, after whom, how long, how large; the end of a revoke's patience\n");
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "limits"));
	const fs::path scene = dir/"limits.RISEscene", pids = dir/"stub.pids";
	std::string error;
	std::error_code ec;
	std::vector<std::uint64_t> ids, more;
	BakeManagerSettings stub = Settings(root);
	stub.workerCommand = {g_self.string(), "--stub-worker", pids.string()};
	stub.maxCpuBakes = 1;
	Check(kLabelledBakesAtOnce == 4 && kLabelledBakeWallSeconds == 6 * 3600 && kLabelledBakeDiskBytes == (std::uint64_t(32) << 30) &&
		kRevokeGraceSeconds == 30 && stub.labelledBakesAtOnce == 4 && stub.labelledWallSeconds == 6 * 3600 &&
		stub.labelledDiskBytes == (std::uint64_t(32) << 30) && stub.revokeGraceSeconds == 30, "the defaults");
	const auto request = [](std::initializer_list<const char*> names, const char* label) {
		BakeRequest r;
		for (const char* n : names) r.simulations.push_back(n);
		r.requester = label;
		if (*label) r.admit = [](const SceneSimulationStatus&) { return std::string(); };
		return r;
	};
	const auto state = [](SimulationBakeManager& m, std::uint64_t id) { BakeJob j; m.Job(id, j); return j; };
	const auto endAll = [&](SimulationBakeManager& m) {
		m.CancelQueued("");
		TrackJobs(m);
		for (const auto& j : m.Jobs()) if (!BakeJobTerminal(j.state)) { m.Stop(j.id, true, error); WaitJob(m, j.id, 10); }
	};
	for (const char* backend : {"cpu", "test-gpu"}) {
		SimulationBakeManager m(stub);
		const BakeSceneSnapshot s = Synthetic(scene, dir/"caches", {"s1", "s2", "s3", "s4", "s5", "u1", "u2"}, backend);
		const std::string where = std::string(" (") + backend + ")";
		Check(m.RequestBake(s, request({"u1"}, ""), ids, error) && ids.size() == 1, "the user's bake takes the slot" + where, error);
		const std::uint64_t first = ids.empty() ? 0 : ids[0];
		Check(WaitFor([&] { return state(m, first).state == BakeJobState::Running; }, 10), "it runs" + where);
		Check(!m.RequestBake(s, request({"s1", "s2", "s3", "s4", "s5"}, "harness:a#1"), ids, error) && error.find("limit of 4") != std::string::npos &&
			m.Jobs().size() == 1, "five at once are refused, and none is queued" + where, error);
		Check(m.RequestBake(s, request({"s1", "s2", "s3", "s4"}, "harness:a#1"), ids, error) && ids.size() == 4, "four are queued" + where, error);
		Check(!m.RequestBake(s, request({"s5"}, "harness:a#1"), more, error), "a fifth is refused while they wait" + where, error);
		Check(!m.RequestBake(s, request({"s5"}, "harness:a#2"), more, error) && !m.RequestBake(s, request({"s5"}, "harness:b#3"), more, error) &&
			error.find("shared limit of 4") != std::string::npos, "also under a new harness label: a reconnect gets no new allowance" + where, error);
		Check(m.RequestBake(s, request({"s5"}, "session-9"), more, error) && more.size() == 1 && m.Stop(more[0], false, error),
			"a label of another kind has its own" + where, error);
		Check(m.RequestBake(s, request({"s1"}, "harness:a#1"), more, error) && more == std::vector<std::uint64_t>{ids[0]}, "asking again for one of them is no new bake" + where, error);
		Check(m.RequestBake(s, request({"u2"}, ""), more, error) && more.size() == 1, "the user has no such limit" + where, error);
		const std::uint64_t second = more.empty() ? 0 : more[0];
		m.PollNow();
		Check(state(m, ids[0]).waitingFor.find("user's own bakes") != std::string::npos, "a labelled bake says it waits for the user's" + where, Describe(state(m, ids[0])));
		m.Stop(first, true, error);
		WaitJob(m, first, 10);
		Check(WaitFor([&] { return state(m, second).state == BakeJobState::Running; }, 10) && state(m, ids[0]).state == BakeJobState::Queued,
			"the user's later bake starts before the labelled ones" + where, Describe(state(m, ids[0])));
		m.Stop(second, true, error);
		WaitJob(m, second, 10);
		Check(WaitFor([&] { return state(m, ids[0]).state == BakeJobState::Running; }, 10), "then they run" + where);
		endAll(m);
	}
#ifndef _WIN32
	{
		// A worker that ignores every request: a revoke ends it and its helper after the grace period.
		BakeManagerSettings impatient = stub;
		impatient.revokeGraceSeconds = 0.5;
		SimulationBakeManager m(impatient);
		fs::remove(pids, ec);
		const BakeSceneSnapshot s = Synthetic(scene, dir/"caches", {"s1", "u1"}, "cpu");
		Check(m.RequestBake(s, request({"s1"}, "harness:a#1"), ids, error) && ids.size() == 1, "a stubborn worker", error);
		long worker = 0, helper = 0;
		Check(WaitFor([&] { std::ifstream f(pids); return static_cast<bool>(f >> worker >> helper) && helper > 0; }, 10), "it and its helper run");
		TrackJobs(m);
		Check(m.CancelByRequesterPrefix("harness:") == 1, "revoked");
		Check(!m.RequestBake(s, request({"s1"}, ""), more, error) && error.find("access was revoked") != std::string::npos,
			"the user cannot join a bake that a revoke is stopping, and is told", error);
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		Check(ProcessAlive(static_cast<std::uint64_t>(worker), 0), "it is given its grace period");
		const BakeJob j = WaitJob(m, ids.empty() ? 0 : ids[0], 5);
		Check(BakeJobTerminal(j.state) && !ProcessAlive(static_cast<std::uint64_t>(worker), 0) &&
			WaitFor([&] { return !ProcessAlive(static_cast<std::uint64_t>(helper), 0); }, 5), "then its process group is ended", Describe(j));
		if (ProcessAlive(static_cast<std::uint64_t>(helper), 0)) Signal(helper, SIGKILL);
		// An ordinary stop is a request: no such deadline.
		fs::remove(pids, ec);
		fs::create_directories(dir/"caches"/"u1", ec);
		Check(m.RequestBake(s, request({"u1"}, ""), ids, error) && WaitFor([&] { std::ifstream f(pids); return static_cast<bool>(f >> worker >> helper) && helper > 0; }, 10), "the user's stubborn worker", error);
		TrackJobs(m);
		m.Stop(ids[0], false, error);
		std::this_thread::sleep_for(std::chrono::milliseconds(1200));
		Check(ProcessAlive(static_cast<std::uint64_t>(worker), 0), "a plain stop never escalates");
		endAll(m);
		if (ProcessAlive(static_cast<std::uint64_t>(helper), 0)) Signal(helper, SIGKILL);
	}
#endif
	{
		const fs::path real = dir/"real.RISEscene";
		WriteText(real, std::string(Header) + Camera() + Cloth("slow", 40, Pace(50)) + Cloth("a", 40, Pace(25), "0.6 1 0.5") +
			Cloth("b", 40, Pace(25), "1.7 1 0.5") + GroupOf("pair", {"a", "b"}, "caches/pair") + Cloth("mine", 12, Pace(100), "2.8 1 0.5"));
		BakeManagerSettings brief = Settings(root);
		brief.labelledWallSeconds = 0.8;
		brief.maxCpuBakes = 4;
		SimulationBakeManager m(brief);
		for (const char* n : {"slow", "pair"}) {
			Check(m.RequestBake(Snapshot(real), request({n}, "harness:a#1"), ids, error) && ids.size() == 1, std::string("bake ") + n, error);
			const BakeJob j = ids.empty() ? BakeJob() : WaitJob(m, ids[0], 20);
			Check(j.state == BakeJobState::Stopped && j.lastError.find("wall-clock limit") != std::string::npos && j.framesWritten < 40,
				std::string("the wall-clock limit stops `") + n + "` at a checkpoint and says so", Describe(j));
			Check(Find(Snapshot(real), n)->state == SceneSimulationState::Partial, std::string("`") + n + "` can be continued");
		}
		Check(m.RequestBake(Snapshot(real), request({"mine"}, ""), ids, error), "the user's bake", error);
		const BakeJob free = ids.empty() ? BakeJob() : WaitJob(m, ids[0], 20);
		Check(free.state == BakeJobState::Finished, "the user's bake has no such limit", Describe(free));
		BakeManagerSettings small = Settings(root);
		small.labelledDiskBytes = 1;
		SimulationBakeManager n(small);
		fs::remove_all(dir/"caches", ec);
		for (const char* name : {"slow", "pair"}) {
			Check(n.RequestBake(Snapshot(real), request({name}, "harness:a#1"), ids, error) && ids.size() == 1, std::string("bake ") + name, error);
			const BakeJob j = ids.empty() ? BakeJob() : WaitJob(n, ids[0], 20);
			Check(j.state == BakeJobState::Stopped && j.lastError.find("disk limit") != std::string::npos, std::string("the disk limit stops `") + name + "`", Describe(j));
		}
	}
}

void TestRecordedRequester(const fs::path& root)
{
	std::printf("W: the requester label survives adoption, for a revoke only\n");
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "recorded"));
	const fs::path scene = dir/"recorded.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 200, Pace(50)) + Cloth("a", 200, Pace(25), "0.6 1 0.5") +
		Cloth("b", 200, Pace(25), "1.7 1 0.5") + GroupOf("pair", {"a", "b"}, "caches/pair"));
	const std::string key = SimulationBakeManager::SceneKey(scene), label = "harness:claude-code#1";
	std::string error;
	std::vector<std::uint64_t> ids;
	BakeRequest request;
	request.requester = label;
	request.admit = [](const SceneSimulationStatus&) { return std::string(); };
	const auto frames = [&](SimulationBakeManager& m, const char* n) {
		BakeJob j;
		return WaitFor([&] { WorkerStatus w; std::string e; return m.LatestJob(key, n, j) && j.pid != 0 &&
			ReadWorkerStatus(dir/"caches"/(std::string(n) == "pair" ? "a" : n), w, e) && w.pid == j.pid && w.framesWritten >= 1; }, 20);
	};
	{
		SimulationBakeManager first(Settings(root));
		request.simulations = {"flag"};
		Check(first.RequestBake(Snapshot(scene), request, ids, error) && frames(first, "flag"), "a harness bake runs", error);
		TrackJobs(first);
	}   // its manager is gone: a crash, or another process
	{
		SimulationBakeManager second(Settings(root));
		second.Attach(Snapshot(scene), error);
		BakeJob j;
		Check(second.LatestJob(key, "flag", j) && j.adopted && j.requester.empty() && j.recordedRequester == label, "adopted with its recorded label", j.recordedRequester);
		{
			BakeManagerSettings tight = Settings(root);
			tight.labelledBakesAtOnce = 1;
			second.SetSettings(tight);
			BakeRequest another = request;
			another.simulations = {"pair"};
			another.requester = "harness:other#7";
			Check(!second.RequestBake(Snapshot(scene), another, ids, error) && error.find("shared limit of 1") != std::string::npos,
				"an adopted harness bake counts against the shared limit", error);
		}
		Check(!second.Stop(j.id, true, error, &label) && error.find("started by this session") != std::string::npos,
			"the recorded label gives no session the right to cancel it", error);
		Check(second.CancelByRequesterPrefix("harness:") == 1, "a revoke reaches it");
		j = WaitJob(second, j.id, 20);
		Check(j.state == BakeJobState::Stopped && j.resumable, "and stops it at a checkpoint", Describe(j));
	}
	SimulationBakeManager m(Settings(root));
	request.simulations = {"pair"};
	Check(m.RequestBake(Snapshot(scene), request, ids, error) && frames(m, "pair"), "a harness group bake runs", error);
	TrackJobs(m);
	m.Attach(Snapshot(scene), error);
	unsigned members = 0;
	for (const auto& j : m.Jobs()) if (j.adopted && !BakeJobTerminal(j.state)) { ++members; Check(j.recordedRequester == label, "a member job carries the group's label: " + j.simulation, j.recordedRequester); }
	Check(members == 2, "(premise) the running group's members are listed", std::to_string(members));
	// The user asks for the group: the members' labels go with it.
	BakeRequest mine;
	mine.simulations = {"pair"};
	std::vector<std::uint64_t> joined;
	Check(m.RequestBake(Snapshot(scene), mine, joined, error) && joined == ids, "the user joins it", error);
	Check(m.CancelByRequesterPrefix("harness:") == 0, "no label is left for a revoke, on the group or on its members");
	if (!ids.empty()) { m.Stop(ids[0], true, error); WaitJob(m, ids[0], 10); }
	TrackJobs(m);
}

// ---------------------------------------------------------------- Y, Z (doc 93 P1, last round)

void TestSideOutput(const fs::path& root)
{
	std::printf("Y: a confined bake and what its solver's side output folder holds\n");
#ifndef _WIN32
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "side"));
	const fs::path cache = dir/"caches"/"c", side = cache/"legacy", outside = dir/"outside";
	std::string error;
	std::error_code ec;
	const V parameters = V::MapValue({{"frames", V::Unsigned(8)}, {"pace_ms", V::Unsigned(0)}});
	const V paced = V::MapValue({{"frames", V::Unsigned(60)}, {"pace_ms", V::Unsigned(50)}});
	const auto bake = [&](const V& p, std::uint64_t stopAfter, std::string& log) {
		WorkerOptions options;
		options.checkpointSeconds = 0;
		options.stopAfter = stopAfter;
		CacheWriteConfinement confinement({cache});
		std::ostringstream out, err;
		const int rc = WorkerBakeConfiguration(SideOutputSolver::Id, p, EmptySceneInputs(), cache, options, true, out, err);
		log = out.str() + err.str();
		return rc;
	};
	const auto reset = [&] {
		fs::remove_all(dir/"caches", ec);
		fs::remove_all(outside, ec);
		for (const fs::path& d : {dir/"caches", outside}) { fs::create_directories(d, ec); fs::permissions(d, fs::perms::owner_all, fs::perm_options::replace, ec); }
		WriteText(outside/"victim", "precious\n");
	};
	const auto untouched = [&] {
		const Bytes b = ReadAll(outside/"victim");
		return std::string(b.begin(), b.end()) == "precious\n" && std::distance(fs::directory_iterator(outside), fs::directory_iterator()) == 1;
	};
	std::string log;
	reset();
	Check(bake(parameters, 2, log) == WorkerStopped && fs::exists(side/"frames") && bake(parameters, 0, log) == WorkerFinished &&
		fs::exists(side/"restore.checkpoint"), "(control) what a solver writes itself trips nothing, in a bake and in its resume", log);
	struct Plant { const char* what; std::function<void()> plant; };
	const Plant plants[] = {
		{"a file that is a link", [&] { fs::create_symlink(outside/"victim", side/"restore.checkpoint", ec); }},
		{"a folder that is a link", [&] { fs::remove_all(side/"frames", ec); fs::create_directory_symlink(outside, side/"frames", ec); }},
		{"a link deeper down", [&] { fs::create_directories(side/"frames"/"a"/"b", ec); fs::create_symlink(outside/"victim", side/"frames"/"a"/"b"/"x", ec); }},
		{"a dangling link", [&] { fs::create_symlink(outside/"new", side/"restore.checkpoint", ec); }},
		{"a file with a second hard link", [&] { fs::remove(side/"summary.txt", ec); fs::create_hard_link(outside/"victim", side/"summary.txt", ec); }},
		{"a pipe", [&] { ::mkfifo((side/"frames"/"pipe").c_str(), 0600); }},
	};
	for (const Plant& p : plants) {
		reset();
		Check(bake(parameters, 2, log) == WorkerStopped, "a stopped bake", log);
		ec.clear();
		p.plant();
		Check(!ec, std::string("plant ") + p.what, ec.message());
		const int rc = bake(parameters, 0, log);
		Check(rc == WorkerFailed && log.find("refused: ") != std::string::npos && untouched(),
			std::string("resuming over ") + p.what + " is refused before the solver writes", log);
	}
	// Planted while it runs: the next look ends it.
	reset();
	{
		std::thread planter([&] {
			WaitFor([&] { return fs::exists(side/"frames"/"3.frame"); }, 10);
			std::error_code e2;
			fs::create_symlink(outside/"victim", side/"frames"/"unused-name", e2);
		});
		const int rc = bake(paced, 0, log);
		planter.join();
		Check(rc == WorkerFailed && log.find("unused-name is a symbolic link") != std::string::npos,
			"a link planted during the run ends it at the next look", log);
	}
	// A fresh bake clears whatever was there, following nothing.
	reset();
	Check(bake(parameters, 2, log) == WorkerStopped, "a stopped bake", log);
	fs::create_directory_symlink(outside, side/"frames"/"link", ec);
	const V other = V::MapValue({{"frames", V::Unsigned(4)}, {"pace_ms", V::Unsigned(0)}});
	Check(bake(other, 0, log) == WorkerFinished && untouched(), "a rebake clears the folder without following a link in it", log);
	// What the walk costs on a folder with many frames.
	{
		const fs::path many = dir/"caches"/"many";
		const int count = 20000;
		for (const char* d : {"checkpoints", "frames"}) fs::create_directories(many/"legacy"/d, ec);
		for (int i = 0; i < count; ++i) { const int fd = ::open((many/"legacy"/(i % 2 ? "checkpoints" : "frames")/("frame_" + std::to_string(i) + ".vdb")).c_str(), O_CREAT | O_WRONLY, 0600); if (fd >= 0) ::close(fd); }
		CacheWriteConfinement confinement({many});
		double worst = 0, total = 0;
		bool ok = true;
		for (int i = 0; i < 10; ++i) {
			const auto a = Clock::now();
			ok = CheckSideOutputTree(many, "legacy", error) && ok;
			const double ms = std::chrono::duration<double, std::milli>(Clock::now() - a).count();
			worst = std::max(worst, ms); total += ms;
		}
		std::printf("   walk of %d files: mean %.1f ms, worst %.1f ms (%.2f us a file)\n", count, total / 10, worst, 1000 * total / 10 / count);
		Check(ok && worst < 2000, "the walk of 20,000 files is quick enough to repeat", error + " " + std::to_string(worst) + " ms");
	}
	fs::remove_all(dir, ec);
#else
	(void)root;
#endif
}

#ifndef _WIN32
// Holds a cache's writer lock, as a running worker does.
struct HeldLock {
	int fd;
	explicit HeldLock(const fs::path& cache) : fd(::open((cache/"writer.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600)) { if (fd >= 0) ::flock(fd, LOCK_EX | LOCK_NB); }
	~HeldLock() { if (fd >= 0) ::close(fd); }
};
#endif

void TestForgedRecord(const fs::path& root)
{
	std::printf("Z: an adopted job's pid comes from a file: what a revoke and a kill may do to it\n");
#ifndef _WIN32
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "forged"));
	const fs::path scene = dir/"forged.RISEscene", pids = dir/"stub.pids", cache = dir/"caches"/"flag";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 8, ""));
	std::error_code ec;
	std::string error;
	fs::create_directories(cache, ec);
	for (const fs::path& d : {dir/"caches", cache}) fs::permissions(d, fs::perms::owner_all, fs::perm_options::replace, ec);
	BakeManagerSettings impatient = Settings(root);
	impatient.revokeGraceSeconds = 0.2;
	const std::string key = SimulationBakeManager::SceneKey(scene);
	struct Case { const char* what; std::vector<std::string> argv; bool worker; };
	const Case cases[] = {
		{"an unrelated process", {"/bin/sleep", "60"}, false},
		{"a worker of this program that ignores SIGINT", {g_self.string(), "--stub-worker", pids.string()}, true},
	};
	for (const Case& c : cases) {
		std::uint64_t pid = 0;
		fs::remove(pids, ec);
		Check(SpawnDetachedProcess(c.argv, dir/"process.log", pid, error) && pid > 1, std::string("start ") + c.what, error);
		if (pid <= 1) continue;
		g_pids.insert(pid);
		if (c.worker) Check(WaitFor([&] { std::ifstream f(pids); long w = 0, h = 0; return static_cast<bool>(f >> w >> h) && h > 0; }, 10), "it ignores signals from here on");
		const std::uint64_t stamp = ProcessStartStamp(pid);
		const auto alive = [&] { int code; bool notChild = false; return !ReapChildProcess(pid, code, notChild) && ProcessAlive(pid, stamp); };
		Check(ProcessIsWorker(pid, stamp, g_self) == c.worker && !ProcessIsWorker(pid, stamp + 1, g_self) && !ProcessIsWorker(0, 0, g_self),
			std::string("ProcessIsWorker tells ") + c.what);
		Check(WriteStatusRecord(cache, "running", pid, stamp, CurrentHostName(), "harness:claude-code#1"), "a status record that names it");
		HeldLock held(cache);
		SimulationBakeManager m(impatient);
		m.Attach(Snapshot(scene), error);
		BakeJob j;
		Check(m.LatestJob(key, "flag", j) && j.adopted && j.pid == pid && j.recordedRequester == "harness:claude-code#1", "the record is adopted", Describe(j));
		Check(m.CancelByRequesterPrefix("harness:") == 1 && fs::exists(cache/kWorkerStopFileName), "a revoke leaves it a stop file");
		std::this_thread::sleep_for(std::chrono::milliseconds(800));
		m.PollNow();
		Check(alive(), std::string("but neither interrupts nor, after the grace period, kills ") + c.what);
		const bool killed = m.Stop(j.id, /*kill=*/true, error);
		if (c.worker) Check(killed && WaitFor([&] { return !alive(); }, 5), "the user's explicit kill does end a real worker", error);
		else {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			Check(!killed && error.find("not a rise-sim") != std::string::npos && alive(), "the user's explicit kill is refused, and says why", error);
			Signal(static_cast<long>(pid), SIGKILL);
		}
		WaitFor([&] { return !alive(); }, 5);
	}
#else
	(void)root;
#endif
}

void TestFailClosedOptions(const fs::path& root)
{
	std::printf("O: the options of a confined bake mean nothing without its list of caches\n");
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "options"));
	const fs::path scene = dir/"options.RISEscene";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 2, ""));
	std::string log, error;
	const std::vector<std::vector<std::string>> alone = {{"--expect-root", "1:2:/tmp"}, {"--expect-upstream", "flag=up"},
		{"--requester", "harness:x#1"}, {"--wall-limit", "5"}, {"--disk-limit", "5"}};
	for (const auto& option : alone) {
		std::vector<std::string> args{"bake"};
		args.insert(args.end(), option.begin(), option.end());
		args.insert(args.end(), {"--", scene.string(), "flag"});
		Check(RunWorker(args, log) == WorkerUsage && log.find("need --expect-cache") != std::string::npos && !fs::exists(dir/"caches"),
			option[0] + " alone is refused by the worker", log);
	}
	SimulationBakeManager m(Settings(root));
	BakeRequest request;
	request.simulations = {"flag"};
	request.requester = "harness:x#1";   // and no `admit`
	std::vector<std::uint64_t> ids;
	Check(m.RequestBake(Snapshot(scene), request, ids, error) && ids.size() == 1, "a labelled request without a policy", error);
	const BakeJob j = ids.empty() ? BakeJob() : WaitJob(m, ids[0], 10);
	Check(j.state == BakeJobState::Failed && j.pid == 0 && j.lastError.find("needs the caches") != std::string::npos && !fs::exists(dir/"caches"),
		"its job is never started", Describe(j));
}

// ---------------------------------------------------------------- R

void TestControllerRefresh(const fs::path& root)
{
	std::printf("R: a live controller: C API bake, job rows, RefreshSimulationFrames\n");
	SimulationBakeManager::Instance().SetSettings(Settings(root));
	const fs::path dir = PrivateDir(root, "controller");
	const fs::path path = dir/"view.RISEscene";
	WriteText(path, std::string(Header) + "film\n{\n\twidth 160\n\theight 90\n}\n\n" + Camera() +
		Cloth("flag", 10, Pace(80)) + Consumer("geo_flag", "flag.surface"));
	IJobPriv* job = nullptr;
	IRasterizer* rasterizer = nullptr;
	IRayCaster* preview = nullptr;
	IRayCaster* polish = nullptr;
	if (!RISE_CreateJobPriv(&job) || !job || !job->LoadAsciiSceneViaCst(path.string().c_str()) ||
		!Implementation::CreateInteractiveMaterialPreviewPipeline(&rasterizer, &preview, &polish)) {
		Check(false, "a live controller over the scene");
		if (job) job->release();
		return;
	}
	SceneEditController* ctrl = new SceneEditController(*job, rasterizer);
	ctrl->Start();
	auto* mesh = dynamic_cast<Implementation::SimulatedMeshGeometry*>(job->GetGeometries()->GetItem("geo_flag"));
	Check(mesh && !mesh->HasSource(), "no cache: the consumer is unbound");
	char error[512] = {};
	bool refreshed = true;
	Check(RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error) && !refreshed,
		"nothing landed: the refresh does nothing");
	const unsigned long long counter0 = RISE_API_SimulationBake_ChangeCounter();
	unsigned long long jobId = 0;
	Check(RISE_API_SceneEditController_SimulationBake(ctrl, "flag", false, &jobId, error, sizeof error) && jobId != 0,
		"C API bake", error);
	auto row = [&](int& state, unsigned long long& frames) {
		unsigned int count = 0;
		state = -1;
		frames = 0;
		if (!RISE_API_SceneEditController_GetSimulationBakeJobCount(ctrl, &count)) return false;
		for (unsigned int i = 0; i < count; ++i) {
			unsigned long long id = 0, pid = 0;
			char name[64] = {};
			if (RISE_API_SceneEditController_GetSimulationBakeJob(ctrl, i, &id, name, sizeof name, &state, nullptr, nullptr,
				nullptr, nullptr, nullptr, &frames, nullptr, nullptr, nullptr, &pid, nullptr, 0, nullptr, 0, nullptr, 0,
				nullptr, 0) && id == jobId) {
				if (pid) g_pids.insert(pid);
				return true;
			}
		}
		return false;
	};
	int state = -1;
	unsigned long long frames = 0;
	Check(WaitFor([&] { return row(state, frames) && frames >= 2; }, 20), "the job row shows frames landing",
		std::to_string(state) + " " + std::to_string(frames));
	Check(RISE_API_SimulationBake_ChangeCounter() > counter0, "the change counter moved");
	Check(WaitFor([&] {
		RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error);
		return refreshed;
	}, 5), "frames landed: the refresh runs", error);
	Check(mesh->HasSource() && !mesh->Hidden(), "the unbound consumer is bound to the partial cache and shown");
	Check(RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error) && !refreshed,
		"no new frames since: the refresh does nothing");
	BakeJob done = WaitJob(SimulationBakeManager::Instance(), jobId, 30);
	Check(done.state == BakeJobState::Finished, "the controller's bake finishes", Describe(done));
	Check(row(state, frames) && state == 5 && frames == 10, "the row reads finished (5), 10 frames");
	// A rebake is a new epoch: the bound consumer is rebound to it.
	const std::string epoch0 = mesh->Source().Description().epoch;
	Check(RISE_API_SceneEditController_SimulationBake(ctrl, "flag", true, &jobId, error, sizeof error), "force rebake", error);
	done = WaitJob(SimulationBakeManager::Instance(), jobId, 30);
	Check(done.state == BakeJobState::Finished, "the rebake finishes", Describe(done));
	RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error);
	CacheSnapshot disk;
	std::string why;
	Check(refreshed && CacheSnapshot::Open(dir/"caches"/"flag", std::size_t(64) << 20, disk, why) &&
		mesh->HasSource() && mesh->Source().Description().epoch == disk.Description().epoch &&
		disk.Description().epoch != epoch0, "after a rebake the consumer is rebound to the new epoch", error);
	// Stopping and resuming through the C API.
	Check(RISE_API_SceneEditController_SimulationBake(ctrl, "flag", true, &jobId, error, sizeof error), "rebake again", error);
	Check(WaitFor([&] { return row(state, frames) && frames >= 2; }, 20), "it runs");
	Check(RISE_API_SceneEditController_SimulationBakeStop(ctrl, "flag", false, error, sizeof error), "C API stop", error);
	done = WaitJob(SimulationBakeManager::Instance(), jobId, 20);
	Check(done.state == BakeJobState::Stopped && done.resumable, "stopped, resumable", Describe(done));
	Check(RISE_API_SceneEditController_SimulationBakeResume(ctrl, "flag", &jobId, error, sizeof error), "C API resume", error);
	done = WaitJob(SimulationBakeManager::Instance(), jobId, 30);
	Check(done.state == BakeJobState::Finished && done.resume, "the resume finishes", Describe(done));
	char worker[1024] = {};
	Check(RISE_API_SimulationBake_GetWorkerPath(worker, sizeof worker, error, sizeof error) &&
		std::string(worker).find("--rise-sim-worker") != std::string::npos, "C API worker path", worker);
	ctrl->Stop();
	delete ctrl;
	rasterizer->release();
	preview->release();
	polish->release();
	job->release();
	TrackJobs(SimulationBakeManager::Instance());
}

// ---------------------------------------------------------------- B

// A rigid ball's transform_source keyframes are built when the scene loads; an
// in-app bake must replace them.  The pose at a later frame is the authored one
// before the bake, and afterwards, with no reload, the cache's.
void TestRigidRefresh(const fs::path& root)
{
	std::printf("B: a rigid body follows its in-app bake without reopening the scene\n");
	SimulationBakeManager::Instance().SetSettings(Settings(root));
	const fs::path dir = PrivateDir(root, "rigid");
	const fs::path path = dir/"rigid.RISEscene";
	const auto text = [&](const std::string& mass) {
		return std::string(Header) + "film\n{\n\twidth 64\n\theight 36\n}\n\n" + Camera() +
			"rigid_simulation\n{\n\tname\tdrop\n\tframes\t6\n\tcache\tcaches/drop\n\tbody_object\tball mass " + mass + "\n}\n\n"
			"sphere_geometry\n{\n\tname\tgeo_ball\n\tradius\t0.1\n}\n\n"
			"standard_object\n{\n\tname\tball\n\tgeometry\tgeo_ball\n\tposition\t0 0.5 0\n"
			"\ttransform_source\tdrop.bodies[ball]\n}\n\n";
	};
	WriteText(path, text("0.1"));
	IJobPriv* job = nullptr;
	IRasterizer* rasterizer = nullptr;
	IRayCaster* preview = nullptr;
	IRayCaster* polish = nullptr;
	if (!RISE_CreateJobPriv(&job) || !job || !job->LoadAsciiSceneViaCst(path.string().c_str()) ||
		!Implementation::CreateInteractiveMaterialPreviewPipeline(&rasterizer, &preview, &polish)) {
		Check(false, "a live controller over the rigid scene");
		if (job) job->release();
		return;
	}
	SceneEditController* ctrl = new SceneEditController(*job, rasterizer);
	ctrl->Start();
	IObject* ball = const_cast<IObjectManager*>(job->GetScene()->GetObjects())->GetItem("ball");
	Check(ball != nullptr, "the body's object exists");
	if (!ball) { ctrl->Stop(); delete ctrl; rasterizer->release(); preview->release(); polish->release(); job->release(); return; }
	const auto position = [&](Vector3& v) { const Matrix4 m = ball->GetFinalTransformMatrix(); v = Vector3(m._30, m._31, m._32); };
	const auto scrub = [&](double t) {
		return RISE_API_SceneEditController_OnTimeScrubBegin(ctrl) && RISE_API_SceneEditController_OnTimeScrub(ctrl, t) &&
			RISE_API_SceneEditController_OnTimeScrubEnd(ctrl);
	};
	char error[512] = {};
	bool refreshed = false;
	// Before the bake: any time is the authored pose.
	const double later = 0.2;
	Vector3 p;
	Check(scrub(later), "scrub to a later time");
	position(p);
	Check(std::fabs(p.x) < 1e-12 && std::fabs(p.y - 0.5) < 1e-12 && std::fabs(p.z) < 1e-12, "before the bake the body is at its authored pose",
		std::to_string(p.y));
	// Bake through the manager and refresh: no reload.
	unsigned long long jobId = 0;
	Check(RISE_API_SceneEditController_SimulationBake(ctrl, "drop", false, &jobId, error, sizeof error) && jobId != 0, "C API bake", error);
	BakeJob done = WaitJob(SimulationBakeManager::Instance(), jobId, 40);
	Check(done.state == BakeJobState::Finished, "the rigid bake finishes", Describe(done));
	TrackJobs(SimulationBakeManager::Instance());
	// A rendering controller consumes the generation as it polls; either way it lands.
	Check(WaitFor([&] {
		RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error);
		return refreshed;
	}, 10), "the bake landed: the refresh runs", error);
	// The cache's transform at the scene's time, as scene load derives it.
	const auto expected = [&](double t, Vector3& out) {
		CacheSnapshot snapshot;
		std::string why;
		if (!CacheSnapshot::Open(dir/"caches"/"drop", std::size_t(64) << 20, snapshot, why)) return false;
		const CacheEntry* first = nullptr;
		const CacheEntry* nearest = nullptr;
		for (const auto& e : snapshot.Entries()) {
			if (e.output != "bodies") continue;
			if (!first || e.time < first->time) first = &e;
			if (!nearest || std::fabs(e.time - t) < std::fabs(nearest->time - t)) nearest = &e;
		}
		if (!first || !nearest || std::fabs(nearest->time - t) > 1e-9) return false;
		TransformBody b0, b;
		const auto read = [&](const CacheEntry& e, TransformBody& body) {
			std::shared_ptr<const Bytes> bytes;
			TransformFrame f;
			if (snapshot.Read(e.index, "bodies", std::size_t(64) << 20, bytes, why) != FrameStatus::Ready ||
				!DecodeTransforms(*bytes, std::size_t(64) << 20, f, why) || f.bodies.empty()) return false;
			body = f.bodies.front();
			return true;
		};
		if (!read(*first, b0) || !read(*nearest, b)) return false;
		out = Vector3(0 + b.position[0] - b0.position[0], 0.5 + b.position[1] - b0.position[1], 0 + b.position[2] - b0.position[2]);
		return true;
	};
	// A frame time of the cache (the scene's time: where the refresh re-posed).
	double frameTime = 0;
	{
		CacheSnapshot snapshot;
		std::string why;
		Check(CacheSnapshot::Open(dir/"caches"/"drop", std::size_t(64) << 20, snapshot, why), "the cache opens", why);
		for (const auto& e : snapshot.Entries()) if (e.output == "bodies" && e.time > frameTime) frameTime = e.time;
	}
	Check(frameTime > 0, "the cache has a later frame");
	// The refresh re-posed the scene at the time it was at (`later`, between frames): what the keys say there.
	// Scrub to the last frame: the cache's own pose, exactly.
	Check(scrub(frameTime), "scrub to the last frame");
	Vector3 want;
	position(p);
	Check(expected(frameTime, want), "the cache's transform at that frame");
	Check(std::fabs(want.y - 0.5) > 1e-4, "the simulated body moved in the cache", std::to_string(want.y));
	Check(std::fabs(p.x - want.x) < 1e-9 && std::fabs(p.y - want.y) < 1e-9 && std::fabs(p.z - want.z) < 1e-9,
		"after the bake, without reloading, the body is at the cache's pose",
		std::to_string(p.y) + " vs " + std::to_string(want.y));
	Check(ball->GetFinalTransformMatrix()._31 < 0.5 - 1e-4, "the object's transform (the rendered one) moved");
	// The scene was re-posed at the time it had: scrub back and the earlier pose is the cache's too.
	Check(scrub(0.0), "scrub to the first frame");
	position(p);
	Check(expected(0.0, want) && std::fabs(p.y - 0.5) < 1e-9 && std::fabs(want.y - 0.5) < 1e-9, "the first frame is the authored pose");
	// Nothing new landed: no second re-derive.
	Check(RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error) && !refreshed,
		"no new frames since: the refresh does nothing");
	// A forced rebake is a new epoch: it replaces the keys again.
	Check(RISE_API_SceneEditController_SimulationBake(ctrl, "drop", true, &jobId, error, sizeof error), "force rebake", error);
	done = WaitJob(SimulationBakeManager::Instance(), jobId, 40);
	Check(done.state == BakeJobState::Finished, "the rebake finishes", Describe(done));
	TrackJobs(SimulationBakeManager::Instance());
	refreshed = false;
	Check(WaitFor([&] {
		RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error);
		return refreshed;
	}, 10), "the rebake landed: the refresh runs", error);
	Check(scrub(frameTime), "scrub to the last frame again");
	position(p);
	Check(expected(frameTime, want) && std::fabs(p.y - want.y) < 1e-9, "after the rebake the body is at the new epoch's pose",
		std::to_string(p.y) + " vs " + std::to_string(want.y));
	// A cache that is gone: the keys go and the body returns to its authored pose.
	ctrl->Stop();
	std::error_code removed;
	fs::remove_all(dir/"caches"/"drop", removed);
	bool changed = false;
	std::string cleared;
	Job* j = dynamic_cast<Job*>(job);
	Check(j && j->RefreshTransformSources(changed, cleared) && changed, "a cleared cache is noticed", cleared);
	position(p);
	Check(std::fabs(p.x) < 1e-12 && std::fabs(p.y - 0.5) < 1e-12 && std::fabs(p.z) < 1e-12, "the body is back at its authored pose",
		std::to_string(p.y));
	Check(j && !j->GetScene()->GetAnimator()->AreThereAnyKeyframedObjects(), "its keyframes are gone");
	Check(j && j->RefreshTransformSources(changed, cleared) && !changed, "nothing more to refresh");
	delete ctrl;
	rasterizer->release();
	preview->release();
	polish->release();
	job->release();
	TrackJobs(SimulationBakeManager::Instance());
}

// ---------------------------------------------------------------- D

// A cache deleted by something other than the manager (the user, a cleaner):
// playback fails with a clear message at once, and the manager notices on its
// own (a stat of the manifest, no verification): the job says so, the counter
// and the frames generation move, the status reads missing, and the refresh
// drops the frames the consumer still showed.
// ---------------------------------------------------------------- Q

// Doc 94 Q6: the Simulations panel's Resume for a harness (sim_bake{resume:true}): confined as a labelled bake.
void TestHarnessResume(const fs::path& root)
{
	std::printf("Q6: a harness resumes a partial bake, confined (doc 94 Q6)\n");
	using J = JsonValue;
	SimulationBakeManager& m = SimulationBakeManager::Instance();
	m.SetSettings(Settings(root));
	const fs::path dir = fs::weakly_canonical(PrivateDir(root, "resume"));
	const fs::path outside = fs::weakly_canonical(PrivateDir(root, "resume-outside"));
	const fs::path scene = dir/"res.RISEscene";
	const std::string label = "harness:claude-code#7";
	WriteText(scene, std::string(Header) + Camera() + Cloth("flag", 12, Pace(70)) + Consumer("geo_flag", "flag.surface") +
		Cloth("out", 12, Pace(70) + "\tcache\t" + (outside/"out").string() + "\n", "0.6 1 0.5"));
	std::string error;
	auto mcp = External(scene, label.c_str(), Agent::McpSessionClass::Headless);
	if (!mcp) return;
	const auto resume = [&](const char* sim) { return Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString(sim)}, {"resume", J::MakeBool(true)}})); };
	// Shape: one named simulation, nothing else.
	for (const auto& bad : {Obj({{"all", J::MakeBool(true)}, {"resume", J::MakeBool(true)}}),
	                        Obj({{"simulation", J::MakeString("flag")}, {"force", J::MakeBool(true)}, {"resume", J::MakeBool(true)}}),
	                        Obj({{"simulation", J::MakeString("flag")}, {"resume", J::MakeString("yes")}})})
	{
		const JsonValue e = Tool(*mcp, "sim_bake", bad);   // the envelope's error, or the isError result's text
		Check((e.has("error") ? e.get("error").get("code") : e.get("code")).asNumber() == -32602,
			"sim_bake " + Agent::JsonSerialize(bad) + " is -32602", Agent::JsonSerialize(e));
	}
	JsonValue r = resume("flag");
	Check(r.has("ok") && !r.get("ok").asBool() && r.get("message").asString().find("nothing to resume") != std::string::npos &&
		!fs::exists(dir/"caches"/"flag"), "nothing baked yet: resume is refused and writes nothing", Agent::JsonSerialize(r));
	// A labelled bake, stopped at a checkpoint.
	r = Tool(*mcp, "sim_bake", Obj({{"simulation", J::MakeString("flag")}}));
	const std::uint64_t first = static_cast<std::uint64_t>(r.get("jobId").asNumber());
	BakeJob j;
	Check(r.get("ok").asBool() && WaitFor([&] { m.Job(first, j); return j.state == BakeJobState::Running && j.framesWritten >= 3; }, 20),
		"the harness's bake runs", Describe(j));
	r = Tool(*mcp, "sim_cancel", Obj({{"jobId", J::MakeNumber(static_cast<double>(first))}}));
	j = WaitJob(m, first, 20);
	Check(j.state == BakeJobState::Stopped && j.resumable && j.framesWritten < 12, "stopped, resumable", Describe(j));
	const std::uint64_t stoppedAt = j.framesWritten;
	// The shared limit counts a resume.
	{
		BakeManagerSettings none = Settings(root);
		none.labelledBakesAtOnce = 0;
		m.SetSettings(none);
		r = resume("flag");
		Check(!r.get("ok").asBool() && r.get("message").asString().find("too many bakes") != std::string::npos,
			"a resume counts against the harness bake limit", Agent::JsonSerialize(r));
		m.SetSettings(Settings(root));
	}
	r = resume("flag");
	const std::uint64_t resumed = static_cast<std::uint64_t>(r.get("jobId").asNumber());
	Check(r.get("ok").asBool() && resumed != first && r.get("jobs").size() == 1 && r.get("jobs").at(0).get("resume").asBool(),
		"sim_bake{resume:true} continues it", Agent::JsonSerialize(r));
	j = WaitJob(m, resumed, 30);
	Check(j.state == BakeJobState::Finished && j.resume && j.requester == label && j.framesWritten == 12,
		"MONEY: the resume finishes the partial cache, labelled with the session", Describe(j) + " requester " + j.requester);
	{
		std::ifstream log(j.logFile);
		std::string argv;
		std::getline(log, argv);
		Check(argv.find(" resume ") != std::string::npos && argv.find("--expect-cache flag=" + (dir/"caches"/"flag").string()) != std::string::npos &&
			argv.find("--expect-root") != std::string::npos && argv.find("--expect-key flag=") != std::string::npos &&
			argv.find("--requester " + label) != std::string::npos && argv.find("--wall-limit") != std::string::npos,
			"MONEY: the resumed worker is confined: the cache literal, the root, the key, the label and the limits", argv);
		Check(stoppedAt > 0 && argv.find("--force") == std::string::npos, "and it is a resume, never a rebake");
	}
	r = resume("flag");
	Check(!r.get("ok").asBool() && r.get("message").asString().find("is complete") != std::string::npos, "a complete cache has nothing to resume",
		Agent::JsonSerialize(r));
	// A partial cache outside <root>/caches/ (the user's own bake, stopped) is not the harness's to append to.
	{
		BakeRequest user;
		user.simulations = {"out"};
		std::vector<std::uint64_t> ids;
		Check(m.RequestBake(Snapshot(scene), user, ids, error) && ids.size() == 1, "the user bakes `out` outside the root", error);
		if (!ids.empty()) {
			WaitFor([&] { m.Job(ids[0], j); return j.state == BakeJobState::Running && j.framesWritten >= 2; }, 20);
			m.Stop(ids[0], false, error);
			j = WaitJob(m, ids[0], 20);
			const auto before = Sealed(outside/"out");
			r = resume("out");
			Check(j.state == BakeJobState::Stopped && !r.get("ok").asBool() &&
				r.get("message").asString().find("only inside " + (dir/"caches").string() + "/") != std::string::npos,
				"MONEY: a partial cache outside <root>/caches/ is refused, as sim_bake refuses it", Agent::JsonSerialize(r));
			Check(Sealed(outside/"out") == before && m.Jobs(SimulationBakeManager::SceneKey(scene)).back().id == ids[0],
				"no job was queued and the outside cache is untouched");
		}
	}
	// A coupled simulation resumes as its run (a hand-made snapshot: nothing starts).
	{
		BakeSceneSnapshot s;
		s.scene = scene;
		SceneSimulationStatus member, group;
		member.name = "member"; member.keyword = "cloth_simulation"; member.solverId = "cloth.shell"; member.cacheDir = dir/"caches"/"member";
		member.state = SceneSimulationState::Partial;
		group.name = "grp"; group.keyword = kSimulationGroupKeyword; group.cacheDir = dir/"caches"/"grp"; group.upstream = {"member"};
		s.simulations = {member, group};
		BakeRequest policy;
		policy.requester = label;
		policy.admit = [](const SceneSimulationStatus&) { return std::string(); };
		std::uint64_t id = 0;
		Check(!m.Resume(s, "member", policy, id, error) && error.find("coupled run of simulation_group `grp`") != std::string::npos,
			"a group member's resume is refused, naming the run to bake", error);
		policy.admit = nullptr;
		s.simulations = {member};
		Check(!m.Resume(s, "member", policy, id, error) && error.find("needs a cache policy") != std::string::npos,
			"a labelled resume without a cache policy is refused", error);
	}
	// The worker: a confined resume appends only to a partial cache of the key the file plans.
	{
		std::string log;
		const auto sealed = Sealed(dir/"caches"/"flag");
		const std::vector<std::string> confined = {"resume", "--expect-cache", "flag=" + (dir/"caches"/"flag").string(), "--", scene.string(), "flag"};
		int rc = RunWorker(confined, log);
		Check(rc != WorkerFinished && log.find("nothing to resume") != std::string::npos && log.find("complete") != std::string::npos &&
			log.find("nothing was written") != std::string::npos, "MONEY: a confined resume of a complete cache fails and says so", log);
		rc = RunWorker({"resume", "--", scene.string(), "flag"}, log);
		Check(rc == WorkerFinished && log.find("nothing to resume") != std::string::npos, "(the user's own resume is unchanged: nothing to do)", log);
		// The file now plans another key: the cache is stale, not this key's partial cache.
		std::string changed = Cloth("flag", 12, Pace(70));
		changed.replace(changed.find("substeps\t4"), 10, "substeps\t5");
		WriteText(scene, std::string(Header) + Camera() + changed + Consumer("geo_flag", "flag.surface"));
		rc = RunWorker(confined, log);
		Check(rc != WorkerFinished && log.find("nothing to resume") != std::string::npos && log.find("stale") != std::string::npos,
			"MONEY: a confined resume of a cache of another key fails, appending nothing", log);
		Check(Sealed(dir/"caches"/"flag") == sealed, "the cache is byte for byte what it was");
	}
	TrackJobs(m);
}

void TestCacheDeleted(const fs::path& root)
{
	std::printf("D: a cache deleted outside the manager\n");
	SimulationBakeManager::Instance().SetSettings(Settings(root));
	const fs::path dir = PrivateDir(root, "deleted");
	const fs::path path = dir/"gone.RISEscene";
	WriteText(path, std::string(Header) + "film\n{\n\twidth 64\n\theight 36\n}\n\n" + Camera() +
		Cloth("flag", 6, "") + Consumer("geo_flag", "flag.surface"));
	IJobPriv* job = nullptr;
	IRasterizer* rasterizer = nullptr;
	IRayCaster* preview = nullptr;
	IRayCaster* polish = nullptr;
	if (!RISE_CreateJobPriv(&job) || !job || !job->LoadAsciiSceneViaCst(path.string().c_str()) ||
		!Implementation::CreateInteractiveMaterialPreviewPipeline(&rasterizer, &preview, &polish)) {
		Check(false, "a live controller over the scene");
		if (job) job->release();
		return;
	}
	SceneEditController* ctrl = new SceneEditController(*job, rasterizer);
	ctrl->Start();
	SimulationBakeManager& manager = SimulationBakeManager::Instance();
	const std::string key = SimulationBakeManager::SceneKey(path);
	auto* mesh = dynamic_cast<Implementation::SimulatedMeshGeometry*>(job->GetGeometries()->GetItem("geo_flag"));
	char error[512] = {};
	bool refreshed = false;
	unsigned long long jobId = 0;
	Check(RISE_API_SceneEditController_SimulationBake(ctrl, "flag", false, &jobId, error, sizeof error) && jobId != 0, "C API bake", error);
	BakeJob done = WaitJob(manager, jobId, 40);
	Check(done.state == BakeJobState::Finished && !done.cacheMissing, "the bake finishes with its cache", Describe(done));
	Check(WaitFor([&] {
		RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error);
		return refreshed;
	}, 10), "the baked frames bind", error);
	Check(mesh && mesh->HasSource(), "the consumer shows the baked frames");
	manager.VerifyCaches();   // (jobs of earlier sections whose scratch caches were removed are marked too)
	{ BakeJob intact; Check(manager.LatestJob(key, "flag", intact) && !intact.cacheMissing, "an intact cache is not reported"); }
	std::vector<SceneSimulationStatus> statuses;
	std::string why;
	Check(ctrl->GetSimulations(statuses, why) && statuses.size() == 1 && statuses[0].state == SceneSimulationState::Complete,
		"the status is complete");
	// Delete the cache directory behind the manager's back.
	ctrl->Stop();
	const std::uint64_t counter0 = manager.ChangeCounter(), generation0 = manager.FramesGeneration(key);
	std::error_code removed;
	fs::remove_all(dir/"caches"/"flag", removed);
	Check(!removed && !fs::exists(dir/"caches"/"flag"), "the cache is deleted");
	// Playback fails at once, with the reason, instead of serving what it had.
	std::string playError;
	Check(mesh && !mesh->PrepareAssetForRender(RenderTimeSupport{0.1, 0.1, 0.1}, playError, nullptr) &&
		playError.find("deleted from disk") != std::string::npos && playError.find("bake the simulation again") != std::string::npos,
		"preparing a frame fails with a clear message", playError);
	Check(mesh && !mesh->PrepareAssetForRender(RenderTimeSupport{0.1, 0.1, 0.1}, playError, nullptr),
		"and keeps failing (no memoised frame is served)");
	// The manager notices without any bake event: on its own cadence (the monitor), or at once on request.
	Check(WaitFor([&] { BakeJob j; return manager.LatestJob(key, "flag", j) && j.cacheMissing; }, 10), "the manager noticed the deletion by itself");
	BakeJob j;
	Check(manager.LatestJob(key, "flag", j) && j.cacheMissing && !j.resumable && j.state == BakeJobState::Finished &&
		j.lastError.find("deleted from disk") != std::string::npos, "the job says the cache is gone", Describe(j));
	Check(manager.ChangeCounter() > counter0 && manager.FramesGeneration(key) > generation0,
		"the change counter and the frames generation moved");
	const std::uint64_t counter1 = manager.ChangeCounter();
	manager.VerifyCaches();
	{ BakeJob again; Check(manager.LatestJob(key, "flag", again) && again.changeCounter == j.changeCounter, "noticed once: the job is not touched again"); }
	(void)counter1;
	statuses.clear();
	Check(ctrl->GetSimulations(statuses, why) && statuses.size() == 1 && statuses[0].state == SceneSimulationState::Missing,
		"the status reads missing", statuses.empty() ? why : SceneSimulationStateName(statuses[0].state));
	// The refresh drops the frames and says why.
	refreshed = false;
	bool ok = true;
	Check(WaitFor([&] {
		ok = RISE_API_SceneEditController_RefreshSimulationFrames(ctrl, &refreshed, error, sizeof error);
		return refreshed;
	}, 10), "the refresh runs");
	Check(!ok && std::string(error).find("deleted from disk") != std::string::npos, "and reports that the cache is gone", error);
	Check(mesh && !mesh->HasSource() && mesh->Hidden(), "the consumer no longer shows stale frames");
	// A new bake is a new job on the same directory: the deleted cache is not held against it.
	Check(RISE_API_SceneEditController_SimulationBake(ctrl, "flag", false, &jobId, error, sizeof error) && jobId != 0, "bake again", error);
	done = WaitJob(manager, jobId, 40);
	Check(done.state == BakeJobState::Finished && !done.cacheMissing, "the new bake finishes", Describe(done));
	manager.VerifyCaches();
	{ BakeJob fresh; Check(manager.LatestJob(key, "flag", fresh) && fresh.id == jobId && !fresh.cacheMissing &&
		fs::exists(dir/"caches"/"flag"/"manifest.cbor"), "and its cache is intact"); }
	delete ctrl;
	rasterizer->release();
	preview->release();
	polish->release();
	job->release();
	TrackJobs(manager);
}

} // namespace

int main(int argc, char** argv)
{
	if (argc >= 2 && std::string(argv[1]) == "--rise-sim-worker") {
		RegisterTestSolvers();
		return WorkerMain(argc - 1, argv + 1);
	}
	if (argc >= 3 && std::string(argv[1]) == "--stub-worker") return StubWorker(argv[2]);
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::printf("SimulationBakeManagerTest (simulation M5)\n");
	g_self = CurrentExecutablePath();
	if (g_self.empty()) g_self = fs::absolute(argv[0]);
	RegisterTestSolvers();
	const fs::path root = RISE::TestSupport::ScratchRunDir("rise_bake_manager_", "suite");
	std::error_code ec;
	// Never the real per-user simulation cache (the harness sets this per test).
#ifndef _WIN32
	::setenv("RISE_SIMULATION_CACHE_DIR", (root/"user-cache").string().c_str(), 0);
#endif
	fs::create_directories(root, ec);
	fs::permissions(root, fs::perms::owner_all, fs::perm_options::replace, ec);
	struct Teardown { ~Teardown() { KillAll(); } } teardown;
	// Every wait below has its own bound; this one is for the wait nobody thought of.
	std::atomic<bool> over{false};
	std::thread watchdog([&over] {
		for (int i = 0; i < 1500 && !over; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(200));
		if (over) return;
		std::cerr << "FAIL: the suite did not end within 300 s\n";
		std::_Exit(1);
	});
	struct Watched { std::atomic<bool>& over; std::thread& t; ~Watched() { over = true; t.join(); } } watched{over, watchdog};
	std::atexit([] { KillAll(); });
	const auto began = Clock::now();
	TestLocate(root);
	TestQueueOrder(root);
	TestGpuLock(root);
	TestStopResume(root);
	TestAdoption(root);
	TestStalePid(root);
	TestSaveRule(root);
	TestTooLargeToEvaluate(root);
	TestAgentVerbs(root);
	TestExternalBakes(root);
	TestConfinement(root);
	TestEscapes(root);
	TestCoupledStops(root);
	TestLimits(root);
	TestRecordedRequester(root);
	TestSideOutput(root);
	TestForgedRecord(root);
	TestFailClosedOptions(root);
	TestControllerRefresh(root);
	TestRigidRefresh(root);
	TestCacheDeleted(root);
	TestHarnessResume(root);
	KillAll();
	fs::remove_all(RISE::TestSupport::ScratchTestRoot("rise_bake_manager_"), ec);
	std::printf("\n%d passed, %d failed (%.1f s)\n", passes, failures,
		std::chrono::duration<double>(Clock::now() - began).count());
	return failures ? 1 : 0;
}
