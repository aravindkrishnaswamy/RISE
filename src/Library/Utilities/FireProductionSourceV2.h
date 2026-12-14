//////////////////////////////////////////////////////////////////////
//
//  FireProductionSourceV2.h - Phase 3 V2 source-authority interface
//
//  Interface skeleton (Phase 3a, Lane 0) for Lane A: the V2 (11-component)
//  source packet, accepted-state validation and inversion, saturation
//  adjustment, ledger, and source-authority entry point.  Nothing in the
//  V1 path includes or calls this header; the V1 MethaneSourcePacket and
//  the V1 authority stay byte-frozen.  Until Lane A fills them, every
//  function fails closed with a "not implemented" error.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_FIRE_PRODUCTION_SOURCE_V2_
#define RISE_FIRE_PRODUCTION_SOURCE_V2_

#include "FireManifoldDescriptor.h"
#include "FireSimulationRecords.h"
#include "FireProductionTransport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireSim
	{
		//! Lane A (§4.1.3): one V2 cell's source increments (kg/m^3, J/m^3) and
		//! diagnostics; constituents in FireManifoldV2 order FUEL..H2O(l).
		struct MethaneSourcePacketV2
		{
			std::array<double,FireManifoldV2::SpeciesCount> constituentDelta{};
			double fuelMixtureFractionDeltaKGPerM3=0.0;   // Delta(rho Z_f)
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

		//! Lane A (§4.1.1): the 13-row accepted-state predicate with the shared
		//! mass-block (FireManifoldV2MassBlockScale) and energy-block scales.
		bool ValidateAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord& fuel,
			const FireManifoldDescriptor& manifold,
			const double* state, std::size_t count,
			FireStateProducerPrecision producerPrecision,
			std::string* error=0 );

		//! Lane A (§2.1, §4.1.1): T and p/p0 inversion over the accepted bracket
		//! [lowerTemperatureK, upperTemperatureK] (V2: [250, 5000] K).
		bool InvertAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord& fuel,
			const double* state, std::size_t count,
			double lowerTemperatureK, double upperTemperatureK,
			FireStateProducerPrecision producerPrecision,
			double& temperatureK, double& pressureRatio,
			std::string* error=0 );

		//! Lane A (§4.1.3): one cell's saturation-adjustment inputs.  `state` is the
		//! post-(chem + interphase) tuple Q^+; `coneState` is alpha_sub Q^m + dQ_chem +
		//! dQ_interphase^eff, whose remaining headroom bounds the adjustment (§2.2.3).
		struct FireSaturationAdjustmentInputV2
		{
			std::array<double,FireManifoldV2::ComponentCount> state{};
			std::array<double,FireManifoldV2::ComponentCount> coneState{};
			double temperatureK=0.0;                  // T0 = T(0), already inverted
			double beginningGasDensityKGPerM3=0.0;    // rho_g^n
			double alphaSub=0.5;
			double timeStepS=0.0;
			double saturationTimeScaleS=0.0;          // tau_sat = max(tau_sat,min, 2 dt_acoustic)
			double acceptedTemperatureMinK=0.0, acceptedTemperatureMaxK=0.0;
		};

		//! Lane A (§4.1.3): the relaxed, capped adjustment and its effects.
		struct FireSaturationAdjustmentResultV2
		{
			double condensedWaterPhaseDeltaKGPerM3=0.0;  // delta_rho_cond after relaxation and caps
			double equilibriumDeltaKGPerM3=0.0;          // delta_rho_eq
			double temperatureK=0.0;                     // T(delta_rho_cond)
			double scaledDivergenceDelta=0.0;            // Delta(dt S_div)_sat, |.| <= 0.25
			bool bracketClamped=false;                   // f~ kept one sign on its bracket
		};

		//! Lane A (§4.1.3): division-free total-gas-carrier-preserving saturation adjustment.
		bool SaturationAdjustmentV2(
			const FireSimulationMethaneRecord& fuel,
			const FireSaturationAdjustmentInputV2& input,
			FireSaturationAdjustmentResultV2& result,
			std::string* error=0 );

		//! Lane A (§4.1.3): V2 ledger: expectedH2O = nu*reactedFuel - delta_rho_cond,
		//! expectedH2Ol = delta_rho_cond, expectedEnergy += delta_rho_cond L_v(T_ref),
		//! energyScale += |delta_rho_cond L_v(T_ref)|.
		bool ValidateFrozenMethaneSourcePacketLedgerV2(
			const FireSimulationMethaneRecord& fuel,
			const double* beginningState, std::size_t count,
			const MethaneSourcePacketV2& packet,
			FireStateProducerPrecision producerPrecision,
			std::string* error=0 );

		//! Lane A (§2.2.3): V2-only authority inputs beside the V1 request (shape,
		//! dt, case envelope, pilot/mixing inputs).  Component-major [11][cells].
		struct FireSourceAuthorityV2Inputs
		{
			const FireManifoldDescriptor* manifold=nullptr;
			std::vector<float> beginningConservativeValues;
			//! Delta_interphase from the coupling ports, [11][cells]; empty = none.
			std::vector<double> interphaseDelta;
			double alphaSub=0.5;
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
		struct FireSourceAuthorityV2Result
		{
			FireSourceAuthorityV2Outcome outcome=FireSourceAuthorityV2Outcome::Refused;
			std::vector<float> sourceDelta;                      // [11][cells]
			std::vector<float> divergenceTargetPerS;             // symmetric |dt S_div| <= 0.5
			std::vector<float> externalMomentumRateKGPerM2S2;    // MAC faces; clip refunds
			std::vector<double> condensedWaterPhaseDeltaKGPerM3; // per cell
			std::vector<double> interphaseMassClipKGPerM3;       // delta_rho_clip >= 0
			std::vector<double> interphaseEnthalpyClipJPerM3;
			bool couplingVeto=false;                             // HasCouplingVeto() source
		};

		//! Lane A (§2.2.3, §4.1): the V2 canonical source authority.
		bool BuildCanonicalSourceAuthorityV2(
			const FireProductionFrozenMethaneSourceRequest& request,
			const FireSourceAuthorityV2Inputs& inputs,
			FireSourceAuthorityV2Result& result,
			std::string* error=0 );
	}
}

#endif
