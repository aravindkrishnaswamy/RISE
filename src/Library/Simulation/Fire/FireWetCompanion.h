//////////////////////////////////////////////////////////////////////
//
//  FireWetCompanion.h - Phase 2 (V1 byte-frozen) staggered wet
//  companion adapter (preview_only).
//
//  Maintains external water vapor (q_H2O,v) and condensed water mist
//  (q_H2O,l) fields in kg/m^3 alongside the frozen 9-component V1
//  fire.methane core state Q in ker(A_2s):
//    - Zalesak FCT conservative positivity-preserving transport
//    - Implicit wet-bulb saturation on total vapor
//      max(0, Q[H2O,core]) + q_H2O,v - delta_rho
//    - PreviewWetHeatCapacityRatio^-1 core Q[8] enthalpy scaling
//    - Companion expansion contribution in S_div
//    - External steam/liquid enthalpy burden in StoichiometricParcelPassesCFT
//    - Non-overlapping sequential interphase -> saturation cone budgeting
//      with staggered carry and implicit coupling-veto signaling
//    - Adjoint cell-to-MAC face momentum restriction R_{c->f}
//
//  Active only when wet_companion is enabled or continuum_sources /
//  char_bed are active; when inactive, zero buffers are allocated and
//  V1 dry fire runs remain 100% byte-identical.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_WET_COMPANION_H
#define RISE_SIMULATION_FIRE_WET_COMPANION_H

#include "FireCondensableStream.h"
#include "../Bed/CharBedColumn.h"
#include "../../Utilities/FireSimulationRecords.h"
#include "../../Utilities/FireProductionSourceKernel.h"
#include "../../Utilities/RISECBOR64.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireSim
	{
		//! Conservative state of the Phase 2 external wet companion fields
		//! (q_H2O,v and q_H2O,l in kg/m^3, x-fast cell-major (z*ny+y)*nx+x)
		//! plus staggered interphase carry ledgers.
		struct FireWetCompanionState
		{
			std::array<std::size_t, 3> dimensions = {{0u, 0u, 0u}};
			double cellWidthM = 0.0;
			bool enabled = false;
			std::vector<double> vaporKGPerM3;
			std::vector<double> liquidKGPerM3;
			// Staggered-policy interphase carry (empty when unused / zero).
			std::vector<double> carryFuelMassKGPerM3;
			std::vector<double> carryH2OMassKGPerM3;
			std::vector<double> carryEnthalpyJPerM3;
			std::array<std::vector<double>, 3> carryMomentumKGPerM2S;
			// Conservation accounting [kg].
			double cumulativeInjectedVaporKG = 0.0;
			double cumulativeOutflowVaporKG = 0.0;
			double cumulativeOutflowLiquidKG = 0.0;
			double cumulativeNetCondensedKG = 0.0;
			//! Signed mass [kg] added by positivity clips of the transported
			//! companion fields (round-off only once the CFL accounts for the
			//! rho_face/rho_cell diffusion weighting; ledgered so the closed
			//! inventory identity stays exact).
			double cumulativePositivityClipKG = 0.0;

			bool Active() const { return enabled && !vaporKGPerM3.empty(); }
			std::size_t CellCount() const { return dimensions[0] * dimensions[1] * dimensions[2]; }

			void Reset(const std::array<std::size_t, 3>& dims, double dxM);
			void Clear();

			double TotalVaporMassKG() const;
			double TotalLiquidMassKG() const;
			double TotalWaterInventoryKG() const { return TotalVaporMassKG() + TotalLiquidMassKG(); }
		};

		//! Decoded continuum_sources port payload held across one macro step.
		struct FireWetInterphaseInput
		{
			std::array<std::size_t, 3> dimensions = {{0u, 0u, 0u}};
			double cellWidthM = 0.0;
			bool active = false;
			std::vector<double> enthalpyRateWPerM3;
			std::vector<double> massRateFuelKGPerM3S;
			std::vector<double> massRateH2OKGPerM3S;
			std::array<std::vector<double>, 3> momentumRateKGPerM2S2;
			std::vector<double> sprayKappaAbsPerM;
			std::vector<double> sprayRadEmitWPerM3;
			std::vector<double> sprayRadNetRateWPerM3;

			void Clear()
			{
				dimensions = {{0u, 0u, 0u}};
				cellWidthM = 0.0;
				active = false;
				enthalpyRateWPerM3.clear();
				massRateFuelKGPerM3S.clear();
				massRateH2OKGPerM3S.clear();
				for (auto& m : momentumRateKGPerM2S2) m.clear();
				sprayKappaAbsPerM.clear();
				sprayRadEmitWPerM3.clear();
				sprayRadNetRateWPerM3.clear();
			}

			bool HasAnySource() const { return active; }

			bool HasData(std::size_t expectedCells) const
			{
				return active && enthalpyRateWPerM3.size() == expectedCells &&
					massRateFuelKGPerM3S.size() == expectedCells &&
					massRateH2OKGPerM3S.size() == expectedCells &&
					momentumRateKGPerM2S2[0].size() == expectedCells &&
					momentumRateKGPerM2S2[1].size() == expectedCells &&
					momentumRateKGPerM2S2[2].size() == expectedCells;
			}
		};

		//! Liquid water sensible enthalpy [J/kg] anchored at T_ref = 300 K
		//! (h_s,l(300 K) == 0, c_p,l = 4184 J/(kg*K) on [200, 373.15] K,
		//! continuous slope bridge to vapor c_p above 373.15 K so
		//! L_v(T) >= 2.257 MJ/kg across [250, 5000] K).
		double WetCompanionLiquidSensibleEnthalpyJPerKG(
			double temperatureK,
			const FireSimulationMethaneRecord& fuel);

		//! Effective liquid water specific heat [J/(kg*K)].
		double WetCompanionLiquidSpecificHeatJPerKGK(
			double temperatureK,
			const FireSimulationMethaneRecord& fuel);

		//! Latent heat of vaporization at reference state T_ref = 300 K [J/kg].
		double WetCompanionLatentHeatRefJPerKG();

		//! Ratio C_{T,wet}(T) / C_{T,core}(T) >= 1.0 used to scale core Q[8]
		//! enthalpy coupling so the V1 core EOS recovers the wet-mixture dT.
		double PreviewWetHeatCapacityRatio(
			const MethaneCellState& coreState,
			const FireSimulationMethaneRecord& fuel,
			double companionVaporKGPerM3,
			double companionLiquidKGPerM3);

		//! Liquid water specific heat at the 300 K reference [J/(kg*K)] (the
		//! SubstanceRecord water record), supplied to the CFT companion burden in
		//! StoichiometricParcelPassesCFT (Appendix A §4.4 item 1).
		double WetCompanionLiquidCpRefJPerKGK();

		//! Water boiling temperature at the reference pressure [K] (SubstanceRecord water).
		double WetCompanionBoilingTemperatureK();

		//! Result of one cell's implicit wet-bulb saturation solve.
		struct WetSaturationCellResult
		{
			//! Condensed mass density transfer [kg/m^3]: >0 condenses vapor->liquid,
			//! <0 evaporates liquid->vapor.
			double deltaRhoCondKGPerM3 = 0.0;
			//! Equilibrium target before finite-timescale relaxation [kg/m^3].
			double equilibriumDeltaRhoKGPerM3 = 0.0;
			//! Latent heat release into sensible enthalpy (+deltaRho * L_v(T_ref)) [J/m^3].
			double latentEnthalpyDeltaJPerM3 = 0.0;
			//! Estimated dt * S_div change from saturation.
			double scaledDivergenceDelta = 0.0;
		};

		//! Implicit wet-bulb saturation on total vapor
		//!   rho_v,tot = max(0, Q[H2O,core]) + q_H2O,v - delta_rho
		//! keeping core Q untouched (condensation draws only from q_H2O,v,
		//! evaporation draws only from q_H2O,l), relaxed over
		//! tau_sat = max(tau_sat,min, 2 * dt_acoustic) and capped to
		//! |Delta(dt * S_div)_sat| <= 0.25.
		bool SolveWetCompanionSaturationCell(
			const MethaneCellState& coreStateAfterChemAndInterphase,
			const FireSimulationMethaneRecord& fuel,
			double companionVaporKGPerM3,
			double companionLiquidKGPerM3,
			double minimumTemperatureK,
			double maximumTemperatureK,
			double alphaSub,
			double dtS,
			double cellWidthM,
			WetSaturationCellResult& out,
			std::string* error = nullptr);

		//! Inputs for one tentative substep companion source evaluation.
		struct WetCompanionSubstepResult
		{
			//! Per-cell net companion vapor delta [kg/m^3] (interphase + bed - condensation).
			std::vector<double> deltaVaporKGPerM3;
			//! Per-cell net companion liquid delta [kg/m^3] (+condensation).
			std::vector<double> deltaLiquidKGPerM3;
			//! Per-cell companion molar/thermal expansion to add to dt * S_div.
			std::vector<double> companionScaledDivDelta;
			//! Updated staggered carries (committed only when substep is accepted).
			std::vector<double> nextCarryFuelMassKGPerM3;
			std::vector<double> nextCarryH2OMassKGPerM3;
			std::vector<double> nextCarryEnthalpyJPerM3;
			std::array<std::vector<double>, 3> nextCarryMomentumKGPerM2S;
			//! Adjoint MAC-face external momentum rate [kg/(m^2*s^2)] (x, y, z faces).
			std::array<std::vector<float>, 3> externalMomentumRateKGPerM2S2;
			//! Per-cell bed thermal enthalpy [J/m^3] the alpha_sub cone could not
			//! admit into the gas (the bed's share of the thermal clip).  Banked in
			//! the tentative bed state (Appendix A §4.4 item 2), never in the
			//! interphase carry, and never a coupling veto.  Nonzero only at z = 0.
			std::vector<double> bedUnappliedEnthalpyJPerM3;
			//! True if any cell clipped Delta_interphase mass or interphase thermal
			//! demand at alpha_sub (the only clips that raise HasCouplingVeto, §2.2.3).
			bool couplingClipped = false;
		};

		//! Evaluates the sequential interphase -> companion saturation substep
		//! increments for all cells, updating core source packets (fuel mass into
		//! Q[0]/Q[1], scaled enthalpy into Q[8]) and producing companion deltas,
		//! companion S_div additions, and adjoint MAC-face momentum rates.
		//! Does NOT mutate `state`; commit happens only after the step is accepted.
		bool EvaluateWetCompanionSubstep(
			const std::array<std::size_t, 3>& dims,
			double cellWidthM,
			const std::array<FireCondensableBoundaryKind, 6>& boundary,
			std::size_t sideWallMinZ,
			const std::vector<MethaneCellState>& beginningCore,
			const std::vector<std::array<double, 3>>& cellVelocityMPerS,
			const FireSimulationMethaneRecord& fuel,
			double minimumTemperatureK,
			double maximumTemperatureK,
			double dtS,
			bool staggeredPolicy,
			const FireWetCompanionState& state,
			const FireWetInterphaseInput* interphase,
			const std::vector<double>* bedWaterVaporRateKGPerM3S,
			const std::vector<double>* bedFuelVaporRateKGPerM3S,
			const std::vector<double>* bedFloorHeatingWPerM3,
			const std::vector<double>* bedVaporEnthalpyWPerM3,
			std::vector<MethaneSourcePacket>& packets,
			std::vector<double>& fuelZ0DeltaKGPerM3,
			WetCompanionSubstepResult& result,
			std::string* error = nullptr);

		//! Adjoint cell-to-MAC momentum restriction R_{c->f}:
		//! interior faces get 0.5*(p_L + p_R), open boundary half-cells get p_c,
		//! wall faces (including skirt) get 0. Canonicalizes +0.0f.
		void RestrictCellMomentumRateToMACFaces(
			const std::array<std::size_t, 3>& dims,
			const std::array<FireCondensableBoundaryKind, 6>& boundary,
			std::size_t sideWallMinZ,
			const std::array<std::vector<double>, 3>& cellMomentumRateKGPerM2S2,
			std::array<std::vector<float>, 3>& faceMomentumRateKGPerM2S2);

		//! Per-step inputs for Zalesak FCT transport of (q_H2O,v, q_H2O,l)
		//! after a fire substep is accepted.  The companion is carried as a mass
		//! fraction Y = q / rho_g on the core's accepted (Heun-averaged, limited)
		//! gas mass flux, so a uniform Y stays uniform exactly as the core's own
		//! continuity evolves rho_g.
		struct FireWetCompanionTransportInput
		{
			std::array<std::size_t, 3> dimensions = {{0u, 0u, 0u}};
			double cellWidthM = 0.0;
			std::array<FireCondensableBoundaryKind, 6> boundary = {{
				FireCondensableBoundaryPressureOpen, FireCondensableBoundaryPressureOpen,
				FireCondensableBoundaryPressureOpen, FireCondensableBoundaryPressureOpen,
				FireCondensableBoundaryAdiabaticWall, FireCondensableBoundaryPressureOpen}};
			std::size_t sideWallMinZ = 0u;
			//! Accepted core gas mass flux [kg/(m^2*s)] on x/y/z MAC faces (x-fast).
			std::array<const std::vector<double>*, 3> faceMassFluxKGPerM2S = {{nullptr, nullptr, nullptr}};
			const std::vector<double>* diffusivityM2PerS = nullptr;
			//! Core gas density at the beginning of the step [kg/m^3].
			const std::vector<double>* carrierGasDensityKGPerM3 = nullptr;
			double dtS = 0.0;
		};

		//! Commits the accepted substep's companion deltas & carries and advances
		//! (q_H2O,v, q_H2O,l) over dtS via positivity-preserving conservative
		//! Zalesak FCT mass-flux advection + mass-fraction diffusion.
		bool CommitAndAdvanceWetCompanionFCT(
			FireWetCompanionState& state,
			const WetCompanionSubstepResult& acceptedSubstep,
			const FireWetCompanionTransportInput& transport,
			std::string* error = nullptr);

		//! Canonical CBOR encode/decode of FireWetCompanionState for checkpoints.
		bool EncodeWetCompanionState(
			const FireWetCompanionState& state,
			RISECBOR64::Value& out,
			std::string* error = nullptr);

		bool DecodeWetCompanionState(
			const RISECBOR64::Value& value,
			FireWetCompanionState& state,
			std::string* error = nullptr);

		//! Phase 2 opt-in 2D volumetric char-bed configuration.
		struct FireCharBedConfig
		{
			bool enabled = false;
			bool isothermalInit = false;
			bool bedOnly = false;
			bool quenchBurner = false;
			double initialTemperatureK = 300.0;
			double initialCharKGPerM2 = 5.0;
			double initialWaterKGPerM2 = 0.0;
			double initialFuelKGPerM2 = 0.0;
			double emissivity = 0.92;
			double convectionWPerM2K = 15.0;
			double radiusM = 0.0;              // 0 = full floor (legacy default)
			double ambientTemperatureK = 300.0; // temperature of floor cells outside radiusM
		};

		//! Decoded bed_deposition port payload held across one macro step.
		struct FireBedDepositionInput
		{
			std::size_t nx = 0u, ny = 0u;
			double cellWidthM = 0.0;
			bool active = false;
			std::vector<double> waterMassRateKGPerM2S;
			std::vector<double> fuelMassRateKGPerM2S;
			std::vector<double> enthalpyRateWPerM2;

			void Clear()
			{
				nx = 0u; ny = 0u; cellWidthM = 0.0; active = false;
				waterMassRateKGPerM2S.clear();
				fuelMassRateKGPerM2S.clear();
				enthalpyRateWPerM2.clear();
			}

			bool HasData(std::size_t expectedFaces) const
			{
				return active &&
					waterMassRateKGPerM2S.size() == expectedFaces &&
					fuelMassRateKGPerM2S.size() == expectedFaces &&
					enthalpyRateWPerM2.size() == expectedFaces;
			}
		};

		//! Persistent 2D char-bed column state on the fire floor (z = 0, x-fast y*nx+x).
		struct FireCharBedState
		{
			std::size_t nx = 0u, ny = 0u;
			double cellWidthM = 0.0;
			double emissivity = 0.92;
			double convectionWPerM2K = 15.0;
			bool enabled = false;
			std::vector<Simulation::CharBed::CellState> cells;

			bool Active() const { return enabled && nx > 0u && ny > 0u && cells.size() == nx * ny; }
			std::size_t FaceCount() const { return nx * ny; }

			void Reset(std::size_t inNx, std::size_t inNy, double dxM, const FireCharBedConfig& cfg);
			void Clear();

			double TotalCharMassKG() const;
			double TotalWaterMassKG() const;
			double TotalFuelMassKG() const;
		};

		//! Result of one tentative 2D char-bed substep (does NOT mutate input state).
		struct FireCharBedSubstepResult
		{
			FireCharBedState nextState;
			std::vector<double> floorIrradianceWPerM2;
			std::vector<double> bedWaterVaporRateKGPerM3S;
			std::vector<double> bedFuelVaporRateKGPerM3S;
			std::vector<double> bedFloorHeatingWPerM3;
			std::vector<double> bedVaporEnthalpyWPerM3;
		};

		//! Evaluates the 1D -z total-species irradiance sweep and tentative 2D
		//! char-bed column update from frozen substep-start `bedState`, producing
		//! volumetric z=0 floor sources for EvaluateWetCompanionSubstep.
		bool EvaluateCharBedSubstep(
			const std::array<std::size_t, 3>& dims,
			double cellWidthM,
			double topBoundaryTemperatureK,
			double minimumTemperatureK,
			double maximumTemperatureK,
			double dtS,
			const std::vector<MethaneCellState>& beginningCore,
			const FireSimulationMethaneRecord& fuel,
			const FireWetCompanionState* wetCompanion,
			const FireWetInterphaseInput* interphase,
			const FireBedDepositionInput* bedDeposition,
			const FireCharBedState& bedState,
			FireCharBedSubstepResult& result,
			std::string* error = nullptr);

		bool EncodeCharBedState(
			const FireCharBedState& state,
			RISECBOR64::Value& out,
			std::string* error = nullptr);

		bool DecodeCharBedState(
			const RISECBOR64::Value& value,
			FireCharBedState& state,
			std::string* error = nullptr);

		//! Banks bed thermal enthalpy the gas could not admit (J/m^2, signed:
		//! negative = gas cooling that did not happen) in a tentative bed cell:
		//! the bed's enthalpy changes by `unappliedJPerM2` at fixed inventory and
		//! negative amounts are owed to the bed in pendingCoolingJPerM2.
		bool BankUnappliedBedEnthalpy(
			Simulation::CharBed::CellState& cell,
			double unappliedJPerM2,
			double minimumTemperatureK,
			std::string* error = nullptr);
	}
}

#endif // RISE_SIMULATION_FIRE_WET_COMPANION_H
