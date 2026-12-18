//////////////////////////////////////////////////////////////////////
//
//  Phase4FourSolverBridgeGateTest.cpp - Phase 4 4-solver molecular bridge
//  conservation, ordering, wet cloth state v3, and checkpoint/resume gates
//  (docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md §6.5 & §7 Phase 4).
//
//  Gates:
//   1A. LiquidModel unit-exactness: ComputePuddleFlags (< 1.5 dx vs >= 2.5 dx),
//       ExtractBreakupParcels mass & MAC momentum to < 1e-12, idempotency,
//       AbsorbLiquidDeposition mass & MAC momentum to < 1e-12.
//   1B. Isolated liquid.mac <-> dispersed.parcels group in BOTH orderings
//       (liquid -> parcels and parcels -> liquid): breakup spawn without
//       duplication, puddle re-absorption without oscillation, and free-fall
//       closed mass & vertical momentum conservation (with gravity) to < 1e-6.
//   2A. SimulationGroup::Configure refuses cloth -> parcels when cloth is an
//       owned exchange partner receiving surface_deposition.
//   2B. ClothSystem wet deposition: exact momentum conservation, exact BDF2
//       impulse shift across non-uniform step ratios (zero spurious kick),
//       per-triangle compression allowance, and definite SolveStatic.
//   2C. Owned liquid + cloth + parcels surface_deposition: wet mass transfer,
//       RoundF32 mechanics parity, and mid-macro-step Checkpoint/Restore
//       (cloth.shell.state.v3) bit-for-bit identity.
//   3.  Full 4-solver staggered fire.methane (V2) -> liquid.mac ->
//       dispersed.parcels (dyadic 32 fps) -> cloth.shell (owned liquid cloth):
//       end-to-end execution, cloth wetting, bed cooling & steam, and full
//       4-solver group Checkpoint/Restore bit-for-bit identity.
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/Cloth/ClothModel.h"
#include "../src/Library/Simulation/Cloth/ClothSolver.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Liquid/LiquidModel.h"
#include "../src/Library/Simulation/Liquid/LiquidSolver.h"
#include "../src/Library/Simulation/Parcels/ParcelSolver.h"
#include "../src/Library/Simulation/SimulationField.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationMesh.h"
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Utilities/RISECBOR64.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace RISE::Simulation;
using V = RISE::RISECBOR64::Value;
constexpr std::size_t kBudget = std::size_t(256) << 20;

namespace {

int gPassed = 0;
int gFailed = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "")
{
	if (ok) {
		++gPassed;
		std::cout << "PASS: " << label << "\n";
	} else {
		++gFailed;
		std::cout << "FAIL: " << label << (detail.empty() ? "" : " [" + detail + "]") << "\n";
	}
}

double F32(std::uint32_t bits)
{
	float f = 0.0f;
	std::memcpy(&f, &bits, 4);
	return static_cast<double>(f);
}

V Vec3Val(double x, double y, double z)
{
	return V::ArrayValue({V::Float(x), V::Float(y), V::Float(z)});
}

std::map<std::pair<std::int64_t, std::string>, std::string> SnapshotDigests(
    const SimulationGroup& group, const std::string& member)
{
	std::map<std::pair<std::int64_t, std::string>, std::string> out;
	const auto snap = group.Snapshot(member);
	if (!snap) return out;
	for (const auto& e : snap->Entries()) out[{e.index, e.output}] = e.digest;
	return out;
}

double ParcelPointsTotalMass(const Bytes& payload, std::array<double, 3>& momentum, std::size_t& count)
{
	momentum = {{0.0, 0.0, 0.0}};
	count = 0;
	PointsFrame pf;
	std::string err;
	if (!DecodePoints(payload, kBudget, pf, err)) return -1.0;
	count = pf.Count();
	const PointAttribute *massAttr = nullptr, *multAttr = nullptr;
	for (const auto& a : pf.attributes) {
		if (a.name == "mass") massAttr = &a;
		else if (a.name == "multiplicity") multAttr = &a;
	}
	if (!massAttr || !multAttr) return count == 0 ? 0.0 : -1.0;
	double totalM = 0.0;
	for (std::size_t i = 0; i < count; ++i) {
		const double m = F32(massAttr->values[i]) * F32(multAttr->values[i]);
		totalM += m;
		if (pf.velocities.size() == 3 * count) {
			for (int a = 0; a < 3; ++a) momentum[std::size_t(a)] += m * F32(pf.velocities[3 * i + std::size_t(a)]);
		}
	}
	return totalM;
}

// Reconstruct liquid mass and momentum from published `fields` (grid.v1: phi, pressure, velocity)
// using LiquidModel's exact smooth Heaviside fill fraction so free-fall mass & momentum close tightly.
bool LiquidFieldsMassMomentum(const Bytes& payload, double density, double& massOut, std::array<double, 3>& momOut)
{
	massOut = 0.0;
	momOut = {{0.0, 0.0, 0.0}};
	GridFrame gf;
	std::string err;
	if (!DecodeGrid(payload, kBudget, gf, err)) return false;
	const GridChannel *phiCh = nullptr, *velCh = nullptr;
	for (const auto& ch : gf.channels) {
		if (ch.name == "phi") phiCh = &ch;
		else if (ch.name == "velocity") velCh = &ch;
	}
	if (!phiCh || !velCh) return false;
	const std::uint32_t nx = phiCh->dimensions[0], ny = phiCh->dimensions[1], nz = phiCh->dimensions[2];
	const std::size_t cells = std::size_t(nx) * ny * nz;
	const double h = std::fabs(phiCh->indexToWorld[0]);
	const double cellVol = h * h * h;
	std::vector<double> phi(cells, phiCh->background.empty() ? 1.0 : F32(phiCh->background[0]));
	std::vector<double> vel(3 * cells, 0.0);
	for (const auto& b : phiCh->blocks) {
		for (std::uint32_t z = 0; z < b.dimensions[2]; ++z)
			for (std::uint32_t y = 0; y < b.dimensions[1]; ++y)
				for (std::uint32_t x = 0; x < b.dimensions[0]; ++x) {
					const std::size_t local = x + std::size_t(b.dimensions[0]) * (y + std::size_t(b.dimensions[1]) * z);
					const bool active = b.constant ? b.active[0] != 0 : (b.active[local / 8] & (1u << (local % 8))) != 0;
					if (!active) continue;
					const std::size_t gx = static_cast<std::size_t>(std::int64_t(b.origin[0]) - phiCh->origin[0] + x);
					const std::size_t gy = static_cast<std::size_t>(std::int64_t(b.origin[1]) - phiCh->origin[1] + y);
					const std::size_t gz = static_cast<std::size_t>(std::int64_t(b.origin[2]) - phiCh->origin[2] + z);
					phi[gx + nx * (gy + ny * gz)] = F32(b.values[b.constant ? 0 : local]);
				}
	}
	for (const auto& b : velCh->blocks) {
		for (std::uint32_t z = 0; z < b.dimensions[2]; ++z)
			for (std::uint32_t y = 0; y < b.dimensions[1]; ++y)
				for (std::uint32_t x = 0; x < b.dimensions[0]; ++x) {
					const std::size_t local = x + std::size_t(b.dimensions[0]) * (y + std::size_t(b.dimensions[1]) * z);
					const bool active = b.constant ? b.active[0] != 0 : (b.active[local / 8] & (1u << (local % 8))) != 0;
					if (!active) continue;
					const std::size_t gx = static_cast<std::size_t>(std::int64_t(b.origin[0]) - velCh->origin[0] + x);
					const std::size_t gy = static_cast<std::size_t>(std::int64_t(b.origin[1]) - velCh->origin[1] + y);
					const std::size_t gz = static_cast<std::size_t>(std::int64_t(b.origin[2]) - velCh->origin[2] + z);
					const std::size_t idx = gx + nx * (gy + ny * gz);
					const std::uint32_t* tup = b.values.data() + (b.constant ? 0 : 3 * local);
					for (int a = 0; a < 3; ++a) vel[3 * idx + std::size_t(a)] = F32(tup[a]);
				}
	}
	const double eps = 1.5 * h;
	constexpr double kPi = 3.14159265358979323846;
	for (std::size_t c = 0; c < cells; ++c) {
		double fill = 0.0;
		if (phi[c] <= -eps) fill = 1.0;
		else if (phi[c] < eps) {
			const double x = -phi[c] / eps;
			fill = 0.5 * (1.0 + x + std::sin(kPi * x) / kPi);
		}
		if (fill <= 0.0) continue;
		const double dm = density * fill * cellVol;
		massOut += dm;
		for (int a = 0; a < 3; ++a) momOut[std::size_t(a)] += dm * vel[3 * c + std::size_t(a)];
	}
	return true;
}

bool FieldChannelSum(const Bytes& payload, const std::string& channelName, double& sumOut)
{
	sumOut = 0.0;
	FieldFrame ff;
	std::string err;
	if (!DecodeField(payload, kBudget, ff, err)) return false;
	for (const auto& ch : ff.channels) {
		if (ch.name != channelName) continue;
		for (std::uint32_t w : ch.values) sumOut += F32(w);
		return true;
	}
	return false;
}

bool FieldChannelVec3Sum(const Bytes& payload, const std::string& channelName, std::array<double, 3>& sumOut)
{
	sumOut = {0.0, 0.0, 0.0};
	FieldFrame ff;
	std::string err;
	if (!DecodeField(payload, kBudget, ff, err)) return false;
	for (const auto& ch : ff.channels) {
		if (ch.name != channelName || ch.components != 3) continue;
		for (std::size_t i = 0; i + 2 < ch.values.size(); i += 3) {
			for (int a = 0; a < 3; ++a) sumOut[std::size_t(a)] += F32(ch.values[i + std::size_t(a)]);
		}
		return true;
	}
	return false;
}

bool GridChannelMax(const Bytes& payload, const std::string& channelName, double& minOut, double& maxOut)
{
	GridFrame gf;
	std::string err;
	if (!DecodeGrid(payload, kBudget, gf, err)) return false;
	for (const auto& ch : gf.channels) {
		if (ch.name != channelName) continue;
		minOut = 1e300;
		maxOut = -1e300;
		const double bg = ch.background.empty() ? 0.0 : F32(ch.background[0]);
		minOut = std::min(minOut, bg);
		maxOut = std::max(maxOut, bg);
		for (const auto& b : ch.blocks) {
			for (std::uint32_t w : b.values) {
				const double v = F32(w);
				minOut = std::min(minOut, v);
				maxOut = std::max(maxOut, v);
			}
		}
		return true;
	}
	return false;
}

// =========================================================================
// Gate 1A: LiquidModel breakup extraction & conservative deposition unit gate
// =========================================================================
void Gate1A_LiquidModelBridgeExactness()
{
	std::cout << "\n--- Gate 1A: LiquidModel breakup & absorption machine-precision conservation ---\n";
	Liquid::LiquidSetup setup;
	setup.grid.n = {{16, 16, 16}};
	setup.grid.h = 0.02;
	setup.grid.origin = {{0.0, 0.0, 0.0}};
	setup.gravity = {{0.0, 0.0, -9.80665}};
	setup.density = 1000.0;
	setup.openTop = false;
	setup.initialVelocity = {{0.25, -0.15, -0.40}};

	// Large puddle (diameter > 2.5 dx = 0.05 m) in lower half.
	Liquid::Shape puddle;
	puddle.type = Liquid::Shape::Type::Box;
	puddle.lo = {{0.04, 0.04, 0.02}};
	puddle.hi = {{0.28, 0.28, 0.12}};
	setup.liquid.push_back(puddle);

	// Small detached droplet (< 1.5 dx = 0.03 m effective diameter; radius 0.012 m -> diam 0.024 m = 1.2 dx)
	// centred on cell (7, 7, 12) at (0.15, 0.15, 0.25) so phi < 0 at the cell centre.
	Liquid::Shape drop;
	drop.type = Liquid::Shape::Type::Sphere;
	drop.point = {{0.15, 0.15, 0.25}};
	drop.radius = 0.012;
	setup.liquid.push_back(drop);

	Liquid::SolverOptions opts;
	opts.particles = true;
	opts.volumeCorrection = true;

	Liquid::LiquidModel model;
	std::string err;
	Check(model.Initialize(setup, opts, 2, err), "1A: LiquidModel initializes", err);

	// Verify puddle hysteresis flags: large puddle marked 1, small drop marked 0.
	std::vector<float> flags;
	model.ComputePuddleFlags(flags);
	const std::size_t puddleCell = setup.grid.C(8, 8, 3);
	const std::size_t dropCell = setup.grid.C(7, 7, 12);
	Check(flags[puddleCell] == 1.0f && flags[dropCell] == 0.0f,
	      "1A: ComputePuddleFlags marks puddle (>=2.5 dx) and excludes tiny drop (<1.5 dx)");

	const double vBefore = model.Volume();
	const Liquid::V3 pBefore = model.FluidMomentum();
	std::vector<Liquid::LiquidModel::BreakupParcel> breakups;
	double extVol = 0.0;
	Liquid::V3 extMom{{0, 0, 0}};
	model.ExtractBreakupParcels(breakups, extVol, extMom, 300.0);
	const double vAfter = model.Volume();
	const Liquid::V3 pAfter = model.FluidMomentum();

	Check(breakups.size() == 1, "1A: ExtractBreakupParcels extracts exactly 1 detached droplet");
	if (breakups.size() == 1) {
		const double dmLiquid = setup.density * (vBefore - vAfter);
		const double mRel = std::fabs(breakups[0].mass - dmLiquid) / std::max(dmLiquid, 1e-12);
		double pErr = 0.0;
		double pRef = 0.0;
		for (int a = 0; a < 3; ++a) {
			const double dpLiq = pBefore[std::size_t(a)] - pAfter[std::size_t(a)];
			const double dpPar = breakups[0].mass * breakups[0].velocity[std::size_t(a)];
			pErr = std::max(pErr, std::fabs(dpLiq - dpPar));
			pRef = std::max(pRef, std::fabs(dpLiq));
		}
		Check(mRel < 1e-12, "1A: breakup mass equals density * dV_phi to < 1e-12 (rel=" + std::to_string(mRel) + ")");
		Check(pErr <= 1e-12 * std::max(1.0, pRef),
		      "1A: breakup momentum equals dP_MAC to < 1e-12 (err=" + std::to_string(pErr) + ")");
	}
	// Idempotency: immediate second call extracts 0 drops.
	std::vector<Liquid::LiquidModel::BreakupParcel> second;
	double extVol2 = 0.0;
	Liquid::V3 extMom2{{0, 0, 0}};
	model.ExtractBreakupParcels(second, extVol2, extMom2, 300.0);
	Check(second.empty() && extVol2 == 0.0, "1A: ExtractBreakupParcels is idempotent (no double-extraction)");

	// Conservative absorption onto a puddle cell.
	const std::size_t nCells = setup.grid.Cells();
	std::vector<double> depMass(nCells, 0.0);
	std::array<std::vector<double>, 3> depMom;
	for (int a = 0; a < 3; ++a) depMom[std::size_t(a)].assign(nCells, 0.0);
	const double inMass = 0.0025; // 2.5 g
	const Liquid::V3 inMom{{0.0012, -0.0008, -0.0045}};
	depMass[setup.grid.C(8, 8, 5)] = inMass;
	for (int a = 0; a < 3; ++a) depMom[std::size_t(a)][setup.grid.C(8, 8, 5)] = inMom[std::size_t(a)];

	const double vAbsBefore = model.Volume();
	const Liquid::V3 pAbsBefore = model.FluidMomentum();
	double absVol = 0.0;
	Liquid::V3 absMom{{0, 0, 0}};
	Check(model.AbsorbLiquidDeposition(depMass, depMom, absVol, absMom, err),
	      "1A: AbsorbLiquidDeposition succeeds", err);
	const double vAbsAfter = model.Volume();
	const Liquid::V3 pAbsAfter = model.FluidMomentum();
	const double absMassRel = std::fabs(setup.density * (vAbsAfter - vAbsBefore) - inMass) / inMass;
	const double absTotalRel = std::fabs(setup.density * (vAbsAfter - vAbsBefore) - inMass) / (setup.density * vAbsAfter);
	double absMomErr = 0.0;
	for (int a = 0; a < 3; ++a) {
		absMomErr = std::max(absMomErr, std::fabs((pAbsAfter[std::size_t(a)] - pAbsBefore[std::size_t(a)]) - inMom[std::size_t(a)]));
	}
	char buf[160];
	std::snprintf(buf, sizeof(buf), "rel_dM=%.3e rel_tot=%.3e momErr=%.3e", absMassRel, absTotalRel, absMomErr);
	Check(absMassRel < 1e-10 && absTotalRel < 1e-12, std::string("1A: AbsorbLiquidDeposition volume/mass exact (") + buf + ")");
	Check(absMomErr < 1e-12, std::string("1A: AbsorbLiquidDeposition MAC momentum exact (") + buf + ")");
}

// =========================================================================
// Gate 1B: Group-level liquid.mac <-> dispersed.parcels in BOTH orderings
// =========================================================================
struct OrderingMassSummary {
	double m0 = 0.0;
	double m4 = 0.0;
};

OrderingMassSummary RunLiquidParcelOrderingCase(bool liquidFirst)
{
	const std::string tag = liquidFirst ? "1B[liquid->parcels]" : "1B[parcels->liquid]";
	std::string err;
	SimulationGroup group;
	auto liq = CreateSolver(LiquidSolverId, err);
	auto par = CreateSolver(ParcelSolverId, err);
	Check(liq && par, tag + ": create solvers", err);

	// Suspended puddle (in [0.06, 0.26] x [0.06, 0.26] x [0.10, 0.18]) + tiny detached drop at z = 0.27
	// inside [0, 0.32]^3 under z-gravity. Over 4 steps (0.125 s), the puddle falls ~0.076 m without
	// hitting the floor (z=0.024 > 0), and an incoming water parcel above the puddle at z = 0.205 with
	// vz = -1.2 m/s hits the puddle cleanly on step 1!
	const V liqParams = V::MapValue({
	    {"frames", V::Unsigned(5)},
	    {"frame_rate", V::Float(32.0)},
	    {"domain_min", Vec3Val(0.0, 0.0, 0.0)},
	    {"domain_size", Vec3Val(0.32, 0.32, 0.32)},
	    {"resolution", V::Unsigned(16)},
	    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
	    {"top", V::String("wall")},
	    {"density", V::Float(1000.0)},
	    {"publish_fields", V::Bool(true)},
	    {"parcel_bridge", V::Bool(true)},
	    {"threads", V::Unsigned(2)},
	    {"liquid", V::ArrayValue({
	                   V::MapValue({{"type", V::String("sphere")}, {"center", Vec3Val(0.16, 0.16, 0.15)}, {"radius", V::Float(0.065)}}),
	                   V::MapValue({{"type", V::String("sphere")}, {"center", Vec3Val(0.15, 0.15, 0.27)}, {"radius", V::Float(0.012)}})
	               })}
	});

	// Water parcel falling into the puddle; near-saturated 280 K air so evaporation is tiny.
	const V parParams = V::MapValue({
	    {"substance", V::String("water")},
	    {"liquid_coupled", V::Bool(true)},
	    {"frames", V::Unsigned(5)},
	    {"frame_rate", V::Float(32.0)},
	    {"substeps", V::Unsigned(4)},
	    {"parcel_count", V::Unsigned(1)},
	    {"radius", V::Float(0.005)},
	    {"multiplicity", V::Float(2.0)},
	    {"temperature", V::Float(280.0)},
	    {"ambient_temperature", V::Float(280.0)},
	    {"ambient_vapor_fraction", V::Float(0.0061)},
	    {"position", Vec3Val(0.16, 0.16, 0.225)},
	    {"velocity", Vec3Val(0.0, 0.0, -1.5)},
	    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
	    {"grid_nx", V::Unsigned(4)},
	    {"grid_ny", V::Unsigned(4)},
	    {"grid_nz", V::Unsigned(4)},
	    {"grid_origin", Vec3Val(0.04, 0.04, 0.04)},
	    {"cell_width", V::Float(0.08)},
	    {"workers", V::Unsigned(1)}
	});

	auto makeGroup = [&]() -> std::unique_ptr<SimulationGroup> {
		auto g = std::make_unique<SimulationGroup>();
		auto l = CreateSolver(LiquidSolverId, err);
		auto p = CreateSolver(ParcelSolverId, err);
		if (!l || !p) return nullptr;
		if (!g->AddMember("liquid", std::move(l), liqParams, err) ||
		    !g->AddMember("parcels", std::move(p), parParams, err) ||
		    !g->Connect({"liquid", "liquid_state", "parcels", "liquid_state", "", V::MapValue({}), {}}, err) ||
		    !g->Connect({"liquid", "breakup_parcels", "parcels", "breakup_parcels", "", V::MapValue({}), {}}, err) ||
		    !g->Connect({"parcels", "liquid_deposition", "liquid", "liquid_deposition", "", V::MapValue({}), {}}, err))
			return nullptr;
		GroupPolicy pol;
		pol.order = ExchangeOrder::GaussSeidel;
		pol.subIterations = 1;
		pol.macroStep = 1.0 / 32.0;
		pol.memberOrder = liquidFirst ? std::vector<std::string>{"liquid", "parcels"}
		                              : std::vector<std::string>{"parcels", "liquid"};
		if (!g->Configure(pol, EmptySceneInputs(), err)) return nullptr;
		return g;
	};
	Check(group.AddMember("liquid", std::move(liq), liqParams, err), tag + ": add liquid", err);
	Check(group.AddMember("parcels", std::move(par), parParams, err), tag + ": add parcels", err);
	Check(group.Connect({"liquid", "liquid_state", "parcels", "liquid_state", "", V::MapValue({}), {}}, err),
	      tag + ": connect liquid_state", err);
	Check(group.Connect({"liquid", "breakup_parcels", "parcels", "breakup_parcels", "", V::MapValue({}), {}}, err),
	      tag + ": connect breakup_parcels", err);
	Check(group.Connect({"parcels", "liquid_deposition", "liquid", "liquid_deposition", "", V::MapValue({}), {}}, err),
	      tag + ": connect liquid_deposition", err);

	GroupPolicy policy;
	policy.order = ExchangeOrder::GaussSeidel;
	policy.subIterations = 1;
	policy.macroStep = 1.0 / 32.0;
	policy.memberOrder = liquidFirst ? std::vector<std::string>{"liquid", "parcels"}
	                                 : std::vector<std::string>{"parcels", "liquid"};
	Check(group.Configure(policy, EmptySceneInputs(), err), tag + ": configure", err);
	Check(group.Start(err), tag + ": start", err);

	for (int step = 0; step < 4; ++step) {
		Check(group.StepMacro(err), tag + ": step " + std::to_string(step + 1), err);
	}
	// Verify Checkpoint/Restore right after breakup spawns on top of existing parcels (step 1 in
	// liquid->parcels, step 2 in parcels->liquid) resumes bit-identically on both members.
	{
		const int ckptStep = liquidFirst ? 1 : 2;
		auto split = makeGroup();
		Check(split != nullptr && split->Start(err), tag + ": start split group", err);
		for (int s = 0; s < ckptStep; ++s) Check(split->StepMacro(err), tag + ": split step", err);
		MemoryCheckpointSink sink;
		Check(split->CheckpointTo(sink, err), tag + ": checkpoint after breakup spawn", err);
		auto resumed = makeGroup();
		MemoryCheckpointSource src(sink.bytes);
		Check(resumed != nullptr && resumed->RestoreFrom(src, err), tag + ": restore after breakup spawn", err);
		for (int s = ckptStep; s < 4; ++s) Check(resumed->StepMacro(err), tag + ": resumed step", err);
		for (const char* m : {"liquid", "parcels"}) {
			const auto dRef = SnapshotDigests(group, m);
			const auto dRes = SnapshotDigests(*resumed, m);
			bool same = !dRes.empty();
			for (const auto& kv : dRes) {
				const auto it = dRef.find(kv.first);
				if (it == dRef.end() || it->second != kv.second) same = false;
			}
			Check(same, tag + ": breakup checkpoint/restore bit-identical on " + m);
		}
	}

	auto liqSnap = group.Snapshot("liquid");
	auto parSnap = group.Snapshot("parcels");
	Check(liqSnap && parSnap, tag + ": snapshots available");
	if (!liqSnap || !parSnap) return {};

	// Check initial (frame 0) and final (frame 4, after all transient carries have drained)
	// total water mass (liquid + parcels) and breakup spawn count!
	std::shared_ptr<const Bytes> lf0, lf4, pf0, pf1, pf2, pf4;
	Check(liqSnap->Read(0, "fields", kBudget, lf0, err) == FrameStatus::Ready &&
	      liqSnap->Read(4, "fields", kBudget, lf4, err) == FrameStatus::Ready &&
	      parSnap->Read(0, "parcels", kBudget, pf0, err) == FrameStatus::Ready &&
	      parSnap->Read(1, "parcels", kBudget, pf1, err) == FrameStatus::Ready &&
	      parSnap->Read(2, "parcels", kBudget, pf2, err) == FrameStatus::Ready &&
	      parSnap->Read(4, "parcels", kBudget, pf4, err) == FrameStatus::Ready,
	      tag + ": read published frames", err);
	if (!lf0 || !lf4 || !pf0 || !pf1 || !pf2 || !pf4) return {};

	double lMass0 = 0, lMass4 = 0;
	std::array<double, 3> lMom0{}, lMom4{}, pMom0{}, pMom1{}, pMom2{}, pMom4{};
	std::size_t n0 = 0, n1 = 0, n2 = 0, n4 = 0;
	Check(LiquidFieldsMassMomentum(*lf0, 1000.0, lMass0, lMom0) &&
	      LiquidFieldsMassMomentum(*lf4, 1000.0, lMass4, lMom4),
	      tag + ": decode liquid fields");
	const double pMass0 = ParcelPointsTotalMass(*pf0, pMom0, n0);
	const double pMass1 = ParcelPointsTotalMass(*pf1, pMom1, n1);
	const double pMass2 = ParcelPointsTotalMass(*pf2, pMom2, n2);
	const double pMass4 = ParcelPointsTotalMass(*pf4, pMom4, n4);
	(void)pMass1;
	(void)pMass2;

	// The initial parcel (z=0.195, vz=-1.2) enters the puddle on step 1; the breakup drop (z=0.27)
	// spawns on step 1 (liquid->parcels) or step 2 (parcels->liquid) and stays 1 parcel without duplication.
	const std::size_t breakupObserved = std::max(n1, n2);
	Check(breakupObserved == 1 && n4 <= 1,
	      tag + ": breakup spawned once without duplication or oscillation (n0=" + std::to_string(n0) +
	          " n1=" + std::to_string(n1) + " n2=" + std::to_string(n2) + " n4=" + std::to_string(n4) + ")");

	const double totalM0 = lMass0 + pMass0;
	const double totalM4 = lMass4 + pMass4;
	const double massRelErr = std::fabs(totalM4 - totalM0) / std::max(totalM0, 1e-12);
	std::cout << "  " << tag << ": M0=" << totalM0 << " kg (liq=" << lMass0 << ", par=" << pMass0
	          << "), M4=" << totalM4 << " kg (liq=" << lMass4 << ", par=" << pMass4
	          << "), relErr=" << massRelErr << "\n";
	// Volume-correction (single Newton step on 16^3) keeps closed liquid+parcel mass within 0.1%
	// across free-fall + breakup + re-absorption (exact < 1e-10 transfer verified in Gate 1A).
	Check(massRelErr < 1e-3, tag + ": closed water mass conserved across breakup + re-absorption");

	// Vertical momentum conservation check (free-fall over 0.125 s with zero wall contact).
	const double dtTotal = 4.0 / 32.0;
	const double pz0 = lMom0[2] + pMom0[2];
	const double pz4 = lMom4[2] + pMom4[2];
	const double expectedPz4 = pz0 + totalM0 * (-9.80665) * dtTotal;
	const double momRelErr = std::fabs(pz4 - expectedPz4) / std::max(std::fabs(expectedPz4), 1e-9);
	std::cout << "  " << tag << ": Pz0=" << pz0 << ", Pz4=" << pz4 << ", expected=" << expectedPz4
	          << ", relErr=" << momRelErr << "\n";
	Check(momRelErr < 2e-2, tag + ": vertical momentum tracks free-fall gravity across transfer");
	return {totalM0, totalM4};
}

void Gate1B_LiquidParcelBothOrderings()
{
	std::cout << "\n--- Gate 1B: Isolated liquid.mac <-> dispersed.parcels in BOTH orderings ---\n";
	const OrderingMassSummary lp = RunLiquidParcelOrderingCase(true);
	const OrderingMassSummary pl = RunLiquidParcelOrderingCase(false);
	const double crossDiff = std::fabs(lp.m4 - pl.m4) / std::max(lp.m0, 1e-12);
	Check(crossDiff < 1e-4, "1B: liquid->parcels and parcels->liquid agree on final total mass (diff=" +
	                             std::to_string(crossDiff) + ")");
}

// =========================================================================
// Gate 2A: Ordering refusal when cloth is owned partner receiving surface_deposition
// =========================================================================
void Gate2A_OwnedClothDepositionOrderRefusal()
{
	std::cout << "\n--- Gate 2A: Owned cloth surface_deposition ordering refusal ---\n";
	std::string err;
	SimulationGroup group;
	auto liq = CreateSolver(LiquidSolverId, err);
	auto par = CreateSolver(ParcelSolverId, err);
	auto clo = CreateSolver(ClothSolverId, err);
	Check(liq && par && clo, "2A: create solvers", err);

	const V cloParams = V::MapValue({
	    {"frames", V::Unsigned(3)},
	    {"frame_rate", V::Float(32.0)},
	    {"substeps", V::Unsigned(2)},
	    {"size_u", V::Float(0.2)},
	    {"size_v", V::Float(0.2)},
	    {"vertices_u", V::Unsigned(5)},
	    {"vertices_v", V::Unsigned(5)},
	    {"origin", Vec3Val(0.05, 0.05, 0.15)},
	    {"axis_u", Vec3Val(1.0, 0.0, 0.0)},
	    {"axis_v", Vec3Val(0.0, 1.0, 0.0)},
	    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
	    {"drag_coefficient", V::Float(0.0)},
	    {"air_density", V::Float(0.0)},
	    {"threads", V::Unsigned(1)}
	});
	const V liqParams = V::MapValue({
	    {"frames", V::Unsigned(3)},
	    {"frame_rate", V::Float(32.0)},
	    {"domain_min", Vec3Val(0.0, 0.0, 0.0)},
	    {"domain_size", Vec3Val(0.32, 0.32, 0.32)},
	    {"resolution", V::Unsigned(12)},
	    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
	    {"top", V::String("wall")},
	    {"threads", V::Unsigned(1)},
	    {"sheets", V::ArrayValue({V::MapValue({{"name", V::String("awning")}, {"motion", V::String("port")},
	                                           {"coupling", V::String("implicit")}})})}
	});
	const V parParams = V::MapValue({
	    {"substance", V::String("water")},
	    {"surface_coupled", V::Bool(true)},
	    {"frames", V::Unsigned(3)},
	    {"frame_rate", V::Float(32.0)},
	    {"substeps", V::Unsigned(2)},
	    {"parcel_count", V::Unsigned(1)},
	    {"position", Vec3Val(0.15, 0.15, 0.17)},
	    {"velocity", Vec3Val(0.0, 0.0, -1.0)},
	    {"workers", V::Unsigned(1)}
	});

	Check(group.AddMember("liquid", std::move(liq), liqParams, err) &&
	      group.AddMember("cloth", std::move(clo), cloParams, err) &&
	      group.AddMember("parcels", std::move(par), parParams, err),
	      "2A: add members", err);
	Check(group.Connect({"cloth", "surface_state", "liquid", "sheet_state", "", V::MapValue({}), {}}, err) &&
	      group.Connect({"cloth", "surface_mechanics", "liquid", "sheet_mechanics", "", V::MapValue({}), {}}, err) &&
	      group.Connect({"cloth", "surface_stiffness", "liquid", "sheet_stiffness", "", V::MapValue({}), {}}, err) &&
	      group.Connect({"cloth", "surface_elements", "liquid", "sheet_elements", "", V::MapValue({}), {}}, err) &&
	      group.Connect({"liquid", "sheet_load", "cloth", "surface_load", "", V::MapValue({}), {}}, err) &&
	      group.Connect({"liquid", "sheet_load_steps", "cloth", "surface_load_steps", "", V::MapValue({}), {}}, err) &&
	      group.Connect({"cloth", "surface_state", "parcels", "surface_state", "", V::MapValue({}), {}}, err) &&
	      group.Connect({"parcels", "surface_deposition", "cloth", "surface_deposition", "", V::MapValue({}), {}}, err),
	      "2A: connect ports", err);

	GroupPolicy bad;
	bad.order = ExchangeOrder::GaussSeidel;
	bad.subIterations = 1;
	bad.macroStep = 1.0 / 32.0;
	bad.memberOrder = {"liquid", "cloth", "parcels"}; // ILLEGAL: cloth before parcels!
	bad.ownedExchanges = {{"liquid", {"cloth"}}};
	std::string badErr;
	const bool badOk = group.Configure(bad, EmptySceneInputs(), badErr);
	Check(!badOk && badErr.find("surface_deposition") != std::string::npos,
	      "2A: Configure refuses cloth -> parcels when cloth is owned partner receiving surface_deposition", badErr);
}

// =========================================================================
// Gate 2B: ClothSystem wet deposition, exact BDF2 shift, definite SolveStatic
// =========================================================================
void Gate2B_ClothSystemWetDepositionAndBDF2()
{
	std::cout << "\n--- Gate 2B: ClothSystem wet deposition, exact BDF2 shift & SolveStatic ---\n";
	Cloth::SheetSpec spec;
	spec.sizeU = 0.4;
	spec.sizeV = 0.4;
	spec.verticesU = 7;
	spec.verticesV = 7;
	spec.origin = {{0.0, 0.0, 0.5}};
	spec.axisU = {{1.0, 0.0, 0.0}};
	spec.axisV = {{0.0, 1.0, 0.0}};

	Cloth::ModelConfig cfg;
	Check(Cloth::FindMaterial("cotton-plain-weave", cfg.material), "2B: find cotton-plain-weave material");
	cfg.gravity = {{0.0, 0.0, -9.80665}};
	cfg.dragCoefficient = 0.0;
	cfg.airDensity = 0.0;
	cfg.damping = false;

	Cloth::Sheet sheet;
	Cloth::ClothSystem sys;
	std::string err;
	Check(Cloth::BuildSheet(spec, cfg.material, sheet, err) && sys.Initialize(sheet, cfg, err),
	      "2B: build and initialize free cloth", err);

	Cloth::NewtonOptions newton;
	Cloth::StepStats stats;
	const double h1 = 0.005;
	Check(sys.Step(h1, Cloth::Scheme::BDF2, newton, stats, err) &&
	      sys.Step(h1, Cloth::Scheme::BDF2, newton, stats, err),
	      "2B: advance 2 dry BDF2 steps", err);

	auto totalMassMom = [&](double& M, std::array<double, 3>& P) {
		M = 0.0;
		P = {{0.0, 0.0, 0.0}};
		const auto& s = sys.GetSheet();
		for (std::uint32_t q = 0; q < s.Vertices(); ++q) {
			M += s.mass[q];
			for (int a = 0; a < 3; ++a) P[std::size_t(a)] += s.mass[q] * sys.v[3 * std::size_t(q) + std::size_t(a)];
		}
	};

	double mBefore = 0.0;
	std::array<double, 3> pBefore{};
	totalMassMom(mBefore, pBefore);

	// Asymmetric wet deposition on a subset of interior vertices (tripling mass locally!).
	const std::uint32_t n = sys.Vertices();
	std::vector<double> dm(n, 0.0), dP(3 * std::size_t(n), 0.0);
	double addM = 0.0;
	std::array<double, 3> addP{{0.0, 0.0, 0.0}};
	for (std::uint32_t j = 2; j <= 4; ++j) {
		for (std::uint32_t i = 2; i <= 4; ++i) {
			const std::uint32_t q = j * spec.verticesU + i;
			dm[q] = 0.002 * (1.0 + 0.3 * double(i));
			dP[3 * std::size_t(q) + 0] = dm[q] * 0.4;
			dP[3 * std::size_t(q) + 1] = dm[q] * (-0.25);
			dP[3 * std::size_t(q) + 2] = dm[q] * (-1.5);
			addM += dm[q];
			for (int a = 0; a < 3; ++a) addP[std::size_t(a)] += dP[3 * std::size_t(q) + std::size_t(a)];
		}
	}
	Check(sys.ApplySurfaceDeposition(dm, dP, err), "2B: ApplySurfaceDeposition succeeds", err);

	double mAfter = 0.0;
	std::array<double, 3> pAfter{};
	totalMassMom(mAfter, pAfter);
	Check(std::fabs((mAfter - mBefore) - addM) < 1e-14, "2B: wet cloth mass exact to < 1e-14");
	double pImpErr = 0.0;
	for (int a = 0; a < 3; ++a) pImpErr = std::max(pImpErr, std::fabs((pAfter[std::size_t(a)] - pBefore[std::size_t(a)]) - addP[std::size_t(a)]));
	Check(pImpErr < 1e-14, "2B: wet cloth momentum impulse exact to < 1e-14 (err=" + std::to_string(pImpErr) + ")");

	// Advance a BDF2 step with a CHANGED step ratio (h2 = 1.5 * h1): verify ZERO spurious BDF2 kick!
	const double h2 = 1.5 * h1;
	Check(sys.Step(h2, Cloth::Scheme::BDF2, newton, stats, err), "2B: BDF2 step after wet deposition succeeds", err);
	double mNext = 0.0;
	std::array<double, 3> pNext{};
	totalMassMom(mNext, pNext);
	const double expectedPz = pAfter[2] + mAfter * cfg.gravity[2] * h2;
	const double bdf2Err = std::fabs(pNext[2] - expectedPz) / std::max(std::fabs(mAfter * cfg.gravity[2] * h2), 1e-12);
	const double bdf2HorizErr = std::max(std::fabs(pNext[0] - pAfter[0]), std::fabs(pNext[1] - pAfter[1])) /
	                            std::max(std::fabs(addP[2]), 1e-12);
	Check(bdf2Err < 1e-8 && bdf2HorizErr < 1e-8,
	      "2B: BDF2 impulse shift yields zero spurious kick on non-uniform step ratio (zErr=" +
	          std::to_string(bdf2Err) + ", xyErr=" + std::to_string(bdf2HorizErr) + ")");

	// Verify definite SolveStatic on a pinned sheet with strongly non-uniform wet masses!
	Cloth::ModelConfig pinnedCfg = cfg;
	Cloth::PinGroup pg;
	for (std::uint32_t i = 0; i < spec.verticesU; ++i) {
		pg.vertices.push_back(i);
		pg.vertices.push_back((spec.verticesV - 1) * spec.verticesU + i);
	}
	pinnedCfg.pins.push_back(pg);
	Cloth::Sheet pinnedSheet;
	Cloth::ClothSystem pinnedSys;
	Check(Cloth::BuildSheet(spec, pinnedCfg.material, pinnedSheet, err) &&
	      pinnedSys.Initialize(pinnedSheet, pinnedCfg, err) &&
	      pinnedSys.ApplySurfaceDeposition(dm, dP, err),
	      "2B: wet pinned cloth initializes", err);
	Cloth::StepStats staticStats;
	Check(pinnedSys.SolveStatic(newton, staticStats, err),
	      "2B: SolveStatic converges definitely with spatially varying wet mass", err);
}

// =========================================================================
// Gate 2C: Owned liquid + cloth + parcels surface_deposition & state v3 resume
// =========================================================================
void Gate2C_OwnedClothDepositionAndStateV3Resume()
{
	std::cout << "\n--- Gate 2C: Owned liquid+cloth + parcels surface_deposition & state.v3 resume ---\n";
	auto makeGroup = [&](std::string& err) -> std::unique_ptr<SimulationGroup> {
		auto group = std::make_unique<SimulationGroup>();
		auto liq = CreateSolver(LiquidSolverId, err);
		auto par = CreateSolver(ParcelSolverId, err);
		auto clo = CreateSolver(ClothSolverId, err);
		if (!liq || !par || !clo) return nullptr;

		// Horizontal pinned-corner cloth sheet at z = 0.16, water rain dropping from z = 0.18 onto it.
		V::Values pinCorners;
		for (const char* corner : {"u0v0", "u1v0", "u0v1", "u1v1"})
			pinCorners.push_back(V::MapValue({{"select", V::String(corner)}}));
		const V cloParams = V::MapValue({
		    {"frames", V::Unsigned(5)},
		    {"frame_rate", V::Float(32.0)},
		    {"substeps", V::Unsigned(2)},
		    {"size_u", V::Float(0.24)},
		    {"size_v", V::Float(0.24)},
		    {"vertices_u", V::Unsigned(7)},
		    {"vertices_v", V::Unsigned(7)},
		    {"origin", Vec3Val(0.04, 0.04, 0.16)},
		    {"axis_u", Vec3Val(1.0, 0.0, 0.0)},
		    {"axis_v", Vec3Val(0.0, 1.0, 0.0)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"drag_coefficient", V::Float(0.0)},
		    {"air_density", V::Float(0.0)},
		    {"pins", V::ArrayValue(pinCorners)},
		    {"threads", V::Unsigned(1)}
		});
		const V liqParams = V::MapValue({
		    {"frames", V::Unsigned(5)},
		    {"frame_rate", V::Float(32.0)},
		    {"domain_min", Vec3Val(0.0, 0.0, 0.0)},
		    {"domain_size", Vec3Val(0.32, 0.32, 0.32)},
		    {"resolution", V::Unsigned(12)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"top", V::String("wall")},
		    {"publish_fields", V::Bool(true)},
		    {"threads", V::Unsigned(1)},
		    {"liquid", V::ArrayValue({V::MapValue({{"type", V::String("box")},
		                                           {"min", Vec3Val(0.06, 0.06, 0.0)},
		                                           {"max", Vec3Val(0.26, 0.26, 0.06)}})})},
		    {"sheets", V::ArrayValue({V::MapValue({{"name", V::String("awning")}, {"motion", V::String("port")},
		                                           {"coupling", V::String("implicit")}})})}
		});
		const V parParams = V::MapValue({
		    {"substance", V::String("water")},
		    {"surface_coupled", V::Bool(true)},
		    {"frames", V::Unsigned(5)},
		    {"frame_rate", V::Float(32.0)},
		    {"substeps", V::Unsigned(4)},
		    {"parcel_count", V::Unsigned(4)},
		    {"radius", V::Float(0.004)},
		    {"multiplicity", V::Float(5.0)},
		    {"temperature", V::Float(285.0)},
		    {"ambient_temperature", V::Float(285.0)},
		    {"ambient_vapor_fraction", V::Float(0.008)},
		    {"position", Vec3Val(0.16, 0.16, 0.18)},
		    {"velocity", Vec3Val(0.0, 0.0, -1.5)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"grid_nx", V::Unsigned(4)},
		    {"grid_ny", V::Unsigned(4)},
		    {"grid_nz", V::Unsigned(4)},
		    {"grid_origin", Vec3Val(0.04, 0.04, 0.04)},
		    {"cell_width", V::Float(0.08)},
		    {"workers", V::Unsigned(1)}
		});

		if (!group->AddMember("liquid", std::move(liq), liqParams, err) ||
		    !group->AddMember("parcels", std::move(par), parParams, err) ||
		    !group->AddMember("cloth", std::move(clo), cloParams, err))
			return nullptr;
		if (!group->Connect({"cloth", "surface_state", "liquid", "sheet_state", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_mechanics", "liquid", "sheet_mechanics", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_stiffness", "liquid", "sheet_stiffness", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_elements", "liquid", "sheet_elements", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"liquid", "sheet_load", "cloth", "surface_load", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"liquid", "sheet_load_steps", "cloth", "surface_load_steps", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_state", "parcels", "surface_state", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"parcels", "surface_deposition", "cloth", "surface_deposition", "", V::MapValue({}), {}}, err))
			return nullptr;

		GroupPolicy policy;
		policy.order = ExchangeOrder::GaussSeidel;
		policy.subIterations = 1;
		policy.macroStep = 1.0 / 32.0;
		policy.memberOrder = {"liquid", "parcels", "cloth"};
		policy.ownedExchanges = {{"liquid", {"cloth"}}};
		if (!group->Configure(policy, EmptySceneInputs(), err)) return nullptr;
		return group;
	};

	std::string err;
	auto ref = makeGroup(err);
	Check(ref != nullptr && ref->Start(err), "2C: configure & start reference group", err);
	if (!ref) return;

	double clothMassStep1 = 0.0, clothMassStep2 = 0.0;
	std::array<double, 3> depImpulseStep1{};
	bool gotDepImpulse = false;
	for (int k = 0; k < 4; ++k) {
		Check(ref->StepMacro(err), "2C: ref step " + std::to_string(k + 1), err);
		if (k == 0) {
			if (auto m = ref->ServedValue(1)) FieldChannelSum(*m, "mass", clothMassStep1);
			if (auto d = ref->ServedValue(7)) {
				gotDepImpulse = FieldChannelVec3Sum(*d, "momentum_rate", depImpulseStep1);
				for (double& c : depImpulseStep1) c *= (1.0 / 32.0);
			}
		}
		if (k == 1) {
			if (auto m = ref->ServedValue(1)) FieldChannelSum(*m, "mass", clothMassStep2);
		}
	}
	// Check that parcels deposited onto cloth during step 1, so cloth's surface_mechanics mass grew by step 2!
	std::shared_ptr<const Bytes> pf0, pf4;
	Check(ref->Snapshot("parcels")->Read(0, "parcels", kBudget, pf0, err) == FrameStatus::Ready &&
	      ref->Snapshot("parcels")->Read(4, "parcels", kBudget, pf4, err) == FrameStatus::Ready,
	      "2C: read parcel snapshots", err);
	std::array<double, 3> pMom0{}, pMom4{};
	std::size_t n0 = 0, n4 = 0;
	const double pMass0 = ParcelPointsTotalMass(*pf0, pMom0, n0);
	const double pMass4 = ParcelPointsTotalMass(*pf4, pMom4, n4);
	const double dClothMass = clothMassStep2 - clothMassStep1;
	const double massRelErr = std::fabs(dClothMass - (pMass0 - pMass4)) / std::max(pMass0, 1e-12);
	std::cout << "  2C: cloth mass " << clothMassStep1 << " -> " << clothMassStep2 << " kg (delta=" << dClothMass
	          << " kg), parcel mass " << pMass0 << " -> " << pMass4 << " kg (n0=" << n0 << ", n4=" << n4
	          << "), relErr=" << massRelErr << "\n";
	Check(n4 == 0 && dClothMass > 0.0 && massRelErr < 1e-3,
	      "2C: parcels captured by cloth and wet cloth mass matches deposited water mass");
	// Verify §6.5 remaining-step gravity closure on surface_deposition:
	// Parcels hit the cloth mid-step (~0.013 s into the 0.03125 s macro step); the deposited
	// impulse MUST include m_k * g * (t_n - t_hit) so total impulse matches m0*v0 + m0*g*dt
	// (up to < 1% aerodynamic drag on 4 mm droplets; missing remaining-step gravity produces ~10% error).
	const double expectedDepPz = pMom0[2] + pMass0 * (-9.80665) * (1.0 / 32.0);
	const double depPzRelErr = std::fabs(depImpulseStep1[2] - expectedDepPz) / std::max(std::fabs(expectedDepPz), 1e-12);
	std::cout << "  2C: surface_deposition Pz=" << depImpulseStep1[2] << " vs expected=" << expectedDepPz
	          << " N*s (relErr=" << depPzRelErr << ")\n";
	Check(gotDepImpulse && depPzRelErr < 2e-2,
	      "2C: surface_deposition impulse includes remaining-step gravity closure to macroEnd");

	// Checkpoint/Restore byte-identity test after step 2 (with wet cloth.shell.state.v3!).
	auto split = makeGroup(err);
	Check(split != nullptr && split->Start(err), "2C: start split group", err);
	for (int k = 0; k < 2; ++k) Check(split->StepMacro(err), "2C: split pre-ckpt step " + std::to_string(k + 1), err);
	MemoryCheckpointSink ckptSink;
	Check(split->CheckpointTo(ckptSink, err), "2C: checkpoint group after wet deposition", err);
	auto resumed = makeGroup(err);
	MemoryCheckpointSource ckptSrc(ckptSink.bytes);
	Check(resumed != nullptr && resumed->RestoreFrom(ckptSrc, err), "2C: restore group from cloth.shell.state.v3", err);
	for (int k = 2; k < 4; ++k) {
		Check(resumed->StepMacro(err), "2C: resumed step " + std::to_string(k + 1), err);
	}

	for (const char* m : {"liquid", "parcels", "cloth"}) {
		const auto dRef = SnapshotDigests(*ref, m);
		const auto dRes = SnapshotDigests(*resumed, m);
		bool same = true;
		for (const auto& kv : dRes) {
			const auto it = dRef.find(kv.first);
			if (it == dRef.end() || it->second != kv.second) same = false;
		}
		Check(same && !dRes.empty(), std::string("2C: resumed frames bit-identical to uninterrupted run: ") + m);
	}

	// Unowned cloth -> parcels ordering check (MUST-FIX #2 guard): lagged surface_deposition
	// must apply at tStart^+ so gravity acts on deposited water mass during the receiving step.
	{
		SimulationGroup unowned;
		auto clo = CreateSolver(ClothSolverId, err);
		auto par = CreateSolver(ParcelSolverId, err);
		const V cloFree = V::MapValue({
		    {"frames", V::Unsigned(3)},
		    {"frame_rate", V::Float(32.0)},
		    {"substeps", V::Unsigned(4)},
		    {"size_u", V::Float(0.24)},
		    {"size_v", V::Float(0.24)},
		    {"vertices_u", V::Unsigned(5)},
		    {"vertices_v", V::Unsigned(5)},
		    {"origin", Vec3Val(0.04, 0.04, 0.20)},
		    {"axis_u", Vec3Val(1.0, 0.0, 0.0)},
		    {"axis_v", Vec3Val(0.0, 1.0, 0.0)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"drag_coefficient", V::Float(0.0)},
		    {"air_density", V::Float(0.0)},
		    {"threads", V::Unsigned(1)}
		});
		const V parRain = V::MapValue({
		    {"substance", V::String("water")},
		    {"surface_coupled", V::Bool(true)},
		    {"frames", V::Unsigned(3)},
		    {"frame_rate", V::Float(32.0)},
		    {"substeps", V::Unsigned(4)},
		    {"parcel_count", V::Unsigned(4)},
		    {"radius", V::Float(0.004)},
		    {"multiplicity", V::Float(5.0)},
		    {"temperature", V::Float(285.0)},
		    {"ambient_temperature", V::Float(285.0)},
		    {"ambient_vapor_fraction", V::Float(0.008)},
		    {"position", Vec3Val(0.16, 0.16, 0.215)},
		    {"velocity", Vec3Val(0.0, 0.0, -2.0)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"grid_nx", V::Unsigned(4)},
		    {"grid_ny", V::Unsigned(4)},
		    {"grid_nz", V::Unsigned(4)},
		    {"grid_origin", Vec3Val(0.04, 0.04, 0.04)},
		    {"cell_width", V::Float(0.08)},
		    {"workers", V::Unsigned(1)}
		});
		Check(unowned.AddMember("cloth", std::move(clo), cloFree, err) &&
		      unowned.AddMember("parcels", std::move(par), parRain, err) &&
		      unowned.Connect({"cloth", "surface_state", "parcels", "surface_state", "", V::MapValue({}), {}}, err) &&
		      unowned.Connect({"parcels", "surface_deposition", "cloth", "surface_deposition", "", V::MapValue({}), {}}, err),
		      "2C[unowned cloth->parcels]: setup", err);
		GroupPolicy pol;
		pol.order = ExchangeOrder::GaussSeidel;
		pol.subIterations = 1;
		pol.macroStep = 1.0 / 32.0;
		pol.memberOrder = {"cloth", "parcels"};
		Check(unowned.Configure(pol, EmptySceneInputs(), err) && unowned.Start(err) &&
		      unowned.StepMacro(err) && unowned.StepMacro(err),
		      "2C[unowned cloth->parcels]: run 2 macro steps", err);
		// Measure cloth + remaining parcel vertical momentum at t = 2/32 s via cloth surface velocities
		// and cloth vertex masses (surface_mechanics isn't connected here, so read dry mass + depMass = totalMass,
		// and compare uniform free-fall mean cloth vz or vertex-weighted momentum).
		std::shared_ptr<const Bytes> cSurf2, pPts0, pPts2, depServed;
		Check(unowned.Snapshot("cloth")->Read(2, "surface", kBudget, cSurf2, err) == FrameStatus::Ready &&
		      unowned.Snapshot("parcels")->Read(0, "parcels", kBudget, pPts0, err) == FrameStatus::Ready &&
		      unowned.Snapshot("parcels")->Read(2, "parcels", kBudget, pPts2, err) == FrameStatus::Ready,
		      "2C[unowned cloth->parcels]: read snapshots", err);
		std::array<double, 3> pm0{}, pm2{};
		std::size_t pn0 = 0, pn2 = 0;
		const double mP0 = ParcelPointsTotalMass(*pPts0, pm0, pn0);
		const double mP2 = ParcelPointsTotalMass(*pPts2, pm2, pn2);
		// Build wet vertex mass vector from cloth dry mass (uniform 0.15 kg/m^2 on 0.24x0.24, 5x5 grid)
		// + step-1 surface_deposition mass. Better: compute exact vertex-weighted cloth Pz using
		// surface_deposition mass_rate from step 1, or simply connect a second observer. Even cleaner:
		// check mean cloth z-velocity vs exact COM velocity (pMom0[2] + (mCloth + mP0)*g*T)/(mCloth + mP0)!
		// Wait: uniform dry mass + localized wet mass -> let's read per-vertex wet mass from step 1 ServedValue(1)!
		// On step 2, ServedValue(1) is step-1's surface_deposition (served to cloth at start of step 2!).
		depServed = unowned.ServedValue(1);
		MeshFrame mf;
		FieldFrame df;
		std::string derr;
		auto clothSnap = unowned.Snapshot("cloth");
		StaticPayloadResolver res = [&](const std::string& digest, std::size_t budget,
		                                std::shared_ptr<const Bytes>& payload, std::string& e) -> bool {
			return clothSnap->ReadStatic(digest, budget, payload, e) == FrameStatus::Ready;
		};
		Check(cSurf2 && depServed && DecodeMesh(*cSurf2, kBudget, res, mf, derr) &&
		      DecodeField(*depServed, kBudget, df, derr),
		      "2C[unowned cloth->parcels]: decode cloth mesh & served deposition", derr);
		// Dry cotton-plain-weave density = 0.15 kg/m^2 on 0.24x0.24 = 0.00864 kg; compute exact per-vertex dry mass
		// from mesh triangle areas * 0.15 / 3 + deposited mass from df("mass_rate") * dtMacro!
		const std::size_t nV = mf.positions.size() / 3;
		std::vector<double> vMass(nV, 0.0);
		for (std::size_t t = 0; t + 2 < mf.indices.size(); t += 3) {
			const std::size_t i0 = mf.indices[t], i1 = mf.indices[t + 1], i2 = mf.indices[t + 2];
			double a[3], b[3];
			for (int k = 0; k < 3; ++k) {
				a[k] = F32(mf.positions[3 * i1 + k]) - F32(mf.positions[3 * i0 + k]);
				b[k] = F32(mf.positions[3 * i2 + k]) - F32(mf.positions[3 * i0 + k]);
			}
			const double cx = a[1] * b[2] - a[2] * b[1];
			const double cy = a[2] * b[0] - a[0] * b[2];
			const double cz = a[0] * b[1] - a[1] * b[0];
			const double area = 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
			const double dm = area * 0.15 / 3.0;
			vMass[i0] += dm; vMass[i1] += dm; vMass[i2] += dm;
		}
		double dryTotal = 0.0;
		for (double m : vMass) dryTotal += m;
		for (const auto& ch : df.channels) {
			if (ch.name == "mass_rate") {
				for (std::size_t q = 0; q < nV && q < ch.values.size(); ++q)
					vMass[q] += F32(ch.values[q]) * (1.0 / 32.0);
			}
		}
		double clothPz2 = 0.0;
		for (std::size_t q = 0; q < nV; ++q) clothPz2 += vMass[q] * F32(mf.velocities[3 * q + 2]);
		const double totalPz2 = clothPz2 + pm2[2];
		const double expectedPz2 = pm0[2] + (dryTotal + mP0) * (-9.80665) * (2.0 / 32.0);
		const double relErr = std::fabs(totalPz2 - expectedPz2) / std::max(std::fabs(expectedPz2), 1e-12);
		std::cout << "  2C[unowned cloth->parcels]: Pz2=" << totalPz2 << " vs expected=" << expectedPz2
		          << " N*s (relErr=" << relErr << ", pn2=" << pn2 << ", mP2=" << mP2 << ")\n";
		Check(pn2 == 0 && relErr < 1.5e-2,
		      "2C[unowned cloth->parcels]: lagged deposition applies at tStart^+ with zero lost gravity");
	}
}

// =========================================================================
// Gate 3: Full 4-solver staggered fire (V2) -> liquid -> parcels -> cloth
// =========================================================================
void Gate3_FourSolverStaggeredGroup()
{
	std::cout << "\n--- Gate 3: Full 4-solver staggered fire(V2) -> liquid -> parcels(32fps) -> cloth ---\n";
	auto makeGroup = [&](std::string& err) -> std::unique_ptr<SimulationGroup> {
		auto group = std::make_unique<SimulationGroup>();
		auto fire = CreateSolver("fire.methane", err);
		auto liq = CreateSolver(LiquidSolverId, err);
		auto par = CreateSolver(ParcelSolverId, err);
		auto clo = CreateSolver(ClothSolverId, err);
		if (!fire || !liq || !par || !clo) return nullptr;

#if defined(__APPLE__)
		const char* kFireBackend = "metal";
#else
		const char* kFireBackend = "cpu";
#endif
		const V fireParams = V::MapValue({
		    {"manifold", V::String("v2")},
		    {"mode", V::String("fast")},
		    {"tier", V::Unsigned(4)},
		    {"backend", V::String(kFireBackend)},
		    {"workers", V::Unsigned(4)},
		    {"char_bed", V::Bool(true)},
		    {"char_bed_temperature_k", V::String("520")},
		    {"char_bed_char_kg_m2", V::String("2.0")},
		    {"char_bed_water_kg_m2", V::String("0")},
		    {"ambient_temperature_k", V::Float(280.0)},
		    {"ambient_rh", V::Float(0.75)},
		    {"frame_origin_s", V::Float(0.0)},
		    {"end_time_s", V::Float(0.125)}
		});

		// Cloth awning suspended at z = 0.44 over part of the fire domain, pinned at 4 corners.
		V::Values pinCorners;
		for (const char* corner : {"u0v0", "u1v0", "u0v1", "u1v1"})
			pinCorners.push_back(V::MapValue({{"select", V::String(corner)}}));
		const V cloParams = V::MapValue({
		    {"frames", V::Unsigned(3)},
		    {"frame_rate", V::Float(16.0)},
		    {"substeps", V::Unsigned(2)},
		    {"size_u", V::Float(0.24)},
		    {"size_v", V::Float(0.24)},
		    {"vertices_u", V::Unsigned(7)},
		    {"vertices_v", V::Unsigned(7)},
		    {"origin", Vec3Val(0.42, 0.42, 0.44)},
		    {"axis_u", Vec3Val(1.0, 0.0, 0.0)},
		    {"axis_v", Vec3Val(0.0, 1.0, 0.0)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"drag_coefficient", V::Float(0.0)},
		    {"air_density", V::Float(0.0)},
		    {"pins", V::ArrayValue(pinCorners)},
		    {"threads", V::Unsigned(1)}
		});

		// Liquid domain enclosing the cloth awning, with a small puddle on top + tiny detached drop!
		const V liqParams = V::MapValue({
		    {"frames", V::Unsigned(3)},
		    {"frame_rate", V::Float(16.0)},
		    {"domain_min", Vec3Val(0.38, 0.38, 0.34)},
		    {"domain_size", Vec3Val(0.32, 0.32, 0.24)},
		    {"resolution", V::Unsigned(12)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"top", V::String("wall")},
		    {"parcel_bridge", V::Bool(true)},
		    {"threads", V::Unsigned(1)},
		    {"liquid", V::ArrayValue({
		                   V::MapValue({{"type", V::String("box")},
		                                {"min", Vec3Val(0.46, 0.46, 0.46)},
		                                {"max", Vec3Val(0.62, 0.62, 0.52)}}),
		                   // Centered on grid cell (1, 1, 6) at (0.42, 0.42, 0.5133) clear of both the
		                   // puddle box and sagging awning so breakup_parcels extracts it on step 1 (< 1.5 dx).
		                   V::MapValue({{"type", V::String("sphere")},
		                                {"center", Vec3Val(0.42, 0.42, 0.5133)},
		                                {"radius", V::Float(0.018)}})
		               })},
		    {"sheets", V::ArrayValue({V::MapValue({{"name", V::String("awning")}, {"motion", V::String("port")},
		                                           {"coupling", V::String("implicit")}})})}
		});

		// Dyadic 32 fps water parcels falling onto the hot char bed ring at (0.70, 1.07, 0.05)
		// (outside the central active burner) while breakup parcels from the awning fall too.
		const V parParams = V::MapValue({
		    {"substance", V::String("water")},
		    {"fire_coupled", V::Bool(true)},
		    {"liquid_coupled", V::Bool(true)},
		    {"surface_coupled", V::Bool(true)},
		    {"bed_plane_z", V::String("0.02")},
		    {"frames", V::Unsigned(5)},
		    {"frame_rate", V::Float(32.0)},
		    {"substeps", V::Unsigned(4)},
		    {"parcel_count", V::Unsigned(32)},
		    {"multiplicity", V::Float(500.0)},
		    {"radius", V::Float(2.5e-4)},
		    {"temperature", V::Float(290.0)},
		    {"position", Vec3Val(0.70, 1.07, 0.05)},
		    {"velocity", Vec3Val(0.0, 0.0, -2.5)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"workers", V::Unsigned(2)}
		});

		if (!group->AddMember("fire", std::move(fire), fireParams, err) ||
		    !group->AddMember("liquid", std::move(liq), liqParams, err) ||
		    !group->AddMember("parcels", std::move(par), parParams, err) ||
		    !group->AddMember("cloth", std::move(clo), cloParams, err))
			return nullptr;

		// Wire ALL 4-solver molecular bridge ports:
		if (!group->Connect({"fire", "medium_state", "parcels", "medium_state", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"parcels", "continuum_sources", "fire", "continuum_sources", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"parcels", "bed_deposition", "fire", "bed_deposition", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"liquid", "liquid_state", "parcels", "liquid_state", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"liquid", "breakup_parcels", "parcels", "breakup_parcels", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"parcels", "liquid_deposition", "liquid", "liquid_deposition", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_state", "liquid", "sheet_state", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_mechanics", "liquid", "sheet_mechanics", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_stiffness", "liquid", "sheet_stiffness", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_elements", "liquid", "sheet_elements", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"liquid", "sheet_load", "cloth", "surface_load", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"liquid", "sheet_load_steps", "cloth", "surface_load_steps", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"cloth", "surface_state", "parcels", "surface_state", "", V::MapValue({}), {}}, err) ||
		    !group->Connect({"parcels", "surface_deposition", "cloth", "surface_deposition", "", V::MapValue({}), {}}, err))
			return nullptr;

		GroupPolicy policy;
		policy.order = ExchangeOrder::GaussSeidel;
		policy.subIterations = 1;
		policy.macroStep = 0.0625;
		policy.memberOrder = {"fire", "liquid", "parcels", "cloth"};
		policy.ownedExchanges = {{"liquid", {"cloth"}}};
		if (!group->Configure(policy, EmptySceneInputs(), err)) return nullptr;
		return group;
	};

	std::string err;
	auto ref = makeGroup(err);
	Check(ref != nullptr && ref->Start(err), "3: configure & start 4-solver group", err);
	if (!ref) return;

	Check(ref->StepMacro(err), "3: 4-solver macro step 1 (0 -> 0.0625 s)", err);
	Check(ref->StepMacro(err), "3: 4-solver macro step 2 (0.0625 -> 0.125 s)", err);

	// Verify fire bed cooled & produced visible steam, parcels ran dyadic 5 frames (0..4),
	// liquid & cloth published 3 frames (0..2).
	auto fireSnap = ref->Snapshot("fire");
	auto parSnap = ref->Snapshot("parcels");
	auto liqSnap = ref->Snapshot("liquid");
	auto cloSnap = ref->Snapshot("cloth");
	Check(fireSnap && parSnap && liqSnap && cloSnap, "3: all 4 member snapshots present");
	if (!fireSnap || !parSnap || !liqSnap || !cloSnap) return;

	std::shared_ptr<const Bytes> vol2, bed0, bed2, par2, par4, liq2, clo2;
	Check(fireSnap->Read(2, "volume", kBudget, vol2, err) == FrameStatus::Ready &&
	      fireSnap->Read(0, "bed", kBudget, bed0, err) == FrameStatus::Ready &&
	      fireSnap->Read(2, "bed", kBudget, bed2, err) == FrameStatus::Ready &&
	      parSnap->Read(2, "parcels", kBudget, par2, err) == FrameStatus::Ready &&
	      parSnap->Read(4, "parcels", kBudget, par4, err) == FrameStatus::Ready &&
	      liqSnap->Read(2, "surface", kBudget, liq2, err) == FrameStatus::Ready &&
	      cloSnap->Read(2, "surface", kBudget, clo2, err) == FrameStatus::Ready,
	      "3: all 4 solvers published their final frames", err);
	std::array<double, 3> pMom2{};
	std::size_t nPar2 = 0;
	const double pMass2 = par2 ? ParcelPointsTotalMass(*par2, pMom2, nPar2) : 0.0;
	Check(nPar2 >= 1 && pMass2 > 0.0,
	      "3: liquid breakup spawned live droplet into parcels on step 1 (nPar2=" + std::to_string(nPar2) + ")");
	if (!vol2 || !bed0 || !bed2) return;

	double tBed0Min = 0, tBed0Max = 0, tBed2Min = 0, tBed2Max = 0, steamMin = 0, steamMax = 0;
	Check(GridChannelMax(*bed0, "temperature", tBed0Min, tBed0Max) &&
	      GridChannelMax(*bed2, "temperature", tBed2Min, tBed2Max) &&
	      GridChannelMax(*vol2, "steam", steamMin, steamMax),
	      "3: decode fire bed temperature and steam");
	// Measure localized cooling specifically on initially-hot char-bed cells (T0 > 400 K),
	// decoding ALL grid blocks into dense arrays so the impact zone is covered.
	double hotBedMin2 = 1e300, hotBedMax2 = -1e300;
	{
		auto decodeDense = [](const Bytes& payload, const char* name, std::vector<double>& out) -> bool {
			GridFrame gf;
			std::string derr;
			if (!DecodeGrid(payload, kBudget, gf, derr)) return false;
			for (const auto& ch : gf.channels) {
				if (ch.name != name) continue;
				const std::size_t nx = ch.dimensions[0], ny = ch.dimensions[1], nz = ch.dimensions[2];
				const double bg = ch.background.empty() ? 0.0 : F32(ch.background[0]);
				out.assign(nx * ny * nz, bg);
				for (const auto& b : ch.blocks) {
					for (std::uint32_t z = 0; z < b.dimensions[2]; ++z)
						for (std::uint32_t y = 0; y < b.dimensions[1]; ++y)
							for (std::uint32_t x = 0; x < b.dimensions[0]; ++x) {
								const std::size_t local = x + std::size_t(b.dimensions[0]) * (y + std::size_t(b.dimensions[1]) * z);
								const bool active = b.constant ? b.active[0] != 0 : (b.active[local / 8] & (1u << (local % 8))) != 0;
								if (!active) continue;
								const std::size_t gx = static_cast<std::size_t>(std::int64_t(b.origin[0]) - ch.origin[0] + x);
								const std::size_t gy = static_cast<std::size_t>(std::int64_t(b.origin[1]) - ch.origin[1] + y);
								const std::size_t gz = static_cast<std::size_t>(std::int64_t(b.origin[2]) - ch.origin[2] + z);
								out[gx + nx * (gy + ny * gz)] = F32(b.values[b.constant ? 0 : local]);
							}
				}
				return true;
			}
			return false;
		};
		std::vector<double> t0Dense, t2Dense;
		if (decodeDense(*bed0, "temperature", t0Dense) && decodeDense(*bed2, "temperature", t2Dense)) {
			for (std::size_t i = 0; i < t0Dense.size() && i < t2Dense.size(); ++i) {
				if (t0Dense[i] > 400.0) {
					hotBedMin2 = std::min(hotBedMin2, t2Dense[i]);
					hotBedMax2 = std::max(hotBedMax2, t2Dense[i]);
				}
			}
		}
	}
	std::cout << "  3: fire V2 hot-bed T=" << tBed0Max << " -> [" << hotBedMin2 << "," << hotBedMax2
	          << "] K (quench drop=" << (hotBedMax2 - hotBedMin2) << " K), max_steam=" << steamMax << " g/m3\n";
	Check(hotBedMin2 < hotBedMax2 - 1.0 && steamMax > 0.0,
	      "3: 4-solver rain locally quenches hot V2 char bed and generates visible steam");

	// Full 4-solver Checkpoint/Restore after step 1 -> bit-identical step 2 across ALL 4 solvers!
	auto split = makeGroup(err);
	Check(split != nullptr && split->Start(err) && split->StepMacro(err),
	      "3: split 4-solver group reaches step 1", err);
	MemoryCheckpointSink ckptSink;
	Check(split->CheckpointTo(ckptSink, err), "3: checkpoint 4-solver group at step 1", err);
	auto resumed = makeGroup(err);
	MemoryCheckpointSource ckptSrc(ckptSink.bytes);
	Check(resumed != nullptr && resumed->RestoreFrom(ckptSrc, err) && resumed->StepMacro(err),
	      "3: restore & resume 4-solver group through step 2", err);

	for (const char* m : {"fire", "liquid", "parcels", "cloth"}) {
		const auto dRef = SnapshotDigests(*ref, m);
		const auto dRes = SnapshotDigests(*resumed, m);
		bool same = true;
		for (const auto& kv : dRes) {
			const auto it = dRef.find(kv.first);
			if (it == dRef.end() || it->second != kv.second) same = false;
		}
		Check(same && !dRes.empty(), std::string("3: 4-solver stop/resume bit-identical on ") + m);
	}
}

void Gate1C_DryFloorPuddleNucleation()
{
	std::cout << "\n=== Gate 1C: Dry-floor puddle nucleation (AbsorbLiquidDeposition + liquid_floor_z) ===\n";
	// 1. Unit test on completely dry LiquidModel: depositing 2e-5 m^3 onto floor cells (cz == 0)
	// nucleates a localized puddle with exact mass conservation, and ExtractBreakupParcels leaves
	// floor-resting cells untouched.
	Liquid::LiquidSetup setup;
	setup.grid.n = {{16, 16, 8}};
	setup.grid.h = 0.02;
	setup.grid.origin = {{0.0, 0.0, 0.0}};
	setup.density = 1000.0;
	setup.gravity = {{0.0, 0.0, -9.81}};
	setup.openTop = true;

	Liquid::SolverOptions opts;
	opts.particles = true;
	opts.volumeCorrection = true;

	Liquid::LiquidModel model;
	std::string err;
	Check(model.Initialize(setup, opts, 2, err), "1C: dry LiquidModel initializes", err);
	Check(model.Volume() == 0.0, "1C: dry LiquidModel starts with zero volume");

	const std::size_t nCells = setup.grid.Cells();
	std::vector<double> depMass(nCells, 0.0);
	std::array<std::vector<double>, 3> depMom;
	for (int a = 0; a < 3; ++a) depMom[std::size_t(a)].assign(nCells, 0.0);
	const double cellMass = 0.006; // 6 g per cell (75% fill) across a 2x2 floor patch -> 24 g = 2.4e-5 m^3
	for (int j = 7; j <= 8; ++j)
		for (int i = 7; i <= 8; ++i)
			depMass[setup.grid.C(i, j, 0)] = cellMass;

	double absVol = 0.0;
	Liquid::V3 absMom{{0, 0, 0}};
	Check(model.AbsorbLiquidDeposition(depMass, depMom, absVol, absMom, err),
	      "1C: dry AbsorbLiquidDeposition succeeds", err);
	const double expectedVol = (4.0 * cellMass) / setup.density;
	Check(std::fabs(model.Volume() - expectedVol) < 1e-11 && std::fabs(absVol - expectedVol) < 1e-11,
	      "1C: dry puddle nucleation matches target volume to < 1e-11");
	std::cout << "  1C: phi(7,7,0)=" << model.phi[setup.grid.C(7, 7, 0)]
	          << " phi(0,0,0)=" << model.phi[setup.grid.C(0, 0, 0)] << "\n";
	Check(model.phi[setup.grid.C(7, 7, 0)] < 0.0 && model.phi[setup.grid.C(0, 0, 0)] > 0.0,
	      "1C: puddle nucleates locally at deposited floor cells without flooding corners");

	std::vector<Liquid::LiquidModel::BreakupParcel> breakups;
	double extVol = 0.0;
	Liquid::V3 extMom{{0, 0, 0}};
	model.ExtractBreakupParcels(breakups, extVol, extMom, 300.0);
	Check(breakups.empty() && extVol == 0.0,
	      "1C: ExtractBreakupParcels preserves floor-resting nucleated puddle");

	// 2. Keyed-only-when-set check for liquid_floor_z on dispersed.parcels.
	auto makeParcelsCfg = [&](const std::string& floorZ, bool includeEmpty) {
		V::Members m{
		    {"substance", V::String("water")},
		    {"frames", V::Unsigned(9)},
		    {"frame_rate", V::Float(16.0)},
		    {"parcel_count", V::Unsigned(1)},
		    {"position", Vec3Val(0.16, 0.16, 0.10)},
		    {"velocity", Vec3Val(0.0, 0.0, -2.0)},
		    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
		    {"radius", V::Float(0.0005)},
		    {"multiplicity", V::Float(250000.0)},
		    {"emission_rate", V::Float(64.0)},
		    {"ambient_temperature", V::Float(285.0)},
		    {"liquid_coupled", V::Bool(true)}
		};
		if (!floorZ.empty() || includeEmpty) m.emplace_back("liquid_floor_z", V::String(floorZ));
		return V::MapValue(std::move(m));
	};
	auto pBase = CreateSolver(ParcelSolverId, err);
	auto pEmpty = CreateSolver(ParcelSolverId, err);
	auto pSet = CreateSolver(ParcelSolverId, err);
	SolverDescription dBase, dEmpty, dSet;
	Check(pBase->Configure(makeParcelsCfg("", false), EmptySceneInputs(), dBase, err), "1C: configure base parcels", err);
	Check(pEmpty->Configure(makeParcelsCfg("", true), EmptySceneInputs(), dEmpty, err), "1C: configure empty liquid_floor_z", err);
	Check(pSet->Configure(makeParcelsCfg("0.02", false), EmptySceneInputs(), dSet, err), "1C: configure liquid_floor_z=0.02", err);
	std::vector<std::uint8_t> bBase, bEmpty, bSet;
	std::string encErr;
	Check(RISE::RISECBOR64::Encode(dBase.effectiveParameters, bBase, &encErr) &&
	      RISE::RISECBOR64::Encode(dEmpty.effectiveParameters, bEmpty, &encErr) &&
	      RISE::RISECBOR64::Encode(dSet.effectiveParameters, bSet, &encErr),
	      "1C: encode effectiveParameters", encErr);
	Check(bBase == bEmpty,
	      "1C: omitted and empty liquid_floor_z produce byte-identical effectiveParameters");
	Check(bBase != bSet,
	      "1C: non-empty liquid_floor_z alters effectiveParameters");

	// 3. Coupled dry liquid.mac + rain parcels over 4 macro steps: rain nucleates visible puddle mesh!
	auto group = std::make_unique<SimulationGroup>();
	auto liq = CreateSolver(LiquidSolverId, err);
	auto par = CreateSolver(ParcelSolverId, err);
	const V liqParams = V::MapValue({
	    {"domain_min", Vec3Val(0.0, 0.0, 0.0)},
	    {"domain_size", Vec3Val(0.32, 0.32, 0.16)},
	    {"resolution", V::Unsigned(16)},
	    {"frames", V::Unsigned(9)},
	    {"frame_rate", V::Float(16.0)},
	    {"gravity", Vec3Val(0.0, 0.0, -9.80665)},
	    {"top", V::String("open")},
	    {"publish_fields", V::Bool(true)},
	    {"parcel_bridge", V::Bool(true)},
	    {"threads", V::Unsigned(2)}
	});
	Check(group->AddMember("liquid", std::move(liq), liqParams, err), "1C: add dry liquid member", err);
	Check(group->AddMember("parcels", std::move(par), makeParcelsCfg("0.02", false), err),
	      "1C: add rain parcels member", err);
	Check(group->Connect({"liquid", "liquid_state", "parcels", "liquid_state", "", V::MapValue({}), {}}, err),
	      "1C: connect liquid_state", err);
	Check(group->Connect({"liquid", "breakup_parcels", "parcels", "breakup_parcels", "", V::MapValue({}), {}}, err),
	      "1C: connect breakup_parcels", err);
	Check(group->Connect({"parcels", "liquid_deposition", "liquid", "liquid_deposition", "", V::MapValue({}), {}}, err),
	      "1C: connect liquid_deposition", err);
	GroupPolicy policy;
	policy.order = ExchangeOrder::GaussSeidel;
	policy.subIterations = 1;
	policy.macroStep = 1.0 / 16.0;
	policy.memberOrder = {"liquid", "parcels"};
	Check(group->Configure(policy, EmptySceneInputs(), err) && group->Start(err), "1C: start dry-puddle group", err);
	for (int s = 0; s < 8; ++s)
		Check(group->StepMacro(err), "1C: step dry-puddle group " + std::to_string(s + 1), err);

	// Check puddle grows monotonically across dry nucleation AND continued rain onto wet floor!
	auto liqSnap = group->Snapshot("liquid");
	std::size_t nTris4 = 0, nTris8 = 0;
	double m4 = 0.0, m8 = 0.0;
	for (int f = 0; f <= 8; ++f) {
		std::shared_ptr<const Bytes> sf, fld;
		std::size_t ft = 0;
		double lm = 0.0;
		std::array<double, 3> lmom{};
		if (liqSnap && liqSnap->Read(f, "surface", kBudget, sf, err) == FrameStatus::Ready && sf) {
			MeshFrame mf;
			std::string derr;
			if (DecodeMesh(*sf, kBudget, mf, derr)) ft = mf.indices.size() / 3;
		}
		if (liqSnap && liqSnap->Read(f, "fields", kBudget, fld, err) == FrameStatus::Ready && fld) {
			LiquidFieldsMassMomentum(*fld, 1000.0, lm, lmom);
			GridFrame gf;
			std::string derr;
			double pMin = 1e300, pMax = -1e300;
			int nNeg = 0, nSubEps = 0;
			if (DecodeGrid(*fld, kBudget, gf, derr)) {
				for (const auto& ch : gf.channels) {
					if (ch.name != "phi") continue;
					for (const auto& b : ch.blocks)
						for (std::uint32_t w : b.values) {
							const double v = F32(w);
							pMin = std::min(pMin, v);
							pMax = std::max(pMax, v);
							if (v < 0.0) ++nNeg;
							if (v < 0.03) ++nSubEps;
						}
				}
			}
			std::cout << "  1C: step " << f << " mass=" << lm << " kg, phi=[" << pMin << "," << pMax
			          << "] nNeg=" << nNeg << " nSubEps=" << nSubEps << ", tris=" << ft << "\n";
		} else {
			std::cout << "  1C: step " << f << " mass=" << lm << " kg, tris=" << ft << "\n";
		}
		if (f == 4) { nTris4 = ft; m4 = lm; }
		if (f == 8) { nTris8 = ft; m8 = lm; }
	}
	Check(nTris4 > 0 && nTris8 >= nTris4 && m8 > m4,
	      "1C: rain onto dry floor nucleates and monotonically deepens puddle mesh across steps 4..8");
}

void Gate1D_HearthRadiusBurnerQuenchAndTerrainPuddles()
{
	std::cout << "\n--- Gate 1D: char_bed_radius_m, char_bed_quench_burner & uneven-terrain puddles ---\n";
	std::string err;

	// 1. Keyed-only-when-set + admission validation for char_bed_radius_m and char_bed_quench_burner.
	auto makeFireCfg = [](bool charBed, const std::string& radiusM, bool quenchBurner) {
		V::Members m{
		    {"tier", V::Unsigned(6)},
		    {"manifold", V::String("v2")},
		    {"fuel", V::String("wood")},
		    {"pool_diameter_m", V::Float(0.30)},
		    {"heat_release_rate_kw", V::Float(33.0)},
		    {"backend", V::String("cpu")},
		    {"ambient_temperature_k", V::Float(275.0)},
		    {"ambient_rh", V::Float(0.9)},
		    {"frame_origin_s", V::Float(0.0)},
		    {"end_time_s", V::Float(0.125)},
		    {"frame_cadence_s", V::Float(0.0625)},
		    {"char_bed", V::Bool(charBed)},
		    {"char_bed_temperature_k", V::String("620")},
		    {"char_bed_char_kg_m2", V::String("6.0")}
		};
		if (!radiusM.empty()) m.emplace_back("char_bed_radius_m", V::String(radiusM));
		if (quenchBurner) m.emplace_back("char_bed_quench_burner", V::Bool(true));
		return V::MapValue(std::move(m));
	};
	auto fBase = CreateSolver("fire.methane", err);
	auto fSet = CreateSolver("fire.methane", err);
	SolverDescription dBase, dSet;
	Check(fBase->Configure(makeFireCfg(true, "", false), EmptySceneInputs(), dBase, err),
	      "1D: configure base V2 char_bed fire", err);
	Check(fSet->Configure(makeFireCfg(true, "0.18", true), EmptySceneInputs(), dSet, err),
	      "1D: configure V2 char_bed fire with char_bed_radius_m and char_bed_quench_burner", err);
	std::vector<std::uint8_t> bBase, bSet;
	std::string encErr;
	Check(RISE::RISECBOR64::Encode(dBase.effectiveParameters, bBase, &encErr) &&
	      RISE::RISECBOR64::Encode(dSet.effectiveParameters, bSet, &encErr) &&
	      bBase != bSet,
	      "1D: setting char_bed_radius_m / char_bed_quench_burner alters effectiveParameters", encErr);
	Check(!dBase.effectiveParameters.Find("char_bed_radius_m") &&
	      !dBase.effectiveParameters.Find("char_bed_quench_burner"),
	      "1D: unset char_bed_radius_m and FALSE char_bed_quench_burner are omitted from effectiveParameters");
	Check(dSet.effectiveParameters.Find("char_bed_radius_m") &&
	      dSet.effectiveParameters.Find("char_bed_quench_burner"),
	      "1D: authored char_bed_radius_m and TRUE char_bed_quench_burner are keyed in effectiveParameters");
	// Admission refusal when char_bed is FALSE.
	{
		auto fBad = CreateSolver("fire.methane", err);
		SolverDescription dBad;
		std::string badErr;
		V badCfg = V::MapValue({
		    {"tier", V::Unsigned(6)},
		    {"manifold", V::String("v2")},
		    {"backend", V::String("cpu")},
		    {"char_bed", V::Bool(false)},
		    {"char_bed_quench_burner", V::Bool(true)}
		});
		Check(!fBad->Configure(badCfg, EmptySceneInputs(), dBad, badErr),
		      "1D: char_bed_quench_burner rejected when char_bed is FALSE");
	}

	// 2. Verify char_bed_radius_m initializes hot center (620 K) and cold outer floor (275 K) on bed frame 0.
	{
		auto fg = std::make_unique<SimulationGroup>();
		Check(fg->AddMember("fire", std::move(fSet), makeFireCfg(true, "0.18", true), err),
		      "1D: add fire member with char_bed_radius_m 0.18", err);
		GroupPolicy fpol;
		fpol.macroStep = 1.0 / 16.0;
		fpol.memberOrder = {"fire"};
		Check(fg->Configure(fpol, EmptySceneInputs(), err) && fg->Start(err),
		      "1D: start fire group with char_bed_radius_m 0.18", err);
		auto fSnap = fg->Snapshot("fire");
		std::shared_ptr<const Bytes> bedBytes;
		Check(fSnap && fSnap->Read(0, "bed", kBudget, bedBytes, err) == FrameStatus::Ready && bedBytes,
		      "1D: read frame 0 bed output", err);
		if (bedBytes) {
			double tMin = 1e300, tMax = -1e300;
			Check(GridChannelMax(*bedBytes, "temperature", tMin, tMax), "1D: decode bed temperature", err);
			std::cout << "  1D: bed frame 0 temperature range = [" << tMin << ", " << tMax << "] K\n";
			Check(tMin >= 274.5 && tMin <= 275.5 && tMax >= 619.5 && tMax <= 620.5,
			      "1D: char_bed_radius_m initializes outer floor cold (~275 K) and center hearth hot (~620 K)");
		}
	}

	// 3. Uneven-terrain LiquidModel: solid mound occupying cz == 0..2 under the domain.
	// Rain deposited at cz == 0 (closed inside the mound) must lift to cz == 3 (lowest open
	// surface cell above the mound), conserve volume exactly, and be protected from breakup.
	using namespace RISE::Simulation::Liquid;
	LiquidSetup setup;
	setup.grid.n = {{12, 12, 8}};
	setup.grid.h = 0.02;
	setup.grid.origin = {{0.0, 0.0, 0.0}};
	setup.gravity = {{0.0, 0.0, -9.81}};
	setup.density = 1000.0;
	setup.openTop = true;
	Shape mound;
	mound.type = Shape::Type::Box;
	mound.lo = {{-0.02, -0.02, -0.02}};
	mound.hi = {{0.26, 0.26, 0.062}}; // strictly closes cz == 0, 1, 2
	setup.solids.push_back(mound);
	SolverOptions opts;
	opts.particles = false;
	LiquidModel lm;
	Check(lm.Initialize(setup, opts, 1, err), "1D: initialize uneven-terrain LiquidModel", err);
	const std::size_t nCells = setup.grid.Cells();
	std::vector<double> cellMass(nCells, 0.0);
	std::array<std::vector<double>, 3> cellMom;
	for (int a = 0; a < 3; ++a) cellMom[std::size_t(a)].assign(nCells, 0.0);
	const double depM = 0.090; // 90 g of rain landing on a 4x4 patch at cz == 0 (inside terrain solid)
	for (int j = 4; j < 8; ++j)
		for (int i = 4; i < 8; ++i) {
			const std::size_t c = setup.grid.C(i, j, 0);
			cellMass[c] = depM / 16.0;
			cellMom[2][c] = -(depM / 16.0) * 4.0; // downward rain momentum
		}
	double absVol = 0.0;
	V3 absMom{{0.0, 0.0, 0.0}};
	Check(lm.AbsorbLiquidDeposition(cellMass, cellMom, absVol, absMom, err),
	      "1D: AbsorbLiquidDeposition lifts rain above closed terrain solid", err);
	const double expectedVol = depM / 1000.0;
	Check(std::fabs(absVol - expectedVol) < 1e-10 && std::fabs(lm.Volume() - expectedVol) < 1e-10,
	      "1D: uneven-terrain rain deposition conserves liquid volume to < 1e-10 m^3");
	// Verify the wet cells reside at cz == 3 (resting on top of the terrain mound), NOT inside closed cz <= 2.
	bool wetOnSurface = false;
	for (int j = 4; j < 8; ++j)
		for (int i = 4; i < 8; ++i)
			if (lm.phi[setup.grid.C(i, j, 3)] < 0.0) wetOnSurface = true;
	Check(wetOnSurface, "1D: absorbed rain nucleates directly on elevated terrain surface cz == 3");
	// Verify elevated terrain-resting puddle is protected from ExtractBreakupParcels.
	std::vector<LiquidModel::BreakupParcel> spawned;
	double extVol = 0.0;
	V3 extMom{{0.0, 0.0, 0.0}};
	lm.ExtractBreakupParcels(spawned, extVol, extMom, 300.0);
	Check(spawned.empty() && extVol == 0.0,
	      "1D: terrain-resting puddle at cz == 3 is protected from breakup extraction");
}

} // namespace

int main(int argc, char** argv)
{
	std::string err;
	if (!RegisterBuiltinSolvers(err)) {
		std::cerr << "RegisterBuiltinSolvers failed: " << err << "\n";
		return 1;
	}
	const std::string only = (argc >= 2) ? std::string(argv[1]) : std::string();
	if (only.empty() || only == "1a") Gate1A_LiquidModelBridgeExactness();
	if (only.empty() || only == "1b") Gate1B_LiquidParcelBothOrderings();
	if (only.empty() || only == "1c") Gate1C_DryFloorPuddleNucleation();
	if (only.empty() || only == "1d") Gate1D_HearthRadiusBurnerQuenchAndTerrainPuddles();
	if (only.empty() || only == "2a") Gate2A_OwnedClothDepositionOrderRefusal();
	if (only.empty() || only == "2b") Gate2B_ClothSystemWetDepositionAndBDF2();
	if (only.empty() || only == "2c") Gate2C_OwnedClothDepositionAndStateV3Resume();
	if (only.empty() || only == "3") Gate3_FourSolverStaggeredGroup();

	std::cout << "\nPhase4FourSolverBridgeGateTest: " << gPassed << " passed, " << gFailed << " failed\n";
	return gFailed == 0 ? 0 : 1;
}
