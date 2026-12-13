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
#include <iostream>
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
	Check(StoichiometricParcelPassesCFT(cell, fuel, fuel, 1600.0, passesFlooded, &err, 0.30, 0.60) && !passesFlooded,
	      "heavy companion steam+mist extinguishes parcel via CFT burden");

	double avail = 1.0, req = 1.0;
	Check(CompanionExternalCFTBurden(cell, fuel, 1600.0, 0.0, 0.0, 1.0, avail, req, &err) &&
	      avail == 0.0 && req == 0.0,
	      "zero companion water gives zero CFT burden");
	Check(CompanionExternalCFTBurden(cell, fuel, 1600.0, 0.1, 0.2, 1.0, avail, req, &err) &&
	      req > 0.2 * WetCompanionLatentHeatRefJPerKG(),
	      "liquid mist CFT burden includes full latent heat of vaporization");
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

	WetCompanionSubstepResult zeroDelta;
	zeroDelta.deltaVaporKGPerM3.assign(cells, 0.0);
	zeroDelta.deltaLiquidKGPerM3.assign(cells, 0.0);

	FireWetCompanionTransportInput tr;
	tr.dimensions = dims;
	tr.cellWidthM = dx;
	tr.boundary.fill(FireCondensableBoundaryAdiabaticWall);
	tr.faceVelocityMPerS = {{&ux, &uy, &uz}};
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
				uz[(z * dims[1] + y) * dims[0] + x] = 0.4;
	const double beforeOpen = state.TotalWaterInventoryKG();
	Check(CommitAndAdvanceWetCompanionFCT(state, zeroDelta, tr, &err),
	      "open-top FCT step succeeds");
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
		Check(std::fabs(cells[0].macroDivIntegral) <= 0.45 + 1e-9,
		      "fireCoupled AdvanceDepositedParcels caps |dt_macro * S_div| <= 0.45");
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
		Check(d.capabilities.externalMacroStep && d.capabilities.rollback &&
		      d.capabilities.couplingVeto && d.capabilities.threadCountInvariant,
		      "FireSolver promotes Phase 2 capabilities");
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

} // namespace

int main()
{
	TestThermodynamicsAndHeatCapacityRatio();
	TestExternalCFTBurden();
	TestSaturationCell();
	TestAdjointMomentumRestriction();
	TestFCTConservationAndCheckpoint();
	TestParcelFireDeferrals();
	TestFireSolverMacroStepRollbackAndGroupCoupling();
	std::cout << "FireWetCompanionTest: " << gPassed << " passed, " << gFailed << " failed\n";
	return gFailed ? 1 : 0;
}
