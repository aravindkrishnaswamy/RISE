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
	const double t0 = Seconds();
	Check(solver->Configure(Map(Small()), inputs, d, error), "cloth configures", error);
	const double first = Seconds() - t0;
	Check(d.solverId == ClothSolverId && d.version == "m3a.10" && d.cache.outputs.size() == 1 &&
		d.cache.outputs[0].name == "surface" && d.cache.outputs[0].type == "mesh.v2" && d.cache.count == 10,
		"cloth describes one mesh.v2 output (version m3a.10)");
	const PortDeclaration* offer = nullptr; const PortDeclaration* accept = nullptr;
	for (const auto& p : d.ports) {
		if (p.name == "surface_state") offer = &p;
		if (p.name == "surface_load") accept = &p;
	}
	std::vector<std::uint32_t> indices;
	// M7e: surface_load gained a per-vertex force channel, and the cloth offers its
	// mechanics and stiffness and accepts a partner's steps (five ports); M7h: and its
	// corotational model's elements (six).
	Check(d.ports.size() == 6 && offer && accept && offer->offers && offer->output == "surface" &&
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
		other->Configure(With(Small(), "pace_ms", V::Unsigned(2)), inputs, paced, error) &&
		PrepareCacheDescription(paced, inputs, "", error) && paced.cache.key == d.cache.key,
		"effective parameters are a fixed point; pace is not keyed", error);
	Bytes a, b;
	RISE::RISECBOR64::Encode(d.effectiveParameters, a, &error);
	RISE::RISECBOR64::Encode(again.effectiveParameters, b, &error);
	Check(a == b && again.evidence.cases.size() == d.evidence.cases.size(), "reconfigured description matches");
	// m3a.9: a cloth that says nothing about air is in still air (C_d 1.2, 1.225 kg/m^3) and earns
	// predictive with the drag cases; an explicit drag_coefficient 0 is a vacuum (no drag cases).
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
		Check(other->Configure(With(Small(), "drag_coefficient", V::Float(0)), inputs, vacuum, error) &&
			vacuum.evidence.fidelity == "predictive" && vacuum.evidence.cases.size() == d.evidence.cases.size() - 2 &&
			vacuum.effectiveParameters.Find("drag_coefficient")->GetFloat() == 0,
			"drag_coefficient 0 is a vacuum: predictive without the drag cases", error);
		PrepareCacheDescription(vacuum, inputs, "", error);
		Check(vacuum.cache.key != d.cache.key, "air enters the key");
	}
	Check(!other->Configure(With(Small(), "no_such_parameter", V::Unsigned(1)), inputs, again, error) &&
		error.find("unknown parameter") != std::string::npos, "unknown parameters refused", error);
	Check(!other->Configure(With(Small(), "material", V::String("unobtainium")), inputs, again, error), "unknown material refused");
	Check(!other->Configure(With(With(Small(), "mode", V::String("interactive")).GetMap(), "integrator", V::String("bdf2")),
		inputs, again, error), "interactive mode refuses a non-backward-Euler integrator");
	// Labels: interactive, penalty contact and the hinge bending model are preview;
	// bake-mode barrier contact earns predictive from its own evidence cases, with
	// self-collision from its self-collision cases too (m3a.4).
	SolverDescription interactive, contact, barrier, self, interactiveContact, hinges, midpoint;
	Check(other->Configure(With(Small(), "mode", V::String("interactive")), inputs, interactive, error) &&
		interactive.evidence.fidelity == "preview" && EffectiveFidelity(interactive.evidence) == "preview" &&
		interactive.capabilities.earnableFidelity == std::vector<std::string>{"preview"} &&
		!interactive.capabilities.fidelityLimit.empty(), "interactive mode is preview and says why", error);
	const V sphere = V::ArrayValue({Map({{"type", V::String("sphere")}, {"center", Vec(0, 0, 0)}, {"radius", V::Float(0.1)}})});
	Check(other->Configure(With(With(Small(), "colliders", sphere).GetMap(), "contact", V::String("penalty")), inputs, contact, error) &&
		EffectiveFidelity(contact.evidence) == "preview", "penalty contact is preview", error);
	const double tb = Seconds();
	Check(other->Configure(With(Small(), "colliders", sphere), inputs, barrier, error) && barrier.evidence.fidelity == "predictive" &&
		EffectiveFidelity(barrier.evidence) == "predictive" && barrier.evidence.cases.size() == d.evidence.cases.size() + 6,
		"bake-mode barrier contact earns predictive from its contact cases", error);
	std::printf("contact evidence (barrier defaults), first Configure %.2f s:\n", Seconds() - tb);
	for (const auto& e : barrier.evidence.cases)
		if (e.id.compare(0, 8, "contact-") == 0)
			std::printf("  %-22s error %.3e tolerance %.2e %s\n", e.id.c_str(), e.error, e.tolerance, e.passed ? "pass" : "FAIL");
	const double ts = Seconds();
	Check(other->Configure(With(With(Small(), "colliders", sphere).GetMap(), "self_collision", V::Bool(true)), inputs, self, error) &&
		self.evidence.fidelity == "predictive" && EffectiveFidelity(self.evidence) == "predictive" &&
		self.evidence.cases.size() == d.evidence.cases.size() + 10, "bake-mode self-collision earns predictive from its self-collision cases", error);
	std::printf("self-collision evidence (defaults), first Configure %.2f s:\n", Seconds() - ts);
	for (const auto& e : self.evidence.cases)
		if (e.id.compare(0, 5, "self-") == 0)
			std::printf("  %-22s error %.3e tolerance %.2e %s\n", e.id.c_str(), e.error, e.tolerance, e.passed ? "pass" : "FAIL");
	SolverDescription selfFriction;
	Check(other->Configure(With(With(With(Small(), "colliders", sphere).GetMap(), "self_collision", V::Bool(true)).GetMap(),
		"self_friction", V::Float(0)), inputs, selfFriction, error) && EffectiveFidelity(selfFriction.evidence) == "preview",
		"self-collision without friction between layers fails its stick case and is preview", error);
	Check(other->Configure(With(With(Small(), "colliders", sphere).GetMap(), "mode", V::String("interactive")), inputs,
		interactiveContact, error) && EffectiveFidelity(interactiveContact.evidence) == "preview", "interactive contact is preview", error);
	Check(!other->Configure(With(With(Small(), "colliders", sphere).GetMap(), "integrator", V::String("implicit_midpoint")), inputs,
		again, error), "barrier contact refuses implicit midpoint");
	Check(!other->Configure(With(With(Small(), "colliders", CubeCollider(false)).GetMap(), "contact", V::String("penalty")), inputs,
		again, error), "mesh colliders refuse penalty contact");
	// A mesh collider: effective parameters are a fixed point; a scene-input mesh enters by name and identity.
	SolverDescription mesh, meshAgain, scene;
	Check(other->Configure(With(Small(), "colliders", CubeCollider(true)), inputs, mesh, error) &&
		other->Configure(mesh.effectiveParameters, inputs, meshAgain, error), "mesh collider configures", error);
	Bytes ma, mb;
	RISE::RISECBOR64::Encode(mesh.effectiveParameters, ma, &error);
	RISE::RISECBOR64::Encode(meshAgain.effectiveParameters, mb, &error);
	Check(ma == mb && EffectiveFidelity(mesh.evidence) == "predictive", "mesh collider parameters are a fixed point and predictive");
	CubeInput cube;
	Check(other->Configure(With(Small(), "colliders", V::ArrayValue({Map({{"type", V::String("mesh")},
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
	Check(other->Configure(With(Small(), "colliders", V::ArrayValue({Map({{"type", V::String("mesh")},
		{"scene_input", V::String("cube")}})})), growing, grows, error) && grows.evidence.fidelity == "preview" &&
		EffectiveFidelity(grows.evidence) == "preview", "a deforming scene-input collider is preview", error);
	bool stated = false;
	for (const auto& n : grows.notes) stated = stated || (n.find("deforms during the run") != std::string::npos &&
		n.find("t = 0 geometry moved rigidly") != std::string::npos);
	Check(stated, "the description states the deforming-collider approximation");
	Check(other->Configure(With(Small(), "bending_model", V::String("hinges")), inputs, hinges, error) &&
		hinges.evidence.fidelity == "predictive" && EffectiveFidelity(hinges.evidence) == "preview",
		"the hinge bending model fails its evidence and is preview", error);
	for (const auto& e : hinges.evidence.cases)
		if (!e.passed) std::printf("  hinges: %-20s error %.3e tolerance %.2e FAIL (as documented)\n", e.id.c_str(), e.error, e.tolerance);
	Check(other->Configure(With(Small(), "integrator", V::String("implicit_midpoint")), inputs, midpoint, error) &&
		EffectiveFidelity(midpoint.evidence) == "predictive", "implicit midpoint bake earns predictive", error);
	// Every built-in record earns its evidence.
	for (const char* name : {"denim-twill", "silk-lightweight", "polyester-knit"}) {
		SolverDescription m;
		Check(other->Configure(With(Small(), "material", V::String(name)), inputs, m, error) &&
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
	Check(solver->Configure(With(Small(), "colliders", V::ArrayValue({Map({{"type", V::String("sphere")},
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
		Check(error.empty() && sink.frames.size() == 16 && EffectiveFidelity(d.evidence) == "predictive",
			"a mesh ball moving laterally under a pinned 25 x 25 sheet bakes at 8 substeps (predictive)", error);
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
// way at t = 0.085 s.)
class LastDetail final : public IProgress {
public:
	std::string detail;
	bool Report(double, double, const std::string& d) override { detail = d; return true; }
};

void CrumpledSelfContact()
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
		{"friction", V::Float(0.25)},
		{"colliders", V::ArrayValue({Map({{"type", V::String("plane")}, {"point", Vec(0, 0, 0)}, {"normal", Vec(0, 1, 0)}}),
			Map({{"type", V::String("box")}, {"min", Vec(-0.18, 0, -0.18)}, {"max", Vec(0.18, 0.4, 0.18)}}),
			Map({{"type", V::String("sphere")}, {"center", Vec(0, 0.528, 0)}, {"radius", V::Float(0.128)}})})}});
	Check(solver->Configure(params, inputs, d, error) && solver->Start(error), "crumpled self-contact configures", error);
	while (!solver->Position().finished && solver->Advance(AdvanceRequest{}, sink, nullptr, &progress, r, error)) {}
	Check(error.empty() && sink.frames.size() == 12, "a gathered sheet crumpling onto a sphere with self-collision bakes", error);
	Check(progress.detail.find("halvings 0, unconverged 0") != std::string::npos &&
		progress.detail.find("block-Jacobi fallbacks") != std::string::npos,
		"through the block-Jacobi fallback, without a halving", progress.detail);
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
	std::printf("crumpled self-contact, 21 x 21, 12 frames at 16 substeps: %.2f s (%s)\n", Seconds() - t0, progress.detail.c_str());
}

// Macro steps on the output grid equal free stepping exactly; half-interval
// macro steps keep the substep length and agree to round-off.
void MacroSteps()
{
	std::string error;
	NoSceneInputs inputs;
	InProcessHost free(Make()), aligned(Make()), half(Make());
	const V params = Map(Small());
	Check(free.Configure(params, inputs, error) && free.Start(error) && free.StepToIndex(1000, error), "free run", error);
	Check(aligned.Configure(params, inputs, error) && aligned.Start(error) && half.Configure(params, inputs, error) && half.Start(error),
		"macro hosts", error);
	const auto& c = aligned.Description().cache;
	AdvanceResult r;
	for (std::uint64_t k = 0; k < c.count; ++k)
		if (!aligned.Step({AdvanceRequest::Mode::MacroStep, c.startTime + static_cast<double>(k)*c.interval}, r, error)) { Check(false, "aligned macro step", error); break; }
	Check(aligned.Position().finished && Digests(*aligned.Snapshot()) == Digests(*free.Snapshot()),
		"macro steps on the output grid equal free stepping byte for byte");
	for (std::uint64_t j = 0; j <= 2*(c.count - 1); ++j)
		if (!half.Step({AdvanceRequest::Mode::MacroStep, c.startTime + static_cast<double>(j)*(c.interval/2)}, r, error)) { Check(false, "half macro step", error); break; }
	const auto a = half.Snapshot(), b = free.Snapshot();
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
	Check(CacheSnapshot::Open(reference, budget, disk, error) && disk.Complete() && disk.Description().fidelity == "predictive" &&
		disk.Description().producer == ClothSolverId && !disk.Description().physicalRecords.empty(),
		"worker seals a predictive cloth cache with the material record", error);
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

int Run()
{
	std::string error;
	Check(RegisterClothSolver(error) && RegisterClothSolver(error), "cloth registration is idempotent", error);
	const fs::path root = RISE::TestSupport::ScratchRunDir("rise_cloth_solver_", "suite");
	const double t0 = Seconds();
	try {
		Description();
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
		CrumpledSelfContact();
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

int Run(int argc, char** argv)
{
	const bool extended = (argc == 2 && std::strcmp(argv[1], "--extended") == 0) ||
		(std::getenv("RISE_TEST_EXTENDED") && std::strcmp(std::getenv("RISE_TEST_EXTENDED"), "1") == 0);
	const double t0 = Seconds();
	std::printf("Cloth validation (%s)\n", extended ? "extended" : "fast");
	ElementChecks();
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
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== ClothSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
