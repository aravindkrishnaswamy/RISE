//////////////////////////////////////////////////////////////////////
//
//  FireProductionAdvectionUnsupported.cpp - honest non-Metal remap seam
//
//  Fail-closed stub linked on platforms without Apple Metal in place of
//  FireProductionAdvectionMac.mm. Every Metal remap, palindrome, FCT,
//  EOS, target-lineage, and digest entry point resets its output and
//  returns false without silently falling back to the CPU oracle.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireProductionAdvection.h"
#include "FireProductionTransport.h"

#include <new>

namespace RISE
{
	bool RemapFireProductionMetal( const FireProductionRemapRequest&,
		FireProductionRemapResult& result, std::string* error )
	{
		result=FireProductionRemapResult();
		if( error ) try {
			*error="production fire Metal remap unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) {}
		return false;
	}

	bool RemapFireProductionCellPalindromeMetal(
		const FireProductionCellPalindromeRequest&,
		FireProductionCellPalindromeResult& result, std::string* error )
	{
		result=FireProductionCellPalindromeResult();
		if( error ) try {
			*error="production fire Metal palindrome unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) {}
		return false;
	}

	bool RemapFireProductionCellPalindromeMetalResidentComparator(
		const FireProductionCellPalindromeRequest&,
		FireProductionCellPalindromeResult& result, std::string* error )
	{
		result=FireProductionCellPalindromeResult();
		if( error ) try {
			*error="production resident Metal palindrome unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) {}
		return false;
	}

	bool RemapFireProductionDualMomentumMetalResidentComparator(
		const FireProductionDualMomentumRequest&,
		FireProductionDualMomentumResult& result,
		std::string* structuredError )
	{
		result=FireProductionDualMomentumResult();
		if( structuredError ) try {
			*structuredError="production resident dual Metal unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { structuredError->clear(); }
		return false;
	}

	bool RemapFireProductionPeriodicDualMomentumMetal(
		const FireProductionPeriodicDualMomentumRequest&,
		FireProductionPeriodicDualMomentumResult& result, std::string* error )
	{
		result=FireProductionPeriodicDualMomentumResult();
		if( error ) try {
			*error="production resident periodic dual remap unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) {}
		return false;
	}

	bool EvaluateFireProductionScalarFCTMetalStageDiagnostic(
		const FireProductionScalarFCTRequest&,
		const FireProductionScalarFCTRequest&,
		FireProductionScalarFCTMetalStageDiagnosticResult& result,
		std::string* error )
	{
		result=FireProductionScalarFCTMetalStageDiagnosticResult();
		if( error ) try {
			*error="production scalar FCT Metal-stage diagnostic unavailable: Metal is not built on this platform";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool EvaluateFireProductionResidentTransportMetalComparator(
		const FireProductionResidentTransportComparatorRequest&,
		FireProductionResidentTransportComparatorResult& result,std::string* error,
		const FireRunConfig* )
	{
		result=FireProductionResidentTransportComparatorResult();
		if( error ) try {
			*error="production resident transport Metal unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool EvaluateFireProductionResidentPhysicalFluxMetalComparator(
		const FireProductionResidentPhysicalFluxComparatorRequest&,
		FireProductionResidentPhysicalFluxComparatorResult& result,std::string* error,
		const FireRunConfig* )
	{
		result=FireProductionResidentPhysicalFluxComparatorResult();
		if( error ) try {
			*error="production resident physical-flux Metal unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool FireProductionResidentEOSCandidateMetalWorkingSetBytes(
		const FireProductionProjectionShape&,std::uint64_t& bytes,bool )
	{
		bytes=0u;return false;
	}

	bool EvaluateFireProductionResidentEOSCandidateMetalComparator(
		const FireProductionResidentEOSCandidateComparatorRequest&,
		FireProductionResidentEOSCandidateComparatorResult& result,std::string* error,
		const FireRunConfig* )
	{
		result=FireProductionResidentEOSCandidateComparatorResult();
		if( error ) try {
			*error="production resident EOS Metal unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool FireProductionResidentTargetLineageMetalWorkingSetBytes(
		const FireProductionProjectionShape&,std::uint64_t& bytes,bool )
	{
		bytes=0u;return false;
	}

	bool FireProductionResidentTargetLineageLiveIncrementWorkingSetBytes(
		const FireProductionProjectionShape&,std::uint64_t& bytes )
	{
		bytes=0u;return false;
	}

	bool EvaluateFireProductionResidentTargetLineageMetalComparator(
		const FireProductionResidentTargetLineageComparatorRequest&,
		FireProductionResidentTargetLineageComparatorResult& result,std::string* error,
		const FireRunConfig* )
	{
		result=FireProductionResidentTargetLineageComparatorResult();
		if( error ) try {
			*error="production resident target-lineage Metal unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool EvaluateFireProductionEOSEnergyEnclosureMetalDiagnostic(
		const std::array<float,9>&,const std::array<float,2>&,bool,
		std::array<std::array<float,4>,8>& output,std::string& shaderSHA256,std::string* error )
	{
		output=std::array<std::array<float,4>,8>();
		shaderSHA256.clear();
		if( error ) try {
			*error="production EOS energy-enclosure Metal diagnostic unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	bool EvaluateFireProductionEOSTemperatureMetalDiagnostic(
		const std::array<float,9>&,unsigned int,float& temperature,bool& accepted,
		std::string& shaderSHA256,std::string* error,float* alternateTemperature,
		std::array<std::array<float,4>,2>* tangentPaths )
	{
		temperature=0.0f;
		accepted=false;
		shaderSHA256.clear();
		if( alternateTemperature ) *alternateTemperature=0.0f;
		if( tangentPaths ) *tangentPaths=std::array<std::array<float,4>,2>();
		if( error ) try {
			*error="production EOS temperature Metal diagnostic unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	// FireProductionAdvection.cpp provides this fallback for non-Apple builds;
	// Apple builds without Metal need the same honest refusal here.
	bool FireProductionPayloadDigestMetal(const std::vector<unsigned char>&,
		unsigned int,FireProductionPayloadDigestV2& result,double& deviceMS,
		std::string* error,unsigned int)
	{
		result=FireProductionPayloadDigestV2();
		deviceMS=0.0;
		if( error ) try {
			*error="digest-v2 Metal device unavailable: Metal is not linked";
		} catch( const std::bad_alloc& ) { error->clear(); }
		return false;
	}

	// The Metal build defines this autorelease-pool RED in
	// FireProductionAdvectionMac.mm; without Metal there is no pool to exercise.
	bool FireProductionProjectedHeunPoolAllocationFailureRED()
	{
		return false;
	}

	// M8 (non-Metal link of FireProductionCalibrationTest): the same decision as
	// FireProductionAdvectionMac.mm, which owns it in the Metal build.
	bool FireProductionDualLayoutPackRequiresSerialOwner(
		const bool auditSerial,const bool legacyLowPriority )
	{
		return auditSerial||legacyLowPriority;
	}

	// Fail-closed in every build, as in FireProductionAdvectionMac.mm.
	bool BuildFireProductionScalarPhysicalFluxPrerequisiteMetal(
		const FireProductionScalarPhysicalFluxPrerequisiteRequest&,
		FireProductionScalarPhysicalFluxPrerequisiteResult& result,std::string* error )
	{
		result=FireProductionScalarPhysicalFluxPrerequisiteResult();
		if(error)*error=
			"production scalar physical-flux Metal prerequisite lacks fp64 identity qualification";
		return false;
	}

	std::string FireProductionSingleStageFCTV2MetalKernelSourceSHA256() { return std::string(); }
	std::string FireProductionTransportV2MetalKernelSourceSHA256() { return std::string(); }
	std::string FireProductionFastModeV2MetalKernelSourceSHA256() { return std::string(); }

	bool EvaluateFireProductionMolecularTransportV2Metal(
		const FireProductionMolecularTransportV2Request&,
		const RISE::FireManifoldDescriptor&,
		FireProductionMolecularTransportV2Result& result,
		std::string* error )
	{
		result=FireProductionMolecularTransportV2Result();
		if(error)try{*error="V2 molecular transport Metal unavailable: Metal is not linked";}catch(const std::bad_alloc&){}
		return false;
	}

	bool BuildFireProductionScalarPhysicalFluxPrerequisiteV2Metal(
		const FireProductionScalarPhysicalFluxPrerequisiteV2Request&,
		const RISE::FireManifoldDescriptor&,
		FireProductionScalarPhysicalFluxPrerequisiteV2Result& result,
		std::string* error )
	{
		result=FireProductionScalarPhysicalFluxPrerequisiteV2Result();
		if(error)try{*error="V2 physical flux Metal unavailable: Metal is not linked";}catch(const std::bad_alloc&){}
		return false;
	}

	bool EvaluateFireProductionScalarFCTV2Metal(
		const FireProductionScalarFCTV2Request&,
		const RISE::FireManifoldDescriptor&,
		FireProductionScalarFCTV2Result& result,
		std::string* error )
	{
		result=FireProductionScalarFCTV2Result();
		if(error)try{*error="V2 scalar FCT Metal unavailable: Metal is not linked";}catch(const std::bad_alloc&){}
		return false;
	}

	bool EvaluateFireProductionEOSV2Metal(
		const FireProductionProjectionShape&,
		const std::vector<float>&,
		const std::string&,
		float,float,
		const RISE::FireManifoldDescriptor&,
		bool,
		std::vector<float>& temperatureK,
		std::vector<float>& pressureRatio,
		std::uint32_t* failureMask,
		std::string* error )
	{
		temperatureK.clear();pressureRatio.clear();
		if(failureMask)*failureMask=0u;
		if(error)try{*error="V2 EOS Metal unavailable: Metal is not linked";}catch(const std::bad_alloc&){}
		return false;
	}

	bool ComposeAndCorrectFireProductionDivergenceTargetV2Metal(
		const FireProductionScalarHeunFluxStageV2&,
		const std::vector<float>&,
		const std::vector<float>&,
		const std::vector<float>&,
		const std::vector<float>&,
		float,
		const RISE::FireManifoldDescriptor&,
		bool,
		std::vector<float>& baseTargetPerS,
		std::vector<float>& correctedTargetPerS,
		std::string* error )
	{
		baseTargetPerS.clear();correctedTargetPerS.clear();
		if(error)try{*error="V2 divergence target Metal unavailable: Metal is not linked";}catch(const std::bad_alloc&){}
		return false;
	}
}
