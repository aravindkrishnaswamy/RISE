//////////////////////////////////////////////////////////////////////
//
//  FireCase.h - Canonical fire-case-v1 record and r54 derivations
//
//  Defines authored and derived methane fire-case schemas (Heskestad
//  flame height, D* grid sizing, source/pilot geometry, timestep
//  policies), canonical CBOR64 envelope construction/validation,
//  r271 inert-plume diagnostics, and explicit CFL timestep selection.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_FIRE_CASE_H
#define RISE_FIRE_CASE_H

#include "RISECBOR64.h"
#include "FireRunConfig.h"
#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	class FireSimulationMethaneRecord;

	namespace FireCase
	{
		//! The run's override from RISE_FIRE_SCALAR_VREMAN_CV (>= 0).
		//! Negative means the transport record supplies the scalar coefficient.
		float ProductionScalarVremanOverride(const FireRunConfig& config);

		//! Piecewise-linear HRR/flux envelope knot: timeS (s), normalized value in [0, 1].
		struct EnvelopeKnot { double timeS=0.0, value=0.0; };
		//! User-authored methane fire-case parameters (pool or patch source in m,
		//! hrr in kW or mass_flux in kg/(m^2*s), quality draft/standard/high/dstar).
		struct AuthoredV1
		{
			std::string fuelRecordId;
			std::string sourceKind="pool";
			double poolDiameterM=0.0,patchXM=0.0,patchZM=0.0;
			std::string intensityKind="hrr";
			double heatReleaseRateKW=0.0,fuelMassFluxKGPerM2S=0.0;
			std::vector<EnvelopeKnot> envelope;
			double durationS=0.0;
			std::string quality;
			double numericDStarTier=0.0;
			std::uint64_t seed=0;
			double outputFramesPerS=0.0;
			bool plumeLaw=false;
			bool hasRadiativeFractionOverride=false;
			double radiativeFractionOverride=0.0;
			// Empty retains canonical r54 bytes. The named r244 tier-6 study
			// doubles lateral extents with an exactly translated source/pilot.
			// r246 additionally doubles height under an explicit matched schedule.
			std::string domainStudy;
			// r270: absent retains canonical bytes and the gas-only adiabatic bed.
			// Present makes the bed outside the burner a gray zero-net-flux
			// (FDS ADIABATIC) surface that absorbs optically thin gas emission.
			bool hasFloorEmissivity=false;
			double floorEmissivity=0.0;
			// Sustained ignition pilot (scene option pilot_duration): absent retains canonical
			// bytes and the one-flow-through pilot. Present (1 < x <= 16) holds the 900 K
			// burner-rim pilot for x flow-through times: a non-physical heat input, recorded
			// in the case as SYNTHETIC_NON_PREDICTIVE (docs/SIMULATION_FIRE_LOOK.md).
			bool hasPilotDurationMultiplier=false;
			double pilotDurationMultiplier=0.0;
			// v5 soot closure (absent retains historical r57/r270 canonical bytes and case ID).
			// Records any active LSP prefactor, LTB oxidation overrides, radiative cap, or
			// self-absorption level in the case record so checkpoints cannot cross closures.
			bool hasSootClosure=false;
			bool hasSootLspPrefactor=false;
			double sootLspPrefactor=0.0;
			int sootLtbMixingCap=1;
			double sootLtbDiameterNM=20.0;
			bool hasSootRadiativeFractionCap=false;
			double sootRadiativeFractionCap=0.0;
			int sootSelfAbsorption=0;
			// Stage W2 companion condensable-organics stream (absent retains historical
			// canonical bytes and case ID for methane, propane, and Stage W1 wood).
			bool hasCondensableYield=false;
			double condensableYield=0.0;
			// Opt-in vented-skirt enclosure (solid ceiling + side walls for z >= sideWallMinZ,
			// bottom rim open for air intake; absent retains historical open-air bytes/ID).
			bool hasEnclosureSkirtM=false;
			double enclosureSkirtM=0.0;
			// Phase 3 (manifold v2 only; FireSolver's ambient_temperature_k): the case
			// ambient temperature in [255, 500] K (absent retains historical bytes and
			// case ID: the fuel record's reference temperature).  It is the pilot's
			// ambient (DerivedV1::pilotAmbientTemperatureK), the V2 run's humid ambient
			// and the temperature channel's background; the Heskestad/D* grid derivation
			// keeps the reference air (DerivedV1::ambientDensityKGPerM3/ambientCpJPerKGK).
			bool hasAmbientTemperatureK=false;
			double ambientTemperatureK=0.0;
		};

		//! Deterministically derived r54 physical, grid (nx,ny,nz, cellWidthM in m),
		//! Heskestad/D*, flow-through, pilot, and floor-radiation closure parameters.
		struct DerivedV1
		{
			double sourceAreaM2=0.0, nominalFuelFluxKGPerM2S=0.0;
			double peakEnvelope=0.0, referenceHeatReleaseRateW=0.0;
			// The grid-reference air: the fuel record's ambient at its reference temperature
			// (300 K), even when the case authors ambient_temperature_K (D*, flame height,
			// domain and flow-through time keep the reference air).
			double ambientDensityKGPerM3=0.0, ambientCpJPerKGK=0.0;
			double effectiveRadiativeFraction=0.0;
			double flameHeightM=0.0, effectiveFlameHeightM=0.0;
			double characteristicDiameterM=0.0, cellWidthM=0.0,resolutionTier=0.0;
			double maximumAcceptedTemperatureK=0.0;
			// Appendix A §2.1 accepted-state inversion bracket [acceptedTemperatureMinK,
			// acceptedTemperatureMaxK] for every EOS admissibility / inversion site.
			// V1: [fuel.TemperatureMinK() = 300, maximumAcceptedTemperatureK = 2300] K,
			// today's bracket; V2 (schema-2 fuel): the record domain [250, 5000] K.
			// Not serialized: the canonical case bytes and caseRecordId are unchanged.
			double acceptedTemperatureMinK=0.0, acceptedTemperatureMaxK=0.0;
			std::uint64_t nx=0,ny=0,nz=0;
			double extentXM=0.0,extentYM=0.0,extentZM=0.0;
			// Physical geometry residence time; an experimental clock is separate.
			double flowThroughTimeS=0.0,preRollOrDiscardS=0.0;
			double matchedScheduleFlowThroughTimeS=0.0;
			std::string windowKind;
			std::string perturbationDigest;
			std::string pilotModelVersion;
			std::string pilotMaskRule;
			std::string limiterAcceptanceModelVersion;
			std::string reactionEnergyHeadroomModelVersion;
			double pilotSetpointTemperatureK=0.0,pilotExpansionVolumeRatioCap=0.0,
				pilotDurationMultiplier=0.0,pilotAmbientTemperatureK=0.0,
				pilotRampExponentPerFlowThrough=0.0;
			// Zero with an empty model version unless the case authors floor_emissivity.
			double floorEmissivity=0.0;
			std::string floorRadiationModelVersion;
			// Empty unless the case authors a soot closure (v5 LSP+LTB or r273 soot radiation).
			std::string sootClosureModelVersion;
			// Empty unless the case authors Stage W2 condensable organics (fuel wood).
			std::string condensableOrganicsModelVersion;
			// Zero / empty unless the case authors enclosure_skirt_m.
			double enclosureSkirtM=0.0;
			std::uint64_t enclosureSideWallMinZ=0;
			std::string enclosureModelVersion;
		};

		//! Complete canonical fire-case-v1 record with serialized CBOR64 payload/envelope
		//! bytes, SHA-256 caseRecordId, and sorted unique referencedRecordIds.
		struct RecordV1
		{
			AuthoredV1 authored;
			DerivedV1 derived;
			RISECBOR64::Bytes payloadBytes;
			RISECBOR64::Bytes envelopeBytes;
			std::string caseRecordId;
			std::vector<std::string> referencedRecordIds;
		};

		//! Deterministic 64-bit mixing hash used to seed source-pattern perturbations.
		std::uint64_t SplitMix64(std::uint64_t value);
		//! Builds the 2D (nx*ny) burner multiplicative flux-factor mask normalized so
		//! sum(factor) * dx^2 == sourceAreaM2, with deterministic +-1% seeded variation.
		bool BuildSourcePattern(
			const AuthoredV1&,const DerivedV1&,std::vector<double>&,
			std::string& error );
		//! Builds the 3D (nx*ny*nz) pilot mask: active (1) on z=0 cells whose centers lie
		//! in the burner-rim annulus [D/2, D/2 + 2*dx] (translated for r244/r246 studies).
		bool BuildPilotMask(
			const AuthoredV1&,const DerivedV1&,std::vector<std::uint8_t>&,
			std::string& error );
		//! Evaluates the pilot target temperature (K) over [beginningTimeS, endTimeS] (s)
		//! via exponential ramp from ambient to pilotSetpointTemperatureK; outputs 0 when
		//! inactive or when inertPlume (the run's InertPlumeSelected) is true.
		bool EvaluatePilotSetpointTemperatureK(
			const DerivedV1&,bool maskCell,double beginningTimeS,double endTimeS,
			double& setpointTemperatureK,
			std::string& error,bool inertPlume=false );
		//! r271 diagnostic (opt-in RISE_FIRE_INERT_PLUME=1): a non-reacting buoyant plume on the production case.
		//! Reaction, pilot and gas radiation are off; a frozen volumetric heat source of InertPlumeHeatW is applied
		//! uniformly over the burner-masked cells of layers 0..InertPlumeLayers-1, split by InertPlumeFraction (FDS
		//! r263's time-mean heat release per layer, docs/data/fire_r271/inert_source_profile.json).
		bool InertPlumeSelected(const FireRunConfig& config);
		//! The pre-pilot burner-rim ignition witness (docs/SIMULATION_SOLVER_CONTRACT.md sections 12.2 and 13):
		//! before the pilot is established a rim cell is reaction-eligible only once its product mass
		//! fraction (CO2+H2O)/rho reaches this value (or exceeds the ambient fraction, whichever is
		//! larger), so binary32 rounding residue (about 2e-11) cannot light the burner.  Used by the
		//! source build and the driver; solver version 3.
		constexpr double RimIgnitionProductWitness=1.0e-6;
		const int InertPlumeLayers=27;
		const double InertPlumeHeatW=26400.0;
		double InertPlumeFraction(std::size_t layer);
		//! The same vertical profile on a grid of another cell width: the tier-8 table is piecewise constant in height
		//! (layer width tier8CellWidthM) and is integrated over cell layer `layer` of width cellWidthM. Equal widths
		//! return the table value itself.
		double InertPlumeLayerFraction(std::size_t layer,double cellWidthM,double tier8CellWidthM);
		//! Optional seed (RISE_FIRE_INERT_SEED=eps, 0 when unset): each burner cell's dose is scaled by 1+eps*xi, xi uniform
		//! in [-1,1] from a hash of the cell and a 10 ms time bucket, renormalised per layer so the total stays exact.
		double InertPlumeSeedAmplitude(const FireRunConfig& config);
		const double InertPlumeSeedBucketS=0.01;
		//! Largest authored pilotDurationMultiplier (16 flow-through times, past the 25.2 s case target).
		const double SustainedPilotMaximumMultiplier=16.0;
		//! Returns matchedScheduleFlowThroughTimeS when set (r246 top study), else flowThroughTimeS.
		double ScheduleFlowThroughTimeS(const DerivedV1&);
		//! Maximum step (s) keeping one pilot ramp step within pilotExpansionVolumeRatioCap (17/16).
		double PilotCommandMaximumStepS(const DerivedV1&);
		//! Appendix A §2.1 accepted-state bracket of a fuel record: V1 (schema 1)
		//! [fuel.TemperatureMinK() = 300 K, maximumAcceptedTemperatureK]; V2 (schema 2)
		//! the record domain [250, 5000] K.  BuildMethaneV1 fills DerivedV1 with it.
		void AcceptedTemperatureBracket(const FireSimulationMethaneRecord& fuel,
			double maximumAcceptedTemperatureK,double& minimumK,double& maximumK);
		//! Validates authored inputs against `fuel` (a V1, schema 1 record; a V2 record
		//! is refused), computes all DerivedV1 quantities,
		//! and encodes canonical CBOR64 payload/envelope bytes and SHA-256 caseRecordId.
		bool BuildMethaneV1(
			const AuthoredV1&,const FireSimulationMethaneRecord&,
			const std::vector<std::string>& referencedRecordIds,
			RecordV1&,std::string& error );
		//! Structural check only: verifies canonical {case_record_id, payload} v1 envelope and SHA-256.
		bool ValidateEnvelopeV1(
			const RISECBOR64::Bytes&,RecordV1&,std::string& error );
		//! Full semantic check: parses authored fields, rebuilds via BuildMethaneV1,
		//! and requires bit-identical reproduction of the input envelopeBytes.
		bool ValidateMethaneEnvelopeV1(
			const RISECBOR64::Bytes&,const FireSimulationMethaneRecord&,
			RecordV1&,std::string& error );
		//! The run's advective CFL number: 0.5, or the r271 diagnostic RISE_FIRE_ADVECTIVE_CFL=<c>
		//! (0 < c <= 1; anything else keeps 0.5).
		double AdvectiveCFL(const FireRunConfig& config);
		//! Selects the next explicit timestep (s) as the minimum of advective CFL
		//! (advectiveCFL*dx/u, 0.5 unless the run selects AdvectiveCFL), buoyant 0.5*sqrt(2*dx/g'),
		//! diffusive dx^2/(8*D), and 1.1*previousStepS; returns 0 on invalid or unconstrained inputs.
		double SelectTimeStepS(
			double cellWidthM,double maximumAxisSpeedMPerS,
			double maximumPositiveReducedGravityMPerS2,
			double maximumActiveDiffusivityM2PerS,double previousStepS,
			double advectiveCFL=0.5 );
	}
}

#endif
