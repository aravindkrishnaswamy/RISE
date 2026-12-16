//////////////////////////////////////////////////////////////////////
//
//  FireProductionForceUnsupported.cpp - honest non-Metal force seam
//
//  Fail-closed stub linked on platforms without Apple Metal in place of
//  FireProductionForceMac.mm (and the Metal resident step/owner seams).
//  All Metal force, projected-Heun owner, and resident-step entry points
//  reset outputs and return false rather than silently invoking CPU code.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireProductionForce.h"

#include <new>

namespace RISE
{
	std::string FireProductionForceV2MetalKernelSourceSHA256() { return std::string(); }
	bool FireProductionForceMetalCompactViscousStencil(const FireRunConfig&) { return false; }
	bool FireProductionForceMetalNearWallWale(const FireRunConfig&) { return false; }
	float FireProductionForceMetalHyperVreman(const FireRunConfig&) { return 0.0f; }

	bool BuildFireProductionFrozenForceFieldsMetal(
		const FireProductionFrozenForceRequest&,
		FireProductionFrozenForceResult& result,
		double& deviceElapsedMS,
		std::string* error )
	{
		result=FireProductionFrozenForceResult();deviceElapsedMS=0.0;
		if( error ) try {
			*error="production frozen-force Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool EvaluateFireProductionNonpressureMomentumRHSMetal(
		const FireProductionNonpressureMomentumRHSRequest&,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionNonpressureMomentumRHSResult();
		diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
		if( error ) try {
			*error="production nonpressure momentum Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool EvaluateFireProductionNonpressureMomentumRHSV2Metal(
		const FireProductionNonpressureMomentumRHSRequest&,
		const RISE::FireManifoldDescriptor&,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionNonpressureMomentumRHSResult();
		diagnostics=FireProductionNonpressureMomentumRHSMetalDiagnostics();
		if( error ) try {
			*error="V2 production nonpressure momentum Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool EvaluateFireProductionNonpressureMomentumRHSMetalWithVelocityTrace(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		FireProductionNonpressureMomentumRHSMetalDiagnostics& diagnostics,
		FireProductionForceVelocityTrace& trace,std::string* error)
	{
		trace=FireProductionForceVelocityTrace();
		return EvaluateFireProductionNonpressureMomentumRHSMetal(request,result,diagnostics,error);
	}

	bool FireProductionProjectedHeunMetalOwnerWorkingSetBytes(
		const FireProductionProjectionShape&,std::uint64_t& bytes,bool,bool )
	{
		bytes=0u;return false;
	}

	bool FireProductionProjectedHeunMetalObserverWorkingSetBytes(
		const FireProductionProjectionShape&,std::uint64_t& bytes,bool,bool )
	{
		bytes=0u;return false;
	}

	bool FireProductionProjectedHeunMetalDeviceWorkingSetLimitBytes(
		std::uint64_t& bytes,std::string* error )
	{
		bytes=0u;
		if(error)*error="projected-Heun device admission unavailable: Metal is not linked";
		return false;
	}

	bool AttemptFireProductionProjectedHeunMetalOwner(
		const FireProductionProjectedHeunMetalOwnerRequest&,
		FireProductionProjectedHeunMetalOwnerResult& result,std::string* error )
	{
		result=FireProductionProjectedHeunMetalOwnerResult();
		if( error ) try {
			*error="projected-Heun resident owner unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AttemptFireProductionProjectedHeunResidentStepMetal(
		const FireProductionProjectedHeunMetalOwnerRequest&,
		FireProductionResidentStepResult& result,
		FireProductionProjectedHeunMetalOwnerResult* diagnostics,std::string* error )
	{
		result=FireProductionResidentStepResult();
		if( diagnostics ) *diagnostics=FireProductionProjectedHeunMetalOwnerResult();
		if( error ) try {
			*error="projected-Heun resident step unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AdvanceFireProductionFrozenForceMetal(
		const FireProductionFrozenForceRequest&,
		bool,
		FireProductionFrozenForceAdvanceResult& result,
		FireProductionResidentForceDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionFrozenForceAdvanceResult();
		diagnostics=FireProductionResidentForceDiagnostics();
		if( error ) try {
			*error="production resident frozen-force Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AdvanceFireProductionFrozenForceMetalResidentStateComparator(
		const FireProductionFrozenForceRequest&,
		FireProductionFrozenForceAdvanceResult& result,
		FireProductionResidentForceDiagnostics& diagnostics,
		std::string* error )
	{
		result=FireProductionFrozenForceAdvanceResult();
		diagnostics=FireProductionResidentForceDiagnostics();
		if( error ) try {
			*error="production resident force-state Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AdvanceFireProductionForceProjectionMetal(
		const FireProductionFrozenForceRequest&,
		const std::vector<float>&,
		FireProductionResidentForceProjectionResult& result,
		std::string* error )
	{
		result=FireProductionResidentForceProjectionResult();
		if( error ) try {
			*error="production resident force-projection Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AdvanceFireProductionResidentStepMetal(
		const FireProductionResidentStepRequest&,
		FireProductionResidentStepResult& result,
		std::string* error )
	{
		result=FireProductionResidentStepResult();
		if( error ) try {
			*error="production resident step Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AttemptFireProductionResidentStepMetal(
		const FireProductionResidentStepRequest&,
		FireProductionResidentStepResult& result,
		std::string* error )
	{
		result=FireProductionResidentStepResult();
		if( error ) try {
			*error="production resident step Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AttemptFireProductionCompatibleMomentumDiagnosticMetal(
		const FireProductionResidentStepRequest&,
		FireProductionResidentStepResult& result,
		std::string* error )
	{
		result=FireProductionResidentStepResult();
		if( error ) try {
			*error="production compatible-momentum diagnostic Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool SealFireProductionSingleStageFCTBoundaryState(
		const FireProductionProjectionShape&,
		const std::array<FireProductionProjectionBoundary,6>&,
		FireProductionSingleStageFCTBoundaryState& state,
		std::string* error )
	{
		state.identity=0u;
		if( error ) try {
			*error="production single-stage FCT boundary seal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AttemptFireProductionSingleStageFCTDiagnosticMetal(
		const FireProductionResidentStepRequest&,
		const FireProductionSingleStageFCTBoundaryState&,
		FireProductionSingleStageFCTDiagnosticResult& result,
		std::string* error )
	{
		result=FireProductionSingleStageFCTDiagnosticResult();
		if( error ) try {
			*error="production single-stage FCT diagnostic Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	std::uint64_t FireProductionResidentStepMetalCommandCommitCount()
	{
		return 0u;
	}

	bool CaptureFireProductionPreconstructionResources(
		const FireProductionFrozenSourcePacketSeal&,
		FireProductionPreconstructionResourceSample& sample )
	{
		sample=FireProductionPreconstructionResourceSample();
		return false;
	}

	bool FireProductionProjectedHeunV2MetalAdmitsWorkingSet(
		const FireProductionProjectionShape&,
		const RISE::FireManifoldDescriptor&,
		bool,bool,
		std::uint64_t& certifiedBytes,
		std::uint64_t& deviceLimitBytes,
		std::string* error )
	{
		certifiedBytes=0u;deviceLimitBytes=0u;
		if( error ) try {
			*error="V2 Metal projected-Heun admission unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool AttemptFireProductionProjectedHeunV2StepMetal(
		const FireProductionProjectedHeunV2Request&,
		const RISE::FireManifoldDescriptor&,
		bool,
		FireProductionProjectedHeunV2Result& result,
		std::string* error )
	{
		result=FireProductionProjectedHeunV2Result();
		if( error ) try {
			*error="V2 Metal projected-Heun step unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}
}
