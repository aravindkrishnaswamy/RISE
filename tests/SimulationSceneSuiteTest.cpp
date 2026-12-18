//////////////////////////////////////////////////////////////////////
//
//  SimulationSceneSuiteTest.cpp
//  Consolidated simulation scene integration and live-stepping tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Simulation/SimulationWorker.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SceneSimulation.h"
#include "../src/Library/Simulation/SceneInputs.h"
#include "../src/Library/Simulation/SimulationProcess.h"
#include "../src/Library/Simulation/SimulationParameterSchema.h"
#include "../src/Library/Simulation/Cloth/ClothParameterSchema.h"
#include "../src/Library/Simulation/Fire/FireParameterSchema.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Utilities/FireProductionCompute.h"
#include "../src/Library/Geometry/SimulatedMeshGeometry.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/ILogPriv.h"
#include "../src/Library/Interfaces/ILogPrinter.h"
#include "../src/Library/Job.h"
#include "../src/Library/Agent/SchemaGen.h"
#include "../src/Library/SceneEditor/ChunkDescriptorRegistry.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Objects/CSGObject.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Interfaces/IAnimator.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "TestTempDir.h"
#include <cmath>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/SceneEditor/LiveSimulation.h"
#include "../src/Library/Rendering/InteractivePelRasterizer.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Interfaces/IObject.h"
#include "../src/Library/Interfaces/IScene.h"
#include <chrono>
#include <functional>
#include <string>
#include <thread>

// ============================================================================
//  Sub-suite: SimulationSceneTest (from SimulationSceneTest.cpp)
// ============================================================================
namespace Suite_SimulationSceneTest {
// Simulation M4: simulations as scene elements (docs/SIMULATION_SOLVER_CONTRACT.md).
//
//   P  non-render pose-holder capture: exact Object chains accepted, custom/CSG nodes refused before cloning
//      (`--pose-holder-only` runs only this section)
//   A  the cloth parameter schema's defaults are what cloth.shell's Configure applies
//   B  cloth_simulation parses, describes (missing), and its consumer is an unbound, hidden mesh
//   C  `rise-sim bake <scene>` equals `rise-sim bake cloth.shell <params>` byte for byte
//   D  missing / partial / stale load behaviour; resume from the scene; predictive fails closed
//   E  the cache key changes with every keyed parameter, not with pace/threads
//   F  scene inputs: the key follows a collider object's geometry and animation, not camera,
//      lights or materials; a scene-input bake with an animated collider equals the same motion
//      given parametrically
//   G  a two-simulation chain: staleness propagates downstream; a bake of the downstream bakes
//      the upstream first
//   H  ApplyCstParamEdit on a producer updates the state and starts no bake
//   I  reference legality: unknown simulation, non-mesh output
//   L  editor and agent: the sample scenes round-trip through the CST (save -> load -> the same simulations),
//      the agent schema and the descriptor registry list the producers under category `simulation`
//   J  fire_simulation: parsing, parameter mapping, completion, key prediction and schema validation
//      (no fire solver is created: the scene keys fire without Configure)



namespace {
using namespace RISE;
using namespace RISE::Simulation;
namespace fs = std::filesystem;
using V = RISECBOR64::Value;
constexpr std::size_t budget = std::size_t(64) << 20;
int failures = 0, passes = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (condition) { ++passes; return; }
	++failures;
	std::cerr << "FAIL: " << what << (detail.empty() ? "" : " -- " + detail) << "\n";
}

int Worker(const std::vector<std::string>& args, std::string* output = nullptr)
{
	std::ostringstream out, err;
	const int code = WorkerMain(args, out, err);
	if (output) *output = out.str() + err.str();
	return code;
}

// The per-user default cache directory of simulation `name` of the scene file `scene`
// (SimulationProcess.h): where a chunk without `cache` bakes.
fs::path DefaultCache(const fs::path& scene, const std::string& name)
{
	std::string error;
	return DefaultSimulationCachePath(scene, name, error);
}

void WriteText(const fs::path& path, const std::string& text)
{
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	f << text;
}

RISECBOR64::Bytes ReadAll(const fs::path& path)
{
	std::ifstream f(path, std::ios::binary);
	return RISECBOR64::Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

std::map<std::string, RISECBOR64::Bytes> Sealed(const fs::path& dir)
{
	std::map<std::string, RISECBOR64::Bytes> files;
	std::error_code ec;
	for (const auto& e : fs::directory_iterator(dir, ec)) {
		const auto name = e.path().filename().string();
		if (name == "manifest.cbor" || e.path().extension() == ".frame" || e.path().extension() == ".static")
			files[name] = ReadAll(e.path());
	}
	return files;
}

std::string Encoded(const V& v)
{
	RISECBOR64::Bytes b;
	RISECBOR64::Encode(v, b, nullptr);
	return std::string(b.begin(), b.end());
}

struct Scene {
	IJobPriv* job = nullptr;
	Scene() = default;
	Scene(const Scene&) = delete;
	Scene& operator=(const Scene&) = delete;
	~Scene() { if (job) job->release(); }
	Job* J() const { return dynamic_cast<Job*>(job); }
};

bool Load(const fs::path& path, Scene& scene)
{
	if (!RISE_CreateJobPriv(&scene.job) || !scene.job) return false;
	return scene.job->LoadAsciiSceneViaCst(path.string().c_str());
}

std::vector<SceneSimulationStatus> Statuses(Scene& scene)
{
	std::vector<SceneSimulationStatus> s;
	std::string error;
	if (!scene.J() || !scene.J()->DescribeSimulations(s, error)) Check(false, "DescribeSimulations", error);
	return s;
}

const SceneSimulationStatus* Find(const std::vector<SceneSimulationStatus>& all, const std::string& name)
{
	for (const auto& s : all) if (s.name == name) return &s;
	return nullptr;
}

Implementation::SimulatedMeshGeometry* Mesh(Scene& scene, const char* name)
{
	IGeometryManager* g = scene.job ? scene.job->GetGeometries() : nullptr;
	return g ? dynamic_cast<Implementation::SimulatedMeshGeometry*>(g->GetItem(name)) : nullptr;
}

// ---------------------------------------------------------------- scenes

const char* const Header = "RISE ASCII SCENE 7\n";

std::string Camera(const std::string& location = "0 1 3")
{
	return "pinhole_camera\n{\n\tlocation\t" + location + "\n\tlookat\t0 0.5 0\n\tup\t0 1 0\n\tfov\t40\n}\n\n";
}

// A 9x9 sheet pinned at two corners, 6 frames.
std::string Cloth(const std::string& name, const std::string& extra, const std::string& origin = "-0.5 1 0.5")
{
	return "cloth_simulation\n{\n\tname\t" + name + "\n\tvertices_u\t9\n\tvertices_v\t9\n\tframes\t6\n\tsubsteps\t4\n"
		"\torigin\t" + origin + "\n\tpin\tu0v0\n\tpin\tu1v0\n" + extra + "}\n\n";
}

std::string Consumer(const std::string& geometry, const std::string& source, const std::string& extra = "")
{
	return "simulated_mesh_geometry\n{\n\tname\t" + geometry + "\n\tsource\t" + source + "\n\tdouble_sided\tTRUE\n" +
		extra + "}\n\nstandard_object\n{\n\tname\tobj_" + geometry + "\n\tgeometry\t" + geometry + "\n}\n\n";
}

std::string Ball(const std::string& radius = "0.3", const std::string& position = "0 0.3 0",
	const std::string& material = "")
{
	return "sphere_geometry\n{\n\tname\tgeo_ball\n\tradius\t" + radius + "\n}\n\nstandard_object\n{\n\tname\tball\n"
		"\tgeometry\tgeo_ball\n\tposition\t" + position + "\n" + material + "}\n\n";
}

// ---------------------------------------------------------------- A

void TestSchemaDefaults()
{
	std::printf("A: schema defaults vs Configure\n");
	const ParameterSchema& schema = ClothParameterSchema();
	for (const char* mode : {"bake", "interactive"}) {
		std::string error;
		auto solver = CreateSolver("cloth.shell", error);
		SolverDescription d;
		const bool ok = solver && solver->Configure(V::MapValue({{"mode", V::String(mode)}, {"vertices_u", V::Unsigned(5)},
			{"vertices_v", V::Unsigned(5)}}), EmptySceneInputs(), d, error);
		Check(ok, std::string("cloth configures in ") + mode + " mode", error);
		if (!ok) continue;
		for (const auto& p : schema.parameters) {
			if (!p.keyed || p.defaultText.empty() || p.name == "vertices_u" || p.name == "vertices_v" || p.name == "mode") {
				if (!p.keyed) Check(!d.effectiveParameters.Find(p.name), "unkeyed " + p.name + " is not an effective parameter");
				continue;
			}
			std::string text = p.defaultText;
			const std::string tag = "interactive: ";
			if (std::string(mode) == "interactive" && p.modeDefaults.rfind(tag, 0) == 0) text = p.modeDefaults.substr(tag.size());
			V expected;
			Check(SchemaValueFromText(p, text, expected, error), "schema default of " + p.name + " parses", error);
			const V* actual = d.effectiveParameters.Find(p.name);
			Check(actual && Encoded(*actual) == Encoded(expected),
				std::string(mode) + ": schema default of " + p.name + " (" + text + ") is the solver's");
		}
		// Every effective parameter the solver writes is in the schema (or a chunk field).
		for (const auto& m : d.effectiveParameters.GetMap()) {
			const bool known = FindSchemaParameter(schema, m.first) || m.first == "material" || m.first == "pins" ||
				m.first == "colliders";
			Check(known, "effective parameter " + m.first + " is described by the schema");
		}
	}
	// Enum values are the solver's: each configures, a bogus one does not.
	for (const auto& p : schema.parameters) {
		if (p.type != SchemaType::Enum) continue;
		for (const auto& v : p.values) {
			std::string error;
			auto solver = CreateSolver("cloth.shell", error);
			SolverDescription d;
			V::Members m{{"vertices_u", V::Unsigned(5)}, {"vertices_v", V::Unsigned(5)}, {p.name, V::String(v)}};
			if (p.name == "integrator" && v != "backward_euler") m.emplace_back("mode", V::String("bake"));
			Check(solver->Configure(V::MapValue(m), EmptySceneInputs(), d, error), p.name + " " + v + " configures", error);
		}
		std::string error;
		auto solver = CreateSolver("cloth.shell", error);
		SolverDescription d;
		Check(!solver->Configure(V::MapValue({{p.name, V::String("bogus")}}), EmptySceneInputs(), d, error),
			p.name + " bogus is refused");
	}
	// Ranges: the schema refuses out-of-range text before the solver sees it.
	{
		const SchemaParameter* p = FindSchemaParameter(schema, "vertices_u");
		V v;
		std::string error;
		Check(p && !SchemaValueFromText(*p, "1", v, error) && SchemaValueFromText(*p, "2", v, error), "vertices_u range");
	}
	Check(FindSolverSchema("cloth.shell") == &schema, "the cloth schema is registered beside the factory");
}

// ---------------------------------------------------------------- B, C, D

void TestBakeEquivalence(const fs::path& root)
{
	std::printf("B/C/D: describe, bake equivalence, missing / partial / stale\n");
	const fs::path dir = root/"equivalence";
	fs::create_directories(dir);
	const fs::path scenePath = dir/"flag.RISEscene";
	WriteText(scenePath, std::string(Header) + Camera() + Cloth("flag", "") + Consumer("geo_flag", "flag.surface"));
	{
		Scene scene;
		Check(Load(scenePath, scene), "a scene with a cloth_simulation and no cache loads");
		const auto all = Statuses(scene);
		Check(all.size() == 1 && all[0].name == "flag" && all[0].state == SceneSimulationState::Missing &&
			!all[0].expectedKey.empty() && all[0].framesTotal == 6 && all[0].interactive && all[0].backend == "cpu" &&
			all[0].cacheDir == DefaultCache(scenePath, "flag"),
			"describe: missing, keyed, 6 frames, default cache in the per-user folder",
			all.empty() ? "" : SceneSimulationStateName(all[0].state) + std::string(" ") + all[0].cacheDir.string());
		auto* mesh = Mesh(scene, "geo_flag");
		Check(mesh && !mesh->HasSource() && mesh->Hidden() && !mesh->TopologyBuilt(), "missing cache: the consumer is unbound and hidden");
		std::vector<Simulation::TimelineRange> ranges;
		scene.job->DescribeTimeVaryingAssets(ranges, true);
		Check(ranges.empty(), "an unbound mesh has no timeline range");
	}
	// C: rise-sim bake <scene> == rise-sim bake cloth.shell <params>.
	std::string log;
	Check(Worker({"bake", scenePath.string(), "flag"}, &log) == WorkerFinished, "rise-sim bake <scene> flag", log);
	WriteText(dir/"flag.json", "{\"vertices_u\": 9, \"vertices_v\": 9, \"frames\": 6, \"substeps\": 4, "
		"\"origin\": [-0.5, 1, 0.5], \"pins\": [{\"select\": \"u0v0\"}, {\"select\": \"u1v0\"}]}");
	Check(Worker({"bake", "cloth.shell", (dir/"flag.json").string(), (dir/"plain").string()}, &log) == WorkerFinished,
		"rise-sim bake cloth.shell <params>", log);
	{
		const auto a = Sealed(DefaultCache(scenePath, "flag")), b = Sealed(dir/"plain");
		Check(a.size() > 6 && a == b, "scene bake equals the parametric bake byte for byte (manifest, frames, statics)");
		CacheSnapshot sa, sb;
		std::string error;
		Check(CacheSnapshot::Open(DefaultCache(scenePath, "flag"), budget, sa, error) && CacheSnapshot::Open(dir/"plain", budget, sb, error) &&
			sa.Description().key == sb.Description().key && sa.Description().epoch == sb.Description().epoch,
			"same key and epoch", error);
	}
	Check(Worker({"bake", scenePath.string(), "flag"}, &log) == WorkerFinished && log.find("up to date") != std::string::npos,
		"a second scene bake skips the up-to-date simulation", log);
	Check(Worker({"status", scenePath.string()}, &log) == WorkerFinished && log.find("flag: complete") != std::string::npos,
		"rise-sim status <scene>", log);
	{
		Scene scene;
		Check(Load(scenePath, scene), "the baked scene loads");
		const auto all = Statuses(scene);
		Check(all.size() == 1 && all[0].state == SceneSimulationState::Complete && all[0].framesAvailable == 6 &&
			all[0].cacheKey == all[0].expectedKey, "describe: complete with the current key");
		auto* mesh = Mesh(scene, "geo_flag");
		Check(mesh && mesh->HasSource() && mesh->Source().VertexCount() == 81, "the consumer binds the producer's cache");
		// The timeline a scene with no animation_options shows: the animation options a frame render reads
		// (RasterizeAnimationUsingOptions, the harness render job) are that span and frame count, not the defaults.
		std::vector<Simulation::TimelineRange> ranges;
		scene.job->DescribeTimeVaryingAssets(ranges, false);
		double ts = -1, te = -1;
		unsigned int nf = 0;
		bool df = false, inv = false;
		scene.job->GetAnimationOptions(ts, te, nf, df, inv);
		Check(ranges.size() == 1 && ranges[0].end > ranges[0].start && ts == ranges[0].start && te == ranges[0].end && nf == 6,
			"no animation_options: the Job's animation options are the simulation's span and its 6 frames",
			std::to_string(ts) + " " + std::to_string(te) + " " + std::to_string(nf));
	}
	// A keyframe creates an implicit `(default)` animation (0-1, 30 frames).  That is not a declaration: the
	// simulation span still applies.
	{
		Scene scene;
		Check(Load(scenePath, scene), "the baked scene loads again for a keyframed variant");
		const bool keyed = scene.job->AddKeyframe("camera", "", "location", "0 1 3", 0.0, 0, 0) &&
			scene.job->AddKeyframe("camera", "", "location", "0 1 4", 0.5, 0, 0);
		double ts = -1, te = -1;
		unsigned int nf = 0;
		bool df = false, inv = false;
		scene.job->GetAnimationOptions(ts, te, nf, df, inv);
		std::vector<Simulation::TimelineRange> ranges;
		scene.job->DescribeTimeVaryingAssets(ranges, false);
		Check(keyed && ranges.size() == 1 && ts == ranges[0].start && te == ranges[0].end && nf == 6,
			"a keyframe's implicit default animation does not hide the simulation span",
			std::to_string(keyed) + " " + std::to_string(ts) + " " + std::to_string(te) + " " + std::to_string(nf));
	}
	// A scene that declares its animation keeps it.
	{
		const fs::path declared = dir/"flag_declared.RISEscene";
		WriteText(declared, std::string(Header) + Camera() + Cloth("flag", "\tcache\t" + DefaultCache(scenePath, "flag").string() + "\n") +
			Consumer("geo_flag", "flag.surface") + "animation_options\n{\n\ttime_start 0\n\ttime_end 10\n\tnum_frames 101\n}\n");
		Scene scene;
		Check(Load(declared, scene), "a scene with animation_options and a simulation loads");
		double ts = -1, te = -1;
		unsigned int nf = 0;
		bool df = false, inv = false;
		scene.job->GetAnimationOptions(ts, te, nf, df, inv);
		Check(ts == 0 && te == 10 && nf == 101, "a declared animation is unchanged by the simulation span", std::to_string(te) + " " + std::to_string(nf));
	}
	// Stale: another gravity; the old cache still loads and plays, marked.
	const fs::path stalePath = dir/"flag_stale.RISEscene";
	WriteText(stalePath, std::string(Header) + Camera() + Cloth("flag", "\tgravity\t0 -5 0\n\tcache\t" + DefaultCache(scenePath, "flag").string() + "\n") +
		Consumer("geo_flag", "flag.surface"));
	{
		Scene scene;
		Check(Load(stalePath, scene), "a scene whose cache is stale loads");
		const auto all = Statuses(scene);
		Check(all.size() == 1 && all[0].state == SceneSimulationState::Stale && all[0].cacheKey != all[0].expectedKey,
			"describe: stale");
		auto* mesh = Mesh(scene, "geo_flag");
		Check(mesh && mesh->HasSource(), "a stale cache still binds and plays");
	}
	// Partial, then resume from the scene.
	const fs::path partialPath = dir/"flag_partial.RISEscene";
	WriteText(partialPath, std::string(Header) + Camera() + Cloth("flag", "\tcache\tcaches/partial\n") +
		Consumer("geo_flag", "flag.surface"));
	Check(Worker({"bake", partialPath.string(), "flag", "--stop-after-frames", "2"}, &log) == WorkerStopped,
		"a scene bake stops after two frames", log);
	{
		Scene scene;
		Check(Load(partialPath, scene), "a scene whose cache is partial loads");
		const auto all = Statuses(scene);
		Check(all.size() == 1 && all[0].state == SceneSimulationState::Partial && all[0].framesAvailable >= 2 &&
			all[0].framesAvailable < 6, "describe: partial");
		auto* mesh = Mesh(scene, "geo_flag");
		Check(mesh && mesh->HasSource(), "a partial cache binds");
	}
	Check(Worker({"resume", partialPath.string(), "flag"}, &log) == WorkerFinished, "rise-sim resume <scene> flag", log);
	Check(Sealed(dir/"caches"/"partial") == Sealed(DefaultCache(scenePath, "flag")), "stop + resume from the scene equals the uninterrupted bake");
	// Predictive consumer of a missing cache fails closed; of a preview cache too.
	const fs::path predictivePath = dir/"flag_predictive.RISEscene";
	WriteText(predictivePath, std::string(Header) + Camera() + Cloth("flag", "\tcache\tcaches/none\n") +
		Consumer("geo_flag", "flag.surface", "\tfidelity\tpredictive\n"));
	{
		Scene scene;
		Check(!Load(predictivePath, scene), "a predictive consumer of a missing cache fails the load");
	}
	// The worker refuses unknown names and a bake without names.
	Check(Worker({"bake", scenePath.string(), "nonesuch"}, &log) == WorkerUsage, "unknown simulation name", log);
	Check(Worker({"bake", scenePath.string()}, &log) == WorkerUsage, "bake <scene> needs names or --all", log);
}

// ---------------------------------------------------------------- E

class NoInputs final : public ISceneInputProvider {
public:
	bool InputDependencies(const std::string&, std::vector<std::string>& s, std::string&) const override { s.clear(); return true; }
	std::shared_ptr<const ISceneInputs> Capture(const std::vector<std::string>&, const std::map<std::string, std::string>&,
		std::string&) const override { return std::make_shared<NoSceneInputs>(); }
};

std::string KeyOf(SceneSimulationGraph& graph, const V::Members& parameters, SimulationEffort effort = SimulationEffort::Full,
	SolverDescription* description = nullptr)
{
	SceneSimulationSpec spec;
	spec.keyword = "cloth_simulation";
	spec.name = "k";
	spec.solverId = "cloth.shell";
	spec.parameters = V::MapValue(parameters);
	spec.cacheDir = "/nonexistent/rise-m4-key";
	std::vector<SceneSimulationPlan> plans;
	std::string error;
	NoInputs provider;
	const std::vector<SceneSimulationSpec> specs{spec};
	if (!graph.Plan(specs, provider, plans, error, effort) || plans.size() != 1 || !plans[0].configured) {
		Check(false, "key computation configures", error + (plans.empty() ? "" : plans[0].error));
		return std::string();
	}
	if (description) *description = plans[0].description;
	return plans[0].description.cache.key;
}

// Doc 93 P5: a status runs no validation case (minutes, for some settings) and has the bake's key.
void TestEvidenceDeferral()
{
	std::printf("E2: a status in an application leaves the evidence out, not the key\n");
	SceneSimulationGraph graph;
	V::Members m{{"vertices_u", V::Unsigned(5)}, {"vertices_v", V::Unsigned(5)}, {"frames", V::Unsigned(3)}, {"air_model", V::String("normal")},
		{"air_density", V::Float(0.1234567890123 + 1e-9*static_cast<double>(std::chrono::system_clock::now().time_since_epoch().count() % 1000000))}};
	SolverDescription quick, full, again;
	const std::string key = KeyOf(graph, m, SimulationEffort::Interactive, &quick);
	Check(!key.empty() && quick.evidenceDeferred, "the validation cases of settings seen for the first time are not run");
	Check(KeyOf(graph, m, SimulationEffort::Full, &full) == key && !full.evidenceDeferred && full.evidence.cases.size() > quick.evidence.cases.size(),
		"MONEY: the full configuration has the same key, runs them, and is not served the one without");
	Check(full.cache.outputs.size() == quick.cache.outputs.size() && full.cache.count == quick.cache.count && full.cache.interval == quick.cache.interval,
		"and the same outputs and time support");
	KeyOf(graph, m, SimulationEffort::Interactive, &again);
	Check(!again.evidenceDeferred, "once run, a status has them too");
}

// Doc 93 P5: what a liquid keeps in memory is mostly its particles and fields when it publishes them.  The
// sizes are measured ones (a run of the first frames, its payloads added up).
void TestLiquidEstimate()
{
	std::printf("E4: the estimate of a liquid's live run counts what it publishes\n");
	const ParameterSchema* schema = FindSolverSchema("liquid.mac");
	const auto bytes = [&](std::uint64_t n, std::uint64_t frames, V::Members more) {
		more.emplace_back("domain_size", V::ArrayValue({V::Float(1), V::Float(1), V::Float(1)}));
		more.emplace_back("resolution", V::Unsigned(n));
		more.emplace_back("frames", V::Unsigned(frames));
		return static_cast<double>(schema->estimateSetup(V::MapValue(more), 0).bytes);
	};
	const double GiB = 1073741824;
	const auto particles = std::make_pair(std::string("publish_particles"), V::Bool(true));
	const auto fields = std::make_pair(std::string("publish_fields"), V::Bool(true));
	Check(bytes(32, 121, {particles}) > GiB, "32^3, 121 frames with particles (used 3.2 GB) is over a harness's limit", std::to_string(bytes(32, 121, {particles})/GiB));
	Check(bytes(24, 2900, {particles, fields}) > 7.6e9, "24^3, 2,900 frames with particles and fields (7.6 GB and growing)", std::to_string(bytes(24, 2900, {particles, fields})/GiB));
	Check(bytes(20, 121, {particles, {"particles_per_cell", V::Unsigned(256)}}) > 5.8e9, "20^3 with 256 particles a cell (5.8 GB and growing)");
	Check(bytes(24, 1001, {fields}) - bytes(24, 1001, {}) > 0.27e9, "fields count (282 kB a frame)");
	Check(bytes(32, 121, {}) > 121*744e3, "a broken-up surface without particles (745 kB a frame)", std::to_string(bytes(32, 121, {})/1e6));
	Check(bytes(24, 121, {}) < 0.2*GiB && bytes(32, 121, {}) < 0.3*GiB, "and an ordinary small liquid is far under the limit", std::to_string(bytes(32, 121, {})/GiB));
}

// Doc 93 P5: what a status configures in this process is bounded for several simulations together, and
// for a coupled run as a whole.
void TestInteractiveLimits()
{
	std::printf("E3: several simulations, and a coupled run, against the limits of a status\n");
	{
		SceneSimulationGraph graph;
		std::vector<SceneSimulationSpec> specs(3);
		for (std::size_t i = 0; i < specs.size(); ++i) {
			specs[i].keyword = "cloth_simulation";
			specs[i].name = "s" + std::to_string(i);
			specs[i].solverId = "cloth.shell";
			specs[i].parameters = V::MapValue({{"vertices_u", V::Unsigned(21 + i)}, {"vertices_v", V::Unsigned(20)}, {"frames", V::Unsigned(3)}});
			specs[i].cacheDir = "/nonexistent/rise-p5-" + specs[i].name;
		}
		const double one = FindSolverSchema("cloth.shell")->estimateSetup(specs[0].parameters, 0).configureSeconds;
		graph.ForTest_SetInteractiveLimits(2.5*one, std::uint64_t(1) << 30);
		NoInputs provider;
		std::string error;
		std::vector<SceneSimulationPlan> plans;
		for (int round = 0; round < 2; ++round) {
			Check(graph.Plan(specs, provider, plans, error, SimulationEffort::Interactive) && plans.size() == 3, "a plan", error);
			std::vector<SceneSimulationStatus> rows;
			Check(graph.Describe(specs, provider, rows, error, SimulationEffort::Interactive) && rows.size() == 3 &&
				!rows[0].pending && rows[2].pending, "a waiting row says that it only waits (a panel reads it again)", error);
			Check(plans[0].configured && plans[1].configured && plans[2].notEvaluated && plans[2].error.find("not evaluated yet") == 0 && graph.ConfigureCount() == 2,
				"two fit the allowance, the third waits (round " + std::to_string(round) + ")", plans[2].error);
		}
		Check(graph.Plan(specs, provider, plans, error) && plans[2].configured, "a full plan has no limit", plans[2].error);
		Check(graph.Plan(specs, provider, plans, error, SimulationEffort::Interactive) && plans[2].configured, "and what it worked out serves a status", plans[2].error);
	}
	{
		// Three that fail to configure, then a valid one: failures are remembered, so it gets its turn.
		SceneSimulationGraph graph;
		std::vector<SceneSimulationSpec> specs(4);
		for (std::size_t i = 0; i < specs.size(); ++i) {
			specs[i].keyword = "cloth_simulation";
			specs[i].name = "s" + std::to_string(i);
			specs[i].solverId = "cloth.shell";
			V::Members m{{"vertices_u", V::Unsigned(21)}, {"vertices_v", V::Unsigned(20)}, {"frames", V::Unsigned(3 + i)}};
			if (i < 3) m.emplace_back("pins", V::ArrayValue({V::MapValue({{"select", V::String("nowhere")}})}));
			specs[i].parameters = V::MapValue(m);
			specs[i].cacheDir = "/nonexistent/rise-p5-" + specs[i].name;
		}
		const double one = FindSolverSchema("cloth.shell")->estimateSetup(specs[0].parameters, 0).configureSeconds;
		graph.ForTest_SetInteractiveLimits(2.5*one, std::uint64_t(1) << 30, /*windowMilliseconds=*/100);
		NoInputs provider;
		std::string error;
		std::vector<SceneSimulationStatus> rows;
		bool settled = false;
		int polls = 0;
		for (; polls < 100 && !settled; ++polls) {   // ten seconds, a hundred windows
			if (!graph.Describe(specs, provider, rows, error, SimulationEffort::Interactive) || rows.size() != 4) break;
			settled = std::none_of(rows.begin(), rows.end(), [](const auto& r) { return r.pending; });
			std::this_thread::sleep_for(std::chrono::milliseconds(105));
		}
		Check(settled && !rows[3].expectedKey.empty(), "MONEY: a valid simulation behind three that fail is worked out, and no row waits for ever",
			std::to_string(polls) + " polls: " + (rows.size() == 4 ? rows[3].error : error));
		Check(rows.size() == 4 && rows[0].state == SceneSimulationState::Failed && rows[2].state == SceneSimulationState::Failed && !rows[2].error.empty(),
			"and the failures say what is wrong", rows.size() == 4 ? rows[2].error : error);
	}
	{
		Scene scene;
		Check(Load("scenes/Tests/Simulation/rigid_cloth_trampoline.RISEscene", scene), "the trampoline scene loads (run from the repository's root)");
		Job* job = scene.job ? dynamic_cast<Job*>(scene.job) : nullptr;
		if (!job) return;
		const auto evaluated = [&](bool want) {
			const auto all = Statuses(scene);
			bool ok = all.size() == 3;
			for (const auto& s : all) {
				ok = ok && s.notEvaluated != want && (s.keyword == kSimulationGroupKeyword || s.expectedKey.empty() != want);
				if (!want) ok = ok && s.error.find("too large to evaluate here") != std::string::npos;
			}
			return ok;
		};
		job->SimulationGraph().ForTest_SetInteractiveLimits(0, 0);
		Check(evaluated(false), "over the limits no member of a coupled run has a key, and the group says why");
		job->SimulationGraph().ForTest_SetInteractiveLimits(10, std::uint64_t(1) << 34);
		Check(evaluated(true), "under them all do");
		const auto quick = Statuses(scene);
		job->SetSimulationEffort(SimulationEffort::Full);
		const auto full = Statuses(scene);
		for (std::size_t i = 0; i < quick.size() && i < full.size(); ++i)
			Check(quick[i].expectedKey == full[i].expectedKey, "with the key a bake gives " + quick[i].name);
	}
}

void TestKeySensitivity()
{
	std::printf("E: the key changes with every keyed parameter\n");
	SceneSimulationGraph graph;
	const V::Members base{{"vertices_u", V::Unsigned(5)}, {"vertices_v", V::Unsigned(5)}, {"frames", V::Unsigned(3)}};
	const std::string key = KeyOf(graph, base);
	Check(!key.empty() && KeyOf(graph, base) == key, "the key is reproducible");
	const std::uint64_t configures = graph.ConfigureCount();
	KeyOf(graph, base);
	Check(graph.ConfigureCount() == configures, "an unchanged configuration is not configured again (memo)");
	// One different, valid value per keyed parameter (schema text form).
	const std::map<std::string, std::string> changed = {
		{"mode", "interactive"}, {"integrator", "backward_euler"}, {"size_u", "1.5"}, {"size_v", "0.5"},
		{"vertices_u", "6"}, {"vertices_v", "7"}, {"triangulation", "consistent"}, {"bending_model", "hinges"},
		{"origin", "0 1 0"}, {"axis_u", "1 0 0.1"}, {"axis_v", "0 0.1 -1"}, {"stretch_u", "1.1"}, {"stretch_v", "0.9"},
		{"frames", "4"}, {"frame_rate", "24"}, {"substeps", "3"}, {"gravity", "0 -5 0"}, {"contact", "penalty"},
		{"contact_stiffness", "2e5"}, {"contact_thickness", "0.003"}, {"barrier_stiffness", "2e5"},
		{"contact_activation", "0.002"}, {"friction", "0.4"}, {"friction_velocity", "0.002"},
		{"self_collision", "TRUE"}, {"self_friction", "0.4"}, {"pressure", "1"}, {"drag_coefficient", "0.5"}, {"air_density", "1.0"},
		{"air_model", "normal"}, {"lift_slope", "2.5"}, {"skin_friction", "0.01"}, {"air_viscosity", "2e-5"}, {"added_mass", "0.5"},
		{"damping", "FALSE"}, {"newton_tolerance", "0.002"}, {"newton_iterations", "20"}, {"cg_tolerance", "1e-5"},
		{"cg_iterations", "1000"}, {"linear_solver", "pcg"}};
	const ParameterSchema& schema = ClothParameterSchema();
	std::size_t tested = 0;
	for (const auto& p : schema.parameters) {
		const auto c = changed.find(p.name);
		if (!p.keyed) {
			V v;
			std::string error;
			Check(SchemaValueFromText(p, p.name == "threads" ? "2" : "5", v, error), "unkeyed value parses", error);
			V::Members m = base;
			m.emplace_back(p.name, v);
			Check(KeyOf(graph, m) == key, "unkeyed " + p.name + " leaves the key unchanged");
			continue;
		}
		Check(c != changed.end(), "a test value for keyed parameter " + p.name);
		if (c == changed.end()) continue;
		V v;
		std::string error;
		Check(SchemaValueFromText(p, c->second, v, error), p.name + " test value parses", error);
		V::Members m;
		for (const auto& b : base) if (b.first != p.name) m.push_back(b);
		m.emplace_back(p.name, v);
		const std::string k = KeyOf(graph, m);
		Check(!k.empty() && k != key, "changing " + p.name + " changes the key");
		++tested;
	}
	// Chunk fields: material, pins, colliders.
	for (const auto& extra : std::vector<std::pair<std::string, V>>{
		{"material", V::String("denim-twill")},
		{"pins", V::ArrayValue({V::MapValue({{"select", V::String("u0v0")}})})},
		{"colliders", V::ArrayValue({V::MapValue({{"type", V::String("plane")}, {"point", V::ArrayValue({V::Float(0), V::Float(0), V::Float(0)})}})})}}) {
		V::Members m = base;
		m.push_back(extra);
		Check(KeyOf(graph, m) != key, "changing " + extra.first + " changes the key");
	}
	Check(tested == changed.size(), "every keyed schema parameter was varied");
}

// ---------------------------------------------------------------- F

std::string ColliderScene(const std::string& ball, const std::string& extra = "", const std::string& camera = "0 1 3")
{
	return std::string(Header) + Camera(camera) + ball + extra +
		Cloth("drape", "\tcollider_object\tball\n\tcache\tcaches/drape\n", "-0.5 0.62 0.5") + Consumer("geo_drape", "drape.surface");
}

std::string KeyOfScene(const fs::path& path, const std::string& text, const char* name = "drape")
{
	WriteText(path, text);
	Scene scene;
	if (!Load(path, scene)) { Check(false, "scene loads: " + path.filename().string()); return std::string(); }
	const auto all = Statuses(scene);
	const SceneSimulationStatus* s = Find(all, name);
	if (!s || s->expectedKey.empty()) { Check(false, "scene key: " + path.filename().string(), s ? s->error : ""); return std::string(); }
	return s->expectedKey;
}

void TestSceneInputs(const fs::path& root)
{
	std::printf("F: scene inputs\n");
	const fs::path dir = root/"inputs";
	fs::create_directories(dir);
	const std::string timeline = "timeline\n{\n\telement_type\tobject\n\telement\tball\n\tparam\tposition\n\n"
		"\ttime\t0.0\n\tvalue\t0 0.3 0\n\n\ttime\t1.0\n\tvalue\t0.6 0.3 0\n}\n\n";
	const std::string base = KeyOfScene(dir/"base.RISEscene", ColliderScene(Ball()));
	Check(!base.empty() && base == KeyOfScene(dir/"again.RISEscene", ColliderScene(Ball())), "the scene key is reproducible");
	Check(KeyOfScene(dir/"radius.RISEscene", ColliderScene(Ball("0.25"))) != base, "the collider's geometry enters the key");
	Check(KeyOfScene(dir/"position.RISEscene", ColliderScene(Ball("0.3", "0.1 0.3 0"))) != base, "the collider's transform enters the key");
	const std::string animated = KeyOfScene(dir/"animated.RISEscene", ColliderScene(Ball(), timeline));
	Check(!animated.empty() && animated != base, "the collider's animation enters the key");
	std::string other = timeline;
	other.replace(other.find("0.6 0.3 0"), 9, "0.7 0.3 0");
	Check(KeyOfScene(dir/"animated2.RISEscene", ColliderScene(Ball(), other)) != animated, "a changed keyframe changes the key");
	// Unrelated edits.
	const std::string light = "omni_light\n{\n\tname\tlamp\n\tpower\t10\n\tcolor\t1 1 1\n\tposition\t0 3 0\n}\n\n";
	const std::string material = "uniformcolor_painter\n{\n\tname\tpnt\n\tcolor\t0.5 0.1 0.1\n}\n\nlambertian_material\n"
		"{\n\tname\tred\n\treflectance\tpnt\n}\n\n";
	Check(KeyOfScene(dir/"camera.RISEscene", ColliderScene(Ball(), "", "1 2 4")) == base, "a camera edit leaves the key");
	Check(KeyOfScene(dir/"light.RISEscene", ColliderScene(Ball(), light)) == base, "a light leaves the key");
	Check(KeyOfScene(dir/"material.RISEscene", material + ColliderScene(Ball("0.3", "0 0.3 0", "\tmaterial\tred\n"))) == base,
		"the collider's material leaves the key");
	const std::string bystander = "box_geometry\n{\n\tname\tgeo_box\n\twidth\t1\n\theight\t1\n\tdepth\t1\n}\n\n"
		"standard_object\n{\n\tname\tbox\n\tgeometry\tgeo_box\n\tposition\t3 0 0\n}\n\n";
	Check(KeyOfScene(dir/"bystander.RISEscene", ColliderScene(Ball(), bystander)) == base, "an unrelated object leaves the key");

	// SampleTransform is pure: sampling at other times does not move the scene's object.
	{
		WriteText(dir/"pure.RISEscene", ColliderScene(Ball(), timeline));
		Scene scene;
		Check(Load(dir/"pure.RISEscene", scene), "animated collider scene loads");
		IObjectPriv* ball = scene.job->GetObjects()->GetItem("ball");
		const Matrix4 before = ball->GetFinalTransformMatrix();
		Simulation::SceneObjectInputProvider provider(*scene.job->GetScene(),
			[&](const IGeometry* g, SimulatedGeometryBinding& b) { return scene.J()->SimulatedGeometryBindingOf(g, b); });
		std::string error;
		auto inputs = provider.Capture({"ball"}, {}, error);
		RigidTransform t;
		Check(inputs && inputs->SampleTransform("ball", 0.5, t, error) && std::fabs(t.translation[0] - 0.3) < 1e-12 &&
			std::fabs(t.translation[1] - 0.3) < 1e-12, "SampleTransform evaluates the keyframes (x = 0.3 at t = 0.5)", error);
		const Matrix4 after = ball->GetFinalTransformMatrix();
		Check(std::memcmp(&before, &after, sizeof(Matrix4)) == 0, "sampling does not pose the live scene");
		std::shared_ptr<const RISECBOR64::Bytes> bytes;
		std::string codec;
		MeshFrame frame;
		Check(inputs->Sample("ball", 1.0, bytes, codec, error) && codec == "mesh.v1" && bytes &&
			DecodeMesh(*bytes, budget, frame, error) && !frame.positions.empty(), "Sample returns a world-space mesh.v1", error);
	}

	// A scene-input bake with an animated collider equals the same motion given parametrically.
	{
		// The ball moves +x at 0.6 m/s (linear keyframes); the cloth falls on it.
		const fs::path scenePath = dir/"moving.RISEscene";
		WriteText(scenePath, ColliderScene(Ball("0.3", "0 0.3 0"), timeline));
		std::string log;
		Check(Worker({"bake", scenePath.string(), "drape"}, &log) == WorkerFinished, "bake with an animated scene collider", log);
		Scene scene;
		Check(Load(scenePath, scene), "moving scene loads");
		Simulation::SceneObjectInputProvider provider(*scene.job->GetScene(),
			[&](const IGeometry* g, SimulatedGeometryBinding& b) { return scene.J()->SimulatedGeometryBindingOf(g, b); });
		std::string error;
		auto inputs = provider.Capture({"ball"}, {}, error);
		std::shared_ptr<const RISECBOR64::Bytes> bytes;
		std::string codec;
		MeshFrame mesh;
		Check(inputs && inputs->Sample("ball", 0.0, bytes, codec, error) && DecodeMesh(*bytes, budget, mesh, error),
			"the collider's world mesh at t = 0", error);
		V::Values vs, ts;
		for (std::uint32_t bits : mesh.positions) { float f; std::memcpy(&f, &bits, 4); vs.push_back(V::Float(f)); }
		for (std::uint32_t k : mesh.indices) ts.push_back(V::Unsigned(k));
		V::Members params{{"vertices_u", V::Unsigned(9)}, {"vertices_v", V::Unsigned(9)}, {"frames", V::Unsigned(6)},
			{"substeps", V::Unsigned(4)}, {"origin", V::ArrayValue({V::Float(-0.5), V::Float(0.62), V::Float(0.5)})},
			{"pins", V::ArrayValue({V::MapValue({{"select", V::String("u0v0")}}), V::MapValue({{"select", V::String("u1v0")}})})},
			{"colliders", V::ArrayValue({V::MapValue({{"type", V::String("mesh")}, {"vertices", V::ArrayValue(vs)},
				{"triangles", V::ArrayValue(ts)}, {"motion", V::MapValue({{"type", V::String("translate")},
				{"velocity", V::ArrayValue({V::Float(0.6), V::Float(0), V::Float(0)})}})}})})}};
		RISECBOR64::Bytes cbor;
		RISECBOR64::Encode(V::MapValue(params), cbor, &error);
		std::ofstream(dir/"moving.cbor", std::ios::binary).write(reinterpret_cast<const char*>(cbor.data()),
			static_cast<std::streamsize>(cbor.size()));
		Check(Worker({"bake", "cloth.shell", (dir/"moving.cbor").string(), (dir/"moving_parametric").string()}, &log) ==
			WorkerFinished, "the same motion given parametrically bakes", log);
		CacheSnapshot a, b;
		Check(CacheSnapshot::Open(dir/"caches"/"drape", budget, a, error) && CacheSnapshot::Open(dir/"moving_parametric", budget, b, error),
			"both caches open", error);
		double worst = 0, worstVelocity = 0;
		std::size_t differingFrames = 0;
		bool same = a.Entries().size() == b.Entries().size() && !a.Entries().empty();
		for (std::size_t i = 0; same && i < a.Entries().size(); ++i) {
			std::shared_ptr<const RISECBOR64::Bytes> pa, pb;
			MeshFrame fa, fb;
			same = a.Read(a.Entries()[i].index, "surface", budget, pa, error) == FrameStatus::Ready &&
				b.Read(b.Entries()[i].index, "surface", budget, pb, error) == FrameStatus::Ready &&
				DecodeMesh(*pa, budget, a.Resolver(), fa, error) && DecodeMesh(*pb, budget, b.Resolver(), fb, error) &&
				fa.positions.size() == fb.positions.size();
			for (std::size_t k = 0; same && k < fa.positions.size(); ++k) {
				float x, y;
				std::memcpy(&x, &fa.positions[k], 4);
				std::memcpy(&y, &fb.positions[k], 4);
				worst = std::max(worst, static_cast<double>(std::fabs(x - y)));
			}
			for (std::size_t k = 0; same && k < fa.velocities.size() && k < fb.velocities.size(); ++k) {
				float x, y;
				std::memcpy(&x, &fa.velocities[k], 4);
				std::memcpy(&y, &fb.velocities[k], 4);
				worstVelocity = std::max(worstVelocity, static_cast<double>(std::fabs(x - y)));
			}
			if (same && pa && pb && *pa != *pb) ++differingFrames;
		}
		std::printf("   scene-input vs parametric collider motion: max position difference %.3g m, max velocity "
			"difference %.3g m/s, %zu of %zu payloads differ in bytes\n", worst, worstVelocity, differingFrames, a.Entries().size());
		Check(same && worst <= 1e-5, "scene-input motion equals the parametric motion to solver tolerance (1e-5 m)", error);
		Check(a.Description().key != b.Description().key, "their keys differ (scene input vs inline mesh)");
		// Not vacuous: the cloth touches the ball, so its motion matters.
		const fs::path staticPath = dir/"static.RISEscene";
		WriteText(staticPath, ColliderScene(Ball("0.3", "0 0.3 0")).replace(ColliderScene(Ball()).find("caches/drape"), 12, "caches/still"));
		Check(Worker({"bake", staticPath.string(), "drape"}, &log) == WorkerFinished, "bake with a static ball", log);
		CacheSnapshot still;
		double moved = 0;
		if (CacheSnapshot::Open(dir/"caches"/"still", budget, still, error) && !still.Entries().empty()) {
			std::shared_ptr<const RISECBOR64::Bytes> pa, pb;
			MeshFrame fa, fb;
			const auto& last = a.Entries().back();
			if (a.Read(last.index, "surface", budget, pa, error) == FrameStatus::Ready &&
				still.Read(last.index, "surface", budget, pb, error) == FrameStatus::Ready &&
				DecodeMesh(*pa, budget, a.Resolver(), fa, error) && DecodeMesh(*pb, budget, still.Resolver(), fb, error))
				for (std::size_t k = 0; k < fa.positions.size() && k < fb.positions.size(); ++k) {
					float x, y;
					std::memcpy(&x, &fa.positions[k], 4);
					std::memcpy(&y, &fb.positions[k], 4);
					moved = std::max(moved, static_cast<double>(std::fabs(x - y)));
				}
		}
		std::printf("   moving vs static ball, last frame: max position difference %.3g m\n", moved);
		Check(moved > 1e-4, "the collider's motion changes the cloth (the comparison is not vacuous)");
	}
}

// ---------------------------------------------------------------- G

void TestChain(const fs::path& root)
{
	std::printf("G: a two-simulation chain\n");
	const fs::path dir = root/"chain";
	fs::create_directories(dir);
	auto text = [](const std::string& gravity) {
		return std::string(Header) + Camera() + Cloth("upper", gravity, "-0.5 1 0.5") + Consumer("geo_upper", "upper.surface") +
			Cloth("lower", "\tcollider_object\tobj_geo_upper\n", "-0.5 1.4 0.5") + Consumer("geo_lower", "lower.surface");
	};
	const fs::path scenePath = dir/"chain.RISEscene";
	WriteText(scenePath, text(""));
	{
		Scene scene;
		Check(Load(scenePath, scene), "chain scene loads");
		const auto all = Statuses(scene);
		const auto* up = Find(all, "upper");
		const auto* down = Find(all, "lower");
		Check(up && down && up->state == SceneSimulationState::Missing && down->state == SceneSimulationState::Missing &&
			down->upstreamOutOfDate && down->upstream == std::vector<std::string>{"upper"} && down->expectedKey.empty(),
			"downstream waits for its upstream (missing, upstream out of date, no key yet)", down ? down->error : "");
	}
	std::string log;
	Check(Worker({"bake", scenePath.string(), "lower"}, &log) == WorkerFinished &&
		log.find("upper (cloth.shell") != std::string::npos, "baking the downstream bakes the upstream first", log);
	std::string downKey;
	{
		Scene scene;
		Check(Load(scenePath, scene), "baked chain loads");
		const auto all = Statuses(scene);
		const auto* up = Find(all, "upper");
		const auto* down = Find(all, "lower");
		Check(up && down && up->state == SceneSimulationState::Complete && down->state == SceneSimulationState::Complete &&
			!down->upstreamOutOfDate, "both complete");
		if (down) downKey = down->expectedKey;
	}
	// Change the upstream: it and everything downstream go stale.
	WriteText(scenePath, text("\tgravity\t0 -4 0\n"));
	{
		Scene scene;
		Check(Load(scenePath, scene), "edited chain loads");
		const auto all = Statuses(scene);
		const auto* up = Find(all, "upper");
		const auto* down = Find(all, "lower");
		Check(up && down && up->state == SceneSimulationState::Stale && down->state == SceneSimulationState::Stale &&
			down->upstreamOutOfDate, "staleness propagates downstream", down ? down->error : "");
	}
	Check(Worker({"bake", scenePath.string(), "--all"}, &log) == WorkerFinished, "rebake the chain", log);
	{
		Scene scene;
		Check(Load(scenePath, scene), "rebaked chain loads");
		const auto all = Statuses(scene);
		const auto* down = Find(all, "lower");
		Check(down && down->state == SceneSimulationState::Complete && down->expectedKey != downKey,
			"the downstream key follows the upstream's");
	}
	// A cycle is refused.
	const std::string cycle = std::string(Header) + Camera() +
		Cloth("a", "\tcollider_object\tobj_geo_b\n") + Consumer("geo_a", "a.surface") +
		Cloth("b", "\tcollider_object\tobj_geo_a\n", "-0.5 2 0.5") + Consumer("geo_b", "b.surface");
	WriteText(dir/"cycle.RISEscene", cycle);
	{
		Scene scene;
		Check(Load(dir/"cycle.RISEscene", scene), "a cyclic scene loads (scene inputs resolve after the derive)");
		std::vector<SceneSimulationStatus> s;
		std::string error;
		Check(!scene.J()->DescribeSimulations(s, error) && error.find("cycle") != std::string::npos, "a dependency cycle is refused", error);
	}
}

// ---------------------------------------------------------------- H, I

void TestEditsAndLegality(const fs::path& root)
{
	std::printf("H/I: parameter edits, reference legality\n");
	const fs::path dir = root/"edits";
	fs::create_directories(dir);
	const fs::path scenePath = dir/"edit.RISEscene";
	WriteText(scenePath, std::string(Header) + Camera() + Cloth("flag", "") + Consumer("geo_flag", "flag.surface"));
	std::string log;
	Check(Worker({"bake", scenePath.string(), "flag"}, &log) == WorkerFinished, "bake for the edit test", log);
	Scene scene;
	Check(Load(scenePath, scene), "edit scene loads");
	auto files = [&]() { return Sealed(DefaultCache(scenePath, "flag")); };
	const auto before = files();
	const int code = scene.job->ApplyCstParamEdit("flag", "", "substeps", 0, "5");
	Check(code == 1 || code == 2, "ApplyCstParamEdit on a cloth_simulation applies", std::to_string(code));
	auto all = Statuses(scene);
	Check(all.size() == 1 && all[0].state == SceneSimulationState::Stale, "the edit makes the simulation stale");
	Check(files() == before, "an edit starts no bake");
	Check(scene.job->ApplyCstParamEdit("flag", "", "substeps", 0, "4") != 0, "edit back");
	all = Statuses(scene);
	Check(all.size() == 1 && all[0].state == SceneSimulationState::Complete, "edited back: complete again");
	// Legality.
	auto refused = [&](const std::string& name, const std::string& body) {
		WriteText(dir/(name + ".RISEscene"), std::string(Header) + Camera() + body);
		Scene s;
		return !Load(dir/(name + ".RISEscene"), s);
	};
	Check(refused("unknown", Consumer("geo", "nonesuch.surface")), "a source naming no simulation is refused");
	Check(refused("output", Cloth("flag", "") + Consumer("geo", "flag.volume")), "a source naming no output is refused");
	Check(refused("both", Cloth("flag", "") + "simulated_mesh_geometry\n{\n\tname\tg\n\tsource\tflag.surface\n\tcache\t/tmp/x\n}\n\n"),
		"cache and source together are refused");
	Check(refused("dot", "cloth_simulation\n{\n\tname\ta.b\n}\n\n"), "a simulation name with a dot is refused");
	Check(refused("follow", Cloth("flag", "\tpin\tu0 follow pole\n")), "a pin following an undeclared object is refused");
	Check(refused("unused", Ball() + Cloth("flag", "\tfollow_object\tball\n")), "an unused follow_object is refused");
	// A separate `output` with the bare simulation name binds too.
	WriteText(dir/"bare.RISEscene", std::string(Header) + Camera() + Cloth("flag", "\tcache\t" + DefaultCache(scenePath, "flag").string() + "\n") +
		"simulated_mesh_geometry\n{\n\tname\tg\n\tsource\tflag\n\toutput\tsurface\n}\n\nstandard_object\n{\n\tname\to\n\tgeometry\tg\n}\n\n");
	Scene bare;
	Check(Load(dir/"bare.RISEscene", bare) && Mesh(bare, "g") && Mesh(bare, "g")->HasSource(), "`source flag` + `output surface` binds");
}

// ---------------------------------------------------------------- J

std::string FireScene(const std::string& fields, const std::string& medium = "\tfidelity_mode\tpreview\n")
{
	return std::string(Header) + Camera() +
		"fire_simulation\n{\n\tname\tcampfire\n" + fields + "}\n\n"
		"fire_medium\n{\n\tname\tflame\n" + medium + "\tsource\tcampfire.volume\n\tchannel_carbon\tcarbon\n"
		"\tchannel_temperature\ttemperature\n\tchem_model\tnone\n}\n\n";
}

void TestFire(const fs::path& root)
{
	std::printf("J: fire_simulation\n");
	const fs::path dir = root/"fire";
	fs::create_directories(dir);
	const std::string window = "\tframe_origin_s\t1\n\tend_time_s\t2\n";
	const fs::path path = dir/"fire.RISEscene";
	WriteText(path, FireScene("\tmode\tfast\n\ttier\t6\n\tadvective_cfl\t0.4\n\tinert_plume\tTRUE\n"
		"\tsoot_self_absorption\t2\n" + window));
	Scene scene;
	Check(Load(path, scene), "a fire_simulation and a fire_medium bound to it load without a cache");
	if (!scene.J()) return;
	Check(scene.job->GetMedium("flame") != nullptr, "the unbaked fire's medium exists (empty, with a warning)");
	const auto specs = scene.J()->SimulationSpecs();
	// The fire schema declares two outputs since Phase 2: `volume` (first, the default a
	// medium binds) and the char bed's `bed` (published only with char_bed TRUE, declared
	// so a scene may name `<fire>.bed`).
	Check(specs.size() == 1 && specs[0].solverId == "fire.methane" && specs[0].keyword == "fire_simulation" &&
		specs[0].outputs.size() == 2 && specs[0].outputs[0].first == "volume" && specs[0].outputs[1].first == "bed",
		"fire spec: solver, keyword, outputs");
	if (specs.size() != 1) return;
	const V& p = specs[0].parameters;
	Check(p.GetMap().size() == 7 && p.Find("mode") && p.Find("mode")->GetText() == "fast" && p.Find("tier") &&
		p.Find("tier")->GetIntegerArgument() == 6 && p.Find("advective_cfl") && p.Find("advective_cfl")->GetText() == "0.4" &&
		p.Find("inert_plume") && p.Find("inert_plume")->GetBoolean() && p.Find("soot_self_absorption") &&
		p.Find("soot_self_absorption")->GetIntegerArgument() == 2 && p.Find("end_time_s") && p.Find("end_time_s")->GetFloat() == 2.0,
		"the chunk maps exactly the authored fields, in the solver's types", Encoded(p).size() ? "" : "");
	// Completion: every option explicit (no legacy environment default reaches a scene's fire).
	const ParameterSchema& schema = FireParameterSchema();
	V completed;
	std::string error;
	// Left out (20): backend, fuel, workers; pilot_duration, condensable_yield, enclosure_skirt_m;
	// wet_companion, char_bed and its nine char_bed_* parameters; manifold, ambient_rh, ambient_temperature_k.
	Check(schema.completeParameters && schema.completeParameters(p, completed, error) &&
		completed.GetMap().size() == schema.parameters.size() - 20 && !completed.Find("backend") &&
		!completed.Find("fuel") && !completed.Find("pilot_duration") && !completed.Find("condensable_yield") &&
		!completed.Find("enclosure_skirt_m") && !completed.Find("wet_companion") && !completed.Find("char_bed") &&
		!completed.Find("char_bed_radius_m") && !completed.Find("char_bed_quench_burner") &&
		!completed.Find("char_bed_bed_only") &&
		!completed.Find("manifold") && !completed.Find("ambient_rh") && !completed.Find("ambient_temperature_k") &&
		!completed.Find("workers"),
		"completion states every schema parameter but backend/fuel (keyed only when non-default), keyed-only-when-set "
		"options and the unkeyed run control workers", error);
	Check(completed.Find("fast_fixed_vcycles") && !completed.Find("fast_fixed_vcycles")->GetBoolean() &&
		completed.Find("source_step_cap_s") && completed.Find("source_step_cap_s")->GetText().empty() &&
		completed.Find("pool_diameter_m") && completed.Find("pool_diameter_m")->GetFloat() == 0.3,
		"completed defaults are the solver's canonical values (false, unset text, 0.30 m)");
	const auto all = Statuses(scene);
	std::string key;
	Check(MakeCacheKey("fire.methane", schema.solverVersion, completed, {}, key, error), "independent key", error);
	Check(all.size() == 1 && all[0].state == SceneSimulationState::Missing && all[0].expectedKey == key &&
		all[0].framesTotal == 17 && !all[0].interactive,
		"fire is keyed by prediction: MakeCacheKey(fire.methane, 1, completed parameters); 17 frames in [1, 2] at 1/16 s",
		all.empty() ? "" : all[0].error + " frames " + std::to_string(all[0].framesTotal));
	auto keyOf = [&](const std::string& fields) {
		WriteText(dir/"variant.RISEscene", FireScene(fields));
		Scene v;
		if (!Load(dir/"variant.RISEscene", v)) return std::string("load failed");
		const auto st = Statuses(v);
		return st.size() == 1 ? st[0].expectedKey : std::string();
	};
	const std::string base = keyOf(window);
	Check(!base.empty() && base == keyOf(window + "\tadvective_cfl\t0.5\n\tmode\tcertified\n\tinert_plume\tFALSE\n"
		"\tsoot_lsp_prefactor\t0.68\n\tsoot_ltb_mixing_cap\t1\n\tsoot_ltb_diameter_nm\t20\n"
		"\tsoot_radiative_fraction_cap\t0.45\n\tsoot_self_absorption\t2\n"),
		"an option given its default value keys like the option left out");
	// M8d: scene selection of the CPU backend (docs/SIMULATION_SOLVER_CONTRACT.md section 12.4). These
	// keys were recorded with the build before `backend` became a scene parameter (f005c0ac...df27,
	// 5b419d96...712f) and re-pinned at the fire solver version bump 2 -> 3 (section 13: the
	// rim-ignition witness, 4a205582...bc58, 1394dc8b...798d), 3 -> 4 (section 15: strict IEEE
	// compilation of the fire tables and records, 6d51da16...9e6b, b3a96f73...41b2), 4 -> 5
	// (v5 default O2-free LSP + mixing-capped LTB + six-flux soot closure, docs/FIRE_SMOKE_SOOT_LSP_ANALYSIS.md,
	// 6f2c8ca7...f5fd, 51a36288...9950), and 5 -> 6 (OpenVDB-free native frames with frame.v2 receipts,
	// docs/SIMULATION_SOLVER_CONTRACT.md), each of which changes every fire key: a fire scene keeps its
	// key byte for byte across scene-schema changes, and so does one that states the default.
	const std::string pinnedBase = "42bff1d3092ad9894e745cd7f216f65f568e4d32cbe50b0f4b6ed053158d8656", pinnedOptions = "c275886d1ea5d5a54799c974b881a3dabc81bf03b7efc333a6071c0349540688";
	std::printf("fire keys: base %s options %s\n", base.c_str(), key.c_str());
	Check(base == pinnedBase && key == pinnedOptions, "existing fire scenes keep their keys (pinned at "
		"fire solver version 6)", base + " " + key);
	Check(keyOf(window + "\tbackend\tmetal\n") == base, "backend metal (the default) keys like backend left out");
	const std::string cpuKey = keyOf(window + "\tbackend\tcpu\n");
	Check(!cpuKey.empty() && cpuKey != base && cpuKey.size() == 64, "backend cpu has its own key", cpuKey);
	Check(keyOf(window + "\tfuel\tmethane\n") == base, "fuel methane (the default) keys like fuel left out");
	// Phase 3: manifold v1 and ambient_rh 0 are the defaults and key like leaving them out.
	Check(keyOf(window + "\tmanifold\tv1\n\tambient_rh\t0\n") == base,
		"manifold v1 and ambient_rh 0 (the defaults) key like leaving them out");
	const std::string propaneKey = keyOf(window + "\tfuel\tpropane\n");
	Check(!propaneKey.empty() && propaneKey != base && propaneKey.size() == 64, "fuel propane has its own key", propaneKey);
	const std::string propaneNistKey = keyOf(window + "\tfuel\tpropane\n\tpool_diameter_m\t0.37\n\theat_release_rate_kw\t34.4\n");
	Check(!propaneNistKey.empty() && propaneNistKey != propaneKey && propaneNistKey.size() == 64,
		"NIST 0.37 m / 34.4 kW propane scene parses and gets its own key", propaneNistKey);
	{
		WriteText(dir/"propane_defaults.RISEscene", FireScene(window + "\tfuel\tpropane\n"));
		Scene pv;
		V pCompleted;
		std::string pErr;
		Check(Load(dir/"propane_defaults.RISEscene", pv) && pv.J() && pv.J()->SimulationSpecs().size() == 1 &&
			schema.completeParameters(pv.J()->SimulationSpecs()[0].parameters, pCompleted, pErr) &&
			pCompleted.Find("fuel") && pCompleted.Find("fuel")->GetText() == "propane" &&
			pCompleted.Find("soot_lsp_prefactor") && pCompleted.Find("soot_lsp_prefactor")->GetText() == "15",
			"fuel propane completes soot_lsp_prefactor to 15 from PhysicalPropaneV1", pErr);
	}
	const std::string woodKey = keyOf(window + "\tfuel\twood\n");
	Check(!woodKey.empty() && woodKey != base && woodKey != propaneKey && woodKey.size() == 64,
		"fuel wood has its own key", woodKey);
	const std::string woodCampfireKey = keyOf(window + "\tfuel\twood\n\tpool_diameter_m\t0.40\n\theat_release_rate_kw\t50\n");
	Check(!woodCampfireKey.empty() && woodCampfireKey != woodKey && woodCampfireKey.size() == 64,
		"0.40 m / 50 kW wood campfire scene parses and gets its own key", woodCampfireKey);
	const std::string woodSmokeKey = keyOf(window + "\tfuel\twood\n\tpool_diameter_m\t0.40\n\theat_release_rate_kw\t50\n\tcondensable_yield\t0.015\n");
	const std::string woodSmokeOffKey = keyOf(window + "\tfuel\twood\n\tpool_diameter_m\t0.40\n\theat_release_rate_kw\t50\n\tcondensable_yield\toff\n");
	Check(!woodSmokeKey.empty() && woodSmokeKey != woodCampfireKey && woodSmokeKey.size() == 64 &&
		woodSmokeOffKey == woodCampfireKey,
		"Stage W2 wood condensable_yield keys distinctly and condensable_yield off matches Stage W1 wood key",
		woodSmokeKey + " vs " + woodSmokeOffKey);
	{
		WriteText(dir/"wood_defaults.RISEscene", FireScene(window + "\tfuel\twood\n"));
		Scene wv;
		V wCompleted;
		std::string wErr;
		Check(Load(dir/"wood_defaults.RISEscene", wv) && wv.J() && wv.J()->SimulationSpecs().size() == 1 &&
			schema.completeParameters(wv.J()->SimulationSpecs()[0].parameters, wCompleted, wErr) &&
			wCompleted.Find("fuel") && wCompleted.Find("fuel")->GetText() == "wood" &&
			wCompleted.Find("soot_lsp_prefactor") && wCompleted.Find("soot_lsp_prefactor")->GetText() == "30",
			"fuel wood completes soot_lsp_prefactor to 30 from PhysicalWoodV1", wErr);
	}
	for (const std::string& change : {"\tmode\tfast\n", "\ttier\t6\n", "\tinert_plume\tTRUE\n", "\tadvective_cfl\t0.4\n",
		"\tsoot_self_absorption\t1\n", "\tvreman_zone\tbelow:16:0.2857\n\tcompact_viscous_stencil\tTRUE\n"})
		Check(keyOf(window + change) != base, "the key follows " + change.substr(1, change.find('\t', 1) - 1));
	// The sustained pilot (docs/SIMULATION_FIRE_LOOK.md): keyed only when set, so the pins above hold.
	const std::string pilotKey = keyOf(window + "\tpilot_duration\t3\n");
	Check(pilotKey.size() == 64 && pilotKey != base && keyOf(window + "\tpilot_duration\t16\n") != pilotKey,
		"pilot_duration has its own key per value", pilotKey);
	// v5 soot-closure scene-level fallback and programmatic empty-string parity with FireSolver::Configure.
	{
		auto completeScene = [&](const std::string& fields, V& out) {
			WriteText(dir/"fallback.RISEscene", FireScene(window + fields));
			Scene v;
			std::string err;
			return Load(dir/"fallback.RISEscene", v) && v.J() && v.J()->SimulationSpecs().size() == 1 &&
				schema.completeParameters(v.J()->SimulationSpecs()[0].parameters, out, err);
		};
		auto textIs = [](const V& m, const char* k, const char* want) {
			const V* v = m.Find(k);
			return v && v->GetType() == V::Text && v->GetText() == want;
		};
		auto uintIs = [](const V& m, const char* k, std::uint64_t want) {
			const V* v = m.Find(k);
			return v && v->GetType() == V::UnsignedInteger && v->GetIntegerArgument() == want;
		};
		V cInert, cYield, cSheet, cRadOff, cBase, cEmpty;
		Check(completeScene("\tinert_plume\tTRUE\n", cInert) &&
			textIs(cInert, "soot_lsp_prefactor", "off") && textIs(cInert, "soot_ltb_mixing_cap", "") &&
			textIs(cInert, "soot_ltb_diameter_nm", "") && textIs(cInert, "soot_radiative_fraction_cap", "off") &&
			uintIs(cInert, "soot_self_absorption", 0),
			"scene completion falls soot closure back to off/0 for inert_plume");
		Check(completeScene("\tmethane_soot_yield\t0.1\n", cYield) &&
			textIs(cYield, "soot_lsp_prefactor", "off") && textIs(cYield, "soot_ltb_mixing_cap", "") &&
			textIs(cYield, "soot_ltb_diameter_nm", "") && textIs(cYield, "soot_radiative_fraction_cap", "0.45") &&
			uintIs(cYield, "soot_self_absorption", 2),
			"scene completion falls LSP back to off for nonzero methane_soot_yield while keeping v5 radiative defaults");
		Check(completeScene("\tsoot_sheet_oxidation\tTRUE\n", cSheet) &&
			textIs(cSheet, "soot_lsp_prefactor", "off") && textIs(cSheet, "soot_ltb_mixing_cap", "") &&
			textIs(cSheet, "soot_ltb_diameter_nm", ""),
			"scene completion falls LSP back to off for soot_sheet_oxidation");
		Check(completeScene("\tsoot_radiative_fraction_cap\toff\n", cRadOff) &&
			textIs(cRadOff, "soot_lsp_prefactor", "off") && textIs(cRadOff, "soot_ltb_mixing_cap", "") &&
			textIs(cRadOff, "soot_ltb_diameter_nm", "") && uintIs(cRadOff, "soot_self_absorption", 0),
			"scene completion falls LSP and self-absorption back to off/0 for soot_radiative_fraction_cap off");
		const V authoredEmpty = V::MapValue({
			{"end_time_s", V::Float(2.0)}, {"frame_origin_s", V::Float(1.0)},
			{"soot_lsp_prefactor", V::String("")}, {"soot_ltb_mixing_cap", V::String("")},
			{"soot_ltb_diameter_nm", V::String("")}, {"soot_radiative_fraction_cap", V::String("")}});
		std::string emptyErr;
		Check(completeScene("", cBase) && schema.completeParameters(authoredEmpty, cEmpty, emptyErr) &&
			Encoded(cEmpty) == Encoded(cBase),
			"programmatic empty text on soot closure options completes identically to omitted defaults", emptyErr);
	}
	// Without the window the key is unknown until the first bake (not a failure).
	{
		WriteText(dir/"nowindow.RISEscene", FireScene(""));
		Scene v;
		Check(Load(dir/"nowindow.RISEscene", v), "a fire with a solver-derived window loads");
		const auto st = Statuses(v);
		Check(st.size() == 1 && st[0].state == SceneSimulationState::Missing && st[0].expectedKey.empty() &&
			st[0].error.find("key unknown") != std::string::npos, "its key is unknown until the first bake",
			st.empty() ? "" : st[0].error);
	}
	// Schema validation at parse time (the solver's own validators and ranges).
	auto refused = [&](const std::string& name, const std::string& text) {
		WriteText(dir/(name + ".RISEscene"), text);
		Scene v;
		return !Load(dir/(name + ".RISEscene"), v);
	};
	Check(refused("cfl", FireScene(window + "\tadvective_cfl\t2\n")), "advective_cfl 2 is refused (the solver's (0, 1] validator)");
	Check(refused("zone", FireScene(window + "\tvreman_zone\tsideways\n")), "a malformed vreman_zone is refused");
	Check(refused("level", FireScene(window + "\tsoot_self_absorption\t3\n")), "soot_self_absorption 3 is refused (0..2)");
	Check(refused("pool", FireScene(window + "\tpool_diameter_m\t0.4\n")), "a pool other than 0.30 m is refused");
	Check(refused("methane_37", FireScene(window + "\tpool_diameter_m\t0.37\n\theat_release_rate_kw\t34.4\n")) &&
		refused("propane_33", FireScene(window + "\tfuel\tpropane\n\tpool_diameter_m\t0.33\n")) &&
		refused("propane_37_33", FireScene(window + "\tfuel\tpropane\n\tpool_diameter_m\t0.37\n\theat_release_rate_kw\t33\n")) &&
		refused("wood_37_50", FireScene(window + "\tfuel\twood\n\tpool_diameter_m\t0.37\n\theat_release_rate_kw\t50.1\n")),
		"unsupported (fuel, pool_diameter_m, heat_release_rate_kw) pairs are refused at scene load");
	Check(refused("cond_methane", FireScene(window + "\tcondensable_yield\t0.015\n")) &&
		refused("cond_propane", FireScene(window + "\tfuel\tpropane\n\tcondensable_yield\t0.015\n")) &&
		refused("cond_high", FireScene(window + "\tfuel\twood\n\tcondensable_yield\t0.25\n")) &&
		refused("cond_inert", FireScene(window + "\tfuel\twood\n\tinert_plume\tTRUE\n\tcondensable_yield\t0.015\n")),
		"condensable_yield is refused at scene load for methane, propane, inert_plume, or out-of-range values");
	Check(refused("mode", FireScene(window + "\tmode\tturbo\n")), "an unknown mode is refused");
	Check(refused("backend", FireScene(window + "\tbackend\tgpu\n")), "an unknown backend is refused");
	Check(refused("fuel", FireScene(window + "\tfuel\tkero\n")), "an unknown fuel is refused");
	Check(refused("pilot1", FireScene(window + "\tpilot_duration\t1\n")) &&
		refused("pilot17", FireScene(window + "\tpilot_duration\t17\n")),
		"pilot_duration outside (1, 16] is refused (1 is stated by leaving it out)");
	Check(refused("predictive", FireScene(window, "\tfidelity_mode\tpredictive\n")), "a predictive fire with no cache fails closed");
	// Legality across producers and consumers.
	Check(refused("fire_to_mesh", FireScene(window) + Consumer("geo", "campfire.volume")),
		"simulated_mesh_geometry refuses a grid output");
	Check(refused("mesh_to_fire", std::string(Header) + Camera() + Cloth("flag", "") +
		"fire_medium\n{\n\tname\tflame\n\tfidelity_mode\tpreview\n\tsource\tflag.surface\n\tchannel_carbon\tcarbon\n"
		"\tchannel_temperature\ttemperature\n\tchem_model\tnone\n}\n\n"), "fire_medium refuses a mesh output");
	Check(refused("both", std::string(Header) + Camera() + "fire_simulation\n{\n\tname\tcampfire\n}\n\n"
		"fire_medium\n{\n\tname\tflame\n\tfidelity_mode\tpreview\n\tsource\tcampfire.volume\n\tsequence_manifest\t/x/manifest.cbor\n"
		"\tchannel_carbon\tcarbon\n\tchannel_temperature\ttemperature\n\tchem_model\tnone\n}\n\n"),
		"fire_medium refuses both source and sequence_manifest");
	Check(FindSolverSchema("fire.methane") == &schema, "the fire schema is registered beside the factory");
}

// simulation_cache: a foreign producer; consumers bind it like any producer.
void TestSimulationCache(const fs::path& root)
{
	std::printf("K: simulation_cache\n");
	const fs::path dir = root/"foreign";
	fs::create_directories(dir);
	std::string log;
	WriteText(dir/"flag.json", "{\"vertices_u\": 5, \"vertices_v\": 5, \"frames\": 3}");
	Check(Worker({"bake", "cloth.shell", (dir/"flag.json").string(), (dir/"imported").string()}, &log) == WorkerFinished,
		"a cache baked elsewhere", log);
	WriteText(dir/"foreign.RISEscene", std::string(Header) + Camera() +
		"simulation_cache\n{\n\tname\tfab\n\tcache\timported\n}\n\n" + Consumer("geo", "fab.surface"));
	Scene scene;
	Check(Load(dir/"foreign.RISEscene", scene), "a simulation_cache scene loads");
	auto* mesh = Mesh(scene, "geo");
	Check(mesh && mesh->HasSource() && mesh->Source().VertexCount() == 25, "its consumer binds the imported cache");
	const auto all = Statuses(scene);
	Check(all.size() == 1 && all[0].state == SceneSimulationState::Complete && all[0].solverId.empty() &&
		!all[0].expectedKey.empty() && all[0].expectedKey == all[0].cacheKey, "a foreign cache is complete (never stale)");
	Check(Worker({"bake", (dir/"foreign.RISEscene").string(), "fab"}, &log) == WorkerFinished &&
		log.find("not baked") != std::string::npos, "rise-sim does not bake a simulation_cache", log);
	WriteText(dir/"foreign_grid.RISEscene", std::string(Header) + Camera() +
		"simulation_cache\n{\n\tname\tfab\n\tcache\timported\n}\n\n"
		"fire_medium\n{\n\tname\tflame\n\tfidelity_mode\tpreview\n\tsource\tfab.surface\n\tchannel_carbon\tcarbon\n"
		"\tchannel_temperature\ttemperature\n\tchem_model\tnone\n}\n\n");
	Scene grid;
	Check(!Load(dir/"foreign_grid.RISEscene", grid), "fire_medium refuses a foreign mesh output");
}

// ---------------------------------------------------------------- L

void TestEditorAndAgent(const fs::path& root, const fs::path& repo)
{
	std::printf("L: round trip, agent schema\n");
	const fs::path dir = root/"roundtrip";
	fs::create_directories(dir);
	for (const char* name : {"cloth_flag_scene", "cloth_chain_scene_inputs", "fire_campfire_scene"}) {
		const fs::path source = repo/"scenes"/"Tests"/"Simulation"/(std::string(name) + ".RISEscene");
		if (!fs::exists(source)) { Check(false, std::string("sample scene present: ") + name); continue; }
		const fs::path copy = dir/(std::string(name) + ".RISEscene");
		fs::copy_file(source, copy, fs::copy_options::overwrite_existing);
		Scene a;
		Check(Load(copy, a), std::string("sample loads: ") + name);
		if (!a.J() || !a.J()->GetCstDocument()) continue;
		const std::string saved = RISE::Cst::SerializeCst(*a.J()->GetCstDocument());
		const fs::path again = dir/(std::string(name) + "_saved.RISEscene");
		WriteText(again, saved);
		Scene b;
		Check(Load(again, b), std::string("saved scene loads: ") + name);
		if (!b.J()) continue;
		const auto sa = a.J()->SimulationSpecs(), sb = b.J()->SimulationSpecs();
		bool same = !sa.empty() && sa.size() == sb.size();
		for (std::size_t i = 0; same && i < sa.size(); ++i)
			same = sa[i].name == sb[i].name && sa[i].keyword == sb[i].keyword && sa[i].solverId == sb[i].solverId &&
				Encoded(sa[i].parameters) == Encoded(sb[i].parameters) && sa[i].sceneInputs == sb[i].sceneInputs &&
				sa[i].outputs == sb[i].outputs && sa[i].cacheDir.filename() == sb[i].cacheDir.filename();
		Check(same, std::string("load -> save -> load keeps every simulation: ") + name);
		const auto ka = Statuses(a), kb = Statuses(b);
		Check(ka.size() == kb.size() && !ka.empty() && ka[0].expectedKey == kb[0].expectedKey,
			std::string("and its key: ") + name);
	}
	for (const char* keyword : {"cloth_simulation", "fire_simulation", "simulation_cache"}) {
		const ChunkDescriptor* d = DescriptorForKeyword(String(keyword));
		Check(d && d->category == ChunkCategory::Simulation, std::string(keyword) + " registers under ChunkCategory::Simulation");
		const std::string schema = RISE::Agent::SchemaGenForChunk(keyword);
		Check(schema.find(keyword) != std::string::npos && schema.find("\"simulation\"") != std::string::npos,
			std::string("the agent schema lists ") + keyword, schema.substr(0, 200));
	}
	const std::string category = RISE::Agent::SchemaGenCategory("simulation");
	Check(category.find("cloth_simulation") != std::string::npos && category.find("fire_simulation") != std::string::npos &&
		category.find("simulation_cache") != std::string::npos, "the agent's `simulation` category lists all three");
	// The schema drives the descriptor: every cloth schema parameter is a chunk parameter with its default.
	const ChunkDescriptor* cloth = DescriptorForKeyword(String("cloth_simulation"));
	std::size_t matched = 0;
	for (const auto& p : ClothParameterSchema().parameters)
		if (cloth) for (const auto& q : cloth->parameters) if (q.name == p.name && q.defaultValueHint == p.defaultText) ++matched;
	Check(matched == ClothParameterSchema().parameters.size(), "cloth_simulation's descriptor is generated from the schema");
	const ChunkDescriptor* consumer = DescriptorForKeyword(String("simulated_mesh_geometry"));
	bool reference = false;
	if (consumer) for (const auto& q : consumer->parameters)
		if (q.name == "source") reference = q.kind == ValueKind::Reference && q.referenceCategories == std::vector<ChunkCategory>{ChunkCategory::Simulation};
	Check(reference, "simulated_mesh_geometry.source is a Reference to ChunkCategory::Simulation (the editor draws the connection)");
}


// ---------------------------------------------------------------- M (M5c)

// The estimates a scheduler and the panel read before a bake (not keyed).
void TestEstimates(const fs::path& root)
{
	std::printf("M: estimates\n");
	Capabilities certified, fast, tier6, tier10;
	FireEstimateCapabilities(8, false, {{0, 0, 0}}, certified);
	FireEstimateCapabilities(8, true, {{0, 0, 0}}, fast);
	FireEstimateCapabilities(6, false, {{0, 0, 0}}, tier6);
	FireEstimateCapabilities(10, false, {{0, 0, 0}}, tier10);
	const std::uint64_t table = ((14u + ((std::uint64_t(1) << 24) - 1)*8u) - (14u + 1023u*8u))*4u*sizeof(float);
	// M8: the reserve comes from the Metal owner's working set, so a build without
	// Metal (any non-Apple platform, or macOS with Metal compiled out) reports 0 (unknown).
	RISE::FireProductionComputeCapability compute;
	RISE::QueryFireProductionComputeCapability(compute);
	const bool metalBuilt = compute.deviceDiscovery != RISE::FireProductionDeviceBackendNotBuilt;
	if (!metalBuilt)
		Check(certified.memoryEstimate == 0 && fast.memoryEstimate == 0, "without Metal the fire memory estimate is unknown");
	if (metalBuilt) {
	// The production driver recorded this reserve for a tier-8 certified scene bake
	// (host_memory_admission.v1 next_step_reserve_bytes, 2026-11-23).
	Check(certified.memoryEstimate == 10201038848ull, "fire tier 8 certified: the driver's admission reserve",
		std::to_string(certified.memoryEstimate));
	Check(fast.memoryEstimate == certified.memoryEstimate - table, "fast mode leaves out the 24-level EOS table",
		std::to_string(fast.memoryEstimate));
	Check(tier6.memoryEstimate > 0 && tier6.memoryEstimate < certified.memoryEstimate &&
		tier10.memoryEstimate > certified.memoryEstimate, "the reserve grows with the tier",
		std::to_string(tier6.memoryEstimate) + " " + std::to_string(tier10.memoryEstimate));
	}
	Check(certified.costEstimate == 2324 && fast.costEstimate == 1121 && tier6.costEstimate == 0 &&
		std::fabs(tier10.costEstimate - 1.29*2324) < 1e-9, "fire cost: tier 8 measured, tier 10 scaled, tier 6 unknown");

	const fs::path dir = root/"estimates";
	fs::create_directories(dir);
	WriteText(dir/"fire8.RISEscene", FireScene("\ttier\t8\n\tframe_origin_s\t1\n\tend_time_s\t2\n"));
	Scene fire;
	Check(Load(dir/"fire8.RISEscene", fire), "a tier-8 fire scene loads");
	const auto st = Statuses(fire);
	const ParameterSchema& schema = FireParameterSchema();
	V completed;
	std::string error, key;
	if (fire.J() && !fire.J()->SimulationSpecs().empty())
		Check(schema.completeParameters(fire.J()->SimulationSpecs()[0].parameters, completed, error) &&
			MakeCacheKey("fire.methane", schema.solverVersion, completed, {}, key, error), "independent fire key", error);
	Check(st.size() == 1 && st[0].expectedKey == key && st[0].framesTotal == 17,
		"the estimates leave the predicted key and outputs unchanged");
	if (st.size() == 1) {
		Check(st[0].startTime == 1 && st[0].interval == 0.0625, "the predicted time support: frames from 1 s at 1/16 s");
		if (metalBuilt)
		Check(st[0].memoryEstimate == certified.memoryEstimate && st[0].costEstimate == 2324 &&
			std::fabs(st[0].wallEstimate - 2324*2.0) < 1e-6 &&
			FormatSimulationEstimate(st[0]) == "≈ 77 min, 10.2 GB", "the planned fire carries them: 2 simulated s",
			FormatSimulationEstimate(st[0]));
	}
	// Cloth: from the vertex count and mode (ClothSolver::Configure).
	WriteText(dir/"cloth.RISEscene", std::string(Header) + Camera() + Cloth("flag", ""));
	Scene cloth;
	Check(Load(dir/"cloth.RISEscene", cloth), "a cloth scene loads");
	const auto cs = Statuses(cloth);
	const double n = 81, substeps = 4, rate = 30;
	Check(cs.size() == 1 && cs[0].memoryEstimate == ((std::uint64_t(10) << 20) + 81*13312)*5/4 &&
		std::fabs(cs[0].costEstimate - 12e-6*n*substeps*rate) < 1e-12 &&
		std::fabs(cs[0].wallEstimate - cs[0].costEstimate*5.0/30.0) < 1e-12,
		"cloth: memory 1.25 x (10 MiB + 13 KiB per vertex); cost 12 us per vertex-substep (bake)",
		cs.empty() ? "" : FormatSimulationEstimate(cs[0]));
	SceneSimulationStatus none;
	Check(FormatSimulationEstimate(none).empty(), "nothing known: no estimate text");
}

// ---------------------------------------------------------------- the default cache location

// Records the text of every log message while `On()`.
class LogCapture : public virtual ILogPrinter, public virtual Implementation::Reference {
public:
	void Print(const LogEvent& event) override
	{
		std::lock_guard<std::mutex> hold(mutex_);
		if (on_) text_ += std::string(event.szMessage) + "\n";
	}
	void Flush() override {}
	void Begin() { std::lock_guard<std::mutex> hold(mutex_); on_ = true; text_.clear(); }
	std::string End() { std::lock_guard<std::mutex> hold(mutex_); on_ = false; return text_; }
protected:
	~LogCapture() override {}
private:
	std::mutex mutex_;
	bool on_ = false;
	std::string text_;
};

void SetOverride(const char* value)
{
#ifndef _WIN32
	if (value) ::setenv("RISE_SIMULATION_CACHE_DIR", value, 1); else ::unsetenv("RISE_SIMULATION_CACHE_DIR");
#else
	_putenv_s("RISE_SIMULATION_CACHE_DIR", value ? value : "");
#endif
}

void TestDefaultCache(const fs::path& root)
{
	std::printf("default cache location: per-user folder, one function for every process\n");
	const fs::path dir = root/"dc";
	fs::create_directories(dir);
	const char* previous = std::getenv("RISE_SIMULATION_CACHE_DIR");
	const std::string saved = previous ? previous : "";
	const fs::path base = dir/"uc";
	SetOverride(base.string().c_str());
	// Resolution: stable, per scene, per name, under the override.
	std::string error;
	const fs::path sceneA = dir/"a"/"flag.RISEscene", sceneB = dir/"b"/"flag.RISEscene";
	const fs::path a1 = DefaultSimulationCachePath(sceneA, "flag", error), a2 = DefaultSimulationCachePath(sceneA, "flag", error);
	const fs::path b1 = DefaultSimulationCachePath(sceneB, "flag", error);
	Check(!a1.empty() && a1 == a2, "the default is stable across calls", a1.string());
	Check(a1 != b1 && a1.parent_path() != b1.parent_path(), "two scenes of the same file name get different directories");
	Check(a1.filename() == "flag" && DefaultSimulationCachePath(sceneA, "other", error).parent_path() == a1.parent_path(),
		"one directory per scene, one leaf per simulation");
	const std::string scene = a1.parent_path().filename().string();
	Check(scene.size() == std::string("flag-").size() + 16 && scene.compare(0, 5, "flag-") == 0 &&
		scene.find_first_not_of("0123456789abcdef", 5) == std::string::npos, "<scene-stem>-<16 hex>", scene);
	Check(a1.parent_path().parent_path() == DefaultSimulationCacheDirectory() && DefaultSimulationCacheDirectory() == base/"scene-caches",
		"the override replaces the per-user base", DefaultSimulationCacheDirectory().string());
	Check(DefaultSimulationCachePath(sceneA, "a/b", error).empty() && !error.empty(), "a simulation name with a separator cannot name a default");
	SetOverride("relative/ignored");
	Check(DefaultSimulationCacheDirectory().is_absolute() && DefaultSimulationCacheDirectory().filename() == "scene-caches" &&
		DefaultSimulationCacheDirectory().string().find("relative/ignored") == std::string::npos, "a relative override is ignored");
	SetOverride(nullptr);
	Check(DefaultSimulationCacheDirectory().parent_path() == DefaultBakeStateDirectory().parent_path(),
		"without the override the default sits beside the per-user bake state", DefaultSimulationCacheDirectory().string());
	SetOverride(base.string().c_str());
	// The location policy accepts the default with no trusted root.
	ClearTrustedCacheRoots();
	std::string why;
	Check(CheckCacheLocation(a1, true, why), "the default location passes the cache location policy", why);
	Check(fs::is_directory(a1), "and is created");
	// The scene: the Job, the status the worker and the bake manager print, and a bake agree.
	fs::create_directories(sceneA.parent_path());
	WriteText(sceneA, std::string(Header) + Camera() + Cloth("flag", "") + Consumer("geo_flag", "flag.surface"));
	{
		Scene s;
		Check(Load(sceneA, s), "the scene loads");
		const auto all = Statuses(s);
		Check(all.size() == 1 && all[0].cacheDir == a1, "the host resolves the default through the same function", all.empty() ? "" : all[0].cacheDir.string());
	}
	std::string log;
	Check(Worker({"bake", sceneA.string(), "flag"}, &log) == WorkerFinished && log.find(a1.string()) != std::string::npos,
		"rise-sim bakes into the default and says where", log);
	CacheSnapshot snapshot;
	Check(CacheSnapshot::Open(a1, budget, snapshot, error) && snapshot.Complete(), "the cache is at the default", error);
	Check(Worker({"status", sceneA.string()}, &log) == WorkerFinished && log.find("flag: complete") != std::string::npos,
		"a later process finds it again", log);
	// The same scene reached by another spelling of its path finds the same cache; a copy elsewhere does not.
	{
		Scene viaDots;
		Check(Load(dir/"a"/".."/"a"/"flag.RISEscene", viaDots), "the scene loads through a different spelling");
		const auto all = Statuses(viaDots);
		Check(all.size() == 1 && all[0].state == SceneSimulationState::Complete, "the same scene finds its cache again",
			all.empty() ? "" : all[0].cacheDir.string());
		fs::create_directories(sceneB.parent_path());
		WriteText(sceneB, std::string(Header) + Camera() + Cloth("flag", "") + Consumer("geo_flag", "flag.surface"));
		Scene other;
		Check(Load(sceneB, other), "the second scene loads");
		const auto st = Statuses(other);
		Check(st.size() == 1 && st[0].state == SceneSimulationState::Missing && st[0].cacheDir == b1,
			"a second scene with the same names does not share the cache");
	}
	// An explicit `cache` is unchanged: relative to the scene, nothing written to the default.
	{
		const fs::path explicitScene = dir/"c"/"flag.RISEscene";
		fs::create_directories(explicitScene.parent_path());
		WriteText(explicitScene, std::string(Header) + Camera() + Cloth("flag", "\tcache\tmine/flag\n") + Consumer("geo_flag", "flag.surface"));
		Scene s;
		Check(Load(explicitScene, s), "a scene with an explicit cache loads");
		const auto all = Statuses(s);
		Check(all.size() == 1 && all[0].cacheDir == (explicitScene.parent_path()/"mine"/"flag").lexically_normal(),
			"an explicit relative `cache` stays relative to the scene", all.empty() ? "" : all[0].cacheDir.string());
		Check(Worker({"bake", explicitScene.string(), "flag"}, &log) == WorkerFinished &&
			fs::exists(explicitScene.parent_path()/"mine"/"flag"/"manifest.cbor") &&
			!fs::exists(DefaultSimulationCachePath(explicitScene, "flag", error)), "an explicit cache bakes there and not at the default", log);
		// The cache directory is not part of the key: the same configuration elsewhere has the same key.
		CacheSnapshot one, two;
		Check(CacheSnapshot::Open(explicitScene.parent_path()/"mine"/"flag", budget, one, error) && CacheSnapshot::Open(a1, budget, two, error) &&
			one.Description().key == two.Description().key && Sealed(explicitScene.parent_path()/"mine"/"flag") == Sealed(a1),
			"the location enters no key and no frame bytes", error);
	}
	// An old default cache is mentioned once, never read.
	{
		static LogCapture* capture = [] { auto* c = new LogCapture(); GlobalLogPriv()->AddPrinter(c); c->release(); return c; }();
		const fs::path oldScene = dir/"d"/"flag.RISEscene";
		fs::create_directories(oldScene.parent_path());
		WriteText(oldScene, std::string(Header) + Camera() + Cloth("flag", "") + Consumer("geo_flag", "flag.surface"));
		fs::create_directories(oldScene.parent_path()/"caches"/"flag");
		WriteText(oldScene.parent_path()/"caches"/"flag"/"manifest.cbor", "not read");
		capture->Begin();
		{
			Scene s;
			Check(Load(oldScene, s), "a scene with a cache at the old default loads");
			const auto all = Statuses(s);
			Check(all.size() == 1 && all[0].state == SceneSimulationState::Missing, "the old cache is not read");
		}
		const std::string text = capture->End();
		const auto pos = text.find("old default");
		Check(pos != std::string::npos && text.find("old default", pos + 1) == std::string::npos,
			"the old default is mentioned once", text);
		const std::string expectedOldPath = (oldScene.parent_path()/"caches"/"flag").lexically_normal().make_preferred().string();
		const std::string expectedOldPosix = (oldScene.parent_path()/"caches"/"flag").lexically_normal().generic_string();
		Check((text.find(expectedOldPath) != std::string::npos || text.find(expectedOldPosix) != std::string::npos) &&
			text.find("`cache`") != std::string::npos, "naming where it is and how to reuse it", text);
		// No old cache, no line; a populated new default, no line.
		capture->Begin();
		{ Scene s; Load(sceneA, s); }
		Check(capture->End().find("old default") == std::string::npos, "no line when the new default holds the cache");
	}
	SetOverride(saved.empty() ? nullptr : saved.c_str());
}
// Non-render capture-policy regression for every ClonePoseHolder input role.
class CustomInputObject final : public Implementation::Object
{
public:
    using Object::Object;
    void SetIntermediateValue(const IKeyframeParameter& parameter) override
    {
        Object::SetIntermediateValue(parameter);
        SetPosition(Point3(9,0,0));
    }
};
class CaptureCountingSphere final : public Implementation::SphereGeometry
{
public:
    CaptureCountingSphere():SphereGeometry(1) {}
    void addref() const override { ++retains; SphereGeometry::addref(); }
    mutable unsigned int retains=0;
};
void TestConsumedInputPolicy(const bool ancestor)
{
    using namespace Implementation;
    const std::string label=std::string(ancestor ? "consumed ancestor":"shared CSG operand")+" [scene-input-pose-holder-policy] ";
    const auto check=[&](bool ok,const std::string& what) {
        Check(ok,label+what);
        if(ok) std::printf("PASS: %s%s\n",label.c_str(),what.c_str());
    };
    Scene scene;
    check(RISE_CreateJobPriv(&scene.job)&&scene.job,"job fixture");
    if(!scene.job) return;
    auto* geometry=new CaptureCountingSphere;
    auto* operand=new Object(geometry);
    auto* other=new Object(geometry);
    Object* leaf=ancestor ? new Object(geometry):operand;
    auto* manager=scene.job->GetObjects();
    check(manager->AddItem(leaf,"input"),"input is registered");
    if(ancestor) check(manager->AddItem(operand,"parent")&&manager->SetObjectParent("input","parent"),
        "hierarchy link exists before its parent becomes an operand");
    auto* first=new CSGObject(CSG_UNION);
    auto* second=new CSGObject(CSG_UNION);
    operand->SetPosition(Point3(1,0,0));operand->FinalizeTransformations();
    first->SetPosition(Point3(10,0,0));first->FinalizeTransformations();
    second->SetPosition(Point3(20,0,0));second->FinalizeTransformations();
    check(first->AssignObjects(operand,other)&&second->AssignObjects(operand,other),"two composites share the exact Object operand");
    check(manager->AddItem(first,"first")&&manager->AddItem(second,"second"),
        "both transformed composites are registered");
    const Point3 localOrigin=Point3Ops::Transform(operand->GetFinalTransformMatrix(),Point3(0,0,0));
    const Point3 firstWorld=Point3Ops::Transform(first->GetFinalTransformMatrix(),localOrigin);
    const Point3 secondWorld=Point3Ops::Transform(second->GetFinalTransformMatrix(),localOrigin);
    check(operand->IsConsumed()&&localOrigin.x==1&&firstWorld.x==11&&secondWorld.x==21,
        "one composite-local pose has two distinct world placements");
    geometry->retains=0;
    SceneObjectInputProvider provider(*scene.job->GetScene(),{});
    std::string error;
    auto inputs=provider.Capture({"input"},{},error);
    if(inputs) {
        RigidTransform t;
        const bool sampled=inputs->SampleTransform("input",.5,t,error);
        std::printf("  old capture sampled=%d x=%.17g; composite world x=11 and 21\n",sampled,sampled ? t.translation[0]:-1.0e30);
    }
    check(!inputs&&error.find("a CSG operand")!=std::string::npos,"ambiguous world-space input is refused explicitly");
    check(geometry->retains==0,"refusal occurs before any geometry-owning pose holder is cloned");
    check(operand->GetTimeSlot()==-1,"refusal leaves shared operand unslotted");
    inputs.reset();
    operand->release();other->release();first->release();second->release();geometry->release();
    if(ancestor) leaf->release();
}

void TestPoseHolderInputPolicy()
{
    using namespace Implementation;
    std::printf("P: exact Object scene-input pose-holder capture policy (no render)\n");
    TestConsumedInputPolicy(false);
    TestConsumedInputPolicy(true);
    for(const bool ancestor : {false,true}) for(int kind=0;kind<3;++kind) {
        const std::string label=std::string(ancestor ? "ancestor ":"leaf ")+
            (kind==0 ? "built-in":kind==1 ? "custom":"CSG")+" [scene-input-pose-holder-policy] ";
        const auto check=[&](bool ok,const std::string& what) {
            Check(ok,label+what);
            if(ok) std::printf("PASS: %s%s\n",label.c_str(),what.c_str());
        };
        Scene scene;
        check(RISE_CreateJobPriv(&scene.job)&&scene.job,"job fixture");
        if(!scene.job) continue;
        auto* geometry=new CaptureCountingSphere;
        Object* target=kind==0 ? new Object:kind==1 ? static_cast<Object*>(new CustomInputObject):
            static_cast<Object*>(new CSGObject(CSG_UNION));
        Object* leaf=ancestor ? new Object(geometry):target;
        if(!ancestor&&kind!=2) target->AssignGeometry(*geometry);
        auto* manager=scene.job->GetObjects();
        check(manager->AddItem(leaf,"input"),"input fixture registered");
        if(ancestor) check(manager->AddItem(target,"parent")&&manager->SetObjectParent("input","parent"),
            "parent fixture linked");
        auto* animator=scene.job->GetScene()->GetAnimator();
        check(animator->InsertKeyframe(target,"position","0 0 0",0,nullptr,nullptr)&&
            animator->InsertKeyframe(target,"position","2 0 0",1,nullptr,nullptr),"animated fixture");
        const Matrix4 before=leaf->GetFinalTransformMatrix();
        geometry->retains=0;
        SceneObjectInputProvider provider(*scene.job->GetScene(),{});
        std::string error;
        auto inputs=provider.Capture({"input"},{},error);
        if(kind==0) {
            check(inputs!=nullptr,"exact Object chain remains capturable");
            check(geometry->retains>0,"ordinary capture clones geometry-owning pose holders");
            if(inputs) {
                RigidTransform t;
                const bool sampled=inputs->SampleTransform("input",.5,t,error);
                check(sampled&&t.translation[0]==1&&t.translation[1]==0&&t.translation[2]==0,
                    "private pose evaluates exact midpoint translation");
            }
        } else {
            check(!inputs,"unsupported dynamic type is rejected");
            check(error.find("not an exact built-in Object")!=std::string::npos&&
                error.find(ancestor ? "parent `parent`":"scene object `input`")!=std::string::npos,
                "diagnostic identifies unsupported capture role before geometry work");
            check(geometry->retains==0,"rejected capture clones no geometry-owning holder");
        }
        const Matrix4 after=leaf->GetFinalTransformMatrix();
        check(std::memcmp(&before,&after,sizeof(Matrix4))==0,"capture and sampling preserve live transform");
        check(leaf->GetTimeSlot()==-1&&target->GetTimeSlot()==-1,"capture leaves no time slots");
        inputs.reset();
        leaf->release();
        if(ancestor) target->release();
        geometry->release();
    }
}

// A rigid drop with no animation_options: its playback is object keyframes, whose cache span is the timeline.
void TestRigidSpanIsTheTimeline(const fs::path& root)
{
	std::printf( "a rigid scene without animation_options animates over its cache span\n" );
	const fs::path dir = root/"rigidspan";
	fs::create_directories( dir );
	const fs::path scenePath = dir / "drop.RISEscene";
	WriteText( scenePath, std::string( "RISE ASCII SCENE 7\n\nfilm\n{\n\twidth 64\n\theight 36\n}\n\n" )
		+ "pinhole_camera\n{\n\tlocation 1.2 0.8 1.6\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
		"rigid_simulation\n{\n\tname drop\n\tframes 7\n\tcache caches/drop\n\tbody_object ball mass 0.05\n}\n\n"
		"sphere_geometry\n{\n\tname geo_ball\n\tradius 0.1\n}\n\n"
		"standard_object\n{\n\tname ball\n\tgeometry geo_ball\n\tposition 0 0.15 0\n\ttransform_source drop.bodies[ball]\n}\n\n" );
	std::string log;
	Check( Worker( { "bake", scenePath.string(), "drop" }, &log ) == WorkerFinished, "the rigid drop bakes", log );
	Scene scene;
	Check( Load( scenePath, scene ), "the baked rigid scene loads" );
	double ts = -1, te = -1;
	unsigned int nf = 0;
	bool df = false, inv = false;
	scene.job->GetAnimationOptions( ts, te, nf, df, inv );
	Check( te > ts && nf == 7, "the keyframes' implicit default animation does not hide the rigid cache's span and 7 frames",
		std::to_string( ts ) + " " + std::to_string( te ) + " " + std::to_string( nf ) );
	// A re-derive replaces the object's span (not appends): with the cache gone, the span goes with it.
	bool changed = false;
	std::string refreshError;
	Check( scene.J()->RefreshTransformSources( changed, refreshError ), "a refresh with the same cache succeeds", refreshError );
	scene.job->GetAnimationOptions( ts, te, nf, df, inv );
	Check( te > ts && nf == 7, "a refresh does not stack a second span", std::to_string( nf ) );
	std::error_code ec;
	fs::remove_all( root/"rigidspan"/"caches", ec );
	scene.J()->RefreshTransformSources( changed, refreshError );
	scene.job->GetAnimationOptions( ts, te, nf, df, inv );
	Check( ts == 0 && te == 1 && nf == 30, "the cache cleared: the span follows to the default timeline",
		std::to_string( ts ) + " " + std::to_string( te ) + " " + std::to_string( nf ) );
}

} // namespace

int Run(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::printf("SimulationSceneTest (simulation M4)\n");
	TestPoseHolderInputPolicy();
	if(argc>1&&std::strcmp(argv[1],"--pose-holder-only")==0) {
		std::printf("\n%d passed, %d failed\n",passes,failures);
		return failures ? 1:0;
	}
	std::string error;
	if (!RegisterBuiltinSolvers(error)) std::printf("note: %s\n", error.c_str());
	const fs::path root = RISE::TestSupport::ScratchRunDir("simsc_", "s");
	std::error_code ec;
	fs::create_directories(root, ec);
	fs::permissions(root, fs::perms::owner_all, fs::perm_options::replace, ec);
	const char* origCacheDir = std::getenv("RISE_SIMULATION_CACHE_DIR");
	const std::string savedCacheDir = origCacheDir ? origCacheDir : "";
	const bool hadOrigCacheDir = (origCacheDir != nullptr);
	// Scenes without `cache` bake into the per-user default: keep every run out of the real one
	// (run_all_tests.sh already points it at a per-test directory).
	if (!hadOrigCacheDir) SetOverride((root/"uc").string().c_str());
	TestSchemaDefaults();
	TestBakeEquivalence(root);
	TestRigidSpanIsTheTimeline(root);
	TestKeySensitivity();
	TestEvidenceDeferral();
	TestInteractiveLimits();
	TestLiquidEstimate();
	TestSceneInputs(root);
	TestChain(root);
	TestEditsAndLegality(root);
	TestFire(root);
	TestSimulationCache(root);
	TestEditorAndAgent(root, fs::current_path());
	TestEstimates(root);
	TestDefaultCache(root);
	SetOverride(hadOrigCacheDir ? savedCacheDir.c_str() : nullptr);
	fs::remove_all(RISE::TestSupport::ScratchTestRoot("simsc_"), ec);
	std::printf("\n%d passed, %d failed\n", passes, failures);
	return failures ? 1 : 0;
}

} // namespace Suite_SimulationSceneTest

// ============================================================================
//  Sub-suite: SimulationSceneLiveTest (from SimulationSceneLiveTest.cpp)
// ============================================================================
namespace Suite_SimulationSceneLiveTest {
// Simulation M4: a scene simulation running live in the viewport from the scene
// description alone (docs/SIMULATION_SOLVER_CONTRACT.md section 6).
//
//   * a cloth_simulation with no cache: its consumer loads unbound and hidden;
//     LiveSimulationAttachSimulation runs it and the consumer takes its topology
//     from the first published frame (no pre-bake);
//   * the live run's key is the scene's expected key; its scene input (an
//     animated collider object) is sampled from its own thread while the
//     viewport scrubs and plays the scene;
//   * a parameter edit through the agent edit path restarts the run with the
//     new key against the re-derived scene; detach unbinds the consumer again.
//
// Simulation M5c (docs/SIMULATION_GUI_STATUS.md):
//   * the controller's Simulation category: enumeration, descriptor-driven
//     rows (with editable occurrence rows of repeatable fields), an edit
//     through SetPropertyForCategory marks the simulation stale with its
//     reason and starts no bake, undo restores it, an edit resyncs a live run;
//   * the playback rule: PlaybackPlay(0) steps an ordinary animation at 30
//     authored frames per wall second, and plays simulation assets in real time.


using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Simulation;
namespace fs = std::filesystem;


namespace
{
	int failures = 0, passes = 0;
	void Check( const bool ok, const std::string& what, const std::string& detail = std::string() )
	{
		if( ok ) { ++passes; return; }
		++failures;
		std::printf( "  FAIL: %s%s%s\n", what.c_str(), detail.empty() ? "" : " -- ", detail.c_str() );
	}
	using Clock = std::chrono::steady_clock;
	void Sleep( const double s ) { std::this_thread::sleep_for( std::chrono::duration<double>( s ) ); }
	bool WaitFor( const std::function<bool()>& done, const double seconds )
	{
		const Clock::time_point t0 = Clock::now();
		while( !done() ) {
			if( std::chrono::duration<double>( Clock::now() - t0 ).count() > seconds ) return false;
			Sleep( 0.005 );
		}
		return true;
	}

	std::string SceneText( const std::string& gravity, const bool cloth = true )
	{
		if( !cloth )   // M5c: an ordinary keyframed scene (10 frames over 3 s), no simulation
			return std::string( "RISE ASCII SCENE 7\n\nanimation_options\n{\n\ttime_start 0\n\ttime_end 3\n\tnum_frames 10\n}\n\n" )
				+ "film\n{\n\twidth 64\n\theight 36\n}\n\n"
				"pinhole_camera\n{\n\tlocation 0 1.4 2.6\n\tlookat 0 0.55 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
				"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
				"sphere_geometry\n{\n\tname geo_ball\n\tradius 0.25\n}\n\n"
				"standard_object\n{\n\tname ball\n\tgeometry geo_ball\n\tposition 0 0.4 0\n}\n\n"
				"timeline\n{\n\telement_type object\n\telement ball\n\tparam position\n\n\ttime 0\n\tvalue 0 0.4 0\n\n"
				"\ttime 3\n\tvalue 0.3 0.4 0\n}\n\n"
				"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\toidn_denoise FALSE\n}\n\n";
		return std::string( "RISE ASCII SCENE 7\n\nfilm\n{\n\twidth 320\n\theight 180\n}\n\n" )
			+ "pinhole_camera\n{\n\tlocation 0 1.4 2.6\n\tlookat 0 0.55 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			"uniformcolor_painter\n{\n\tname white\n\tcolor 1 1 1\n}\n\n"
			"lambertian_material\n{\n\tname m\n\treflectance white\n}\n\n"
			"sphere_geometry\n{\n\tname geo_ball\n\tradius 0.25\n}\n\n"
			"standard_object\n{\n\tname ball\n\tgeometry geo_ball\n\tmaterial m\n\tposition 0 0.4 0\n}\n\n"
			"timeline\n{\n\telement_type object\n\telement ball\n\tparam position\n\n\ttime 0\n\tvalue 0 0.4 0\n\n"
			"\ttime 3\n\tvalue 0.3 0.4 0\n}\n\n"
			"cloth_simulation\n{\n\tname flag\n\tmode interactive\n\tvertices_u 21\n\tvertices_v 21\n\tframes 91\n"
			"\torigin -0.5 0.8 0.5\n\tpin u0v0\n\tpin u1v0\n\tcontact barrier\n\tcollider_object ball\n" + gravity + "}\n\n"
			"simulated_mesh_geometry\n{\n\tname cloth\n\tsource flag.surface\n\tdouble_sided TRUE\n}\n\n"
			"standard_object\n{\n\tname sheet\n\tgeometry cloth\n\tmaterial m\n}\n\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 2\n\toidn_denoise FALSE\n\tradiance_map white\n\tradiance_scale 1.0\n"
			"\tradiance_background TRUE\n}\n\n";
	}

	struct Viewport
	{
		IJobPriv* job = nullptr;
		IRasterizer* rasterizer = nullptr;
		IRayCaster* previewCaster = nullptr;
		IRayCaster* polishCaster = nullptr;
		SceneEditController* ctrl = nullptr;
		fs::path path;
		Viewport( const std::string& text, const fs::path& dir )
		{
			path = dir / "live.RISEscene";
			{ std::ofstream o( path ); o << text; }
			if( !RISE_CreateJobPriv( &job ) || !job ) return;
			if( !job->LoadAsciiSceneViaCst( path.string().c_str() ) ) { safe_release( job ); return; }
			if( !CreateInteractiveMaterialPreviewPipeline( &rasterizer, &previewCaster, &polishCaster ) ) return;
			ctrl = new SceneEditController( *job, rasterizer );
			ctrl->Start();
		}
		~Viewport()
		{
			if( ctrl ) { ctrl->Stop(); delete ctrl; }
			if( rasterizer ) rasterizer->release();
			if( previewCaster ) previewCaster->release();
			if( polishCaster ) polishCaster->release();
			safe_release( job );
		}
		SimulatedMeshGeometry* Mesh() const
		{
			return dynamic_cast<SimulatedMeshGeometry*>( job->GetGeometries()->GetItem( "cloth" ) );
		}
		LiveSimulationStatus Live() const
		{
			LiveSimulationStatus s;
			for( int i = 0; i < 2000 && !ctrl->GetLiveSimulationStatus( "cloth", s ); ++i ) Sleep( 0.001 );
			return s;
		}
		std::vector<SceneSimulationStatus> Statuses() const
		{
			std::vector<SceneSimulationStatus> statuses;
			std::string error;
			for( int i = 0; i < 2000 && !ctrl->GetSimulations( statuses, error ); ++i ) Sleep( 0.002 );
			return statuses;
		}
		std::string ExpectedKey() const
		{
			std::vector<SceneSimulationStatus> statuses;
			std::string error;
			for( int i = 0; i < 2000 && !ctrl->GetSimulations( statuses, error ); ++i ) Sleep( 0.002 );
			return statuses.size() == 1 ? statuses[0].expectedKey : std::string();
		}
	};

	void TestLiveFromScene( const fs::path& scratch )
	{
		std::printf( "live from the scene, no pre-bake\n" );
		Viewport v( SceneText( "" ), scratch );
		Check( v.ctrl != nullptr, "a scene whose simulation has no cache loads and the viewport starts" );
		if( !v.ctrl ) return;
		SimulatedMeshGeometry* g = v.Mesh();
		Check( g && !g->HasSource() && g->Hidden(), "its consumer is unbound and hidden" );
		std::string error;
		Check( !v.ctrl->LiveSimulationAttachSimulation( "nonesuch", error ), "an unknown simulation is refused" );
		Check( v.ctrl->LiveSimulationAttachSimulation( "flag", error ), "LiveSimulationAttachSimulation( flag )", error );
		g = v.Mesh();
		Check( g && g->HasSource() && g->TopologyBuilt() && !g->Hidden() && g->Source().VertexCount() == 441,
			"the consumer took its topology (21 x 21) from the first published frame" );
		std::string refusal;
		Check( !v.ctrl->LiveSimulationAttachSimulation( "flag", refusal ), "a second attach is refused" );
		const std::string expected = v.ExpectedKey();
		LiveSimulationStatus s = v.Live();
		Check( !expected.empty() && s.cacheKey == expected, "the live run's key is the scene's expected key" );
		// Play while scrubbing: the solver samples the animated collider from its
		// own detached copy while the viewport poses the scene's.
		Check( v.ctrl->PlaybackPlay( 30.0, false ), "play" );
		for( int i = 0; i < 20; ++i ) {
			Sleep( 0.05 );
			if( v.ctrl->OnTimeScrubBegin() ) { v.ctrl->OnTimeScrub( 0.01 * i ); v.ctrl->OnTimeScrubEnd(); }
			v.ctrl->PlaybackPlay( 30.0, false );
		}
		Check( WaitFor( [&]{ return v.Live().framesPublished >= 20; }, 30.0 ), "the live run publishes frames",
			std::to_string( v.Live().framesPublished ) );
		v.ctrl->PlaybackPause();
		s = v.Live();
		Check( !s.failed && s.error.empty(), "the scene input samples without error", s.error );
		// Edit a parameter through the agent edit path: the run restarts with the new key.
		const SceneEditController::AgentCommitResult r =
			v.ctrl->ApplyAgentParamEdit( String( "flag" ), String( "" ), String( "gravity" ), String( "0 -5 0" ), nullptr );
		Check( r.applied, "the gravity edit applies", std::string( r.message.c_str() ) );
		const std::string edited = v.ExpectedKey();
		s = v.Live();
		Check( !edited.empty() && edited != expected && s.cacheKey == edited && v.ctrl->LiveSimulationCount() == 1,
			"the live run restarted with the edited key" );
		g = v.Mesh();
		Check( g && g->HasSource() && !g->Hidden(), "the re-derived scene's consumer is bound to the new run" );
		Check( v.ctrl->PlaybackPlay( 30.0, false ), "play the new run" );
		Check( WaitFor( [&]{ return v.Live().framesPublished >= 5; }, 30.0 ), "the new run publishes frames" );
		v.ctrl->PlaybackPause();
		// Detach: the consumer is unbound again (it has no cache).
		Check( v.ctrl->LiveSimulationDetach( "cloth", error ), "detach", error );
		g = v.Mesh();
		Check( g && !g->HasSource() && g->Hidden() && v.ctrl->LiveSimulationCount() == 0, "detached: unbound and hidden" );
		// Attach again, then close the scene while it plays.
		Check( v.ctrl->LiveSimulationAttachSimulation( "flag", error ), "attach again (same topology)", error );
		Check( v.ctrl->PlaybackPlay( 30.0, true ), "play" );
		Sleep( 0.2 );
	}

	// M5c: the Simulation category of the properties panel, end to end below the shells.
	void TestPropertiesCategory( const fs::path& scratch )
	{
		std::printf( "properties: the Simulation category\n" );
		using Cat = SceneEditController::Category;
		const fs::path dir = scratch / "props";
		std::error_code ec;
		fs::create_directories( dir, ec );
		fs::permissions( dir, fs::perms::owner_all, fs::perm_options::replace, ec );
		std::string trustError;
		Check( AddTrustedCacheRoot( dir, trustError ), "trust the private test directory", trustError );
		Viewport v( SceneText( "" ), dir );
		if( !v.ctrl ) { Check( false, "the scene loads" ); return; }
		Check( v.ctrl->CategoryEntityCount( Cat::Simulation ) == 1 &&
			v.ctrl->CategoryEntityName( Cat::Simulation, 0 ) == String( "flag" ), "the category lists the simulation" );
		Check( v.ctrl->SetSelection( Cat::Simulation, String( "flag" ) ), "select it" );
		v.ctrl->RefreshProperties();
		auto row = [&]( const char* name ) -> int {
			for( unsigned int i = 0; i < v.ctrl->PropertyCountFor( Cat::Simulation ); ++i )
				if( v.ctrl->PropertyNameFor( Cat::Simulation, i ) == String( name ) ) return static_cast<int>( i );
			return -1;
		};
		const unsigned int rows = v.ctrl->PropertyCountFor( Cat::Simulation );
		const int type = row( "chunk_type" ), vu = row( "vertices_u" ), substeps = row( "substeps" ), collider = row( "collider_object[0]" ),
			pin1 = row( "pin[1]" );
		Check( rows > 20 && type >= 0 && v.ctrl->PropertyValueFor( Cat::Simulation, type ) == String( "cloth_simulation" ),
			"descriptor-driven rows for the cloth_simulation chunk", std::to_string( rows ) );
		Check( vu >= 0 && v.ctrl->PropertyValueFor( Cat::Simulation, vu ) == String( "21" ) &&
			v.ctrl->PropertyEditableFor( Cat::Simulation, vu ), "an authored numeric field shows its value, editable" );
		Check( substeps >= 0 && v.ctrl->PropertyEditableFor( Cat::Simulation, substeps ), "an omitted field shows, editable" );
		bool ballOffered = false;
		if( collider >= 0 )
			for( unsigned int k = 0; k < v.ctrl->PropertyPresetCountFor( Cat::Simulation, collider ); ++k )
				if( v.ctrl->PropertyPresetValueFor( Cat::Simulation, collider, k ) == String( "ball" ) ) ballOffered = true;
		Check( collider >= 0 && v.ctrl->PropertyValueFor( Cat::Simulation, collider ) == String( "ball" ) &&
			v.ctrl->PropertyKindFor( Cat::Simulation, collider ) == static_cast<int>( ValueKind::Reference ) && ballOffered,
			"collider_object is an editable reference row offering the scene's objects" );
		Check( pin1 >= 0 && v.ctrl->PropertyValueFor( Cat::Simulation, pin1 ) == String( "u1v0" ), "a repeatable pin's occurrence row" );

		// Bake once (in process, as rise-sim does), so there is a cache to go stale.
		std::ostringstream out, err;
		const int code = WorkerMain( { "bake", v.path.string(), "flag" }, out, err );
		Check( code == WorkerFinished, "bake the scene's cache", out.str() + err.str() );
		const std::string baked = v.ExpectedKey();
		auto status = [&]() { const auto st = v.Statuses(); return st.size() == 1 ? st[0] : SceneSimulationStatus(); };
		Check( status().state == SceneSimulationState::Complete, "complete before the edit" );
		Check( status().memoryEstimate > 0 && status().costEstimate > 0 && status().wallEstimate > 0 &&
			!FormatSimulationEstimate( status() ).empty(), "the status carries cloth's estimates",
			FormatSimulationEstimate( status() ) );

		Check( v.ctrl->SetPropertyForCategory( Cat::Simulation, String( "substeps" ), String( "3" ) ), "edit substeps through the panel path" );
		SceneSimulationStatus st = status();
		Check( st.state == SceneSimulationState::Stale && st.staleReason == "parameters changed (substeps)" && v.ExpectedKey() != baked,
			"the edit makes the simulation stale: parameters changed (substeps)", st.staleReason );
		Check( st.framesAvailable == 6 || st.framesAvailable > 0, "the stale cache still plays" );
		Check( !fs::exists( st.cacheDir / "rise-sim.status.cbor" ) || status().state != SceneSimulationState::Baking,
			"the edit started no bake" );
		Check( v.ctrl->Undo(), "undo" );
		st = status();
		Check( st.state == SceneSimulationState::Complete && v.ExpectedKey() == baked && st.staleReason.empty(),
			"undo restores the configuration: complete again", st.staleReason );

		// An occurrence row: validated, routed to that line.
		Check( !v.ctrl->SetPropertyForCategory( Cat::Simulation, String( "pin[7]" ), String( "u1v1" ) ), "an absent occurrence is refused" );
		Check( v.ctrl->SetPropertyForCategory( Cat::Simulation, String( "pin[1]" ), String( "u1v1" ) ), "edit the second pin" );
		v.ctrl->RefreshProperties();
		const int pinAgain = row( "pin[1]" ), pin0 = row( "pin[0]" );
		Check( pinAgain >= 0 && v.ctrl->PropertyValueFor( Cat::Simulation, pinAgain ) == String( "u1v1" ) &&
			pin0 >= 0 && v.ctrl->PropertyValueFor( Cat::Simulation, pin0 ) == String( "u0v0" ),
			"only that occurrence changed" );
		Check( status().staleReason == "parameters changed (pins)", "stale: parameters changed (pins)", status().staleReason );
		Check( v.ctrl->Undo() && v.ExpectedKey() == baked, "undo" );

		// A collider edit (the scene input) is reported as such.
		const SceneEditController::AgentCommitResult r =
			v.ctrl->ApplyAgentParamEdit( String( "geo_ball" ), String( "" ), String( "radius" ), String( "0.3" ), nullptr );
		st = status();
		Check( r.applied && st.state == SceneSimulationState::Stale && st.staleReason == "parameters changed (colliders)",
			"resizing the collider: parameters changed (colliders)", st.staleReason + " " + std::string( r.message.c_str() ) );
		Check( v.ctrl->Undo() && status().state == SceneSimulationState::Complete, "undo" );

		// A live run follows a panel edit (the library resyncs; the shells need not).
		std::string error;
		Check( v.ctrl->LiveSimulationAttachSimulation( "flag", error ), "go live", error );
		Check( v.ctrl->SetPropertyForCategory( Cat::Simulation, String( "gravity" ), String( "0 -5 0" ) ), "edit gravity while live" );
		const std::string edited = v.ExpectedKey();
		Check( !edited.empty() && edited != baked && v.Live().cacheKey == edited, "the live run restarted with the edited key" );
		Check( v.ctrl->Undo() && v.Live().cacheKey == baked, "undo resyncs it back" );
		Check( v.ctrl->LiveSimulationDetach( "cloth", error ), "detach", error );
	}

	// M5c: the Play button's rule, and the clock's time scale.
	void TestPlaybackRule( const fs::path& scratch )
	{
		std::printf( "playback: frame stepping for ordinary animation, real time for simulations\n" );
		{
			// The clock alone: 10 frames per scene second at 2 scene s per wall s.
			std::vector<double> shown;
			std::uint64_t passes = 0;
			PlaybackClock::Hooks hooks;
			hooks.apply = [&]( double t ) { shown.push_back( t ); ++passes; return true; };
			hooks.completedPasses = [&]() { return ++passes; };   // the viewport always keeps up
			PlaybackClock clock( hooks );
			std::string error;
			const Clock::time_point t0 = Clock::now();
			Check( clock.Play( 0.0, 1.0, 0.0, 10.0, false, error, 2.0 ), "play at time scale 2", error );
			Check( WaitFor( [&]{ return !clock.Playing(); }, 3.0 ), "it ends" );
			const double wall = std::chrono::duration<double>( Clock::now() - t0 ).count();
			Check( wall > 0.4 && wall < 0.8 && !shown.empty() && shown.back() == 1.0 && shown.size() >= 8,
				"1 s of scene time in about 0.5 s of wall time, on the 0.1 s grid",
				std::to_string( wall ) + " s, " + std::to_string( shown.size() ) + " frames" );
			Check( !clock.Play( 0.0, 1.0, 0.0, 10.0, false, error, 0.0 ), "time scale 0 is refused" );
			clock.Shutdown();
		}
		const fs::path dir = scratch / "playback";
		std::error_code ec;
		fs::create_directories( dir, ec );
		{
			Viewport v( SceneText( "", false ), dir );
			if( !v.ctrl ) { Check( false, "the keyframed scene loads" ); return; }
			Check( v.ctrl->PlaybackPlay( 0.0, false ), "Play an ordinary animation" );
			PlaybackStatus s;
			v.ctrl->GetPlaybackStatus( s );
			Check( std::fabs( s.fps - 3.0 ) < 1e-9 && std::fabs( s.timeScale - 10.0 ) < 1e-9,
				"its 10 authored frames (3 per scene second) step at 30 per wall second",
				std::to_string( s.fps ) + " fps, scale " + std::to_string( s.timeScale ) );
			const Clock::time_point t0 = Clock::now();
			Check( WaitFor( [&]{ v.ctrl->GetPlaybackStatus( s ); return !s.playing; }, 5.0 ), "it ends" );
			const double wall = std::chrono::duration<double>( Clock::now() - t0 ).count();
			Check( wall < 2.0 && s.time == 3.0, "3 s of animation in about 0.3 s, as the 30 Hz shell timer played it",
				std::to_string( wall ) + " s" );
		}
		{
			Viewport v( SceneText( "" ), dir );
			if( !v.ctrl ) return;
			Check( v.ctrl->PlaybackPlay( 0.0, false ), "Play a scene with a simulation" );
			PlaybackStatus s;
			v.ctrl->GetPlaybackStatus( s );
			Check( s.timeScale == 1.0, "simulation assets play in real time",
				std::to_string( s.fps ) + " fps, scale " + std::to_string( s.timeScale ) );
			v.ctrl->PlaybackPause();
		}
	}
}

namespace
{
	std::string RigidSceneText()
	{
		return std::string( "RISE ASCII SCENE 7\n\nanimation_options\n{\n\ttime_start 0\n\ttime_end 1\n\tnum_frames 31\n}\n\n" )
			+ "film\n{\n\twidth 64\n\theight 36\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 1.4 2.6\n\tlookat 0 0.55 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
			"rigid_simulation\n{\n\tname drop\n\tframes 31\n\tcache caches/drop\n\tbody_object ball mass 0.1\n}\n\n"
			"sphere_geometry\n{\n\tname geo_ball\n\tradius 0.1\n}\n\n"
			"standard_object\n{\n\tname ball\n\tgeometry geo_ball\n\tposition 0 0.5 0\n\ttransform_source drop.bodies[ball]\n}\n\n";
	}

	// App-side loose ends (2026-11-27): live stepping of rigid.bodies drives the
	// objects that follow its bodies (transform_source), as a live cloth drives its mesh.
	void TestLiveRigid( const fs::path& scratch )
	{
		std::printf( "live rigid bodies drive their objects in the viewport\n" );
		const fs::path dir = scratch / "rigid";
		std::error_code ec;
		fs::create_directories( dir, ec );
		const std::string text = RigidSceneText();
		Viewport v( text, dir );
		if( !v.ctrl ) { Check( false, "the rigid scene loads and the viewport starts" ); return; }
		IObject* ball = const_cast<IObjectManager*>( v.job->GetScene()->GetObjects() )->GetItem( "ball" );
		Check( ball != nullptr, "the body's object exists" );
		if( !ball ) return;
		// An edit re-derives the scene: look the object up each time.
		const auto object = [&]() { return const_cast<IObjectManager*>( v.job->GetScene()->GetObjects() )->GetItem( "ball" ); };
		const auto height = [&]() { return object()->GetFinalTransformMatrix()._31; };
		const auto scrub = [&]( const double t ) {
			return v.ctrl->OnTimeScrubBegin() && v.ctrl->OnTimeScrub( t ) && v.ctrl->OnTimeScrubEnd();
		};
		const auto live = [&]() {
			LiveSimulationStatus s;
			for( int i = 0; i < 2000 && !v.ctrl->GetLiveSimulationStatus( "ball", s ); ++i ) Sleep( 0.001 );
			return s;
		};
		const auto statuses = v.Statuses();
		const std::string key0 = statuses.size() == 1 ? statuses[0].expectedKey : std::string();
		Check( statuses.size() == 1 && statuses[0].interactive && statuses[0].meshConsumers.size() == 1 &&
			statuses[0].meshConsumers[0] == "ball", "the rigid simulation is interactive and names the object that follows it" );
		bool hasAnimation = false;
		Check( v.ctrl->GetHasAnimation( hasAnimation ) && hasAnimation,
			"a declared simulation shows the timeline although the body has no keys before its first bake" );
		Check( scrub( 0.3 ) && std::fabs( height() - 0.5 ) < 1e-12, "with no cache and no live run the body is at its authored pose" );
		std::string error;
		Check( v.ctrl->LiveSimulationAttachSimulation( "drop", error ), "LiveSimulationAttachSimulation( drop )", error );
		Check( v.ctrl->LiveSimulationCount() == 1, "one live run" );
		std::string refusal;
		Check( !v.ctrl->LiveSimulationAttachSimulation( "drop", refusal ), "a second attach is refused" );
		LiveSimulationStatus s = live();
		Check( s.framesPublished >= 1 && s.framesTotal == 31 && !s.failed, "the run published its first frame", s.error );
		Check( v.ctrl->PlaybackPlay( 30.0, false ), "play" );
		Check( WaitFor( [&]{ return live().framesPublished >= 12; }, 60.0 ), "the live run publishes frames",
			std::to_string( live().framesPublished ) );
		v.ctrl->PlaybackPause();
		s = live();
		Check( !s.failed && s.latestFrame >= 11, "no failure", s.error );
		// The viewport pose follows the live frames: free fall from rest, y = 0.5 - g t^2 / 2.
		const double t = s.latestSceneTime;
		Check( t > 0.3 && scrub( t ), "scrub to the latest published frame", std::to_string( t ) );
		const double expected = 0.5 - 0.5 * 9.81 * t * t;
		Check( height() < 0.5 - 0.05 && std::fabs( height() - expected ) < 0.02,
			"the object is at the body's live pose (it fell as it should)", std::to_string( height() ) + " vs " + std::to_string( expected ) );
		const Matrix4 m = object()->GetFinalTransformMatrix();
		Check( std::fabs( m._30 ) < 1e-9 && std::fabs( m._32 ) < 1e-9, "and moved only along gravity" );
		Check( scrub( 0.0 ) && std::fabs( height() - 0.5 ) < 1e-9, "the first frame is the authored pose" );
		{
			// The simulation's inputs are the authored ones: neither the live pose nor a scrub changes the planned key.
			Check( scrub( t ) && height() < 0.5 - 0.05, "scrubbed to the live pose again" );
			const auto live = v.Statuses();
			Check( !key0.empty() && live.size() == 1 && live[0].expectedKey == key0,
				"a scrub to the live pose leaves the planned key unchanged while the run is attached" );
			Check( scrub( 0.0 ), "back to the first frame" );
		}
		// Frames that landed after the last scrub are folded in at the next one.
		const double before = live().latestSceneTime;
		Check( v.ctrl->PlaybackPlay( 30.0, false ), "play on" );
		Check( WaitFor( [&]{ return live().finished && live().latestSceneTime > 0.9; }, 60.0 ), "the run finishes its 31 frames",
			std::to_string( live().latestSceneTime ) + " from " + std::to_string( before ) );
		v.ctrl->PlaybackPause();
		const double later = live().latestSceneTime;
		Check( scrub( later ) && std::fabs( height() - ( 0.5 - 0.5 * 9.81 * later * later ) ) < 0.03,
			"a later frame moves the object further", std::to_string( height() ) );
		// Reset: the run starts over, the pose with it.
		Check( v.ctrl->LiveSimulationReset( "ball", error ), "reset", error );
		Check( scrub( 0.0 ) && std::fabs( height() - 0.5 ) < 1e-9 && live().framesPublished <= 2, "reset: back at the first frame",
			std::to_string( live().framesPublished ) );
		// An edit that changes the configuration restarts the run (gravity off: the body stays put).
		const SceneEditController::AgentCommitResult r =
			v.ctrl->ApplyAgentParamEdit( String( "drop" ), String( "" ), String( "gravity" ), String( "0 0 0" ), nullptr );
		Check( r.applied, "the gravity edit applies", std::string( r.message.c_str() ) );
		Check( v.ctrl->LiveSimulationCount() == 1, "the live run survived the edit (restarted)" );
		Check( v.ctrl->PlaybackPlay( 30.0, false ), "play the edited run" );
		Check( WaitFor( [&]{ return live().latestSceneTime > 0.2; }, 60.0 ), "the edited run advances" );
		v.ctrl->PlaybackPause();
		Check( scrub( live().latestSceneTime ) && std::fabs( height() - 0.5 ) < 1e-6, "with no gravity the body stays where it was authored",
			std::to_string( height() ) );
		// Detach: no live run, no cache: the authored pose again.
		Check( v.ctrl->LiveSimulationDetach( "ball", error ), "detach", error );
		Check( v.ctrl->LiveSimulationCount() == 0 && scrub( 0.3 ) && std::fabs( height() - 0.5 ) < 1e-12,
			"detached: the object is at its authored pose" );
		Check( !v.job->GetScene()->GetAnimator()->AreThereAnyKeyframedObjects(), "and its live keyframes are gone" );
	}
}

namespace
{
	std::map<std::pair<std::int64_t, std::string>, std::string> DiskDigests( const fs::path& dir, std::string& key, bool& complete )
	{
		std::map<std::pair<std::int64_t, std::string>, std::string> out;
		CacheSnapshot snapshot;
		std::string error;
		if( !CacheSnapshot::Open( dir, std::size_t( 64 ) << 20, snapshot, error ) ) return out;
		key = snapshot.Description().key;
		complete = snapshot.Complete();
		for( const auto& e : snapshot.Entries() ) out[{ e.index, e.output }] = e.digest;
		return out;
	}

	// Record on a transform producer (rigid.bodies): the run, played to its end, leaves a complete sealed cache that
	// equals a bake of the same frames; an interrupted recording leaves a partial cache a bake then replaces.
	void TestRecordRigid( const fs::path& scratch )
	{
		std::printf( "record a live rigid run\n" );
		const fs::path dir = scratch / "rigidrec";
		std::error_code ec;
		fs::create_directories( dir, ec );
		Viewport v( RigidSceneText(), dir );
		if( !v.ctrl ) { Check( false, "the rigid scene loads and the viewport starts" ); return; }
		const fs::path recDir = dir / "recorded";
		const auto live = [&]() {
			LiveSimulationStatus s;
			for( int i = 0; i < 2000 && !v.ctrl->GetLiveSimulationStatus( "ball", s ); ++i ) Sleep( 0.001 );
			return s;
		};
		std::string error;
		Check( v.ctrl->LiveSimulationAttachSimulation( "drop", error ), "attach", error );
		Check( v.ctrl->LiveSimulationRecord( "ball", recDir.string(), error ), "Record on the rigid run", error );
		Check( live().recording, "the run is recording" );
		// Interrupted: stopped before the run ended.
		std::string key;
		bool complete = true;
		const auto partial = DiskDigests( recDir, key, complete );
		Check( !partial.empty() && !complete, "an unfinished recording is a partial cache" );
		// Play to the end: sealed.
		Check( v.ctrl->PlaybackPlay( 30.0, false ), "play" );
		Check( WaitFor( [&]{ return live().finished; }, 90.0 ), "the recorded run finishes", std::to_string( live().framesPublished ) );
		v.ctrl->PlaybackPause();
		// The last frame is published just before the writer seals the cache on the run's thread.
		Check( WaitFor( [&]{ std::string e; return InspectCache( recDir, std::size_t( 64 ) << 20, e ) == CacheState::Complete; }, 90.0 ),
			"the recording seals once the run has finished" );
		std::string recordedKey;
		bool recordedComplete = false;
		const auto recorded = DiskDigests( recDir, recordedKey, recordedComplete );
		Check( recordedComplete && recorded.size() == 31, "the recording is complete with 31 frames", std::to_string( recorded.size() ) );
		Check( InspectCache( recDir, std::size_t( 64 ) << 20, error ) == CacheState::Complete, "and sealed (the cache inspects as complete)", error );
		Check( !v.Statuses().empty() && recordedKey == v.Statuses()[0].expectedKey, "under the scene's planned key" );
		// Equal to a bake of the same frames.
		std::ostringstream out, err;
		const int code = WorkerMain( { "bake", v.path.string(), "drop" }, out, err );
		Check( code == WorkerFinished, "bake the same scene", out.str() + err.str() );
		std::string bakedKey;
		bool bakedComplete = false;
		const auto baked = DiskDigests( dir / "caches" / "drop", bakedKey, bakedComplete );
		Check( bakedComplete && bakedKey == recordedKey && baked == recorded, "the recorded frames equal the baked frames byte for byte",
			std::to_string( baked.size() ) + " baked, " + std::to_string( recorded.size() ) + " recorded" );
		// A second recording interrupted halfway, then a bake into the same directory.
		const fs::path halfDir = dir / "half";
		Check( v.ctrl->LiveSimulationRecord( "ball", halfDir.string(), error ), "Record again", error );
		Check( v.ctrl->PlaybackPlay( 30.0, false ), "play the second recording" );
		Check( WaitFor( [&]{ return live().framesPublished >= 6; }, 60.0 ), "it records a few frames" );
		v.ctrl->PlaybackPause();
		Check( v.ctrl->LiveSimulationDetach( "ball", error ), "detach mid-recording", error );
		bool halfComplete = true;
		const auto half = DiskDigests( halfDir, key, halfComplete );
		Check( !half.empty() && half.size() < 31 && !halfComplete, "the interrupted recording is partial", std::to_string( half.size() ) );
		Check( !fs::exists( halfDir / "rise-sim.job.cbor" ), "and has no job record" );
	}
}

// Phase 0 slice 1f: a rigid drop whose ball a cloth sheet catches, coupled through a
// simulation_group (`group`) or one way through the sheet's port_source (`feed`).
std::string CoupledSceneText( const std::string& group, const std::string& feed )
{
	return std::string( "RISE ASCII SCENE 7\n\nanimation_options\n{\n\ttime_start 0\n\ttime_end 1\n\tnum_frames 7\n}\n\n" )
		+ "film\n{\n\twidth 64\n\theight 36\n}\n\n"
		"pinhole_camera\n{\n\tlocation 1.2 0.8 1.6\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"rigid_simulation\n{\n\tname drop\n\tframes 7\n\tcache caches/drop\n\tbody_object ball mass 0.05\n}\n\n"
		"sphere_geometry\n{\n\tname geo_ball\n\tradius 0.1\n}\n\n"
		"standard_object\n{\n\tname ball\n\tgeometry geo_ball\n\tposition 0 0.15 0\n\ttransform_source drop.bodies[ball]\n}\n\n"
		"cloth_simulation\n{\n\tname sheet\n\tsize_u 0.6\n\tsize_v 0.6\n\tvertices_u 9\n\tvertices_v 9\n\tframes 7\n"
		"\tcache caches/sheet\n\torigin -0.3 0 0.3\n\tpin u0v0\n\tpin u1v0\n\tpin u0v1\n\tpin u1v1\n\tcollider_port ball\n" + feed + "}\n\n"
		"simulated_mesh_geometry\n{\n\tname cloth\n\tsource sheet.surface\n\tdouble_sided TRUE\n}\n\n"
		"standard_object\n{\n\tname net\n\tgeometry cloth\n}\n\n" + group +
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\toidn_denoise FALSE\n}\n\n";
}

// The text of the warnings logged while capturing (a resync reports a stopped run there).
class LiveWarnings : public virtual ILogPrinter, public virtual Implementation::Reference
{
public:
	void Print( const LogEvent& event ) override
	{
		std::lock_guard<std::mutex> hold( mutex_ );
		if( on_ && ( event.eType == eLog_Warning || event.eType == eLog_Error ) ) text_ += std::string( event.szMessage ) + "\n";
	}
	void Flush() override {}
	void Begin() { std::lock_guard<std::mutex> hold( mutex_ ); on_ = true; text_.clear(); }
	std::string End() { std::lock_guard<std::mutex> hold( mutex_ ); on_ = false; return text_; }
	static LiveWarnings& Installed()
	{
		static LiveWarnings* capture = [] { auto* c = new LiveWarnings(); GlobalLogPriv()->AddPrinter( c ); c->release(); return c; }();
		return *capture;
	}
protected:
	~LiveWarnings() override {}
private:
	std::mutex mutex_;
	bool on_ = false;
	std::string text_;
};

// Phase 0 slice 1f: live playback steps one solver alone, so it refuses a coupled
// simulation (a group member, or a port_source simulation) and names the run to bake,
// where it used to step the member solo; the status does not offer it as interactive.
void TestLiveRefusesCoupled( const fs::path& scratch )
{
	std::printf( "live playback refuses coupled simulations\n" );
	const fs::path dir = scratch / "coupled";
	std::error_code ec;
	fs::create_directories( dir, ec );
	const std::string group = "simulation_group\n{\n\tname tramp\n\tcache caches/tramp\n\tmembers drop\n\tmembers sheet\n"
		"\tconnect drop.body_state -> sheet.collider_surface via rigid_surface body=ball\n"
		"\tconnect sheet.collider_reaction -> drop.body_load via contact_reaction targets=ball\n"
		"\tpolicy implicit\n\tmember_order drop sheet\n\ttolerance 1e-6\n\tabsolute_tolerance 1e-4\n}\n\n";
	{
		Viewport v( CoupledSceneText( group, "" ), dir );
		if( !v.ctrl ) { Check( false, "the group scene loads and the viewport starts" ); return; }
		std::string error;
		for( const char* member : { "sheet", "drop" } ) {
			error.clear();
			Check( !v.ctrl->LiveSimulationAttachSimulation( member, error ) &&
				error.find( "member of simulation_group `tramp`" ) != std::string::npos &&
				error.find( "rise-sim bake <scene> tramp" ) != std::string::npos,
				std::string( "a group member (" ) + member + ") is refused and the group named", error );
		}
		error.clear();
		Check( !v.ctrl->LiveSimulationAttachSimulation( "tramp", error ) && error.find( "no solver to run" ) != std::string::npos,
			"the group itself has no solver to run", error );
		Check( v.ctrl->LiveSimulationCount() == 0, "nothing runs live" );
		const auto statuses = v.Statuses();
		bool memberInteractive = false, configured = statuses.size() == 3;
		for( const auto& s : statuses ) {
			if( s.name == "tramp" ) continue;
			memberInteractive = memberInteractive || s.interactive;
			configured = configured && !s.expectedKey.empty();
		}
		Check( configured && !memberInteractive, "the members are planned but not offered as interactive" );
	}
	{
		const std::string feed = "\tport_source collider_surface from drop.bodies via rigid_surface body=ball\n";
		Viewport v( CoupledSceneText( "", feed ), dir );
		if( !v.ctrl ) { Check( false, "the port_source scene loads and the viewport starts" ); return; }
		std::string error;
		Check( !v.ctrl->LiveSimulationAttachSimulation( "sheet", error ) &&
			error.find( "port_source" ) != std::string::npos && error.find( "rise-sim bake <scene> sheet" ) != std::string::npos,
			"a port_source simulation is refused", error );
		Check( v.ctrl->LiveSimulationCount() == 0, "nothing runs live" );
		// The simulation it reads is not coupled by that: it still runs live.
		error.clear();
		Check( v.ctrl->LiveSimulationAttachSimulation( "drop", error ), "its upstream still runs live", error );
		Check( v.ctrl->LiveSimulationCount() == 1, "one live run" );
		Check( v.ctrl->LiveSimulationDetach( "ball", error ), "detach the upstream", error );
	}
	{
		// A live run that an edit makes coupled stops (the resync refuses it as an attach does).
		using Cat = SceneEditController::Category;
		const std::string pair = "cloth_simulation\n{\n\tname spare\n\tsize_u 0.6\n\tsize_v 0.6\n\tvertices_u 9\n"
			"\tvertices_v 9\n\tframes 7\n\tcache caches/spare\n\torigin -0.3 0.5 0.3\n}\n\n"
			"simulation_group\n{\n\tname pair\n\tcache caches/pair\n\tmembers sheet\n\tmembers spare\n}\n\n";
		Viewport v( CoupledSceneText( pair, "" ), dir );
		if( !v.ctrl ) { Check( false, "the resync scene loads and the viewport starts" ); return; }
		std::string error;
		Check( v.ctrl->LiveSimulationAttachSimulation( "drop", error ), "an uncoupled rigid simulation goes live", error );
		Check( v.ctrl->LiveSimulationCount() == 1, "one live run" );
		LiveWarnings& warnings = LiveWarnings::Installed();
		auto liveStatus = [&]( LiveSimulationStatus& s ) {
			for( int i = 0; i < 2000; ++i ) { if( v.ctrl->GetLiveSimulationStatus( "ball", s ) ) return true; Sleep( 0.001 ); }
			return false;
		};
		// Control: an edit that leaves the live simulation uncoupled keeps its run.
		LiveSimulationStatus before;
		Check( liveStatus( before ), "the live run's status" );
		Check( v.ctrl->SetSelection( Cat::Simulation, String( "spare" ) ), "select an unrelated cloth" );
		v.ctrl->RefreshProperties();
		warnings.Begin();
		Check( v.ctrl->SetPropertyForCategory( Cat::Simulation, String( "vertices_u" ), String( "11" ) ),
			"edit the unrelated cloth" );
		const std::string unrelated = warnings.End();
		LiveSimulationStatus after;
		Check( v.ctrl->LiveSimulationCount() == 1 && liveStatus( after ) &&
			!after.failed && after.cacheKey == before.cacheKey && unrelated.find( "stopped" ) == std::string::npos,
			"an unrelated edit keeps the live run", unrelated );
		Check( v.ctrl->SetSelection( Cat::Simulation, String( "pair" ) ), "select the group" );
		v.ctrl->RefreshProperties();
		warnings.Begin();
		Check( v.ctrl->SetPropertyForCategory( Cat::Simulation, String( "members[1]" ), String( "drop" ) ),
			"make the live simulation a member of the group" );
		Check( WaitFor( [&]{ return v.ctrl->LiveSimulationCount() == 0; }, 30.0 ),
			"the resync stops the live run that became coupled",
			std::to_string( v.ctrl->LiveSimulationCount() ) );
		const std::string stopped = warnings.End();
		Check( stopped.find( "live simulation `drop` stopped: `drop` is a member of simulation_group `pair`" ) != std::string::npos,
			"and says why", stopped );
		error.clear();
		Check( !v.ctrl->LiveSimulationAttachSimulation( "drop", error ) &&
			error.find( "member of simulation_group `pair`" ) != std::string::npos, "and it cannot go live again", error );
		Check( v.ctrl->Undo(), "undo the membership" );
		error.clear();
		Check( v.ctrl->LiveSimulationAttachSimulation( "drop", error ), "uncoupled again, it goes live", error );
		Check( v.ctrl->LiveSimulationDetach( "ball", error ), "detach", error );
	}
}

int Run()
{
	std::setvbuf( stdout, nullptr, _IONBF, 0 );
	const fs::path scratch = RISE::TestSupport::ScratchRunDir( "simlv_", "s" );
	std::error_code ec;
	fs::create_directories( scratch, ec );
#ifndef _WIN32
	// Scenes without `cache` use the per-user default: never the real one (the harness sets this per test).
	::setenv( "RISE_SIMULATION_CACHE_DIR", ( scratch / "user-cache" ).string().c_str(), 0 );
#endif
	std::printf( "SimulationSceneLiveTest (simulation M4)\n" );
	std::string error;
	Check( RegisterBuiltinSolvers( error ), "built-in solvers register", error );
	TestLiveFromScene( scratch );
	TestPropertiesCategory( scratch );
	TestPlaybackRule( scratch );
	TestLiveRigid( scratch );
	TestRecordRigid( scratch );
	TestLiveRefusesCoupled( scratch );
	fs::remove_all( RISE::TestSupport::ScratchTestRoot( "simlv_" ), ec );
	std::printf( "\n%d passed, %d failed\n", passes, failures );
	return failures ? 1 : 0;
}

} // namespace Suite_SimulationSceneLiveTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SimulationSceneTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationSceneTest] ---\n");
		const int rc = Suite_SimulationSceneTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationSceneTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationSceneLiveTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationSceneLiveTest] ---\n");
		const int rc = Suite_SimulationSceneLiveTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationSceneLiveTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SimulationSceneSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
