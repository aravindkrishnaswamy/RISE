//////////////////////////////////////////////////////////////////////
//
//  FireCharBedCouplingTest.cpp - Phase 2 Step 2 verification:
//    - Char-bed substep evaluator, CBOR codec, and frozen-snapshot rollback
//    - 300.0 K isothermal wet-bed zero-drift wired in FireSolver
//    - 373.15 K isothermal wet-bed zero-drift wired in FireSolver
//    - Two-way SimulationGroup rain dousing hot glowing char bed
//      (bed_deposition -> cooling bed -> boiling -> visible steam)
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/Fire/FireWetCompanion.h"
#include "../src/Library/Simulation/Bed/CharBedColumn.h"
#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Parcels/ParcelSolver.h"
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Utilities/RISECBOR64.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace RISE;
using namespace RISE::FireSim;
using namespace RISE::Simulation;
using V = RISECBOR64::Value;

namespace {

int gPassed = 0;
int gFailed = 0;

void Check(bool ok, const std::string& label)
{
	if (ok) {
		++gPassed;
	} else {
		++gFailed;
		std::cerr << "FAIL: " << label << "\n";
	}
}

float UnpackF32(std::uint32_t w)
{
	float v = 0.0f;
	std::memcpy(&v, &w, 4u);
	return v;
}

bool ChannelMinMax(const GridFrame& frame, const std::string& name, double& outMin, double& outMax)
{
	for (const auto& ch : frame.channels) {
		if (ch.name != name) continue;
		const std::size_t cells = std::size_t(ch.dimensions[0]) * ch.dimensions[1] * ch.dimensions[2];
		const float bg = UnpackF32(ch.background[0]);
		std::vector<float> vals(cells, bg);
		for (const auto& b : ch.blocks) {
			for (std::uint32_t z = 0; z < b.dimensions[2]; ++z)
				for (std::uint32_t y = 0; y < b.dimensions[1]; ++y)
					for (std::uint32_t x = 0; x < b.dimensions[0]; ++x) {
						const std::size_t loc = x + std::size_t(b.dimensions[0]) * (y + std::size_t(b.dimensions[1]) * z);
						const bool act = b.constant ? (b.active[0] != 0) : ((b.active[loc / 8] & (1u << (loc % 8))) != 0);
						const float v = act ? UnpackF32(b.values[b.constant ? 0u : loc]) : bg;
						const std::size_t gx = static_cast<std::size_t>(std::int64_t(b.origin[0]) - ch.origin[0]) + x;
						const std::size_t gy = static_cast<std::size_t>(std::int64_t(b.origin[1]) - ch.origin[1]) + y;
						const std::size_t gz = static_cast<std::size_t>(std::int64_t(b.origin[2]) - ch.origin[2]) + z;
						vals[(gz * ch.dimensions[1] + gy) * ch.dimensions[0] + gx] = v;
					}
		}
		outMin = std::numeric_limits<double>::infinity();
		outMax = -std::numeric_limits<double>::infinity();
		for (float v : vals) {
			outMin = std::min<double>(outMin, v);
			outMax = std::max<double>(outMax, v);
		}
		return true;
	}
	return false;
}

class CaptureSink final : public IFrameSink {
public:
	struct Entry {
		std::int64_t index;
		std::string output;
		double time;
		std::shared_ptr<const Bytes> payload;
	};
	std::vector<Entry> entries;
	bool Publish(std::int64_t index, const std::string& output, double time,
	             std::shared_ptr<const Bytes> payload, const Bytes&, std::string&) override
	{
		entries.push_back({index, output, time, std::move(payload)});
		return true;
	}
	std::shared_ptr<const Bytes> Find(std::int64_t index, const std::string& output) const
	{
		for (const auto& e : entries)
			if (e.index == index && e.output == output) return e.payload;
		return nullptr;
	}
};

void TestCharBedStateCodecAndTentativeRollback()
{
	FireCharBedConfig cfg;
	cfg.enabled = true;
	cfg.initialTemperatureK = 350.0;
	cfg.initialCharKGPerM2 = 4.5;
	cfg.initialWaterKGPerM2 = 1.25;
	cfg.emissivity = 0.92;
	cfg.convectionWPerM2K = 15.0;

	FireCharBedState bed;
	bed.Reset(3u, 3u, 0.05, cfg);
	bed.cells[4].temperatureK = 373.15;
	bed.cells[4].pendingCoolingJPerM2 = 123.45;

	V encoded;
	FireCharBedState decoded;
	std::string err;
	Check(EncodeCharBedState(bed, encoded, &err) && DecodeCharBedState(encoded, decoded, &err),
	      "FireCharBedState CBOR encode/decode succeeds");
	bool exact = decoded.Active() && decoded.nx == bed.nx && decoded.ny == bed.ny &&
	             decoded.emissivity == bed.emissivity && decoded.convectionWPerM2K == bed.convectionWPerM2K;
	for (std::size_t i = 0; exact && i < bed.FaceCount(); ++i) {
		exact = exact &&
		        decoded.cells[i].charMassKGPerM2 == bed.cells[i].charMassKGPerM2 &&
		        decoded.cells[i].waterMassKGPerM2 == bed.cells[i].waterMassKGPerM2 &&
		        decoded.cells[i].fuelMassKGPerM2 == bed.cells[i].fuelMassKGPerM2 &&
		        decoded.cells[i].temperatureK == bed.cells[i].temperatureK &&
		        decoded.cells[i].pendingCoolingJPerM2 == bed.cells[i].pendingCoolingJPerM2;
	}
	Check(exact, "FireCharBedState CBOR round-trip is bit-exact");

	// Tentative substep from frozen snapshot must NOT mutate bed and must repeat identically.
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	MethaneCellState hotGas;
	hotGas.temperatureK = 900.0;
	const double rho = 1.176 * (300.0 / 900.0);
	hotGas.constituent[MethaneO2] = 0.233 * rho;
	hotGas.constituent[MethaneN2] = 0.767 * rho;
	std::array<double, MethaneSpeciesCount> hs{};
	fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(900.0, hs.data(), hs.size(), &err);
	hotGas.sensibleEnergyJPerM3 = hotGas.constituent[MethaneO2] * hs[MethaneO2] +
	                              hotGas.constituent[MethaneN2] * hs[MethaneN2];
	std::vector<MethaneCellState> core(3u * 3u * 2u, hotGas);

	FireCharBedSubstepResult r1, r2;
	Check(EvaluateCharBedSubstep({{3u, 3u, 2u}}, 0.05, 900.0, 300.0, 2300.0, 0.01,
	                             core, fuel, nullptr, nullptr, nullptr, bed, r1, &err),
	      "first tentative char-bed substep succeeds");
	Check(EvaluateCharBedSubstep({{3u, 3u, 2u}}, 0.05, 900.0, 300.0, 2300.0, 0.01,
	                             core, fuel, nullptr, nullptr, nullptr, bed, r2, &err),
	      "second tentative char-bed substep from same frozen snapshot succeeds");
	Check(bed.cells[4].waterMassKGPerM2 == 1.25 &&
	      r1.nextState.cells[4].waterMassKGPerM2 == r2.nextState.cells[4].waterMassKGPerM2 &&
	      r1.bedWaterVaporRateKGPerM3S[4] > 0.0 &&
	      r1.bedWaterVaporRateKGPerM3S == r2.bedWaterVaporRateKGPerM3S,
	      "tentative char-bed substep never mutates input snapshot and boils water deterministically");

	// Positive control with a closed form: a 373.15 K wet bed under an isothermal 900 K
	// column (top boundary 900 K) sees q_in = sigma 900^4 exactly (the sweep preserves
	// isothermal columns), holds its boiling plateau, and boils
	//   m_dot = [eps (sigma 900^4 - sigma 373.15^4) + h (900 - 373.15)] / L_v(373.15)
	// (gas headroom is far from binding: 0.5 * rho * dh * dz / dt >> h dT).
	FireCharBedConfig boil = cfg;
	boil.initialTemperatureK = 373.15;
	FireCharBedState boilBed;
	boilBed.Reset(3u, 3u, 0.05, boil);
	FireCharBedSubstepResult rb;
	Check(EvaluateCharBedSubstep({{3u, 3u, 2u}}, 0.05, 900.0, 300.0, 2300.0, 0.01,
	                             core, fuel, nullptr, nullptr, nullptr, boilBed, rb, &err),
	      "373.15 K wet bed under a 900 K column advances");
	Parcels::SubstanceRecord water;
	Check(Parcels::FindSubstance("water", water, err), "water record");
	const double sigma = 5.670374419e-8;
	const double qNet = 0.92 * sigma * (std::pow(900.0, 4.0) - std::pow(373.15, 4.0)) + 15.0 * (900.0 - 373.15);
	const double expectedRate = qNet / water.LatentHeat(373.15);
	const double gotRate = rb.bedWaterVaporRateKGPerM3S.empty() ? 0.0 : rb.bedWaterVaporRateKGPerM3S[4] * 0.05;
	Check(std::fabs(gotRate - expectedRate) <= 1e-9 * expectedRate && rb.nextState.cells[4].temperatureK == 373.15 &&
	      std::fabs((1.25 - rb.nextState.cells[4].waterMassKGPerM2) - expectedRate * 0.01) <= 1e-9 * expectedRate * 0.01,
	      "wet bed under hot gas boils the closed-form rate (got " + std::to_string(gotRate) + ", expected " +
	          std::to_string(expectedRate) + " kg/m2/s)");
}

// Solver-level positive control: a 373.15 K wet bed under 300 K ambient air (no
// isothermal init) must COOL by a computable amount and must not boil (a bed
// disconnected from the gas would sit at 373.15 K).  Far from the central inert
// plume the floor gas is ~300 K and the column is transparent air, so the bed sees
// q_in = sigma 300^4 and C(T) dT/dt = -eps sigma (T^4 - 300^4) - h (T - T_gas).
// Reference: that ODE integrated with T_gas = 300 K and the records' enthalpies.
// Tolerance: the floor gas warms by <= ~1 K in 0.0625 s from this very flux (15 K/s
// = h dT / (rho c_p dz)), which lowers the convective share by <= 1 K / 73 K; 3%
// of the drop plus one binary32 ulp at 373 K covers it.
void TestWetBedCoolsInAmbientAir()
{
	std::string err;
	auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
	const V params = V::MapValue({
		{"tier", V::Unsigned(4)}, {"backend", V::String("cpu")}, {"workers", V::Unsigned(8)},
		{"inert_plume", V::Bool(true)}, {"char_bed", V::Bool(true)},
		{"char_bed_temperature_k", V::String("373.15")}, {"char_bed_char_kg_m2", V::String("4")},
		{"char_bed_water_kg_m2", V::String("2")}, {"char_bed_emissivity", V::String("0.92")},
		{"char_bed_convection_w_m2k", V::String("15")},
		{"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)}});
	SolverDescription desc;
	const bool ok = fire && fire->Configure(params, EmptySceneInputs(), desc, err) && fire->Start(err);
	Check(ok, "ambient wet-bed control configures and starts" + (ok ? "" : ": " + err));
	if (!ok) return;
	CaptureSink sink;
	AdvanceRequest req;
	req.mode = AdvanceRequest::Mode::MacroStep;
	AdvanceResult res;
	req.macroEnd = 0.0;
	bool adv = fire->Advance(req, sink, nullptr, nullptr, res, err);
	req.macroEnd = 0.0625;
	adv = adv && fire->Advance(req, sink, nullptr, nullptr, res, err);
	Check(adv, "ambient wet-bed control advances to 0.0625 s" + (adv ? "" : ": " + err));
	auto bed1 = sink.Find(1, "bed");
	GridFrame g;
	if (!bed1 || !DecodeGrid(*bed1, SimulationGridCodecBudget(), g, err)) { Check(false, "ambient bed frame decodes"); return; }
	// Corner face (0, 0): read temperature and water.
	auto at00 = [&](const char* name) -> double {
		for (const auto& ch : g.channels) {
			if (ch.name != name) continue;
			for (const auto& b : ch.blocks)
				if (b.origin[0] == 0 && b.origin[1] == 0)
					return double(UnpackF32(b.values[b.constant ? 0u : 0u]));
		}
		return -1.0;
	};
	const double tBed = at00("temperature"), wBed = at00("water_mass");
	Simulation::CharBed::Materials m;
	Check(Simulation::CharBed::DefaultMaterials(m, err), "bed materials");
	Simulation::CharBed::CellState c;
	c.charMassKGPerM2 = 4.0; c.waterMassKGPerM2 = 2.0; c.temperatureK = 373.15;
	const double sigma = 5.670374419e-8;
	double t = 373.15;
	const int n = 20000;
	const double dt = 0.0625 / n;
	for (int i = 0; i < n; ++i) {
		const double q = -0.92 * sigma * (std::pow(t, 4.0) - std::pow(300.0, 4.0)) - 15.0 * (t - 300.0);
		c.temperatureK = t;
		const double h0 = Simulation::CharBed::Enthalpy(m, c);
		c.temperatureK = t - 1e-3;
		const double cap = (h0 - Simulation::CharBed::Enthalpy(m, c)) / 1e-3;
		t += dt * q / cap;
	}
	const double drop = 373.15 - t, got = 373.15 - tBed;
	Check(drop > 0.005 && std::fabs(got - drop) <= 0.03 * drop + 3.1e-5,
	      "wet bed in 300 K air cools by the closed-form amount (got " + std::to_string(got) + " K, expected " +
	          std::to_string(drop) + " K)");
	Check(wBed == 2.0, "a cooling wet bed below boiling keeps its water (no spurious evaporation)");
}


void TestIsothermalWetBedZeroDrift(double targetTempK, const std::string& tag)
{
	std::string err;
	auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
	Check(fire != nullptr, tag + ": create FireSolver");
	if (!fire) return;

	char tBuf[32];
	std::snprintf(tBuf, sizeof(tBuf), "%.17g", targetTempK);
#if defined(__APPLE__)
	const char* kPreferredBackend = "metal";
#else
	const char* kPreferredBackend = "cpu";
#endif
	const V params = V::MapValue({
		{"tier", V::Unsigned(4)},
		{"backend", V::String(kPreferredBackend)},
		{"workers", V::Unsigned(8)},
		{"inert_plume", V::Bool(true)},
		{"char_bed", V::Bool(true)},
		{"char_bed_isothermal_init", V::Bool(true)},
		{"char_bed_temperature_k", V::String(tBuf)},
		{"char_bed_char_kg_m2", V::String("4")},
		{"char_bed_water_kg_m2", V::String("2")},
		{"frame_origin_s", V::Float(0.0)},
		{"end_time_s", V::Float(0.0625)}
	});
	SolverDescription desc;
	const bool cfgOk = fire->Configure(params, EmptySceneInputs(), desc, err);
	Check(cfgOk, tag + ": FireSolver configures" + (cfgOk ? "" : ": " + err));
	if (!cfgOk) return;
	Check(desc.cache.outputs.size() == 2 && desc.cache.outputs[1].name == "bed",
	      tag + ": FireSolver declares 2D bed output alongside volume");
	const bool startOk = fire->Start(err);
	Check(startOk, tag + ": FireSolver starts" + (startOk ? "" : ": " + err));
	if (!startOk) return;

	CaptureSink sink;
	AdvanceRequest req;
	req.mode = AdvanceRequest::Mode::MacroStep;
	req.macroEnd = 0.0;
	AdvanceResult res;
	Check(fire->Advance(req, sink, nullptr, nullptr, res, err), tag + ": initial t=0 MacroStep");
	req.macroEnd = 0.03125;
	const bool midOk = fire->Advance(req, sink, nullptr, nullptr, res, err);
	Check(midOk, tag + ": advance to midpoint 0.03125 s succeeds" + (midOk ? "" : ": " + err));
	std::shared_ptr<const SolverStateToken> savedState;
	const bool saveOk = midOk && fire->SaveState(savedState, err);
	Check(saveOk && savedState != nullptr, tag + ": SaveState captures char-bed + wet-companion v15 checkpoint");
	req.macroEnd = 0.0625;
	const bool advOk = midOk && fire->Advance(req, sink, nullptr, nullptr, res, err);
	Check(advOk && res.status == AdvanceResult::Status::Finished,
	      tag + ": advance to 0.0625 s finishes cleanly" + (advOk ? "" : ": " + err));

	auto vol1 = sink.Find(1, "volume");
	auto bed1 = sink.Find(1, "bed");
	Check(vol1 != nullptr && bed1 != nullptr, tag + ": frame 1 publishes both volume and bed");
	if (!vol1 || !bed1) return;

	if (saveOk && savedState) {
		// Verify RestoreState -> replay to 0.0625 s reproduces both volume and bed bit-identically.
		const bool restOk = fire->RestoreState(*savedState, err);
		Check(restOk, tag + ": RestoreState loads char-bed v15 checkpoint" + (restOk ? "" : ": " + err));
		CaptureSink rSink;
		AdvanceRequest rReq;
		rReq.mode = AdvanceRequest::Mode::MacroStep;
		rReq.macroEnd = 0.0625;
		AdvanceResult rRes;
		const bool rOk = restOk && fire->Advance(rReq, rSink, nullptr, nullptr, rRes, err);
		auto rVol1 = rSink.Find(1, "volume");
		auto rBed1 = rSink.Find(1, "bed");
		Check(rOk && rVol1 && rBed1 && *rVol1 == *vol1 && *rBed1 == *bed1,
		      tag + ": SaveState/RestoreState replays volume and bed frames bit-identically");
	}

	GridFrame gVol, gBed;
	Check(DecodeGrid(*vol1, SimulationGridCodecBudget(), gVol, err) &&
	      DecodeGrid(*bed1, SimulationGridCodecBudget(), gBed, err),
	      tag + ": volume and bed frames decode");

	double tGasMin = 0, tGasMax = 0, steamMin = 0, steamMax = 0;
	double tBedMin = 0, tBedMax = 0, wBedMin = 0, wBedMax = 0;
	Check(ChannelMinMax(gVol, "temperature", tGasMin, tGasMax) &&
	      ChannelMinMax(gVol, "steam", steamMin, steamMax) &&
	      ChannelMinMax(gBed, "temperature", tBedMin, tBedMax) &&
	      ChannelMinMax(gBed, "water_mass", wBedMin, wBedMax),
	      tag + ": extract gas/steam/bed channels");

	const double gasDrift = std::max(std::fabs(tGasMin - targetTempK), std::fabs(tGasMax - targetTempK));
	const double bedDrift = std::max(std::fabs(tBedMin - targetTempK), std::fabs(tBedMax - targetTempK));
	const double waterDrift = std::max(std::fabs(wBedMin - 2.0), std::fabs(wBedMax - 2.0));
	Check(gasDrift < 1e-3, tag + ": isothermal gas temperature zero drift (max drift=" + std::to_string(gasDrift) + " K)");
	Check(bedDrift < 1e-3, tag + ": isothermal bed temperature zero drift (max drift=" + std::to_string(bedDrift) + " K)");
	Check(waterDrift < 1e-5, tag + ": isothermal bed water mass zero drift (max drift=" + std::to_string(waterDrift) + " kg/m2)");
	Check(steamMax == 0.0 && steamMin == 0.0, tag + ": isothermal wet bed produces zero spurious steam");
}

void TestRainDousingHotCharBed()
{
	std::string err;
	SimulationGroup group;
	auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
	auto rain = CreateSolver(ParcelSolverId, err);
	Check(fire && rain, "rain-on-bed: create fire and parcel solvers");

	// Hot 480 K char bed in cool 300 K air: rain deposition hits the 373.15 K
	// boiling plateau and emits saturated 373.15 K steam into cool ambient air,
	// where it immediately re-condenses into visible white steam ("steam" > 0).
#if defined(__APPLE__)
	const char* kPreferredBackend = "metal";
#else
	const char* kPreferredBackend = "cpu";
#endif
	const V fireParams = V::MapValue({
		{"tier", V::Unsigned(4)},
		{"backend", V::String(kPreferredBackend)},
		{"workers", V::Unsigned(8)},
		{"inert_plume", V::Bool(true)},
		{"char_bed", V::Bool(true)},
		{"char_bed_temperature_k", V::String("480")},
		{"char_bed_char_kg_m2", V::String("2.0")},
		{"char_bed_water_kg_m2", V::String("0")},
		{"frame_origin_s", V::Float(0.0)},
		{"end_time_s", V::Float(0.0625)}
	});
	// Water rain falling onto the hot 480 K char bed at (0.70, 1.07, 0.05) — outside
	// the central 100 kW inert-plume burner radius so the boiling saturated steam enters
	// cool 300 K air and re-condenses into visible white steam ("steam" > 0 g/m^3).
	const V rainParams = V::MapValue({
		{"substance", V::String("water")},
		{"fire_coupled", V::Bool(true)},
		{"bed_plane_z", V::String("0.02")},
		{"frames", V::Unsigned(3)},
		{"frame_rate", V::Float(32.0)},
		{"parcel_count", V::Unsigned(64)},
		{"multiplicity", V::Float(500.0)},
		{"radius", V::Float(2e-4)},
		{"temperature", V::Float(300.0)},
		{"position", V::ArrayValue({V::Float(0.70), V::Float(1.07), V::Float(0.05)})},
		{"velocity", V::ArrayValue({V::Float(0.0), V::Float(0.0), V::Float(-2.5)})},
		{"substeps", V::Unsigned(4)},
		{"workers", V::Unsigned(8)}
	});

	Check(group.AddMember("fire", std::move(fire), fireParams, err), "rain-on-bed: add fire");
	Check(group.AddMember("rain", std::move(rain), rainParams, err), "rain-on-bed: add rain");
	Check(group.Connect({"fire", "medium_state", "rain", "medium_state", "", V::MapValue({}), {}}, err),
	      "rain-on-bed: connect medium_state");
	Check(group.Connect({"rain", "continuum_sources", "fire", "continuum_sources", "", V::MapValue({}), {}}, err),
	      "rain-on-bed: connect continuum_sources");
	Check(group.Connect({"rain", "bed_deposition", "fire", "bed_deposition", "", V::MapValue({}), {}}, err),
	      "rain-on-bed: connect bed_deposition");

	GroupPolicy policy;
	policy.order = ExchangeOrder::GaussSeidel;
	policy.subIterations = 1;
	policy.macroStep = 0.03125;
	policy.memberOrder = {"rain", "fire"};
	const bool cfgOk = group.Configure(policy, EmptySceneInputs(), err);
	Check(cfgOk, "rain-on-bed: configure group" + (cfgOk ? "" : ": " + err));
	const bool startOk = cfgOk && group.Start(err);
	Check(startOk, "rain-on-bed: start group" + (startOk ? "" : ": " + err));
	const bool s1 = startOk && group.StepMacro(err);
	Check(s1, "rain-on-bed: macro step 1 (0 -> 0.03125 s)" + (s1 ? "" : ": " + err));
	const bool s2 = s1 && group.StepMacro(err);
	Check(s2, "rain-on-bed: macro step 2 (0.03125 -> 0.0625 s)" + (s2 ? "" : ": " + err));
	if (!s2) return;

	auto snap = group.Snapshot("fire");
	Check(snap != nullptr, "rain-on-bed: fire snapshot available");
	std::shared_ptr<const Bytes> vol1, bed0, bed1;
	Check(snap->Read(1, "volume", SimulationGridCodecBudget(), vol1, err) == FrameStatus::Ready &&
	      snap->Read(0, "bed", SimulationGridCodecBudget(), bed0, err) == FrameStatus::Ready &&
	      snap->Read(1, "bed", SimulationGridCodecBudget(), bed1, err) == FrameStatus::Ready,
	      "rain-on-bed: volume and bed frames ready");
	if (!vol1 || !bed0 || !bed1) return;

	GridFrame gVol1, gBed0, gBed1;
	Check(DecodeGrid(*vol1, SimulationGridCodecBudget(), gVol1, err) &&
	      DecodeGrid(*bed0, SimulationGridCodecBudget(), gBed0, err) &&
	      DecodeGrid(*bed1, SimulationGridCodecBudget(), gBed1, err),
	      "rain-on-bed: decode volume and bed frames");

	double tBed0Min = 0, tBed0Max = 0, tBed1Min = 0, tBed1Max = 0;
	double steamMin = 0, steamMax = 0;
	Check(ChannelMinMax(gBed0, "temperature", tBed0Min, tBed0Max) &&
	      ChannelMinMax(gBed1, "temperature", tBed1Min, tBed1Max) &&
	      ChannelMinMax(gVol1, "steam", steamMin, steamMax),
	      "rain-on-bed: read bed temperature and steam channels");

	std::cout << "  rain-on-bed: T_bed0=[" << tBed0Min << "," << tBed0Max
	          << "] -> T_bed1=[" << tBed1Min << "," << tBed1Max
	          << "] K, max_steam=" << steamMax << " g/m3\n";
	Check(tBed0Min == 480.0 && tBed1Min < 420.0,
	      "rain-on-bed: water deposition significantly cools hot char bed at impact zone");
	Check(steamMin >= 0.0 && steamMax > 0.0,
	      "rain-on-bed: boiling water off hot bed re-condenses into positive visible steam (g/m3)");
}

} // namespace

int main()
{
	std::string err;
	Check(RegisterBuiltinSolvers(err), "builtin solvers register");
	TestCharBedStateCodecAndTentativeRollback();
	TestIsothermalWetBedZeroDrift(300.0, "iso-300K");
	TestIsothermalWetBedZeroDrift(373.15, "iso-373.15K");
	TestWetBedCoolsInAmbientAir();
	TestRainDousingHotCharBed();
	std::cout << "FireCharBedCouplingTest: " << gPassed << " passed, " << gFailed << " failed\n";
	return gFailed ? 1 : 0;
}
