//////////////////////////////////////////////////////////////////////
//
//  LiquidCoreSuiteTest.cpp
//  Consolidated liquid solver, source, mesh-body, and validation tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Simulation/Liquid/LiquidSolver.h"
#include "../src/Library/Simulation/Liquid/LiquidParameterSchema.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationMesh.h"
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Simulation/SimulationWorker.h"
#include "TestTempDir.h"
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include "../src/Library/Simulation/Liquid/LiquidModel.h"
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "../src/Library/Simulation/Liquid/LiquidValidation.h"
#include "../src/Library/Simulation/Rigid/RigidSolver.h"
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationParameterSchema.h"
#include "../src/Library/Simulation/SimulationTransform.h"
#include <algorithm>
#include <limits>
#include <random>

// ============================================================================
//  Sub-suite: LiquidSolverTest (from LiquidSolverTest.cpp)
// ============================================================================
namespace Suite_LiquidSolverTest {
// liquid.mac (simulation M7, docs/SIMULATION_SOLVER_CONTRACT.md): contract
// conformance.
//
//   A  description: id, version, outputs, capabilities, estimates, the
//      evidence and its label, effective parameters as a fixed point,
//      refusals, the schema's defaults are the solver's
//   B  frames: the surface is a closed, outward mesh whose volume is the
//      liquid's; fields and particles decode; a box obstacle; a mesh solid
//      from a scene input (identity keyed)
//   C  determinism: twin runs and 1, 3 and 8 threads give identical bytes
//   D  stop / restore in the middle of a segment (in-memory and streamed
//      checkpoints), with marker particles too, equal to an uninterrupted run
//   E  macro steps on the output grid reproduce free stepping byte for byte
//   F  rollback: SaveState / RestoreState repeat a macro step exactly
//   G  rise-sim: bake, stop, resume, resume = the uninterrupted bake, byte for byte


namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
namespace fs = std::filesystem;
constexpr std::size_t budget = std::size_t(1) << 30;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
V Vec(double a, double b, double c) { return V::ArrayValue({V::Float(a), V::Float(b), V::Float(c)}); }
Bytes Encoded(const V& v) { Bytes b; std::string e; RISE::RISECBOR64::Encode(v, b, &e); return b; }
double F32(std::uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }

std::unique_ptr<ISimulationSolver> Make()
{
	std::string error;
	Check(RegisterLiquidSolver(error), "register", error);
	auto s = CreateSolver(LiquidSolverId, error);
	Check(s != nullptr, "create", error);
	return s;
}

V::Members Small()
{
	// A small three-dimensional dam break: 16 x 8 x 4 cells of 2.5 cm.
	return {{"frames", V::Unsigned(6)}, {"domain_min", Vec(0, 0, 0)}, {"domain_size", Vec(0.4, 0.2, 0.1)},
		{"resolution", V::Unsigned(16)},
		{"liquid", V::ArrayValue({V::MapValue({{"type", V::String("box")}, {"min", Vec(-1, -1, -1)}, {"max", Vec(0.15, 0.15, 1)}})})}};
}
V Map(V::Members m) { return V::MapValue(m); }
V With(V::Members m, const char* key, V value)
{
	for (auto& e : m) if (e.first == key) { e.second = value; return V::MapValue(m); }
	m.emplace_back(key, value);
	return V::MapValue(m);
}

std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const IReadOnlyCacheSnapshot& s)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> out;
	for (const auto& e : s.Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}

class DigestSink final : public IFrameSink {
public:
	std::map<std::pair<std::int64_t,std::string>,std::string> digests;
	std::map<std::pair<std::int64_t,std::string>,std::shared_ptr<const Bytes>> payloads;
	bool Publish(std::int64_t i, const std::string& o, double, std::shared_ptr<const Bytes> p, const Bytes&, std::string&) override {
		digests[{i, o}] = RISE::RISECBOR64::SHA256Hex(*p);
		payloads[{i, o}] = p;
		return true;
	}
};

bool RunAll(ISimulationSolver& s, IFrameSink& sink, std::string& error)
{
	AdvanceResult r;
	for (int k = 0; k < 1000; ++k) {
		if (!s.Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error)) return false;
		if (r.status == AdvanceResult::Status::Finished) return true;
	}
	error = "did not finish";
	return false;
}

// Every directed edge of a closed, consistently oriented mesh appears once, its reverse once.
bool ClosedMesh(const MeshFrame& m)
{
	std::map<std::pair<std::uint32_t,std::uint32_t>, int> e;
	for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3)
		for (int k = 0; k < 3; ++k) e[{m.indices[t + std::size_t(k)], m.indices[t + std::size_t((k + 1) % 3)]}] += 1;
	for (const auto& kv : e) {
		const auto rev = e.find({kv.first.second, kv.first.first});
		if (kv.second != 1 || rev == e.end() || rev->second != 1) return false;
	}
	return true;
}
double MeshVolume(const MeshFrame& m)
{
	double v = 0;
	for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
		double p[3][3];
		for (int k = 0; k < 3; ++k) for (int a = 0; a < 3; ++a) p[k][a] = F32(m.positions[3*m.indices[t + std::size_t(k)] + std::size_t(a)]);
		v += (p[0][0]*(p[1][1]*p[2][2] - p[1][2]*p[2][1]) - p[0][1]*(p[1][0]*p[2][2] - p[1][2]*p[2][0]) +
			p[0][2]*(p[1][0]*p[2][1] - p[1][1]*p[2][0]))/6;
	}
	return v;
}

// One scene input: a cube mesh (mesh.v1) of side 0.06 centred at (0.25, 0.03, 0.05).
class CubeScene final : public ISceneInputs {
public:
	std::shared_ptr<const Bytes> mesh;
	CubeScene() {
		const double c[3] = {0.25, 0.03, 0.05}, s = 0.03;
		MeshFrame m;
		for (int k = 0; k < 8; ++k) for (int a = 0; a < 3; ++a) {
			const double x = c[a] + ((k >> a) & 1 ? s : -s);
			const float f = static_cast<float>(x);
			std::uint32_t b;
			std::memcpy(&b, &f, 4);
			m.positions.push_back(b);
		}
		// Outward triangles of the cube (corner = x + 2y + 4z).
		const std::uint32_t q[6][4] = {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
		for (const auto& f : q) m.indices.insert(m.indices.end(), {f[0], f[1], f[2], f[0], f[2], f[3]});
		auto bytes = std::make_shared<Bytes>();
		std::string error;
		EncodeMesh(m, budget, *bytes, error);
		mesh = bytes;
	}
	bool Identity(const std::string& name, std::string& hash, std::string& error) const override {
		if (name != "cube") { error = "no such input"; return false; }
		hash = RISE::RISECBOR64::SHA256Hex(*mesh);
		return true;
	}
	bool Sample(const std::string& name, double, std::shared_ptr<const Bytes>& encoded, std::string& codec, std::string& error) const override {
		if (name != "cube") { error = "no such input"; return false; }
		encoded = mesh;
		codec = "mesh.v1";
		return true;
	}
};

// ---------------------------------------------------------------- A

void Description()
{
	std::printf("A: description, evidence, schema\n");
	std::string error;
	auto s = Make();
	SolverDescription d;
	const double t0 = Seconds();
	Check(s->Configure(Map(Small()), EmptySceneInputs(), d, error), "configure", error);
	std::printf("   first Configure (evidence) %.2f s\n", Seconds() - t0);
	Check(d.solverId == LiquidSolverId && !d.version.empty(), "id and version");
	Check(d.cache.outputs.size() == 1 && d.cache.outputs[0].name == "surface" && d.cache.outputs[0].type == "mesh.v2", "surface output only by default");
	Check(d.capabilities.deterministic && d.capabilities.resumable && d.capabilities.externalMacroStep && d.capabilities.rollback &&
		d.capabilities.threadCountInvariant && d.capabilities.backend == "cpu" && d.capabilities.interactive, "capabilities");
	Check(d.capabilities.memoryEstimate > 0 && d.capabilities.costEstimate > 0, "memory and cost estimates");
	const std::string label = EffectiveFidelity(d.evidence);
	for (const auto& c : d.evidence.cases)
		std::printf("   %-26s error %.3e tolerance %.1e %s\n", c.id.c_str(), c.error, c.tolerance, c.passed ? "pass" : "FAIL");
	Check(label == "predictive", "the default numerics earn predictive", label);
	Check(!d.evidence.scope.empty() && ValidEvidenceConditions(d.evidence.conditions), "scope and conditions");
	// Effective parameters are a fixed point.
	SolverDescription d2;
	Check(s->Configure(d.effectiveParameters, EmptySceneInputs(), d2, error) &&
		Encoded(d2.effectiveParameters) == Encoded(d.effectiveParameters), "Configure(effective) reproduces it", error);
	// threads is not keyed.
	SolverDescription d3;
	Check(s->Configure(With(Small(), "threads", V::Unsigned(3)), EmptySceneInputs(), d3, error) &&
		Encoded(d3.effectiveParameters) == Encoded(d.effectiveParameters), "threads is not an effective parameter", error);
	// A non-default scheme is evaluated on its own evidence (first order: preview).
	SolverDescription sl;
	Check(s->Configure(With(Small(), "momentum", V::String("semi_lagrangian")), EmptySceneInputs(), sl, error), "semi-Lagrangian configures", error);
	Check(EffectiveFidelity(sl.evidence) == "preview", "semi-Lagrangian momentum is preview (fails its order case)");
	// Large grids are not interactive.
	SolverDescription big;
	Check(s->Configure(With(Small(), "resolution", V::Unsigned(128)), EmptySceneInputs(), big, error) && !big.capabilities.interactive,
		"128 x 64 x 32 is not interactive", error);
	// Outputs and the port.
	SolverDescription full;
	Check(s->Configure(With(With(Small(), "publish_particles", V::Bool(true)).GetMap(), "publish_fields", V::Bool(true)), EmptySceneInputs(), full, error) &&
		full.cache.outputs.size() == 3 && full.ports.size() == 1 && full.ports[0].output == "fields" && full.ports[0].offers,
		"fields and particles outputs, the fields port", error);
	// Refusals.
	for (const auto& bad : {With(Small(), "bogus", V::Unsigned(1)), With(Small(), "cfl", V::Float(2)),
		With(With(Small(), "particles", V::Bool(false)).GetMap(), "publish_particles", V::Bool(true)), With(Small(), "momentum", V::String("upwind")),
		With(Small(), "domain_size", Vec(0, 1, 1)), With(Small(), "theta_min", V::Float(0.7)), With(Small(), "min_transport_fraction", V::Float(1.5)),
		With(Small(), "liquid", V::ArrayValue({V::MapValue({{"type", V::String("box")}, {"min", Vec(1, 1, 1)}, {"max", Vec(0, 0, 0)}})}))}) {
		SolverDescription x;
		Check(!s->Configure(bad, EmptySceneInputs(), x, error), "refused: " + error);
	}
	// The schema: registered, its defaults are the solver's, every effective parameter is described.
	const ParameterSchema& schema = LiquidParameterSchema();
	Check(FindSolverSchema(LiquidSolverId) == nullptr || FindSolverSchema(LiquidSolverId) == &schema, "schema registry");
	SolverDescription plain;
	Check(s->Configure(V::MapValue({}), EmptySceneInputs(), plain, error), "configure with defaults", error);
	for (const auto& p : schema.parameters) {
		if (!p.keyed) { Check(!plain.effectiveParameters.Find(p.name), "unkeyed " + p.name + " is not effective"); continue; }
		if (p.defaultText.empty()) continue;
		V expected;
		Check(SchemaValueFromText(p, p.defaultText, expected, error), "schema default of " + p.name + " parses", error);
		const V* actual = plain.effectiveParameters.Find(p.name);
		Check(actual && Encoded(*actual) == Encoded(expected), "schema default of " + p.name + " (" + p.defaultText + ") is the solver's");
	}
	for (const auto& m : plain.effectiveParameters.GetMap())
		Check(FindSchemaParameter(schema, m.first) || m.first == "liquid" || m.first == "solids" || m.first == "bodies",
			"effective parameter " + m.first + " is described by the schema");
	for (const auto& p : schema.parameters) {
		if (p.type != SchemaType::Enum) continue;
		for (const auto& v : p.values) {
			SolverDescription x;
			Check(s->Configure(With(Small(), p.name.c_str(), V::String(v)), EmptySceneInputs(), x, error), p.name + " " + v + " configures", error);
		}
	}
	// The chunk translation.
	{
		SchemaFieldValues values{{"liquid", {"box 0 0 0 0.1 0.1 0.1", "fill 0.05"}}, {"solid", {"sphere 0.2 0.05 0.05 0.03",
			"cylinder 0.3 0.05 0.05 0 1 0 0.02 0.1"}}, {"solid_object", {"cube"}}};
		V params;
		std::vector<std::string> inputs;
		Check(TranslateSchemaChunk(schema, values, params, inputs, error) && inputs == std::vector<std::string>{"cube"} &&
			params.Find("liquid") && params.Find("liquid")->GetArray().size() == 2 && params.Find("solids") &&
			params.Find("solids")->GetArray().size() == 3, "chunk fields translate", error);
		Check(!TranslateSchemaChunk(schema, {{"solid", {"cone 1 2 3"}}}, params, inputs, error), "unknown solid refused");
	}
}

// ---------------------------------------------------------------- B

void Frames()
{
	std::printf("B: frames\n");
	std::string error;
	// A box obstacle and a scene-input mesh solid; fields and particles.
	CubeScene scene;
	V::Members m = Small();
	m.emplace_back("solids", V::ArrayValue({V::MapValue({{"type", V::String("box")}, {"min", Vec(0.3, 0, 0.02)}, {"max", Vec(0.35, 0.05, 0.08)}}),
		V::MapValue({{"type", V::String("mesh")}, {"scene_input", V::String("cube")}})}));
	m.emplace_back("publish_particles", V::Bool(true));
	m.emplace_back("publish_fields", V::Bool(true));
	auto s = Make();
	SolverDescription d;
	Check(s->Configure(V::MapValue(m), scene, d, error) && s->Start(error), "configure with solids", error);
	Check(d.inputs == std::vector<std::string>{"cube"}, "the mesh solid is a scene input");
	const V* solids = d.effectiveParameters.Find("solids");
	Check(solids && solids->GetArray().size() == 2 && solids->GetArray()[1].Find("identity"), "its identity is an effective parameter");
	DigestSink sink;
	// The safeguard's count reaches the progress detail (cloth's channel for its solver counts).
	class Detail final : public IProgress {
	public:
		bool Report(double, double, const std::string& detail) override { last = detail; return true; }
		std::string last;
	} detail;
	{
		bool ran = true;
		for (int guard = 0; ran && guard < 1000; ++guard) {
			AdvanceResult r;
			ran = s->Advance(AdvanceRequest{}, sink, nullptr, &detail, r, error);
			if (r.status == AdvanceResult::Status::Finished) break;
		}
		Check(ran, "run", error);
	}
	Check(detail.last.find("clamped faces 0 in 0 steps") != std::string::npos, "the progress detail reports the clamped-face count", detail.last);
	Check(sink.payloads.size() == 18, "6 frames x 3 outputs");
	for (int i = 0; i < 6; ++i) {
		MeshFrame mesh;
		const auto& surf = sink.payloads[{i, "surface"}];
		Check(surf && DecodeMesh(*surf, budget, mesh, error), "surface " + std::to_string(i) + " decodes", error);
		Check(!mesh.indices.empty() && ClosedMesh(mesh), "surface " + std::to_string(i) + " is closed and oriented");
		bool finite = true;
		for (std::uint32_t b : mesh.velocities) finite = finite && std::isfinite(F32(b));
		Check(finite && mesh.velocities.size() == mesh.positions.size() && mesh.normals.size() == mesh.positions.size(), "velocities and normals");
		// The surface volume: the liquid's (0.15 x 0.15 x 0.1) less the rounding of its edges by marching
		// cubes: -5.1% at this resolution (6 cells across), -1.3% and -0.34% at 2x and 4x (second order).
		if (i == 0) Check(std::fabs(MeshVolume(mesh) - 0.15*0.15*0.1) < 0.064*0.15*0.15*0.1, "the initial surface encloses the liquid",
			std::to_string(MeshVolume(mesh)));
		GridFrame f;
		Check(sink.payloads[{i, "fields"}] && DecodeGrid(*sink.payloads[{i, "fields"}], budget, f, error) && f.channels.size() == 3 &&
			f.channels[0].name == "phi" && f.channels[2].components == 3, "fields decode", error);
		PointsFrame p;
		Check(sink.payloads[{i, "particles"}] && DecodePoints(*sink.payloads[{i, "particles"}], budget, p, error) && p.Count() > 0 &&
			p.ids.size() == p.Count(), "particles decode", error);
	}
	// The thin film rides the obstacles without blowing up.
	MeshFrame last;
	DecodeMesh(*sink.payloads[{5, "surface"}], budget, last, error);
	double vmax = 0;
	for (std::uint32_t b : last.velocities) vmax = std::max(vmax, std::fabs(F32(b)));
	Check(vmax < 3*std::sqrt(2*9.81*0.15), "bounded velocities", std::to_string(vmax));
}

// ---------------------------------------------------------------- C, D, E, F

void Determinism()
{
	std::printf("C: determinism and threads\n");
	std::string error;
	std::vector<std::map<std::pair<std::int64_t,std::string>,std::string>> runs;
	for (unsigned threads : {1u, 3u, 8u, 8u}) {
		auto s = Make();
		SolverDescription d;
		DigestSink sink;
		Check(s->Configure(With(Small(), "threads", V::Unsigned(threads)), EmptySceneInputs(), d, error) &&
			s->Start(error) && RunAll(*s, sink, error), "run with " + std::to_string(threads) + " threads", error);
		runs.push_back(sink.digests);
	}
	Check(runs[0].size() == 6 && runs[0] == runs[1] && runs[0] == runs[2], "1, 3 and 8 threads publish identical frames (marker particles on)");
	Check(runs[2] == runs[3], "twin runs publish identical frames");
}

void StopRestore(const V& params, const char* what)
{
	std::printf("D: stop / restore (%s)\n", what);
	std::string error;
	DigestSink reference;
	{
		auto s = Make();
		SolverDescription d;
		Check(s->Configure(params, EmptySceneInputs(), d, error) && s->Start(error) && RunAll(*s, reference, error), "reference", error);
	}
	for (int streamed = 0; streamed < 2; ++streamed) {
		auto a = Make();
		SolverDescription d;
		DigestSink first;
		Check(a->Configure(params, EmptySceneInputs(), d, error) && a->Start(error), "configure", error);
		// Two frames, then a stop in the middle of the next segment.
		AdvanceResult r;
		Check(a->Advance(AdvanceRequest{}, first, nullptr, nullptr, r, error) && a->Advance(AdvanceRequest{}, first, nullptr, nullptr, r, error), "two frames", error);
		class StopAfter final : public IProgress {
		public:
			int calls = 0;
			bool Report(double, double, const std::string&) override { return ++calls < 3; }
		} stop;
		Check(a->Advance(AdvanceRequest{}, first, nullptr, &stop, r, error) && r.status == AdvanceResult::Status::Stopped, "stopped mid-segment", error);
		auto b = Make();
		SolverDescription d2;
		Check(b->Configure(params, EmptySceneInputs(), d2, error), "configure the restore", error);
		if (streamed) {
			MemoryCheckpointSink sink;
			Check(a->CheckpointTo(sink, error), "streamed checkpoint", error);
			MemoryCheckpointSource source(sink.bytes);
			Check(b->RestoreFrom(source, error), "streamed restore", error);
			// A truncated stream is refused.
			Bytes cut(sink.bytes.begin(), sink.bytes.end() - 9);
			MemoryCheckpointSource bad(cut);
			auto c = Make();
			SolverDescription d3;
			Check(c->Configure(params, EmptySceneInputs(), d3, error) && !c->RestoreFrom(bad, error), "truncated stream refused");
		} else {
			Bytes state;
			Check(a->Checkpoint(state, error) && b->Restore(state, error), "checkpoint and restore", error);
		}
		Check(b->Position().time == a->Position().time && b->Position().nextIndex == a->Position().nextIndex, "position restored");
		DigestSink rest;
		Check(RunAll(*b, rest, error), "finish after restore", error);
		auto merged = first.digests;
		for (const auto& e : rest.digests) merged[e.first] = e.second;
		Check(merged == reference.digests, std::string(streamed ? "streamed" : "in-memory") + " stop / restore equals the uninterrupted run");
	}
}

void MacroAndRollback()
{
	std::printf("E, F: macro steps, rollback\n");
	std::string error;
	DigestSink reference;
	auto s = Make();
	SolverDescription d;
	Check(s->Configure(Map(Small()), EmptySceneInputs(), d, error) && s->Start(error) && RunAll(*s, reference, error), "reference", error);
	auto m = Make();
	DigestSink sink;
	Check(m->Configure(Map(Small()), EmptySceneInputs(), d, error) && m->Start(error), "macro configure", error);
	AdvanceResult r;
	for (int k = 0; k < 6; ++k) {
		AdvanceRequest q;
		q.mode = AdvanceRequest::Mode::MacroStep;
		q.macroEnd = k*d.cache.interval;
		Check(m->Advance(q, sink, nullptr, nullptr, r, error), "macro step", error);
	}
	Check(sink.digests == reference.digests, "macro steps on the output grid reproduce free stepping byte for byte");
	// Half-interval macro steps run (their substeps differ: equal to discretisation error only).
	auto h = Make();
	DigestSink half;
	Check(h->Configure(Map(Small()), EmptySceneInputs(), d, error) && h->Start(error), "half configure", error);
	for (int k = 0; k <= 10; ++k) {
		AdvanceRequest q;
		q.mode = AdvanceRequest::Mode::MacroStep;
		q.macroEnd = 0.5*k*d.cache.interval;
		Check(h->Advance(q, half, nullptr, nullptr, r, error), "half macro step", error);
	}
	Check(half.digests.size() == 6, "half steps publish every output");
	// Rollback: save, step, restore, step again: identical.
	auto rb = Make();
	DigestSink one, two;
	Check(rb->Configure(Map(Small()), EmptySceneInputs(), d, error) && rb->Start(error), "rollback configure", error);
	AdvanceRequest q;
	q.mode = AdvanceRequest::Mode::MacroStep;
	q.macroEnd = 0;
	Check(rb->Advance(q, one, nullptr, nullptr, r, error), "first output", error);
	std::shared_ptr<const SolverStateToken> token;
	Check(rb->SaveState(token, error), "save", error);
	q.macroEnd = 2*d.cache.interval;
	Check(rb->Advance(q, one, nullptr, nullptr, r, error), "step", error);
	Check(rb->RestoreState(*token, error), "restore", error);
	Check(rb->Advance(q, two, nullptr, nullptr, r, error), "repeat", error);
	Check(one.digests.at({2, "surface"}) == two.digests.at({2, "surface"}) && two.digests.at({2, "surface"}) == reference.digests.at({2, "surface"}),
		"the repeated macro step is identical");
	auto other = Make();
	SolverDescription d4;
	Check(other->Configure(Map(Small()), EmptySceneInputs(), d4, error) && other->Start(error) && !other->RestoreState(*token, error),
		"a token from another instance is refused");
}

// ---------------------------------------------------------------- H (m7c)

// Viscosity, surface tension and a dynamic body (coupled in the viscous solve).
V::Members Physics()
{
	V::Members m = Small();
	m.emplace_back("viscosity", V::Float(0.5));
	m.emplace_back("surface_tension", V::Float(0.07));
	m.emplace_back("bodies", V::ArrayValue({V::MapValue({{"name", V::String("ball")}, {"shape", V::String("sphere")},
		{"radius", V::Float(0.035)}, {"motion", V::String("dynamic")}, {"density", V::Float(500)}, {"position", Vec(0.3, 0.12, 0.05)}})}));
	return m;
}

void ViscosityAndSurfaceTension()
{
	std::printf("H: viscosity and surface tension (m7c)\n");
	std::string error;
	auto s = Make();
	// Labels: each option adds its cases; surface tension alone is preview.
	SolverDescription v, st, both;
	double t0 = Seconds();
	Check(s->Configure(With(Small(), "viscosity", V::Float(0.5)), EmptySceneInputs(), v, error), "viscosity configures", error);
	std::printf("   first Configure with viscosity %.2f s\n", Seconds() - t0);
	t0 = Seconds();
	Check(s->Configure(With(With(Small(), "viscosity", V::Float(0.5)).GetMap(), "surface_tension", V::Float(0.07)), EmptySceneInputs(), both, error),
		"both configure", error);
	std::printf("   first Configure with both %.2f s\n", Seconds() - t0);
	Check(s->Configure(With(Small(), "surface_tension", V::Float(0.07)), EmptySceneInputs(), st, error), "surface tension configures", error);
	for (const auto& c : both.evidence.cases)
		if (c.id.find("viscous") != std::string::npos || c.id.find("couette") != std::string::npos || c.id.find("drag") != std::string::npos ||
			c.id.find("rotation") != std::string::npos || c.id.find("laplace") != std::string::npos || c.id.find("parasitic") != std::string::npos ||
			c.id.find("capillary") != std::string::npos || c.id.find("oscillating") != std::string::npos)
			std::printf("   %-26s error %.3e tolerance %.1e %s\n", c.id.c_str(), c.error, c.tolerance, c.passed ? "pass" : "FAIL");
	Check(EffectiveFidelity(v.evidence) == "predictive", "viscosity earns predictive", EffectiveFidelity(v.evidence));
	Check(EffectiveFidelity(both.evidence) == "predictive", "viscosity and surface tension earn predictive", EffectiveFidelity(both.evidence));
	Check(EffectiveFidelity(st.evidence) == "preview", "surface tension without viscosity is preview");
	Check(v.evidence.cases.size() == 15 + 6 && both.evidence.cases.size() == 15 + 10 && st.evidence.cases.size() == 15 + 4, "the m7c cases are present when on",
		std::to_string(v.evidence.cases.size()) + " " + std::to_string(both.evidence.cases.size()) + " " + std::to_string(st.evidence.cases.size()));
	auto condition = [](const SolverDescription& d, const char* name) {
		for (const auto& c : d.evidence.conditions) if (c.first == name && !c.second.empty()) return c.second[0];
		return std::string();
	};
	Check(condition(both, "viscosity") == "on" && condition(both, "surface_tension") == "on" && condition(v, "surface_tension") == "off",
		"conditions viscosity and surface_tension");
	SolverDescription off;
	Check(s->Configure(Map(Small()), EmptySceneInputs(), off, error) && condition(off, "viscosity") == "off" && off.evidence.cases.size() == 15,
		"both off: m7b's cases, conditions off", error);
	Check(Encoded(*v.effectiveParameters.Find("viscosity")) == Encoded(V::Float(0.5)) && off.effectiveParameters.Find("surface_tension"),
		"the new parameters are effective (keyed)");
	for (const auto& bad : {With(Small(), "viscosity", V::Float(-1)), With(Small(), "surface_tension", V::Float(-0.1)),
		With(Small(), "viscous_walls", V::String("sticky")), With(Small(), "capillary_cfl", V::Float(0)), With(Small(), "viscosity_tolerance", V::Float(2)),
		With(Small(), "curvature", V::String("height"))}) {
		SolverDescription x;
		Check(!s->Configure(bad, EmptySceneInputs(), x, error), "refused: " + error);
	}
	// Threads, twins, stop / restore and macro steps with both options and a dynamic body.
	const V params = V::MapValue(Physics());
	std::vector<std::map<std::pair<std::int64_t,std::string>,std::string>> runs;
	for (unsigned threads : {1u, 3u, 8u, 8u}) {
		auto r = Make();
		SolverDescription d;
		DigestSink sink;
		Check(r->Configure(With(Physics(), "threads", V::Unsigned(threads)), EmptySceneInputs(), d, error) && r->Start(error) && RunAll(*r, sink, error),
			"physics run with " + std::to_string(threads) + " threads", error);
		runs.push_back(sink.digests);
	}
	Check(runs[0].size() == 12 && runs[0] == runs[1] && runs[0] == runs[2] && runs[2] == runs[3],
		"1, 3 and 8 threads and twins publish identical frames (viscosity, surface tension, a body)");
	StopRestore(params, "viscosity, surface tension and a body");
	auto m = Make();
	SolverDescription d;
	DigestSink sink;
	Check(m->Configure(params, EmptySceneInputs(), d, error) && m->Start(error), "macro configure", error);
	AdvanceResult r;
	for (int k = 0; k < 6; ++k) {
		AdvanceRequest q;
		q.mode = AdvanceRequest::Mode::MacroStep;
		q.macroEnd = k*d.cache.interval;
		Check(m->Advance(q, sink, nullptr, nullptr, r, error), "macro step", error);
	}
	Check(sink.digests == runs[0], "macro steps reproduce free stepping byte for byte (viscosity, surface tension, a body)");
	// Rollback.
	auto rb = Make();
	DigestSink one, two;
	Check(rb->Configure(params, EmptySceneInputs(), d, error) && rb->Start(error), "rollback configure", error);
	AdvanceRequest q;
	q.mode = AdvanceRequest::Mode::MacroStep;
	q.macroEnd = 0;
	Check(rb->Advance(q, one, nullptr, nullptr, r, error), "first output", error);
	std::shared_ptr<const SolverStateToken> token;
	Check(rb->SaveState(token, error), "save", error);
	q.macroEnd = 2*d.cache.interval;
	Check(rb->Advance(q, one, nullptr, nullptr, r, error) && rb->RestoreState(*token, error) && rb->Advance(q, two, nullptr, nullptr, r, error), "repeat", error);
	Check(one.digests.at({2, "surface"}) == two.digests.at({2, "surface"}) && two.digests.at({2, "surface"}) == runs[0].at({2, "surface"}),
		"the repeated macro step is identical (m7c)");
}

// ---------------------------------------------------------------- I

// Above the parallel gates: 36^3 cells (46,656; the whole-grid loops run in parallel from 32,768 cells,
// the row loops in chunks of 16,384 faces), viscosity, surface tension and a dynamic body: 1 and 8
// threads publish the same bytes.  A streamed checkpoint in the middle of the second segment (more than
// 65,536 particles: the particle stream in several chunks) restored and continued equals the run.
void AboveTheGates()
{
	std::printf("I: above the parallel gates (36^3 cells), checkpoint of more than 65,536 particles\n");
	std::string error;
	V::Members m = Physics();
	for (auto& e : m) {
		if (e.first == "frames") e.second = V::Unsigned(3);
		else if (e.first == "domain_size") e.second = Vec(0.36, 0.36, 0.36);
		else if (e.first == "resolution") e.second = V::Unsigned(36);
		else if (e.first == "liquid")
			e.second = V::ArrayValue({V::MapValue({{"type", V::String("box")}, {"min", Vec(-1, -1, -1)}, {"max", Vec(0.2, 0.16, 1)}})});
		else if (e.first == "bodies")
			e.second = V::ArrayValue({V::MapValue({{"name", V::String("ball")}, {"shape", V::String("sphere")}, {"radius", V::Float(0.04)},
				{"motion", V::String("dynamic")}, {"density", V::Float(500)}, {"position", Vec(0.27, 0.1, 0.18)}})});
	}
	m.emplace_back("publish_particles", V::Bool(true));
	std::vector<DigestSink> runs(2);
	const unsigned threads[2] = {1, 8};
	for (int r = 0; r < 2; ++r) {
		const double t0 = Seconds();
		auto s = Make();
		SolverDescription d;
		Check(s->Configure(With(m, "threads", V::Unsigned(threads[r])), EmptySceneInputs(), d, error) && s->Start(error) &&
			RunAll(*s, runs[std::size_t(r)], error), "run above the gates with " + std::to_string(threads[r]) + " threads", error);
		std::printf("  %u thread(s): %.1f s\n", threads[r], Seconds() - t0);
	}
	std::size_t particles[2] = {0, 0};
	for (int f = 0; f < 2; ++f) {
		PointsFrame p;
		const auto it = runs[1].payloads.find({f, "particles"});
		if (it != runs[1].payloads.end() && DecodePoints(*it->second, budget, p, error)) particles[f] = p.Count();
	}
	std::printf("  %zu, %zu particles at frames 0, 1\n", particles[0], particles[1]);
	Check(runs[0].digests.size() == 9 && runs[0].digests == runs[1].digests,
		"1 and 8 threads publish identical frames above the parallel gates (viscosity, surface tension, a body)");
	Check(particles[0] > 65536 && particles[1] > 65536, "the run carries more than one checkpoint chunk of particles");
	// The streamed checkpoint mid-segment, restored into a new instance, continued.
	auto a = Make();
	SolverDescription d;
	DigestSink first;
	AdvanceResult r;
	Check(a->Configure(With(m, "threads", V::Unsigned(8)), EmptySceneInputs(), d, error) && a->Start(error) &&
		a->Advance(AdvanceRequest{}, first, nullptr, nullptr, r, error) && a->Advance(AdvanceRequest{}, first, nullptr, nullptr, r, error),
		"the first two frames", error);
	class StopAfter final : public IProgress {
	public:
		int calls = 0;
		bool Report(double, double, const std::string&) override { return ++calls < 2; }
	} stop;
	Check(a->Advance(AdvanceRequest{}, first, nullptr, &stop, r, error) && r.status == AdvanceResult::Status::Stopped, "stopped mid-segment", error);
	MemoryCheckpointSink sink;
	Check(a->CheckpointTo(sink, error), "streamed checkpoint", error);
	auto b = Make();
	SolverDescription d2;
	MemoryCheckpointSource source(sink.bytes);
	Check(b->Configure(With(m, "threads", V::Unsigned(8)), EmptySceneInputs(), d2, error) && b->RestoreFrom(source, error), "streamed restore", error);
	DigestSink rest;
	Check(RunAll(*b, rest, error), "finish after restore", error);
	auto merged = first.digests;
	for (const auto& e : rest.digests) merged[e.first] = e.second;
	std::printf("  streamed checkpoint %zu bytes\n", sink.bytes.size());
	Check(merged == runs[1].digests, "a checkpoint of more than 65,536 particles restored and continued equals the uninterrupted run");
}

// ---------------------------------------------------------------- G

int Worker(const std::vector<std::string>& args, std::string* output = nullptr)
{
	std::ostringstream out, err;
	const int code = WorkerMain(args, out, err);
	if (output) *output = out.str() + err.str();
	return code;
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
		if (name == "manifest.cbor" || (name.size() > 6 && name.compare(name.size() - 6, 6, ".frame") == 0)) files[name] = ReadAll(e.path());
	}
	return files;
}

void WorkerHost(const fs::path& root)
{
	std::printf("G: rise-sim bake, stop, resume\n");
	std::string log, error;
	std::error_code ec;
	fs::create_directories(root, ec);
	const auto params = root/"liquid.json";
	{
		std::ofstream f(params);
		f << "{\"frames\": 8, \"domain_min\": [0, 0, 0], \"domain_size\": [0.4, 0.2, 0.1], \"resolution\": 16, \"publish_particles\": true,"
			" \"liquid\": [{\"type\": \"box\", \"min\": [-1, -1, -1], \"max\": [0.15, 0.15, 1]}],"
			" \"solids\": [{\"type\": \"box\", \"min\": [0.3, 0, 0.02], \"max\": [0.35, 0.05, 0.08]}]}";
	}
	const auto reference = root/"reference", stopped = root/"stopped";
	Check(Worker({"bake", LiquidSolverId, params.string(), reference.string(), "--checkpoint-seconds", "0"}, &log) == WorkerFinished,
		"worker bakes the liquid", log);
	CacheSnapshot disk;
	Check(CacheSnapshot::Open(reference, budget, disk, error) && disk.Complete() && disk.Description().fidelity == "predictive" &&
		disk.Description().producer == LiquidSolverId, "a complete predictive liquid cache", error);
	Check(Worker({"bake", LiquidSolverId, params.string(), stopped.string(), "--stop-after-frames", "3"}, &log) == WorkerStopped,
		"worker stops after three frames", log);
	Check(Worker({"resume", stopped.string(), "--stop-after-frames", "2"}, &log) == WorkerStopped, "resume stops again", log);
	Check(Worker({"resume", stopped.string()}, &log) == WorkerFinished, "resume finishes", log);
	const auto x = Sealed(stopped), y = Sealed(reference);
	Check(x.size() > 1 && x == y, "worker stop and resume equals the uninterrupted bake byte for byte");
	// The in-process host publishes the same frames under the same key.
	InProcessHost host(Make());
	V job;
	Check(RISE::RISECBOR64::DecodeCanonical(ReadAll(reference/"rise-sim.job.cbor"), job, &error) && job.Find("parameters"), "job record", error);
	Check(host.Configure(*job.Find("parameters"), EmptySceneInputs(), error) && host.Start(error) && host.StepToIndex(1 << 20, error) &&
		host.Description().cache.key == disk.Description().key && Digests(*host.Snapshot()) == Digests(disk),
		"in-process and worker hosts publish identical frames", error);
}
} // namespace

int Run()
{
	std::string error;
	Check(RegisterLiquidSolver(error) && RegisterLiquidSolver(error), "registration is idempotent", error);
	const double t0 = Seconds();
	Description();
	Frames();
	Determinism();
	StopRestore(With(Small(), "particles", V::Bool(false)), "level set");
	StopRestore(Map(Small()), "with marker particles (the default)");
	MacroAndRollback();
	ViscosityAndSurfaceTension();
	AboveTheGates();
	WorkerHost(RISE::TestSupport::ScratchRunDir("rise_liquid_solver_", "worker"));
	std::printf("%s (%d failures, %.1f s)\n", failures ? "FAILED" : "PASSED", failures, Seconds() - t0);
	return failures ? 1 : 0;
}

} // namespace Suite_LiquidSolverTest

// ============================================================================
//  Sub-suite: LiquidSourceTest (from LiquidSourceTest.cpp)
// ============================================================================
namespace Suite_LiquidSourceTest {
// liquid.mac: inflow sources and drains (simulation M9, src/Library/Parsers/README.md; preview).
//
//   A  volume accounting: a nozzle (cylinder, 1 m/s) over a pool, with a drain; the volume each adds or
//      removes, measured as the volume correction measures the liquid, against the nominal flux
//      (exit area x speed x time, plus the region's first fill), and the liquid's volume against the
//      correction's target (initial + added - drained); a ramped schedule; a box source
//   B  a downward jet: its front against free fall from the nozzle at the exit speed, and the exit speed
//      (the face velocity just below the nozzle); a horizontal jet's centreline against the parabola
//   C  rain (drops): the drops released against the count the window and period give, every drop's
//      volume accounted for
//   D  with a rigid body (a floating box in a basin filled by a source rises with the level) and with a
//      held sheet (rain on a prescribed sheet: nothing below it)
//   E  the solver: determinism across thread counts (1, 3), a checkpoint in the middle of the window
//      restored equals the uninterrupted run, effective parameters without sources are unchanged
//      (an empty `sources` list is the absent one; the configuration's key does not move), refusals,
//      the chunk syntax
// Measurement knobs (not used by the suite): LST_CELLS=<n> runs A at n cells, LST_SCALE=<k> runs B's downward jet
// at k times its resolution; `LiquidSourceTest <A|B|C|D|E>` runs one case.


namespace {
using namespace RISE::Simulation;
using namespace RISE::Simulation::Liquid;
using V = RISE::RISECBOR64::Value;
int failures = 0;
constexpr double Pi = 3.14159265358979323846;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

Shape Fill(double height)
{
	Shape s;
	s.type = Shape::Type::Plane;
	s.point = {{0, height, 0}};
	s.axis = {{0, 1, 0}};
	return s;
}

LiquidSetup Tank(int nx, int ny, int nz, double h, const V3& origin)
{
	LiquidSetup s;
	s.grid.n = {{nx, ny, nz}};
	s.grid.h = h;
	s.grid.origin = origin;
	return s;
}

LiquidSource Nozzle(const char* name, const V3& centre, const V3& axis, double r, double length, double speed, double start, double end)
{
	LiquidSource s;
	s.name = name;
	s.type = LiquidSource::Type::Cylinder;
	s.center = centre;
	s.axis = axis;
	s.direction = axis;
	s.radius = r;
	s.height = length;
	s.speed = speed;
	s.start = start;
	s.end = end;
	return s;
}

SolverOptions Options()
{
	SolverOptions o;
	return o;
}

// ---------------------------------------------------------------- A

void Accounting()
{
	std::printf("A: volume accounting\n");
	std::string error;
	// 0.3 m box, 24 cells (1.25 cm); a 2 cm layer; a nozzle of radius 2.5 cm (2 cells), 3 cm long, 1 m/s
	// down for 0.3 s; a drain in a corner from 0.2 s.
	const int cells = std::getenv("LST_CELLS") ? std::atoi(std::getenv("LST_CELLS")) : 24;
	const double h = 0.3/cells;
	for (int variant = 0; variant < 3; ++variant) {
		LiquidSetup s = Tank(cells, cells, cells, h, {{-0.15, 0, -0.15}});
		s.liquid.push_back(Fill(0.02));
		LiquidSource n = Nozzle("nozzle", {{0, 0.25, 0}}, {{0, -1, 0}}, 0.025, 0.03, 1.0, 0.0, 0.3);
		if (variant == 1) n.schedule = {0.0, 0.0, 0.1, 1.0, 0.2, 1.0, 0.3, 0.5};   // ramp up, hold, ease
		if (variant == 2) {
			// A box source (5 x 3 x 5 cm, turned 0.3 rad about y), 0.6 m/s down, from 0.05 s.
			n = LiquidSource();
			n.name = "box";
			n.type = LiquidSource::Type::Box;
			n.center = {{0.0, 0.24, 0.0}};
			n.half = {{0.025, 0.015, 0.025}};
			const double c = std::cos(0.3), sn = std::sin(0.3);
			n.R = {{c, 0, sn, 0, 1, 0, -sn, 0, c}};
			n.direction = {{0, -1, 0}};
			n.speed = 0.6;
			n.start = 0.05;
			n.end = 0.3;
		}
		s.sources.push_back(n);
		LiquidSource d;
		d.name = "drain";
		d.kind = LiquidSource::Kind::Drain;
		d.type = LiquidSource::Type::Box;
		d.center = {{0.12, 0.01, 0.12}};
		d.half = {{0.03, 0.03, 0.03}};
		d.start = 0.2;
		s.sources.push_back(d);
		SolverOptions o = Options();
		if (variant > 0) o.particles = false;   // time: variant 0 has the marker particles
		LiquidModel m;
		if (!m.Initialize(s, o, 8, error)) { Check(false, "accounting model", error); return; }
		const double V0 = m.Volume(), T = 0.4;
		const double t0 = Seconds();
		double worst = 0, fill = -1, tFill = 0;
		if (!m.Run(T, 1.0/60, [&](double t, const StepStats&) {
			if (fill < 0 && m.sourceVolume[0] > 0) { fill = m.sourceVolume[0]; tFill = t; }
			const double expect = V0 + m.sourceVolume[0] - m.sourceVolume[1];
			worst = std::max(worst, std::fabs(m.TargetVolume() - expect)/expect);
		}, error)) { Check(false, "accounting run", error); return; }
		const LiquidSource& src = m.Setup().sources[0];
		const double added = m.sourceVolume[0], flux = src.Nominal(0, T) - src.Nominal(0, tFill), region = src.RegionVolume();
		const double drained = m.sourceVolume[1], measured = m.sourceMeasured[0];
		const double vol = m.Volume(), target = m.TargetVolume();
		std::printf("  %s: added %.4f L = first fill %.4f L (the region %.4f L) + nominal flux %.4f L (exit area x speed x the factor "
			"from %.4f s); the level set's refills %.4f L (%+.1f%% of the added); drained %.4f L; liquid %.4f L, target %.4f L (initial "
			"%.4f + added - drained: off by %.1e); %d steps, %.1f s\n",
			variant == 0 ? "nozzle" : variant == 1 ? "nozzle, ramped" : "box, turned", 1000*added, 1000*fill, 1000*region, 1000*flux, tFill,
			1000*measured, 100*(measured/added - 1), 1000*drained, 1000*vol, 1000*target, 1000*V0, worst, int(m.steps), Seconds() - t0);
		Check(std::fabs(added - (fill + flux)) < 1e-9*added, "the volume added is the first fill plus the nominal flux");
		Check(std::fabs(fill/region - 1) < 0.15, "the first fill is the region's volume (15%: the smoothed measure of a region of a few cells)");
		Check(worst < 1e-12, "the correction's target is the initial volume plus every source's less every drain's");
		Check(drained > 0, "the drain removes liquid");
		Check(std::fabs(vol - target)/target < 0.02, "the liquid's volume follows the target (2%)");
	}
}

// ---------------------------------------------------------------- B

// The lowest liquid point on the column through (x, z) below y0: the zero crossing below the last liquid cell
// of the run of liquid cells that starts at the nozzle.
double Front(const LiquidModel& m, double x, double z, double y0)
{
	const Grid& g = m.GridSpec();
	const int i = int(std::floor((x - g.origin[0])/g.h)), k = int(std::floor((z - g.origin[2])/g.h));
	int j = int(std::floor((y0 - g.origin[1])/g.h));
	while (j > 0 && m.phi[g.C(i, j - 1, k)] < 0) --j;
	if (j == 0) return g.origin[1];
	const double a = m.phi[g.C(i, j, k)], b = m.phi[g.C(i, j - 1, k)];
	return g.CellCentre(i, j, k)[1] - g.h*a/(a - b);
}

// The liquid's cross-section area in the horizontal slice of cells around height y (sharp fill clamp(1/2 - phi/h)).
double SliceArea(const LiquidModel& m, double y)
{
	const Grid& g = m.GridSpec();
	const int j = int(std::floor((y - g.origin[1])/g.h));
	double a = 0;
	for (int k = 0; k < g.n[2]; ++k) for (int i = 0; i < g.n[0]; ++i)
		a += std::min(1.0, std::max(0.0, 0.5 - m.phi[g.C(i, j, k)]/g.h))*g.h*g.h;
	return a;
}

void Jets()
{
	std::printf("B: jets\n");
	std::string error;
	const double g = 9.81;
	{
		// A downward jet: 0.2 x 0.5 x 0.2 m at 40 cells along y (1.25 cm), nozzle radius 3 cm (2.4 cells), 6 cm long,
		// its exit at y = 0.43 m, 1 m/s; after 0.16 s the axis's velocity, the jet's radius and its front.
		const int scale = std::getenv("LST_SCALE") ? std::atoi(std::getenv("LST_SCALE")) : 1;
		const double h = 0.0125/scale;
		LiquidSetup s = Tank(16*scale, 40*scale, 16*scale, h, {{-0.1, 0, -0.1}});
		s.sources.push_back(Nozzle("nozzle", {{0, 0.46, 0}}, {{0, -1, 0}}, 0.03, 0.06, 1.0, 0.0, 1.0));
		LiquidModel m;
		if (!m.Initialize(s, Options(), 8, error)) { Check(false, "jet model", error); return; }
		const double exit = 0.43, v0 = 1.0, r0 = 0.03, T = 0.16;
		if (!m.Run(T, 1.0/60, nullptr, error)) { Check(false, "jet run", error); return; }
		const Grid& gr = m.GridSpec();
		const int ia = 8*scale, ka = 8*scale;   // the column beside the axis (its centre 0.9 cm off it at scale 1)
		const double front = Front(m, 0.0, 0.0, exit), fall = exit - v0*T - 0.5*g*T*T;
		std::printf("  downward jet at 1 m/s, t = %.2f s: depth below the exit (m), axis speed (m/s), free fall (m/s), radius (m), "
			"continuity r0 sqrt(v0 / v) (m)\n", T);
		double worstSpeed = 0, worstRadius = 0;
		for (double depth : {0.005, 0.03, 0.06, 0.1, 0.15}) {
			const double y = exit - depth;
			const int j = int(std::lround((y - gr.origin[1])/h));
			const double speed = -m.u.u[1][gr.F(1, ia, j, ka)], ff = std::sqrt(v0*v0 + 2*g*(exit - (gr.origin[1] + j*h)));
			const double radius = std::sqrt(SliceArea(m, y)/Pi), cont = r0*std::sqrt(v0/ff);
			std::printf("    %.3f  %.4f  %.4f  %.4f  %.4f\n", depth, speed, ff, radius, cont);
			worstSpeed = std::max(worstSpeed, std::fabs(speed/ff - 1));
			if (depth >= 0.03) worstRadius = std::max(worstRadius, std::fabs(radius - cont)/h);
		}
		std::printf("    front %.4f m (free fall of the first liquid %.4f m; the tip of a jet thinning to %.1f cells erodes)\n", front, fall,
			r0*std::sqrt(v0/(v0 + g*T))/h);
		Check(worstSpeed < 0.06, "the jet leaves at its speed and falls freely below the nozzle (axis speed within 6% of free fall)");
		Check(worstRadius < 0.5, "the jet thins as continuity demands (radius within half a cell)");
		Check(front < exit - 0.7*(exit - fall), "the jet's front has fallen at least 70% of the free-fall distance");
	}
	{
		// A horizontal jet: 0.5 x 0.3 x 0.12 m at 40 cells along x (1.25 cm), nozzle radius 3.5 cm (2.8 cells) along +x at 0.8 m/s,
		// its exit at x = -0.2 m, y = 0.25 m; at 0.3 s the jet's centre height against the parabola, above the floor's splash.
		const double h = 0.0125;
		LiquidSetup s = Tank(40, 24, 10, h, {{-0.25, 0, -0.06}});
		s.sources.push_back(Nozzle("nozzle", {{-0.225, 0.25, 0}}, {{1, 0, 0}}, 0.035, 0.05, 0.8, 0.0, 1.0));
		LiquidModel m;
		if (!m.Initialize(s, Options(), 8, error)) { Check(false, "horizontal jet model", error); return; }
		if (!m.Run(0.3, 1.0/60, nullptr, error)) { Check(false, "horizontal jet run", error); return; }
		const Grid& gr = m.GridSpec();
		std::printf("  horizontal jet at 0.8 m/s, t = 0.3 s: x (m), centre height (m), parabola (m)\n");
		double worst = 0;
		for (double x : {-0.17, -0.14, -0.11, -0.08}) {
			const int i = int(std::floor((x - gr.origin[0])/gr.h)), k = 4;
			double sum = 0, w = 0;
			for (int j = 0; j < gr.n[1]; ++j) {
				const double y = gr.CellCentre(i, j, k)[1];
				if (y < 0.05) continue;   // the floor's splash
				const double f = std::min(1.0, std::max(0.0, 0.5 - m.phi[gr.C(i, j, k)]/gr.h));
				sum += f*y;
				w += f;
			}
			const double xc = gr.CellCentre(i, 0, k)[0], expect = 0.25 - 0.5*g*std::pow((xc + 0.2)/0.8, 2);
			const double y = w > 0 ? sum/w : 0;
			std::printf("    %.4f  %.4f  %.4f  (%+.2f cells)\n", xc, y, expect, (y - expect)/h);
			worst = std::max(worst, std::fabs(y - expect)/h);
		}
		Check(worst < 1.5, "the horizontal jet follows the free-fall parabola (1.5 cells)");
	}
}

// ---------------------------------------------------------------- C

void Rain()
{
	std::printf("C: rain\n");
	std::string error;
	const double h = 0.3/24;
	LiquidSetup s = Tank(24, 24, 24, h, {{-0.15, 0, -0.15}});
	s.liquid.push_back(Fill(0.02));
	LiquidSource r;
	r.name = "rain";
	r.type = LiquidSource::Type::Box;
	r.center = {{0, 0.27, 0}};
	r.half = {{0.12, 0.02, 0.12}};
	r.direction = {{0, -1, 0}};
	r.speed = 1.5;
	r.dropsX = r.dropsZ = 4;
	r.dropRadius = 0.025;   // 2 cells
	r.dropPeriod = 0.1;
	r.end = 0.3;
	s.sources.push_back(r);
	SolverOptions o = Options();
	o.particles = false;
	LiquidModel m;
	if (!m.Initialize(s, o, 8, error)) { Check(false, "rain model", error); return; }
	const double V0 = m.Volume();
	std::size_t released = 0;
	double first = 1e300;
	if (!m.Run(0.4, 1.0/60, [&](double, const StepStats&) {
		released += m.stepDrops_.size();
		for (const auto& d : m.stepDrops_) first = std::min(first, d.time);
	}, error)) { Check(false, "rain run", error); return; }
	std::vector<std::pair<V3, double>> all;
	m.Setup().sources[0].DropsIn(0, 0, 1, all);
	const double drop = 4.0/3.0*Pi*r.dropRadius*r.dropRadius*r.dropRadius;
	std::printf("  %zu drops released (the window gives %zu: 16 columns x 3 periods), first at %.4f s; added %.4f L (the drops' volume "
		"%.4f L), the level set's fills %.4f L (%+.1f%%: drops of 2 cells); liquid %.4f L, target %.4f L (initial %.4f)\n", released,
		all.size(), first, 1000*m.sourceVolume[0], 1000*released*drop, 1000*m.sourceMeasured[0], 100*(m.sourceMeasured[0]/(released*drop) - 1),
		1000*m.Volume(), 1000*m.TargetVolume(), 1000*V0);
	Check(released == 48 && all.size() == 48, "every column releases one drop per period within the window");
	Check(std::fabs(m.sourceVolume[0] - released*drop) < 1e-12, "the target gains each drop's volume");
	Check(std::fabs(m.sourceMeasured[0]/(released*drop) - 1) < 0.3, "each drop's fill is about its volume (30%: a drop of 2 cells)");
	Check(std::fabs(m.TargetVolume() - V0 - m.sourceVolume[0]) < 1e-12, "the drops' volume is in the correction's target");
}

// ---------------------------------------------------------------- D

// A flat sheet through `centre` spanned by u and w (half sizes su, sw), nu x nw vertices, implicitly coupled with a lumped
// mass sigma (kg/m^2), every vertex held (LiquidSheetViscosityTest's MakeSheet).
LiquidSheet HeldSheet(const V3& centre, const V3& u, const V3& w, double su, double sw, int nu, int nw, double sigma)
{
	LiquidSheet sh;
	sh.name = "sheet";
	sh.motion = LiquidSheet::Motion::Port;
	sh.implicit = true;
	sh.topology = "test";
	for (int j = 0; j < nw; ++j) for (int i = 0; i < nu; ++i) {
		const double a = -su + 2*su*i/(nu - 1), b = -sw + 2*sw*j/(nw - 1);
		for (int k = 0; k < 3; ++k) {
			sh.x.push_back(centre[std::size_t(k)] + a*u[std::size_t(k)] + b*w[std::size_t(k)]);
			sh.v.push_back(0.0);
		}
	}
	for (int j = 0; j + 1 < nw; ++j) for (int i = 0; i + 1 < nu; ++i) {
		const std::uint32_t p = std::uint32_t(i + nu*j), q = p + 1, r = p + std::uint32_t(nu) + 1, t = p + std::uint32_t(nu);
		for (std::uint32_t k : {p, q, r, p, r, t}) sh.triangles.push_back(k);
	}
	const std::size_t n = sh.x.size()/3;
	sh.dyn.mass.assign(n, sigma*4*su*sw/double(n));
	sh.dyn.fixed.assign(n, 1);
	sh.dyn.force.assign(3*n, 0.0);
	sh.dyn.x0 = sh.x;
	sh.dyn.xe = sh.x;
	return sh;
}

void WithBodyAndSheet()
{
	std::printf("D: with a body and a sheet\n");
	std::string error;
	{
		// A light box (500 kg/m^3, 7.5 cm) floating at rest in 7.5 cm of water (24 cells, 1.25 cm); a nozzle (radius 3 cm)
		// fills the basin at 1.7 L/s for 0.6 s: the box rises with the level.
		const double h = 0.3/24;
		LiquidSetup s = Tank(24, 24, 24, h, {{-0.15, 0, -0.15}});
		s.liquid.push_back(Fill(0.075));
		LiquidBody b;
		b.name = "float";
		b.shape.type = BodyShape::Type::Box;
		b.shape.size = {{0.075, 0.075, 0.075}};
		b.motion = BodyMotion::Dynamic;
		const double mass = 500*b.shape.Volume();
		b.state.mass = mass;
		b.state.moments = b.shape.Moments(mass);
		b.state.x = {{0.06, 0.075, 0.0}};   // its draft at rest: half its height
		b.state.q = {{1, 0, 0, 0}};
		b.free = {{false, true, false, false}};
		b.x0 = b.state.x;
		b.q0 = b.state.q;
		b.externalForce = {{0, -9.81*mass, 0}};
		s.bodies.push_back(b);
		s.sources.push_back(Nozzle("nozzle", {{-0.08, 0.25, -0.08}}, {{0, -1, 0}}, 0.03, 0.04, 0.6, 0.1, 0.7));
		SolverOptions o = Options();
		o.particles = false;
		LiquidModel m;
		if (!m.Initialize(s, o, 8, error)) { Check(false, "float model", error); return; }
		if (!m.Run(0.1, 1.0/60, nullptr, error)) { Check(false, "float settle", error); return; }
		const double y0 = m.bodies[0].state.x[1];
		if (!m.Run(0.8, 1.0/60, nullptr, error)) { Check(false, "float run", error); return; }
		const double y1 = m.bodies[0].state.x[1];
		const double rise = m.sourceVolume[0]/(0.3*0.3 - 0.075*0.075);
		std::printf("  the float's centre %.4f m -> %.4f m (%+.1f mm); the level rises by the added %.3f L over the open basin: %.1f mm\n",
			y0, y1, 1000*(y1 - y0), 1000*m.sourceVolume[0], 1000*rise);
		Check(std::fabs((y1 - y0)/rise - 1) < 0.3, "the float rises with the level the source adds (30%)");
	}
	{
		// Rain on a held, implicitly coupled sheet across the box at 0.1234 m: nothing passes it.
		const double h = 0.3/32;
		LiquidSetup s = Tank(32, 32, 32, h, {{-0.15, 0, -0.15}});
		s.sheets.push_back(HeldSheet({{0, 0.1234, 0}}, {{1, 0, 0}}, {{0, 0, 1}}, 0.16, 0.16, 17, 17, 0.5));
		LiquidSource r;
		r.name = "rain";
		r.type = LiquidSource::Type::Box;
		r.center = {{0, 0.25, 0}};
		r.half = {{0.12, 0.02, 0.12}};
		r.speed = 1.0;
		r.dropsX = r.dropsZ = 4;
		r.dropRadius = 0.014;
		r.dropPeriod = 0.08;
		r.end = 0.25;
		s.sources.push_back(r);
		SolverOptions o = Options();
		o.particles = false;
		LiquidModel m;
		if (!m.Initialize(s, o, 8, error)) { Check(false, "awning model", error); return; }
		m.ResetSheetDynamics();
		if (!m.Run(0.45, 1.0/60, nullptr, error)) { Check(false, "awning run", error); return; }
		const Grid& g = m.GridSpec();
		double below = 0, above = 0;
		for (int k = 0; k < g.n[2]; ++k) for (int j = 0; j < g.n[1]; ++j) for (int i = 0; i < g.n[0]; ++i) {
			const double f = std::min(1.0, std::max(0.0, 0.5 - m.phi[g.C(i, j, k)]/g.h))*g.h*g.h*g.h;
			(g.CellCentre(i, j, k)[1] < 0.1234 - g.h ? below : above) += f;
		}
		std::printf("  rain on a held sheet: %zu drops, added %.4f L; above the sheet %.4f L, more than a cell below it %.4f L\n",
			std::size_t(m.sourceVolume[0]/(4.0/3.0*Pi*std::pow(r.dropRadius, 3)) + 0.5), 1000*m.sourceVolume[0], 1000*above, 1000*below);
		Check(m.sourceVolume[0] > 0 && below < 0.01*m.sourceVolume[0], "rain stays on a held sheet (1% below it)");
	}
}

// ---------------------------------------------------------------- E

std::unique_ptr<ISimulationSolver> Make()
{
	std::string error;
	Check(RegisterLiquidSolver(error), "register", error);
	auto s = CreateSolver(LiquidSolverId, error);
	Check(s != nullptr, "create", error);
	return s;
}
V Vec(double a, double b, double c) { return V::ArrayValue({V::Float(a), V::Float(b), V::Float(c)}); }

class DigestSink final : public IFrameSink {
public:
	std::map<std::pair<std::int64_t,std::string>,std::string> digests;
	bool Publish(std::int64_t i, const std::string& o, double, std::shared_ptr<const Bytes> p, const Bytes&, std::string&) override {
		digests[{i, o}] = RISE::RISECBOR64::SHA256Hex(*p);
		return true;
	}
};
class DetailProgress final : public IProgress {
public:
	std::string last;
	bool Report(double, double, const std::string& detail) override { last = detail; return true; }
};

V::Members Pool()
{
	return {{"frames", V::Unsigned(10)}, {"frame_rate", V::Float(30)}, {"domain_min", Vec(-0.1, 0, -0.1)}, {"domain_size", Vec(0.2, 0.25, 0.2)},
		{"resolution", V::Unsigned(20)}, {"liquid", V::ArrayValue({V::MapValue({{"type", V::String("fill")}, {"height", V::Float(0.03)}})})}};
}
V Sources()
{
	return V::ArrayValue({V::MapValue({{"name", V::String("nozzle")}, {"shape", V::String("cylinder")}, {"center", Vec(0.02, 0.2, 0)},
		{"axis", Vec(0.3, -1, 0)}, {"radius", V::Float(0.025)}, {"height", V::Float(0.03)}, {"speed", V::Float(0.8)}, {"start", V::Float(0.05)},
		{"end", V::Float(0.25)}, {"schedule", V::ArrayValue({V::Float(0.05), V::Float(0.2), V::Float(0.15), V::Float(1)})}}),
		V::MapValue({{"name", V::String("rain")}, {"shape", V::String("box")}, {"center", Vec(0, 0.22, 0)}, {"size", Vec(0.16, 0.03, 0.16)},
		{"speed", V::Float(1)}, {"drops", V::ArrayValue({V::Unsigned(3), V::Unsigned(3), V::Float(0.012), V::Float(0.1)})}})});
}

bool Bake(const V& params, unsigned threads, DigestSink& sink, std::string& detail, std::string& error, int stopAfter = -1,
	Bytes* checkpoint = nullptr)
{
	auto s = Make();
	V::Members m = params.GetMap();
	m.emplace_back("threads", V::Unsigned(threads));
	SolverDescription d;
	if (!s->Configure(V::MapValue(m), EmptySceneInputs(), d, error) || !s->Start(error)) return false;
	DetailProgress progress;
	AdvanceResult r;
	for (int k = 0; k < 1000; ++k) {
		if (k == stopAfter && checkpoint) {
			if (!s->Checkpoint(*checkpoint, error)) return false;
			auto t = Make();
			SolverDescription d2;
			if (!t->Configure(V::MapValue(m), EmptySceneInputs(), d2, error) || !t->Restore(*checkpoint, error)) return false;
			s = std::move(t);
		}
		if (!s->Advance(AdvanceRequest{}, sink, nullptr, &progress, r, error)) return false;
		if (r.status == AdvanceResult::Status::Finished) { detail = progress.last; return true; }
	}
	error = "did not finish";
	return false;
}

void SolverLevel()
{
	std::printf("E: the solver\n");
	std::string error;
	V::Members base = Pool();
	V::Members with = base;
	with.emplace_back("sources", Sources());
	with.emplace_back("drains", V::ArrayValue({V::MapValue({{"name", V::String("plug")}, {"shape", V::String("box")},
		{"center", Vec(0.08, 0.01, 0.08)}, {"size", Vec(0.03, 0.03, 0.03)}, {"start", V::Float(0.1)}})}));
	DigestSink one, three, resumed;
	std::string detail, d3, dr;
	Check(Bake(V::MapValue(with), 1, one, detail, error), "bake with sources (1 thread)", error);
	Check(Bake(V::MapValue(with), 3, three, d3, error), "bake with sources (3 threads)", error);
	Bytes cp;
	Check(Bake(V::MapValue(with), 3, resumed, dr, error, 4, &cp), "bake with sources, restored from a checkpoint at frame 4", error);
	std::printf("  %zu frames; 1 and 3 threads %s; checkpoint at frame 4 restored %s\n  detail: %s\n", one.digests.size(),
		one.digests == three.digests ? "identical" : "DIFFER", one.digests == resumed.digests ? "identical" : "DIFFERS", detail.c_str());
	Check(!one.digests.empty() && one.digests == three.digests, "frames do not depend on the thread count");
	Check(one.digests == resumed.digests, "a checkpoint restored in the window continues the uninterrupted run");
	Check(detail.find("source nozzle added") != std::string::npos && detail.find("drain plug removed") != std::string::npos &&
		detail.find("liquid volume") != std::string::npos, "the progress detail reports the volumes");
	{
		// Without sources: no new member in the effective parameters, an empty list is the absent one.
		auto s = Make();
		SolverDescription a, b;
		V::Members empty = base;
		empty.emplace_back("sources", V::ArrayValue({}));
		empty.emplace_back("drains", V::ArrayValue({}));
		Check(s->Configure(V::MapValue(base), EmptySceneInputs(), a, error), "configure without sources", error);
		Check(s->Configure(V::MapValue(empty), EmptySceneInputs(), b, error), "configure with empty lists", error);
		Bytes ea, eb;
		RISE::RISECBOR64::Encode(a.effectiveParameters, ea, nullptr);
		RISE::RISECBOR64::Encode(b.effectiveParameters, eb, nullptr);
		Check(ea == eb && !a.effectiveParameters.Find("sources") && !a.effectiveParameters.Find("drains"),
			"without sources the effective parameters are unchanged");
		Check(a.version == "m7m.1", "the solver version is unchanged (m7m.1)", a.version);
		// The effective parameters of this configuration at 9f746162e (m7m.1), pinned.
		const std::string digest = RISE::RISECBOR64::SHA256Hex(ea);
		std::printf("  without sources: effective parameters %s, version %s\n", digest.substr(0, 16).c_str(), a.version.c_str());
		Check(digest == "12556605ea4151538682c92f1438cb550257024465e3070c5c6f6c634bc5d143", "the effective parameters of a configuration without sources are those of 9f746162e", digest);
		SolverDescription c;
		Check(s->Configure(V::MapValue(with), EmptySceneInputs(), c, error), "configure with sources", error);
		Check(c.capabilities.fidelityLimit.find("sources") != std::string::npos || c.evidence.fidelity == "preview", "sources are preview");
		bool condition = false;
		for (const auto& e : c.evidence.conditions) if (e.first == "sources") condition = true;
		Check(condition, "an evidence condition names the sources");
	}
	{
		// Refusals.
		auto s = Make();
		SolverDescription d;
		auto refused = [&](V item, const char* key, const char* what) {
			V::Members m = Pool();
			m.emplace_back(key, V::ArrayValue({item}));
			std::string e;
			Check(!s->Configure(V::MapValue(m), EmptySceneInputs(), d, e), what);
		};
		refused(V::MapValue({{"name", V::String("d")}, {"shape", V::String("box")}, {"speed", V::Float(1)}}), "drains", "a drain with a speed is refused");
		refused(V::MapValue({{"name", V::String("s")}, {"shape", V::String("sphere")}, {"drops", V::ArrayValue({V::Unsigned(2), V::Unsigned(2), V::Float(0.01), V::Float(0.1)})}}),
			"sources", "drops on a sphere are refused");
		refused(V::MapValue({{"name", V::String("s")}, {"shape", V::String("box")}, {"schedule", V::ArrayValue({V::Float(0.2), V::Float(1), V::Float(0.1), V::Float(1)})}}),
			"sources", "a schedule whose times do not increase is refused");
		refused(V::MapValue({{"name", V::String("s")}, {"shape", V::String("box")}, {"start", V::Float(1)}, {"end", V::Float(0.5)}}), "sources",
			"a window that ends before it starts is refused");
		refused(V::MapValue({{"shape", V::String("box")}}), "sources", "a source without a name is refused");
		V::Members two = Pool();
		two.emplace_back("sources", V::ArrayValue({V::MapValue({{"name", V::String("a")}}), V::MapValue({{"name", V::String("a")}})}));
		std::string e;
		Check(!s->Configure(V::MapValue(two), EmptySceneInputs(), d, e), "duplicate source names are refused");
	}
	{
		// The chunk syntax.
		const ParameterSchema& schema = LiquidParameterSchema();
		SchemaFieldValues values;
		values["source"] = {"tap cylinder 0 0.3 0 0 -1 0 0.02 0.04 speed 0.6 start 0.1 end 2 schedule 0 0 0.5 1",
			"cloud box 0 0.5 0 0.4 0.04 0.3 orientation 1 0 0 0 direction 0 -1 0.1 speed 2 drops 8 6 0.01 0.25"};
		values["drain"] = {"plug sphere 0.1 0 0.1 0.03 start 1"};
		SchemaTranslation out;
		Check(schema.translate(values, out, error), "translate sources", error);
		const V* src = nullptr;
		const V* drn = nullptr;
		for (const auto& p : out.parameters) { if (p.first == "sources") src = &p.second; if (p.first == "drains") drn = &p.second; }
		Check(src && src->GetArray().size() == 2 && drn && drn->GetArray().size() == 1, "the chunk's sources and drains");
		if (src && src->GetArray().size() == 2) {
			const V& tap = src->GetArray()[0];
			Check(tap.Find("schedule") && tap.Find("schedule")->GetArray().size() == 4 && tap.Find("height") && tap.Find("axis"), "a nozzle's fields");
			const V& cloud = src->GetArray()[1];
			Check(cloud.Find("drops") && cloud.Find("orientation") && cloud.Find("direction"), "rain's fields");
		}
		SchemaFieldValues bad;
		bad["drain"] = {"plug box 0 0 0 0.1 0.1 0.1 speed 2"};
		SchemaTranslation o2;
		std::string e;
		Check(!schema.translate(bad, o2, e), "a drain's speed is refused by the chunk syntax");
		V::Members m = Pool();
		for (const auto& p : out.parameters) m.emplace_back(p.first, p.second);
		auto s = Make();
		SolverDescription d;
		Check(s->Configure(V::MapValue(m), EmptySceneInputs(), d, error), "the chunk's sources configure", error);
	}
}
}

// ---------------------------------------------------------------- F

// The scratch pool (LiquidGrid.h): a taken array holds exactly what was asked for.  A model whose pool's
// free arrays are filled with NaN (doubles, points) and 0xA5 bytes (bytes, integers) before every step, and
// which is given spare poisoned arrays of other sizes, computes the bytes of a fresh model, over rain whose
// particle count and liquid region (the multigrid's active cells) change from step to step.
void ScratchPoison()
{
	std::printf("F: scratch pool poisoned between steps\n");
	std::string error;
	const double h = 0.3/20;
	LiquidSetup s = Tank(20, 20, 20, h, {{-0.15, 0, -0.15}});
	s.liquid.push_back(Fill(0.03));
	LiquidSource r;
	r.name = "rain";
	r.type = LiquidSource::Type::Box;
	r.center = {{0, 0.25, 0}};
	r.half = {{0.1, 0.02, 0.1}};
	r.direction = {{0, -1, 0}};
	r.speed = 1.5;
	r.dropsX = r.dropsZ = 3;
	r.dropRadius = 0.03;
	r.dropPeriod = 0.05;
	r.end = 0.25;
	s.sources.push_back(r);
	LiquidModel fresh, poisoned;
	if (!fresh.Initialize(s, Options(), 4, error) || !poisoned.Initialize(s, Options(), 4, error)) { Check(false, "scratch models", error); return; }
	const double nan = std::numeric_limits<double>::quiet_NaN();
	std::int32_t a5;
	std::memset(&a5, 0xA5, sizeof a5);
	auto poison = [&]() {
		Scratch& x = poisoned.ScratchForTests();
		x.doubles.Poison(nan);
		x.bytes.Poison(0xA5);
		x.ints.Poison(a5);
		x.points.Poison(V3{{nan, nan, nan}});
	};
	{
		// Spare arrays of other sizes, so the pool hands out arrays a fresh one would not have.
		Scratch& x = poisoned.ScratchForTests();
		for (std::size_t n : {std::size_t(7), std::size_t(1000), std::size_t(9261), std::size_t(30000), std::size_t(200000)}) {
			x.doubles.Give(std::vector<double>(n, nan));
			x.bytes.Give(std::vector<std::uint8_t>(n, 0xA5));
			x.ints.Give(std::vector<std::int32_t>(n, a5));
			x.points.Give(std::vector<V3>(n, V3{{nan, nan, nan}}));
		}
	}
	poison();
	std::vector<std::size_t> counts;
	const double T = 0.3;
	const bool ok = fresh.Run(T, 1.0/60, [&](double, const StepStats&) { counts.push_back(fresh.particles.Particles().size()); }, error) &&
		poisoned.Run(T, 1.0/60, [&](double, const StepStats&) { poison(); }, error);
	Check(ok, "scratch runs", error);
	if (!ok) return;
	auto same = [](const auto& x, const auto& y) {
		return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size()*sizeof(x[0])) == 0);
	};
	bool equal = fresh.steps == poisoned.steps && same(fresh.phi, poisoned.phi);
	for (int a = 0; a < 3; ++a) equal = equal && same(fresh.u.u[a], poisoned.u.u[a]);
	const auto& p = fresh.particles.Particles();
	const auto& q = poisoned.particles.Particles();
	equal = equal && p.size() == q.size();
	for (std::size_t k = 0; equal && k < p.size(); ++k)
		equal = std::memcmp(p[k].x.data(), q[k].x.data(), sizeof(V3)) == 0 && std::memcmp(&p[k].radius, &q[k].radius, sizeof(double)) == 0 &&
			std::memcmp(&p[k].sign, &q[k].sign, sizeof(double)) == 0 && p[k].id == q[k].id;
	std::size_t changes = 0;
	for (std::size_t k = 1; k < counts.size(); ++k) changes += counts[k] != counts[k - 1];
	const auto range = counts.empty() ? std::make_pair(std::size_t(0), std::size_t(0)) :
		std::make_pair(*std::min_element(counts.begin(), counts.end()), *std::max_element(counts.begin(), counts.end()));
	std::printf("  %llu steps; particles %zu to %zu, the count changed in %zu steps\n", (unsigned long long)fresh.steps,
		range.first, range.second, changes);
	Check(changes > 3, "the particle count changes from step to step");
	Check(equal, "a pool poisoned between steps gives the bytes of a fresh one (phi, velocity, particles)");
}

int Run(int argc, char** argv)
{
	const double t0 = Seconds();
	const std::string only = argc > 1 ? argv[1] : "";
	if (only.empty() || only == "A") Accounting();
	if (only.empty() || only == "B") Jets();
	if (only.empty() || only == "C") Rain();
	if (only.empty() || only == "D") WithBodyAndSheet();
	if (only.empty() || only == "E") SolverLevel();
	if (only.empty() || only == "F") ScratchPoison();
	std::printf("%s (%.1f s)\n", failures ? "FAILED" : "all passed", Seconds() - t0);
	return failures ? 1 : 0;
}

} // namespace Suite_LiquidSourceTest

// ============================================================================
//  Sub-suite: LiquidMeshBodyTest (from LiquidMeshBodyTest.cpp)
// ============================================================================
namespace Suite_LiquidMeshBodyTest {
// liquid.mac closed-mesh rigid bodies (simulation M7d part 2,
// docs/SIMULATION_SOLVER_CONTRACT.md section 3).
//
//   A  the mesh shape: volume, centroid and moments by the divergence theorem
//      against the analytic sphere (a tessellation's deficit), the distance
//      lattice against the sphere's exact distance, the body frame
//   B  refusals: an open mesh, an inward (inverted) mesh, through the shape
//      builder and through Configure, with a clear error
//   C  validation: a tessellated sphere reproduces the analytic sphere's added
//      mass (impulsive start in a concentric container) and Archimedes
//      equilibrium at density ratios 0.1, 0.5 and 0.9 within the shape's
//      discretisation (1.25 x the observed difference at 32 cells; the
//      difference shrinks at 48 cells under --extended)
//   D  the solver: an inline mesh body configures and round-trips its
//      effective parameters; the body's centre of mass is position + R c;
//      1 and 8 threads publish identical bytes; the chunk field body_object
//      translates to a scene-input mesh body
//   E  a liquid port body following rigid.bodies' mesh body (the same mesh):
//      the two solvers agree on the body frame (the initial pose check
//      passes) and the owned exchange runs


namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
constexpr double Pi = 3.14159265358979323846;
int failures = 0;
bool extended = false;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
V Vec(double a, double b, double c) { return V::ArrayValue({V::Float(a), V::Float(b), V::Float(c)}); }

std::unique_ptr<ISimulationSolver> Make(const char* id)
{
	std::string error;
	auto s = CreateSolver(id, error);
	Check(s != nullptr, std::string("create ") + id, error);
	return s;
}

class DigestSink final : public IFrameSink {
public:
	std::map<std::pair<std::int64_t,std::string>,std::string> digests;
	std::map<std::pair<std::int64_t,std::string>,std::shared_ptr<const Bytes>> payloads;
	bool Publish(std::int64_t i, const std::string& o, double, std::shared_ptr<const Bytes> p, const Bytes&, std::string&) override {
		digests[{i, o}] = RISE::RISECBOR64::SHA256Hex(*p);
		payloads[{i, o}] = p;
		return true;
	}
};

bool RunAll(ISimulationSolver& s, IFrameSink& sink, std::string& error)
{
	AdvanceResult r;
	for (int k = 0; k < 1000; ++k) {
		if (!s.Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error)) return false;
		if (r.status == AdvanceResult::Status::Finished) return true;
	}
	error = "did not finish";
	return false;
}

// An icosphere of radius R (vertices on the sphere), `sub` subdivisions, outward.
void Icosphere(int sub, double R, std::vector<double>& v, std::vector<std::uint32_t>& t)
{
	const double p = (1 + std::sqrt(5.0))/2;
	const double base[12][3] = {{-1, p, 0}, {1, p, 0}, {-1, -p, 0}, {1, -p, 0}, {0, -1, p}, {0, 1, p}, {0, -1, -p}, {0, 1, -p},
		{p, 0, -1}, {p, 0, 1}, {-p, 0, -1}, {-p, 0, 1}};
	std::vector<std::array<double,3>> P;
	for (const auto& b : base) { const double l = std::sqrt(b[0]*b[0] + b[1]*b[1] + b[2]*b[2]); P.push_back({{b[0]/l, b[1]/l, b[2]/l}}); }
	std::vector<std::array<std::uint32_t,3>> F = {{{0, 11, 5}}, {{0, 5, 1}}, {{0, 1, 7}}, {{0, 7, 10}}, {{0, 10, 11}}, {{1, 5, 9}}, {{5, 11, 4}},
		{{11, 10, 2}}, {{10, 7, 6}}, {{7, 1, 8}}, {{3, 9, 4}}, {{3, 4, 2}}, {{3, 2, 6}}, {{3, 6, 8}}, {{3, 8, 9}}, {{4, 9, 5}}, {{2, 4, 11}},
		{{6, 2, 10}}, {{8, 6, 7}}, {{9, 8, 1}}};
	for (int s = 0; s < sub; ++s) {
		std::map<std::pair<std::uint32_t,std::uint32_t>, std::uint32_t> mid;
		auto M = [&](std::uint32_t a, std::uint32_t b) {
			const auto key = std::make_pair(std::min(a, b), std::max(a, b));
			const auto it = mid.find(key);
			if (it != mid.end()) return it->second;
			std::array<double,3> m{{P[a][0] + P[b][0], P[a][1] + P[b][1], P[a][2] + P[b][2]}};
			const double l = std::sqrt(m[0]*m[0] + m[1]*m[1] + m[2]*m[2]);
			for (double& c : m) c /= l;
			P.push_back(m);
			return mid[key] = std::uint32_t(P.size() - 1);
		};
		std::vector<std::array<std::uint32_t,3>> G;
		for (const auto& f : F) {
			const auto a = M(f[0], f[1]), b = M(f[1], f[2]), c = M(f[2], f[0]);
			G.push_back({{f[0], a, c}}); G.push_back({{f[1], b, a}}); G.push_back({{f[2], c, b}}); G.push_back({{a, b, c}});
		}
		F = G;
	}
	v.clear();
	t.clear();
	for (const auto& q : P) for (double c : q) v.push_back(R*c);
	for (const auto& f : F) for (auto k : f) t.push_back(k);
}

V MeshValue(const std::vector<double>& v, const std::vector<std::uint32_t>& t)
{
	V::Values vs, ts;
	for (double x : v) vs.push_back(V::Float(x));
	for (auto k : t) ts.push_back(V::Unsigned(k));
	return V::MapValue({{"vertices", V::ArrayValue(vs)}, {"triangles", V::ArrayValue(ts)}});
}

// ---------------------------------------------------------------- A, B

void Shape()
{
	using namespace Liquid;
	std::printf("A, B: shape and refusals\n");
	std::vector<double> v;
	std::vector<std::uint32_t> t;
	Icosphere(3, 0.15, v, t);
	BodyShape s;
	V3 c;
	Rigid::M3 axes;
	std::string error;
	const int n = 32;
	Check(MakeMeshShape(v, t, 0.5/n, 6.0/n, s, c, axes, error), "a closed icosphere builds", error);
	const double Vs = 4.0/3*Pi*0.15*0.15*0.15;
	// The inscribed polyhedron's volume deficit (exact by the divergence theorem): 0.86% for 1280 triangles.
	Check(s.Volume() < Vs && s.Volume()/Vs - 1 > -1e-2, "the mesh volume is the polyhedron's (below the sphere's by < 1%)", std::to_string(s.Volume()/Vs - 1));
	Check(std::sqrt(c[0]*c[0] + c[1]*c[1] + c[2]*c[2]) < 1e-12, "the centroid of the icosphere is its centre");
	const V3 I = s.Moments(1.0);
	for (int a = 0; a < 3; ++a) Check(std::fabs(I[std::size_t(a)]/(0.4*0.15*0.15) - 1) < 2e-2, "the moments are a sphere's within 2%", std::to_string(I[std::size_t(a)]/(0.4*0.0225) - 1));
	Check(std::fabs(s.SmallestExtent() - 0.3) < 1e-3 && std::fabs(s.BoundingRadius() - 0.15) < 1e-12, "extent and bounding radius");
	// The distance lattice near the surface against the sphere's (sagitta + trilinear error: 0.049 h observed).
	double worst = 0;
	for (int k = 0; k < 4000; ++k) {
		const V3 y{{(k % 13)/13.0*0.4 - 0.2, ((k*7) % 17)/17.0*0.4 - 0.2, ((k*11) % 19)/19.0*0.4 - 0.2}};
		const double r = std::sqrt(y[0]*y[0] + y[1]*y[1] + y[2]*y[2]);
		if (std::fabs(r - 0.15) < 0.1) worst = std::max(worst, std::fabs(s.Distance(y) - (r - 0.15)));
	}
	Check(worst < 0.0625/n, "the mesh distance is within 0.0625 h of the sphere's near the surface", std::to_string(worst*n) + " h");
	const double far = s.Distance({{1, 0, 0}});
	Check(far <= 0.85 + 1e-12 && far > 0.8, "beyond the lattice the distance is a lower bound of the true one (0.85)", std::to_string(far));
	// Refusals: open (one triangle removed), inverted.
	{
		std::vector<std::uint32_t> open(t.begin(), t.end() - 3);
		BodyShape o;
		Check(!MakeMeshShape(v, open, 0.5/n, 6.0/n, o, c, axes, error) && error.find("closed") != std::string::npos, "an open mesh is refused", error);
		std::vector<std::uint32_t> inv = t;
		for (std::size_t k = 0; k < inv.size(); k += 3) std::swap(inv[k + 1], inv[k + 2]);
		Check(!MakeMeshShape(v, inv, 0.5/n, 6.0/n, o, c, axes, error) && error.find("inward") != std::string::npos, "an inward mesh is refused", error);
		auto liquid = Make(LiquidSolverId);
		SolverDescription d;
		V::Members body{{"name", V::String("rock")}, {"shape", V::String("mesh")}};
		const V meshValue = MeshValue(v, open);
		for (const auto& m : meshValue.GetMap()) body.push_back(m);
		const V params = V::MapValue({{"frames", V::Unsigned(2)}, {"resolution", V::Unsigned(24)},
			{"bodies", V::ArrayValue({V::MapValue(body)})}});
		Check(!liquid->Configure(params, EmptySceneInputs(), d, error) && error.find("closed") != std::string::npos &&
			error.find("rock") != std::string::npos, "Configure refuses an open mesh body naming it", error);
	}
}

// ---------------------------------------------------------------- C

void Validation()
{
	using namespace Liquid;
	std::printf("C: tessellated sphere against the sphere\n");
	std::vector<double> v;
	std::vector<std::uint32_t> t;
	Icosphere(3, 0.15, v, t);
	Pool pool(8);
	SolverOptions o;
	struct Row { int n; double addedTol; double archTol[3]; };
	std::vector<Row> rows{{32, 9.0e-3, {5.1e-3, 4.6e-3, 1.04e-2}}};
	if (extended) rows.push_back({48, 5.5e-3, {3.5e-3, 2.1e-3, 3.0e-3}});
	for (const Row& row : rows) {
		const int n = row.n;
		BodyShape mesh;
		V3 c;
		Rigid::M3 axes;
		std::string error;
		Check(MakeMeshShape(v, t, 0.5/n, 6.0/n, mesh, c, axes, error), "mesh", error);
		const auto a = RunAddedMassImpulse(n, true, 0.15, 0.4, 0.37, o, &pool);
		const auto b = RunAddedMassImpulse(n, true, 0.15, 0.4, 0.37, o, &pool, &mesh);
		// Both against the potential-flow added mass of their own volume.
		const double diff = b.error - a.error;
		std::printf("  n %d: added mass error sphere %.3e mesh %.3e (difference %.3e, tolerance %.1e)\n", n, a.error, b.error, diff, row.addedTol);
		Check(std::fabs(diff) <= row.addedTol, "the mesh sphere's added mass is the sphere's within the tolerance", std::to_string(diff));
		const double ratios[3] = {0.1, 0.5, 0.9};
		for (int k = 0; k < 3; ++k) {
			const auto fa = RunFloatingStatics(n, true, ratios[k], 0.37, o, &pool);
			const auto fb = RunFloatingStatics(n, true, ratios[k], 0.37, o, &pool, &mesh);
			const double d = fb.offset - fa.offset;
			std::printf("  n %d ratio %.1f: Archimedes offset / R sphere %.3e mesh %.3e (difference %.3e, tolerance %.1e)\n", n, ratios[k], fa.offset,
				fb.offset, d, row.archTol[k]);
			Check(std::fabs(d) <= row.archTol[k], "the mesh sphere floats where the sphere floats within the tolerance", std::to_string(d));
		}
	}
}

// ---------------------------------------------------------------- D

V::Members Tank(int n, std::uint64_t frames)
{
	return {{"frames", V::Unsigned(frames)}, {"domain_min", Vec(0, 0, 0)}, {"domain_size", Vec(1, 1, 1)},
		{"resolution", V::Unsigned(std::uint64_t(n))},
		{"liquid", V::ArrayValue({V::MapValue({{"type", V::String("fill")}, {"height", V::Float(0.5)}})})}};
}

void Solver()
{
	std::printf("D: the solver\n");
	std::vector<double> v;
	std::vector<std::uint32_t> t;
	Icosphere(2, 0.12, v, t);
	for (std::size_t k = 0; k < v.size(); k += 3) v[k] += 0.05;   // the authoring origin off the centroid
	std::string error;
	V::Members body{{"name", V::String("buoy")}, {"shape", V::String("mesh")}, {"density", V::Float(500)}, {"position", Vec(0.4, 0.55, 0.5)},
		{"orientation", V::ArrayValue({V::Float(std::cos(0.2)), V::Float(0), V::Float(0), V::Float(std::sin(0.2))})}};
	const V meshValue = MeshValue(v, t);
	for (const auto& m : meshValue.GetMap()) body.push_back(m);
	V::Members p = Tank(20, 4);
	p.emplace_back("bodies", V::ArrayValue({V::MapValue(body)}));
	DigestSink reference;
	for (int threads : {1, 8}) {
		auto s = Make(LiquidSolverId);
		SolverDescription d, again;
		DigestSink sink;
		V::Members q = p;
		q.emplace_back("threads", V::Unsigned(std::uint64_t(threads)));
		Check(s->Configure(V::MapValue(q), EmptySceneInputs(), d, error), "a mesh body configures", error);
		Bytes e1, e2;
		Check(s->Configure(d.effectiveParameters, EmptySceneInputs(), again, error) && RISE::RISECBOR64::Encode(d.effectiveParameters, e1, &error) &&
			RISE::RISECBOR64::Encode(again.effectiveParameters, e2, &error) && e1 == e2, "the effective parameters reproduce themselves", error);
		Check(s->Configure(V::MapValue(q), EmptySceneInputs(), d, error) && s->Start(error) && RunAll(*s, sink, error), "a mesh body runs", error);
		if (threads == 1) reference = sink;
		else Check(sink.digests == reference.digests, "8 threads publish the bytes of one");
	}
	TransformFrame f;
	Check(DecodeTransforms(*reference.payloads.at({0, "bodies"}), std::size_t(1) << 30, f, error) && f.bodies.size() == 1, "bodies output", error);
	if (f.bodies.size() == 1) {
		// The centre of mass: position + R c, c = (0.05, 0, 0) in the authoring frame, R a rotation by 0.4 rad about z.
		const double x = 0.4 + 0.05*std::cos(0.4), y = 0.55 + 0.05*std::sin(0.4);
		Check(std::fabs(f.bodies[0].position[0] - x) < 1e-9 && std::fabs(f.bodies[0].position[1] - y) < 1e-9 && std::fabs(f.bodies[0].position[2] - 0.5) < 1e-9,
			"the mesh body's centre of mass is position + R c");
	}
	// The chunk field body_object: a scene-input mesh body named after the object.
	{
		const ParameterSchema& schema = LiquidParameterSchema();
		V params;
		std::vector<std::string> inputs;
		Check(TranslateSchemaChunk(schema, {{"body_object", {"rock density 2500 motion dynamic lock xz"}}}, params, inputs, error) &&
			params.Find("bodies") && inputs == std::vector<std::string>{"rock"}, "body_object translates", error);
		if (params.Find("bodies")) {
			const V& b = params.Find("bodies")->GetArray()[0];
			Check(b.Find("shape") && b.Find("shape")->GetText() == "mesh" && b.Find("scene_input") && b.Find("scene_input")->GetText() == "rock" &&
				b.Find("name")->GetText() == "rock", "body_object is a scene-input mesh named after the object");
		}
		Check(!TranslateSchemaChunk(schema, {{"body_object", {""}}}, params, inputs, error), "body_object needs an object");
	}
}

// ---------------------------------------------------------------- E

void Following()
{
	std::printf("E: a port body following rigid.bodies' mesh body\n");
	std::vector<double> v;
	std::vector<std::uint32_t> t;
	Icosphere(2, 0.1, v, t);
	// An off-centre, rotated authoring frame: the body frame is the centroid and principal axes in both solvers.
	for (std::size_t k = 0; k < v.size(); k += 3) { v[k] *= 1.4; v[k + 1] *= 0.8; v[k] += 0.03; }
	const V mesh = MeshValue(v, t);
	const int n = 24;
	const auto frames = std::uint64_t(4);
	V::Members liquidBody{{"name", V::String("egg")}, {"shape", V::String("mesh")}, {"motion", V::String("port")}, {"position", Vec(0.5, 0.6, 0.5)}};
	V::Members rigidBody{{"name", V::String("egg")}, {"shape", V::String("mesh")}, {"density", V::Float(600)}, {"position", Vec(0.5, 0.6, 0.5)}};
	for (const auto& m : mesh.GetMap()) { liquidBody.push_back(m); rigidBody.push_back(m); }
	V::Members liquid = Tank(n, frames);
	liquid.emplace_back("bodies", V::ArrayValue({V::MapValue(liquidBody)}));
	const V rigid = V::MapValue({{"frames", V::Unsigned(frames)}, {"substeps", V::Unsigned(4)}, {"bodies", V::ArrayValue({V::MapValue(rigidBody)})}});
	GroupPolicy p;
	p.order = ExchangeOrder::GaussSeidel;
	p.memberOrder = {"pool", "drop"};
	p.ownedExchanges = {{"pool", {"drop"}}};
	SimulationGroup G;
	std::string error;
	bool ok = G.AddMember("pool", Make(LiquidSolverId), V::MapValue(liquid), error) && G.AddMember("drop", Make(RigidSolverId), rigid, error) &&
		G.Connect({"drop", "body_state", "pool", "body_state"}, error) && G.Connect({"drop", "body_mass_properties", "pool", "body_mass_properties"}, error) &&
		G.Connect({"pool", "body_load", "drop", "body_load"}, error) && G.Configure(p, EmptySceneInputs(), error) && G.Start(error);
	Check(ok, "the group configures", error);
	while (ok && !G.Finished()) { ok = G.StepMacro(error); Check(ok, "the owned exchange runs (the initial poses agree)", error); }
}
}

int Run(int argc, char** argv)
{
	if (const char* e = std::getenv("RISE_TEST_EXTENDED")) if (std::strcmp(e, "1") == 0) extended = true;
	for (int i = 1; i < argc; ++i) if (std::strcmp(argv[i], "--extended") == 0) extended = true;
	std::string error;
	Check(RegisterLiquidSolver(error), "register liquid.mac", error);
	Check(RegisterRigidSolver(error), "register rigid.bodies", error);
	const double t0 = Seconds();
	Shape();
	Validation();
	Solver();
	Following();
	std::printf("LiquidMeshBodyTest: %.1f s\n", Seconds() - t0);
	if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
	std::printf("LiquidMeshBodyTest: all checks passed\n");
	return 0;
}

} // namespace Suite_LiquidMeshBodyTest

// ============================================================================
//  Sub-suite: LiquidValidationTest (from LiquidValidationTest.cpp)
// ============================================================================
namespace Suite_LiquidValidationTest {
// Liquid solver validation (simulation M7, docs/SIMULATION_SOLVER_CONTRACT.md section 4).
//
//   1  interface transport: Zalesak's slotted disk (one revolution) and the
//      single vortex (T = 2), 50 / 100 / 200 cells, without and with marker
//      particles: area change, L1 interface error, observed orders
//   1r reinitialisation schemes applied every step to a resting circle and
//      slotted disk: volume drift after 10 / 100 / 1000 calls (the measured
//      choice of the default)
//   2  hydrostatic rest: flat, tilted (gravity rotated), with an immersed
//      static sphere (cut cells), 2-D and 3-D: max |u| / sqrt(g h), pressure
//      against rho g depth
//   2m momentum advection: the Taylor-Green vortex for the three schemes,
//      one and two stages (the measured choice of the default)
//   3  standing gravity wave, finite depth and deep water: frequency against
//      omega^2 = g k tanh(k d), observed orders, numerical decay
//   4  sloshing: the first two modes of a rectangular tank
//   5  early-time collapse of a column against the potential-flow series
//   5s the same collapse against two cut-cell solid planes rotated off the
//      grid (the solid boundary's convergence)
//   6  volume: raw loss without correction, correction shifts with it
//   7  observed orders of 2-5 (within each case)
//   8  dam break against Martin and Moyce 1952 and Lobovsky et al. 2014 (reported, not gating)
//   mc marching cubes: closed, outward, second-order area and volume
//
// Fast tier: the coarse levels (about a minute on 8 threads).  --extended (or
// RISE_TEST_EXTENDED=1) adds the finer levels, the long vortex, the particle
// runs at 200 cells and the finer dam break.  Tolerances are 1.25 x the
// error observed at that level with the default numerics, rounded up;
// second-order cases must reach order 1.8 (1.7 where a singularity or a
// sharp corner is in the measured region: stated per row).


namespace {
using namespace RISE::Simulation::Liquid;
int failures = 0;
constexpr double Pi = 3.14159265358979323846;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
double Order(double coarse, double fine) { return std::log(std::fabs(coarse)/std::fabs(fine))/std::log(2.0); }

// One table row; `tolerance` 0 = reported only.
void Row(const char* id, const char* reference, int n, double error, double tolerance, double seconds, const std::string& note = {})
{
	const bool gated = tolerance > 0;
	const bool pass = !gated || (std::isfinite(error) && std::fabs(error) <= tolerance);
	char tol[16] = "-";
	if (gated) std::snprintf(tol, sizeof tol, "%.2e", tolerance);
	std::printf("| %-30s | %-26s | %4d | %+11.3e | %9s | %-6s | %6.2f s | %s\n", id, reference, n, error,
		tol, gated ? (pass ? "pass" : "FAIL") : "report", seconds, note.c_str());
	if (!pass) Check(false, id, "error " + std::to_string(error) + " above " + std::to_string(tolerance));
}
void OrderRow(const char* id, double coarse, double fine, double minimum)
{
	const double p = Order(coarse, fine);
	std::printf("|   order %-22s | %.2f (minimum %.1f) %s\n", id, p, minimum, p >= minimum ? "pass" : "FAIL");
	if (!(p >= minimum)) Check(false, std::string("order of ") + id, std::to_string(p));
}

// ------------------------------------------------------------------ 1

void Transport(bool extended, Pool* pool)
{
	std::printf("\n1. Interface transport (L1 = symmetric-difference area / perimeter, m; dA = relative area change)\n");
	struct Level { int n; double zl1, zda, vl1, vda; };
	// Tolerances: 1.25 x observed (default numerics), per level.
	const std::map<int, std::array<double,4>> tol{{50, {{8.4e-3, 0.16, 4.5e-3, 0.056}}}, {100, {{2.0e-3, 4.1e-3, 9.5e-4, 0.012}}},
		{200, {{5.6e-4, 8.0e-4, 2.7e-4, 2.8e-3}}}};
	for (int particles = 0; particles < 2; ++particles) {
		TransportOptions o;
		o.particles = particles != 0;
		std::vector<int> levels{50, 100};
		if (!particles || extended) levels.push_back(200);
		std::vector<TransportResult> z, v;
		for (int n : levels) {
			const TransportResult a = RunZalesak(n, o, pool), b = RunVortex(n, 2.0, o, pool);
			z.push_back(a); v.push_back(b);
			const auto t = tol.at(n);
			char note[160];
			std::snprintf(note, sizeof note, "area change %+.2e, %zu particles, %d reinit calls", a.areaChange, a.particles, a.reinitCalls);
			// With particles (the default): 1.25 x observed as well.
			const std::map<int, std::array<double,2>> pt{{50, {{4.3e-3, 3.2e-3}}}, {100, {{9.2e-4, 7.1e-4}}}, {200, {{2.9e-4, 2.6e-4}}}};
			Row(particles ? "zalesak L1 (particles)" : "zalesak L1", "exact slotted disk", n, a.l1, particles ? pt.at(n)[0] : t[0], a.seconds, note);
			std::snprintf(note, sizeof note, "area change %+.2e, %zu particles, %d reinit calls", b.areaChange, b.particles, b.reinitCalls);
			Row(particles ? "vortex T=2 L1 (particles)" : "vortex T=2 L1", "initial circle (reversal)", n, b.l1, particles ? pt.at(n)[1] : t[2], b.seconds, note);
			if (!particles) {
				Row("zalesak |dA|", "0", n, std::fabs(a.areaChange), t[1], 0);
				Row("vortex |dA|", "0", n, std::fabs(b.areaChange), t[3], 0);
			}
		}
		if (!particles) {
			// The slot's corners limit the slotted disk (minimum 1.7); the vortex is smooth (1.8).
			for (std::size_t k = 1; k < z.size(); ++k) OrderRow("zalesak L1", z[k - 1].l1, z[k].l1, 1.7);
			for (std::size_t k = 1; k < v.size(); ++k) OrderRow("vortex L1", v[k - 1].l1, v[k].l1, 1.8);
		} else {
			// The particle correction is not a smooth error term: better at every level, but
			// its order at the finest level falls to 1.5-1.7 (reported, not gated).
			for (std::size_t k = 1; k < z.size(); ++k)
				std::printf("|   order with particles: zalesak %.2f, vortex %.2f (reported)\n", Order(z[k - 1].l1, z[k].l1), Order(v[k - 1].l1, v[k].l1));
		}
	}
	if (extended) {
		// The demanding case: T = 8 (a long thin filament at the turning point).
		for (int particles = 0; particles < 2; ++particles) {
			TransportOptions o;
			o.particles = particles != 0;
			for (int n : {100, 200}) {
				const TransportResult r = RunVortex(n, 8.0, o, pool);
				char note[96];
				std::snprintf(note, sizeof note, "area change %+.2e", r.areaChange);
				Row(particles ? "vortex T=8 L1 (particles)" : "vortex T=8 L1", "initial circle", n, r.l1, 0, r.seconds, note);
			}
		}
	}
}

void ReinitSchemes(Pool* pool)
{
	std::printf("\n1r. Reinitialisation applied every step to a resting interface (relative volume change)\n");
	const std::pair<ReinitScheme, const char*> schemes[] = {{ReinitScheme::Sussman, "sussman"}, {ReinitScheme::RussoSmereka, "russo_smereka"},
		{ReinitScheme::RussoSmerekaCentral, "russo_smereka_central"}, {ReinitScheme::Subcell, "subcell"}, {ReinitScheme::Frozen, "frozen"}};
	for (int shape = 0; shape < 2; ++shape) for (const auto& s : schemes) for (int n : {50, 100}) {
		Grid g;
		g.n = {{n, n, 1}};
		g.h = 1.0/n;
		g.origin = {{0, 0, -0.5*g.h}};
		std::vector<double> phi(g.Cells());
		Shape slot;
		slot.type = Shape::Type::Box;
		slot.lo = {{0.475, 0, -1}};
		slot.hi = {{0.525, 0.85, 1}};
		for (int j = 0; j < n; ++j) for (int i = 0; i < n; ++i) {
			const V3 x = g.CellCentre(i, j, 0);
			const double disk = std::sqrt((x[0] - 0.5)*(x[0] - 0.5) + (x[1] - 0.75)*(x[1] - 0.75)) - 0.15;
			phi[g.C(i, j, 0)] = shape ? std::max(disk, -slot.Distance(x)) : disk;
		}
		Reinitialize(g, phi, ReinitScheme::Sussman, 3*n/2, 0.3, pool);
		const double v0 = LiquidVolume(g, phi, nullptr, pool);
		double d[3] = {0, 0, 0};
		for (int call = 1; call <= 1000; ++call) {
			Reinitialize(g, phi, s.first, 1, 0.3, pool);
			if (call == 10) d[0] = LiquidVolume(g, phi, nullptr, pool)/v0 - 1;
			if (call == 100) d[1] = LiquidVolume(g, phi, nullptr, pool)/v0 - 1;
			if (call == 1000) d[2] = LiquidVolume(g, phi, nullptr, pool)/v0 - 1;
		}
		std::printf("|   %-8s %-22s n=%3d: after 10 %+.2e, 100 %+.2e, 1000 %+.2e\n", shape ? "slotted" : "circle", s.second, n, d[0], d[1], d[2]);
	}
	for (int n : {32, 64}) for (const auto& s : schemes) {
		const ReinitDrift r = MeasureReinitDrift(n, s.first, 100, 1.0, pool);
		std::printf("|   distorted sphere n=%d %-22s: crossing drift mean %.2e max %.2e (/h), |grad| error %.2e\n", n, s.second,
			r.meanDrift, r.maxDrift, r.gradError);
	}
}

// ------------------------------------------------------------------ 2

void Hydrostatic(Pool* pool)
{
	std::printf("\n2. Hydrostatic rest (max |u| over the run / sqrt(g h); pressure error / (rho g H))\n");
	const SolverOptions o;
	struct C { const char* id; bool three; double tilt; bool sphere; double y; double T; };
	const C cases[] = {{"flat 2-D", false, 0, false, 0, 1}, {"tilted 2-D", false, 0.3, false, 0, 1},
		{"tilted + sphere 2-D", false, 0.3, true, 0.3, 1}, {"sphere 1.6 cells deep 2-D", false, 0, true, 0.3, 1},
		{"tilted + sphere 3-D", true, 0.3, true, 0.3, 0.25}};
	for (const C& c : cases) {
		const HydrostaticResult r = RunHydrostatic(32, c.three, c.tilt, c.sphere, c.y, c.T, o, pool);
		char note[128];
		std::snprintf(note, sizeof note, "%d steps, <= %d PCG iterations, volume drift %.1e", r.steps, r.iterations, r.volumeDrift);
		// The discretisation is exact for a linear pressure (the variational
		// weights and the ghost fluid with exact theta): tolerance = the solver's level.
		Row((std::string(c.id) + " |u|").c_str(), "0", 32, r.maxVelocity, 1e-7, r.seconds, note);
		Row((std::string(c.id) + " p").c_str(), "rho g depth", 32, r.pressureError, 1e-7, 0);
	}
}

// ------------------------------------------------------------------ 2m

void Momentum(bool extended, Pool* pool)
{
	std::printf("\n2m. Taylor-Green vortex, T = 2 (rms face error / max speed; 1 - kinetic energy ratio)\n");
	const std::pair<MomentumScheme, const char*> schemes[] = {{MomentumScheme::Weno5, "weno5"}, {MomentumScheme::MacCormack, "maccormack"},
		{MomentumScheme::SemiLagrangian, "semi_lagrangian"}};
	const std::map<int, double> tol{{16, 1.8e-3}, {32, 3.8e-4}, {64, 8.2e-5}, {128, 1.8e-5}};   // m7a.2 (bounded stages)
	std::vector<int> levels{16, 32, 64};
	if (extended) levels.push_back(128);
	for (int stages = 2; stages >= 1; --stages) for (const auto& s : schemes) {
		SolverOptions o;
		o.momentum = s.first;
		o.momentumStages = stages;
		std::vector<double> e;
		for (int n : levels) {
			const TaylorGreenResult r = RunTaylorGreen(n, 2.0, o, pool);
			e.push_back(r.l2Error);
			char id[64], note[96];
			std::snprintf(id, sizeof id, "%s, %d stage%s", s.second, stages, stages == 2 ? "s" : "");
			std::snprintf(note, sizeof note, "max %.2e, 1 - KE %.2e, %d steps", r.maxError, 1 - r.energyRatio, r.steps);
			const bool gated = s.first == MomentumScheme::Weno5 && stages == 2;
			Row(id, "steady exact solution", n, r.l2Error, gated ? tol.at(n) : 0, r.seconds, note);
		}
		for (std::size_t k = 1; k < e.size(); ++k) {
			if (s.first == MomentumScheme::Weno5 && stages == 2) OrderRow("weno5 2 stages", e[k - 1], e[k], 1.8);
			else std::printf("|   order %-22s | %.2f (reported)\n", s.second, Order(e[k - 1], e[k]));
		}
	}
}

// ------------------------------------------------------------------ 3, 4, 5

void Waves(bool extended, Pool* pool)
{
	std::printf("\n3. Standing gravity wave, ka = 0.01, 3 periods (relative frequency error; decay = gamma / omega)\n");
	const SolverOptions o;
	std::vector<int> levels{16, 32, 64};
	if (extended) levels.push_back(128);
	const double kdFinite = 3*Pi/8;
	const std::map<int, std::array<double,2>> tol{{16, {{1.9e-2, 1.6e-2}}}, {32, {{4.8e-3, 4.0e-3}}}, {64, {{1.2e-3, 9.9e-4}}},
		{128, {{2.8e-4, 2.5e-4}}}};
	for (int deep = 0; deep < 2; ++deep) {
		std::vector<double> e;
		for (int n : levels) {
			const WaveResult r = RunStandingWave(n, deep ? Pi : kdFinite, 0.01, 3, o, pool);
			e.push_back(r.frequencyError);
			char note[160];
			std::snprintf(note, sizeof note, "omega %.5f vs %.5f, decay %+.2e /rad, %d steps, volume shifts %.1e a", r.omega, r.omegaExact,
				r.decay, r.steps, r.volumeShift);
			Row(deep ? "deep (kd = pi)" : "finite (kd = 3 pi / 8)", "w^2 = g k tanh(k d)", n, r.frequencyError, tol.at(n)[deep], r.seconds, note);
		}
		for (std::size_t k = 1; k < e.size(); ++k) OrderRow(deep ? "deep" : "finite", e[k - 1], e[k], 1.8);
	}
	std::printf("\n4. Sloshing, 1 x 0.6 tank, depth 0.5, two periods of mode (1,0)\n");
	{
		std::vector<int> sl{20};
		if (extended) sl.push_back(40);
		const std::map<int, std::array<double,2>> st{{20, {{2.4e-3, 6.9e-3}}}, {40, {{5.8e-4, 5.0e-4}}}};
		std::vector<SloshResult> r;
		for (int n : sl) {
			r.push_back(RunSloshing(n, 2, o, pool));
			Row("mode (1,0)", "linear theory", n, r.back().error10, st.at(n)[0], r.back().seconds);
			Row("mode (0,1)", "linear theory", n, r.back().error01, st.at(n)[1], 0);
		}
		if (r.size() == 2) { OrderRow("sloshing (1,0)", r[0].error10, r[1].error10, 1.8); OrderRow("sloshing (0,1)", r[0].error01, r[1].error01, 1.8); }
	}
	std::printf("\n5. Early-time collapse of a column (acceleration / g against the series)\n");
	{
		std::vector<int> cl{16, 32, 64};
		if (extended) cl.push_back(128);
		const std::map<int, std::array<double,2>> ct{{16, {{6.1e-3, 2.5e-3}}}, {32, {{1.6e-3, 1.2e-3}}}, {64, {{4.5e-4, 5.9e-4}}},
			{128, {{1.2e-4, 2.9e-4}}}};
		std::vector<CollapseResult> r;
		for (int n : cl) {
			r.push_back(RunColumnCollapse(n, 1.0, o, pool));
			Row("max beyond H/4 of the corner", "potential-flow series", n, r.back().maxFar, ct.at(n)[0], r.back().seconds);
			Row("L2 over the column", "potential-flow series", n, r.back().l2, ct.at(n)[1], 0);
		}
		// The bottom corner of the dam face is a log singularity of the
		// acceleration: the far field converges at second order (minimum 1.7:
		// the H/4 region still feels it), the L2 norm at first.
		for (std::size_t k = 1; k < r.size(); ++k) { OrderRow("collapse far field", r[k - 1].maxFar, r[k].maxFar, 1.7); OrderRow("collapse L2", r[k - 1].l2, r[k].l2, 0.9); }
		double ax, ay;
		CollapseAcceleration(1.0, 1.0 - 1e-9, 1.0, 200000, ax, ay);
		Row("series: free fall at the top corner", "a_y = -g", 0, ay + 1, 1e-4, 0, "the reference itself: a_x = " + std::to_string(ax));
	}
}

// ------------------------------------------------------------------ 5s

void SolidBoundary(bool extended, Pool* pool)
{
	std::printf("\n5s. Early-time collapse against cut-cell solids: wall and bed rotated 0.35 rad, pivot off the grid (acceleration / g; pressure / (rho g H))\n");
	const SolverOptions o;
	std::vector<int> levels{16, 32, 64};
	if (extended) levels.push_back(128);
	// {velocity max beyond H/4 of the corner, pressure max}: 1.25 x observed (m7a.2).
	const std::map<int, std::array<double,2>> tol{{16, {{3.7e-2, 6.8e-4}}}, {32, {{1.8e-2, 2.0e-4}}}, {64, {{1.1e-2, 4.5e-5}}},
		{128, {{6.4e-3, 1.6e-5}}}};
	const V3 pivot{{0.8123, 0.1789, 0}};
	std::vector<SolidCollapseResult> r;
	for (int n : levels) {
		r.push_back(RunSolidCollapse(n, 0.35, pivot, o, pool));
		const SolidCollapseResult& c = r.back();
		char note[160];
		std::snprintf(note, sizeof note, "within 2h of a solid %.2e (%zu faces), farther %.2e; L2 %.2e; smallest open fraction %.3f", c.maxNearSolid,
			c.nearFaces, c.maxInterior, c.l2, c.minFraction);
		Row("velocity, max beyond H/4", "potential-flow series", n, c.maxFar, tol.at(n)[0], c.seconds, note);
		Row("pressure, max beyond H/4", "potential-flow series", n, c.pressure, tol.at(n)[1], 0);
	}
	// The pressure converges at about second order; the velocity on the faces
	// next to the cut cells (where the max is) at about first order: the
	// face-fraction (Ng, Min and Gibou 2009) operator's gradient is one order
	// below its solution at the boundary.  Minimums below the observed orders.
	for (std::size_t k = 1; k < r.size(); ++k) {
		OrderRow("cut-cell velocity", r[k - 1].maxFar, r[k].maxFar, 0.6);
		OrderRow("cut-cell pressure", r[k - 1].pressure, r[k].pressure, 1.4);
	}
}

// ------------------------------------------------------------------ 6

void Volume(bool extended, Pool* pool)
{
	std::printf("\n6. Volume over 10 periods of a ka = 0.1 standing wave (finite depth)\n");
	const SolverOptions o;
	std::vector<int> levels{32, 64};
	if (extended) levels.push_back(128);
	const std::map<int, double> tol{{32, 1.5e-4}, {64, 7.4e-5}, {128, 4.3e-5}};
	std::vector<double> raw, shift;
	for (int n : levels) {
		const VolumeResult off = RunVolumeConservation(n, 10, false, o, pool), on = RunVolumeConservation(n, 10, true, o, pool);
		raw.push_back(off.drift);
		shift.push_back(on.meanShift);
		Row("raw loss, correction off", "0", n, off.drift, 0, off.seconds, "per period " + std::to_string(off.driftPerPeriod));
		char note[96];
		std::snprintf(note, sizeof note, "max shift %.2e h, residual drift %.1e", on.maxShift, on.drift);
		Row("mean shift / h, correction on", "0", n, on.meanShift, tol.at(n), on.seconds, note);
		Row("drift, correction on", "0", n, on.drift, 1e-6, 0);
	}
	for (std::size_t k = 1; k < raw.size(); ++k)
		std::printf("|   order raw loss %.2f, order mean shift %.2f (reported)\n", Order(raw[k - 1], raw[k]), Order(shift[k - 1], shift[k]));
}

// ------------------------------------------------------------------ 8

void DamBreak(bool extended, Pool* pool)
{
	std::printf("\n8. Dam break, square column (reported against Martin and Moyce 1952, table 1, n^2 = 1; not gating)\n");
	const SolverOptions o;
	std::vector<int> levels{32};
	if (extended) levels.push_back(64);
	for (int n : levels) {
		const DamBreakResult r = RunDamBreak(n, 1.1, o, pool);
		// Martin and Moyce give no true zero time (their T is set to 0.80 at Z = 1.44): align there.
		double offset = 0, speed = 0;
		for (std::size_t q = 0; q < r.z.size(); ++q) if (std::fabs(r.z[q] - 1.44) < 1e-9 && r.t[q] >= 0) offset = 0.80 - r.t[q];
		std::printf("|   %d cells per column width, %d steps, %.1f s, volume drift %.1e, time offset %+.3f\n", n, r.steps, r.seconds,
			r.volumeDrift, offset);
		double sumSq = 0;
		int m = 0;
		for (std::size_t q = 0; q < r.z.size(); ++q) {
			if (r.t[q] < 0) continue;
			const double tt = r.t[q] + offset, mm = MartinMoyceSquare[q][1];
			std::printf("|     Z %.2f: T %.3f (M&M %.2f, %+.3f)\n", r.z[q], tt, mm, tt - mm);
			sumSq += (tt - mm)*(tt - mm);
			++m;
		}
		// Front speed dZ/dT between Z = 1.44 and the last value reached (Ritter: 2).
		for (std::size_t q = r.z.size(); q-- > 0;) if (r.t[q] >= 0) {
			for (std::size_t p = 0; p < r.z.size(); ++p) if (std::fabs(r.z[p] - 1.44) < 1e-9) speed = (r.z[q] - r.z[p])/(r.t[q] - r.t[p]);
			break;
		}
		std::printf("|     rms time difference %.3f over %d points; front speed %.2f sqrt(g a) (Martin and Moyce %.2f; Ritter 2)\n",
			std::sqrt(sumSq/std::max(1, m)), m, speed, (4.89 - 1.44)/(3.29 - 0.80));
		std::printf("|     second reference, Lobovsky et al. 2014 (100 runs per depth; average front speed for t sqrt(g/H) > 1, v / sqrt(g H)): "
			"H = 600 mm (square column, ours) %.2f, H = 300 mm (reservoir 2 H wide) %.2f; their reduction of Martin and Moyce %.2f\n",
			LobovskyFrontSpeed600, LobovskyFrontSpeed300, LobovskyReductionMartinMoyce57);
		Check(r.steps > 0 && std::fabs(r.volumeDrift) < 1e-4 && speed > 1 && speed < 2.2, "dam break runs, conserves volume, front speed sane",
			std::to_string(speed));
		// Wall impact in Lobovsky's tank (the square column, H = 600 mm): reported against their sensor statistics.
		const DamBreakImpactResult im = RunDamBreakImpact(n, 1.4, o, pool);
		std::printf("|     impact wall at 1.683 a from the gate, %d cells per a, %d steps, %.1f s; sensor-1 peak at T = %.2f\n",
			n, im.steps, im.seconds, im.peakTime);
		for (int q = 0; q < 4; ++q) {
			const double rg = 9.81*600e-3*1000/100.0;   // rho g H in mbar (H = 0.6 m)
			const double* e = LobovskyImpact600[q];
			std::printf("|       sensor %d (%2.0f mm): P* %.2f (wall cell, includes hydrostatic); experiment median %.2f, 2.5-97.5 %% %.2f-%.2f\n",
				q + 1, e[0], im.peak[q], e[1]/rg, e[2]/rg, e[3]/rg);
		}
		Check(im.finite && im.peak[0] > 0, "dam break impact run finite", std::to_string(im.peak[0]));
	}
}

// ------------------------------------------------------------------ mc

void Surface(Pool* pool)
{
	std::printf("\nmc. Marching cubes on a sphere's distance (R = 0.3) and on random fields\n");
	std::vector<double> ae, ve;
	for (int n : {16, 32, 64}) {
		const std::array<int,3> d{{n, n, n}};
		const double h = 1.0/(n - 1), R = 0.3;
		std::vector<double> f(std::size_t(n)*n*n);
		for (int k = 0; k < n; ++k) for (int j = 0; j < n; ++j) for (int i = 0; i < n; ++i)
			f[std::size_t(i) + std::size_t(n)*(std::size_t(j) + std::size_t(n)*std::size_t(k))] =
				std::sqrt((i*h - 0.5)*(i*h - 0.5) + (j*h - 0.5)*(j*h - 0.5) + (k*h - 0.5)*(k*h - 0.5)) - R;
		IsoSurface s;
		MarchingCubes(d, f, {{0, 0, 0}}, h, s, pool);
		double area = 0, vol = 0;
		std::size_t outward = 0;
		std::map<std::pair<std::uint32_t,std::uint32_t>, int> edges;
		for (std::size_t t = 0; t < s.triangles.size(); t += 3) {
			const double* a = &s.positions[3*s.triangles[t]];
			const double* b = &s.positions[3*s.triangles[t + 1]];
			const double* c = &s.positions[3*s.triangles[t + 2]];
			const double u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, v[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
			const double nn[3] = {u[1]*v[2] - u[2]*v[1], u[2]*v[0] - u[0]*v[2], u[0]*v[1] - u[1]*v[0]};
			area += 0.5*std::sqrt(nn[0]*nn[0] + nn[1]*nn[1] + nn[2]*nn[2]);
			vol += (a[0]*(b[1]*c[2] - b[2]*c[1]) - a[1]*(b[0]*c[2] - b[2]*c[0]) + a[2]*(b[0]*c[1] - b[1]*c[0]))/6;
			const double cx = (a[0] + b[0] + c[0])/3 - 0.5, cy = (a[1] + b[1] + c[1])/3 - 0.5, cz = (a[2] + b[2] + c[2])/3 - 0.5;
			if (nn[0]*cx + nn[1]*cy + nn[2]*cz > 0) ++outward;
			for (int m = 0; m < 3; ++m) edges[{s.triangles[t + std::size_t(m)], s.triangles[t + std::size_t((m + 1) % 3)]}] += 1;
		}
		bool closed = true;
		for (const auto& kv : edges) { const auto r = edges.find({kv.first.second, kv.first.first}); closed = closed && kv.second == 1 && r != edges.end() && r->second == 1; }
		Check(closed && outward == s.triangles.size()/3, "sphere surface closed and outward at n = " + std::to_string(n));
		ae.push_back(area/(4*Pi*R*R) - 1);
		ve.push_back(vol/(4.0/3*Pi*R*R*R) - 1);
		std::printf("|   n=%2d: %zu triangles, area error %+.2e, volume error %+.2e\n", n, s.triangles.size()/3, ae.back(), ve.back());
	}
	OrderRow("sphere area", ae[1], ae[2], 1.8);
	OrderRow("sphere volume", ve[1], ve[2], 1.8);
	std::mt19937_64 rng(7);
	std::uniform_real_distribution<double> U(-1, 1);
	int open = 0;
	for (int trial = 0; trial < 300; ++trial) {
		const int n = 8;
		std::vector<double> f(std::size_t(n)*n*n);
		for (int k = 0; k < n; ++k) for (int j = 0; j < n; ++j) for (int i = 0; i < n; ++i)
			f[std::size_t(i + n*(j + n*k))] = (i == 0 || j == 0 || k == 0 || i == n - 1 || j == n - 1 || k == n - 1) ? 1.0 : U(rng);
		IsoSurface s;
		MarchingCubes({{n, n, n}}, f, {{0, 0, 0}}, 1.0, s, pool);
		std::map<std::pair<std::uint32_t,std::uint32_t>, int> edges;
		for (std::size_t t = 0; t < s.triangles.size(); t += 3)
			for (int m = 0; m < 3; ++m) edges[{s.triangles[t + std::size_t(m)], s.triangles[t + std::size_t((m + 1) % 3)]}] += 1;
		bool closed = true;
		for (const auto& kv : edges) { const auto r = edges.find({kv.first.second, kv.first.first}); closed = closed && kv.second == 1 && r != edges.end() && r->second == 1; }
		if (!closed) ++open;
	}
	std::printf("|   300 random fields (ambiguous faces included): %d not closed\n", open);
	Check(open == 0, "random fields give closed, consistently oriented surfaces");
}
} // namespace

// LimitedAdvectionStage's zero-region skip against every face evaluated: a field that is bitwise +0
// except in a few patches (a patch touching each domain boundary, one in the middle), whose advected
// component holds -0.0, NaN, +0 and tiny values next to large tangential components; every face equal
// bit for bit, threaded and not.
void SkipZero(Pool* pool)
{
	std::printf("\nZero-region skip of the limited advection stage against the full evaluation\n");
	Grid g;
	g.n = {{19, 14, 11}};
	g.h = 0.01;
	g.origin = {{0, 0, 0}};
	MacField u;
	u.Resize(g);
	std::mt19937_64 rng(7);
	std::uniform_real_distribution<double> big(-3, 3);
	const double nan = std::numeric_limits<double>::quiet_NaN();
	// Patches (in cells): a corner at the low faces, one at the high faces, one in the middle, a slab on a side.
	const int patch[4][6] = {{0, 0, 0, 3, 3, 3}, {15, 10, 7, 19, 14, 11}, {8, 6, 4, 11, 8, 6}, {0, 13, 0, 19, 14, 2}};
	for (int a = 0; a < 3; ++a) {
		const auto d = g.FaceDims(a);
		for (const auto& P : patch)
			for (int k = P[2]; k < std::min(P[5] + (a == 2), d[2]); ++k)
				for (int j = P[1]; j < std::min(P[4] + (a == 1), d[1]); ++j)
					for (int i = P[0]; i < std::min(P[3] + (a == 0), d[0]); ++i)
						u.u[a][std::size_t(i) + std::size_t(d[0])*(std::size_t(j) + std::size_t(d[1])*std::size_t(k))] = big(rng);
		// The advected component's specials beside the patches and in the zero region.
		const std::size_t specials[] = {0, 1, std::size_t(d[0]) - 1, u.u[a].size()/2, u.u[a].size() - 1, u.u[a].size() - 2, std::size_t(d[0])*5 + 9};
		const double values[] = {-0.0, nan, 0.0, -0.0, nan, 1e-300, -1e-300};
		for (std::size_t s = 0; s < sizeof specials/sizeof specials[0]; ++s) u.u[a][specials[s]] = values[s];
	}
	int compared = 0, differ = 0;
	for (Pool* p : {static_cast<Pool*>(nullptr), pool})
		for (double dt : {0.002, 0.004}) {
			MacField skipped, full;
			LimitedAdvectionStage(g, u, dt, skipped, p, nullptr, true);
			LimitedAdvectionStage(g, u, dt, full, p, nullptr, false);
			for (int a = 0; a < 3; ++a) {
				++compared;
				if (skipped.u[a].size() != full.u[a].size() ||
					std::memcmp(skipped.u[a].data(), full.u[a].data(), full.u[a].size()*sizeof(double)) != 0) ++differ;
			}
		}
	std::size_t zero = 0, faces = 0;
	for (int a = 0; a < 3; ++a) for (double x : u.u[a]) { ++faces; zero += x == 0 && !std::signbit(x); }
	std::printf("  %zu of %zu faces +0; %d components compared, %d differ\n", zero, faces, compared, differ);
	Check(differ == 0 && zero > faces/2, "the zero-region skip gives the bytes of the full evaluation (-0.0, NaN, boundary rows)");
}

int Run(int argc, char** argv)
{
	bool extended = false;
	for (int i = 1; i < argc; ++i) if (std::strcmp(argv[i], "--extended") == 0) extended = true;
	if (const char* e = std::getenv("RISE_TEST_EXTENDED")) if (std::strcmp(e, "1") == 0) extended = true;
	Pool pool(8);
	const double t0 = Seconds();
	std::printf("Liquid validation (%s; 8 threads; results do not depend on the count)\n", extended ? "extended" : "fast tier");
	Surface(&pool);
	SkipZero(&pool);
	Transport(extended, &pool);
	ReinitSchemes(&pool);
	Hydrostatic(&pool);
	Momentum(extended, &pool);
	Waves(extended, &pool);
	SolidBoundary(extended, &pool);
	Volume(extended, &pool);
	DamBreak(extended, &pool);
	std::printf("\n%s (%d failures, %.1f s)\n", failures ? "FAILED" : "PASSED", failures, Seconds() - t0);
	return failures ? 1 : 0;
}

} // namespace Suite_LiquidValidationTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "LiquidSolverTest") == 0) {
		++ran;
		std::printf("\n--- [LiquidSolverTest] ---\n");
		const int rc = Suite_LiquidSolverTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite LiquidSolverTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "LiquidSourceTest") == 0) {
		++ran;
		std::printf("\n--- [LiquidSourceTest] ---\n");
		const int rc = Suite_LiquidSourceTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite LiquidSourceTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "LiquidMeshBodyTest") == 0) {
		++ran;
		std::printf("\n--- [LiquidMeshBodyTest] ---\n");
		const int rc = Suite_LiquidMeshBodyTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite LiquidMeshBodyTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "LiquidValidationTest") == 0) {
		++ran;
		std::printf("\n--- [LiquidValidationTest] ---\n");
		const int rc = Suite_LiquidValidationTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite LiquidValidationTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== LiquidCoreSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
