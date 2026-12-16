//////////////////////////////////////////////////////////////////////
//
//  FireProductionProjection.h - one-pass fp32 production MAC projection
//
//  Declares the variable-density staggered MAC pressure projection
//  solver (div((1/rho) grad p) = -(div(u*) - S_div) / dt) using a
//  geometric V-cycle multigrid schedule in strict fp32.
//  Backends: CPU oracle (FireProductionProjection.cpp), Apple Metal
//  resident kernels (FireProductionProjectionMac.mm), and non-Metal
//  fail-closed stub (FireProductionProjectionUnsupported.cpp).
//  Grid layout: cells (z*ny+y)*nx+x; MAC faces x=(nx+1)*ny*nz,
//  y=nx*(ny+1)*nz, z=nx*ny*(nz+1); sides {0:-x,1:+x,2:-y,3:+y,4:-z,5:+z}.
//  Units: SI (m, s, kg/m^3, m/s, kg/(m^2*s), Pa, 1/s).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef FIREPRODUCTIONPROJECTION_
#define FIREPRODUCTIONPROJECTION_

#include "FireManifoldDescriptor.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#if defined(__OBJC__) && defined(__APPLE__)
#import <Metal/Metal.h>
#endif

namespace RISE
{
	//! Identity of the exact source compiled by the resident projection library.
	std::string FireProductionProjectionMetalKernelSourceSHA256();
	//! Identity of the V2 Metal projection kernel source (ProjectionV2Source).
	std::string FireProductionProjectionV2MetalKernelSourceSHA256();
	//! Per-side domain boundary condition on the 6 faces {-x,+x,-y,+y,-z,+z}.
	enum FireProductionProjectionBoundary
	{
		FireProductionProjectionPeriodic,
		FireProductionProjectionPressureOpen,
		FireProductionProjectionWall
	};

	//! Open-boundary classification ownership for one projection application.
	//! Derived mode is the ordinary one-pass production behavior.  Sealed mode
	//! consumes the caller's complete prior/Picard class without reclassifying it;
	//! this is the primitive required by the projected-Heun active-set owner.
	enum FireProductionProjectionOpenClassificationMode
	{
		FireProductionProjectionDeriveOpenClassification,
		FireProductionProjectionUseSealedOpenClassification
	};

	//! Pressure-open head ownership for one projection application.  Ordinary
	//! R0/R1 projections derive Bernoulli head from the projected stage's own
	//! provisional velocity.  The R2 endpoint projection instead consumes the
	//! time-integrated head assembled from the accepted R0/R1 stage records.
	enum FireProductionProjectionOpenHeadMode
	{
		FireProductionProjectionDeriveCurrentOpenHead,
		FireProductionProjectionUseSealedOpenHead
	};

	//! Publication policy for the pressure-open class after correction.  The
	//! ordinary frozen-active-set solve retains its input class.  R2 derives the
	//! endpoint class from the corrected velocity and uses the caller's sealed
	//! class only inside the velocity deadband.
	enum FireProductionProjectionOutputClassificationMode
	{
		FireProductionProjectionPreserveOpenClassification,
		FireProductionProjectionDeriveEndpointOpenClassification
	};

	//! Uniform-grid dimensions (nx,ny,nz in [4,1024]) and cubic cell width dx (m).
	struct FireProductionProjectionShape
	{
		std::size_t nx,ny,nz;
		float cellWidthM;
		//! Optional bottom-vented enclosure skirt height in z-cells (0 = disabled).
		//! When > 0, pressure-open side faces (sides 0..3: -x,+x,-y,+y) act as solid
		//! adiabatic walls for z >= sideWallMinZ and stay pressure-open for z < sideWallMinZ.
		std::size_t sideWallMinZ;

		FireProductionProjectionShape() : nx(0),ny(0),nz(0),cellWidthM(0.0f),sideWallMinZ(0) {}
		std::size_t CellCount() const {return nx*ny*nz;}
	};

	//! Per-cell effective boundary kind supporting optional bottom-vented enclosures.
	//! When sideWallMinZ == 0 this returns boundary[side] identically.
	inline FireProductionProjectionBoundary EffectiveFireBoundary(
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		const unsigned int side,
		const std::size_t z,
		const std::size_t sideWallMinZ )
	{
		return (sideWallMinZ > 0u && side < 4u && z >= sideWallMinZ &&
			boundary[side] == FireProductionProjectionPressureOpen)
			? FireProductionProjectionWall
			: boundary[side];
	}

	//! Coarsened multigrid skirt threshold preserving at least one open bottom z-layer.
	inline std::size_t CoarseFireSideWallMinZ(
		const std::size_t fineSideWallMinZ,
		const std::size_t fineNz,
		const std::size_t coarseNz )
	{
		if( fineSideWallMinZ == 0u ) return 0u;
		if( coarseNz <= 1u ) return coarseNz;
		const std::size_t scaled = (fineSideWallMinZ * coarseNz + fineNz / 2u) / fineNz;
		return std::max<std::size_t>(1u, std::min<std::size_t>(coarseNz - 1u, scaled));
	}

	//! Complete inputs for one variable-density MAC projection solve: cell gas
	//! density, provisional face momenta, divergence target, boundaries, optional
	//! lower-z burner inlet, and open-boundary classification/head policies.
	class FireRunConfig;

	struct FireProductionProjectionRequest
	{
		FireProductionProjectionShape shape;
		float timeStepS;
		float ambientDensityKGPerM3;
		std::array<FireProductionProjectionBoundary,6> boundary;
		//! r239: fixed lower-z burner faces within the canonical adiabatic bed.
		//! Empty vectors mean no burner. Zero flux on a masked face is still fixed.
		std::vector<unsigned char> bottomFuelMask;
		std::vector<float> bottomFuelMassFluxKGPerM2S;
		float injectedGasDensityKGPerM3;
		std::vector<float> gasDensityKGPerM3;
		std::array<std::vector<float>,3> provisionalMomentumKGPerM2S;
		std::vector<float> divergenceTargetPerS;
		std::array<std::vector<unsigned char>,6> sealedPressureOpenInflow;
		std::array<std::vector<float>,6> sealedPressureOpenDynamicPressurePa;
		std::uint32_t residentPhysicalOpenVCycleCount;
		FireProductionProjectionOpenClassificationMode openClassificationMode;
		FireProductionProjectionOpenHeadMode openHeadMode;
		FireProductionProjectionOutputClassificationMode outputClassificationMode;
		float endpointVelocityToleranceMPerS;
		//! M8b: ProjectFireProductionCPU follows the Metal resident owner's schedule:
		//! residentPhysicalOpenVCycleCount V-cycles with an open boundary (instead of the
		//! standalone 16), doubled up to 64 while validation fails (r226: extra work, never
		//! extra tolerance). False keeps the historical standalone schedule.
		bool cpuResidentSchedule;
		//! M8c: fast mode's early V-cycle stop on the CPU resident schedule (the run's
		//! FireSim::FireFastAdaptiveVCycles); false keeps the fixed schedule.
		bool fastAdaptiveVCycles=false;
		//! Phase 3 (Lane C, Appendix A §4.3): the absolute floor of the residual band
		//! sigma_global, and in-place 19 -> 38 -> 64 V-cycle escalation for
		//! V2 || hasInterphaseSources.  Defaults keep the dry V1 schedule (19/12/16).
		float projectionTolerancePerS=0.0f;
		bool multiphaseEscalation=false;
		//! Phase 3 (Lanes B/C, Appendix A §4.4.2): the V2 bottom bed's water mass flux
		//! m_dot''_w,evap and per-face injection density rho_inj (bottomFuelMask is the
		//! bottomInletMask).  Empty on every V1 run (the single injectedGasDensityKGPerM3).
		std::vector<float> bottomWaterMassFluxKGPerM2S;
		std::vector<float> bottomInjectionDensityKGPerM3;
		//! The run's settings for the Metal projection's diagnostics (restoration
		//! probes, fault injection, fast mode); null: the defaults.
		const FireRunConfig* runConfig=nullptr;

		FireProductionProjectionRequest() : timeStepS(0.0f),ambientDensityKGPerM3(0.0f),
			injectedGasDensityKGPerM3(0.0f),
			residentPhysicalOpenVCycleCount(17u),
			openClassificationMode(FireProductionProjectionDeriveOpenClassification),
			openHeadMode(FireProductionProjectionDeriveCurrentOpenHead),
			outputClassificationMode(FireProductionProjectionPreserveOpenClassification),
			endpointVelocityToleranceMPerS(0.0f),cpuResidentSchedule(false)
		{
			boundary.fill(FireProductionProjectionWall);
		}
	};

	//! Published outputs of a MAC projection: face densities, corrected MAC
	//! velocities/momenta, cell pressure, open-boundary inflow class, residual
	//! band validation metrics, and resident Metal allocation/transfer telemetry.
	struct FireProductionProjectionResult
	{
		std::array<std::vector<float>,3> faceDensityKGPerM3;
		std::array<std::vector<float>,3> velocityMPerS;
		std::array<std::vector<float>,3> momentumKGPerM2S;
		std::vector<float> pressurePa;
		std::array<std::vector<unsigned char>,6> pressureOpenInflow;
		float maximumPreProjectionResidualPerS;
		float maximumPostProjectionResidualPerS;
		float validationBandPerS;
		float maximumOpenComplementarityDiscrepancyMPerS;
		float removedFineRightHandSideMean;
		std::uint32_t executedVCycleCount;
		std::uint64_t executedJacobiSweepCount;
		std::uint32_t residentUploadStagingCount;
		std::uint32_t residentInterstageDeviceToHostTransferCount;
		std::uint32_t residentTerminalStagingCount;
		std::uint32_t residentCommandCommitCount;
		std::uint32_t residentProjectionInvocationCount;
		std::uint64_t residentCertifiedWorkingSetBytes;
		std::uint64_t residentActualMetalAllocationBytes;
		bool validationPassed;
		double deviceElapsedMS;
		double deviceStartTimeS;
		double deviceEndTimeS;

		FireProductionProjectionResult() : maximumPreProjectionResidualPerS(0.0f),
			maximumPostProjectionResidualPerS(0.0f),validationBandPerS(0.0f),
			maximumOpenComplementarityDiscrepancyMPerS(0.0f),
			removedFineRightHandSideMean(0.0f),executedVCycleCount(0u),
			executedJacobiSweepCount(0u),residentUploadStagingCount(0u),
			residentInterstageDeviceToHostTransferCount(0u),residentTerminalStagingCount(0u),
			residentCommandCommitCount(0u),residentProjectionInvocationCount(0u),
			residentCertifiedWorkingSetBytes(0u),residentActualMetalAllocationBytes(0u),validationPassed(false),
			deviceElapsedMS(0.0),deviceStartTimeS(0.0),deviceEndTimeS(0.0) {}
	};

	//! Number of staggered MAC faces normal to `axis` (0:x, 1:y, 2:z).
	std::size_t FireProductionProjectionFaceCount(
		const FireProductionProjectionShape& shape, unsigned int axis );

	//! Conservative peak host + 16-KiB-aligned Metal working-set bytes (no burner).
	bool FireProductionProjectionWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes );
	//! Includes optional packed burner operands without changing the no-inlet certificate.
	bool FireProductionProjectionWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,bool hasBurner );
	//! Phase 3b (Appendix A §2.2.4, §4.4.2): V2 Metal projection working-set bytes
	//! sized from `manifold` (uses manifold.wordsPerInletFace, never V1 literals).
	bool FireProductionProjectionWorkingSetBytesV2(
		const FireProductionProjectionShape& shape,
		const RISE::FireManifoldDescriptor& manifold,
		std::uint64_t& bytes,
		bool hasBottomInlet );

	//! Certifies max|div(u)-S_div| <= 0.005 * max|u| / L_max.
	bool FireProductionProjectionResidualWithinBand(
		float maximumResidualPerS,
		float maximumVelocityMPerS,
		float domainLengthM,
		bool& withinBand );

	//! Restoration is independently validated against its own characteristic
	//! divergence scale. It deliberately does not borrow the physical
	//! projection's validation result or U/L scale.
	bool FireProductionRestorationProjectionResidualWithinBand(
		float maximumResidualPerS,
		float maximumRestorationTargetPerS,
		bool& withinBand );

	//! Phase 3 (Appendix A §4.3): division-free residual band of a multiphase-escalation
	//! projection (shared by CPU and Metal V2).  Physical: max(0.005 U/L, max(0.005 S_max, tol));
	//! restoration: max(0.005 S_max, tol).
	bool FireProductionMultiphaseProjectionResidualWithinBand(
		float maximumResidualPerS,
		float maximumVelocityMPerS,
		float domainLengthM,
		float maximumTargetPerS,
		float tolerancePerS,
		bool restoration );
	float FireProductionMultiphaseProjectionBand(
		float maximumVelocityMPerS,
		float domainLengthM,
		float maximumTargetPerS,
		float tolerancePerS,
		bool restoration );

	struct FireProductionRestorationPlateauValidation
	{
		double requiredDrainFraction;
		double deliveredDrainFraction;
		double maximumPostResidualPerS;
		bool mechanismPassed;

		FireProductionRestorationPlateauValidation() : requiredDrainFraction(0.0),
			deliveredDrainFraction(0.0),maximumPostResidualPerS(0.0),
			mechanismPassed(false) {}
	};

	//! Certifies that the restoration mechanism does not amplify its residual.
	//! The delivered drain remains a timestep-predictor diagnostic; a regime
	//! campaign separately proves non-secular long-shadow boundedness.
	bool FireProductionRestorationPlateauWithinBand(
		double maximumManifoldGeneration,
		double maximumPreProjectionResidualPerS,
		double maximumPostProjectionResidualPerS,
		FireProductionRestorationPlateauValidation& result );

	//! Preflight validation of shape, 2 GiB cap, boundary pairing, open-head seals,
	//! burner operands, periodic seam equality, and finiteness/positivity.
	bool ValidateFireProductionProjectionRequest(
		const FireProductionProjectionRequest& request,
		std::string* error=0 );

	//! Strict-binary32 comparator implementing the stored P2 schedule.
	bool ProjectFireProductionCPU(
		const FireProductionProjectionRequest& request,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! CPU calibration owner for the 17-cycle pressure-open physical pass used
	//! only inside the two-projection resident composition.
	bool ProjectFireProductionResidentPhysicalCPU(
		const FireProductionProjectionRequest& request,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! CPU calibration mirror of the correction-only restoration invocation.
	//! The request target is an authored divergence increment, not an absolute
	//! final divergence target.
	bool ProjectFireProductionRestorationCPU(
		const FireProductionProjectionRequest& request,
		FireProductionProjectionResult& result,
		std::string* error=0 );

#if defined(__OBJC__) && defined(__APPLE__)
	struct FireProductionMetalProjectionResidentInput
	{
		id<MTLBuffer> gasDensityKGPerM3;
		std::array<id<MTLBuffer>,3> provisionalMomentumKGPerM2S;
		std::array<std::size_t,3> provisionalMomentumByteOffset;
		id<MTLBuffer> divergenceTargetPerS;
		//! Optional immutable Private operand: nx*ny float mask values followed
		//! by nx*ny prescribed mass fluxes. Caller owns validation and lifetime.
		//! The owner binds these exact bytes through its immutable input root.
		id<MTLBuffer> bottomFuelMaskAndMassFlux;
		//! Optional device-issued identity of the exact target surface.  Live
		//! projected-Heun owners must provide it; legacy resident callers leave it
		//! nil and consequently receive no projection publication identity.
		id<MTLBuffer> targetPublicationIdentity;
		//! Device-issued consumer capability for the exact target publication.  An
		//! identity alone is not authority: live owners provide both, and the
		//! projection publication hashes the conjunction.
		id<MTLBuffer> targetConsumerIdentity;
		//! r204 qualified owner placement. This selects lineage-token hashing,
		//! not projection arithmetic; standalone/legacy callers retain v1.
		bool qualifiedOwnerStageTokens=false;
		//! Optional private, device-produced pressure-open authorities. When
		//! present they replace the request's structural placeholder seals.
		id<MTLBuffer> sealedPressureOpenInflow;
		id<MTLBuffer> sealedPressureOpenDynamicPressurePa;

		FireProductionMetalProjectionResidentInput() : gasDensityKGPerM3(nil),
			divergenceTargetPerS(nil),bottomFuelMaskAndMassFlux(nil),
			targetPublicationIdentity(nil),targetConsumerIdentity(nil),
			sealedPressureOpenInflow(nil),sealedPressureOpenDynamicPressurePa(nil)
		{
			provisionalMomentumKGPerM2S.fill(nil);
			provisionalMomentumByteOffset.fill(0u);
		}
	};

	struct FireProductionMetalProjectionResidentState
	{
		id<MTLBuffer> pressurePa;
		id<MTLBuffer> pressureOpenInflow;
		//! Private device publication.  It hashes the consumed target identity and
		//! every projected full-grid result; it is never synthesized on the host.
		id<MTLBuffer> publicationIdentity;
		std::array<id<MTLBuffer>,3> faceDensityKGPerM3;
		std::array<id<MTLBuffer>,3> momentumKGPerM2S;
		std::array<id<MTLBuffer>,3> velocityMPerS;
		std::array<id<MTLBuffer>,3> provisionalMomentumKGPerM2S;
		std::array<std::size_t,3> provisionalMomentumByteOffset;
		std::array<std::size_t,3> momentumByteOffset;
		bool restoration;

		FireProductionMetalProjectionResidentState() : pressurePa(nil),
			pressureOpenInflow(nil),publicationIdentity(nil),restoration(false)
		{
			faceDensityKGPerM3.fill(nil);momentumKGPerM2S.fill(nil);
			velocityMPerS.fill(nil);provisionalMomentumKGPerM2S.fill(nil);
			provisionalMomentumByteOffset.fill(0u);momentumByteOffset.fill(0u);
		}
	};

	//! Internal full-grid Private-buffer seam for the composed resident P3 step.
	bool ProjectFireProductionMetalResident(
		const FireProductionProjectionRequest& request,
		const FireProductionMetalProjectionResidentInput& input,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! Main physical projection without full-grid terminal staging. The returned
	//! momentum remains Private and is the sole admissible input to the resident
	//! restoration projection.
	bool ProjectFireProductionMetalResidentState(
		const FireProductionProjectionRequest& request,
		const FireProductionMetalProjectionResidentInput& input,
		FireProductionMetalProjectionResidentState& state,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! Terminal resident restoration pass. Its target and validation result are
	//! owned by this invocation and are never shared with the physical pass.
	bool ProjectFireProductionMetalRestorationResident(
		const FireProductionProjectionRequest& request,
		const FireProductionMetalProjectionResidentInput& input,
		id<MTLBuffer> expectedRestorationTargetPerS,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! Correction-only restoration solve that retains its complete Private
	//! result for an in-step scalar corrector. No full grid is staged here.
	bool ProjectFireProductionMetalRestorationResidentState(
		const FireProductionProjectionRequest& request,
		const FireProductionMetalProjectionResidentInput& input,
		id<MTLBuffer> expectedRestorationTargetPerS,
		FireProductionMetalProjectionResidentState& state,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! Performs the sole terminal staging of an immutable retained restoration
	//! state. Publication and an in-step corrector may consume that state
	//! concurrently; both consumers complete before the owner mutates or
	//! releases any retained buffer.
	bool PublishFireProductionMetalRestorationResidentState(
		const FireProductionProjectionRequest& request,
		const FireProductionMetalProjectionResidentState& state,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! Phase 3b (Appendix A §4.3, §4.4.2): resident V2 Metal projection with in-place
	//! 19 -> 38 -> 64 V-cycle escalation and per-face V2 bed inlet packing driven by
	//! `manifold` (bottomFuelMaskAndMassFlux carries manifold.wordsPerInletFace * nx * ny floats).
	bool ProjectFireProductionV2MetalResidentState(
		const FireProductionProjectionRequest& request,
		const RISE::FireManifoldDescriptor& manifold,
		const FireProductionMetalProjectionResidentInput& input,
		FireProductionMetalProjectionResidentState& state,
		FireProductionProjectionResult& result,
		std::string* error=0 );
#endif

	//! Metal-resident implementation of the same fixed P2 schedule.  Platforms
	//! without Metal provide an honest fail-closed definition; there is no CPU
	//! fallback behind this entry point.
	bool ProjectFireProductionMetal(
		const FireProductionProjectionRequest& request,
		FireProductionProjectionResult& result,
		std::string* error=0 );

	//! Phase 3b (Appendix A §4.3, §4.4.2): standalone V2 Metal projection with
	//! §4.3 19 -> 38 -> 64 in-place escalation and §4.4.2 3-word per-face bed inlet.
	bool ProjectFireProductionV2Metal(
		const FireProductionProjectionRequest& request,
		const RISE::FireManifoldDescriptor& manifold,
		FireProductionProjectionResult& result,
		std::string* error=0 );

}

#endif
