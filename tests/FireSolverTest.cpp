// The production fire behind the generic solver contract (simulation M2,
// track C): "fire.methane" through the rise-sim worker on a short tier-6
// window (frame origin 0.0625 s, end 0.13 s: about 80 accepted steps, two
// frames).
//
//   configuration  every result-affecting option changes the cache key,
//                  the run-control parameter workers does not, the process
//                  environment (RISE_FIRE_*) never changes a configuration
//                  (the fire library reads its run settings only from the
//                  solver's FireRunConfig), malformed values are refused
//   bake           sealed native cache; each native frame is byte-identical
//                  to importing the sealed legacy sequence the bake also
//                  wrote, decodes to the same voxels, and fire_medium's
//                  reader plays the cache directly; the fire checkpoint codec
//                  writes the same bytes in memory as on disk
//   stop/resume    --stop-after-frames, then a stop between frames (SIGINT on
//                  POSIX, the rise-sim stop file on Windows), then resume:
//                  sealed cache, legacy frames and final fire checkpoint
//                  identical to the uninterrupted bake
//   extended       (RISE_TEST_EXTENDED=1 or --extended) legacy frames
//                  byte-identical to the pre-existing capstone path for the
//                  same window; fast mode bakes and resumes
//
// Version 6: the native frames are built without OpenVDB, so the bakes run on
// every platform -- on Metal where it exists, otherwise on the experimental CPU
// backend (parameter backend "cpu").  The legacy-export checks (VDB frames,
// sealed sequence manifest, capstone identity) need a build with OpenVDB.
//
// Every fire run and every configuration runs in a child process, so each
// starts from a clean process (environment, Metal contexts, timings).  The
// fire library itself keeps no per-run process state: the two-solvers child
// runs two fire solvers concurrently in one process.
#include "../src/Library/Simulation/SimulationWorker.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Parcels/ParcelPorts.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Simulation/Fire/FireParameterSchema.h"
#include "../src/Library/Utilities/FireEOSPrefixTableCache.h"
#include "../src/Library/Utilities/FireProductionCompute.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/FireSequenceCache.h"
#include "../src/Library/Simulation/Fire/FireRun.h"
#include "../src/Library/Simulation/Fire/FireRunDriver.h"
#include "../src/Library/Utilities/FireProductionSourceV2.h"
#include "../src/Library/Simulation/Fire/FireStepRunner.h"
#include "../src/Library/Simulation/SimulationParameterSchema.h"
#include "../tools/FireRunConfigEnvironment.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IRasterImageReader.h"
#include "../src/Library/Rendering/FileEncoderObserver.h"
#include "../src/Library/Utilities/MemoryBuffer.h"
#include "TestChildProcess.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace RISE;
using namespace RISE::Simulation;
namespace fs = std::filesystem;
using V = RISECBOR64::Value;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << (detail.empty() ? "" : ": ") << detail << "\n"; }
	else std::cout << "ok: " << what << "\n";
}

Bytes ReadAll(const fs::path& path)
{
	std::ifstream f(path, std::ios::binary);
	return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

std::string ReadText(const fs::path& path)
{
	const auto b = ReadAll(path);
	return std::string(b.begin(), b.end());
}

void WriteBytes(const fs::path& path, const Bytes& bytes)
{
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void WriteText(const fs::path& path, const std::string& text)
{
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	f << text;
}

// ---------------------------------------------------------------- children

// Child entry: the worker with the fire solver registered.
int WorkerChild(int argc, char** argv)
{
	std::string error;
	if (!RegisterFireSolver(error)) { std::cerr << error << "\n"; return 1; }
	std::vector<std::string> args(argv, argv + argc);
	return WorkerMain(args, std::cout, std::cerr);
}

// Child entry: configure once from a canonical CBOR parameter file and print
// the cache key, the effective parameters (hex) and the notes.
int ConfigureChild(const char* parameterFile)
{
	std::string error;
	V parameters;
	if (!RegisterFireSolver(error) || !RISECBOR64::DecodeCanonical(ReadAll(parameterFile), parameters, &error)) {
		std::cout << "ERROR " << error << "\n"; return 1; }
	auto solver = CreateSolver("fire.methane", error);
	SolverDescription d;
	NoSceneInputs inputs;
	if (!solver || !solver->Configure(parameters, inputs, d, error) || !PrepareCacheDescription(d, inputs, "", error)) {
		std::cout << "ERROR " << error << "\n"; return 1; }
	Bytes effective;
	RISECBOR64::Encode(d.effectiveParameters, effective, &error);
	std::cout << "KEY " << d.cache.key << "\nEFFECTIVE ";
	for (unsigned char c : effective) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", c); std::cout << hex; }
	std::cout << "\nFRAMES " << d.cache.count << "\nDETERMINISTIC " << d.capabilities.deterministic << "\n";
	for (const auto& note : d.notes) std::cout << "NOTE " << note << "\n";
	for (const auto& b : d.capabilities.backends) std::cout << "BACKEND " << b.name << " " << BackendStatusName(b.status)
		<< " " << b.available << "\n";
	return 0;
}

// Child entry: the process environment changes between Configure and Start; the
// solver's run settings are its own, so Start is unaffected.
int StartMismatchChild(const char* parameterFile, const char* side)
{
	std::string error;
	V parameters;
	if (!RegisterFireSolver(error) || !RISECBOR64::DecodeCanonical(ReadAll(parameterFile), parameters, &error)) return 1;
	auto solver = CreateSolver("fire.methane", error);
	SolverDescription d;
	NoSceneInputs inputs;
	if (!solver || !solver->Configure(parameters, inputs, d, error)) { std::cout << "ERROR " << error << "\n"; return 1; }
#if defined(_WIN32)
	_putenv_s("RISE_FIRE_METHANE_SOOT_YIELD", "0.4");
#else
	setenv("RISE_FIRE_METHANE_SOOT_YIELD", "0.4", 1);
#endif
	if (!solver->SetSideOutputDirectory(side, error)) return 1;
	if (solver->Start(error)) { std::cout << "STARTED\n"; return 0; }
	std::cout << "START_REFUSED " << error << "\n";
	return 1;
}

// Keeps every published frame's payload, by index.
struct RecordingSink final : IFrameSink {
	std::map<std::int64_t, Bytes> frames;
	bool Publish(std::int64_t index, const std::string&, double, std::shared_ptr<const Bytes> payload, const Bytes&,
		std::string&) override
		{ frames[index] = payload ? *payload : Bytes(); return true; }
};

std::unique_ptr<ISimulationSolver> ConfiguredSolver(const V& parameters, std::string& key, std::string& error,
	std::vector<std::string>* notes = nullptr)
{
	auto solver = CreateSolver("fire.methane", error);
	SolverDescription d;
	NoSceneInputs inputs;
	if (!solver || !solver->Configure(parameters, inputs, d, error) || !PrepareCacheDescription(d, inputs, "", error))
		return nullptr;
	key = d.cache.key;
	if (notes) *notes = d.notes;
	return solver;
}

// Starts an in-memory run (no side-output directory) and publishes `frames` frames.
bool RunFrames(ISimulationSolver& solver, int frames, RecordingSink& sink, std::string& error)
{
	if (!solver.Start(error)) return false;
	for (int i = 0; i < frames; ++i) {
		AdvanceRequest request;
		AdvanceResult result;
		if (!solver.Advance(request, sink, nullptr, nullptr, result, error)) return false;
	}
	return true;
}

std::string Digest(const RecordingSink& sink, std::int64_t index)
{
	const auto found = sink.frames.find(index);
	return found == sink.frames.end() ? std::string("missing") : RISECBOR64::SHA256Hex(found->second);
}

// Child entry (Phase 0 slice 1c): no fire state is shared between runs.  Each line
// prints frame digests; the parent compares them.
//   REFERENCE  certified and fast runs, each alone, in memory, frames 0..2 / 0..1
//   CONCURRENT a certified and a fast methane solver and a certified propane solver
//              (three distinct EOS tables) on three threads at once, frames 0..1
//   RESTORED   a certified run checkpointed after frame 1, restored in memory into a
//              new solver while another solver lives, frame 2
//   KEYS       the two configurations' cache keys
int TwoSolversChild(const char* parameterFile)
{
	std::string error;
	V parameters;
	if (!RegisterFireSolver(error) || !RISECBOR64::DecodeCanonical(ReadAll(parameterFile), parameters, &error)) return 1;
	V::Members fastMembers = parameters.GetMap(), propaneMembers = parameters.GetMap();
	fastMembers.emplace_back("mode", V::String("fast"));
	propaneMembers.emplace_back("fuel", V::String("propane"));
	const V fastParameters = V::MapValue(fastMembers), propaneParameters = V::MapValue(propaneMembers);
	// First, from an empty EOS table cache: all configured before any runs, then stepping
	// concurrently.  Both certified fuels build their table while the others run.
	std::string keyA, keyB, keyC, errorA, errorB, errorC;
	auto first = ConfiguredSolver(parameters, keyA, errorA);
	auto second = ConfiguredSolver(fastParameters, keyB, errorB);
	auto third = ConfiguredSolver(propaneParameters, keyC, errorC);
	if (!first || !second || !third) { std::cout << "CONFIGURE_REFUSED " << errorA << errorB << errorC << "\n"; return 3; }
	std::cout << "KEYS " << keyA << " " << keyB << " " << keyC << "\n";
	RecordingSink firstSink, secondSink, thirdSink;
	bool firstOK = false, secondOK = false, thirdOK = false;
	std::thread a([&] { firstOK = RunFrames(*first, 2, firstSink, errorA); });
	std::thread b([&] { secondOK = RunFrames(*second, 2, secondSink, errorB); });
	std::thread c([&] { thirdOK = RunFrames(*third, 2, thirdSink, errorC); });
	a.join();
	b.join();
	c.join();
	if (!firstOK || !secondOK || !thirdOK) {
		std::cout << "CONCURRENT_FAILED " << errorA << " | " << errorB << " | " << errorC << "\n"; return 4; }
	std::cout << "CONCURRENT " << Digest(firstSink, 0) << " " << Digest(firstSink, 1) << " "
		<< Digest(secondSink, 0) << " " << Digest(secondSink, 1) << " "
		<< Digest(thirdSink, 0) << " " << Digest(thirdSink, 1) << "\n";
	first.reset();
	second.reset();
	third.reset();
	// Each alone.
	std::string key;
	RecordingSink certifiedAlone, fastAlone, propaneAlone;
	{
		auto certified = ConfiguredSolver(parameters, key, error);
		if (!certified || !RunFrames(*certified, 3, certifiedAlone, error)) { std::cout << "REFERENCE_FAILED " << error << "\n"; return 2; }
	}
	{
		auto fast = ConfiguredSolver(fastParameters, key, error);
		if (!fast || !RunFrames(*fast, 2, fastAlone, error)) { std::cout << "REFERENCE_FAILED " << error << "\n"; return 2; }
	}
	{
		auto propane = ConfiguredSolver(propaneParameters, key, error);
		if (!propane || !RunFrames(*propane, 2, propaneAlone, error)) { std::cout << "REFERENCE_FAILED " << error << "\n"; return 2; }
	}
	std::cout << "REFERENCE " << Digest(certifiedAlone, 0) << " " << Digest(certifiedAlone, 1) << " "
		<< Digest(certifiedAlone, 2) << " " << Digest(fastAlone, 0) << " " << Digest(fastAlone, 1)
		<< " " << Digest(propaneAlone, 0) << " " << Digest(propaneAlone, 1) << "\n";
	// In-memory checkpoint and restore, with a second solver alive.
	Bytes checkpoint;
	{
		std::string key;
		auto interrupted = ConfiguredSolver(parameters, key, error);
		RecordingSink sink;
		if (!interrupted || !RunFrames(*interrupted, 2, sink, error) || !interrupted->Checkpoint(checkpoint, error)) {
			std::cout << "CHECKPOINT_FAILED " << error << "\n"; return 5; }
	}
	{
		std::string key, otherKey;
		auto restored = ConfiguredSolver(parameters, key, error);
		auto other = ConfiguredSolver(fastParameters, otherKey, error);
		RecordingSink sink;
		AdvanceRequest request;
		AdvanceResult result;
		if (!restored || !other || !restored->Restore(checkpoint, error) || !other->Start(error) ||
			!restored->Advance(request, sink, nullptr, nullptr, result, error)) {
			std::cout << "RESTORE_FAILED " << error << "\n"; return 6; }
		std::cout << "RESTORED " << Digest(sink, 2) << "\n";
	}
	return 0;   // every run is abandoned and joined as its solver is destroyed
}

// Child entry: solver contract section 3 -- after a failed Configure the solver is
// unconfigured.  Each refused configuration (refused early, and after the new run was
// already planned) follows a good one; Start must then refuse, and a good Configure
// must work again with its own key.  Prints OK or what went wrong.
int ReconfigureChild(const char* parameterFile)
{
	std::string error;
	V parameters;
	if (!RegisterFireSolver(error) || !RISECBOR64::DecodeCanonical(ReadAll(parameterFile), parameters, &error)) return 1;
	auto with = [&](V::Members changed) {
		for (const auto& m : parameters.GetMap())
			if (std::none_of(changed.begin(), changed.end(), [&](const V::Members::value_type& c) { return c.first == m.first; }))
				changed.push_back(m);
		return V::MapValue(changed);
	};
	const std::vector<std::pair<const char*, V>> refused{
		{"a later bad field after a new tier", with({{"tier", V::Unsigned(6)}, {"mode", V::String("bogus")}})},
		{"an unknown parameter", with({{"colour", V::String("red")}})},
		{"parameters that are not a map", V::Unsigned(1)},
		{"a window past the end of the new case", with({{"tier", V::Unsigned(6)}, {"end_time_s", V::Float(1e6)}})}};
	std::string key;
	auto solver = ConfiguredSolver(parameters, key, error);
	if (!solver) { std::cout << "CONFIGURE_REFUSED " << error << "\n"; return 2; }
	NoSceneInputs inputs;
	for (const auto& bad : refused) {
		SolverDescription d;
		if (solver->Configure(bad.second, inputs, d, error)) { std::cout << "ACCEPTED " << bad.first << "\n"; return 3; }
		if (solver->SetSideOutputDirectory("unused", error) || solver->Start(error) ||
			error.find("must be configured") == std::string::npos) {
			std::cout << "STARTABLE after " << bad.first << ": " << error << "\n"; return 4; }
		if (!solver->Configure(parameters, inputs, d, error) || !PrepareCacheDescription(d, inputs, "", error) ||
			d.cache.key != key) { std::cout << "NOT_RECONFIGURED after " << bad.first << ": " << error << "\n"; return 5; }
	}
	if (!solver->Start(error)) { std::cout << "START_REFUSED " << error << "\n"; return 6; }
	std::cout << "OK\n";
	return 0;
}

// Child entry: methane, propane and wood certified runs, all at once from an empty EOS
// table cache, and then each alone.
int ThreeFuelsChild(const char* parameterFile)
{
	std::string error;
	V parameters;
	if (!RegisterFireSolver(error) || !RISECBOR64::DecodeCanonical(ReadAll(parameterFile), parameters, &error)) return 1;
	struct FuelRun { V parameters; std::unique_ptr<ISimulationSolver> solver; RecordingSink alone, together; std::string error; bool ok = false; };
	std::array<FuelRun, 3> runs;
	const char* fuels[3] = {"methane", "propane", "wood"};
	std::string key;
	for (std::size_t i = 0; i < runs.size(); ++i) {
		V::Members m = parameters.GetMap();
		m.emplace_back("fuel", V::String(fuels[i]));
		runs[i].parameters = V::MapValue(m);
		if (!(runs[i].solver = ConfiguredSolver(runs[i].parameters, key, error))) {
			std::cout << "CONFIGURE_REFUSED " << fuels[i] << " " << error << "\n"; return 3; }
	}
	std::vector<std::thread> threads;
	for (auto& run : runs) threads.emplace_back([&run] { run.ok = RunFrames(*run.solver, 2, run.together, run.error); });
	for (auto& thread : threads) thread.join();
	for (std::size_t i = 0; i < runs.size(); ++i) {
		runs[i].solver = ConfiguredSolver(runs[i].parameters, key, error);
		if (!runs[i].solver || !RunFrames(*runs[i].solver, 2, runs[i].alone, error)) {
			std::cout << "REFERENCE_FAILED " << fuels[i] << " " << error << "\n"; return 2; }
		runs[i].solver.reset();
	}
	int code = 0;
	for (std::size_t i = 0; i < runs.size(); ++i) {
		const bool same = runs[i].ok && runs[i].alone.frames.size() == 2 && runs[i].alone.frames == runs[i].together.frames;
		std::cout << (same ? "SAME " : "DIFFERENT ") << fuels[i] << " " << Digest(runs[i].alone, 1) << " "
			<< Digest(runs[i].together, 1) << " " << runs[i].error << "\n";
		if (!same) code = 4;
	}
	return code;
}

// Child entry: runs every parameter file <name>.<frames>.cbor in a directory, in memory
// and one after the other, and prints "EFFECT <name> <digest of each frame after the
// first>", or "FAILED <name> <error>" and goes on to the next.
int EffectsChild(const char* directory)
{
	std::string error;
	if (!RegisterFireSolver(error)) return 1;
	std::vector<fs::path> files;
	for (const auto& entry : fs::directory_iterator(directory)) if (entry.path().extension() == ".cbor") files.push_back(entry.path());
	std::sort(files.begin(), files.end());
	int code = 0;
	for (const auto& file : files) {
		const auto start = std::chrono::steady_clock::now();
		const std::string name = file.stem().stem().string();
		const int frames = std::atoi(file.stem().extension().string().c_str() + 1);
		V parameters;
		std::string key;
		RecordingSink sink;
		std::unique_ptr<ISimulationSolver> solver;
		if (!RISECBOR64::DecodeCanonical(ReadAll(file), parameters, &error) ||
			!(solver = ConfiguredSolver(parameters, key, error)) || !RunFrames(*solver, frames, sink, error)) {
			std::cout << "FAILED " << name << " " << error << std::endl; code = 2; continue; }
		std::cout << "EFFECT " << name;
		for (int i = 1; i < frames; ++i) std::cout << " " << Digest(sink, i);
		std::cout << "\n# " << std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count() << " s" << std::endl;
	}
	return code;
}

// Child entry: the run-control parameter `workers` through the scene path -- a
// fire_simulation chunk's values, translated and completed by the fire schema
// exactly as a scene bake passes them to Configure -- and a run to its second
// frame (an accepted physics step past t=0).  Prints the predicted and configured
// cache keys and the digest of the published frames (a checkpoint would differ:
// it records the worker count, FireRunCheckpoint's workerCountHistory).  With
// workers "-" (left unset) only the keys are printed.
int SchemaWorkersChild(const char* workers, const char* backend)
{
	std::string error;
	if (!RegisterFireSolver(error)) return 1;
	const ParameterSchema& schema = FireParameterSchema();
	SchemaFieldValues chunk{{"tier", {"6"}}, {"frame_origin_s", {"0"}}, {"end_time_s", {"0.07"}}};
	if (std::strcmp(workers, "-") != 0) chunk["workers"] = {workers};
	if (std::strcmp(backend, "cpu") == 0) chunk["backend"] = {"cpu"};
	V translated, completed, effective;
	std::vector<std::string> sceneInputs;
	std::uint64_t frames = 0;
	if (!TranslateSchemaChunk(schema, chunk, translated, sceneInputs, error) ||
		!schema.completeParameters(translated, completed, error) ||
		!schema.predictEffectiveParameters(completed, nullptr, effective, frames, error)) {
		std::cout << "SCHEMA_REFUSED " << error << "\n"; return 2; }
	std::string predicted, key;
	if (!MakeCacheKey("fire.methane", schema.solverVersion, effective, {}, predicted, error)) return 2;
	std::vector<std::string> notes;
	auto solver = ConfiguredSolver(completed, key, error, &notes);
	if (!solver) { std::cout << "CONFIGURE_REFUSED " << error << "\n"; return 3; }
	for (const auto& note : notes) std::cout << "NOTE " << note << "\n";   // SolverDescription::notes
	std::cout << "PREDICTED " << predicted << "\nCONFIGURED " << key << "\n";
	if (std::strcmp(workers, "-") == 0) return 0;
	RecordingSink sink;
	if (!RunFrames(*solver, 2, sink, error) || sink.frames.size() != 2) { std::cout << "RUN_FAILED " << error << "\n"; return 4; }
	std::cout << "FRAMES " << RISECBOR64::SHA256Hex(sink.frames[0]) << RISECBOR64::SHA256Hex(sink.frames[1]) << "\n";
	return 0;
}

#if defined(RISE_ENABLE_OPENVDB)
// Child entry: the pre-existing capstone path for the same window.
int CapstoneChild(const char* directory)
{
	FireRun::FireCapstoneOptions o;
	o.resolutionTier = 6.0; o.frameCadenceS = 0.0625; o.outputDirectory = directory;
	o.windowS = 0.13; o.hasTemporalFrameOrigin = true; o.temporalFrameOriginS = 0.0625;
	o.sealPartialWindow = true;
	// The capstone command line's settings come from its environment (tools/FireRunConfigEnvironment.h).
	o.config = FireRunConfigFromEnvironment();
	return FireRun::RunProductionTemporalCapstone(o);
}
#endif

constexpr std::size_t budget = std::size_t(512) << 20;
fs::path self;
// Parameters every bake adds: the CPU backend where there is no Metal (JSON members).
std::string bakeBackend;

// Spawns this program with arguments; the child gets the parent's environment
// without any RISE_FIRE_* / RISE_R27* variable, plus `extra`; output to `log`.
TestSupport::ChildProcess Spawn(const std::vector<std::string>& args, const std::vector<std::string>& extra,
	const fs::path& log)
{
	return TestSupport::SpawnChild(self, args, {"RISE_FIRE_", "RISE_R27"}, extra, log);
}

int Run(const std::vector<std::string>& args, const std::vector<std::string>& extra, const fs::path& log)
{
	return TestSupport::WaitChild(Spawn(args, extra, log));
}

// ---------------------------------------------------------------- configuration

struct Configured { int code = -1; std::string key, effective, output; };

Configured Configure(const fs::path& root, const V::Members& parameters, const std::vector<std::string>& env = {})
{
	static int serial = 0;
	const auto file = root / ("parameters_" + std::to_string(serial) + ".cbor");
	const auto log = root / ("configure_" + std::to_string(serial++) + ".log");
	Bytes bytes;
	std::string error;
	RISECBOR64::Encode(V::MapValue(parameters), bytes, &error);
	WriteBytes(file, bytes);
	Configured c;
	c.code = Run({"--configure-child", file.string()}, env, log);
	c.output = ReadText(log);
	std::istringstream lines(c.output);
	std::string line;
	while (std::getline(lines, line)) {
		// The child's stdout is a text stream: on Windows its lines end in "\r\n".
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.rfind("KEY ", 0) == 0) c.key = line.substr(4);
		if (line.rfind("EFFECTIVE ", 0) == 0) c.effective = line.substr(10);
	}
	return c;
}

V::Members Window(V::Members extra = {})
{
	V::Members m{{"end_time_s", V::Float(0.13)}, {"frame_origin_s", V::Float(0.0625)}, {"tier", V::Unsigned(6)}};
	for (auto& e : extra) m.push_back(e);
	return m;
}

// The shared EOS tables' retention policy (FireEOSPrefixTableCache.h), with counted
// tables in place of 2.2 GB device buffers: keys of different fuels keep their own
// tables, the least recently used one goes first, both bounds hold, and an evicted
// table lives for as long as a run still holds it.
void EOSTableCachePolicy()
{
	using Table = std::shared_ptr<int>;
	using Key = std::pair<std::string, int>;   // the fuel's thermochemistry, the node count
	int builds = 0;
	auto acquire = [&](FireEOSPrefixTableCache<Key, Table>& cache, const Key& key, std::size_t bytes) {
		Table table;
		const bool ok = cache.Acquire(key, bytes, [&](Table& built) { built = std::make_shared<int>(++builds); return true; }, table);
		return ok ? table : Table();
	};
	const Key methane{"methane", 24}, propane{"propane", 24}, wood{"wood", 24}, methaneFast{"methane", 10};
	{
		FireEOSPrefixTableCache<Key, Table> cache(4, 200);   // two certified tables of 100 bytes, as in production
		const Table first = acquire(cache, methane, 100), second = acquire(cache, propane, 100);
		Check(first && second && *first == 1 && *second == 2 && acquire(cache, methane, 100) == first &&
			acquire(cache, propane, 100) == second && builds == 2 && cache.Entries() == 2,
			"two fuels keep separate EOS tables, each built once");
		Table held = acquire(cache, methane, 100);   // methane is now the most recent; propane goes next
		std::weak_ptr<int> evicted;
		{
			Table owner = second;   // a run in progress with propane's table
			evicted = owner;
			const Table third = acquire(cache, wood, 100);
			Check(third && *third == 3 && cache.Entries() == 2 && cache.Bytes() == 200 && acquire(cache, methane, 100) == held &&
				builds == 3, "a third certified fuel evicts the least recently used table, not the recent one");
			Check(owner && *owner == 2 && !evicted.expired(), "a run keeps the table evicted under it");
			const Table rebuilt = acquire(cache, propane, 100);
			Check(rebuilt && rebuilt != owner && *rebuilt == 4 && *owner == 2,
				"an evicted fuel's next run builds its own table and leaves the held one alone");
		}
	}
	{
		std::weak_ptr<int> released;
		FireEOSPrefixTableCache<Key, Table> cache(4, 200);
		released = acquire(cache, propane, 100);
		Check(!released.expired(), "the cache retains a table no run holds");
		acquire(cache, methane, 100);
		acquire(cache, wood, 100);
		Check(released.expired(), "an evicted table no run holds is released");
		acquire(cache, methaneFast, 1);
		Check(cache.Entries() == 2 && cache.Bytes() == 101, "the byte bound counts every table, whatever its mode");
		const Table large = acquire(cache, {"oversized", 24}, 500);
		Check(large && cache.Entries() == 1 && acquire(cache, {"oversized", 24}, 500) == large,
			"a table larger than the bound is still retained while it is the newest");
	}
	{
		FireEOSPrefixTableCache<Key, Table> cache(2, 1000);
		const Table a = acquire(cache, methane, 1), b = acquire(cache, propane, 1);
		Table untouched = a;
		Check(!cache.Acquire(wood, 1, [](Table&) { return false; }, untouched) && untouched == a && cache.Entries() == 2 &&
			acquire(cache, methane, 1) == a && acquire(cache, propane, 1) == b,
			"a failed build changes neither the cache nor the caller's table");
		acquire(cache, wood, 1);
		Check(cache.Entries() == 2 && acquire(cache, propane, 1) == b, "the entry bound evicts the oldest table");
	}
}

// Extended (about 15 minutes of GPU time): each result-affecting option changes what a
// run publishes, not only its cache key -- a consumer that stops reading its setting
// passes every key check.  Tier 4, against a run without the option, for as many frames
// as the option needs to act: the second frame (0.0625 s) shows the flow options, but
// combustion starts in the fourth and the soot is hot enough to radiate in the sixth.
void OptionEffects(const fs::path& root)
{
	struct Effect { const char* name; V::Members set; const char* against; int frames = 2; };
	const V::Members compact{{"compact_viscous_stencil", V::Bool(true)}}, fast{{"mode", V::String("fast")}},
		wood{{"fuel", V::String("wood")}};
	const std::vector<Effect> effects{
		{"base", {}, nullptr, 6}, {"base_repeat", {}, nullptr}, {"compact", compact, "base"},
		{"fast", fast, "base"}, {"fast_repeat", fast, nullptr}, {"wood", wood, "base"},
		{"source_step_cap_s", {{"source_step_cap_s", V::String("0.001")}}, "base"},
		{"floor_emissivity", {{"floor_emissivity", V::String("1")}}, "base"},
		{"inert_plume", {{"inert_plume", V::Bool(true)}}, "base"},
		{"inert_seed", {{"inert_plume", V::Bool(true)}, {"inert_seed", V::String("0.01")}}, "inert_plume"},
		{"advective_cfl", {{"advective_cfl", V::String("0.002")}}, "base"},   // the source step cap binds above this
		{"fds_mixing_time", {{"fds_mixing_time", V::Bool(true)}}, "base", 4},
		{"methane_soot_yield", {{"methane_soot_yield", V::String("0.3")}}, "base", 4},
		{"soot_radiative_fraction_cap", {{"soot_radiative_fraction_cap", V::String("0.01")}}, "base", 6},
		{"soot_sheet_oxidation", {{"methane_soot_yield", V::String("0.3")}, {"soot_sheet_oxidation", V::Bool(true)}}, "methane_soot_yield", 4},
		{"soot_self_absorption", {{"soot_self_absorption", V::Unsigned(1)}}, "base", 6},
		{"scalar_vreman_cv", {{"scalar_vreman_cv", V::String("0.1")}}, "base"},
		{"fct_alpha", {{"fct_alpha", V::String("0")}}, "base"},
		// Not "central": the step validation refuses that unlimited slope's first step in this case.
		{"scalar_slope", {{"scalar_slope", V::String("superbee")}}, "base"},
		{"wall_slope", {{"wall_slope", V::String("linear")}}, "base"},
		{"limited_momentum_carrier", {{"limited_momentum_carrier", V::Bool(true)}}, "base"},
		{"vreman_zone", {compact[0], {"vreman_zone", V::String("below:16:0.2857")}}, "compact"},
		{"near_wall_wale", {compact[0], {"near_wall_wale", V::Bool(true)}}, "compact"},
		{"hyper_vreman", {compact[0], {"hyper_vreman", V::String("0.5")}}, "compact"},
		{"fast_fixed_vcycles", {fast[0], {"fast_fixed_vcycles", V::Bool(true)}}, "fast"},
		{"soot_lsp_prefactor", {{"soot_lsp_prefactor", V::String("6.8")}}, "base", 6},
		{"soot_ltb_mixing_cap", {{"soot_ltb_mixing_cap", V::String("0")}}, "base", 5},
		{"soot_ltb_diameter_nm", {{"soot_ltb_diameter_nm", V::String("15")}}, "base", 4},
		{"condensable_yield", {wood[0], {"condensable_yield", V::String("0.015")}}, "wood"},
		{"enclosure_skirt_m", {{"enclosure_skirt_m", V::String("0.25")}}, "base"}};
	const auto start = std::chrono::steady_clock::now();
	const fs::path directory = root / "effects";
	fs::create_directories(directory);
	for (const auto& e : effects) {
		V::Members m{{"end_time_s", V::Float(0.4)}, {"frame_origin_s", V::Float(0.0)}, {"tier", V::Unsigned(4)}};
		for (const auto& s : e.set) m.push_back(s);
		Bytes bytes;
		std::string error;
		RISECBOR64::Encode(V::MapValue(m), bytes, &error);
		WriteBytes(directory / (std::string(e.name) + "." + std::to_string(e.frames) + ".cbor"), bytes);
	}
	const int code = Run({"--effects-child", directory.string()}, {}, root / "effects.log");
	std::map<std::string, std::vector<std::string>> frames;   // the digests of frames 1, 2, ...
	std::string failed;
	std::istringstream lines(ReadText(root / "effects.log"));
	for (std::string line; std::getline(lines, line);) {
		std::istringstream fields(line);
		std::string tag, name, digest;
		if (!(fields >> tag >> name)) continue;
		if (tag == "FAILED") failed += line + "\n";
		if (tag == "EFFECT") while (fields >> digest) frames[name].push_back(digest);
	}
	Check(code == 0 && frames.size() == effects.size(), "every option's run completes", "exit " + std::to_string(code) + "\n" + failed);
	// Whether two runs differ in a frame both published; false when either did not run.
	auto differs = [&](const std::string& a, const std::string& b) {
		const auto& x = frames[a];
		const auto& y = frames[b];
		const std::size_t n = std::min(x.size(), y.size());
		return n > 0 && !std::equal(x.begin(), x.begin()+static_cast<std::ptrdiff_t>(n), y.begin()); };
	for (const char* control : {"base", "fast"}) {
		const std::string repeat = std::string(control) + "_repeat";
		Check(!frames[control].empty() && !frames[repeat].empty() && !differs(control, repeat),
			std::string("the ") + control + " run repeats byte for byte");
	}
	// The default ignition pilot ends after one flow-through time (about 2.1 s), too late for
	// a run here; FireCaseTest checks that a longer pilot holds its setpoint past that.
	std::set<std::string> covered{"compact_viscous_stencil", "pilot_duration"};
	for (const auto& e : effects) {
		covered.insert(e.name);
		if (e.against) Check(differs(e.name, e.against), std::string("the published frames change with ") + e.name,
			frames[e.name].empty() ? "the run failed" : "same frames as " + std::string(e.against));
	}
	for (const auto& info : FireSolverOptionInfos())
		Check(covered.count(info.parameter) != 0, "the option-effect check covers " + info.parameter);
	std::cout << "option-effect checks: " << std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count() << " s\n";
}

// Extended, Metal only: three certified fuels at once need three 2.2 GB EOS tables and
// the cache keeps two, so tables are evicted while runs hold them.
void ThreeCertifiedFuels(const fs::path& root)
{
	const auto start = std::chrono::steady_clock::now();
	Bytes bytes;
	std::string error;
	RISECBOR64::Encode(V::MapValue({{"end_time_s", V::Float(0.13)}, {"frame_origin_s", V::Float(0.0)},
		{"tier", V::Unsigned(4)}}), bytes, &error);
	WriteBytes(root / "fuels.cbor", bytes);
	const int code = Run({"--three-fuels-child", (root / "fuels.cbor").string()}, {}, root / "fuels.log");
	Check(code == 0, "three certified fuels running concurrently, past the EOS table bound, publish the same frames as each alone",
		ReadText(root / "fuels.log"));
	std::cout << "three-fuel checks: " << std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count() << " s\n";
}

// A continuum_sources payload on the fire lattice (dims, dx): every cell carries `rates`
// (channel name -> value; the rest zero), packed as the declaration's channels.
bool EncodeUniformContinuumSources(const std::array<std::uint32_t,3>& dims, const std::array<double,16>& xform,
	const std::map<std::string, float>& rates, Bytes& bytes, std::string& error)
{
	GridFrame frame;
	for (const PortChannel& pc : Parcels::ContinuumSourcesPort(true).channels) {
		GridChannel ch;
		ch.name = pc.name; ch.units = pc.units; ch.components = 1u;
		ch.origin = {{0, 0, 0}}; ch.dimensions = dims; ch.indexToWorld = xform;
		const auto found = rates.find(pc.name);
		if (found != rates.end() && found->second != 0.0f) {
			std::uint32_t word = 0u;
			std::memcpy(&word, &found->second, sizeof word);
			for (std::uint32_t z = 0u; z < dims[2]; z += 8u)
				for (std::uint32_t y = 0u; y < dims[1]; y += 8u)
					for (std::uint32_t x = 0u; x < dims[0]; x += 8u) {
						GridBlock b;
						b.origin = {{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), static_cast<std::int32_t>(z)}};
						b.dimensions = {{std::min(8u, dims[0] - x), std::min(8u, dims[1] - y), std::min(8u, dims[2] - z)}};
						b.constant = true; b.active = {1u}; b.values = {word};
						ch.blocks.push_back(std::move(b));
					}
			std::sort(ch.blocks.begin(), ch.blocks.end(),
				[](const GridBlock& l, const GridBlock& r) { return l.origin < r.origin; });
		}
		frame.channels.push_back(std::move(ch));
	}
	return EncodeGrid(frame, SimulationGridCodecBudget(), bytes, error);
}

struct NullSink final : IFrameSink {
	bool Publish(std::int64_t, const std::string&, double, std::shared_ptr<const Bytes>, const Bytes&, std::string&) override
		{ return true; }
};

// Phase 3a (Lane E): a configured V2 fire in a staggered and in an implicit group, fed a
// condensing continuum_sources port (water withdrawn from dry air, with a drag momentum):
// the authority clips the withdrawal.  Staggered: the step succeeds, banks the clip in the
// carries CouplingCarry reports, and never vetoes (capabilities.couplingVeto false, as
// HasCouplingVeto).  Implicit: capabilities.couplingVeto is declared and the clip vetoes.
void V2CouplingPolicy()
{
	std::string error;
	Check(RegisterFireSolver(error), "fire solver registered", error);
	struct Outcome { bool ran = false, declared = false, veto = false, carried = false; ISimulationSolver::CouplingCarries carries; std::string error; };
	auto run = [&](const bool grouped, const bool implicit) {
		Outcome o;
		auto solver = CreateSolver("fire.methane", o.error);
		if (!solver) return o;
		ISimulationSolver::CouplingContext context;
		context.grouped = grouped; context.implicit = implicit;
		solver->SetCouplingContext(context);
		SolverDescription d;
		NoSceneInputs inputs;
		const V parameters = V::MapValue({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"tier", V::Unsigned(4)}, {"workers", V::Unsigned(4)}, {"frame_origin_s", V::Float(0.0)},
			{"end_time_s", V::Float(0.0625)}});
		if (!solver->Configure(parameters, inputs, d, o.error) || !solver->Start(o.error)) return o;
		o.declared = d.capabilities.couplingVeto;
		PortRelay relay;
		NullSink sink;
		AdvanceRequest request;
		request.mode = AdvanceRequest::Mode::MacroStep;
		request.macroEnd = 0.0;
		AdvanceResult result;
		if (!solver->Advance(request, sink, &relay, nullptr, result, o.error)) return o;
		// The fire lattice from its own medium_state offer.
		std::shared_ptr<const Bytes> medium;
		if (relay.Accept("medium_state", 0.0, medium, o.error) != PortStatus::Ready || !medium) {
			o.error = "no medium_state offer: " + o.error; return o; }
		GridFrame frame;
		if (!DecodeGrid(*medium, SimulationGridCodecBudget(), frame, o.error) || frame.channels.empty()) return o;
		Bytes sources;
		if (!EncodeUniformContinuumSources(frame.channels[0].dimensions, frame.channels[0].indexToWorld,
			{{"mass_rate_h2o", -2.0e-3f}, {"momentum_rate_x", 0.05f}}, sources, o.error)) return o;
		if (!relay.Offer("continuum_sources", 0.0, std::make_shared<const Bytes>(std::move(sources)), o.error)) return o;
		request.macroEnd = 0.0078125;
		if (!solver->Advance(request, sink, &relay, nullptr, result, o.error)) return o;
		o.ran = true;
		o.veto = solver->HasCouplingVeto();
		o.carried = solver->CouplingCarry(o.carries);
		return o;
	};
	const Outcome staggered = run(true, false), implicit = run(true, true);
	auto text = [](const Outcome& o) {
		std::ostringstream out;
		out << (o.ran ? "ran" : "failed: " + o.error) << ", declared " << o.declared << ", veto " << o.veto << ", carries "
			<< o.carried << " (mass " << o.carries.massKG << " kg, H " << o.carries.enthalpyJ << " J, p_x "
			<< o.carries.momentumKGMPerS[0] << " kg m/s)";
		return out.str();
	};
	std::cout << "V2 staggered: " << text(staggered) << "\nV2 implicit: " << text(implicit) << "\n";
	Check(staggered.ran && !staggered.declared && !staggered.veto && staggered.carried && staggered.carries.massKG < 0.0 &&
		std::isfinite(staggered.carries.momentumKGMPerS[0]),
		"a staggered V2 fire banks a clipped port withdrawal in CouplingCarry and never vetoes", text(staggered));
	Check(implicit.ran && implicit.declared && implicit.veto,
		"an implicit V2 fire declares the coupling veto and raises it on a clipped port withdrawal", text(implicit));
}

// A grid.v1 channel's largest binary32 value, its mean over the lattice and its background.
bool ChannelStats(const Bytes& frameBytes, const std::string& name, float& maximum, double& sum, float& background)
{
	GridFrame frame;
	std::string error;
	if (!DecodeGrid(frameBytes, SimulationGridCodecBudget(), frame, error)) return false;
	for (const auto& ch : frame.channels) {
		if (ch.name != name) continue;
		auto f32 = [](std::uint32_t bits) { float f; std::memcpy(&f, &bits, 4u); return f; };
		background = f32(ch.background[0]);
		maximum = background; sum = 0.0;
		std::uint64_t cells = 0u;
		for (const auto& block : ch.blocks) {
			const std::uint64_t blockCells = std::uint64_t(block.dimensions[0]) * block.dimensions[1] * block.dimensions[2];
			for (const std::uint32_t bits : block.values) {
				maximum = std::max(maximum, f32(bits));
				sum += static_cast<double>(f32(bits)) * (block.constant ? static_cast<double>(blockCells) : 1.0); }
			cells += blockCells;
		}
		const std::uint64_t all = std::uint64_t(ch.dimensions[0]) * ch.dimensions[1] * ch.dimensions[2];
		sum += static_cast<double>(background) * static_cast<double>(all > cells ? all - cells : 0u);
		if (all) sum /= static_cast<double>(all);   // the channel mean
		return true;
	}
	return false;
}

// Keeps every published payload by (index, output).
struct OutputSink final : IFrameSink {
	std::map<std::pair<std::int64_t, std::string>, Bytes> frames;
	bool Publish(std::int64_t index, const std::string& output, double, std::shared_ptr<const Bytes> payload, const Bytes&,
		std::string&) override
		{ frames[{index, output}] = payload ? *payload : Bytes(); return true; }
};

// Phase 3 through FireSolver.  (1) A V2 bed-only case (manifold v2, char_bed, no isothermal start,
// no inert plume: the bed replaces the burner): a wet bed at 373.15 K under a hot 500 K ambient
// boils (the bed loses water) and the temperature channel's background is the case ambient.
// (This configuration's bed ledgers are checked per substep by FireRunV2Test's BedOnlyAmbient.)
// (2) The ambient temperature makes a misting scene: a warm vapour source in cold humid air
// (ambient_temperature_k 270, ambient_rh 0.9) forms mist; in 300 K air at the same rh it does not.
void V2BedAndAmbient()
{
	std::string error;
	Check(RegisterFireSolver(error), "fire solver registered", error);
	struct Outcome { bool ran = false; float liquid = 0, temperatureBackground = 0; double bedWater0 = 0, bedWater1 = 0,
		meanLiquid = 0; float mediumTBackground = 0, mediumGBackground = 0, mediumW = 0, mediumK = 0, mediumMu = 0,
		mediumRho = 0;
		std::string error; };
	auto run = [&](V::Members m, const int frames, const bool bed) {
		Outcome o;
		m.emplace_back("manifold", V::String("v2")); m.emplace_back("backend", V::String("cpu"));
		m.emplace_back("tier", V::Unsigned(4)); m.emplace_back("workers", V::Unsigned(8));
		m.emplace_back("frame_origin_s", V::Float(0.0));
		m.emplace_back("end_time_s", V::Float(0.0625 * (frames - 1)));
		std::string key;
		std::vector<std::string> notes;
		auto solver = ConfiguredSolver(V::MapValue(m), key, o.error, &notes);
		OutputSink sink;
		if (!solver || !solver->Start(o.error)) return o;
		for (int frame = 0; frame < frames; ++frame) {
			AdvanceRequest request;
			AdvanceResult result;
			if (!solver->Advance(request, sink, nullptr, nullptr, result, o.error)) return o;
		}
		const std::int64_t last = frames - 1;
		float ignored = 0, bedMax = 0, bedBackground = 0;
		double ignoredSum = 0;
		o.ran = ChannelStats(sink.frames[{last, "volume"}], "steam", o.liquid, ignoredSum, ignored) &&
			ChannelStats(sink.frames[{last, "volume"}], "temperature", ignored, ignoredSum, o.temperatureBackground);
		if (bed) {
			o.ran = o.ran && ChannelStats(sink.frames[{0, "bed"}], "water_mass", bedMax, o.bedWater0, bedBackground) &&
				ChannelStats(sink.frames[{last, "bed"}], "water_mass", bedMax, o.bedWater1, bedBackground);
			bool noted = false;
			for (const auto& note : notes) noted = noted || note.find("char bed replaces the burner") != std::string::npos;
			if (!noted) { o.ran = false; o.error += " no bed-only note"; }
		}
		if (!o.ran && o.error.empty()) o.error = "frames missing (" + std::to_string(sink.frames.size()) + " payloads)";
		return o;
	};
	const Outcome bed = run({{"char_bed", V::Bool(true)}, {"char_bed_bed_only", V::Bool(true)},
		{"char_bed_temperature_k", V::String("373.15")},
		{"char_bed_water_kg_m2", V::String("0.5")}, {"ambient_temperature_k", V::Float(500.0)}}, 2, true);
	std::cout << "V2 bed-only via FireSolver (500 K): " << (bed.ran ? "ran" : "failed: " + bed.error) << ", T background "
		<< bed.temperatureBackground << ", bed water mean " << bed.bedWater0 << " -> " << bed.bedWater1 << "\n";
	Check(bed.ran && bed.bedWater1 < bed.bedWater0 && bed.temperatureBackground == 500.0f,
		"a V2 wet bed configured through FireSolver (bed-only, no inert plume) boils under a 500 K ambient, and the "
		"temperature channel's background is the case ambient", bed.error);
	// (2) Mist: a warm moist source (water vapour at the 300 K enthalpy reference, offered on the
	// continuum_sources port at 0.024 kg/(m3 s) for one frame, 1.5 g/m3 in all) in the cold humid
	// ambient: 270 K at rh 0.9 holds about 0.39 g/m3 less than saturation, so the added vapour
	// condenses; 300 K at rh 0.9 has 2.6 g/m3 of room, so it does not (one tenth of the rate makes
	// no mist at 270 K either: measured).
	auto mist = [&](const bool cold) {
		const float rate = 0.024f;
		Outcome o;
		auto solver = CreateSolver("fire.methane", o.error);
		if (!solver) return o;
		ISimulationSolver::CouplingContext context;
		context.grouped = true;
		solver->SetCouplingContext(context);
		V::Members m = {{"manifold", V::String("v2")}, {"backend", V::String("cpu")}, {"tier", V::Unsigned(4)},
			{"workers", V::Unsigned(8)}, {"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)},
			{"ambient_rh", V::Float(0.9)}};
		if (cold) m.emplace_back("ambient_temperature_k", V::Float(270.0));
		SolverDescription d;
		NoSceneInputs inputs;
		if (!solver->Configure(V::MapValue(m), inputs, d, o.error) || !solver->Start(o.error)) return o;
		PortRelay relay;
		OutputSink sink;
		AdvanceRequest request;
		request.mode = AdvanceRequest::Mode::MacroStep;
		request.macroEnd = 0.0;
		AdvanceResult result;
		if (!solver->Advance(request, sink, &relay, nullptr, result, o.error)) return o;
		std::shared_ptr<const Bytes> medium;
		GridFrame frame;
		if (relay.Accept("medium_state", 0.0, medium, o.error) != PortStatus::Ready || !medium ||
			!DecodeGrid(*medium, SimulationGridCodecBudget(), frame, o.error) || frame.channels.empty()) {
			o.error = "no medium_state offer: " + o.error; return o; }
		for (const auto& ch : frame.channels) {
			float bg = 0; std::memcpy(&bg, &ch.background[0], 4u);
			if (ch.name == "T") o.mediumTBackground = bg;
			else if (ch.name == "radiation_G") o.mediumGBackground = bg;
			else if (ch.name == "W_g") o.mediumW = bg;
			else if (ch.name == "k_g") o.mediumK = bg;
			else if (ch.name == "mu_g") o.mediumMu = bg;
			else if (ch.name == "rho_g") o.mediumRho = bg;
		}
		for (int step = 0; step < 8; ++step) {
			Bytes sources;
			if (!EncodeUniformContinuumSources(frame.channels[0].dimensions, frame.channels[0].indexToWorld,
				{{"mass_rate_h2o", rate}}, sources, o.error)) return o;
			if (!relay.Offer("continuum_sources", 0.0078125 * step, std::make_shared<const Bytes>(std::move(sources)), o.error))
				return o;
			request.macroEnd = 0.0078125 * (step + 1);
			if (!solver->Advance(request, sink, &relay, nullptr, result, o.error)) return o;
		}
		float ignored = 0;
		double sum = 0;
		o.ran = ChannelStats(sink.frames[{1, "volume"}], "steam", o.liquid, o.meanLiquid, ignored) &&
			ChannelStats(sink.frames[{1, "volume"}], "temperature", ignored, sum, o.temperatureBackground);
		if (!o.ran && o.error.empty()) o.error = "frame 1 missing (" + std::to_string(sink.frames.size()) + " payloads)";
		return o;
	};
	const Outcome cold = mist(true), warm = mist(false);
	// S1: the medium_state port's out-of-domain backgrounds are the case ambient and its 4 sigma T^4.
	Check(cold.mediumTBackground == 270.0f &&
		cold.mediumGBackground == static_cast<float>(4.0*5.670374419e-8*270.0*270.0*270.0*270.0) &&
		warm.mediumTBackground == 300.0f &&
		warm.mediumGBackground == static_cast<float>(4.0*5.670374419e-8*300.0*300.0*300.0*300.0),
		"the medium_state T and radiation_G backgrounds are the case ambient (270 K) and its blackbody G");
	// The other backgrounds describe the same ambient gas.  Independent hand computation at 270 K,
	// rh 0.9: x_w = rh p_sat,l(T)/p0 on the record curve, W = x_w W_H2O + (1 - x_w) W_air (W_air from
	// the record's dry-air mass fractions and species weights), rho = p0 W / (R T); mu and k from the
	// transport record at 270 K for the hand-computed mass fractions.
	{
		const FireSimulationMethaneRecord& fuel = *FireSimulationMethaneRecord::FindPhysicalFuelV2ById("methane");
		const std::vector<std::string>& order = fuel.SpeciesOrder();
		const std::vector<double>& air = fuel.AmbientMassFractions();
		auto weight = [&](const std::size_t s) { return fuel.FindSpecies(order[s].c_str())->molecularWeightKGPerKMol; };
		std::size_t h2o = 0; for (std::size_t s = 0; s < 6; ++s) if (order[s] == "H2O") h2o = s;
		double airMoles = 0.0; for (std::size_t s = 0; s < 6; ++s) airMoles += air[s]/weight(s);
		const double wAir = 1.0/airMoles, t = 270.0, p0 = fuel.ThermodynamicPressurePa();
		double psat = 0.0; std::string e;
		FireSim::LiquidWaterSaturationPressurePaV2(fuel,t,psat,&e);
		const double x = 0.9*psat/p0, w = x*weight(h2o)+(1.0-x)*wAir;
		const double rho = p0*w/(8314.46261815324*t);
		std::array<double,8> y{};
		for (std::size_t s = 0; s < 6; ++s) y[s] = (1.0-x)*wAir/w*air[s];
		y[h2o] += x*weight(h2o)/w;
		double mu = 0.0, k = 0.0;
		FireRun::FireMediumStateTransportProperties(FireSimulationTransportRecord::ForFuel(fuel),fuel,y.data(),6,t,mu,k,e);
		FireMediumStateBackground b, defaults, v1;
		const bool built = FireSolverMediumStateBackground(true,"methane",270.0,0.9,b,e);
		const bool defaultBuilt = FireSolverMediumStateBackground(true,"methane",300.0,0.0,defaults,e) &&
			FireSolverMediumStateBackground(false,"methane",300.0,0.0,v1,e);
		auto rel = [](const double a, const double b) { return std::fabs(a-b)/std::fabs(b); };
		std::cout << "medium_state 270 K rh 0.9 background: rho " << b.densityKGPerM3 << " (hand " << rho << "), W "
			<< b.molarMassKGPerKMol << " (" << w << "), mu " << b.viscosityPaS << " (" << mu << "), k "
			<< b.conductivityWPerMK << " (" << k << ")\n";
		Check(built && rel(b.densityKGPerM3,rho) < 2.0e-6 && rel(b.molarMassKGPerKMol,w) < 2.0e-6 &&
			rel(b.viscosityPaS,mu) < 1.0e-5 && rel(b.conductivityWPerMK,k) < 1.0e-5 &&
			cold.mediumRho == b.densityKGPerM3 && cold.mediumW == b.molarMassKGPerKMol &&
			cold.mediumMu == b.viscosityPaS && cold.mediumK == b.conductivityWPerMK,
			"the 270 K rh 0.9 medium_state rho_g, W_g, mu_g and k_g backgrounds are the ambient gas (hand computation, "
			"and the port carries them)", e);
		Check(defaultBuilt && defaults.densityKGPerM3 == 1.176f && defaults.molarMassKGPerKMol == 28.97f &&
			defaults.conductivityWPerMK == 0.02624f && defaults.viscosityPaS == 1.846e-5f &&
			defaults.temperatureK == 300.0f && v1.densityKGPerM3 == 1.176f && v1.viscosityPaS == 1.846e-5f,
			"V1 and the V2 300 K dry default keep the historical medium_state backgrounds bit for bit");
	}
	for (const Outcome* o : {&cold, &warm})
		std::cout << "V2 warm vapour source via FireSolver " << (o == &cold ? "270 K" : "300 K") << " rh 0.9: "
			<< (o->ran ? "ran" : "failed: " + o->error) << ", max liquid " << o->liquid << " g/m3, mean "
			<< o->meanLiquid << " g/m3, T background "
			<< o->temperatureBackground << "\n";
	// The steam channel is in g/m3.  Cold: a mean of order the injected excess over saturation
	// (1.5 - 0.39 g/m3, less what the latent heat re-evaporates; measured 0.68).  Warm: traces only
	// (the 300 K run's largest is 3e-7 g/m3, saturation-adjustment round-off).
	Check(cold.ran && warm.ran && cold.meanLiquid > 0.1 && cold.meanLiquid < 1.11 && warm.liquid < 1.0e-3f &&
		warm.meanLiquid < 1.0e-3 * cold.meanLiquid && cold.temperatureBackground == 270.0f &&
		warm.temperatureBackground == 300.0f,
		"a warm vapour source in 270 K humid air (ambient_temperature_k) forms mist through FireSolver, and none in "
		"300 K air at the same rh", cold.error + warm.error);
}

void Configuration(const fs::path& root, bool metal)
{
	EOSTableCachePolicy();
	const auto start = std::chrono::steady_clock::now();
	const auto base = Configure(root, Window());
	Check(base.code == 0 && base.key.size() == 64 && base.output.find("FRAMES 2") != std::string::npos &&
		base.output.find("DETERMINISTIC 1") != std::string::npos &&
		base.output.find("BACKEND cpu experimental 1") != std::string::npos &&   // M8b: was unsupported
		base.output.find(std::string("BACKEND metal supported ") + (metal ? "1" : "0")) != std::string::npos,
		"configure: tier-6 window declares two frames, certified mode deterministic, metal supported, cpu experimental",
		base.output);

	// Every result-affecting option changes the key (options that need
	// another one are compared against a base that has it).
	const auto compact = Configure(root, Window({{"compact_viscous_stencil", V::Bool(true)}}));
	const auto fast = Configure(root, Window({{"mode", V::String("fast")}}));
	Check(fast.output.find("DETERMINISTIC 0") != std::string::npos, "fast mode is declared nondeterministic", fast.output);
	struct Change { const char* name; V value; const Configured* against; };
	const auto woodBase = Configure(root, Window({{"fuel", V::String("wood")}}));
	const std::vector<Change> changes{
		{"source_step_cap_s", V::String("0.001"), &base}, {"floor_emissivity", V::String("1"), &base},
		{"inert_plume", V::Bool(true), &base}, {"inert_seed", V::String("0.01"), &base},
		{"advective_cfl", V::String("0.4"), &base}, {"fds_mixing_time", V::Bool(true), &base},
		{"methane_soot_yield", V::String("0.3"), &base}, {"soot_radiative_fraction_cap", V::String("0.35"), &base},
		{"soot_sheet_oxidation", V::Bool(true), &base}, {"soot_self_absorption", V::Unsigned(1), &base},
		{"scalar_vreman_cv", V::String("0.1"), &base}, {"fct_alpha", V::String("1"), &base},
		{"scalar_slope", V::String("central"), &base}, {"wall_slope", V::String("linear"), &base},
		{"limited_momentum_carrier", V::Bool(true), &base}, {"compact_viscous_stencil", V::Bool(true), &base},
		{"mode", V::String("fast"), &base},
		{"vreman_zone", V::String("below:16:0.2857"), &compact}, {"near_wall_wale", V::Bool(true), &compact},
		{"hyper_vreman", V::String("0.5"), &compact}, {"fast_fixed_vcycles", V::Bool(true), &fast},
		{"pilot_duration", V::String("3"), &base},
		{"soot_lsp_prefactor", V::String("6.8"), &base},
		{"soot_ltb_mixing_cap", V::String("0"), &base},
		{"soot_ltb_diameter_nm", V::String("15"), &base},
		{"condensable_yield", V::String("0.015"), &woodBase},
		{"enclosure_skirt_m", V::String("0.25"), &base}};
	const auto infos = FireSolverOptionInfos();
	std::set<std::string> covered;
	for (const auto& c : changes) {
		V::Members m = Window({{c.name, c.value}});
		if (c.against == &compact && std::string(c.name) != "compact_viscous_stencil") m.emplace_back("compact_viscous_stencil", V::Bool(true));
		if (c.against == &fast && std::string(c.name) != "mode") m.emplace_back("mode", V::String("fast"));
		if (c.against == &woodBase) m.emplace_back("fuel", V::String("wood"));
		const auto changed = Configure(root, m);
		Check(changed.code == 0 && changed.key.size() == 64 && changed.key != c.against->key &&
			changed.key != base.key, std::string("cache key changes with ") + c.name,
			"code " + std::to_string(changed.code) + " key '" + changed.key + "' against '" + c.against->key +
			"' base '" + base.key + "'\n" + changed.output);
		covered.insert(c.name);
	}
	bool all = covered.count("mode") == 1;
	for (const auto& info : infos) all = all && covered.count(info.parameter);
	Check(all && infos.size() + 1 == changes.size(), "every result-affecting option is covered");

	// The sustained pilot is keyed only when set (every existing configuration keeps its
	// effective parameters), is not a legacy default, and says what it is.
	std::string pilotName;   // the parameter name as EFFECTIVE prints it (hex)
	for (unsigned char c : std::string("pilot_duration")) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", c); pilotName += hex; }
	const auto pilot = Configure(root, Window({{"pilot_duration", V::Float(3.0)}}));
	const auto pilotEnv = Configure(root, Window(), {"RISE_FIRE_PILOT_DURATION=3"});
	Check(base.effective.find(pilotName) == std::string::npos && pilot.code == 0 &&
		pilot.effective.find(pilotName) != std::string::npos &&
		pilot.output.find("NOTE SYNTHETIC_NON_PREDICTIVE: pilot_duration 3") != std::string::npos &&
		base.output.find("SYNTHETIC_NON_PREDICTIVE") == std::string::npos,
		"pilot_duration enters the effective parameters only when set, with a SYNTHETIC_NON_PREDICTIVE note",
		base.output + pilot.output);
	Check(pilotEnv.code == 0 && pilotEnv.key == base.key && pilotEnv.effective == base.effective,
		"RISE_FIRE_PILOT_DURATION is not a legacy default (the parameter alone sets the pilot)", pilotEnv.output);
	const auto pilotOne = Configure(root, Window({{"pilot_duration", V::String("1")}}));
	const auto pilotInert = Configure(root, Window({{"pilot_duration", V::String("3")}, {"inert_plume", V::Bool(true)}}));
	Check(pilotOne.code != 0 && pilotInert.code != 0,
		"pilot_duration 1 (the default is stated by leaving it out) and a pilot on the inert plume are refused",
		pilotOne.output + pilotInert.output);

	// Phase 3 parameters: manifold (v1 default) and ambient_rh (0 default) enter the key only
	// when non-default, so stating the defaults keeps the V1 key and effective parameters.
	// Phase 3a/3b admit manifold v2 on both Metal and CPU (keyed; ambient_rh keyed when > 0)
	// and refuse a humid ambient on the V1 manifold.
	const auto manifoldDefaults = Configure(root, Window({{"manifold", V::String("v1")}, {"ambient_rh", V::Float(0.0)}}));
	const auto manifoldV2Cpu = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")}}));
	const auto manifoldV2Metal = Configure(root, Window({{"manifold", V::String("v2")}}));
	const auto humidV1 = Configure(root, Window({{"ambient_rh", V::Float(0.5)}}));
	const auto badManifold = Configure(root, Window({{"manifold", V::String("v3")}}));
	const auto badHumidity = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
		{"ambient_rh", V::Float(1.5)}}));
	const auto humidV2 = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
		{"ambient_rh", V::Float(0.5)}}));
	const auto humidV2Metal = Configure(root, Window({{"manifold", V::String("v2")},
		{"ambient_rh", V::Float(0.5)}}));
	const auto cpuV1 = Configure(root, Window({{"backend", V::String("cpu")}}));
	Check(manifoldDefaults.code == 0 && manifoldDefaults.key == base.key && manifoldDefaults.effective == base.effective,
		"manifold v1 and ambient_rh 0 (the defaults) key like leaving them out", manifoldDefaults.output);
	Check(manifoldV2Cpu.code == 0 && manifoldV2Metal.code == 0 && humidV2.code == 0 && humidV2Metal.code == 0 &&
		cpuV1.code == 0 && manifoldV2Cpu.key.size() == 64u && manifoldV2Metal.key.size() == 64u &&
		manifoldV2Cpu.key != cpuV1.key && manifoldV2Metal.key != base.key && manifoldV2Metal.key != manifoldV2Cpu.key &&
		humidV2.key != manifoldV2Cpu.key && humidV2Metal.key != manifoldV2Metal.key &&
		// effective is the CBOR effective parameters in hex: "manifold" and "ambient_rh" keys.
		manifoldV2Cpu.effective.find("6d616e69666f6c64") != std::string::npos &&
		manifoldV2Metal.effective.find("6d616e69666f6c64") != std::string::npos &&
		humidV2.effective.find("616d6269656e745f7268") != std::string::npos &&
		humidV2Metal.effective.find("616d6269656e745f7268") != std::string::npos &&
		humidV1.code != 0 && humidV1.output.find("ambient_rh > 0 requires manifold v2") != std::string::npos &&
		badManifold.code != 0 && badHumidity.code != 0,
		"manifold v2 configures on both Metal and CPU under distinct keys (ambient_rh keyed too); a humid "
		"V1 ambient is refused",
		manifoldV2Cpu.output + humidV2.output + manifoldV2Metal.output + humidV2Metal.output + humidV1.output + badManifold.output + badHumidity.output);
	// Lane E: the V1-only Phase 2 wet companion is refused beside manifold v2 (which carries its
	// water in the state), before the availability refusal, so the reason is the conflict.
	const auto manifoldV2Wet = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
		{"wet_companion", V::Bool(true)}}));
	Check(manifoldV2Wet.code != 0 && manifoldV2Wet.output.find("cannot be combined with wet_companion") != std::string::npos,
		"manifold v2 with the V1 wet companion is refused as a conflict", manifoldV2Wet.output);
	// Phase 3 ambient_temperature_k: 300 (the default) keys like leaving it out, for V1 and V2;
	// another value is keyed with manifold v2 and refused with v1 or outside [250, 500] K.  With
	// v2 the char bed replaces the burner (no inert plume needed), so the V1 isothermal start is
	// refused there with its reason.
	{
		std::string ambientName;
		for (unsigned char c : std::string("ambient_temperature_k")) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", c); ambientName += hex; }
		const auto v2Default = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"ambient_temperature_k", V::Float(300.0)}}));
		const auto v1Default = Configure(root, Window({{"ambient_temperature_k", V::String("300")}}));
		const auto v2Cold = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"ambient_temperature_k", V::Float(270.0)}}));
		const auto v1Cold = Configure(root, Window({{"ambient_temperature_k", V::Float(270.0)}}));
		const auto v2Hot = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"ambient_temperature_k", V::Float(600.0)}}));
		const auto v2Isothermal = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"char_bed", V::Bool(true)}, {"char_bed_isothermal_init", V::Bool(true)}}));
		const auto v2Bed = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"char_bed", V::Bool(true)}, {"char_bed_bed_only", V::Bool(true)},
			{"char_bed_water_kg_m2", V::String("1")}, {"ambient_temperature_k", V::Float(270.0)},
			{"ambient_rh", V::Float(0.9)}}));
		const auto v2BedBurner = Configure(root, Window({{"manifold", V::String("v2")},
			{"char_bed", V::Bool(true)}, {"char_bed_water_kg_m2", V::String("1")},
			{"pilot_duration", V::String("3")}}));
		const auto v1BedOnly = Configure(root, Window({{"char_bed", V::Bool(true)}, {"char_bed_bed_only", V::Bool(true)}}));
		const auto v2BedOnlyNoBed = Configure(root, Window({{"manifold", V::String("v2")}, {"char_bed_bed_only", V::Bool(true)}}));
		Check(v2Default.code == 0 && v2Default.key == manifoldV2Cpu.key && v2Default.effective == manifoldV2Cpu.effective &&
			v1Default.code == 0 && v1Default.key == base.key && v1Default.effective == base.effective &&
			base.effective.find(ambientName) == std::string::npos,
			"ambient_temperature_k 300 keys like leaving it out (V1 and V2 keys unchanged)",
			v2Default.output + v1Default.output);
		Check(v2Cold.code == 0 && v2Cold.key != manifoldV2Cpu.key && v2Cold.effective.find(ambientName) != std::string::npos &&
			v1Cold.code != 0 && v1Cold.output.find("requires manifold v2") != std::string::npos &&
			v2Hot.code != 0 && v2Hot.output.find("[250, 500] K") != std::string::npos,
			"ambient_temperature_k 270 is keyed with manifold v2; v1 and 600 K are refused",
			v2Cold.output + v1Cold.output + v2Hot.output);
		// S4: the bed-only V2 case (char_bed_bed_only TRUE) has no pilot, so pilot_duration is
		// refused, while char_bed beside an active V2 burner admits pilot_duration.
		const auto v2BedPilot = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"char_bed", V::Bool(true)}, {"char_bed_bed_only", V::Bool(true)}, {"pilot_duration", V::String("3")}}));
		const auto v2Pilot = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"pilot_duration", V::String("3")}}));
		{
			const ParameterSchema& pilotSchema = FireParameterSchema();
			V pilotCompleted; std::string pilotError;
			const bool completionRefuses = !pilotSchema.completeParameters(V::MapValue(Window({{"manifold", V::String("v2")},
				{"backend", V::String("cpu")}, {"char_bed", V::Bool(true)}, {"char_bed_bed_only", V::Bool(true)},
				{"pilot_duration", V::String("3")}})),
				pilotCompleted, pilotError) && pilotError.find("bed-only V2 case") != std::string::npos;
			Check(v2BedPilot.code != 0 && v2BedPilot.output.find("pilot_duration has no effect on the bed-only V2 case") !=
				std::string::npos && v2BedPilot.output.find("900 K") == std::string::npos && v2Pilot.code == 0 &&
				v2BedBurner.code == 0 && v2BedBurner.output.find("2D char bed beside active burner") != std::string::npos &&
				v1BedOnly.code != 0 && v2BedOnlyNoBed.code != 0 &&
				completionRefuses,
				"pilot_duration is refused on bed-only V2, admitted with V2 char_bed beside active burner; char_bed_bed_only requires v2 + char_bed",
				v2BedPilot.output + v2Pilot.output + v2BedBurner.output + v1BedOnly.output + v2BedOnlyNoBed.output + pilotError);
		}
		Check(v2Isothermal.code != 0 && v2Isothermal.output.find("char_bed_isothermal_init is V1 only") != std::string::npos &&
			v2Bed.code == 0 && v2Bed.output.find("char bed replaces the burner") != std::string::npos,
			"with manifold v2 char_bed_bed_only configures as a bed-only case and the isothermal start is refused",
			v2Isothermal.output + v2Bed.output);
		// A (temperature, rh) pair the run's humid ambient would refuse (x_H2O = rh p_sat / p0 >= 1:
		// 400 K at rh 0.5 is x = 1.2 on the record curve) is refused at admission; 400 K at rh 0.1
		// (x = 0.24) configures.
		const auto v2Steam = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"ambient_temperature_k", V::Float(400.0)}, {"ambient_rh", V::Float(0.5)}}));
		const auto v2Dry400 = Configure(root, Window({{"manifold", V::String("v2")}, {"backend", V::String("cpu")},
			{"ambient_temperature_k", V::Float(400.0)}, {"ambient_rh", V::Float(0.1)}}));
		Check(v2Steam.code != 0 && v2Steam.output.find("do not make an admissible humid ambient") != std::string::npos &&
			v2Dry400.code == 0, "ambient_temperature_k 400 with ambient_rh 0.5 (supersaturated) is refused at Configure; "
			"rh 0.1 configures", v2Steam.output + v2Dry400.output);
		const ParameterSchema& schema = FireParameterSchema();
		V completed;
		std::string completeError, refusedError, isoError, steamError;
		const bool refusedSteam = !schema.completeParameters(V::MapValue(Window({{"manifold", V::String("v2")},
			{"backend", V::String("cpu")}, {"ambient_temperature_k", V::Float(400.0)}, {"ambient_rh", V::Float(0.5)}})),
			completed, steamError) && steamError.find("do not make an admissible humid ambient") != std::string::npos;
		Check(refusedSteam, "the schema completion refuses the supersaturated ambient pair like Configure", steamError);
		const bool completedDefault = schema.completeParameters(V::MapValue(Window({{"manifold", V::String("v2")},
			{"backend", V::String("cpu")}, {"ambient_temperature_k", V::Float(300.0)}})), completed, completeError) &&
			!completed.Find("ambient_temperature_k");
		const bool completedCold = schema.completeParameters(V::MapValue(Window({{"manifold", V::String("v2")},
			{"backend", V::String("cpu")}, {"ambient_temperature_k", V::String("270")}})), completed, completeError) &&
			completed.Find("ambient_temperature_k") && completed.Find("ambient_temperature_k")->GetType() == V::Float64 &&
			completed.Find("ambient_temperature_k")->GetFloat() == 270.0;
		const bool refusedV1 = !schema.completeParameters(V::MapValue(Window({{"ambient_temperature_k", V::Float(270.0)}})),
			completed, refusedError) && refusedError.find("requires manifold v2") != std::string::npos;
		const bool refusedIso = !schema.completeParameters(V::MapValue(Window({{"manifold", V::String("v2")},
			{"backend", V::String("cpu")}, {"char_bed", V::Bool(true)}, {"char_bed_isothermal_init", V::Bool(true)}})),
			completed, isoError) && isoError.find("V1 only") != std::string::npos;
		Check(completedDefault && completedCold && refusedV1 && refusedIso,
			"the schema completion keys and refuses ambient_temperature_k (and the V2 isothermal start) like Configure",
			completeError + refusedError + isoError);
	}
	{
		const ParameterSchema& schema = FireParameterSchema();
		V completedDefaults, completedBase;
		std::string completeError, refusedError;
		const bool completes = schema.completeParameters(V::MapValue(Window({{"manifold", V::String("v1")},
			{"ambient_rh", V::Float(0.0)}})), completedDefaults, completeError) &&
			schema.completeParameters(V::MapValue(Window()), completedBase, completeError);
		Bytes defaultsBytes, baseBytes;
		Check(completes && RISECBOR64::Encode(completedDefaults, defaultsBytes, &completeError) &&
			RISECBOR64::Encode(completedBase, baseBytes, &completeError) && defaultsBytes == baseBytes &&
			!completedDefaults.Find("manifold") && !completedDefaults.Find("ambient_rh") &&
			schema.completeParameters(V::MapValue(Window({{"manifold", V::String("v2")},
				{"backend", V::String("cpu")}})), completedDefaults, completeError) &&
			completedDefaults.Find("manifold") &&
			!schema.completeParameters(V::MapValue(Window({{"manifold", V::String("v2")},
				{"wet_companion", V::Bool(true)}, {"backend", V::String("cpu")}})), completedBase, refusedError) &&
			refusedError.find("wet_companion") != std::string::npos,
			"the schema completion keys the manifold defaults like Configure, keys manifold v2, and refuses v2 with "
			"the wet companion the same way",
			completeError + refusedError);
	}

	// v5 default soot closure: LSP prefactor 0.68, LTB mixing cap 1, d_p 20 nm, radiative cap 0.45,
	// self-absorption 2. Explicit defaults normalize identically to omitted defaults; stray LSP/LTB
	// env vars are never legacy defaults; active LSP requires radiative coupling and refuses conflicts.
	std::string lspName;
	for (unsigned char c : std::string("soot_lsp_prefactor")) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", c); lspName += hex; }
	const auto explicitV5 = Configure(root, Window({
		{"soot_lsp_prefactor", V::Float(0.68)}, {"soot_ltb_mixing_cap", V::String("1")},
		{"soot_ltb_diameter_nm", V::Unsigned(20)}, {"soot_radiative_fraction_cap", V::Float(0.45)},
		{"soot_self_absorption", V::Unsigned(2)}}));
	const auto lspEnv = Configure(root, Window(), {
		"RISE_FIRE_SOOT_LSP_PREFACTOR=6.8", "RISE_FIRE_SOOT_LTB_MIXING_CAP=0", "RISE_FIRE_SOOT_LTB_DIAMETER_NM=15"});
	const auto lspOff = Configure(root, Window({{"soot_lsp_prefactor", V::String("off")}}));
	const auto lspOffRadOff = Configure(root, Window({
		{"soot_lsp_prefactor", V::String("off")}, {"soot_radiative_fraction_cap", V::String("off")}}));
	Check(base.effective.find(lspName) != std::string::npos &&
		explicitV5.code == 0 && explicitV5.key == base.key && explicitV5.effective == base.effective &&
		lspEnv.code == 0 && lspEnv.key == base.key && lspEnv.effective == base.effective &&
		lspOff.code == 0 && lspOff.key != base.key &&
		lspOffRadOff.code == 0 && lspOffRadOff.key != lspOff.key && lspOffRadOff.key != base.key,
		"v5 soot closure defaults normalize identically to explicit values, ignore stray LSP/LTB env vars, and support \"off\" opt-out",
		explicitV5.output + lspEnv.output + lspOff.output + lspOffRadOff.output);
	const auto lspZero = Configure(root, Window({{"soot_lsp_prefactor", V::String("0")}}));
	const auto lspHuge = Configure(root, Window({{"soot_lsp_prefactor", V::String("1001")}}));
	const auto lspYield = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}, {"methane_soot_yield", V::String("0.03")}}));
	const auto lspSheet = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}, {"soot_sheet_oxidation", V::Bool(true)}}));
	const auto lspInert = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}, {"inert_plume", V::Bool(true)}}));
	const auto lspUncoupled = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}, {"soot_radiative_fraction_cap", V::String("off")}}));
	const auto saUncoupled = Configure(root, Window({{"soot_radiative_fraction_cap", V::String("off")}, {"soot_self_absorption", V::Unsigned(1)}}));
	Check(lspZero.code != 0 && lspHuge.code != 0 && lspYield.code != 0 && lspSheet.code != 0 &&
		lspInert.code != 0 && lspUncoupled.code != 0 && saUncoupled.code != 0,
		"soot_lsp_prefactor outside (0, 1000] or combined with conflicts or radiative opt-out is refused fail-closed",
		lspZero.output + lspHuge.output + lspYield.output + lspSheet.output + lspInert.output + lspUncoupled.output + saUncoupled.output);
	// The process environment supplies no soot defaults (a stray yield or sheet-oxidation
	// variable changes nothing); an explicit zero yield is not a conflict.
	const auto lspEnvYield = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}}), {"RISE_FIRE_METHANE_SOOT_YIELD=0.03"});
	const auto lspEnvSheet = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}}), {"RISE_FIRE_SOOT_SHEET_OXIDATION=1"});
	const auto lspZeroYield = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}, {"methane_soot_yield", V::String("0")}}));
	const auto lspText = Configure(root, Window({{"soot_lsp_prefactor", V::String("0.68")}}));
	Check(lspEnvYield.code == 0 && lspEnvYield.key == base.key && lspEnvSheet.code == 0 && lspEnvSheet.key == base.key &&
		lspZeroYield.code == 0 && lspText.code == 0 && lspText.key == base.key,
		"soot_lsp_prefactor ignores a soot yield or sheet oxidation in the process environment, accepts an explicit zero "
		"yield, and keys the text \"0.68\" identically to the v5 default",
		lspEnvYield.output + lspEnvSheet.output + lspZeroYield.output + lspText.output);
	// LTB overrides: require active soot_lsp_prefactor, validate range, normalize numeric and text equally.
	const auto ltbOffCap = Configure(root, Window({{"soot_lsp_prefactor", V::String("off")}, {"soot_ltb_mixing_cap", V::String("0")}}));
	const auto ltbOffDp = Configure(root, Window({{"soot_lsp_prefactor", V::String("off")}, {"soot_ltb_diameter_nm", V::String("15")}}));
	const auto ltbBadCap = Configure(root, Window({{"soot_ltb_mixing_cap", V::String("2")}}));
	const auto ltbBadDp = Configure(root, Window({{"soot_ltb_diameter_nm", V::String("2")}}));
	const auto ltbDpNum = Configure(root, Window({{"soot_ltb_diameter_nm", V::Unsigned(15)}}));
	const auto ltbDpText = Configure(root, Window({{"soot_ltb_diameter_nm", V::String("15")}}));
	Check(ltbOffCap.code != 0 && ltbOffDp.code != 0 && ltbBadCap.code != 0 && ltbBadDp.code != 0 &&
		ltbDpNum.code == 0 && ltbDpText.code == 0 && ltbDpNum.key == ltbDpText.key && ltbDpNum.key != base.key,
		"soot_ltb_mixing_cap and soot_ltb_diameter_nm require active soot_lsp_prefactor and validate range",
		ltbOffCap.output + ltbOffDp.output + ltbBadCap.output + ltbBadDp.output + ltbDpNum.output);

	// Multi-fuel selection (fuel "methane" [default, omitted from key] vs "propane" [keyed, LSP default 15]).
	const auto explicitMethane = Configure(root, Window({{"fuel", V::String("methane")}}));
	const auto propaneDefault = Configure(root, Window({{"fuel", V::String("propane")}}));
	const auto propaneExplicitLsp = Configure(root, Window({
		{"fuel", V::String("propane")}, {"soot_lsp_prefactor", V::String("15")}}));
	const auto propaneNist37 = Configure(root, Window({
		{"fuel", V::String("propane")}, {"pool_diameter_m", V::Float(0.37)}, {"heat_release_rate_kw", V::Float(34.4)}}));
	const auto propaneSootOff = Configure(root, Window({
		{"fuel", V::String("propane")}, {"pool_diameter_m", V::Float(0.37)}, {"heat_release_rate_kw", V::Float(34.4)},
		{"soot_lsp_prefactor", V::String("off")}}));
	const auto badFuel = Configure(root, Window({{"fuel", V::String("kerosene")}}));
	const auto emptyFuel = Configure(root, Window({{"fuel", V::String("")}}));
	const auto emptyFuelPropaneGeom = Configure(root, Window({
		{"fuel", V::String("")}, {"pool_diameter_m", V::Float(0.37)}, {"heat_release_rate_kw", V::Float(34.4)}}));
	const auto badPropaneGeom = Configure(root, Window({
		{"fuel", V::String("propane")}, {"pool_diameter_m", V::Float(0.37)}, {"heat_release_rate_kw", V::Float(33.0)}}));
	const auto badMethaneGeom = Configure(root, Window({
		{"pool_diameter_m", V::Float(0.37)}, {"heat_release_rate_kw", V::Float(34.4)}}));
	const auto woodDefault = Configure(root, Window({{"fuel", V::String("wood")}}));
	const auto woodExplicitLsp = Configure(root, Window({
		{"fuel", V::String("wood")}, {"soot_lsp_prefactor", V::String("30")}}));
	const auto woodCampfire = Configure(root, Window({
		{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)}}));
	const auto woodSootOff = Configure(root, Window({
		{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)},
		{"soot_lsp_prefactor", V::String("off")}}));
	const auto badWoodGeom = Configure(root, Window({
		{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.37)}, {"heat_release_rate_kw", V::Float(50.1)}}));
	Check(explicitMethane.code == 0 && explicitMethane.key == base.key &&
		explicitMethane.effective == base.effective &&
		propaneDefault.code == 0 && propaneDefault.key != base.key &&
		propaneExplicitLsp.code == 0 && propaneExplicitLsp.key == propaneDefault.key &&
		propaneNist37.code == 0 && propaneNist37.key != propaneDefault.key &&
		propaneSootOff.code == 0 && propaneSootOff.key != propaneNist37.key &&
		woodDefault.code == 0 && woodDefault.key != base.key && woodDefault.key != propaneDefault.key &&
		woodExplicitLsp.code == 0 && woodExplicitLsp.key == woodDefault.key &&
		woodCampfire.code == 0 && woodCampfire.key != woodDefault.key &&
		woodSootOff.code == 0 && woodSootOff.key != woodCampfire.key &&
		badFuel.code != 0 && emptyFuel.code != 0 && emptyFuelPropaneGeom.code != 0 &&
		badPropaneGeom.code != 0 && badMethaneGeom.code != 0 && badWoodGeom.code != 0,
		"fuel methane keeps historical key, propane and wood key distinctly with their LSP defaults and pool cases, and empty/invalid fuel or geometry pairs are refused",
		explicitMethane.output + propaneDefault.output + propaneExplicitLsp.output + propaneNist37.output +
		propaneSootOff.output + woodDefault.output + woodCampfire.output + badFuel.output +
		emptyFuel.output + emptyFuelPropaneGeom.output + badPropaneGeom.output + badMethaneGeom.output + badWoodGeom.output);
	// Complete-vs-Configure key parity for propane and wood (both default LSP and soot_lsp_prefactor="off")
	// plus schema-level refusal of empty fuel and unsupported (pool_diameter_m, heat_release_rate_kw) pairs.
	{
		const ParameterSchema& schema = FireParameterSchema();
		auto completeKey = [&](const V::Members& authored, std::string& keyOut, std::string& errOut) {
			V completed;
			keyOut.clear();
			errOut.clear();
			if (!schema.completeParameters(V::MapValue(authored), completed, errOut)) {
				errOut = "Complete refused: " + errOut;
				return false;
			}
			if (!MakeCacheKey("fire.methane", schema.solverVersion, completed, {}, keyOut, errOut)) {
				errOut = "MakeCacheKey refused: " + errOut;
				return false;
			}
			return true;
		};
		std::string err;
		// The key is computed before Check: its detail string must not be built (MSVC
		// evaluates arguments right to left) before the comparison it reports on.
		const auto parity = [&](const V::Members& authored, const Configured& configured, const char* what) {
			std::string key, why;
			const bool same = completeKey(authored, key, why) && key == configured.key;
			Check(same, what, why + " complete '" + key + "' configure '" + configured.key + "'");
		};
		parity(Window({{"fuel", V::String("propane")}, {"pool_diameter_m", V::Float(0.37)},
			{"heat_release_rate_kw", V::Float(34.4)}}), propaneNist37,
			"FireParameterSchema::Complete produces the exact Configure cache key for NIST 37 cm propane");
		parity(Window({{"fuel", V::String("propane")}, {"pool_diameter_m", V::Float(0.37)},
			{"heat_release_rate_kw", V::Float(34.4)}, {"soot_lsp_prefactor", V::String("off")}}), propaneSootOff,
			"FireParameterSchema::Complete produces the exact Configure cache key for propane with soot_lsp_prefactor off");
		parity(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
			{"heat_release_rate_kw", V::Float(50.0)}}), woodCampfire,
			"FireParameterSchema::Complete produces the exact Configure cache key for 0.40 m / 50 kW wood campfire");
		parity(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
			{"heat_release_rate_kw", V::Float(50.0)}, {"soot_lsp_prefactor", V::String("off")}}), woodSootOff,
			"FireParameterSchema::Complete produces the exact Configure cache key for wood with soot_lsp_prefactor off");
		std::string kBad;
		Check(!completeKey(Window({{"fuel", V::String("")}, {"pool_diameter_m", V::Float(0.37)},
			{"heat_release_rate_kw", V::Float(34.4)}}), kBad, err) &&
			!completeKey(Window({{"pool_diameter_m", V::Float(0.37)}, {"heat_release_rate_kw", V::Float(34.4)}}), kBad, err) &&
			!completeKey(Window({{"fuel", V::String("propane")}, {"pool_diameter_m", V::Float(0.33)}}), kBad, err) &&
			!completeKey(Window({{"fuel", V::String("propane")}, {"pool_diameter_m", V::Float(0.37)},
				{"heat_release_rate_kw", V::Float(33.0)}}), kBad, err) &&
			!completeKey(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.37)},
				{"heat_release_rate_kw", V::Float(50.1)}}), kBad, err),
			"FireParameterSchema::Complete refuses empty fuel and unsupported fuel/pool/HRR pairs");

		// Stage W2 condensable_yield: Complete-vs-Configure key parity & fail-closed guards.
		const auto woodSmoke = Configure(root, Window({{"fuel", V::String("wood")},
			{"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)},
			{"condensable_yield", V::String("0.015")}}));
		const auto woodCondOff = Configure(root, Window({{"fuel", V::String("wood")},
			{"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)},
			{"condensable_yield", V::String("off")}}));
		const auto woodCondZero = Configure(root, Window({{"fuel", V::String("wood")},
			{"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)},
			{"condensable_yield", V::String("0")}}));
		const auto badMethaneCond = Configure(root, Window({{"condensable_yield", V::String("0.015")}}));
		const auto badPropaneCond = Configure(root, Window({{"fuel", V::String("propane")},
			{"condensable_yield", V::String("0.015")}}));
		const auto badWoodCondHigh = Configure(root, Window({{"fuel", V::String("wood")},
			{"condensable_yield", V::String("0.20")}}));
		const auto badWoodCondInert = Configure(root, Window({{"fuel", V::String("wood")},
			{"inert_plume", V::Bool(true)}, {"condensable_yield", V::String("0.015")}}));
		std::string kWoodSmoke, kWoodCondOff, kWoodCondZero;
		Check(woodSmoke.code == 0 && woodSmoke.key != woodCampfire.key &&
			woodCondOff.code == 0 && woodCondOff.key == woodCampfire.key &&
			woodCondZero.code == 0 && woodCondZero.key == woodCampfire.key &&
			completeKey(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
				{"heat_release_rate_kw", V::Float(50.0)}, {"condensable_yield", V::String("0.015")}}), kWoodSmoke, err) &&
			kWoodSmoke == woodSmoke.key &&
			completeKey(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
				{"heat_release_rate_kw", V::Float(50.0)}, {"condensable_yield", V::String("off")}}), kWoodCondOff, err) &&
			kWoodCondOff == woodCampfire.key &&
			completeKey(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
				{"heat_release_rate_kw", V::Float(50.0)}, {"condensable_yield", V::String("0")}}), kWoodCondZero, err) &&
			kWoodCondZero == woodCampfire.key &&
			badMethaneCond.code != 0 && badPropaneCond.code != 0 && badWoodCondHigh.code != 0 && badWoodCondInert.code != 0 &&
			!completeKey(Window({{"condensable_yield", V::String("0.015")}}), kBad, err) &&
			!completeKey(Window({{"fuel", V::String("propane")}, {"condensable_yield", V::String("0.015")}}), kBad, err) &&
			!completeKey(Window({{"fuel", V::String("wood")}, {"condensable_yield", V::String("0.20")}}), kBad, err) &&
			!completeKey(Window({{"fuel", V::String("wood")}, {"inert_plume", V::Bool(true)},
				{"condensable_yield", V::String("0.015")}}), kBad, err),
			"Stage W2 condensable_yield keys cleanly for wood, normalizes off/0 to Stage W1 key, and fails closed on methane/propane/inert/out-of-range in Complete and Configure",
			woodSmoke.output + woodCondOff.output + badMethaneCond.output + badPropaneCond.output + badWoodCondHigh.output);

		// Vented-skirt enclosure_skirt_m: Complete-vs-Configure key parity & fail-closed guards.
		const auto woodEnclosed = Configure(root, Window({{"fuel", V::String("wood")},
			{"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)},
			{"condensable_yield", V::String("0.015")}, {"enclosure_skirt_m", V::String("0.25")}}));
		const auto woodEncOff = Configure(root, Window({{"fuel", V::String("wood")},
			{"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)},
			{"condensable_yield", V::String("0.015")}, {"enclosure_skirt_m", V::String("off")}}));
		const auto woodEncZero = Configure(root, Window({{"fuel", V::String("wood")},
			{"pool_diameter_m", V::Float(0.40)}, {"heat_release_rate_kw", V::Float(50.0)},
			{"condensable_yield", V::String("0.015")}, {"enclosure_skirt_m", V::String("0")}}));
		const auto badEncHigh = Configure(root, Window({{"enclosure_skirt_m", V::String("2.0")}}));
		const auto badEncNeg = Configure(root, Window({{"enclosure_skirt_m", V::String("-0.1")}}));
		std::string kWoodEnc, kWoodEncOff, kWoodEncZero;
		Check(woodEnclosed.code == 0 && woodEnclosed.key != woodSmoke.key &&
			woodEncOff.code == 0 && woodEncOff.key == woodSmoke.key &&
			woodEncZero.code == 0 && woodEncZero.key == woodSmoke.key &&
			completeKey(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
				{"heat_release_rate_kw", V::Float(50.0)}, {"condensable_yield", V::String("0.015")},
				{"enclosure_skirt_m", V::String("0.25")}}), kWoodEnc, err) &&
			kWoodEnc == woodEnclosed.key &&
			completeKey(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
				{"heat_release_rate_kw", V::Float(50.0)}, {"condensable_yield", V::String("0.015")},
				{"enclosure_skirt_m", V::String("off")}}), kWoodEncOff, err) &&
			kWoodEncOff == woodSmoke.key &&
			completeKey(Window({{"fuel", V::String("wood")}, {"pool_diameter_m", V::Float(0.40)},
				{"heat_release_rate_kw", V::Float(50.0)}, {"condensable_yield", V::String("0.015")},
				{"enclosure_skirt_m", V::String("0")}}), kWoodEncZero, err) &&
			kWoodEncZero == woodSmoke.key &&
			badEncHigh.code != 0 && badEncNeg.code != 0 &&
			!completeKey(Window({{"enclosure_skirt_m", V::String("2.0")}}), kBad, err) &&
			!completeKey(Window({{"enclosure_skirt_m", V::String("-0.1")}}), kBad, err),
			"enclosure_skirt_m keys cleanly, normalizes off/0 to open-air key, and fails closed outside (0, 1.5] in Complete and Configure",
			woodEnclosed.output + woodEncOff.output + badEncHigh.output + badEncNeg.output);
	}

	// Run control: the worker count is a parameter that never enters the key.
	const auto workers = Configure(root, Window({{"workers", V::Unsigned(3)}}));
	const auto noWorkers = Configure(root, Window({{"workers", V::Unsigned(0)}}));
	const auto fractionalWorkers = Configure(root, Window({{"workers", V::Float(2.5)}}));
	Check(workers.code == 0 && workers.key == base.key && workers.effective == base.effective && noWorkers.code != 0 &&
		fractionalWorkers.code != 0,
		"the workers parameter does not change the cache key, and 0 or fractional workers are refused",
		workers.output + noWorkers.output + fractionalWorkers.output);
	// The process environment never changes a configuration: the fire library reads its run
	// settings only from the solver's FireRunConfig (AbiAndCodeInvariantsTest bans RISE_FIRE_* reads).
	const auto explicitYield = Configure(root, Window({{"methane_soot_yield", V::String("0.3")}}));
	const auto workersEnv = Configure(root, Window(), {"RISE_FIRE_WORKERS=3"});
	const auto fromEnvironment = Configure(root, Window(), {"RISE_FIRE_METHANE_SOOT_YIELD=0.3"});
	const auto overridden = Configure(root, Window({{"methane_soot_yield", V::String("0.3")}}),
		{"RISE_FIRE_METHANE_SOOT_YIELD=0.4"});
	const auto fastEnv = Configure(root, Window(), {"RISE_FIRE_FAST_MODE=1"});
	const auto malformedEnv = Configure(root, Window(), {"RISE_FIRE_INERT_PLUME=yes"});
	Check(workersEnv.code == 0 && workersEnv.key == base.key &&
		fromEnvironment.code == 0 && fromEnvironment.key == base.key && fromEnvironment.effective == base.effective &&
		fromEnvironment.output.find("legacy") == std::string::npos &&
		overridden.code == 0 && overridden.key == explicitYield.key &&
		fastEnv.code == 0 && fastEnv.key == base.key &&
		malformedEnv.code == 0 && malformedEnv.key == base.key,
		"RISE_FIRE_* variables in the process environment change no configuration",
		workersEnv.output + fromEnvironment.output + overridden.output + fastEnv.output + malformedEnv.output);
	const auto number = Configure(root, Window({{"methane_soot_yield", V::Float(0.3)}}));
	Check(number.code == 0 && number.key == explicitYield.key, "a JSON number maps to the same option text", number.output);

	// Refusals.
	const auto badValue = Configure(root, Window({{"methane_soot_yield", V::String("0.9")}}));
	const auto unknown = Configure(root, Window({{"colour", V::String("red")}}));
	const auto needsCompact = Configure(root, Window({{"vreman_zone", V::String("below:16:0.2857")}}));
	const auto badTier = Configure(root, Window({{"tier", V::Unsigned(7)}}));
	Check(badValue.code != 0 && unknown.code != 0 && needsCompact.code != 0 && badTier.code != 0 &&
		unknown.output.find("unknown parameter") != std::string::npos,
		"malformed values, unknown parameters and missing prerequisites are refused",
		badValue.output + unknown.output + needsCompact.output + badTier.output);

	Bytes bytes;
	std::string error;
	// Contract section 3: a failed Configure leaves the solver unconfigured.  (Tier 4 on
	// the CPU backend, so it runs without Metal too; nothing is stepped.)
	RISECBOR64::Encode(V::MapValue({{"backend", V::String("cpu")}, {"end_time_s", V::Float(0.13)},
		{"frame_origin_s", V::Float(0.0)}, {"tier", V::Unsigned(4)}}), bytes, &error);
	WriteBytes(root/"reconfigure.cbor", bytes);
	const int reconfigure = Run({"--reconfigure-child", (root/"reconfigure.cbor").string()}, {}, root/"reconfigure.log");
	const auto reconfigureLog = ReadText(root/"reconfigure.log");
	Check(reconfigure == 0 && reconfigureLog.find("OK") != std::string::npos,
		"a refused reconfiguration leaves the solver unconfigured, and a good one then works", reconfigureLog);

	// The environment changed after Configure: Start is unaffected (it needs Metal here).
	RISECBOR64::Encode(V::MapValue(Window()), bytes, &error);
	WriteBytes(root/"window.cbor", bytes);
	fs::create_directories(root/"mismatch-side");
	const int mismatch = Run({"--start-mismatch-child", (root/"window.cbor").string(), (root/"mismatch-side").string()},
		{}, root/"mismatch.log");
	const auto mismatchLog = ReadText(root/"mismatch.log");
	Check(metal ? (mismatch == 0 && mismatchLog.find("STARTED") != std::string::npos) :
		mismatchLog.find("Metal") != std::string::npos,
		"Start does not depend on the process environment after Configure", mismatchLog);
	// Slice 1c: no process-wide fire state.  A certified and a fast methane solver and a
	// certified propane one run concurrently on three threads, then each alone, all in
	// memory (no side-output directory) past their first accepted physics step; then a
	// certified run restores in memory.  Every
	// frame must equal its single-solver reference byte for byte.  (Tier 4, the coarse
	// smoke tier, keeps it short.)
	V::Members zero{{"end_time_s", V::Float(0.13)}, {"frame_origin_s", V::Float(0.0)}, {"tier", V::Unsigned(4)}};
	if (!metal) zero.emplace_back("backend", V::String("cpu"));
	RISECBOR64::Encode(V::MapValue(zero), bytes, &error);
	WriteBytes(root/"zero.cbor", bytes);
	const auto twoStart = std::chrono::steady_clock::now();
	const int two = Run({"--two-solvers-child", (root/"zero.cbor").string()}, {}, root/"two.log");
	const std::string twoLog = ReadText(root/"two.log");
	auto fields = [&twoLog](const char* tag) {
		std::vector<std::string> out;
		const auto at = twoLog.find(std::string(tag) + " ");
		if (at == std::string::npos) return out;
		std::istringstream line(twoLog.substr(at + std::strlen(tag) + 1, twoLog.find('\n', at) - at - std::strlen(tag) - 1));
		for (std::string f; line >> f;) out.push_back(f);
		return out;
	};
	const auto keys = fields("KEYS"), reference = fields("REFERENCE"), concurrent = fields("CONCURRENT"),
		restored = fields("RESTORED");
	const bool referenceOK = keys.size() == 3 && keys[0].size() == 64 && keys[0] != keys[1] && keys[1] != keys[2] &&
		reference.size() == 7 &&
		std::none_of(reference.begin(), reference.end(), [](const std::string& d) { return d.size() != 64; }) &&
		reference[1] != reference[0] && reference[4] != reference[3] && reference[6] != reference[5] &&
		reference[6] != reference[4];
	Check(two == 0 && referenceOK, "a certified and a fast methane and a certified propane fire solver each run in memory "
		"(no side-output directory) past their first accepted step, with different keys", twoLog);
	Check(referenceOK && concurrent.size() == 6 && concurrent[0] == reference[0] && concurrent[1] == reference[1] &&
		concurrent[2] == reference[3] && concurrent[3] == reference[4] &&
		concurrent[4] == reference[5] && concurrent[5] == reference[6],
		"solvers of two modes and two fuels running concurrently on three threads publish the same frames as each alone", twoLog);
	Check(referenceOK && restored.size() == 1 && restored[0] == reference[2],
		"an in-memory restore with another solver alive continues to the reference frame byte for byte", twoLog);
	std::cout << "two-solver checks: " << std::chrono::duration<double>(std::chrono::steady_clock::now()-twoStart).count()
		<< " s\n";

	// The runner's private directory: unique per runner, reset on a fresh start (an
	// earlier failed restore leaves nothing behind), removed with the runner, and a
	// stale directory from a crashed process (older than a day, owner gone) is swept.
	{
		std::string why;
		fs::path a, b;
		const fs::path temp = fs::temp_directory_path();
		const fs::path stale = temp / (std::string(FireRun::FireStepRunner::ScratchPrefix) + "1-stale-test");
		const fs::path fresh = temp / (std::string(FireRun::FireStepRunner::ScratchPrefix) + "1-fresh-test");
		fs::create_directories(stale / "run");
		fs::create_directories(fresh / "run");
		WriteText(stale / "owner.pid", "999999999\n");
		WriteText(fresh / "owner.pid", "999999999\n");
		std::error_code ec;
		fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(48), ec);
		bool ok = !ec;
		{
			FireRun::FireStepRunner first{FireRunConfig()}, second{FireRunConfig()};
			ok = ok && first.ScratchDirectory(a, why) && second.ScratchDirectory(b, why) && a != b &&
				fs::is_directory(a) && fs::is_regular_file(a.parent_path() / "owner.pid");
			WriteText(a / "leftover", "x");
			fs::path again;
			ok = ok && first.ScratchDirectory(again, why, true) && again == a && fs::is_empty(a);
		}
#if defined(_WIN32)
		const bool swept = true;   // Windows keeps stale directories (documented in FireStepRunner.h)
#else
		const bool swept = !fs::exists(stale);
#endif
		ok = ok && !fs::exists(a.parent_path()) && !fs::exists(b.parent_path()) && swept && fs::exists(fresh);
		fs::remove_all(stale, ec);
		fs::remove_all(fresh, ec);
		Check(ok, "each fire run's private directory is unique, reset on a fresh start, removed with its runner, and "
			"stale directories of dead processes are swept", why);
#if !defined(_WIN32)
		// Owner-only (0700) whatever the umask: created and reset under umask 0.
		{
			const mode_t previous = ::umask(0);
			bool owner = false;
			std::string modes;
			{
				FireRun::FireStepRunner runner{FireRunConfig()};
				fs::path run, again;
				auto mode = [](const fs::path& p) { return fs::status(p).permissions() & fs::perms::all; };
				owner = runner.ScratchDirectory(run, why) && mode(run.parent_path()) == fs::perms::owner_all &&
					mode(run) == fs::perms::owner_all && runner.ScratchDirectory(again, why, true) &&
					mode(again) == fs::perms::owner_all;
				modes = std::to_string(static_cast<unsigned>(mode(run.parent_path()))) + " " +
					std::to_string(static_cast<unsigned>(mode(again)));
			}
			::umask(previous);
			Check(owner, "the fire run's private directory and its run/ are owner-only (0700) under umask 0", modes + why);
		}
#endif
	}

	// The run-control parameter workers through the scene path (chunk -> schema -> Configure):
	// accepted, never keyed, and the frames are identical at 1, 4 and 256 workers (256 is
	// above any test host's hardware threads: Configure clamps it, so every machine bakes it).
	{
		const char* backend = metal ? "metal" : "cpu";
		const int none = Run({"--schema-workers-child", "-", backend}, {}, root/"workers_none.log");
		const int one = Run({"--schema-workers-child", "1", backend}, {}, root/"workers_1.log");
		const int four = Run({"--schema-workers-child", "4", backend}, {}, root/"workers_4.log");
		const int many = Run({"--schema-workers-child", "256", backend}, {}, root/"workers_256.log");
		auto value = [](const fs::path& log, const char* tag) {
			const std::string text = ReadText(log);
			const auto at = text.find(std::string(tag) + " ");
			return at == std::string::npos ? std::string() : text.substr(at + std::strlen(tag) + 1, 64);
		};
		const std::string k0 = value(root/"workers_none.log", "PREDICTED"), c0 = value(root/"workers_none.log", "CONFIGURED");
		const std::string k1 = value(root/"workers_1.log", "PREDICTED"), c1 = value(root/"workers_1.log", "CONFIGURED");
		const std::string k4 = value(root/"workers_4.log", "PREDICTED"), c4 = value(root/"workers_4.log", "CONFIGURED");
		auto frames = [](const fs::path& log) {
			const std::string text = ReadText(log);
			const auto at = text.find("FRAMES ");
			return at == std::string::npos ? std::string() : text.substr(at + 7, 128);
		};
		const std::string s1 = frames(root/"workers_1.log"), s4 = frames(root/"workers_4.log");
		const std::string k256 = value(root/"workers_256.log", "PREDICTED"), c256 = value(root/"workers_256.log", "CONFIGURED");
		const std::string s256 = frames(root/"workers_256.log");
		Check(none == 0 && one == 0 && four == 0 && k0.size() == 64 && k0 == c0 && k1 == k0 && c1 == k0 &&
			k4 == k0 && c4 == k0,
			"a scene's workers parameter is accepted and never changes the predicted or configured cache key",
			ReadText(root/"workers_1.log") + ReadText(root/"workers_4.log"));
		Check(s1.size() == 128 && s1 == s4, "a run through the scene path publishes byte-identical frames 0 and 1 "
			"at 1 and 4 workers", ReadText(root/"workers_1.log") + ReadText(root/"workers_4.log"));
		Check(many == 0 && k256 == k0 && c256 == k0 && s256 == s1 &&
			ReadText(root/"workers_256.log").find("NOTE workers 256 exceeds this host's") != std::string::npos &&
			ReadText(root/"workers_256.log").find("hardware threads; using") != std::string::npos,
			"workers above the host's hardware threads is clamped with a SolverDescription note, and bakes the 1-worker "
			"key and frames",
			ReadText(root/"workers_256.log"));
	}
	std::cout << "configuration checks: " << std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count()
		<< " s\n";
}

// ---------------------------------------------------------------- bakes

std::map<std::string, Bytes> Sealed(const fs::path& dir)
{
	std::map<std::string, Bytes> files;
	std::error_code ec;
	for (const auto& e : fs::directory_iterator(dir, ec)) {
		const auto name = e.path().filename().string();
		if (name == "manifest.cbor" || (name.size() > 6 && name.compare(name.size()-6, 6, ".frame") == 0))
			files[name] = ReadAll(e.path());
	}
	return files;
}

// Legacy outputs that must not depend on how the run was hosted: the frames
// (working and sealed copies), their time records, frame_times.csv and the
// sealed sequence manifest.
std::map<std::string, Bytes> LegacyFrames(const fs::path& legacy)
{
	std::map<std::string, Bytes> files;
	for (const char* sub : {"frames", "checkpoints"}) {
		std::error_code ec;
		for (const auto& e : fs::directory_iterator(legacy/sub, ec)) {
			const auto ext = e.path().extension().string();
			if (ext == ".vdb" || ext == ".time") files[std::string(sub) + "/" + e.path().filename().string()] = ReadAll(e.path());
		}
	}
	for (const char* name : {"frame_times.csv", "sequence_manifest.rise-fire.cbor"}) files[name] = ReadAll(legacy/name);
	return files;
}

Bytes NormalizedCheckpoint(const fs::path& path)
{
	Bytes b = ReadAll(path);
	if (b.size() < 200) return {};
	std::fill(b.begin()+40, b.begin()+48, 0);
	std::fill(b.begin()+128, b.begin()+192, 0);
	std::fill(b.end()-8, b.end(), 0);
	return b;
}

int Bake(const fs::path& parameters, const fs::path& cache, const fs::path& log, const std::vector<std::string>& extra = {},
	const std::vector<std::string>& env = {})
{
	std::vector<std::string> args{"--worker", "bake", "fire.methane", parameters.string(), cache.string()};
	args.insert(args.end(), extra.begin(), extra.end());
	return Run(args, env, log);
}

std::size_t Lines(const fs::path& file)
{
	std::ifstream f(file);
	return static_cast<std::size_t>(std::count(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>(), '\n'));
}

// Stops a resume (SIGINT, or the stop file on Windows) once it has accepted `steps` more steps.
int ResumeWithInterrupt(const fs::path& cache, std::size_t steps, const fs::path& log, std::size_t& stoppedAt,
	const std::vector<std::string>& env = {})
{
	const auto trajectory = cache/"legacy"/"budgets"/"maximum_velocity_trajectory.csv";
	const std::size_t before = Lines(trajectory);
	const auto child = Spawn({"--worker", "resume", cache.string()}, env, log);
	if (child == TestSupport::NoChildProcess()) return -1;
	stoppedAt = 0;
	for (int i = 0; i < 6000; ++i) {
		int code = 0;
		if (TestSupport::PollChild(child, code)) return code;
		const auto now = Lines(trajectory);
		if (now >= before + steps) {
			stoppedAt = now - 1;
			TestSupport::InterruptWorkerChild(child, cache, kWorkerStopFileName);
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	return TestSupport::WaitChild(child);
}

#if defined(RISE_ENABLE_OPENVDB)
// Version 6: the native frame's identity is its grid payload digest, the legacy frame's its VDB
// file digest; the voxels must agree bit for bit.
bool CheckFrame(const Implementation::FireSequenceManifest& original, const Implementation::FireSequenceManifest& native,
	std::int64_t index, std::string& error)
{
	Implementation::FireSequencePreparedFrame a, b;
	if (!original.LoadFrame(index, a, error) || !native.LoadFrame(index, b, error)) return false;
	if (!b.available || a.channels.size() != b.channels.size() || a.frameIndex != b.frameIndex ||
		b.wholeFileSha256.size() != 64) { error = "frame identity mismatch"; return false; }
	for (const auto& item : a.channels) {
		const auto found = b.channels.find(item.first);
		if (found == b.channels.end()) { error = "missing channel " + item.first; return false; }
		const auto& x = item.second; const auto& y = found->second;
		if (x.vectorValues != y.vectorValues || x.dimensions != y.dimensions || x.minimum != y.minimum ||
			x.maximum != y.maximum || x.values.size() != y.values.size() ||
			std::memcmp(x.values.data(), y.values.data(), x.values.size()*sizeof(double)) != 0) {
			error = "channel bit mismatch " + item.first; return false; }
	}
	return true;
}
#endif

// Child entry (Phase 0 gate "native grid.v1 fire_medium render"): renders a baked native
// cache through a scene -- `fire_medium source <sim>.volume` -- with Job::Rasterize, a small
// spectral rasterizer and a linear 32-bit EXR primary.  <sim> is the producer chunk
// (`fire_simulation` with the bake's parameters, mode "producer") or `simulation_cache`
// (mode "cache", for a tier-4 bake the scene schema's 6..10 tier range cannot state); either
// names the cache with `cache`.  The cache is first copied WITHOUT its legacy/ run
// directory, so the medium can only read the native frames (CacheSnapshot grid.v1
// payloads), even in a build that links OpenVDB.  Prints the fidelity fields, the pixel
// statistics and RENDER_OK.
// Renders one scene with Job::Rasterize; verifies the primary EXR's provenance and decodes
// its linear RGB.  Prints the fidelity fields; returns false (with `why`) on any failure.
bool RenderScene(const fs::path& stage, const std::string& name, const std::string& text, std::vector<double>& rgb,
	std::string& artifactFidelity, std::string& renderFidelity, std::string& why)
{
	const fs::path scenePath = stage/(name + ".RISEscene");
	WriteText(scenePath, text);
	IJobPriv* job = nullptr;
	if (!RISE_CreateJobPriv(&job) || !job || !job->LoadAsciiSceneViaCst(scenePath.string().c_str())) {
		if (job) job->release();
		why = "SCENE_FAILED"; return false; }
	const auto t0 = std::chrono::steady_clock::now();
	const bool rendered = job->Rasterize();
	job->release();
	std::cout << name << " render_s " << std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count() << "\n";
	if (!rendered) { why = "RASTERIZE_FAILED"; return false; }
	// The primary and its provenance sidecar (the encoder may publish just after Rasterize returns).
	Bytes exr, sidecar;
	std::string error;
	bool verified = false;
	for (int attempt = 0; attempt < 3000 && !verified; ++attempt) {
		exr = ReadAll(stage/(name + ".exr"));
		sidecar = ReadAll(stage/(name + ".exr.provenance.cbor"));
		verified = !exr.empty() && !sidecar.empty() && Implementation::VerifyFireProvenanceEXR(exr, sidecar, error);
		if (!verified) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	if (!verified) { why = "PROVENANCE_FAILED " + error; return false; }
	V envelope;
	const V* payload = nullptr;
	const V* artifact = nullptr;
	const V* render = nullptr;
	if (!RISECBOR64::DecodeCanonical(sidecar, envelope, &error) || !(payload = envelope.Find("payload")) ||
		!(artifact = payload->Find("artifact_fidelity")) || !(render = payload->Find("render_fidelity_status")) ||
		artifact->GetType() != V::Text || render->GetType() != V::Text) { why = "SIDECAR_FIELDS_MISSING"; return false; }
	artifactFidelity = artifact->GetText();
	renderFidelity = render->GetText();
	Implementation::MemoryBuffer* buffer = new Implementation::MemoryBuffer(reinterpret_cast<char*>(exr.data()),
		static_cast<unsigned int>(exr.size()), false);
	IRasterImageReader* reader = nullptr;
	unsigned int width = 0, height = 0;
	if (!RISE_API_CreateEXRReader(&reader, *buffer, eColorSpace_Rec709RGB_Linear) || !reader || !reader->BeginRead(width, height)) {
		if (reader) reader->release();
		buffer->release();
		why = "EXR_DECODE_FAILED"; return false; }
	rgb.clear();
	for (unsigned int y = 0; y < height; ++y) for (unsigned int x = 0; x < width; ++x) {
		RISEColor pixel;
		reader->ReadColor(pixel, x, y);
		rgb.push_back(pixel.base.r); rgb.push_back(pixel.base.g); rgb.push_back(pixel.base.b);
	}
	reader->EndRead();
	reader->release();
	buffer->release();
	return true;
}

// Child entry (Phase 0 gate "native grid.v1 fire_medium render"): renders a baked native
// cache through a scene -- `fire_medium source <sim>.volume` -- with Job::Rasterize, a small
// spectral rasterizer and a linear 32-bit EXR primary.  <sim> is the producer chunk
// (`fire_simulation` with the bake's parameters, mode "producer") or `simulation_cache`
// (mode "cache", for a tier-4 bake the scene schema's 6..10 tier range cannot state); either
// names the cache with `cache`.  The cache is first copied WITHOUT its legacy/ run
// directory, so the medium can only read the native frames (CacheSnapshot grid.v1
// payloads), even in a build that links OpenVDB.  Prints the fidelity fields, the pixel
// statistics and RENDER_OK.
int RenderNativeChild(const char* cacheArgument, const char* stageArgument, const char* backend, const char* mode)
{
	const fs::path cache = cacheArgument, stage = stageArgument;
	std::error_code ec;
	fs::remove_all(stage, ec);
	fs::create_directories(stage/"native", ec);
	for (const auto& entry : fs::directory_iterator(cache, ec)) {
		if (entry.path().filename() == "legacy") continue;
		fs::copy(entry.path(), stage/"native"/entry.path().filename(), fs::copy_options::recursive, ec);
		if (ec) { std::cout << "COPY_FAILED " << ec.message() << "\n"; return 2; }
	}
	if (fs::exists(stage/"native"/"legacy")) { std::cout << "LEGACY_COPIED\n"; return 2; }
	// The grid's horizontal centre (the scalar channels start at the origin); the camera
	// frames the burner and the first 0.4 m of flame above it.
	Implementation::FireSequenceManifest manifest;
	std::string error;
	if (!manifest.LoadPlaybackFile((stage/"native"/"manifest.cbor").string(), error) || manifest.Channels().empty()) {
		std::cout << "MANIFEST_FAILED " << error << "\n"; return 3; }
	const auto& channel = manifest.Channels().front();
	const double w = channel.voxelSizeMeters[0];
	const double cx = 0.5*double(channel.dimensions[0])*w, cy = 0.5*double(channel.dimensions[1])*w, cz = 0.2;
	auto sceneText = [&](const std::string& output, const std::string& binding) {
		std::ostringstream scene;
		scene << "RISE ASCII SCENE 7\n\nscene_options\n{\nscene_unit 1\nfidelity_mode preview\n}\n\n"
			<< "standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
			<< "pathtracing_spectral_rasterizer\n{\nsamples 4\nnmbegin 380\nnmend 780\nnum_wavelengths 8\n"
			<< "spectral_samples 1\nhwss false\npixel_filter box\noidn_denoise false\n}\n\n"
			<< "file_rasterizeroutput\n{\npattern " << output << "\ntype EXR\nbpp 32\ncolor_space Rec709RGB_Linear\n"
			<< "exposure 0\ndisplay_transform none\nexr_compression piz\n}\n\n"
			<< "film\n{\nwidth 24\nheight 24\n}\n\n"
			<< "pinhole_camera\n{\nname camera\nlocation " << cx << ' ' << cy - 1.2 << ' ' << cz
			<< "\nlookat " << cx << ' ' << cy << ' ' << cz << "\nup 0 0 1\nfov 30\n}\n\n"
			<< binding
			<< "channel_carbon carbon\nchannel_temperature temperature\nchannel_reaction reaction\nchannel_chem_ch chem_CH\n"
			<< "channel_chem_c2 chem_C2\nchannel_chem_co2 chem_CO2\nchannel_velocity velocity\n}\n\nglobal_medium\n{\nmedium flame\n}\n";
		return scene.str();
	};
	const std::string producer = std::strcmp(mode, "producer") == 0 ?
		"fire_simulation\n{\nname native_fire\ncache " + (stage/"native").string() +
			"\ntier 6\nframe_origin_s 0.0625\nend_time_s 0.13\n" + (std::strcmp(backend, "cpu") == 0 ? "backend cpu\n" : "") + "}\n\n" :
		"simulation_cache\n{\nname native_fire\ncache " + (stage/"native").string() + "\n}\n\n";
	std::vector<double> rgb;
	std::string artifact, render, why;
	if (!RenderScene(stage, "native_primary", sceneText("native_primary",
			producer + "fire_medium\n{\nname flame\nfidelity_mode preview\nsource native_fire.volume\n"), rgb, artifact, render, why)) {
		std::cout << why << "\n"; return 5; }
	std::cout << "ARTIFACT_FIDELITY " << artifact << "\nRENDER_FIDELITY " << render << "\n";
	std::size_t finite = 0, lit = 0;
	double maximum = 0.0, sum = 0.0;
	for (std::size_t p = 0; p + 2 < rgb.size(); p += 3) {
		if (std::isfinite(rgb[p]) && std::isfinite(rgb[p+1]) && std::isfinite(rgb[p+2])) {
			++finite;
			const double m = std::max({rgb[p], rgb[p+1], rgb[p+2]});
			if (m > 0.0) ++lit;
			maximum = std::max(maximum, m);
			sum += rgb[p] + rgb[p+1] + rgb[p+2];
		}
	}
	std::cout << "PIXELS " << rgb.size()/3 << " FINITE " << finite << " LIT " << lit << " MAX " << maximum << " SUM " << sum << "\n";
	if (finite != rgb.size()/3) return 8;
	std::cout << "RENDER_OK\n";
	return 0;
}

// Child entry: Job::SetFireSequencePreflightPolicy at fire_medium bind.  The two-frame
// native cache is copied twice (without legacy/): intact, and with frame 1's payload
// corrupted (one byte flipped).  Binding `fire_medium source <sim>.volume` (simulation_cache)
// with AllFrames verifies every payload at bind: the corrupt copy is refused, the intact one
// binds.  OnDemand (the default) binds the corrupt copy -- frame 0 is sound -- and the
// corruption surfaces only when frame 1 is loaded.
int PreflightChild(const char* cacheArgument, const char* stageArgument)
{
	const fs::path cache = cacheArgument, stage = stageArgument;
	std::error_code ec;
	fs::remove_all(stage, ec);
	for (const char* copy : {"intact", "corrupt"}) {
		fs::create_directories(stage/copy, ec);
		for (const auto& entry : fs::directory_iterator(cache, ec))
			if (entry.path().filename() != "legacy")
				fs::copy(entry.path(), stage/copy/entry.path().filename(), fs::copy_options::recursive, ec);
	}
	CacheSnapshot snap;
	std::string error;
	if (ec || !CacheSnapshot::Open(stage/"corrupt", budget, snap, error) || snap.Entries().size() != 2) {
		std::cout << "SETUP_FAILED " << ec.message() << error << "\n"; return 2; }
	const fs::path frame1 = stage/"corrupt"/(snap.Entries()[1].digest + ".frame");
	Bytes bytes = ReadAll(frame1);
	if (bytes.size() < 64) { std::cout << "NO_FRAME1 " << frame1.string() << "\n"; return 2; }
	bytes[bytes.size()/2] ^= 0x5a;
	{ std::ofstream out(frame1, std::ios::binary | std::ios::trunc); out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size())); }
	auto bind = [&](const char* copy, Job::FireSequencePreflightPolicy policy) {
		std::ostringstream scene;
		scene << "RISE ASCII SCENE 7\n\nscene_options\n{\nscene_unit 1\nfidelity_mode preview\n}\n\n"
			<< "simulation_cache\n{\nname cached_fire\ncache " << (stage/copy).string() << "\n}\n\n"
			<< "fire_medium\n{\nname flame\nfidelity_mode preview\nsource cached_fire.volume\nchannel_carbon carbon\n"
			<< "channel_temperature temperature\nchannel_reaction reaction\nchannel_chem_ch chem_CH\nchannel_chem_c2 chem_C2\n"
			<< "channel_chem_co2 chem_CO2\nchannel_velocity velocity\n}\n";
		const fs::path path = stage/(std::string(copy) + (policy == Job::FireSequencePreflightPolicy::AllFrames ? "_all" : "_demand") +
			".RISEscene");
		WriteText(path, scene.str());
		Job* job = new Job();
		job->SetFireSequencePreflightPolicy(policy);
		const bool loaded = job->LoadAsciiSceneViaCst(path.string().c_str()) && job->GetFireSequencePreflightPolicy() == policy;
		job->release();
		return loaded;
	};
	// Each bind runs before its result is printed (the job logs to this stream too).
	const bool allIntact = bind("intact", Job::FireSequencePreflightPolicy::AllFrames);
	const bool allCorrupt = bind("corrupt", Job::FireSequencePreflightPolicy::AllFrames);
	const bool demandCorrupt = bind("corrupt", Job::FireSequencePreflightPolicy::OnDemand);
	std::cout << "\nALLFRAMES_INTACT " << allIntact << "\nALLFRAMES_CORRUPT " << allCorrupt << "\nONDEMAND_CORRUPT "
		<< demandCorrupt << "\n";
	Implementation::FireSequenceManifest manifest;
	Implementation::FireSequencePreparedFrame frame;
	const bool opened = manifest.LoadPlaybackFile((stage/"corrupt"/"manifest.cbor").string(), error);
	std::cout << "CORRUPT_FRAME0_LOADS " << (opened && manifest.LoadFrame(0, frame, error)) << "\n";
	std::cout << "CORRUPT_FRAME1_LOADS " << (opened && manifest.LoadFrame(1, frame, error)) << " " << error << "\n";
	return 0;
}

struct NativeRender { int code = -1; std::string log; std::size_t pixels = 0, finite = 0, lit = 0; };
NativeRender RenderNative(const fs::path& root, const fs::path& cache, const std::string& label, const char* mode)
{
	NativeRender r;
	const auto stage = root/("native-render-" + label);
	r.code = Run({"--render-native-child", cache.string(), stage.string(), bakeBackend.empty() ? "metal" : "cpu", mode},
		{"RISE_MEDIA_PATH=" + stage.string() + "/"}, root/("native-render-" + label + ".log"));
	r.log = ReadText(root/("native-render-" + label + ".log"));
	const auto at = r.log.find("PIXELS ");
	std::string word;
	if (at != std::string::npos) { std::istringstream stats(r.log.substr(at + 7)); stats >> r.pixels >> word >> r.finite >> word >> r.lit; }
	return r;
}
std::string RenderField(const std::string& log, const std::string& tag)
{
	const auto at = log.find(tag + " ");
	return at == std::string::npos ? std::string() : log.substr(at + tag.size() + 1, log.find('\n', at) - at - tag.size() - 1);
}

// Phase 0 gate: a native version-6 cache renders through fire_medium.  The two-frame
// tier-6 window above (0.0625, 0.125 s) is still pre-ignition (at most 580 K), so it checks
// the producer binding, finiteness and fidelity; a tier-4 bake of one frame at 0.25 s, just
// after ignition (about 1500 K), checks that the fire is visible.
void CheckNativeRender(const fs::path& root, const fs::path& cache)
{
	const auto t0 = std::chrono::steady_clock::now();
	const NativeRender cold = RenderNative(root, cache, "producer", "producer");
	Check(cold.code == 0 && cold.log.find("RENDER_OK") != std::string::npos && cold.pixels == 576 &&
		cold.finite == cold.pixels && RenderField(cold.log, "RENDER_FIDELITY") == "preview" &&
		RenderField(cold.log, "ARTIFACT_FIDELITY") == "preview_primary",
		"fire_simulation's native version-6 cache (no legacy VDBs) renders through fire_medium source <sim>.volume and "
		"Job::Rasterize to a finite linear 32-bit EXR, preview, its sidecar verifying as preview_primary", cold.log);
	// The preview preflight policy at bind (Job::SetFireSequencePreflightPolicy).
	{
		const int code = Run({"--preflight-child", cache.string(), (root/"preflight").string()}, {}, root/"preflight.log");
		const std::string log = ReadText(root/"preflight.log");
		Check(code == 0 && RenderField(log, "ALLFRAMES_INTACT") == "1" && RenderField(log, "ALLFRAMES_CORRUPT") == "0",
			"with the AllFrames preflight policy a fire_medium bind verifies every frame: a corrupt frame 1 is refused, the "
			"intact cache binds", log);
		Check(code == 0 && RenderField(log, "ONDEMAND_CORRUPT") == "1" && RenderField(log, "CORRUPT_FRAME0_LOADS") == "1" &&
			RenderField(log, "CORRUPT_FRAME1_LOADS").rfind("0 ", 0) == 0,
			"with the default OnDemand policy the same corrupt cache binds and the corruption is refused when frame 1 loads",
			log);
	}
	const auto parameters = root/"render.json", hot = root/"render-cache";
	WriteText(parameters, "{\"tier\": 4, \"frame_origin_s\": 0.25, \"end_time_s\": 0.25" + bakeBackend + "}");
	const int baked = Bake(parameters, hot, root/"render-bake.log", {"--checkpoint-seconds", "0"});
	Check(baked == WorkerFinished, "rise-sim bakes one tier-4 frame just after ignition", ReadText(root/"render-bake.log"));
	if (baked != WorkerFinished) return;
	const NativeRender r = RenderNative(root, hot, "cache", "cache");
	const std::string& log = r.log;
	const int code = r.code;
	auto field = [&log](const std::string& tag) { return RenderField(log, tag); };
	const std::size_t lit = r.lit, pixels = r.pixels, finite = r.finite;
	Check(code == 0 && log.find("RENDER_OK") != std::string::npos && pixels == 576 && finite == pixels,
		"a scene binding fire_medium source <sim>.volume to a native version-6 cache (simulation_cache, no legacy VDBs) "
		"renders through Job::Rasterize to a linear 32-bit EXR whose every pixel is finite", log);
	// The burner region: at least one pixel in twenty above the black background (about half are, measured).
	Check(code == 0 && lit*20 > pixels && pixels > 0,
		"the native fire render is not black: the fire region is lit above the background", log);
	Check(code == 0 && field("RENDER_FIDELITY") == "preview" && field("ARTIFACT_FIDELITY") == "preview_primary",
		"the native fire render's fidelity status is preview and its provenance sidecar verifies as preview_primary", log);
	std::cout << "native render check: " << std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count()
		<< " s\n";
}

// The bake's native cache against its own legacy export.
void CheckBake(const fs::path& root, const fs::path& cache)
{
	const auto legacy = cache/"legacy";
	CacheSnapshot snap;
	std::string error;
	Check(CacheSnapshot::Open(cache, budget, snap, error) && snap.Complete() && snap.Description().producer == "fire.methane" &&
		snap.Description().producerVersion == Implementation::FireMethaneSolverVersion &&
		snap.Description().count == 2 && snap.Entries().size() == 2 && snap.Description().fidelity == "preview",
		"rise-sim seals a two-frame preview cache produced by fire.methane (version 6)", error);

	// Version 6 frames: the receipt names the payload's own digest, the payload decodes, and
	// every voxel of every declared channel is present and finite.
	bool receipts = snap.Entries().size() == 2;
	for (const auto& e : snap.Entries()) {
		V receipt;
		std::shared_ptr<const Bytes> payload;
		GridFrame grid;
		const V* format = nullptr; const V* digest = nullptr;
		receipts = receipts && RISECBOR64::DecodeCanonical(e.receipt, receipt, &error) && receipt.GetType() == V::Map &&
			(format = receipt.Find("format")) && format->GetType() == V::Text &&
			format->GetText() == Implementation::FireMethaneFrameReceiptFormatV2 &&
			(digest = receipt.Find("grid_sha256")) && digest->GetType() == V::Text && digest->GetText() == e.digest &&
			!receipt.Find("legacy_sha256") &&
			snap.Read(e.index, "volume", budget, payload, error) == FrameStatus::Ready &&
			RISECBOR64::SHA256Hex(*payload) == e.digest && DecodeGrid(*payload, budget, grid, error);
		for (const auto& channel : grid.channels) {
			std::size_t cells = 0;
			for (const auto& block : channel.blocks) {
				receipts = receipts && !block.constant && block.values.size() ==
					std::size_t(block.dimensions[0])*block.dimensions[1]*block.dimensions[2]*channel.components;
				cells += block.values.size()/channel.components;
				for (std::uint32_t bits : block.values) {
					float value;
					std::memcpy(&value, &bits, 4);
					receipts = receipts && std::isfinite(value);
				}
			}
			const std::size_t halo = channel.name == "velocity" ? 2u : 0u;
			receipts = receipts && cells == std::size_t(channel.dimensions[0]-halo)*(channel.dimensions[1]-halo)*
				(channel.dimensions[2]-halo);
		}
	}
	Check(receipts, "version-6 frame receipts carry the grid payload digest; every solver voxel is stored and finite",
		error);
	Check(!fs::exists(cache/"rise-sim.checkpoint") && fs::is_regular_file(legacy/"production_final.checkpoint"),
		"the run directory beside the cache holds the final fire checkpoint");

#if defined(RISE_ENABLE_OPENVDB)
	Check(fs::is_regular_file(legacy/"sequence_manifest.rise-fire.cbor") && fs::is_regular_file(legacy/"frames"/"frame_00001.vdb"),
		"the legacy run directory is sealed beside the cache with frames");

	// Native frames: byte-identical to importing the sealed legacy sequence.
	const auto imported = root/"import";
	fs::remove_all(imported);
	CacheSnapshot import;
	const bool importedOK = Implementation::ImportFireSequenceCache((legacy/"sequence_manifest.rise-fire.cbor").string(),
		imported.string(), error) && CacheSnapshot::Open(imported, budget, import, error);
	bool same = importedOK && import.Entries().size() == snap.Entries().size();
	for (std::size_t i = 0; same && i < snap.Entries().size(); ++i) {
		std::shared_ptr<const Bytes> a, b;
		same = snap.Read(snap.Entries()[i].index, "volume", budget, a, error) == FrameStatus::Ready &&
			import.Read(snap.Entries()[i].index, "volume", budget, b, error) == FrameStatus::Ready && *a == *b &&
			snap.Entries()[i].time == import.Entries()[i].time;
	}
	Check(same, "each native frame is byte-identical to the legacy import of the same VDB frame", error);

	// fire_medium's reader plays the rise-sim cache directly.
	Implementation::FireSequenceManifest original, native;
	const auto envelope = ReadAll(legacy/"sequence_manifest.rise-fire.cbor");
	bool playable = original.LoadCanonicalEnvelope(envelope, legacy.string(), error) &&
		native.LoadPlaybackFile((cache/"manifest.cbor").string(), error) && native.IsValid() && native.IsComplete() &&
		native.IsNativeCache() && native.CaseRecordId() == original.CaseRecordId() &&
		native.OpticalRecord() == original.OpticalRecord() && native.Channels().size() == original.Channels().size() &&
		native.SourceQualification() == "preview_only" && native.PreflightAllFrames(error);
	for (const auto& f : original.Frames()) playable = playable && CheckFrame(original, native, f.index, error);
	Check(playable, "fire_medium loads the native cache; every voxel equals the legacy frame bit for bit", error);
#else
	Check(!fs::exists(legacy/"frames"/"frame_00000.vdb") && !fs::exists(legacy/"sequence_manifest.rise-fire.cbor"),
		"a build without OpenVDB writes no legacy frames or sequence manifest");
#endif

	// fire_medium's reader plays the version-6 cache directly.
	{
		Implementation::FireSequenceManifest native;
		bool playable = native.LoadPlaybackFile((cache/"manifest.cbor").string(), error) && native.IsValid() &&
			native.IsComplete() && native.IsNativeCache() && native.SourceQualification() == "preview_only" &&
			native.Frames().size() == 2 && native.PreflightAllFrames(error);
		for (const auto& f : native.Frames()) {
			Implementation::FireSequencePreparedFrame frame;
			playable = playable && native.LoadFrame(f.index, frame, error) && frame.available &&
				frame.channels.size() == native.Channels().size() && f.sha256 == snap.Entries()[
					static_cast<std::size_t>(f.index - snap.Description().firstIndex)].digest;
		}
		Check(playable, "fire_medium loads every frame of the version-6 cache; frame identities are the payload digests",
			error);
	}

	// The in-memory checkpoint codec writes the bytes the file writer wrote.
	{
	FireRun::MethaneRunCheckpoint state;
	Bytes memory;
	Check(FireRun::LoadMethaneRunCheckpoint(legacy/"production_final.checkpoint", state, error) &&
		FireRun::SerializeMethaneRunCheckpoint(state, memory, error) && memory == ReadAll(legacy/"production_final.checkpoint"),
		"SerializeMethaneRunCheckpoint equals the checkpoint file byte for byte", error);
	}
}

// The bound is one binary64 ULP below the third nominal output. The binary32
// event step may round across that time; the schedule must still have two entries.
void CheckFrameClockBoundaries(const fs::path& root, bool extended)
{
	const auto parameters = root/"clock.json";
	struct WindowCase { const char* label; const char* end; std::size_t count; };
	const auto window = [&](const WindowCase edge) {
		std::string error;
		const auto edgeCache = root/(std::string("clock-") + edge.label);
		const auto log = root/(std::string("clock-") + edge.label + ".log");
		WriteText(parameters, std::string("{\"tier\":6,\"frame_origin_s\":0,\"end_time_s\":") + edge.end + bakeBackend + "}");
		const int edgeCode = Bake(parameters, edgeCache, log);
		CacheSnapshot edgeSnapshot;
		bool correct = edgeCode == WorkerFinished && CacheSnapshot::Open(edgeCache, budget, edgeSnapshot, error) &&
			edgeSnapshot.Complete() && edgeSnapshot.Entries().size() == edge.count;
		for (std::size_t index = 0; correct && index < edge.count; ++index) {
			const float scheduled = static_cast<float>(index) * 0.0625f;
			const double actual = edgeSnapshot.Entries()[index].time;
			correct = actual >= scheduled && actual <= std::nextafter(scheduled, 1.0f);
		}
		Check(correct, std::string("zero-origin window has the scheduled frames at end ") + edge.end,
			error + ReadText(log));
	};
	// The full boundary study is five tier-6 bakes (about 5 minutes); the fast tier keeps the
	// shortest zero-origin window, which still publishes and checks the time-zero frame.
	if (!extended) { window(WindowCase{"early", "0.03", 1}); return; }
	WriteText(parameters, "{\"tier\":6,\"frame_origin_s\":0,\"end_time_s\":0.12499999999999999" + bakeBackend + "}");
	const auto cache = root/"clock", resumed = root/"clock-resumed";
	const int code = Bake(parameters, cache, root/"clock.log");
	Check(code == WorkerFinished, "zero-origin bake ends just before the third scheduled frame", ReadText(root/"clock.log"));
	if (code != WorkerFinished) return;
	CacheSnapshot snap;
	std::string error;
	Check(CacheSnapshot::Open(cache, budget, snap, error) && snap.Complete() && snap.Entries().size() == 2 &&
		snap.Entries()[0].time == 0.0 && snap.Entries()[1].time >= 0.0625 &&
		snap.Entries()[1].time <= std::nextafter(0.0625f, 1.0f) &&
		!fs::exists(cache/"legacy"/"checkpoints"/"frame_00002.vdb"),
		"initial frame is at zero and outward step rounding never publishes the excluded frame", error);
	Implementation::FireSequenceManifest native;
	Implementation::FireSequencePreparedFrame initial;
	bool ambient = native.LoadPlaybackFile((cache/"manifest.cbor").string(), error) && native.LoadFrame(0, initial, error);
	for (const auto* name : {"temperature", "reaction", "velocity", "carbon"}) {
		const auto channel = initial.channels.find(name);
		const double expected = std::strcmp(name, "temperature") == 0 ? 300.0 : 0.0;
		ambient = ambient && channel != initial.channels.end() && !channel->second.values.empty() &&
			std::all_of(channel->second.values.begin(), channel->second.values.end(),
				[expected](double value) { return value == expected; });
	}
	Check(ambient, "all initial voxels are 300 K gas at rest with zero heat release and soot", error);
	FireRun::MethaneRunCheckpoint finalState;
	Check(FireRun::LoadMethaneRunCheckpoint(cache/"legacy"/"production_final.checkpoint", finalState, error) &&
		finalState.simulationTimeS >= std::nextafter(0.125, 0.0) &&
		finalState.simulationTimeS <= std::nextafter(0.125f, 1.0f),
		"the final state reaches the requested window end within binary32 event rounding", error);
	const int stopped = Bake(parameters, resumed, root/"clock-stop.log", {"--stop-after-frames", "1"});
	Check(stopped == WorkerStopped, "checkpoint immediately after the initial frame", ReadText(root/"clock-stop.log"));
	if (stopped != WorkerStopped) return;
	const int continued = Run({"--worker", "resume", resumed.string()}, {}, root/"clock-resume.log");
	Check(continued == WorkerFinished && Sealed(resumed) == Sealed(cache) &&
		LegacyFrames(resumed/"legacy") == LegacyFrames(cache/"legacy"),
		"resuming at the time-zero frame reproduces both frames without duplicating the initial one",
		ReadText(root/"clock-resume.log"));

	for (const WindowCase edge : {WindowCase{"early", "0.03", 1}, WindowCase{"exact", "0.125", 3},
			WindowCase{"above", "0.12500000000000003", 3}}) window(edge);
}

void BakeAndResume(const fs::path& root, bool extended)
{
	const auto parameters = root/"window.json";
	WriteText(parameters, "{\"tier\": 6, \"frame_origin_s\": 0.0625, \"end_time_s\": 0.13" + bakeBackend + "}");
	const auto reference = root/"uninterrupted";
	auto t0 = std::chrono::steady_clock::now();
	const int baked = Bake(parameters, reference, root/"bake.log", {"--checkpoint-seconds", "0"});
	const double bakeS = std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count();
	Check(baked == WorkerFinished, "rise-sim bakes the tier-6 window", ReadText(root/"bake.log"));
	std::cout << "uninterrupted bake: " << bakeS << " s\n";
	if (baked != WorkerFinished) return;
	CheckBake(root, reference);
	CheckNativeRender(root, reference);

	// Stop after the first frame, resume and stop between frames, resume to the end.
	const auto resumed = root/"resumed";
	t0 = std::chrono::steady_clock::now();
	std::string inspect;
	Check(Bake(parameters, resumed, root/"stop1.log", {"--stop-after-frames", "1"}) == WorkerStopped &&
		fs::exists(resumed/"rise-sim.checkpoint") && InspectCache(resumed, budget, inspect) == CacheState::Partial,
		"--stop-after-frames 1 stops with a checkpoint and a partial cache", ReadText(root/"stop1.log"));
	std::size_t stoppedAt = 0;
	const int interrupted = ResumeWithInterrupt(resumed, 15, root/"stop2.log", stoppedAt);
	WorkerStatus status;
	std::string error;
	Check(interrupted == WorkerStopped && ReadWorkerStatus(resumed, status, error) && status.state == "stopped" &&
		status.framesWritten == 1, "SIGINT stops the resumed run between frames (after accepted step " +
		std::to_string(stoppedAt) + ")", ReadText(root/"stop2.log"));
	Check(Run({"--worker", "resume", resumed.string()}, {}, root/"resume.log") == WorkerFinished,
		"resume finishes the window", ReadText(root/"resume.log"));
	std::cout << "stopped and resumed bake: " << std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count()
		<< " s\n";
	Check(Sealed(resumed) == Sealed(reference) && Sealed(reference).size() == 3,
		"stop and resume seal a native cache byte-identical to the uninterrupted bake");
#if defined(RISE_ENABLE_OPENVDB)
	Check(LegacyFrames(resumed/"legacy") == LegacyFrames(reference/"legacy"),
		"stop and resume write legacy frames, frame times and manifest byte-identical to the uninterrupted bake");
#endif
	const auto a = NormalizedCheckpoint(reference/"legacy"/"production_final.checkpoint");
	const auto b = NormalizedCheckpoint(resumed/"legacy"/"production_final.checkpoint");
	Check(!a.empty() && a == b, "the final fire checkpoint equals the uninterrupted run's (producer id normalized)");

	if (!extended) return;
#if defined(RISE_ENABLE_OPENVDB)
	// The pre-existing capstone path for the same window with v5 soot defaults writes the same frames.
	const auto capstone = root/"capstone";
	t0 = std::chrono::steady_clock::now();
	const int capstoneCode = Run({"--capstone-child", capstone.string()}, {
		"RISE_FIRE_SOOT_LSP_PREFACTOR=0.68", "RISE_FIRE_SOOT_LTB_MIXING_CAP=1",
		"RISE_FIRE_SOOT_LTB_DIAMETER_NM=20", "RISE_FIRE_SOOT_RADIATIVE_FRACTION_CAP=0.45",
		"RISE_FIRE_SOOT_SELF_ABSORPTION=2"}, root/"capstone.log");
	std::cout << "capstone run: " << std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count() << " s\n";
	auto legacy = LegacyFrames(reference/"legacy"), plain = LegacyFrames(capstone);
	const auto capstoneLog = ReadText(root/"capstone.log");
	Check(capstoneCode == 0 && legacy == plain && legacy.size() == 8,
		"rise-sim legacy frames, frame times and sealed manifest are byte-identical to the capstone path's",
		"exit " + std::to_string(capstoneCode) + ", " + std::to_string(legacy.size()) + " legacy files; " +
		capstoneLog.substr(capstoneLog.size() > 2000 ? capstoneLog.size() - 2000 : 0));
#endif

	// Fast mode through the same path.
	const auto fastParameters = root/"fast.json";
	WriteText(fastParameters, "{\"tier\": 6, \"frame_origin_s\": 0.0625, \"end_time_s\": 0.13, \"mode\": \"fast\"" +
		bakeBackend + "}");
	const auto fastA = root/"fast-uninterrupted", fastB = root/"fast-resumed";
	Check(Bake(fastParameters, fastA, root/"fast_bake.log") == WorkerFinished, "fast mode bakes", ReadText(root/"fast_bake.log"));
	Check(Bake(fastParameters, fastB, root/"fast_stop.log", {"--stop-after-frames", "1"}) == WorkerStopped &&
		Run({"--worker", "resume", fastB.string()}, {}, root/"fast_resume.log") == WorkerFinished,
		"fast mode stops and resumes", ReadText(root/"fast_stop.log") + ReadText(root/"fast_resume.log"));
	CacheSnapshot x, y;
	double worst = 0;
	bool comparable = CacheSnapshot::Open(fastA, budget, x, error) && CacheSnapshot::Open(fastB, budget, y, error) &&
		x.Complete() && y.Complete() && x.Entries().size() == y.Entries().size();
	for (std::size_t i = 0; comparable && i < x.Entries().size(); ++i) {
		std::shared_ptr<const Bytes> p, q;
		GridFrame g, h;
		comparable = x.Read(x.Entries()[i].index, "volume", budget, p, error) == FrameStatus::Ready &&
			y.Read(y.Entries()[i].index, "volume", budget, q, error) == FrameStatus::Ready &&
			DecodeGrid(*p, budget, g, error) && DecodeGrid(*q, budget, h, error) && g.channels.size() == h.channels.size();
		for (std::size_t c = 0; comparable && c < g.channels.size(); ++c) {
			const auto& u = g.channels[c]; const auto& w = h.channels[c];
			comparable = u.name == w.name && u.blocks.size() == w.blocks.size();
			for (std::size_t k = 0; comparable && k < u.blocks.size(); ++k) {
				comparable = u.blocks[k].values.size() == w.blocks[k].values.size();
				for (std::size_t n = 0; comparable && n < u.blocks[k].values.size(); ++n) {
					float f, s;
					std::memcpy(&f, &u.blocks[k].values[n], 4); std::memcpy(&s, &w.blocks[k].values[n], 4);
					const double scale = std::max({1.0, std::fabs(double(f)), std::fabs(double(s))});
					worst = std::max(worst, std::fabs(double(f) - double(s))/scale);
				}
			}
		}
	}
	const bool identical = comparable && Sealed(fastA) == Sealed(fastB);
	std::cout << "fast mode stop/resume: " << (identical ? "byte-identical to the uninterrupted fast bake" :
		"differs from the uninterrupted fast bake") << ", largest relative field difference " << worst << "\n";
	Check(comparable, "fast-mode resumed frames are comparable with the uninterrupted fast bake", error);
}
} // namespace

int main(int argc, char** argv)
{
	if (argc >= 2 && std::strcmp(argv[1], "--worker") == 0) return WorkerChild(argc - 2, argv + 2);
	if (argc == 3 && std::strcmp(argv[1], "--configure-child") == 0) return ConfigureChild(argv[2]);
	if (argc == 4 && std::strcmp(argv[1], "--start-mismatch-child") == 0) return StartMismatchChild(argv[2], argv[3]);
	if (argc == 3 && std::strcmp(argv[1], "--two-solvers-child") == 0) return TwoSolversChild(argv[2]);
	if (argc == 3 && std::strcmp(argv[1], "--reconfigure-child") == 0) return ReconfigureChild(argv[2]);
	if (argc == 3 && std::strcmp(argv[1], "--three-fuels-child") == 0) return ThreeFuelsChild(argv[2]);
	if (argc == 3 && std::strcmp(argv[1], "--effects-child") == 0) return EffectsChild(argv[2]);
	if (argc == 4 && std::strcmp(argv[1], "--preflight-child") == 0) return PreflightChild(argv[2], argv[3]);
	if (argc == 6 && std::strcmp(argv[1], "--render-native-child") == 0) return RenderNativeChild(argv[2], argv[3], argv[4], argv[5]);
	if (argc == 4 && std::strcmp(argv[1], "--schema-workers-child") == 0) return SchemaWorkersChild(argv[2], argv[3]);
#if defined(RISE_ENABLE_OPENVDB)
	if (argc == 3 && std::strcmp(argv[1], "--capstone-child") == 0) return CapstoneChild(argv[2]);
#endif
	self = fs::absolute(argv[0]);
	const bool extended = (argc == 2 && std::strcmp(argv[1], "--extended") == 0) ||
		(std::getenv("RISE_TEST_EXTENDED") && std::strcmp(std::getenv("RISE_TEST_EXTENDED"), "1") == 0);
	FireProductionComputeCapability capability;
	QueryFireProductionComputeCapability(capability);
	const fs::path root = TestSupport::ScratchRunDir("rise_fire_solver_", "suite");
	try {
		fs::create_directories(root);
		if (argc == 2 && std::strcmp(argv[1], "--v2-ambient-only") == 0) {
			V2BedAndAmbient();
			if (!failures) fs::remove_all(root);
			return failures ? 1 : 0;
		}
		Configuration(root, capability.available);
		V2CouplingPolicy();
		V2BedAndAmbient();
		if (argc == 2 && std::strcmp(argv[1], "--configuration-only") == 0) {
			std::cout << "configuration only: bakes skipped\n";
			if (!failures) fs::remove_all(root);
			return failures ? 1 : 0;
		}
		// Version 6 bakes without OpenVDB: on Metal where it exists, otherwise on the CPU backend.
		if (!capability.available) {
			bakeBackend = ", \"backend\": \"cpu\"";
			std::cout << "bakes run on the CPU backend (no Metal device: " << capability.structuredError << ")\n";
		}
		if (extended && capability.available) {
			ThreeCertifiedFuels(root);
			OptionEffects(root);
		}
		if (argc == 2 && std::strcmp(argv[1], "--settings-only") == 0) {
			if (!capability.available) std::cout << "settings checks skipped: no Metal device\n";
			else if (!extended) { ThreeCertifiedFuels(root); OptionEffects(root); }
			std::cout << "settings only: bakes skipped\n";
			if (!failures) fs::remove_all(root);
			return failures ? 1 : 0;
		}
		CheckFrameClockBoundaries(root, extended);
		BakeAndResume(root, extended);
	} catch (const std::exception& e) {
		++failures;
		std::cerr << "exception: " << e.what() << "\n";
	}
	std::error_code ignored;
	if (!failures) fs::remove_all(root, ignored);
	else std::cerr << "kept " << root << "\n";
	if (failures) { std::cerr << failures << " fire solver check(s) failed\n"; return 1; }
	std::cout << "Fire solver checks passed\n";
	return 0;
}
