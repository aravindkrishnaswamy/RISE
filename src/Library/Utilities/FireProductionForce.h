//////////////////////////////////////////////////////////////////////
//
//  FireProductionForce.h - strict-binary32 production force primitives
//
//  Declares the staggered MAC nonpressure momentum force operators
//  (Vreman LES eddy viscosity, Newtonian viscous stress divergence,
//  Boussinesq relative gravity, phase-source momentum rate, explicit
//  viscous substepping), monitored-manifold timestep/token authority,
//  and the Section 3.7 coupled projected-Heun (R0/R1/R2) step owners.
//  Backends: CPU oracle/owner (FireProductionForce.cpp), Apple Metal
//  force kernels (FireProductionForceMac.mm) & resident step owner,
//  and non-Metal fail-closed stub (FireProductionForceUnsupported.cpp).
//  Units: SI (m, s, kg/m^3, m^2/s, Pa*s, kg/(m^2*s), kg/(m^2*s^2)).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef FIRE_PRODUCTION_FORCE_H
#define FIRE_PRODUCTION_FORCE_H

#include "FireProductionProjection.h"
#include "FireProductionTransport.h"
#include "FireSimulationRecords.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace RISE
{
	//! Identity of the exact source compiled by the resident force library.
	std::string FireProductionForceMetalKernelSourceSHA256();
	//! Identity of the V2 Metal force kernel source (ForceV2Source).
	std::string FireProductionForceV2MetalKernelSourceSHA256();
	//! r271 A/B: true when the run's force context selected the opt-in compact
	//! MAC viscous stencil (RISE_FIRE_COMPACT_VISCOUS_STENCIL=1; FireRunConfig.h).
	bool FireProductionForceMetalCompactViscousStencil(const FireRunConfig& config);
	//! r271 opt-in: true when RISE_FIRE_NEAR_WALL_WALE=1, selecting FDS's WALE eddy viscosity
	//! (C_WALE 0.60) in wall-adjacent cells for momentum and scalars. Honoured only with the
	//! compact viscous stencil; the selection is fixed for the run.
	bool FireProductionForceMetalNearWallWale(const FireRunConfig& config);
	//! r271 opt-in: c_h from RISE_FIRE_HYPER_VREMAN (0 < c_h <= 1; anything else is off), a
	//! scale-selective biharmonic viscosity mu c_h dx^2 added to the compact face force and to its
	//! viscous stability bound. Honoured only with the compact viscous stencil; fixed for the run.
	float FireProductionForceMetalHyperVreman(const FireRunConfig& config);
	//! Shared bound for fail-closed step reductions.  The binary64 trajectory
	//! owner and the production manifold owner use the same rejection budget.
	constexpr unsigned int FireStepRejectionRetryCap=20u;

	//! Cell-centered velocity gradient tensor (row-major du_j/dx_i in 1/s),
	//! directional filter widths (m), and Vreman model constant c_v.
	struct FireProductionVremanInput
	{
		std::array<float,9> velocityGradientPerS;
		std::array<float,3> directionalWidthsM;
		float coefficient;

		FireProductionVremanInput() : coefficient(0.07f)
		{
			velocityGradientPerS.fill(0.0f);
			directionalWidthsM.fill(1.0f);
		}
	};

	//! Strict-binary32 transcription of the record Vreman expression. The
	//! caller supplies the coefficient obtained from the certified record.
	bool EvaluateFireProductionVremanEddyViscosity(
		const FireProductionVremanInput& input,
		float& eddyViscosityM2PerS,
		std::string* error=0 );

	//! Certified explicit viscous substepping schedule (1..8 equal fp32 substeps)
	//! guaranteeing represented dt_sub * Lambda <= 2.0 via outward rounding.
	struct FireProductionViscousSchedule
	{
		std::uint32_t substepCount;
		float substepTimeS;
		double outwardWork;
		double representedProductUpper;

		FireProductionViscousSchedule() : substepCount(0u),substepTimeS(0.0f),
			outwardWork(0.0),representedProductUpper(0.0) {}
	};

	//! Host half of the r90/r91 outward stability certificate. Both inputs are
	//! stored fp32 bytes; selection certifies the represented fp32 dt/N and
	//! rejects a required ninth substep before any physical update.
	bool SelectFireProductionViscousSchedule(
		float timeStepS,
		float outwardLambdaPerS,
		FireProductionViscousSchedule& schedule,
		std::string* error=0 );

	//! Inputs for beginning-state frozen-viscosity MAC force evaluation and
	//! explicit viscous substepping (cell densities/nu and staggered face fields).
	struct FireProductionFrozenForceRequest
	{
		//! The run's settings selecting the Metal force kernels' r271 opt-ins and
		//! fault injection; null: the defaults.
		const FireRunConfig* runConfig=nullptr;
		FireProductionProjectionShape shape;
		float timeStepS;
		float ambientDensityKGPerM3;
		float vremanCoefficient;
		std::array<float,3> gravityMPerS2;
		std::array<FireProductionProjectionBoundary,6> boundary;
		std::vector<float> cellGasDensityKGPerM3;
		std::vector<float> molecularKinematicViscosityM2PerS;
		std::array<std::vector<float>,3> faceDensityKGPerM3;
		std::array<std::vector<float>,3> beginningMomentumKGPerM2S;

		FireProductionFrozenForceRequest() : timeStepS(0.0f),ambientDensityKGPerM3(1.0f),
			vremanCoefficient(0.07f)
		{
			gravityMPerS2.fill(0.0f);
			boundary.fill(FireProductionProjectionPeriodic);
		}
	};

	//! Cell-centered eddy/effective viscosities and staggered MAC face force
	//! rates (viscous, relative buoyancy) plus one-step gravity increment.
	struct FireProductionFrozenForceResult
	{
		std::vector<float> eddyKinematicViscosityM2PerS;
		std::vector<float> effectiveDynamicViscosityPaS;
		std::array<std::vector<float>,3> beginningViscousMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> gravityMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> gravityMomentumIncrementKGPerM2S;
	};

	//! Logical peak of the CPU frozen-force comparator, including caller input,
	//! local work, and the atomically published result payload.
	bool FireProductionFrozenForceWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );

	//! Complete standalone Metal-wrapper peak: live caller/result arrays plus
	//! every MTLBuffer rounded outward to the M4 allocation quantum.
	bool FireProductionFrozenForceMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );

	bool FireProductionResidentForceMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		bool captureIntermediateStates,
		std::uint64_t& bytes );

	//! Conservative force-owned plus resident-P2 peak, including the two target
	//! buffers retained by the composed owner. Used before any Metal allocation.
	bool FireProductionResidentForceProjectionWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );

	bool FireProductionFrozenForceAdvanceWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );

	//! Complete full resident-step certificate. This query is shape/boundary
	//! only so the owner can reject the two-GiB limit before inspecting payloads.
	bool FireProductionResidentStepWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		std::uint64_t& bytes );

	//! Allocation-free structural and payload preflight shared by every frozen-
	//! force owner. It performs no physical work and publishes no partial state.
	bool ValidateFireProductionFrozenForceRequest(
		const FireProductionFrozenForceRequest& request,
		std::string* error=0 );

	//! Beginning-state, strict-binary32 force field used by the production P3
	//! comparator. Vreman and mu are frozen; viscous rates update only interior
	//! normal faces, relative gravity also owns pressure-open endpoint faces,
	//! and wall-normal endpoints remain prescribed zero.
	bool BuildFireProductionFrozenForceFieldsCPU(
		const FireProductionFrozenForceRequest& request,
		FireProductionFrozenForceResult& result,
		std::string* error=0 );

	//! Phase 2 canonical MAC-face external momentum rate: the input with every
	//! prescribed face (a wall face that is not a burner inlet, including the
	//! vented-skirt walls) set to +0 and each periodic high face equal to its low
	//! partner.  Both the CPU nonpressure RHS and the Metal owner add exactly this
	//! vector after the V1 rate (buoyancy + stress + phase source), so the two
	//! backends agree face for face.  Refuses a nonfinite rate or a wrong shape.
	bool CanonicalFireProductionExternalMomentumRate(
		const FireProductionProjectionShape& shape,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		const std::vector<unsigned char>& bottomFuelMask,
		const std::array<std::vector<float>,3>& rate,
		std::array<std::vector<float>,3>& canonical,
		std::string* error=0 );

	//! Instantaneous nonpressure momentum owner for one projected stage state.
	//! The gas-phase source is a cell rate, not a step increment.  Every
	//! published momentum quantity is consequently a rate and is independent of
	//! request.force.timeStepS; the retained time step only serves the legacy
	//! frozen-force increment returned by the shared field builder.
	struct FireProductionNonpressureMomentumRHSRequest
	{
		FireProductionFrozenForceRequest force;
		std::vector<float> cellGasPhaseSourceRateKGPerM3S;
		//! Optional x-fast bottom inlet classification. Momentum/density already
		//! carry the projected boundary velocity; this mask preserves it through
		//! the cell gather, inhomogeneous wall ghost and phase-source restriction.
		//! Empty keeps the historical homogeneous-wall stencil.
		std::vector<unsigned char> bottomFuelMask;
		//! Optional Phase 2 MAC-face external momentum rate [kg/(m^2*s^2)] from
		//! dispersed parcels / companion coupling. Empty on all dry V1 runs.
		std::array<std::vector<float>,3> externalMomentumRateKGPerM2S2;
	};

	struct FireProductionNonpressureMomentumRHSResult
	{
		std::vector<float> eddyKinematicViscosityM2PerS;
		std::vector<float> effectiveDynamicViscosityPaS;
		std::array<std::vector<float>,3> buoyancyMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> stressMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> phaseSourceMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> combinedMomentumRateKGPerM2S2;
	};

	//! Evaluate buoyancy, Vreman stress divergence, and compatible phase-source
	//! momentum at the supplied stage state without advancing momentum.
	bool EvaluateFireProductionNonpressureMomentumRHSCPU(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		std::string* error=0 );

	//! Ordered stages of the complete Section 3.7 projected-Heun owner.  These
	//! values are identity-bearing protocol ordinals, not interchangeable labels.
	enum class FireProductionProjectedHeunStage : std::uint8_t
	{
		R0=1u,
		R1=2u,
		R2=3u
	};

	struct FireProductionProjectedHeunTransportContext
	{
		FireProductionProjectedHeunStage stage;
		std::uint64_t attemptIdentity;
		std::uint64_t parentCandidateIdentity;
		std::uint64_t projectionIdentity;
		const std::vector<float>* conservativeValues;
		const std::vector<float>* temperatureK;
		const std::array<std::vector<float>,3>* projectedVelocityMPerS;

		FireProductionProjectedHeunTransportContext() :
			stage(static_cast<FireProductionProjectedHeunStage>(0u)),attemptIdentity(0u),
			parentCandidateIdentity(0u),projectionIdentity(0u),conservativeValues(0),temperatureK(0),
			projectedVelocityMPerS(0) {}
	};

	//! Stage transport publication.  The echoed protocol lineage is checked
	//! before any coefficient can enter f_N, A-hat, or the next Picard iterate.
	struct FireProductionProjectedHeunTransportCoefficients
	{
		FireProductionProjectedHeunStage stage;
		std::uint64_t attemptIdentity;
		std::uint64_t parentCandidateIdentity;
		std::uint64_t projectionIdentity;
		std::uint64_t publicationIdentity;
		std::vector<float> diffusivityM2PerS;
		std::vector<float> conductivityWPerMK;
		std::vector<float> molecularKinematicViscosityM2PerS;

		FireProductionProjectedHeunTransportCoefficients() :
			stage(static_cast<FireProductionProjectedHeunStage>(0u)),attemptIdentity(0u),
			parentCandidateIdentity(0u),projectionIdentity(0u),publicationIdentity(0u) {}
	};

	//! Identity of the exact projected state, coefficient payload, and protocol
	//! parents. A provider that replays stale bytes cannot retain a current seal.
	std::uint64_t FireProductionProjectedHeunTransportPublicationIdentity(
		const FireProductionProjectedHeunTransportContext& context,
		const FireProductionProjectedHeunTransportCoefficients& result );

	class FireProductionProjectedHeunTransportProvider
	{
	public:
		virtual ~FireProductionProjectedHeunTransportProvider() {}
		virtual bool Evaluate(
			const FireProductionProjectedHeunTransportContext& context,
			FireProductionProjectedHeunTransportCoefficients& result,
			std::string* error=0 ) const=0;
	};

	//! Raw step inputs plus invariant scalar/force contracts.  State-, velocity-,
	//! target-, classification-, coefficient-, and force-owned arrays in the
	//! template requests must be empty: the owner fills them from the immediately
	//! preceding authenticated publication.
	struct FireProductionProjectedHeunOwnerRequest
	{
		std::uint64_t attemptIdentity;
		FireProductionFrozenSourcePacketSeal source;
		RISE::RISECBOR64::Bytes caseRecordEnvelope;
		std::vector<float> beginningConservativeValues;
		std::array<std::vector<float>,3> beginningMomentumKGPerM2S;
		FireProductionScalarFCTRequest scalarContract;
		FireProductionScalarPhysicalFluxPrerequisiteRequest physicalContract;
		FireProductionFrozenForceRequest forceContract;
		float projectionTolerancePerS;
		float endpointVelocityToleranceMPerS;
		std::uint32_t maximumPicardIterations;
		//! Qualification-only Picard-map trace.  It never changes an accepted
		//! state or its owner identity; the sealed evidence artifact binds it.
		bool qualificationCaptureIterationTrace;
		//! M8b: carry interior momentum with the r264 centred gas-mass carrier, as the
		//! Metal production owner does by default (its RISE_FIRE_LIMITED_MOMENTUM_CARRIER=1
		//! is this flag false). False keeps the historical calibration-reference carrier.
		bool centeredMomentumCarrier;
		//! M8b: working-set admission limit in bytes; zero keeps the historical
		//! two-GiB calibration cap. The CPU production backend sizes it to the host.
		std::uint64_t workingSetLimitBytes;
		//! M8b: every owner projection follows the Metal resident owner's V-cycle schedule
		//! (17 with an open boundary, doubled to 64 while validation fails) instead of the
		//! standalone 16 (FireProductionProjectionRequest::cpuResidentSchedule).
		bool residentProjectionSchedule;
		//! M8c: fast mode's early V-cycle stop on the resident projection schedule
		//! (FireProductionProjectionRequest::fastAdaptiveVCycles).
		bool fastAdaptiveVCycles=false;
		//! Optional Phase 2 MAC-face external momentum rate [kg/(m^2*s^2)]. Empty on dry V1 runs.
		std::array<std::vector<float>,3> externalMomentumRateKGPerM2S2;

		FireProductionProjectedHeunOwnerRequest() : attemptIdentity(0u),
			projectionTolerancePerS(0.0f),endpointVelocityToleranceMPerS(0.0f),
			maximumPicardIterations(64u),qualificationCaptureIterationTrace(false),
			centeredMomentumCarrier(false),workingSetLimitBytes(0u),residentProjectionSchedule(false) {}
	};

	//! One evaluation of the coupled Picard map.  The fields are the actual
	//! operands consumed by that evaluation, before any terminal publication.
	//! This is qualification evidence, not a second authority surface.
	struct FireProductionProjectedHeunIterationTrace
	{
		std::uint32_t iteration;
		std::vector<float> projectionTargetPerS;
		std::vector<float> producedTargetPerS;
		std::array<std::vector<unsigned char>,6> activeClass;
		std::array<std::vector<unsigned char>,6> nextActiveClass;
		std::array<std::vector<float>,3> sharedFaceAlpha;
		std::array<std::vector<float>,3> projectedVelocityMPerS;
		//! Force-inclusive momentum consumed by this exact projection application.
		//! Qualification captures it so the projection enclosure walks the actual
		//! resident DAG instead of substituting an output-derived norm estimate.
		std::array<std::vector<float>,3> provisionalMomentumKGPerM2S;
		//! Qualification v2: producer output for the next stage, not the frozen
		//! projection input above. Present after R0/R1 Picard producers, including
		//! terminal re-projection; absent at bootstrap and throughout R2.
		std::array<std::vector<float>,3> nextCandidateMomentumKGPerM2S;
		//! R0 advection re-evaluated under this R1 candidate's shared alpha.
		//! Present only after R1 producers; never the R0-alpha advection cache.
		std::array<std::vector<float>,3> heunR0AdvectionRateKGPerM2S2;
		//! R2's sealed physical-open head; empty on R0/R1 where the projection
		//! derives its current open head from the same provisional state.
		std::array<std::vector<float>,6> sealedPressureOpenDynamicPressurePa;
		std::vector<float> transportConservativeValues;
		//! Candidate published by this Picard-map evaluation.  The qualification
		//! trace binds these bytes to acceptedCandidateIdentity so the next stage's
		//! input chord cannot be self-authored or swapped.
		std::vector<float> acceptedConservativeValues;
		std::uint64_t acceptedCandidateIdentity;
		std::vector<float> transportTemperatureK;
		std::vector<float> diffusivityM2PerS;
		std::vector<float> conductivityWPerMK;
		std::vector<float> molecularKinematicViscosityM2PerS;
		std::vector<float> gasDensityKGPerM3;
		//! Exact resident low-order and antidiffusive candidates consumed by the
		//! scalar limiter.  Qualification uses these device-produced bytes to bind
		//! the accepted-state enclosure to the actual coupled trajectory.
		std::vector<float> scalarLowFlux;
		std::vector<float> scalarFluxDelta;
		std::vector<float> physicalMassFluxKGPerM2S;
		std::vector<float> physicalEnergyFluxWPerM2;
		std::vector<float> representedPressureRatio;
		std::array<std::vector<float>,3> faceDensityKGPerM3;
		std::array<std::vector<float>,3> projectedMomentumKGPerM2S;
		//! Separately captured parents of the force-inclusive provisional
		//! momentum.  They are qualification evidence for the owner DAG: the
		//! projection input may not author its own comparison radius.
		std::array<std::vector<float>,3> advectionMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> buoyancyMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> stressMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> phaseSourceMomentumRateKGPerM2S2;
		float maximumPostProjectionResidualPerS;
		//! Metal diagnostic-only observation of the last tail increment in the
		//! target actually consumed by this projection. Not realized drain, and
		//! not a sum over Picard iterations. Empty on the CPU reference trace.
		std::vector<float> consumedTargetTailIncrementPerS;
		std::uint64_t consumedProjectionTargetIdentity;
		std::uint32_t consumedTargetCorrectionIteration;

		FireProductionProjectedHeunIterationTrace() : iteration(0u),
			acceptedCandidateIdentity(0u),
			maximumPostProjectionResidualPerS(0.0f),consumedProjectionTargetIdentity(0u),
			consumedTargetCorrectionIteration(0u) {}
	};

	struct FireProductionProjectedHeunCoupledStageResult
	{
		FireProductionProjectedHeunStage stage;
		FireProductionProjectionResult projection;
		FireProductionScalarHeunFluxStage flux;
		FireProductionScalarPhysicalFluxPrerequisiteResult endpointPhysicalFlux;
		FireProductionScalarFCTResult scalarAcceptance;
		FireProductionNonpressureMomentumRHSResult nonpressure;
		//! Exact input seal consumed by projection. `target` is the Picard-map
		//! output produced from this projection and the accepted candidate.
		FireProductionScalarProjectionTargetSeal projectionTarget;
		FireProductionScalarProjectionTargetSeal target;
		std::vector<float> picardResidualPerS;
		std::vector<FireProductionProjectedHeunIterationTrace> qualificationIterationTrace;
		std::uint64_t parentCandidateIdentity;
		std::uint64_t acceptedCandidateIdentity;
		std::uint32_t acceptedIterationCount;
		std::uint32_t activeSetCycleLength;
		std::uint32_t activeSetDifferingFaceCount;
		std::uint32_t activeSetCanonicalProjectionCount;
		float maximumActiveSetComplementarityDiscrepancyMPerS;
		float maximumLimiterClassDiscrepancy;
		bool activeSetDiscontinuousClass;
		bool limiterDiscontinuousClass;

		FireProductionProjectedHeunCoupledStageResult() :
			stage(static_cast<FireProductionProjectedHeunStage>(0u)),
			parentCandidateIdentity(0u),acceptedCandidateIdentity(0u),
			acceptedIterationCount(0u),activeSetCycleLength(0u),
			activeSetDifferingFaceCount(0u),activeSetCanonicalProjectionCount(0u),
			maximumActiveSetComplementarityDiscrepancyMPerS(0.0f),
			maximumLimiterClassDiscrepancy(0.0f),activeSetDiscontinuousClass(false),
			limiterDiscontinuousClass(false) {}
	};

	//! Complete simultaneous host live-set certificate for the staged owner.
	bool FireProductionProjectedHeunCPUOwnerWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,
		bool prescribedBottomFlux=false );

	//! r60 permits rounding-scale negative constituent rows.  Gas density is
	//! therefore the signed sum of the six represented gas rows; per-row clamps
	//! would silently change the momentum/projection operand.
	bool ComputeFireProductionGasDensityCPU(
		const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,
		std::vector<float>& gasDensityKGPerM3,
		std::string* error=0 );

	//! Complete stage outputs for one projected-Heun step: accepted Q^{n+1},
	//! projected MAC momentum/velocity, step-average pressure, EOS gates,
	//! R0/R1/R2 coupled stage records, and an opaque owner acceptance seal.
	struct FireProductionProjectedHeunOwnerResult
	{
		std::vector<float> conservativeValues;
		std::array<std::vector<float>,3> momentumKGPerM2S;
		std::array<std::vector<float>,3> velocityMPerS;
		std::vector<float> stepAveragePressurePa;
		FireProductionScalarEOSAcceptanceResult predictorEOS;
		FireProductionScalarEOSAcceptanceResult committedEOS;
		FireProductionScalarHeunFluxStage averagedFlux;
		FireProductionScalarHeunSolveResult heunSolve;
		FireProductionProjectedHeunCoupledStageResult r0,r1,r2;
		//! M8b: the Heun provisional (force-inclusive, pre-R2-projection) momentum.
		std::array<std::vector<float>,3> heunProvisionalMomentumKGPerM2S;
		std::uint64_t sourcePacketIdentity;
		bool accepted;

		FireProductionProjectedHeunOwnerResult() : sourcePacketIdentity(0u),
			accepted(false),ownerIdentity_(0u) {}

		//! Opaque acceptance seal minted only by the complete owner.  Publication
		//! payloads remain inspectable, but a client cannot re-sign mutated bytes.
		std::uint64_t OwnerIdentity() const { return ownerIdentity_; }

	private:
		std::uint64_t ownerIdentity_;
		friend class FireProductionProjectedHeunCPUOwner;
		friend bool FireProductionProjectedHeunOwnerResultMatches(
			const FireProductionProjectedHeunOwnerResult&,
			const FireProductionFrozenSourcePacketSeal& );
	};

	//! Recomputes the complete publication identity against the exact source
	//! packet expected by the current attempt. The diagnostic struct alone
	//! carries no acceptance power, and a prior attempt cannot be replayed.
	bool FireProductionProjectedHeunOwnerResultMatches(
		const FireProductionProjectedHeunOwnerResult& result,
		const FireProductionFrozenSourcePacketSeal& expectedSource );

	bool FireProductionNonpressureMomentumRHSWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );

	struct FireProductionNonpressureMomentumRHSMetalDiagnostics
	{
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		double deviceElapsedMS;

		FireProductionNonpressureMomentumRHSMetalDiagnostics() : commandCommitCount(0u),
			interstageFullGridTransferCount(0u),terminalStagingCount(0u),
			certifiedWorkingSetBytes(0u),actualMetalAllocationBytes(0u),deviceElapsedMS(0.0) {}
	};

	bool FireProductionNonpressureMomentumRHSMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );
	//! Adds the caller mask plus its separately rounded upload/private buffers.
	bool FireProductionNonpressureMomentumRHSMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes,
		bool hasBurner );

	//! Phase 3b (Appendix A §2.2.3): V2 Metal nonpressure momentum RHS working-set
	//! certificate (total-mixture inertia/buoyancy, zero phase source, optional
	//! bottom inlet mask and optional canonicalized external momentum rate).
	bool FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		const RISE::FireManifoldDescriptor& manifold,
		std::uint64_t& bytes,
		bool hasBottomInlet,
		bool hasExternalRate );

	//! Phase 3b: V2 Metal nonpressure momentum RHS comparator matching CPU V2
	//! (total-mixture density rho_tot, zero phase source, canonicalized external
	//! momentum rate).
	bool EvaluateFireProductionNonpressureMomentumRHSV2Metal(
		const FireProductionNonpressureMomentumRHSRequest& request,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error=0 );

	//! One-command Private-buffer stage evaluator.  Inputs upload before the
	//! first kernel and the six published rate/diagnostic fields stage only after
	//! every dependent kernel, so no full-grid host transfer can occur between
	//! setup, Vreman stress, face force, and phase-source composition.
	bool EvaluateFireProductionNonpressureMomentumRHSMetal(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error=0 );

	//! Qualification-only terminal velocity copies plus a diagnostic stress
	//! clone. Not used by the resident production owner. Additional device
	//! allocation is separate from the ordinary comparator working-set
	//! diagnostic; certificate, private outputs, staging and host trace copies
	//! together remain under its two-GiB resource cap.
	struct FireProductionForceVelocityTrace
	{
		std::vector<float> packedFaceVelocityMPerS;
		std::vector<float> componentMajorCellVelocityMPerS;
		//! Diagnostic clone of build_stress: 23 component-major planes:
		//! gradient[9], alphaSquared, beta[9], raw minors, quotient, root, eddy.
		//! Admitted only when its eddy plane bit-matches the original kernel.
		std::vector<float> stressArithmetic;
		//! Same inputs/source with precise functions but contraction enabled;
		//! diagnostic alternative only, never replaces resident output.
		std::vector<float> preciseStressArithmetic;
		//! Historical fast-functions/contraction-enabled mutation control.
		std::vector<float> legacyStressArithmetic;
		std::uint64_t additionalMetalAllocationBytes=0u;
	};
	bool EvaluateFireProductionNonpressureMomentumRHSMetalWithVelocityTrace(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		FireProductionForceVelocityTrace& trace,
		std::string* error=0 );

	//! Live Metal counterpart of the complete r190 projected-Heun owner.  The
	//! target-lineage request supplies the canonical device bootstrap operands;
	//! beginning momentum is the sole additional full-grid step input.  The
	//! qualification switches are RED-only and cannot select an alternate live
	//! algorithm.
	//! Fixed-size observation before constructing the owner. Layout/capacity and
	//! actual process/device telemetry only: no source authentication, complete
	//! owner admission, copied-source allocation bound or observer qualification.
	struct FireProductionPreconstructionResourceSample
	{
		std::array<std::uint64_t,11> sourceSize{},sourceCapacity{};
		std::uint64_t cells=0u,sourceElementBytes=0u,sourceVectorCapacityBytes=0u;
		std::uint64_t currentRSSBytes=0u,physicalFootprintBytes=0u,compressedBytes=0u;
		std::uint64_t processPeakRSSBytes=0u,deviceAllocatedBytes=0u;
		std::uint64_t deviceWorkingSetLimitBytes=0u,deviceMaxBufferLengthBytes=0u;
		bool sourceLayoutKnown=false,hostTelemetryKnown=false,peakTelemetryKnown=false;
		bool deviceTelemetryKnown=false;
	};
	//! Does not call owner/context factories or create field buffers. Device
	//! discovery may initialize driver resources; telemetry samples follow it.
	bool CaptureFireProductionPreconstructionResources(
		const FireProductionFrozenSourcePacketSeal& source,
		FireProductionPreconstructionResourceSample& sample );

	struct FireProductionProjectedHeunMetalOwnerRequest
	{
		//! The run's settings (kernel opt-ins, diagnostics, fast mode); null: the
		//! defaults.  Not part of the owner identity.
		const FireRunConfig* runConfig=nullptr;
		FireProductionResidentTargetLineageComparatorRequest lineage;
		std::array<std::vector<float>,3> beginningMomentumKGPerM2S;
		float ambientDensityKGPerM3;
		float vremanCoefficient;
		std::array<float,3> gravityMPerS2;
		float projectionTolerancePerS;
		float endpointVelocityToleranceMPerS;
		std::uint32_t maximumPicardIterations;
		bool qualificationStaleCandidate;
		bool qualificationOutOfOrderStage;
		bool qualificationForgedLineage;
		bool qualificationCallbackMutation;
		bool qualificationAtomicPublicationFailure;
		bool qualificationInjectInterstageTransfer;
		bool qualificationDivergentManifoldPolicy;
		bool qualificationStaleTargetPublication;
		bool qualificationUnverifiedPrivateLineageBuffer;
		//! Active-set and limiter control-flow REDs.  A value 1, 2, or 3 forces
		//! the r190 two-class cycle at R0, R1, or R2 respectively; zero is live.
		std::uint32_t qualificationForcedActiveCycleStage;
		bool qualificationDisableCanonicalCycle;
		bool qualificationForceLimiterDiscontinuity;
		bool qualificationDisableLimiterCertification;
		//! RED-only owner mutations.  The first restores the rejected 3/4--1/4
		//! tableau; the second restores the rejected mixed-alpha R0 cache.
		bool qualificationThreeQuarterHeunWeighting;
		bool qualificationReuseR0LimiterAlpha;
		//! Substitutes R1's high candidate for the sealed R0 donor input to the
		//! resident Heun average.  The numerical gate must reject the valid-looking
		//! but semantically wrong parent trajectory.
		bool qualificationWrongAveragedFluxParent;
		//! Restores the rejected R2 schedule defect: physical flux consumes the
		//! sealed projection-input class instead of the force-inclusive
		//! projection's immediately derived endpoint class.
		bool qualificationR2SealedClassPhysicalFlux;
		//! Replaces the class buffer after its device identity was issued.  The
		//! physical-flux authority must refuse it before any publication.
		bool qualificationUnverifiedEndpointClassBuffer;
		//! Read-only terminal capture of accepted R1 scalar flux operands.
		//! Does not alter the native publication or enable qualification controls.
		bool captureAcceptedBudgetFlux=false;
		bool qualificationCaptureIterationTrace;
		//! Qualification selects the production sealing placement while retaining
		//! the full owner RED/trace surface. The live entry chooses it internally.
		bool qualificationProductionStageTokens=false;
		//! Observation/refusal control before constructor; production refuses it.
		bool qualificationPreconstructionResourceProbe=false;
		std::uint64_t qualificationPreconstructionSourceElementLimitBytes=0u;
		//! Zero uses the certified cap.  A nonzero smaller cap proves that the
		//! complete-owner working set is refused before Metal work begins.
		std::uint64_t qualificationWorkingSetLimitBytes;
		//! Optional Phase 2 MAC-face external momentum rate [kg/(m^2*s^2)]. Empty on dry V1 runs.
		std::array<std::vector<float>,3> externalMomentumRateKGPerM2S2;

		FireProductionProjectedHeunMetalOwnerRequest() : ambientDensityKGPerM3(1.0f),
			vremanCoefficient(0.07f),projectionTolerancePerS(0.0f),
			endpointVelocityToleranceMPerS(0.0f),maximumPicardIterations(64u),
			qualificationStaleCandidate(false),qualificationOutOfOrderStage(false),
			qualificationForgedLineage(false),qualificationCallbackMutation(false),
			qualificationAtomicPublicationFailure(false),
			qualificationInjectInterstageTransfer(false),
			qualificationDivergentManifoldPolicy(false),
			qualificationStaleTargetPublication(false),
			qualificationUnverifiedPrivateLineageBuffer(false),
			qualificationForcedActiveCycleStage(0u),
			qualificationDisableCanonicalCycle(false),
			qualificationForceLimiterDiscontinuity(false),
			qualificationDisableLimiterCertification(false),
			qualificationThreeQuarterHeunWeighting(false),
			qualificationReuseR0LimiterAlpha(false),
			qualificationWrongAveragedFluxParent(false),
			qualificationR2SealedClassPhysicalFlux(false),
			qualificationUnverifiedEndpointClassBuffer(false),
			qualificationCaptureIterationTrace(false),
			qualificationWorkingSetLimitBytes(0u)
		{ gravityMPerS2.fill(0.0f); }
	};

	struct FireProductionProjectedHeunMetalOwnerResult
	{
		FireProductionPreconstructionResourceSample preconstructionResources;
		//! Explicit namespaces: stage tokens are not standalone payload digests.
		std::string intermediateSealFormat="legacy-resident-fnv64";
		std::uint32_t intermediateDigestVersion=1u;
		std::string payloadDigestFormat="rise-payload-sha256-merkle";
		std::uint32_t payloadDigestVersion=2u;
		std::string qualifiedKernelSetSHA256;
		std::string inputPayloadRootSHA256;
		std::string publicationPayloadRootSHA256;
		std::uint64_t publicationPayloadBytes=0u;
		std::vector<float> conservativeValues;
		std::array<std::vector<float>,3> momentumKGPerM2S;
		std::array<std::vector<float>,3> velocityMPerS;
		std::array<std::vector<float>,3> provisionalMomentumKGPerM2S;
		std::array<std::vector<float>,3> heunAdvectionMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> heunBuoyancyMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> heunStressMomentumRateKGPerM2S2;
		std::array<std::vector<float>,3> heunPhaseSourceMomentumRateKGPerM2S2;
		std::vector<float> acceptedFaceAlpha;
		//! v1 bytes: input root[32], native publication root[32], R1 candidate
		//! uint64, then 9*allFaces binary32 low flux and 9*allFaces delta.
		//! Then eight packed face rates: R0-under-R1-alpha/R1 advection
		//! divergence, R0/R1 buoyancy, stress, phase source (in that order).
		//! The separate Merkle root seals these bytes; native alpha is root-bound.
		std::vector<unsigned char> acceptedBudgetPayload;
		std::vector<unsigned char> acceptedBudgetNativePublication;
		std::string acceptedBudgetPayloadRootSHA256;
		//! Extra terminal observation packet, separate from native publication staging.
		std::uint32_t acceptedBudgetStagingCount=0u;
		std::vector<float> heunEddyKinematicViscosityM2PerS;
		FireProductionProjectionResult projection;
		std::vector<float> temperatureK;
		std::vector<float> representedPressureRatio;
		std::vector<float> absoluteEOSDeviation;
		std::array<std::vector<float>,3> projectionTargetPerS;
		std::array<std::vector<float>,3> acceptedTargetPerS;
		std::array<std::vector<float>,3> picardResidualPerS;
		std::array<std::vector<FireProductionProjectedHeunIterationTrace>,3>
			qualificationIterationTrace;
		std::array<std::uint32_t,3> projectionTargetCorrectionIteration;
		std::array<std::uint32_t,3> acceptedTargetCorrectionIteration;
		std::array<std::uint32_t,3> acceptedPicardIterations;
		std::array<std::uint32_t,3> activeSetCycleLength;
		std::array<std::uint32_t,3> activeSetCanonicalProjectionCount;
		std::array<bool,3> activeSetDiscontinuousClass;
		std::array<bool,3> limiterDiscontinuousClass;
		std::array<std::uint64_t,3> projectionPublicationIdentity;
		std::array<std::uint64_t,3> transportPublicationIdentity;
		std::array<std::uint64_t,3> physicalFluxPublicationIdentity;
		std::array<std::uint64_t,3> candidatePublicationIdentity;
		std::array<std::uint64_t,3> EOSPublicationIdentity;
		std::array<std::uint64_t,3> frozenSourcePublicationIdentity;
		std::array<std::uint64_t,3> targetPublicationIdentity;
		std::uint64_t ownerPublicationIdentity;
		std::uint32_t commandCommitCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint32_t qualificationTraceStagingCount;
		std::uint32_t residentProjectionInvocationCount;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		double deviceElapsedMS;
		double wallElapsedMS;
		double residentProjectionDeviceElapsedMS;
		double residentNonprojectionDeviceElapsedMS;
		float maximumCommutingResidualKGPerM3;
		float commutingIdentityScaleKGPerM3;
		float commutingIdentityBoundKGPerM3;
		bool commutingIdentityPassed;
		bool accepted;

		FireProductionProjectedHeunMetalOwnerResult() : ownerPublicationIdentity(0u),
			commandCommitCount(0u),interstageFullGridTransferCount(0u),
			terminalStagingCount(0u),qualificationTraceStagingCount(0u),
			residentProjectionInvocationCount(0u),
			certifiedWorkingSetBytes(0u),actualMetalAllocationBytes(0u),
			deviceElapsedMS(0.0),wallElapsedMS(0.0),residentProjectionDeviceElapsedMS(0.0),
			residentNonprojectionDeviceElapsedMS(0.0),maximumCommutingResidualKGPerM3(0.0f),
			commutingIdentityScaleKGPerM3(0.0f),commutingIdentityBoundKGPerM3(0.0f),
			commutingIdentityPassed(false),accepted(false)
		{
			acceptedPicardIterations.fill(0u);projectionPublicationIdentity.fill(0u);
			projectionTargetCorrectionIteration.fill(0u);
			acceptedTargetCorrectionIteration.fill(0u);
			activeSetCycleLength.fill(0u);activeSetCanonicalProjectionCount.fill(0u);
			activeSetDiscontinuousClass.fill(false);limiterDiscontinuousClass.fill(false);
			transportPublicationIdentity.fill(0u);physicalFluxPublicationIdentity.fill(0u);
			candidatePublicationIdentity.fill(0u);EOSPublicationIdentity.fill(0u);
			frozenSourcePublicationIdentity.fill(0u);targetPublicationIdentity.fill(0u);
		}
	};

	bool FireProductionProjectedHeunMetalOwnerWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,bool prescribedBottomFlux=false,bool captureAcceptedBudgetFlux=false );

	//! Qualification observer only: production peak plus one bounded trace staging packet.
	bool FireProductionProjectedHeunMetalObserverWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,bool prescribedBottomFlux=false,bool captureAcceptedBudgetFlux=false );

	//! Allocation-free query of the same default Metal device used by the owner.
	//! Unsupported/discovery/zero-limit failures return false with bytes reset.
	bool FireProductionProjectedHeunMetalDeviceWorkingSetLimitBytes(
		std::uint64_t& bytes,std::string* error=0 );

	bool AttemptFireProductionProjectedHeunMetalOwner(
		const FireProductionProjectedHeunMetalOwnerRequest& request,
		FireProductionProjectedHeunMetalOwnerResult& result,
		std::string* error=0 );

	//! Standalone Metal comparison wrapper for the same beginning-state frozen
	//! fields. Platforms without Metal fail honestly; no CPU fallback is hidden
	//! behind this entry point. The later resident P3 seam reuses these kernels.
	bool BuildFireProductionFrozenForceFieldsMetal(
		const FireProductionFrozenForceRequest& request,
		FireProductionFrozenForceResult& result,
		double& deviceElapsedMS,
		std::string* error=0 );

	struct FireProductionFrozenForceAdvanceResult
	{
		FireProductionFrozenForceResult frozenFields;
		FireProductionViscousSchedule schedule;
		std::array<std::vector<float>,3> momentumKGPerM2S;
		std::array<std::uint64_t,8> intermediateMomentumByteDigests;
		std::uint32_t intermediateMomentumDigestCount;
		std::uint32_t executedViscousSubstepCount;

		FireProductionFrozenForceAdvanceResult() :
			intermediateMomentumDigestCount(0u),executedViscousSubstepCount(0u)
		{
			intermediateMomentumByteDigests.fill(0u);
		}
	};

	//! Strict-binary32 force comparator after the resident preflight has supplied
	//! its outward Lambda scalar. mu_eff and face density stay frozen through all
	//! viscous substeps; relative gravity is added exactly once afterward.
	bool AdvanceFireProductionFrozenForceCPU(
		const FireProductionFrozenForceRequest& request,
		float outwardLambdaPerS,
		FireProductionFrozenForceAdvanceResult& result,
		std::string* error=0 );

	struct FireProductionResidentForceDiagnostics
	{
		float outwardLambdaPerS;
		std::uint32_t scalarDiagnosticTransferCount;
		std::uint32_t substepLoopDeviceToHostTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint32_t commandCommitCount;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		double preflightDeviceElapsedMS;
		double advanceDeviceElapsedMS;
		double deviceStartTimeS;
		double deviceEndTimeS;

		FireProductionResidentForceDiagnostics() : outwardLambdaPerS(0.0f),
			scalarDiagnosticTransferCount(0u),substepLoopDeviceToHostTransferCount(0u),
			terminalStagingCount(0u),commandCommitCount(0u),certifiedWorkingSetBytes(0u),
			actualMetalAllocationBytes(0u),preflightDeviceElapsedMS(0.0),
			advanceDeviceElapsedMS(0.0),deviceStartTimeS(0.0),deviceEndTimeS(0.0) {}
	};

	//! Standalone oracle wrapper around the resident force sequence. Full-grid
	//! resources remain Private through every viscous substep and the gravity
	//! update. Optional Private snapshots stage only after command completion.
	bool AdvanceFireProductionFrozenForceMetal(
		const FireProductionFrozenForceRequest& request,
		bool captureIntermediateStates,
		FireProductionFrozenForceAdvanceResult& result,
		FireProductionResidentForceDiagnostics& diagnostics,
		std::string* error=0 );

	//! Oracle wrapper for the no-staging resident-state branch. It performs one
	//! terminal momentum tap after the resident call and leaves the force
	//! diagnostics' terminal-staging count at zero for that measured interval.
	bool AdvanceFireProductionFrozenForceMetalResidentStateComparator(
		const FireProductionFrozenForceRequest& request,
		FireProductionFrozenForceAdvanceResult& result,
		FireProductionResidentForceDiagnostics& diagnostics,
		std::string* error=0 );

#if defined(__OBJC__) && defined(__APPLE__)
	struct FireProductionMetalNonpressureMomentumRHSResidentInput
	{
		//! The run's settings selecting the force kernels; null: the defaults.
		const FireRunConfig* runConfig=nullptr;
		FireProductionProjectionShape shape;
		float ambientDensityKGPerM3;
		float vremanCoefficient;
		std::array<float,3> gravityMPerS2;
		std::array<FireProductionProjectionBoundary,6> boundary;
		id<MTLCommandBuffer> commandBuffer;
		id<MTLBuffer> cellGasDensityKGPerM3;
		id<MTLBuffer> molecularKinematicViscosityM2PerS;
		id<MTLBuffer> cellGasPhaseSourceRateKGPerM3S;
		id<MTLBuffer> packedFaceDensityKGPerM3;
		id<MTLBuffer> packedMomentumKGPerM2S;
		//! Optional immutable, private x-fast bottom classification, admitted by
		//! the caller's existing case-input lineage. No interstage upload occurs.
		id<MTLBuffer> bottomFuelMask;

		FireProductionMetalNonpressureMomentumRHSResidentInput() :
			ambientDensityKGPerM3(1.0f),vremanCoefficient(0.07f),commandBuffer(nil),
			cellGasDensityKGPerM3(nil),molecularKinematicViscosityM2PerS(nil),
			cellGasPhaseSourceRateKGPerM3S(nil),packedFaceDensityKGPerM3(nil),
			packedMomentumKGPerM2S(nil),bottomFuelMask(nil)
		{
			gravityMPerS2.fill(0.0f);boundary.fill(FireProductionProjectionPeriodic);
		}
	};

	struct FireProductionMetalNonpressureMomentumRHSResidentResult
	{
		id<MTLBuffer> eddyKinematicViscosityM2PerS;
		id<MTLBuffer> effectiveDynamicViscosityPaS;
		id<MTLBuffer> buoyancyMomentumRateKGPerM2S2;
		id<MTLBuffer> stressMomentumRateKGPerM2S2;
		id<MTLBuffer> phaseSourceMomentumRateKGPerM2S2;
		id<MTLBuffer> combinedMomentumRateKGPerM2S2;
		// Command-lifetime owners for the intermediates consumed by the rates.
		id<MTLBuffer> faceVelocityMPerS;
		id<MTLBuffer> cellVelocityMPerS;
		id<MTLBuffer> stressTensorPa;
		id<MTLBuffer> parameterBuffer;
		std::uint64_t privateAllocationBytes;

		FireProductionMetalNonpressureMomentumRHSResidentResult() :
			eddyKinematicViscosityM2PerS(nil),effectiveDynamicViscosityPaS(nil),
			buoyancyMomentumRateKGPerM2S2(nil),stressMomentumRateKGPerM2S2(nil),
			phaseSourceMomentumRateKGPerM2S2(nil),combinedMomentumRateKGPerM2S2(nil),
			faceVelocityMPerS(nil),cellVelocityMPerS(nil),stressTensorPa(nil),
			parameterBuffer(nil),
			privateAllocationBytes(0u) {}
	};

	//! Encode the complete stage RHS into a caller-owned command buffer.  Every
	//! input and output is Private; this call neither commits nor stages.
	bool EvaluateFireProductionNonpressureMomentumRHSMetalResident(
		const FireProductionMetalNonpressureMomentumRHSResidentInput& input,
		FireProductionMetalNonpressureMomentumRHSResidentResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error=0 );

	//! Phase 3b: V2 resident nonpressure momentum RHS inputs (total-mixture
	//! rho_tot inertia & buoyancy, zero phase source, optional bottom inlet mask,
	//! optional pre-canonicalized packed external momentum rate).
	struct FireProductionMetalNonpressureMomentumRHSV2ResidentInput
	{
		FireProductionProjectionShape shape;
		float ambientDensityKGPerM3;
		float vremanCoefficient;
		std::array<float,3> gravityMPerS2;
		std::array<FireProductionProjectionBoundary,6> boundary;
		id<MTLCommandBuffer> commandBuffer;
		id<MTLBuffer> cellTotalDensityKGPerM3;
		id<MTLBuffer> molecularKinematicViscosityM2PerS;
		id<MTLBuffer> packedFaceTotalDensityKGPerM3;
		id<MTLBuffer> packedMomentumKGPerM2S;
		id<MTLBuffer> bottomInletMask;
		//! Optional Private packed-face external momentum rate already canonicalized
		//! via CanonicalFireProductionExternalMomentumRate; nil if absent.
		id<MTLBuffer> packedExternalMomentumRateKGPerM2S2;

		FireProductionMetalNonpressureMomentumRHSV2ResidentInput() :
			ambientDensityKGPerM3(1.0f),vremanCoefficient(0.07f),commandBuffer(nil),
			cellTotalDensityKGPerM3(nil),molecularKinematicViscosityM2PerS(nil),
			packedFaceTotalDensityKGPerM3(nil),packedMomentumKGPerM2S(nil),
			bottomInletMask(nil),packedExternalMomentumRateKGPerM2S2(nil)
		{
			gravityMPerS2.fill(0.0f);boundary.fill(FireProductionProjectionPeriodic);
		}
	};

	struct FireProductionMetalNonpressureMomentumRHSV2ResidentResult
	{
		id<MTLBuffer> eddyKinematicViscosityM2PerS;
		id<MTLBuffer> effectiveDynamicViscosityPaS;
		id<MTLBuffer> buoyancyMomentumRateKGPerM2S2;
		id<MTLBuffer> stressMomentumRateKGPerM2S2;
		id<MTLBuffer> combinedMomentumRateKGPerM2S2;
		id<MTLBuffer> faceVelocityMPerS;
		id<MTLBuffer> cellVelocityMPerS;
		id<MTLBuffer> stressTensorPa;
		id<MTLBuffer> parameterBuffer;
		std::uint64_t privateAllocationBytes;

		FireProductionMetalNonpressureMomentumRHSV2ResidentResult() :
			eddyKinematicViscosityM2PerS(nil),effectiveDynamicViscosityPaS(nil),
			buoyancyMomentumRateKGPerM2S2(nil),stressMomentumRateKGPerM2S2(nil),
			combinedMomentumRateKGPerM2S2(nil),faceVelocityMPerS(nil),
			cellVelocityMPerS(nil),stressTensorPa(nil),parameterBuffer(nil),
			privateAllocationBytes(0u) {}
	};

	//! Encode the V2 nonpressure momentum RHS into a caller-owned command buffer.
	bool EvaluateFireProductionNonpressureMomentumRHSV2MetalResident(
		const FireProductionMetalNonpressureMomentumRHSV2ResidentInput& input,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionMetalNonpressureMomentumRHSV2ResidentResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error=0 );

	struct FireProductionMetalFrozenForceResidentState
	{
		id<MTLBuffer> cellGasDensityKGPerM3;
		id<MTLBuffer> packedFaceDensityKGPerM3;
		id<MTLBuffer> packedMomentumKGPerM2S;
		std::array<std::size_t,3> faceByteOffset;
		FireProductionViscousSchedule schedule;
		FireProductionResidentForceDiagnostics diagnostics;

		FireProductionMetalFrozenForceResidentState() : cellGasDensityKGPerM3(nil),
			packedFaceDensityKGPerM3(nil),packedMomentumKGPerM2S(nil)
		{
			faceByteOffset.fill(0u);
		}
	};

	//! Internal full-grid Private state seam. It executes preflight, every
	//! selected viscous substep, and gravity, then returns the still-resident
	//! density/momentum owners without terminal staging or projection.
	bool AdvanceFireProductionFrozenForceMetalResidentState(
		const FireProductionFrozenForceRequest& request,
		FireProductionMetalFrozenForceResidentState& state,
		std::string* error=0 );
#endif

	struct FireProductionResidentForceProjectionResult
	{
		FireProductionViscousSchedule forceSchedule;
		FireProductionProjectionResult projection;
		FireProductionResidentForceDiagnostics forceDiagnostics;
		std::uint32_t forceToProjectionDeviceToHostTransferCount;
		std::uint32_t residentProjectionInvocationCount;
		std::uint64_t combinedCertifiedWorkingSetBytes;
		std::uint64_t combinedActualMetalAllocationBytes;

		FireProductionResidentForceProjectionResult() :
			forceToProjectionDeviceToHostTransferCount(0u),residentProjectionInvocationCount(0u),
			combinedCertifiedWorkingSetBytes(0u),combinedActualMetalAllocationBytes(0u) {}
	};

	//! Resident production seam: frozen force substeps, gravity, and exactly one
	//! P2 projection without a full-grid host transfer between the operators.
	bool AdvanceFireProductionForceProjectionMetal(
		const FireProductionFrozenForceRequest& forceRequest,
		const std::vector<float>& divergenceTargetPerS,
		FireProductionResidentForceProjectionResult& result,
		std::string* error=0 );

	struct FireProductionResidentStepRequest
	{
		//! The run's settings (kernel opt-ins, probes, diagnostics, fast mode);
		//! null: the defaults.  Not part of the request identity.
		const FireRunConfig* runConfig=nullptr;
		FireProductionFrozenForceRequest force;
		FireProductionCellPalindromeRequest cellTransport;
		FireProductionDualMomentumRequest dualTransport;
		std::vector<float> cellSourceIncrement;
		std::array<std::vector<float>,3> momentumSourceIncrement;
		std::vector<float> divergenceTargetPerS;
		std::vector<float> restorationDivergenceTargetPerS;
		std::vector<double> beginningManifoldDeviationPerCell;
		std::uint32_t physicalOpenProjectionVCycleCount;
		bool monitorManifoldDiagnostics;
		bool enforceManifoldPlateau;
		bool restoreManifoldOutliers;

		FireProductionResidentStepRequest() : physicalOpenProjectionVCycleCount(17u),
			monitorManifoldDiagnostics(true),enforceManifoldPlateau(false),
			restoreManifoldOutliers(true) {}
	};

	//! Stability-class boundary for monitored production.  The ordinary policy
	//! leaves the bulk manifold untouched, drains only the tail beyond 2^-4,
	//! and atomically refuses a beginning state beyond the 2^-2 dynamics bound.
	struct FireProductionManifoldTailTarget
	{
		std::vector<float> divergenceTargetPerS;
		std::uint32_t outlierCellCount;
		double excessSum;
		double drainedVolumeM3;
		double maximumTargetMagnitudePerS;

		FireProductionManifoldTailTarget() : outlierCellCount(0u),excessSum(0.0),
			drainedVolumeM3(0.0),maximumTargetMagnitudePerS(0.0) {}
	};
	bool DeriveFireProductionManifoldTailTarget(
		const std::vector<double>& beginningDeviationPerCell,
		double representedTimeStepS,double cellWidthM,
		FireProductionManifoldTailTarget&,std::string* error=0,
		double engagementThreshold=0x1p-4 );

	class FireProductionAcceptedManifoldObservation;
	struct FireProductionAcceptedCheckpointStateView
	{
		FireProductionProjectionShape shape;
		const std::vector<float>* conservativeValues;
		const std::array<std::vector<float>,3>* momentum;
		const std::array<std::vector<float>,3>* velocity;

		FireProductionAcceptedCheckpointStateView() : conservativeValues(0),momentum(0),velocity(0) {}
	};
	struct FireProductionAcceptedCheckpointLifecycleView
	{
		double simulationTimeS,previousStepS,lastAcceptedStepS;
		std::uint64_t acceptedSteps;
		bool productionState;
		const std::vector<double>* acceptedTimeStepHistoryS;

		FireProductionAcceptedCheckpointLifecycleView() : simulationTimeS(0.0),previousStepS(0.0),
			lastAcceptedStepS(0.0),acceptedSteps(0u),productionState(false),
			acceptedTimeStepHistoryS(0) {}
	};
	class FireProductionCheckpointManifoldAccess final
	{
	public:
		//! Reopens and independently validates the complete v12 checkpoint
		//! payload before restoring its trailing manifold record.  There is no
		//! public raw-tuple restoration seam.
		static bool RestoreValidatedCheckpointFile(
			const std::string&,std::uint64_t,std::uint64_t,std::uint64_t,
			const FireProductionAcceptedCheckpointStateView&,
			const FireProductionAcceptedCheckpointLifecycleView&,
			FireProductionAcceptedManifoldObservation&,std::string* );
	private:
		FireProductionCheckpointManifoldAccess()=delete;
	};
	struct FireProductionStableTimeStep;
	struct FireProductionResidentStepResult;

	//! Sealed single-step manifold observation (dt, max generation, drain
	//! fraction, payload digests) carried across accepted steps and checkpoints.
	class FireProductionAcceptedManifoldObservation
	{
	public:
		FireProductionAcceptedManifoldObservation() : available_(false),timeStepS_(0.0),
			maximumGeneration_(0.0),restorationDrainFraction_(0.0),
			residentPayloadDigest_(0u),acceptedStateDigest_(0u),acceptedStateDigestVersion_(0u),
			bindsResidentPayload_(false),fastMode_(false) {}
		bool Available() const { return available_; }
		double TimeStepS() const { return timeStepS_; }
		double MaximumGeneration() const { return maximumGeneration_; }
		double RestorationDrainFraction() const { return restorationDrainFraction_; }
		std::uint64_t SerializedAcceptedStateDigest() const { return acceptedStateDigest_; }
		bool MatchesAcceptedResidentPayload(const FireProductionResidentStepResult&) const;
		bool MatchesAcceptedStatePayload(const FireProductionProjectionShape&,
			const std::vector<float>&,const std::array<std::vector<float>,3>&,
			const std::array<std::vector<float>,3>&) const;

	private:
		void Clear() { available_=false;timeStepS_=0.0;maximumGeneration_=0.0;
			restorationDrainFraction_=0.0;residentPayloadDigest_=0u;
			acceptedStateDigest_=0u;acceptedStateDigestVersion_=0u;bindsResidentPayload_=false;
			fastMode_=false; }
		bool available_;
		double timeStepS_;
		double maximumGeneration_;
		double restorationDrainFraction_;
		std::uint64_t residentPayloadDigest_;
		std::uint64_t acceptedStateDigest_;
		unsigned int acceptedStateDigestVersion_;
		bool bindsResidentPayload_;
		//! Published by a fast-mode step: bound by lineage, not the resident-payload digest.
		bool fastMode_;
		friend class FireProductionCheckpointManifoldAccess;
		friend bool SelectFireProductionStableTimeStep(
			double,double,double,double,double,
			const FireProductionAcceptedCheckpointStateView&,
			const FireProductionAcceptedManifoldObservation&,
			FireProductionStableTimeStep&,std::string* );
		friend bool PublishFireProductionAcceptedManifoldObservation(
			double,FireProductionResidentStepResult&,
			FireProductionAcceptedManifoldObservation&,std::string* );
	};

	struct FireProductionStableTimeStep
	{
		double seconds;
		const char* activeLimit;

		FireProductionStableTimeStep() : seconds(0.0),activeLimit(0) {}
	};
	//! Pure r143 predictor arithmetic for diagnostics and the authority-bearing
	//! selector.  It does not confer accepted-observation authority.
	bool DeriveFireProductionManifoldTimeStep(
		double previousStepS,double maximumGeneration,double restorationDrainFraction,
		double& timeStepS,std::string* error=0 );
	//! Predictive production-campaign handoff.  The first Binary32 step uses the
	//! sealed audit observation directly; later steps use the accepted-step
	//! drain-aware predictor above.
	bool DeriveFireProductionInitialManifoldTimeStep(
		double auditTimeStepS,double auditMaximumGeneration,
		double& timeStepS,std::string* error=0 );

	//! Exact scalar topology consumed by the resident predictor/fold kernels.
	//! It replaces the beginning-state target with the predictor-state target.
	bool DeriveFireProductionAdvectiveAnomalyTarget(
		double beginningDeviation,double predictedDeviation,
		double representedTimeStepS,double inheritedTargetPerS,
		double& correctedTargetPerS,std::string* error=0 );

	//! Opaque proof that the resident owner, rather than a caller rewriting the
	//! public diagnostics, accepted the policy-selected projection/admissibility
	//! gates and measured the terminal manifold distribution.
	class FireProductionAcceptedManifoldToken
	{
	public:
		FireProductionAcceptedManifoldToken() : available_(false),representedTimeStepS_(0.0),
			maximumGeneration_(0.0),maximumAcceptedDeviation_(0.0),requiredDrainFraction_(0.0),
			deliveredDrainFraction_(0.0),maximumPostResidualPerS_(0.0),
			acceptedDeviationP95_(0.0),acceptedDeviationP50_(0.0),
			physicalMaximumPreResidualPerS_(0.0f),physicalMaximumPostResidualPerS_(0.0f),
			tailRestorationApplied_(false),tailCellCount_(0u),tailExcessSum_(0.0),
			tailDrainedVolumeM3_(0.0),dynamicsBoundPassed_(false),
			payloadDigest_(0u),acceptedStateDigest_(0u),acceptedStateDigestVersion_(0u),
			generationAuthoritative_(false),plateauEnforced_(false),fastMode_(false) {}
		FireProductionAcceptedManifoldToken(const FireProductionAcceptedManifoldToken&) :
			FireProductionAcceptedManifoldToken() {}
		FireProductionAcceptedManifoldToken& operator=(
			const FireProductionAcceptedManifoldToken&) { Clear();return *this; }
		FireProductionAcceptedManifoldToken(FireProductionAcceptedManifoldToken&& other) noexcept :
			available_(other.available_),representedTimeStepS_(other.representedTimeStepS_),
			maximumGeneration_(other.maximumGeneration_),
			maximumAcceptedDeviation_(other.maximumAcceptedDeviation_),
			requiredDrainFraction_(other.requiredDrainFraction_),
			deliveredDrainFraction_(other.deliveredDrainFraction_),
			maximumPostResidualPerS_(other.maximumPostResidualPerS_),
			acceptedDeviationP95_(other.acceptedDeviationP95_),
			acceptedDeviationP50_(other.acceptedDeviationP50_),
			physicalMaximumPreResidualPerS_(other.physicalMaximumPreResidualPerS_),
			physicalMaximumPostResidualPerS_(other.physicalMaximumPostResidualPerS_),
			tailRestorationApplied_(other.tailRestorationApplied_),
			tailCellCount_(other.tailCellCount_),tailExcessSum_(other.tailExcessSum_),
			tailDrainedVolumeM3_(other.tailDrainedVolumeM3_),
			dynamicsBoundPassed_(other.dynamicsBoundPassed_),
			payloadDigest_(other.payloadDigest_),acceptedStateDigest_(other.acceptedStateDigest_),
			acceptedStateDigestVersion_(other.acceptedStateDigestVersion_),
			generationAuthoritative_(other.generationAuthoritative_),
			plateauEnforced_(other.plateauEnforced_),fastMode_(other.fastMode_),
			publicationRoot_(std::move(other.publicationRoot_)) {
			other.Clear(); }
		FireProductionAcceptedManifoldToken& operator=(
			FireProductionAcceptedManifoldToken&& other) noexcept {
			if(this!=&other){available_=other.available_;
				representedTimeStepS_=other.representedTimeStepS_;
				maximumGeneration_=other.maximumGeneration_;
				maximumAcceptedDeviation_=other.maximumAcceptedDeviation_;
				requiredDrainFraction_=other.requiredDrainFraction_;
				deliveredDrainFraction_=other.deliveredDrainFraction_;
				maximumPostResidualPerS_=other.maximumPostResidualPerS_;
				acceptedDeviationP95_=other.acceptedDeviationP95_;
				acceptedDeviationP50_=other.acceptedDeviationP50_;
				physicalMaximumPreResidualPerS_=other.physicalMaximumPreResidualPerS_;
				physicalMaximumPostResidualPerS_=other.physicalMaximumPostResidualPerS_;
				tailRestorationApplied_=other.tailRestorationApplied_;
				tailCellCount_=other.tailCellCount_;tailExcessSum_=other.tailExcessSum_;
				tailDrainedVolumeM3_=other.tailDrainedVolumeM3_;
				dynamicsBoundPassed_=other.dynamicsBoundPassed_;
				payloadDigest_=other.payloadDigest_;
				acceptedStateDigest_=other.acceptedStateDigest_;
				acceptedStateDigestVersion_=other.acceptedStateDigestVersion_;
				generationAuthoritative_=other.generationAuthoritative_;
				plateauEnforced_=other.plateauEnforced_;fastMode_=other.fastMode_;
				publicationRoot_=std::move(other.publicationRoot_);other.Clear();}
			return *this;
		}
		bool Available() const { return available_; }

	private:
		void Clear() { available_=false;representedTimeStepS_=0.0;maximumGeneration_=0.0;
			maximumAcceptedDeviation_=0.0;requiredDrainFraction_=0.0;
			deliveredDrainFraction_=0.0;maximumPostResidualPerS_=0.0;
			acceptedDeviationP95_=0.0;acceptedDeviationP50_=0.0;
			physicalMaximumPreResidualPerS_=0.0f;physicalMaximumPostResidualPerS_=0.0f;
			tailRestorationApplied_=false;tailCellCount_=0u;tailExcessSum_=0.0;
			tailDrainedVolumeM3_=0.0;dynamicsBoundPassed_=false;
			payloadDigest_=0u;acceptedStateDigest_=0u;acceptedStateDigestVersion_=0u;
			generationAuthoritative_=false;plateauEnforced_=false;fastMode_=false;publicationRoot_.clear(); }
		bool available_;
		double representedTimeStepS_;
		double maximumGeneration_;
		double maximumAcceptedDeviation_;
		double requiredDrainFraction_;
		double deliveredDrainFraction_;
		double maximumPostResidualPerS_;
		double acceptedDeviationP95_;
		double acceptedDeviationP50_;
		float physicalMaximumPreResidualPerS_;
		float physicalMaximumPostResidualPerS_;
		bool tailRestorationApplied_;
		std::uint32_t tailCellCount_;
		double tailExcessSum_;
		double tailDrainedVolumeM3_;
		bool dynamicsBoundPassed_;
		std::uint64_t payloadDigest_;
		std::uint64_t acceptedStateDigest_;
		unsigned int acceptedStateDigestVersion_;
		bool generationAuthoritative_;
		bool plateauEnforced_;
		//! Minted by a fast-mode step: the payload digests are lineage tokens and are
		//! not re-hashed (the checkpoint writer still verifies the accepted state).
		bool fastMode_;
		//! Move-only device-issued publication root; copying the token clears it.
		std::string publicationRoot_;
		friend struct FireProductionResidentStepResult;
		friend bool AdvanceFireProductionResidentStepMetal(
			const FireProductionResidentStepRequest&,
			FireProductionResidentStepResult&,
			std::string* );
		friend bool AttemptFireProductionResidentStepMetal(
			const FireProductionResidentStepRequest&,
			FireProductionResidentStepResult&,
			std::string* );
		friend bool AttemptFireProductionProjectedHeunResidentStepMetal(
			const FireProductionProjectedHeunMetalOwnerRequest&,
			FireProductionResidentStepResult&,
			FireProductionProjectedHeunMetalOwnerResult*,std::string* );
		//! M8b: the CPU production backend mints the same token (FireCPUBackend.cpp).
		friend bool AttemptFireProductionProjectedHeunResidentStepCPU(
			const FireProductionProjectedHeunMetalOwnerRequest&,
			FireProductionResidentStepResult&,
			FireProductionProjectedHeunMetalOwnerResult*,unsigned int,std::string* );
		friend bool PublishFireProductionAcceptedManifoldObservation(
			double,
			FireProductionResidentStepResult&,
			FireProductionAcceptedManifoldObservation&,
			std::string* );
	};

	//! Selects the production step from the CFL family, the 1.1 growth cap, and
	//! the r143 accepted-step manifold observation.  An unavailable observation
	//! is valid only for the first step of a run.
	bool SelectFireProductionStableTimeStep(
		double cellWidthM,
		double maximumVelocityMPerS,
		double maximumPositiveReducedGravityMPerS2,
		double maximumKinematicTransportM2PerS,
		double previousStepS,
		const FireProductionAcceptedCheckpointStateView& currentAcceptedState,
		const FireProductionAcceptedManifoldObservation& previousManifold,
		FireProductionStableTimeStep& result,
		std::string* error=0 );

	struct FireProductionResidentStepResult
	{
		std::vector<float> conservativeValues;
		FireProductionDualMomentumResult transportedDual;
		FireProductionProjectionResult physicalProjection;
		FireProductionProjectionResult projection;
		FireProductionViscousSchedule forceSchedule;
		FireProductionResidentForceDiagnostics forceDiagnostics;
		std::uint32_t cellSubmapCount;
		std::uint32_t dualSubmapCount;
		std::uint32_t sourceCommandCommitCount;
		std::uint32_t residentProjectionInvocationCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint64_t combinedCertifiedWorkingSetBytes;
		std::uint64_t combinedActualMetalAllocationBytes;
		std::uint64_t projectedHeunOwnerIdentity;
		double deviceElapsedMS;
		double deviceMakespanMS;
		float representedTimeStepS;
		double maximumManifoldGeneration;
		double maximumAcceptedManifoldDeviation;
		double acceptedManifoldDeviationP95;
		double acceptedManifoldDeviationP50;
		bool manifoldGenerationAuthoritative;
		bool manifoldTailRestorationApplied;
		std::uint32_t manifoldTailCellCount;
		double manifoldTailExcessSum;
		double manifoldTailDrainedVolumeM3;
		bool manifoldDynamicsBoundPassed;
		double maximumPredictedAdvectiveManifoldAnomaly;
		std::uint32_t manifoldMapCellCount;
		std::uint32_t manifoldScalarDeviceToHostTransferCount;
		std::uint32_t manifoldFullGridDeviceToHostTransferCount;
		std::uint32_t advectiveAnomalyClosurePassCount;
		std::array<double,3> manifoldStageGeneration;
		double requiredRestorationDrainFraction;
		double deliveredRestorationDrainFraction;
		double restorationResidualBandPerS;
		double suggestedManifoldTimeStepS;
		bool manifoldNextTimeStepAvailable;
		bool manifoldDiagnosticsMonitored;
		bool manifoldPlateauEnforced;
		bool manifoldAllowanceExceeded;
		bool manifoldCeilingExceeded;
		bool manifoldPlateauPassed;
		FireStateProducerPrecision conservativeProducerPrecision;
		FireProductionProjectionShape acceptedShape;
		bool HasAcceptedManifoldToken() const { return acceptedManifoldToken_.Available(); }
		const std::string& AcceptedPublicationPayloadRootSHA256() const {
			return acceptedManifoldToken_.publicationRoot_; }
		//! Revalidates the producer-owned token against every mutable diagnostic and
		//! payload byte before an owner may classify the attempt as accepted.
		bool AcceptedManifoldTokenMatchesCurrentPayload() const;

		FireProductionResidentStepResult() : cellSubmapCount(0u),dualSubmapCount(0u),
			sourceCommandCommitCount(0u),residentProjectionInvocationCount(0u),
			interstageFullGridTransferCount(0u),terminalStagingCount(0u),
			combinedCertifiedWorkingSetBytes(0u),combinedActualMetalAllocationBytes(0u),
			projectedHeunOwnerIdentity(0u),
			deviceElapsedMS(0.0),deviceMakespanMS(0.0),
			representedTimeStepS(0.0f),maximumManifoldGeneration(0.0),
			maximumAcceptedManifoldDeviation(0.0),acceptedManifoldDeviationP95(0.0),
			acceptedManifoldDeviationP50(0.0),manifoldGenerationAuthoritative(false),
			manifoldTailRestorationApplied(false),manifoldTailCellCount(0u),
			manifoldTailExcessSum(0.0),manifoldTailDrainedVolumeM3(0.0),
			manifoldDynamicsBoundPassed(false),
			maximumPredictedAdvectiveManifoldAnomaly(0.0),
			manifoldMapCellCount(0u),
			manifoldScalarDeviceToHostTransferCount(0u),manifoldFullGridDeviceToHostTransferCount(0u),
			advectiveAnomalyClosurePassCount(0u),
			manifoldStageGeneration{{0.0,0.0,0.0}},requiredRestorationDrainFraction(0.0),
			deliveredRestorationDrainFraction(0.0),restorationResidualBandPerS(0.0),
			suggestedManifoldTimeStepS(0.0),manifoldNextTimeStepAvailable(false),
			manifoldDiagnosticsMonitored(false),manifoldPlateauEnforced(false),
			manifoldAllowanceExceeded(false),manifoldCeilingExceeded(false),
			manifoldPlateauPassed(false),
			conservativeProducerPrecision(FireStateProducerPrecision::Unknown) {}

	private:
		FireProductionAcceptedManifoldToken acceptedManifoldToken_;
		friend bool AdvanceFireProductionResidentStepMetal(
			const FireProductionResidentStepRequest&,
			FireProductionResidentStepResult&,
			std::string* );
		friend bool AttemptFireProductionResidentStepMetal(
			const FireProductionResidentStepRequest&,
			FireProductionResidentStepResult&,
			std::string* );
		friend bool AttemptFireProductionProjectedHeunResidentStepMetal(
			const FireProductionProjectedHeunMetalOwnerRequest&,
			FireProductionResidentStepResult&,
			FireProductionProjectedHeunMetalOwnerResult*,std::string* );
		//! M8b: the CPU production backend mints the same token (FireCPUBackend.cpp).
		friend bool AttemptFireProductionProjectedHeunResidentStepCPU(
			const FireProductionProjectedHeunMetalOwnerRequest&,
			FireProductionResidentStepResult&,
			FireProductionProjectedHeunMetalOwnerResult*,unsigned int,std::string* );
		friend bool PublishFireProductionAcceptedManifoldObservation(
			double,
			FireProductionResidentStepResult&,
			FireProductionAcceptedManifoldObservation&,
			std::string* );
	};

	//! Authority-bearing production entry for the resident Section 3.7 owner.
	//! It publishes the ordinary accepted-step token only after the complete
	//! device owner, monitored-manifold diagnostics, and payload identities agree.
	bool AttemptFireProductionProjectedHeunResidentStepMetal(
		const FireProductionProjectedHeunMetalOwnerRequest& request,
		FireProductionResidentStepResult& result,
		FireProductionProjectedHeunMetalOwnerResult* diagnostics=0,
		std::string* error=0 );

	//! M8b: the same production step on the CPU (the r190 projected-Heun CPU owner
	//! with the r264 centred carrier), from the same request the Metal entry takes,
	//! publishing the same accepted-step result and token. `workers` threads the
	//! step without changing any byte. Defined in Simulation/Fire/FireCPUBackend.cpp;
	//! refuses Metal-only opt-in operators. No Metal is needed.
	bool AttemptFireProductionProjectedHeunResidentStepCPU(
		const FireProductionProjectedHeunMetalOwnerRequest& request,
		FireProductionResidentStepResult& result,
		FireProductionProjectedHeunMetalOwnerResult* diagnostics,
		unsigned int workers,
		std::string* error );

	enum class FireProductionResidentStepAttemptDisposition : std::uint8_t
	{
		Accepted=0u,
		RetryAtSuggestedTimeStep=1u,
		Rejected=2u
	};

	//! Production-owned ordinary rejection policy. The step operator reports a
	//! tokenless plateau refusal; the trajectory owner uses this disposition to
	//! rebuild its independently sealed target at the suggested duration. The
	//! retry index and cap live here rather than in calibration fixtures.
	inline FireProductionResidentStepAttemptDisposition
		ClassifyFireProductionResidentStepAttempt(const unsigned int candidateIndex,
			const FireProductionResidentStepResult& attempted,
			unsigned int& nextCandidateIndex,double& nextTimeStepS)
	{
		nextCandidateIndex=0u;nextTimeStepS=0.0;
		if(candidateIndex>=FireStepRejectionRetryCap)
			return FireProductionResidentStepAttemptDisposition::Rejected;
		if(attempted.manifoldPlateauPassed&&
			attempted.AcceptedManifoldTokenMatchesCurrentPayload())
			return FireProductionResidentStepAttemptDisposition::Accepted;
		const double represented=static_cast<double>(attempted.representedTimeStepS);
		if(!attempted.manifoldPlateauPassed&&!attempted.HasAcceptedManifoldToken()&&
			attempted.manifoldNextTimeStepAvailable&&candidateIndex<
			FireStepRejectionRetryCap-1u&&candidateIndex+1u<
			FireStepRejectionRetryCap&&represented>0.0&&std::isfinite(represented)&&
			attempted.suggestedManifoldTimeStepS>0.0&&
			std::isfinite(attempted.suggestedManifoldTimeStepS)&&
			attempted.suggestedManifoldTimeStepS<represented){
			nextCandidateIndex=candidateIndex+1u;
			nextTimeStepS=attempted.suggestedManifoldTimeStepS;
			return FireProductionResidentStepAttemptDisposition::RetryAtSuggestedTimeStep;
		}
		return FireProductionResidentStepAttemptDisposition::Rejected;
	}
	//! Single owner predicate for accepted-token issuance.  Diagnostics alone do
	//! not mint authority; both projection validations are structural inputs.
	bool FireProductionResidentStepEligibleForAcceptedManifoldToken(
		const FireProductionResidentStepResult& );
	bool FireProductionEulerianGenerationHasMaterialAuthority(
		const std::vector<double>& beginningManifoldDeviationPerCell,
		const std::array<std::vector<float>,3>& frozenTransportVelocityMPerS );

	//! Canonical bytes that an accepted production step applies to the next
	//! checkpoint state.  Checkpoint persistence must reproduce this digest;
	//! it cannot transplant a valid observation onto different state bytes.
	inline std::uint64_t FireProductionAcceptedStatePayloadDigest(
		const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,
		const std::array<std::vector<float>,3>& momentum,
		const std::array<std::vector<float>,3>& velocity )
	{
		std::uint64_t digest=UINT64_C(0x65f07b31c42a98de);
		auto appendWord=[&](const std::uint64_t word) {
			for(unsigned int byte=0u;byte<8u;++byte){
				digest^=static_cast<unsigned char>(word>>(8u*byte));
				digest*=UINT64_C(1099511628211);}
		};
		std::uint64_t fieldTag=0u;
		appendWord(UINT64_C(0x7265736964656e74));
		appendWord(static_cast<std::uint64_t>(shape.nx));
		appendWord(static_cast<std::uint64_t>(shape.ny));
		appendWord(static_cast<std::uint64_t>(shape.nz));
		std::uint32_t widthBits=0u;std::memcpy(&widthBits,&shape.cellWidthM,sizeof(widthBits));
		appendWord(widthBits);
		auto append=[&](const std::vector<float>& values) {
			appendWord(++fieldTag);appendWord(static_cast<std::uint64_t>(values.size()));
			for(const float scalar:values){std::uint32_t bits=0u;
				std::memcpy(&bits,&scalar,sizeof(bits));
				for(unsigned int byte=0u;byte<4u;++byte){
					digest^=static_cast<unsigned char>(bits>>(8u*byte));
					digest*=UINT64_C(1099511628211);}}
		};
		append(conservativeValues);
		for(unsigned int axis=0u;axis<3u;++axis){append(momentum[axis]);append(velocity[axis]);}
		return digest^UINT64_C(0xd64b291e3fa5708c);
	}
	inline std::uint64_t FireProductionAcceptedStatePayloadDigestFast(
		const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,
		const std::array<std::vector<float>,3>& momentum,
		const std::array<std::vector<float>,3>& velocity )
	{
		std::uint64_t digest=UINT64_C(0x65f07b31c42a98de);
		auto avalanche=[](std::uint64_t word) {
			word^=word>>32u;word*=UINT64_C(0xd6e8feb86659fd93);
			word^=word>>32u;word*=UINT64_C(0xd6e8feb86659fd93);
			return word^(word>>32u);
		};
		auto rotate=[](const std::uint64_t word,const unsigned int bits) {
			return (word<<bits)|(word>>(64u-bits));
		};
		auto appendWord=[&](const std::uint64_t word) {
			digest^=word+UINT64_C(0x9e3779b97f4a7c15)+(digest<<6u)+(digest>>2u);
		};
		std::uint64_t fieldTag=0u;
		appendWord(UINT64_C(0x7265736964656e74));
		appendWord(static_cast<std::uint64_t>(shape.nx));
		appendWord(static_cast<std::uint64_t>(shape.ny));
		appendWord(static_cast<std::uint64_t>(shape.nz));
		std::uint32_t widthBits=0u;std::memcpy(&widthBits,&shape.cellWidthM,sizeof(widthBits));
		appendWord(widthBits);
		auto append=[&](const std::vector<float>& values) {
			appendWord(++fieldTag);appendWord(static_cast<std::uint64_t>(values.size()));
			std::uint64_t ordered=UINT64_C(0x243f6a8885a308d3)^fieldTag;
			for(std::size_t index=0u;index<values.size();++index){std::uint32_t bits=0u;
				std::memcpy(&bits,&values[index],sizeof(bits));
				ordered^=static_cast<std::uint64_t>(bits)+UINT64_C(0x9e3779b97f4a7c15)+
					(static_cast<std::uint64_t>(index)<<32u);
				ordered=rotate(ordered,27u)*UINT64_C(0x3c79ac492ba7b653)+
					UINT64_C(0x1c69b3f74ac4ae35);
			}
			appendWord(avalanche(ordered));
		};
		append(conservativeValues);
		for(unsigned int axis=0u;axis<3u;++axis){append(momentum[axis]);append(velocity[axis]);}
		return avalanche(digest^fieldTag^UINT64_C(0xd64b291e3fa5708c));
	}

	//! Publishes authenticated accepted-state metadata. Enforced instrumentation
	//! may also publish a limiter operand; monitored production always publishes
	//! zero manifold timestep authority.
	inline std::uint64_t FireProductionAcceptedManifoldPayloadDigest(
		const FireProductionResidentStepResult& value )
	{
		std::uint64_t digest=UINT64_C(0xd6e8feb86659fd93);
		auto avalanche=[](std::uint64_t word) {
			word^=word>>32u;word*=UINT64_C(0xd6e8feb86659fd93);
			word^=word>>32u;word*=UINT64_C(0xd6e8feb86659fd93);
			return word^(word>>32u);
		};
		auto rotate=[](const std::uint64_t word,const unsigned int bits) {
			return (word<<bits)|(word>>(64u-bits));
		};
		auto appendWord=[&](const std::uint64_t word) {
			digest^=word+UINT64_C(0x9e3779b97f4a7c15)+(digest<<6u)+(digest>>2u);
		};
		std::uint64_t fieldTag=0u;
		auto append=[&](const std::vector<float>& values) {
			appendWord(++fieldTag);appendWord(static_cast<std::uint64_t>(values.size()));
			std::uint64_t ordered=UINT64_C(0x243f6a8885a308d3)^fieldTag;
			for(std::size_t index=0u;index<values.size();++index){std::uint32_t bits=0u;
				std::memcpy(&bits,&values[index],sizeof(bits));
				ordered^=static_cast<std::uint64_t>(bits)+UINT64_C(0x9e3779b97f4a7c15)+
					(static_cast<std::uint64_t>(index)<<32u);
				ordered=rotate(ordered,27u)*UINT64_C(0x3c79ac492ba7b653)+
					UINT64_C(0x1c69b3f74ac4ae35);
			}
			appendWord(avalanche(ordered));
		};
		append(value.conservativeValues);
		for(unsigned int axis=0u;axis<3u;++axis){
			append(value.transportedDual.auxiliaryFaceDensity[axis]);
			append(value.transportedDual.momentum[axis]);
			append(value.physicalProjection.faceDensityKGPerM3[axis]);
			append(value.physicalProjection.velocityMPerS[axis]);
			append(value.physicalProjection.momentumKGPerM2S[axis]);
			append(value.projection.faceDensityKGPerM3[axis]);
			append(value.projection.velocityMPerS[axis]);
			append(value.projection.momentumKGPerM2S[axis]);
		}
		append(value.physicalProjection.pressurePa);
		append(value.projection.pressurePa);
		auto appendBytes=[&](const std::vector<unsigned char>& values) {
			appendWord(++fieldTag);appendWord(static_cast<std::uint64_t>(values.size()));
			std::uint64_t ordered=UINT64_C(0x243f6a8885a308d3)^fieldTag;
			for(std::size_t index=0u;index<values.size();++index){
				ordered^=static_cast<std::uint64_t>(values[index])+
					UINT64_C(0x9e3779b97f4a7c15)+(static_cast<std::uint64_t>(index)<<32u);
				ordered=rotate(ordered,27u)*UINT64_C(0x3c79ac492ba7b653)+
					UINT64_C(0x1c69b3f74ac4ae35);
			}
			appendWord(avalanche(ordered));
		};
		for(const auto& side:value.physicalProjection.pressureOpenInflow)appendBytes(side);
		for(const auto& side:value.projection.pressureOpenInflow)appendBytes(side);
		return avalanche(digest^fieldTag);
	}
	inline bool FireProductionAcceptedManifoldObservation::MatchesAcceptedResidentPayload(
		const FireProductionResidentStepResult& value ) const
	{
		// Fast mode binds the observation by lineage only (no resident-payload digest).
		return available_&&bindsResidentPayload_&&(fastMode_||residentPayloadDigest_==
			FireProductionAcceptedManifoldPayloadDigest(value));
	}
	inline bool FireProductionAcceptedManifoldObservation::MatchesAcceptedStatePayload(
		const FireProductionProjectionShape& shape,const std::vector<float>& conservativeValues,
		const std::array<std::vector<float>,3>& momentum,
		const std::array<std::vector<float>,3>& velocity ) const
	{
		const std::uint64_t digest=acceptedStateDigestVersion_==1u?
			FireProductionAcceptedStatePayloadDigest(shape,conservativeValues,momentum,velocity):
			(acceptedStateDigestVersion_==2u?FireProductionAcceptedStatePayloadDigestFast(
				shape,conservativeValues,momentum,velocity):0u);
		return available_&&digest!=0u&&digest==acceptedStateDigest_;
	}
	bool PublishFireProductionAcceptedManifoldObservation(
		double acceptedStepS,
		FireProductionResidentStepResult& acceptedStep,
		FireProductionAcceptedManifoldObservation& result,
		std::string* error=0 );

	//! Full resident P3 step. Production defaults to one physical P2 projection
	//! plus terminal manifold diagnostics. Absolute-reference restoration and
	//! its timestep limiter remain opt-in instrumentation through
	//! enforceManifoldPlateau.
	bool AdvanceFireProductionResidentStepMetal(
		const FireProductionResidentStepRequest& request,
		FireProductionResidentStepResult& result,
		std::string* error=0 );

	//! Executes one candidate without weakening rejection semantics.  A
	//! plateau refusal returns false but preserves only the computed, tokenless
	//! result and its derived next-step suggestion so the owner may retry from
	//! the unchanged beginning.  Every other failure leaves a default result.
	bool AttemptFireProductionResidentStepMetal(
		const FireProductionResidentStepRequest& request,
		FireProductionResidentStepResult& rejectedOrAcceptedResult,
		std::string* error=0 );

	//! Isolated Section 3.7 candidate seam.  Ordinary production never selects
	//! this operator.  The calibration owner may call it only after independently
	//! validating the sealed checkpoint/case identity; the request copy retains
	//! the five accepted primal gas-mass doses needed by the candidate.
	bool AttemptFireProductionCompatibleMomentumDiagnosticMetal(
		const FireProductionResidentStepRequest& request,
		FireProductionResidentStepResult& rejectedOrAcceptedResult,
		std::string* error=0 );

	//! Identity-bearing status for the isolated single-stage production FCT
	//! candidate. This type deliberately has no accepted-manifold token: a
	//! diagnostic trajectory may not confer ordinary-production authority.
	enum class FireProductionSingleStageFCTDiagnosticPhase : std::uint8_t
	{
		Unavailable=0u,
		Preflight=1u,
		ForceAdvance=2u,
		FCTSolve=3u,
		PhysicalProjection=4u,
		TailProjection=5u,
		Accepted=6u
	};

	//! Prior accepted pressure-open classification consumed only by the isolated
	//! FCT diagnostic. All six side arrays are mandatory and digest-bound with the
	//! accepted predecessor-state payload through the caller-supplied identity,
	//! including on wall and periodic sides.
	struct FireProductionSingleStageFCTBoundaryState
	{
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		std::uint64_t statePayloadIdentity;
		std::uint64_t identity;

		FireProductionSingleStageFCTBoundaryState() : statePayloadIdentity(0u),identity(0u) {}
	};

	struct FireProductionSingleStageFCTDiagnosticResult
	{
		std::vector<float> conservativeValues;
		FireProductionProjectionResult physicalProjection;
		FireProductionProjectionResult projection;
		FireProductionViscousSchedule forceSchedule;
		FireProductionResidentForceDiagnostics forceDiagnostics;
		std::uint32_t operatorVersion;
		std::uint64_t operatorIdentity;
		std::uint64_t zeroPhysicalGasFluxIdentity;
		std::uint64_t boundaryStateIdentity;
		std::uint64_t beginningStateIdentity;
		FireProductionSingleStageFCTDiagnosticPhase phase;
		std::uint32_t fluxPairBuildCount;
		std::uint32_t fctSolveCount;
		std::uint32_t compatibleRateApplicationCount;
		std::uint32_t sourceApplicationCount;
		std::uint32_t residentProjectionInvocationCount;
		std::uint32_t interstageFullGridTransferCount;
		std::uint32_t terminalStagingCount;
		std::uint32_t failureBitmap;
		std::uint32_t tailCellCount;
		std::uint64_t certifiedWorkingSetBytes;
		std::uint64_t actualMetalAllocationBytes;
		std::uint64_t alphaIdentity;
		std::uint64_t scalarStageIdentity;
		float maximumCommutingResidual;
		float scalarStageGamma128;
		float maximumScalarStageAbsoluteDifference;
		float maximumScalarStageNormalizedDifference;
		float maximumCompatibleRateAbsoluteDifference;
		float maximumCompatibleRateNormalizedDifference;
		double tailDrainedVolumeM3;
		bool pipelineIdentityComplete;
		bool scalarAdmissible;
		bool scalarStageIdentityPassed;
		bool scalarStageExactZeroPassed;
		bool scalarStageProducerEquivalencePassed;
		bool compatibleRateExactZeroPassed;
		bool compatibleRateProducerEquivalencePassed;
		bool affineIdentityPassed;
		bool commutingIdentityPassed;
		bool accepted;

		FireProductionSingleStageFCTDiagnosticResult() : operatorVersion(0u),
			operatorIdentity(0u),zeroPhysicalGasFluxIdentity(0u),boundaryStateIdentity(0u),
			beginningStateIdentity(0u),
			phase(FireProductionSingleStageFCTDiagnosticPhase::Unavailable),
			fluxPairBuildCount(0u),fctSolveCount(0u),compatibleRateApplicationCount(0u),
			sourceApplicationCount(0u),residentProjectionInvocationCount(0u),
			interstageFullGridTransferCount(0u),terminalStagingCount(0u),failureBitmap(0u),
			tailCellCount(0u),certifiedWorkingSetBytes(0u),actualMetalAllocationBytes(0u),
			alphaIdentity(0u),scalarStageIdentity(0u),maximumCommutingResidual(0.0f),
			scalarStageGamma128(0.0f),maximumScalarStageAbsoluteDifference(0.0f),
			maximumScalarStageNormalizedDifference(0.0f),
			maximumCompatibleRateAbsoluteDifference(0.0f),
			maximumCompatibleRateNormalizedDifference(0.0f),
			tailDrainedVolumeM3(0.0),
			pipelineIdentityComplete(false),scalarAdmissible(false),
			scalarStageIdentityPassed(false),scalarStageExactZeroPassed(false),
			scalarStageProducerEquivalencePassed(false),compatibleRateExactZeroPassed(false),
			compatibleRateProducerEquivalencePassed(false),affineIdentityPassed(false),
			commutingIdentityPassed(false),accepted(false) {}
	};

	//! Explicit tokenless diagnostic seam for production's single-stage schedule
	//! with a coefficient-free §3.7 scalar/momentum FCT operator. It is never
	//! selected by the ordinary resident-step owner. The physical gas diffusion
	//! flux J_g is identity-bearing exact +0 because production owns no such flux.
	bool SealFireProductionSingleStageFCTBoundaryState(
		const FireProductionProjectionShape& shape,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		FireProductionSingleStageFCTBoundaryState& state,
		std::string* error=0 );
	bool AttemptFireProductionSingleStageFCTDiagnosticMetal(
		const FireProductionResidentStepRequest& request,
		const FireProductionSingleStageFCTBoundaryState& boundaryState,
		FireProductionSingleStageFCTDiagnosticResult& result,
		std::string* error=0 );

	//! Thread-local observed Metal commits, exposed only to bind fail-before-work
	//! owner gates. Unsupported builds return zero.
	std::uint64_t FireProductionResidentStepMetalCommandCommitCount();

	// =====================================================================
	// Phase 3a (Lane C): the V2 (11-component) CPU projected-Heun step
	// (Appendix A §2.2.3, §4.3, §4.4.2).  Separate from the V1 owner above,
	// which is untouched.  MAC momentum is the total-mixture momentum
	// m_f = rho_tot,f u_f (rho_tot = components 2..9); the EOS, S_div and
	// medium_state.rho_g stay on the gas density (components 2..7).
	// =====================================================================

	//! The V2 total-mixture compatible momentum advection of one stage: the
	//! stage's advective and physical total-mixture carriers (S = 8) under the
	//! solve's shared alpha; centred interior carrier 0.5 (rho_tot,L + rho_tot,R) u
	//! when a cell rho_tot is given (the r264 carrier).
	bool EvaluateFireProductionCompatibleHeunMomentumV2CPU(
		const FireProductionScalarHeunFluxStageV2& stage,
		const FireProductionScalarFCTResult& solve,
		const std::array<std::vector<float>,3>& frozenVelocityMPerS,
		const std::vector<float>* centeredCellTotalDensityKGPerM3,
		FireProductionCompatibleFCTMomentumResult& result, std::string* error=0 );

	//! The V2 accepted-state EOS of a tuple field (component-major [11][cells]):
	//! validates every cell (Lane A's ValidateAcceptedConservativeStateV2) and
	//! returns T and the represented p/p0 (InvertAcceptedConservativeStateV2 over
	//! the case bracket); false refuses the state.  The CPU backend supplies the
	//! production one (FireRun::MakeFireProductionV2AcceptedStateEOS).
	typedef std::function<bool(const std::vector<float>& conservativeValues,
		std::vector<float>& temperatureK,std::vector<float>& pressureRatio,
		std::string* error)> FireProductionV2TemperatureInversion;

	//! §2.2.3 V2 base divergence target of one flux stage: the source S_div plus
	//! the EOS tangent of the stage's physical fluxes f_N (diffusion, conduction,
	//! bed faces): S = S_src + D(Q, -div f_N) at the stage temperature.
	bool ComposeFireProductionBaseDivergenceTargetV2CPU(
		const FireProductionScalarHeunFluxStageV2& stage,
		const std::vector<float>& conservativeValues,
		const std::vector<float>& temperatureK,
		const std::vector<float>& sourceDivergenceTargetPerS,
		std::vector<float>& targetPerS, std::string* error=0 );
	//! The r70 correction of a V2 target: the signed tail drain of the stage
	//! candidate's represented p/p0 (FireProductionMonitoredManifoldPolicy) and,
	//! with no pressure-open side, removal of the mean.
	bool CorrectFireProductionDivergenceTargetV2CPU(
		const std::vector<float>& baseTargetPerS,
		const std::vector<float>& candidatePressureRatio,
		float timeStepS,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		std::vector<float>& targetPerS, std::string* error=0 );

	//! One V2 CPU step's inputs.  scalarContract carries the invariant FCT
	//! contract (shape, dt, boundary, ambient, bottom bed, A_3s nullspace,
	//! enthalpy bounds, nuH2OMass, envelope factors); its state, source,
	//! velocity and inflow arrays are filled by the step.
	struct FireProductionProjectedHeunV2Request
	{
		FireProductionScalarFCTV2Request scalarContract;
		std::vector<float> beginningConservativeValues;   // [11][cells]
		std::vector<float> beginningTemperatureK;
		//! The V2 source authority's sealed increment ([11][cells]) and its
		//! symmetric S_div target (1/s) (Lane A, BuildCanonicalSourceAuthorityV2).
		std::vector<float> sourceDelta;
		std::vector<float> divergenceTargetPerS;
		std::array<std::vector<float>,3> beginningMomentumKGPerM2S;   // total-mixture m_f
		//! Optional MAC-face external momentum rate (the interphase exchange, Lane A:
		//! the parcels' momentum less the unadmitted mass at the cell velocity); empty: none.
		std::array<std::vector<float>,3> externalMomentumRateKGPerM2S2;
		//! §4.4.2 per-face injection density rho_inj of the masked bed faces
		//! (nx*ny; zero on unmasked faces); empty when the bed has no inlet.
		std::vector<float> bottomInjectionDensityKGPerM3;
		//! Gravity, Vreman coefficient and the ambient total-mixture density.
		FireProductionFrozenForceRequest forceContract;
		float ambientTemperatureK=300.0f;
		//! §4.3 band floor; the step always uses multiphaseEscalation.
		float projectionTolerancePerS=0.0f;
		bool fastAdaptiveVCycles=false;
		//! r264 centred interior momentum carrier on rho_tot (the production
		//! default).  Off: every face carries the FCT's accepted total flux, which
		//! the step then checks against the Heun solve's (carrierIdentityPassed).
		bool centeredMomentumCarrier=true;
		//! When true on Metal, also read back the Heun averaged scalar lowFlux and
		//! fluxDelta into result.scalar for open-boundary ledger observers.
		bool captureAcceptedScalarFluxes=false;
		//! The V2 fuel record id (empty: methane V2).
		std::string fuelRecordId;
		//! Binds the source increment, its S_div target and the bed operands to
		//! this step: FireProductionV2SourceIdentity(*this), set by the caller
		//! right after the source authority; the step refuses a mismatch.
		std::uint64_t sourceIdentity=0u;
	};

	//! FNV-1a identity over the step's time step and shape, sourceDelta,
	//! divergenceTargetPerS, the bottom bed and rho_inj (never zero).
	std::uint64_t FireProductionV2SourceIdentity(const FireProductionProjectedHeunV2Request& request);

	//! Why a V2 step was rejected for its size (the caller halves its substep);
	//! None with a false return is a hard failure (malformed input, a non-finite
	//! candidate, an inconsistent request).
	enum class FireProductionV2StepRejection : unsigned char
	{
		None=0u,
		StateRefused=1u,       // a finite, well-formed stage candidate the EOS refuses
		ProjectionBand=2u,     // a projection missed its residual band after 64 V-cycles
		LowStateEnvelope=3u    // the FCT low (donor) state left the r60 envelope
	};

	struct FireProductionProjectedHeunV2Result
	{
		std::vector<float> acceptedConservativeValues;    // Q^{n+1}, [11][cells]
		std::vector<float> acceptedTemperatureK;
		std::vector<float> acceptedPressureRatio;         // represented p/p0 of Q^{n+1}
		std::array<std::vector<float>,3> acceptedMomentumKGPerM2S;
		std::array<std::vector<float>,3> acceptedVelocityMPerS;
		std::array<std::vector<float>,3> faceTotalDensityKGPerM3;
		std::vector<float> pressurePa;
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		//! The projection targets of R0, R1 and R2 (S_src + D(f_N) + r70 drain).
		std::array<std::vector<float>,3> projectionTargetPerS;
		//! The Heun scalar solve (alpha, accepted gas and total-mixture fluxes,
		//! commuting witness), the Heun momentum's carrier (mean of the two stage
		//! carriers) and the projections' V-cycle counts (R0, R1, R2).
		FireProductionScalarFCTV2Result scalar;
		std::array<std::vector<float>,3> momentumCarrierKGPerM2S;
		std::array<std::uint32_t,3> projectionVCycles={{0u,0u,0u}};
		float commutingIdentityBoundKGPerM3=0.0f;
		bool commutingIdentityPassed=false;
		//! |carrier - accepted total flux| / (64 eps32 sum of operand magnitudes),
		//! over every face (centred carrier: the domain-boundary faces only).
		float maximumCarrierMismatchRatio=0.0f;
		bool carrierIdentityPassed=false;
		bool accepted=false;
		FireProductionV2StepRejection retryableRejection=FireProductionV2StepRejection::None;
		std::uint64_t residentCertifiedWorkingSetBytes=0u;
		std::uint64_t residentActualMetalAllocationBytes=0u;
		std::uint32_t residentInterstageDeviceToHostTransferCount=0u;
	};

	//! R0 (projection, V2 transport, flux stage, base target + r70 correction,
	//! re-projection, solve, force) -> Q*, EOS-gated; R1 at Q*; Heun average with
	//! one fresh 13-row limiter -> Q^{n+1}, EOS-gated; total-mixture Heun
	//! momentum and the R2 endpoint projection on the endpoint target.  One
	//! fixed-point pass per stage (no Picard).  Every projection runs the §4.3
	//! in-place multiphase escalation and derives its own open class and head.
	bool AdvanceFireProductionProjectedHeunV2CPU(
		const FireProductionProjectedHeunV2Request& request,
		const FireProductionV2TemperatureInversion& eos,
		FireProductionProjectedHeunV2Result& result, std::string* error=0 );

	//! Phase 3b (Appendix A §2.2.4): conservative working-set bytes of one
	//! resident Metal V2 projected-Heun step, sized from `manifold`.
	bool FireProductionProjectedHeunV2MetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		const RISE::FireManifoldDescriptor& manifold,
		std::uint64_t& bytes,
		bool hasBottomInlet,
		bool hasExternalRate );

	//! Phase 3b: Metal memory admission check for one V2 step against both the
	//! 32 GiB host ceiling and the Metal device's recommendedMaxWorkingSetSize.
	bool FireProductionProjectedHeunV2MetalAdmitsWorkingSet(
		const FireProductionProjectionShape& shape,
		const RISE::FireManifoldDescriptor& manifold,
		bool hasBottomInlet,
		bool hasExternalRate,
		std::uint64_t& certifiedBytes,
		std::uint64_t& deviceLimitBytes,
		std::string* error=0 );

	//! Phase 3b: complete 3-stage (R0/R1/Heun/R2) resident Metal V2 projected-Heun
	//! step matching AdvanceFireProductionProjectedHeunV2CPU in certified or fast mode.
	bool AttemptFireProductionProjectedHeunV2StepMetal(
		const FireProductionProjectedHeunV2Request& request,
		const RISE::FireManifoldDescriptor& manifold,
		bool fastMode,
		FireProductionProjectedHeunV2Result& result,
		std::string* error=0 );
}

#endif
