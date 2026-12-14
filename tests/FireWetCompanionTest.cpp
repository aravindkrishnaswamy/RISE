//////////////////////////////////////////////////////////////////////
//
//  FireWetCompanionTest.cpp - Phase 2 Step 1 tests:
//    - Wet companion adapter thermodynamics, saturation, CFT burden,
//      adjoint MAC momentum restriction, Zalesak FCT conservation,
//      and CBOR checkpoint round-trip
//    - Phase 1 parcel fire deferrals (fire_coupled [16, 45] kg/kmol
//      carrier molar mass, 300 K default head_floor, |dt*S_div| <= 0.45)
//    - FireSolver MacroStep, SaveState/RestoreState bit-identity, and
//      two-way SimulationGroup coupling with dispersed.parcels
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/Fire/FireWetCompanion.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Fire/FireParameterSchema.h"
#include "../src/Library/Simulation/Fire/FireRunCheckpoint.h"
#include "../src/Library/Simulation/Fire/FireRunDriver.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationParameterSchema.h"
#include "../src/Library/Utilities/FireProductionForce.h"
#include "../src/Library/Simulation/Parcels/ParcelSolver.h"
#include "../src/Library/Simulation/Parcels/ParcelPorts.h"
#include "../src/Library/Simulation/Parcels/ParcelDeposition.h"
#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"
#include "../src/Library/Utilities/FireProductionSourceKernel.h"
#include "../src/Library/Utilities/RISECBOR64.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstdlib>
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

MethaneCellState MakeDryAirState(const FireSimulationMethaneRecord& fuel, double T)
{
	MethaneCellState s;
	const double rhoAmb = 1.176 * (300.0 / T);
	s.constituent[MethaneO2] = 0.233 * rhoAmb;
	s.constituent[MethaneN2] = 0.767 * rhoAmb;
	s.rhoTotalZ = 0.0;
	s.temperatureK = T;
	std::string err;
	std::array<double, MethaneSpeciesCount> hs{};
	fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(T, hs.data(), hs.size(), &err);
	double h = 0.0;
	for (std::size_t k = 0; k < MethaneSpeciesCount; ++k) h += s.constituent[k] * hs[k];
	s.sensibleEnergyJPerM3 = h;
	return s;
}

void TestThermodynamicsAndHeatCapacityRatio()
{
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	Check(std::fabs(WetCompanionLiquidSensibleEnthalpyJPerKG(300.0, fuel)) < 1e-12,
	      "liquid sensible enthalpy anchored at 300 K");
	Check(std::fabs(WetCompanionLiquidSpecificHeatJPerKGK(300.0, fuel) - 4180.0) < 1e-9,
	      "liquid specific heat at 300 K matches SubstanceRecord water liquidCp (4180 J/(kg*K))");
	Check(std::fabs(WetCompanionLiquidSensibleEnthalpyJPerKG(373.15, fuel) - 4180.0 * 73.15) < 1e-6,
	      "liquid sensible enthalpy at 373.15 K");

	// Verify L_v(T) = L_v(300) + h_s,v(T) - h_s,l(T) stays >= 2.11 MJ/kg across [300, 5000] K.
	double minLv = 1e30;
	for (double T : {300.0, 373.15, 500.0, 1000.0, 2000.0, 3500.0, 5000.0}) {
		std::array<double, MethaneSpeciesCount> hs{};
		std::string err;
		const bool ok = fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(T, hs.data(), hs.size(), &err);
		const double hl = WetCompanionLiquidSensibleEnthalpyJPerKG(T, fuel);
		const double lv = WetCompanionLatentHeatRefJPerKG() + hs[MethaneH2O] - hl;
		if (ok) minLv = std::min(minLv, lv);
	}
	Check(minLv >= 2.11e6, "companion L_v(T) >= 2.11 MJ/kg across [300, 5000] K");

	const MethaneCellState dryAir = MakeDryAirState(fuel, 400.0);
	Check(std::fabs(PreviewWetHeatCapacityRatio(dryAir, fuel, 0.0, 0.0) - 1.0) < 1e-12,
	      "dry heat capacity ratio is identically 1.0");
	const double rWet = PreviewWetHeatCapacityRatio(dryAir, fuel, 0.25, 0.15);
	std::array<double, MethaneSpeciesCount> cps{};
	std::string err;
	const bool cpOk = fuel.CpBySpeciesOrderJPerKGK(400.0, cps.data(), cps.size(), &err);
	double cpCore = 0.0;
	for (std::size_t k = 0; k < MethaneSpeciesCount; ++k) cpCore += dryAir.constituent[k] * cps[k];
	const double cpV = cps[MethaneH2O];
	const double cpL = WetCompanionLiquidSpecificHeatJPerKGK(400.0, fuel);
	const double expectedRatio = (cpCore + 0.25 * cpV + 0.15 * cpL) / cpCore;
	Check(cpOk && std::fabs(rWet - expectedRatio) < 1e-9 && rWet > 1.5,
	      "PreviewWetHeatCapacityRatio matches C_{T,wet}/C_{T,core}");
}

void TestExternalCFTBurden()
{
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	// Construct a marginal fuel-air cell near the CFT boundary.
	MethaneCellState cell = MakeDryAirState(fuel, 350.0);
	cell.constituent[MethaneCH4] = 0.04;
	cell.constituent[MethaneO2] = 0.18;
	cell.constituent[MethaneN2] = 0.85;
	cell.rhoTotalZ = cell.constituent[MethaneCH4];
	std::array<double, MethaneSpeciesCount> hs{};
	std::string err;
	fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(cell.temperatureK, hs.data(), hs.size(), &err);
	double h = 0.0;
	for (std::size_t k = 0; k < MethaneSpeciesCount; ++k) h += cell.constituent[k] * hs[k];
	cell.sensibleEnergyJPerM3 = h;

	bool passesDry = false, passesFlooded = true;
	Check(StoichiometricParcelPassesCFT(cell, fuel, fuel, 1600.0, passesDry, &err, 0.0, 0.0) && passesDry,
	      "stoichiometric dry parcel passes CFT");
	{
		CompanionWaterThermo water;
		water.latentHeatRefJPerKG = WetCompanionLatentHeatRefJPerKG();
		water.liquidCpJPerKGK = WetCompanionLiquidCpRefJPerKGK();
		water.boilingTemperatureK = WetCompanionBoilingTemperatureK();
		Check(StoichiometricParcelPassesCFT(cell, fuel, fuel, 1600.0, passesFlooded, &err, 0.30, 0.60, &water) &&
		      !passesFlooded,
		      "heavy companion steam+mist extinguishes parcel via CFT burden");
	}

	// The burden reads its water constants from the companion's SubstanceRecord water
	// record; companion fields without them are refused, never defaulted.
	CompanionWaterThermo water;
	water.latentHeatRefJPerKG = WetCompanionLatentHeatRefJPerKG();
	water.liquidCpJPerKGK = WetCompanionLiquidCpRefJPerKGK();
	water.boilingTemperatureK = WetCompanionBoilingTemperatureK();
	Parcels::SubstanceRecord waterRecord;
	Check(Parcels::FindSubstance("water", waterRecord, err) &&
	      water.latentHeatRefJPerKG == waterRecord.latentHeatAtReference &&
	      water.liquidCpJPerKGK == waterRecord.liquidCp &&
	      water.boilingTemperatureK == waterRecord.boilingTemperature,
	      "CFT companion water constants come from the SubstanceRecord water record");
	bool unused = true;
	std::string missingErr;
	Check(!StoichiometricParcelPassesCFT(cell, fuel, fuel, 1600.0, unused, &missingErr, 0.1, 0.2) &&
	      missingErr.find("water thermochemistry") != std::string::npos,
	      "CFT companion burden without the water record is refused (no hard-coded constants)");
	bool passesLight = false;
	Check(StoichiometricParcelPassesCFT(cell, fuel, fuel, 1600.0, passesLight, &err, 1e-6, 0.0, &water) && passesLight,
	      "a trace of companion vapor leaves the stoichiometric parcel burning");
	bool passesHeavy = true;
	Check(StoichiometricParcelPassesCFT(cell, fuel, fuel, 1600.0, passesHeavy, &err, 0.30, 0.60, &water) && !passesHeavy,
	      "heavy companion steam+mist with the record constants extinguishes the parcel");
}

void TestSaturationCell()
{
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	std::string err;

	// 1. Subsaturated at 300 K with zero liquid -> O(1) exact zero delta.
	{
		const MethaneCellState s = MakeDryAirState(fuel, 300.0);
		WetSaturationCellResult r;
		Check(SolveWetCompanionSaturationCell(s, fuel, 0.005, 0.0, 300.0, 2300.0, 0.50, 0.01, 0.05, r, &err),
		      "subsaturated 300 K saturation solve succeeds");
		Check(r.deltaRhoCondKGPerM3 == 0.0 && r.latentEnthalpyDeltaJPerM3 == 0.0,
		      "subsaturated 300 K with q_l=0 gives exact zero condensation");
	}
	// 2. Supersaturated at 305 K -> condenses vapor to liquid & releases latent heat.
	{
		const MethaneCellState s = MakeDryAirState(fuel, 305.0);
		WetSaturationCellResult r;
		Check(SolveWetCompanionSaturationCell(s, fuel, 0.25, 0.0, 300.0, 2300.0, 0.50, 0.02, 0.05, r, &err),
		      "supersaturated 305 K saturation solve succeeds");
		Check(r.deltaRhoCondKGPerM3 > 0.0 && r.deltaRhoCondKGPerM3 <= 0.50 * 0.25 + 1e-12,
		      "supersaturated 305 K condenses positive mass within alpha_sub");
		Check(std::fabs(r.latentEnthalpyDeltaJPerM3 - r.deltaRhoCondKGPerM3 * WetCompanionLatentHeatRefJPerKG()) < 1e-6,
		      "condensation latent heat equals delta_rho * L_v(T_ref)");
		Check(std::fabs(r.scaledDivergenceDelta) <= 0.25 + 1e-9,
		      "saturation |Delta(dt*S_div)| capped at 0.25");
	}
	// 3. Hot gas at 450 K with suspended mist q_l = 0.05 -> evaporates liquid (< 0) without cooling below 300 K.
	{
		const MethaneCellState s = MakeDryAirState(fuel, 450.0);
		WetSaturationCellResult r;
		Check(SolveWetCompanionSaturationCell(s, fuel, 0.01, 0.05, 300.0, 2300.0, 0.50, 0.02, 0.05, r, &err),
		      "hot mist 450 K evaporation solve succeeds");
		Check(r.deltaRhoCondKGPerM3 < 0.0 && r.deltaRhoCondKGPerM3 >= -0.50 * 0.05 - 1e-12,
		      "hot mist 450 K evaporates liquid within alpha_sub");
		Check(r.latentEnthalpyDeltaJPerM3 < 0.0, "evaporation cools gas");
	}
	// 4. Boiling point 373.15 K with pure vapor (dry air = 0, vapor = p0*W/(R*T)) -> zero net phase change.
	{
		MethaneCellState s = MakeDryAirState(fuel, 373.15);
		for (double& c : s.constituent) c = 0.0;
		// Put a tiny core N2 trace + exact saturated companion vapor at 373.15 K:
		// At 373.15 K, p_sat == p0 -> X_sat == 1 -> f_tilde(0) = -n_nonH2O <= 0.
		// With q_l == 0, equilibrium is exact zero!
		s.constituent[MethaneN2] = 0.01;
		std::array<double, MethaneSpeciesCount> hs{};
		fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(373.15, hs.data(), hs.size(), &err);
		s.sensibleEnergyJPerM3 = s.constituent[MethaneN2] * hs[MethaneN2];
		WetSaturationCellResult r;
		Check(SolveWetCompanionSaturationCell(s, fuel, 0.58, 0.0, 300.0, 2300.0, 0.50, 0.01, 0.05, r, &err) &&
		      r.deltaRhoCondKGPerM3 == 0.0,
		      "373.15 K vapor with q_l=0 has exact zero phase drift");
	}
}

void TestAdjointMomentumRestriction()
{
	const std::array<std::size_t, 3> dims = {{4u, 3u, 5u}};
	const std::size_t nx = dims[0], ny = dims[1], nz = dims[2];
	const std::size_t cells = nx * ny * nz;
	const std::array<FireCondensableBoundaryKind, 6> boundary = {{
		FireCondensableBoundaryPressureOpen, FireCondensableBoundaryPressureOpen,
		FireCondensableBoundaryPressureOpen, FireCondensableBoundaryPressureOpen,
		FireCondensableBoundaryAdiabaticWall, FireCondensableBoundaryPressureOpen
	}};
	const std::size_t skirtZ = 3u;

	std::array<std::vector<double>, 3> cellMom;
	for (unsigned a = 0; a < 3; ++a) {
		cellMom[a].resize(cells);
		for (std::size_t c = 0; c < cells; ++c)
			cellMom[a][c] = std::sin(0.37 * static_cast<double>(c + 1 + 17 * a));
	}
	std::array<std::vector<float>, 3> faceMom;
	RestrictCellMomentumRateToMACFaces(dims, boundary, skirtZ, cellMom, faceMom);

	// Construct random MAC face velocities with zero on wall faces and check
	// <R_{c->f} p_c, u_f>_{V_f} == <p_c, A_{f->c} u_f>_{V_c}.
	auto faceDims = [&](unsigned a) -> std::array<std::size_t, 3> {
		return {{nx + (a == 0 ? 1u : 0u), ny + (a == 1 ? 1u : 0u), nz + (a == 2 ? 1u : 0u)}};
	};
	double lhs = 0.0, rhs = 0.0;
	for (unsigned a = 0; a < 3; ++a) {
		const auto fd = faceDims(a);
		const std::size_t fc = fd[0] * fd[1] * fd[2];
		std::vector<double> u(fc, 0.0);
		for (std::size_t fz = 0; fz < fd[2]; ++fz)
			for (std::size_t fy = 0; fy < fd[1]; ++fy)
				for (std::size_t fx = 0; fx < fd[0]; ++fx) {
					const std::size_t idx = (fz * fd[1] + fy) * fd[0] + fx;
					const bool lowBnd = (a == 0 ? fx == 0 : (a == 1 ? fy == 0 : fz == 0));
					const bool hiBnd = (a == 0 ? fx == nx : (a == 1 ? fy == ny : fz == nz));
					bool isWall = false;
					if (lowBnd) {
						isWall = (boundary[2 * a] == FireCondensableBoundaryAdiabaticWall) ||
						         (a < 2 && skirtZ > 0 && fz >= skirtZ);
					} else if (hiBnd) {
						isWall = (boundary[2 * a + 1] == FireCondensableBoundaryAdiabaticWall) ||
						         (a < 2 && skirtZ > 0 && fz >= skirtZ);
					}
					u[idx] = isWall ? 0.0 : std::cos(0.53 * static_cast<double>(idx + 3 + 11 * a));
					const double vf = (lowBnd || hiBnd) ? 0.5 : 1.0;
					lhs += vf * static_cast<double>(faceMom[a][idx]) * u[idx];
				}
		for (std::size_t cz = 0; cz < nz; ++cz)
			for (std::size_t cy = 0; cy < ny; ++cy)
				for (std::size_t cx = 0; cx < nx; ++cx) {
					const std::size_t c = (cz * ny + cy) * nx + cx;
					const std::size_t lo = (cz * fd[1] + cy) * fd[0] + cx;
					const std::size_t hi = ((cz + (a == 2 ? 1u : 0u)) * fd[1] + (cy + (a == 1 ? 1u : 0u))) * fd[0] +
					                       (cx + (a == 0 ? 1u : 0u));
					rhs += cellMom[a][c] * 0.5 * (u[lo] + u[hi]);
				}
	}
	Check(std::fabs(lhs - rhs) < 1e-5 * (1.0 + std::fabs(rhs)),
	      "cell-to-MAC momentum restriction R_{c->f} is exact discrete adjoint of A_{f->c}");
}

void TestFCTConservationAndCheckpoint()
{
	const std::array<std::size_t, 3> dims = {{6u, 6u, 6u}};
	const double dx = 0.05;
	const std::size_t cells = dims[0] * dims[1] * dims[2];
	FireWetCompanionState state;
	state.Reset(dims, dx);
	for (std::size_t z = 1; z < 5; ++z)
		for (std::size_t y = 1; y < 5; ++y)
			for (std::size_t x = 1; x < 5; ++x) {
				const std::size_t c = (z * 6 + y) * 6 + x;
				state.vaporKGPerM3[c] = 0.08 * static_cast<double>(x) / 4.0;
				state.liquidKGPerM3[c] = 0.04 * static_cast<double>(z) / 4.0;
			}
	const double initV = state.TotalVaporMassKG();
	const double initL = state.TotalLiquidMassKG();

	// Divergence-free swirling velocity inside a closed adiabatic box.
	std::vector<double> ux((dims[0] + 1) * dims[1] * dims[2], 0.0);
	std::vector<double> uy(dims[0] * (dims[1] + 1) * dims[2], 0.0);
	std::vector<double> uz(dims[0] * dims[1] * (dims[2] + 1), 0.0);
	for (std::size_t z = 0; z < dims[2]; ++z)
		for (std::size_t y = 0; y < dims[1]; ++y)
			for (std::size_t x = 1; x < dims[0]; ++x) {
				const double yc = (static_cast<double>(y) + 0.5) / static_cast<double>(dims[1]) - 0.5;
				ux[(z * dims[1] + y) * (dims[0] + 1) + x] = -0.5 * yc;
			}
	for (std::size_t z = 0; z < dims[2]; ++z)
		for (std::size_t y = 1; y < dims[1]; ++y)
			for (std::size_t x = 0; x < dims[0]; ++x) {
				const double xc = (static_cast<double>(x) + 0.5) / static_cast<double>(dims[0]) - 0.5;
				uy[(z * (dims[1] + 1) + y) * dims[0] + x] = 0.5 * xc;
			}
	std::vector<double> diff(cells, 1e-4), rhoG(cells, 1.15);
	// The companion rides the carrier's mass flux F = rho * u (uniform rho here).
	for (double& f : ux) f *= 1.15;
	for (double& f : uy) f *= 1.15;

	WetCompanionSubstepResult zeroDelta;
	zeroDelta.deltaVaporKGPerM3.assign(cells, 0.0);
	zeroDelta.deltaLiquidKGPerM3.assign(cells, 0.0);

	FireWetCompanionTransportInput tr;
	tr.dimensions = dims;
	tr.cellWidthM = dx;
	tr.boundary.fill(FireCondensableBoundaryAdiabaticWall);
	tr.faceMassFluxKGPerM2S = {{&ux, &uy, &uz}};
	tr.diffusivityM2PerS = &diff;
	tr.carrierGasDensityKGPerM3 = &rhoG;
	tr.dtS = 0.05;

	std::string err;
	for (int step = 0; step < 5; ++step) {
		Check(CommitAndAdvanceWetCompanionFCT(state, zeroDelta, tr, &err),
		      "closed-box FCT step succeeds");
	}
	bool allNonNeg = true;
	for (std::size_t c = 0; c < cells; ++c)
		allNonNeg = allNonNeg && state.vaporKGPerM3[c] >= 0.0 && state.liquidKGPerM3[c] >= 0.0;
	Check(allNonNeg, "closed-box FCT preserves strict non-negativity");
	Check(std::fabs(state.TotalVaporMassKG() - initV) < 1e-12 * initV,
	      "closed-box FCT conserves vapor mass to machine precision");
	Check(std::fabs(state.TotalLiquidMassKG() - initL) < 1e-12 * initL,
	      "closed-box FCT conserves liquid mist mass to machine precision");

	// Open top boundary outflow conservation ledger.
	tr.boundary[5] = FireCondensableBoundaryPressureOpen;
	for (std::size_t z = 1; z <= dims[2]; ++z)
		for (std::size_t y = 0; y < dims[1]; ++y)
			for (std::size_t x = 0; x < dims[0]; ++x)
				uz[(z * dims[1] + y) * dims[0] + x] = 0.4 * 1.15;
	const double beforeOpen = state.TotalWaterInventoryKG();
	Check(CommitAndAdvanceWetCompanionFCT(state, zeroDelta, tr, &err),
	      "open-top FCT step succeeds");
	// The positivity-clip ledger is not part of the closure: it must be round-off.
	Check(state.cumulativePositivityClipKG <= 1e-15 * beforeOpen,
	      "open-top FCT needs no positivity clip (ledger " + std::to_string(state.cumulativePositivityClipKG) + " kg)");
	const double accounted = state.TotalWaterInventoryKG() +
	                         state.cumulativeOutflowVaporKG + state.cumulativeOutflowLiquidKG;
	Check(state.cumulativeOutflowVaporKG > 0.0 && state.cumulativeOutflowLiquidKG > 0.0,
	      "open-top FCT records positive outflow");
	Check(std::fabs(accounted - beforeOpen) < 1e-11 * beforeOpen,
	      "open-top FCT inventory + outflow ledger closes exactly");

	// CBOR checkpoint round-trip.
	state.carryH2OMassKGPerM3.assign(cells, 0.0);
	state.carryH2OMassKGPerM3[7] = -1.25e-4;
	V encoded;
	FireWetCompanionState decoded;
	Check(EncodeWetCompanionState(state, encoded, &err) && DecodeWetCompanionState(encoded, decoded, &err),
	      "wet companion state CBOR encode/decode succeeds");
	Check(decoded.vaporKGPerM3 == state.vaporKGPerM3 &&
	      decoded.liquidKGPerM3 == state.liquidKGPerM3 &&
	      decoded.carryH2OMassKGPerM3 == state.carryH2OMassKGPerM3 &&
	      decoded.cumulativeOutflowVaporKG == state.cumulativeOutflowVaporKG,
	      "wet companion CBOR round-trip is bit-exact");
}

void TestParcelFireDeferrals()
{
	std::string err;
	Check(RegisterBuiltinSolvers(err), "builtin solvers register");

	// 1. Default fire_coupled=false omits key from effectiveParameters and allows W_g=4.
	{
		auto s = CreateSolver(ParcelSolverId, err);
		SolverDescription d;
		Check(s && s->Configure(V::MapValue({{"frames", V::Unsigned(2)}}), EmptySceneInputs(), d, err),
		      "default parcel solver configures");
		Check(d.effectiveParameters.Find("fire_coupled") == nullptr,
		      "default parcel effectiveParameters omits fire_coupled");
	}
	// 2. fire_coupled=true enters key, defaults head_floor to 300 K, and enforces [16, 45] kg/kmol.
	{
		auto s = CreateSolver(ParcelSolverId, err);
		SolverDescription d;
		Check(s && s->Configure(V::MapValue({{"frames", V::Unsigned(2)}, {"fire_coupled", V::Bool(true)}}),
		                        EmptySceneInputs(), d, err),
		      "fire_coupled parcel solver configures");
		const V* fc = d.effectiveParameters.Find("fire_coupled");
		const V* hf = d.effectiveParameters.Find("head_floor");
		Check(fc && fc->GetType() == V::Boolean && fc->GetBoolean(), "fire_coupled enters effectiveParameters");
		Check(hf && hf->GetType() == V::Float64 && hf->GetFloat() == 300.0,
		      "fire_coupled defaults head_floor to 300 K");

		// Reject out-of-range ambient_molar_mass (4.0 kg/kmol) when fire_coupled=true.
		auto bad = CreateSolver(ParcelSolverId, err);
		SolverDescription bd;
		Check(!bad->Configure(V::MapValue({{"frames", V::Unsigned(2)},
		                                   {"fire_coupled", V::Bool(true)},
		                                   {"ambient_molar_mass", V::Float(4.0)}}),
		                      EmptySceneInputs(), bd, err),
		      "fire_coupled refuses ambient_molar_mass < 16 kg/kmol");
		Check(err.find("16") != std::string::npos && err.find("45") != std::string::npos,
		      "fire_coupled molar_mass error specifically reports [16, 45] bounds");
	}
	// 3. Direct shadow-budget check: |dt_macro * S_div| <= 0.45 when fire_coupled=true.
	{
		Parcels::SubstanceRecord water;
		Check(Parcels::FindSubstance("water", water, err), "find water substance");
		Parcels::GridDomain domain;
		domain.dimensions = {{1u, 1u, 1u}};
		domain.cellWidth = 0.05;
		std::vector<Parcels::CellShadow> cells(1);
		cells[0].medium.temperature = 1400.0;
		cells[0].medium.density = 0.25;
		cells[0].medium.molarMass = 28.97;
		cells[0].medium.carrierMolarMass = 28.97;
		cells[0].medium.cp = 1150.0;
		cells[0].medium.viscosity = 4.5e-5;
		cells[0].medium.conductivity = 0.085;
		cells[0].medium.radiationG = 4.0 * 5.670374419e-8 * std::pow(1400.0, 4.0);
		Check(Parcels::InitializeCellShadows(water, cells, 300.0, err, true),
		      "InitializeCellShadows with fireCoupled=true succeeds");
		Parcels::ParcelState pstate;
		Parcels::Parcel p;
		p.position = {{0.0, 0.0, 0.0}};
		p.velocity = {{0.0, 0.0, 0.0}};
		p.mass = 1e-6;
		p.multiplicity = 1e4;
		p.specificEnthalpy = water.CondensedEnthalpy(373.15, 1.0);
		Check(pstate.Append(p, err), "append test water parcel");
		std::vector<Parcels::CellLedger> ledgers(1);
		Check(Parcels::AdvanceDepositedParcels(water, domain, pstate, cells, 0.01, 0.01, ledgers, 1u,
		                                       err, {}, true),
		      "fireCoupled AdvanceDepositedParcels succeeds under intense hot-gas evaporation");
		// Independent reference: the spec's low-Mach divergence (§2.3) of the committed
		// ledger on the starting medium (ParcelDepositionTest drives the cap to bind).
		const double hv = water.VaporEnthalpy(1400.0);
		const double reference = ledgers[0].mass * 28.97 / (0.25 * water.molarMass) +
			(ledgers[0].enthalpy - ledgers[0].mass * hv) / (0.25 * 1150.0 * 1400.0);
		Check(std::fabs(cells[0].macroDivIntegral - reference) <= 1e-9 && std::fabs(reference) <= 0.45 + 1e-9,
		      "fireCoupled AdvanceDepositedParcels commits the ledger's |dt_macro * S_div| (" +
		          std::to_string(reference) + ") within 0.45");
	}
}

class NullFrameSink final : public IFrameSink {
public:
	std::uint64_t count = 0;
	std::vector<std::shared_ptr<const Bytes>> payloads;
	bool Publish(std::int64_t, const std::string&, double, std::shared_ptr<const Bytes> payload,
	             const Bytes&, std::string&) override
	{
		++count;
		payloads.push_back(std::move(payload));
		return true;
	}
};

void TestFireSolverMacroStepRollbackAndGroupCoupling()
{
	std::string err;
	Check(RegisterBuiltinSolvers(err), "builtin solvers registered");

	// 1. Dry FireSolver keeps dry effectiveParameters (no wet_companion, no steam) yet declares ports & capabilities.
	{
		auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
		SolverDescription d;
		Check(fire && fire->Configure(V::MapValue({{"tier", V::Unsigned(4)},
		                                           {"backend", V::String("cpu")},
		                                           {"workers", V::Unsigned(2)},
		                                           {"frame_origin_s", V::Float(0.0)},
		                                           {"end_time_s", V::Float(0.0625)}}),
		                              EmptySceneInputs(), d, err),
		      "dry CPU tier-4 FireSolver configures");
		Check(d.effectiveParameters.Find("wet_companion") == nullptr,
		      "dry FireSolver omits wet_companion from effectiveParameters");
		// B5: rollback is real (SaveState/RestoreState snapshot the run), but no
		// configuration can raise a coupling veto (every run is staggered: clips are
		// banked in the interphase carry), so couplingVeto must stay false or every
		// group holding a fire would be forced transactional.
		Check(d.capabilities.externalMacroStep && d.capabilities.rollback &&
		      !d.capabilities.couplingVeto && d.capabilities.threadCountInvariant,
		      "FireSolver promotes Phase 2 capabilities (rollback, no coupling veto)");
		bool hasMediumOffer = false, hasContinuumAccept = false;
		for (const auto& p : d.ports) {
			if (p.name == "medium_state" && p.offers) hasMediumOffer = true;
			if (p.name == "continuum_sources" && !p.offers) hasContinuumAccept = true;
		}
		Check(hasMediumOffer && hasContinuumAccept, "FireSolver declares medium_state and continuum_sources ports");
		bool hasSteam = false;
		for (const auto& ch : d.cache.outputs[0].channels)
			if (ch.name == "steam") hasSteam = true;
		Check(!hasSteam, "dry FireSolver volume output omits steam channel");
	}

	// 2. Wet FireSolver SaveState / RestoreState bit-identity across MacroStep.
	{
		auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
		SolverDescription d;
		const V params = V::MapValue({
			{"tier", V::Unsigned(4)},
			{"backend", V::String("cpu")},
			{"workers", V::Unsigned(4)},
			{"wet_companion", V::Bool(true)},
			{"frame_origin_s", V::Float(0.0)},
			{"end_time_s", V::Float(0.0625)}
		});
		const bool cfgOk = fire->Configure(params, EmptySceneInputs(), d, err);
		Check(cfgOk, "wet CPU tier-4 FireSolver configures" + (cfgOk ? "" : ": " + err));
		if (!cfgOk) return;
		bool hasSteam = false;
		for (const auto& ch : d.cache.outputs[0].channels)
			if (ch.name == "steam") hasSteam = true;
		Check(hasSteam, "wet FireSolver volume output declares steam channel");
		const bool startOk = fire->Start(err);
		Check(startOk, "wet FireSolver starts" + (startOk ? "" : ": " + err));
		if (!startOk) return;

		NullFrameSink sink1, sink2;
		PortRelay relay1, relay2;
		AdvanceRequest req;
		req.mode = AdvanceRequest::Mode::MacroStep;
		req.macroEnd = 0.0;
		AdvanceResult res;
		Check(fire->Advance(req, sink1, &relay1, nullptr, res, err) && sink1.count == 1,
		      "wet FireSolver initial t=0 MacroStep publishes frame 0 and offers medium_state");

		// Step to t = 0.0078125 s (exact binary fraction), save state, step to 0.015625 s, restore, re-step.
		req.macroEnd = 0.0078125;
		Check(fire->Advance(req, sink1, &relay1, nullptr, res, err) &&
		      std::fabs(res.position.time - 0.0078125) < 1e-6,
		      "wet FireSolver advances to macro boundary 0.0078125 s");

		std::shared_ptr<const SolverStateToken> tok;
		const bool savedOk = fire->SaveState(tok, err);
		Check(savedOk && tok != nullptr, "wet FireSolver SaveState succeeds" + (savedOk ? "" : ": " + err));
		if (!savedOk || !tok) return;

		req.macroEnd = 0.015625;
		Check(fire->Advance(req, sink1, &relay1, nullptr, res, err) &&
		      std::fabs(res.position.time - 0.015625) < 1e-6,
		      "wet FireSolver first attempt to 0.015625 s succeeds");
		std::shared_ptr<const Bytes> offerA;
		Check(relay1.Accept("medium_state", res.position.time, offerA, err) == PortStatus::Ready && offerA != nullptr,
		      "first attempt offered medium_state at 0.015625 s");

		const bool restoredOk = fire->RestoreState(*tok, err);
		Check(restoredOk, "wet FireSolver RestoreState succeeds" + (restoredOk ? "" : ": " + err));
		if (!restoredOk) return;
		req.macroEnd = 0.015625;
		const bool secondOk = fire->Advance(req, sink2, &relay2, nullptr, res, err);
		Check(secondOk && std::fabs(res.position.time - 0.015625) < 1e-6,
		      "wet FireSolver second attempt to 0.015625 s succeeds" + (secondOk ? "" : ": " + err));
		std::shared_ptr<const Bytes> offerB;
		Check(secondOk && relay2.Accept("medium_state", res.position.time, offerB, err) == PortStatus::Ready &&
		      offerB != nullptr,
		      "second attempt offered medium_state at 0.015625 s");
		Check(offerA && offerB && *offerA == *offerB, "SaveState/RestoreState reproduces medium_state bit-identically");
	}

	// 3. Two-way SimulationGroup coupling: FireSolver (wet_companion) <-> ParcelSolver (water, fire_coupled).
	{
		SimulationGroup group;
		auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
		auto spray = CreateSolver(ParcelSolverId, err);
		Check(fire && spray, "create fire and parcel solvers for coupled group");

		const V fireParams = V::MapValue({
			{"tier", V::Unsigned(4)},
			{"backend", V::String("cpu")},
			{"workers", V::Unsigned(4)},
			{"wet_companion", V::Bool(true)},
			{"frame_origin_s", V::Float(0.0)},
			{"end_time_s", V::Float(0.0625)}
		});
		// Place hot-zone water parcels right above the burner center (domain is ~35*dx ~ 1.07 m wide,
		// centered at (17*dx, 17*dx, ~0.12 m) in FireSolver's [0, n*dx] coordinates).
		// Note: tier-4 cellWidthM is ~0.0612 m -> center is around (1.07, 1.07, 0.15) m.
		const V sprayParams = V::MapValue({
			{"substance", V::String("water")},
			{"fire_coupled", V::Bool(true)},
			{"frames", V::Unsigned(3)},
			{"frame_rate", V::Float(32.0)},
			{"parcel_count", V::Unsigned(32)},
			{"multiplicity", V::Float(1e4)},
			{"radius", V::Float(5e-5)},
			{"temperature", V::Float(300.0)},
			{"position", V::ArrayValue({V::Float(1.07), V::Float(1.07), V::Float(0.06)})},
			{"velocity", V::ArrayValue({V::Float(0.0), V::Float(0.0), V::Float(0.0)})},
			{"substeps", V::Unsigned(4)},
			{"workers", V::Unsigned(2)}
		});
		Check(group.AddMember("fire", std::move(fire), fireParams, err),
		      "add live fire member to SimulationGroup");
		Check(group.AddMember("spray", std::move(spray), sprayParams, err),
		      "add live water spray member to SimulationGroup");
		Check(group.Connect({"fire", "medium_state", "spray", "medium_state", "", V::MapValue({}), {}}, err),
		      "connect fire.medium_state -> spray.medium_state");
		Check(group.Connect({"spray", "continuum_sources", "fire", "continuum_sources", "", V::MapValue({}), {}}, err),
		      "connect spray.continuum_sources -> fire.continuum_sources");

		GroupPolicy policy;
		policy.order = ExchangeOrder::GaussSeidel;
		policy.subIterations = 1; // Phase 2 staggered coupling
		policy.macroStep = 0.03125;
		policy.memberOrder = {"spray", "fire"};
		const bool gCfg = group.Configure(policy, EmptySceneInputs(), err);
		Check(gCfg, "configure two-way fire<->spray SimulationGroup" + (gCfg ? "" : ": " + err));
		const bool gStart = gCfg && group.Start(err);
		Check(gStart, "start two-way fire<->spray SimulationGroup" + (gStart ? "" : ": " + err));
		const bool gStep1 = gStart && group.StepMacro(err);
		Check(gStep1, "coupled macro step 1 (0 -> 0.03125 s) succeeds" + (gStep1 ? "" : ": " + err));
		const bool gStep2 = gStep1 && group.StepMacro(err);
		Check(gStep2, "coupled macro step 2 (0.03125 -> 0.0625 s) succeeds" + (gStep2 ? "" : ": " + err));

		auto fireSnap = group.Snapshot("fire");
		Check(fireSnap != nullptr, "coupled fire snapshot available");
		std::shared_ptr<const Bytes> frame1Bytes;
		Check(fireSnap && fireSnap->Read(1, "volume", SimulationGridCodecBudget(), frame1Bytes, err) == FrameStatus::Ready,
		      "coupled fire published volume frame 1 at 0.0625 s");
		GridFrame g;
		Check(frame1Bytes && DecodeGrid(*frame1Bytes, SimulationGridCodecBudget(), g, err),
		      "coupled fire volume frame 1 decodes as grid.v1");
		bool foundSteam = false;
		for (const auto& ch : g.channels) {
			if (ch.name == "steam") foundSteam = true;
		}
		Check(foundSteam, "coupled fire volume frame 1 carries steam channel");
	}
}


// ---------------------------------------------------------------------------
// Review fixes (2026-12-13): physics ledgers with independent references.
// ---------------------------------------------------------------------------

MethaneCellState MakeHotAirState(const FireSimulationMethaneRecord& fuel, double T)
{
	return MakeDryAirState(fuel, T);
}

FireWetInterphaseInput OneCellInterphase(std::size_t cells)
{
	FireWetInterphaseInput in;
	in.active = true;
	in.enthalpyRateWPerM3.assign(cells, 0.0);
	in.massRateFuelKGPerM3S.assign(cells, 0.0);
	in.massRateH2OKGPerM3S.assign(cells, 0.0);
	for (auto& m : in.momentumRateKGPerM2S2) m.assign(cells, 0.0);
	return in;
}

// (1) Staggered carry: a clipped companion withdrawal banks its mass AND the
// enthalpy refunded for it, so a two-step clip/repay closes the energy ledger.
// Hand ledger: the interphase asks for dq = -X of companion vapor carrying
// -X h_H2O(T); the companion holds q0 < X / alpha.  Over both steps the companion
// loses exactly X and the core energy is untouched (the vapor leaves the companion
// with its own sensible enthalpy).  The old carry held only the thermal clip, so
// the repaid mass left no enthalpy and heated the core by clip * h_H2O(T).
void TestStaggeredCarryEnergyLedger()
{
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	std::string err;
	const std::array<std::size_t, 3> dims = {{1u, 1u, 1u}};
	std::array<FireCondensableBoundaryKind, 6> walls;
	walls.fill(FireCondensableBoundaryAdiabaticWall);
	const double T = 1000.0, dt = 0.01, dx = 0.05;
	const std::vector<MethaneCellState> core(1, MakeHotAirState(fuel, T));
	const std::vector<std::array<double, 3>> vel(1, {{0.3, -0.2, 0.5}});
	std::array<double, MethaneSpeciesCount> h{};
	fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(T, h.data(), h.size(), &err);
	const double X = 1.0e-3, q0 = 1.0e-4;

	FireWetCompanionState state;
	state.Reset(dims, dx);
	state.vaporKGPerM3[0] = q0;
	FireWetInterphaseInput in = OneCellInterphase(1);
	in.massRateH2OKGPerM3S[0] = -X / dt;
	in.enthalpyRateWPerM3[0] = -X * h[MethaneH2O] / dt;

	std::vector<MethaneSourcePacket> pk1(1), pk2(1);
	std::vector<double> z0;
	WetCompanionSubstepResult r1, r2;
	const bool ok1 = EvaluateWetCompanionSubstep(dims, dx, walls, 0u, core, vel, fuel, 300.0, 2300.0, dt, true,
		state, &in, nullptr, nullptr, nullptr, nullptr, pk1, z0, r1, &err);
	const double clip = X - 0.5 * q0;   // alpha_sub = 0.5 of the companion vapor may leave
	Check(ok1 && r1.couplingClipped && std::fabs(r1.deltaVaporKGPerM3[0] + 0.5 * q0) < 1e-18 &&
	      std::fabs(r1.nextCarryH2OMassKGPerM3[0] + clip) < 1e-18,
	      "clipped companion withdrawal banks the unwithdrawn mass in the H2O carry");
	Check(std::fabs(r1.nextCarryEnthalpyJPerM3[0] + clip * h[MethaneH2O]) <= 1e-12 * clip * h[MethaneH2O],
	      "the enthalpy carry pairs with the mass carry: -clip * h_H2O(T_chem)");
	// Step 2: the companion has plenty of vapor, no new interphase demand; the carry repays.
	FireWetCompanionState s2 = state;
	s2.vaporKGPerM3[0] = 1.0;
	s2.carryFuelMassKGPerM3 = r1.nextCarryFuelMassKGPerM3;
	s2.carryH2OMassKGPerM3 = r1.nextCarryH2OMassKGPerM3;
	s2.carryEnthalpyJPerM3 = r1.nextCarryEnthalpyJPerM3;
	s2.carryMomentumKGPerM2S = r1.nextCarryMomentumKGPerM2S;
	const bool ok2 = EvaluateWetCompanionSubstep(dims, dx, walls, 0u, core, vel, fuel, 300.0, 2300.0, dt, true,
		s2, nullptr, nullptr, nullptr, nullptr, nullptr, pk2, z0, r2, &err);
	const double coreEnergy = pk1[0].sensibleEnergyDeltaJPerM3 + pk2[0].sensibleEnergyDeltaJPerM3;
	const double companionMass = r1.deltaVaporKGPerM3[0] + r2.deltaVaporKGPerM3[0];
	Check(ok2 && std::fabs(companionMass + X) <= 1e-15,
	      "two-step clip/repay withdraws exactly the requested companion vapor");
	Check(ok2 && std::fabs(coreEnergy) <= 1e-9 * clip * h[MethaneH2O] && r2.nextCarryEnthalpyJPerM3[0] == 0.0 &&
	      r2.nextCarryH2OMassKGPerM3[0] == 0.0,
	      "two-step clip/repay leaves the core energy untouched (no carry-created energy; got " +
	          std::to_string(coreEnergy) + " J/m3)");
	for (unsigned a = 0; a < 3; ++a)
		Check(r1.nextCarryMomentumKGPerM2S[a][0] == 0.0,
		      "companion H2O clips carry no core momentum (the vapor is not core mass)");
}

// (2) Uniform flow U with u_p = u_g = U: a pure evaporation source m_dot carries
// momentum m_dot U, but the vapor joins the companion (not the V1 core's rho_g),
// so the core must receive zero net momentum on every MAC face.
void TestInterphaseMomentumGalileanInvariance()
{
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	std::string err;
	const std::array<std::size_t, 3> dims = {{3u, 3u, 3u}};
	const std::size_t cells = 27u;
	std::array<FireCondensableBoundaryKind, 6> open;
	open.fill(FireCondensableBoundaryPressureOpen);
	const double T = 900.0, dt = 0.01, dx = 0.05;
	const std::array<double, 3> U = {{2.0, -0.7, 1.3}};
	const std::vector<MethaneCellState> core(cells, MakeHotAirState(fuel, T));
	const std::vector<std::array<double, 3>> vel(cells, U);
	std::array<double, MethaneSpeciesCount> h{};
	fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(T, h.data(), h.size(), &err);
	FireWetCompanionState state;
	state.Reset(dims, dx);
	FireWetInterphaseInput in = OneCellInterphase(cells);
	const double mdot = 0.05;   // kg/(m^3 s), as in the review's 0.33 m/s^2 example
	for (std::size_t c = 0; c < cells; ++c) {
		in.massRateH2OKGPerM3S[c] = mdot;
		in.enthalpyRateWPerM3[c] = mdot * h[MethaneH2O];
		for (unsigned a = 0; a < 3; ++a) in.momentumRateKGPerM2S2[a][c] = mdot * U[a];
	}
	std::vector<MethaneSourcePacket> pk(cells);
	std::vector<double> z0;
	WetCompanionSubstepResult r;
	const bool ok = EvaluateWetCompanionSubstep(dims, dx, open, 0u, core, vel, fuel, 300.0, 2300.0, dt, true,
		state, &in, nullptr, nullptr, nullptr, nullptr, pk, z0, r, &err);
	double maxAbs = 0.0;
	for (unsigned a = 0; a < 3; ++a)
		for (const float f : r.externalMomentumRateKGPerM2S2[a]) maxAbs = std::max(maxAbs, std::fabs(double(f)));
	Check(ok && maxAbs == 0.0,
	      "uniform flow with u_p = u_g: H2O interphase momentum on the core is exactly zero (max " +
	          std::to_string(maxAbs) + ")");
	// Drag still reaches the core: a slip velocity w gives m_dot * w on interior faces.
	for (std::size_t c = 0; c < cells; ++c) in.momentumRateKGPerM2S2[0][c] = mdot * (U[0] + 1.0);
	const bool ok2 = EvaluateWetCompanionSubstep(dims, dx, open, 0u, core, vel, fuel, 300.0, 2300.0, dt, true,
		state, &in, nullptr, nullptr, nullptr, nullptr, pk, z0, r, &err);
	const float interior = r.externalMomentumRateKGPerM2S2[0][(1u * 3u + 1u) * 4u + 1u];
	Check(ok2 && interior == static_cast<float>(mdot * 1.0),
	      "slip u_p - u_g = 1 m/s transfers m_dot * (u_p - u_g) to the core");
}

// (3) Hot (light) cell beside cold (dense) cells: the old CFL ignored rho_face /
// rho_cell, so 6 D dt / dx^2 = 0.4 let the hot cell's low-order predictor go
// negative (rate 0.4 * 0.685 / 0.2 = 1.37 > 1) and max(0, .) created mass.  Closed
// box, no flow: the companion inventory must be conserved exactly with no clip.
void TestFCTHotCellConservation()
{
	const std::array<std::size_t, 3> dims = {{3u, 3u, 3u}};
	const std::size_t cells = 27u, center = 13u;
	const double dx = 0.05;
	FireWetCompanionState state;
	state.Reset(dims, dx);
	state.vaporKGPerM3[center] = 0.05;
	state.liquidKGPerM3[center] = 0.02;
	std::vector<double> rho(cells, 1.17), fx(4u * 9u, 0.0), fy(4u * 9u, 0.0), fz(4u * 9u, 0.0);
	rho[center] = 0.2;
	const double dt = 0.05;
	const double D = 0.4 * dx * dx / (6.0 * dt);   // the old CFL's single-substep ceiling
	std::vector<double> diff(cells, D);
	WetCompanionSubstepResult zero;
	zero.deltaVaporKGPerM3.assign(cells, 0.0);
	zero.deltaLiquidKGPerM3.assign(cells, 0.0);
	FireWetCompanionTransportInput tr;
	tr.dimensions = dims;
	tr.cellWidthM = dx;
	tr.boundary.fill(FireCondensableBoundaryAdiabaticWall);
	tr.faceMassFluxKGPerM2S = {{&fx, &fy, &fz}};
	tr.diffusivityM2PerS = &diff;
	tr.carrierGasDensityKGPerM3 = &rho;
	tr.dtS = dt;
	const double v0 = state.TotalVaporMassKG(), l0 = state.TotalLiquidMassKG();
	std::string err;
	bool ok = true;
	for (int step = 0; step < 4; ++step) ok = ok && CommitAndAdvanceWetCompanionFCT(state, zero, tr, &err);
	bool nonneg = true;
	for (std::size_t c = 0; c < cells; ++c) nonneg = nonneg && state.vaporKGPerM3[c] >= 0.0 && state.liquidKGPerM3[c] >= 0.0;
	Check(ok && nonneg, "hot-beside-cold FCT stays nonnegative" + (ok ? "" : ": " + err));
	Check(std::fabs(state.TotalVaporMassKG() - v0) <= 1e-14 * v0 && std::fabs(state.TotalLiquidMassKG() - l0) <= 1e-14 * l0,
	      "hot-beside-cold FCT conserves companion mass exactly (rho-weighted CFL)");
	Check(state.cumulativePositivityClipKG == 0.0,
	      "hot-beside-cold FCT needs no positivity clip (ledger " + std::to_string(state.cumulativePositivityClipKG) + " kg)");
	// The mass fraction relaxes toward uniform: every cell ends with the same sign of
	// change predicted by diffusion (center down, neighbours up).
	Check(state.vaporKGPerM3[center] < 0.05 && state.vaporKGPerM3[center - 1u] > 0.0,
	      "hot-beside-cold FCT diffuses vapor out of the hot cell");
}

// (4) The companion rides the core's accepted mass flux: with a compressive,
// divergent flux field and no sources, rho' = rho - dt/dx div F (the core's own
// continuity, computed here independently) and a uniform Y = q / rho stays uniform.
void TestFCTUniformMassFractionOnMassFlux()
{
	const std::size_t n = 4u;
	const std::array<std::size_t, 3> dims = {{n, n, n}};
	const std::size_t cells = n * n * n;
	const double dx = 0.05, dt = 0.01, Y0 = 0.0123;
	std::vector<double> fx((n + 1) * n * n, 0.0), fy(n * (n + 1) * n, 0.0), fz(n * n * (n + 1), 0.0);
	for (std::size_t z = 0; z < n; ++z)
		for (std::size_t y = 0; y < n; ++y)
			for (std::size_t x = 1; x < n; ++x)
				fx[(z * n + y) * (n + 1) + x] = 0.15 * std::sin(0.9 * double(x) + 0.4 * double(y) - 0.2 * double(z));
	for (std::size_t z = 0; z < n; ++z)
		for (std::size_t y = 1; y < n; ++y)
			for (std::size_t x = 0; x < n; ++x)
				fy[(z * (n + 1) + y) * n + x] = -0.12 * std::cos(0.7 * double(y) + 0.3 * double(x));
	for (std::size_t z = 1; z < n; ++z)
		for (std::size_t y = 0; y < n; ++y)
			for (std::size_t x = 0; x < n; ++x)
				fz[(z * n + y) * n + x] = 0.15 * std::sin(1.1 * double(z) - 0.5 * double(y) + 0.6 * double(x));
	std::vector<double> rho(cells), rhoEnd(cells), diff(cells, 2.0e-4);
	FireWetCompanionState state;
	state.Reset(dims, dx);
	for (std::size_t z = 0; z < n; ++z)
		for (std::size_t y = 0; y < n; ++y)
			for (std::size_t x = 0; x < n; ++x) {
				const std::size_t c = (z * n + y) * n + x;
				rho[c] = 0.4 + 0.2 * double((x + 2 * y + 3 * z) % 5);
				state.vaporKGPerM3[c] = Y0 * rho[c];
				state.liquidKGPerM3[c] = 0.5 * Y0 * rho[c];
				const double div =
					(fx[(z * n + y) * (n + 1) + x + 1] - fx[(z * n + y) * (n + 1) + x]) +
					(fy[(z * (n + 1) + y + 1) * n + x] - fy[(z * (n + 1) + y) * n + x]) +
					(fz[((z + 1) * n + y) * n + x] - fz[(z * n + y) * n + x]);
				rhoEnd[c] = rho[c] - dt / dx * div;
			}
	WetCompanionSubstepResult zero;
	zero.deltaVaporKGPerM3.assign(cells, 0.0);
	zero.deltaLiquidKGPerM3.assign(cells, 0.0);
	FireWetCompanionTransportInput tr;
	tr.dimensions = dims;
	tr.cellWidthM = dx;
	tr.boundary.fill(FireCondensableBoundaryAdiabaticWall);
	tr.faceMassFluxKGPerM2S = {{&fx, &fy, &fz}};
	tr.diffusivityM2PerS = &diff;
	tr.carrierGasDensityKGPerM3 = &rho;
	tr.dtS = dt;
	std::string err;
	const bool ok = CommitAndAdvanceWetCompanionFCT(state, zero, tr, &err);
	double worst = 0.0;
	bool rhoMoved = false;
	for (std::size_t c = 0; c < cells; ++c) {
		worst = std::max(worst, std::fabs(state.vaporKGPerM3[c] / rhoEnd[c] - Y0) / Y0);
		worst = std::max(worst, std::fabs(state.liquidKGPerM3[c] / rhoEnd[c] - 0.5 * Y0) / (0.5 * Y0));
		rhoMoved = rhoMoved || std::fabs(rhoEnd[c] - rho[c]) > 0.05 * rho[c];
	}
	Check(ok && rhoMoved, "compressive carrier flux changes rho by more than 5% in some cell" + (ok ? "" : ": " + err));
	Check(ok && worst < 1e-12,
	      "uniform companion mass fraction stays uniform on the core's mass flux (max rel dev " + std::to_string(worst) + ")");
}

// (9) Bed heat the alpha_sub cone cannot admit is the bed's, not the interphase's:
// it is returned for the bed's cooling bank, never carried, never a veto.  With an
// interphase demand clipped in the same breach, only that share is carried/vetoed.
void TestBedClipRouting()
{
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	std::string err;
	const std::array<std::size_t, 3> dims = {{1u, 1u, 1u}};
	std::array<FireCondensableBoundaryKind, 6> walls;
	walls.fill(FireCondensableBoundaryAdiabaticWall);
	const double T = 400.0, dt = 0.01, dx = 0.05;
	const MethaneCellState gas = MakeHotAirState(fuel, T);
	const std::vector<MethaneCellState> core(1, gas);
	const std::vector<std::array<double, 3>> vel(1, {{0.0, 0.0, 0.0}});
	std::array<double, MethaneSpeciesCount> hMin{};
	fuel.SensibleEnthalpiesBySpeciesOrderJPerKG(300.0, hMin.data(), hMin.size(), &err);
	double eFloor = 0.0;
	for (std::size_t k = 0; k < MethaneSpeciesCount; ++k) eFloor += gas.constituent[k] * hMin[k];
	const double headroom = 0.5 * (gas.sensibleEnergyJPerM3 - eFloor);   // alpha_sub cone cooling room
	FireWetCompanionState state;
	state.Reset(dims, dx);
	const std::vector<double> bedHeat(1, -4.0 * headroom / dt), zeroV(1, 0.0);
	std::vector<MethaneSourcePacket> pk(1);
	std::vector<double> z0;
	WetCompanionSubstepResult r;
	bool ok = EvaluateWetCompanionSubstep(dims, dx, walls, 0u, core, vel, fuel, 300.0, 2300.0, dt, true, state, nullptr,
		&zeroV, &zeroV, &bedHeat, &zeroV, pk, z0, r, &err);
	const double requested = bedHeat[0] * dt;
	Check(ok && !r.couplingClipped && r.nextCarryEnthalpyJPerM3[0] == 0.0,
	      "a bed-only clip raises no coupling veto and banks nothing in the interphase carry");
	Check(ok && std::fabs(r.bedUnappliedEnthalpyJPerM3[0] - (requested + headroom)) <= 1e-6 * headroom &&
	      std::fabs(pk[0].sensibleEnergyDeltaJPerM3 + headroom) <= 1e-6 * headroom,
	      "the gas takes exactly its alpha_sub headroom; the rest of the bed demand returns to the bed");
	// Bed + interphase cooling in one breach: shares split by the same lambda.
	FireWetInterphaseInput in = OneCellInterphase(1);
	in.enthalpyRateWPerM3[0] = -1.0 * headroom / dt;
	pk.assign(1, MethaneSourcePacket());   // fresh (chemistry-free) packet: the cone is the full headroom again
	ok = EvaluateWetCompanionSubstep(dims, dx, walls, 0u, core, vel, fuel, 300.0, 2300.0, dt, true, state, &in,
		&zeroV, &zeroV, &bedHeat, &zeroV, pk, z0, r, &err);
	const double lambda = 1.0 / 5.0;   // headroom / (4 + 1) headroom
	Check(ok && r.couplingClipped &&
	      std::fabs(r.nextCarryEnthalpyJPerM3[0] - (1.0 - lambda) * (-headroom)) <= 1e-6 * headroom &&
	      std::fabs(r.bedUnappliedEnthalpyJPerM3[0] - (1.0 - lambda) * (-4.0 * headroom)) <= 1e-6 * headroom,
	      "a shared breach carries only the interphase share and banks the bed share in the bed");
	// The bank: the bed gives back exactly the unapplied heat and is owed it later.
	FireCharBedConfig cfg;
	cfg.enabled = true;
	cfg.initialTemperatureK = 450.0;
	cfg.initialCharKGPerM2 = 2.0;
	FireCharBedState bed;
	bed.Reset(1u, 1u, dx, cfg);
	Simulation::CharBed::Materials mats;
	Check(Simulation::CharBed::DefaultMaterials(mats, err), "char-bed materials");
	auto cell = bed.cells[0];
	const double h0 = Simulation::CharBed::Enthalpy(mats, cell);
	const double give = 2000.0;   // J/m^2
	Check(BankUnappliedBedEnthalpy(cell, -give, 300.0, &err) &&
	      std::fabs((h0 - Simulation::CharBed::Enthalpy(mats, cell)) - give) <= 1e-6 * give &&
	      cell.pendingCoolingJPerM2 == give && cell.temperatureK < 450.0,
	      "BankUnappliedBedEnthalpy returns the unapplied heat to the bed and owes it in the cooling bank");
}

// Fail-closed codecs.
void TestFailClosedCodecs()
{
	std::string err;
	FireWetCompanionState s;
	s.Reset({{2u, 2u, 2u}}, 0.05);
	s.vaporKGPerM3[3] = -1.0e-6;
	V enc;
	FireWetCompanionState dec;
	Check(EncodeWetCompanionState(s, enc, &err) && !DecodeWetCompanionState(enc, dec, &err),
	      "wet companion decode refuses a negative vapor density");
	FireCharBedConfig cfg;
	cfg.enabled = true;
	FireCharBedState bed;
	bed.Reset(2u, 2u, 0.05, cfg);
	bed.cells[1].waterMassKGPerM2 = -0.5;
	FireCharBedState bedDec;
	Check(EncodeCharBedState(bed, enc, &err) && !DecodeCharBedState(enc, bedDec, &err),
	      "char-bed decode refuses a negative inventory");
	// An explicit pre-15 checkpoint version would drop the Phase 2 state: refused.
	FireRun::MethaneRunCheckpoint cp;
	cp.wetCompanionState.Reset({{2u, 2u, 2u}}, 0.05);
	RISECBOR64::Bytes file;
	std::string vErr;
	Check(!FireRun::SerializeMethaneRunCheckpoint(cp, file, vErr, 14u) && vErr.find("version 15") != std::string::npos,
	      "an explicit version-14 checkpoint with wet state active is refused");
}

// (5) CPU and Metal add the same canonical external momentum vector: +0 on every
// prescribed face, inlet faces kept, interior faces untouched.
void TestCanonicalExternalMomentum()
{
	FireProductionProjectionShape shape;
	shape.nx = 3; shape.ny = 2; shape.nz = 4; shape.cellWidthM = 0.05f; shape.sideWallMinZ = 2;
	std::array<FireProductionProjectionBoundary, 6> b;
	b.fill(FireProductionProjectionPressureOpen);
	b[4] = FireProductionProjectionWall;
	std::vector<unsigned char> inlet(shape.nx * shape.ny, 0u);
	inlet[1] = 1u;
	std::array<std::vector<float>, 3> rate, canon;
	for (unsigned a = 0; a < 3; ++a) rate[a].assign(FireProductionProjectionFaceCount(shape, a), 1.5f);
	std::string err;
	const bool ok = CanonicalFireProductionExternalMomentumRate(shape, b, inlet, rate, canon, &err);
	// x faces: index x + (nx+1)*(y + ny*z); the skirt (z >= 2) makes the x/y ends walls.
	const auto xFace = [&](std::size_t x, std::size_t y, std::size_t z) { return x + 4u * (y + 2u * z); };
	const auto zFace = [&](std::size_t x, std::size_t y, std::size_t z) { return x + 3u * (y + 2u * z); };
	Check(ok && canon[0][xFace(0, 0, 0)] == 1.5f && canon[0][xFace(0, 0, 3)] == 0.0f &&
	      canon[0][xFace(3, 1, 2)] == 0.0f && canon[0][xFace(1, 1, 3)] == 1.5f,
	      "canonical external momentum: open ends kept below the skirt, skirt walls zeroed, interior kept");
	Check(ok && canon[2][zFace(1, 0, 0)] == 1.5f && canon[2][zFace(0, 0, 0)] == 0.0f &&
	      !std::signbit(canon[2][zFace(0, 0, 0)]) && canon[2][zFace(2, 1, 4)] == 1.5f,
	      "canonical external momentum: burner inlet face kept, bottom wall +0, open top kept");
}

// (10) The scene's predicted key (schema completion + prediction) equals the key
// FireSolver::Configure produces for char_bed_* given as "300.0", 480 (Float64)
// and 1 (Unsigned), and flags given as Unsigned 1.
void TestPredictedKeyMatchesConfigure()
{
	std::string err;
	const V authored = V::MapValue({
		{"tier", V::Unsigned(4)}, {"backend", V::String("cpu")},
		{"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)},
		{"wet_companion", V::Unsigned(1)}, {"char_bed", V::Unsigned(1)},
		{"char_bed_temperature_k", V::String("300.0")},
		{"char_bed_convection_w_m2k", V::Float(480.0)},
		{"char_bed_water_kg_m2", V::Unsigned(1)}});
	const ParameterSchema& schema = FireParameterSchema();
	V completed, predicted;
	std::uint64_t frames = 0;
	const bool ok = schema.completeParameters(authored, completed, err) &&
		schema.predictEffectiveParameters(completed, nullptr, predicted, frames, err);
	Check(ok, "fire schema completes and predicts the Phase 2 parameters" + (ok ? "" : ": " + err));
	auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
	SolverDescription d;
	// Configure sees the RAW authored map, as an in-process scene would.
	const bool cfg = fire && fire->Configure(authored, EmptySceneInputs(), d, err);
	Check(cfg, "FireSolver configures the completed Phase 2 parameters" + (cfg ? "" : ": " + err));
	std::string kp, kc;
	Check(ok && cfg && MakeCacheKey(Implementation::FireMethaneSolverId, d.version, predicted, {}, kp, err) &&
	      MakeCacheKey(Implementation::FireMethaneSolverId, d.version, d.effectiveParameters, {}, kc, err) && kp == kc,
	      "predicted char_bed_* cache key equals the configured key");
	const V* t = predicted.Find("char_bed_temperature_k");
	const V* w = predicted.Find("wet_companion");
	Check(t && t->GetType() == V::Text && t->GetText() == "300" && w && w->GetType() == V::Boolean,
	      "completion canonicalizes \"300.0\" -> \"300\" and Unsigned 1 -> Bool(true)");
	bool hasBed = false;
	for (const auto& o : schema.outputs) hasBed = hasBed || (o.name == "bed" && o.codec == "grid.v1");
	Check(hasBed, "fire schema declares the bed output");
}

// B5: a dry fire beside a member without rollback forms a plain (non-transactional)
// group: no fire configuration can veto, so no member owes rollback.
class NoRollbackSolver final : public ISimulationSolver {
public:
	bool Configure(const V&, const ISceneInputs&, SolverDescription& d, std::string&) override
	{
		d = {};
		d.solverId = "test.norollback";
		d.version = "1";
		d.effectiveParameters = V::MapValue({});
		d.cache.count = 3;
		d.cache.interval = 1.0 / 32.0;
		d.cache.outputs = {{"state", "grid.v1", {{"x", "1", "binary32"}}}};
		d.capabilities.externalMacroStep = true;
		d.capabilities.rollback = false;
		d.capabilities.deterministic = true;
		return true;
	}
	bool Start(std::string&) override { t_ = 0.0; return true; }
	bool Restore(const Bytes&, std::string& e) override { e = "no restore"; return false; }
	bool Advance(const AdvanceRequest& r, IFrameSink&, IPortExchange*, IProgress*, AdvanceResult& res, std::string&) override
	{
		t_ = r.macroEnd;
		res.position = Position();
		return true;
	}
	bool Checkpoint(Bytes& b, std::string&) override { b.clear(); return true; }
	SolverPosition Position() const override { return {t_, 0, false}; }
	void RequestStop() override {}
private:
	double t_ = 0.0;
};

void TestDryFireGroupNotTransactional()
{
	std::string err;
	SimulationGroup group;
	auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
	const V fireParams = V::MapValue({{"tier", V::Unsigned(4)}, {"backend", V::String("cpu")},
		{"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)}});
	Check(fire && group.AddMember("fire", std::move(fire), fireParams, err) &&
	      group.AddMember("plain", std::make_unique<NoRollbackSolver>(), V::MapValue({}), err),
	      "dry fire and a member without rollback join one group" + (err.empty() ? "" : ": " + err));
	GroupPolicy policy;
	policy.macroStep = 0.03125;
	const bool cfg = group.Configure(policy, EmptySceneInputs(), err);
	Check(cfg, "a dry fire group with a member lacking rollback is accepted (not transactional)" +
	           (cfg ? "" : ": " + err));
}

// (8) A bed_deposition offer of any substance other than water never binds the
// fire's char bed (it would land as water with water's enthalpy reference).
void TestBedDepositionSubstanceRefused()
{
	std::string err;
	SimulationGroup group;
	auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
	auto spray = CreateSolver(ParcelSolverId, err);
	const V fireParams = V::MapValue({{"tier", V::Unsigned(4)}, {"backend", V::String("cpu")},
		{"char_bed", V::Bool(true)}, {"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)}});
	const V sprayParams = V::MapValue({{"substance", V::String("heptane")}, {"fire_coupled", V::Bool(true)},
		{"bed_plane_z", V::String("0.02")}, {"frames", V::Unsigned(3)}, {"frame_rate", V::Float(32.0)},
		{"parcel_count", V::Unsigned(8)}, {"position", V::ArrayValue({V::Float(1.0), V::Float(1.0), V::Float(0.05)})}});
	Check(fire && spray && group.AddMember("fire", std::move(fire), fireParams, err) &&
	      group.AddMember("spray", std::move(spray), sprayParams, err),
	      "fire with char_bed and a heptane spray join a group" + (err.empty() ? "" : ": " + err));
	std::string why;
	const bool connected = group.Connect({"spray", "bed_deposition", "fire", "bed_deposition", "", V::MapValue({}), {}}, why);
	GroupPolicy policy;
	policy.macroStep = 0.03125;
	const bool configured = connected && group.Configure(policy, EmptySceneInputs(), why);
	Check(!configured && why.find("domain") != std::string::npos,
	      "a heptane bed_deposition offer is refused by the fire's water bed (" + why + ")");
}


// Checkpoint trailer surgery: re-label a fire solver checkpoint with another
// configuration's digest so the DRIVER's own resume checks are what refuse it.
bool RelabelCheckpoint(const Bytes& from, const Bytes& digestSource, Bytes& out)
{
	auto split = [](const Bytes& b, std::size_t& fireBytes, V& trailer) -> bool {
		if (b.size() < 16) return false;
		std::uint64_t len = 0;
		for (unsigned i = 0; i < 8; ++i) len |= std::uint64_t(b[b.size() - 16 + i]) << (8 * i);
		if (len > b.size() - 16) return false;
		fireBytes = b.size() - 16 - static_cast<std::size_t>(len);
		std::string e;
		return RISECBOR64::DecodeCanonical(Bytes(b.begin() + std::ptrdiff_t(fireBytes), b.end() - 16), trailer, &e);
	};
	std::size_t fb = 0, ignored = 0;
	V t, d;
	if (!split(from, fb, t) || !split(digestSource, ignored, d) || !d.Find("configuration")) return false;
	V::Members m;
	for (const auto& kv : t.GetMap())
		m.emplace_back(kv.first, kv.first == "configuration" ? *d.Find("configuration") : kv.second);
	Bytes trailer;
	std::string e;
	if (!RISECBOR64::Encode(V::MapValue(m), trailer, &e)) return false;
	out.assign(from.begin(), from.begin() + std::ptrdiff_t(fb));
	out.insert(out.end(), trailer.begin(), trailer.end());
	for (unsigned i = 0; i < 8; ++i) out.push_back(static_cast<unsigned char>(std::uint64_t(trailer.size()) >> (8 * i)));
	out.insert(out.end(), from.end() - 8, from.end());
	return true;
}

bool TrailerHas(const Bytes& b, const char* key)
{
	if (b.size() < 16) return false;
	std::uint64_t len = 0;
	for (unsigned i = 0; i < 8; ++i) len |= std::uint64_t(b[b.size() - 16 + i]) << (8 * i);
	V t;
	std::string e;
	return len <= b.size() - 16 &&
	       RISECBOR64::DecodeCanonical(Bytes(b.end() - 16 - std::ptrdiff_t(len), b.end() - 16), t, &e) && t.Find(key);
}

// (7) Resume is fail-closed in both directions, at the driver, and (12) a disk
// checkpoint keeps the offered medium_state.
void TestResumeFailClosed()
{
	std::string err;
	const V dryParams = V::MapValue({{"tier", V::Unsigned(4)}, {"backend", V::String("cpu")}, {"workers", V::Unsigned(4)},
		{"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)}});
	const V wetParams = V::MapValue({{"tier", V::Unsigned(4)}, {"backend", V::String("cpu")}, {"workers", V::Unsigned(4)},
		{"wet_companion", V::Bool(true)}, {"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)}});
	auto runTo = [&](const V& params, Bytes& running, Bytes& initial) -> bool {
		auto s = CreateSolver(Implementation::FireMethaneSolverId, err);
		SolverDescription d;
		if (!s || !s->Configure(params, EmptySceneInputs(), d, err) || !s->Start(err) || !s->Checkpoint(initial, err))
			return false;
		NullFrameSink sink;
		PortRelay relay;
		AdvanceRequest req;
		req.mode = AdvanceRequest::Mode::MacroStep;
		AdvanceResult res;
		req.macroEnd = 0.0;
		if (!s->Advance(req, sink, &relay, nullptr, res, err)) return false;
		req.macroEnd = 0.0078125;
		return s->Advance(req, sink, &relay, nullptr, res, err) && s->Checkpoint(running, err);
	};
	Bytes dryRun, dryInit, wetRun, wetInit;
	const bool ran = runTo(dryParams, dryRun, dryInit) && runTo(wetParams, wetRun, wetInit);
	Check(ran, "dry and wet fires advance to 0.0078125 s and checkpoint" + (ran ? "" : ": " + err));
	if (!ran) return;
	Check(TrailerHas(wetRun, "medium_state") && TrailerHas(dryRun, "medium_state"),
	      "coupled (MacroStep) fire checkpoints carry the offered medium_state");
	auto resumeFails = [&](const V& params, const Bytes& foreign, const Bytes& ownInitial, const std::string& expect,
	                       const std::string& label) {
		Bytes relabeled;
		auto s = CreateSolver(Implementation::FireMethaneSolverId, err);
		SolverDescription d;
		std::string why;
		const bool staged = RelabelCheckpoint(foreign, ownInitial, relabeled) &&
			s->Configure(params, EmptySceneInputs(), d, why) && s->Restore(relabeled, why);
		NullFrameSink sink;
		PortRelay relay;
		AdvanceRequest req;
		req.mode = AdvanceRequest::Mode::MacroStep;
		req.macroEnd = 0.015625;
		AdvanceResult res;
		const bool advanced = staged && s->Advance(req, sink, &relay, nullptr, res, why);
		Check(staged && !advanced && why.find(expect) != std::string::npos, label + " (" + why + ")");
	};
	resumeFails(dryParams, wetRun, dryInit, "wet companion state in checkpoint for a dry configuration",
	            "a wet checkpoint never resumes a dry fire");
	resumeFails(wetParams, dryRun, wetInit, "wet companion configuration needs a checkpoint with wet companion state",
	            "a v13 checkpoint never resumes a wet fire");
	// Disk round trip: a restored (not yet advanced) solver re-emits the same checkpoint,
	// medium_state included.
	auto s = CreateSolver(Implementation::FireMethaneSolverId, err);
	SolverDescription d;
	Bytes again;
	Check(s && s->Configure(wetParams, EmptySceneInputs(), d, err) && s->Restore(wetRun, err) &&
	      s->Checkpoint(again, err) && again == wetRun,
	      "a restored wet fire re-emits its checkpoint (and medium_state) byte for byte");
}

// ---------------------------------------------------------------------------
// Wet companion wired into the core (no char-bed physics in play): uniform
// continuum_sources offered to a quiescent isothermal 600 K box.  Uniform sources
// keep every interior cell uniform, so each obeys the cell ODE
//   dq/dt = m_dot - q S,  d rho_c/dt = -rho_c S,  dT/dt = E / (rho_c c_p,air + q c_p,v),
//   S = (m_dot / (rho_c + q)) (W_bar / W_H2O) + E / ((rho_c c_p,air + q c_p,v) T)
// (continuity under the uniform divergence S; the companion's heat capacity enters
// through the Q[8] scaling).  The center cell is compared with that ODE:
//   - vapor only (E = 0): the core density falls by the companion's S_div alone
//     (no core mass or heat source); without the solver-side companion S_div it
//     would not move at all;
//   - heat with vs without vapor: the heating ratio dT_A / dT_B follows the
//     companion heat capacity; without the Q[8] scaling it would be ~1.
// (The CFT burden cannot act in an inert, non-igniting box; it is covered by
// TestExternalCFTBurden.)
// ---------------------------------------------------------------------------
float WordToF32(std::uint32_t w)
{
	float v = 0.0f;
	std::memcpy(&v, &w, 4u);
	return v;
}

std::uint32_t F32ToWord(float v)
{
	std::uint32_t w = 0u;
	std::memcpy(&w, &v, 4u);
	return w;
}

bool DenseChannel(const GridFrame& g, const std::string& name, std::vector<float>& out, unsigned component = 0)
{
	for (const auto& ch : g.channels) {
		if (ch.name != name) continue;
		const std::size_t n = std::size_t(ch.dimensions[0]) * ch.dimensions[1] * ch.dimensions[2];
		out.assign(n, WordToF32(ch.background[component]));
		for (const auto& b : ch.blocks)
			for (std::uint32_t z = 0; z < b.dimensions[2]; ++z)
				for (std::uint32_t y = 0; y < b.dimensions[1]; ++y)
					for (std::uint32_t x = 0; x < b.dimensions[0]; ++x) {
						const std::size_t loc = x + std::size_t(b.dimensions[0]) * (y + std::size_t(b.dimensions[1]) * z);
						const bool act = b.constant ? (b.active[0] != 0) : ((b.active[loc / 8] & (1u << (loc % 8))) != 0);
						if (!act) continue;
						const std::size_t gx = std::size_t(b.origin[0] - ch.origin[0]) + x;
						const std::size_t gy = std::size_t(b.origin[1] - ch.origin[1]) + y;
						const std::size_t gz = std::size_t(b.origin[2] - ch.origin[2]) + z;
						out[(gz * ch.dimensions[1] + gy) * ch.dimensions[0] + gx] =
							WordToF32(b.values[(b.constant ? 0u : loc) * ch.components + component]);
					}
		return true;
	}
	return false;
}

struct WiredSample { double rhoG = 0, yH2O = 0, T = 0; };

bool RunWiredBox(double mdot, double heat, double tEnd, WiredSample& start, WiredSample& end, std::string& err)
{
	auto fire = CreateSolver(Implementation::FireMethaneSolverId, err);
	SolverDescription d;
	const V params = V::MapValue({{"tier", V::Unsigned(4)}, {"backend", V::String("cpu")}, {"workers", V::Unsigned(8)},
		{"wet_companion", V::Bool(true)}, {"inert_plume", V::Bool(true)}, {"char_bed", V::Bool(true)},
		{"char_bed_isothermal_init", V::Bool(true)}, {"char_bed_temperature_k", V::String("600")},
		{"char_bed_water_kg_m2", V::String("0")}, {"frame_origin_s", V::Float(0.0)}, {"end_time_s", V::Float(0.0625)}});
	if (!fire || !fire->Configure(params, EmptySceneInputs(), d, err) || !fire->Start(err)) return false;
	NullFrameSink sink;
	PortRelay relay;
	AdvanceRequest req;
	req.mode = AdvanceRequest::Mode::MacroStep;
	AdvanceResult res;
	req.macroEnd = 0.0;
	if (!fire->Advance(req, sink, &relay, nullptr, res, err)) return false;
	std::shared_ptr<const Bytes> ms0;
	GridFrame g0;
	if (relay.Accept("medium_state", 0.0, ms0, err) != PortStatus::Ready || !ms0 ||
		!DecodeGrid(*ms0, SimulationGridCodecBudget(), g0, err) || g0.channels.empty()) return false;
	const auto dims = g0.channels[0].dimensions;
	const std::size_t center = ((dims[2] / 2) * dims[1] + dims[1] / 2) * dims[0] + dims[0] / 2;
	auto sample = [&](const GridFrame& g, WiredSample& s) {
		std::vector<float> r, y, t;
		if (!DenseChannel(g, "rho_g", r) || !DenseChannel(g, "Y_H2O", y) || !DenseChannel(g, "T", t)) return false;
		s.rhoG = r[center]; s.yH2O = y[center]; s.T = t[center];
		return true;
	};
	if (!sample(g0, start)) return false;
	// Uniform continuum_sources: background-only channels on the fire's lattice.
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	double hV = 0.0;
	fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, 600.0, hV, &err);
	GridFrame src;
	for (const auto& pc : Parcels::ContinuumSourcesPort(true).channels) {
		GridChannel ch;
		ch.name = pc.name; ch.units = pc.units; ch.components = pc.components;
		ch.dimensions = dims;
		ch.indexToWorld = g0.channels[0].indexToWorld;
		float v = 0.0f;
		if (pc.name == "mass_rate_h2o") v = static_cast<float>(mdot);
		else if (pc.name == "enthalpy_rate") v = static_cast<float>(mdot * hV + heat);
		ch.background[0] = F32ToWord(v);
		src.channels.push_back(std::move(ch));
	}
	auto bytes = std::make_shared<Bytes>();
	if (!EncodeGrid(src, SimulationGridCodecBudget(), *bytes, err) || !relay.Offer("continuum_sources", 0.0, bytes, err))
		return false;
	req.macroEnd = tEnd;
	if (!fire->Advance(req, sink, &relay, nullptr, res, err)) return false;
	std::shared_ptr<const Bytes> ms1;
	GridFrame g1;
	return relay.Accept("medium_state", tEnd, ms1, err) == PortStatus::Ready && ms1 &&
	       DecodeGrid(*ms1, SimulationGridCodecBudget(), g1, err) && sample(g1, end);
}

void TestWetCompanionWiredIntoCore()
{
	std::string err;
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	const double tEnd = 0.015625, mdot = 4.0, heat = 2.0e5;
	WiredSample s0D, s1D, s0A, s1A, s0B, s1B;
	const bool okD = RunWiredBox(mdot, 0.0, tEnd, s0D, s1D, err);
	Check(okD, "vapor-only uniform source runs in the isothermal box" + (okD ? "" : ": " + err));
	const bool okA = okD && RunWiredBox(mdot, heat, tEnd, s0A, s1A, err);
	Check(okA, "vapor + heat uniform source runs" + (okA ? "" : ": " + err));
	const bool okB = okA && RunWiredBox(0.0, heat, tEnd, s0B, s1B, err);
	Check(okB, "heat-only uniform source runs" + (okB ? "" : ": " + err));
	if (!okB) return;
	// Core composition is ambient air at fraction y0 of H2O; companion vapor q adds to
	// both rho_g and the H2O mass: q = (Y rho_g - y0 rho_g) / (1 - y0).
	const double y0 = s0D.yH2O;
	auto split = [&](const WiredSample& s, double& q, double& rc) {
		q = (s.yH2O * s.rhoG - y0 * s.rhoG) / (1.0 - y0);
		rc = s.rhoG - q;
	};
	// Reference ODE (fine explicit steps; air c_p from the record at T).
	std::array<double, MethaneSpeciesCount> cp{};
	std::vector<double> yAir = fuel.AmbientMassFractions();
	double wAirInv = 0.0;
	for (std::size_t k = 0; k < MethaneCarbon; ++k) {
		const FireThermochemistrySpecies* sp = fuel.FindSpecies(fuel.SpeciesOrder()[k].c_str());
		wAirInv += yAir[k] / sp->molecularWeightKGPerKMol;
	}
	const double wH2O = fuel.FindSpecies("H2O")->molecularWeightKGPerKMol;
	double hV600 = 0.0;
	fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, 600.0, hV600, &err);
	// companionS: whether the companion's molar expansion is applied to the core.
	// Vapor is injected with h_v(600 K) and is heated to the gas temperature by the gas.
	auto ode = [&](double m, double e, bool companionS, double& q, double& rc, double& T) {
		q = 0.0; rc = s0D.rhoG; T = 600.0;
		const int n = 200000;
		const double dt = tEnd / n;
		for (int i = 0; i < n; ++i) {
			fuel.CpBySpeciesOrderJPerKGK(T, cp.data(), cp.size(), &err);
			double hV = 0.0;
			fuel.SensibleEnthalpyBySpeciesOrderJPerKG(MethaneH2O, T, hV, &err);
			double cpAir = 0.0;
			for (std::size_t k = 0; k < MethaneSpeciesCount; ++k) cpAir += yAir[k] * cp[k];
			const double C = rc * cpAir + q * cp[MethaneH2O];
			const double heating = e - m * (hV - hV600);
			const double wBar = (rc + q) / (rc * wAirInv + q / wH2O);
			const double S = (companionS ? (m / (rc + q)) * (wBar / wH2O) : 0.0) + heating / (C * T);
			q += dt * (m - q * S);
			rc += dt * (-rc * S);
			T += dt * heating / C;
		}
	};
	double qD, rcD, qA, rcA, qB, rcB, qRef, rcRef, tRef, qRefA, rcRefA, tRefA, qRefB, rcRefB, tRefB;
	split(s1D, qD, rcD);
	split(s1A, qA, rcA);
	split(s1B, qB, rcB);
	ode(mdot, 0.0, true, qRef, rcRef, tRef);
	ode(mdot, heat, false, qRefA, rcRefA, tRefA);
	ode(0.0, heat, false, qRefB, rcRefB, tRefB);
	const double dropSim = 1.0 - rcD / s0D.rhoG, dropShared = 1.0 - rcRef / s0D.rhoG;
	const double ratioSim = (s1A.T - 600.0) / (s1B.T - 600.0), ratioRef = (tRefA - 600.0) / (tRefB - 600.0);
	std::cout << "  wired: q=" << qD << " (injected " << mdot * tEnd << ") core rho drop=" << dropSim
	          << " (shared-volume ODE " << dropShared << ") dT_A=" << (s1A.T - 600.0) << " (ref " << (tRefA - 600.0)
	          << ") dT_B=" << (s1B.T - 600.0) << " (ref " << (tRefB - 600.0) << ") ratio=" << ratioSim
	          << " (ref " << ratioRef << ")\n";
	Check(std::fabs(qD - mdot * tEnd) <= 0.03 * mdot * tEnd,
	      "parcel-side vapor reaches the companion at the injected rate (q at the center cell)");
	Check(std::fabs(s1D.T - 600.0) <= 1e-3,
	      "vapor injected at the gas temperature leaves the core temperature unchanged");
	// With the solver-side companion S_div removed the vapor-only core receives no source
	// at all and its density cannot move.  It moves, but far less than the shared-volume
	// ODE: the V1 core's own EOS-consistent divergence target (p_core = p0) undoes most
	// of the companion expansion on the next steps (reported to the owner with spec
	// question 2); this asserts only the wiring.
	Check(dropSim > 0.005 && dropSim < dropShared,
	      "the companion's S_div reaches the core projection (core density falls under vapor-only injection)");
	// Q[8] scaling: the companion's heat capacity (and the heating of the injected
	// vapor) slows core heating.  Without the scaling the ratio would be ~0.92 (vapor
	// heating alone); 0.02 absolute covers the solver's first-order steps.
	Check(ratioRef < 0.9 && std::fabs(ratioSim - ratioRef) <= 0.02,
	      "the companion's heat capacity slows core heating as the Q[8] scaling predicts (ratio " +
	          std::to_string(ratioSim) + ", ref " + std::to_string(ratioRef) + ")");
	Check(std::fabs((s1B.T - 600.0) - (tRefB - 600.0)) <= 0.01 * (tRefB - 600.0),
	      "heat-only core heating matches the ODE (dry reference for the ratio)");
}


// Review follow-up: medium_state transport for a flame cell above the transport
// record's 3000 K ceiling (the thermochemistry reaches 5000 K).  A coupled fire,
// dry ones included, offers medium_state every macro step, so such a cell must
// evaluate (mu, k held at the transport ceiling), not abort the run.
void TestMediumStateTransportAboveTransportDomain()
{
	const auto& fuel = FireSimulationMethaneRecord::PhysicalV1();
	const auto& transport = FireSimulationTransportRecord::ForFuel(fuel);
	std::vector<double> y = fuel.AmbientMassFractions();
	y.resize(MethaneCarbon);
	std::string err;
	double mu3000 = 0, k3000 = 0, mu3500 = 0, k3500 = 0, mu5000 = 0, k5000 = 0;
	const bool ok = FireRun::FireMediumStateTransportProperties(transport, fuel, y.data(), y.size(), 3000.0, mu3000, k3000, err) &&
		FireRun::FireMediumStateTransportProperties(transport, fuel, y.data(), y.size(), 3500.0, mu3500, k3500, err) &&
		FireRun::FireMediumStateTransportProperties(transport, fuel, y.data(), y.size(), 5000.0, mu5000, k5000, err);
	double muDirect = 0, kDirect = 0;
	const bool directRefuses = !transport.MixturePropertiesBySpeciesOrder(y.data(), y.size(), fuel, 3500.0, muDirect, kDirect, nullptr);
	Check(transport.TemperatureMaxK() < fuel.TemperatureMaxK() && directRefuses,
	      "the transport record stops below the thermochemistry ceiling (3500 K is outside it)");
	Check(ok && mu3500 == mu3000 && k3500 == k3000 && mu5000 == mu3000 && mu3000 > 0.0 && k3000 > 0.0,
	      "medium_state transport at 3500 K and 5000 K evaluates at the transport ceiling" + (ok ? "" : ": " + err));
	const double nan = std::numeric_limits<double>::quiet_NaN();
	Check(!FireRun::FireMediumStateTransportProperties(transport, fuel, y.data(), y.size(), nan, mu3000, k3000, err),
	      "medium_state transport still fails on a genuine evaluation error (nonfinite T)");
}
} // namespace

int main()
{
	TestThermodynamicsAndHeatCapacityRatio();
	TestExternalCFTBurden();
	TestSaturationCell();
	TestAdjointMomentumRestriction();
	TestFCTConservationAndCheckpoint();
	TestParcelFireDeferrals();
	TestStaggeredCarryEnergyLedger();
	TestInterphaseMomentumGalileanInvariance();
	TestFCTHotCellConservation();
	TestFCTUniformMassFractionOnMassFlux();
	TestBedClipRouting();
	TestFailClosedCodecs();
	TestCanonicalExternalMomentum();
	TestPredictedKeyMatchesConfigure();
	TestDryFireGroupNotTransactional();
	TestBedDepositionSubstanceRefused();
	TestResumeFailClosed();
	TestMediumStateTransportAboveTransportDomain();
	TestWetCompanionWiredIntoCore();
	TestFireSolverMacroStepRollbackAndGroupCoupling();
	std::cout << "FireWetCompanionTest: " << gPassed << " passed, " << gFailed << " failed\n";
	return gFailed ? 1 : 0;
}
