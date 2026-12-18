//////////////////////////////////////////////////////////////////////
//
//  FireRunV2.h - Phase 3 V2 run integration (fire-private)
//
//  The 11-component (Z_f, Z_w) manifold's run integration (Appendix A
//  §2.2.3, §4.1.1, §4.2.2, §4.4.2), kept beside the byte-frozen V1 driver
//  so no V1 path executes any of it:
//   - path selection (V2 needs the CPU backend until Phase 3b);
//   - the V2 fuel record and the runtime humid ambient along (0, Z_w);
//   - the V2 checkpoint codec, version 16 (14 and 15 are the condensable
//     organics and the Phase 2 wet companion / char bed; V1 runs keep
//     writing 13..15 byte for byte);
//   - the V2 step driver RunFireMethaneDriverV2, which RunFireMethaneDriver
//     dispatches to when FireRunPersistenceOptions::manifoldV2 is set.
//  The V2 source authority (Lane A), radiation and bed (Lane B) and CPU
//  transport (Lane C) are called through their own interfaces; until they
//  are integrated the run refuses with their reason.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_RUN_V2_H
#define RISE_SIMULATION_FIRE_RUN_V2_H

#include "FireRunDriver.h"
#include "FireCharBedV2.h"
#include "FireSixFluxRadiationV2.h"
#include "../../Utilities/FireProductionSourceV2.h"
#include "../../Utilities/FireManifoldDescriptor.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireRun
	{
		//! The codec version a V2 run writes (14 and 15 are taken).
		constexpr std::uint64_t FireRunCheckpointV2Version=16u;

		//! V2 state a checkpoint carries beside the V1 run prefix (§2.2.3, §4.2.2,
		//! §4.4.2): the 11-component tuple, the accepted temperatures, the staggered
		//! interphase carry (the coupling ports' increments the source authority could
		//! not admit yet, fed back into the next substep's Delta_interphase), its cell
		//! momentum carry, the radiation sync carry and the V2 bed.
		struct FireRunV2CheckpointState
		{
			std::vector<double> conservativeV2;                  // [11][cells], component-major
			std::vector<double> temperatureK;                    // per cell, the accepted inversion
			FireStateProducerPrecision producerPrecision=FireStateProducerPrecision::Binary32;
			//! [11][cells] requested - applied Delta_interphase; empty = none.  Its
			//! constituent and Q0/Q1 components are <= 0 (an unadmitted withdrawal).
			std::vector<double> interphaseCarry;
			//! Per axis [cells]: (requested - admitted interphase mass) * u_c, the momentum the
			//! withheld mass keeps in the gas until the mass carry is repaid; empty = none.
			std::array<std::vector<double>,3> interphaseMomentumCarryKGPerM2S;
			std::vector<double> radSyncCarryJPerM3;              // per cell; empty = none
			FireSim::FireCharBedState bedState;                  // V2 bed (hasBottomBed)
			//! G_c^real (W/m^2) of the last accepted 6-flux sweep, the medium_state port's
			//! radiation_G (per cell; 4 sigma T_amb^4 before the first step; empty = none).
			std::vector<double> incidentRadiationWPerM2;

			bool Active() const { return !conservativeV2.empty(); }
			std::size_t CellCount() const
			{
				return conservativeV2.size()/FireManifoldV2::ComponentCount;
			}
		};

		//! What a V2 run is beyond its fire-case-v1 envelope (which binds the fuel's V1
		//! record): the V2 record, the ambient (temperature and relative humidity) and
		//! the bed configuration.  Written in every version-16 checkpoint and compared
		//! exactly on resume, so a humid run never resumes as a dry one.
		struct FireRunV2RunBinding
		{
			std::string fuelRecordIdV2;
			double ambientTemperatureK=0.0;
			double ambientRelativeHumidity=0.0;
			bool bedEnabled=false,bedIsothermalInit=false,bedOnly=false;
			double bedInitialTemperatureK=0.0,bedInitialCharKGPerM2=0.0,bedInitialWaterKGPerM2=0.0;
			double bedInitialFuelKGPerM2=0.0,bedEmissivity=0.0,bedConvectionWPerM2K=0.0;

			//! Bitwise equality (doubles compared by their bits).
			bool SameAs(const FireRunV2RunBinding& other) const;
		};

		//! The V2 section of a version-16 checkpoint payload.  The writer refuses an
		//! inactive or inconsistent state; the reader refuses anything it did not write
		//! (tag, component count, sizes, signs, finiteness, binary32 representability).
		bool WriteFireRunV2CheckpointState(CheckpointWriter& writer,
			const FireRunV2CheckpointState& state);
		bool ReadFireRunV2CheckpointState(CheckpointReader& reader,
			FireRunV2CheckpointState& state);

		//! A whole V2 checkpoint: the V1 run prefix (identity, MAC momentum and
		//! velocity, run values, statistics integrals and the accepted timeline; its
		//! 9-component `states` stay empty) plus the V2 section.
		//! Note: the run prefix includes WriteSolverFrameValues; any change of that
		//! layout must bump the V2 version (16) as it bumps the V1 versions.
		struct FireRunV2Checkpoint
		{
			MethaneRunCheckpoint run;
			FireRunV2RunBinding binding;
			FireRunV2CheckpointState v2;
		};

		//! The version-16 file: the V1 48-byte header ("RISEFIRECHKPT1", version 16,
		//! endian tag, payload length, FNV-1a), the payload, and a payload binding.
		bool SerializeFireRunV2Checkpoint(const FireRunV2Checkpoint& checkpoint,
			RISECBOR64::Bytes& file,std::string& error);
		bool SaveFireRunV2Checkpoint(const std::filesystem::path& path,
			const FireRunV2Checkpoint& checkpoint,std::string& error);
		//! Refuses every version but 16 (a V1 checkpoint names LoadMethaneRunCheckpoint),
		//! a truncated or corrupt file, and an accepted timeline or V2 section that
		//! does not match its own dimensions.  Not an EOS check: the driver's resume
		//! validates the tuple with ValidateAcceptedConservativeStateV2.
		bool LoadFireRunV2Checkpoint(const std::filesystem::path& path,
			FireRunV2Checkpoint& checkpoint,std::string& error);
		//! The header version of a fire run checkpoint file (0 with `error` if it has none).
		std::uint64_t FireRunCheckpointFileVersion(const std::filesystem::path& path,std::string& error);

		//! The step path a run takes.
		enum class FireRunManifoldPath : std::uint8_t
		{
			V1=1u,       // the byte-frozen 9-component path (Metal or CPU)
			V2CPU=2u,    // the 11-component CPU path (Phase 3a)
			V2Metal=3u   // the 11-component Metal path (Phase 3b)
		};

		//! Selects the path from the configured manifold and backend: V1 always, V2
		//! on CPU or Metal (failing closed if Metal is unavailable on the host).
		bool SelectFireRunManifoldPath(bool manifoldV2,bool cpuBackend,
			FireRunManifoldPath& path,std::string* error=nullptr);

		//! The physical fuel record of a run: the V1 record, or for manifold v2 the
		//! schema-2 record of the same fuel.  Null for an unknown fuel id.
		const FireSimulationMethaneRecord* FireRunFuelRecord(const std::string& fuelId,bool manifoldV2);

		//! A runtime V2 boundary tuple (§4.1.1): the ambient (humid along (0, Z_w)) or
		//! the injected fuel stream.
		struct FireRunStateV2
		{
			std::array<double,FireManifoldV2::ComponentCount> state{};
			double temperatureK=0.0;
			double gasDensityKGPerM3=0.0;      // sum of the six gas constituents
			double totalDensityKGPerM3=0.0;    // rho_tot: sum of all eight constituents
			double waterVapourMoleFraction=0.0;
			double saturationPressurePa=0.0;   // p_sat,l(T) (0 for a dry state)
		};

		//! rho_tot of a V2 tuple: the eight constituent densities summed in component order.
		double FireRunV2TotalDensityKGPerM3(const double* state);
		//! rho_tot of the binary32 representation of a V2 tuple (each component rounded
		//! to float, summed in double in component order): the cell density the CPU
		//! backend sees for a binary32 state, and so the force contract's ambient density.
		double FireRunV2RepresentedTotalDensityKGPerM3(const double* state);

		//! The runtime humid ambient (§4.1.1): the record's dry air at the case's
		//! ambientTemperatureK mixed isobarically with water vapour at mole fraction
		//! x_w = rh p_sat,l(T)/p0, p_sat,l the record-derived curve
		//! (LiquidWaterSaturationPressurePaV2, the one the saturation adjustment uses),
		//! i.e. moved along (0, Z_w) in ker(A_3s): Q0 = 0 and Q1 = rho_H2O exactly.  With
		//! rh = 0 every density is computed exactly as the V1 driver computes its ambient
		//! (so a V2 record with V1's dry air gives the V1 densities bit for bit).
		//! Refuses a non-V2 record, a record whose dry air already carries water, rh
		//! outside [0, 1] and x_w >= 1.
		bool BuildFireRunAmbientV2(const FireSimulationMethaneRecord& fuel,double ambientTemperatureK,
			double ambientRelativeHumidity,FireRunStateV2& ambient,std::string* error=nullptr);
		//! True when a V2 tuple at T, carrying no H2O(l), is not supersaturated by the
		//! saturation adjustment's own test (its f~(0) <= 0 fast exit, Lane A): no
		//! spurious condensation.  False with `error` otherwise.
		bool FireRunV2StateUndersaturated(const FireSimulationMethaneRecord& fuel,const double* state,
			double temperatureK,std::string* error=nullptr);
		//! The run's start ambient (shared by the driver and FireSolver's admission): the humid
		//! ambient, its binary32 representation, that tuple's inversion on [acceptedMinK,
		//! acceptedMaxK] and the undersaturation test on it.  False with `error` for any refusal.
		bool BuildFireRunRepresentedAmbientV2(const FireSimulationMethaneRecord& fuel,double ambientTemperatureK,
			double ambientRelativeHumidity,double acceptedMinK,double acceptedMaxK,FireRunStateV2& ambient,
			std::array<double,FireManifoldV2::ComponentCount>& represented,double& representedTemperatureK,
			std::string* error=nullptr);
		//! The injected fuel stream at the record's injected temperature (Z_f = 1, Z_w = 0).
		bool BuildFireRunInjectedV2(const FireSimulationMethaneRecord& fuel,FireRunStateV2& injected,
			std::string* error=nullptr);

		//! §2.2.3 two-sided gravity-wave reduced gravity on rho_tot:
		//! 9.80665 |rho_amb,tot - rho_tot| / rho_tot (0 for rho_tot <= 0).
		double FireRunV2ReducedGravity(double ambientTotalDensityKGPerM3,double totalDensityKGPerM3);

		//! True when `cell` has a pending staggered carry (interphase mass, enthalpy or
		//! momentum, or the radiation sync): it is repaid in the next substep, so it bounds
		//! that substep like an interphase-active cell (§2.2.3).
		bool FireRunV2CellHasPendingCarry(const FireRunV2CheckpointState& state,std::size_t cell);

		//! Appendix A §2.2.3 substep bound of one interphase-, bed- or saturation-active
		//! cell: the largest dt_sub with dt_sub (outflow/dx + 6 D/dx^2 + h_conv/(rho_g cp_g dx))
		//! <= 0.40, so alpha_sub = 0.50 > beta_macro = 0.45 holds.  outflowSpeedMPerS is the
		//! sum of the cell's outward face speeds; floorConvectionWPerM2K is the bed's
		//! convective coefficient on a z = 0 cell (0 elsewhere).  +infinity when every rate
		//! is zero; 0 on invalid input.  (Here rather than in FireCase, whose source the fp64
		//! mirror manifest pins.)
		double FireRunV2ActiveCellSubstepS(double cellWidthM,double outflowSpeedMPerS,
			double diffusivityM2PerS,double floorConvectionWPerM2K,double gasDensityKGPerM3,
			double gasCpJPerKGK);

		//! §2.2.3 steam frame value of a cell from its H2O(l) density Q9 [kg/m^3]:
		//! (q9 > 0) ? q9 : +0 in binary32 (the frame writer converts to g/m^3).
		float FireRunV2SteamFrameValue(double liquidWaterKGPerM3);

		//! The coupling ports' interphase increments for one substep as the V2 tuple
		//! delta [11][cells] (§2.2.3 Delta_interphase): fuel vapour on FUEL and Z_f,
		//! water vapour on H2O and Z_w (the water stream), enthalpy on H_s.  Empty when
		//! the input has no source.
		bool BuildFireRunV2InterphaseDelta(const FireSim::FireWetInterphaseInput& input,
			std::size_t cells,double timeStepS,std::vector<double>& delta,std::string* error=nullptr);
		//! Adds a carry [11][cells] (empty: none) to a substep's Delta_interphase.
		bool AddFireRunV2InterphaseCarry(const std::vector<double>& carry,std::size_t cells,
			std::vector<double>& delta,std::string* error=nullptr);
		//! The next carry: requested - applied, component by component ([11][cells]);
		//! empty when every component is zero.  A constituent or Q0/Q1 carry must lie in
		//! [requested, 0] (the authority only ever withholds part of a withdrawal).
		bool NextFireRunV2InterphaseCarry(const std::vector<double>& requested,
			const std::vector<double>& applied,std::size_t cells,std::vector<double>& carry,
			std::string* error=nullptr);

		//! Fast-mode conservation closure over an accepted-stage budget laid out for a
		//! D-component manifold with S species (§2.2.3): species rows
		//! [D - S - 1, D - 1), the energy row D - 1 and the total-mass row D; the
		//! element matrix is 4 x S.  V1 is D = 9, S = 7.
		struct FastModeConservationClosure
		{
			double massRelative=0.0,energyRelative=0.0,speciesRelative=0.0,worstElement=0.0;
			unsigned int worstSpecies=0u;
			std::array<double,4> elementRelative{};
			bool passed=false;
		};
		bool EvaluateFastModeConservationClosure(const FireProductionAcceptedStageBudget::Row* rows,
			std::size_t rowCount,std::size_t componentCount,std::size_t speciesCount,
			const std::vector<double>& elementMatrix,FastModeConservationClosure& closure,
			std::string& error);

		//! One projected-Heun CPU step of the 11-component tuple on Lane C's
		//! AttemptFireProductionProjectedHeunV2StepCPU, with Lane A's sealed source
		//! (sourceDelta, S_div, clip refunds) and the bottom bed / burner inlet.
		struct FireRunV2TransportStepRequest
		{
			const FireManifoldDescriptor* manifold=nullptr;
			const FireSimulationMethaneRecord* fuel=nullptr;     // the V2 record of the manifold
			FireProductionProjectionShape shape;
			std::array<FireProductionProjectionBoundary,6> boundary{{FireProductionProjectionPressureOpen,
				FireProductionProjectionPressureOpen,FireProductionProjectionPressureOpen,
				FireProductionProjectionPressureOpen,FireProductionProjectionWall,FireProductionProjectionPressureOpen}};
			float timeStepS=0.0f;
			double acceptedTemperatureMinK=0.0,acceptedTemperatureMaxK=0.0;
			std::vector<float> beginningConservativeValues;      // [11][cells]
			std::vector<float> beginningTemperatureK;            // per cell
			std::vector<float> sourceDelta;                      // [11][cells] from the V2 authority
			std::vector<float> divergenceTargetPerS;             // per cell
			std::array<std::vector<float>,3> beginningMomentumKGPerM2S;
			std::array<std::vector<float>,3> externalMomentumRateKGPerM2S2;
			std::array<double,FireManifoldV2::ComponentCount> ambientState{};
			float ambientTemperatureK=300.0f;
			float forceAmbientDensityKGPerM3=0.0f;               // rho_amb,tot (§2.2.3 total-mixture force)
			//! The -z inlet: the bed's packed faces or the burner (empty: a plain wall floor).
			FireProductionBottomBedV2 bottomBed;
			std::vector<float> bottomInjectionDensityKGPerM3;    // rho_inj per masked face
			float projectionTolerancePerS=0.0f;
			unsigned int workerCount=1u;
			bool useMetalBackend=false;
			bool fastMode=false;
			bool fastAdaptiveVCycles=false;
			bool captureAcceptedScalarFluxes=false;
		};
		struct FireRunV2TransportStepResult
		{
			bool accepted=false;
			bool retryable=false;                                // a retryable rejection: halve trialStep
			std::vector<float> conservativeValues;               // [11][cells]
			std::vector<float> temperatureK;                     // per cell
			std::vector<float> pressureRatio;                    // represented p/p0
			std::array<std::vector<float>,3> momentumKGPerM2S;
			std::array<std::vector<float>,3> velocityMPerS;
			FireProductionProjectedHeunV2Result step;            // Lane C's full publication (ledgers, gates)
		};
		//! Contract: true with exactly one of result.accepted / result.retryable set (a
		//! retryable rejection -- the accepted-state EOS refusing a stage candidate, a
		//! projection missing its residual band, or the FCT low state leaving its r60
		//! envelope -- halves trialStep); false is a hard refusal with `error`.
		bool FireRunV2TransportStep(const FireRunV2TransportStepRequest& request,
			FireRunV2TransportStepResult& result,std::string* error=nullptr);
		//! The FCT contract's invariant record fields of the V2 manifold: the A_3s
		//! nullspace, the enthalpy bounds, nu_H2O and the (V1, owner-pending) envelope factors.
		bool FillFireRunV2ScalarContract(const FireSimulationMethaneRecord& fuel,
			FireProductionScalarFCTV2Request& contract,std::string* error=nullptr);

		//! The invariant configuration of a V2 domain: records, grid, boundaries, ambient,
		//! case envelope and pilot masks, the burner inlet.  The production driver builds
		//! it from the fire case; the integration gates build small boxes directly.
		struct FireRunV2Domain
		{
			const FireSimulationMethaneRecord* fuel=nullptr;   // the V2 record
			const FireManifoldDescriptor* manifold=nullptr;
			PeriodicMACShape shape;
			std::size_t sideWallMinZ=0u;
			std::array<FireProductionProjectionBoundary,6> projectionBoundary{};
			std::array<FireSim::FireCondensableBoundaryKind,6> interphaseBoundary{};
			std::array<FireSim::FireSixFluxBoundaryV2,6> radiationBoundary{};
			std::array<double,6> wallEmissivity{{0.0,0.0,0.0,0.0,0.0,0.0}};
			std::array<double,6> wallTemperatureK{{0.0,0.0,0.0,0.0,0.0,0.0}};
			double acceptedTemperatureMinK=0.0,acceptedTemperatureMaxK=0.0;
			double ambientTemperatureK=0.0;
			std::array<double,FireManifoldV2::ComponentCount> ambientRepresented{};
			double ambientTotalDensityKGPerM3=0.0,ambientGasDensityKGPerM3=0.0;
			double saturationTimeScaleS=0.0;
			RISECBOR64::Bytes caseEnvelope;                     // fire-case-v1 on the V1 record
			std::vector<unsigned char> pilotCommandMask,sourceBoundaryContactMask;
			bool suppressInertPlumeHeat=false;
			bool quenchBurnerWithBed=false;
			FireProductionBottomBedV2 burnerInlet;              // empty: no burner
			std::vector<float> burnerInjectionDensityKGPerM3;
			double projectionTolerancePerS=0.0;
			bool staggeredPolicy=true;                          // false: implicit coupling (vetoes)
			const FireRunConfig* runConfig=nullptr;
			unsigned int workerCount=1u;
			bool useMetalBackend=false;
			bool fastMode=false;
			bool fastAdaptiveVCycles=false;
			bool captureAcceptedScalarFluxes=false;
			//! Test-only 6-flux replacement (empty: Lane B's solver).
			std::function<bool(const FireSim::FireSixFluxRadiationV2Input&,FireSim::FireSixFluxRadiationV2Result&,
				std::string*)> radiationSolver;
		};
		//! The host working set of one whole V2 substep at its peak (Appendix A §2.2.4),
		//! descriptor-driven byte counts: the run's state and MAC copies, the substep's
		//! controls and inputs, Lane A's authority arrays and publication, Lane B's 6-flux
		//! working arrays and the bed, and Lane C's transport step (its own certificate,
		//! FireCPUBackendWorkingSetBytesV2) with the driver's request and result copies.
		//! The authority's internals and the 6-flux are live together; the transport runs
		//! after them, beside the authority's publication.
		struct FireRunV2WorkingSet
		{
			std::uint64_t stateBytes=0u,controlBytes=0u,authorityPublicationBytes=0u;
			std::uint64_t authorityInternalBytes=0u,radiationBytes=0u,bedBytes=0u;
			std::uint64_t transportWrapperBytes=0u,transportStepBytes=0u;
			std::uint64_t totalBytes=0u;
		};
		bool FireRunV2SubstepWorkingSetBytes(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,bool bed,FireRunV2WorkingSet& workingSet);
		//! Phase 3b: whole-substep working set with the resident Metal V2 transport step
		//! (FireProductionProjectedHeunV2MetalWorkingSetBytes).
		bool FireRunV2SubstepWorkingSetBytesMetal(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,bool bed,bool hasExternalRate,
			FireRunV2WorkingSet& workingSet);
		//! Admission of a V2 run: the whole-substep working set plus the CPU backend's 2 GiB
		//! scratch reserve under FireCPUBackendHostCeilingBytes (a clear refusal otherwise).
		bool FireRunV2AdmitsSubstep(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,bool bed,std::string& reason);
		//! Phase 3b: admission of a Metal V2 run against both the host RAM ceiling (+ 2 GiB
		//! scratch) and FireProductionProjectedHeunV2MetalAdmitsWorkingSet.  When
		//! `requireDevice` is false (planner probe), a host without Metal still checks the
		//! host RAM ceiling without failing device discovery.
		bool FireRunV2AdmitsSubstepMetal(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,bool bed,bool hasExternalRate,
			bool requireDevice,std::string& reason);
		//! tau_sat = max(1 ms, 2 dt_acoustic) (§4.1.3; tau_sat,min = 1 ms, integrator default),
		//! dt_acoustic the ambient sound crossing time of one cell (gamma 1.4).
		double FireRunV2SaturationTimeScaleS(double cellWidthM,double pressurePa,double ambientGasDensityKGPerM3);
		//! One substep's controls.
		struct FireRunV2SubstepControls
		{
			double timeStepS=0.0;                               // binary32-represented
			double beginningTimeS=0.0;
			std::uint64_t attemptIdentity=1u;
			bool pilotEstablished=false;
			std::vector<double> mixingTimeS;                    // per cell
			std::vector<double> macroStepGasDensityKGPerM3;     // rho_g^n of the macro step
			const FireSim::FireWetInterphaseInput* ports=nullptr;  // coupling ports, or null
			const FireSim::FireBedDepositionInput* deposition=nullptr;
		};
		struct FireRunV2SubstepResult
		{
			FireRunV2CheckpointState next;                      // accepted tuple, T, carries, bed
			PeriodicMACField momentum,velocity;
			FireSim::FireSourceAuthorityV2Result authority;
			FireRunV2TransportStepResult transport;
			std::vector<FireSim::FireCharBedV2ColumnResult> bedColumns;   // after the host clamp
			FireProductionBottomBedV2 inlet;                    // the -z inlet the transport saw
			std::vector<float> injectionDensityKGPerM3;
			std::vector<double> requestedInterphase;            // ports + carry, [11][cells]
			bool retryable=false;                               // halve the substep and retry
		};
		//! One V2 substep (§2.2.3): Lane A's sequential cone with Lane B's 6-flux and bed,
		//! the §4.4.2 host clamp and inlet faces, Lane C's projected-Heun transport, the
		//! accepted-state EOS, the carries.  True: accepted (result.next).  False with
		//! result.retryable: a physical rejection, halve and retry; otherwise a refusal.
		bool FireRunV2Substep(const FireRunV2Domain& domain,const FireRunV2CheckpointState& state,
			const PeriodicMACField& momentum,const PeriodicMACField& velocity,
			const FireRunV2SubstepControls& controls,FireRunV2SubstepResult& result,std::string* error=nullptr);

		//! The V2 production driver (same arguments and options as RunFireMethaneDriver,
		//! which dispatches here for manifold v2).  Admits only the plain CPU production
		//! owner with the solver adapter's options (window end, rendezvous, observers,
		//! cooperative stop, general resume from a version-16 checkpoint).
		SolverFrameValues RunFireMethaneDriverV2(const unsigned int workerCount,
			const unsigned int minimumStepCount,const double targetTimeS,
			const double caseDurationS,const double caseFramesPerS,
			const double resolutionTier,const double poolDiameterM,
			const double heatReleaseRateKW,
			const FireRunPersistenceOptions& persistence);
	}
}

#endif
