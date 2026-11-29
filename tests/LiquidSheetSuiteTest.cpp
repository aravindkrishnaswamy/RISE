//////////////////////////////////////////////////////////////////////
//
//  LiquidSheetSuiteTest.cpp
//  Consolidated liquid sheet and sheet-viscosity tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include "../src/Library/Simulation/Liquid/LiquidSolver.h"
#include "../src/Library/Simulation/Liquid/LiquidParameterSchema.h"
#include "../src/Library/Simulation/SimulationParameterSchema.h"
#include "../src/Library/Simulation/Liquid/LiquidValidation.h"
#include "../src/Library/Simulation/Cloth/ClothSolver.h"
#include "../src/Library/Simulation/SimulationField.h"
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationMesh.h"
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include "../src/Library/Simulation/Liquid/LiquidModel.h"
#include "../src/Library/Simulation/Rigid/RigidBody.h"

// ============================================================================
//  Sub-suite: LiquidSheetTest (from LiquidSheetTest.cpp)
// ============================================================================
namespace Suite_LiquidSheetTest {
// liquid.mac sheets: thin open surfaces as moving boundaries (simulation M7d,
// docs/SIMULATION_SOLVER_CONTRACT.md; preview).
//
//   A  crossings: a plane closes exactly the faces between the cell-centre
//      pairs it separates (vertical and tilted, against the plane's sign),
//      a half plane only those whose segment it crosses; any thread count
//   B  leakage: a sheet held across a tank with liquid on one side, 2-D
//      (vertical and tilted) and 3-D (tilted): no cell on the dry side fills;
//      the dry side's smoothed volume stays zero; the wet side's volume
//      change and the hydrostatic load are reported (the load checked within
//      10% of rho g H^2 / 2 with H the liquid's depth at the sheet)
//   C  paddle: a flat sheet oscillating normal to itself in a closed tank full
//      of liquid against a prescribed thin box (M7b, two cells thick) on the
//      same motion: the force's in-phase coefficient has the same sign and is
//      within 20% (the box displaces liquid; the sheet does not)
//   D  the solver: description (preview, condition, scope, ports that match
//      cloth.shell's), refusals, threads (1, 3, 8) and twins byte-equal,
//      stop / restore (in memory and streamed) and rollback equal the
//      uninterrupted run; a port sheet needs a port; no `sheets` key without
//      sheets
//   E  group with cloth.shell (staggered, the load lagged one macro step):
//      completes; twin runs and other thread counts publish the same bytes;
//      both members preview; the liquid keeps its volume; the group
//      checkpoint resumes byte for byte; one-way (no load returned): the
//      cloth's frames are those of the cloth alone


namespace {
using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
constexpr double Pi = 3.14159265358979323846;
constexpr std::size_t budget = std::size_t(1) << 30;
int failures = 0;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
V Vec(double a, double b, double c) { return V::ArrayValue({V::Float(a), V::Float(b), V::Float(c)}); }
V Quat4(double w, double x, double y, double z) { return V::ArrayValue({V::Float(w), V::Float(x), V::Float(y), V::Float(z)}); }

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
	bool Publish(std::int64_t i, const std::string& o, double, std::shared_ptr<const Bytes> p, const Bytes&, std::string&) override {
		digests[{i, o}] = RISE::RISECBOR64::SHA256Hex(*p);
		return true;
	}
	bool PublishStatic(const std::string&, std::shared_ptr<const Bytes> p, std::string& digest, std::string&) override {
		digest = RISE::RISECBOR64::SHA256Hex(*p);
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

// A rectangle sx x sy in its frame's xy plane (normal +z), nx x ny cells, prescribed at pos with rotation q.
Liquid::LiquidSheet Rect(double sx, double sy, int nx, int ny, const Liquid::V3& pos, const Liquid::Quat& q)
{
	using namespace Liquid;
	LiquidSheet sh;
	sh.name = "sheet";
	for (int j = 0; j <= ny; ++j) for (int i = 0; i <= nx; ++i) {
		sh.local.push_back(-0.5*sx + sx*i/nx);
		sh.local.push_back(-0.5*sy + sy*j/ny);
		sh.local.push_back(0);
	}
	for (int j = 0; j < ny; ++j) for (int i = 0; i < nx; ++i) {
		const std::uint32_t a = std::uint32_t(i + (nx + 1)*j), b = a + 1, c = a + std::uint32_t(nx + 1) + 1, d = a + std::uint32_t(nx + 1);
		for (std::uint32_t k : {a, b, c, a, c, d}) sh.triangles.push_back(k);
	}
	sh.path.motion = BodyMotion::Prescribed;
	sh.path.x0 = pos;
	sh.path.q0 = q;
	sh.PrescribedAt(0);
	return sh;
}
// Local z -> world x (a rotation by 90 degrees about y), then `tilt` about z.
Liquid::Quat FacingX(double tilt)
{
	const Liquid::Quat q{{std::cos(Pi/4), 0, std::sin(Pi/4), 0}};
	return Rigid::QMul(Liquid::Quat{{std::cos(0.5*tilt), 0, 0, std::sin(0.5*tilt)}}, q);
}

// ---------------------------------------------------------------- A

void Crossings()
{
	using namespace Liquid;
	std::printf("A: crossings\n");
	const int n = 32;
	Grid g;
	g.n = {{n, n, n}};
	g.h = 1.0/n;
	Pool one(1), eight(8);
	for (double tilt : {0.0, 0.3}) {
		std::vector<LiquidSheet> sheets{Rect(2, 2, 20, 20, {{0.5 + 0.3/n, 0.5, 0.5}}, FacingX(tilt))};
		std::vector<SheetCrossing> a, b;
		FindSheetCrossings(g, sheets, a, &one);
		FindSheetCrossings(g, sheets, b, &eight);
		bool same = a.size() == b.size();
		for (std::size_t k = 0; same && k < a.size(); ++k)
			same = a[k].axis == b[k].axis && a[k].face == b[k].face && a[k].triangle == b[k].triangle && a[k].velocity == b[k].velocity;
		Check(same, "crossings do not depend on the thread count");
		// Against the plane's sign: a face is closed exactly when its two cell centres lie on opposite sides.
		const V3 nrm{{std::cos(tilt), std::sin(tilt), 0}}, c0{{0.5 + 0.3/n, 0.5, 0.5}};
		std::size_t expected = 0, wrong = 0;
		for (int ax = 0; ax < 3; ++ax) {
			const auto d = g.FaceDims(ax);
			for (int k = 0; k < d[2]; ++k) for (int j = 0; j < d[1]; ++j) for (int i = 0; i < d[0]; ++i) {
				int idx[3] = {i, j, k};
				if (idx[ax] == 0 || idx[ax] == g.n[ax]) continue;
				const V3 r = g.CellCentre(idx[0], idx[1], idx[2]);
				--idx[ax];
				const V3 l = g.CellCentre(idx[0], idx[1], idx[2]);
				const double sl = (l[0] - c0[0])*nrm[0] + (l[1] - c0[1])*nrm[1], sr = (r[0] - c0[0])*nrm[0] + (r[1] - c0[1])*nrm[1];
				const bool crossed = (sl < 0) != (sr < 0);
				const std::size_t f = g.F(ax, i, j, k);
				const bool closed = std::binary_search(a.begin(), a.end(), SheetCrossing{ax, f}, [](const SheetCrossing& p, const SheetCrossing& q) {
					return p.axis != q.axis ? p.axis < q.axis : p.face < q.face; });
				expected += crossed;
				wrong += crossed != closed;
			}
		}
		std::printf("  tilt %.1f: %zu faces closed, %zu expected, %zu differ\n", tilt, a.size(), expected, wrong);
		Check(wrong == 0 && a.size() == expected, "a plane closes exactly the faces between the cell centres it separates");
	}
	// A half plane (edge at y = 0.5 + 0.2 h): only faces whose segment it crosses.
	{
		LiquidSheet s = Rect(2, 1, 20, 10, {{0.5 + 0.3/n, 0.5 + 0.2/n - 0.5, 0.5}}, FacingX(0));
		std::vector<SheetCrossing> a;
		FindSheetCrossings(g, {s}, a, &eight);
		bool below = true;
		for (const SheetCrossing& c : a) {
			const auto d = g.FaceDims(c.axis);
			const int j = int((c.face/std::size_t(d[0])) % std::size_t(d[1]));
			if (g.CellCentre(0, j, 0)[1] > 0.5 + 0.2/n) below = false;
		}
		Check(below && a.size() == std::size_t(16*n), "a half plane closes only the faces below its edge", std::to_string(a.size()));
	}
}

// ---------------------------------------------------------------- B

struct Sides { double wet = 0, dry = 0, phantom = 0, dryCells = 0; };
// Per side of the plane through c0 with normal nrm: the liquid volume (Heaviside
// clamp(1/2 - phi/h), the cell fraction of a distance function), the dry side's
// share of the solver's smoothed measure (LiquidVolume, eps 1.5 h: the false
// interface at the sheet puts its tail on the dry side) and the dry cells with phi < 0.
Sides Measure(const Liquid::LiquidModel& m, const Liquid::V3& c0, const Liquid::V3& nrm)
{
	const auto& g = m.GridSpec();
	Sides s;
	const double eps = 1.5*g.h, cell = g.h*g.h*(g.n[2] == 1 ? 1.0 : g.h);
	for (int k = 0; k < g.n[2]; ++k) for (int j = 0; j < g.n[1]; ++j) for (int i = 0; i < g.n[0]; ++i) {
		const double p = m.phi[g.C(i, j, k)];
		const double H = std::min(1.0, std::max(0.0, 0.5 - p/g.h));
		const double smooth = p < -eps ? 1.0 : p > eps ? 0.0 : 0.5 - p/(2*eps) - std::sin(Pi*p/eps)/(2*Pi);
		const auto x = g.CellCentre(i, j, k);
		const double side = (x[0] - c0[0])*nrm[0] + (x[1] - c0[1])*nrm[1] + (x[2] - c0[2])*nrm[2];
		if (side < 0) s.wet += H*cell;
		else { s.dry += H*cell; s.phantom += smooth*cell; if (p < 0) s.dryCells += 1; }
	}
	return s;
}

// A tank [0, 1]^d with a plane sheet through c0 (tilted by `tilt` about z from
// facing x) and liquid at rest on its -x side up to y = 0.5, or (`dynamic`) a
// column 0.6 high released two cells from the sheet, which runs up and sloshes
// against it.
void Leak(bool threeD, double tilt, double T, bool dynamic = false)
{
	using namespace Liquid;
	const int n = threeD ? 24 : 32;
	LiquidSetup s;
	s.grid.n = {{n, n, threeD ? n : 1}};
	s.grid.h = 1.0/n;
	s.grid.origin = {{0, 0, threeD ? 0.0 : -0.5/n}};
	const V3 c0{{0.5 + 0.3/n, 0.5, threeD ? 0.5 : 0.0}}, nrm{{std::cos(tilt), std::sin(tilt), 0}};
	const double level = 0.5;
	s.sheets.push_back(Rect(1.4, 1.4, 14, 14, c0, FacingX(tilt)));
	SolverOptions o;
	LiquidModel m;
	std::string error;
	const double t0 = Seconds();
	if (dynamic) {
		Shape col;
		col.type = Shape::Type::Box;
		col.lo = {{-1, -1, -1}};
		col.hi = {{c0[0] - 0.1*std::tan(tilt) - 2.0/n, 0.6, 2}};
		s.liquid.push_back(col);
	}
	Check(m.Initialize(s, o, 8, error), "leak tank", error);
	if (!dynamic) {
		const auto& g = m.GridSpec();
		std::vector<double> phi(g.Cells());
		for (int k = 0; k < g.n[2]; ++k) for (int j = 0; j < g.n[1]; ++j) for (int i = 0; i < g.n[0]; ++i) {
			const auto x = g.CellCentre(i, j, k);
			const double side = (x[0] - c0[0])*nrm[0] + (x[1] - c0[1])*nrm[1];
			phi[g.C(i, j, k)] = std::max(x[1] - level, side);
		}
		Check(m.SetLevelSet(std::move(phi), error), "leak level set", error);
	}
	const Sides start = Measure(m, c0, nrm);
	Sides worst;
	double force = 0, span = 0;
	std::size_t removed = 0;
	bool ok = m.Run(T, 1.0/30, [&](double t, const StepStats& st) {
		const Sides x = Measure(m, c0, nrm);
		worst.dry = std::max(worst.dry, x.dry);
		worst.phantom = std::max(worst.phantom, x.phantom);
		if (x.dryCells > worst.dryCells && std::getenv("SHEET_DEBUG")) {
			const auto& g = m.GridSpec();
			for (int k = 0; k < g.n[2]; ++k) for (int j = 0; j < g.n[1]; ++j) for (int i = 0; i < g.n[0]; ++i) {
				const auto c = g.CellCentre(i, j, k);
				const double side = (c[0] - c0[0])*nrm[0] + (c[1] - c0[1])*nrm[1] + (c[2] - c0[2])*nrm[2];
				if (side >= 0 && m.phi[g.C(i, j, k)] < 0) std::printf("    t %.3f dry wet cell %d %d %d phi %.3f h side %.3f h\n", t, i, j, k, m.phi[g.C(i, j, k)]/g.h, side/g.h);
			}
		}
		worst.dryCells = std::max(worst.dryCells, x.dryCells);
		removed += st.sheetParticlesRemoved;
		if (t > 0.5*T) {
			force += m.sheetStepImpulse[0][0]*nrm[0] + m.sheetStepImpulse[0][1]*nrm[1];
			span += st.dt;
		}
	}, error);
	Check(ok, "leak run", error);
	force /= span;
	const Sides end = Measure(m, c0, nrm);
	const double width = threeD ? 1.0 : m.GridSpec().h;
	const double hydro = 1000*9.81*level*level/2*width/std::cos(tilt);
	std::printf("  %s%s tilt %.1f, %.1f s: dry side %.2e of the volume at the start, at most %.2e (%g cells wet; the solver's smoothed measure %.2e), wet side "
		"%+.2e; mean load over the second half %.4g N against rho g H^2/(2 cos) = %.4g N (%+.1f%%); %zu particles removed; %.1f s\n",
		threeD ? "3-D" : "2-D", dynamic ? " sloshing" : "", tilt, T, start.dry/start.wet, worst.dry/start.wet, worst.dryCells, worst.phantom/start.wet, end.wet/start.wet - 1, force, hydro,
		100*(force/hydro - 1), removed, Seconds() - t0);
	Check(worst.dryCells == 0, "no cell on the dry side fills");
	// The dry side's share at the start is the half cell the interface at the sheet straddles (phi = the distance to the plane).
	if (dynamic) {
		// No liquid at the start on the dry side: what the measure finds there is the half cell beside the sheet
		// that the false interface straddles once the liquid has reached it.
		Check(worst.dry < 2e-2*start.wet, "the dry side holds no more than the false interface's half cell", std::to_string(worst.dry/start.wet));
		return;
	}
	Check(worst.dry <= start.dry*(1 + 1e-9), "the dry side's volume does not grow", std::to_string((worst.dry - start.dry)/start.wet));
	Check(std::fabs(end.wet/start.wet - 1) < 1e-2, "the wet side keeps its volume within 1%", std::to_string(end.wet/start.wet - 1));
	Check(std::fabs(force/hydro - 1) < 0.1, "the sheet's load is the hydrostatic thrust within 10%", std::to_string(force/hydro - 1));
}

void Leaks()
{
	std::printf("B: leakage\n");
	Leak(false, 0.0, 2.0);
	Leak(false, 0.3, 2.0);
	Leak(true, 0.3, 1.0);
	Leak(false, 0.3, 2.0, true);
	Leak(true, 0.3, 1.0, true);
}

// ---------------------------------------------------------------- C

double Paddle(bool sheet, double& noise)
{
	using namespace Liquid;
	const int n = 32;
	const double A = 0.02, f = 1.0, L = 0.3, w = 2*Pi*f;
	LiquidSetup s;
	s.grid.n = {{n, n, n}};
	s.grid.h = 1.0/n;
	s.gravity = {{0, 0, 0}};
	Shape fill;
	fill.type = Shape::Type::Plane;
	fill.point = {{0, 2, 0}};
	fill.axis = {{0, 1, 0}};
	s.liquid.push_back(fill);
	const V3 c0{{0.5 + 0.21/n, 0.5 + 0.13/n, 0.5 + 0.17/n}};
	if (sheet) {
		LiquidSheet sh = Rect(L, L, 24, 24, c0, FacingX(0));
		sh.path.amplitude = {{A, 0, 0}};
		sh.path.frequency = f;
		s.sheets.push_back(sh);
	} else {
		BodyShape box;
		box.type = BodyShape::Type::Box;
		box.size = {{2.0/n, L, L}};
		LiquidBody b = MakeBody(box, BodyMotion::Prescribed, 1, c0, s.gravity);
		b.amplitude = {{A, 0, 0}};
		b.frequency = f;
		s.bodies.push_back(b);
	}
	SolverOptions o;
	o.particles = false;
	LiquidModel m;
	std::string error;
	Check(m.Initialize(s, o, 8, error), "paddle", error);
	double sinc = 0, tt = 0, peak = 0;
	Check(m.Run(2/f, 1.0/30, [&](double t, const StepStats& st) {
		const double F = sheet ? m.sheetStepImpulse[0][0]/st.dt : m.bodyImpulse[0][0]/st.dt;
		sinc += F*std::sin(w*(t - 0.5*st.dt))*st.dt;
		tt += st.dt;
		peak = std::max(peak, std::fabs(F));
	}, error), "paddle run", error);
	sinc *= 2/tt;
	noise = peak/std::fabs(sinc);
	return sinc/(A*w*w);   // the added mass (the force is m_a A w^2 sin wt against the motion)
}

void Paddles()
{
	std::printf("C: paddle against the thin box\n");
	const double t0 = Seconds();
	double ns = 0, nb = 0;
	const double ms = Paddle(true, ns), mb = Paddle(false, nb);
	const double disk = 8.0/3*1000*std::pow(0.3/std::sqrt(Pi), 3);
	std::printf("  added mass: sheet %.4g kg, thin box %.4g kg (ratio %.3f; a disk of equal area unbounded %.4g); peak / amplitude "
		"sheet %.2f, box %.2f; %.1f s\n", ms, mb, ms/mb, disk, ns, nb, Seconds() - t0);
	Check(ms > 0 && mb > 0, "the force opposes the acceleration for both (positive added mass)");
	Check(std::fabs(ms/mb - 1) < 0.2, "the sheet's added mass is the thin box's within 20%", std::to_string(ms/mb));
}

// ---------------------------------------------------------------- D

V::Members TankParams(int n, std::uint64_t frames)
{
	return {{"frames", V::Unsigned(frames)}, {"domain_min", Vec(0, 0, 0)}, {"domain_size", Vec(1, 0.6, 0.4)},
		{"resolution", V::Unsigned(std::uint64_t(n))},
		{"liquid", V::ArrayValue({V::MapValue({{"type", V::String("box")}, {"min", Vec(-1, -1, -1)}, {"max", Vec(0.3, 0.45, 2)}})})}};
}
V PaddleSheet()
{
	return V::MapValue({{"name", V::String("paddle")}, {"size", V::ArrayValue({V::Float(0.3), V::Float(0.3)})},
		{"divisions", V::ArrayValue({V::Unsigned(6), V::Unsigned(6)})}, {"position", Vec(0.55, 0.2, 0.2)},
		{"orientation", Quat4(std::cos(Pi/4), 0, std::sin(Pi/4), 0)}, {"amplitude", Vec(0.03, 0, 0)}, {"frequency", V::Float(2)}});
}
V With(V::Members m, const char* key, V value)
{
	for (auto& e : m) if (e.first == key) { e.second = value; return V::MapValue(m); }
	m.emplace_back(key, value);
	return V::MapValue(m);
}

void Solver()
{
	std::printf("D: the solver\n");
	std::string error;
	V::Members p = TankParams(24, 5);
	p.emplace_back("sheets", V::ArrayValue({PaddleSheet()}));
	auto s = Make(LiquidSolverId);
	SolverDescription d;
	Check(s->Configure(V::MapValue(p), EmptySceneInputs(), d, error), "configure a prescribed sheet", error);
	Check(d.evidence.fidelity == "preview" && d.capabilities.fidelityLimit.find("sheets") != std::string::npos &&
		d.evidence.scope.find("M7d") != std::string::npos, "sheets label preview with the reason in the scope");
	bool condition = false;
	for (const auto& c : d.evidence.conditions) if (c.first == "sheets") condition = c.second == std::vector<std::string>{"prescribed"};
	Check(condition, "the sheets condition");
	Check(d.version == "m7m.1", "version m7m.1", d.version);
	{
		SolverDescription plain;
		Check(s->Configure(V::MapValue(TankParams(24, 5)), EmptySceneInputs(), plain, error) && !plain.effectiveParameters.Find("sheets") &&
			plain.evidence.fidelity == "predictive", "without sheets: no sheets key and the m7c label", error);
	}
	// A port sheet's ports are cloth.shell's (a direct connection needs no adapter).
	{
		V::Members q = TankParams(24, 5);
		q.emplace_back("sheets", V::ArrayValue({V::MapValue({{"name", V::String("curtain")}, {"motion", V::String("port")}})}));
		SolverDescription liquid, cloth;
		Check(s->Configure(V::MapValue(q), EmptySceneInputs(), liquid, error), "port sheet", error);
		auto c = Make(ClothSolverId);
		Check(c->Configure(V::MapValue({{"frames", V::Unsigned(5)}}), EmptySceneInputs(), cloth, error), "cloth", error);
		const PortDeclaration *accept = nullptr, *offer = nullptr, *state = nullptr, *load = nullptr;
		for (const auto& x : liquid.ports) { if (x.name == "sheet_state") accept = &x; if (x.name == "sheet_load") offer = &x; }
		for (const auto& x : cloth.ports) { if (x.name == "surface_state") state = &x; if (x.name == "surface_load") load = &x; }
		std::string why;
		Check(accept && offer && state && load && PortsCompatible(*state, *accept, why) && PortsCompatible(*offer, *load, why),
			"the sheet's ports match cloth's surface_state and surface_load", why);
		auto alone = Make(LiquidSolverId);
		DigestSink sink;
		Check(alone->Configure(V::MapValue(q), EmptySceneInputs(), liquid, error) && alone->Start(error) && !RunAll(*alone, sink, error) &&
			error.find("port") != std::string::npos, "a port sheet outside a group or feed is refused at its first step", error);
	}
	// Refusals.
	auto refused = [&](V::Members q, const std::string& what, const std::string& needle) {
		SolverDescription x;
		const bool bad = !s->Configure(V::MapValue(q), EmptySceneInputs(), x, error);
		Check(bad && error.find(needle) != std::string::npos, "refused: " + what, error);
	};
	{
		// m7m: a prescribed sheet with viscosity configures (a no-slip wall of the viscous solve); a staggered port
		// sheet with viscosity is refused (its load is the pressure only).
		V::Members q = p;
		q.emplace_back("viscosity", V::Float(1e-3));
		SolverDescription x;
		Check(s->Configure(V::MapValue(q), EmptySceneInputs(), x, error), "a prescribed sheet with viscosity configures (m7m)", error);
		V::Members r = TankParams(24, 5);
		r.emplace_back("sheets", V::ArrayValue({V::MapValue({{"name", V::String("f")}, {"motion", V::String("port")}})}));
		r.emplace_back("viscosity", V::Float(1e-3));
		refused(r, "a staggered port sheet with viscosity", "viscosity");
	}
	{
		V::Members q = TankParams(24, 5);
		q.emplace_back("sheets", V::ArrayValue({PaddleSheet(), PaddleSheet()}));
		refused(q, "duplicate sheet names", "unique");
		V::Members r = TankParams(24, 5);
		r.emplace_back("sheets", V::ArrayValue({V::MapValue({{"name", V::String("a")}, {"motion", V::String("port")}, {"port", V::String("body_state")}})}));
		refused(r, "a sheet port named like a body port", "unique");
		V::Members t = TankParams(24, 5);
		t.emplace_back("sheets", V::ArrayValue({V::MapValue({{"name", V::String("a")}, {"size", V::ArrayValue({V::Float(-1), V::Float(1)})}})}));
		refused(t, "a negative size", "size");
		V::Members u = TankParams(24, 5);
		u.emplace_back("sheets", V::ArrayValue({V::MapValue({{"name", V::String("a")}, {"motion", V::String("port")}, {"relaxation", V::Float(0)}})}));
		refused(u, "relaxation 0", "relaxation");
		V::Members w = TankParams(24, 5);
		w.emplace_back("sheets", V::ArrayValue({V::MapValue({{"name", V::String("a")}, {"colour", V::String("red")}})}));
		refused(w, "an unknown key", "unknown");
	}
	// The chunk field `sheet`.
	{
		const ParameterSchema& schema = LiquidParameterSchema();
		V params;
		std::vector<std::string> inputs;
		Check(TranslateSchemaChunk(schema, {{"sheet", {"curtain port load_port curtain_load relaxation 0.5",
			"paddle rect 0.3 0.3 divisions 6 6 at 0.55 0.2 0.2 orientation 0.7071 0 0.7071 0 amplitude 0.03 0 0 frequency 2"}}}, params, inputs, error) &&
			params.Find("sheets") && params.Find("sheets")->GetArray().size() == 2, "sheet lines translate", error);
		V::Members q = TankParams(24, 2);
		if (params.Find("sheets")) q.emplace_back("sheets", *params.Find("sheets"));
		SolverDescription x;
		Check(s->Configure(V::MapValue(q), EmptySceneInputs(), x, error), "the translated sheets configure", error);
		bool load = false;
		for (const auto& port : x.ports) if (port.name == "curtain_load" && port.offers) load = true;
		Check(load, "the translated load port is offered");
		Check(!TranslateSchemaChunk(schema, {{"sheet", {"a rect 0.3"}}}, params, inputs, error), "a sheet without its size is refused");
		Check(!TranslateSchemaChunk(schema, {{"sheet", {"a port colour red"}}}, params, inputs, error), "an unknown sheet option is refused");
	}
	// Threads and twins.
	DigestSink reference;
	for (int threads : {1, 3, 8, 8}) {
		auto x = Make(LiquidSolverId);
		SolverDescription dx;
		DigestSink sink;
		Check(x->Configure(With(p, "threads", V::Unsigned(std::uint64_t(threads))), EmptySceneInputs(), dx, error) && x->Start(error) &&
			RunAll(*x, sink, error), "run", error);
		if (threads == 1) reference = sink;
		else Check(sink.digests == reference.digests, std::to_string(threads) + " threads (and the twin) publish the bytes of one thread");
	}
	// Stop / restore and rollback.
	for (int streamed = 0; streamed < 2; ++streamed) {
		auto a = Make(LiquidSolverId);
		SolverDescription da;
		DigestSink first;
		Check(a->Configure(V::MapValue(p), EmptySceneInputs(), da, error) && a->Start(error), "configure", error);
		AdvanceResult r;
		Check(a->Advance(AdvanceRequest{}, first, nullptr, nullptr, r, error) && a->Advance(AdvanceRequest{}, first, nullptr, nullptr, r, error), "two frames", error);
		class StopAfter final : public IProgress {
		public:
			int calls = 0;
			bool Report(double, double, const std::string&) override { return ++calls < 4; }
		} stop;
		Check(a->Advance(AdvanceRequest{}, first, nullptr, &stop, r, error) && r.status == AdvanceResult::Status::Stopped, "stopped mid-segment", error);
		auto b = Make(LiquidSolverId);
		SolverDescription db;
		Check(b->Configure(V::MapValue(p), EmptySceneInputs(), db, error), "configure the restore", error);
		if (streamed) {
			MemoryCheckpointSink sink;
			Check(a->CheckpointTo(sink, error), "streamed checkpoint", error);
			MemoryCheckpointSource source(sink.bytes);
			Check(b->RestoreFrom(source, error), "streamed restore", error);
		} else {
			Bytes state;
			Check(a->Checkpoint(state, error) && b->Restore(state, error), "checkpoint and restore", error);
		}
		DigestSink rest;
		Check(RunAll(*b, rest, error), "finish after restore", error);
		auto merged = first.digests;
		for (const auto& e : rest.digests) merged[e.first] = e.second;
		Check(merged == reference.digests, std::string(streamed ? "streamed" : "in-memory") + " stop / restore with a sheet equals the uninterrupted run");
	}
	{
		auto rb = Make(LiquidSolverId);
		SolverDescription dr;
		DigestSink one, two;
		Check(rb->Configure(V::MapValue(p), EmptySceneInputs(), dr, error) && rb->Start(error), "rollback configure", error);
		AdvanceRequest q;
		q.mode = AdvanceRequest::Mode::MacroStep;
		q.macroEnd = dr.cache.interval;
		AdvanceResult r;
		Check(rb->Advance(q, one, nullptr, nullptr, r, error), "first", error);
		std::shared_ptr<const SolverStateToken> token;
		Check(rb->SaveState(token, error), "save", error);
		q.macroEnd = 3*dr.cache.interval;
		Check(rb->Advance(q, one, nullptr, nullptr, r, error) && rb->RestoreState(*token, error) && rb->Advance(q, two, nullptr, nullptr, r, error), "repeat", error);
		Check(one.digests.at({3, "surface"}) == two.digests.at({3, "surface"}) && two.digests.at({3, "surface"}) == reference.digests.at({3, "surface"}),
			"the repeated macro step after a rollback is identical");
	}
}

// ---------------------------------------------------------------- E

struct GroupRun {
	std::unique_ptr<SimulationGroup> group;
	bool ok = false;
	std::string error;
};

V::Members ClothParams(std::uint64_t frames, double density, unsigned threads)
{
	return {{"frames", V::Unsigned(frames)}, {"size_u", V::Float(0.44)}, {"size_v", V::Float(0.45)},
		{"vertices_u", V::Unsigned(9)}, {"vertices_v", V::Unsigned(9)}, {"origin", Vec(0.6123, 0.55, -0.02)},
		{"axis_u", Vec(0, 0, 1)}, {"axis_v", Vec(0, -1, 0)}, {"threads", V::Unsigned(threads)},
		{"material", V::MapValue({{"base", V::String("cotton-plain-weave")}, {"density", V::Float(density)}})},
		{"pins", V::ArrayValue({V::MapValue({{"select", V::String("v0")}})})}};
}

GroupRun Group(double T, unsigned liquidThreads, unsigned clothThreads, bool twoWay, bool start = true)
{
	GroupRun g;
	const auto frames = std::uint64_t(std::llround(T*30)) + 1;
	V::Members liquid = TankParams(24, frames);
	liquid.emplace_back("threads", V::Unsigned(liquidThreads));
	liquid.emplace_back("sheets", V::ArrayValue({V::MapValue({{"name", V::String("curtain")}, {"motion", V::String("port")}})}));
	GroupPolicy p;
	p.order = ExchangeOrder::GaussSeidel;
	p.memberOrder = {"pool", "curtain"};
	g.group = std::make_unique<SimulationGroup>();
	auto& G = *g.group;
	// A heavy curtain (500 kg/m^2: inside the stable range of the lagged exchange, docs section 6).
	g.ok = G.AddMember("pool", Make(LiquidSolverId), V::MapValue(liquid), g.error) &&
		G.AddMember("curtain", Make(ClothSolverId), V::MapValue(ClothParams(frames, 500, clothThreads)), g.error) &&
		G.Connect({"curtain", "surface_state", "pool", "sheet_state"}, g.error) &&
		(!twoWay || G.Connect({"pool", "sheet_load", "curtain", "surface_load"}, g.error)) &&
		G.Configure(p, EmptySceneInputs(), g.error) && (!start || G.Start(g.error));
	return g;
}

std::map<std::pair<std::int64_t,std::string>,std::string> Digests(const SimulationGroup& G, const char* member, std::int64_t from = 0)
{
	std::map<std::pair<std::int64_t,std::string>,std::string> x;
	for (const auto& e : G.Snapshot(member)->Entries()) if (e.index >= from) x[{e.index, e.output}] = e.digest;
	return x;
}

void Groups()
{
	std::printf("E: group with cloth.shell\n");
	const double t0 = Seconds();
	std::string e;
	GroupRun a = Group(0.6, 8, 4, true), b = Group(0.6, 8, 4, true), c = Group(0.6, 1, 1, true);
	Check(a.ok && b.ok && c.ok, "the groups configure", a.error + b.error + c.error);
	if (!(a.ok && b.ok && c.ok)) return;
	Check(a.group->MemberFidelity("pool") == "preview" && a.group->MemberFidelity("curtain") == "preview", "both members are preview");
	for (GroupRun* g : {&a, &b, &c}) while (g->ok && !g->group->Finished()) { g->ok = g->group->StepMacro(e); Check(g->ok, "the group completes", e); }
	for (const char* m : {"pool", "curtain"}) {
		Check(Digests(*a.group, m) == Digests(*b.group, m), std::string("twin group runs publish the same bytes: ") + m);
		Check(Digests(*a.group, m) == Digests(*c.group, m), std::string("1-thread members publish the bytes of 8 and 4: ") + m);
	}
	// The curtain moved (the load reached it) and stayed finite.
	{
		const auto s = a.group->Snapshot("curtain");
		const std::int64_t last = std::int64_t(std::llround(0.6*30));
		std::shared_ptr<const Bytes> f0, f1;
		std::string why;
		MeshFrame m0, m1;
		const StaticPayloadResolver res = [&](const std::string& dg, std::size_t bud, std::shared_ptr<const Bytes>& out, std::string& w) {
			return s->ReadStatic(dg, bud, out, w) == FrameStatus::Ready; };
		Check(s->Read(0, "surface", budget, f0, why) == FrameStatus::Ready && s->Read(last, "surface", budget, f1, why) == FrameStatus::Ready &&
			DecodeMesh(*f0, budget, res, m0, why) && DecodeMesh(*f1, budget, res, m1, why), "curtain frames", why);
		double moved = 0;
		bool finite = true;
		for (std::size_t k = 0; k < m1.positions.size() && k < m0.positions.size(); ++k) {
			float x0, x1;
			std::memcpy(&x0, &m0.positions[k], 4);
			std::memcpy(&x1, &m1.positions[k], 4);
			finite = finite && std::isfinite(x1);
			moved = std::max(moved, double(std::fabs(x1 - x0)));
		}
		std::printf("  the curtain moved by up to %.3f m in 0.6 s\n", moved);
		Check(finite && moved > 1e-3 && moved < 0.5, "the liquid pushes the curtain (by a finite amount)", std::to_string(moved));
	}
	// The group checkpoint resumes byte for byte.
	{
		GroupRun x = Group(0.6, 8, 4, true, true);
		for (int k = 0; k < 6 && x.ok; ++k) Check(x.group->StepMacro(e), "first macro steps", e);
		MemoryCheckpointSink sink;
		Check(x.group->CheckpointTo(sink, e), "group checkpoint", e);
		GroupRun y = Group(0.6, 8, 4, true, false);
		MemoryCheckpointSource source(sink.bytes);
		Check(y.ok && y.group->RestoreFrom(source, e), "group restore", e);
		while (y.ok && !y.group->Finished()) Check(y.group->StepMacro(e), "resumed macro", e);
		for (const char* m : {"pool", "curtain"}) {
			auto ref = Digests(*a.group, m, 7);
			Check(!ref.empty() && ref == Digests(*y.group, m, 7), std::string("the resumed group publishes the frames byte for byte: ") + m);
		}
	}
	// One-way: the cloth moves the liquid and receives no load; its frames are the cloth's alone.
	{
		GroupRun one = Group(0.3, 8, 4, false);
		Check(one.ok, "one-way group", one.error);
		while (one.ok && !one.group->Finished()) Check(one.group->StepMacro(e), "one-way macro", e);
		auto cloth = Make(ClothSolverId);
		SolverDescription d;
		DigestSink sink;
		Check(cloth->Configure(V::MapValue(ClothParams(10, 500, 4)), EmptySceneInputs(), d, e) && cloth->Start(e) && RunAll(*cloth, sink, e), "cloth alone", e);
		std::map<std::pair<std::int64_t,std::string>,std::string> alone(sink.digests.begin(), sink.digests.end());
		Check(one.ok && Digests(*one.group, "curtain") == alone, "one-way: the cloth's frames are those of the cloth alone");
	}
	std::printf("  groups %.1f s\n", Seconds() - t0);
}
}

int Run(int argc, char** argv)
{
	(void)argc; (void)argv;
	std::string error;
	Check(RegisterLiquidSolver(error), "register liquid.mac", error);
	Check(RegisterClothSolver(error), "register cloth.shell", error);
	const double t0 = Seconds();
	Crossings();
	Leaks();
	Paddles();
	Solver();
	Groups();
	std::printf("LiquidSheetTest: %.1f s\n", Seconds() - t0);
	if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
	std::printf("LiquidSheetTest: all checks passed\n");
	return 0;
}

} // namespace Suite_LiquidSheetTest

// ============================================================================
//  Sub-suite: LiquidSheetViscosityTest (from LiquidSheetViscosityTest.cpp)
// ============================================================================
namespace Suite_LiquidSheetViscosityTest {
// liquid.mac: viscosity with sheets (simulation M7m, docs/SIMULATION_SOLVER_CONTRACT.md; preview) and
// the 3-D momentum audit of the coupled liquid, sheet and rigid-body exchange.
//
//   A  a honey layer flowing down a tilted held sheet (2-D, gravity at 0.3 rad to the sheet's
//      normal, the sheet off the lattice) against the same layer on a rigid floor at the same
//      height: the layer's flux at the middle within 5% of the floor's (both reported against
//      the Nusselt film's g sin(a) d^3 / (3 nu))
//   B  no viscous coupling across a held sheet: honey moving along it above, at rest below; the
//      layer below stays at rest (its largest speed under 1% of the upper layer's), the upper
//      one is slowed by the sheet's no-slip
//   C  momentum closure with a free sheet (3-D, no gravity, the liquid clear of the walls): a
//      tilted light sheet moving obliquely through honey; liquid, face liquid and sheet keep
//      their momentum on all three axes (to 1% of the sheet's initial momentum), with viscosity
//      and without
//   D  the 3-D audit of the liquid, a coupled sheet and a coupled rigid body together (no
//      gravity, clear of the walls), the body translating, then also spinning: the total momentum
//      on each axis, and the body's angular impulse about its centre of mass against its change
//      of angular momentum; the total angular momentum about the body's centre is reported
//   E  refusal: a staggered port sheet with viscosity


namespace {
using namespace RISE::Simulation;
using namespace RISE::Simulation::Liquid;
int failures = 0;
bool verbose = false;

void Check(bool condition, const std::string& what, const std::string& detail = {})
{
	if (!condition) { ++failures; std::cerr << "FAIL: " << what << " " << detail << "\n"; }
}
double Seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// A flat sheet through `centre` spanned by u and w (unit vectors; half sizes su, sw), nu x nw vertices,
// implicitly coupled with a lumped mass sigma (kg/m^2) and no stiffness; `held`: every vertex fixed.
LiquidSheet MakeSheet(const V3& centre, const V3& u, const V3& w, double su, double sw, int nu, int nw, double sigma, bool held,
	const V3& velocity = {{0, 0, 0}})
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
			sh.v.push_back(held ? 0.0 : velocity[std::size_t(k)]);
		}
	}
	for (int j = 0; j + 1 < nw; ++j) for (int i = 0; i + 1 < nu; ++i) {
		const std::uint32_t p = std::uint32_t(i + nu*j), q = p + 1, r = p + std::uint32_t(nu) + 1, s = p + std::uint32_t(nu);
		for (std::uint32_t k : {p, q, r, p, r, s}) sh.triangles.push_back(k);
	}
	const std::size_t n = sh.x.size()/3;
	const double area = 4*su*sw;
	sh.dyn.mass.assign(n, sigma*area/double(n));
	sh.dyn.fixed.assign(n, held ? 1 : 0);
	sh.dyn.force.assign(3*n, 0.0);
	sh.dyn.x0 = sh.x;
	sh.dyn.xe = sh.x;
	return sh;
}

Shape Box(const V3& lo, const V3& hi)
{
	Shape s;
	s.type = Shape::Type::Box;
	s.lo = lo;
	s.hi = hi;
	return s;
}

SolverOptions Options()
{
	SolverOptions o;
	o.particles = false;
	return o;
}

// ---------------------------------------------------------------- A, B: 2-D layers

struct Layer {
	int nx = 96, ny = 24;
	double L = 0.2, y0 = 0, d = 0.0125, alpha = 0.3, mu = 10, rho = 1400;
};

LiquidSetup LayerSetup(const Layer& c)
{
	LiquidSetup s;
	s.grid.n = {{c.nx, c.ny, 1}};
	s.grid.h = c.L/c.nx;
	s.grid.origin = {{0, 0, -0.5*s.grid.h}};
	s.gravity = {{9.81*std::sin(c.alpha), -9.81*std::cos(c.alpha), 0}};
	s.density = c.rho;
	s.viscosity = c.mu;
	return s;
}

// The flux along x through the column at the middle (above y0) and the liquid's largest speed below y0.
void Profile(const LiquidModel& m, double y0, double& flux, double& below, double& above)
{
	const Grid& g = m.GridSpec();
	const int i = g.n[0]/2;
	flux = 0;
	below = above = 0;
	for (int j = 0; j < g.n[1]; ++j) {
		const double y = g.origin[1] + (j + 0.5)*g.h;
		const std::size_t c = g.C(i, j, 0);
		const double ux = 0.5*(m.u.u[0][g.F(0, i, j, 0)] + m.u.u[0][g.F(0, i + 1, j, 0)]);
		if (y > y0 && m.phi[c] < 0) flux += ux*g.h*std::min(1.0, std::max(0.0, 0.5 - m.phi[c]/g.h));
	}
	for (int j = 0; j < g.n[1]; ++j) for (int ii = 0; ii < g.n[0]; ++ii) {
		const double y = g.origin[1] + (j + 0.5)*g.h;
		if (!(m.phi[g.C(ii, j, 0)] < 0)) continue;
		const double ux = 0.5*(m.u.u[0][g.F(0, ii, j, 0)] + m.u.u[0][g.F(0, ii + 1, j, 0)]);
		const double uy = 0.5*(m.u.u[1][g.F(1, ii, j, 0)] + m.u.u[1][g.F(1, ii, j + 1, 0)]);
		const double sp = std::sqrt(ux*ux + uy*uy);
		if (y < y0) below = std::max(below, sp); else above = std::max(above, sp);
	}
}

void HeldLayer()
{
	std::printf("A: a honey layer down a tilted held sheet against a rigid floor\n");
	Layer c;
	const double h = c.L/c.nx;
	c.y0 = 6.3*h;
	const double nu = c.mu/c.rho, T = 0.08;
	const double nusselt = 9.81*std::sin(c.alpha)*c.d*c.d*c.d/(3*nu);
	double flux[2] = {0, 0};
	for (int sheet = 0; sheet < 2; ++sheet) {
		const double t0 = Seconds();
		LiquidSetup s = LayerSetup(c);
		s.liquid.push_back(Box({{-1, c.y0, -1}}, {{2, c.y0 + c.d, 1}}));
		if (sheet) s.sheets.push_back(MakeSheet({{0.5*c.L, c.y0, 0}}, {{1, 0, 0}}, {{0, 0, 1}}, 0.55*c.L, 2*h, 41, 3, 0.2, true));
		else s.solids.push_back(Box({{-1, -1, -1}}, {{2, c.y0, 1}}));
		LiquidModel m;
		std::string error;
		Check(m.Initialize(s, Options(), 4, error), "layer model", error);
		if (sheet) m.ResetSheetDynamics();
		Check(m.ProjectState(error), "layer projection", error);
		Check(m.Run(T, 1.0/120, nullptr, error), sheet ? "layer on the sheet" : "layer on the floor", error);
		double below, above;
		Profile(m, c.y0, flux[sheet], below, above);
		std::printf("  %s: flux %.4e m^2/s (Nusselt %.4e: %+.2f%%), %.1f s\n", sheet ? "held sheet " : "rigid floor", flux[sheet], nusselt,
			100*(flux[sheet]/nusselt - 1), Seconds() - t0);
		if (sheet) {
			std::printf("  largest speed below the sheet %.2e m/s\n", below);
			Check(below == 0, "no liquid below the held sheet");
		}
	}
	const double rel = flux[1]/flux[0] - 1;
	std::printf("  sheet / floor - 1: %+.2f%%\n", 100*rel);
	Check(std::fabs(rel) < 0.05, "the layer on the held sheet flows as on the rigid floor (5%)", std::to_string(rel));
	Check(std::fabs(flux[0]/nusselt - 1) < 0.15, "the floor's layer is near the Nusselt film");
}

void NoCoupling()
{
	std::printf("B: no viscous coupling across a held sheet\n");
	Layer c;
	c.alpha = 0;
	const double h = c.L/c.nx;
	c.y0 = 8.3*h;
	LiquidSetup s = LayerSetup(c);
	s.liquid.push_back(Box({{-1, -1, -1}}, {{2, c.y0 + c.d, 1}}));
	s.sheets.push_back(MakeSheet({{0.5*c.L, c.y0, 0}}, {{1, 0, 0}}, {{0, 0, 1}}, 0.55*c.L, 2*h, 41, 3, 0.2, true));
	LiquidModel m;
	std::string error;
	Check(m.Initialize(s, Options(), 4, error), "two-layer model", error);
	m.ResetSheetDynamics();
	const Grid& g = m.GridSpec();
	const double u0 = 0.02;
	for (int j = 0; j < g.n[1]; ++j) for (int i = 1; i < g.n[0]; ++i)
		if (g.origin[1] + (j + 0.5)*g.h > c.y0) m.u.u[0][g.F(0, i, j, 0)] = u0;
	Check(m.ProjectState(error), "two-layer projection", error);
	double f0, b0, a0;
	Profile(m, c.y0, f0, b0, a0);
	Check(m.Run(0.05, 1.0/120, nullptr, error), "two layers", error);
	double f1, b1, a1;
	Profile(m, c.y0, f1, b1, a1);
	std::printf("  upper flux %.3e -> %.3e m^2/s; largest speed below the sheet %.2e -> %.2e m/s (%.2e of u0)\n", f0, f1, b0, b1, b1/u0);
	Check(b1 < 0.01*u0, "the layer below a held sheet stays at rest", std::to_string(b1/u0));
	Check(f1 < 0.9*f0, "the sheet's no-slip slows the layer above it");
}

// ---------------------------------------------------------------- C, D: 3-D audits

struct Audit3 {
	bool viscous = true, sheet = true, body = false, spin = false;
	int n = 20;
	double L = 0.1, T = 0.04, sigma = 3, half = 0.6;   // half: the sheet's half size over L (0.6: across the tank, no free edge in it)
	int verts = 21;
};

V3 Total(const LiquidModel& m, V3& liquid)
{
	const Grid& g = m.GridSpec();
	V3 p = m.FluidMomentum();
	liquid = p;
	const double scale = m.Setup().density*g.h*g.h*g.h;
	std::vector<double> theta;
	m.SheetFaceTheta(theta);
	for (std::size_t k = 0; k < m.SheetFaces().size(); ++k) p[std::size_t(m.SheetFaces()[k].axis)] += scale*theta[k]*m.SheetFaces()[k].cover*m.SheetFaces()[k].velocity;   // the closed part (m7i)
	for (const LiquidSheet& sh : m.sheets)
		for (std::size_t q = 0; q < sh.Vertices(); ++q) for (int a = 0; a < 3; ++a) p[std::size_t(a)] += sh.dyn.mass[q]*sh.v[3*q + std::size_t(a)];
	for (const LiquidBody& b : m.bodies) for (int a = 0; a < 3; ++a) p[std::size_t(a)] += b.state.mass*b.state.v[std::size_t(a)];
	return p;
}

// The angular momentum about c: the liquid's (faces, weights as FluidMomentum's), the sheet's vertices, the body's.
V3 Angular(const LiquidModel& m, const V3& c)
{
	const Grid& g = m.GridSpec();
	const double scale = m.Setup().density*g.h*g.h*g.h;
	V3 L{{0, 0, 0}};
	auto addP = [&](const V3& x, const V3& p) {
		const V3 r{{x[0] - c[0], x[1] - c[1], x[2] - c[2]}};
		L[0] += r[1]*p[2] - r[2]*p[1];
		L[1] += r[2]*p[0] - r[0]*p[2];
		L[2] += r[0]*p[1] - r[1]*p[0];
	};
	for (int a = 0; a < 3; ++a) {
		const auto d = g.FaceDims(a);
		for (int k = 0; k < d[2]; ++k) for (int j = 0; j < d[1]; ++j) for (int i = 0; i < d[0]; ++i) {
			const int idx[3] = {i, j, k};
			if (idx[a] == 0 || idx[a] == g.n[a]) continue;
			const std::size_t f = g.F(a, i, j, k);
			const double A = m.fraction[a][f];
			if (!(A > 0)) continue;
			int lo[3] = {i, j, k};
			--lo[a];
			const double pl = m.phi[g.C(lo[0], lo[1], lo[2])], pr = m.phi[g.C(i, j, k)];
			double w = 0;
			if (pl < 0 && pr < 0) w = A;
			else if (pl < 0) w = A*std::min(1.0, std::max(1e-3, pl/(pl - pr)));
			else if (pr < 0) w = A*std::min(1.0, std::max(1e-3, pr/(pr - pl)));
			if (w == 0) continue;
			V3 p{{0, 0, 0}};
			p[std::size_t(a)] = scale*w*m.u.u[a][f];
			addP(g.FaceCentre(a, i, j, k), p);
		}
	}
	for (const LiquidSheet& sh : m.sheets)
		for (std::size_t q = 0; q < sh.Vertices(); ++q)
			addP({{sh.x[3*q], sh.x[3*q + 1], sh.x[3*q + 2]}}, {{sh.dyn.mass[q]*sh.v[3*q], sh.dyn.mass[q]*sh.v[3*q + 1], sh.dyn.mass[q]*sh.v[3*q + 2]}});
	for (const LiquidBody& b : m.bodies) {
		const V3 Lb = b.state.AngularMomentum();   // about the origin
		const V3 x = b.state.x;
		const V3 mv{{b.state.mass*b.state.v[0], b.state.mass*b.state.v[1], b.state.mass*b.state.v[2]}};
		// about c: L_origin - c x (m v)
		L[0] += Lb[0] - (c[1]*mv[2] - c[2]*mv[1]);
		L[1] += Lb[1] - (c[2]*mv[0] - c[0]*mv[2]);
		L[2] += Lb[2] - (c[0]*mv[1] - c[1]*mv[0]);
		(void)x;
	}
	return L;
}

struct AuditResult { double linear = 0, reference = 0, torque = 0, angular = 0, angularReference = 0, spinChange = 0; bool ok = false; };

AuditResult RunAudit(const Audit3& a)
{
	AuditResult r;
	LiquidSetup s;
	s.grid.n = {{a.n, a.n, a.n}};
	s.grid.h = a.L/a.n;
	s.gravity = {{0, 0, 0}};
	s.density = 1400;
	s.viscosity = a.viscous ? 5.0 : 0.0;
	s.liquid.push_back(Box({{0.25*a.L, 0.25*a.L, 0.25*a.L}}, {{0.75*a.L, 0.75*a.L, 0.75*a.L}}));
	const V3 vs{{0.004, 0.003, -0.005}};
	if (a.sheet) {
		// Axis-aligned (normal y, off the lattice): the face liquid moves with the sheet along its normal only
		// (LiquidModel::SheetFaceMass), which for a tilted sheet drops the tangential part of that liquid's
		// momentum along the face's axis (m7g, by design), so only an axis-aligned sheet's exchange closes exactly.
		V3 u{{1, 0, 0}}, w{{0, 0, 1}};
		auto unit = [](V3& x) { const double l = std::sqrt(x[0]*x[0] + x[1]*x[1] + x[2]*x[2]); for (double& c : x) c /= l; };
		unit(u);
		const double uw = u[0]*w[0] + u[1]*w[1] + u[2]*w[2];
		for (int k = 0; k < 3; ++k) w[std::size_t(k)] -= uw*u[std::size_t(k)];
		unit(w);
		const double x0 = 0.5;
		s.sheets.push_back(MakeSheet({{x0*a.L, 0.53*a.L, 0.5*a.L}}, u, w, a.half*a.L, a.half*a.L, a.verts, a.verts, a.sigma, false, vs));
	}
	if (a.body) {
		BodyShape sh;
		sh.type = BodyShape::Type::Sphere;
		sh.radius = 0.07*a.L;
		const double vol = 4.0/3.0*3.14159265358979323846*std::pow(sh.radius, 3);
		LiquidBody b = MakeBody(sh, BodyMotion::Dynamic, 700*vol, {{0.56*a.L, 0.38*a.L, 0.48*a.L}}, s.gravity);
		b.state.v = {{-0.003, 0.002, 0.004}};
		if (a.spin) {
			const V3 omega{{0.3, -0.2, 0.4}};
			for (int k = 0; k < 3; ++k) b.state.pi[std::size_t(k)] = b.state.moments[std::size_t(k)]*omega[std::size_t(k)];
		}
		s.bodies.push_back(b);
	}
	LiquidModel m;
	std::string error;
	// The interface's own changes (the reinitialisation, the volume correction) move the free surface's
	// weights of the measured momentum; slow motions keep the transport's share (quadratic in the speed) small.
	SolverOptions o = Options();
	o.volumeCorrection = false;
	o.reinit = ReinitScheme::None;
	if (!m.Initialize(s, o, 4, error)) { Check(false, "audit model", error); return r; }
	if (a.sheet) m.ResetSheetDynamics();
	if (!m.ProjectState(error)) { Check(false, "audit projection", error); return r; }
	V3 liq;
	const V3 p0 = Total(m, liq);
	const V3 c0 = a.body ? m.bodies[0].state.x : V3{{0.5*a.L, 0.5*a.L, 0.5*a.L}};
	const V3 L0 = Angular(m, c0);
	double ref = 0;
	if (a.sheet) { double sm = 0; for (double x : m.sheets[0].dyn.mass) sm += x; ref = std::max(ref, sm*std::sqrt(vs[0]*vs[0] + vs[1]*vs[1] + vs[2]*vs[2])); }
	V3 Lb0{{0, 0, 0}};
	if (a.body) {
		const LiquidBody& b = m.bodies[0];
		ref = std::max(ref, b.state.mass*std::sqrt(b.state.v[0]*b.state.v[0] + b.state.v[1]*b.state.v[1] + b.state.v[2]*b.state.v[2]));
		const V3 lo = b.state.AngularMomentum();
		const V3 mv{{b.state.mass*b.state.v[0], b.state.mass*b.state.v[1], b.state.mass*b.state.v[2]}};
		const V3& x = b.state.x;
		Lb0 = {{lo[0] - (x[1]*mv[2] - x[2]*mv[1]), lo[1] - (x[2]*mv[0] - x[0]*mv[2]), lo[2] - (x[0]*mv[1] - x[1]*mv[0])}};   // about its centre
		m.ResetBodyImpulses();
	}
	r.reference = ref;
	double worst = 0;
	const double dt = 1.0/240;
	for (double t = 0; t < a.T - 1e-12; t += dt) {
		if (!m.Run(dt, dt, nullptr, error)) { Check(false, "audit run", error); return r; }
		const V3 p = Total(m, liq);
		if (verbose) {
			V3 sp{{0, 0, 0}};
			for (const LiquidSheet& sh : m.sheets) for (std::size_t q = 0; q < sh.Vertices(); ++q) for (int k = 0; k < 3; ++k) sp[std::size_t(k)] += sh.dyn.mass[q]*sh.v[3*q + std::size_t(k)];
			std::printf("    t %.4f total %+.3e %+.3e %+.3e liquid %+.3e %+.3e %+.3e sheet %+.3e %+.3e %+.3e\n", m.Time(), p[0] - p0[0], p[1] - p0[1], p[2] - p0[2],
				liq[0], liq[1], liq[2], sp[0], sp[1], sp[2]);
		}
		for (int k = 0; k < 3; ++k) worst = std::max(worst, std::fabs(p[std::size_t(k)] - p0[std::size_t(k)])/ref);
	}
	r.linear = worst;
	const V3 L1 = Angular(m, c0);
	double lref = 0, ldiff = 0;
	for (int k = 0; k < 3; ++k) { lref = std::max(lref, std::fabs(L0[std::size_t(k)])); ldiff = std::max(ldiff, std::fabs(L1[std::size_t(k)] - L0[std::size_t(k)])); }
	r.angular = lref > 0 ? ldiff/lref : 0;
	if (a.body) {
		const LiquidBody& b = m.bodies[0];
		const V3 lo = b.state.AngularMomentum();
		const V3 mv{{b.state.mass*b.state.v[0], b.state.mass*b.state.v[1], b.state.mass*b.state.v[2]}};
		const V3& x = b.state.x;
		const V3 Lb1{{lo[0] - (x[1]*mv[2] - x[2]*mv[1]), lo[1] - (x[2]*mv[0] - x[0]*mv[2]), lo[2] - (x[0]*mv[1] - x[1]*mv[0])}};
		double tw = 0, tref = 0;
		for (int k = 0; k < 3; ++k) {
			const double dL = Lb1[std::size_t(k)] - Lb0[std::size_t(k)];
			tw = std::max(tw, std::fabs(dL - m.bodyAccumulated[0][std::size_t(3 + k)]));
			tref = std::max(tref, std::fabs(Lb0[std::size_t(k)]));
			r.spinChange = std::max(r.spinChange, std::fabs(dL));
		}
		r.torque = tref > 0 ? tw/tref : (r.spinChange > 0 ? tw/r.spinChange : 0);
	}
	r.ok = true;
	return r;
}

void FreeSheet()
{
	std::printf("C: momentum closure with a free sheet in honey (3-D, no gravity)\n");
	for (bool viscous : {true, false}) {
		const double t0 = Seconds();
		Audit3 a;
		a.viscous = viscous;
		if (std::getenv("LSV_HALF")) { a.half = std::atof(std::getenv("LSV_HALF")); a.verts = 7; }   // e.g. 0.12: free edges in the liquid
		const AuditResult r = RunAudit(a);
		std::printf("  %s: momentum audit %.2e of the sheet's initial momentum (worst axis, every step), %.1f s\n",
			viscous ? "viscous" : "inviscid", r.linear, Seconds() - t0);
		Check(r.ok && r.linear < 0.01, std::string("liquid, face liquid and the free sheet keep their momentum (") + (viscous ? "viscous" : "inviscid") + ")",
			std::to_string(r.linear));
	}
}

void ThreeWay()
{
	std::printf("D: 3-D audit, liquid + coupled sheet + coupled rigid body (no gravity)\n");
	for (int variant = 0; variant < 3; ++variant) {
		const double t0 = Seconds();
		Audit3 a;
		a.body = true;
		a.spin = variant >= 1;
		a.viscous = variant != 2;
		const AuditResult r = RunAudit(a);
		std::printf("  %s%s: linear audit %.2e (worst axis, of the largest initial momentum), body torque impulse against its d(I w) %.2e, "
			"|d(I w)| %.3e N m s, total angular momentum about the body's centre changed by %.2e of its start, %.1f s\n",
			a.spin ? "translating and spinning" : "translating", a.viscous ? ", viscous" : ", inviscid", r.linear, r.torque, r.spinChange, r.angular, Seconds() - t0);
		Check(r.ok && r.linear < 0.01, "liquid, sheet and body keep their momentum on all three axes", std::to_string(r.linear));
		if (a.spin) Check(r.ok && r.torque < 1e-6, "the body's offered torque impulse is its change of angular momentum about its centre", std::to_string(r.torque));
	}
}

void Refusal()
{
	std::printf("E: refusal\n");
	LiquidSetup s;
	s.grid.n = {{8, 8, 8}};
	s.grid.h = 0.1/8;
	s.viscosity = 1;
	s.liquid.push_back(Box({{0, 0, 0}}, {{0.1, 0.05, 0.1}}));
	LiquidSheet sh = MakeSheet({{0.05, 0.06, 0.05}}, {{1, 0, 0}}, {{0, 0, 1}}, 0.04, 0.04, 3, 3, 0.2, false);
	sh.implicit = false;
	sh.dyn = SheetDynamics();
	s.sheets.push_back(sh);
	LiquidModel m;
	std::string error;
	Check(!m.Initialize(s, Options(), 1, error), "a staggered port sheet with viscosity is refused");
	std::printf("  %s\n", error.c_str());
}
} // namespace

int Run(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	for (int i = 1; i < argc; ++i) if (!std::strcmp(argv[i], "-v")) verbose = true;
	const double t0 = Seconds();
	const char* only = std::getenv("LSV_ONLY");
	auto run = [&](char c, void (*f)()) { if (!only || std::strchr(only, c)) f(); };
	run('A', HeldLayer);
	run('B', NoCoupling);
	run('C', FreeSheet);
	run('D', ThreeWay);
	run('E', Refusal);
	std::printf("%s (%.1f s)\n", failures ? "FAILED" : "all passed", Seconds() - t0);
	return failures ? 1 : 0;
}

} // namespace Suite_LiquidSheetViscosityTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "LiquidSheetTest") == 0) {
		++ran;
		std::printf("\n--- [LiquidSheetTest] ---\n");
		const int rc = Suite_LiquidSheetTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite LiquidSheetTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "LiquidSheetViscosityTest") == 0) {
		++ran;
		std::printf("\n--- [LiquidSheetViscosityTest] ---\n");
		const int rc = Suite_LiquidSheetViscosityTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite LiquidSheetViscosityTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== LiquidSheetSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
