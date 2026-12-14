//////////////////////////////////////////////////////////////////////
//
//  SimulationGroupSuiteTest.cpp
//  Consolidated simulation group, coupling, and port-adapter tests.
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <functional>
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Simulation/SimulationField.h"
#include "SimulationCouplingSolvers.h"
#include "SimulationReferenceSolvers.h"
#include <cmath>
#include <iostream>
#include <map>
#include "../src/Library/Job.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/SceneSimulation.h"
#include "../src/Library/Simulation/SimulationWorker.h"
#include "../src/Library/Simulation/SceneSimulationWorker.h"
#include "../src/Library/Simulation/SimulationProcess.h"
#include "../src/Library/Interfaces/IObject.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IScene.h"
#include "TestTempDir.h"
#include <fstream>
#include <sstream>
namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }
#include "../src/Library/Simulation/SimulationMesh.h"
#include "../src/Library/Simulation/SimulationTransform.h"
#include "../src/Library/Simulation/Rigid/RigidSolver.h"
#include "../src/Library/Simulation/Coupling/ClothRigidCoupling.h"
#include <chrono>
#include <cstdlib>
#include "SimulationAddedMassSolver.h"
#include "../src/Library/Simulation/SimulationGrid.h"

// ============================================================================
//  Sub-suite: SimulationGroupTest (from SimulationGroupTest.cpp)
// ============================================================================
namespace Suite_SimulationGroupTest {
// Simulation M6 group host (SimulationGroup.h) with test solvers: explicit
// staggered exchange (Jacobi and Gauss-Seidel) at first order in the macro
// step, implicit sub-iteration converging to a second-order coupled scheme,
// under-relaxation with Aitken, failure and step halving on non-convergence,
// checkpoint / restore byte identity, held-back frames, keys through the
// coupling (one-way upstream keeps its standalone key), labels, an automatic
// unit adapter, a cached member equal to a live upstream, and the reference
// solvers in a group equal to a CachedPortFeed run.


namespace {
using namespace RISE::Simulation;
using namespace RISE::Simulation::Reference;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}

std::unique_ptr<ISimulationSolver> Make(const char* id)
{
	std::string error;
	auto s = CreateSolver(id, error);
	Check(s != nullptr, "create " + std::string(id), error);
	return s;
}

// Problem: ma = 1, ka = 4, mb = 2, kb = 3, kc = 2; ua(0) = 0.1, ub(0) = 0, va = 0, vb = 0.5.
const double MA = 1, KA = 4, MB = 2, KB = 3, KC = 2, UA = 0.1, VB = 0.5;

V Oscillator(double mass, double k, double kc, double u, double v, double interval, std::uint64_t frames,
	std::uint64_t substeps, const char* units = "m")
{
	return V::MapValue({{"mass", V::Float(mass)}, {"stiffness", V::Float(k)}, {"coupling", V::Float(kc)},
		{"displacement", V::Float(u)}, {"velocity", V::Float(v)}, {"interval", V::Float(interval)},
		{"frames", V::Unsigned(frames)}, {"substeps", V::Unsigned(substeps)}, {"units", V::String(units)}});
}

struct Built {
	std::unique_ptr<SimulationGroup> group;
	bool ok = false;
};

Built Pair(const GroupPolicy& policy, double interval, std::uint64_t frames, std::uint64_t substeps, double kc = KC,
	const char* unitsB = "m")
{
	Built b;
	b.group = std::make_unique<SimulationGroup>();
	std::string error;
	auto& g = *b.group;
	b.ok = g.AddMember("a", Make(OscillatorSolver::Id), Oscillator(MA, KA, kc, UA, 0, interval, frames, substeps), error) &&
		g.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, KB, kc, 0, VB, interval, frames, substeps, unitsB), error) &&
		g.Connect({"a", "state", "b", "partner"}, error) && g.Connect({"b", "state", "a", "partner"}, error) &&
		g.Configure(policy, EmptySceneInputs(), error) && g.Start(error);
	Check(b.ok, "build the oscillator pair", error);
	return b;
}

double LastDisplacement(const SimulationGroup& g, const std::string& member, double scale = 1)
{
	const auto s = g.Snapshot(member);
	std::int64_t last = -1;
	for (const auto& e : s->Entries()) last = std::max(last, e.index);
	std::shared_ptr<const Bytes> bytes;
	std::string error;
	FieldFrame f;
	if (s->Read(last, "state", CodecBudget, bytes, error) != FrameStatus::Ready || !DecodeField(*bytes, CodecBudget, f, error)) return NAN;
	return FromF32(f.channels[0].values[0])/scale;
}

// Error at T = 2 s against the exact solution (both masses), for a macro step H = interval.
double PairError(GroupPolicy policy, double H, unsigned* iterations = nullptr)
{
	const std::uint64_t frames = static_cast<std::uint64_t>(std::llround(2.0/H)) + 1;
	auto built = Pair(policy, H, frames, 40);
	std::string error;
	unsigned total = 0;
	while (built.ok && !built.group->Finished()) {
		if (!built.group->StepMacro(error)) { Check(false, "step", error); return NAN; }
		total += built.group->LastStep().totalIterations;
	}
	if (iterations) *iterations = total;
	double ea, eb;
	TwoOscillatorExact(MA, KA, MB, KB, KC, UA, 0, 0, VB, 2.0, ea, eb);
	return std::max(std::fabs(LastDisplacement(*built.group, "a") - ea), std::fabs(LastDisplacement(*built.group, "b") - eb));
}

std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const IReadOnlyCacheSnapshot& s)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> out;
	for (const auto& e : s.Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}
}

int Run()
{
	RegisterReferenceSolvers();
	RegisterCouplingTestSolvers();
	std::string error;
	Check(RegisterBuiltinPortAdapters(error), "register adapters", error);
	// ---------------------------------------------------------------- orders of the exchange schemes
	{
		GroupPolicy jacobi; jacobi.order = ExchangeOrder::Jacobi;
		GroupPolicy gs; gs.order = ExchangeOrder::GaussSeidel;
		GroupPolicy implicitGS; implicitGS.order = ExchangeOrder::GaussSeidel; implicitGS.subIterations = 50;
		implicitGS.convergenceTolerance = 1e-7;   // the exchanged field.v1 samples are binary32
		GroupPolicy implicitJ = implicitGS; implicitJ.order = ExchangeOrder::Jacobi;
		const double H = 0.04;
		struct Row { const char* name; GroupPolicy p; double e1, e2; unsigned it; };
		Row rows[] = {{"staggered Jacobi", jacobi, 0, 0, 0}, {"staggered Gauss-Seidel", gs, 0, 0, 0},
			{"implicit Gauss-Seidel", implicitGS, 0, 0, 0}, {"implicit Jacobi", implicitJ, 0, 0, 0}};
		for (auto& r : rows) {
			r.e1 = PairError(r.p, H, &r.it);
			r.e2 = PairError(r.p, H/2);
			std::cout << "  " << r.name << ": error " << r.e1 << " (H = " << H << "), " << r.e2 << " (H/2), order "
				<< std::log2(r.e1/r.e2) << ", " << r.it << " passes\n";
		}
		Check(std::log2(rows[0].e1/rows[0].e2) > 0.8 && std::log2(rows[0].e1/rows[0].e2) < 1.3, "staggered Jacobi is first order");
		Check(std::log2(rows[1].e1/rows[1].e2) > 0.8 && std::log2(rows[1].e1/rows[1].e2) < 1.3, "staggered Gauss-Seidel is first order");
		Check(std::log2(rows[2].e1/rows[2].e2) > 1.8, "implicit Gauss-Seidel is second order");
		Check(std::log2(rows[3].e1/rows[3].e2) > 1.8, "implicit Jacobi is second order");
		Check(std::fabs(rows[2].e1 - rows[3].e1) < 1e-6, "both implicit orders converge to the same coupled solution");
		Check(rows[2].e1 < 0.1*rows[1].e1, "implicit is far more accurate than staggered at the same step");
		Check(rows[2].it < rows[3].it, "Gauss-Seidel sub-iteration converges in fewer passes than Jacobi");
		// One pass of "implicit" is the explicit scheme.
		GroupPolicy once = gs; once.subIterations = 1;
		Check(PairError(once, H) == rows[1].e1, "subIterations 1 equals the explicit scheme");
	}
	// ---------------------------------------------------------------- relaxation, Aitken, non-convergence, halving
	{
		// Strong coupling: kc = 4000 at H = 0.05 makes the plain fixed point diverge.
		GroupPolicy plain; plain.order = ExchangeOrder::GaussSeidel; plain.subIterations = 60; plain.convergenceTolerance = 1e-6;
		auto a = Pair(plain, 0.05, 11, 40, 4000);
		Check(a.ok && !a.group->StepMacro(error) && error.find("did not converge") != std::string::npos,
			"non-convergence fails the step with a diagnostic", error);
		std::cout << "  diagnostic: " << error.substr(0, 160) << "...\n";
		GroupPolicy aitken = plain; aitken.relaxation = 0.5; aitken.aitken = true;
		auto b = Pair(aitken, 0.05, 11, 40, 4000);
		Check(b.ok && b.group->StepMacro(error), "Aitken relaxation converges where the plain iteration diverges", error);
		std::cout << "  Aitken: " << b.group->LastStep().iterations << " passes, residual " << b.group->LastStep().residual << "\n";
		GroupPolicy halve = plain; halve.subIterations = 12; halve.onNonConvergence = GroupPolicy::NonConvergence::Halve;
		halve.minimumMacroStep = 0.05/64;
		auto c = Pair(halve, 0.05, 11, 40, 4000);
		Check(c.ok && c.group->StepMacro(error) && c.group->LastStep().halvings > 0, "halving the step converges", error);
		std::cout << "  halving: " << c.group->LastStep().halvings << " halvings, " << c.group->LastStep().totalIterations << " passes\n";
		Check(c.group->Time() == 0.05 && c.group->Snapshot("a")->EntryCount() == 2, "the halved step ends on the macro grid with one new frame");
		GroupPolicy floor = halve; floor.minimumMacroStep = 0.04;
		auto d = Pair(floor, 0.05, 11, 40, 4000);
		Check(d.ok && !d.group->StepMacro(error), "halving stops at the floor and fails", error);
	}
	// ---------------------------------------------------------------- checkpoint / restore, held frames
	{
		GroupPolicy p; p.subIterations = 20; p.convergenceTolerance = 1e-6; p.relaxation = 0.7; p.aitken = true;
		auto full = Pair(p, 0.05, 21, 10);
		Check(full.group->Run(error) && full.group->Finished(), "uninterrupted implicit run", error);
		const auto ra = Digests(*full.group->Snapshot("a")), rb = Digests(*full.group->Snapshot("b"));
		Check(ra.size() == 21 && rb.size() == 21, "every frame published once (held frames committed on acceptance)");
		auto first = Pair(p, 0.05, 21, 10);
		for (int k = 0; k < 7; ++k) first.group->StepMacro(error);
		Bytes state;
		Check(first.group->Checkpoint(state, error), "group checkpoint", error);
		SimulationGroup second;
		Check(second.AddMember("a", Make(OscillatorSolver::Id), Oscillator(MA, KA, KC, UA, 0, 0.05, 21, 10), error) &&
			second.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, KB, KC, 0, VB, 0.05, 21, 10), error) &&
			second.Connect({"a", "state", "b", "partner"}, error) && second.Connect({"b", "state", "a", "partner"}, error) &&
			second.Configure(p, EmptySceneInputs(), error) && second.Restore(state, error) && second.Run(error), "restore and finish", error);
		auto ma = Digests(*first.group->Snapshot("a")), mb = Digests(*first.group->Snapshot("b"));
		for (const auto& e : Digests(*second.Snapshot("a"))) ma[e.first] = e.second;
		for (const auto& e : Digests(*second.Snapshot("b"))) mb[e.first] = e.second;
		Check(ma == ra && mb == rb, "stop / resume of the whole group is byte-identical");
		// M7 prerequisites: the group streamed (index + member streams) resumes identically.
		MemoryCheckpointSink sink;
		Check(first.group->CheckpointTo(sink, error), "streamed group checkpoint", error);
		SimulationGroup third;
		MemoryCheckpointSource source(sink.bytes);
		Check(third.AddMember("a", Make(OscillatorSolver::Id), Oscillator(MA, KA, KC, UA, 0, 0.05, 21, 10), error) &&
			third.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, KB, KC, 0, VB, 0.05, 21, 10), error) &&
			third.Connect({"a", "state", "b", "partner"}, error) && third.Connect({"b", "state", "a", "partner"}, error) &&
			third.Configure(p, EmptySceneInputs(), error) && third.RestoreFrom(source, error) && third.Run(error),
			"restore the streamed group and finish", error);
		auto sa = Digests(*first.group->Snapshot("a")), sb = Digests(*first.group->Snapshot("b"));
		for (const auto& e : Digests(*third.Snapshot("a"))) sa[e.first] = e.second;
		for (const auto& e : Digests(*third.Snapshot("b"))) sb[e.first] = e.second;
		Check(sa == ra && sb == rb, "stop / resume of the group through its stream is byte-identical");
		Bytes cut(sink.bytes.begin(), sink.bytes.end() - 3);
		MemoryCheckpointSource shortSource(cut);
		SimulationGroup fourth;
		Check(fourth.AddMember("a", Make(OscillatorSolver::Id), Oscillator(MA, KA, KC, UA, 0, 0.05, 21, 10), error) &&
			fourth.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, KB, KC, 0, VB, 0.05, 21, 10), error) &&
			fourth.Connect({"a", "state", "b", "partner"}, error) && fourth.Connect({"b", "state", "a", "partner"}, error) &&
			fourth.Configure(p, EmptySceneInputs(), error) && !fourth.RestoreFrom(shortSource, error), "a truncated group stream is refused");
		// A state of another configuration is refused.
		SimulationGroup other;
		GroupPolicy q = p; q.convergenceTolerance = 1e-5;
		Check(other.AddMember("a", Make(OscillatorSolver::Id), Oscillator(MA, KA, KC, UA, 0, 0.05, 21, 10), error) &&
			other.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, KB, KC, 0, VB, 0.05, 21, 10), error) &&
			other.Connect({"a", "state", "b", "partner"}, error) && other.Connect({"b", "state", "a", "partner"}, error) &&
			other.Configure(q, EmptySceneInputs(), error) && !other.Restore(state, error), "a foreign group state is refused");
	}
	// ---------------------------------------------------------------- keys and labels
	{
		GroupPolicy gs;
		SolverDescription alone;
		Check(Make(OscillatorSolver::Id)->Configure(Oscillator(MA, KA, KC, UA, 0, 0.05, 21, 10), EmptySceneInputs(), alone, error) &&
			PrepareCacheDescription(alone, EmptySceneInputs(), "", error), "standalone", error);
		// One-way a -> b: a keeps its standalone key, b's key covers a.
		auto oneWay = [&](double kcA, double kbB, const GroupPolicy& p, std::string& keyA, std::string& keyB) {
			SimulationGroup g;
			bool ok = g.AddMember("a", Make(OscillatorSolver::Id), Oscillator(MA, KA, kcA, UA, 0, 0.05, 21, 10), error) &&
				g.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, kbB, KC, 0, VB, 0.05, 21, 10), error) &&
				g.Connect({"a", "state", "b", "partner"}, error) && g.Configure(p, EmptySceneInputs(), error);
			keyA = ok ? g.Description("a")->cache.key : ""; keyB = ok ? g.Description("b")->cache.key : "";
			return ok;
		};
		std::string a1, b1, a2, b2, a3, b3, a4, b4;
		Check(oneWay(KC, KB, gs, a1, b1), "one-way group", error);
		Check(a1 == alone.cache.key, "the upstream of a one-way coupling keeps its standalone key");
		Check(b1 != a1 && b1 != alone.cache.key, "the downstream key covers the coupling");
		Check(oneWay(KC*1.5, KB, gs, a2, b2) && b2 != b1, "an upstream change makes the downstream stale");
		Check(oneWay(KC, KB*1.5, gs, a3, b3) && a3 == a1 && b3 != b1, "a downstream change leaves the upstream key alone");
		GroupPolicy jac; jac.order = ExchangeOrder::Jacobi;
		Check(oneWay(KC, KB, jac, a4, b4) && a4 == a1 && b4 != b1, "the policy is part of the coupled key");
		// Two-way: both keys change with either member.
		auto pair1 = Pair(gs, 0.05, 21, 10);
		auto pair2 = Pair(gs, 0.05, 21, 10, KC*1.5);
		Check(pair1.group->Description("a")->cache.key != pair2.group->Description("a")->cache.key &&
			pair1.group->Description("b")->cache.key != pair2.group->Description("b")->cache.key, "two-way: both keys follow both members");
		// Labels: staggered is preview; implicit with registered passing evidence is predictive.
		Check(pair1.group->MemberFidelity("a") == "preview" && !pair1.group->CouplingLimit("a").empty(), "staggered coupling is preview");
		Check(RegisterCouplingEvidence("direct", [](Evidence& e, std::string&) {
			EvidenceCase c; c.id = "test-coupling"; c.error = 0; c.tolerance = 1; c.passed = true;
			c.digest = EvidenceDigest(c.id, V::MapValue({}), 0, 1, true);
			e.fidelity = "predictive"; e.cases = {c}; e.conditions = {{"problem", {"oscillators"}}}; e.scope = "test coupling";
			return true; }, error), "register test coupling evidence", error);
		GroupPolicy imp; imp.subIterations = 20; imp.convergenceTolerance = 1e-6;
		auto pair3 = Pair(imp, 0.05, 21, 10);
		Check(pair3.group->MemberFidelity("a") == "predictive" && pair3.group->MemberFidelity("b") == "predictive",
			"implicit coupling with passing evidence is predictive", pair3.group->CouplingLimit("a"));
		const auto& cond = pair3.group->Description("a")->cache.evidenceConditions;
		bool hasCoupling = false;
		for (const auto& c : cond) hasCoupling = hasCoupling || (c.first == "coupling" && c.second == std::vector<std::string>{"implicit-gauss-seidel"});
		Check(hasCoupling, "the coupling condition joins the member's evidence");
		GroupPolicy loose = imp; loose.convergenceTolerance = 1e-4;
		auto pair4 = Pair(loose, 0.05, 21, 10);
		Check(pair4.group->MemberFidelity("a") == "preview", "a loose implicit tolerance is preview");
	}
	// ---------------------------------------------------------------- automatic unit adapter
	{
		GroupPolicy gs; gs.subIterations = 30; gs.convergenceTolerance = 1e-6;
		auto metres = Pair(gs, 0.05, 21, 10);
		auto mixed = Pair(gs, 0.05, 21, 10, KC, "cm");
		Check(metres.ok && mixed.ok && metres.group->Run(error) && mixed.group->Run(error), "runs", error);
		const double da = std::fabs(LastDisplacement(*metres.group, "a") - LastDisplacement(*mixed.group, "a"));
		const double db = std::fabs(LastDisplacement(*metres.group, "b") - LastDisplacement(*mixed.group, "b", 100));
		Check(da < 1e-6 && db < 1e-6, "a cm partner through the automatic unit_scale adapter matches the m run", std::to_string(std::max(da, db)));
	}
	// ---------------------------------------------------------------- a cached member equals a live upstream
	{
		GroupPolicy gs;
		SimulationGroup live;
		Check(live.AddMember("a", Make(OscillatorSolver::Id), Oscillator(MA, KA, KC, UA, 0, 0.05, 21, 10), error) &&
			live.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, KB, KC, 0, VB, 0.05, 21, 10), error) &&
			live.Connect({"a", "state", "b", "partner"}, error) && live.Configure(gs, EmptySceneInputs(), error) &&
			live.Start(error) && live.Run(error), "live one-way", error);
		SimulationGroup cached;
		Check(cached.AddCachedMember("a", live.Snapshot("a"), error) &&
			cached.AddMember("b", Make(OscillatorSolver::Id), Oscillator(MB, KB, KC, 0, VB, 0.05, 21, 10), error) &&
			cached.Connect({"a", "state", "b", "partner"}, error) && cached.Configure(gs, EmptySceneInputs(), error) &&
			cached.Start(error) && cached.Run(error), "cached one-way", error);
		Check(Digests(*cached.Snapshot("b")) == Digests(*live.Snapshot("b")), "fed from a cache = fed live (Gauss-Seidel), byte for byte");
		Check(cached.Description("b")->cache.key != live.Description("b")->cache.key, "and keyed by the cache's key, not the live member");
	}
	// ---------------------------------------------------------------- reference solvers: group = CachedPortFeed
	{
		const V upstream = V::MapValue({{"quantity", V::String("dye rate")}, {"units", V::String("1/s")}, {"frames", V::Unsigned(8)}});
		const V downstream = V::MapValue({{"quantity", V::String("dye")}, {"units", V::String("1")}, {"frames", V::Unsigned(8)}});
		InProcessHost a(Make(AdvectionDiffusionSolver::Id));
		Check(a.Configure(upstream, EmptySceneInputs(), error) && a.Start(error) && a.StepToIndex(100, error), "upstream bake", error);
		CachedPortFeed feed(a.Snapshot(), CodecBudget);
		feed.Bind("source", "field");
		InProcessHost b(Make(AdvectionDiffusionSolver::Id));
		b.SetPorts(&feed);
		Check(b.Configure(downstream, EmptySceneInputs(), error) && b.Start(error) && b.StepToIndex(100, error), "fed bake", error);
		SimulationGroup g;
		GroupPolicy jac; jac.order = ExchangeOrder::Jacobi;
		Check(g.AddCachedMember("up", a.Snapshot(), error) &&
			g.AddMember("down", Make(AdvectionDiffusionSolver::Id), downstream, error) &&
			g.Connect({"up", "field", "down", "source"}, error) && g.Configure(jac, EmptySceneInputs(), error) &&
			g.Start(error) && g.Run(error), "reference solvers in a group", error);
		Check(Digests(*g.Snapshot("down")) == Digests(*b.Snapshot()), "a Jacobi group over a cache equals CachedPortFeed byte for byte");
		Check(g.Description("down")->cache.key != b.Description().cache.key, "the group keys the port feed (the M4 gap)");
		// Refusals.
		SimulationGroup bad;
		Check(bad.AddMember("m", Make(MembraneSolver::Id), V::MapValue({}), error) &&
			bad.AddMember("d", Make(AdvectionDiffusionSolver::Id), downstream, error) &&
			bad.Connect({"m", "surface", "d", "source"}, error) && !bad.Configure(GroupPolicy(), EmptySceneInputs(), error),
			"incompatible ports without an adapter are refused", error);
		SimulationGroup twice;
		Check(twice.AddMember("x", Make(OscillatorSolver::Id), V::MapValue({}), error) && !twice.AddMember("x", Make(OscillatorSolver::Id), V::MapValue({}), error),
			"a duplicate member is refused");
	}
	if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
	std::cout << "SimulationGroupTest: all checks passed\n";
	return 0;
}

} // namespace Suite_SimulationGroupTest

// ============================================================================
//  Sub-suite: SimulationGroupSceneTest (from SimulationGroupSceneTest.cpp)
// ============================================================================
namespace Suite_SimulationGroupSceneTest {
// Simulation M6, scene side: `rigid_simulation` (generated from the rigid
// schema), `simulation_group`, `port_source` and the cloth's `collider_port`;
// planning (coupled keys and labels, group state), `rise-sim bake <scene>
// <group>` equal to the same group driven programmatically, staleness through
// a coupling and through a cached port feed (the M4 gap), stop / resume of a
// group bake, round trip of the sample scene.



namespace {
using namespace RISE;
using namespace RISE::Simulation;
namespace fs = std::filesystem;
using V = RISECBOR64::Value;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << (detail.empty() ? "" : " -- " + detail) << "\n"; }
}
void WriteText(const fs::path& path, const std::string& text) { std::ofstream f(path, std::ios::binary | std::ios::trunc); f << text; }
int Worker(const std::vector<std::string>& args, std::string* output = nullptr)
{
	std::ostringstream out, err;
	const int code = WorkerMain(args, out, err);
	if (output) *output = out.str() + err.str();
	return code;
}
struct Scene {
	IJobPriv* job = nullptr;
	~Scene() { if (job) job->release(); }
	Job* J() const { return dynamic_cast<Job*>(job); }
};
bool Load(const fs::path& path, Scene& s) { return RISE_CreateJobPriv(&s.job) && s.job && s.job->LoadAsciiSceneViaCst(path.string().c_str()); }
std::vector<SceneSimulationStatus> Statuses(Scene& s)
{
	std::vector<SceneSimulationStatus> out;
	std::string error;
	if (!s.J() || !s.J()->DescribeSimulations(out, error)) Check(false, "describe", error);
	return out;
}
const SceneSimulationStatus* Find(const std::vector<SceneSimulationStatus>& all, const std::string& n)
{
	for (const auto& s : all) if (s.name == n) return &s;
	return nullptr;
}
std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const IReadOnlyCacheSnapshot& s)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> out;
	for (const auto& e : s.Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}
std::map<std::pair<std::int64_t,std::string>,std::string> DiskDigests(const fs::path& dir)
{
	CacheSnapshot s;
	std::string error;
	if (!CacheSnapshot::Open(dir, std::size_t(64) << 20, s, error)) return {};
	return Digests(s);
}

// Where a simulation without `cache` bakes (the per-user default, SimulationProcess.h).
fs::path Default(const fs::path& scene, const std::string& name)
{
	std::string error;
	return DefaultSimulationCachePath(scene, name, error);
}

std::string SceneText(const std::string& mass, const std::string& group, const std::string& sheetExtra = "")
{
	return "RISE ASCII SCENE 7\n"
		"pinhole_camera\n{\n\tlocation\t1.2 0.8 1.6\n\tlookat\t0 0 0\n\tup\t0 1 0\n\tfov\t40\n}\n"
		"sphere_geometry\n{\n\tname\tgeo_ball\n\tradius\t0.1\n}\n"
		"standard_object\n{\n\tname\tball\n\tgeometry\tgeo_ball\n\tposition\t0 0.15 0\n}\n"
		"rigid_simulation\n{\n\tname\tdrop\n\tframes\t7\n\tbody_object\tball mass " + mass + "\n}\n"
		"cloth_simulation\n{\n\tname\tsheet\n\tsize_u\t0.6\n\tsize_v\t0.6\n\tvertices_u\t9\n\tvertices_v\t9\n\tframes\t7\n"
		"\torigin\t-0.3 0 0.3\n\tpin\tu0v0\n\tpin\tu1v0\n\tpin\tu0v1\n\tpin\tu1v1\n\tcollider_port\tball\n" + sheetExtra + "}\n" + group;
}
// The trampoline with the ball following its body (`transform_source`), as the sample scene has it.
std::string FollowerScene(const std::string& y)
{
	return "RISE ASCII SCENE 7\n"
		"pinhole_camera\n{\n\tlocation\t1.2 0.8 1.6\n\tlookat\t0 0 0\n\tup\t0 1 0\n\tfov\t40\n}\n"
		"sphere_geometry\n{\n\tname\tgeo_ball\n\tradius\t0.1\n}\n"
		"rigid_simulation\n{\n\tname\tdrop\n\tframes\t7\n\tbody_object\tball mass 0.05\n}\n"
		"standard_object\n{\n\tname\tball\n\tgeometry\tgeo_ball\n\tposition\t0 " + y + " 0\n\ttransform_source\tdrop.bodies[ball]\n}\n"
		"cloth_simulation\n{\n\tname\tsheet\n\tsize_u\t0.6\n\tsize_v\t0.6\n\tvertices_u\t9\n\tvertices_v\t9\n\tframes\t7\n"
		"\torigin\t-0.3 0 0.3\n\tpin\tu0v0\n\tpin\tu1v0\n\tpin\tu0v1\n\tpin\tu1v1\n\tcollider_port\tball\n}\n"
		"simulation_group\n{\n\tname\ttramp\n\tmembers\tdrop\n\tmembers\tsheet\n"
		"\tconnect\tdrop.body_state -> sheet.collider_surface via rigid_surface body=ball\n"
		"\tconnect\tsheet.collider_reaction -> drop.body_load via contact_reaction targets=ball\n"
		"\tpolicy\timplicit\n\tmember_order\tdrop sheet\n\ttolerance\t1e-6\n\tabsolute_tolerance\t1e-4\n}\n";
}
double BallHeight(Scene& s)
{
	IObject* ball = const_cast<IObjectManager*>(s.J()->GetScene()->GetObjects())->GetItem("ball");
	return ball ? ball->GetFinalTransformMatrix()._31 : -1e9;
}

const char* Group =
	"simulation_group\n{\n\tname\ttramp\n\tmembers\tdrop\n\tmembers\tsheet\n"
	"\tconnect\tdrop.body_state -> sheet.collider_surface via rigid_surface body=ball\n"
	"\tconnect\tsheet.collider_reaction -> drop.body_load via contact_reaction targets=ball\n"
	"\tpolicy\timplicit\n\tmember_order\tdrop sheet\n\ttolerance\t1e-6\n\tabsolute_tolerance\t1e-4\n}\n";
}

int Run()
{
	std::string error;
	Check(RegisterBuiltinSolvers(error), "register", error);
	const fs::path root = RISE::TestSupport::ScratchRunDir("rise_sim_group_scene_", "suite");
	std::error_code ec;
	fs::create_directories(root, ec);
	fs::permissions(root, fs::perms::owner_all, fs::perm_options::replace, ec);
#ifndef _WIN32
	// Scenes without `cache` bake into the per-user default: not the real one (the harness sets it per test).
	::setenv("RISE_SIMULATION_CACHE_DIR", (root/"user-cache").string().c_str(), 0);
#endif
	// ---------------------------------------------------------------- plan
	const fs::path scene = root/"tramp.RISEscene";
	WriteText(scene, SceneText("0.05", Group));
	std::string groupKey, sheetKey, dropKey;
	{
		Scene s;
		Check(Load(scene, s), "the group scene loads");
		const auto st = Statuses(s);
		const auto *drop = Find(st, "drop"), *sheet = Find(st, "sheet"), *tramp = Find(st, "tramp");
		Check(drop && sheet && tramp, "three simulations");
		if (!drop || !sheet || !tramp) return 1;
		Check(drop->keyword == "rigid_simulation" && drop->solverId == "rigid.bodies", "rigid_simulation chunk", drop->error);
		Check(tramp->keyword == "simulation_group" && tramp->state == SceneSimulationState::Missing, "the group is missing", tramp->error);
		Check(tramp->upstream == std::vector<std::string>({"drop", "sheet"}), "the group depends on its members");
		Check(!drop->expectedKey.empty() && !sheet->expectedKey.empty(), "coupled keys planned", sheet->error);
		dropKey = drop->expectedKey; sheetKey = sheet->expectedKey;
		// The coupled key differs from the standalone one.
		WriteText(root/"alone.RISEscene", SceneText("0.05", ""));
		Scene a;
		Check(Load(root/"alone.RISEscene", a), "standalone scene");
		const auto sa = Statuses(a);
		Check(Find(sa, "drop") && Find(sa, "drop")->expectedKey != dropKey, "the group's coupling enters the member keys");
		// The descriptor: generated from the schema.
		std::vector<SceneSimulationSpec> specs = s.J()->SimulationSpecs();
		Check(specs.size() == 3 && specs[2].parameters.Find("connect") && specs[2].parameters.Find("connect")->GetArray().size() == 2,
			"the group's fields are recorded");
	}
	// ---------------------------------------------------------------- one coupled rule (Phase 0 slice 1f)
	{
		// SceneSimulationCoupled: a group member, or a simulation with port_source lines.
		// SceneCoupledRunOf: the run rise-sim bakes it in (and live playback refuses it).
		const fs::path dir = root/"coupled";
		fs::create_directories(dir, ec);
		const std::string feed = "\tport_source\tcollider_surface from drop.bodies via rigid_surface body=ball\n";
		WriteText(dir/"group.RISEscene", SceneText("0.05", Group));
		WriteText(dir/"alone.RISEscene", SceneText("0.05", ""));
		WriteText(dir/"fed.RISEscene", SceneText("0.05", "", feed));
		Scene g, a, f;
		Check(Load(dir/"group.RISEscene", g) && Load(dir/"alone.RISEscene", a) && Load(dir/"fed.RISEscene", f),
			"the coupled-rule scenes load");
		if (g.J() && a.J() && f.J()) {
			const auto gs = g.J()->SimulationSpecs(), as = a.J()->SimulationSpecs(), fs_ = f.J()->SimulationSpecs();
			auto spec = [](const std::vector<SceneSimulationSpec>& specs, const std::string& n) -> const SceneSimulationSpec* {
				for (const auto& s : specs) if (s.name == n) return &s;
				return nullptr;
			};
			const SceneSimulationSpec *gDrop = spec(gs, "drop"), *gSheet = spec(gs, "sheet"), *gTramp = spec(gs, "tramp");
			const SceneSimulationSpec *aDrop = spec(as, "drop"), *aSheet = spec(as, "sheet");
			const SceneSimulationSpec *fDrop = spec(fs_, "drop"), *fSheet = spec(fs_, "sheet");
			Check(gDrop && gSheet && gTramp && aDrop && aSheet && fDrop && fSheet, "the simulations are declared");
			if (gDrop && gSheet && gTramp && aDrop && aSheet && fDrop && fSheet) {
				Check(SceneSimulationCoupled(gs, *gDrop) && SceneSimulationCoupled(gs, *gSheet) &&
					SceneCoupledRunOf(gs, *gDrop) == gTramp && SceneCoupledRunOf(gs, *gSheet) == gTramp,
					"group members are coupled, and run in their group");
				Check(SceneCoupledRunOf(gs, *gTramp) == gTramp, "a group is its own coupled run");
				Check(!SceneSimulationCoupled(as, *aDrop) && !SceneSimulationCoupled(as, *aSheet) &&
					!SceneCoupledRunOf(as, *aDrop) && !SceneCoupledRunOf(as, *aSheet), "uncoupled simulations have no coupled run");
				Check(SceneSimulationCoupled(fs_, *fSheet) && SceneCoupledRunOf(fs_, *fSheet) == fSheet,
					"a port_source simulation is coupled, and is its own coupled run");
				Check(!SceneSimulationCoupled(fs_, *fDrop) && !SceneCoupledRunOf(fs_, *fDrop),
					"the simulation it reads is not coupled by that");
			}
			// The status offers live playback (interactive) only for an uncoupled simulation.
			const auto gst = Statuses(g), ast = Statuses(a);
			Check(Find(ast, "drop") && Find(ast, "drop")->interactive && Find(ast, "sheet") && Find(ast, "sheet")->interactive,
				"uncoupled rigid and cloth simulations are interactive");
			Check(Find(gst, "drop") && !Find(gst, "drop")->interactive && Find(gst, "sheet") && !Find(gst, "sheet")->interactive &&
				!Find(gst, "drop")->expectedKey.empty(), "group members are configured but not offered as interactive");
		}
		// A group member with port_source lines of its own would be coupled twice: the group refuses it,
		// in planning and in rise-sim (before, the group's bake ignored the member's port_source).
		WriteText(dir/"twice.RISEscene", SceneText("0.05", Group, feed));
		Scene t;
		Check(Load(dir/"twice.RISEscene", t), "the twice-coupled scene loads");
		if (t.J()) {
			const auto st = Statuses(t);
			const SceneSimulationStatus* tramp = Find(st, "tramp");
			Check(tramp && tramp->expectedKey.empty() &&
				tramp->error.find("member sheet has port_source lines") != std::string::npos,
				"planning refuses a group whose member also has port_source lines", tramp ? tramp->error : "");
			const SceneSimulationStatus* sheet = Find(st, "sheet");
			Check(sheet && sheet->expectedKey.empty() && sheet->state == SceneSimulationState::Failed &&
				sheet->error.find("member of simulation_group tramp cannot have port_source lines") != std::string::npos,
				"and the member shows why, with no key of its own", sheet ? sheet->error : "");
			// Doc 93 P5's limits of a status: over them nothing is configured, and what is too large is left
			// `unchecked`.  The refusal does not depend on a size, so it stays the state of the member and
			// of the group.  (A fresh load: the first one's graph serves what it configured.)
			Scene t2;
			Check(Load(dir/"twice.RISEscene", t2) && t2.J(), "the twice-coupled scene loads again");
			if (t2.J()) {
				t2.J()->SimulationGraph().ForTest_SetInteractiveLimits(0, 0);
				const auto over = Statuses(t2);
				const SceneSimulationStatus *oTramp = Find(over, "tramp"), *oSheet = Find(over, "sheet"), *oDrop = Find(over, "drop");
				Check(oDrop && oDrop->notEvaluated, "(premise) over the limits the member drop is not evaluated", oDrop ? oDrop->error : "");
				Check(oSheet && !oSheet->notEvaluated && oSheet->state == SceneSimulationState::Failed &&
					oSheet->error.find("member of simulation_group tramp cannot have port_source lines") != std::string::npos,
					"over the limits the twice-coupled member still shows its refusal, not `unchecked`", oSheet ? oSheet->error : "");
				Check(oTramp && !oTramp->notEvaluated && oTramp->expectedKey.empty() &&
					oTramp->error.find("member sheet has port_source lines") != std::string::npos,
					"and so does its group", oTramp ? oTramp->error : "");
			}
		}
		std::string out;
		Check(Worker({"bake", (dir/"twice.RISEscene").string(), "tramp"}, &out) == WorkerFailed &&
			out.find("member sheet has port_source lines") != std::string::npos, "rise-sim refuses to bake it", out);
	}
	// ---------------------------------------------------------------- bake = programmatic group
	{
		std::string out;
		const int code = Worker({"bake", scene.string(), "tramp"}, &out);
		Check(code == WorkerFinished, "rise-sim bake <scene> <group>", out);
		Scene s;
		Check(Load(scene, s), "reload");
		const auto st = Statuses(s);
		Check(Find(st, "tramp") && Find(st, "tramp")->state == SceneSimulationState::Complete, "the group is complete");
		Check(Find(st, "sheet") && Find(st, "sheet")->state == SceneSimulationState::Complete && Find(st, "sheet")->expectedKey == sheetKey,
			"members complete with their coupled keys");
		Check(fs::exists(Default(scene, "sheet")/kGroupManifestName) && fs::exists(Default(scene, "drop")/kGroupManifestName),
			"each member cache carries the group manifest");
		// The same group, driven programmatically from the plans, in memory.
		std::vector<SceneSimulationPlan> plans;
		std::vector<SceneSimulationSpec> specs;
		Check(s.J()->PlanSimulations(plans, specs, error), "plan", error);
		const SceneSimulationSpec* g = nullptr;
		for (const auto& x : specs) if (x.name == "tramp") g = &x;
		SimulationGroup group;
		Check(g && BuildSceneGroup(*g, plans, group, error) && group.Start(error) && group.Run(error), "programmatic group", error);
		Check(DiskDigests(Default(scene, "sheet")).size() == 7 && DiskDigests(Default(scene, "drop")).size() == 7, "seven frames each");
		Check(Digests(*group.Snapshot("sheet")) == DiskDigests(Default(scene, "sheet")) &&
			Digests(*group.Snapshot("drop")) == DiskDigests(Default(scene, "drop")), "the scene bake equals the programmatic group byte for byte");
		Check(Worker({"bake", scene.string(), "sheet"}, &out) == WorkerFinished && out.find("up to date") != std::string::npos,
			"naming a member bakes (here: skips) its group", out);
	}
	// ---------------------------------------------------------------- staleness through the coupling
	{
		WriteText(scene, SceneText("0.08", Group));
		Scene s;
		Check(Load(scene, s), "edited scene");
		const auto st = Statuses(s);
		Check(Find(st, "drop")->state == SceneSimulationState::Stale && Find(st, "sheet")->state == SceneSimulationState::Stale &&
			Find(st, "tramp")->state == SceneSimulationState::Stale, "editing one member makes both members and the group stale");
		// Each member says why: the edited one names its parameter, the other names the member that changed.
		const std::string dropWhy = Find(st, "drop")->staleReason, sheetWhy = Find(st, "sheet")->staleReason,
			trampWhy = Find(st, "tramp")->staleReason;
		Check(dropWhy.find("parameters changed (") == 0 && dropWhy != "parameters changed ()", "the edited member names the parameters that changed", dropWhy);
		Check(sheetWhy == "member drop: " + dropWhy, "the other member names the member that changed, and why", sheetWhy);
		Check(trampWhy.find("drop: " + dropWhy) != std::string::npos && trampWhy.find("sheet: member drop") != std::string::npos,
			"the group lists its stale members' reasons", trampWhy);
		// Stop after two macro steps, then resume: equal to an uninterrupted bake.
		std::string out;
		Check(Worker({"bake", scene.string(), "tramp", "--stop-after-frames", "2"}, &out) == WorkerStopped, "stopped bake", out);
		Check(fs::exists(Default(scene, "tramp")/"rise-sim.group.checkpoint"), "a group checkpoint");
		Check(Worker({"resume", scene.string(), "tramp"}, &out) == WorkerFinished, "resume the group", out);
		const auto resumed = DiskDigests(Default(scene, "sheet"));
		Check(resumed.size() == 7, "the resumed bake has every frame");
		Check(Worker({"bake", scene.string(), "tramp", "--force"}, &out) == WorkerFinished, "uninterrupted rebake", out);
		Check(resumed == DiskDigests(Default(scene, "sheet")), "stop / resume of a scene group bake equals the uninterrupted bake");
	}
	// ---------------------------------------------------------------- group member stale reasons (the cache is current for mass 0.08)
	{
		Scene s;
		WriteText(scene, SceneText("0.08", Group));
		Check(Load(scene, s), "scene for reasons");
		Check(Find(Statuses(s), "drop")->state == SceneSimulationState::Complete, "the rebaked group is complete");
		// Only the cloth's parameter: the rigid member blames it, the cloth names its own.
		Scene c;
		WriteText(scene, SceneText("0.08", Group, "\tsubsteps\t3\n"));
		Check(Load(scene, c), "scene with a cloth edit");
		auto st = Statuses(c);
		Check(Find(st, "sheet")->staleReason.find("parameters changed (substeps") == 0, "the cloth names substeps", Find(st, "sheet")->staleReason);
		Check(Find(st, "drop")->staleReason.find("member sheet: parameters changed (substeps") == 0, "the rigid member names the cloth's change",
			Find(st, "drop")->staleReason);
		// A change to the coupling only (the group's policy): neither member's parameters differ.
		std::string text = SceneText("0.08", Group);
		const std::size_t at = text.find("tolerance\t1e-6");
		Check(at != std::string::npos, "the group text carries its tolerance");
		text.replace(at, 14, "tolerance\t1e-5");
		WriteText(scene, text);
		Scene t;
		Check(Load(scene, t), "scene with a coupling edit");
		st = Statuses(t);
		Check(Find(st, "drop")->state == SceneSimulationState::Stale && Find(st, "drop")->staleReason.find("coupling changed") == 0,
			"a coupling edit is reported as such", Find(st, "drop")->staleReason);
		Check(Find(st, "sheet")->staleReason.find("coupling changed") == 0, "for both members", Find(st, "sheet")->staleReason);
		WriteText(scene, SceneText("0.08", Group));
	}
	// ---------------------------------------------------------------- scrubbing a baked group with a transform follower
	{
		const fs::path follow = root/"follow";
		fs::create_directories(follow, ec);
		const fs::path fscene = follow/"f.RISEscene";
		WriteText(fscene, FollowerScene("0.4"));
		std::string out;
		Check(Worker({"bake", fscene.string(), "tramp"}, &out) == WorkerFinished, "bake the follower group", out);
		Scene s;
		Check(Load(fscene, s), "load the baked follower group");
		auto st = Statuses(s);
		const auto done = [&](const std::vector<SceneSimulationStatus>& all) {
			return Find(all, "drop") && Find(all, "sheet") && Find(all, "tramp") &&
				Find(all, "drop")->state == SceneSimulationState::Complete && Find(all, "sheet")->state == SceneSimulationState::Complete &&
				Find(all, "tramp")->state == SceneSimulationState::Complete;
		};
		Check(done(st), "the baked group is complete after load", Find(st, "drop") ? Find(st, "drop")->staleReason : "");
		const std::string dropKey0 = Find(st, "drop") ? Find(st, "drop")->expectedKey : "";
		Check(std::fabs(BallHeight(s) - 0.4) < 1e-9, "the follower is at its authored pose before a scrub", std::to_string(BallHeight(s)));
		// Scrub: the cache's keys move the ball.
		s.J()->GetScene()->SetSceneTimeForPreview(0.15);
		Check(BallHeight(s) < 0.4 - 1e-3, "the scrub moved the follower to the simulated pose", std::to_string(BallHeight(s)));
		st = Statuses(s);
		Check(done(st), "after a scrub the caches are still complete (the inputs are the authored ones)",
			(Find(st, "drop") ? Find(st, "drop")->staleReason : "") + " | " + (Find(st, "sheet") ? Find(st, "sheet")->staleReason : ""));
		Check(Find(st, "drop") && Find(st, "drop")->expectedKey == dropKey0, "and the key is the same");
		s.J()->GetScene()->SetSceneTimeForPreview(0.0);
		Check(done(Statuses(s)), "back at the first frame too");
		// A genuine authored edit of the object's transform makes it stale.
		WriteText(fscene, FollowerScene("0.45"));
		Scene e;
		Check(Load(fscene, e), "load the edited follower group");
		st = Statuses(e);
		Check(Find(st, "drop") && Find(st, "drop")->state == SceneSimulationState::Stale &&
			Find(st, "sheet") && Find(st, "sheet")->state == SceneSimulationState::Stale,
			"an authored edit of the body's position makes the caches stale", Find(st, "drop") ? Find(st, "drop")->staleReason : "");
		e.J()->GetScene()->SetSceneTimeForPreview(0.15);
		st = Statuses(e);
		Check(Find(st, "drop") && Find(st, "drop")->state == SceneSimulationState::Stale, "and a scrub does not change that");
	}
	// ---------------------------------------------------------------- a partial cache with no job record
	{
		// An in-app recording that stopped before the run ended leaves a partial cache written by the host alone
		// (no job record): a bake replaces it instead of failing on the missing record.
		const fs::path solo = root/"solo";
		fs::create_directories(solo, ec);
		const fs::path sscene = solo/"s.RISEscene";
		WriteText(sscene, SceneText("0.05", ""));
		std::string out;
		Check(Worker({"bake", sscene.string(), "drop", "--stop-after-frames", "2"}, &out) == WorkerStopped, "a stopped solo bake", out);
		const fs::path cacheDir = Default(sscene, "drop");
		Check(InspectCache(cacheDir, std::size_t(64) << 20, error) == CacheState::Partial, "the cache is partial", error);
		std::error_code rc;
		Check(fs::remove(cacheDir/"rise-sim.job.cbor", rc), "drop its job record");
		Check(Worker({"bake", sscene.string(), "drop"}, &out) == WorkerFinished, "a bake over a partial cache with no job record succeeds", out);
		Check(InspectCache(cacheDir, std::size_t(64) << 20, error) == CacheState::Complete, "and the cache is complete", error);
		Check(DiskDigests(cacheDir).size() == 7, "with all seven frames");
	}
	// ---------------------------------------------------------------- port_source from a cache (the M4 gap)
	{
		const fs::path one = root/"oneway";
		fs::create_directories(one, ec);
		const std::string feed = "\tport_source\tcollider_surface from drop.bodies via rigid_surface body=ball\n";
		WriteText(one/"s.RISEscene", SceneText("0.05", "", feed));
		std::string out;
		Check(Worker({"bake", (one/"s.RISEscene").string(), "sheet"}, &out) == WorkerFinished, "bake a port_source sheet (drop first)", out);
		Scene s;
		Check(Load(one/"s.RISEscene", s), "load");
		auto st = Statuses(s);
		Check(Find(st, "sheet")->state == SceneSimulationState::Complete && Find(st, "sheet")->upstream == std::vector<std::string>({"drop"}) ,
			"complete; the port source is an upstream", Find(st, "sheet")->error);
		const std::string before = Find(st, "sheet")->expectedKey;
		WriteText(one/"s.RISEscene", SceneText("0.08", "", feed));
		Check(Worker({"bake", (one/"s.RISEscene").string(), "drop"}, &out) == WorkerFinished, "rebake the upstream", out);
		Scene t;
		Check(Load(one/"s.RISEscene", t), "load");
		st = Statuses(t);
		Check(Find(st, "sheet")->state == SceneSimulationState::Stale && Find(st, "sheet")->expectedKey != before,
			"a cache-fed port enters the downstream key: an upstream change makes it stale");
	}
	// ---------------------------------------------------------------- a cloth that cannot take a gas (cloth.shell m3a.11)
	{
		// air_model normal (or a vacuum) with surface_air connected is refused before anything is baked: the upstream
		// (here a cheap rigid drop; in a showcase an hours-long fire) is not baked first only to fail at the first step.
		const fs::path pre = root/"preflight";
		fs::create_directories(pre, ec);
		for (const std::string& extra : {std::string("\tair_model\tnormal\n"), std::string("\tdrag_coefficient\t0\n")}) {
			WriteText(pre/"s.RISEscene", SceneText("0.05", "", extra + "\tport_source\tsurface_air from drop.bodies via gas_sample\n"));
			std::string out;
			Check(Worker({"bake", (pre/"s.RISEscene").string(), "sheet"}, &out) == WorkerFailed &&
				(out.find("air_model plate") != std::string::npos || out.find("vacuum") != std::string::npos) &&
				!fs::exists(Default(pre/"s.RISEscene", "drop")), "a cloth that cannot take a gas is refused before its upstream bakes", out);
			Scene s;
			Check(Load(pre/"s.RISEscene", s), "load the preflight scene");
			std::string why;
			Check(!SceneCouplingPreflight(s.J()->SimulationSpecs()[1], s.J()->SimulationSpecs(), why) && why.find("sheet: surface_air") == 0,
				"SceneCouplingPreflight names the cloth and the reason", why);
		}
		WriteText(pre/"s.RISEscene", SceneText("0.05", "", "\tport_source\tsurface_air from drop.bodies via gas_sample\n"));
		Scene ok;
		std::string why;
		Check(Load(pre/"s.RISEscene", ok) && SceneCouplingPreflight(ok.J()->SimulationSpecs()[1], ok.J()->SimulationSpecs(), why),
			"the default plate model passes the preflight", why);
	}
	// ---------------------------------------------------------------- the sample scene round-trips
	{
		const fs::path sample = fs::current_path()/"scenes"/"Tests"/"Simulation"/"rigid_cloth_trampoline.RISEscene";
		const fs::path copy = root/"sample.RISEscene";
		fs::copy_file(sample, copy, fs::copy_options::overwrite_existing, ec);
		Scene a;
		Check(Load(copy, a) && a.J()->GetCstDocument(), "the sample scene loads");
		if (a.J() && a.J()->GetCstDocument()) {
			WriteText(root/"sample_saved.RISEscene", RISE::Cst::SerializeCst(*a.J()->GetCstDocument()));
			Scene b;
			Check(Load(root/"sample_saved.RISEscene", b), "the saved sample loads");
			const auto sa = a.J()->SimulationSpecs(), sb = b.J()->SimulationSpecs();
			bool same = sa.size() == 3 && sa.size() == sb.size();
			for (std::size_t i = 0; same && i < sa.size(); ++i) {
				RISECBOR64::Bytes x, y;
				RISECBOR64::Encode(sa[i].parameters, x, nullptr);
				RISECBOR64::Encode(sb[i].parameters, y, nullptr);
				same = sa[i].name == sb[i].name && sa[i].keyword == sb[i].keyword && x == y && sa[i].portSources == sb[i].portSources;
			}
			Check(same, "load -> save -> load keeps the rigid simulation, the cloth and the group");
		}
	}
	fs::remove_all(RISE::TestSupport::ScratchTestRoot("rise_sim_group_scene_"), ec);
	if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
	std::cout << "SimulationGroupSceneTest: all checks passed\n";
	return 0;
}

} // namespace Suite_SimulationGroupSceneTest

// ============================================================================
//  Sub-suite: SimulationCouplingTest (from SimulationCouplingTest.cpp)
// ============================================================================
namespace Suite_SimulationCouplingTest {
// Simulation M6: cloth <-> rigid body two-way coupling through the group host.
//
//   * Zero gravity, no pins: a box moving and spinning into a free sheet.
//     Total linear and angular momentum of sheet + box (from the published
//     frames) against their start, for staggered (Gauss-Seidel, Jacobi) and
//     implicit coupling at two macro steps; kinetic energy after the impact
//     never above its start (the barrier is conservative, friction dissipates).
//   * Weak coupling: a heavy floating box under a falling sheet; the two-way
//     group against the sheet fed one-way from a CACHED rigid bake (the box
//     unmoved): their difference falls with the mass ratio.
//   * The trampoline: a ball dropped onto a sheet pinned at its corners
//     (gravity), staggered and implicit, stop / resume identity.
//   * The cloth's collider_reaction port and the port-driven collider.
// Fast tier by default; --extended adds a finer macro step study.


namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
constexpr std::size_t Budget = std::size_t(256) << 20;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
using D3 = std::array<double,3>;
double Norm(const D3& a) { return std::sqrt(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]); }

struct Result { double dp = 0, dl = 0, keRise = 0, pScale = 0, lScale = 0, seconds = 0, dpEnd = 0, dlEnd = 0; unsigned passes = 0; bool ok = false; D3 body{{0, 0, 0}}; };

Result RunZeroG(const GroupPolicy& policy, std::uint64_t substeps, std::uint64_t frames)
{
	Result r;
	ClothRigidScenario sc;
	std::string error;
	if (!ZeroGravitySpinScenario(substeps, frames, sc, error)) { Check(false, "scenario", error); return r; }
	SimulationGroup g;
	const auto start = std::chrono::steady_clock::now();
	if (!BuildClothRigidGroup(g, sc, policy, error) || !g.Start(error)) { Check(false, "build zero-g group", error); return r; }
	while (!g.Finished()) {
		if (!g.StepMacro(error)) { Check(false, "zero-g step", error); return r; }
		r.passes += g.LastStep().totalIterations;
	}
	r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	ClothRigidTotals t0, t;
	if (!MeasureClothRigid(*g.Snapshot("sheet"), *g.Snapshot("body"), 0, sc, t0, error)) { Check(false, "measure", error); return r; }
	r.pScale = Norm(t0.momentum); r.lScale = Norm(t0.angular);
	for (std::int64_t i = 1; i < static_cast<std::int64_t>(frames); ++i) {
		if (!MeasureClothRigid(*g.Snapshot("sheet"), *g.Snapshot("body"), i, sc, t, error)) { Check(false, "measure", error); return r; }
		D3 dp, dl;
		for (int a = 0; a < 3; ++a) { dp[a] = t.momentum[a] - t0.momentum[a]; dl[a] = t.angular[a] - t0.angular[a]; }
		r.dp = std::max(r.dp, Norm(dp)/r.pScale);
		r.dl = std::max(r.dl, Norm(dl)/r.lScale);
		r.keRise = std::max(r.keRise, (t.kinetic - t0.kinetic)/t0.kinetic);
		r.dpEnd = Norm(dp)/r.pScale;
		r.dlEnd = Norm(dl)/r.lScale;
	}
	r.body = t.bodyPosition;
	r.ok = true;
	return r;
}

// The heaviest box's two-way run against one-way from its cached rigid bake.
struct Weak { double box = 0, sheet = 0; };
Weak WeakCoupling(double mass, std::uint64_t frames)
{
	Weak w;
	std::string error;
	ClothRigidScenario sc;
	if (!FloatingBoxScenario(mass, frames, sc, error)) { Check(false, "floating box", error); return w; }
	GroupPolicy p; p.order = ExchangeOrder::GaussSeidel; p.memberOrder = {"body", "sheet"};
	p.subIterations = 30; p.convergenceTolerance = 1e-6; p.aitken = true;
	SimulationGroup two;
	if (!BuildClothRigidGroup(two, sc, p, error) || !two.Start(error) || !two.Run(error)) { Check(false, "two-way floating box", error); return w; }
	// The rigid bake alone (nothing loads it): the box stays where it is.
	InProcessHost rigid(CreateSolver(RigidSolverId, error));
	if (!rigid.Configure(sc.rigid, EmptySceneInputs(), error) || !rigid.Start(error) || !rigid.StepToIndex(1000000, error)) {
		Check(false, "rigid bake", error); return w; }
	GroupPolicy one; one.order = ExchangeOrder::GaussSeidel;
	SimulationGroup cached;
	if (!BuildClothFromCachedRigid(cached, sc, rigid.Snapshot(), one, error) || !cached.Start(error) || !cached.Run(error)) {
		Check(false, "one-way from the cached rigid bake", error); return w; }
	ClothRigidTotals a, b;
	const std::int64_t last = static_cast<std::int64_t>(frames) - 1;
	if (!MeasureClothRigid(*two.Snapshot("sheet"), *two.Snapshot("body"), last, sc, a, error) ||
		!MeasureClothRigid(*cached.Snapshot("sheet"), *cached.Snapshot("body"), last, sc, b, error)) { Check(false, "measure", error); return w; }
	w.box = Norm({{a.bodyPosition[0] - b.bodyPosition[0], a.bodyPosition[1] - b.bodyPosition[1], a.bodyPosition[2] - b.bodyPosition[2]}});
	// Largest vertex difference of the sheets.
	std::shared_ptr<const Bytes> x, y;
	MeshFrame mx, my;
	if (two.Snapshot("sheet")->Read(last, "surface", Budget, x, error) == FrameStatus::Ready &&
		cached.Snapshot("sheet")->Read(last, "surface", Budget, y, error) == FrameStatus::Ready &&
		DecodeMesh(*x, Budget, two.Snapshot("sheet")->Resolver(), mx, error) && DecodeMesh(*y, Budget, cached.Snapshot("sheet")->Resolver(), my, error))
		for (std::size_t k = 0; k < mx.positions.size(); ++k) {
			float fa, fb;
			std::memcpy(&fa, &mx.positions[k], 4); std::memcpy(&fb, &my.positions[k], 4);
			w.sheet = std::max(w.sheet, std::fabs(static_cast<double>(fa) - fb));
		}
	return w;
}

std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const IReadOnlyCacheSnapshot& s)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> out;
	for (const auto& e : s.Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}
}

int Run(int argc, char** argv)
{
	const bool extended = (argc == 2 && std::strcmp(argv[1], "--extended") == 0) ||
		(std::getenv("RISE_TEST_EXTENDED") && std::strcmp(std::getenv("RISE_TEST_EXTENDED"), "1") == 0);
	std::string error;
	Check(RegisterBuiltinSolvers(error), "register", error);
	// ---------------------------------------------------------------- zero gravity: momentum exchange
	{
		GroupPolicy gs; gs.order = ExchangeOrder::GaussSeidel; gs.memberOrder = {"body", "sheet"};
		GroupPolicy jac = gs; jac.order = ExchangeOrder::Jacobi;
		GroupPolicy imp = gs; imp.subIterations = 30; imp.convergenceTolerance = 1e-6; imp.aitken = true;
		GroupPolicy loose = imp; loose.convergenceTolerance = 1e-3;
		GroupPolicy mid = imp; mid.convergenceTolerance = 1e-4;
		struct Row { const char* name; GroupPolicy p; std::uint64_t sub, frames; Result r; };
		std::vector<Row> rows = {{"staggered Gauss-Seidel, H = 1/30 s", gs, 8, 16, {}}, {"staggered Gauss-Seidel, H = 1/60 s", gs, 4, 31, {}},
			{"staggered Jacobi, H = 1/30 s", jac, 8, 16, {}}, {"staggered Jacobi, H = 1/60 s", jac, 4, 31, {}},
			{"implicit Gauss-Seidel tol 1e-3, H = 1/30 s", loose, 8, 16, {}}, {"implicit Gauss-Seidel tol 1e-4, H = 1/30 s", mid, 8, 16, {}},
			{"implicit Gauss-Seidel tol 1e-6, H = 1/30 s", imp, 8, 16, {}}};
		if (extended) {
			rows.push_back({"staggered Gauss-Seidel, H = 1/120 s", gs, 2, 61, {}});
			rows.push_back({"implicit Gauss-Seidel tol 1e-6, H = 1/60 s", imp, 4, 31, {}});
		}
		std::cout << "  zero gravity, sheet 13 x 13 + spinning box, 0.5 s, backward Euler cloth (max over frames; end):\n";
		for (auto& row : rows) {
			row.r = RunZeroG(row.p, row.sub, row.frames);
			std::cout << "    " << row.name << ": |dP|/|P0| " << row.r.dp << " (end " << row.r.dpEnd << "), |dL|/|L0| " << row.r.dl
				<< " (end " << row.r.dlEnd << "), KE rise " << row.r.keRise << ", passes " << row.r.passes << ", " << row.r.seconds << " s\n";
			Check(row.r.ok, std::string("run ") + row.name);
		}
		const auto order = [](const Result& a, const Result& b) { return std::log2(a.dp/b.dp); };
		std::cout << "    staggered momentum error order in H: Gauss-Seidel " << order(rows[0].r, rows[1].r) << ", Jacobi "
			<< order(rows[2].r, rows[3].r) << "; KE rise order " << std::log2(rows[0].r.keRise/rows[1].r.keRise) << "\n";
		Check(order(rows[0].r, rows[1].r) > 0.7 && order(rows[0].r, rows[1].r) < 1.3, "staggered momentum error is first order in the macro step");
		Check(rows[0].r.dpEnd < 0.1*rows[0].r.dp, "staggered: the impulse in flight is delivered after the contact ends");
		Check(rows[6].r.dp < 1e-6, "implicit (tol 1e-6): linear momentum conserved across the port", std::to_string(rows[6].r.dp));
		Check(rows[6].r.keRise < 1e-6, "implicit: kinetic energy never rises (barrier conservative, friction dissipative)",
			std::to_string(rows[6].r.keRise));
		Check(rows[4].r.dp > rows[6].r.dp && rows[5].r.dp >= rows[6].r.dp, "the implicit momentum error follows the iteration tolerance");
		Check(rows[6].r.dl < 2e-3, "implicit: angular momentum to backward Euler's own rotational damping", std::to_string(rows[6].r.dl));
	}
	// ---------------------------------------------------------------- labels of the coupled members
	{
		ClothRigidScenario sc;
		GroupPolicy imp; imp.order = ExchangeOrder::GaussSeidel; imp.memberOrder = {"body", "sheet"};
		imp.subIterations = 30; imp.convergenceTolerance = 1e-6; imp.aitken = true;
		Check(ZeroGravitySpinScenario(8, 4, sc, error), "scenario", error);
		SimulationGroup g;
		Check(BuildClothRigidGroup(g, sc, imp, error), "configure", error);
		Evidence ev;
		Check(CouplingEvidence(ClothRigidCouplingKind, ev, error), "coupling evidence", error);
		for (const auto& c : ev.cases) std::cout << "  coupling evidence " << c.id << ": " << c.error << " (tolerance " << c.tolerance << ")\n";
		std::cout << "  labels: body " << g.MemberFidelity("body") << ", sheet " << g.MemberFidelity("sheet") << " "
			<< g.CouplingLimit("sheet") << "\n";
		Check(g.MemberFidelity("body") == "predictive" && g.MemberFidelity("sheet") == "predictive",
			"implicit cloth-rigid coupling with passing evidence is predictive", g.CouplingLimit("sheet"));
		GroupPolicy gs = imp; gs.subIterations = 1;
		SimulationGroup s;
		Check(BuildClothRigidGroup(s, sc, gs, error) && s.MemberFidelity("sheet") == "preview", "staggered cloth-rigid coupling is preview", error);
	}
	// ---------------------------------------------------------------- weak coupling: two-way vs one-way from a cache
	{
		const double light = 2, heavy = 8;
		const Weak a = WeakCoupling(light, 13), b = WeakCoupling(heavy, 13);
		const double ma = 0.15*0.49/light, mb = 0.15*0.49/heavy;
		std::cout << "  weak coupling (sheet on a floating box, 0.4 s): mass ratio " << ma << ": box " << a.box << " m, sheet " << a.sheet
			<< " m; ratio " << mb << ": box " << b.box << " m, sheet " << b.sheet << " m; box difference / ratio " << a.box/ma
			<< ", " << b.box/mb << "\n";
		Check(a.box > 0 && b.box > 0 && b.box < a.box, "the two-way box moves less when it is heavier");
		Check(std::fabs(a.box/ma - b.box/mb) < 0.25*std::max(a.box/ma, b.box/mb), "two-way and one-way differ by the mass ratio times a constant");
		Check(b.sheet < a.sheet, "the sheets agree better at the smaller mass ratio");
	}
	// ---------------------------------------------------------------- the trampoline: staggered and implicit, stop / resume
	{
		ClothRigidScenario sc;
		Check(TrampolineScenario(0.1, 12, sc, error), "trampoline", error);
		GroupPolicy imp; imp.order = ExchangeOrder::GaussSeidel; imp.memberOrder = {"body", "sheet"};
		imp.subIterations = 30; imp.convergenceTolerance = 1e-6; imp.aitken = true;
		GroupPolicy gs = imp; gs.subIterations = 1;
		for (const GroupPolicy* p : {&gs, &imp}) {
			SimulationGroup g;
			const auto start = std::chrono::steady_clock::now();
			Check(BuildClothRigidGroup(g, sc, *p, error) && g.Start(error) && g.Run(error), "trampoline run", error);
			double lowest = 1e9;
			for (std::int64_t i = 0; i < 12; ++i) {
				ClothRigidTotals t;
				if (MeasureClothRigid(*g.Snapshot("sheet"), *g.Snapshot("body"), i, sc, t, error)) lowest = std::min(lowest, t.bodyPosition[1]);
			}
			std::cout << "  trampoline (" << (p == &gs ? "staggered" : "implicit") << "): lowest ball centre " << lowest << " m, "
				<< std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s\n";
			Check(lowest > -0.3 && lowest < 0.1 + 0.002, "the ball lands on the sheet and the sheet catches it");
		}
		// Stop after 6 steps, checkpoint, restore into a fresh group: identical frames.
		SimulationGroup full;
		Check(BuildClothRigidGroup(full, sc, imp, error) && full.Start(error) && full.Run(error), "uninterrupted", error);
		SimulationGroup first;
		Check(BuildClothRigidGroup(first, sc, imp, error) && first.Start(error), "first", error);
		for (int k = 0; k < 5; ++k) first.StepMacro(error);
		Bytes state;
		Check(first.Checkpoint(state, error), "checkpoint", error);
		SimulationGroup second;
		Check(BuildClothRigidGroup(second, sc, imp, error) && second.Restore(state, error) && second.Run(error), "resume", error);
		for (const char* m : {"sheet", "body"}) {
			auto merged = Digests(*first.Snapshot(m));
			for (const auto& e : Digests(*second.Snapshot(m))) merged[e.first] = e.second;
			Check(merged == Digests(*full.Snapshot(m)), std::string("group stop / resume byte-identical: ") + m);
		}
	}
	if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
	std::cout << "SimulationCouplingTest: all checks passed" << (extended ? " (extended)" : "") << "\n";
	return 0;
}

} // namespace Suite_SimulationCouplingTest

// ============================================================================
//  Sub-suite: SimulationOwnedCouplingTest (from SimulationOwnedCouplingTest.cpp)
// ============================================================================
namespace Suite_SimulationOwnedCouplingTest {
// M7 prerequisites: rigid mass properties over a port and the owned implicit
// exchange of the group host (GroupPolicy::ownedExchanges,
// Capabilities::ownedImplicitPorts).  A rigid body (rigid.bodies) in a 1-D
// added-mass "fluid" (tests/SimulationAddedMassSolver.h):
//   * rigid.bodies offers body_mass_properties (mass, inertia, centre of mass),
//     constant, from the start time;
//   * staggered: stable but first order while the added mass is below the
//     body's mass, divergent above it (ratio 2: the error grows without bound);
//   * owned implicit: the fluid solves body and fluid jointly; stable at
//     added-mass ratios 2 and 10 and second order in the macro step;
//   * labels: an owned exchange declared by an owner with predictive evidence
//     is predictive; undeclared, or staggered, it is preview with a reason;
//   * configuration refusals and the group identity rule (no owned exchange:
//     unchanged identity).


namespace {
using namespace RISE::Simulation;
using namespace RISE::Simulation::Reference;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}

const double MS = 1.0, K = 10.0, G = 9.81, Y0 = 0.1;

V Fluid(const char* mode, double ma, double H, std::uint64_t frames, bool declare = true)
{
	return V::MapValue({{"added_mass", V::Float(ma)}, {"declare", V::Unsigned(declare ? 1 : 0)}, {"frames", V::Unsigned(frames)},
		{"gravity", V::Float(G)}, {"interval", V::Float(H)}, {"mode", V::String(mode)}, {"stiffness", V::Float(K)}});
}

V Body(double H, std::uint64_t frames)
{
	const auto vec = [](double x, double y, double z) { return V::ArrayValue({V::Float(x), V::Float(y), V::Float(z)}); };
	return V::MapValue({{"bodies", V::ArrayValue({V::MapValue({{"name", V::String("body")}, {"shape", V::String("sphere")},
		{"radius", V::Float(0.1)}, {"mass", V::Float(MS)}, {"position", vec(0, Y0, 0)}})})},
		{"frame_rate", V::Float(1/H)}, {"frames", V::Unsigned(frames)}, {"gravity", vec(0, -G, 0)}, {"substeps", V::Unsigned(8)}});
}

std::unique_ptr<ISimulationSolver> Make(const char* id)
{
	std::string error;
	auto s = CreateSolver(id, error);
	Check(s != nullptr, std::string("create ") + id, error);
	return s;
}

struct Run {
	std::unique_ptr<SimulationGroup> group;
	bool ok = false;
	std::string error;
};

Run Build(const char* mode, double ma, double H, double T, bool owned, bool declare = true)
{
	Run r;
	r.group = std::make_unique<SimulationGroup>();
	const auto frames = static_cast<std::uint64_t>(std::llround(T/H)) + 1;
	GroupPolicy p;
	p.order = ExchangeOrder::GaussSeidel;
	p.memberOrder = {"fluid", "body"};
	if (owned) p.ownedExchanges = {{"fluid", {"body"}}};
	auto& g = *r.group;
	r.ok = g.AddMember("fluid", Make(AddedMassSolver::Id), Fluid(mode, ma, H, frames, declare), r.error) &&
		g.AddMember("body", Make(RigidSolverId), Body(H, frames), r.error) &&
		g.Connect({"body", "body_state", "fluid", "body_state"}, r.error) &&
		g.Connect({"body", "body_mass_properties", "fluid", "body_mass_properties"}, r.error) &&
		g.Connect({"fluid", "body_load", "body", "body_load"}, r.error) &&
		g.Configure(p, EmptySceneInputs(), r.error) && g.Start(r.error);
	return r;
}

//! Largest displacement error against the exact solution over the run, and the final one.
bool Errors(const char* mode, double ma, double H, double T, bool owned, double& worst, double& last)
{
	auto r = Build(mode, ma, H, T, owned);
	if (!r.ok) { Check(false, "build the added-mass group", r.error); return false; }
	worst = 0;
	last = 0;
	r.group->SetStepObserver([&](double t, const SimulationGroup& g) {
		const auto s = g.Snapshot("body");
		std::shared_ptr<const Bytes> bytes;
		std::string e;
		CacheEntry entry;
		const auto index = static_cast<std::int64_t>(std::llround(t/H));
		if (!s->FindEntry(index, "bodies", entry) || s->Read(index, "bodies", CodecBudget, bytes, e) != FrameStatus::Ready) return;
		TransformFrame f;
		if (!DecodeTransforms(*bytes, CodecBudget, f, e)) return;
		double ye, ve;
		AddedMassExact(MS, ma, K, G, Y0, 0, t, ye, ve);
		const double err = std::fabs(f.bodies[0].position[1] - ye);
		worst = std::isfinite(err) ? std::max(worst, err) : INFINITY;
		last = err;
	});
	std::string error;
	while (!r.group->Finished())
		if (!r.group->StepMacro(error)) {
			// A divergent staggered run ends with nonfinite samples (refused by
			// the codecs): that is the divergence, not a test failure.
			worst = INFINITY;
			return false;
		}
	return true;
}
}

int Run()
{
	std::string error;
	Check(RegisterRigidSolver(error), "register rigid.bodies", error);
	RegisterAddedMassSolver();
	const double amplitude = std::fabs(Y0 + MS*G/K);   // distance from equilibrium

	// ---------------------------------------------------------------- the mass-properties port
	{
		auto body = Make(RigidSolverId);
		SolverDescription d;
		Check(body->Configure(Body(0.05, 3), EmptySceneInputs(), d, error) && body->Start(error), "configure the body", error);
		const PortDeclaration* mass = nullptr;
		for (const auto& p : d.ports) if (p.name == "body_mass_properties") mass = &p;
		Check(mass && mass->offers && mass->codec == "field.v1" && mass->output.empty() && mass->domain == TransformBodyDomain({"body"}) &&
			mass->channels.size() == 4 && mass->channels[0].name == "center_of_mass" && mass->channels[1].name == "external_force" &&
			mass->channels[1].units == "N" && mass->channels[2].components == 9 &&
			mass->channels[3].name == "mass" && mass->channels[3].units == "kg", "rigid.bodies declares body_mass_properties");
		PortRelay relay;
		class Null final : public IFrameSink {
		public:
			bool Publish(std::int64_t, const std::string&, double, std::shared_ptr<const Bytes>, const Bytes&, std::string&) override { return true; }
		} sink;
		AdvanceRequest r;
		r.mode = AdvanceRequest::Mode::MacroStep;
		r.macroEnd = 0;
		AdvanceResult result;
		Check(body->Advance(r, sink, &relay, nullptr, result, error), "first advance", error);
		std::shared_ptr<const Bytes> bytes;
		FieldFrame f;
		relay.Connect("m", "body_mass_properties");
		Check(relay.Accept("m", 1.0, bytes, error) == PortStatus::Ready && DecodeField(*bytes, CodecBudget, f, error),
			"the mass properties are offered at the start time (and hold)", error);
		const auto f32 = [](std::uint32_t b) { float x; std::memcpy(&x, &b, 4); return double(x); };
		const double I = 0.4*MS*0.1*0.1;   // solid sphere
		Check(f.count == 1 && f32(f.channels[3].values[0]) == MS && std::fabs(f32(f.channels[2].values[0]) - I) < 1e-7 &&
			f32(f.channels[2].values[1]) == 0 && f32(f.channels[2].values[4]) == f32(f.channels[2].values[0]) &&
			f32(f.channels[0].values[0]) == 0, "mass, body-frame inertia (diagonal) and centre of mass",
			std::to_string(f32(f.channels[2].values[0])));
		Check(f32(f.channels[1].values[0]) == 0 && f32(f.channels[1].values[1]) == static_cast<float>(-MS*G) &&
			f32(f.channels[1].values[2]) == 0, "the external force (m g) the body solver applies besides body_load (M7b)");
	}

	// ---------------------------------------------------------------- staggered vs owned implicit
	const double T = 2.0;
	{
		double worst = 0, last = 0;
		Errors("staggered", 0.5*MS, 0.02, T, false, worst, last);
		std::printf("staggered, added mass 0.5 m: max error %.3e (amplitude %.3f)\n", worst, amplitude);
		Check(std::isfinite(worst) && worst < amplitude, "staggered, ratio 0.5: stable");
		double half = 0, ignored = 0;
		Errors("staggered", 0.5*MS, 0.01, T, false, half, ignored);
		std::printf("staggered, added mass 0.5 m: max error %.3e at H = 0.01, observed order %.2f\n", half, std::log2(worst/half));
		Check(std::fabs(std::log2(worst/half) - 1) < 0.3, "staggered, ratio 0.5: first order");
		for (const double H : {0.02, 0.005}) {
			Errors("staggered", 2.0*MS, H, T, false, worst, last);
			std::printf("staggered, added mass 2 m, H %.3f: max error %.3e\n", H, worst);
			Check(!(worst < 1e3*amplitude), "staggered, ratio 2: diverges, and refining the step does not help");
		}
	}
	{
		for (const double ratio : {2.0, 10.0}) {
			double e[3], lastE[3];
			const double Hs[3] = {0.04, 0.02, 0.01};
			for (int i = 0; i < 3; ++i) Errors("owner", ratio*MS, Hs[i], T, true, e[i], lastE[i]);
			const double p1 = std::log2(e[0]/e[1]), p2 = std::log2(e[1]/e[2]);
			std::printf("owned implicit, added mass %g m: max error %.3e / %.3e / %.3e at H = 0.04 / 0.02 / 0.01, observed order %.2f, %.2f\n",
				ratio, e[0], e[1], e[2], p1, p2);
			Check(std::isfinite(e[0]) && e[0] < 0.1*amplitude, "owned implicit: stable where staggered diverges");
			Check(std::fabs(p1 - 2) < 0.25 && std::fabs(p2 - 2) < 0.25, "owned implicit: second order in the macro step");
		}
	}

	// ---------------------------------------------------------------- labels and refusals
	{
		auto owned = Build("owner", 2.0*MS, 0.02, 0.2, true);
		Check(owned.ok, "owned group", owned.error);
		std::printf("owned: body %s (%s), fluid %s (%s)\n", owned.group->MemberFidelity("body").c_str(),
			owned.group->CouplingLimit("body").c_str(), owned.group->MemberFidelity("fluid").c_str(),
			owned.group->CouplingLimit("fluid").c_str());
		Check(owned.ok && owned.group->MemberFidelity("body") == "predictive" && owned.group->CouplingLimit("body").empty() &&
			owned.group->MemberFidelity("fluid") == "predictive", "a declared owned exchange with predictive members is predictive");
		const auto* d = owned.group->Description("body");
		bool condition = false;
		for (const auto& c : d->evidence.conditions) if (c.first == "coupling" && c.second == std::vector<std::string>{"owned-implicit"}) condition = true;
		Check(condition, "the coupling condition names the owned implicit exchange");

		auto undeclared = Build("owner", 2.0*MS, 0.02, 0.2, true, false);
		Check(undeclared.ok && undeclared.group->MemberFidelity("body") == "preview" &&
			undeclared.group->CouplingLimit("body").find("not declared") != std::string::npos,
			"an owner that does not declare its ports gives preview", undeclared.group ? undeclared.group->CouplingLimit("body") : "");
		auto staggered = Build("staggered", 0.5*MS, 0.02, 0.2, false);
		Check(staggered.ok && staggered.group->MemberFidelity("body") == "preview" &&
			staggered.group->CouplingLimit("body").find("staggered") != std::string::npos, "staggered coupling is preview");

		// Refusals: Jacobi; the owner after its partner; a partner that is not a member.
		const auto refused = [&](GroupPolicy p) {
			SimulationGroup g;
			std::string e;
			const bool ok = g.AddMember("fluid", Make(AddedMassSolver::Id), Fluid("owner", 1, 0.05, 5), e) &&
				g.AddMember("body", Make(RigidSolverId), Body(0.05, 5), e) &&
				g.Connect({"body", "body_state", "fluid", "body_state"}, e) &&
				g.Connect({"body", "body_mass_properties", "fluid", "body_mass_properties"}, e) &&
				g.Connect({"fluid", "body_load", "body", "body_load"}, e) && g.Configure(p, EmptySceneInputs(), e);
			return !ok;
		};
		GroupPolicy jacobi; jacobi.order = ExchangeOrder::Jacobi; jacobi.ownedExchanges = {{"fluid", {"body"}}};
		Check(refused(jacobi), "an owned exchange under Jacobi order is refused");
		GroupPolicy late; late.memberOrder = {"body", "fluid"}; late.ownedExchanges = {{"fluid", {"body"}}};
		Check(refused(late), "an owner that steps after its partner is refused");
		GroupPolicy stranger; stranger.memberOrder = {"fluid", "body"}; stranger.ownedExchanges = {{"fluid", {"nobody"}}};
		Check(refused(stranger), "an unknown partner is refused");

		// Identity: the owned exchange enters the group identity; without one it is unchanged.
		auto plain = Build("owner", 2.0*MS, 0.02, 0.2, false);
		Check(plain.ok && plain.group->GroupIdentity() != owned.group->GroupIdentity(), "the owned exchange enters the group identity");
	}

	if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
	std::printf("SimulationOwnedCouplingTest: all checks passed\n");
	return 0;
}

} // namespace Suite_SimulationOwnedCouplingTest

// ============================================================================
//  Sub-suite: SimulationPortAdapterTest (from SimulationPortAdapterTest.cpp)
// ============================================================================
namespace Suite_SimulationPortAdapterTest {
// Simulation M6 port adapters (SimulationPortAdapters.h): unit_scale on
// field.v1 / transform.v1 / grid.v1, field_relabel, rigid_surface,
// aerodynamic_drag (against the closed-form drag of a uniform flow, density
// from a channel / the ideal gas law / a constant, velocity in cm/s),
// gas_sample (the gas itself: ideal-gas density, temperature, velocity),
// contact_reaction; purity (same bytes in, same bytes out), identities, the
// automatic lookup and refusals.


namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
constexpr std::size_t Budget = std::size_t(64) << 20;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
std::uint32_t Bits(double x) { const float f = static_cast<float>(x); std::uint32_t b; std::memcpy(&b, &f, 4); return b; }
double Float(std::uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }
const StaticPayloadResolver NoStatics = [](const std::string&, std::size_t, std::shared_ptr<const Bytes>&, std::string& e) {
	e = "none"; return false; };

PortDeclaration Port(const char* name, const char* codec, bool offers, const char* quantity, const char* units,
	std::vector<PortChannel> channels, std::string domain = {})
{
	PortDeclaration p;
	p.name = name; p.codec = codec; p.offers = offers; p.quantity = quantity; p.units = units;
	p.channels = std::move(channels); p.domain = std::move(domain);
	return p;
}

// A dense grid channel over [0, 1]^3 with spacing h, constant value per component.
GridChannel Uniform(const char* name, const char* units, std::vector<double> value, double h = 0.25)
{
	GridChannel c;
	c.name = name; c.units = units;
	c.components = static_cast<std::uint8_t>(value.size());
	c.dimensions = {5, 5, 5};
	c.indexToWorld = {h, 0, 0, 0, 0, h, 0, 0, 0, 0, h, 0, 0, 0, 0, 1};
	GridBlock b;
	b.dimensions = c.dimensions;
	b.active.assign((125 + 7)/8, 0xff);
	b.active.back() = 0x1f;
	for (int k = 0; k < 125; ++k) for (double v : value) b.values.push_back(Bits(v));
	c.blocks.push_back(b);
	return c;
}

// A dense grid channel of n^3 samples (spacing h from `o`) with each sample's value f(world point).
GridChannel Sampled(const char* name, const char* units, unsigned components, const std::function<void(const double*, double*)>& f,
	unsigned n, double h, const double o[3])
{
	GridChannel c;
	c.name = name; c.units = units;
	c.components = static_cast<std::uint8_t>(components);
	c.dimensions = {n, n, n};
	c.indexToWorld = {h, 0, 0, o[0], 0, h, 0, o[1], 0, 0, h, o[2], 0, 0, 0, 1};
	GridBlock b;
	b.dimensions = c.dimensions;
	const std::size_t cells = std::size_t(n)*n*n;
	b.active.assign((cells + 7)/8, 0xff);
	if (cells % 8) b.active.back() = static_cast<std::uint8_t>((1u << (cells % 8)) - 1);
	for (unsigned k = 0; k < n; ++k) for (unsigned j = 0; j < n; ++j) for (unsigned i = 0; i < n; ++i) {
		const double x[3] = {o[0] + h*i, o[1] + h*j, o[2] + h*k};
		double v[3] = {0, 0, 0};
		f(x, v);
		for (unsigned q = 0; q < components; ++q) b.values.push_back(Bits(v[q]));
	}
	c.blocks.push_back(b);
	return c;
}

// A surface of the given points (one triangle per three; the last triangle repeats points as needed).
std::shared_ptr<Bytes> Surface(const std::vector<std::array<double,3>>& points, std::string& domain)
{
	MeshFrame m;
	for (const auto& p : points) for (double x : p) m.positions.push_back(Bits(x));
	for (std::uint32_t i = 0; i + 2 < points.size(); i += 3) m.indices.insert(m.indices.end(), {i, i + 1, i + 2});
	if (points.size() % 3) m.indices.insert(m.indices.end(), {0, 1, static_cast<std::uint32_t>(points.size() - 1)});
	auto bytes = std::make_shared<Bytes>();
	std::string error;
	EncodeMesh(m, Budget, *bytes, error);
	domain = MeshTopologyDigest(static_cast<std::uint32_t>(points.size()), m.indices);
	return bytes;
}

// Version 2 of gas_sample (cloth.shell m3a.11's M2): the time reconstruction between two cached frames, the
// missing-data rule, the Smagorinsky estimate and the synthetic sub-grid field, against closed forms.
void GasSampleTimeAndTurbulence(const PortDeclaration& offer, const PortDeclaration& acceptTemplate)
{
	std::string error;
	using Bracket = IPortAdapter::Bracket;
	auto declaration = [&](const std::string& domain) { PortDeclaration a = acceptTemplate; a.domain = domain; return a; };
	auto adapterOf = [&](const PortDeclaration& accept, V::Members params) {
		PortAdapterContext ctx; ctx.offer = &offer; ctx.accept = &accept;
		return CreatePortAdapter(GasSampleAdapterId, V::MapValue(params), ctx, error);
	};
	auto frame = [&](const GridFrame& g) { auto b = std::make_shared<Bytes>(); EncodeGrid(g, Budget, *b, error); return std::shared_ptr<const Bytes>(b); };
	auto convert = [&](const IPortAdapter& a, const PortDeclaration& accept, const Bracket& b, const std::shared_ptr<Bytes>& surface,
		FieldFrame& f) {
		std::shared_ptr<const Bytes> out;
		return a.ConvertBracketed(offer, accept, b, {surface}, NoStatics, out, error) && DecodeField(*out, Budget, f, error);
	};
	auto channel = [](const FieldFrame& f, const char* name) -> const FieldChannel* {
		for (const auto& c : f.channels) if (c.name == name) return &c;
		return nullptr;
	};
	const double R = 8.314462618, pM = 101325*0.028964;
	const double o[3] = {-0.5, -0.5, -0.5};
	std::string dom;
	const auto surface = Surface({{{0.25, 0.25, 0.5}}, {{0.75, 0.25, 0.5}}, {{0.75, 0.75, 0.5}}, {{0.25, 0.75, 0.5}}}, dom);
	const auto accept = declaration(dom);
	const std::array<std::array<double,3>,4> pts = {{{{0.25, 0.25, 0.5}}, {{0.75, 0.25, 0.5}}, {{0.75, 0.75, 0.5}}, {{0.25, 0.75, 0.5}}}};

	// ---- A uniformly translating field: T(x, t) = 600 + 50 (x - 2 t)(y + 1.5 t) in a uniform gas (2, -1.5, 0.5) m/s.
	// Bilinear in space (trilinear sampling is exact), quadratic in time: the advected form reproduces it between
	// the frames; plain linear interpolation is off by 150 tau (D - tau) K.
	{
		const double U[3] = {2, -1.5, 0.5};
		auto at = [&](double t) {
			GridFrame g;
			g.channels = {Sampled("temperature", "K", 1, [&](const double* x, double* v) { v[0] = 600 + 50*(x[0] - U[0]*t)*(x[1] - U[1]*t); }, 17, 0.125, o),
				Sampled("velocity", "m/s", 3, [&](const double*, double* v) { v[0] = U[0]; v[1] = U[1]; v[2] = U[2]; }, 17, 0.125, o)};
			return frame(g);
		};
		const double t0 = 1.0, D = 0.0625;
		const auto f0 = at(t0), f1 = at(t0 + D);
		auto advected = adapterOf(accept, {{"turbulence", V::String("none")}});
		auto linear = adapterOf(accept, {{"turbulence", V::String("none")}, {"time_interpolation", V::String("linear")}});
		auto hold = adapterOf(accept, {{"turbulence", V::String("none")}, {"time_interpolation", V::String("hold")}});
		Check(advected && linear && hold && advected->WantsBracket() && linear->WantsBracket() && !hold->WantsBracket(),
			"gas_sample v2: advected and linear interpolation want the bracketing frames; hold (m3a.11's) does not", error);
		if (!advected || !linear || !hold) return;
		double worstAdvected = 0, worstLinear = 0, worstDensity = 0;
		for (double tau : {0.01, 0.5*D, 0.05}) {
			Bracket b;
			b.before = f0; b.after = f1; b.beforeTime = t0; b.afterTime = t0 + D; b.time = b.holdBegin = b.holdEnd = t0 + tau;
			FieldFrame fa, fl;
			Check(convert(*advected, accept, b, surface, fa) && convert(*linear, accept, b, surface, fl), "interpolated conversions", error);
			const FieldChannel *ta = channel(fa, "temperature"), *tl = channel(fl, "temperature"), *da = channel(fa, "density");
			if (!ta || !tl || !da) { Check(false, "interpolated channels"); return; }
			for (std::size_t q = 0; q < 4; ++q) {
				const double t = t0 + tau, exact = 600 + 50*(pts[q][0] - U[0]*t)*(pts[q][1] - U[1]*t);
				worstAdvected = std::max(worstAdvected, std::fabs(Float(ta->values[q]) - exact));
				worstLinear = std::max(worstLinear, std::fabs(Float(tl->values[q]) - exact));
				worstDensity = std::max(worstDensity, std::fabs(Float(da->values[q]) - pM/(R*exact))/(pM/(R*exact)));
			}
		}
		std::printf("  translating field: worst temperature error advected %.2e K, linear %.2e K (closed form 150 tau (D - tau) <= %.3f K)\n",
			worstAdvected, worstLinear, 150*D*D/4);
		Check(worstAdvected < 2e-3 && worstDensity < 1e-6, "advected time interpolation reproduces a uniformly translating field",
			std::to_string(worstAdvected));
		Check(worstLinear > 0.1, "plain linear interpolation does not (the test discriminates)", std::to_string(worstLinear));
		// At the frame times: the frames themselves, byte for byte (m3a.11's sampling of that frame).
		for (int end = 0; end < 2; ++end) {
			Bracket b;
			b.before = f0; b.after = f1; b.beforeTime = t0; b.afterTime = t0 + D; b.time = b.holdBegin = b.holdEnd = end ? t0 + D : t0;
			std::shared_ptr<const Bytes> interpolated, alone;
			Check(advected->ConvertBracketed(offer, accept, b, {surface}, NoStatics, interpolated, error) &&
				hold->ConvertWithAuxiliary(offer, accept, end ? *f1 : *f0, {surface}, NoStatics, alone, error) && *interpolated == *alone,
				end ? "at the later frame's time: that frame exactly" : "at the earlier frame's time: that frame exactly", error);
		}
		// Hold: the earlier frame, whatever follows (m3a.11's sample and hold, unchanged).
		{
			Bracket b;
			b.before = f0; b.after = f1; b.beforeTime = t0; b.afterTime = t0 + D; b.time = t0 + 0.03;
			std::shared_ptr<const Bytes> held, alone;
			Check(hold->ConvertBracketed(offer, accept, b, {surface}, NoStatics, held, error) &&
				hold->ConvertWithAuxiliary(offer, accept, *f0, {surface}, NoStatics, alone, error) && *held == *alone,
				"time_interpolation hold samples the earlier frame alone", error);
			// Past the last frame (no later one): held, not extrapolated.
			Bracket last;
			last.before = f1; last.beforeTime = last.afterTime = t0 + D; last.time = t0 + 5*D;
			std::shared_ptr<const Bytes> past, f1alone;
			Check(advected->ConvertBracketed(offer, accept, last, {surface}, NoStatics, past, error) &&
				hold->ConvertWithAuxiliary(offer, accept, *f1, {surface}, NoStatics, f1alone, error) && *past == *f1alone,
				"past the last cached frame the last one is held (nothing extrapolated)", error);
		}
		// Where a displaced sample leaves the data: plain linear interpolation at the vertex.
		std::string edgeDom;
		const auto edge = Surface({{{1.45, 0.5, 0.5}}, {{0.5, 0.5, 0.5}}, {{0.5, 0.6, 0.5}}}, edgeDom);
		const auto edgeAccept = declaration(edgeDom);
		auto advectedEdge = adapterOf(edgeAccept, {{"turbulence", V::String("none")}});
		auto linearEdge = adapterOf(edgeAccept, {{"turbulence", V::String("none")}, {"time_interpolation", V::String("linear")}});
		Bracket b;
		b.before = f0; b.after = f1; b.beforeTime = t0; b.afterTime = t0 + D; b.time = b.holdBegin = b.holdEnd = t0 + 0.02;
		FieldFrame fa, fl;
		Check(advectedEdge && linearEdge && convert(*advectedEdge, edgeAccept, b, edge, fa) && convert(*linearEdge, edgeAccept, b, edge, fl) &&
			channel(fa, "temperature")->values[0] == channel(fl, "temperature")->values[0] &&
			channel(fa, "temperature")->values[1] != channel(fl, "temperature")->values[1],
			"a vertex whose displaced sample leaves the grid falls back to plain linear interpolation; the others are advected", error);
	}
	// ---- Second-order convergence for a smooth unsteady (not translating) field: T = 600 + 100 sin(4 t) (1 + x + y/2) in a
	// uniform gas (1, 0.5, 0) m/s, frames at t_c -+ D/2, sampled at t_c: the error falls as D^2.
	{
		const double U[3] = {1, 0.5, 0}, tc = 1.0;
		auto exactT = [&](const double* x, double t) { return 600 + 100*std::sin(4*t)*(1 + x[0] + 0.5*x[1]); };
		auto at = [&](double t) {
			GridFrame g;
			g.channels = {Sampled("temperature", "K", 1, [&](const double* x, double* v) { v[0] = exactT(x, t); }, 17, 0.125, o),
				Sampled("velocity", "m/s", 3, [&](const double*, double* v) { v[0] = U[0]; v[1] = U[1]; v[2] = U[2]; }, 17, 0.125, o)};
			return frame(g);
		};
		auto advected = adapterOf(accept, {{"turbulence", V::String("none")}});
		std::vector<double> errors;
		for (double D : {0.2, 0.1, 0.05}) {
			Bracket b;
			b.before = at(tc - D/2); b.after = at(tc + D/2); b.beforeTime = tc - D/2; b.afterTime = tc + D/2;
			b.time = b.holdBegin = b.holdEnd = tc;
			FieldFrame f;
			double worst = 0;
			if (advected && convert(*advected, accept, b, surface, f) && channel(f, "temperature"))
				for (std::size_t q = 0; q < 4; ++q) worst = std::max(worst, std::fabs(Float(channel(f, "temperature")->values[q]) - exactT(pts[q].data(), tc)));
			errors.push_back(worst);
		}
		std::printf("  unsteady field: errors %.4e %.4e %.4e K at D = 0.2, 0.1, 0.05 s (ratios %.3f %.3f; second order: 4)\n",
			errors[0], errors[1], errors[2], errors[0]/errors[1], errors[1]/errors[2]);
		Check(errors[2] > 1e-2 && errors[0]/errors[1] > 3.6 && errors[0]/errors[1] < 4.4 && errors[1]/errors[2] > 3.6 && errors[1]/errors[2] < 4.4,
			"advected time interpolation converges at second order for a smooth unsteady field");
	}
	// ---- Missing data: a temperature block's neighbour that holds no block takes the ambient gas (288.15 K), not the
	// grid's "no data" background 0 (which would make cold, dense gas); a density grid's outside takes the ambient
	// density, not a vacuum; a background that is a gas state (300 K) is kept.
	{
		auto partial = [&](const char* name, const char* units, double value, double background) {
			GridChannel c;
			c.name = name; c.units = units; c.components = 1;
			c.dimensions = {8, 8, 8};
			c.indexToWorld = {0.25, 0, 0, 0, 0, 0.25, 0, 0, 0, 0, 0.25, 0, 0, 0, 0, 1};
			c.background = {Bits(background), 0, 0};
			GridBlock b;
			b.dimensions = {4, 4, 4};
			b.constant = true;
			b.active = {1};
			b.values = {Bits(value)};
			c.blocks.push_back(b);
			return c;
		};
		std::string d2;
		// x = 0.875: halfway between the block's last sample (index 3) and the missing index 4; x = 1.125: half a cell
		// beyond the uniform density grid's last sample at 1.0.
		const auto s2 = Surface({{{0.875, 0.375, 0.375}}, {{0.375, 0.375, 0.375}}, {{1.125, 0.5, 0.5}}}, d2);
		const auto a2 = declaration(d2);
		GridFrame g;
		g.channels = {partial("temperature", "K", 600, 0), Uniform("velocity", "m/s", {0, 0, 1})};
		FieldFrame f;
		Bracket b;
		b.before = frame(g);
		auto plain = adapterOf(a2, {{"turbulence", V::String("none")}});
		Check(plain && convert(*plain, a2, b, s2, f) && std::fabs(Float(channel(f, "temperature")->values[0]) - (0.5*600 + 0.5*288.15)) < 1e-3 &&
			Float(channel(f, "temperature")->values[1]) == 600.0f,
			"a missing temperature block blends as the ambient gas, not as its 0 K background", error);
		GridFrame g300;
		g300.channels = {partial("temperature", "K", 600, 300), Uniform("velocity", "m/s", {0, 0, 1})};
		b.before = frame(g300);
		Check(convert(*plain, a2, b, s2, f) && std::fabs(Float(channel(f, "temperature")->values[0]) - 450) < 1e-3,
			"a gas-state background (300 K) is the missing block's gas", error);
		GridFrame gd;
		gd.channels = {Uniform("density", "kg/m^3", {0.4}), Uniform("velocity", "m/s", {0, 0, 1})};
		b.before = frame(gd);
		auto withDensity = adapterOf(a2, {{"turbulence", V::String("none")}, {"density_channel", V::String("density")},
			{"temperature_channel", V::String("")}});
		Check(withDensity && convert(*withDensity, a2, b, s2, f) &&
			std::fabs(Float(channel(f, "density")->values[2]) - (0.5*0.4 + 0.5*pM/(R*288.15))) < 1e-6,
			"outside a density grid (background 0) the ambient density, not a vacuum", error);
	}
	// ---- The Smagorinsky estimate on an analytic shear u = (3 z, 0, 0) /s: |S| = 3 /s, k = (3/2) C_K C_s^(4/3) pi^(-2/3) h^2 |S|^2
	// with C_K 1.6, C_s 0.17, h the grid spacing 0.125 m; a uniform gas has none (and no synthetic velocity).
	{
		const double gamma = 3, h = 0.125;
		GridFrame g;
		g.channels = {Uniform("temperature", "K", {500}),
			Sampled("velocity", "m/s", 3, [&](const double* x, double* v) { v[0] = gamma*x[2]; v[1] = 0; v[2] = 0; }, 9, h, std::array<double,3>{{0, 0, 0}}.data())};
		const double expected = 1.5*1.6*std::pow(0.17, 4.0/3.0)*std::pow(3.14159265358979323846, -2.0/3.0)*h*h*gamma*gamma;
		auto turbulent = adapterOf(accept, {});
		Bracket b;
		b.before = frame(g);
		b.time = b.holdBegin = 2.0; b.holdEnd = 2.0;   // a point in time: the field unaveraged
		FieldFrame f;
		bool ok = turbulent && convert(*turbulent, accept, b, surface, f) && f.channels.size() == 4 && channel(f, "turbulence") &&
			channel(f, "turbulence")->units == "m^2/s^2" && f.channels[2].name == "turbulence";
		double worst = 0;
		for (std::size_t q = 0; ok && q < 4; ++q) worst = std::max(worst, std::fabs(Float(channel(f, "turbulence")->values[q]) - expected)/expected);
		// On a fine patch (2 cm edges, about the grid's cutoff) the synthetic velocity is of the sub-grid energy's order.
		std::string fineDom;
		std::vector<std::array<double,3>> finePts;
		for (int q = 0; q < 24; ++q) finePts.push_back({{0.3 + 0.017*q, 0.5 + 0.02*(q % 3), 0.4 + 0.013*q}});
		const auto fine = Surface(finePts, fineDom);
		const auto fineAccept = declaration(fineDom);
		auto turbulentFine = adapterOf(fineAccept, {});
		FieldFrame ff;
		double rms = 0;
		const bool fineOk = turbulentFine && convert(*turbulentFine, fineAccept, b, fine, ff) && channel(ff, "velocity");
		for (std::size_t q = 0; fineOk && q < finePts.size(); ++q) {
			const double du[3] = {Float(channel(ff, "velocity")->values[3*q]) - gamma*finePts[q][2], Float(channel(ff, "velocity")->values[3*q + 1]),
				Float(channel(ff, "velocity")->values[3*q + 2])};
			rms += (du[0]*du[0] + du[1]*du[1] + du[2]*du[2])/static_cast<double>(finePts.size());
		}
		std::printf("  Smagorinsky on a 3 /s shear: k %.6e m^2/s^2 (closed form %.6e); synthetic velocity rms on a 2 cm patch %.4f m/s "
			"(sqrt(2 k / 3) %.4f)\n", ok ? Float(channel(f, "turbulence")->values[0]) : 0.0, expected, std::sqrt(rms), std::sqrt(2*expected/3));
		Check(ok && worst < 1e-5, "the turbulence channel is the Smagorinsky energy of the resolved shear", std::to_string(worst));
		Check(fineOk && std::sqrt(rms) > 0.1*std::sqrt(expected) && std::sqrt(rms) < 3*std::sqrt(expected),
			"the synthetic sub-grid velocity is added to the gas's velocity, of the sub-grid energy's order", std::to_string(std::sqrt(rms)));
		GridFrame calm;
		calm.channels = {Uniform("temperature", "K", {500}), Uniform("velocity", "m/s", {0.5, 0, 2})};
		b.before = frame(calm);
		FieldFrame fc, fn;
		auto none = adapterOf(accept, {{"turbulence", V::String("none")}});
		Check(convert(*turbulent, accept, b, surface, fc) && none && convert(*none, accept, b, surface, fn) &&
			Float(channel(fc, "turbulence")->values[0]) == 0 && channel(fc, "velocity")->values == channel(fn, "velocity")->values,
			"a uniform gas has no sub-grid energy and no synthetic velocity", error);
		// The same inputs give the same bytes; another seed another field.
		b.before = frame(g);
		std::shared_ptr<const Bytes> one, two, other;
		auto seeded = adapterOf(accept, {{"seed", V::Unsigned(7)}});
		Check(turbulent->ConvertBracketed(offer, accept, b, {surface}, NoStatics, one, error) &&
			turbulent->ConvertBracketed(offer, accept, b, {surface}, NoStatics, two, error) && *one == *two && seeded &&
			seeded->ConvertBracketed(offer, accept, b, {surface}, NoStatics, other, error) && *other != *one &&
			seeded->Identity() != turbulent->Identity(), "the synthetic field is a pure function of its inputs and its seed", error);
		Check(!adapterOf(accept, {{"turbulence", V::String("loud")}}) && !adapterOf(accept, {{"time_interpolation", V::String("cubic")}}) &&
			!adapterOf(accept, {{"turbulence_time", V::Float(0)}}) && !adapterOf(accept, {{"seed", V::Float(1.5)}}),
			"invalid time and turbulence parameters are refused");
	}
	// ---- The synthetic field itself (SubgridVelocityField): divergence-free, its energy and its correlation time against
	// the model's continuous spectrum (computed here by quadrature, not from the implementation's shells), the hold's
	// mean against quadrature of point values.
	{
		const double Pi = 3.14159265358979323846, kc = Pi/0.0306, tauc = 0.1;
		// E(k) ~ k^(-5/3) above kc; the patch filter's square averaged over directions (in-plane filter about a normal).
		auto target = [&](double h, bool inPlane, bool timeWeighted) {
			double num = 0, den = 0;
			const int N = 20000;
			const double top = std::log(4096.0);
			for (int i = 0; i <= N; ++i) {
				const double xi = top*i/N, k = kc*std::exp(xi), w = (i == 0 || i == N ? 0.5 : 1)*std::pow(k, -2.0/3.0);   // k^(-5/3) dk = k^(-2/3) dxi
				double g2 = 0;
				if (inPlane) { const int M = 400; for (int j = 0; j < M; ++j) { const double mu = (j + 0.5)/M; g2 += std::exp(-k*k*h*h*(1 - mu*mu)/12)/M; } }
				else g2 = std::exp(-k*k*h*h/12);
				num += w*g2*(timeWeighted ? tauc*std::pow(kc/k, 2.0/3.0) : 1.0);
				den += timeWeighted ? w*g2 : w;
			}
			return num/den;
		};
		// Divergence by central differences (a point in time and a hold's mean), in a sweeping mean flow.
		for (double window : {0.0, 1.0/60}) {
			SubgridVelocityField field(kc, 0.0, tauc, 3, 0.37, 0.37 + window);
			const double mean[3] = {1, 2, -0.5};
			double worst = 0;
			for (int p = 0; p < 12; ++p) {
				const double x[3] = {0.1*p, 0.37 - 0.05*p, 1.3 + 0.07*p}, d = 1e-7;
				double grad = 0, div = 0;
				for (int j = 0; j < 3; ++j) {
					double xp[3] = {x[0], x[1], x[2]}, xm[3] = {x[0], x[1], x[2]}, up[3], um[3];
					xp[j] += d; xm[j] -= d;
					field.Velocity(xp, mean, nullptr, 0.05, up);
					field.Velocity(xm, mean, nullptr, 0.05, um);
					for (int i = 0; i < 3; ++i) grad += std::pow((up[i] - um[i])/(2*d), 2);
					div += (up[j] - um[j])/(2*d);
				}
				worst = std::max(worst, std::fabs(div)/std::sqrt(grad));
			}
			std::printf("  synthetic field (%s): |div u| / |grad u| <= %.2e over 12 points\n", window > 0 ? "hold mean" : "point", worst);
			Check(field.Modes() > 0 && worst < 1e-5, "the synthetic sub-grid velocity is divergence-free", std::to_string(worst));
		}
		// Energy: (1/2) <|u|^2> over many points and realisations = k times the filtered spectrum's share.
		for (int c = 0; c < 3; ++c) {
			const double h = c == 0 ? 0.0 : 0.02;
			const double normal[3] = {0, 0, 1}, mean[3] = {c == 2 ? 3.0 : 0.0, 0, 0}, k = 0.04;
			double e = 0;
			int samples = 0;
			for (int it = 0; it < 4000; ++it) {
				const double t = 0.02*it;
				SubgridVelocityField field(kc, h, tauc, 11, t, t);
				for (int p = 0; p < 32; ++p) {
					const double x[3] = {0.53*p, 0.31*p - 2, 0.17*p + 1};
					double u[3];
					field.Velocity(x, mean, c == 1 ? normal : nullptr, k, u);
					e += 0.5*(u[0]*u[0] + u[1]*u[1] + u[2]*u[2]);
					++samples;
				}
			}
			e /= samples;
			const double want = k*target(h, c == 1, false);
			std::printf("  synthetic energy (%s): %.5f m^2/s^2, model %.5f (ratio %.4f)\n",
				c == 0 ? "no patch filter" : c == 1 ? "2 cm patch, in-plane filter" : "2 cm patch, swept at 3 m/s", e, want, e/want);
			Check(std::fabs(e/want - 1) < 0.05, "the synthetic field carries the target sub-grid energy", std::to_string(e/want));
		}
		// Correlation time at rest: the integral of the normalised autocorrelation = the spectrum-weighted Lagrangian
		// time tau_c (kc / k)^(2/3).
		{
			const double h = 0.02, dt = tauc/40, mean[3] = {0, 0, 0};
			const int steps = 8000, lags = 140, points = 16;
			std::vector<std::array<double,3>> series(std::size_t(steps)*points);
			for (int it = 0; it < steps; ++it) {
				SubgridVelocityField field(kc, h, tauc, 5, it*dt, it*dt);
				for (int p = 0; p < points; ++p) {
					const double x[3] = {0.71*p, -0.43*p, 0.29*p};
					field.Velocity(x, mean, nullptr, 1.0, series[std::size_t(it)*points + p].data());
				}
			}
			double integral = 0, r0 = 0;
			std::vector<double> r(lags + 1, 0.0);
			for (int l = 0; l <= lags; ++l) {
				double s = 0;
				int n = 0;
				for (int it = 0; it + l < steps; ++it) for (int p = 0; p < points; ++p) {
					const auto& a = series[std::size_t(it)*points + p];
					const auto& b2 = series[std::size_t(it + l)*points + p];
					s += a[0]*b2[0] + a[1]*b2[1] + a[2]*b2[2];
					++n;
				}
				r[l] = s/n;
			}
			r0 = r[0];
			for (int l = 0; l < lags; ++l) integral += 0.5*(r[l] + r[l + 1])/r0*dt;
			const double want = target(h, false, true);
			std::printf("  synthetic correlation time at rest: %.4f s, model %.4f s (ratio %.4f)\n", integral, want, integral/want);
			Check(std::fabs(integral/want - 1) < 0.1, "the synthetic field's integral time is the model's Lagrangian time", std::to_string(integral/want));
		}
		// The hold's mean (closed form) against a fine midpoint rule of point values, swept at 4 m/s (to about 100 Hz).
		{
			const double t0 = 0.5, t1 = 0.5 + 1.0/60, mean[3] = {0, 4, 0}, normal[3] = {1, 0, 0};
			SubgridVelocityField held(kc, 0.02, tauc, 9, t0, t1);
			double worst = 0, scale = 0;
			for (int p = 0; p < 8; ++p) {
				const double x[3] = {0.2*p, 1 + 0.1*p, 0.3};
				double u[3], q[3] = {0, 0, 0};
				held.Velocity(x, mean, normal, 0.03, u);
				const int M = 4000;
				for (int i = 0; i < M; ++i) {
					const double t = t0 + (i + 0.5)*(t1 - t0)/M;
					SubgridVelocityField point(kc, 0.02, tauc, 9, t, t);
					double v[3];
					point.Velocity(x, mean, normal, 0.03, v);
					for (int c = 0; c < 3; ++c) q[c] += v[c]/M;
				}
				for (int c = 0; c < 3; ++c) { worst = std::max(worst, std::fabs(u[c] - q[c])); scale = std::max(scale, std::fabs(q[c])); }
			}
			Check(worst < 1e-4*std::max(scale, 1e-3), "the hold's mean is the mean of the field over the hold", std::to_string(worst) + " of " + std::to_string(scale));
		}
	}
}
}

int Run()
{
	std::string error;
	Check(RegisterBuiltinPortAdapters(error), "register", error);
	const auto ids = RegisteredPortAdapterFactories();
	Check(ids.size() >= 6 && std::find(ids.begin(), ids.end(), std::string(GasSampleAdapterId)) != ids.end(),
		"six built-in factories (m3a.11: gas_sample)");
	// ---------------------------------------------------------------- unit table
	{
		double f = 0;
		Check(UnitFactor("cm/s", "m/s", f) && f == 1e-2, "cm/s -> m/s");
		Check(UnitFactor("g/m^3", "kg/m^3", f) && f == 1e-3, "g/m^3 -> kg/m^3");
		Check(UnitFactor("kN", "N", f) && f == 1e3, "kN -> N");
		Check(!UnitFactor("m", "s", f) && !UnitFactor("K", "C", f), "no conversion between quantities or affine units");
	}
	// ---------------------------------------------------------------- unit_scale
	{
		const std::string dom = RISE::RISECBOR64::SHA256Hex(Bytes{1});
		const auto offer = Port("out", "field.v1", true, "load", "kN", {{"force", "force", "kN", 3}}, dom);
		const auto accept = Port("in", "field.v1", false, "load", "N", {{"force", "force", "N", 3}}, dom);
		auto adapter = FindPortAdapter(offer, accept);
		Check(adapter != nullptr, "unit_scale is found automatically");
		std::string why;
		Check(!PortsCompatible(offer, accept, why), "the ports themselves are incompatible");
		FieldFrame f; f.domain = dom; f.count = 1; f.channels = {{"force", "kN", 3, {Bits(1), Bits(-2), Bits(0.5)}}};
		Bytes in; EncodeField(f, Budget, in, error);
		std::shared_ptr<const Bytes> out, again;
		Check(adapter && adapter->Convert(offer, accept, in, NoStatics, out, error), "convert", error);
		FieldFrame g;
		Check(out && DecodeField(*out, Budget, g, error) && g.channels[0].units == "N" && Float(g.channels[0].values[1]) == -2000,
			"kN to N on a field", error);
		Check(adapter->Convert(offer, accept, in, NoStatics, again, error) && *again == *out, "pure: the same bytes give the same bytes");
		Check(adapter->Fidelity() == "predictive" && !adapter->Identity().empty(), "exact adapter");
		// transform.v1 cm -> m.
		const auto to = Port("s", TransformCodec, true, "rigid body state", "cm", {});
		const auto ta = Port("s", TransformCodec, false, "rigid body state", "m", {});
		TransformFrame t; t.lengthUnits = "cm"; TransformBody b; b.name = "x"; b.position = {{100, 0, 50}}; b.velocity = {{10, 0, 0}};
		t.bodies = {b};
		Bytes tin; EncodeTransforms(t, Budget, tin, error);
		auto ta2 = FindPortAdapter(to, ta);
		TransformFrame tout;
		Check(ta2 && ta2->Convert(to, ta, tin, NoStatics, out, error) && DecodeTransforms(*out, Budget, tout, error) &&
			tout.lengthUnits == "m" && tout.bodies[0].position[0] == 1 && tout.bodies[0].velocity[0] == 0.1, "cm to m on transforms", error);
		// grid.v1 cm/s -> m/s.
		const auto go = Port("v", "grid.v1", true, "flow", "cm/s", {{"velocity", "velocity", "cm/s", 3}});
		const auto ga = Port("v", "grid.v1", false, "flow", "m/s", {{"velocity", "velocity", "m/s", 3}});
		GridFrame gf; gf.channels = {Uniform("velocity", "cm/s", {100, 0, -50})};
		Bytes gin; Check(EncodeGrid(gf, Budget, gin, error), "encode grid", error);
		GridFrame gout;
		auto ga2 = FindPortAdapter(go, ga);
		Check(ga2 && ga2->Convert(go, ga, gin, NoStatics, out, error) && DecodeGrid(*out, Budget, gout, error) &&
			gout.channels[0].units == "m/s" && Float(gout.channels[0].blocks[0].values[0]) == 1, "cm/s to m/s on a grid", error);
	}
	// ---------------------------------------------------------------- field_relabel
	{
		const std::string dom = RISE::RISECBOR64::SHA256Hex(Bytes{2});
		const auto offer = Port("out", "field.v1", true, "surface load", "Pa", {{"push", "pressure", "Pa", 1}}, dom);
		const auto accept = Port("in", "field.v1", false, "surface load", "Pa", {{"pressure", "pressure", "Pa", 1}}, dom);
		auto adapter = FindPortAdapter(offer, accept);
		Check(adapter != nullptr, "field_relabel is found automatically (positional)");
		FieldFrame f; f.domain = dom; f.count = 2; f.channels = {{"push", "Pa", 1, {Bits(3), Bits(4)}}};
		Bytes in; EncodeField(f, Budget, in, error);
		std::shared_ptr<const Bytes> out;
		FieldFrame g;
		Check(adapter && adapter->Convert(offer, accept, in, NoStatics, out, error) && DecodeField(*out, Budget, g, error) &&
			g.channels[0].name == "pressure" && g.channels[0].values == f.channels[0].values, "relabelled, values bit for bit", error);
		PortAdapterContext ctx; ctx.offer = &offer; ctx.accept = &accept;
		auto explicitMap = CreatePortAdapter(FieldRelabelAdapterId, V::MapValue({{"channels", V::ArrayValue({V::ArrayValue({
			V::String("push"), V::String("pressure")})})}}), ctx, error);
		Check(explicitMap && explicitMap->Identity() != adapter->Identity(), "an explicit map has its own identity", error);
		const auto otherDomain = Port("in", "field.v1", false, "surface load", "Pa", {{"pressure", "pressure", "Pa", 1}},
			RISE::RISECBOR64::SHA256Hex(Bytes{3}));
		Check(!FindPortAdapter(offer, otherDomain), "no relabel across different domains");
	}
	// ---------------------------------------------------------------- rigid_surface
	{
		const std::vector<double> local = {-0.5, 0, 0, 0.5, 0, 0, 0, 0.5, 0, 0, 0, 0.5};
		const std::vector<std::uint32_t> tris = {0, 2, 1, 0, 1, 3, 0, 3, 2, 1, 2, 3};
		V::Values vs, ts;
		for (double x : local) vs.push_back(V::Float(x));
		for (auto k : tris) ts.push_back(V::Unsigned(k));
		const auto offer = Port("body_state", TransformCodec, true, "rigid body state", "m", {});
		const auto accept = Port("collider_surface", "mesh.v2", false, "collider surface", "m", {},
			MeshTopologyDigest(4, tris));
		PortAdapterContext ctx; ctx.offer = &offer; ctx.accept = &accept;
		auto adapter = CreatePortAdapter(RigidSurfaceAdapterId, V::MapValue({{"body", V::String("box")},
			{"vertices", V::ArrayValue(vs)}, {"triangles", V::ArrayValue(ts)}}), ctx, error);
		Check(adapter != nullptr, "rigid_surface with an explicit surface", error);
		TransformFrame t;
		TransformBody b; b.name = "box"; b.position = {{1, 2, 3}};
		const double c = std::cos(0.25), s = std::sin(0.25);
		b.orientation = {{c, 0, 0, s}};               // 0.5 rad about z
		b.velocity = {{0.5, 0, 0}}; b.angularVelocity = {{0, 0, 2}};
		t.bodies = {b};
		Bytes in; EncodeTransforms(t, Budget, in, error);
		std::shared_ptr<const Bytes> out;
		MeshFrame m;
		Check(adapter && adapter->Convert(offer, accept, in, NoStatics, out, error) && DecodeMesh(*out, Budget, m, error), "convert", error);
		// Vertex 0: r = R (-0.5, 0, 0) = (-0.5 cos 0.5, -0.5 sin 0.5, 0); v = v + w x r.
		const double rx = -0.5*std::cos(0.5), ry = -0.5*std::sin(0.5);
		Check(std::fabs(Float(m.positions[0]) - (1 + rx)) < 1e-6 && std::fabs(Float(m.positions[1]) - (2 + ry)) < 1e-6,
			"placed by the rigid transform");
		Check(std::fabs(Float(m.velocities[0]) - (0.5 - 2*ry)) < 1e-6 && std::fabs(Float(m.velocities[1]) - 2*rx) < 1e-6,
			"rigid-motion vertex velocity v + w x r");
		Check(MeshTopologyDigest(4, m.indices) == accept.domain && m.normals.size() == 12, "the collider's topology, with normals");
		const auto wrong = Port("collider_surface", "mesh.v2", false, "collider surface", "m", {}, MeshTopologyDigest(4, {0, 1, 2}));
		ctx.accept = &wrong;
		Check(!CreatePortAdapter(RigidSurfaceAdapterId, V::MapValue({{"body", V::String("box")}, {"vertices", V::ArrayValue(vs)},
			{"triangles", V::ArrayValue(ts)}}), ctx, error), "a surface of another topology is refused");
		ctx.accept = &accept;
		Check(!CreatePortAdapter(RigidSurfaceAdapterId, V::MapValue({{"body", V::String("box")}}), ctx, error),
			"no surface and no rigid record: refused");
		TransformFrame other; TransformBody o; o.name = "ball"; other.bodies = {o};
		Bytes oin; EncodeTransforms(other, Budget, oin, error);
		Check(!adapter->Convert(offer, accept, oin, NoStatics, out, error), "a transform set without the body is refused");
	}
	// ---------------------------------------------------------------- aerodynamic_drag
	{
		// A unit square sheet in z = 0.5 (normal +z), two triangles, at rest; flow u = (1, 0, 4) m/s.
		MeshFrame sheet;
		const double pts[4][3] = {{0.25, 0.25, 0.5}, {0.75, 0.25, 0.5}, {0.75, 0.75, 0.5}, {0.25, 0.75, 0.5}};
		for (auto& p : pts) for (double x : p) sheet.positions.push_back(Bits(x));
		for (int k = 0; k < 4; ++k) { sheet.velocities.insert(sheet.velocities.end(), {Bits(0), Bits(0), Bits(0)}); sheet.normals.insert(sheet.normals.end(), {Bits(0), Bits(0), Bits(1)}); }
		sheet.velocities[0] = Bits(0.5);   // vertex 0 moves at 0.5 m/s in x
		sheet.velocityUnits = "m/s";
		sheet.indices = {0, 1, 2, 0, 2, 3};
		auto surface = std::make_shared<Bytes>();
		Check(EncodeMesh(sheet, Budget, *surface, error), "encode sheet", error);
		const auto offer = Port("volume", "grid.v1", true, "volume", "-", {});
		const auto accept = Port("surface_load", "field.v1", false, "surface load", "Pa",
			{{"pressure", "pressure", "Pa", 1}, {"traction", "traction", "Pa", 3}}, MeshTopologyDigest(4, sheet.indices));
		PortAdapterContext ctx; ctx.offer = &offer; ctx.accept = &accept;
		auto check = [&](const char* what, GridFrame g, V params, double rho, double uScale) {
			Bytes in; EncodeGrid(g, Budget, in, error);
			auto adapter = CreatePortAdapter(AerodynamicDragAdapterId, params, ctx, error);
			std::shared_ptr<const Bytes> out;
			FieldFrame f;
			const bool ok = adapter && adapter->ConvertWithAuxiliary(offer, accept, in, {surface}, NoStatics, out, error) &&
				DecodeField(*out, Budget, f, error) && f.channels.size() == 1 && f.channels[0].name == "traction";
			Check(ok, std::string("drag: ") + what, error);
			if (!ok) return;
			// Vertex 1 (at rest): rel = u; un = 4 -> normal 0.5 rho Cn 16; tangential 0.5 rho Ct |1| (1, 0, 0).
			const double cn = 1.2, ct = 0.02;
			const double tz = 0.5*rho*cn*16*uScale*uScale, tx = 0.5*rho*ct*1*1*uScale*uScale;
			Check(std::fabs(Float(f.channels[0].values[5]) - tz) < 1e-5*tz && std::fabs(Float(f.channels[0].values[3]) - tx) < 1e-4*tx,
				std::string("closed-form drag on a vertex at rest: ") + what, std::to_string(Float(f.channels[0].values[5])) + " vs " + std::to_string(tz));
			// Vertex 0 moves with 0.5 m/s in x: tangential relative speed 0.5 (in m/s units of the flow).
			const double rel = uScale*1 - 0.5;
			Check(std::fabs(Float(f.channels[0].values[0]) - 0.5*rho*ct*std::fabs(rel)*rel) < 1e-6, std::string("relative velocity: ") + what);
			Check(adapter->Fidelity() == "preview", "drag is a model: preview");
		};
		GridFrame g1; g1.channels = {Uniform("velocity", "m/s", {1, 0, 4})};
		check("constant density", g1, V::MapValue({}), 1.2, 1);
		GridFrame g2; g2.channels = {Uniform("density", "kg/m^3", {0.4}), Uniform("velocity", "m/s", {1, 0, 4})};
		check("density channel", g2, V::MapValue({{"density_channel", V::String("density")}}), 0.4, 1);
		GridFrame g3; g3.channels = {Uniform("temperature", "K", {600}), Uniform("velocity", "cm/s", {100, 0, 400})};
		check("ideal gas, cm/s", g3, V::MapValue({{"temperature_channel", V::String("temperature")}}), 101325*0.028964/(8.314462618*600), 1);
		// Without the surface: refused.
		Bytes in; EncodeGrid(g1, Budget, in, error);
		auto adapter = CreatePortAdapter(AerodynamicDragAdapterId, V::MapValue({}), ctx, error);
		std::shared_ptr<const Bytes> out;
		Check(!adapter->ConvertWithAuxiliary(offer, accept, in, {}, NoStatics, out, error), "drag needs the surface");
		Check(!CreatePortAdapter(AerodynamicDragAdapterId, V::MapValue({{"normal_coefficient", V::Float(-1)}}), ctx, error),
			"a negative coefficient is refused");
		Check(!CreatePortAdapter(AerodynamicDragAdapterId, V::MapValue({{"wind", V::Float(1)}}), ctx, error), "unknown parameters are refused");
		Check(CreatePortAdapter(AerodynamicDragAdapterId, V::MapValue({{"normal_coefficient", V::Float(2)}}), ctx, error)->Identity() !=
			adapter->Identity(), "the coefficients enter the identity");
	}
	// ---------------------------------------------------------------- gas_sample (cloth.shell m3a.11 surface_air)
	{
		// The same sheet: the gas at its vertices, no model (the cloth's air model makes the load).
		MeshFrame sheet;
		const double pts[4][3] = {{0.25, 0.25, 0.5}, {0.75, 0.25, 0.5}, {0.75, 0.75, 0.5}, {0.25, 0.75, 0.5}};
		for (auto& p : pts) for (double x : p) sheet.positions.push_back(Bits(x));
		sheet.indices = {0, 1, 2, 0, 2, 3};
		auto surface = std::make_shared<Bytes>();
		Check(EncodeMesh(sheet, Budget, *surface, error), "encode sheet", error);
		const auto offer = Port("volume", "grid.v1", true, "volume", "-", {});
		const auto accept = Port("surface_air", "field.v1", false, "surface air", "m/s",
			{{"density", "density", "kg/m^3", 1}, {"temperature", "temperature", "K", 1}, {"velocity", "velocity", "m/s", 3}},
			MeshTopologyDigest(4, sheet.indices));
		PortAdapterContext ctx; ctx.offer = &offer; ctx.accept = &accept;
		// These checks are of the sampling itself (m3a.11's three channels), so they set `turbulence none`
		// (adapter version 2's default adds the synthetic sub-grid velocity and a fourth channel: checked below).
		auto plain = [](const V& params) {
			V::Members m = params.GetMap();
			m.emplace_back("turbulence", V::String("none"));
			return V::MapValue(m);
		};
		auto sample = [&](const GridFrame& g, const V& params, FieldFrame& f) {
			Bytes in; EncodeGrid(g, Budget, in, error);
			auto adapter = CreatePortAdapter(GasSampleAdapterId, plain(params), ctx, error);
			std::shared_ptr<const Bytes> out;
			return adapter && adapter->ConvertWithAuxiliary(offer, accept, in, {surface}, NoStatics, out, error) &&
				DecodeField(*out, Budget, f, error) && f.channels.size() == 3 && f.channels[0].name == "density" &&
				f.channels[1].name == "temperature" && f.channels[2].name == "velocity" && f.count == 4 && f.domain == accept.domain;
		};
		// 600 K gas at 4 m/s up (cm/s in the grid): rho = p M / (R T) by the ideal gas law.
		GridFrame g; g.channels = {Uniform("temperature", "K", {600}), Uniform("velocity", "cm/s", {100, 0, 400})};
		FieldFrame f;
		Check(sample(g, V::MapValue({}), f), "gas_sample converts a temperature and velocity grid", error);
		const double rho = 101325*0.028964/(8.314462618*600);
		bool exact = true;
		for (std::size_t q = 0; q < 4 && f.channels.size() == 3; ++q)
			exact = exact && std::fabs(Float(f.channels[0].values[q]) - rho) < 1e-6*rho && Float(f.channels[1].values[q]) == 600.0f &&
				std::fabs(Float(f.channels[2].values[3*q]) - 1) < 1e-6 && Float(f.channels[2].values[3*q + 1]) == 0.0f &&
				std::fabs(Float(f.channels[2].values[3*q + 2]) - 4) < 1e-6;
		Check(exact, "gas_sample: the ideal-gas density, the temperature and the velocity in m/s at every vertex");
		// A density channel wins; no temperature channel: the ambient temperature.
		GridFrame g2; g2.channels = {Uniform("density", "kg/m^3", {0.4}), Uniform("velocity", "m/s", {0, 0, 0})};
		FieldFrame f2;
		Check(sample(g2, V::MapValue({{"density_channel", V::String("density")}, {"temperature_channel", V::String("")}}), f2) &&
			std::fabs(Float(f2.channels[0].values[0]) - 0.4) < 1e-7 && Float(f2.channels[1].values[0]) == static_cast<float>(288.15),
			"gas_sample: a density channel, the ambient temperature without a temperature channel", error);
		FieldFrame f3;
		Check(!sample(g2, V::MapValue({}), f3), "gas_sample refuses a grid without the named temperature channel");
		Bytes in; EncodeGrid(g, Budget, in, error);
		auto adapter = CreatePortAdapter(GasSampleAdapterId, V::MapValue({}), ctx, error);
		std::shared_ptr<const Bytes> out;
		Check(adapter && !adapter->ConvertWithAuxiliary(offer, accept, in, {}, NoStatics, out, error), "gas_sample needs the surface");
		Check(!CreatePortAdapter(GasSampleAdapterId, V::MapValue({{"normal_coefficient", V::Float(1)}}), ctx, error),
			"gas_sample has no load coefficients (unknown parameters refused)");
		// Version 2: the synthetic turbulence (the default) is a model, so preview; without it the sampling is
		// exact (predictive) as in m3a.11.
		auto exactAdapter = CreatePortAdapter(GasSampleAdapterId, plain(V::MapValue({})), ctx, error);
		Check(adapter && exactAdapter && adapter->Fidelity() == "preview" && exactAdapter->Fidelity() == "predictive" &&
			CreatePortAdapter(GasSampleAdapterId, plain(V::MapValue({{"ambient_pressure", V::Float(9e4)}})), ctx, error)->Identity() !=
			exactAdapter->Identity() && exactAdapter->Identity() != adapter->Identity(),
			"gas_sample: exact sampling (predictive) without the synthetic turbulence; its parameters enter the identity");
		GasSampleTimeAndTurbulence(offer, accept);
	}
	// ---------------------------------------------------------------- contact_reaction
	{
		const std::vector<std::string> bodies = {"ball", "box"};
		const auto offer = Port("collider_reaction", "field.v1", true, "contact reaction", "N",
			{{"force", "force", "N", 3}, {"point", "position", "m", 3}, {"torque", "torque", "N m", 3}});
		const auto accept = Port("body_load", "field.v1", false, "body load", "N",
			{{"force", "force", "N", 3}, {"point", "position", "m", 3}, {"torque", "torque", "N m", 3}}, TransformBodyDomain(bodies));
		PortAdapterContext ctx; ctx.offer = &offer; ctx.accept = &accept;
		auto adapter = CreatePortAdapter(ContactReactionAdapterId, V::MapValue({{"targets", V::ArrayValue({V::String("box"), V::String("box")})},
			{"bodies", V::ArrayValue({V::String("ball"), V::String("box")})}}), ctx, error);
		Check(adapter != nullptr, "contact_reaction", error);
		FieldFrame f; f.domain = RISE::RISECBOR64::SHA256Hex(Bytes{9}); f.count = 2;
		f.channels = {{"force", "N", 3, {Bits(1), Bits(0), Bits(0), Bits(0), Bits(2), Bits(0)}},
			{"point", "m", 3, {Bits(0), Bits(0), Bits(0), Bits(1), Bits(0), Bits(0)}},
			{"torque", "N m", 3, {Bits(0), Bits(0), Bits(0.5), Bits(0), Bits(0), Bits(0)}}};
		Bytes in; EncodeField(f, Budget, in, error);
		std::shared_ptr<const Bytes> out;
		FieldFrame g;
		Check(adapter && adapter->Convert(offer, accept, in, NoStatics, out, error) && DecodeField(*out, Budget, g, error) &&
			g.domain == accept.domain && g.count == 2, "convert", error);
		// box (index 1): force (1, 2, 0) at (0, 0, 0); torque 0.5 + (1, 0, 0) x (0, 2, 0) = (0, 0, 2.5).
		Check(Float(g.channels[0].values[3]) == 1 && Float(g.channels[0].values[4]) == 2 && Float(g.channels[2].values[5]) == 2.5 &&
			Float(g.channels[0].values[0]) == 0, "two colliders onto one body, torque moved to its point; the other body gets nothing");
		Check(!CreatePortAdapter(ContactReactionAdapterId, V::MapValue({{"targets", V::ArrayValue({V::String("cup")})},
			{"bodies", V::ArrayValue({V::String("ball"), V::String("box")})}}), ctx, error), "an unknown target body is refused");
	}
	Check(!CreatePortAdapter("no_such_adapter", V::MapValue({}), PortAdapterContext(), error), "an unknown adapter id is refused");
	if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
	std::cout << "SimulationPortAdapterTest: all checks passed\n";
	return 0;
}

} // namespace Suite_SimulationPortAdapterTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SimulationGroupTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationGroupTest] ---\n");
		const int rc = Suite_SimulationGroupTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationGroupTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationGroupSceneTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationGroupSceneTest] ---\n");
		const int rc = Suite_SimulationGroupSceneTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationGroupSceneTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationCouplingTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationCouplingTest] ---\n");
		const int rc = Suite_SimulationCouplingTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationCouplingTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationOwnedCouplingTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationOwnedCouplingTest] ---\n");
		const int rc = Suite_SimulationOwnedCouplingTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationOwnedCouplingTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SimulationPortAdapterTest") == 0) {
		++ran;
		std::printf("\n--- [SimulationPortAdapterTest] ---\n");
		const int rc = Suite_SimulationPortAdapterTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SimulationPortAdapterTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SimulationGroupSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
