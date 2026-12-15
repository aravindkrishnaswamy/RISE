//////////////////////////////////////////////////////////////////////
//
//  FireProductionSourceV2.h - Phase 3 V2 thermochemistry and source
//  authority (Appendix A §2.1, §2.2.3, §4.1.1-§4.1.3, §4.2.1)
//
//  The V2 (11-component) cell state is
//    Q = [rho Z_f, rho Z_w, FUEL, O2, N2, CO2, H2O, CO, C(gr), H2O(l), H_s]
//  (FireManifoldV2 order; the eight constituents follow the V2 record's
//  SpeciesOrder()).  Everything here is a new V2 code path: nothing in the
//  V1 path includes or calls this header, so the V1 MethaneSourcePacket, the
//  V1 authority and every V1 byte stay frozen.
//
//  Contents:
//   - the 13-row accepted-state predicate with the shared mass-block and
//     energy-block scales, and the EOS inversion on [250, 5000] K;
//   - productWitness with Q1 subtracted, the water-diluted Z~_f LSP soot,
//     the non-double-counted H2O(l) CFT flash and the 3-regime trial
//     adiabatic temperature around T_sat = 373.15 K;
//   - the liquid-water Clausius-Clapeyron curve, the division-free
//     saturation adjustment and the V2 packet ledger (energyScale term);
//   - the HITEMP V2 opacity clamp std::clamp(T, 300, 2500);
//   - BuildCanonicalSourceAuthorityV2: the sequential alpha_sub cone
//     (interphase, then saturation, then radiation), symmetric
//     |dt S_div| <= 0.5, +0.0 canonicalisation, retryable substep
//     rejections and the coupling-veto flag.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_FIRE_PRODUCTION_SOURCE_V2_
#define RISE_FIRE_PRODUCTION_SOURCE_V2_

#include "FireManifoldDescriptor.h"
#include "FireSimulationRecords.h"
#include "FireProductionTransport.h"
#include "../Simulation/Fire/FireCondensableStream.h"
#include "../Simulation/Fire/FireCharBedV2.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireSim
	{
		struct FireSixFluxRadiationV2Input;
		struct FireSixFluxRadiationV2Result;

		//! One V2 conservative tuple (FireManifoldV2 component order).
		typedef std::array<double,FireManifoldV2::ComponentCount> FireStateV2;

		//! V2 record species indices (the V2 record's SpeciesOrder()).
		enum FireSpeciesV2 : std::size_t
		{
			FireSpeciesV2Fuel=0u, FireSpeciesV2O2=1u, FireSpeciesV2N2=2u,
			FireSpeciesV2CO2=3u, FireSpeciesV2H2O=4u, FireSpeciesV2CO=5u,
			FireSpeciesV2Carbon=6u, FireSpeciesV2Liquid=7u, FireSpeciesV2Count=8u
		};

		//! Accepted-state feasibility envelope of the V2 predicate.
		//! owner-pending: V2 records carry no envelope (2026-12-14).  These are the
		//! V1 r60 values (kappa = 4096 eps64 / 1024 eps32; source packet 128 eps
		//! in both precisions), used as named V2 constants until the records carry
		//! their own certificate.
		constexpr double kFireV2AcceptedStateKappaEpsilon64=4096.0;
		constexpr double kFireV2AcceptedStateKappaEpsilon32=1024.0;
		constexpr double kFireV2SourcePacketFactorEpsilon64=128.0;
		constexpr double kFireV2SourcePacketFactorEpsilon32=128.0;
		//! The 1 atm boiling point that anchors the liquid-water curve and splits
		//! the trial adiabatic temperature into its three regimes (§4.1.2).
		constexpr double kFireV2SaturationTemperatureK=373.15;
		//! §4.2.1: the V2 HITEMP lookup clamp (kFireGasOpacityHITEMPPlanckMeanV1 is unchanged).
		constexpr double kFireV2OpacityLookupMinK=300.0, kFireV2OpacityLookupMaxK=2500.0;
		//! §4.1.3 / §2.2.3 caps.
		constexpr double kFireV2SaturationScaledDivergenceCap=0.25;
		constexpr double kFireV2ScaledDivergenceCap=0.5;

		//! Violated-row codes of ValidateAcceptedConservativeStateV2: rows 0..12 are
		//! the §4.1.1 rows; these mark the checks beside them.
		constexpr std::size_t kFireV2AffineRowViolation=13u;   // certified A_3s Q = 0 rows
		constexpr std::size_t kFireV2InputViolation=14u;       // malformed / non-finite / no mass

		//! Lane A (§4.1.3): one V2 cell's source increments (kg/m^3, J/m^3) and
		//! diagnostics; constituents in FireManifoldV2 order FUEL..H2O(l).
		struct MethaneSourcePacketV2
		{
			std::array<double,FireManifoldV2::SpeciesCount> constituentDelta{};
			double fuelMixtureFractionDeltaKGPerM3=0.0;   // Delta(rho Z_f); zero from chemistry/saturation
			double waterMixtureFractionDeltaKGPerM3=0.0;  // Delta(rho Z_w); zero from chemistry/saturation
			double sensibleEnergyDeltaJPerM3=0.0;
			double reactedFuelKGPerM3=0.0;
			double oxidizedCarbonKGPerM3=0.0;
			double grossCarbonFormedKGPerM3=0.0;
			double gasHeatReleaseWPerM3=0.0;
			double sootHeatReleaseWPerM3=0.0;
			double pilotEnergyDeltaJPerM3=0.0;
			double pilotExpansionIntegral=0.0;
			double radiativeCoolingWPerM3=0.0;
			//! delta_rho_cond (> 0 condenses H2O into H2O(l)); Appendix A §4.1.3.
			double condensedWaterPhaseDeltaKGPerM3=0.0;
		};

		//! One cell's reaction controls (the V2 MethaneReactionStep).
		struct FireReactionStepV2
		{
			double deltaTimeS=0.0;
			double mixingTimeS=0.0;
			//! Strict reaction ceiling (0: the accepted maximum).
			double maximumAcceptedTemperatureK=0.0;
			double acceptedTemperatureMinK=0.0, acceptedTemperatureMaxK=0.0;
			double pilotSetpointTemperatureK=0.0;
			double pilotExpansionVolumeRatioCap=0.0;
			bool primaryEligible=false;
			bool sootOxidationEnabled=false;
			//! Precision class of the state the packet is built from (admissibility band).
			FireStateProducerPrecision producerPrecision=FireStateProducerPrecision::Binary64;
		};

		//! The soot closure of a V2 reaction packet (the run's parsed settings).
		struct FireSootClosureV2
		{
			double lspPrefactorM3PerKGS=-1.0;   // > 0 selects LSP formation + LTB oxidation
			int ltbMixingCap=1;
			double ltbDiameterNM=20.0;
			double yieldOverrideKGPerKGFuel=-1.0; // r272 uniform yield (< 0: the record's)
			double sheetRadiativeLossFraction=-1.0; // >= 0 selects the sheet oxidation gate
		};

		//! Lane A (§4.1.1): the 13-row accepted-state predicate with the shared
		//! mass-block (FireManifoldV2MassBlockScale) and energy-block scales, plus the
		//! certified A_3s rows.  Row r passes when dot(row_r, Q) <= kappa*eps*scale_r.
		//! `violatedRow` (optional) receives the first failing row 0..12, or
		//! kFireV2AffineRowViolation / kFireV2InputViolation.
		bool ValidateAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord& fuel,
			const FireManifoldDescriptor& manifold,
			const double* state, std::size_t count,
			FireStateProducerPrecision producerPrecision,
			std::string* error=0,
			std::size_t* violatedRow=0 );

		//! Lane A (§2.1, §4.1.1): T and p/p0 inversion over the accepted bracket
		//! [lowerTemperatureK, upperTemperatureK] (V2: [250, 5000] K).  Signed
		//! densities define the energy; positive-part gas (FUEL..CO) defines p/p0.
		bool InvertAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord& fuel,
			const double* state, std::size_t count,
			double lowerTemperatureK, double upperTemperatureK,
			FireStateProducerPrecision producerPrecision,
			double& temperatureK, double& pressureRatio,
			std::string* error=0 );

		//! Signed sensible energy sum_k Q_{2+k} h_k(T) (J/m^3) of a V2 tuple.
		bool SignedSensibleEnergyV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double temperatureK, double& result, std::string* error=0 );

		//! Ideal-gas volume ratio p/p0 = n_gas R T / p0 of a V2 tuple at T
		//! (positive-part gas FUEL..CO; the condensed C(gr) and H2O(l) take no volume).
		bool VolumeRatioV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double temperatureK, double& result, std::string* error=0 );

		//! §2.1 liquid-water saturation pressure p_sat,l(T) (Pa): the closed-form
		//! Clausius-Clapeyron integral of the record's L_v(T)/(R_v T^2) from
		//! (373.15 K, p0) over the H2O and H2O(l) NASA-9 segments.
		bool LiquidWaterSaturationPressurePaV2(
			const FireSimulationMethaneRecord& fuel, double temperatureK,
			double& result, std::string* error=0 );

		//! §4.1.1 combustion-generated water rho_H2O,comb = max(0, rho_H2O + rho_H2O(l) - Q1).
		inline double CombustionWaterDensityV2(const FireStateV2& state)
		{
			return std::max(0.0,state[FireManifoldV2::WaterVapourComponent]+
				state[FireManifoldV2::LiquidWaterComponent]-
				state[FireManifoldV2::WaterMixtureFractionComponent]);
		}

		//! §4.1.1 water-diluted fuel mixture fraction
		//! Z~_f = (rho_tot - Q1 > 1e-12) ? Q0/(rho_tot - Q1) : 0.
		inline double WaterDilutedFuelMixtureFractionV2(const FireStateV2& state)
		{
			double total=0.0;
			for(std::size_t component=FireManifoldV2::SpeciesBegin;
				component<FireManifoldV2::EnergyComponent;++component)total+=state[component];
			const double dry=total-state[FireManifoldV2::WaterMixtureFractionComponent];
			return dry>1.0e-12?state[FireManifoldV2::FuelMixtureFractionComponent]/dry:0.0;
		}

		//! §4.1.1 pre-pilot rim product witness: combustion products
		//! (rho_CO2 + rho_H2O,comb)/rho_gas reach `witnessFraction`.
		bool ProductWitnessPassesV2(const FireStateV2& state,double witnessFraction);

		//! §4.1.1 LSP rich-window soot formation rate (kg/(m^3 s)) on Z~_f.
		double SootLspFormationRateV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double temperatureK, double prefactorM3PerKGS );

		//! §4.1.2 FDS stoichiometric-parcel CFT predicate with the non-double-counted
		//! H2O(l) flash: the parcel's liquid enters `available` at h_l(T) and
		//! `required` once at L_v(T_ref) + h_H2O(T_crit).
		bool StoichiometricParcelPassesCFTV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double temperatureK, double criticalTemperatureK,
			bool& passes, std::string* error=0 );

		//! §4.1.2 whole-cell trial adiabatic temperature with the three boiling
		//! regimes around T_sat = 373.15 K (rho_l+ = max(0, rho_H2O(l))):
		//! 1: T < T_sat, liquid kept; 2: the plateau T = T_sat; 3: T > T_sat, all
		//! liquid flashed.  `regime` (optional) receives 1, 2 or 3 (0: no liquid).
		bool TrialAdiabaticTemperatureKV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double lowerTemperatureK, double upperTemperatureK,
			double& result, int* regime=0, std::string* error=0 );

		//! §4.1.2 soot-sheet oxidation gate with the same H2O(l) flash.
		bool SootSheetReachesOxidationTemperatureV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double temperatureK, double radiativeLossFraction, double sootYield,
			bool& reaches, std::string* error=0 );

		//! §4.2.1 Eulerian Planck-mean absorption (1/m): HITEMP CO2/H2O looked up at
		//! std::clamp(T, 300, 2500) plus the soot term 3.83*6*pi*E(m)/c2 f_v T.
		bool EulerianAbsorptionPerMV2(
			const FireSimulationMethaneRecord& fuel, const FireSimulationGasOpacityRecord& opacity,
			const FireStateV2& state, double temperatureK, double& result, std::string* error=0 );

		//! The V2 pilot projection map (the 17/16-capped setpoint ramp).
		struct FirePilotMapV2
		{
			double targetTemperatureK=0.0, volumeRatio=1.0;
			double sensibleEnergyDeltaJPerM3=0.0, expansionIntegral=0.0;
		};
		bool ComputePilotMapV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double temperatureK, double setpointTemperatureK, double expansionVolumeRatioCap,
			FirePilotMapV2& result, std::string* error=0 );

		//! The V2 EDC reaction + soot + pilot packet of one cell (no radiation, no
		//! saturation), bisecting the extent in binary64 bit space to stay strictly
		//! below the reaction ceiling.  `endpointTemperatureK` is T(Q + dQ_chem).
		bool BuildReactionPacketV2(
			const FireSimulationMethaneRecord& fuel, const FireStateV2& state,
			double temperatureK, const FireReactionStepV2& step,
			const FireSootClosureV2& closure, MethaneSourcePacketV2& packet,
			double* endpointTemperatureK=0, std::string* error=0 );

		//! Lane A (§4.1.3): one cell's saturation-adjustment inputs.  `state` is the
		//! post-(chem + interphase) tuple Q^+; `coneState` is alpha_sub Q^m + dQ_chem +
		//! dQ_interphase^eff, whose remaining headroom (alpha_sub already applied, not
		//! again) bounds the adjustment (§2.2.3 step 2).
		struct FireSaturationAdjustmentInputV2
		{
			std::array<double,FireManifoldV2::ComponentCount> state{};
			std::array<double,FireManifoldV2::ComponentCount> coneState{};
			double temperatureK=0.0;                  // T0 = T(0), already inverted
			double beginningGasDensityKGPerM3=0.0;    // rho_g^n (the macro step's)
			double timeStepS=0.0;
			double saturationTimeScaleS=0.0;          // tau_sat = max(tau_sat,min, 2 dt_acoustic) > 0
			double acceptedTemperatureMinK=0.0, acceptedTemperatureMaxK=0.0;
			//! Precision class of `state` (admissibility band of the inversions).
			FireStateProducerPrecision producerPrecision=FireStateProducerPrecision::Binary64;
		};

		//! Lane A (§4.1.3): the relaxed, capped adjustment and its effects.
		struct FireSaturationAdjustmentResultV2
		{
			double condensedWaterPhaseDeltaKGPerM3=0.0;  // delta_rho_cond after relaxation and caps
			double equilibriumDeltaKGPerM3=0.0;          // delta_rho_eq
			double temperatureK=0.0;                     // T(delta_rho_cond)
			double scaledDivergenceDelta=0.0;            // Delta(dt S_div)_sat, |.| <= 0.25
			bool bracketClamped=false;                   // f~ kept one sign on its bracket
			bool fastExit=false;                         // undersaturated, no liquid: O(1) exit
		};

		//! Lane A (§4.1.3): division-free total-gas-carrier-preserving saturation
		//! adjustment along [.., -d (H2O), .., +d (H2O(l)), +d L_v(T_ref)].
		bool SaturationAdjustmentV2(
			const FireSimulationMethaneRecord& fuel,
			const FireSaturationAdjustmentInputV2& input,
			FireSaturationAdjustmentResultV2& result,
			std::string* error=0 );

		//! Lane A (§4.1.3): V2 ledger: element, mass and oxygen closure; zero
		//! mixture-fraction source; expectedH2O = nu*reactedFuel - delta_rho_cond,
		//! expectedH2Ol = delta_rho_cond, expectedEnergy += delta_rho_cond L_v(T_ref),
		//! energyScale += |delta_rho_cond L_v(T_ref)|; the pilot map is recomputed
		//! from (state, temperature, step) and must match bit for bit.
		bool ValidateFrozenMethaneSourcePacketLedgerV2(
			const FireSimulationMethaneRecord& fuel,
			const double* beginningState, std::size_t count,
			double beginningTemperatureK,
			const FireReactionStepV2& step,
			const MethaneSourcePacketV2& packet,
			FireStateProducerPrecision producerPrecision,
			std::string* error=0 );

		//! Lane A (§2.2.3): V2-only authority inputs beside the V1 request (shape,
		//! dt, case envelope, pilot/mixing inputs).  Component-major [11][cells].
		//! The V1 request's beginningConservativeValues must be empty.
		struct FireSourceAuthorityV2Inputs
		{
			const FireManifoldDescriptor* manifold=nullptr;
			std::vector<float> beginningConservativeValues;
			//! Delta_interphase from the coupling ports, [11][cells]; empty = none.
			std::vector<double> interphaseDelta;
			//! The interphase momentum increment over the substep (kg/(m^2 s): the parcels'
			//! exchange rate times dt plus the staggered momentum carry), per axis [cells];
			//! empty = none.  Needs interphaseDelta.  The authority publishes (this plus the
			//! clipped mass at the cell velocity)/dt on the MAC faces: the admitted mass enters
			//! at u_c and the clipped mass's momentum stays in the gas until its carry.
			std::array<std::vector<double>,3> interphaseMomentumKGPerM2S;
			//! The group's coupling policy: staggered banks clips (no veto), implicit vetoes.
			bool staggeredPolicy=true;
			//! Axes periodic in the transport (x, y, z): their seam face (and its image at the
			//! extent) restricts the interphase momentum from both neighbours.
			std::array<bool,3> periodicAxes{{false,false,false}};
			//! (A_{f->c} u_f^m)_c per axis, [cells] each; required with interphaseDelta
			//! (the Galilean-invariant interphase momentum and the momentum carry).
			std::array<std::vector<float>,3> cellVelocityMPerS;
			//! Face classification for the R_{c->f} restriction of the interphase momentum.
			std::array<FireCondensableBoundaryKind,6> boundary{{
				FireCondensableBoundaryPressureOpen,FireCondensableBoundaryPressureOpen,
				FireCondensableBoundaryPressureOpen,FireCondensableBoundaryPressureOpen,
				FireCondensableBoundaryAdiabaticWall,FireCondensableBoundaryPressureOpen}};
			std::size_t sideWallMinZ=0u;
			//! rho_g^n of the macro step (not the substep's Q^m), [cells]; the
			//! saturation carrier floor max(0.5 rho_g^n, 1e-6) (§4.1.3).
			std::vector<double> macroStepGasDensityKGPerM3;
			//! alpha_sub: Appendix A fixes 0.5 (> beta_macro = 0.45); any other value is refused.
			double alphaSub=0.5;
			//! tau_sat = max(tau_sat,min, 2 dt_acoustic) (s), > 0.
			double saturationTimeScaleS=0.0;
			//! The 6-flux configuration (boundaries, walls, spray fields, bed); the
			//! authority fills the cell fields.  Null: no radiation this substep.
			const FireSixFluxRadiationV2Input* radiation=nullptr;
			//! The 6-flux solver; empty: SolveFireSixFluxRadiationV2 (Lane B).  A seam
			//! for tests and for the driver's own instrumentation, never a source dose.
			std::function<bool(const FireSixFluxRadiationV2Input&,FireSixFluxRadiationV2Result&,
				std::string*)> radiationSolver;
		};

		//! Lane A (§2.2.3): Accepted, a retryable substep rejection (the driver
		//! halves trialStep without shrinking the macro step), or a refusal.
		enum class FireSourceAuthorityV2Outcome : std::uint8_t
		{
			Accepted=0u,
			RetryableSubstepRejection=1u,
			Refused=2u
		};

		//! Lane A (§2.2.3): the sequential-cone V2 publication, component-major.
		//! Every float and double array is +0.0-canonical (no -0).
		struct FireSourceAuthorityV2Result
		{
			FireSourceAuthorityV2Outcome outcome=FireSourceAuthorityV2Outcome::Refused;
			std::vector<float> beginningTemperatureK;            // [cells]
			std::vector<float> sourceDelta;                      // [11][cells]
			std::vector<float> divergenceTargetPerS;             // symmetric |dt S_div| <= 0.5
			//! Gas-phase (FUEL..CO) chemistry + saturation mass rate; the V2 total-mixture
			//! chemical rate is identically zero.
			std::vector<float> chemGasSourceRateKGPerM3S;
			std::array<std::vector<float>,3> externalMomentumRateKGPerM2S2; // MAC faces x,y,z; interphase momentum
			std::vector<double> condensedWaterPhaseDeltaKGPerM3; // per cell
			std::vector<double> interphaseMassClipKGPerM3;       // delta_rho_clip >= 0
			std::vector<double> interphaseEnthalpyClipJPerM3;
			//! The admitted Delta_interphase [11][cells] (binary64; empty without one):
			//! the driver carries requested - admitted into the next substep (Lane E).
			std::vector<double> interphaseAppliedDelta;
			//! (requested - admitted interphase mass) * u_c per axis [cells] (empty without
			//! interphase): the staggered momentum carry, repaid with the mass carry.
			std::array<std::vector<double>,3> interphaseMomentumCarryKGPerM2S;
			//! The admitted interphase thermal excess (H_s beyond the isothermal vapour
			//! enthalpy) per cell (empty without interphase): the bed clamp's input (Lane E).
			std::vector<double> interphaseThermalExcessJPerM3;
			//! The 6-flux sweep's bed columns at T_bed^{m+1} (empty without a bed), its
			//! staggered radiation sync carry and its incident radiation G (Lane E).
			std::vector<FireCharBedV2ColumnResult> bedColumns;
			std::vector<double> radSyncCarryJPerM3;
			std::vector<double> incidentRadiationWPerM2;
			std::vector<double> reactedFuelKGPerM3, gasHeatReleaseWPerM3, sootHeatReleaseWPerM3;
			std::vector<double> radiationEnthalpyDeltaJPerM3;
			std::vector<MethaneSourcePacketV2> packets;          // per cell, binary64
			double maximumAbsScaledDivergence=0.0;
			bool couplingVeto=false;                             // HasCouplingVeto() source
		};

		//! Lane A (§2.2.3, §4.1): the V2 canonical source authority.  Returns true for
		//! Accepted; false otherwise, with `result.outcome` telling a retryable substep
		//! rejection from a refusal.
		bool BuildCanonicalSourceAuthorityV2(
			const FireProductionFrozenMethaneSourceRequest& request,
			const FireSourceAuthorityV2Inputs& inputs,
			FireSourceAuthorityV2Result& result,
			std::string* error=0 );
	}
}

#endif
