//////////////////////////////////////////////////////////////////////
//
//  ClothSuiteTest.cpp
//  Consolidated cloth solver, rigid primitive, and validation tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/SimulationMesh.h"
#include "../src/Library/Simulation/SimulationTransform.h"
#include "../src/Library/Simulation/Rigid/RigidSolver.h"
#include "../src/Library/Simulation/Cloth/ClothSolver.h"
#include "../src/Library/Simulation/Coupling/ClothRigidCoupling.h"
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
#include "../src/Library/Simulation/SimulationField.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationWorker.h"
#include "TestTempDir.h"
#include <fstream>
#include <map>
#include <sstream>
#include "../src/Library/Simulation/Cloth/ClothValidation.h"
#include "../src/Library/Simulation/Cloth/ClothContact.h"
#include <complex>
#include <cstdlib>
#include <limits>
#include <random>
#include <thread>

// ============================================================================
//  Sub-suite: ClothRigidPrimitiveTest (from ClothRigidPrimitiveTest.cpp)
// ============================================================================
namespace Suite_ClothRigidPrimitiveTest {
// Simulation M9 (src/Library/Parsers/README.md, "Coupling (M6)"): analytic rigid bodies two-way coupled to cloth that
// also collide with each other.  A rigid.bodies sphere or box takes its coupling surface from a mesh
// (`surface_vertices` / `surface_triangles`, or a scene object's geometry with `surface_input`; world space at
// t = 0 with the body at its initial pose); the cloth's port collider made from the same mesh then has that
// surface's topology, so rigid_surface drives it, while the body keeps its analytic shape for mass, planes and
// body-body contact (mesh bodies take none).
//
//   A  zero gravity, a free cotton sheet: a box moving up strikes a sphere at rest below the sheet (body-body
//      contact), the sphere is thrown into the sheet (cloth contact, the reaction returned to it): the total
//      linear momentum of the sheet and both bodies is conserved (implicit Gauss-Seidel coupling); the sphere
//      gains the box's momentum, then the sheet does
//   B  a trampoline: a sphere and, above it, a box dropped on a sheet pinned at its corners: the box lands on the
//      sphere (body-body), both are caught by the sheet (neither passes it); the frames of a run do not depend on
//      the surface's origin (a tessellation unlike the shape's own record surface)
//   C  refusals and the record: a mesh body with a surface is refused; without one the rigid record and the
//      effective parameters are unchanged; the record carries the given surface in the body frame


namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
constexpr std::size_t Budget = std::size_t(256) << 20;
constexpr double Pi = 3.14159265358979323846;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
V Vec(double a, double b, double c) { return V::ArrayValue({V::Float(a), V::Float(b), V::Float(c)}); }
double F32(std::uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }

// A latitude-longitude sphere (not the rigid record's icosphere) and a box of 8 corners, world space.
struct Mesh { std::vector<double> v; std::vector<std::uint32_t> t; };
Mesh UVSphere(const std::array<double,3>& c, double r, int rings = 6, int segments = 10)
{
	Mesh m;
	m.v.insert(m.v.end(), {c[0], c[1] + r, c[2]});
	for (int i = 1; i < rings; ++i) {
		const double th = Pi*i/rings;
		for (int j = 0; j < segments; ++j) {
			const double ph = 2*Pi*j/segments;
			m.v.insert(m.v.end(), {c[0] + r*std::sin(th)*std::cos(ph), c[1] + r*std::cos(th), c[2] - r*std::sin(th)*std::sin(ph)});
		}
	}
	m.v.insert(m.v.end(), {c[0], c[1] - r, c[2]});
	const std::uint32_t south = std::uint32_t(m.v.size()/3 - 1);
	auto ring = [&](int i, int j) { return std::uint32_t(1 + (i - 1)*segments + (j % segments)); };
	for (int j = 0; j < segments; ++j) m.t.insert(m.t.end(), {0u, ring(1, j), ring(1, j + 1)});
	for (int i = 1; i + 1 < rings; ++i)
		for (int j = 0; j < segments; ++j) {
			m.t.insert(m.t.end(), {ring(i, j), ring(i + 1, j), ring(i + 1, j + 1)});
			m.t.insert(m.t.end(), {ring(i, j), ring(i + 1, j + 1), ring(i, j + 1)});
		}
	for (int j = 0; j < segments; ++j) m.t.insert(m.t.end(), {south, ring(rings - 1, j + 1), ring(rings - 1, j)});
	return m;
}
Mesh Box(const std::array<double,3>& c, double s)
{
	Mesh m;
	const double h = s/2;
	for (int k = 0; k < 8; ++k) m.v.insert(m.v.end(), {c[0] + (k & 1 ? h : -h), c[1] + (k & 2 ? h : -h), c[2] + (k & 4 ? h : -h)});
	const std::uint32_t f[12][3] = {{0, 2, 3}, {0, 3, 1}, {4, 5, 7}, {4, 7, 6}, {0, 1, 5}, {0, 5, 4},
		{2, 6, 7}, {2, 7, 3}, {0, 4, 6}, {0, 6, 2}, {1, 3, 7}, {1, 7, 5}};
	for (const auto& tri : f) m.t.insert(m.t.end(), {tri[0], tri[1], tri[2]});
	return m;
}
V Floats(const std::vector<double>& x) { V::Values out; for (double a : x) out.push_back(V::Float(a)); return V::ArrayValue(out); }
V Counts(const std::vector<std::uint32_t>& x) { V::Values out; for (auto a : x) out.push_back(V::Unsigned(a)); return V::ArrayValue(out); }

struct Body { std::string name; std::string shape; double size = 0, mass = 0; std::array<double,3> at{{0, 0, 0}}, velocity{{0, 0, 0}}; Mesh mesh; };

struct Scenario {
	std::vector<Body> bodies;
	bool gravity = true, pins = true;
	double sheetSize = 0.8, sheetY = 0;
	std::uint32_t vertices = 15;
	std::uint64_t frames = 31, substeps = 8;
	double rate = 30;
};

V RigidParameters(const Scenario& sc, bool withSurfaces)
{
	V::Values bodies;
	for (const Body& b : sc.bodies) {
		V::Members m{{"name", V::String(b.name)}, {"shape", V::String(b.shape)}, {"mass", V::Float(b.mass)},
			{"position", Vec(b.at[0], b.at[1], b.at[2])}, {"velocity", Vec(b.velocity[0], b.velocity[1], b.velocity[2])},
			{"restitution", V::Float(0.2)}, {"friction", V::Float(0.4)}};
		if (b.shape == "sphere") m.emplace_back("radius", V::Float(b.size));
		else m.emplace_back("size", Vec(b.size, b.size, b.size));
		if (withSurfaces) { m.emplace_back("surface_vertices", Floats(b.mesh.v)); m.emplace_back("surface_triangles", Counts(b.mesh.t)); }
		bodies.push_back(V::MapValue(m));
	}
	V::Members p{{"bodies", V::ArrayValue(bodies)}, {"frames", V::Unsigned(sc.frames)}, {"frame_rate", V::Float(sc.rate)},
		{"substeps", V::Unsigned(sc.substeps)}};
	if (!sc.gravity) p.emplace_back("gravity", Vec(0, 0, 0));
	return V::MapValue(p);
}

V ClothParameters(const Scenario& sc)
{
	V::Values colliders;
	for (const Body& b : sc.bodies)
		colliders.push_back(V::MapValue({{"type", V::String("mesh")}, {"vertices", Floats(b.mesh.v)}, {"triangles", Counts(b.mesh.t)},
			{"motion", V::MapValue({{"type", V::String("port")}, {"port", V::String("collider_" + b.name)}})}}));
	V::Members m{{"mode", V::String("bake")}, {"vertices_u", V::Unsigned(sc.vertices)}, {"vertices_v", V::Unsigned(sc.vertices)},
		{"size_u", V::Float(sc.sheetSize)}, {"size_v", V::Float(sc.sheetSize)}, {"origin", Vec(-0.5*sc.sheetSize, sc.sheetY, 0.5*sc.sheetSize)},
		{"frames", V::Unsigned(sc.frames)}, {"frame_rate", V::Float(sc.rate)}, {"substeps", V::Unsigned(sc.substeps)},
		{"material", V::String("cotton-plain-weave")}, {"colliders", V::ArrayValue(colliders)},
		{"drag_coefficient", V::Float(0)}};   // a vacuum: the momentum audits count gravity and contact only (m3a.9 defaults to still air)
	if (sc.pins) {
		V::Values pins;
		for (const char* corner : {"u0v0", "u1v0", "u0v1", "u1v1"}) pins.push_back(V::MapValue({{"select", V::String(corner)}}));
		m.emplace_back("pins", V::ArrayValue(pins));
	}
	if (!sc.gravity) {
		m.emplace_back("gravity", Vec(0, 0, 0));
		m.emplace_back("integrator", V::String("backward_euler"));
		m.emplace_back("damping", V::Bool(false));
	}
	return V::MapValue(m);
}

bool Build(SimulationGroup& g, const Scenario& sc, std::string& error)
{
	bool ok = g.AddMember("body", CreateSolver(RigidSolverId, error), RigidParameters(sc, true), error) &&
		g.AddMember("sheet", CreateSolver(ClothSolverId, error), ClothParameters(sc), error);
	V::Values targets;
	for (const Body& b : sc.bodies) {
		PortConnection c;
		c.fromMember = "body"; c.fromPort = "body_state"; c.toMember = "sheet"; c.toPort = "collider_" + b.name;
		c.adapter = RigidSurfaceAdapterId;
		c.adapterParameters = V::MapValue({{"body", V::String(b.name)}});
		ok = ok && g.Connect(c, error);
		targets.push_back(V::String(b.name));
	}
	PortConnection r;
	r.fromMember = "sheet"; r.fromPort = "collider_reaction"; r.toMember = "body"; r.toPort = "body_load";
	r.adapter = ContactReactionAdapterId;
	r.adapterParameters = V::MapValue({{"targets", V::ArrayValue(targets)}});
	ok = ok && g.Connect(r, error);
	GroupPolicy p;
	p.order = ExchangeOrder::GaussSeidel;
	p.memberOrder = {"body", "sheet"};
	p.subIterations = 30;
	p.convergenceTolerance = 1e-6;
	p.absoluteTolerance = 1e-4;
	p.aitken = true;
	p.onNonConvergence = GroupPolicy::NonConvergence::Halve;   // as conjurer: a resting contact converges on a shorter step
	p.minimumMacroStep = 0.002;
	return ok && g.Configure(p, EmptySceneInputs(), error);
}

struct Frame { std::array<double,3> sheetMomentum{{0, 0, 0}}; double sheetLowest = 1e9; std::vector<TransformBody> bodies; };

bool Measure(SimulationGroup& g, const Scenario& sc, std::int64_t i, Frame& f, std::string& error)
{
	std::shared_ptr<const Bytes> bytes;
	MeshFrame m;
	auto sheet = g.Snapshot("sheet");
	if (sheet->Read(i, "surface", Budget, bytes, error) != FrameStatus::Ready || !DecodeMesh(*bytes, Budget, sheet->Resolver(), m, error)) return false;
	const std::uint32_t n = sc.vertices;
	const double h = sc.sheetSize/(n - 1);
	f = Frame();
	for (std::uint32_t j = 0; j < n; ++j) for (std::uint32_t k = 0; k < n; ++k) {
		const std::size_t q = std::size_t(k + n*j);
		const double mass = 0.15*((k == 0 || k == n - 1) ? 0.5*h : h)*((j == 0 || j == n - 1) ? 0.5*h : h);
		for (int a = 0; a < 3; ++a) f.sheetMomentum[std::size_t(a)] += mass*F32(m.velocities[3*q + std::size_t(a)]);
		f.sheetLowest = std::min(f.sheetLowest, F32(m.positions[3*q + 1]));
	}
	auto body = g.Snapshot("body");
	TransformFrame t;
	if (body->Read(i, "bodies", Budget, bytes, error) != FrameStatus::Ready || !DecodeTransforms(*bytes, Budget, t, error)) return false;
	f.bodies = t.bodies;
	return true;
}

double MassOf(const Scenario& sc, const std::string& name) { for (const Body& b : sc.bodies) if (b.name == name) return b.mass; return 0; }

void ZeroGravity()
{
	std::printf("A: zero gravity, a free sheet: box -> sphere -> sheet\n");
	std::string error;
	Scenario sc;
	sc.gravity = false;
	sc.pins = false;
	sc.sheetSize = 0.6;
	sc.vertices = 13;
	sc.sheetY = 0.16;
	sc.rate = 60;
	sc.frames = 31;
	Body ball{"ball", "sphere", 0.05, 0.1, {{0, 0.05, 0}}, {{0, 0, 0}}, {}};
	ball.mesh = UVSphere(ball.at, ball.size);
	Body box{"box", "box", 0.08, 0.15, {{0.0, -0.2, 0}}, {{0, 1.2, 0}}, {}};
	box.mesh = Box(box.at, box.size);
	sc.bodies = {ball, box};
	SimulationGroup g;
	const double t0 = Seconds();
	if (!Build(g, sc, error) || !g.Start(error) || !g.Run(error)) { Check(false, "zero-g run", error); return; }
	const double P0 = 0.15*1.2;
	double worst = 0, ballMax = 0, sheetMax = 0, boxMin = 1e9;
	for (std::int64_t i = 0; i < std::int64_t(sc.frames); ++i) {
		Frame f;
		if (!Measure(g, sc, i, f, error)) { Check(false, "zero-g measure", error); return; }
		std::array<double,3> P = f.sheetMomentum;
		for (const TransformBody& b : f.bodies) {
			for (int a = 0; a < 3; ++a) P[std::size_t(a)] += MassOf(sc, b.name)*b.velocity[std::size_t(a)];
			if (b.name == "ball") ballMax = std::max(ballMax, b.velocity[1]);
			if (b.name == "box") boxMin = std::min(boxMin, b.velocity[1]);
		}
		sheetMax = std::max(sheetMax, f.sheetMomentum[1]);
		const double d = std::sqrt((P[0])*(P[0]) + (P[1] - P0)*(P[1] - P0) + P[2]*P[2]);
		worst = std::max(worst, d/P0);
	}
	std::printf("  total momentum drift up to %.2e of the box's (0.18 N s); the ball's largest upward speed %.3f m/s (the box's lowest %.3f m/s); "
		"the sheet's largest momentum %.4f N s; %.1f s\n", worst, ballMax, boxMin, sheetMax, Seconds() - t0);
	Check(worst < 1e-3, "the total linear momentum of sheet and bodies is conserved (1e-3)");
	Check(ballMax > 0.5 && boxMin < 1.0, "the box strikes the sphere (body-body contact): the sphere is thrown up, the box slowed");
	Check(sheetMax > 0.02, "the sphere is caught by the sheet: the sheet takes up its momentum");
}

void Trampoline()
{
	std::printf("B: a trampoline: a box dropped onto a sphere on a pinned sheet\n");
	std::string error;
	Scenario sc;
	sc.frames = 19;   // 0.6 s
	sc.vertices = 11;
	Body ball{"ball", "sphere", 0.08, 0.3, {{0, 0.1, 0}}, {{0, 0, 0}}, {}};
	ball.mesh = UVSphere(ball.at, ball.size);
	Body box{"box", "box", 0.1, 0.2, {{0.02, 0.26, 0.01}}, {{0, 0, 0}}, {}};
	box.mesh = Box(box.at, box.size);
	sc.bodies = {ball, box};
	SimulationGroup g;
	const double t0 = Seconds();
	if (!Build(g, sc, error) || !g.Start(error) || !g.Run(error)) { Check(false, "trampoline run", error); return; }
	double closest = 1e9, passed = -1e9;
	Frame last;
	for (std::int64_t i = 0; i < std::int64_t(sc.frames); ++i) {
		Frame f;
		if (!Measure(g, sc, i, f, error)) { Check(false, "trampoline measure", error); return; }
		const TransformBody* b = nullptr;
		const TransformBody* c = nullptr;
		for (const TransformBody& x : f.bodies) { if (x.name == "ball") b = &x; if (x.name == "box") c = &x; }
		if (!b || !c) { Check(false, "bodies in the frame"); return; }
		const double dx = c->position[0] - b->position[0], dy = c->position[1] - b->position[1], dz = c->position[2] - b->position[2];
		closest = std::min(closest, std::sqrt(dx*dx + dy*dy + dz*dz));
		// Neither body's centre goes below the sheet's lowest point (a body through the sheet would).
		passed = std::max(passed, std::max(f.sheetLowest - b->position[1], f.sheetLowest - c->position[1]));
		last = f;
	}
	std::printf("  closest centres %.4f m (touching: 0.08 + 0.05 = 0.13 m and more); the bodies' centres at least %.4f m above the sheet's "
		"lowest point; sheet lowest %.4f m at 0.6 s; %.1f s\n", closest, -passed, last.sheetLowest, Seconds() - t0);
	Check(closest > 0.1 && closest < 0.16, "the box lands on the sphere and does not pass through it (body-body contact)");
	Check(passed < 0, "neither body passes through the sheet");
	Check(last.sheetLowest < -0.02, "the sheet carries both bodies");
}

void RecordAndRefusals()
{
	std::printf("C: the record and refusals\n");
	std::string error;
	Scenario sc;
	Body ball{"ball", "sphere", 0.08, 0.3, {{0, 0.12, 0}}, {{0, 0, 0}}, {}};
	ball.mesh = UVSphere(ball.at, ball.size);
	sc.bodies = {ball};
	auto s = CreateSolver(RigidSolverId, error);
	SolverDescription with, without;
	Check(s && s->Configure(RigidParameters(sc, true), EmptySceneInputs(), with, error), "configure with a surface", error);
	Check(s && s->Configure(RigidParameters(sc, false), EmptySceneInputs(), without, error), "configure without", error);
	std::vector<double> v;
	std::vector<std::uint32_t> t;
	Check(RigidBodySurface(with.cache.physicalRecords, "ball", v, t, error) && t == ball.mesh.t && v.size() == ball.mesh.v.size(), "the record carries the given surface", error);
	double worst = 0;
	for (std::size_t k = 0; k + 2 < v.size(); k += 3) worst = std::max(worst, std::fabs(std::sqrt(v[k]*v[k] + v[k + 1]*v[k + 1] + v[k + 2]*v[k + 2]) - 0.08));
	Check(worst < 1e-12, "the surface is in the body frame (about the centre of mass)");
	Check(RigidBodySurface(without.cache.physicalRecords, "ball", v, t, error) && v.size() == 3*42, "without a surface the record keeps the icosphere");
	Bytes a, b;
	RISE::RISECBOR64::Encode(without.effectiveParameters, a, nullptr);
	RISE::RISECBOR64::Encode(with.effectiveParameters, b, nullptr);
	Check(a != b && without.version == "m6.2" && with.version == "m6.2", "the version is unchanged (m6.2); the surface is keyed when given");
	V::Members bad{{"bodies", V::ArrayValue({V::MapValue({{"name", V::String("m")}, {"shape", V::String("mesh")},
		{"vertices", Floats(ball.mesh.v)}, {"triangles", Counts(ball.mesh.t)}, {"surface_vertices", Floats(ball.mesh.v)},
		{"surface_triangles", Counts(ball.mesh.t)}})})}};
	std::string e;
	Check(!s->Configure(V::MapValue(bad), EmptySceneInputs(), with, e), "a mesh body with a coupling surface is refused");
}
}

int Run()
{
	std::string error;
	if (!RegisterBuiltinSolvers(error)) { std::cerr << "register: " << error << "\n"; return 1; }
	const double t0 = Seconds();
	ZeroGravity();
	Trampoline();
	RecordAndRefusals();
	std::printf("%s (%.1f s)\n", failures ? "FAILED" : "all passed", Seconds() - t0);
	return failures ? 1 : 0;
}

} // namespace Suite_ClothRigidPrimitiveTest

// ============================================================================
//  Sub-suite: ClothSolverTest (from ClothSolverTest.cpp)
// ============================================================================
namespace Suite_ClothSolverTest {
// cloth.shell on the solver contract (simulation M3a): description,
// capabilities, ports, computed evidence and labels; effective parameters a
// fixed point; frames (fixed topology, velocities, normals, pins, contact);
// stop/checkpoint/restore byte-identical in-process and through the worker;
// in-process and worker hosts publish identical frames; imposed macro steps on
// the output grid equal free stepping; a constant pressure through the
// surface_load port (field.v1 on the sheet's vertices) equals the same
// pressure as a parameter; mesh.v2 output with a static topology and
// material UVs; sticky stops; rollback equal to a re-run; pins and colliders
// driven by scene transforms; evidence conditions and scope.


namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
namespace fs = std::filesystem;
constexpr std::size_t budget = std::size_t(64) << 20;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}

double Seconds()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

V Map(V::Members m) { return V::MapValue(m); }
V Vec(double a, double b, double c) { return V::ArrayValue({V::Float(a), V::Float(b), V::Float(c)}); }

// A small hanging sheet: 9 x 9 vertices pinned at two corners, 10 frames at 30 Hz.
V::Members Small()
{
	return {{"vertices_u", V::Unsigned(9)}, {"vertices_v", V::Unsigned(9)}, {"size_u", V::Float(0.4)}, {"size_v", V::Float(0.4)},
		{"frames", V::Unsigned(10)}, {"substeps", V::Unsigned(4)},
		{"pins", V::ArrayValue({Map({{"select", V::String("u0v0")}}), Map({{"select", V::String("u1v0")}})})}};
}
V With(V::Members m, const std::string& key, const V& value)
{
	for (auto& p : m) if (p.first == key) { p.second = value; return V::MapValue(m); }
	m.emplace_back(key, value);
	return V::MapValue(m);
}
// m3a.11: the same sheet in m3a.10's still-air model (air_model normal), for checks of the predictive
// label's machinery (the default plate model is preview).
V::Members SmallNormal()
{
	V::Members m = Small();
	m.emplace_back("air_model", V::String("normal"));
	return m;
}

std::unique_ptr<ISimulationSolver> Make()
{
	std::string error;
	auto s = CreateSolver(ClothSolverId, error);
	Check(s != nullptr, "registry creates cloth.shell", error);
	return s;
}

std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const IReadOnlyCacheSnapshot& s)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> out;
	for (const auto& e : s.Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}

class CountingSink final : public IFrameSink {
public:
	std::vector<std::pair<std::int64_t,std::shared_ptr<const Bytes>>> frames;
	std::map<std::string,std::shared_ptr<const Bytes>> statics;
	bool Publish(std::int64_t index, const std::string&, double, std::shared_ptr<const Bytes> payload,
		const Bytes&, std::string&) override { frames.emplace_back(index, std::move(payload)); return true; }
	bool PublishStatic(const std::string&, std::shared_ptr<const Bytes> payload, std::string& digest, std::string&) override {
		digest = RISE::RISECBOR64::SHA256Hex(*payload);
		statics[digest] = std::move(payload);
		return true;
	}
	StaticPayloadResolver Resolver() const {
		return [this](const std::string& d, std::size_t, std::shared_ptr<const Bytes>& b, std::string& e) {
			const auto it = statics.find(d);
			if (it == statics.end()) { e = "unpublished static"; return false; }
			b = it->second;
			return true;
		};
	}
};

class StopAfter final : public IProgress {
public:
	explicit StopAfter(int n) : left_(n) {}
	bool Report(double, double, const std::string&) override { return left_-- > 0; }
private:
	int left_;
};

double F(std::uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }

// A cube of side 0.2 m under the small sheet's fall (x -0.4..-0.2, y 0.7..0.9,
// z 0.2..0.4) as a mesh collider, optionally rotating about its vertical axis.
V CubeCollider(bool rotating)
{
	V::Values vs, ts;
	for (int k = 0; k < 8; ++k) {
		vs.push_back(V::Float((k & 1) ? -0.2 : -0.4));
		vs.push_back(V::Float((k & 2) ? 0.9 : 0.7));
		vs.push_back(V::Float((k & 4) ? 0.4 : 0.2));
	}
	const unsigned faces[12][3] = {{0, 2, 1}, {1, 2, 3}, {4, 5, 6}, {5, 7, 6}, {0, 1, 4}, {1, 5, 4},
		{2, 6, 3}, {3, 6, 7}, {0, 4, 2}, {2, 4, 6}, {1, 3, 5}, {3, 7, 5}};
	for (const auto& f : faces) for (unsigned k : f) ts.push_back(V::Unsigned(k));
	V::Members m{{"type", V::String("mesh")}, {"vertices", V::ArrayValue(vs)}, {"triangles", V::ArrayValue(ts)}};
	if (rotating) m.emplace_back("motion", Map({{"type", V::String("rotate")}, {"center", Vec(-0.3, 0.8, 0.3)},
		{"axis", Vec(0, 1, 0)}, {"rate", V::Float(2.0)}}));
	return V::ArrayValue({V::MapValue(m)});
}

// Scene inputs offering one mesh.v1 frame named "cube".
class CubeInput final : public ISceneInputs {
public:
	bool Identity(const std::string& name, std::string& hash, std::string& error) const override {
		if (name != "cube") { error = "no such input"; return false; }
		hash = "cube-identity";
		return true;
	}
	bool Sample(const std::string& name, double, std::shared_ptr<const Bytes>& encoded, std::string& codec,
		std::string& error) const override {
		if (name != "cube") { error = "no such input"; return false; }
		MeshFrame m;
		for (int k = 0; k < 8; ++k) for (double c : {(k & 1) ? -0.2 : -0.4, (k & 2) ? 0.9 : 0.7, (k & 4) ? 0.4 : 0.2}) {
			const float f = static_cast<float>(c);
			std::uint32_t bits;
			std::memcpy(&bits, &f, 4);
			m.positions.push_back(bits);
		}
		m.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
		auto bytes = std::make_shared<Bytes>();
		if (!EncodeMesh(m, budget, *bytes, error)) return false;
		encoded = std::move(bytes);
		codec = "mesh.v1";
		return true;
	}
};

// A scene input whose cube grows by 10% per second about its centre: a deforming collider.
class GrowingCube final : public ISceneInputs {
public:
	bool Identity(const std::string& name, std::string& hash, std::string& error) const override {
		if (name != "cube") { error = "no such input"; return false; }
		hash = "growing-cube";
		return true;
	}
	bool Sample(const std::string& name, double t, std::shared_ptr<const Bytes>& encoded, std::string& codec,
		std::string& error) const override {
		if (name != "cube") { error = "no such input"; return false; }
		MeshFrame m;
		const double c[3] = {-0.3, 0.8, 0.3}, s = 1 + 0.1*t;
		for (int k = 0; k < 8; ++k) {
			const double p[3] = {(k & 1) ? -0.2 : -0.4, (k & 2) ? 0.9 : 0.7, (k & 4) ? 0.4 : 0.2};
			for (int d = 0; d < 3; ++d) {
				const float f = static_cast<float>(c[d] + s*(p[d] - c[d]));
				std::uint32_t bits;
				std::memcpy(&bits, &f, 4);
				m.positions.push_back(bits);
			}
		}
		m.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
		auto bytes = std::make_shared<Bytes>();
		if (!EncodeMesh(m, budget, *bytes, error)) return false;
		encoded = std::move(bytes);
		codec = "mesh.v1";
		return true;
	}
};

void Description()
{
	std::string error;
	NoSceneInputs inputs;
	SolverDescription d;
	auto solver = Make();
	{
		SolverDescription plate;
		Check(solver->Configure(Map(Small()), inputs, plate, error) && plate.evidence.fidelity == "preview" &&
			plate.capabilities.earnableFidelity == std::vector<std::string>{"preview"} &&
			plate.capabilities.fidelityLimit.find("plate air model") != std::string::npos,
			"m3a.11: the default (plate) air model is preview and says why", error);
	}
	const double t0 = Seconds();
	Check(solver->Configure(Map(SmallNormal()), inputs, d, error), "cloth configures", error);
	const double first = Seconds() - t0;
	Check(d.solverId == ClothSolverId && d.version == "m3a.13" && d.cache.outputs.size() == 1 &&
		d.cache.outputs[0].name == "surface" && d.cache.outputs[0].type == "mesh.v2" && d.cache.count == 10,
		"cloth describes one mesh.v2 output (version m3a.13)");
	const PortDeclaration* offer = nullptr; const PortDeclaration* accept = nullptr;
	for (const auto& p : d.ports) {
		if (p.name == "surface_state") offer = &p;
		if (p.name == "surface_load") accept = &p;
	}
	std::vector<std::uint32_t> indices;
	// M7e: surface_load gained a per-vertex force channel, and the cloth offers its
	// mechanics and stiffness and accepts a partner's steps (five ports); M7h: and its
	// corotational model's elements (six); m3a.11: and accepts the gas on surface_air (seven);
	// Phase 4: and accepts wet mass/momentum/enthalpy on surface_deposition (eight).
	Check(d.ports.size() == 8 && offer && accept && offer->offers && offer->output == "surface" &&
		offer->codec == "mesh.v2" && !accept->offers && accept->codec == "field.v1" && accept->units == "Pa" &&
		accept->channels.size() == 3 && accept->channels[0].name == "force" && accept->channels[0].units == "N" &&
		accept->channels[1].name == "pressure" && accept->channels[2].components == 3 &&
		accept->domain.size() == 64 && accept->output.empty(),
		"cloth offers surface_state and accepts a live-only field.v1 surface_load on its own vertices");
	const auto& c = d.capabilities;
	Check(c.deterministic && c.resumable && c.externalMacroStep && c.interactive && c.rollback && c.threadCountInvariant &&
		c.backends.size() == 1 && c.backends[0].name == "cpu" && c.backends[0].status == BackendStatus::Supported &&
		c.backends[0].available && c.modes == std::vector<std::string>{"bake", "interactive"} &&
		c.earnableFidelity == std::vector<std::string>{"preview", "predictive"} && c.fidelityLimit.empty(),
		"cloth capabilities");
	bool bakeCondition = false;
	for (const auto& k : d.evidence.conditions) bakeCondition = bakeCondition || (k.first == "mode" && k.second == std::vector<std::string>{"bake"});
	Check(bakeCondition && !d.evidence.scope.empty() && ValidEvidenceConditions(d.evidence.conditions),
		"cloth states the conditions and scope of its label");
	std::printf("evidence (bake, cotton, alternating, lines, bdf2), first Configure %.2f s:\n", first);
	bool all = !d.evidence.cases.empty();
	for (const auto& e : d.evidence.cases) {
		std::printf("  %-20s error %.3e tolerance %.2e %s\n", e.id.c_str(), e.error, e.tolerance, e.passed ? "pass" : "FAIL");
		all = all && e.passed && e.error <= e.tolerance && e.digest.size() == 64;
	}
	Check(all && d.evidence.fidelity == "predictive" && EffectiveFidelity(d.evidence) == "predictive",
		"bake mode earns predictive from computed evidence");
	// Effective parameters are a fixed point and reproduce the key; pace is not keyed.
	SolverDescription again, paced;
	auto other = Make();
	Check(PrepareCacheDescription(d, inputs, "", error) && other->Configure(d.effectiveParameters, inputs, again, error) &&
		PrepareCacheDescription(again, inputs, "", error) && again.cache.key == d.cache.key &&
		other->Configure(With(SmallNormal(), "pace_ms", V::Unsigned(2)), inputs, paced, error) &&
		PrepareCacheDescription(paced, inputs, "", error) && paced.cache.key == d.cache.key,
		"effective parameters are a fixed point; pace is not keyed", error);
	Bytes a, b;
	RISE::RISECBOR64::Encode(d.effectiveParameters, a, &error);
	RISE::RISECBOR64::Encode(again.effectiveParameters, b, &error);
	Check(a == b && again.evidence.cases.size() == d.evidence.cases.size(), "reconfigured description matches");
	// m3a.9: a cloth that says nothing about air is in still air (C_d 1.2, 1.225 kg/m^3) and earns
	// predictive with the drag cases; an explicit drag_coefficient 0 is a vacuum (no drag cases).
	// m3a.11: that is air_model normal (m3a.10's model): the default plate model is preview, its own label
	// and cases in ClothAirTest; the evidence machinery is checked here on the normal model.
	{
		const V* cd = d.effectiveParameters.Find("drag_coefficient");
		const V* rho = d.effectiveParameters.Find("air_density");
		std::size_t dragCases = 0;
		for (const auto& e : d.evidence.cases) if (e.id.rfind("drag-", 0) == 0) ++dragCases;
		bool dragCondition = false;
		for (const auto& k : d.evidence.conditions)
			dragCondition = dragCondition || (k.first == "drag" && k.second == std::vector<std::string>{"quadratic-normal-still-air"});
		Check(cd && cd->GetType() == V::Float64 && cd->GetFloat() == 1.2 && rho && rho->GetType() == V::Float64 &&
			rho->GetFloat() == 1.225 && dragCases == 2 && dragCondition, "the default is still air, covered by the drag cases");
		SolverDescription vacuum;
		Check(other->Configure(With(SmallNormal(), "drag_coefficient", V::Float(0)), inputs, vacuum, error) &&
			vacuum.evidence.fidelity == "predictive" && vacuum.evidence.cases.size() == d.evidence.cases.size() - 2 &&
			vacuum.effectiveParameters.Find("drag_coefficient")->GetFloat() == 0,
			"drag_coefficient 0 is a vacuum: predictive without the drag cases", error);
		PrepareCacheDescription(vacuum, inputs, "", error);
		Check(vacuum.cache.key != d.cache.key, "air enters the key");
	}
	Check(!other->Configure(With(SmallNormal(), "no_such_parameter", V::Unsigned(1)), inputs, again, error) &&
		error.find("unknown parameter") != std::string::npos, "unknown parameters refused", error);
	Check(!other->Configure(With(SmallNormal(), "material", V::String("unobtainium")), inputs, again, error), "unknown material refused");
	Check(!other->Configure(With(With(SmallNormal(), "mode", V::String("interactive")).GetMap(), "integrator", V::String("bdf2")),
		inputs, again, error), "interactive mode refuses a non-backward-Euler integrator");
	// Labels: interactive, penalty contact and the hinge bending model are preview;
	// bake-mode barrier contact earns predictive from its own evidence cases, with
	// self-collision from its self-collision cases too (m3a.4).
	SolverDescription interactive, contact, barrier, self, interactiveContact, hinges, midpoint;
	Check(other->Configure(With(SmallNormal(), "mode", V::String("interactive")), inputs, interactive, error) &&
		interactive.evidence.fidelity == "preview" && EffectiveFidelity(interactive.evidence) == "preview" &&
		interactive.capabilities.earnableFidelity == std::vector<std::string>{"preview"} &&
		!interactive.capabilities.fidelityLimit.empty(), "interactive mode is preview and says why", error);
	const V sphere = V::ArrayValue({Map({{"type", V::String("sphere")}, {"center", Vec(0, 0, 0)}, {"radius", V::Float(0.1)}})});
	Check(other->Configure(With(With(SmallNormal(), "colliders", sphere).GetMap(), "contact", V::String("penalty")), inputs, contact, error) &&
		EffectiveFidelity(contact.evidence) == "preview", "penalty contact is preview", error);
	const double tb = Seconds();
	Check(other->Configure(With(SmallNormal(), "colliders", sphere), inputs, barrier, error) && barrier.evidence.fidelity == "predictive" &&
		EffectiveFidelity(barrier.evidence) == "predictive" && barrier.evidence.cases.size() == d.evidence.cases.size() + 6,
		"bake-mode barrier contact earns predictive from its contact cases", error);
	std::printf("contact evidence (barrier defaults), first Configure %.2f s:\n", Seconds() - tb);
	for (const auto& e : barrier.evidence.cases)
		if (e.id.compare(0, 8, "contact-") == 0)
			std::printf("  %-22s error %.3e tolerance %.2e %s\n", e.id.c_str(), e.error, e.tolerance, e.passed ? "pass" : "FAIL");
	const double ts = Seconds();
	Check(other->Configure(With(With(SmallNormal(), "colliders", sphere).GetMap(), "self_collision", V::Bool(true)), inputs, self, error) &&
		self.evidence.fidelity == "predictive" && EffectiveFidelity(self.evidence) == "predictive" &&
		self.evidence.cases.size() == d.evidence.cases.size() + 10, "bake-mode self-collision earns predictive from its self-collision cases", error);
	std::printf("self-collision evidence (defaults), first Configure %.2f s:\n", Seconds() - ts);
	for (const auto& e : self.evidence.cases)
		if (e.id.compare(0, 5, "self-") == 0)
			std::printf("  %-22s error %.3e tolerance %.2e %s\n", e.id.c_str(), e.error, e.tolerance, e.passed ? "pass" : "FAIL");
	SolverDescription selfFriction;
	Check(other->Configure(With(With(With(SmallNormal(), "colliders", sphere).GetMap(), "self_collision", V::Bool(true)).GetMap(),
		"self_friction", V::Float(0)), inputs, selfFriction, error) && EffectiveFidelity(selfFriction.evidence) == "preview",
		"self-collision without friction between layers fails its stick case and is preview", error);
	Check(other->Configure(With(With(SmallNormal(), "colliders", sphere).GetMap(), "mode", V::String("interactive")), inputs,
		interactiveContact, error) && EffectiveFidelity(interactiveContact.evidence) == "preview", "interactive contact is preview", error);
	Check(!other->Configure(With(With(SmallNormal(), "colliders", sphere).GetMap(), "integrator", V::String("implicit_midpoint")), inputs,
		again, error), "barrier contact refuses implicit midpoint");
	Check(!other->Configure(With(With(SmallNormal(), "colliders", CubeCollider(false)).GetMap(), "contact", V::String("penalty")), inputs,
		again, error), "mesh colliders refuse penalty contact");
	// A mesh collider: effective parameters are a fixed point; a scene-input mesh enters by name and identity.
	SolverDescription mesh, meshAgain, scene;
	Check(other->Configure(With(SmallNormal(), "colliders", CubeCollider(true)), inputs, mesh, error) &&
		other->Configure(mesh.effectiveParameters, inputs, meshAgain, error), "mesh collider configures", error);
	Bytes ma, mb;
	RISE::RISECBOR64::Encode(mesh.effectiveParameters, ma, &error);
	RISE::RISECBOR64::Encode(meshAgain.effectiveParameters, mb, &error);
	Check(ma == mb && EffectiveFidelity(mesh.evidence) == "predictive", "mesh collider parameters are a fixed point and predictive");
	CubeInput cube;
	Check(other->Configure(With(SmallNormal(), "colliders", V::ArrayValue({Map({{"type", V::String("mesh")},
		{"scene_input", V::String("cube")}})})), cube, scene, error), "scene-input mesh collider configures", error);
	const V* list = scene.effectiveParameters.Find("colliders");
	Check(list && list->GetArray().size() == 1 && list->GetArray()[0].Find("identity") &&
		list->GetArray()[0].Find("identity")->GetText() == "cube-identity" && scene.inputs == std::vector<std::string>{"cube"},
		"the scene input's identity enters the parameters and the input is listed");
	Check(EffectiveFidelity(scene.evidence) == "predictive", "a static scene-input mesh collider is predictive");
	// A deforming collider is followed as its t = 0 geometry moved rigidly: an
	// approximation the description states, labelled preview.
	GrowingCube growing;
	SolverDescription grows;
	Check(other->Configure(With(SmallNormal(), "colliders", V::ArrayValue({Map({{"type", V::String("mesh")},
		{"scene_input", V::String("cube")}})})), growing, grows, error) && grows.evidence.fidelity == "preview" &&
		EffectiveFidelity(grows.evidence) == "preview", "a deforming scene-input collider is preview", error);
	bool stated = false;
	for (const auto& n : grows.notes) stated = stated || (n.find("deforms during the run") != std::string::npos &&
		n.find("t = 0 geometry moved rigidly") != std::string::npos);
	Check(stated, "the description states the deforming-collider approximation");
	Check(other->Configure(With(SmallNormal(), "bending_model", V::String("hinges")), inputs, hinges, error) &&
		hinges.evidence.fidelity == "predictive" && EffectiveFidelity(hinges.evidence) == "preview",
		"the hinge bending model fails its evidence and is preview", error);
	for (const auto& e : hinges.evidence.cases)
		if (!e.passed) std::printf("  hinges: %-20s error %.3e tolerance %.2e FAIL (as documented)\n", e.id.c_str(), e.error, e.tolerance);
	Check(other->Configure(With(SmallNormal(), "integrator", V::String("implicit_midpoint")), inputs, midpoint, error) &&
		EffectiveFidelity(midpoint.evidence) == "predictive", "implicit midpoint bake earns predictive", error);
	// Every built-in record earns its evidence.
	for (const char* name : {"denim-twill", "silk-lightweight", "polyester-knit"}) {
		SolverDescription m;
		Check(other->Configure(With(SmallNormal(), "material", V::String(name)), inputs, m, error) &&
			EffectiveFidelity(m.evidence) == "predictive", std::string("built-in material ") + name + " earns predictive", error);
	}
}

void Frames()
{
	std::string error;
	NoSceneInputs inputs;
	auto solver = Make();
	SolverDescription d;
	CountingSink sink;
	AdvanceResult r;
	// m3a.11: in m3a.10's air (air_model normal): the plate model's added mass slows the fall, and the sheet
	// does not reach the sphere within these 10 frames (the contact check needs it to touch).
	Check(solver->Configure(With(SmallNormal(), "colliders", V::ArrayValue({Map({{"type", V::String("sphere")},
		{"center", Vec(-0.3, 0.75, 0.3)}, {"radius", V::Float(0.1)}})})), inputs, d, error) && solver->Start(error),
		"sheet over a sphere starts", error);
	while (!solver->Position().finished && solver->Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error)) {}
	Check(error.empty() && sink.frames.size() == 10, "publishes one frame per output index", error);
	std::string digest;
	bool fixed = true, moving = false, pinned = true, clear = true;
	double nearest = 1e9;
	MeshFrame first;
	for (std::size_t k = 0; k < sink.frames.size(); ++k) {
		MeshFrame m;
		MeshTopology t;
		if (!DecodeMesh(*sink.frames[k].second, budget, sink.Resolver(), m, error) ||
			!PeekMeshTopology(*sink.frames[k].second, t, error)) { fixed = false; break; }
		if (k == 0) { digest = t.digest; first = m; }
		fixed = fixed && t.digest == digest && t.vertices == 81 && t.triangles == 128 && m.velocities.size() == 243 && m.normals.size() == 243;
		for (std::size_t q = 0; q < m.velocities.size(); ++q) moving = moving || F(m.velocities[q]) != 0;
		for (std::uint32_t corner : {0u, 8u}) for (int c = 0; c < 3; ++c)
			pinned = pinned && m.positions[3*corner + c] == first.positions[3*corner + c];
		for (std::size_t q = 0; q < 81; ++q) {
			const double dx = F(m.positions[3*q]) + 0.3, dy = F(m.positions[3*q+1]) - 0.75, dz = F(m.positions[3*q+2]) - 0.3;
			const double d = std::sqrt(dx*dx + dy*dy + dz*dz);
			nearest = std::min(nearest, d);
			clear = clear && d > 0.1 + 0.002; // barrier: outside the 2 mm offset
		}
	}
	Check(fixed && moving && sink.statics.size() == 1, "fixed-topology stream with velocities and normals over one static topology");
	Check(first.uvSets.size() == 1 && first.uvSets[0].name == "material" && first.uvSets[0].units == "m" &&
		F(first.uvSets[0].values[0]) == 0 && F(first.uvSets[0].values[1]) == 0 &&
		std::fabs(F(first.uvSets[0].values[2*80]) - 0.4) < 1e-7 && std::fabs(F(first.uvSets[0].values[2*80 + 1]) - 0.4) < 1e-7,
		"the material coordinates are published as the UV set `material` in metres");
	Check(pinned, "pinned corners stay put");
	Check(clear && nearest < 0.1 + 0.002 + 0.001, "barrier contact keeps the sheet outside the sphere's offset (and touches it)",
		std::to_string(nearest));
	// Prescribed motion: a translating pin moves at its velocity.
	SolverDescription dm;
	CountingSink moved;
	auto mover = Make();
	V::Members p = Small();
	p.erase(std::remove_if(p.begin(), p.end(), [](const auto& m){ return m.first == "pins"; }), p.end());
	p.emplace_back("pins", V::ArrayValue({Map({{"select", V::String("v0")}, {"motion", Map({{"type", V::String("translate")},
		{"velocity", Vec(0.3, 0, 0)}})}})}));
	Check(mover->Configure(V::MapValue(p), inputs, dm, error) && mover->Start(error), "moving pins start", error);
	while (!mover->Position().finished && mover->Advance(AdvanceRequest{}, moved, nullptr, nullptr, r, error)) {}
	MeshFrame m0, m9;
	Check(DecodeMesh(*moved.frames.front().second, budget, moved.Resolver(), m0, error) &&
		DecodeMesh(*moved.frames.back().second, budget, moved.Resolver(), m9, error), "decode moving frames", error);
	const double shift = F(m9.positions[0]) - F(m0.positions[0]);
	Check(std::fabs(shift - 0.3*9/30.0) < 1e-6 && std::fabs(F(m9.velocities[0]) - 0.3) < 1e-6, "translating pins follow their motion",
		std::to_string(shift));
}

// Stop inside a segment, checkpoint, restore in a new instance, continue: byte-identical.
void StopRestore(const V& params, const std::string& what)
{
	std::string error;
	NoSceneInputs inputs;
	auto whole = Make(), first = Make(), second = Make();
	SolverDescription d0, d1, d2;
	CountingSink all, head, tail;
	AdvanceResult r;
	Check(whole->Configure(params, inputs, d0, error) && whole->Start(error), "reference run", error);
	while (!whole->Position().finished && whole->Advance(AdvanceRequest{}, all, nullptr, nullptr, r, error)) {}
	Check(first->Configure(params, inputs, d1, error) && first->Start(error) &&
		first->Advance(AdvanceRequest{}, head, nullptr, nullptr, r, error) &&
		first->Advance(AdvanceRequest{}, head, nullptr, nullptr, r, error), "two outputs", error);
	StopAfter stopper(3);
	Check(first->Advance(AdvanceRequest{}, head, nullptr, &stopper, r, error) && r.status == AdvanceResult::Status::Stopped &&
		head.frames.size() == 2, "stops mid-segment via progress");
	Bytes state;
	Check(first->Checkpoint(state, error) && second->Configure(params, inputs, d2, error) && second->Restore(state, error) &&
		second->Position().time == first->Position().time && second->Position().nextIndex == 2, "restores mid-segment", error);
	while (!second->Position().finished && second->Advance(AdvanceRequest{}, tail, nullptr, nullptr, r, error)) {}
	bool same = head.frames.size() + tail.frames.size() == all.frames.size();
	for (std::size_t i = 0; same && i < head.frames.size(); ++i) same = *head.frames[i].second == *all.frames[i].second;
	for (std::size_t i = 0; same && i < tail.frames.size(); ++i) same = *tail.frames[i].second == *all.frames[head.frames.size()+i].second;
	Check(same, what + ": stop and restore reproduces the uninterrupted frames byte for byte");
	Check(!second->Restore(Bytes{1, 2, 3}, error), "malformed checkpoint refused");
}

// The same frames, byte for byte, for any thread count (barrier contact with
// friction against a sphere and a rotating mesh).
void Threads()
{
	std::string error;
	NoSceneInputs inputs;
	V::Members base = Small();
	base.emplace_back("colliders", V::ArrayValue({Map({{"type", V::String("sphere")}, {"center", Vec(-0.1, 0.85, 0.25)},
		{"radius", V::Float(0.04)}}), CubeCollider(true).GetArray()[0]}));
	base.emplace_back("self_collision", V::Bool(true)); // cloth-cloth couplings in the matrix extension
	std::vector<std::vector<Bytes>> runs;
	for (unsigned threads : {1u, 3u, 4u}) {
		auto solver = Make();
		SolverDescription d;
		CountingSink sink;
		AdvanceResult r;
		Check(solver->Configure(With(base, "threads", V::Unsigned(threads)), inputs, d, error) && solver->Start(error),
			"threaded run " + std::to_string(threads), error);
		while (!solver->Position().finished && solver->Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error)) {}
		Check(error.empty() && sink.frames.size() == 10, "threaded run finishes", error);
		std::vector<Bytes> frames;
		for (const auto& f : sink.frames) frames.push_back(*f.second);
		runs.push_back(frames);
		if (threads == 1) {
			Bytes a, b;
			SolverDescription d4;
			Check(solver->Configure(With(base, "threads", V::Unsigned(4)), inputs, d4, error), "reconfigure with threads", error);
			RISE::RISECBOR64::Encode(d.effectiveParameters, a, &error);
			RISE::RISECBOR64::Encode(d4.effectiveParameters, b, &error);
			Check(a == b, "the thread count does not enter the effective parameters");
		}
	}
	Check(runs[0] == runs[1] && runs[0] == runs[2], "1, 3 and 4 threads publish identical frames");
}

// A mesh ball (24 x 24 UV sphere, as sphere_geometry tessellates it) moving
// laterally under a pinned 25 x 25 sheet at the default 8 substeps: m3a.3
// failed Newton here at t = 0.33 s.  And a ball rising into a pinned edge: the
// run fails with the specific diagnostic.
V UVBall(double r, double cx, double cy, double cz, double vx, double vy)
{
	const double pi = 3.14159265358979323846;
	const int n = 24;
	V::Values vs, ts;
	std::vector<std::vector<unsigned>> rows(n + 1);
	unsigned north = 0, south = 0, count = 0;
	auto add = [&](double x, double y, double z) {
		vs.push_back(V::Float(cx + r*x)); vs.push_back(V::Float(cy + r*y)); vs.push_back(V::Float(cz + r*z));
		return count++;
	};
	for (int j = 0; j <= n; ++j) {
		const double phi = pi*j/n;
		if (j == 0 || j == n) { (j == 0 ? north : south) = add(-std::sin(phi), std::cos(phi), 0); continue; }
		for (int i = 0; i <= n; ++i) {
			const double th = 2*pi*i/n;
			rows[j].push_back(add(-std::sin(phi)*std::cos(th), std::cos(phi), std::sin(phi)*std::sin(th)));
		}
	}
	auto I = [&](int j, int i) { return j == 0 ? north : j == n ? south : rows[j][i]; };
	for (int j = 0; j < n; ++j) for (int i = 0; i < n; ++i) {
		const unsigned a = I(j, i), b = I(j, i + 1), c = I(j + 1, i), d = I(j + 1, i + 1);
		if (j != 0) for (unsigned k : {a, c, b}) ts.push_back(V::Unsigned(k));
		if (j + 1 != n) for (unsigned k : {b, c, d}) ts.push_back(V::Unsigned(k));
	}
	return Map({{"type", V::String("mesh")}, {"vertices", V::ArrayValue(vs)}, {"triangles", V::ArrayValue(ts)},
		{"motion", Map({{"type", V::String("translate")}, {"velocity", Vec(vx, vy, 0)}})}});
}

void MovingColliders()
{
	std::string error;
	NoSceneInputs inputs;
	const double t0 = Seconds();
	{
		auto solver = Make();
		SolverDescription d;
		CountingSink sink;
		AdvanceResult r;
		const V params = Map({{"vertices_u", V::Unsigned(25)}, {"vertices_v", V::Unsigned(25)}, {"frames", V::Unsigned(16)},
			{"origin", Vec(-0.5, 0.6, 0.5)}, {"pins", V::ArrayValue({Map({{"select", V::String("u0v0")}}), Map({{"select", V::String("u1v0")}})})},
			{"colliders", V::ArrayValue({UVBall(0.25, 0, 0.25, 0, 0.15, 0)})}});
		Check(solver->Configure(params, inputs, d, error) && solver->Start(error), "lateral ball configures", error);
		while (!solver->Position().finished && solver->Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error)) {}
		Check(error.empty() && sink.frames.size() == 16 && EffectiveFidelity(d.evidence) == "preview",
			"a mesh ball moving laterally under a pinned 25 x 25 sheet bakes at 8 substeps (m3a.11: in the default plate air, preview)", error);
		std::printf("lateral UV ball, 25 x 25, 16 frames at 8 substeps: %zu frames, %.2f s\n", sink.frames.size(), Seconds() - t0);
	}
	{
		auto solver = Make();
		SolverDescription d;
		CountingSink sink;
		AdvanceResult r;
		const V params = Map({{"vertices_u", V::Unsigned(15)}, {"vertices_v", V::Unsigned(15)}, {"frames", V::Unsigned(10)},
			{"origin", Vec(-0.5, 0.6, 0.5)}, {"pins", V::ArrayValue({Map({{"select", V::String("v0")}})})},
			{"colliders", V::ArrayValue({UVBall(0.1, 0, 0.45, 0.5, 0, 0.3)})}});
		Check(solver->Configure(params, inputs, d, error) && solver->Start(error), "pinch configures", error);
		error.clear();
		bool failed = false;
		while (!solver->Position().finished) if (!solver->Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error)) { failed = true; break; }
		Check(failed && error.find("infeasible at t = ") != std::string::npos &&
			error.find("pinched between mesh collider 0 and pin group 0") != std::string::npos,
			"a ball pressing into a pinned edge fails with the pinch diagnostic", error);
		std::printf("pinch through the contract: %s\n", error.c_str());
	}
}

// m3a.10 regression: the unveiling drape at 21 x 21.  A gathered silk-charmeuse sheet (1.11 m on
// 0.89 m, stretch_u 0.8) pinned along v0 falls onto a sphere on a box with self-collision; it
// buckles at once and crumples onto the orb.  The crumpled self-contact puts cloth-cloth pairs
// partly inside the element pattern, whose projected Hessian's pattern part then admits no
// multigrid; m3a.9 gave Newton no direction there, fell back to scaled gradient steps and failed
// at t = 0.34 s after four halvings ("cloth Newton did not reach its tolerance (residual 5.98
// m/s^2)"); m3a.10 solves the projected system by block-Jacobi CG and bakes every frame without
// a halving.  (The 61 x 61 final of scenes/Showcase/Simulation/unveiling.RISEscene failed the same
// way at t = 0.085 s.)  In m3a.10's air (air_model normal), the conditions it was found in: the default
// plate air (m3a.12) takes a path through this drape that needs no fallback; it must bake it too.
class LastDetail final : public IProgress {
public:
	std::string detail;
	bool Report(double, double, const std::string& d) override { detail = d; return true; }
};

void CrumpledSelfContact(bool plateAir)
{
	std::string error;
	NoSceneInputs inputs;
	const double t0 = Seconds();
	auto solver = Make();
	SolverDescription d;
	CountingSink sink;
	AdvanceResult r;
	LastDetail progress;
	const V params = Map({{"vertices_u", V::Unsigned(21)}, {"vertices_v", V::Unsigned(21)}, {"frames", V::Unsigned(12)},
		{"size_u", V::Float(1.111)}, {"size_v", V::Float(0.9)}, {"stretch_u", V::Float(0.8)},
		{"origin", Vec(-0.5, 0.7, -0.25)}, {"axis_u", Vec(1, 0, 0)}, {"axis_v", Vec(0, 0, 1)},
		{"material", V::String("silk-charmeuse")}, {"substeps", V::Unsigned(16)}, {"newton_iterations", V::Unsigned(100)},
		{"pins", V::ArrayValue({Map({{"select", V::String("v0")}})})}, {"self_collision", V::Bool(true)},
		{"friction", V::Float(0.25)}, {"air_model", V::String(plateAir ? "plate" : "normal")},
		{"colliders", V::ArrayValue({Map({{"type", V::String("plane")}, {"point", Vec(0, 0, 0)}, {"normal", Vec(0, 1, 0)}}),
			Map({{"type", V::String("box")}, {"min", Vec(-0.18, 0, -0.18)}, {"max", Vec(0.18, 0.4, 0.18)}}),
			Map({{"type", V::String("sphere")}, {"center", Vec(0, 0.528, 0)}, {"radius", V::Float(0.128)}})})}});
	Check(solver->Configure(params, inputs, d, error) && solver->Start(error), "crumpled self-contact configures", error);
	while (!solver->Position().finished && solver->Advance(AdvanceRequest{}, sink, nullptr, &progress, r, error)) {}
	Check(error.empty() && sink.frames.size() == 12, "a gathered sheet crumpling onto a sphere with self-collision bakes", error);
	Check(progress.detail.find("halvings 0, unconverged 0") != std::string::npos &&
		(plateAir || progress.detail.find("block-Jacobi fallbacks") != std::string::npos),
		plateAir ? "in the plate air, without a halving" : "through the block-Jacobi fallback, without a halving", progress.detail);
	bool clear = true;
	for (const auto& f : sink.frames) {
		MeshFrame m;
		if (!DecodeMesh(*f.second, budget, sink.Resolver(), m, error)) { clear = false; break; }
		for (std::size_t q = 0; 3*q < m.positions.size(); ++q) {
			const double x = F(m.positions[3*q]), y = F(m.positions[3*q+1]) - 0.528, z = F(m.positions[3*q+2]);
			clear = clear && std::isfinite(x + y + z) && std::sqrt(x*x + y*y + z*z) > 0.128;
		}
	}
	Check(clear, "the crumpled sheet stays outside the sphere");
	std::printf("crumpled self-contact, 21 x 21, 12 frames at 16 substeps, %s air: %.2f s (%s)\n", plateAir ? "plate" : "normal",
		Seconds() - t0, progress.detail.c_str());
}

// Macro steps on the output grid equal free stepping exactly; half-interval
// macro steps keep the substep length and agree to round-off.
void MacroSteps()
{
	std::string error;
	NoSceneInputs inputs;
	InProcessHost freeRun(Make()), aligned(Make()), half(Make());
	const V params = Map(Small());
	Check(freeRun.Configure(params, inputs, error) && freeRun.Start(error) && freeRun.StepToIndex(1000, error), "free run", error);
	Check(aligned.Configure(params, inputs, error) && aligned.Start(error) && half.Configure(params, inputs, error) && half.Start(error),
		"macro hosts", error);
	const auto& c = aligned.Description().cache;
	AdvanceResult r;
	for (std::uint64_t k = 0; k < c.count; ++k)
		if (!aligned.Step({AdvanceRequest::Mode::MacroStep, c.startTime + static_cast<double>(k)*c.interval}, r, error)) { Check(false, "aligned macro step", error); break; }
	Check(aligned.Position().finished && Digests(*aligned.Snapshot()) == Digests(*freeRun.Snapshot()),
		"macro steps on the output grid equal free stepping byte for byte");
	for (std::uint64_t j = 0; j <= 2*(c.count - 1); ++j)
		if (!half.Step({AdvanceRequest::Mode::MacroStep, c.startTime + static_cast<double>(j)*(c.interval/2)}, r, error)) { Check(false, "half macro step", error); break; }
	const auto a = half.Snapshot(), b = freeRun.Snapshot();
	double worst = 0;
	for (std::size_t i = 0; i < a->Entries().size() && i < b->Entries().size(); ++i) {
		std::shared_ptr<const Bytes> x, y;
		MeshFrame mx, my;
		if (a->Read(a->Entries()[i].index, "surface", budget, x, error) != FrameStatus::Ready ||
			b->Read(b->Entries()[i].index, "surface", budget, y, error) != FrameStatus::Ready ||
			!DecodeMesh(*x, budget, a->Resolver(), mx, error) || !DecodeMesh(*y, budget, b->Resolver(), my, error)) { worst = 1; break; }
		for (std::size_t q = 0; q < mx.positions.size(); ++q) worst = std::max(worst, std::fabs(F(mx.positions[q]) - F(my.positions[q])));
	}
	std::printf("half-interval macro steps vs free stepping: max position difference %.3e m\n", worst);
	Check(half.Position().finished && worst < 1e-6, "half-interval macro steps agree with free stepping", std::to_string(worst));
}

// One payload for every Accept: a constant pressure on the sheet's vertices
// (field.v1 over the topology digest of a nu x nv sheet).
class ConstantLoad final : public IPortExchange {
public:
	ConstantLoad(const std::string& domain, std::uint32_t count, float pressure) { Set(domain, count, pressure); }
	void Set(const std::string& domain, std::uint32_t count, float pressure) {
		FieldFrame f;
		f.domain = domain;
		f.count = count;
		std::uint32_t bits;
		std::memcpy(&bits, &pressure, 4);
		f.channels.push_back({"pressure", "Pa", 1, std::vector<std::uint32_t>(count, bits)});
		auto bytes = std::make_shared<Bytes>();
		std::string error;
		ok = EncodeField(f, budget, *bytes, error);
		payload = std::move(bytes);
	}
	bool Offer(const std::string& port, double, std::shared_ptr<const Bytes> encoded, std::string&) override {
		if (port == "surface_state") offers.push_back(std::move(encoded));
		return true;
	}
	PortStatus Accept(const std::string& port, double, std::shared_ptr<const Bytes>& encoded, std::string&) override {
		if (port != "surface_load") return PortStatus::Unbound;
		++accepts;
		encoded = payload;
		return PortStatus::Ready;
	}
	bool OfferStatic(const std::string&, std::shared_ptr<const Bytes> bytes, std::string&) override {
		statics[RISE::RISECBOR64::SHA256Hex(*bytes)] = std::move(bytes);
		return true;
	}
	bool ok = false;
	int accepts = 0;
	std::shared_ptr<const Bytes> payload;
	std::vector<std::shared_ptr<const Bytes>> offers;
	std::map<std::string,std::shared_ptr<const Bytes>> statics;
};

std::string LoadDomain(const V& params)
{
	auto solver = Make();
	SolverDescription d;
	std::string error;
	solver->Configure(params, EmptySceneInputs(), d, error);
	for (const auto& p : d.ports) if (!p.offers) return p.domain;
	return {};
}

void PortFeed()
{
	std::string error;
	NoSceneInputs inputs;
	InProcessHost viaPort(Make()), viaParameter(Make()), none(Make());
	const std::string domain = LoadDomain(Map(Small()));
	ConstantLoad load(domain, 81, 2.5f);
	Check(load.ok && domain.size() == 64, "encode the load field");
	viaPort.SetPorts(&load);
	Check(viaPort.Configure(Map(Small()), inputs, error) && viaPort.Start(error) && viaPort.StepToIndex(100, error),
		"pressure through the port", error);
	Check(viaParameter.Configure(With(Small(), "pressure", V::Float(2.5)), inputs, error) && viaParameter.Start(error) &&
		viaParameter.StepToIndex(100, error), "pressure as a parameter", error);
	Check(none.Configure(Map(Small()), inputs, error) && none.Start(error) && none.StepToIndex(100, error), "no pressure", error);
	Check(load.accepts > 0 && Digests(*viaPort.Snapshot()) == Digests(*viaParameter.Snapshot()),
		"a constant pressure via surface_load equals the same pressure as a parameter, byte for byte");
	Check(Digests(*viaPort.Snapshot()) != Digests(*none.Snapshot()), "the pressure changes the motion");
	bool offered = load.offers.size() == 10;
	const auto snapshot = viaPort.Snapshot();
	for (std::size_t i = 0; offered && i < load.offers.size(); ++i) {
		std::shared_ptr<const Bytes> b;
		offered = snapshot->Read(static_cast<std::int64_t>(i), "surface", budget, b, error) == FrameStatus::Ready && *b == *load.offers[i];
	}
	Check(offered && load.statics.size() == 1 && snapshot->Statics().size() == 1 &&
		load.statics.begin()->first == snapshot->Statics()[0].digest,
		"surface_state offers the published surface payloads and their static topology");
	// A load over another index space is refused.
	InProcessHost wrong(Make()), shorter(Make());
	ConstantLoad bad(std::string(64, 'a'), 81, 1.0f), few(domain, 25, 1.0f);
	wrong.SetPorts(&bad);
	shorter.SetPorts(&few);
	Check(wrong.Configure(Map(Small()), inputs, error) && wrong.Start(error) && !wrong.StepToIndex(100, error) &&
		error.find("domain") != std::string::npos, "a load on another domain is refused", error);
	Check(shorter.Configure(Map(Small()), inputs, error) && shorter.Start(error) && !shorter.StepToIndex(100, error),
		"a load with the wrong element count is refused");
}


// A stop requested between Advance calls stops the next one, then clears.
void StickyStop()
{
	std::string error;
	auto solver = Make();
	SolverDescription d;
	CountingSink sink;
	AdvanceResult r;
	Check(solver->Configure(Map(Small()), EmptySceneInputs(), d, error) && solver->Start(error) &&
		solver->Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error), "sticky-stop sheet", error);
	solver->RequestStop();
	Check(solver->Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error) && r.status == AdvanceResult::Status::Stopped &&
		sink.frames.size() == 1, "a stop requested between calls stops the next Advance");
	Check(solver->Advance(AdvanceRequest{}, sink, nullptr, nullptr, r, error) && r.status == AdvanceResult::Status::Advanced &&
		sink.frames.size() == 2, "the consumed request is cleared");
}

// Rollback: a repeated macro step equals the first; with a new load it equals
// a re-run of the step from a checkpoint with that load.
void Rollback()
{
	std::string error;
	const V params = Map(Small());
	const std::string domain = LoadDomain(params);
	auto solver = Make(), rerun = Make();
	SolverDescription d, d2;
	ConstantLoad load(domain, 81, 1.0f), other(domain, 81, 6.0f);
	CountingSink sink, first, second, third, reference;
	AdvanceResult r;
	Check(solver->Configure(params, EmptySceneInputs(), d, error) && solver->Start(error), "rollback sheet", error);
	const double dt = d.cache.interval;
	std::shared_ptr<const SolverStateToken> token;
	Bytes checkpoint;
	bool ok = solver->Advance({AdvanceRequest::Mode::MacroStep, 1.5*dt}, sink, &load, nullptr, r, error) &&
		solver->SaveState(token, error) && solver->Checkpoint(checkpoint, error) &&
		solver->Advance({AdvanceRequest::Mode::MacroStep, 3.5*dt}, first, &load, nullptr, r, error) &&
		solver->RestoreState(*token, error) &&
		solver->Advance({AdvanceRequest::Mode::MacroStep, 3.5*dt}, second, &load, nullptr, r, error);
	bool same = ok && first.frames.size() == 2 && second.frames.size() == 2;
	for (std::size_t i = 0; same && i < 2; ++i) same = *first.frames[i].second == *second.frames[i].second;
	Check(same, "a rolled-back cloth macro step repeats byte for byte", error);
	ok = solver->RestoreState(*token, error) &&
		solver->Advance({AdvanceRequest::Mode::MacroStep, 3.5*dt}, third, &other, nullptr, r, error) &&
		rerun->Configure(params, EmptySceneInputs(), d2, error) && rerun->Restore(checkpoint, error) &&
		rerun->Advance({AdvanceRequest::Mode::MacroStep, 3.5*dt}, reference, &other, nullptr, r, error);
	same = ok && third.frames.size() == 2 && reference.frames.size() == 2;
	for (std::size_t i = 0; same && i < 2; ++i) same = *third.frames[i].second == *reference.frames[i].second;
	Check(same && *third.frames[1].second != *first.frames[1].second,
		"a repeated step with a new load equals a re-run from the checkpoint with that load", error);
}

// Scene inputs with one rigid motion "rig": a translation at `velocity`,
// optionally failing after `failAfter` seconds.
class RigInput final : public ISceneInputs {
public:
	explicit RigInput(double velocity, const std::string& identity = "rig-identity", double failAfter = 1e9)
		: velocity_(velocity), identity_(identity), failAfter_(failAfter) {}
	bool Identity(const std::string& name, std::string& hash, std::string& error) const override {
		if (name != "rig") { error = "no such input"; return false; }
		hash = RISE::RISECBOR64::SHA256Hex(reinterpret_cast<const unsigned char*>(identity_.data()), identity_.size());
		return true;
	}
	bool Sample(const std::string&, double, std::shared_ptr<const Bytes>&, std::string&, std::string& error) const override {
		error = "no payload inputs";
		return false;
	}
	bool SampleTransform(const std::string& name, double time, RigidTransform& m, std::string& error) const override {
		if (name != "rig") { error = "no such transform"; return false; }
		if (time > failAfter_) { error = "rig track ends"; return false; }
		m = RigidTransform{};
		m.translation = {{velocity_*time, 0, 0}};
		return true;
	}
private:
	double velocity_;
	std::string identity_;
	double failAfter_;
};

// Pins driven by a scene transform follow it like the same parametric motion.
void SceneTransforms()
{
	std::string error;
	V::Members base = Small();
	base.erase(std::remove_if(base.begin(), base.end(), [](const auto& m){ return m.first == "pins"; }), base.end());
	V::Members tracked = base, parametric = base;
	tracked.emplace_back("pins", V::ArrayValue({Map({{"select", V::String("v0")}, {"motion", Map({{"type", V::String("scene_transform")},
		{"input", V::String("rig")}})}})}));
	parametric.emplace_back("pins", V::ArrayValue({Map({{"select", V::String("v0")}, {"motion", Map({{"type", V::String("translate")},
		{"velocity", Vec(0.3, 0, 0)}})}})}));
	RigInput rig(0.3);
	auto a = Make(), b = Make();
	SolverDescription da, db;
	CountingSink sa, sb;
	AdvanceResult r;
	Check(a->Configure(V::MapValue(tracked), rig, da, error) && a->Start(error), "scene-transform pins configure", error);
	Check(b->Configure(V::MapValue(parametric), EmptySceneInputs(), db, error) && b->Start(error), "parametric pins", error);
	while (!a->Position().finished && a->Advance(AdvanceRequest{}, sa, nullptr, nullptr, r, error)) {}
	while (!b->Position().finished && b->Advance(AdvanceRequest{}, sb, nullptr, nullptr, r, error)) {}
	double worst = 0;
	for (std::size_t k = 0; k < sa.frames.size() && k < sb.frames.size(); ++k) {
		MeshFrame x, y;
		if (!DecodeMesh(*sa.frames[k].second, budget, sa.Resolver(), x, error) ||
			!DecodeMesh(*sb.frames[k].second, budget, sb.Resolver(), y, error)) { worst = 1; break; }
		for (std::size_t q = 0; q < x.positions.size(); ++q) worst = std::max(worst, std::fabs(F(x.positions[q]) - F(y.positions[q])));
	}
	std::printf("scene-transform pins vs the same parametric motion: max position difference %.3e m\n", worst);
	Check(sa.frames.size() == 10 && worst < 1e-5, "pins follow a scene transform like the same parametric motion");
	Check(da.inputs == std::vector<std::string>{"rig"} && EffectiveFidelity(da.evidence) == "preview" &&
		!da.capabilities.fidelityLimit.empty(), "a scene-transform input is listed, keyed and preview");
	SolverDescription other;
	auto c = Make();
	RigInput moved(0.3, "another-identity");
	Check(PrepareCacheDescription(da, rig, "", error) && c->Configure(V::MapValue(tracked), moved, other, error) &&
		PrepareCacheDescription(other, moved, "", error) && other.cache.key != da.cache.key,
		"the transform input's identity enters the cache key", error);
	auto failing = Make();
	RigInput broken(0.3, "rig-identity", 0.1);
	SolverDescription df;
	CountingSink sf;
	bool failed = false;
	Check(failing->Configure(V::MapValue(tracked), broken, df, error) && failing->Start(error), "failing track configures", error);
	while (!failing->Position().finished) {
		if (!failing->Advance(AdvanceRequest{}, sf, nullptr, nullptr, r, error)) { failed = true; break; }
	}
	Check(failed && error.find("rig track ends") != std::string::npos, "a transform sampling failure fails the step", error);
	// A mesh collider moved by a scene transform configures (rigid motion).
	V::Members collider = Small();
	V cube = CubeCollider(false);
	V::Members m = cube.GetArray()[0].GetMap();
	m.emplace_back("motion", Map({{"type", V::String("scene_transform")}, {"input", V::String("rig")}}));
	collider.emplace_back("colliders", V::ArrayValue({V::MapValue(m)}));
	SolverDescription dc;
	auto e = Make();
	Check(e->Configure(V::MapValue(collider), rig, dc, error) && dc.inputs == std::vector<std::string>{"rig"},
		"a mesh collider follows a scene transform", error);
	Check(!e->Configure(V::MapValue(collider), EmptySceneInputs(), dc, error), "a missing transform input is refused");
}

void InteractiveMode()
{
	std::string error;
	NoSceneInputs inputs;
	InProcessHost host(Make());
	const double t0 = Seconds();
	Check(host.Configure(With(Small(), "mode", V::String("interactive")), inputs, error) && host.Start(error) &&
		host.Play(error) && host.WaitIdle(error) && host.Position().finished && host.Snapshot()->Complete(),
		"interactive mode plays on the host's thread", error);
	std::printf("interactive 9 x 9 sheet, 10 frames: %.3f s including Configure\n", Seconds() - t0);
}

// ---------------------------------------------------------------- worker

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
		if (name == "manifest.cbor" || (name.size() > 6 && name.compare(name.size()-6, 6, ".frame") == 0) ||
			(name.size() > 7 && name.compare(name.size()-7, 7, ".static") == 0)) files[name] = ReadAll(e.path());
	}
	return files;
}

void WorkerHost(const fs::path& root)
{
	std::string log, error;
	const auto params = root/"cloth.json";
	{
		std::ofstream f(params);
		f << "{\"vertices_u\": 9, \"vertices_v\": 9, \"size_u\": 0.4, \"size_v\": 0.4, \"frames\": 10, \"substeps\": 4,"
			" \"pins\": [{\"select\": \"u0v0\"}, {\"select\": \"u1v0\"}]}";
	}
	const auto reference = root/"reference", stopped = root/"stopped";
	Check(Worker({"bake", ClothSolverId, params.string(), reference.string(), "--checkpoint-seconds", "0"}, &log) == WorkerFinished,
		"worker bakes cloth", log);
	CacheSnapshot disk;
	Check(CacheSnapshot::Open(reference, budget, disk, error) && disk.Complete() && disk.Description().fidelity == "preview" &&
		disk.Description().producer == ClothSolverId && !disk.Description().physicalRecords.empty(),
		"worker seals a cloth cache with the material record (m3a.11: the default plate air is preview)", error);
	// The in-process host publishes the same frames under the same key.
	InProcessHost host(Make());
	NoSceneInputs inputs;
	V job;
	Check(RISE::RISECBOR64::DecodeCanonical(ReadAll(reference/"rise-sim.job.cbor"), job, &error) && job.Find("parameters"), "job record", error);
	Check(host.Configure(*job.Find("parameters"), inputs, error) && host.Start(error) && host.StepToIndex(1 << 20, error) &&
		host.Description().cache.key == disk.Description().key && Digests(*host.Snapshot()) == Digests(disk),
		"in-process and worker hosts publish identical cloth frames", error);
	// Stop, resume, resume: byte-identical to the uninterrupted bake.
	Check(Worker({"bake", ClothSolverId, params.string(), stopped.string(), "--stop-after-frames", "3"}, &log) == WorkerStopped,
		"worker stops after three frames", log);
	Check(Worker({"resume", stopped.string(), "--stop-after-frames", "4"}, &log) == WorkerStopped, "resume stops again", log);
	Check(Worker({"resume", stopped.string()}, &log) == WorkerFinished, "resume finishes", log);
	const auto x = Sealed(stopped), y = Sealed(reference);
	Check(x.size() > 1 && x == y, "worker stop and resume equals the uninterrupted bake byte for byte");
}

bool DiskPublicationAvailable(const fs::path& root)
{
#ifdef _WIN32
	CacheDescription d;
	d.key = std::string(64, '1'); d.epoch = std::string(64, '2'); d.producer = "probe"; d.producerVersion = "1";
	d.outputs = {{"fields", "grid.v1", {{"density", "1", "f32"}}}};
	CacheWriter probe;
	std::string error;
	if (!probe.Begin(root/"durability-probe", d, "", false, budget, error)) {
		std::cout << "SKIP: disk publication unavailable on this volume\n";
		return false;
	}
#endif
	std::error_code ec;
	return fs::create_directories(root, ec) || fs::is_directory(root, ec);
}
} // namespace

// The index spaces of the coupling ports name every stiffness and element block.  They enter coupled caches'
// payloads, so they must stay what the canonical CBOR of the whole list hashed to (the values are that
// encoding's, before it was hashed as it is written).
void IndexSpaces()
{
	struct Case { unsigned u, v; const char *triangulation, *bending, *load, *stiffness, *elements; };
	for (const Case& c : {
		Case{23, 37, "alternating", "lines", "1923f28ef1bcf8cc08e68885cbe4364026f4927826e9bd8154fe03ce577ae51c",
			"02afe4947fc8ddda558ff257eb71a0e39a063f6037642c3dd8d1dc848575df25", "e32238fb19150b83b44de36e97b82a19462d2f466833541bfebdf4147107ec65"},
		Case{300, 11, "consistent", "hinges", "480dedef963cfcf1238b90bcc6bf35c7a0604eeebc93b021c361b78f215dc7ec",
			"5338fffdd56bbb447fe57c80ff7cf3da21c92a2fa2f23d35828496415ba8b7b4", "24062782cf1d4804fb5733676c35a3cdb94882545b6992648ff7f7bc8e8d3ac3"}}) {
		auto solver = Make();
		SolverDescription d;
		std::string error;
		const EvidenceDeferral quick;
		Check(solver->Configure(Map({{"vertices_u", V::Unsigned(c.u)}, {"vertices_v", V::Unsigned(c.v)},
			{"triangulation", V::String(c.triangulation)}, {"bending_model", V::String(c.bending)}}), EmptySceneInputs(), d, error), "configure", error);
		unsigned seen = 0;
		for (const auto& p : d.ports) {
			const std::string want = p.name == "surface_load" ? c.load : p.name == "surface_stiffness" ? c.stiffness : p.name == "surface_elements" ? c.elements : "";
			if (want.empty()) continue;
			++seen;
			Check(p.domain == want, "the index space of " + p.name + " is named as before", p.domain);
		}
		Check(seen == 3, "the three index spaces");
	}
}

// A step of a thousand Newton iterations of a million linear ones ends soon after Abandon, and only then.
void Abandoned()
{
	for (const char* linear : {"pcg", "direct", "mg_pcg"}) {
		InProcessHost host(Make());
		std::string error;
		const EvidenceDeferral quick;
		Check(host.Configure(Map({{"mode", V::String("interactive")}, {"vertices_u", V::Unsigned(161)}, {"vertices_v", V::Unsigned(161)},
			{"substeps", V::Unsigned(1)}, {"newton_iterations", V::Unsigned(1000)}, {"cg_iterations", V::Unsigned(1000000)},
			{"newton_tolerance", V::Float(1e-30)}, {"cg_tolerance", V::Float(1e-30)}, {"linear_solver", V::String(linear)},
			{"pins", V::ArrayValue({Map({{"select", V::String("u0v0")}}), Map({{"select", V::String("u1v0")}})})}}), EmptySceneInputs(), error) &&
			host.Start(error), "an expensive cloth starts", error);
		AdvanceResult r;
		Check(host.Step(AdvanceRequest{}, r, error) && host.Play(error), "and plays", error);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		const bool inStep = host.Busy() && host.Position().nextIndex == 1;
		Check(inStep, std::string("(premise) ") + linear + ": the step is going on after 0.3 s");
		const double t0 = Seconds();
		host.Abandon();
		Check(!host.WaitIdle(error) && error == "abandoned" && Seconds() - t0 < 3, std::string(linear) + ": an abandoned step ends inside it",
			error + " " + std::to_string(Seconds() - t0) + " s");
	}
}

int Run()
{
	std::string error;
	Check(RegisterClothSolver(error) && RegisterClothSolver(error), "cloth registration is idempotent", error);
	const fs::path root = RISE::TestSupport::ScratchRunDir("rise_cloth_solver_", "suite");
	const double t0 = Seconds();
	try {
		Description();
		IndexSpaces();
		Abandoned();
		Frames();
		StopRestore(Map(Small()), "free sheet");
		{
			V::Members contact = Small();
			contact.emplace_back("colliders", V::ArrayValue({Map({{"type", V::String("sphere")}, {"center", Vec(-0.1, 0.85, 0.25)},
				{"radius", V::Float(0.04)}}), CubeCollider(true).GetArray()[0]}));
			StopRestore(V::MapValue(contact), "barrier contact with friction and a rotating mesh");
			// Kinematic stages (moving pins and a translating mesh) and self-collision.
			V::Members moving = Small();
			moving[6].second = V::ArrayValue({Map({{"select", V::String("u0v0")}, {"motion", Map({{"type", V::String("translate")},
				{"velocity", Vec(0.2, 0, 0)}})}}), Map({{"select", V::String("u1v0")}})});
			V cube = CubeCollider(false).GetArray()[0];
			V::Members cm = cube.GetMap();
			cm.emplace_back("motion", Map({{"type", V::String("translate")}, {"velocity", Vec(0, 0.3, 0)}}));
			moving.emplace_back("colliders", V::ArrayValue({V::MapValue(cm)}));
			moving.emplace_back("self_collision", V::Bool(true));
			StopRestore(V::MapValue(moving), "moving pins, a rising mesh and self-collision");
		}
		Threads();
		MovingColliders();
		CrumpledSelfContact(false);
		CrumpledSelfContact(true);
		MacroSteps();
		PortFeed();
		StickyStop();
		Rollback();
		SceneTransforms();
		InteractiveMode();
		fs::create_directories(root);
		if (DiskPublicationAvailable(root)) WorkerHost(root);
	} catch (const std::exception& e) {
		++failures;
		std::cerr << "exception: " << e.what() << "\n";
	}
	std::error_code ignored;
	fs::remove_all(root, ignored);
	std::printf("total %.1f s\n", Seconds() - t0);
	if (failures) { std::cerr << failures << " cloth solver check(s) failed\n"; return 1; }
	std::cout << "Cloth solver contract checks passed\n";
	return 0;
}

} // namespace Suite_ClothSolverTest

// ============================================================================
//  Sub-suite: ClothValidationTest (from ClothValidationTest.cpp)
// ============================================================================
namespace Suite_ClothValidationTest {
// Cloth model validation (simulation M3a, docs/SIMULATION_SOLVER_CONTRACT.md).
//
//   element checks  membrane, hinge and rod gradients against finite
//                   differences; the membrane Hessian exact in tension and
//                   positive semidefinite after projection
//   references      elastica and elastic catenary against closed forms
//   case 1          hanging strip vs the elastic catenary
//   case 2          warp and weft cantilevers (different rigidities) vs the elastica;
//                   the discrete-shell hinge model shown not to converge
//   case 3          pretensioned membrane modes (1,1), (2,1), (1,2) vs f_mn,
//                   and against the fully discrete (space + integrator) prediction
//   case 4          simply supported and clamped square plates vs lambda^2 = 2 pi^2, 35.985
//   case 5          energy change per period of each integrator vs its linear theory
//   case 6          observed orders for cases 2, 3 (and 1, 4)
//   contact         barrier contact (ClothContact.h): distance, barrier and
//                   shape derivatives against finite differences, CCD and the
//                   exact crossing test; (i) strip resting on a plane (force
//                   balance, the barrier law, gap -> offset as dhat -> 0);
//                   (ii) strip draped over a cylinder vs the wrapped elastica
//                   (mesh and dhat refinement); (iii) friction on an incline
//                   (sticks below the friction angle, slides at
//                   g (sin - mu cos) above); (iv) no intersection on a sheet
//                   tumbling over a static and a rotating cube mesh, every step
//                   checked exactly; (v) no energy gain on a bounce
//   moving colliders  kinematic continuation (m3a.4): the edge-edge mollifier
//                   and its energy continuous across near-parallel edges; a
//                   UV-sphere mesh ball moving laterally under a pinned 25 x 25
//                   sheet at the default 8 substeps (failed Newton in m3a.3);
//                   a cube rotating at 20 rad/s; a collider moving off with the
//                   sheet already in contact at t = 0; every accepted step
//                   checked exactly with the colliders on their chords; two
//                   pinched configurations fail with the specific diagnostic
//   self-collision  (vi) two layers on a plane: force balance, gap -> offset as
//                   dhat -> 0; (vii) a layer on a layer on an incline: sticks
//                   below and slides above the self-friction angle; (viii) a
//                   hairpin fold: self-convergence under mesh and dhat
//                   refinement; (ix) no intersection, cloth-cloth included, on a
//                   strip folded by moving pins and a sheet dropped corner-first
//                   onto a sphere; the self-collision evidence over the records
//
// Fast tier: three refinement levels per case.  --extended (or
// RISE_TEST_EXTENDED=1) adds finer levels.  Tolerances are 1.25 x the error
// observed at that level (rounded up), so a regression in accuracy fails;
// orders must reach 1.8 (second-order schemes).


namespace {
using namespace RISE::Simulation::Cloth;
int failures = 0;
constexpr double Pi = 3.14159265358979323846;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}

double Seconds()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Row(const char* id, const char* reference, const CaseResult& r, double tolerance, double seconds)
{
	const bool pass = r.ok && r.error <= tolerance;
	std::printf("| %-26s | %-28s | %4d | %10.3e | %9.2e | %-4s | %6.2f s |\n", id, reference, r.resolution, r.error, tolerance,
		pass ? "pass" : "FAIL", seconds);
	if (!r.detail.empty()) std::printf("|   %s\n", r.detail.c_str());
	Check(pass, std::string(id) + " at " + std::to_string(r.resolution), r.failure + " error " + std::to_string(r.error));
}

void OrderRow(const char* id, const std::vector<CaseResult>& rs, double minimum)
{
	std::printf("| order %-20s |", id);
	double worst = 10;
	for (std::size_t k = 0; k + 1 < rs.size(); ++k) {
		const double p = ObservedOrder(rs[k].error, rs[k+1].error);
		worst = std::min(worst, p);
		std::printf(" %d->%d: %.2f", rs[k].resolution, rs[k+1].resolution, p);
	}
	std::printf("  (minimum %.2f, required %.1f)\n", worst, minimum);
	Check(worst >= minimum, std::string("observed order of ") + id, std::to_string(worst));
}

Material Cotton()
{
	Material m;
	FindMaterial("cotton-plain-weave", m);
	return m;
}

// ---------------------------------------------------------------- element checks

void ElementChecks()
{
	std::string error;
	Material m = Cotton();
	std::mt19937 rng(7);
	std::uniform_real_distribution<double> jitter(-1, 1);
	for (int model = 0; model < 2; ++model) {
		SheetSpec spec;
		spec.verticesU = 6; spec.verticesV = 5; spec.sizeU = 0.25; spec.sizeV = 0.2;
		spec.bending = model ? BendingModel::Hinges : BendingModel::Lines;
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 1, 0}};
		Sheet sheet;
		ClothSystem system;
		ModelConfig config;
		config.material = m;
		// Bending-only energy: a negligible membrane isolates the hinges and rods.
		config.material.stretchWarp = config.material.stretchWeft = 1e-9; config.material.shear = 1e-10; config.material.poisson = 0;
		Check(BuildSheet(spec, config.material, sheet, error) && system.Initialize(sheet, config, error), "bending check sheet", error);
		std::vector<double> x = system.x, dir(x.size());
		for (auto& c : x) c += 0.01*jitter(rng);
		for (auto& c : dir) c = jitter(rng);
		const double eps = 1e-6;
		std::vector<double> xp = x, xm = x, g;
		for (std::size_t k = 0; k < x.size(); ++k) { xp[k] += eps*dir[k]; xm[k] -= eps*dir[k]; }
		const double fd = (system.ElasticEnergy(xp) - system.ElasticEnergy(xm))/(2*eps);
		system.ElasticGradient(x, g);
		double an = 0;
		for (std::size_t k = 0; k < x.size(); ++k) an += g[k]*dir[k];
		std::printf("element: %s bending gradient vs finite difference: relative %.2e\n", model ? "hinge" : "rod+diagonal-hinge",
			std::fabs(fd - an)/std::fabs(an));
		Check(std::fabs(fd - an) <= 1e-6*std::fabs(an), "bending gradient matches finite differences");
	}
	// Membrane: gradient everywhere; Hessian exact in pure tension; projected Hessian PSD in compression.
	{
		SheetSpec spec;
		spec.verticesU = 5; spec.verticesV = 4; spec.sizeU = 0.2; spec.sizeV = 0.15;
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 1, 0}};
		ModelConfig config;
		config.material = m;
		config.material.bendWarp = config.material.bendWeft = 0;
		Sheet sheet;
		ClothSystem system;
		Check(BuildSheet(spec, config.material, sheet, error) && system.Initialize(sheet, config, error), "membrane sheet", error);
		for (int pass = 0; pass < 2; ++pass) {
			std::vector<double> x = system.x, dir(x.size()), g, gp, gm, hd;
			for (std::size_t k = 0; k < x.size(); ++k) {
				x[k] *= pass == 0 ? 1.01 : 0.97;        // stretched / compressed
				x[k] += (pass == 0 ? 1e-4 : 5e-3)*jitter(rng);
			}
			for (auto& c : dir) c = jitter(rng);
			const double eps = 1e-7;
			std::vector<double> xp = x, xm = x;
			for (std::size_t k = 0; k < x.size(); ++k) { xp[k] += eps*dir[k]; xm[k] -= eps*dir[k]; }
			system.ElasticGradient(x, g);
			system.ElasticGradient(xp, gp);
			system.ElasticGradient(xm, gm);
			BlockMatrix h;
			system.ElasticHessian(x, h);
			h.Multiply(dir, hd);
			double num = 0, den = 0, dirHd = 0;
			for (std::size_t k = 0; k < x.size(); ++k) {
				const double fdk = (gp[k] - gm[k])/(2*eps);
				num += (fdk - hd[k])*(fdk - hd[k]); den += fdk*fdk; dirHd += dir[k]*hd[k];
			}
			const double fd = (system.ElasticEnergy(xp) - system.ElasticEnergy(xm))/(2*eps);
			double an = 0;
			for (std::size_t k = 0; k < x.size(); ++k) an += g[k]*dir[k];
			Check(std::fabs(fd - an) <= 1e-6*std::fabs(an), "membrane gradient matches finite differences");
			if (pass == 0) {
				std::printf("element: membrane Hessian in tension vs finite differences: relative %.2e\n", std::sqrt(num/den));
				Check(std::sqrt(num/den) < 1e-6, "membrane Hessian is exact in tension");
			} else {
				// PSD: Rayleigh quotients over random directions stay non-negative.
				double worst = dirHd;
				for (int t = 0; t < 50; ++t) {
					for (auto& c : dir) c = jitter(rng);
					h.Multiply(dir, hd);
					double q = 0;
					for (std::size_t k = 0; k < x.size(); ++k) q += dir[k]*hd[k];
					worst = std::min(worst, q);
				}
				std::printf("element: projected membrane Hessian in compression: smallest of 51 Rayleigh quotients %.3e\n", worst);
				Check(worst >= 0, "projected membrane Hessian is positive semidefinite in compression");
			}
		}
	}
}

// ---------------------------------------------------------------- references

void References()
{
	std::string error;
	// Elastica: small load -> q L^4 / (8 B); large load is checked by the cases.
	std::vector<double> s{0.5, 1.0}, x, d;
	const bool elOk = ElasticaCantilever(1e-6, 1.0, 1.0, 0, s, x, d, error);
	Check(elOk && d.size() > 1 && std::fabs(d[1] - 1e-6/8)/(1e-6/8) < 1e-5,
		"elastica small-load limit", d.size() > 1 ? std::to_string(d[1]) : ("failed: " + error));
	// Elastic catenary: stiff, Hookean limit vs the inextensible catenary (closed form).
	const double L0 = 1, span = 0.8, w0 = 1;
	double H = 0;
	std::vector<double> sc{0.5}, xc, zc;
	const bool catOk = ElasticCatenary(L0, span, w0, 1e12, sc, xc, zc, H, error);
	Check(catOk && !zc.empty(), "elastic catenary", error);
	if (!catOk || zc.empty()) return;
	// Inextensible: span = 2 (H/w) asinh(w L0 / (2H)); sag = (H/w)(cosh(w span/(2H)) - 1).
	double lo = 1e-3, hi = 1e3;
	for (int it = 0; it < 200; ++it) {
		const double mid = 0.5*(lo + hi);
		if (2*mid/w0*std::asinh(w0*L0/(2*mid)) < span) lo = mid; else hi = mid;
	}
	const double Hc = 0.5*(lo + hi), sag = Hc/w0*(std::cosh(w0*span/(2*Hc)) - 1);
	std::printf("reference: catenary H %.12f vs closed form %.12f; midspan sag %.12f vs %.12f\n", H, Hc, zc[0], sag);
	Check(std::fabs(H - Hc)/Hc < 1e-9 && std::fabs(zc[0] - sag)/sag < 1e-9, "elastic catenary reduces to the catenary");
	// Irvine's (1981) closed-form Hookean elastic catenary at EA = 1000 w0 L0 (strain ~1e-3):
	// the StVK law T = EA l (l^2 - 1)/2 differs from Hooke's at O(strain^2).
	const double EA = 1000*w0*L0, va = 0.5*w0*L0;
	auto irvineSpan = [&](double h) { return h*L0/EA + 2*h/w0*std::asinh(va/h); };
	lo = 1e-3; hi = 1e3;
	for (int it = 0; it < 200; ++it) {
		const double mid = 0.5*(lo + hi);
		if (irvineSpan(mid) < span) lo = mid; else hi = mid;
	}
	const double Hi = 0.5*(lo + hi), s2 = 0.5*L0;
	const double sagIrvine = w0*s2/EA*(va/w0 - s2/2) + (std::sqrt(Hi*Hi + va*va) - std::sqrt(Hi*Hi + (va - w0*s2)*(va - w0*s2)))/w0;
	Check(ElasticCatenary(L0, span, w0, EA, sc, xc, zc, H, error), "elastic catenary", error);
	std::printf("reference: StVK elastic catenary sag %.10f vs Irvine (Hookean) %.10f; relative %.2e\n", zc[0], sagIrvine,
		std::fabs(zc[0] - sagIrvine)/sagIrvine);
	Check(std::fabs(zc[0] - sagIrvine)/sagIrvine < 1e-4 && zc[0] > sag, "elastic catenary agrees with Irvine's solution to O(strain^2)");
}

// ---------------------------------------------------------------- cases

std::vector<int> Levels(std::initializer_list<int> fast, std::initializer_list<int> extra, bool extended)
{
	std::vector<int> v(fast);
	if (extended) v.insert(v.end(), extra);
	return v;
}

double Tolerance(const std::vector<std::pair<int,double>>& table, int resolution)
{
	for (const auto& t : table) if (t.first == resolution) return t.second;
	return 0;
}

void Header(const char* title)
{
	std::printf("\n%s\n| %-26s | %-28s | %4s | %10s | %9s | %-4s | %8s |\n", title, "case", "reference", "res", "error",
		"tolerance", "", "time");
}

void Catenary(bool extended)
{
	Header("Case 1: hanging strip (no bending) vs the elastic catenary; error = max position error / sag");
	// Observed: 5.372e-3, 1.332e-3, 3.323e-4, 8.291e-5, 2.067e-5 (tolerance 1.25x, rounded up).
	const std::vector<std::pair<int,double>> tol{{10, 6.8e-3}, {20, 1.7e-3}, {40, 4.2e-4}, {80, 1.1e-4}, {160, 2.6e-5}};
	std::vector<CaseResult> rs;
	CaseSettings s;
	s.material = Cotton();
	for (int n : Levels({10, 20, 40}, {80, 160}, extended)) {
		s.resolution = n;
		const double t0 = Seconds();
		rs.push_back(RunCatenary(s));
		Row("catenary", "elastic catenary", rs.back(), Tolerance(tol, n), Seconds() - t0);
	}
	OrderRow("catenary", rs, 1.8);
}

void Cantilever(bool extended)
{
	Header("Case 2: cantilever under gravity vs the elastica (L = 2 bending lengths); error = max position error / tip drop");
	// Observed (lines model, either triangulation, warp B = 2e-5 and weft B = 1.2e-5 N m, same
	// geometry in bending lengths): 3.355e-3, 6.885e-4, 1.771e-4, 4.754e-5, 1.238e-5.
	const std::vector<std::pair<int,double>> tol{{10, 4.2e-3}, {20, 8.7e-4}, {40, 2.3e-4}, {80, 6.0e-5}, {160, 1.6e-5}};
	CaseSettings s;
	s.material = Cotton();
	std::vector<CaseResult> warp, weft;
	for (int n : Levels({10, 20, 40}, {80, 160}, extended)) {
		s.resolution = n;
		double t0 = Seconds();
		warp.push_back(RunCantilever(s, false));
		Row("cantilever warp", "elastica, B_warp", warp.back(), Tolerance(tol, n), Seconds() - t0);
		t0 = Seconds();
		weft.push_back(RunCantilever(s, true));
		Row("cantilever weft", "elastica, B_weft", weft.back(), Tolerance(tol, n), Seconds() - t0);
	}
	OrderRow("cantilever warp", warp, 1.8);
	OrderRow("cantilever weft", weft, 1.8);
	// Same on the consistent triangulation (the line model does not depend on it).
	s.triangulation = Triangulation::Consistent;
	s.resolution = 20;
	const CaseResult consistent = RunCantilever(s, false);
	Row("cantilever warp consistent", "elastica, B_warp", consistent, Tolerance(tol, 20), 0);
	// The discrete-shell hinge model: documented as not converging on either structured
	// triangulation (a grid-scale mode between vertex rows softens it).
	std::printf("| hinge bending model (documented failure; not a gate on the shipped model):\n");
	s.bending = BendingModel::Hinges;
	for (int t = 0; t < 2; ++t) {
		s.triangulation = t ? Triangulation::Consistent : Triangulation::Alternating;
		std::vector<CaseResult> hinge;
		for (int n : {10, 20, 40}) {
			s.resolution = n;
			hinge.push_back(RunCantilever(s, false));
			std::printf("|   hinges %-11s n=%2d: error %.3e, tip %.4e m vs %.4e m\n", TriangulationName(s.triangulation), n,
				hinge.back().error, hinge.back().measured, hinge.back().reference);
		}
		Check(hinge.back().ok && hinge.back().error > 0.1 && hinge.back().error >= hinge.front().error,
			"the hinge model's cantilever error does not decrease under refinement (documented)");
	}
}

// Fully discrete frequency: the integrator's principal root at the semi-discrete omega.
double DiscreteFrequency(Scheme scheme, double omega, double dt)
{
	const std::complex<double> z(0, omega*dt);
	std::complex<double> zeta;
	if (scheme == Scheme::BackwardEuler) zeta = 1.0/(1.0 - z);
	else if (scheme == Scheme::BDF2) zeta = (2.0 + std::sqrt(1.0 + 2.0*z))/(3.0 - 2.0*z);
	else zeta = (1.0 + 0.5*z)/(1.0 - 0.5*z);
	return std::arg(zeta)/(2*Pi*dt);
}

void Membrane(bool extended)
{
	Header("Case 3: pretensioned membrane (a = 1.003 m, b = 0.752 m, 0.3% stretch), free modes, BDF2, 2.5 n steps/period");
	// Observed (BDF2; time and space both O(h^2)): (1,1) 3.771e-2, 1.021e-2, 2.608e-3, 6.535e-4;
	// (2,1) 4.961e-2, 1.339e-2, 3.416e-3, 8.532e-4; (1,2) 6.476e-2, 1.748e-2, 4.458e-3, 1.112e-3.
	const std::vector<std::pair<int,double>> tol11{{8, 4.8e-2}, {16, 1.3e-2}, {32, 3.3e-3}, {64, 8.2e-4}};
	const std::vector<std::pair<int,double>> tol21{{8, 6.3e-2}, {16, 1.7e-2}, {32, 4.3e-3}, {64, 1.1e-3}};
	const std::vector<std::pair<int,double>> tol12{{8, 8.1e-2}, {16, 2.2e-2}, {32, 5.6e-3}, {64, 1.4e-3}};
	CaseSettings s;
	s.material = Cotton();
	const int modes[3][2] = {{1, 1}, {2, 1}, {1, 2}};
	for (int k = 0; k < 3; ++k) {
		std::vector<CaseResult> rs;
		const auto& tol = k == 0 ? tol11 : k == 1 ? tol21 : tol12;
		const std::string id = "membrane (" + std::to_string(modes[k][0]) + "," + std::to_string(modes[k][1]) + ")";
		for (int n : Levels({8, 16, 32}, {64}, extended)) {
			s.resolution = n;
			const double t0 = Seconds();
			rs.push_back(RunMembraneMode(s, modes[k][0], modes[k][1]));
			Row(id.c_str(), "f_mn (tension, density)", rs.back(), Tolerance(tol, n), Seconds() - t0);
			// Cross-check: the measured frequency is the fully discrete one (semi-discrete
			// omega_h through the integrator's principal root) to within 2e-4.
			const double dt = 1/(rs.back().reference*2.5*n);
			const double predicted = DiscreteFrequency(s.scheme, 2*Pi*rs.back().secondary, dt);
			const double gap = std::fabs(rs.back().measured - predicted)/predicted;
			std::printf("|   fully discrete prediction %.6f Hz, measured %.6f Hz: relative gap %.2e\n", predicted, rs.back().measured, gap);
			Check(gap < 2e-4, id + " matches its fully discrete prediction", std::to_string(gap));
		}
		OrderRow(id.c_str(), rs, 1.8);
	}
}

void Plate(bool extended)
{
	Header("Case 4: square plate, a = 0.2 m, B = 2e-5 N m (isotropic, D = B), fundamental mode, BDF2, 2.5 n steps/period");
	// Observed: SS 4.103e-2, 1.110e-2, 2.835e-3, 7.433e-4; clamped 8.985e-2, 2.567e-2, 6.674e-3, 1.684e-3.
	const std::vector<std::pair<int,double>> tolSS{{8, 5.2e-2}, {16, 1.4e-2}, {32, 3.6e-3}, {64, 9.3e-4}};
	const std::vector<std::pair<int,double>> tolC{{8, 1.13e-1}, {16, 3.3e-2}, {32, 8.4e-3}, {64, 2.1e-3}};
	Material iso = Cotton();
	iso.bendWeft = iso.bendWarp;
	CaseSettings s;
	s.material = iso;
	for (int clamped = 0; clamped < 2; ++clamped) {
		std::vector<CaseResult> rs;
		for (int n : Levels({8, 16, 32}, {64}, extended)) {
			s.resolution = n;
			const double t0 = Seconds();
			rs.push_back(RunPlate(s, clamped != 0));
			Row(clamped ? "plate clamped" : "plate simply supported", clamped ? "35.985/a^2 sqrt(D/sigma)" : "2 pi^2/a^2 sqrt(D/sigma)",
				rs.back(), Tolerance(clamped ? tolC : tolSS, n), Seconds() - t0);
		}
		OrderRow(clamped ? "plate clamped" : "plate simply supported", rs, 1.75);
	}
	// Orthotropic simply supported plate: reference (pi/a)^4 (sqrt(D11) + sqrt(D22))^2 / sigma, exact for D66 = sqrt(D11 D22)/2, D12 = 0.
	s.material = Cotton();
	s.resolution = 16;
	const CaseResult ortho = RunPlate(s, false);
	Row("plate SS orthotropic", "(pi/a)^2 (sqrt D11+sqrt D22)", ortho, 1.4e-2, 0);
}

void Energy()
{
	Header("Case 5: undamped membrane (1,1) mode, 4 periods; error = |energy loss per period - linear theory|");
	// Observed (cotton): BE 2.877e-7, 7.096e-7; BDF2 1.372e-7, 1.968e-8; midpoint 5.129e-10,
	// 2.689e-11 (the midpoint values are at the Newton tolerance, 1e-9 of the oscillation scale).
	const double tol[3][2] = {{3.6e-7, 8.9e-7}, {1.8e-7, 2.5e-8}, {6.5e-10, 3.4e-11}};
	CaseSettings s;
	s.material = Cotton();
	for (int scheme = 0; scheme < 3; ++scheme) {
		s.scheme = static_cast<Scheme>(scheme);
		for (int level = 0; level < 2; ++level) {
			s.resolution = level ? 32 : 16;
			const double t0 = Seconds();
			const CaseResult r = RunEnergyDrift(s);
			Row((std::string("energy ") + SchemeName(s.scheme)).c_str(), "|zeta(i w dt)|^(2N)", r, tol[scheme][level], Seconds() - t0);
		}
	}
}

// The evidence resolutions for every built-in record and integrator: the
// errors the solver's evidence tolerances are derived from (1.25 x the
// largest, rounded up; ClothSolver.cpp).  Static cases do not depend on the integrator.
void EvidenceFamily()
{
	std::printf("\nEvidence resolutions over the built-in records (the solver's tolerances are 1.25 x the largest):\n");
	double worst[3] = {0, 0, 0}, dyn[3][4] = {{0}};
	for (const auto& m : BuiltInMaterials()) {
		CaseSettings s;
		s.material = m;
		s.resolution = 20;
		const CaseResult cat = RunCatenary(s), cw = RunCantilever(s, false), cf = RunCantilever(s, true);
		std::printf("  %-20s catenary %.3e  warp %.3e  weft %.3e\n", m.name.c_str(), cat.error, cw.error, cf.error);
		worst[0] = std::max(worst[0], cat.error); worst[1] = std::max(worst[1], cw.error); worst[2] = std::max(worst[2], cf.error);
		Check(cat.ok && cw.ok && cf.ok, "static evidence cases run for " + m.name);
		s.resolution = 16;
		for (int k = 0; k < 3; ++k) {
			s.scheme = static_cast<Scheme>(k);
			const CaseResult m11 = RunMembraneMode(s, 1, 1), m21 = RunMembraneMode(s, 2, 1), plate = RunPlate(s, false), e = RunEnergyDrift(s);
			const double v[4] = {m11.error, m21.error, plate.error, e.error};
			std::printf("  %-20s %-17s m11 %.3e  m21 %.3e  plate %.3e  energy %.2e\n", "", SchemeName(s.scheme), v[0], v[1], v[2], v[3]);
			for (int c = 0; c < 4; ++c) dyn[k][c] = std::max(dyn[k][c], v[c]);
			Check(m11.ok && m21.ok && plate.ok && e.ok, "dynamic evidence cases run for " + m.name);
		}
	}
	std::printf("  largest: catenary %.3e  warp %.3e  weft %.3e\n", worst[0], worst[1], worst[2]);
	for (int k = 0; k < 3; ++k)
		std::printf("  largest %-17s m11 %.3e  m21 %.3e  plate %.3e  energy %.2e\n", SchemeName(static_cast<Scheme>(k)),
			dyn[k][0], dyn[k][1], dyn[k][2], dyn[k][3]);
}
// ---------------------------------------------------------------- contact

void ContactKernels()
{
	std::printf("\nContact kernels\n");
	std::mt19937 rng(11);
	std::uniform_real_distribution<double> u(-1, 1);
	double worst = 0;
	int regions[2][3] = {{0, 0, 0}, {0, 0, 0}}; // by kind: face/interior, edge, vertex (by gradient support)
	for (int kind = 0; kind < 2; ++kind)
		for (int trial = 0; trial < 200; ++trial) {
			V3 x[4];
			for (auto& p : x) for (auto& c : p) c = u(rng);
			auto f = [&](const V3* y, double* g, double* h) {
				return kind == 0 ? PointTriangleDistance2(y[0], y[1], y[2], y[3], g, h) : EdgeEdgeDistance2(y[0], y[1], y[2], y[3], g, h);
			};
			double g[12], h[144];
			f(x, g, h);
			int support = 0;
			for (int a = 0; a < 4; ++a) if (std::fabs(g[3*a]) + std::fabs(g[3*a+1]) + std::fabs(g[3*a+2]) > 0) ++support;
			++regions[kind][support == 4 ? 0 : support == 3 ? 1 : 2];
			const double eps = 1e-6;
			double scale = 0, err = 0;
			for (int k = 0; k < 12; ++k) {
				V3 xp[4], xm[4];
				for (int i = 0; i < 4; ++i) { xp[i] = x[i]; xm[i] = x[i]; }
				xp[k/3][k%3] += eps; xm[k/3][k%3] -= eps;
				double gp[12], gm[12];
				const double fp = f(xp, gp, nullptr), fm = f(xm, gm, nullptr);
				err = std::max(err, std::fabs((fp - fm)/(2*eps) - g[k]));
				scale = std::max(scale, std::fabs(g[k]));
				for (int j = 0; j < 12; ++j) err = std::max(err, std::fabs((gp[j] - gm[j])/(2*eps) - h[12*j + k]));
			}
			worst = std::max(worst, err/std::max(scale, 1.0));
		}
	std::printf("  squared distances: gradient and Hessian vs finite differences, worst %.2e over 400 pairs\n", worst);
	std::printf("  point-triangle pieces face/edge/vertex %d/%d/%d; edge-edge interior/point-edge/point-point %d/%d/%d\n",
		regions[0][0], regions[0][1], regions[0][2], regions[1][0], regions[1][1], regions[1][2]);
	Check(worst < 1e-6 && regions[0][0] > 0 && regions[0][1] > 0 && regions[0][2] > 0 && regions[1][0] > 0 && regions[1][1] > 0,
		"distance derivatives match finite differences in every piece", std::to_string(worst));
	// Barrier derivatives.
	double berr = 0;
	for (double z : {1e-6, 1e-5, 1e-4, 5e-4, 9e-4}) {
		const double dh = 1e-3, e = 1e-4*z;
		double b1, b2, p1, m1;
		Barrier(z, dh, &b1, &b2);
		const double bp = Barrier(z + e, dh, &p1, nullptr), bm = Barrier(z - e, dh, &m1, nullptr);
		berr = std::max(berr, std::max(std::fabs((bp - bm)/(2*e) - b1)/std::fabs(b1), std::fabs((p1 - m1)/(2*e) - b2)/std::fabs(b2)));
	}
	double c2[2];
	Barrier(1e-3, 1e-3, &c2[0], &c2[1]);
	std::printf("  barrier derivatives vs finite differences %.2e; b'(dhat) = %.1e, b''(dhat) = %.1e (C2 at the cut-off)\n",
		berr, c2[0], c2[1]);
	Check(berr < 1e-6 && c2[0] == 0 && c2[1] == 0, "barrier derivatives", std::to_string(berr));
	// Shape distances: Hessians vs finite differences of the gradient.
	double serr = 0;
	Collider shapes[3];
	shapes[0].type = Collider::Type::Sphere; shapes[0].a = {{0.1, 0.2, 0.3}}; shapes[0].radius = 0.5;
	shapes[1].type = Collider::Type::Cylinder; shapes[1].a = {{0, 0, 0}}; shapes[1].b = {{0.6, 0.8, 0}}; shapes[1].radius = 0.3;
	shapes[2].type = Collider::Type::Box; shapes[2].a = {{-0.5, -0.5, -0.5}}; shapes[2].b = {{0.5, 0.5, 0.5}};
	const V3 points[3] = {{{1.0, 0.9, 0.7}}, {{0.4, -0.62, 0.6}}, {{0.9, 0.7, 0.2}}};
	for (const auto& c : shapes)
		for (const auto& p : points) {
			V3 g;
			double hh[9];
			c.Distance(p, g, hh);
			for (int k = 0; k < 3; ++k) {
				V3 pp = p, pm = p, gp, gm;
				pp[k] += 1e-6; pm[k] -= 1e-6;
				c.Distance(pp, gp); c.Distance(pm, gm);
				for (int j = 0; j < 3; ++j) serr = std::max(serr, std::fabs((gp[j] - gm[j])/2e-6 - hh[3*j + k]));
			}
		}
	std::printf("  sphere, cylinder, box signed-distance Hessians vs finite differences %.2e\n", serr);
	Check(serr < 1e-6, "shape Hessians", std::to_string(serr));
	// CCD: a point falling through a triangle stops at s = 0.1 of its gap; crossings detected exactly.
	const V3 x0[4] = {{{0.2, 0.2, 1.0}}, {{0, 0, 0}}, {{1, 0, 0}}, {{0, 1, 0}}}, dx[4] = {{{0, 0, -2}}, {{0, 0, 0}}, {{0, 0, 0}}, {{0, 0, 0}}};
	const double t = AdditiveCCD(0, x0, dx, 0.01);
	const double gapAt = 1.0 - 2*t - 0.01;
	const V3 through[4] = {{{0.2, 0.2, -1.0}}, {{0, 0, 0}}, {{1, 0, 0}}, {{0, 1, 0}}}, above[4] = {{{0.2, 0.2, 0.5}}, {{0, 0, 0}}, {{1, 0, 0}}, {{0, 1, 0}}};
	const V3 e0[4] = {{{0, -1, 1}}, {{0, 1, 1}}, {{-1, 0, 0}}, {{1, 0, 0}}}, e1[4] = {{{0, -1, -1}}, {{0, 1, -1}}, {{-1, 0, 0}}, {{1, 0, 0}}};
	std::printf("  additive CCD: time of impact %.6f, gap there %.6f (0.1 of 0.99); exact test: through %d, short %d, edges %d\n",
		t, gapAt, CrossesDuringStep(0, x0, through), CrossesDuringStep(0, x0, above), CrossesDuringStep(1, e0, e1));
	Check(gapAt >= 0.099 - 1e-12 && gapAt < 0.2 && CrossesDuringStep(0, x0, through) && !CrossesDuringStep(0, x0, above) &&
		CrossesDuringStep(1, e0, e1), "continuous collision detection");
}

void ContactCases(bool extended)
{
	CaseSettings s;
	s.material = Cotton();
	s.scheme = Scheme::BDF2;
	ContactSettings c;
	Header("Contact (i): strip on a plane; error = max(|contact force / weight - 1|, max |gap - barrier law| / gap)");
	std::vector<double> gaps, dhats;
	for (double dh : {1e-3, 5e-4, 2.5e-4, 1.25e-4}) {
		c.barrier.activation = dh;
		s.resolution = 20;
		const double t0 = Seconds();
		const CaseResult r = RunContactRest(s, c);
		Row("rest", "kappa |b'(z)| = sigma g", r, 1e-8, Seconds() - t0);
		gaps.push_back(r.measured);
		dhats.push_back(dh);
	}
	std::printf("| gap above the offset as dhat halves:");
	double lowest = 10;
	for (std::size_t k = 0; k + 1 < gaps.size(); ++k) {
		const double p = ObservedOrder(gaps[k], gaps[k+1]);
		lowest = std::min(lowest, p);
		std::printf(" %.2e -> %.2e (order %.2f)", gaps[k], gaps[k+1], p);
	}
	std::printf("\n");
	Check(lowest > 0.95, "the gap tends to the thickness offset linearly in dhat", std::to_string(lowest));
	c.barrier.activation = 1e-3;

	Header("Contact (ii): strip draped over a cylinder vs the wrapped elastica; error = max centre-line error / half length");
	// Observed (dhat = 1 mm): 2.377e-3, 9.005e-4, 5.826e-4; the floor is the barrier's gap varying with
	// the contact pressure (rho is fixed at the gap for the weight), which shrinks like sqrt(dhat).
	const std::vector<std::pair<int,double>> tol{{20, 3.0e-3}, {40, 1.2e-3}, {80, 7.3e-4}};
	for (int n : {20, 40, 80}) {
		s.resolution = n;
		const double t0 = Seconds();
		Row("cylinder dhat 1e-3", "wrapped elastica (shooting)", RunContactCylinder(s, c), Tolerance(tol, n), Seconds() - t0);
	}
	if (extended) {
		std::printf("| mesh and dhat refinement (errors):\n");
		std::vector<double> finest;
		for (double dh : {1e-3, 2.5e-4, 6.25e-5}) {
			c.barrier.activation = dh;
			std::vector<CaseResult> rs;
			std::printf("|   dhat %.2e:", dh);
			for (int n : {20, 40, 80, 160}) {
				s.resolution = n;
				rs.push_back(RunContactCylinder(s, c));
				std::printf(" n%d %.3e", n, rs.back().error);
				Check(rs.back().ok, "cylinder refinement run", rs.back().failure);
			}
			std::printf("  orders %.2f %.2f %.2f\n", ObservedOrder(rs[0].error, rs[1].error), ObservedOrder(rs[1].error, rs[2].error),
				ObservedOrder(rs[2].error, rs[3].error));
			finest.push_back(rs.back().error);
			if (dh < 1e-4) Check(ObservedOrder(rs[0].error, rs[2].error)/2 > 1.4, "mesh order of the drape over two refinements at small dhat");
		}
		std::printf("|   finest-mesh error vs dhat (x1/4 per step): orders in dhat %.2f %.2f (sqrt: 0.5)\n",
			std::log(finest[0]/finest[1])/std::log(4.0), std::log(finest[1]/finest[2])/std::log(4.0));
		c.barrier.activation = 1e-3;
	}

	Header("Contact (iii): sheet on an incline, mu = 0.3, eps_v = 1 mm/s; stick: creep speed error / eps_v; slide: acceleration error");
	const double mu = c.barrier.friction, friction = std::atan(mu);
	s.resolution = 10;
	for (double a : {0.25*friction, 0.5*friction, 0.9*friction}) {
		const double t0 = Seconds();
		const CaseResult r = RunContactIncline(s, c, a);
		Row("stick", "eps (1 - sqrt(1 - tan/mu))", r, 1e-5, Seconds() - t0);
		Check(r.ok && r.measured < c.barrier.frictionVelocity, "below the friction angle the sheet sticks (creeps below eps_v)");
	}
	for (double a : {friction + 0.05, friction + 0.2, friction + 0.4}) {
		const double t0 = Seconds();
		const CaseResult r = RunContactIncline(s, c, a);
		Row("slide", "g (sin a - mu cos a)", r, 1e-6, Seconds() - t0);
	}
	{
		CaseSettings be = s;
		be.scheme = Scheme::BackwardEuler;
		const double t0 = Seconds();
		Row("slide backward Euler", "g (sin a - mu cos a)", RunContactIncline(be, c, friction + 0.2), 1e-6, Seconds() - t0);
	}

	Header("Contact (iv): sheet tumbling over a cube mesh; error = steps with an intersection on the straight path or gap <= 0");
	for (int rotating = 0; rotating < 2; ++rotating) {
		s.resolution = extended ? 30 : 20;
		const double t0 = Seconds();
		const CaseResult r = RunContactMesh(s, c, rotating != 0, extended ? 2.0 : 1.0);
		Row(rotating ? "cube mesh rotating 3 rad/s" : "cube mesh static", "exact crossing test", r, 0.5, Seconds() - t0);
	}

	Header("Contact (v): sheet dropped on a frictionless plane, undamped; error = largest energy rise / drop energy");
	for (Scheme sc : {Scheme::BDF2, Scheme::BackwardEuler}) {
		s.scheme = sc;
		s.resolution = 10;
		const double t0 = Seconds();
		Row(sc == Scheme::BDF2 ? "bounce bdf2" : "bounce backward Euler", "no energy gain", RunContactBounce(s, c), 1e-6, Seconds() - t0);
	}
}

// The contact evidence cases over the built-in records (the solver's tolerances, ClothSolver.cpp ContactSpecs).
void ContactEvidenceFamily()
{
	std::printf("\nContact evidence over the built-in records (default contact settings):\n");
	double worst[6] = {0, 0, 0, 0, 0, 0};
	for (const auto& m : BuiltInMaterials())
		for (Scheme sc : {Scheme::BackwardEuler, Scheme::BDF2}) {
			CaseSettings s;
			s.material = m;
			s.scheme = sc;
			ContactSettings c;
			const double mu = c.barrier.friction;
			s.resolution = 20; const CaseResult a = RunContactRest(s, c);
			s.resolution = 40; const CaseResult b = RunContactCylinder(s, c);
			s.resolution = 10;
			const CaseResult st = RunContactIncline(s, c, 0.5*std::atan(mu)), sl = RunContactIncline(s, c, std::atan(mu) + 0.2);
			const CaseResult me = RunContactMesh(s, c, false, 0.5), bo = RunContactBounce(s, c);
			const double v[6] = {a.error, b.error, st.error, sl.error, me.error, bo.error};
			std::printf("  %-20s %-15s rest %.2e  cylinder %.3e  stick %.3e  slide %.2e  mesh %.0f  bounce %.2e\n", m.name.c_str(),
				SchemeName(sc), v[0], v[1], v[2], v[3], v[4], v[5]);
			for (int k = 0; k < 6; ++k) worst[k] = std::max(worst[k], v[k]);
			Check(a.ok && b.ok && st.ok && sl.ok && me.ok && bo.ok, "contact evidence cases run for " + m.name);
		}
	std::printf("  largest: rest %.2e  cylinder %.3e  stick %.3e  slide %.2e  mesh %.0f  bounce %.2e\n", worst[0], worst[1],
		worst[2], worst[3], worst[4], worst[5]);
}
// ---------------------------------------------------------------- moving colliders (m3a.4)

// A UV sphere as RISE's sphere_geometry tessellates it (poles welded, seam duplicated).
MeshCollider UVSphere(int n, double r, const V3& c)
{
	MeshCollider m;
	std::vector<std::vector<std::uint32_t>> rows(static_cast<std::size_t>(n) + 1);
	std::uint32_t north = 0, south = 0;
	auto add = [&](double x, double y, double z) {
		m.vertices.insert(m.vertices.end(), {c[0] + r*x, c[1] + r*y, c[2] + r*z});
		return static_cast<std::uint32_t>(m.vertices.size()/3 - 1);
	};
	for (int j = 0; j <= n; ++j) {
		const double phi = Pi*j/n;
		if (j == 0 || j == n) { (j == 0 ? north : south) = add(-std::sin(phi), std::cos(phi), 0); continue; }
		for (int i = 0; i <= n; ++i) {
			const double th = 2*Pi*i/n;
			rows[static_cast<std::size_t>(j)].push_back(add(-std::sin(phi)*std::cos(th), std::cos(phi), std::sin(phi)*std::sin(th)));
		}
	}
	auto I = [&](int j, int i) { return j == 0 ? north : j == n ? south : rows[static_cast<std::size_t>(j)][static_cast<std::size_t>(i)]; };
	for (int j = 0; j < n; ++j) for (int i = 0; i < n; ++i) {
		const std::uint32_t a = I(j, i), b = I(j, i + 1), cc = I(j + 1, i), d = I(j + 1, i + 1);
		if (j != 0) m.triangles.insert(m.triangles.end(), {a, cc, b});
		if (j + 1 != n) m.triangles.insert(m.triangles.end(), {b, cc, d});
	}
	return m;
}

MeshCollider Cube(const V3& c, double side)
{
	MeshCollider m;
	const double h = 0.5*side;
	for (int k = 0; k < 8; ++k) m.vertices.insert(m.vertices.end(), {c[0] + ((k & 1) ? h : -h), c[1] + ((k & 2) ? h : -h), c[2] + ((k & 4) ? h : -h)});
	const std::uint32_t f[12][3] = {{0,2,1},{1,2,3},{4,5,6},{5,7,6},{0,1,4},{1,5,4},{2,6,3},{3,6,7},{0,4,2},{2,4,6},{1,3,5},{3,7,5}};
	for (const auto& t : f) m.triangles.insert(m.triangles.end(), {t[0], t[1], t[2]});
	return m;
}

struct Run {
	bool ok = false;
	std::string error;
	int steps = 0, violations = 0;
	double smallest = std::numeric_limits<double>::infinity();
	StepStats stats;
	std::string first;
};

// Steps a system as the solver does (8 substeps per 1/30 s frame, BDF2,
// newton_tolerance 1e-3) for `duration`, checking every accepted step exactly.
Run Drive(ClothSystem& system, double duration, int substeps = 8)
{
	Run r;
	NewtonOptions o;
	o.tolerance = 1e-3; o.maxIterations = 50; o.cgTolerance = 1e-6; o.cgIterations = 2000;
	const double interval = 1.0/30;
	const int frames = static_cast<int>(std::lround(duration/interval));
	double t = 0;
	for (int f = 0; f < frames; ++f)
		for (int k = 0; k < substeps; ++k) {
			const double tn = f*interval + interval*(k + 1)/substeps;
			const std::vector<double> before = system.x;
			const double t0 = system.time;
			if (!system.Step(tn - t, Scheme::BDF2, o, r.stats, r.error)) return r;
			system.time = tn; t = tn;
			++r.steps;
			std::string detail;
			if (!system.PathIntersectionFree(before, system.x, t0, system.time, detail)) { ++r.violations; if (r.first.empty()) r.first = detail; }
			const double gap = system.ContactGap(system.x, system.time);
			if (!(gap > 0)) { ++r.violations; if (r.first.empty()) r.first = "end gap " + std::to_string(gap); }
			r.smallest = std::min(r.smallest, gap);
		}
	r.ok = true;
	return r;
}

bool MakeSystem(const SheetSpec& spec, const ModelConfig& config, ClothSystem& system)
{
	Sheet sheet;
	std::string error;
	const bool ok = BuildSheet(spec, config.material, sheet, error) && system.Initialize(sheet, config, error);
	Check(ok, "system builds", error);
	if (ok) { system.SetThreads(4); system.Reset(0); }
	return ok;
}

void MovingRow(const char* id, const Run& r, double seconds)
{
	const bool pass = r.ok && r.violations == 0;
	std::printf("| %-34s | %5d steps | %d violations | smallest gap %.2e m | %5.2f Newton/step | %d halvings | %d stages | %-4s | %6.2f s |\n",
		id, r.steps, r.violations, r.smallest, r.steps ? double(r.stats.newtonIterations)/r.steps : 0.0, r.stats.halvings,
		r.stats.stages, pass ? "pass" : "FAIL", seconds);
	if (!r.ok) std::printf("|   failed: %s\n", r.error.c_str());
	if (!r.first.empty()) std::printf("|   first violation: %s\n", r.first.c_str());
	Check(pass, id, r.error + " " + r.first);
}

void MovingColliders(bool extended)
{
	std::printf("\nMoving colliders (kinematic continuation; every accepted step checked exactly, colliders on their chords)\n");
	Material cotton;
	FindMaterial("cotton-plain-weave", cotton);
	// The edge-edge barrier is continuous as a pair turns parallel (m3a.3 jumped
	// at sin^2 = 1e-6, which stalled Newton on the lateral ball below), and its
	// gradient matches finite differences of the energy there.
	{
		SheetSpec spec;
		spec.verticesU = spec.verticesV = 2; spec.sizeU = spec.sizeV = 0.1;
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 0, 1}};
		ModelConfig config;
		config.material = cotton;
		config.contact = ContactModel::Barrier;
		MeshCollider tri;
		// A long thin collider triangle whose edge (0,1) runs along x just below the cloth edge (0,1).
		tri.vertices = {-0.05, -0.0026, 0.001, 0.15, -0.0026, 0.001, 0.05, -0.0026, -0.3};
		tri.triangles = {0, 1, 2};
		config.meshColliders.push_back(tri);
		ClothSystem system;
		if (MakeSystem(spec, config, system)) {
			double jump = 0, gradErr = 0, scale = 0;
			std::vector<double> x = system.x;
			double previous = -1;
			for (int k = -40; k <= 40; ++k) {
				// Rotate cloth vertex 1 about vertex 0 in the horizontal plane: sin^2 of the
				// angle to the collider edge from 1e-8 to 1e-4 (through 1e-6).
				const double angle = k == 0 ? 0.0 : (k > 0 ? 1 : -1)*std::pow(10.0, -4 + 2.0*std::fabs(k)/40);
				x[3] = 0.1*std::cos(angle); x[5] = 0.1*std::sin(angle);
				const double e = system.ContactEnergy(x, 0);
				if (previous >= 0 && std::abs(k) > 1) jump = std::max(jump, std::fabs(e - previous)/std::max(e, 1e-300));
				previous = e;
				std::vector<double> f;
				system.ContactForces(x, 0, f);
				for (int c = 0; c < 12; ++c) {
					std::vector<double> xp = x, xm = x;
					xp[c] += 1e-8; xm[c] -= 1e-8;
					const double d = (system.ContactEnergy(xp, 0) - system.ContactEnergy(xm, 0))/2e-8;
					gradErr = std::max(gradErr, std::fabs(d + f[c]));
					scale = std::max(scale, std::fabs(f[c]));
				}
			}
			std::printf("  edge-edge mollifier: largest relative energy change between neighbouring angles %.2e; gradient vs finite differences %.2e (scale %.2e N)\n",
				jump, gradErr/std::max(scale, 1e-300), scale);
			Check(jump < 0.05 && gradErr <= 1e-5*scale, "edge-edge energy continuous near parallel, gradient consistent",
				std::to_string(jump) + " " + std::to_string(gradErr/scale));
		}
	}
	std::printf("| %-34s | %11s | %12s | %21s | %15s | %10s | %9s | %-4s | %8s |\n", "case", "steps", "violations", "gap", "Newton", "halvings", "stages", "", "time");
	// The lateral ball (the M4 failure): 25 x 25, corners pinned, a 24 x 24 UV
	// sphere (r 0.25) translating at 0.15 m/s under it, 8 substeps.
	{
		const double t0 = Seconds();
		SheetSpec spec;
		spec.verticesU = spec.verticesV = 25; spec.origin = {{-0.5, 0.6, 0.5}};
		ModelConfig config;
		config.material = cotton;
		config.contact = ContactModel::Barrier;
		MeshCollider ball = UVSphere(24, 0.25, {{0, 0.25, 0}});
		ball.motion.type = Motion::Type::Translate; ball.motion.vector = {{0.15, 0, 0}};
		config.meshColliders.push_back(ball);
		ClothSystem system;
		if (MakeSystem(spec, config, system))
			MovingRow("lateral UV ball, 25 x 25, 8 substeps", Drive(system, extended ? 2.0 : 0.5), Seconds() - t0);
	}
	// A cube (0.3 m, face up) rotating at 20 rad/s about the vertical under a
	// sheet that falls onto it (corner speed 4.2 m/s).
	{
		const double t0 = Seconds();
		SheetSpec spec;
		const std::uint32_t n = extended ? 25 : 15;
		spec.verticesU = spec.verticesV = n; spec.origin = {{-0.5, 0.47, 0.5}};
		ModelConfig config;
		config.material = cotton;
		config.contact = ContactModel::Barrier;
		MeshCollider cube = Cube({{0, 0.3, 0}}, 0.3);
		cube.motion.type = Motion::Type::Rotate; cube.motion.center = {{0, 0.3, 0}}; cube.motion.axis = {{0, 1, 0}}; cube.motion.rate = 20;
		config.meshColliders.push_back(cube);
		ClothSystem system;
		if (MakeSystem(spec, config, system))
			MovingRow(extended ? "cube at 20 rad/s, 25 x 25" : "cube at 20 rad/s, 15 x 15", Drive(system, extended ? 1.0 : 0.5), Seconds() - t0);
	}
	// In contact at t = 0: the sheet starts 0.5 mm above the offset on the
	// ball's top (within the barrier's reach), the ball moves up and sideways.
	{
		const double t0 = Seconds();
		SheetSpec spec;
		spec.verticesU = spec.verticesV = 21; spec.origin = {{-0.5, 0.6, 0.5}};
		ModelConfig config;
		config.material = cotton;
		config.contact = ContactModel::Barrier;
		MeshCollider ball = UVSphere(24, 0.25, {{0, 0.6 - 0.25 - 0.0025, 0}});
		ball.motion.type = Motion::Type::Translate; ball.motion.vector = {{0.5, 0.25, 0}};
		config.meshColliders.push_back(ball);
		ClothSystem system;
		if (MakeSystem(spec, config, system)) {
			Check(system.ContactGap(system.x, 0) < config.barrier.activation, "the sheet starts in contact");
			MovingRow("in contact at t = 0, ball moving off", Drive(system, extended ? 1.0 : 0.5), Seconds() - t0);
		}
	}
	// Pinched: a ball rising into a pinned edge, and a ball coming down onto a
	// sheet lying on a plane.  The step fails with a diagnostic naming both.
	struct Pinch { const char* id; const char* expect; };
	for (const Pinch& pc : {Pinch{"ball into a pinned edge", "pinched between mesh collider 0 and pin group 0"},
		Pinch{"ball onto a sheet on a plane", "pinched between analytic collider 0 and mesh collider 0"}}) {
		const double t0 = Seconds();
		const bool edge = pc.expect[std::strlen("pinched between ")] == 'm';
		SheetSpec spec;
		spec.verticesU = spec.verticesV = 15; spec.origin = {{-0.5, 0.6, 0.5}};
		ModelConfig config;
		config.material = cotton;
		config.contact = ContactModel::Barrier;
		MeshCollider ball = UVSphere(24, 0.1, edge ? V3{{0, 0.45, 0.5}} : V3{{0, 0.75, 0}});
		ball.motion.type = Motion::Type::Translate; ball.motion.vector = {{0, edge ? 0.3 : -0.5, 0}};
		config.meshColliders.push_back(ball);
		if (edge) {
			PinGroup g;
			for (std::uint32_t i = 0; i < spec.verticesU; ++i) g.vertices.push_back(i);
			config.pins.push_back(g);
		} else {
			Collider plane;
			plane.type = Collider::Type::Plane; plane.a = {{0, 0.595, 0}}; plane.b = {{0, 1, 0}};
			config.colliders.push_back(plane);
		}
		ClothSystem system;
		if (!MakeSystem(spec, config, system)) continue;
		const Run r = Drive(system, 1.0);
		const bool specific = !r.ok && r.error.find(pc.expect) != std::string::npos && r.error.find("infeasible at t = ") != std::string::npos;
		std::printf("| %-34s | fails after %d steps: %s | %-4s | %6.2f s |\n", pc.id, r.steps, r.error.c_str(), specific && r.violations == 0 ? "pass" : "FAIL",
			Seconds() - t0);
		Check(specific && r.violations == 0, std::string("pinch diagnostic: ") + pc.id, r.error);
	}
}

// ---------------------------------------------------------------- self-collision (m3a.4)

void SelfCollision(bool extended)
{
	std::printf("\nSelf-collision (cloth-cloth barrier contact)\n");
	CaseSettings s;
	FindMaterial("cotton-plain-weave", s.material);
	ContactSettings c;
	// (vi) stacked layers: force balance exact, gap above the offset in (0, dhat), -> 0 with dhat.
	{
		std::printf("(vi) two layers (0.1 m, 10 x 10 cells, aligned) on a frictionless plane, static\n");
		s.resolution = 10;
		std::vector<double> gaps, dhats;
		for (double dh : {1e-3, 5e-4, 2.5e-4, 1.25e-4}) {
			const double t0 = Seconds();
			ContactSettings cd = c;
			cd.barrier.activation = dh;
			const CaseResult r = RunSelfStack(s, cd);
			char id[64];
			std::snprintf(id, sizeof id, "stack, dhat %.3g mm", dh*1e3);
			Row(id, "force balance", r, 1e-8, Seconds() - t0);
			gaps.push_back(r.measured); dhats.push_back(dh);
		}
		std::printf("  gap above the offset / dhat:");
		for (std::size_t k = 0; k < gaps.size(); ++k) std::printf(" %.4f", gaps[k]/dhats[k]);
		double worst = 10;
		std::printf("; order of gap -> 0 in dhat:");
		for (std::size_t k = 0; k + 1 < gaps.size(); ++k) {
			const double p = std::log(gaps[k]/gaps[k+1])/std::log(dhats[k]/dhats[k+1]);
			worst = std::min(worst, p);
			std::printf(" %.3f", p);
		}
		std::printf("\n");
		Check(worst > 0.95, "the layers' gap tends to the offset linearly in dhat", std::to_string(worst));
	}
	// (vii) friction between layers.
	{
		std::printf("(vii) a layer (0.1 m, 6 x 6) on a pinned layer, gravity tilted, self_friction %.2f (atan %.4f rad), 0.1 s\n",
			c.barrier.selfFriction, std::atan(c.barrier.selfFriction));
		s.resolution = 6;
		const double mu = c.barrier.selfFriction, a0 = std::atan(mu);
		for (double angle : {0.25*a0, 0.5*a0, 0.9*a0, a0 + 0.05, a0 + 0.2, a0 + 0.4}) {
			const double t0 = Seconds();
			const CaseResult r = RunSelfIncline(s, c, angle);
			char id[64];
			std::snprintf(id, sizeof id, "%s at %.4f rad", angle < a0 ? "sticks" : "slides", angle);
			// 1.25 x the largest observed over the sweep: the layered contact's
			// effective coefficient is within about 0.5% of mu (amplified in the creep
			// near the friction angle), and at 0.4 rad past it the layer overhangs.
			Row(id, angle < a0 ? "creep law / slip speed" : "g (sin - mu cos)", r, angle < a0 ? 8e-2 : 2.5e-2, Seconds() - t0);
			if (angle < a0) Check(r.measured < c.barrier.frictionVelocity, "below the friction angle the layer sticks (creep below the slip speed)");
			else Check(r.measured > 0, "above the friction angle the layer slides");
		}
	}
	// (viii) hairpin: self-convergence.
	{
		std::printf("(viii) hairpin (strip of 16 bending lengths folded on itself, frictionless plane, ends held, xi 0.2 mm): self-convergence\n");
		std::printf("       no analytic reference: the rigid-contact folded heavy elastica fixes kappa = 0 at both lift-off points,\n");
		std::printf("       theta = pi and the layers' height difference at the upper one, one condition more than single-segment\n");
		std::printf("       shooting has unknowns; the contact sets of both layers near the fold are part of the solution.\n");
		ContactSettings ch = c;
		ch.thickness = 2e-4;
		auto study = [&](const std::vector<int>& levels, const std::vector<double>& dh, const char* what) {
			std::vector<double> heights, reaches;
			std::vector<int> labels;
			for (std::size_t k = 0; k < levels.size(); ++k) {
				const double t0 = Seconds();
				s.resolution = levels[k];
				ch.barrier.activation = dh[k];
				const CaseResult r = RunSelfHairpin(s, ch);
				std::printf("  %s: %3d segments, dhat %.4g mm: loop height %.6e m, fold reach %.6e m (%.2f s) %s\n", what, levels[k], dh[k]*1e3,
					r.measured, r.secondary, Seconds() - t0, r.ok ? "" : r.failure.c_str());
				Check(r.ok, "hairpin runs", r.failure);
				heights.push_back(r.measured); reaches.push_back(r.secondary);
			}
			for (std::size_t k = 0; k + 2 < heights.size(); ++k) {
				const double ph = std::log(std::fabs(heights[k] - heights[k+1])/std::fabs(heights[k+1] - heights[k+2]))/std::log(2.0);
				const double pr = std::log(std::fabs(reaches[k] - reaches[k+1])/std::fabs(reaches[k+1] - reaches[k+2]))/std::log(2.0);
				std::printf("  %s: observed order (levels %zu..%zu): loop height %.2f, fold reach %.2f; successive height changes %.2e, %.2e m\n",
					what, k, k + 2, ph, pr, std::fabs(heights[k] - heights[k+1]), std::fabs(heights[k+1] - heights[k+2]));
				Check(std::fabs(heights[k+1] - heights[k+2]) < std::fabs(heights[k] - heights[k+1]), std::string("hairpin converges under ") + what);
			}
		};
		if (extended) {
			study({48, 96, 192, 384}, {2e-4, 2e-4, 2e-4, 2e-4}, "mesh");
			study({96, 96, 96}, {4e-4, 2e-4, 1e-4}, "dhat");
		} else study({48, 96, 192}, {2e-4, 2e-4, 2e-4}, "mesh");
	}
	// (ix) no intersection, cloth-cloth included.
	{
		std::printf("(ix) every accepted step checked exactly, cloth against the colliders and itself\n");
		const double t0 = Seconds();
		s.resolution = extended ? 30 : 15;
		Row(extended ? "strip folded by pins, 31 x 7" : "strip folded by pins, 16 x 4", "exact crossing test", RunSelfFold(s, c, 1, 1.2), 0.5, Seconds() - t0);
		const double t1 = Seconds();
		s.resolution = extended ? 30 : 20;
		const CaseResult corner = RunSelfFold(s, c, 0, extended ? 2.0 : 1.0);
		Row(extended ? "corner-first on a sphere, 31 x 31" : "corner-first on a sphere, 21 x 21", "exact crossing test", corner, 0.5, Seconds() - t1);
	}
}

// The self-collision evidence cases over the built-in records (ClothSolver.cpp SelfSpecs).
void SelfEvidenceFamily()
{
	std::printf("\nSelf-collision evidence over the built-in records (default contact settings):\n");
	double worst[4] = {0, 0, 0, 0};
	for (const auto& m : BuiltInMaterials())
		for (Scheme sc : {Scheme::BackwardEuler, Scheme::BDF2}) {
			CaseSettings s;
			s.material = m;
			s.scheme = sc;
			ContactSettings c;
			const double mu = c.barrier.selfFriction;
			s.resolution = 6;
			const CaseResult st = RunSelfStack(s, c), sk = RunSelfIncline(s, c, 0.5*std::atan(mu)), sl = RunSelfIncline(s, c, std::atan(mu) + 0.2);
			s.resolution = 10;
			const CaseResult fo = RunSelfFold(s, c, 1, 1.2);
			const double v[4] = {st.error, sk.error, sl.error, fo.error};
			std::printf("  %-20s %-15s stack %.2e  stick %.3e  slide %.3e  fold %.0f (%.0f steps with cloth-cloth pairs)\n", m.name.c_str(),
				SchemeName(sc), v[0], v[1], v[2], v[3], fo.secondary);
			for (int k = 0; k < 4; ++k) worst[k] = std::max(worst[k], v[k]);
			Check(st.ok && sk.ok && sl.ok && fo.ok && fo.secondary > 0, "self-collision evidence cases run for " + m.name);
		}
	std::printf("  largest: stack %.2e  stick %.3e  slide %.3e  fold %.0f (tolerances 1e-8, 1.6e-2, 4.6e-3, 0.5)\n", worst[0], worst[1],
		worst[2], worst[3]);
	Check(worst[0] <= 1e-8 && worst[1] <= 1.6e-2 && worst[2] <= 4.6e-3 && worst[3] < 0.5, "self-collision evidence within the solver's tolerances");
}
// ---------------------------------------------------------------- air drag (m3a.9)

// The drag evidence over the built-in records and the three integrators at the
// solver's default air, the resolution independence of the fall, the swing in air
// against a vacuum, and the held drag's limiter.
void Drag()
{
	std::printf("\nAir drag (still air, C_d %.3f, rho %.4f kg/m^3; the solver's tolerances are 1.25 x the largest)\n",
		StillAirDragCoefficient, StillAirDensity);
	const double t0 = Seconds();
	double worst[3][2] = {{0, 0}, {0, 0}, {0, 0}}, tilt = 0, normalSpeed = 0;
	for (const auto& m : BuiltInMaterials())
		for (int k = 0; k < 3; ++k) {
			CaseSettings s;
			s.material = m;
			s.scheme = static_cast<Scheme>(k);
			s.resolution = 8;
			const CaseResult flat = RunDragFall(s, StillAirDragCoefficient, StillAirDensity, false);
			const CaseResult edge = RunDragFall(s, StillAirDragCoefficient, StillAirDensity, true);
			std::printf("  %-20s %-17s flat %.3e (v %.5f, terminal %.5f m/s)  edge %.3e (v %.5f vs %.5f)\n", m.name.c_str(),
				SchemeName(s.scheme), flat.error, flat.measured, flat.reference, edge.error, edge.measured, edge.reference);
			Check(flat.ok && edge.ok, "drag evidence cases run for " + m.name, flat.failure + edge.failure);
			worst[k][0] = std::max(worst[k][0], flat.error);
			worst[k][1] = std::max(worst[k][1], edge.error);
			tilt = std::max(tilt, flat.secondary);
			normalSpeed = std::max(normalSpeed, edge.secondary);
		}
	for (int k = 0; k < 3; ++k)
		std::printf("  largest %-17s flat %.3e  edge %.3e\n", SchemeName(static_cast<Scheme>(k)), worst[k][0], worst[k][1]);
	std::printf("  largest broadside normal tilt %.2e rad, edge-on normal speed %.2e m/s\n", tilt, normalSpeed);
	// The solver's tolerances (ClothSolver.cpp DragSpecs), by integrator.  Observed (m3a.9, five records):
	// flat 2.761e-9, 5.568e-10, 2.062e-11 (the terminal state, exact up to the Newton tolerance: the
	// tolerance 1e-8 is a solver-tolerance level); edge 1.016e-4, 6.209e-7, 3.527e-9 (the same for every
	// record: the mass damping's discretisation; 1.25 x, rounded up).
	const double flatTol[3] = {1e-8, 1e-8, 1e-8}, edgeTol[3] = {1.3e-4, 7.8e-7, 4.5e-9};
	for (int k = 0; k < 3; ++k)
		Check(worst[k][0] <= flatTol[k] && worst[k][1] <= edgeTol[k], std::string("drag evidence within the solver's tolerances, ") +
			SchemeName(static_cast<Scheme>(k)));
	// A flat sheet stays flat (the drag's area is lumped like the mass) and an edge-on one has no normal motion.
	Check(tilt < 1e-6, "a sheet falling broadside stays flat", std::to_string(tilt));
	Check(normalSpeed < 1e-9, "a sheet falling edge-on has no normal velocity", std::to_string(normalSpeed));

	// Other air: the terminal state stays at the Newton tolerance (observed up to 1.2e-9).
	for (double cd : {0.3, 0.6, 2.0})
		for (const char* name : {"silk-lightweight", "denim-twill"}) {
			CaseSettings s;
			FindMaterial(name, s.material);
			s.resolution = 8;
			const CaseResult flat = RunDragFall(s, cd, StillAirDensity, false);
			std::printf("  C_d %.1f %-18s bdf2 flat %.3e (terminal %.4f m/s)\n", cd, name, flat.error, flat.reference);
			Check(flat.ok && flat.error <= 1e-8, std::string("the terminal state at other air, ") + name, std::to_string(flat.error));
		}
	// The fall does not depend on the mesh.
	{
		CaseSettings s;
		s.material = Cotton();
		double lo = 1e300, hi = -1e300;
		for (int n : {4, 8, 16}) {
			s.resolution = n;
			const CaseResult r = RunDragFall(s, StillAirDragCoefficient, StillAirDensity, false);
			lo = std::min(lo, r.measured); hi = std::max(hi, r.measured);
		}
		std::printf("  broadside terminal v at 4/8/16 cells: spread %.2e m/s\n", hi - lo);
		Check(hi - lo < 1e-6*hi, "the broadside fall does not depend on the mesh", std::to_string(hi - lo));
	}

	// A sheet hinged along an edge and released level swings like a board in a vacuum and
	// falls, overshoots a little and settles in air.  Observed (m3a.9): first swing past
	// vertical in air 10.3-20.8 degrees, in a vacuum 72.7-78.5; second / first in air at most
	// 0.54 (a vacuum 0.79-0.81).  Gates: 1.25 x the largest in air, the smallest in a vacuum / 1.25.
	std::printf("  hinged sheet released level, 0.5 m, 10 cells, 2 s (angles past vertical, degrees):\n");
	double airFirst = 0, vacuumFirst = 1e300, airRatio = 0;
	for (const char* name : {"silk-lightweight", "silk-charmeuse", "cotton-plain-weave"})
		for (Scheme sc : {Scheme::BDF2, Scheme::BackwardEuler}) {
			CaseSettings s;
			FindMaterial(name, s.material);
			s.scheme = sc;
			s.resolution = 10;
			const CaseResult air = RunDragSwing(s, StillAirDragCoefficient, StillAirDensity, 2.0);
			const CaseResult vac = RunDragSwing(s, 0, StillAirDensity, 2.0);
			std::printf("    %-20s %-15s air %6.2f, %6.2f  vacuum %6.2f, %6.2f\n", name, SchemeName(sc), air.measured, air.secondary,
				vac.measured, vac.secondary);
			Check(air.ok && vac.ok, std::string("swing runs for ") + name, air.failure + vac.failure);
			airFirst = std::max(airFirst, air.measured);
			vacuumFirst = std::min(vacuumFirst, vac.measured);
			if (air.measured > 0) airRatio = std::max(airRatio, air.secondary/air.measured);
		}
	std::printf("  largest first swing in air %.2f deg, smallest in a vacuum %.2f deg; largest second / first in air %.2f\n",
		airFirst, vacuumFirst, airRatio);
	Check(airFirst < 26 && vacuumFirst > 58, "air damps the swing of a hinged sheet");
	Check(airRatio < 0.68, "in air the swing decays");

	// The held drag never reverses the motion: a light sheet thrown broadside at 30 m/s and
	// stepped at 1/30 s (h k |v| = 9 without the limit) stops without overshooting.
	{
		Material silk;
		FindMaterial("silk-lightweight", silk);
		SheetSpec spec;
		spec.sizeU = spec.sizeV = 0.5; spec.verticesU = spec.verticesV = 5;
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 0, 1}};
		ModelConfig config;
		config.material = silk;
		config.gravity = {{0, 0, 0}};
		config.dragCoefficient = StillAirDragCoefficient;
		config.airDensity = StillAirDensity;
		config.damping = false;
		ClothSystem system;
		std::string error;
		Sheet sheet;
		Check(BuildSheet(spec, silk, sheet, error) && system.Initialize(sheet, config, error), "thrown sheet builds", error);
		for (std::uint32_t q = 0; q < system.Vertices(); ++q) system.v[3*static_cast<std::size_t>(q) + 1] = 30;
		NewtonOptions newton;
		StepStats stats;
		double previous = 30, lowest = 30;
		bool monotone = true;
		for (int k = 0; k < 10; ++k) {
			Check(system.Step(1.0/30, Scheme::BackwardEuler, newton, stats, error), "thrown sheet steps", error);
			double vy = 0;
			for (std::uint32_t q = 0; q < system.Vertices(); ++q) vy += system.v[3*static_cast<std::size_t>(q) + 1]/system.Vertices();
			monotone = monotone && vy <= previous + 1e-9;
			lowest = std::min(lowest, vy);
			previous = vy;
		}
		std::printf("  thrown broadside at 30 m/s, h = 1/30 s: after 10 steps %.4f m/s, lowest %.4f\n", previous, lowest);
		Check(monotone && lowest >= -1e-9 && previous < 30, "the held drag stops a fast sheet without reversing it");
	}
	std::printf("  air drag: %.1f s\n", Seconds() - t0);
}
} // namespace

// The library's cloth sources compile with strict IEEE arithmetic (no contraction, no reassociation) and
// this file with fast-math: the reference's products and quotients go through volatile temporaries, so
// each is rounded on its own as in the library (no fused multiply-subtract, no reciprocal).
#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control(precise, on, push)
#endif
double StrictProduct(double a, double b) { volatile double p = a*b; return p; }
double StrictQuotient(double a, double b) { volatile double q = a/b; return q; }
#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control(pop)
#endif

// The banded factor's blocked loops (two columns and four rows per pass in Factor, four rows in Solve's
// forward sweep) against the textbook loops (one column and one row at a time, each sum over k ascending):
// both form every entry as the same serial sum, so the solutions agree bit for bit.  Block half-bandwidths
// 0-4 and 9 (scalar 2, 5, 8, 11, 14, 29), block counts that are odd, even, below and above the band and not
// multiples of the four-row blocks, in the identity and the reversed order.
void BandedBlocks()
{
	std::printf("banded Cholesky: blocked loops against the one-row-at-a-time reference\n");
	std::mt19937_64 rng(20261202);
	std::uniform_real_distribution<double> jitter(-1, 1);
	int cases = 0, mismatches = 0;
	for (std::uint32_t band : {0u, 1u, 2u, 3u, 4u, 9u})
		for (std::uint32_t nb : {1u, 2u, 3u, 5u, 6u, 7u, 11u, 13u, 31u})
			for (int reversed = 0; reversed < 2; ++reversed) {
				std::vector<std::pair<std::uint32_t,std::uint32_t>> pairs;
				for (std::uint32_t i = 0; i < nb; ++i)
					for (std::uint32_t j = i + 1; j < nb && j <= i + band; ++j) pairs.emplace_back(i, j);
				BlockMatrix a;
				a.Build(nb, pairs);
				// A symmetric, diagonally dominant matrix: random blocks, their transposes, a heavy diagonal.
				const std::size_t n = 3*std::size_t(nb);
				std::vector<double> dense(n*n, 0.0);
				for (std::uint32_t i = 0; i < nb; ++i)
					for (std::uint32_t j = i; j < nb && j <= i + band; ++j)
						for (int r = 0; r < 3; ++r)
							for (int c = 0; c < 3; ++c) {
								const std::size_t gi = 3*std::size_t(i) + std::size_t(r), gj = 3*std::size_t(j) + std::size_t(c);
								if (i == j && c < r) continue;
								double v = jitter(rng);
								if (gi == gj) v = 4.0*double(3*band + 3) + v;
								dense[gi*n + gj] = dense[gj*n + gi] = v;
							}
				for (std::uint32_t i = 0; i < nb; ++i)
					for (std::uint32_t j = 0; j < nb; ++j) {
						if ((i > j ? i - j : j - i) > band) continue;
						double* b = a.Block(a.Slot(i, j));
						for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c)
							b[3*r + c] = dense[(3*std::size_t(i) + std::size_t(r))*n + 3*std::size_t(j) + std::size_t(c)];
					}
				std::vector<std::uint32_t> order(nb);
				for (std::uint32_t k = 0; k < nb; ++k) order[k] = reversed ? nb - 1 - k : k;
				std::vector<double> rhs(n), x;
				for (double& v : rhs) v = jitter(rng);
				BandedCholesky factor;
				const bool ok = factor.Factor(a, order);
				if (ok) factor.Solve(rhs, x);
				// The reference: the permuted matrix's band, factored and solved one entry at a time.
				std::vector<std::uint32_t> position(nb);
				for (std::uint32_t k = 0; k < nb; ++k) position[order[k]] = k;
				const std::size_t bw = BandedCholesky::Bandwidth(a, order);
				auto first = [&](std::size_t i) { return i > bw ? i - bw : std::size_t(0); };
				std::vector<double> L(n*n, 0.0), y(n), z(n);
				auto P = [&](std::size_t g) { return 3*std::size_t(position[g/3]) + g%3; };
				for (std::size_t gi = 0; gi < n; ++gi)
					for (std::size_t gj = 0; gj < n; ++gj)
						if (P(gj) <= P(gi) && P(gi) - P(gj) <= bw) L[P(gi)*n + P(gj)] = dense[gi*n + gj];
				bool refOk = true;
				for (std::size_t c = 0; c < n && refOk; ++c) {
					double s = L[c*n + c];
					for (std::size_t k = first(c); k < c; ++k) { const double l = L[c*n + k]; s -= StrictProduct(l, l); }
					if (!(s > 0)) { refOk = false; break; }
					L[c*n + c] = std::sqrt(s);
					for (std::size_t i = c + 1; i <= std::min(n - 1, c + bw); ++i) {
						double t = L[i*n + c];
						for (std::size_t k = std::max(first(c), first(i)); k < c; ++k) t -= StrictProduct(L[i*n + k], L[c*n + k]);
						L[i*n + c] = StrictQuotient(t, L[c*n + c]);
					}
				}
				for (std::size_t g = 0; g < n; ++g) y[P(g)] = rhs[g];
				for (std::size_t i = 0; i < n; ++i) {
					double s = y[i];
					for (std::size_t k = first(i); k < i; ++k) s -= StrictProduct(L[i*n + k], y[k]);
					y[i] = StrictQuotient(s, L[i*n + i]);
				}
				for (std::size_t i = n; i-- > 0;) {
					double s = y[i];
					for (std::size_t k = i + 1; k <= std::min(n - 1, i + bw); ++k) s -= StrictProduct(L[k*n + i], y[k]);
					y[i] = StrictQuotient(s, L[i*n + i]);
				}
				for (std::size_t g = 0; g < n; ++g) z[g] = y[P(g)];
				++cases;
				if (!ok || !refOk || x.size() != n || std::memcmp(x.data(), z.data(), n*sizeof(double)) != 0) {
					++mismatches;
					std::printf("  block band %u, %u blocks%s: %s\n", band, nb, reversed ? " (reversed)" : "",
						!ok || !refOk ? "factor failed" : "solutions differ");
				}
			}
	std::printf("  %d cases, %d mismatches\n", cases, mismatches);
	Check(cases > 0 && mismatches == 0, "the blocked banded factor and solve equal the one-row-at-a-time loops bit for bit");
}

int Run(int argc, char** argv)
{
	const bool extended = (argc == 2 && std::strcmp(argv[1], "--extended") == 0) ||
		(std::getenv("RISE_TEST_EXTENDED") && std::strcmp(std::getenv("RISE_TEST_EXTENDED"), "1") == 0);
	const double t0 = Seconds();
	std::printf("Cloth validation (%s)\n", extended ? "extended" : "fast");
	ElementChecks();
	BandedBlocks();
	References();
	Catenary(extended);
	Cantilever(extended);
	Membrane(extended);
	Plate(extended);
	Energy();
	EvidenceFamily();
	ContactKernels();
	ContactCases(extended);
	ContactEvidenceFamily();
	MovingColliders(extended);
	SelfCollision(extended);
	SelfEvidenceFamily();
	Drag();
	std::printf("\ntotal %.1f s\n", Seconds() - t0);
	if (failures) { std::cerr << failures << " cloth validation check(s) failed\n"; return 1; }
	std::cout << "Cloth validation passed\n";
	return 0;
}

} // namespace Suite_ClothValidationTest

// ============================================================================
//  Sub-suite: ClothAirTest (cloth.shell m3a.11: the inclined-plate air model)
// ============================================================================
namespace Suite_ClothAirTest {
// The plate air model (ClothModel.h AirModel::Plate, the solver's default) against closed forms and
// in-test reference ODEs:
//   kernel      PlateAirPotential's gradient and Hessian against central differences; the Hessian
//               symmetric positive semidefinite, the potential non-negative, the force dissipative in
//               still air; the coefficient laws (Blasius, the mixed law continuous at Re 5e5, Helmbold's
//               limits pi AR / 2 and 2 pi, Sutherland at 288.15 K, the thin aerofoil's loading)
//   held plate  a plate held at angle alpha in a uniform flow: the total force against
//               C_N = C_La sin cos + C_D sin^2 and the skin friction rho A C_f(Re) (U cos)^2 (laminar and
//               turbulent); the lift's centre of pressure at the quarter chord within the bound h / (2 L)
//   added mass  a strip's row sums are pi b^2 rho / 4 per unit span (within the bound of the
//               two-direction combination); its configuration dependence (Lagrange's terms, energy on a
//               spinning sheet) and, at a prop's punch, bounded by rho U^2 / m'' at every resolution (m3a.12)
//   falls       the plate evidence over the records and integrators (terminal states to the Newton
//               tolerance); a 15 g/m^2 sheet edge-on against U_t = (m'' g sqrt(L) / (1.328 rho sqrt(nu)))^(2/3);
//               a stiff sheet's broadside approach against v_t tanh(g_eff t / v_t), g_eff = g M / (M + M_a)
//   pendulum    a stiff panel hanging from a hinge: the small-amplitude period against the rigid
//               pendulum's, with and without the panel's added moment of inertia
//   solver      surface_air declared; still gas through the port equals still air byte for byte; a
//               wind deflects the sheet; checkpoint/restore with the held gas, thread counts and
//               macro steps byte for byte; refusals; parameters, label and evidence


namespace {
using namespace RISE::Simulation;
using namespace RISE::Simulation::Cloth;
using V = RISE::RISECBOR64::Value;
constexpr std::size_t budget = std::size_t(64) << 20;
constexpr double Pi = 3.14159265358979323846;
constexpr double G = 9.81;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

bool Make(const SheetSpec& spec, const ModelConfig& config, ClothSystem& system, std::string& error)
{
	Sheet sheet;
	return BuildSheet(spec, config.material, sheet, error) && system.Initialize(sheet, config, error);
}
ModelConfig PlateAirConfig(const Material& m)
{
	ModelConfig c;
	c.material = m;
	c.airModel = AirModel::Plate;
	c.dragCoefficient = StillAirDragCoefficient;
	c.airDensity = StillAirDensity;
	c.addedMass = 1;
	return c;
}
Material Stiff()
{
	Material m;
	FindMaterial("cotton-plain-weave", m);
	m.name = "cotton (rigid-panel test)";
	m.bendWarp = m.bendWeft = 10;   // a panel: its first flexural frequency far above the motions tested
	m.dampingMass = m.dampingStiffness = 0;
	return m;
}

// ---------------------------------------------------------------- kernel and coefficient laws

void Kernel()
{
	std::mt19937 rng(11);
	std::uniform_real_distribution<double> U(-1, 1), P(0, 1);
	auto unit = [&]() { V3 n{{U(rng), U(rng), U(rng)}}; const double l = std::sqrt(n[0]*n[0] + n[1]*n[1] + n[2]*n[2]); return V3{{n[0]/l, n[1]/l, n[2]/l}}; };
	double worstG = 0, worstH = 0, worstSym = 0, worstPsd = 0, lowestPhi = 0, worstPower = 0;
	for (int trial = 0; trial < 400; ++trial) {
		PlateAir a;
		a.normal = unit();
		const bool still = trial % 4 == 0;
		a.gas = still ? V3{{0, 0, 0}} : V3{{8*U(rng), 8*U(rng), 8*U(rng)}};
		a.lift = 2*P(rng); a.drag = 2*P(rng); a.friction = 2*P(rng);
		a.nuOverL = std::pow(10.0, -7 + 4*P(rng));   // laminar and turbulent at these speeds
		a.cf = trial % 3 == 0 ? 0.02*P(rng) : -1;
		const V3 v{{6*U(rng), 6*U(rng), 6*U(rng)}};
		V3 g;
		double h[9];
		const double phi = PlateAirPotential(a, v, &g, h);
		lowestPhi = std::min(lowestPhi, phi);
		const double e = 1e-6;
		double gs = 0, hs = 0;
		for (int i = 0; i < 9; ++i) hs = std::max(hs, std::fabs(h[i]));
		for (int i = 0; i < 3; ++i) gs = std::max(gs, std::fabs(g[i]));
		for (int i = 0; i < 3; ++i) {
			V3 vp = v, vm = v;
			vp[i] += e; vm[i] -= e;
			V3 gp, gm;
			const double fp = PlateAirPotential(a, vp, &gp, nullptr), fm = PlateAirPotential(a, vm, &gm, nullptr);
			worstG = std::max(worstG, std::fabs((fp - fm)/(2*e) - g[i])/std::max(1.0, gs));
			for (int j = 0; j < 3; ++j) worstH = std::max(worstH, std::fabs((gp[j] - gm[j])/(2*e) - h[3*i + j])/std::max(1.0, hs));
		}
		for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) worstSym = std::max(worstSym, std::fabs(h[3*i + j] - h[3*j + i]));
		for (int k = 0; k < 8; ++k) {
			const V3 x = unit();
			double q = 0;
			for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) q += x[i]*h[3*i + j]*x[j];
			worstPsd = std::min(worstPsd, q/std::max(1.0, hs));
		}
		// In still air the force -dPhi/dv never does positive work.
		if (still) worstPower = std::max(worstPower, -(g[0]*v[0] + g[1]*v[1] + g[2]*v[2]));
	}
	std::printf("  kernel (400 random states): gradient %.1e, Hessian %.1e (central differences, relative), asymmetry %.1e, "
		"smallest x^T H x %.1e, smallest Phi %.1e, largest still-air power %.1e\n", worstG, worstH, worstSym, worstPsd, lowestPhi, worstPower);
	Check(worstG < 1e-6 && worstH < 1e-5, "the plate air potential's gradient and Hessian match central differences");
	Check(worstSym == 0 && worstPsd > -1e-14 && lowestPhi >= 0, "its Hessian is symmetric positive semidefinite and the potential non-negative");
	Check(worstPower <= 0, "the plate air load is dissipative in still air");
	// The laws: Blasius, the mixed law and its continuity, Helmbold's limits, Sutherland, the thin aerofoil.
	const double K = 0.074*std::pow(5e5, 0.8) - 1.328*std::sqrt(5e5);
	const double cl = SkinFrictionCoefficient(1e4), below = SkinFrictionCoefficient(5e5*(1 - 1e-12)), above = SkinFrictionCoefficient(5e5*(1 + 1e-12));
	const double ct = SkinFrictionCoefficient(1e6);
	std::printf("  C_f: Re 1e4 %.6f, 5e5 %.6f / %.6f (K %.2f), 1e6 %.6f\n", cl, below, above, K, ct);
	Check(std::fabs(cl - 1.328e-2) < 1e-15 && std::fabs(below - above) < 1e-9*below &&
		std::fabs(ct - (0.074*std::pow(1e6, -0.2) - K/1e6)) < 1e-15, "skin friction: Blasius, then the mixed law, continuous at Re 5e5");
	const double small = HelmboldLiftSlope(1e-6), large = HelmboldLiftSlope(1e6), pennant = HelmboldLiftSlope(0.38/0.58);
	std::printf("  Helmbold: AR 1e-6 / (pi AR / 2) %.9f, AR 1e6 / (2 pi) %.9f, AR 0.655 %.4f per rad\n", small/(Pi*1e-6/2), large/(2*Pi), pennant);
	Check(std::fabs(small/(Pi*1e-6/2) - 1) < 1e-6 && std::fabs(large/(2*Pi) - 1) < 1e-5, "Helmbold's lift slope: slender-wing and thin-aerofoil limits");
	Check(SutherlandViscosity(StillAirTemperature, 1.789e-5) == 1.789e-5 && SutherlandViscosity(550, 1.789e-5) > 1.789e-5,
		"Sutherland's law is the stated viscosity at 288.15 K and rises with temperature");
	double moment = 0;
	const int N = 200000;
	for (int k = 0; k < N; ++k) {
		const double a = double(k)/N, b = double(k + 1)/N;
		moment += 0.5*(a + b)*(ThinAerofoilLoading(b) - ThinAerofoilLoading(a));
	}
	Check(ThinAerofoilLoading(0) == 0 && std::fabs(ThinAerofoilLoading(1) - 1) < 1e-15 && std::fabs(moment - 0.25) < 1e-6,
		"the thin aerofoil's loading: all of it over the chord, the centre of pressure at the quarter chord", std::to_string(moment));
}

// ---------------------------------------------------------------- held plate and added mass

void HeldPlate()
{
	std::string error;
	Material cotton;
	FindMaterial("cotton-plain-weave", cotton);
	const double Lu = 0.5, Lv = 0.25, rho = StillAirDensity, nu = StillAirViscosity/StillAirDensity;
	const std::uint32_t nu_ = 41, nv_ = 21;
	double worst = 0, worstCp = 0, cpBound = 0;
	for (double deg : {5.0, 20.0, 45.0, 80.0})
		for (double speed : {2.0, 30.0}) {
			const double a = deg*Pi/180;
			SheetSpec spec;
			spec.sizeU = Lu; spec.sizeV = Lv; spec.verticesU = nu_; spec.verticesV = nv_;
			spec.axisU = {{std::cos(a), std::sin(a), 0}}; spec.axisV = {{0, 0, 1}};
			ClothSystem s;
			Check(Make(spec, PlateAirConfig(cotton), s, error), "held plate builds", error);
			s.portAirVelocity.assign(3*std::size_t(s.Vertices()), 0.0);
			for (std::uint32_t q = 0; q < s.Vertices(); ++q) s.portAirVelocity[3*std::size_t(q)] = speed;
			const std::vector<double> rest(s.x.size(), 0.0);
			std::vector<double> f;
			s.PlateAirForce(s.x, rest, rest, f);
			double F[3] = {0, 0, 0};
			for (std::uint32_t q = 0; q < s.Vertices(); ++q) for (int c = 0; c < 3; ++c) F[c] += f[3*std::size_t(q) + c];
			// n = axis_u x axis_v (the sheet's counter-clockwise normal); the flow x has w = U sin(a) along it and
			// U cos(a) along axis_u; the chord along the flow is L_u, the aspect ratio L_v / L_u.
			const double n[3] = {std::sin(a), -std::cos(a), 0}, t[3] = {std::cos(a), std::sin(a), 0};
			const double area = Lu*Lv, cla = HelmboldLiftSlope(Lv/Lu), ut = speed*std::cos(a);
			const double normal = 0.5*rho*speed*speed*area*(cla*std::sin(a)*std::cos(a) + StillAirDragCoefficient*std::sin(a)*std::sin(a));
			const double friction = rho*area*SkinFrictionCoefficient(ut*Lu/nu)*ut*ut;
			double err = 0, mag = 0;
			for (int c = 0; c < 3; ++c) { const double e = normal*n[c] + friction*t[c]; err += (F[c] - e)*(F[c] - e); mag += e*e; }
			worst = std::max(worst, std::sqrt(err/mag));
			// The lift's centre of pressure along the chord from the leading edge (u = 0: the flow runs toward +u).
			std::vector<PlateAir> air;
			std::vector<double> addedMass;
			s.PlateAirTerms(s.x, rest, air, addedMass);
			double l = 0, lm = 0;
			for (std::uint32_t q = 0; q < s.Vertices(); ++q) { l += air[q].lift; lm += air[q].lift*s.GetSheet().materialU[q]; }
			const double cp = lm/l/Lu;
			worstCp = std::max(worstCp, std::fabs(cp - 0.25));
			cpBound = 0.5*s.GetSheet().hu/Lu;
			std::printf("  held plate alpha %4.0f deg, U %4.1f m/s (Re %.2g): force (%.5f, %.5f, %.5f) N vs C_N %.4f, C_f %.5f: "
				"relative error %.1e; lift centre at %.4f chord\n", deg, speed, ut*Lu/nu, F[0], F[1], F[2],
				cla*std::sin(a)*std::cos(a) + StillAirDragCoefficient*std::sin(a)*std::sin(a), SkinFrictionCoefficient(ut*Lu/nu),
				std::sqrt(err/mag), cp);
		}
	Check(worst < 1e-10, "a held plate's total air force is the implemented C_N(alpha) and skin friction", std::to_string(worst));
	// The plate model acts only with air and outside the linear model a partner's copy of the cloth integrates
	// (which keeps m3a.10's explicit still-air drag).
	{
		SheetSpec spec;
		spec.sizeU = spec.sizeV = 0.2; spec.verticesU = spec.verticesV = 5;
		ClothSystem s, vacuum;
		ModelConfig none = PlateAirConfig(cotton);
		none.dragCoefficient = 0;
		Check(Make(spec, PlateAirConfig(cotton), s, error) && Make(spec, none, vacuum, error), "linear-model systems build", error);
		const bool before = s.PlateAirActive();
		s.BeginLinear();
		const bool inside = s.PlateAirActive();
		s.EndLinear();
		Check(before && !inside && s.PlateAirActive() && !vacuum.PlateAirActive(),
			"the plate air acts outside the linear model only, and not in a vacuum");
	}
	Check(worstCp <= cpBound, "the lift's centre of pressure is at the quarter chord within h / (2 L)", std::to_string(worstCp));

	// The added-mass estimate: a strip's middle row carries a 2-D strip's pi b^2 rho / 4 per unit span, less at most
	// the two-direction combination's 1 - 1 / sqrt(1 + (a_u / a_v)^2) (a_u <= b, a_v >= 2 sqrt(v (L_v - v)) - h_v).
	{
		const double b = 0.1, Lv2 = 1.6;
		SheetSpec spec;
		spec.sizeU = b; spec.sizeV = Lv2; spec.verticesU = 11; spec.verticesV = 161;
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 0, 1}};
		ClothSystem s;
		Check(Make(spec, PlateAirConfig(cotton), s, error), "strip builds", error);
		const std::vector<double> rest(s.x.size(), 0.0);
		std::vector<PlateAir> air;
		std::vector<double> ma;
		s.PlateAirTerms(s.x, rest, air, ma);
		double row = 0;
		for (std::uint32_t i = 0; i < 11; ++i) row += ma[s.GetSheet().Index(i, 80)];
		const double perSpan = row/s.GetSheet().hv, strip = Pi*b*b*rho/4;
		const double av = 2*std::sqrt(0.8*0.8) - s.GetSheet().hv, bound = 1 - 1/std::sqrt(1 + (b/av)*(b/av));
		std::printf("  strip 0.1 x 1.6 m: middle row's added mass per unit span %.6e kg/m vs pi b^2 rho / 4 = %.6e (bound %.1e)\n",
			perSpan, strip, bound);
		Check(perSpan <= strip*(1 + 1e-12) && perSpan >= strip*(1 - bound), "a strip's added mass is the 2-D strip's per unit span");
		// The square (for the record; no tolerance: the literature values for plates are from memory, unverified).
		SheetSpec sq;
		sq.sizeU = sq.sizeV = 1; sq.verticesU = sq.verticesV = 41; sq.axisU = {{1, 0, 0}}; sq.axisV = {{0, 0, 1}};
		ClothSystem ss;
		Check(Make(sq, PlateAirConfig(cotton), ss, error), "square builds", error);
		const std::vector<double> r2(ss.x.size(), 0.0);
		ss.PlateAirTerms(ss.x, r2, air, ma);
		double total = 0;
		for (double m : ma) total += m;
		std::printf("  1 m square: added mass %.4f rho m^3 (a disc of the same area: 8/3 rho a^3 = %.4f rho m^3)\n", total/rho,
			8.0/3*std::pow(1/std::sqrt(Pi), 3));
	}
}

// ---------------------------------------------------------------- falls

double MeanVy(const ClothSystem& s, const std::vector<double>& v)
{
	double m = 0, p = 0;
	for (std::uint32_t q = 0; q < s.Vertices(); ++q) { m += s.GetSheet().mass[q]; p += s.GetSheet().mass[q]*v[3*std::size_t(q) + 1]; }
	return p/m;
}

void Falls()
{
	std::string error;
	const double t0 = Seconds();
	double worst[3][2] = {{0, 0}, {0, 0}, {0, 0}}, normalSpeed = 0;
	for (const auto& m : BuiltInMaterials())
		for (int k = 0; k < 3; ++k) {
			CaseSettings s;
			s.material = m;
			s.scheme = static_cast<Scheme>(k);
			s.resolution = 8;
			const AirSettings air;
			const CaseResult flat = RunPlateFall(s, air, false), edge = RunPlateFall(s, air, true);
			std::printf("  %-20s %-17s flat %.3e (v %.5f, terminal %.5f m/s)  edge %.3e (v %.4f vs %.4f m/s)\n", m.name.c_str(),
				SchemeName(s.scheme), flat.error, flat.measured, flat.reference, edge.error, edge.measured, edge.reference);
			Check(flat.ok && edge.ok, "plate cases run for " + m.name, flat.failure + edge.failure);
			worst[k][0] = std::max(worst[k][0], flat.error);
			worst[k][1] = std::max(worst[k][1], edge.error);
			normalSpeed = std::max(normalSpeed, edge.secondary);
		}
	for (int k = 0; k < 3; ++k)
		Check(worst[k][0] <= 1e-8 && worst[k][1] <= 1e-8, std::string("plate evidence within the solver's tolerances (1e-8), ") +
			SchemeName(static_cast<Scheme>(k)), std::to_string(worst[k][0]) + " " + std::to_string(worst[k][1]));
	Check(normalSpeed < 1e-9, "a sheet falling edge-on stays edge-on", std::to_string(normalSpeed));
	// 15 g/m^2 without mass damping: the laminar closed form.
	{
		CaseSettings s;
		FindMaterial("silk-lightweight", s.material);
		s.material.density = 0.015;
		s.material.dampingMass = 0;
		s.resolution = 8;
		const AirSettings air;
		const double nu = air.viscosity/air.density;
		auto closed = [&](double L) { return std::pow(0.015*G*std::sqrt(L)/(1.328*air.density*std::sqrt(nu)), 2.0/3); };
		const double ref = closed(0.5), solved = EdgeOnTerminalSpeed(0.015, 0, 0.5, air);
		const CaseResult r = RunPlateFall(s, air, true);
		std::printf("  15 g/m^2 edge-on: U_t %.6f m/s (closed form %.6f, Re %.3g; at L = 0.58 m %.3f m/s), the cloth %.6f\n",
			solved, ref, ref*0.5/nu, closed(0.58), r.measured);
		Check(ref*0.5/nu < FrictionTransitionReynolds && std::fabs(solved - ref) < 1e-9*ref && r.ok &&
			std::fabs(r.measured - ref) < 1e-8*ref, "a light sheet falls edge-on at the Blasius closed form", r.failure);
	}
	// The broadside approach of a stiff sheet with its added mass: v_t tanh(g_eff t / v_t) (no mass damping).
	{
		SheetSpec spec;
		spec.sizeU = spec.sizeV = 0.5; spec.verticesU = spec.verticesV = 9;
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 0, 1}};
		ModelConfig c = PlateAirConfig(Stiff());
		c.gravity = {{0, -G, 0}};
		c.damping = false;
		ClothSystem s;
		Check(Make(spec, c, s, error), "falling panel builds", error);
		std::vector<PlateAir> air;
		std::vector<double> ma;
		s.PlateAirTerms(s.x, s.v, air, ma);
		double M = 0, Ma = 0;
		for (std::uint32_t q = 0; q < s.Vertices(); ++q) { M += s.GetSheet().mass[q]; Ma += ma[q]; }
		const double vt = std::sqrt(2*M*G/(c.airDensity*c.dragCoefficient*0.25)), gEff = G*M/(M + Ma);
		const double h = 1.0/480, T = 3*vt/gEff;
		NewtonOptions newton;
		newton.tolerance = 1e-9*G;
		StepStats stats;
		double err = 0;
		const int steps = static_cast<int>(std::lround(T/h));
		for (int k = 1; k <= steps; ++k) {
			Check(s.Step(h, Scheme::BDF2, newton, stats, error), "falling panel steps", error);
			const double t = k*h, ref = vt*std::tanh(gEff*t/vt);
			err = std::max(err, std::fabs(-MeanVy(s, s.v) - ref)/vt);
		}
		std::printf("  stiff 0.5 m panel broadside, added mass %.4f kg on %.4f kg (g_eff %.3f m/s^2, v_t %.4f m/s): largest |v - v_t tanh| / v_t "
			"%.2e over %.2f s (BDF2, h = 1/480 s)\n", Ma, M, gEff, vt, err, T);
		Check(err < 2e-3, "the broadside approach follows v_t tanh(g_eff t / v_t) with the added mass", std::to_string(err));
	}
	std::printf("  falls: %.1f s\n", Seconds() - t0);
}

// ---------------------------------------------------------------- the added mass's configuration dependence

// The air's kinetic energy T_a = sum 1/2 m_a (n_q(x) . v_q)^2 with the model's added masses and their normals
// (m3a.12: the added mass m_a,q c_q along the normal of q's patch, both of the configuration).
double AirKinetic(const ClothSystem& s, const std::vector<double>& x, const std::vector<double>& v)
{
	std::vector<PlateAir> air;
	std::vector<double> ma;
	s.PlateAirTerms(x, v, air, ma);
	double t = 0;
	for (std::uint32_t q = 0; q < s.Vertices(); ++q) {
		const std::size_t k = 3*std::size_t(q);
		const V3& n = air[q].massNormal;
		const double w = n[0]*v[k] + n[1]*v[k + 1] + n[2]*v[k + 2];
		t += 0.5*ma[q]*w*w;
	}
	return t;
}

// AddedMassForce against central differences of Lagrange's terms, dT_a/dx - (dM/dt) v; and a free sheet
// spinning about an in-plane axis (no gravity, no damping, negligible drag, implicit midpoint) keeps
// H = sum 1/2 (m v^2 + m_a (n . v)^2) + E_elastic: the drift is first order in the step (the force is explicit)
// and small, where without it the frozen added mass alone would create or destroy energy as the normals turn.
void AddedMassDynamics()
{
	std::string error;
	SheetSpec spec;
	spec.sizeU = spec.sizeV = 0.4; spec.verticesU = spec.verticesV = 7;
	spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 0, 1}};
	Material cotton;
	FindMaterial("cotton-plain-weave", cotton);
	ModelConfig c = PlateAirConfig(cotton);
	c.gravity = {{0, 0, 0}};
	c.damping = false;
	c.dragCoefficient = 1e-12; c.liftSlope = 0; c.skinFriction = 0;   // the air's inertia alone
	ClothSystem s;
	Check(Make(spec, c, s, error), "spinning sheet builds", error);
	std::mt19937 rng(5);
	std::uniform_real_distribution<double> U(-1, 1);
	std::vector<double> x = s.x, v(s.x.size());
	for (auto& c0 : x) c0 += 0.02*U(rng);   // a crumpled state
	for (auto& c0 : v) c0 = U(rng);
	std::vector<PlateAir> air;
	std::vector<double> ma, g;
	s.PlateAirTerms(x, v, air, ma);
	s.AddedMassForce(x, v, g);
	double worst = 0, scale = 0;
	const double e = 1e-6;
	for (std::size_t k = 0; k < x.size(); ++k) {
		std::vector<double> xp = x, xm = x;
		xp[k] += e; xm[k] -= e;
		const double dT = (AirKinetic(s, xp, v) - AirKinetic(s, xm, v))/(2*e);
		scale = std::max(scale, std::fabs(dT));
		g[k] -= dT;   // what remains is -(dM/dt) v
	}
	{
		std::vector<double> xp = x, xm = x;
		for (std::size_t k = 0; k < x.size(); ++k) { xp[k] += e*v[k]; xm[k] -= e*v[k]; }
		std::vector<PlateAir> ap, am;
		std::vector<double> mp, mm;
		s.PlateAirTerms(xp, v, ap, mp);
		s.PlateAirTerms(xm, v, am, mm);
		for (std::uint32_t q = 0; q < s.Vertices(); ++q) {
			const std::size_t k = 3*std::size_t(q);
			const V3 &np = ap[q].massNormal, &nm = am[q].massNormal;
			const double wp = np[0]*v[k] + np[1]*v[k + 1] + np[2]*v[k + 2];
			const double wm = nm[0]*v[k] + nm[1]*v[k + 1] + nm[2]*v[k + 2];
			for (int r = 0; r < 3; ++r) {
				const double mdot = (mp[q]*wp*np[r] - mm[q]*wm*nm[r])/(2*e);
				worst = std::max(worst, std::fabs(g[k + r] + mdot));
				scale = std::max(scale, std::fabs(mdot));
			}
		}
	}
	std::printf("  added mass's Lagrange terms vs central differences: largest error %.1e (scale %.2e N)\n", worst, scale);
	Check(worst < 1e-6*scale, "AddedMassForce is dT_a/dx - (dM/dt) v", std::to_string(worst/scale));
	// The spinning sheet: rotation about the u axis through the centre at 4 rad/s plus a small random field.
	double drift[2] = {0, 0};
	for (int level = 0; level < 2; ++level) {
		ClothSystem sp;
		Check(Make(spec, c, sp, error), "spinning sheet builds", error);
		for (std::uint32_t q = 0; q < sp.Vertices(); ++q) {
			const std::size_t k = 3*std::size_t(q);
			const double z = sp.x[k + 2] - 0.2;
			sp.v[k + 1] = 4*z + 0.05*U(rng);
			sp.v[k + 2] = 0.05*U(rng);
		}
		auto energy = [&]() {
			double h = sp.ElasticEnergy(sp.x) + AirKinetic(sp, sp.x, sp.v);
			for (std::uint32_t q = 0; q < sp.Vertices(); ++q) {
				const std::size_t k = 3*std::size_t(q);
				h += 0.5*sp.GetSheet().mass[q]*(sp.v[k]*sp.v[k] + sp.v[k + 1]*sp.v[k + 1] + sp.v[k + 2]*sp.v[k + 2]);
			}
			return h;
		};
		const double h0 = energy(), dt = level == 0 ? 1.0/480 : 1.0/960;
		NewtonOptions newton;
		newton.tolerance = 1e-10;
		StepStats stats;
		double far = 0;
		for (int k = 1; k*dt <= 1.0 + 1e-12; ++k) {
			Check(sp.Step(dt, Scheme::ImplicitMidpoint, newton, stats, error), "spinning sheet steps", error);
			far = std::max(far, std::fabs(energy()/h0 - 1));
		}
		drift[level] = far;
	}
	std::printf("  spinning sheet with its added mass, 1 s, implicit midpoint: largest |H/H0 - 1| %.2e (h 1/480 s), %.2e (h 1/960 s)\n",
		drift[0], drift[1]);
	Check(drift[0] < 1e-2 && drift[1] < 0.6*drift[0], "the air's inertia exchanges energy with the sheet without creating it (first-order drift)");
}

// The added mass's configuration dependence at a prop's punch (m3a.12; conjurer's silk under m3a.11): a disc
// (radius 0.1 m) of a flat 1 m silk sheet moving broadside at U = 4 m/s, the rest still, at three resolutions.
// The explicit correction AddedMassForce turns with the patch's normal, whose rate is set by the patch, not
// the cell: its largest acceleration stays at the scale rho U^2 / m'' and converges under refinement.  m3a.11
// turned each vertex's own normal at the cell's rate, 1.2e3 / 1.9e3 / 3.9e3 m/s^2 here (9 to 28 times rho U^2 / m'',
// doubling with each refinement), and explicit over the step it diverged where a prop dented the canopy
// (accelerations of 1e6 m/s^2 and vertices at 23 m/s within 0.06 s, until the contact stages stalled).
void AddedMassRefinement()
{
	std::string error;
	Material silk;
	FindMaterial("silk-charmeuse", silk);
	const double U = 4, scale = StillAirDensity*U*U/silk.density;
	double worst[3] = {0, 0, 0};
	const std::uint32_t sizes[3] = {21, 41, 81};
	for (int level = 0; level < 3; ++level) {
		SheetSpec spec;
		spec.sizeU = spec.sizeV = 1; spec.verticesU = spec.verticesV = sizes[level];
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, 0, 1}}; spec.origin = {{-0.5, 1.0, -0.5}};
		ClothSystem s;
		Check(Make(spec, PlateAirConfig(silk), s, error), "punched sheet builds", error);
		std::vector<double> v(s.x.size(), 0.0), g;
		for (std::uint32_t q = 0; q < s.Vertices(); ++q) {
			const std::size_t k = 3*std::size_t(q);
			const double dx = s.x[k] - 0.38, dz = s.x[k + 2] + 0.2;
			if (dx*dx + dz*dz < 0.1*0.1) v[k + 1] = U;
		}
		s.AddedMassForce(s.x, v, g);
		for (std::uint32_t q = 0; q < s.Vertices(); ++q) {
			const std::size_t k = 3*std::size_t(q);
			worst[level] = std::max(worst[level], std::sqrt(g[k]*g[k] + g[k + 1]*g[k + 1] + g[k + 2]*g[k + 2])/s.GetSheet().mass[q]);
		}
	}
	std::printf("  punched disc at 4 m/s: largest added-mass correction %.3e / %.3e / %.3e m/s^2 at 21 / 41 / 81 vertices a side "
		"(rho U^2 / m'' = %.3e)\n", worst[0], worst[1], worst[2], scale);
	Check(std::max(worst[0], std::max(worst[1], worst[2])) <= 2*scale && worst[2] <= 1.25*worst[1],
		"the added mass's correction at a punch is bounded by rho U^2 / m'' and does not grow with the resolution",
		std::to_string(worst[0]) + " " + std::to_string(worst[1]) + " " + std::to_string(worst[2]));
}

// ---------------------------------------------------------------- pendulum

// A stiff 0.3 x 0.4 m panel hanging from a hinge along its top edge, started swinging broadside at a small
// angular velocity (about 0.02 rad amplitude) in still air with negligible drag: the period against the rigid
// pendulum's 2 pi sqrt(sum (m + m_a) s^2 / (g sum m s)) (s the depth below the hinge; m_a the vertices'
// added masses along the frozen normal), with and without the added mass.
void Pendulum()
{
	std::string error;
	for (double added : {0.0, 1.0}) {
		SheetSpec spec;
		spec.sizeU = 0.3; spec.sizeV = 0.4; spec.verticesU = 7; spec.verticesV = 9;
		spec.axisU = {{1, 0, 0}}; spec.axisV = {{0, -1, 0}};
		ModelConfig c = PlateAirConfig(Stiff());
		c.dragCoefficient = 1e-6;   // the air model on, its drag negligible
		c.addedMass = added;
		c.damping = false;
		PinGroup hinge;
		for (std::uint32_t i = 0; i < spec.verticesU; ++i) hinge.vertices.push_back(i);
		c.pins.push_back(hinge);
		ClothSystem s;
		Check(Make(spec, c, s, error), "pendulum builds", error);
		std::vector<PlateAir> air;
		std::vector<double> ma;
		s.PlateAirTerms(s.x, s.v, air, ma);
		double num = 0, den = 0;
		for (std::uint32_t q = 0; q < s.Vertices(); ++q) {
			if (s.Fixed(q)) continue;
			const double depth = s.GetSheet().materialV[q], m = s.GetSheet().mass[q];
			num += G*m*depth;
			den += (m + ma[q])*depth*depth;
		}
		const double omega = std::sqrt(num/den), period = 2*Pi/omega;
		const double w0 = 0.02*omega;
		for (std::uint32_t q = 0; q < s.Vertices(); ++q) if (!s.Fixed(q)) s.v[3*std::size_t(q) + 2] = w0*s.GetSheet().materialV[q];
		const double h = 1.0/480;
		NewtonOptions newton;
		newton.tolerance = 1e-9*G;
		StepStats stats;
		std::vector<double> crossings;
		auto tipZ = [&]() { double z = 0; for (std::uint32_t i = 0; i < spec.verticesU; ++i) z += s.x[3*std::size_t(s.GetSheet().Index(i, spec.verticesV - 1)) + 2]; return z; };
		double last = tipZ();
		const int steps = static_cast<int>(std::lround(4.6*period/h));
		for (int k = 1; k <= steps; ++k) {
			Check(s.Step(h, Scheme::ImplicitMidpoint, newton, stats, error), "pendulum steps", error);
			const double z = tipZ();
			if (last > 0 && z <= 0) crossings.push_back((k - 1)*h + h*last/(last - z));   // downward through the hanging line
			last = z;
		}
		const double measured = crossings.size() >= 2 ? (crossings.back() - crossings.front())/double(crossings.size() - 1) : 0;
		std::printf("  hanging panel, added mass x%.0f: period %.6f s vs the rigid pendulum %.6f s (relative %.2e, %zu crossings)\n",
			added, measured, period, std::fabs(measured/period - 1), crossings.size());
		// Tolerance: the amplitude (theta^2 / 16 = 2.5e-5), implicit midpoint's phase error ((omega h)^2 / 12, below 1e-5) and
		// the panel's flexibility and its stretch under its weight (both below 1e-3 at B = 10 N m), so 2e-3.
		Check(crossings.size() >= 4 && std::fabs(measured/period - 1) < 2e-3, std::string("the hanging panel's period with added mass x") +
			std::to_string(int(added)), std::to_string(measured) + " vs " + std::to_string(period));
	}
}

// ---------------------------------------------------------------- the solver: surface_air

V Map(V::Members m) { return V::MapValue(m); }
V::Members Small()
{
	return {{"vertices_u", V::Unsigned(9)}, {"vertices_v", V::Unsigned(9)}, {"size_u", V::Float(0.4)}, {"size_v", V::Float(0.4)},
		{"frames", V::Unsigned(10)}, {"substeps", V::Unsigned(4)},
		{"pins", V::ArrayValue({Map({{"select", V::String("u0v0")}}), Map({{"select", V::String("u1v0")}})})}};
}
V With(V::Members m, const std::string& key, const V& value)
{
	for (auto& p : m) if (p.first == key) { p.second = value; return V::MapValue(m); }
	m.emplace_back(key, value);
	return V::MapValue(m);
}
std::unique_ptr<ISimulationSolver> MakeSolver()
{
	std::string error;
	auto s = CreateSolver(ClothSolverId, error);
	Check(s != nullptr, "registry creates cloth.shell", error);
	return s;
}
std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const IReadOnlyCacheSnapshot& s)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> out;
	for (const auto& e : s.Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}
const PortDeclaration* FindPort(const SolverDescription& d, const std::string& name)
{
	for (const auto& p : d.ports) if (p.name == name) return &p;
	return nullptr;
}

// A uniform gas on surface_air for every Accept (everything else unbound).
class GasPort final : public IPortExchange {
public:
	GasPort(const std::string& domain, std::uint32_t n, float density, float temperature, std::array<float,3> velocity,
		const float* turbulence = nullptr) {
		FieldFrame f;
		f.domain = domain;
		f.count = n;
		auto bits = [](float x) { std::uint32_t b; std::memcpy(&b, &x, 4); return b; };
		f.channels.push_back({"density", "kg/m^3", 1, std::vector<std::uint32_t>(n, bits(density))});
		f.channels.push_back({"temperature", "K", 1, std::vector<std::uint32_t>(n, bits(temperature))});
		if (turbulence) f.channels.push_back({"turbulence", "m^2/s^2", 1, std::vector<std::uint32_t>(n, bits(*turbulence))});
		std::vector<std::uint32_t> v;
		for (std::uint32_t q = 0; q < n; ++q) for (float c : velocity) v.push_back(bits(c));
		f.channels.push_back({"velocity", "m/s", 3, v});
		Set(f);
	}
	// An arbitrary payload (refusal checks).
	explicit GasPort(const FieldFrame& f) { Set(f); }
	void Set(const FieldFrame& f) {
		auto bytes = std::make_shared<Bytes>();
		std::string error;
		ok = EncodeField(f, budget, *bytes, error);
		payload = std::move(bytes);
	}
	bool Offer(const std::string&, double, std::shared_ptr<const Bytes>, std::string&) override { return true; }
	PortStatus Accept(const std::string& port, double, std::shared_ptr<const Bytes>& encoded, std::string&) override {
		if (port != "surface_air") return PortStatus::Unbound;
		++accepts;
		if (unavailable) return PortStatus::Unavailable;
		encoded = payload;
		return PortStatus::Ready;
	}
	bool unavailable = false;   // bound, but no gas (e.g. past a cache's range)
	bool OfferStatic(const std::string&, std::shared_ptr<const Bytes>, std::string&) override { return true; }
	bool ok = false;
	int accepts = 0;
	std::shared_ptr<const Bytes> payload;
};

class StopAfter final : public IProgress {
public:
	explicit StopAfter(int n) : left_(n) {}
	bool Report(double, double, const std::string&) override { return left_-- > 0; }
private:
	int left_;
};
class FrameSink final : public IFrameSink {
public:
	std::vector<Bytes> frames;
	bool Publish(std::int64_t, const std::string&, double, std::shared_ptr<const Bytes> payload, const Bytes&, std::string&) override {
		frames.push_back(*payload); return true;
	}
	bool PublishStatic(const std::string&, std::shared_ptr<const Bytes> payload, std::string& digest, std::string&) override {
		digest = RISE::RISECBOR64::SHA256Hex(*payload); return true;
	}
};
double F32(std::uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }

void Solver()
{
	std::string error;
	NoSceneInputs inputs;
	SolverDescription d;
	auto solver = MakeSolver();
	Check(solver->Configure(Map(Small()), inputs, d, error), "cloth configures", error);
	const PortDeclaration* air = FindPort(d, "surface_air");
	const PortDeclaration* load = FindPort(d, "surface_load");
	// gas_sample version 2 (M2) added the optional turbulence channel to the declaration (the version is unchanged:
	// no cloth result changes; the declaration is not keyed).
	Check(d.version == "m3a.13" && air && load && !air->offers && air->codec == "field.v1" && air->output.empty() &&
		air->domain == load->domain && air->channels.size() == 4 && air->channels[0].name == "density" &&
		air->channels[0].units == "kg/m^3" && air->channels[1].name == "temperature" && air->channels[1].units == "K" &&
		air->channels[2].name == "turbulence" && air->channels[2].units == "m^2/s^2" && air->channels[2].components == 1 &&
		air->channels[3].name == "velocity" && air->channels[3].units == "m/s" && air->channels[3].components == 3,
		"m3a.11 accepts a live-only field.v1 surface_air (density, temperature, optional turbulence, velocity) on its vertices");
	// The defaults: the plate model, physically plausible air, a preview label with its plate cases.
	auto text = [&](const char* k) { const V* v = d.effectiveParameters.Find(k); return v && v->GetType() == V::Text ? v->GetText() : std::string(); };
	auto real = [&](const SolverDescription& x, const char* k) { const V* v = x.effectiveParameters.Find(k); return v && v->GetType() == V::Float64 ? v->GetFloat() : -1.0; };
	bool plateCondition = false;
	for (const auto& k : d.evidence.conditions) plateCondition = plateCondition || (k.first == "drag" && k.second == std::vector<std::string>{"plate-quasi-steady"});
	std::size_t plateCases = 0;
	bool passed = true;
	for (const auto& e : d.evidence.cases) {
		if (e.id == "plate-flat-n8" || e.id == "plate-edge-n8") { ++plateCases; std::printf("  %-14s error %.3e tolerance %.1e %s\n", e.id.c_str(), e.error, e.tolerance, e.passed ? "pass" : "FAIL"); }
		passed = passed && e.passed;
	}
	Check(text("air_model") == "plate" && text("lift_slope") == "auto" && text("skin_friction") == "auto" &&
		real(d, "added_mass") == 1 && real(d, "air_viscosity") == StillAirViscosity && real(d, "drag_coefficient") == 1.2 &&
		real(d, "air_density") == 1.225, "the default air is the plate model in the standard atmosphere, added mass on");
	Check(plateCondition && plateCases == 2 && passed && d.evidence.fidelity == "preview" &&
		d.capabilities.earnableFidelity == std::vector<std::string>{"preview"} && !d.capabilities.fidelityLimit.empty() &&
		d.evidence.scope.find("no reactive flutter terms") != std::string::npos, "the plate model is preview with its cases and says what it leaves out");
	SolverDescription normal, vacuum, numeric, again;
	auto other = MakeSolver();
	Check(other->Configure(With(Small(), "air_model", V::String("normal")), inputs, normal, error) &&
		EffectiveFidelity(normal.evidence) == "predictive", "air_model normal keeps m3a.10's predictive still-air drag", error);
	Check(other->Configure(With(Small(), "drag_coefficient", V::Float(0)), inputs, vacuum, error) &&
		EffectiveFidelity(vacuum.evidence) == "predictive" && vacuum.evidence.cases.size() + 2 == d.evidence.cases.size(),
		"a vacuum has no air model and stays predictive", error);
	Check(other->Configure(With(With(Small(), "lift_slope", V::String("2.5")).GetMap(), "skin_friction", V::Float(0.01)), inputs, numeric, error) &&
		real(numeric, "lift_slope") == 2.5 && real(numeric, "skin_friction") == 0.01 &&
		other->Configure(numeric.effectiveParameters, inputs, again, error), "numeric lift slope and skin friction", error);
	Bytes a, b;
	RISE::RISECBOR64::Encode(numeric.effectiveParameters, a, &error);
	RISE::RISECBOR64::Encode(again.effectiveParameters, b, &error);
	Check(a == b, "the plate parameters are a fixed point");
	Check(!other->Configure(With(Small(), "lift_slope", V::String("steep")), inputs, again, error) &&
		!other->Configure(With(Small(), "skin_friction", V::Float(-1)), inputs, again, error) &&
		!other->Configure(With(Small(), "air_viscosity", V::Float(0)), inputs, again, error) &&
		!other->Configure(With(Small(), "added_mass", V::Float(-1)), inputs, again, error) &&
		!other->Configure(With(Small(), "air_model", V::String("wind")), inputs, again, error), "invalid air parameters are refused");
	// Physical bounds: a gas's viscosity in [1e-6, 1e-3] Pa s, added mass a scale in [0, 10], a lift slope at most a
	// thin aerofoil's 2 pi, a skin-friction coefficient at most 0.1; the bounds themselves are accepted.
	Check(!other->Configure(With(Small(), "added_mass", V::Float(11)), inputs, again, error) &&
		!other->Configure(With(Small(), "air_viscosity", V::Float(1e-2)), inputs, again, error) &&
		!other->Configure(With(Small(), "air_viscosity", V::Float(1e-7)), inputs, again, error) &&
		!other->Configure(With(Small(), "lift_slope", V::Float(7)), inputs, again, error) &&
		!other->Configure(With(Small(), "lift_slope", V::String("6.3")), inputs, again, error) &&
		!other->Configure(With(Small(), "skin_friction", V::Float(0.2)), inputs, again, error), "non-physical air parameters are refused");
	Check(other->Configure(With(With(With(Small(), "added_mass", V::Float(10)).GetMap(), "lift_slope", V::Float(2*Pi)).GetMap(),
		"skin_friction", V::Float(0.1)), inputs, again, error) &&
		other->Configure(With(Small(), "air_viscosity", V::Float(1e-3)), inputs, again, error), "the bounds themselves are accepted", error);

	// Still gas through the port equals the same still air as parameters, byte for byte (288 K and 1.25 kg/m^3 are
	// binary32 values; the viscosity then is Sutherland's at 288 K).
	const std::string domain = air ? air->domain : std::string();
	{
		InProcessHost viaPort(MakeSolver()), viaParameters(MakeSolver());
		GasPort still(domain, 81, 1.25f, 288.0f, {{0, 0, 0}});
		viaPort.SetPorts(&still);
		Check(still.ok && viaPort.Configure(With(Small(), "air_density", V::Float(1.25)), inputs, error) && viaPort.Start(error) &&
			viaPort.StepToIndex(100, error), "still gas through surface_air", error);
		Check(viaParameters.Configure(With(With(Small(), "air_density", V::Float(1.25)).GetMap(), "air_viscosity",
			V::Float(SutherlandViscosity(288.0, StillAirViscosity))), inputs, error) && viaParameters.Start(error) &&
			viaParameters.StepToIndex(100, error), "the same still air as parameters", error);
		Check(still.accepts > 0 && Digests(*viaPort.Snapshot()) == Digests(*viaParameters.Snapshot()),
			"still gas on surface_air equals still air, byte for byte");
	}
	// A wind of 3 m/s along +z (across the hanging sheet) pushes it downwind.
	auto meanZ = [&](InProcessHost& host) {
		const auto snap = host.Snapshot();
		std::shared_ptr<const Bytes> bytes;
		MeshFrame m;
		double z = 0;
		const auto& e = snap->Entries().back();
		if (snap->Read(e.index, "surface", budget, bytes, error) != FrameStatus::Ready || !DecodeMesh(*bytes, budget, snap->Resolver(), m, error)) return 1e9;
		for (std::size_t q = 0; 3*q < m.positions.size(); ++q) z += F32(m.positions[3*q + 2]);
		return z/double(m.positions.size()/3);
	};
	{
		InProcessHost windy(MakeSolver()), calm(MakeSolver());
		GasPort wind(domain, 81, 1.225f, 288.15f, {{0, 0, 3}});
		windy.SetPorts(&wind);
		Check(windy.Configure(Map(Small()), inputs, error) && windy.Start(error) && windy.StepToIndex(100, error) &&
			calm.Configure(Map(Small()), inputs, error) && calm.Start(error) && calm.StepToIndex(100, error), "windy and calm runs", error);
		const double shift = meanZ(windy) - meanZ(calm);
		std::printf("  a 3 m/s wind across the hanging 0.4 m sheet: mean downwind shift after 0.3 s %.4f m\n", shift);
		Check(shift > 0.005, "a wind on surface_air pushes the sheet downwind", std::to_string(shift));
	}
	// Checkpoint inside a segment with the held gas; thread counts; macro steps on the output grid.
	{
		GasPort wind(domain, 81, 0.7f, 500.0f, {{1, 0.5f, 2}});
		const V params = Map(Small());
		auto whole = MakeSolver(), first = MakeSolver(), second = MakeSolver();
		SolverDescription d0, d1, d2;
		FrameSink all, head, tail;
		AdvanceResult r;
		Check(whole->Configure(params, inputs, d0, error) && whole->Start(error), "reference run", error);
		while (!whole->Position().finished && whole->Advance(AdvanceRequest{}, all, &wind, nullptr, r, error)) {}
		Check(first->Configure(params, inputs, d1, error) && first->Start(error) &&
			first->Advance(AdvanceRequest{}, head, &wind, nullptr, r, error) && first->Advance(AdvanceRequest{}, head, &wind, nullptr, r, error),
			"two outputs", error);
		StopAfter stopper(3);
		Bytes state;
		Check(first->Advance(AdvanceRequest{}, head, &wind, &stopper, r, error) && r.status == AdvanceResult::Status::Stopped &&
			first->Checkpoint(state, error) && second->Configure(params, inputs, d2, error) && second->Restore(state, error),
			"stop mid-segment with the held gas, checkpoint and restore", error);
		while (!second->Position().finished && second->Advance(AdvanceRequest{}, tail, &wind, nullptr, r, error)) {}
		std::vector<Bytes> joined = head.frames;
		joined.insert(joined.end(), tail.frames.begin(), tail.frames.end());
		Check(joined == all.frames && all.frames.size() == 10, "a checkpoint holding the gas resumes byte for byte");
		std::vector<std::vector<Bytes>> runs;
		for (unsigned threads : {1u, 4u}) {
			auto s = MakeSolver();
			SolverDescription dt;
			FrameSink sink;
			Check(s->Configure(With(Small(), "threads", V::Unsigned(threads)), inputs, dt, error) && s->Start(error), "threaded gas run", error);
			while (!s->Position().finished && s->Advance(AdvanceRequest{}, sink, &wind, nullptr, r, error)) {}
			runs.push_back(sink.frames);
		}
		Check(runs[0] == runs[1] && runs[0] == all.frames, "1 and 4 threads publish identical frames in a gas");
		// The 9 x 9 sheet has fewer elements than one parallel chunk (128), so the pool does not split it: a 33 x 33
		// sheet (2048 triangles, 16 chunks per colour family) in a gas engages it.
		{
			V::Members big = Small();
			for (auto& m : big) {
				if (m.first == "vertices_u" || m.first == "vertices_v") m.second = V::Unsigned(33);
				if (m.first == "frames") m.second = V::Unsigned(4);
			}
			const std::uint32_t nb = 33*33;
			std::vector<std::vector<Bytes>> bigRuns;
			for (unsigned threads : {1u, 4u}) {
				auto s = MakeSolver();
				SolverDescription dt;
				FrameSink sink;
				Check(s->Configure(With(big, "threads", V::Unsigned(threads)), inputs, dt, error), "a 33 x 33 sheet", error);
				const PortDeclaration* bigAir = FindPort(dt, "surface_air");
				GasPort bigWind(bigAir ? bigAir->domain : std::string(), nb, 0.7f, 500.0f, {{1, 0.5f, 2}});
				Check(bigWind.ok && s->Start(error), "threaded 33 x 33 gas run", error);
				while (!s->Position().finished && s->Advance(AdvanceRequest{}, sink, &bigWind, nullptr, r, error)) {}
				bigRuns.push_back(sink.frames);
			}
			Check(bigRuns[0].size() == 4 && bigRuns[0] == bigRuns[1], "1 and 4 threads publish identical frames for a 33 x 33 sheet in a gas");
		}
		InProcessHost freeRun(MakeSolver()), aligned(MakeSolver());
		freeRun.SetPorts(&wind);
		aligned.SetPorts(&wind);
		Check(freeRun.Configure(params, inputs, error) && freeRun.Start(error) && freeRun.StepToIndex(1000, error) &&
			aligned.Configure(params, inputs, error) && aligned.Start(error), "free and macro-stepped gas runs", error);
		const auto& c = aligned.Description().cache;
		for (std::uint64_t k = 0; k < c.count; ++k)
			if (!aligned.Step({AdvanceRequest::Mode::MacroStep, c.startTime + static_cast<double>(k)*c.interval}, r, error)) { Check(false, "macro step", error); break; }
		Check(Digests(*aligned.Snapshot()) == Digests(*freeRun.Snapshot()), "macro steps on the output grid equal free stepping in a gas");
	}
	// Refusals: the gas needs the plate model and air.
	{
		GasPort wind(domain, 81, 1.2f, 300.0f, {{1, 0, 0}});
		InProcessHost normal(MakeSolver()), vacuumHost(MakeSolver());
		normal.SetPorts(&wind);
		vacuumHost.SetPorts(&wind);
		Check(normal.Configure(With(Small(), "air_model", V::String("normal")), inputs, error) && normal.Start(error) &&
			!normal.StepToIndex(100, error) && error.find("air_model plate") != std::string::npos, "air_model normal refuses a gas", error);
		Check(vacuumHost.Configure(With(Small(), "drag_coefficient", V::Float(0)), inputs, error) && vacuumHost.Start(error) &&
			!vacuumHost.StepToIndex(100, error) && error.find("vacuum") != std::string::npos, "a vacuum refuses a gas", error);
		GasPort wrong(std::string(64, 'b'), 81, 1.2f, 300.0f, {{1, 0, 0}});
		InProcessHost bad(MakeSolver());
		bad.SetPorts(&wrong);
		Check(bad.Configure(Map(Small()), inputs, error) && bad.Start(error) && !bad.StepToIndex(100, error) &&
			error.find("domain") != std::string::npos, "a gas on another domain is refused", error);
		// Malformed gases: a missing or an extra channel, a duplicate, a NaN or a zero temperature, a negative turbulence.
		auto bits = [](float x) { std::uint32_t b; std::memcpy(&b, &x, 4); return b; };
		auto gas = [&](const std::vector<FieldChannel>& channels) {
			FieldFrame f;
			f.domain = domain;
			f.count = 81;
			f.channels = channels;
			return f;
		};
		const FieldChannel rho{"density", "kg/m^3", 1, std::vector<std::uint32_t>(81, bits(1.2f))},
			temp{"temperature", "K", 1, std::vector<std::uint32_t>(81, bits(300.0f))},
			vel{"velocity", "m/s", 3, std::vector<std::uint32_t>(243, bits(1.0f))},
			nanTemp{"temperature", "K", 1, std::vector<std::uint32_t>(81, bits(std::nanf("")))},
			zeroTemp{"temperature", "K", 1, std::vector<std::uint32_t>(81, bits(0.0f))},
			badTurbulence{"turbulence", "m^2/s^2", 1, std::vector<std::uint32_t>(81, bits(-1.0f))},
			unknown{"pressure", "Pa", 1, std::vector<std::uint32_t>(81, bits(101325.0f))};
		const std::vector<std::pair<const char*, FieldFrame>> malformed = {
			{"two channels (no velocity)", gas({rho, temp})}, {"an unknown fourth channel", gas({rho, unknown, temp, vel})},
			{"a duplicate channel", gas({rho, temp, temp, vel})}, {"a NaN temperature", gas({rho, nanTemp, vel})},
			{"a zero temperature", gas({rho, zeroTemp, vel})}, {"a negative turbulence energy", gas({rho, temp, badTurbulence, vel})}};
		// (field.v1 itself cannot carry a duplicate channel or a NaN: those are refused at encoding, before the cloth.)
		for (const auto& m : malformed) {
			GasPort port(m.second);
			const bool codecRefuses = !port.ok;
			InProcessHost host(MakeSolver());
			host.SetPorts(&port);
			std::printf("  surface_air with %s: refused by %s\n", m.first, codecRefuses ? "the field codec" : "the cloth");
			Check(codecRefuses || (host.Configure(Map(Small()), inputs, error) && host.Start(error) && !host.StepToIndex(100, error) &&
				error.find("surface_air") != std::string::npos), std::string("surface_air refuses ") + m.first, error);
		}
	}
	// gas_sample version 2's optional turbulence channel: held and checkpointed with the gas, not read by the air model
	// (its synthetic velocity is already in `velocity`), so the frames equal the three-channel gas's.
	{
		const float k = 0.02f;
		GasPort three(domain, 81, 0.7f, 500.0f, {{1, 0.5f, 2}}), four(domain, 81, 0.7f, 500.0f, {{1, 0.5f, 2}}, &k);
		InProcessHost a(MakeSolver()), b(MakeSolver());
		a.SetPorts(&three);
		b.SetPorts(&four);
		Check(a.Configure(Map(Small()), inputs, error) && a.Start(error) && a.StepToIndex(100, error) &&
			b.Configure(Map(Small()), inputs, error) && b.Start(error) && b.StepToIndex(100, error) &&
			Digests(*a.Snapshot()) == Digests(*b.Snapshot()), "a turbulence channel is taken and leaves the frames unchanged", error);
		// A checkpoint inside a segment holds it (air_gas_turbulence) and resumes byte for byte; a state with only some
		// of the gas keys, or with an invalid gas value, is refused.
		const V params = Map(Small());
		auto whole = MakeSolver(), first = MakeSolver(), second = MakeSolver();
		SolverDescription d0, d1, d2;
		FrameSink all, head, tail;
		AdvanceResult r;
		Check(whole->Configure(params, inputs, d0, error) && whole->Start(error), "reference run (turbulence)", error);
		while (!whole->Position().finished && whole->Advance(AdvanceRequest{}, all, &four, nullptr, r, error)) {}
		StopAfter stopper(3);
		Bytes state;
		Check(first->Configure(params, inputs, d1, error) && first->Start(error) &&
			first->Advance(AdvanceRequest{}, head, &four, nullptr, r, error) &&
			first->Advance(AdvanceRequest{}, head, &four, &stopper, r, error) && r.status == AdvanceResult::Status::Stopped &&
			first->Checkpoint(state, error), "stop mid-segment holding a turbulent gas", error);
		V v;
		Check(RISE::RISECBOR64::DecodeCanonical(state, v, &error) && v.Find("air_gas_turbulence") && v.Find("air_gas_density"),
			"the checkpoint holds the gas with its turbulence", error);
		Check(second->Configure(params, inputs, d2, error) && second->Restore(state, error), "restore the turbulent gas", error);
		while (!second->Position().finished && second->Advance(AdvanceRequest{}, tail, &four, nullptr, r, error)) {}
		std::vector<Bytes> joined = head.frames;
		joined.insert(joined.end(), tail.frames.begin(), tail.frames.end());
		Check(joined == all.frames, "a checkpoint holding the turbulent gas resumes byte for byte");
		auto without = [&](std::initializer_list<const char*> keys) {
			V::Members m;
			for (const auto& e : v.GetMap()) {
				bool drop = false;
				for (const char* key : keys) drop = drop || e.first == key;
				if (!drop) m.push_back(e);
			}
			Bytes out;
			RISE::RISECBOR64::Encode(V::MapValue(m), out, nullptr);
			return out;
		};
		auto replaced = [&](const char* key, double value) {
			V::Members m;
			for (const auto& e : v.GetMap()) {
				if (e.first != key) { m.push_back(e); continue; }
				Bytes raw = e.second.GetBytes();
				std::memcpy(raw.data(), &value, 8);   // the first vertex's value (little-endian doubles)
				m.emplace_back(e.first, V::BytesValue(raw));
			}
			Bytes out;
			RISE::RISECBOR64::Encode(V::MapValue(m), out, nullptr);
			return out;
		};
		auto refused = [&](const Bytes& bad) { auto s = MakeSolver(); SolverDescription dd; return s->Configure(params, inputs, dd, error) && !s->Restore(bad, error); };
		Check(refused(without({"air_gas_temperature"})) && refused(without({"air_gas_velocity"})) &&
			refused(without({"air_gas_density", "air_gas_temperature", "air_gas_velocity"})),
			"a state with only some of the gas keys is refused (turbulence alone included)");
		Check(refused(replaced("air_gas_density", -1)) && refused(replaced("air_gas_temperature", 0)) &&
			refused(replaced("air_gas_velocity", std::nan(""))) && refused(replaced("air_gas_turbulence", std::numeric_limits<double>::infinity())),
			"a state holding a negative, zero-temperature or non-finite gas is refused");
		Check(!refused(without({"air_gas_turbulence"})), "a state without the optional turbulence restores", error);
	}
	// A bound surface_air with no gas (unavailable, e.g. past a cache's range): still air, and one note in the progress
	// detail, not a failure.
	{
		GasPort none(domain, 81, 1.2f, 300.0f, {{1, 0, 0}});
		none.unavailable = true;
		auto s = MakeSolver();
		SolverDescription dn;
		FrameSink sink;
		AdvanceResult r;
		class Detail final : public IProgress {
		public:
			bool Report(double, double, const std::string& d) override { last = d; return true; }
			std::string last;
		} detail;
		Check(s->Configure(Map(Small()), inputs, dn, error) && s->Start(error), "unavailable gas run", error);
		while (!s->Position().finished && s->Advance(AdvanceRequest{}, sink, &none, &detail, r, error)) {}
		InProcessHost calm(MakeSolver());
		Check(calm.Configure(Map(Small()), inputs, error) && calm.Start(error) && calm.StepToIndex(100, error), "still air", error);
		std::vector<std::string> calmFrames, noneFrames;
		for (const auto& e : calm.Snapshot()->Entries()) calmFrames.push_back(e.digest);
		for (const auto& f : sink.frames) noneFrames.push_back(RISE::RISECBOR64::SHA256Hex(f));
		Check(s->Position().finished && none.accepts > 0 && detail.last.find("surface_air had no gas at") != std::string::npos &&
			noneFrames == calmFrames, "an unavailable gas is still air (the same frames) with a note in the progress detail", detail.last);
	}
}
} // namespace

int Run()
{
	const double t0 = Seconds();
	std::string error;
	if (!RegisterBuiltinSolvers(error)) { std::cerr << "register: " << error << "\n"; return 1; }
	std::printf("Cloth air (m3a.11 plate model)\n");
	Kernel();
	HeldPlate();
	AddedMassDynamics();
	AddedMassRefinement();
	Falls();
	Pendulum();
	Solver();
	std::printf("\ntotal %.1f s\n", Seconds() - t0);
	if (failures) { std::cerr << failures << " cloth air check(s) failed\n"; return 1; }
	std::cout << "Cloth air passed\n";
	return 0;
}

} // namespace Suite_ClothAirTest

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "ClothRigidPrimitiveTest") == 0) {
		++ran;
		std::printf("\n--- [ClothRigidPrimitiveTest] ---\n");
		const int rc = Suite_ClothRigidPrimitiveTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ClothRigidPrimitiveTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ClothSolverTest") == 0) {
		++ran;
		std::printf("\n--- [ClothSolverTest] ---\n");
		const int rc = Suite_ClothSolverTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ClothSolverTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ClothValidationTest") == 0) {
		++ran;
		std::printf("\n--- [ClothValidationTest] ---\n");
		const int rc = Suite_ClothValidationTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ClothValidationTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ClothAirTest") == 0) {
		++ran;
		std::printf("\n--- [ClothAirTest] ---\n");
		const int rc = Suite_ClothAirTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ClothAirTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== ClothSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
