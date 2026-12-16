//////////////////////////////////////////////////////////////////////
//
//  FireProductionForce.cpp - strict-binary32 production force primitives
//
//  CPU implementation of the staggered MAC nonpressure momentum force
//  operators (Vreman SGS eddy viscosity, Newtonian viscous stress
//  divergence, relative buoyancy, phase-source momentum rate, explicit
//  viscous substepping), monitored-manifold timestep/token/checkpoint
//  authority, and the Section 3.7 coupled projected-Heun CPU owner
//  (R0 predictor, R1 Heun corrector, R2 endpoint projection).
//  Mirrors FireProductionForceMac.mm arithmetic and boundary conventions:
//  cells (z*ny+y)*nx+x; MAC faces x=(nx+1)*ny*nz, y=nx*(ny+1)*nz,
//  z=nx*ny*(nz+1); wall-normal faces zero unless masked lower-z burner.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireProductionForce.h"
#include "FireCase.h"
#include "FireManifoldDescriptor.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

// BEGIN RISE projected-Heun owner test-only link seam.
// Shipped binaries provide no probe definition on ELF/Mach-O and therefore
// resolve this path to false. MSVC's alternate-name fallback likewise resolves
// to the disabled implementation unless a test executable defines the probe.
#if defined(_MSC_VER)
extern "C" bool RISEProjectedHeunOwnerTestFailureProbe(const char*);
extern "C" bool RISEProjectedHeunOwnerTestFailureDisabled(const char*)
{
	return false;
}
#pragma comment(linker,"/alternatename:RISEProjectedHeunOwnerTestFailureProbe=RISEProjectedHeunOwnerTestFailureDisabled")
#define RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE(name) \
	RISEProjectedHeunOwnerTestFailureProbe(name)
#elif defined(__APPLE__)
extern "C" bool RISEProjectedHeunOwnerTestFailureProbe(const char*)
	__attribute__((weak_import));
#define RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE(name) \
	(RISEProjectedHeunOwnerTestFailureProbe&&RISEProjectedHeunOwnerTestFailureProbe(name))
#elif defined(__GNUC__)
extern "C" bool RISEProjectedHeunOwnerTestFailureProbe(const char*)
	__attribute__((weak));
#define RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE(name) \
	(RISEProjectedHeunOwnerTestFailureProbe&&RISEProjectedHeunOwnerTestFailureProbe(name))
#else
#define RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE(name) false
#endif
// END RISE projected-Heun owner test-only link seam.

namespace RISE
{
	namespace
	{
		// Production owns a low-Mach formulation gate, not the binary64 oracle's
		// 1e-3 acceptance detector.  |V(Q)-1| must remain O(M^2) and well below
		// unity; pin 2^-5 exactly.  Fidelity remains a separate oracle contract.
		constexpr double ManifoldLowMachValidityCeiling=0x1p-5;
		constexpr double ManifoldPlateauHeadroom=0x1p-2;
		constexpr double ManifoldPlateauAllowance=
			(1.0-ManifoldPlateauHeadroom)*ManifoldLowMachValidityCeiling;
		constexpr std::uint64_t CheckpointAuthorityDomain=UINT64_C(0x63b96d44f1a72ec8);
		bool Fail( std::string* error, const char* message ) noexcept
		{
			if( error ) try { *error=message; } catch( const std::bad_alloc& ) {}
			return false;
		}

		std::size_t CellIndex( const FireProductionProjectionShape& shape,
			std::size_t x, std::size_t y, std::size_t z )
		{
			return (z*shape.ny+y)*shape.nx+x;
		}

		std::size_t FaceIndex( const FireProductionProjectionShape& shape,
			unsigned int axis, std::size_t x, std::size_t y, std::size_t z )
		{
			if( axis==0u ) return (z*shape.ny+y)*(shape.nx+1u)+x;
			if( axis==1u ) return (z*(shape.ny+1u)+y)*shape.nx+x;
			return (z*shape.ny+y)*shape.nx+x;
		}

		std::size_t AxisExtent( const FireProductionProjectionShape& shape,
			unsigned int axis )
		{
			return axis==0u?shape.nx:(axis==1u?shape.ny:shape.nz);
		}

		bool SameFloatBytes( float first, float second )
		{
			return std::memcmp(&first,&second,sizeof(float))==0;
		}

		std::uint64_t MomentumByteDigest(
			const std::array<std::vector<float>,3>& momentum )
		{
			// FNV-1a over explicitly little-endian binary32 words. This is a fixed,
			// allocation-free diagnostic topology, not a record identity hash.
			std::uint64_t digest=UINT64_C(14695981039346656037);
			for( unsigned int axis=0u;axis<3u;++axis ) for( const float value : momentum[axis] ) {
				std::uint32_t bits=0u;
				std::memcpy(&bits,&value,sizeof(bits));
				for( unsigned int byte=0u;byte<4u;++byte ) {
					digest^=static_cast<unsigned char>(bits>>(8u*byte));
					digest*=UINT64_C(1099511628211);
				}
			}
			return digest;
		}

		bool AcceptedCheckpointStateDigest(
			const FireProductionAcceptedCheckpointStateView& state,
			std::uint64_t& digest,std::string* error,const unsigned int digestVersion )
		{
			digest=0u;
			if(!state.conservativeValues||!state.momentum||!state.velocity||
				state.shape.nx==0u||state.shape.ny==0u||state.shape.nz==0u||
				state.shape.nx>std::numeric_limits<std::size_t>::max()/state.shape.ny||
				state.shape.nx*state.shape.ny>
					std::numeric_limits<std::size_t>::max()/state.shape.nz)
				return Fail(error,"production checkpoint accepted state shape is invalid");
			const std::size_t cellCount=state.shape.CellCount();
			if(cellCount==0u||cellCount>std::numeric_limits<std::size_t>::max()/9u||
				!std::isfinite(state.shape.cellWidthM)||state.shape.cellWidthM<=0.0f||
				state.conservativeValues->size()!=9u*cellCount)
				return Fail(error,"production checkpoint accepted state shape is invalid");
			for(const float value:*state.conservativeValues)
				if(!std::isfinite(value))return Fail(error,
					"production checkpoint accepted conservative state is invalid");
			for(unsigned int axis=0u;axis<3u;++axis){
				const std::size_t faceCount=FireProductionProjectionFaceCount(state.shape,axis);
				if(faceCount==0u||(*state.momentum)[axis].size()!=faceCount||
					(*state.velocity)[axis].size()!=faceCount)return Fail(error,
						"production checkpoint accepted MAC state shape is invalid");
				for(const float value:(*state.momentum)[axis])if(!std::isfinite(value))
					return Fail(error,"production checkpoint accepted momentum is invalid");
				for(const float value:(*state.velocity)[axis])if(!std::isfinite(value))
					return Fail(error,"production checkpoint accepted velocity is invalid");
			}
			digest=digestVersion==1u?FireProductionAcceptedStatePayloadDigest(state.shape,
				*state.conservativeValues,*state.momentum,*state.velocity):
				(digestVersion==2u?FireProductionAcceptedStatePayloadDigestFast(state.shape,
					*state.conservativeValues,*state.momentum,*state.velocity):0u);
			return digest!=0u||Fail(error,
				"production checkpoint accepted state digest is invalid");
		}
	}

	// --- Monitored-manifold checkpoint restoration, timestep, and token authority ---

	bool FireProductionCheckpointManifoldAccess::RestoreValidatedCheckpointFile(
		const std::string& path,const std::uint64_t payloadBytes,
		const std::uint64_t payloadChecksum,const std::uint64_t version,
		const FireProductionAcceptedCheckpointStateView& state,
		const FireProductionAcceptedCheckpointLifecycleView& lifecycle,
		FireProductionAcceptedManifoldObservation& result,std::string* error )
	{
		result.Clear();
		constexpr std::uint64_t RecordBytes=41u;
		if((version!=12u&&version!=13u&&version!=14u&&version!=15u)||payloadBytes<RecordBytes||
			!lifecycle.acceptedTimeStepHistoryS||
			(lifecycle.productionState&&lifecycle.acceptedSteps>0u&&
				(!state.conservativeValues||!state.momentum||!state.velocity)))
			return Fail(error,"production checkpoint manifold record version is invalid");
		std::uint64_t acceptedStateDigest=0u;
		if(lifecycle.productionState&&lifecycle.acceptedSteps>0u&&
			!AcceptedCheckpointStateDigest(state,acceptedStateDigest,error,1u))return false;
		const std::vector<double>& history=*lifecycle.acceptedTimeStepHistoryS;
		if(!std::isfinite(lifecycle.simulationTimeS)||lifecycle.simulationTimeS<0.0||
			(lifecycle.productionState&&(history.size()!=lifecycle.acceptedSteps||
				(lifecycle.acceptedSteps==0u&&(!history.empty()||
					lifecycle.previousStepS!=0.0||lifecycle.lastAcceptedStepS!=0.0))||
				(lifecycle.acceptedSteps>0u&&(history.empty()||
					!std::isfinite(history.back())||history.back()<=0.0||
					history.back()!=lifecycle.previousStepS||
					history.back()!=lifecycle.lastAcceptedStepS)))))
			return Fail(error,"production checkpoint accepted-step lifecycle is invalid");
		double acceptedDurationS=0.0;
		for(const double timeStepS:history){
			if(!std::isfinite(timeStepS)||timeStepS<=0.0)
				return Fail(error,"production checkpoint accepted-step history is invalid");
			acceptedDurationS+=timeStepS;
			if(!std::isfinite(acceptedDurationS))
				return Fail(error,"production checkpoint accepted-step duration is invalid");
		}
		if(lifecycle.productionState&&acceptedDurationS!=lifecycle.simulationTimeS)
			return Fail(error,
				"production checkpoint accepted-step history does not reconstruct simulation time");
		std::ifstream input(path.c_str(),std::ios::binary);
		if(!input)return Fail(error,"cannot reopen production checkpoint authority record");
		std::array<unsigned char,48u> header={{0u}};
		input.read(reinterpret_cast<char*>(header.data()),static_cast<std::streamsize>(header.size()));
		if(!input)return Fail(error,"production checkpoint authority header is incomplete");
		std::uint64_t storedVersion=0u,storedPayloadBytes=0u,storedChecksum=0u;
		std::memcpy(&storedVersion,header.data()+16u,sizeof(storedVersion));
		std::memcpy(&storedPayloadBytes,header.data()+32u,sizeof(storedPayloadBytes));
		std::memcpy(&storedChecksum,header.data()+40u,sizeof(storedChecksum));
		if(storedVersion!=version||storedPayloadBytes!=payloadBytes||
			storedChecksum!=payloadChecksum)return Fail(error,
				"production checkpoint authority header does not match decoded header");
		std::uint64_t checksum=UINT64_C(1469598103934665603);
		std::uint64_t prefixDigest=UINT64_C(1469598103934665603);
		std::array<unsigned char,RecordBytes> record={{0u}};
		std::array<unsigned char,65536u> buffer={{0u}};
		std::uint64_t consumed=0u;
		while(consumed<payloadBytes){
			const std::size_t count=static_cast<std::size_t>(std::min<std::uint64_t>(
				payloadBytes-consumed,buffer.size()));
			input.read(reinterpret_cast<char*>(buffer.data()),static_cast<std::streamsize>(count));
			if(!input)return Fail(error,"production checkpoint authority payload is incomplete");
			for(std::size_t index=0u;index<count;++index){
				const std::uint64_t offset=consumed+index;
				const unsigned char byte=buffer[index];
				checksum^=byte;checksum*=UINT64_C(1099511628211);
				if(offset<payloadBytes-sizeof(std::uint64_t)){
					prefixDigest^=byte;prefixDigest*=UINT64_C(1099511628211);}
				if(offset>=payloadBytes-RecordBytes)
					record[static_cast<std::size_t>(offset-(payloadBytes-RecordBytes))]=byte;
			}
			consumed+=count;
		}
		if(checksum!=payloadChecksum)return Fail(error,
			"production checkpoint authority payload checksum is invalid");
		const bool available=record[0u]!=0u;
		if(record[0u]>1u)return Fail(error,"production checkpoint manifold availability is invalid");
		double timeStepS=0.0,maximumGeneration=0.0,restorationDrainFraction=0.0;
		std::uint64_t storedStateDigest=0u,storedPrefixBinding=0u;
		std::memcpy(&timeStepS,record.data()+1u,sizeof(timeStepS));
		std::memcpy(&maximumGeneration,record.data()+9u,sizeof(maximumGeneration));
		std::memcpy(&restorationDrainFraction,record.data()+17u,sizeof(restorationDrainFraction));
		std::memcpy(&storedStateDigest,record.data()+25u,sizeof(storedStateDigest));
		std::memcpy(&storedPrefixBinding,record.data()+33u,sizeof(storedPrefixBinding));
		if(storedPrefixBinding!=(prefixDigest^CheckpointAuthorityDomain))return Fail(error,
			"production checkpoint manifold record is not bound to the complete payload");
		if(available){
			if(!lifecycle.productionState||lifecycle.acceptedSteps==0u||
				!std::isfinite(timeStepS)||timeStepS<=0.0||
				!std::isfinite(maximumGeneration)||maximumGeneration<0.0||
				!std::isfinite(restorationDrainFraction)||restorationDrainFraction<0.0||
				restorationDrainFraction>1.0||timeStepS!=lifecycle.previousStepS||
				timeStepS!=lifecycle.lastAcceptedStepS||storedStateDigest==0u||
				storedStateDigest!=acceptedStateDigest)return Fail(error,
					"production checkpoint accepted observation does not match accepted state");
			result.available_=true;result.timeStepS_=timeStepS;
			result.maximumGeneration_=maximumGeneration;
			result.restorationDrainFraction_=restorationDrainFraction;
			result.acceptedStateDigest_=storedStateDigest;
			result.acceptedStateDigestVersion_=1u;
			return true;
		}
		if(timeStepS!=0.0||maximumGeneration!=0.0||restorationDrainFraction!=0.0||
			storedStateDigest!=0u||(lifecycle.productionState&&lifecycle.acceptedSteps!=0u))
			return Fail(error,
				"production checkpoint lacks accepted manifold authority after an accepted step");
		return true;
	}

	bool SelectFireProductionStableTimeStep(
		const double cellWidthM,
		const double maximumVelocityMPerS,
		const double maximumPositiveReducedGravityMPerS2,
		const double maximumKinematicTransportM2PerS,
		const double previousStepS,
		const FireProductionAcceptedCheckpointStateView& currentAcceptedState,
		const FireProductionAcceptedManifoldObservation& previousManifold,
		FireProductionStableTimeStep& result,
		std::string* error )
	{
		result=FireProductionStableTimeStep();
		if( !std::isfinite(cellWidthM)||cellWidthM<=0.0||
			!std::isfinite(maximumVelocityMPerS)||maximumVelocityMPerS<0.0||
			!std::isfinite(maximumPositiveReducedGravityMPerS2)||
			maximumPositiveReducedGravityMPerS2<0.0||
			!std::isfinite(maximumKinematicTransportM2PerS)||
			maximumKinematicTransportM2PerS<0.0||!std::isfinite(previousStepS)||
			previousStepS<0.0 ) return Fail(error,"production timestep inputs are invalid");
		std::uint64_t currentAcceptedStateDigest=0u;
		if( previousManifold.available_ ) {
			if(!AcceptedCheckpointStateDigest(currentAcceptedState,
				currentAcceptedStateDigest,error,
				previousManifold.acceptedStateDigestVersion_))return false;
			if( previousStepS<=0.0||!std::isfinite(previousManifold.timeStepS_)||
				previousManifold.timeStepS_<=0.0||previousManifold.timeStepS_!=previousStepS||
				!std::isfinite(previousManifold.maximumGeneration_)||
				previousManifold.maximumGeneration_<0.0||
				!std::isfinite(previousManifold.restorationDrainFraction_)||
				previousManifold.restorationDrainFraction_<0.0||
				previousManifold.restorationDrainFraction_>1.0||
				previousManifold.acceptedStateDigest_==0u||
				previousManifold.acceptedStateDigest_!=currentAcceptedStateDigest )
				return Fail(error,"production accepted manifold metadata is invalid");
		} else if( previousStepS>0.0||currentAcceptedState.conservativeValues||
			currentAcceptedState.momentum||currentAcceptedState.velocity ) {
			return Fail(error,"production manifold metadata is unavailable after the first step");
		} else if( previousManifold.timeStepS_!=0.0||
			previousManifold.maximumGeneration_!=0.0||
			previousManifold.restorationDrainFraction_!=0.0 ) {
			return Fail(error,"production manifold metadata is partial");
		}
		result.seconds=std::numeric_limits<double>::infinity();
		result.activeLimit="unbounded_static_state";
		auto accept=[&]( const double candidate, const char* label ) {
			if( candidate<result.seconds ) { result.seconds=candidate;result.activeLimit=label; }
		};
		if( maximumVelocityMPerS>0.0 )
			accept(0.5*cellWidthM/maximumVelocityMPerS,"advective_CFL");
		if( maximumPositiveReducedGravityMPerS2>0.0 ) accept(
			0.5*std::sqrt(2.0*cellWidthM/maximumPositiveReducedGravityMPerS2),
			"buoyant_acceleration");
		if( maximumKinematicTransportM2PerS>0.0 ) accept(
			cellWidthM*cellWidthM/(8.0*maximumKinematicTransportM2PerS),
			"explicit_diffusion");
		if( previousStepS>0.0 ) accept(1.1*previousStepS,"growth_limit");
		if( previousManifold.available_&&previousManifold.maximumGeneration_>0.0 ) {
			double candidate=0.0;
			if(!DeriveFireProductionManifoldTimeStep(previousManifold.timeStepS_,
				previousManifold.maximumGeneration_,previousManifold.restorationDrainFraction_,
				candidate,error))return false;
			accept(candidate,"manifold_plateau");
		}
		return (result.seconds>0.0&&!std::isnan(result.seconds))||
			Fail(error,"production timestep selection failed");
	}

	bool DeriveFireProductionManifoldTimeStep(
		const double previousStepS,const double maximumGeneration,
		const double restorationDrainFraction,double& timeStepS,std::string* error )
	{
		timeStepS=0.0;
		if(!std::isfinite(previousStepS)||previousStepS<=0.0||
			!std::isfinite(maximumGeneration)||maximumGeneration<=0.0||
			!std::isfinite(restorationDrainFraction)||restorationDrainFraction<0.0||
			restorationDrainFraction>1.0)return Fail(error,"production manifold predictor inputs are invalid");
		timeStepS=previousStepS*(ManifoldPlateauAllowance*
			restorationDrainFraction)/maximumGeneration;
		return (std::isfinite(timeStepS)&&timeStepS>0.0)||
			Fail(error,"production manifold timestep is invalid");
	}

	bool DeriveFireProductionInitialManifoldTimeStep(
		const double auditTimeStepS,const double auditMaximumGeneration,
		double& timeStepS,std::string* error )
	{
		timeStepS=0.0;
		if(!std::isfinite(auditTimeStepS)||auditTimeStepS<=0.0||
			!std::isfinite(auditMaximumGeneration)||auditMaximumGeneration<=0.0)
			return Fail(error,"production initial manifold calibration is invalid");
		timeStepS=auditTimeStepS*ManifoldPlateauAllowance/auditMaximumGeneration;
		return (std::isfinite(timeStepS)&&timeStepS>0.0)||
			Fail(error,"production initial manifold timestep is invalid");
	}

	bool DeriveFireProductionAdvectiveAnomalyTarget(
		const double beginningDeviation,const double predictedDeviation,
		const double representedTimeStepS,const double inheritedTargetPerS,
		double& correctedTargetPerS,std::string* error )
	{
		correctedTargetPerS=0.0;
		if(!std::isfinite(beginningDeviation)||!std::isfinite(predictedDeviation)||
			!std::isfinite(representedTimeStepS)||representedTimeStepS<=0.0||
			!std::isfinite(inheritedTargetPerS))return Fail(error,
				"production advective anomaly target inputs are invalid");
		correctedTargetPerS=inheritedTargetPerS+
			(predictedDeviation-beginningDeviation)/representedTimeStepS;
		return std::isfinite(correctedTargetPerS)||Fail(error,
			"production advective anomaly target is invalid");
	}

	bool DeriveFireProductionManifoldTailTarget(
		const std::vector<double>& beginningDeviationPerCell,
		const double representedTimeStepS,const double cellWidthM,
		FireProductionManifoldTailTarget& result,std::string* error,
		const double engagementThreshold )
	{
		result=FireProductionManifoldTailTarget();
		constexpr double DynamicsValidityBound=0x1p-2;
		if(beginningDeviationPerCell.empty()||!std::isfinite(representedTimeStepS)||
			representedTimeStepS<=0.0||!std::isfinite(cellWidthM)||cellWidthM<=0.0||
			!std::isfinite(engagementThreshold)||engagementThreshold<=0.0||
			engagementThreshold>=DynamicsValidityBound)
			return Fail(error,"production manifold tail target metadata is invalid");
		result.divergenceTargetPerS.resize(beginningDeviationPerCell.size(),0.0f);
		for(std::size_t cell=0u;cell<beginningDeviationPerCell.size();++cell){
			const double deviation=beginningDeviationPerCell[cell];
			const double magnitude=std::fabs(deviation);
			if(!std::isfinite(deviation)||magnitude>DynamicsValidityBound){
				result=FireProductionManifoldTailTarget();
				return Fail(error,
					"production manifold beginning deviation exceeds dynamics bound");
			}
			if(magnitude<=engagementThreshold)continue;
			if(result.outlierCellCount==std::numeric_limits<std::uint32_t>::max()){
				result=FireProductionManifoldTailTarget();
				return Fail(error,"production manifold tail population overflows");
			}
			const double excess=magnitude-engagementThreshold;
			// Positive production divergence increases this EOS-volume observable;
			// the restoration target must therefore oppose the signed tail excess.
			const double target=-std::copysign(excess/representedTimeStepS,deviation);
			const float represented=static_cast<float>(target);
			if(!std::isfinite(target)||!std::isfinite(represented)){
				result=FireProductionManifoldTailTarget();
				return Fail(error,"production manifold tail target is not representable");
			}
			result.divergenceTargetPerS[cell]=represented;
			++result.outlierCellCount;
			result.excessSum+=excess;
			result.maximumTargetMagnitudePerS=std::max(
				result.maximumTargetMagnitudePerS,std::fabs(static_cast<double>(represented)));
		}
		const double cellVolume=cellWidthM*cellWidthM*cellWidthM;
		result.drainedVolumeM3=result.excessSum*cellVolume;
		if(!std::isfinite(result.excessSum)||!std::isfinite(result.drainedVolumeM3)){
			result=FireProductionManifoldTailTarget();
			return Fail(error,"production manifold tail volume is invalid");
		}
		return true;
	}

	bool FireProductionResidentStepEligibleForAcceptedManifoldToken(
		const FireProductionResidentStepResult& value )
	{
		if(!value.manifoldDiagnosticsMonitored||!value.projection.validationPassed||
			!value.manifoldPlateauPassed||!std::isfinite(value.maximumManifoldGeneration))
			return false;
		const bool common=value.conservativeProducerPrecision==
			FireStateProducerPrecision::Binary32&&
			value.interstageFullGridTransferCount==0u&&
			value.manifoldMapCellCount==value.acceptedShape.CellCount()&&
			value.manifoldFullGridDeviceToHostTransferCount==0u&&
			std::isfinite(value.maximumAcceptedManifoldDeviation)&&
			value.maximumAcceptedManifoldDeviation>=0.0&&
			std::isfinite(value.acceptedManifoldDeviationP95)&&
			std::isfinite(value.acceptedManifoldDeviationP50)&&
			value.acceptedManifoldDeviationP50>=0.0&&
			value.acceptedManifoldDeviationP95>=value.acceptedManifoldDeviationP50&&
			value.maximumAcceptedManifoldDeviation>=value.acceptedManifoldDeviationP95&&
			value.manifoldAllowanceExceeded==
				(value.maximumAcceptedManifoldDeviation>ManifoldPlateauAllowance)&&
			value.manifoldCeilingExceeded==
				(value.maximumAcceptedManifoldDeviation>ManifoldLowMachValidityCeiling)&&
			std::isfinite(value.maximumPredictedAdvectiveManifoldAnomaly)&&
			value.maximumPredictedAdvectiveManifoldAnomaly>=0.0&&
			value.manifoldStageGeneration[0]==value.maximumManifoldGeneration&&
			value.manifoldStageGeneration[1]==0.0&&value.manifoldStageGeneration[2]==0.0;
		if(!common)return false;
		if(!value.manifoldDynamicsBoundPassed||!std::isfinite(value.manifoldTailExcessSum)||
			value.manifoldTailExcessSum<0.0||!std::isfinite(value.manifoldTailDrainedVolumeM3)||
			value.manifoldTailDrainedVolumeM3<0.0||
			value.manifoldTailRestorationApplied!=(value.manifoldTailCellCount>0u))return false;
		if(value.projectedHeunOwnerIdentity!=0u)return !value.manifoldPlateauEnforced&&
			value.projection.validationPassed&&value.physicalProjection.validationPassed&&
			value.residentProjectionInvocationCount>=3u&&value.terminalStagingCount==1u&&
			value.manifoldScalarDeviceToHostTransferCount==1u&&
			value.advectiveAnomalyClosurePassCount==0u&&
			value.requiredRestorationDrainFraction==0.0&&
			value.deliveredRestorationDrainFraction==0.0&&
			value.restorationResidualBandPerS==0.0&&
			!value.manifoldNextTimeStepAvailable&&value.suggestedManifoldTimeStepS==0.0;
		if(value.manifoldPlateauEnforced)return !value.manifoldTailRestorationApplied&&
			value.manifoldTailCellCount==0u&&value.manifoldTailExcessSum==0.0&&
			value.manifoldTailDrainedVolumeM3==0.0&&value.physicalProjection.validationPassed&&
			value.residentProjectionInvocationCount==2u&&
			value.manifoldScalarDeviceToHostTransferCount==2u&&
			(value.advectiveAnomalyClosurePassCount==1u||
				value.advectiveAnomalyClosurePassCount==2u)&&
			!value.manifoldAllowanceExceeded&&!value.manifoldCeilingExceeded;
		if(value.manifoldTailRestorationApplied)return value.physicalProjection.validationPassed&&
			value.projection.validationPassed&&value.residentProjectionInvocationCount==2u&&
			value.manifoldScalarDeviceToHostTransferCount==1u&&
			value.advectiveAnomalyClosurePassCount==0u&&
			value.requiredRestorationDrainFraction==0.0&&
			value.deliveredRestorationDrainFraction==0.0&&
			value.restorationResidualBandPerS==0.0&&
			!value.manifoldNextTimeStepAvailable&&value.suggestedManifoldTimeStepS==0.0;
		return value.manifoldTailCellCount==0u&&value.manifoldTailExcessSum==0.0&&
			value.manifoldTailDrainedVolumeM3==0.0&&value.residentProjectionInvocationCount==1u&&
			value.manifoldScalarDeviceToHostTransferCount==1u&&
			value.advectiveAnomalyClosurePassCount==0u&&
			value.requiredRestorationDrainFraction==0.0&&
			value.deliveredRestorationDrainFraction==0.0&&
			value.restorationResidualBandPerS==0.0&&
			!value.manifoldNextTimeStepAvailable&&value.suggestedManifoldTimeStepS==0.0;
	}

	bool FireProductionEulerianGenerationHasMaterialAuthority(
		const std::vector<double>& beginningManifoldDeviationPerCell,
		const std::array<std::vector<float>,3>& frozenTransportVelocityMPerS )
	{
		// terminal-beginning is a material-generation observable only when the
		// beginning field is identically zero or transport is identically at rest.
		// Once a nonuniform plateau moves, translation contributes to the Eulerian
		// difference and a transported baseline is required for timestep authority.
		if(beginningManifoldDeviationPerCell.empty())return false;
		if(std::all_of(
			beginningManifoldDeviationPerCell.begin(),
			beginningManifoldDeviationPerCell.end(),
			[](const double value){return value==0.0;}))return true;
		for(const std::vector<float>& axis:frozenTransportVelocityMPerS){
			if(axis.empty()||!std::all_of(axis.begin(),axis.end(),
				[](const float value){return value==0.0f;}))return false;
		}
		return true;
	}

	bool FireProductionResidentStepResult::AcceptedManifoldTokenMatchesCurrentPayload() const
	{
		FireProductionRestorationPlateauValidation recomputed;
		const bool plateauDiagnosticsValid=!manifoldPlateauEnforced||
			FireProductionRestorationPlateauWithinBand(maximumManifoldGeneration,
				projection.maximumPreProjectionResidualPerS,
				projection.maximumPostProjectionResidualPerS,recomputed);
		const FireProductionAcceptedManifoldToken& token=acceptedManifoldToken_;
		const FireProductionProjectionResult& authorityProjection=
			(manifoldPlateauEnforced||manifoldTailRestorationApplied)?
			physicalProjection:projection;
		return token.available_&&FireProductionResidentStepEligibleForAcceptedManifoldToken(*this)&&
			std::isfinite(representedTimeStepS)&&representedTimeStepS>0.0f&&
			std::isfinite(maximumManifoldGeneration)&&maximumManifoldGeneration>=0.0&&
			std::isfinite(maximumAcceptedManifoldDeviation)&&
			maximumAcceptedManifoldDeviation>=0.0&&
			std::isfinite(acceptedManifoldDeviationP50)&&acceptedManifoldDeviationP50>=0.0&&
			std::isfinite(acceptedManifoldDeviationP95)&&
			acceptedManifoldDeviationP95>=acceptedManifoldDeviationP50&&
			maximumAcceptedManifoldDeviation>=acceptedManifoldDeviationP95&&
			manifoldAllowanceExceeded==
				(maximumAcceptedManifoldDeviation>ManifoldPlateauAllowance)&&
			manifoldCeilingExceeded==
				(maximumAcceptedManifoldDeviation>ManifoldLowMachValidityCeiling)&&
			plateauDiagnosticsValid&&(!manifoldPlateauEnforced||
				(recomputed.mechanismPassed&&
				 requiredRestorationDrainFraction==recomputed.requiredDrainFraction&&
				 deliveredRestorationDrainFraction==recomputed.deliveredDrainFraction&&
				 restorationResidualBandPerS==recomputed.maximumPostResidualPerS&&
				 !manifoldAllowanceExceeded&&!manifoldCeilingExceeded))&&
			token.representedTimeStepS_==static_cast<double>(representedTimeStepS)&&
			token.maximumGeneration_==maximumManifoldGeneration&&
			token.maximumAcceptedDeviation_==maximumAcceptedManifoldDeviation&&
			token.acceptedDeviationP95_==acceptedManifoldDeviationP95&&
			token.acceptedDeviationP50_==acceptedManifoldDeviationP50&&
			token.tailRestorationApplied_==manifoldTailRestorationApplied&&
			token.tailCellCount_==manifoldTailCellCount&&
			token.tailExcessSum_==manifoldTailExcessSum&&
			token.tailDrainedVolumeM3_==manifoldTailDrainedVolumeM3&&
			token.dynamicsBoundPassed_==manifoldDynamicsBoundPassed&&
			token.generationAuthoritative_==manifoldGenerationAuthoritative&&
			token.plateauEnforced_==manifoldPlateauEnforced&&
			token.requiredDrainFraction_==requiredRestorationDrainFraction&&
			token.deliveredDrainFraction_==deliveredRestorationDrainFraction&&
			token.maximumPostResidualPerS_==restorationResidualBandPerS&&
			token.physicalMaximumPreResidualPerS_==
				authorityProjection.maximumPreProjectionResidualPerS&&
			token.physicalMaximumPostResidualPerS_==
				authorityProjection.maximumPostProjectionResidualPerS&&
			// Fast mode does not re-hash the just-produced payload; the checkpoint writer still
			// verifies the accepted-state digest against the state it serializes.
			(token.fastMode_||
			 token.payloadDigest_==FireProductionAcceptedManifoldPayloadDigest(*this))&&
			token.acceptedStateDigestVersion_==2u&&
			(token.fastMode_||
			 token.acceptedStateDigest_==FireProductionAcceptedStatePayloadDigestFast(
				acceptedShape,conservativeValues,projection.momentumKGPerM2S,
				projection.velocityMPerS));
	}

	bool PublishFireProductionAcceptedManifoldObservation(
		const double acceptedStepS,
		FireProductionResidentStepResult& acceptedStep,
		FireProductionAcceptedManifoldObservation& result,
		std::string* error )
	{
		result=FireProductionAcceptedManifoldObservation();
		const FireProductionAcceptedManifoldToken& token=acceptedStep.acceptedManifoldToken_;
		if(!acceptedStep.AcceptedManifoldTokenMatchesCurrentPayload()||
			!std::isfinite(acceptedStepS)||acceptedStepS<=0.0||
			!std::isfinite(acceptedStep.representedTimeStepS)||
			acceptedStep.representedTimeStepS<=0.0f||
			acceptedStepS!=static_cast<double>(acceptedStep.representedTimeStepS)||
			acceptedStep.conservativeProducerPrecision!=FireStateProducerPrecision::Binary32||
			!acceptedStep.projection.validationPassed||
			acceptedStep.interstageFullGridTransferCount!=0u||
			!acceptedStep.manifoldPlateauPassed||
			!acceptedStep.manifoldDiagnosticsMonitored)
			return Fail(error,"production accepted manifold observation is invalid");
		const FireProductionProjectionResult& authorityProjection=
			(acceptedStep.manifoldPlateauEnforced||acceptedStep.manifoldTailRestorationApplied)?
			acceptedStep.physicalProjection:
			acceptedStep.projection;
		if(token.representedTimeStepS_!=acceptedStepS||
			token.maximumGeneration_!=acceptedStep.maximumManifoldGeneration||
			token.maximumAcceptedDeviation_!=acceptedStep.maximumAcceptedManifoldDeviation||
			token.acceptedDeviationP95_!=acceptedStep.acceptedManifoldDeviationP95||
			token.acceptedDeviationP50_!=acceptedStep.acceptedManifoldDeviationP50||
			token.tailRestorationApplied_!=acceptedStep.manifoldTailRestorationApplied||
			token.tailCellCount_!=acceptedStep.manifoldTailCellCount||
			token.tailExcessSum_!=acceptedStep.manifoldTailExcessSum||
			token.tailDrainedVolumeM3_!=acceptedStep.manifoldTailDrainedVolumeM3||
			token.dynamicsBoundPassed_!=acceptedStep.manifoldDynamicsBoundPassed||
			token.generationAuthoritative_!=acceptedStep.manifoldGenerationAuthoritative||
			token.plateauEnforced_!=acceptedStep.manifoldPlateauEnforced||
			token.requiredDrainFraction_!=acceptedStep.requiredRestorationDrainFraction||
			token.deliveredDrainFraction_!=acceptedStep.deliveredRestorationDrainFraction||
			token.maximumPostResidualPerS_!=acceptedStep.restorationResidualBandPerS||
			token.physicalMaximumPreResidualPerS_!=
				authorityProjection.maximumPreProjectionResidualPerS||
			token.physicalMaximumPostResidualPerS_!=
				authorityProjection.maximumPostProjectionResidualPerS||
			(!token.fastMode_&&
			 token.payloadDigest_!=FireProductionAcceptedManifoldPayloadDigest(acceptedStep))||
			token.acceptedStateDigestVersion_!=2u||
			(!token.fastMode_&&
			 token.acceptedStateDigest_!=FireProductionAcceptedStatePayloadDigestFast(
				acceptedStep.acceptedShape,acceptedStep.conservativeValues,
				acceptedStep.projection.momentumKGPerM2S,
				acceptedStep.projection.velocityMPerS)))
			return Fail(error,"production accepted manifold token does not match diagnostics");
		result.available_=true;
		result.timeStepS_=acceptedStepS;
		// Moving, nonuniform fields may publish accepted-state authority, but the
		// Eulerian terminal-minus-beginning maximum must not constrain the next
		// step.  Only the zero-beginning/stationary cases sealed by the producer
		// retain that narrower generation authority.
		result.maximumGeneration_=token.plateauEnforced_&&token.generationAuthoritative_?
			acceptedStep.maximumManifoldGeneration:0.0;
		result.restorationDrainFraction_=token.plateauEnforced_?
			acceptedStep.deliveredRestorationDrainFraction:0.0;
		result.acceptedStateDigest_=token.acceptedStateDigest_;
		result.acceptedStateDigestVersion_=token.acceptedStateDigestVersion_;
		result.residentPayloadDigest_=token.payloadDigest_;
		result.bindsResidentPayload_=true;
		result.fastMode_=token.fastMode_;
		acceptedStep.acceptedManifoldToken_.Clear();
		return true;
	}

	// --- Strict-fp32 Vreman SGS viscosity and explicit viscous substep schedule ---

	// Evaluates Vreman eddy viscosity nu_t = c_v * sqrt(max(0, B_beta) / |alpha|^2)
	// in strict fp32 matching build_stress in FireProductionForceMac.mm.
	bool EvaluateFireProductionVremanEddyViscosity(
		const FireProductionVremanInput& input,
		float& eddyViscosityM2PerS,
		std::string* error )
	{
		eddyViscosityM2PerS=0.0f;
		if( !(input.coefficient>=0.0f)||!std::isfinite(input.coefficient) )
			return Fail(error,"production Vreman coefficient is invalid");
		float alphaSquared=0.0f;
		float beta[3][3]={};
		for( unsigned int i=0u;i<3u;++i ) for( unsigned int j=0u;j<3u;++j ) {
			const float alpha=input.velocityGradientPerS[3u*i+j];
			if( !std::isfinite(alpha) )
				return Fail(error,"production Vreman gradient is nonfinite");
			alphaSquared+=alpha*alpha;
			if( !std::isfinite(alphaSquared) )
				return Fail(error,"production Vreman gradient norm overflowed");
		}
		for( unsigned int m=0u;m<3u;++m ) {
			const float width=input.directionalWidthsM[m];
			if( !(width>0.0f)||!std::isfinite(width) )
				return Fail(error,"production Vreman filter width is invalid");
			const float widthSquared=width*width;
			if( !std::isfinite(widthSquared) )
				return Fail(error,"production Vreman filter width overflowed");
			for( unsigned int i=0u;i<3u;++i ) for( unsigned int j=0u;j<3u;++j ) {
				beta[i][j]+=widthSquared*input.velocityGradientPerS[3u*m+i]*
					input.velocityGradientPerS[3u*m+j];
				if( !std::isfinite(beta[i][j]) )
					return Fail(error,"production Vreman beta tensor overflowed");
			}
		}
		if( alphaSquared==0.0f ) {
			if( error ) error->clear();
			return true;
		}
		const float rawBBeta=
			beta[0][0]*beta[1][1]-beta[0][1]*beta[0][1]+
			beta[0][0]*beta[2][2]-beta[0][2]*beta[0][2]+
			beta[1][1]*beta[2][2]-beta[1][2]*beta[1][2];
		if( !std::isfinite(rawBBeta) )
			return Fail(error,"production Vreman B_beta overflowed");
		const float bBeta=std::max(0.0f,rawBBeta);
		eddyViscosityM2PerS=input.coefficient*std::sqrt(bBeta/alphaSquared);
		if( !(eddyViscosityM2PerS>=0.0f)||!std::isfinite(eddyViscosityM2PerS) ) {
			eddyViscosityM2PerS=0.0f;
			return Fail(error,"production Vreman viscosity is invalid");
		}
		if( error ) error->clear();
		return true;
	}

	bool SelectFireProductionViscousSchedule(
		float timeStepS,
		float outwardLambdaPerS,
		FireProductionViscousSchedule& schedule,
		std::string* error )
	{
		schedule=FireProductionViscousSchedule();
		if( !(timeStepS>0.0f)||!std::isfinite(timeStepS)||
			!(outwardLambdaPerS>=0.0f)||!std::isfinite(outwardLambdaPerS) )
			return Fail(error,"production viscous schedule input is invalid");
		const double infinity=std::numeric_limits<double>::infinity();
		const double work=std::nextafter((static_cast<double>(timeStepS)*
			static_cast<double>(outwardLambdaPerS))*0.5,infinity);
		if( !std::isfinite(work)||work>
			static_cast<double>(std::numeric_limits<std::uint32_t>::max()) )
			return Fail(error,"production viscous schedule overflowed");
		std::uint32_t count=std::max<std::uint32_t>(1u,
			static_cast<std::uint32_t>(std::ceil(work)));
		for( ;; ) {
			if( count>8u ) return Fail(error,
				"production viscous schedule exceeds eight substeps");
			const float substep=timeStepS/static_cast<float>(count);
			const double product=std::nextafter(static_cast<double>(substep)*
				static_cast<double>(outwardLambdaPerS),infinity);
			if( !std::isfinite(substep)||!(substep>0.0f)||!std::isfinite(product) )
				return Fail(error,"production viscous represented substep is invalid");
			if( product<=2.0 ) {
				schedule.substepCount=count;schedule.substepTimeS=substep;
				schedule.outwardWork=work;schedule.representedProductUpper=product;
				if( error ) error->clear();
				return true;
			}
			++count;
		}
	}

	// --- Working-set certificates and frozen-force request validation ---

	bool FireProductionFrozenForceWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes )
	{
		bytes=0u;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u ) return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t allFaces=(nx+1u)*ny*nz+
			nx*(ny+1u)*nz+nx*ny*(nz+1u);
		// Peak includes caller-owned inputs and the local atomic result:
		// 16 cell arrays (2 input, 14 work/result) and 6 face arrays
		// (2 input, velocity work, viscous result, gravity rate, gravity increment).
		bytes=(16u*cells+6u*allFaces)*sizeof(float);
		return true;
	}

	bool FireProductionFrozenForceAdvanceWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes )
	{
		bytes=0u;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u ) return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t allFaces=(nx+1u)*ny*nz+
			nx*(ny+1u)*nz+nx*ny*(nz+1u);
		// At a substep peak the original request, frozen fields, evolving
		// momentum, copied substep request, and atomic substep result/work coexist.
		bytes=(20u*cells+12u*allFaces)*sizeof(float);
		return true;
	}

	bool FireProductionFrozenForceMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes )
	{
		bytes=0u;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u ) return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t faces=(nx+1u)*ny*nz+
			nx*(ny+1u)*nz+nx*ny*(nz+1u);
		const std::uint64_t quantum=UINT64_C(16384);
		auto rounded=[&](std::uint64_t count) -> std::uint64_t {
			const std::uint64_t raw=count*sizeof(float);
			return ((raw+quantum-1u)/quantum)*quantum;
		};
		// Host request, packed face staging, and atomic result: 4C+7F. Metal owns four C buffers,
		// one 3C buffer, one 9C buffer, five F buffers, and one 88-byte record.
		bytes=(4u*cells+7u*faces)*sizeof(float)+4u*rounded(cells)+
			rounded(3u*cells)+rounded(9u*cells)+5u*rounded(faces)+quantum;
		return true;
	}

	bool FireProductionNonpressureMomentumRHSMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes )
	{
		return FireProductionNonpressureMomentumRHSMetalWorkingSetBytes(shape,bytes,false);
	}

	bool FireProductionNonpressureMomentumRHSMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes,
		bool hasBurner )
	{
		bytes=0u;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u ) return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t faces=(nx+1u)*ny*nz+
			nx*(ny+1u)*nz+nx*ny*(nz+1u);
		const std::uint64_t quantum=UINT64_C(16384);
		auto rounded=[&](std::uint64_t count) -> std::uint64_t {
			const std::uint64_t raw=count*sizeof(float);
			return ((raw+quantum-1u)/quantum)*quantum;
		};
		// Caller inputs, packed face staging, and atomic result: 5C+8F.  Metal owns three C and
		// two F uploads; matching Private inputs; face velocity, 3C velocity,
		// 9C stress, eddy/mu, four face-rate fields, six terminal stage fields,
		// and the fixed parameter record.
		bytes=(5u*cells+8u*faces)*sizeof(float)+
			2u*(3u*rounded(cells)+2u*rounded(faces))+
			rounded(faces)+rounded(3u*cells)+rounded(9u*cells)+
			2u*rounded(cells)+4u*rounded(faces)+
			2u*rounded(cells)+4u*rounded(faces)+quantum;
		if(hasBurner)bytes+=nx*ny+2u*((nx*ny+quantum-1u)/quantum)*quantum;
		return true;
	}

	bool FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		const RISE::FireManifoldDescriptor& manifold,
		std::uint64_t& bytes,
		const bool hasBottomInlet,
		const bool hasExternalRate )
	{
		bytes=0u;
		if( !manifold.IsV2()||!manifold.Matches<RISE::FireManifoldV2>() ) return false;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u ) return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t faces=(nx+1u)*ny*nz+nx*(ny+1u)*nz+nx*ny*(nz+1u);
		const std::uint64_t quantum=UINT64_C(16384);
		auto rounded=[&](std::uint64_t count) -> std::uint64_t {
			const std::uint64_t raw=count*sizeof(float);
			return ((raw+quantum-1u)/quantum)*quantum;
		};
		// V2 host inputs/packed/outputs: 4C + 7F (+ 2F if external rate present).
		// Metal uploads + Private inputs: 2*(2C + 2F) (+ 2*F if external rate).
		// Resident intermediates/outputs: faceVelocity (F), cellVelocity (3C), stress (9C),
		// eddy + mu (2C), buoyancy + viscous + combined (3F), terminal stage (2C + 3F), params (1Q).
		bytes=(4u*cells+7u*faces)*sizeof(float)+
			2u*(2u*rounded(cells)+2u*rounded(faces))+
			rounded(faces)+rounded(3u*cells)+rounded(9u*cells)+
			2u*rounded(cells)+3u*rounded(faces)+
			2u*rounded(cells)+3u*rounded(faces)+quantum;
		if( hasExternalRate ) bytes+=2u*faces*sizeof(float)+2u*rounded(faces);
		if( hasBottomInlet ) bytes+=nx*ny+2u*((nx*ny+quantum-1u)/quantum)*quantum;
		return true;
	}

	bool FireProductionProjectedHeunV2MetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		const RISE::FireManifoldDescriptor& manifold,
		std::uint64_t& bytes,
		const bool hasBottomInlet,
		const bool hasExternalRate )
	{
		bytes=0u;
		if( !manifold.IsV2()||!manifold.Matches<RISE::FireManifoldV2>() ) return false;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u ) return false;
		std::uint64_t projBytes=0u,forceBytes=0u;
		if( !FireProductionProjectionWorkingSetBytesV2(shape,manifold,projBytes,hasBottomInlet)||
			!FireProductionNonpressureMomentumRHSV2MetalWorkingSetBytes(
				shape,manifold,forceBytes,hasBottomInlet,hasExternalRate) ) return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t faces=(nx+1u)*ny*nz+nx*(ny+1u)*nz+nx*ny*(nz+1u);
		const std::uint64_t boundaryFaces=2u*(ny*nz+nx*nz+nx*ny);
		const std::uint64_t D=manifold.componentCount;
		const std::uint64_t M=manifold.massStateDimension;
		const std::uint64_t R=manifold.inequalityRows;
		const std::uint64_t quantum=UINT64_C(16384);
		auto rounded=[&](std::uint64_t count) -> std::uint64_t {
			const std::uint64_t raw=count*sizeof(float);
			return ((raw+quantum-1u)/quantum)*quantum;
		};
		auto roundedBytes=[&](std::uint64_t raw) -> std::uint64_t {
			return ((raw+quantum-1u)/quantum)*quantum;
		};
		auto addSafe=[&](std::uint64_t delta) -> bool {
			if( bytes>std::numeric_limits<std::uint64_t>::max()-delta ) return false;
			bytes+=delta;return true;
		};
		// Resident Metal V2 buffers:
		// - Inputs (Private): qBeg(D*C), tBeg(C), srcDelta(D*C), srcDiv(C), mBeg(F)
		// - R0+R1 kept (Private): 2*(2*D*F + 5*F + 2*C + boundaryFaces)
		// - Stage states & FCT/transport/flux/target scratch (Private):
		//   qStar(D*C), qNext(D*C), lowState(D*C), corr(6*D*C), ratio(R*C),
		//   tStar,prStar,tNext,prNext,tCand,prCand,diff,cond,nu,rhoTotTmp,baseT,corrDF(2C),grpDF(2C),target2 (15*C),
		//   advLow(D*F), advDelta(D*F), physMass(M*F), physEnergy(F), physGas(F), physTotTmp(F),
		//   mWork(F), mHeun(F), alpha(F), accGas(F), accTot(F), car0(F), car1(F), adv0(F), adv1(F), momCar(F),
		//   commRate(F), velTmp(F) -> (2*D + M + 15)*F
		// - Upload & terminal staging (Shared, peak of upload vs terminal):
		//   terminal: qNext(D*C), tNext(C), prNext(C), p(C), target0..2(3*C),
		//             mOut(F), uOut(F), rhoF(F), momCar(F), alpha(F), accGas(F), accTot(F), inflow(boundaryFaces)
		// - Fixed tables & prefix cache (thermo, eosDD, transport, projBasis, nullspace, prefix 64 KiB, params): 16*Q
		const std::uint64_t cellPriv=
			6u*rounded(D*cells)+rounded(6u*D*cells)+rounded(R*cells)+23u*rounded(cells);
		const std::uint64_t facePriv=
			6u*rounded(D*faces)+rounded(M*faces)+32u*rounded(faces);
		const std::uint64_t staging=
			rounded(D*cells)+6u*rounded(cells)+7u*rounded(faces)+roundedBytes(boundaryFaces);
		const std::uint64_t tables=16u*quantum+roundedBytes(65536u)+4u*roundedBytes(boundaryFaces);
		const std::uint64_t bedExtra=hasBottomInlet?
			(4u*roundedBytes(nx*ny*sizeof(float)*manifold.wordsPerInletFace)+2u*roundedBytes(nx*ny)):0u;
		const std::uint64_t extExtra=hasExternalRate?2u*rounded(faces):0u;
		if( !addSafe(projBytes)||!addSafe(forceBytes)||!addSafe(cellPriv)||!addSafe(facePriv)||
			!addSafe(staging)||!addSafe(tables)||!addSafe(bedExtra)||!addSafe(extExtra) ) {
			bytes=0u;return false;
		}
		return true;
	}

	bool FireProductionNonpressureMomentumRHSWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes )
	{
		bytes=0u;std::uint64_t nested=0u;
		if(!FireProductionFrozenForceWorkingSetBytes(shape,nested))return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t faces=(nx+1u)*ny*nz+
			nx*(ny+1u)*nz+nx*ny*(nz+1u);
		if(cells>(std::numeric_limits<std::uint64_t>::max()-2u*faces)/3u||
			3u*cells+2u*faces>std::numeric_limits<std::uint64_t>::max()/sizeof(float)||
			nested>std::numeric_limits<std::uint64_t>::max()-
				(3u*cells+2u*faces)*sizeof(float))return false;
		bytes=nested+(3u*cells+2u*faces)*sizeof(float);
		return true;
	}

	bool FireProductionProjectedHeunCPUOwnerWorkingSetBytes(
		const FireProductionProjectionShape& shape,std::uint64_t& bytes,const bool prescribedBottomFlux )
	{
		bytes=0u;
		if(shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u)return false;
		const std::uint64_t cells=static_cast<std::uint64_t>(shape.nx)*shape.ny*shape.nz;
		const std::uint64_t faces=static_cast<std::uint64_t>(shape.nx+1u)*shape.ny*shape.nz+
			static_cast<std::uint64_t>(shape.nx)*(shape.ny+1u)*shape.nz+
			static_cast<std::uint64_t>(shape.nx)*shape.ny*(shape.nz+1u);
		// Request/source retention, two scalar states, three coupled-stage records,
		// accepted/verification scratch, EOS temperatures, immutable callback snapshots,
		// and atomic publication.
		// Deliberately conservative: every vector is charged even when moved between
		// protocol states, so no schedule-dependent alias is needed by the proof.
		if(cells>(std::numeric_limits<std::uint64_t>::max()-97u*faces)/274u||
			274u*cells+97u*faces>std::numeric_limits<std::uint64_t>::max()/sizeof(float))
			return false;
		bytes=(274u*cells+97u*faces)*sizeof(float);
		// Conservatively charge 32 simultaneous copies of authored inlet operands
		// across retained requests, three stage builders and projection scratch.
		if(prescribedBottomFlux)bytes+=32u*(shape.nx*shape.ny*(sizeof(float)+sizeof(unsigned char))+
			9u*sizeof(float));
		return true;
	}

	bool FireProductionResidentForceMetalWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		bool captureIntermediateStates,
		std::uint64_t& bytes )
	{
		bytes=0u;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u ) return false;
		const std::uint64_t nx=shape.nx,ny=shape.ny,nz=shape.nz;
		const std::uint64_t cells=nx*ny*nz;
		const std::uint64_t faces=(nx+1u)*ny*nz+
			nx*(ny+1u)*nz+nx*ny*(nz+1u);
		std::uint64_t padded=1u;
		while( padded<std::max(cells,faces) ) padded*=2u;
		const std::uint64_t quantum=UINT64_C(16384);
		auto rounded=[&](std::uint64_t count) -> std::uint64_t {
			const std::uint64_t raw=count*sizeof(float);
			return ((raw+quantum-1u)/quantum)*quantum;
		};
		// Host caller, packing, and atomic publication coexist with all resident
		// buffers.  Optional snapshots exist once Private and once in terminal
		// Shared staging; neither is present in production execution.
		bytes=(4u*cells+8u*faces)*sizeof(float)+18u*rounded(cells)+
			9u*rounded(faces)+2u*rounded(padded)+3u*quantum;
		if( captureIntermediateStates ) bytes+=16u*rounded(faces);
		return true;
	}

	bool FireProductionResidentForceProjectionWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		std::uint64_t& bytes )
	{
		bytes=0u;std::uint64_t forceBytes=0u,projectionBytes=0u;
		if( !FireProductionResidentForceMetalWorkingSetBytes(shape,false,forceBytes)||
			!FireProductionProjectionWorkingSetBytes(shape,projectionBytes) ) return false;
		const std::uint64_t cells=static_cast<std::uint64_t>(shape.nx)*shape.ny*shape.nz;
		if( cells>std::numeric_limits<std::uint64_t>::max()/sizeof(float) ) return false;
		const std::uint64_t raw=cells*sizeof(float),alignment=UINT64_C(16384);
		if( raw>std::numeric_limits<std::uint64_t>::max()-(alignment-1u) ) return false;
		const std::uint64_t targetAllocation=(raw+alignment-1u)&~(alignment-1u);
		std::uint64_t residentProvisionalStage=0u;
		for( unsigned int axis=0u;axis<3u;++axis ) {
			const std::uint64_t faces=axis==0u?static_cast<std::uint64_t>(shape.nx+1u)*shape.ny*shape.nz:
				(axis==1u?static_cast<std::uint64_t>(shape.nx)*(shape.ny+1u)*shape.nz:
				static_cast<std::uint64_t>(shape.nx)*shape.ny*(shape.nz+1u));
			if( faces>std::numeric_limits<std::uint64_t>::max()/sizeof(float) ) return false;
			const std::uint64_t faceRaw=faces*sizeof(float);
			if( faceRaw>std::numeric_limits<std::uint64_t>::max()-(alignment-1u) ) return false;
			const std::uint64_t allocation=(faceRaw+alignment-1u)&~(alignment-1u);
			if( residentProvisionalStage>std::numeric_limits<std::uint64_t>::max()-allocation )
				return false;
			residentProvisionalStage+=allocation;
		}
		if( forceBytes>std::numeric_limits<std::uint64_t>::max()-projectionBytes||
			forceBytes+projectionBytes>std::numeric_limits<std::uint64_t>::max()-
				2u*targetAllocation||
			forceBytes+projectionBytes+2u*targetAllocation>
				std::numeric_limits<std::uint64_t>::max()-residentProvisionalStage ) return false;
		bytes=forceBytes+projectionBytes+2u*targetAllocation+residentProvisionalStage;return true;
	}

	bool FireProductionResidentStepWorkingSetBytes(
		const FireProductionProjectionShape& shape,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		std::uint64_t& bytes )
	{
		bytes=0u;
		std::uint64_t forceProjectionBytes=0u,restorationProjectionBytes=0u,
			cellBytes=0u,dualBytes=0u,transportIncrementBytes=0u,
			physicalFluxIncrementBytes=0u,eosCandidateIncrementBytes=0u;
		if( !FireProductionResidentForceProjectionWorkingSetBytes(shape,forceProjectionBytes)||
			!FireProductionProjectionWorkingSetBytes(shape,restorationProjectionBytes)||
			!FireProductionCellPalindromeWorkingSetBytes(shape,9u,cellBytes)||
			!FireProductionDualMomentumResidentWorkingSetBytes(shape,boundary,dualBytes)||
			!FireProductionResidentTransportLiveIncrementWorkingSetBytes(
				shape,transportIncrementBytes)||
			!FireProductionResidentPhysicalFluxLiveIncrementWorkingSetBytes(
				shape,physicalFluxIncrementBytes)||
			!FireProductionResidentEOSCandidateLiveIncrementWorkingSetBytes(
				shape,eosCandidateIncrementBytes) )
			return false;
		const std::uint64_t cells=static_cast<std::uint64_t>(shape.nx)*shape.ny*shape.nz;
		const std::uint64_t allFaces=static_cast<std::uint64_t>(shape.nx+1u)*shape.ny*shape.nz+
			static_cast<std::uint64_t>(shape.nx)*(shape.ny+1u)*shape.nz+
			static_cast<std::uint64_t>(shape.nx)*shape.ny*(shape.nz+1u);
		if( cells>(std::numeric_limits<std::uint64_t>::max()-3u*allFaces)/22u ) return false;
		const std::uint64_t extraValues=22u*cells+3u*allFaces;
		const std::uint64_t rawTarget=cells*sizeof(float),alignment=UINT64_C(16384);
		// Six existing manifold allocations plus the exact two-stage binary32
		// quantile scratch (three 65,536-bin uint histograms and six control words).
		const std::uint64_t manifoldAllocationAllowance=55u*alignment;
		if( rawTarget>std::numeric_limits<std::uint64_t>::max()-(alignment-1u) ) return false;
		const std::uint64_t targetAllocation=(rawTarget+alignment-1u)&~(alignment-1u);
		if( extraValues>std::numeric_limits<std::uint64_t>::max()/sizeof(float)||
			forceProjectionBytes>std::numeric_limits<std::uint64_t>::max()-cellBytes||
			forceProjectionBytes+cellBytes>std::numeric_limits<std::uint64_t>::max()-cellBytes||
			forceProjectionBytes+2u*cellBytes>std::numeric_limits<std::uint64_t>::max()-dualBytes||
			forceProjectionBytes+2u*cellBytes+dualBytes>
				std::numeric_limits<std::uint64_t>::max()-extraValues*sizeof(float)||
			forceProjectionBytes+2u*cellBytes+dualBytes+extraValues*sizeof(float)>
				std::numeric_limits<std::uint64_t>::max()-restorationProjectionBytes||
			forceProjectionBytes+2u*cellBytes+dualBytes+extraValues*sizeof(float)+
				restorationProjectionBytes>std::numeric_limits<std::uint64_t>::max()-
					2u*targetAllocation||
			forceProjectionBytes+2u*cellBytes+dualBytes+extraValues*sizeof(float)+
				restorationProjectionBytes+2u*targetAllocation>
					std::numeric_limits<std::uint64_t>::max()-manifoldAllocationAllowance||
			forceProjectionBytes+2u*cellBytes+dualBytes+extraValues*sizeof(float)+
				restorationProjectionBytes+2u*targetAllocation+manifoldAllocationAllowance>
					std::numeric_limits<std::uint64_t>::max()-transportIncrementBytes||
			forceProjectionBytes+2u*cellBytes+dualBytes+extraValues*sizeof(float)+
				restorationProjectionBytes+2u*targetAllocation+manifoldAllocationAllowance+
				transportIncrementBytes>std::numeric_limits<std::uint64_t>::max()-
					physicalFluxIncrementBytes||
			forceProjectionBytes+2u*cellBytes+dualBytes+extraValues*sizeof(float)+
				restorationProjectionBytes+2u*targetAllocation+manifoldAllocationAllowance+
				transportIncrementBytes+physicalFluxIncrementBytes>
					std::numeric_limits<std::uint64_t>::max()-eosCandidateIncrementBytes ) return false;
		bytes=forceProjectionBytes+2u*cellBytes+dualBytes+extraValues*sizeof(float)+
			restorationProjectionBytes+2u*targetAllocation+manifoldAllocationAllowance+
			transportIncrementBytes+physicalFluxIncrementBytes+eosCandidateIncrementBytes;return true;
	}

	bool ValidateFireProductionFrozenForceRequest(
		const FireProductionFrozenForceRequest& request,
		std::string* error )
	{
		const FireProductionProjectionShape& shape=request.shape;
		if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
			shape.nz<4u||shape.nz>1024u||!(shape.cellWidthM>0.0f)||
			!std::isfinite(shape.cellWidthM)||!(request.timeStepS>0.0f)||
			!std::isfinite(request.timeStepS)||!(request.ambientDensityKGPerM3>0.0f)||
			!std::isfinite(request.ambientDensityKGPerM3)||
			!(request.vremanCoefficient>=0.0f)||!std::isfinite(request.vremanCoefficient) )
			return Fail(error,"production frozen-force shape or scalar is invalid");
		for( const float gravity : request.gravityMPerS2 ) if( !std::isfinite(gravity) )
			return Fail(error,"production frozen-force gravity is nonfinite");
		for( unsigned int axis=0u;axis<3u;++axis ) {
			const FireProductionProjectionBoundary lower=request.boundary[2u*axis];
			const FireProductionProjectionBoundary upper=request.boundary[2u*axis+1u];
			if( lower<FireProductionProjectionPeriodic||lower>FireProductionProjectionWall||
				upper<FireProductionProjectionPeriodic||upper>FireProductionProjectionWall||
				((lower==FireProductionProjectionPeriodic)!=(upper==FireProductionProjectionPeriodic)) )
				return Fail(error,"production frozen-force boundary pairing is invalid");
		}
		std::uint64_t workingBytes=0u;
		if( !FireProductionFrozenForceWorkingSetBytes(shape,workingBytes)||
			workingBytes>(UINT64_C(1)<<31u) )
			return Fail(error,"production frozen-force working set exceeds two GiB");
		const std::size_t cells=shape.CellCount();
		if( request.cellGasDensityKGPerM3.size()!=cells||
			request.molecularKinematicViscosityM2PerS.size()!=cells )
			return Fail(error,"production frozen-force cell shape is invalid");
		for( const float density : request.cellGasDensityKGPerM3 )
			if( !(density>0.0f)||!std::isfinite(density) )
				return Fail(error,"production frozen-force cell density is invalid");
		for( const float viscosity : request.molecularKinematicViscosityM2PerS )
			if( !(viscosity>=0.0f)||!std::isfinite(viscosity) )
				return Fail(error,"production frozen-force molecular viscosity is invalid");
		for( unsigned int axis=0u;axis<3u;++axis ) {
			const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
			if( request.faceDensityKGPerM3[axis].size()!=faces||
				request.beginningMomentumKGPerM2S[axis].size()!=faces )
				return Fail(error,"production frozen-force face shape is invalid");
			for( std::size_t face=0u;face<faces;++face ) {
				const float density=request.faceDensityKGPerM3[axis][face];
				const float momentum=request.beginningMomentumKGPerM2S[axis][face];
				if( !(density>0.0f)||!std::isfinite(density)||!std::isfinite(momentum) )
					return Fail(error,"production frozen-force face state is invalid");
				if( !std::isfinite(momentum/density) )
					return Fail(error,"production frozen-force velocity overflowed");
			}
			if( request.boundary[2u*axis]==FireProductionProjectionPeriodic ) {
				const std::size_t extent=AxisExtent(shape,axis);
				const std::size_t firstExtent=AxisExtent(shape,(axis+1u)%3u);
				const std::size_t secondExtent=AxisExtent(shape,(axis+2u)%3u);
				for( std::size_t second=0u;second<secondExtent;++second )
					for( std::size_t first=0u;first<firstExtent;++first ) {
						std::size_t xyz[]={0u,0u,0u};
						xyz[(axis+1u)%3u]=first;xyz[(axis+2u)%3u]=second;
						const std::size_t low=FaceIndex(shape,axis,xyz[0],xyz[1],xyz[2]);
						xyz[axis]=extent;
						const std::size_t high=FaceIndex(shape,axis,xyz[0],xyz[1],xyz[2]);
						if( !SameFloatBytes(request.faceDensityKGPerM3[axis][low],
							request.faceDensityKGPerM3[axis][high])||
							!SameFloatBytes(request.beginningMomentumKGPerM2S[axis][low],
								request.beginningMomentumKGPerM2S[axis][high]) )
							return Fail(error,"production frozen-force periodic face seam differs");
					}
			}
		}
		if( error ) error->clear();return true;
	}

	// --- Staggered MAC viscous stress, relative buoyancy, and phase-source RHS ---

	// Builds cell-centered velocity gradients (no-slip ghost -u on walls,
	// inhomogeneous 2*u_inlet - u_cell on masked bottom burner, copy on open,
	// wrap on periodic), Vreman mu_eff, 3x3 Newtonian stress tensor tau, and
	// staggered MAC face viscous + relative-buoyancy rates.
	static bool BuildFireProductionFrozenForceFieldsImpl(
		const FireProductionFrozenForceRequest& request,
		const std::vector<float>* fixedDynamicViscosityPaS,
		bool propagateAllocationFailure,
		FireProductionFrozenForceResult& result,
		std::string* error,
		const std::vector<unsigned char>* bottomFuelMask=0 )
	{
		result=FireProductionFrozenForceResult();
		try {
			FireProductionFrozenForceResult computed;
			if( !ValidateFireProductionFrozenForceRequest(request,error) ) return false;
			const FireProductionProjectionShape& shape=request.shape;
			if( shape.nx<4u||shape.nx>1024u||shape.ny<4u||shape.ny>1024u||
				shape.nz<4u||shape.nz>1024u||!(shape.cellWidthM>0.0f)||
				!std::isfinite(shape.cellWidthM)||!(request.timeStepS>0.0f)||
				!std::isfinite(request.timeStepS)||!(request.ambientDensityKGPerM3>0.0f)||
				!std::isfinite(request.ambientDensityKGPerM3)||
				!(request.vremanCoefficient>=0.0f)||
				!std::isfinite(request.vremanCoefficient) )
				return Fail(error,"production frozen-force shape or scalar is invalid");
			for( const float gravity : request.gravityMPerS2 ) if( !std::isfinite(gravity) )
				return Fail(error,"production frozen-force gravity is nonfinite");
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const FireProductionProjectionBoundary lower=request.boundary[2u*axis];
				const FireProductionProjectionBoundary upper=request.boundary[2u*axis+1u];
				if( lower<FireProductionProjectionPeriodic||lower>FireProductionProjectionWall||
					upper<FireProductionProjectionPeriodic||upper>FireProductionProjectionWall||
					((lower==FireProductionProjectionPeriodic)!=
					 (upper==FireProductionProjectionPeriodic)) )
					return Fail(error,"production frozen-force boundary pairing is invalid");
			}
			const std::size_t cells=shape.CellCount();
			std::uint64_t workingBytes=0u;
			if( !FireProductionFrozenForceWorkingSetBytes(shape,workingBytes)||
				workingBytes>(UINT64_C(1)<<31u) )
				return Fail(error,"production frozen-force working set exceeds two GiB");
			if( request.cellGasDensityKGPerM3.size()!=cells||
				request.molecularKinematicViscosityM2PerS.size()!=cells )
				return Fail(error,"production frozen-force cell shape is invalid");
			if( fixedDynamicViscosityPaS&&fixedDynamicViscosityPaS->size()!=cells )
				return Fail(error,"production frozen-force fixed-mu shape is invalid");
			for( const float density : request.cellGasDensityKGPerM3 )
				if( !(density>0.0f)||!std::isfinite(density) )
					return Fail(error,"production frozen-force cell density is invalid");
			for( const float viscosity : request.molecularKinematicViscosityM2PerS )
				if( !(viscosity>=0.0f)||!std::isfinite(viscosity) )
					return Fail(error,"production frozen-force molecular viscosity is invalid");
			std::array<std::vector<float>,3> faceVelocity;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
				if( request.faceDensityKGPerM3[axis].size()!=faces||
					request.beginningMomentumKGPerM2S[axis].size()!=faces )
					return Fail(error,"production frozen-force face shape is invalid");
				faceVelocity[axis].resize(faces);
				for( std::size_t face=0u;face<faces;++face ) {
					const float density=request.faceDensityKGPerM3[axis][face];
					const float momentum=request.beginningMomentumKGPerM2S[axis][face];
					if( !(density>0.0f)||!std::isfinite(density)||!std::isfinite(momentum) )
						return Fail(error,"production frozen-force face state is invalid");
					faceVelocity[axis][face]=momentum/density;
					if( !std::isfinite(faceVelocity[axis][face]) )
						return Fail(error,"production frozen-force velocity overflowed");
				}
				const std::size_t extent=AxisExtent(shape,axis);
				const std::size_t firstExtent=AxisExtent(shape,(axis+1u)%3u);
				const std::size_t secondExtent=AxisExtent(shape,(axis+2u)%3u);
				for( std::size_t second=0u;second<secondExtent;++second )
					for( std::size_t first=0u;first<firstExtent;++first ) {
						std::size_t xyz[]={0u,0u,0u};
						xyz[(axis+1u)%3u]=first;xyz[(axis+2u)%3u]=second;
						if( request.boundary[2u*axis]==FireProductionProjectionPeriodic ) {
							xyz[axis]=0u;
							const std::size_t low=FaceIndex(shape,axis,xyz[0],xyz[1],xyz[2]);
							xyz[axis]=extent;
							const std::size_t high=FaceIndex(shape,axis,xyz[0],xyz[1],xyz[2]);
							if( !SameFloatBytes(request.faceDensityKGPerM3[axis][low],
								request.faceDensityKGPerM3[axis][high])||
								!SameFloatBytes(request.beginningMomentumKGPerM2S[axis][low],
									request.beginningMomentumKGPerM2S[axis][high]) )
								return Fail(error,
									"production frozen-force periodic face seam differs");
						}
						if( EffectiveFireBoundary(request.boundary,2u*axis,xyz[2],shape.sideWallMinZ)==FireProductionProjectionWall ) {
							xyz[axis]=0u;
							const bool inlet=axis==2u&&bottomFuelMask&&
								!bottomFuelMask->empty()&&(*bottomFuelMask)[xyz[1]*shape.nx+xyz[0]]!=0u;
							if(!inlet)faceVelocity[axis][FaceIndex(shape,axis,
								xyz[0],xyz[1],xyz[2])]=0.0f;
						}
						if( EffectiveFireBoundary(request.boundary,2u*axis+1u,xyz[2],shape.sideWallMinZ)==FireProductionProjectionWall ) {
							xyz[axis]=extent;faceVelocity[axis][FaceIndex(shape,axis,
								xyz[0],xyz[1],xyz[2])]=0.0f;
						}
					}
			}
			std::array<std::vector<float>,3> cellVelocity;
			for( unsigned int component=0u;component<3u;++component )
				cellVelocity[component].resize(cells);
			for( std::size_t z=0u;z<shape.nz;++z ) for( std::size_t y=0u;y<shape.ny;++y )
				for( std::size_t x=0u;x<shape.nx;++x ) {
					const std::size_t cell=CellIndex(shape,x,y,z);
					const std::size_t xyz[]={x,y,z};
					for( unsigned int component=0u;component<3u;++component ) {
						std::size_t upperXYZ[]={x,y,z};++upperXYZ[component];
						cellVelocity[component][cell]=0.5f*(faceVelocity[component][
							FaceIndex(shape,component,xyz[0],xyz[1],xyz[2])]+
							faceVelocity[component][FaceIndex(shape,component,
								upperXYZ[0],upperXYZ[1],upperXYZ[2])]);
					}
				}
			computed.eddyKinematicViscosityM2PerS.resize(cells);
			computed.effectiveDynamicViscosityPaS.resize(cells);
			std::array<std::array<std::vector<float>,3>,3> stress;
			for( unsigned int i=0u;i<3u;++i ) for( unsigned int j=0u;j<3u;++j )
				stress[i][j].resize(cells);
			for( std::size_t z=0u;z<shape.nz;++z ) for( std::size_t y=0u;y<shape.ny;++y )
				for( std::size_t x=0u;x<shape.nx;++x ) {
					const std::size_t cell=CellIndex(shape,x,y,z);
					const std::size_t coordinate[]={x,y,z};
					float gradient[3][3]={};float divergence=0.0f;
					for( unsigned int derivative=0u;derivative<3u;++derivative ) {
						const std::size_t extent=AxisExtent(shape,derivative);
						for( unsigned int component=0u;component<3u;++component ) {
							float previous=cellVelocity[component][cell];
							float next=cellVelocity[component][cell];
							const FireProductionProjectionBoundary effLo=EffectiveFireBoundary(
								request.boundary,2u*derivative,z,shape.sideWallMinZ);
							const FireProductionProjectionBoundary effHi=EffectiveFireBoundary(
								request.boundary,2u*derivative+1u,z,shape.sideWallMinZ);
							if( coordinate[derivative]>0u ) {
								std::size_t xyz[]={x,y,z};--xyz[derivative];
								previous=cellVelocity[component][CellIndex(shape,xyz[0],xyz[1],xyz[2])];
							} else if( effLo==FireProductionProjectionPeriodic ) {
								std::size_t xyz[]={x,y,z};xyz[derivative]=extent-1u;
								previous=cellVelocity[component][CellIndex(shape,xyz[0],xyz[1],xyz[2])];
							} else if( effLo==FireProductionProjectionWall ){
								const bool inlet=derivative==2u&&component==2u&&bottomFuelMask&&
									!bottomFuelMask->empty()&&(*bottomFuelMask)[y*shape.nx+x]!=0u;
								previous=inlet?2.0f*faceVelocity[2][FaceIndex(shape,2u,x,y,0u)]-
									cellVelocity[component][cell]:-cellVelocity[component][cell];
							}
							if( coordinate[derivative]+1u<extent ) {
								std::size_t xyz[]={x,y,z};++xyz[derivative];
								next=cellVelocity[component][CellIndex(shape,xyz[0],xyz[1],xyz[2])];
							} else if( effHi==FireProductionProjectionPeriodic ) {
								std::size_t xyz[]={x,y,z};xyz[derivative]=0u;
								next=cellVelocity[component][CellIndex(shape,xyz[0],xyz[1],xyz[2])];
							} else if( effHi==FireProductionProjectionWall )
								next=-cellVelocity[component][cell];
							gradient[derivative][component]=(next-previous)/
								(2.0f*shape.cellWidthM);
						}
						divergence+=gradient[derivative][derivative];
					}
					FireProductionVremanInput vreman;
					vreman.coefficient=request.vremanCoefficient;
					vreman.directionalWidthsM.fill(shape.cellWidthM);
					for( unsigned int i=0u;i<3u;++i ) for( unsigned int j=0u;j<3u;++j )
						vreman.velocityGradientPerS[3u*i+j]=gradient[i][j];
					float mu=0.0f;
					if( fixedDynamicViscosityPaS ) {
						computed.eddyKinematicViscosityM2PerS[cell]=0.0f;
						mu=(*fixedDynamicViscosityPaS)[cell];
						if( !(mu>=0.0f)||!std::isfinite(mu) )
							return Fail(error,"production frozen-force fixed mu is invalid");
					} else {
						if( !EvaluateFireProductionVremanEddyViscosity(vreman,
							computed.eddyKinematicViscosityM2PerS[cell],error) ) return false;
						const float effectiveKinematic=
							request.molecularKinematicViscosityM2PerS[cell]+
							computed.eddyKinematicViscosityM2PerS[cell];
						mu=request.cellGasDensityKGPerM3[cell]*effectiveKinematic;
						if( !std::isfinite(effectiveKinematic)||!std::isfinite(mu) )
							return Fail(error,"production frozen-force viscosity overflowed");
					}
					computed.effectiveDynamicViscosityPaS[cell]=mu;
					for( unsigned int component=0u;component<3u;++component )
						for( unsigned int derivative=0u;derivative<3u;++derivative )
							stress[component][derivative][cell]=mu*(
								gradient[derivative][component]+
								gradient[component][derivative]-
								(component==derivative?(2.0f/3.0f)*divergence:0.0f));
				}
			for( unsigned int component=0u;component<3u;++component ) {
				const std::size_t faces=FireProductionProjectionFaceCount(shape,component);
				computed.beginningViscousMomentumRateKGPerM2S2[component].assign(faces,0.0f);
				computed.gravityMomentumRateKGPerM2S2[component].resize(faces);
				computed.gravityMomentumIncrementKGPerM2S[component].resize(faces);
				const std::size_t normalExtent=AxisExtent(shape,component);
				const bool periodicNormal=request.boundary[2u*component]==
					FireProductionProjectionPeriodic;
				const unsigned int firstAxis=(component+1u)%3u,secondAxis=(component+2u)%3u;
				const std::size_t firstExtent=AxisExtent(shape,firstAxis);
				const std::size_t secondExtent=AxisExtent(shape,secondAxis);
				for( std::size_t second=0u;second<secondExtent;++second )
					for( std::size_t first=0u;first<firstExtent;++first )
						for( std::size_t normal=0u;normal<=normalExtent;++normal ) {
							std::size_t xyz[]={0u,0u,0u};xyz[component]=normal;
							xyz[firstAxis]=first;xyz[secondAxis]=second;
							const std::size_t face=FaceIndex(shape,component,xyz[0],xyz[1],xyz[2]);
							if( periodicNormal&&normal==normalExtent ) continue;
							const bool inlet=component==2u&&normal==0u&&bottomFuelMask&&
								!bottomFuelMask->empty()&&(*bottomFuelMask)[xyz[1]*shape.nx+xyz[0]]!=0u;
							const bool prescribedWall=!inlet&&((normal==0u&&EffectiveFireBoundary(request.boundary,2u*component,xyz[2],shape.sideWallMinZ)==
								FireProductionProjectionWall)||(normal==normalExtent&&
								EffectiveFireBoundary(request.boundary,2u*component+1u,xyz[2],shape.sideWallMinZ)==FireProductionProjectionWall));
							computed.gravityMomentumRateKGPerM2S2[component][face]=prescribedWall?
								0.0f:(request.faceDensityKGPerM3[component][face]-
									request.ambientDensityKGPerM3)*request.gravityMPerS2[component];
							computed.gravityMomentumIncrementKGPerM2S[component][face]=prescribedWall?
								0.0f:request.timeStepS*(request.faceDensityKGPerM3[component][face]-
									request.ambientDensityKGPerM3)*request.gravityMPerS2[component];
							if( !std::isfinite(
								computed.gravityMomentumRateKGPerM2S2[component][face])||!std::isfinite(
								computed.gravityMomentumIncrementKGPerM2S[component][face]) )
								return Fail(error,"production frozen-force output is nonfinite");
							if( (normal==0u&&!periodicNormal)||normal==normalExtent ) continue;
							std::size_t leftXYZ[]={xyz[0],xyz[1],xyz[2]};
							leftXYZ[component]=normal==0u?normalExtent-1u:normal-1u;
							const std::size_t left=CellIndex(shape,leftXYZ[0],leftXYZ[1],leftXYZ[2]);
							const std::size_t right=CellIndex(shape,xyz[0],xyz[1],xyz[2]);
							float viscous=(stress[component][component][right]-
								stress[component][component][left])/shape.cellWidthM;
							for( unsigned int derivative=0u;derivative<3u;++derivative ) {
								if( derivative==component ) continue;
								const std::size_t position=xyz[derivative];
								const std::size_t extent=AxisExtent(shape,derivative);
								std::size_t leftPrevious=left,rightPrevious=right;
								std::size_t leftNext=left,rightNext=right;
								const bool hasPrevious=position>0u||request.boundary[2u*derivative]==
									FireProductionProjectionPeriodic;
								const bool hasNext=position+1u<extent||
									request.boundary[2u*derivative+1u]==FireProductionProjectionPeriodic;
								if( hasPrevious ) {
									std::size_t lp[]={leftXYZ[0],leftXYZ[1],leftXYZ[2]};
									std::size_t rp[]={xyz[0],xyz[1],xyz[2]};
									lp[derivative]=position?position-1u:extent-1u;
									rp[derivative]=position?position-1u:extent-1u;
									leftPrevious=CellIndex(shape,lp[0],lp[1],lp[2]);
									rightPrevious=CellIndex(shape,rp[0],rp[1],rp[2]);
								}
								if( hasNext ) {
									std::size_t ln[]={leftXYZ[0],leftXYZ[1],leftXYZ[2]};
									std::size_t rn[]={xyz[0],xyz[1],xyz[2]};
									ln[derivative]=position+1u<extent?position+1u:0u;
									rn[derivative]=position+1u<extent?position+1u:0u;
									leftNext=CellIndex(shape,ln[0],ln[1],ln[2]);
									rightNext=CellIndex(shape,rn[0],rn[1],rn[2]);
								}
								const float distance=(hasPrevious&&hasNext)?
									4.0f*shape.cellWidthM:2.0f*shape.cellWidthM;
								viscous+=(stress[component][derivative][leftNext]+
									stress[component][derivative][rightNext]-
									stress[component][derivative][leftPrevious]-
									stress[component][derivative][rightPrevious])/distance;
							}
							if( !std::isfinite(viscous) )
								return Fail(error,"production frozen-force output is nonfinite");
							computed.beginningViscousMomentumRateKGPerM2S2[component][face]=viscous;
						}
				if( periodicNormal )
					for( std::size_t second=0u;second<secondExtent;++second )
						for( std::size_t first=0u;first<firstExtent;++first ) {
							std::size_t lowXYZ[]={0u,0u,0u};
							lowXYZ[firstAxis]=first;lowXYZ[secondAxis]=second;
							std::size_t highXYZ[]={lowXYZ[0],lowXYZ[1],lowXYZ[2]};
							highXYZ[component]=normalExtent;
							const std::size_t low=FaceIndex(shape,component,
								lowXYZ[0],lowXYZ[1],lowXYZ[2]);
							const std::size_t high=FaceIndex(shape,component,
								highXYZ[0],highXYZ[1],highXYZ[2]);
							computed.beginningViscousMomentumRateKGPerM2S2[component][high]=
								computed.beginningViscousMomentumRateKGPerM2S2[component][low];
							computed.gravityMomentumRateKGPerM2S2[component][high]=
								computed.gravityMomentumRateKGPerM2S2[component][low];
							computed.gravityMomentumIncrementKGPerM2S[component][high]=
								computed.gravityMomentumIncrementKGPerM2S[component][low];
						}
			}
			result=std::move(computed);
			if( error ) error->clear();
			return true;
		} catch( const std::bad_alloc& ) {
			if( propagateAllocationFailure ) throw;
			result=FireProductionFrozenForceResult();
			Fail(error,"production frozen-force allocation failed");
			return false;
		}
	}

	bool BuildFireProductionFrozenForceFieldsCPU(
		const FireProductionFrozenForceRequest& request,
		FireProductionFrozenForceResult& result,
		std::string* error )
	{
		return BuildFireProductionFrozenForceFieldsImpl(request,0,false,result,error);
	}

	// Evaluates stage nonpressure momentum RHS (buoyancy + div(tau) + u_face *
	// I_face(S_gas_phase)) as pure rates (dt = 1) matching the Metal 5-kernel pass.
	bool CanonicalFireProductionExternalMomentumRate(
		const FireProductionProjectionShape& shape,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		const std::vector<unsigned char>& bottomFuelMask,
		const std::array<std::vector<float>,3>& rate,
		std::array<std::vector<float>,3>& canonical,
		std::string* error )
	{
		if(!bottomFuelMask.empty()&&bottomFuelMask.size()!=shape.nx*shape.ny)
			return Fail(error,"external momentum rate burner mask shape is invalid");
		for( unsigned int axis=0u;axis<3u;++axis ) {
			const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
			if( rate[axis].size()!=faces ) return Fail(error,"external momentum rate face shape is invalid");
			canonical[axis]=rate[axis];
			const std::size_t extent=AxisExtent(shape,axis);
			const unsigned int firstAxis=(axis+1u)%3u;
			const unsigned int secondAxis=(axis+2u)%3u;
			const std::size_t firstExtent=AxisExtent(shape,firstAxis);
			const std::size_t secondExtent=AxisExtent(shape,secondAxis);
			const bool periodic=boundary[2u*axis]==FireProductionProjectionPeriodic;
			for( std::size_t second=0u;second<secondExtent;++second )
				for( std::size_t first=0u;first<firstExtent;++first )
					for( std::size_t normal=0u;normal<=extent;++normal ) {
						std::size_t xyz[]={0u,0u,0u};xyz[axis]=normal;
						xyz[firstAxis]=first;xyz[secondAxis]=second;
						const std::size_t face=FaceIndex(shape,axis,xyz[0],xyz[1],xyz[2]);
						float& value=canonical[axis][face];
						if( !std::isfinite(value) ) return Fail(error,"external momentum rate is nonfinite");
						if( value==0.0f ) value=0.0f;
						if( periodic ) {
							if( normal==extent ) {
								std::size_t lowXYZ[]={xyz[0],xyz[1],xyz[2]};lowXYZ[axis]=0u;
								value=canonical[axis][FaceIndex(shape,axis,lowXYZ[0],lowXYZ[1],lowXYZ[2])];
							}
							continue;
						}
						const bool inlet=axis==2u&&normal==0u&&!bottomFuelMask.empty()&&
							bottomFuelMask[xyz[1]*shape.nx+xyz[0]]!=0u;
						const bool prescribedWall=!inlet&&((normal==0u&&EffectiveFireBoundary(boundary,2u*axis,xyz[2],
							shape.sideWallMinZ)==FireProductionProjectionWall)||(normal==extent&&
							EffectiveFireBoundary(boundary,2u*axis+1u,xyz[2],shape.sideWallMinZ)==FireProductionProjectionWall));
						if( prescribedWall ) value=0.0f;
					}
		}
		return true;
	}

	bool EvaluateFireProductionNonpressureMomentumRHSCPU(
		const FireProductionNonpressureMomentumRHSRequest& request,
		FireProductionNonpressureMomentumRHSResult& result,
		std::string* error )
	{
		result=FireProductionNonpressureMomentumRHSResult();
		try {
			const FireProductionProjectionShape& shape=request.force.shape;
			std::uint64_t workingBytes=0u;
			const bool workingSetKnown=
				FireProductionNonpressureMomentumRHSWorkingSetBytes(shape,workingBytes);
			if(workingSetKnown&&workingBytes>(UINT64_C(1)<<31u))return Fail(error,
				"production nonpressure momentum working set exceeds two GiB");
			if( !ValidateFireProductionFrozenForceRequest(request.force,error) ) return false;
			const std::size_t cells=shape.CellCount();
			if(!workingSetKnown)return Fail(error,
				"production nonpressure momentum working set is invalid");
			if(!request.bottomFuelMask.empty()){
				if(request.bottomFuelMask.size()!=shape.nx*shape.ny||
					request.force.boundary[4]!=FireProductionProjectionWall)
					return Fail(error,"production nonpressure momentum burner shape or bed is invalid");
				for(const unsigned char value:request.bottomFuelMask)if(value>1u)
					return Fail(error,"production nonpressure momentum burner mask is nonbinary");
				if(request.bottomFuelMask.size()>(UINT64_C(1)<<31u)-workingBytes)
					return Fail(error,"production nonpressure momentum working set exceeds two GiB");
			}
			if( request.cellGasPhaseSourceRateKGPerM3S.size()!=cells )
				return Fail(error,"production nonpressure momentum phase-source shape is invalid");
			for( const float sourceRate : request.cellGasPhaseSourceRateKGPerM3S )
				if( !std::isfinite(sourceRate) ) return Fail(error,
					"production nonpressure momentum phase-source rate is nonfinite");

			// The shared strict-fp32 force stencil still carries a legacy increment.
			// A unit represented step makes that auxiliary field equal to its direct
			// gravity rate and prevents the stage RHS from inheriting the caller's dt.
			FireProductionFrozenForceRequest fieldRequest=request.force;
			fieldRequest.timeStepS=1.0f;
			FireProductionFrozenForceResult fields;
			if( !BuildFireProductionFrozenForceFieldsImpl(fieldRequest,0,true,fields,error,
				&request.bottomFuelMask) )
				return false;

			FireProductionNonpressureMomentumRHSResult computed;
			computed.eddyKinematicViscosityM2PerS=std::move(
				fields.eddyKinematicViscosityM2PerS);
			computed.effectiveDynamicViscosityPaS=std::move(
				fields.effectiveDynamicViscosityPaS);
			computed.stressMomentumRateKGPerM2S2=std::move(
				fields.beginningViscousMomentumRateKGPerM2S2);
			computed.buoyancyMomentumRateKGPerM2S2=std::move(
				fields.gravityMomentumRateKGPerM2S2);

			const bool hasExternal=!request.externalMomentumRateKGPerM2S2[0].empty()||
				!request.externalMomentumRateKGPerM2S2[1].empty()||
				!request.externalMomentumRateKGPerM2S2[2].empty();
			std::array<std::vector<float>,3> external;
			if( hasExternal&&!CanonicalFireProductionExternalMomentumRate(shape,request.force.boundary,
				request.bottomFuelMask,request.externalMomentumRateKGPerM2S2,external,error) ) return false;
			for( unsigned int axis=0u;axis<3u;++axis ) {
				const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
				computed.phaseSourceMomentumRateKGPerM2S2[axis].assign(faces,0.0f);
				computed.combinedMomentumRateKGPerM2S2[axis].resize(faces);
				const std::size_t extent=AxisExtent(shape,axis);
				const unsigned int firstAxis=(axis+1u)%3u;
				const unsigned int secondAxis=(axis+2u)%3u;
				const std::size_t firstExtent=AxisExtent(shape,firstAxis);
				const std::size_t secondExtent=AxisExtent(shape,secondAxis);
				const bool periodic=request.force.boundary[2u*axis]==
					FireProductionProjectionPeriodic;
				for( std::size_t second=0u;second<secondExtent;++second )
					for( std::size_t first=0u;first<firstExtent;++first )
						for( std::size_t normal=0u;normal<=extent;++normal ) {
							std::size_t xyz[]={0u,0u,0u};xyz[axis]=normal;
							xyz[firstAxis]=first;xyz[secondAxis]=second;
							const std::size_t face=FaceIndex(shape,axis,xyz[0],xyz[1],xyz[2]);
							if( periodic&&normal==extent ) continue;
							const bool inlet=axis==2u&&normal==0u&&!request.bottomFuelMask.empty()&&
								request.bottomFuelMask[xyz[1]*shape.nx+xyz[0]]!=0u;
							const bool prescribedWall=!inlet&&((normal==0u&&EffectiveFireBoundary(request.force.boundary,2u*axis,xyz[2],shape.sideWallMinZ)==
								FireProductionProjectionWall)||(normal==extent&&
								EffectiveFireBoundary(request.force.boundary,2u*axis+1u,xyz[2],shape.sideWallMinZ)==FireProductionProjectionWall));
							float restrictedSource=0.0f;
							if( !prescribedWall ) {
								if( normal>0u ) {
									std::size_t leftXYZ[]={xyz[0],xyz[1],xyz[2]};
									leftXYZ[axis]=normal-1u;
									restrictedSource+=0.5f*request.cellGasPhaseSourceRateKGPerM3S[
										CellIndex(shape,leftXYZ[0],leftXYZ[1],leftXYZ[2])];
								} else if( periodic ) {
									std::size_t leftXYZ[]={xyz[0],xyz[1],xyz[2]};
									leftXYZ[axis]=extent-1u;
									restrictedSource+=0.5f*request.cellGasPhaseSourceRateKGPerM3S[
										CellIndex(shape,leftXYZ[0],leftXYZ[1],leftXYZ[2])];
								}
								if( normal<extent ) {
									std::size_t rightXYZ[]={xyz[0],xyz[1],xyz[2]};
									rightXYZ[axis]=normal;
									restrictedSource+=0.5f*request.cellGasPhaseSourceRateKGPerM3S[
										CellIndex(shape,rightXYZ[0],rightXYZ[1],rightXYZ[2])];
								}
							}
							const float velocity=prescribedWall?0.0f:
								request.force.beginningMomentumKGPerM2S[axis][face]/
								request.force.faceDensityKGPerM3[axis][face];
							const float phaseRate=velocity*restrictedSource;
							float combined=computed.buoyancyMomentumRateKGPerM2S2[axis][face]+
								computed.stressMomentumRateKGPerM2S2[axis][face]+phaseRate;
							// Phase 2: added only when present (a V1 run never executes x + 0.0f),
							// after the V1 sum and on every face, exactly as the Metal owner's
							// add_external_momentum_rate pass does with the same canonical vector
							// (+0 on prescribed faces).
							if( hasExternal ) combined+=external[axis][face];
							if( !std::isfinite(phaseRate)||!std::isfinite(combined) ) return Fail(error,
								"production nonpressure momentum rate overflowed");
							computed.phaseSourceMomentumRateKGPerM2S2[axis][face]=phaseRate;
							computed.combinedMomentumRateKGPerM2S2[axis][face]=combined;
						}
				if( periodic ) for( std::size_t second=0u;second<secondExtent;++second )
					for( std::size_t first=0u;first<firstExtent;++first ) {
						std::size_t lowXYZ[]={0u,0u,0u};
						lowXYZ[firstAxis]=first;lowXYZ[secondAxis]=second;
						std::size_t highXYZ[]={lowXYZ[0],lowXYZ[1],lowXYZ[2]};
						highXYZ[axis]=extent;
						const std::size_t low=FaceIndex(shape,axis,lowXYZ[0],lowXYZ[1],lowXYZ[2]);
						const std::size_t high=FaceIndex(shape,axis,highXYZ[0],highXYZ[1],highXYZ[2]);
						computed.phaseSourceMomentumRateKGPerM2S2[axis][high]=
							computed.phaseSourceMomentumRateKGPerM2S2[axis][low];
						computed.combinedMomentumRateKGPerM2S2[axis][high]=
							computed.combinedMomentumRateKGPerM2S2[axis][low];
					}
			}
			result=std::move(computed);if( error ) error->clear();return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionNonpressureMomentumRHSResult();
			return Fail(error,"production nonpressure momentum allocation failed");
		}
	}

	// Advances face momentum through N explicit viscous substeps with frozen
	// beginning-state mu_eff and face density, then adds relative gravity once.
	bool AdvanceFireProductionFrozenForceCPU(
		const FireProductionFrozenForceRequest& request,
		float outwardLambdaPerS,
		FireProductionFrozenForceAdvanceResult& result,
		std::string* error )
	{
		result=FireProductionFrozenForceAdvanceResult();
		try {
			FireProductionFrozenForceAdvanceResult computed;
			std::uint64_t workingBytes=0u;
			if( !FireProductionFrozenForceAdvanceWorkingSetBytes(
				request.shape,workingBytes)||workingBytes>(UINT64_C(1)<<31u) )
				return Fail(error,
					"production frozen-force advance working set exceeds two GiB");
			if( !BuildFireProductionFrozenForceFieldsImpl(
				request,0,true,computed.frozenFields,error)||
				!SelectFireProductionViscousSchedule(request.timeStepS,
					outwardLambdaPerS,computed.schedule,error) ) return false;
			computed.momentumKGPerM2S=request.beginningMomentumKGPerM2S;
			auto publishBoundaries=[&]() {
				for( unsigned int axis=0u;axis<3u;++axis ) {
					const std::size_t extent=AxisExtent(request.shape,axis);
					const std::size_t firstExtent=AxisExtent(request.shape,(axis+1u)%3u);
					const std::size_t secondExtent=AxisExtent(request.shape,(axis+2u)%3u);
					for( std::size_t second=0u;second<secondExtent;++second )
						for( std::size_t first=0u;first<firstExtent;++first ) {
							std::size_t lowXYZ[]={0u,0u,0u};
							lowXYZ[(axis+1u)%3u]=first;lowXYZ[(axis+2u)%3u]=second;
							std::size_t highXYZ[]={lowXYZ[0],lowXYZ[1],lowXYZ[2]};
							highXYZ[axis]=extent;
							const std::size_t low=FaceIndex(request.shape,axis,
								lowXYZ[0],lowXYZ[1],lowXYZ[2]);
							const std::size_t high=FaceIndex(request.shape,axis,
								highXYZ[0],highXYZ[1],highXYZ[2]);
							if( request.boundary[2u*axis]==FireProductionProjectionPeriodic )
								computed.momentumKGPerM2S[axis][high]=
									computed.momentumKGPerM2S[axis][low];
							if( EffectiveFireBoundary(request.boundary,2u*axis,lowXYZ[2],request.shape.sideWallMinZ)==FireProductionProjectionWall )
								computed.momentumKGPerM2S[axis][low]=0.0f;
							if( EffectiveFireBoundary(request.boundary,2u*axis+1u,highXYZ[2],request.shape.sideWallMinZ)==FireProductionProjectionWall )
								computed.momentumKGPerM2S[axis][high]=0.0f;
						}
				}
			};
			publishBoundaries();
			FireProductionFrozenForceRequest substepRequest=request;
			substepRequest.timeStepS=computed.schedule.substepTimeS;
			substepRequest.gravityMPerS2.fill(0.0f);
			for( std::uint32_t substep=0u;substep<computed.schedule.substepCount;++substep ) {
				substepRequest.beginningMomentumKGPerM2S=computed.momentumKGPerM2S;
				FireProductionFrozenForceResult substepFields;
				if( !BuildFireProductionFrozenForceFieldsImpl(substepRequest,
					&computed.frozenFields.effectiveDynamicViscosityPaS,
					true,substepFields,error) ) return false;
				for( unsigned int axis=0u;axis<3u;++axis )
					for( std::size_t face=0u;face<computed.momentumKGPerM2S[axis].size();++face ) {
						const float value=computed.momentumKGPerM2S[axis][face]+
							computed.schedule.substepTimeS*
							substepFields.beginningViscousMomentumRateKGPerM2S2[axis][face];
						if( !std::isfinite(value) )
							return Fail(error,"production frozen-force substep overflowed");
						computed.momentumKGPerM2S[axis][face]=value;
					}
				publishBoundaries();
				computed.intermediateMomentumByteDigests[
					computed.intermediateMomentumDigestCount++]=
					MomentumByteDigest(computed.momentumKGPerM2S);
				++computed.executedViscousSubstepCount;
			}
			for( unsigned int axis=0u;axis<3u;++axis )
				for( std::size_t face=0u;face<computed.momentumKGPerM2S[axis].size();++face ) {
					const float value=computed.momentumKGPerM2S[axis][face]+
						computed.frozenFields.gravityMomentumIncrementKGPerM2S[axis][face];
					if( !std::isfinite(value) )
						return Fail(error,"production frozen-force gravity update overflowed");
					computed.momentumKGPerM2S[axis][face]=value;
				}
			publishBoundaries();
			result=std::move(computed);
			if( error ) error->clear();
			return true;
		} catch( const std::bad_alloc& ) {
			result=FireProductionFrozenForceAdvanceResult();
			Fail(error,"production frozen-force advance allocation failed");
			return false;
		}
	}

	namespace
	{
		void OwnerHashByte(std::uint64_t& hash,const unsigned char value)
		{
			hash^=static_cast<std::uint64_t>(value);hash*=UINT64_C(1099511628211);
		}

		void OwnerHashUInt64(std::uint64_t& hash,const std::uint64_t value)
		{
			for(unsigned int byte=0u;byte<8u;++byte)
				OwnerHashByte(hash,static_cast<unsigned char>((value>>(8u*byte))&0xffu));
		}

		void OwnerHashFloat(std::uint64_t& hash,const float value)
		{
			std::uint32_t bits=0u;std::memcpy(&bits,&value,sizeof(bits));
			OwnerHashUInt64(hash,bits);
		}

		void OwnerHashFloats(std::uint64_t& hash,const std::vector<float>& values)
		{
			OwnerHashUInt64(hash,values.size());
			if(values.size()<4096u){for(const float value:values)OwnerHashFloat(hash,value);return;}
			// M8c: OwnerHashFloat's bytes (four of the word, four zero) through the sliced
			// FNV (FireProductionFNV1aWords: the same digest).
			std::vector<std::uint64_t> words(values.size());
			for(std::size_t index=0u;index<values.size();++index){
				std::uint32_t bits=0u;std::memcpy(&bits,&values[index],sizeof(bits));words[index]=bits;}
			hash=FireProductionFNV1aWords(hash,words.data(),words.size(),4u,4u);
		}

		void OwnerHashDouble(std::uint64_t& hash,const double value)
		{
			std::uint64_t bits=0u;std::memcpy(&bits,&value,sizeof(bits));
			OwnerHashUInt64(hash,bits);
		}

		std::uint64_t OwnerHeunAlphaIdentity(
			const std::uint64_t attemptIdentity,const std::uint64_t averageIdentity,
			const std::array<std::uint64_t,2>& parents,
			const std::array<std::vector<float>,3>& alpha)
		{
			std::uint64_t hash=UINT64_C(14695981039346656037);
			static const char domain[]="RISE scalar Heun fresh alpha v1";
			for(const unsigned char byte:domain)OwnerHashByte(hash,byte);
			OwnerHashUInt64(hash,attemptIdentity);OwnerHashUInt64(hash,averageIdentity);
			OwnerHashUInt64(hash,parents[0]);OwnerHashUInt64(hash,parents[1]);
			for(const std::vector<float>& axis:alpha){
				OwnerHashUInt64(hash,axis.size());
				for(const float value:axis)OwnerHashDouble(hash,static_cast<double>(value));
			}
			return hash;
		}

		void OwnerHashString(std::uint64_t& hash,const std::string& value)
		{
			OwnerHashUInt64(hash,value.size());
			for(const unsigned char byte:value)OwnerHashByte(hash,byte);
		}

		void OwnerHashFloatAxes(std::uint64_t& hash,
			const std::array<std::vector<float>,3>& values)
		{
			for(const std::vector<float>& axis:values)OwnerHashFloats(hash,axis);
		}

		void OwnerHashShape(std::uint64_t& hash,const FireProductionProjectionShape& value)
		{
			OwnerHashUInt64(hash,value.nx);OwnerHashUInt64(hash,value.ny);
			OwnerHashUInt64(hash,value.nz);OwnerHashFloat(hash,value.cellWidthM);
		}

		void OwnerHashBoundary(std::uint64_t& hash,
			const std::array<FireProductionProjectionBoundary,6>& value)
		{
			for(const FireProductionProjectionBoundary side:value)
				OwnerHashUInt64(hash,static_cast<std::uint8_t>(side));
		}

		void OwnerHashOpenClass(std::uint64_t& hash,
			const std::array<std::vector<unsigned char>,6>& values)
		{
			for(const std::vector<unsigned char>& side:values){
				OwnerHashUInt64(hash,side.size());
				for(const unsigned char value:side)OwnerHashByte(hash,value);
			}
		}

		void OwnerHashProjection(std::uint64_t& hash,
			const FireProductionProjectionResult& value)
		{
			OwnerHashFloatAxes(hash,value.faceDensityKGPerM3);
			OwnerHashFloatAxes(hash,value.velocityMPerS);
			OwnerHashFloatAxes(hash,value.momentumKGPerM2S);
			OwnerHashFloats(hash,value.pressurePa);OwnerHashOpenClass(hash,value.pressureOpenInflow);
			OwnerHashFloat(hash,value.maximumPreProjectionResidualPerS);
			OwnerHashFloat(hash,value.maximumPostProjectionResidualPerS);
			OwnerHashFloat(hash,value.validationBandPerS);
			OwnerHashFloat(hash,value.maximumOpenComplementarityDiscrepancyMPerS);
			OwnerHashFloat(hash,value.removedFineRightHandSideMean);
			OwnerHashUInt64(hash,value.executedVCycleCount);
			OwnerHashUInt64(hash,value.executedJacobiSweepCount);
			OwnerHashUInt64(hash,value.residentUploadStagingCount);
			OwnerHashUInt64(hash,value.residentInterstageDeviceToHostTransferCount);
			OwnerHashUInt64(hash,value.residentTerminalStagingCount);
			OwnerHashUInt64(hash,value.residentCommandCommitCount);
			OwnerHashUInt64(hash,value.residentProjectionInvocationCount);
			OwnerHashUInt64(hash,value.residentCertifiedWorkingSetBytes);
			OwnerHashUInt64(hash,value.residentActualMetalAllocationBytes);
			OwnerHashUInt64(hash,value.validationPassed?1u:0u);
			OwnerHashDouble(hash,value.deviceElapsedMS);
			OwnerHashDouble(hash,value.deviceStartTimeS);
			OwnerHashDouble(hash,value.deviceEndTimeS);
		}

		void OwnerHashFCT(std::uint64_t& hash,const FireProductionScalarFCTResult& value)
		{
			for(const std::size_t offset:value.packedFaceOffset)OwnerHashUInt64(hash,offset);
			OwnerHashFloats(hash,value.lowFlux);OwnerHashFloats(hash,value.fluxDelta);
			OwnerHashFloats(hash,value.lowState);OwnerHashFloats(hash,value.limiterRatio);
			OwnerHashFloatAxes(hash,value.sharedFaceAlpha);OwnerHashFloats(hash,value.accepted);
			OwnerHashFloatAxes(hash,value.acceptedGasFluxKGPerM2S);
			OwnerHashFloat(hash,value.maximumCommutingResidualKGPerM3);
			OwnerHashFloat(hash,value.commutingIdentityScaleKGPerM3);
			OwnerHashFloat(hash,value.commutingIdentityRestrictedAcceptedKGPerM3);
			OwnerHashFloat(hash,value.commutingIdentityAdvancedKGPerM3);
			OwnerHashUInt64(hash,value.commutingIdentityComponent);
			OwnerHashUInt64(hash,value.commutingIdentityFace);
			OwnerHashUInt64(hash,value.commutingIdentityAvailable?1u:0u);
		}

		void OwnerHashFluxStage(std::uint64_t& hash,
			const FireProductionScalarHeunFluxStage& value)
		{
			OwnerHashShape(hash,value.compositeFluxPair.shape);
			OwnerHashFloat(hash,value.compositeFluxPair.timeStepS);
			OwnerHashBoundary(hash,value.compositeFluxPair.boundary);
			for(const std::size_t offset:value.compositeFluxPair.packedFaceOffset)
				OwnerHashUInt64(hash,offset);
			OwnerHashFloats(hash,value.compositeFluxPair.lowFlux);
			OwnerHashFloats(hash,value.compositeFluxPair.fluxDelta);
			OwnerHashFloats(hash,value.physicalMassFluxKGPerM2S);
			OwnerHashFloats(hash,value.physicalEnergyFluxWPerM2);
			OwnerHashFloatAxes(hash,value.physicalGasFluxKGPerM2S);
			OwnerHashFloatAxes(hash,value.advectiveGasLowFluxKGPerM2S);
			OwnerHashFloatAxes(hash,value.advectiveGasFluxDeltaKGPerM2S);
			OwnerHashString(hash,value.methaneRecordId);
			OwnerHashUInt64(hash,value.attemptIdentity);
			OwnerHashUInt64(hash,static_cast<std::uint8_t>(value.role));
			OwnerHashUInt64(hash,value.stageInputIdentity);
			OwnerHashUInt64(hash,value.sharedFCTContractIdentity);
			OwnerHashUInt64(hash,value.fctRequestIdentity);
			OwnerHashUInt64(hash,value.frozenVelocityIdentity);
			for(const std::uint64_t parent:value.parentCompositionIdentity)
				OwnerHashUInt64(hash,parent);
			OwnerHashUInt64(hash,value.compositionIdentity);
			OwnerHashDouble(hash,value.physicalConstraintForwardErrorBoundKGPerM2S);
			OwnerHashDouble(hash,value.physicalGasAveragingForwardErrorBoundKGPerM2S);
			OwnerHashUInt64(hash,value.fp64ReferenceIdentityVerified?1u:0u);
		}

		void OwnerHashPhysicalFlux(std::uint64_t& hash,
			const FireProductionScalarPhysicalFluxPrerequisiteResult& value)
		{
			OwnerHashShape(hash,value.shape);OwnerHashBoundary(hash,value.boundary);
			for(const std::size_t offset:value.packedFaceOffset)OwnerHashUInt64(hash,offset);
			OwnerHashFloats(hash,value.physicalMassFluxKGPerM2S);
			OwnerHashFloats(hash,value.physicalEnergyFluxWPerM2);
			OwnerHashFloatAxes(hash,value.physicalGasFluxKGPerM2S);
			OwnerHashString(hash,value.methaneRecordId);
			OwnerHashDouble(hash,value.maximumFP64ReferenceResidualKGPerM2S);
			OwnerHashDouble(hash,value.fp64ReferenceForwardErrorBoundKGPerM2S);
			OwnerHashDouble(hash,value.maximumConstraintResidualKGPerM2S);
			OwnerHashDouble(hash,value.constraintForwardErrorBoundKGPerM2S);
			OwnerHashUInt64(hash,value.fp64ReferenceIdentityVerified?1u:0u);
		}

		void OwnerHashTarget(std::uint64_t& hash,
			const FireProductionScalarProjectionTargetSeal& value)
		{
			OwnerHashFloat(hash,value.TimeStepS());OwnerHashUInt64(hash,value.AttemptIdentity());
			OwnerHashUInt64(hash,static_cast<std::uint8_t>(value.Role()));
			for(const FireProductionProjectionBoundary boundary:value.Boundary())
				OwnerHashUInt64(hash,static_cast<std::uint8_t>(boundary));
			OwnerHashFloats(hash,value.TargetPerS());
			OwnerHashUInt64(hash,value.BaseTargetIdentity());
			OwnerHashUInt64(hash,value.ParentTargetIdentity());
			OwnerHashUInt64(hash,value.AcceptedCandidateIdentity());
			OwnerHashUInt64(hash,value.CorrectionIteration());
			OwnerHashUInt64(hash,value.TargetIdentity());
			OwnerHashUInt64(hash,value.IsSealed()?1u:0u);
		}

		void OwnerHashNonpressure(std::uint64_t& hash,
			const FireProductionNonpressureMomentumRHSResult& value)
		{
			OwnerHashFloats(hash,value.eddyKinematicViscosityM2PerS);
			OwnerHashFloats(hash,value.effectiveDynamicViscosityPaS);
			OwnerHashFloatAxes(hash,value.buoyancyMomentumRateKGPerM2S2);
			OwnerHashFloatAxes(hash,value.stressMomentumRateKGPerM2S2);
			OwnerHashFloatAxes(hash,value.phaseSourceMomentumRateKGPerM2S2);
			OwnerHashFloatAxes(hash,value.combinedMomentumRateKGPerM2S2);
		}

		void OwnerHashEOS(std::uint64_t& hash,
			const FireProductionScalarEOSAcceptanceResult& value)
		{
			OwnerHashShape(hash,value.shape);
			OwnerHashFloat(hash,value.timeStepS);OwnerHashUInt64(hash,value.attemptIdentity);
			OwnerHashUInt64(hash,static_cast<std::uint8_t>(value.stage));
			OwnerHashUInt64(hash,static_cast<std::uint8_t>(value.producerPrecision));
			OwnerHashString(hash,value.methaneRecordId);OwnerHashString(hash,value.caseRecordId);
			OwnerHashDouble(hash,value.lowerTemperatureK);OwnerHashDouble(hash,value.upperTemperatureK);
			OwnerHashFloats(hash,value.temperatureK);OwnerHashDouble(hash,value.maximumEOSResidual);
			OwnerHashUInt64(hash,value.stateDigest);OwnerHashUInt64(hash,value.temperatureDigest);
			OwnerHashUInt64(hash,value.acceptanceIdentity);OwnerHashUInt64(hash,value.accepted?1u:0u);
		}

		void OwnerHashCoupledStage(std::uint64_t& hash,
			const FireProductionProjectedHeunCoupledStageResult& value)
		{
			OwnerHashUInt64(hash,static_cast<std::uint8_t>(value.stage));
			OwnerHashProjection(hash,value.projection);OwnerHashFluxStage(hash,value.flux);
			OwnerHashPhysicalFlux(hash,value.endpointPhysicalFlux);
			OwnerHashFCT(hash,value.scalarAcceptance);OwnerHashNonpressure(hash,value.nonpressure);
			OwnerHashTarget(hash,value.projectionTarget);OwnerHashTarget(hash,value.target);
			OwnerHashFloats(hash,value.picardResidualPerS);
			OwnerHashUInt64(hash,value.parentCandidateIdentity);
			OwnerHashUInt64(hash,value.acceptedCandidateIdentity);
			OwnerHashUInt64(hash,value.acceptedIterationCount);
			OwnerHashUInt64(hash,value.activeSetCycleLength);
			OwnerHashUInt64(hash,value.activeSetDifferingFaceCount);
			OwnerHashUInt64(hash,value.activeSetCanonicalProjectionCount);
			OwnerHashFloat(hash,value.maximumActiveSetComplementarityDiscrepancyMPerS);
			OwnerHashFloat(hash,value.maximumLimiterClassDiscrepancy);
			OwnerHashUInt64(hash,value.activeSetDiscontinuousClass?1u:0u);
			OwnerHashUInt64(hash,value.limiterDiscontinuousClass?1u:0u);
		}

		std::uint64_t OwnerResultIdentity(const FireProductionProjectedHeunOwnerResult& value)
		{
			std::uint64_t hash=UINT64_C(14695981039346656037);
			static const char domain[]="RISE complete projected-Heun CPU owner v5";
			for(const unsigned char byte:domain)OwnerHashByte(hash,byte);
			OwnerHashFloats(hash,value.conservativeValues);
			OwnerHashFloatAxes(hash,value.momentumKGPerM2S);
			OwnerHashFloatAxes(hash,value.velocityMPerS);
			OwnerHashFloats(hash,value.stepAveragePressurePa);
			OwnerHashEOS(hash,value.predictorEOS);OwnerHashEOS(hash,value.committedEOS);
			OwnerHashFluxStage(hash,value.averagedFlux);OwnerHashFCT(hash,value.heunSolve.scalar);
			OwnerHashUInt64(hash,value.heunSolve.attemptIdentity);
			OwnerHashUInt64(hash,value.heunSolve.averageCompositionIdentity);
			OwnerHashUInt64(hash,value.heunSolve.sharedFCTContractIdentity);
			for(const std::uint64_t parent:value.heunSolve.parentCompositionIdentity)
				OwnerHashUInt64(hash,parent);
			OwnerHashUInt64(hash,value.heunSolve.alphaIdentity);
			OwnerHashCoupledStage(hash,value.r0);OwnerHashCoupledStage(hash,value.r1);
			OwnerHashCoupledStage(hash,value.r2);
			OwnerHashUInt64(hash,value.sourcePacketIdentity);
			return hash;
		}

		bool SameOwnerShape(const FireProductionProjectionShape& a,
			const FireProductionProjectionShape& b)
		{
			return a.nx==b.nx&&a.ny==b.ny&&a.nz==b.nz&&a.cellWidthM==b.cellWidthM;
		}

		bool SameOwnerFloatBits(const std::vector<float>& a,const std::vector<float>& b)
		{
			if(a.size()!=b.size())return false;
			for(std::size_t i=0u;i<a.size();++i)
				if(std::memcmp(&a[i],&b[i],sizeof(float))!=0)return false;
			return true;
		}

		bool SameOwnerFloatBits(const std::array<std::vector<float>,3>& a,
			const std::array<std::vector<float>,3>& b)
		{
			for(unsigned int axis=0u;axis<3u;++axis)
				if(!SameOwnerFloatBits(a[axis],b[axis]))return false;
			return true;
		}

		bool SameOwnerTransportContext(
			const FireProductionProjectedHeunTransportContext& actual,
			const FireProductionProjectedHeunTransportContext& expected)
		{
			return actual.stage==expected.stage&&
				actual.attemptIdentity==expected.attemptIdentity&&
				actual.parentCandidateIdentity==expected.parentCandidateIdentity&&
				actual.projectionIdentity==expected.projectionIdentity&&
				actual.conservativeValues==expected.conservativeValues&&
				actual.temperatureK==expected.temperatureK&&
				actual.projectedVelocityMPerS==expected.projectedVelocityMPerS;
		}

		bool OwnerActiveClassLess(
			const std::array<std::vector<unsigned char>,6>& a,
			const std::array<std::vector<unsigned char>,6>& b)
		{
			for(unsigned int side=0u;side<6u;++side){
				if(std::lexicographical_compare(a[side].begin(),a[side].end(),
					b[side].begin(),b[side].end()))return true;
				if(std::lexicographical_compare(b[side].begin(),b[side].end(),
					a[side].begin(),a[side].end()))return false;
			}
			return false;
		}

		bool OwnerTestFailure(const char* name)
		{
			return RISE_PROJECTED_HEUN_OWNER_TEST_FAILURE(name);
		}

		template<typename State>
		class OwnerStageStateGuard
		{
		public:
			OwnerStageStateGuard(State& state,const State inProgress) : state_(state),
				rollback_(state),committed_(false) { state_=inProgress; }
			~OwnerStageStateGuard() { if(!committed_)state_=rollback_; }
			void Commit(const State completed) { state_=completed;committed_=true; }
		private:
			State& state_;
			State rollback_;
			bool committed_;
		};

		class OwnerResultPublicationGuard
		{
		public:
			explicit OwnerResultPublicationGuard(
				FireProductionProjectedHeunOwnerResult& result) :
				result_(result),committed_(false) {}
			~OwnerResultPublicationGuard()
			{
				if(!committed_)result_=FireProductionProjectedHeunOwnerResult();
			}
			void Commit() { committed_=true; }
		private:
			FireProductionProjectedHeunOwnerResult& result_;
			bool committed_;
		};

		void CopyOwnerResultForPublication(
			const FireProductionProjectedHeunOwnerResult& source,
			FireProductionProjectedHeunOwnerResult& destination )
		{
			destination.conservativeValues=source.conservativeValues;
			if(OwnerTestFailure("result-copy-mid"))throw std::bad_alloc();
			destination.momentumKGPerM2S=source.momentumKGPerM2S;
			destination.velocityMPerS=source.velocityMPerS;
			destination.stepAveragePressurePa=source.stepAveragePressurePa;
			destination.predictorEOS=source.predictorEOS;
			destination.committedEOS=source.committedEOS;
			destination.averagedFlux=source.averagedFlux;
			destination.heunSolve=source.heunSolve;
			destination.r0=source.r0;
			destination.r1=source.r1;
			destination.r2=source.r2;
			destination.heunProvisionalMomentumKGPerM2S=source.heunProvisionalMomentumKGPerM2S;
			destination.sourcePacketIdentity=source.sourcePacketIdentity;
			destination.accepted=source.accepted;
		}

		bool EmptyOwnerStageArrays(const FireProductionProjectedHeunOwnerRequest& request)
		{
			if(!request.scalarContract.beginning.empty()||
				!request.scalarContract.sourceDelta.empty()||
				!request.physicalContract.conservativeValues.empty()||
				!request.physicalContract.temperatureK.empty()||
				!request.physicalContract.diffusivityM2PerS.empty()||
				!request.physicalContract.conductivityWPerMK.empty()||
				!request.forceContract.cellGasDensityKGPerM3.empty()||
				!request.forceContract.molecularKinematicViscosityM2PerS.empty())return false;
			for(unsigned int axis=0u;axis<3u;++axis)if(
				!request.scalarContract.frozenVelocityMPerS[axis].empty()||
				!request.physicalContract.frozenVelocityMPerS[axis].empty()||
				!request.forceContract.faceDensityKGPerM3[axis].empty()||
				!request.forceContract.beginningMomentumKGPerM2S[axis].empty())return false;
			for(unsigned int side=0u;side<6u;++side)if(
				!request.scalarContract.pressureOpenInflow[side].empty()||
				!request.physicalContract.pressureOpenInflow[side].empty())return false;
			return true;
		}

		bool OwnerGasDensity(const FireProductionProjectionShape& shape,
			const std::vector<float>& state,std::vector<float>& result)
		{
			return ComputeFireProductionGasDensityCPU(shape,state,result,0);
		}

		std::uint64_t OwnerProjectionIdentity(const std::uint64_t targetIdentity,
			const FireProductionProjectionResult& projection)
		{
			std::uint64_t hash=UINT64_C(14695981039346656037);
			static const char domain[]="RISE projected-Heun projected candidate v1";
			for(const unsigned char byte:domain)OwnerHashByte(hash,byte);
			OwnerHashUInt64(hash,targetIdentity);
			for(unsigned int axis=0u;axis<3u;++axis){
				OwnerHashFloats(hash,projection.momentumKGPerM2S[axis]);
				OwnerHashFloats(hash,projection.velocityMPerS[axis]);
			}
			for(unsigned int side=0u;side<6u;++side){
				OwnerHashUInt64(hash,projection.pressureOpenInflow[side].size());
				for(const unsigned char value:projection.pressureOpenInflow[side])
					OwnerHashByte(hash,value);
			}
			return hash;
		}

		std::uint64_t OwnerCandidateIdentity(const std::uint64_t attemptIdentity,
			const FireProductionProjectedHeunStage stage,
			const std::uint64_t parentCandidateIdentity,
			const std::uint64_t fluxIdentity,
			const std::vector<float>& candidate,
			const std::array<std::vector<float>,3>& alpha)
		{
			return FireProductionProjectedHeunCandidateIdentity(attemptIdentity,
				static_cast<std::uint8_t>(stage),parentCandidateIdentity,fluxIdentity,
				candidate,alpha);
		}

		bool OwnerCompatibleMomentum(
			const FireProductionScalarHeunFluxStage& stage,
			const FireProductionScalarFCTResult& scalar,
			const std::array<std::vector<float>,3>& velocity,
			FireProductionCompatibleFCTMomentumResult& result,std::string* error,
			const std::vector<float>* centeredCellGasDensityKGPerM3=0)
		{
			FireProductionCompatibleFCTMomentumRequest request;
			if(centeredCellGasDensityKGPerM3)
				request.centeredCellGasDensityKGPerM3=*centeredCellGasDensityKGPerM3;
			request.shape=stage.compositeFluxPair.shape;
			request.boundary=stage.compositeFluxPair.boundary;
			request.lowGasFluxKGPerM2S=stage.advectiveGasLowFluxKGPerM2S;
			request.highGasFluxKGPerM2S=stage.advectiveGasFluxDeltaKGPerM2S;
			request.physicalGasFluxKGPerM2S=stage.physicalGasFluxKGPerM2S;
			request.sharedFaceAlpha=scalar.sharedFaceAlpha;
			request.frozenVelocityMPerS=velocity;
			return EvaluateFireProductionCompatibleFCTMomentumDeltaCPU(request,result,error);
		}

		float OwnerTangentialCellVelocity(
			const FireProductionProjectionShape& shape,
			const std::array<std::vector<float>,3>& velocity,
			const unsigned int component,const std::size_t x,
			const std::size_t y,const std::size_t z)
		{
			std::size_t firstX=x,firstY=y,firstZ=z;
			std::size_t secondX=x,secondY=y,secondZ=z;
			if(component==0u)++secondX;
			if(component==1u)++secondY;
			if(component==2u)++secondZ;
			return 0.5f*(velocity[component][FaceIndex(shape,component,
				firstX,firstY,firstZ)]+velocity[component][FaceIndex(shape,component,
				secondX,secondY,secondZ)]);
		}

		bool OwnerIntegratedOpenHead(const FireProductionProjectionShape& shape,
			const std::array<FireProductionProjectionBoundary,6>& boundary,
			const float ambientDensity,
			const FireProductionProjectionResult& r0,
			const FireProductionProjectionResult& r1,
			std::array<std::vector<float>,6>& head,std::string* error)
		{
			for(unsigned int side=0u;side<6u;++side){
				const unsigned int axis=side/2u;const bool positive=(side&1u)!=0u;
				const std::size_t firstCount=axis==0u?shape.ny:shape.nx;
				const std::size_t secondCount=axis==2u?shape.ny:shape.nz;
				const std::size_t count=firstCount*secondCount;
				if(r0.pressureOpenInflow[side].size()!=count||
					r1.pressureOpenInflow[side].size()!=count)return Fail(error,
						"projected-Heun integrated-head class shape differs");
				head[side].assign(count,0.0f);
				if(boundary[side]!=FireProductionProjectionPressureOpen)continue;
				for(std::size_t second=0u;second<secondCount;++second)
					for(std::size_t first=0u;first<firstCount;++first){
						std::size_t x=0u,y=0u,z=0u,cx=0u,cy=0u,cz=0u;
						if(axis==0u){x=positive?shape.nx:0u;y=first;z=second;
							cx=positive?shape.nx-1u:0u;cy=y;cz=z;}
						if(axis==1u){x=first;y=positive?shape.ny:0u;z=second;
							cx=x;cy=positive?shape.ny-1u:0u;cz=z;}
						if(axis==2u){x=first;y=second;z=positive?shape.nz:0u;
							cx=x;cy=y;cz=positive?shape.nz-1u:0u;}
						if(EffectiveFireBoundary(boundary,side,cz,shape.sideWallMinZ)!=FireProductionProjectionPressureOpen)continue;
						const std::size_t face=FaceIndex(shape,axis,x,y,z);
						float speed0=r0.velocityMPerS[axis][face]*r0.velocityMPerS[axis][face];
						float speed1=r1.velocityMPerS[axis][face]*r1.velocityMPerS[axis][face];
						for(unsigned int tangent=0u;tangent<3u;++tangent)if(tangent!=axis){
							const float u0=OwnerTangentialCellVelocity(shape,r0.velocityMPerS,
								tangent,cx,cy,cz);
							const float u1=OwnerTangentialCellVelocity(shape,r1.velocityMPerS,
								tangent,cx,cy,cz);
							speed0+=u0*u0;speed1+=u1*u1;
						}
						const std::size_t index=second*firstCount+first;
						const float value=-0.25f*ambientDensity*((r0.pressureOpenInflow[
							side][index]?speed0:0.0f)+(r1.pressureOpenInflow[side][index]?
								speed1:0.0f));
						if(!std::isfinite(value))return Fail(error,
							"projected-Heun integrated head is nonfinite");
						head[side][index]=value;
					}
			}
			return true;
		}

		std::array<std::vector<unsigned char>,6> OwnerNextOpenClass(
			const FireProductionProjectionShape& shape,
			const std::array<FireProductionProjectionBoundary,6>& boundary,
			const std::array<std::vector<unsigned char>,6>& seed,
			const std::array<std::vector<float>,3>& velocity,const float tolerance)
		{
			std::array<std::vector<unsigned char>,6> next=seed;
			for(unsigned int side=0u;side<6u;++side){
				if(boundary[side]!=FireProductionProjectionPressureOpen)continue;
				const unsigned int axis=side/2u;const bool positive=(side&1u)!=0u;
				const std::size_t firstCount=axis==0u?shape.ny:shape.nx;
				const std::size_t secondCount=axis==2u?shape.ny:shape.nz;
				for(std::size_t second=0u;second<secondCount;++second)
					for(std::size_t first=0u;first<firstCount;++first){
						std::size_t x=0u,y=0u,z=0u;
						if(axis==0u){x=positive?shape.nx:0u;y=first;z=second;}
						if(axis==1u){x=first;y=positive?shape.ny:0u;z=second;}
						if(axis==2u){x=first;y=second;z=positive?shape.nz:0u;}
						const std::size_t index=second*firstCount+first;
						if(EffectiveFireBoundary(boundary,side,z,shape.sideWallMinZ)!=FireProductionProjectionPressureOpen){
							next[side][index]=0u;continue;
						}
						const float outward=(positive?1.0f:-1.0f)*
							velocity[axis][FaceIndex(shape,axis,x,y,z)];
						if(outward < -tolerance)next[side][index]=1u;
						else if(outward > tolerance)next[side][index]=0u;
					}
			}
			return next;
		}

		float OwnerOpenClassDiscrepancy(
			const FireProductionProjectionShape& shape,
			const std::array<FireProductionProjectionBoundary,6>& boundary,
			const std::array<std::vector<unsigned char>,6>& classification,
			const std::array<std::vector<float>,3>& velocity,
			const float tolerance)
		{
			float result=0.0f;
			for(unsigned int side=0u;side<6u;++side){
				if(boundary[side]!=FireProductionProjectionPressureOpen)continue;
				const unsigned int axis=side/2u;const bool positive=(side&1u)!=0u;
				const std::size_t firstCount=axis==0u?shape.ny:shape.nx;
				const std::size_t secondCount=axis==2u?shape.ny:shape.nz;
				for(std::size_t second=0u;second<secondCount;++second)
					for(std::size_t first=0u;first<firstCount;++first){
						std::size_t x=0u,y=0u,z=0u;
						if(axis==0u){x=positive?shape.nx:0u;y=first;z=second;}
						if(axis==1u){x=first;y=positive?shape.ny:0u;z=second;}
						if(axis==2u){x=first;y=second;z=positive?shape.nz:0u;}
						if(EffectiveFireBoundary(boundary,side,z,shape.sideWallMinZ)!=FireProductionProjectionPressureOpen)continue;
						const std::size_t index=second*firstCount+first;
						const float outward=(positive?1.0f:-1.0f)*
							velocity[axis][FaceIndex(shape,axis,x,y,z)];
						const float discrepancy=classification[side][index]?
							std::max(0.0f,outward-tolerance):
							std::max(0.0f,-outward-tolerance);
						result=std::max(result,discrepancy);
					}
			}
			return result;
		}

		bool OwnerApplySelectedAlpha(const FireProductionScalarFCTRequest& request,
			const FireProductionScalarFCTResult& solved,
			const std::array<std::vector<float>,3>& alpha,
			FireProductionScalarFCTResult& result,std::string* error)
		{
			result=FireProductionScalarFCTResult();
			try {
				FireProductionScalarFCTFluxPair fluxPair;
				fluxPair.shape=request.shape;fluxPair.timeStepS=request.timeStepS;
				fluxPair.boundary=request.boundary;
				fluxPair.packedFaceOffset=solved.packedFaceOffset;
				fluxPair.lowFlux=solved.lowFlux;fluxPair.fluxDelta=solved.fluxDelta;
				FireProductionScalarFCTResult computed;
				if(!SolveFireProductionScalarFCTFluxPairCPU(request,fluxPair,computed,error))
					return false;
				const FireProductionProjectionShape& shape=request.shape;
				const std::size_t cells=shape.CellCount(),components=9u,inequalities=11u;
				const std::size_t allFaces=computed.packedFaceOffset[2u]+
					FireProductionProjectionFaceCount(shape,2u);
				for(unsigned int axis=0u;axis<3u;++axis){
					if(alpha[axis].size()!=computed.sharedFaceAlpha[axis].size())
						return Fail(error,"projected-Heun selected alpha shape differs");
					for(std::size_t face=0u;face<alpha[axis].size();++face){
						const float value=alpha[axis][face];
						if(!std::isfinite(value)||value<0.0f||
							value>computed.sharedFaceAlpha[axis][face])return Fail(error,
								"projected-Heun selected alpha exceeds the r60 certificate");
					}
				}
				computed.sharedFaceAlpha=alpha;computed.accepted=computed.lowState;
				const float scale=request.timeStepS/shape.cellWidthM;
				for(std::size_t z=0u;z<shape.nz;++z)for(std::size_t y=0u;y<shape.ny;++y)
					for(std::size_t x=0u;x<shape.nx;++x){
						const std::size_t cell=CellIndex(shape,x,y,z);
						for(std::size_t component=0u;component<components;++component){
							float value=computed.lowState[component*cells+cell];
							for(unsigned int axis=0u;axis<3u;++axis){
								std::size_t ux=x,uy=y,uz=z;
								if(axis==0u)++ux;else if(axis==1u)++uy;else ++uz;
								const std::size_t offset=computed.packedFaceOffset[axis];
								const std::size_t lower=offset+FaceIndex(shape,axis,x,y,z);
								const std::size_t upper=offset+FaceIndex(shape,axis,ux,uy,uz);
								value+=scale*(alpha[axis][lower-offset]*computed.fluxDelta[
									component*allFaces+lower]-alpha[axis][upper-offset]*
									computed.fluxDelta[component*allFaces+upper]);
							}
							if(!std::isfinite(value))return Fail(error,
								"projected-Heun selected-alpha state is nonfinite");
							computed.accepted[component*cells+cell]=value;
						}
					}
				auto inequalityValue=[&](const float* value,const std::size_t inequality){
					if(inequality==0u)return -value[0];
					if(inequality==1u){float closure=value[0];
						for(std::size_t species=0u;species<7u;++species)
							closure-=value[1u+species];
						return closure;}
					if(inequality<9u)return -value[inequality-1u];
					if(inequality==9u){float lower=-value[8];
						for(std::size_t species=0u;species<7u;++species)
							lower+=request.enthalpyBoundsJPerKG[species]*value[1u+species];
						return lower;}
					float upper=value[8];for(std::size_t species=0u;species<7u;++species)
						upper-=request.enthalpyBoundsJPerKG[7u+species]*value[1u+species];
					return upper;
				};
				for(std::size_t cell=0u;cell<cells;++cell){
					std::array<float,9> value={{}};float rowScale=1.0f;
					for(std::size_t component=0u;component<components;++component){
						value[component]=computed.accepted[component*cells+cell];
						rowScale+=std::fabs(value[component]);
					}
					for(std::size_t inequality=0u;inequality<inequalities;++inequality){
						const float excess=inequalityValue(value.data(),inequality);
						if(!std::isfinite(excess)||excess>request.feasibilityFactor*rowScale)
							return Fail(error,"projected-Heun selected alpha exceeds r60 envelope");
					}
				}
				for(unsigned int axis=0u;axis<3u;++axis){
					const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
					computed.acceptedGasFluxKGPerM2S[axis].assign(faces,0.0f);
					for(std::size_t face=0u;face<faces;++face){
						const std::size_t packed=computed.packedFaceOffset[axis]+face;
						float gas=0.0f;for(std::size_t component=1u;component<=6u;++component)
							gas+=computed.lowFlux[component*allFaces+packed]+alpha[axis][face]*
								computed.fluxDelta[component*allFaces+packed];
						if(!std::isfinite(gas))return Fail(error,
							"projected-Heun selected accepted gas flux is nonfinite");
						computed.acceptedGasFluxKGPerM2S[axis][face]=gas;
					}
				}
				std::vector<float> baseGas(cells,0.0f),acceptedGas(cells,0.0f);
				float ambientGas=0.0f;for(std::size_t component=1u;component<=6u;++component)
					ambientGas+=request.ambient[component];
				for(std::size_t cell=0u;cell<cells;++cell)for(std::size_t component=1u;
					component<=6u;++component){baseGas[cell]+=request.beginning[
					component*cells+cell]+request.sourceDelta[component*cells+cell];
					acceptedGas[cell]+=computed.accepted[component*cells+cell];}
				FireProductionCompatibleFCTMomentumRequest identityRequest;
				identityRequest.shape=shape;identityRequest.boundary=request.boundary;
				for(unsigned int axis=0u;axis<3u;++axis){const std::size_t faces=
					FireProductionProjectionFaceCount(shape,axis);
					identityRequest.lowGasFluxKGPerM2S[axis]=
						computed.acceptedGasFluxKGPerM2S[axis];
					identityRequest.highGasFluxKGPerM2S[axis]=
						computed.acceptedGasFluxKGPerM2S[axis];
					identityRequest.sharedFaceAlpha[axis].assign(faces,0.0f);
					identityRequest.frozenVelocityMPerS[axis].assign(faces,1.0f);
				}
				FireProductionCompatibleFCTMomentumResult identityRate;
				if(!EvaluateFireProductionCompatibleFCTMomentumCPU(identityRequest,
					identityRate,error))return false;
				computed.commutingIdentityAvailable=true;
				computed.maximumCommutingResidualKGPerM3=0.0f;
				computed.commutingIdentityScaleKGPerM3=0.0f;
				computed.commutingIdentityRestrictedAcceptedKGPerM3=0.0f;
				computed.commutingIdentityAdvancedKGPerM3=0.0f;
				computed.commutingIdentityComponent=0u;computed.commutingIdentityFace=0u;
				auto setAxis=[](const unsigned int axis,const std::size_t coordinate,
					std::size_t& x,std::size_t& y,std::size_t& z){
					if(axis==0u)x=coordinate;else if(axis==1u)y=coordinate;else z=coordinate;
				};
				for(unsigned int component=0u;component<3u;++component){
					const std::size_t xEnd=shape.nx+(component==0u?1u:0u),
						yEnd=shape.ny+(component==1u?1u:0u),
						zEnd=shape.nz+(component==2u?1u:0u),extent=AxisExtent(shape,component);
					for(std::size_t z=0u;z<zEnd;++z)for(std::size_t y=0u;y<yEnd;++y)
						for(std::size_t x=0u;x<xEnd;++x){
							const std::size_t normal=component==0u?x:(component==1u?y:z);
							const std::size_t face=FaceIndex(shape,component,x,y,z);
							const bool boundaryFace=normal==0u||normal==extent;
							const unsigned int side=2u*component+(normal==extent?1u:0u);
							if(boundaryFace&&EffectiveFireBoundary(request.boundary,side,z,shape.sideWallMinZ)==FireProductionProjectionWall){
								std::uint32_t rateBits=0u;std::memcpy(&rateBits,
									&identityRate.advectionRateKGPerM2S2[component][face],
									sizeof(rateBits));
								if(rateBits!=0u)return Fail(error,
									"projected-Heun selected wall commuting rate is not positive zero");
								continue;
							}
							auto restricted=[&](const std::vector<float>& gas){
								std::size_t lowX=x,lowY=y,lowZ=z,highX=x,highY=y,highZ=z;
								if(!boundaryFace){setAxis(component,normal-1u,lowX,lowY,lowZ);
									return 0.5f*(gas[CellIndex(shape,lowX,lowY,lowZ)]+
										gas[CellIndex(shape,highX,highY,highZ)]);}
								if(request.boundary[side]==FireProductionProjectionPeriodic){
									setAxis(component,extent-1u,lowX,lowY,lowZ);
									setAxis(component,0u,highX,highY,highZ);
									return 0.5f*(gas[CellIndex(shape,lowX,lowY,lowZ)]+
										gas[CellIndex(shape,highX,highY,highZ)]);}
								setAxis(component,normal==extent?extent-1u:0u,
									highX,highY,highZ);
								return 0.5f*(gas[CellIndex(shape,highX,highY,highZ)]+ambientGas);
							};
							const float base=restricted(baseGas),acceptedValue=restricted(acceptedGas);
							float advanced=base-request.timeStepS*
								identityRate.advectionRateKGPerM2S2[component][face];
							float boundaryMass=0.0f;
							for(unsigned int derivative=0u;derivative<3u;++derivative){
								if(derivative==component)continue;
								const std::size_t position=derivative==0u?x:(derivative==1u?y:z),
									derivativeExtent=AxisExtent(shape,derivative);
								for(unsigned int upper=0u;upper<2u;++upper){
									if(EffectiveFireBoundary(request.boundary,2u*derivative+upper,z,shape.sideWallMinZ)!=FireProductionProjectionWall||
										(upper?position+1u!=derivativeExtent:position!=0u))continue;
									std::size_t lx=x,ly=y,lz=z,hx=x,hy=y,hz=z;
									setAxis(component,normal?normal-1u:0u,lx,ly,lz);
									setAxis(component,normal<extent?normal:extent-1u,hx,hy,hz);
									setAxis(derivative,upper?derivativeExtent:0u,lx,ly,lz);
									setAxis(derivative,upper?derivativeExtent:0u,hx,hy,hz);
									const float restrictedFlux=0.5f*(computed.acceptedGasFluxKGPerM2S[derivative][
										FaceIndex(shape,derivative,lx,ly,lz)]+computed.acceptedGasFluxKGPerM2S[derivative][
										FaceIndex(shape,derivative,hx,hy,hz)]);
									boundaryMass+=upper?-restrictedFlux:restrictedFlux;
								}
							}
							if(boundaryFace)boundaryMass*=0.5f;
							if(boundaryMass!=0.0f)advanced+=(request.timeStepS/shape.cellWidthM)*boundaryMass;
							computed.commutingIdentityScaleKGPerM3=std::max(
								computed.commutingIdentityScaleKGPerM3,std::max(std::fabs(base),
								std::fabs(acceptedValue)));
							const float residual=std::fabs(acceptedValue-advanced);
							if(residual>computed.maximumCommutingResidualKGPerM3){
								computed.maximumCommutingResidualKGPerM3=residual;
								computed.commutingIdentityRestrictedAcceptedKGPerM3=acceptedValue;
								computed.commutingIdentityAdvancedKGPerM3=advanced;
								computed.commutingIdentityComponent=component;
								computed.commutingIdentityFace=face;
							}
						}
				}
				result=std::move(computed);if(error)error->clear();return true;
			} catch(const std::bad_alloc&){result=FireProductionScalarFCTResult();
				return Fail(error,"projected-Heun selected-alpha validation allocation failed");}
		}
	}

	// --- Section 3.7 projected-Heun CPU owner (Begin, R0, R1, R2) ---

	bool ComputeFireProductionGasDensityCPU(
		const FireProductionProjectionShape& shape,
		const std::vector<float>& conservativeValues,
		std::vector<float>& gasDensityKGPerM3,std::string* error )
	{
		gasDensityKGPerM3.clear();
		try {
			const std::size_t cells=shape.CellCount();
			if(cells==0u||conservativeValues.size()!=9u*cells)
				return Fail(error,"production gas-density state shape is invalid");
			gasDensityKGPerM3.assign(cells,0.0f);
			for(std::size_t cell=0u;cell<cells;++cell){
				float density=0.0f;
				for(std::size_t component=1u;component<=6u;++component)
					density+=conservativeValues[component*cells+cell];
				if(!std::isfinite(density)||!(density>0.0f)){
					gasDensityKGPerM3.clear();
					return Fail(error,"production gas density is nonpositive or nonfinite");
				}
				gasDensityKGPerM3[cell]=density;
			}
			if(error)error->clear();return true;
		} catch(const std::bad_alloc&){gasDensityKGPerM3.clear();return Fail(error,
			"production gas-density allocation failed");}
	}

	std::uint64_t FireProductionProjectedHeunTransportPublicationIdentity(
		const FireProductionProjectedHeunTransportContext& context,
		const FireProductionProjectedHeunTransportCoefficients& result )
	{
		if(!context.conservativeValues||!context.temperatureK||
			!context.projectedVelocityMPerS||context.attemptIdentity==0u||
			context.parentCandidateIdentity==0u||context.projectionIdentity==0u||
			result.stage!=context.stage||result.attemptIdentity!=context.attemptIdentity||
			result.parentCandidateIdentity!=context.parentCandidateIdentity||
			result.projectionIdentity!=context.projectionIdentity)return 0u;
		std::uint64_t hash=UINT64_C(14695981039346656037);
		static const char domain[]="RISE projected-Heun transport publication v1";
		for(const unsigned char byte:domain)OwnerHashByte(hash,byte);
		OwnerHashUInt64(hash,static_cast<std::uint8_t>(context.stage));
		OwnerHashUInt64(hash,context.attemptIdentity);
		OwnerHashUInt64(hash,context.parentCandidateIdentity);
		OwnerHashUInt64(hash,context.projectionIdentity);
		OwnerHashFloats(hash,*context.conservativeValues);
		OwnerHashFloats(hash,*context.temperatureK);
		for(const std::vector<float>& axis:*context.projectedVelocityMPerS)
			OwnerHashFloats(hash,axis);
		OwnerHashFloats(hash,result.diffusivityM2PerS);
		OwnerHashFloats(hash,result.conductivityWPerMK);
		OwnerHashFloats(hash,result.molecularKinematicViscosityM2PerS);
		return hash;
	}

	class FireProductionProjectedHeunCPUOwner::Implementation
	{
	public:
		Implementation() : state_(State::Empty) {}
		State state_;
		FireProductionProjectedHeunOwnerRequest request_;
		FireProductionProjectedHeunOwnerResult work_;
		std::vector<float> predictor_;
		std::array<std::vector<float>,3> predictorMomentum_;
		std::array<std::vector<float>,3> heunMomentum_;
	};

	FireProductionProjectedHeunCPUOwner::FireProductionProjectedHeunCPUOwner() :
		implementation_(new Implementation),state_(implementation_->state_),
		request_(implementation_->request_),work_(implementation_->work_),
		predictor_(implementation_->predictor_),
		predictorMomentum_(implementation_->predictorMomentum_),
		heunMomentum_(implementation_->heunMomentum_) {}

	FireProductionProjectedHeunCPUOwner::~FireProductionProjectedHeunCPUOwner()=default;

	bool FireProductionProjectedHeunCPUOwner::Begin(
		const FireProductionProjectedHeunOwnerRequest& request,std::string* error)
	{
		if(state_!=State::Empty)return Fail(error,
			"projected-Heun owner has already begun");
		try {
			const FireProductionProjectionShape& shape=request.source.Shape();
			const std::size_t cells=shape.CellCount();
			std::uint64_t ownerWorkingSetBytes=0u;
			RISE::FireCase::RecordV1 sealedCase;std::string caseError;
			if(!FireProductionFrozenSourcePacketSealMatches(request.source,error))
				return Fail(error,"projected-Heun owner source is invalid");
			const RISE::FireSimulationMethaneRecord* pFuel=
				RISE::FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(
					request.source.MethaneRecordId());
			if(!pFuel)return Fail(error,"projected-Heun owner fuel record is unknown");
			const RISE::FireSimulationMethaneRecord& methane=*pFuel;
			if(!FireProductionProjectedHeunCPUOwnerWorkingSetBytes(shape,ownerWorkingSetBytes,
				!request.physicalContract.bottomFuelMassFluxKGPerM2S.empty()))
				return Fail(error,"projected-Heun owner working-set query failed");
			// M8b: a production backend may admit a host-sized working set; zero keeps
			// the historical two-GiB calibration cap below.
			if(request.workingSetLimitBytes!=0u){if(ownerWorkingSetBytes>request.workingSetLimitBytes)
				return Fail(error,"projected-Heun owner working set exceeds its admission limit");}
			else{
			if(OwnerTestFailure("working-set-preflight"))
				ownerWorkingSetBytes=(UINT64_C(2)<<30u)+1u;
			if(ownerWorkingSetBytes>(UINT64_C(2)<<30u))return Fail(error,
				"projected-Heun owner working set exceeds two GiB");
			}
			if(!RISE::FireCase::ValidateMethaneEnvelopeV1(request.caseRecordEnvelope,
					methane,sealedCase,caseError)||
				sealedCase.caseRecordId!=request.source.CaseRecordId()||
				request.attemptIdentity==0u||request.attemptIdentity!=request.source.AttemptIdentity()||
				!SameOwnerShape(request.scalarContract.shape,shape)||
				!SameOwnerShape(request.physicalContract.shape,shape)||
				!SameOwnerShape(request.forceContract.shape,shape)||
				request.scalarContract.timeStepS!=request.source.TimeStepS()||
				request.forceContract.timeStepS!=request.source.TimeStepS()||
				request.scalarContract.boundary!=request.physicalContract.boundary||
				request.scalarContract.boundary!=request.forceContract.boundary||
				request.scalarContract.bottomFuelMask!=request.physicalContract.bottomFuelMask||
				!SameOwnerFloatBits(request.scalarContract.bottomFuelMassFluxKGPerM2S,
					request.physicalContract.bottomFuelMassFluxKGPerM2S)||
				request.beginningConservativeValues.size()!=9u*cells||
				!EmptyOwnerStageArrays(request)||
				!std::isfinite(request.projectionTolerancePerS)||
				request.projectionTolerancePerS<0.0f||
				!std::isfinite(request.endpointVelocityToleranceMPerS)||
				request.endpointVelocityToleranceMPerS<0.0f||
				request.maximumPicardIterations<2u||request.maximumPicardIterations>64u)
				return Fail(error,"projected-Heun owner request is malformed");
			for(std::size_t component=0u;component<9u;++component)
				if(request.scalarContract.ambient[component]!=
					request.physicalContract.ambient[component]||!SameFloatBytes(
					request.scalarContract.injectedConservative[component],
					request.physicalContract.injectedConservative[component]))return Fail(error,
						"projected-Heun owner ambient contract differs");
			for(unsigned int axis=0u;axis<3u;++axis){
				const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
				if(request.beginningMomentumKGPerM2S[axis].size()!=faces)return Fail(error,
					"projected-Heun owner beginning momentum shape is invalid");
				for(const float value:request.beginningMomentumKGPerM2S[axis])
					if(!std::isfinite(value))return Fail(error,
						"projected-Heun owner beginning momentum is nonfinite");
			}
			request_=request;work_=FireProductionProjectedHeunOwnerResult();
			predictor_.clear();for(auto& axis:predictorMomentum_)axis.clear();
			for(auto& axis:heunMomentum_)axis.clear();state_=State::Begun;
			if(error)error->clear();return true;
		} catch(const std::bad_alloc&){return Fail(error,
			"projected-Heun owner begin allocation failed");}
	}

	// Coupled Picard fixed-point loop for R0 or R1: alternates MAC projection,
	// stage transport/physical-flux/FCT scalar acceptance, active-set open-BC
	// cycle resolution, and r70 divergence-target correction until convergence.
	bool FireProductionProjectedHeunCPUOwner::SolveCoupledStage(
		const FireProductionProjectedHeunStage stage,const std::vector<float>& state,
		const std::vector<float>& temperatureK,
		const std::array<std::vector<float>,3>& provisionalMomentum,
		const std::uint64_t parentCandidateIdentity,
		const FireProductionProjectedHeunTransportProvider& provider,
		const FireProductionScalarHeunFluxStage* firstStage,
		std::vector<float>& acceptedCandidate,
		FireProductionProjectedHeunCoupledStageResult& result,std::string* error)
	{
		acceptedCandidate.clear();result=FireProductionProjectedHeunCoupledStageResult();
		try {
			const FireProductionProjectionShape& shape=request_.scalarContract.shape;
			const std::size_t cells=shape.CellCount();
			const bool r0=stage==FireProductionProjectedHeunStage::R0;
			const bool r1=stage==FireProductionProjectedHeunStage::R1;
			if((!r0&&!r1)||state.size()!=9u*cells||temperatureK.size()!=cells||
				parentCandidateIdentity==0u||(r0!=(firstStage==0)))return Fail(error,
					"projected-Heun coupled-stage protocol is invalid");
			for(unsigned int axis=0u;axis<3u;++axis)if(
				provisionalMomentum[axis].size()!=FireProductionProjectionFaceCount(shape,axis))
				return Fail(error,"projected-Heun coupled-stage momentum shape is invalid");

			auto projectionRequest=[&](const FireProductionScalarProjectionTargetSeal* target,
				const FireProductionProjectionResult* prior){
				FireProductionProjectionRequest projection;
				projection.shape=shape;projection.timeStepS=request_.source.TimeStepS();
				projection.ambientDensityKGPerM3=request_.forceContract.ambientDensityKGPerM3;
				projection.boundary=request_.scalarContract.boundary;
				projection.bottomFuelMask=request_.physicalContract.bottomFuelMask;
				projection.bottomFuelMassFluxKGPerM2S=request_.physicalContract.bottomFuelMassFluxKGPerM2S;
				if(!projection.bottomFuelMask.empty()){
					projection.injectedGasDensityKGPerM3=0.0f;
					for(std::size_t component=1u;component<=6u;++component)
						projection.injectedGasDensityKGPerM3+=request_.physicalContract.injectedConservative[component];}
				OwnerGasDensity(shape,state,projection.gasDensityKGPerM3);
				projection.provisionalMomentumKGPerM2S=provisionalMomentum;
				projection.cpuResidentSchedule=request_.residentProjectionSchedule;
				projection.fastAdaptiveVCycles=request_.fastAdaptiveVCycles;
				if(!target)projection.divergenceTargetPerS.assign(cells,0.0f);
				if(prior){
					projection.openClassificationMode=
						FireProductionProjectionUseSealedOpenClassification;
					projection.sealedPressureOpenInflow=prior->pressureOpenInflow;
				}else projection.openClassificationMode=
					FireProductionProjectionDeriveOpenClassification;
				return projection;
			};

			auto buildStage=[&](const FireProductionProjectionResult& projection,
				const std::uint64_t targetIdentity,
				FireProductionProjectedHeunTransportCoefficients& coefficients,
				FireProductionScalarFCTRequest& scalar,
				FireProductionScalarPhysicalFluxPrerequisiteRequest& physical,
				FireProductionScalarHeunFluxStage& flux,
				FireProductionNonpressureMomentumRHSResult& nonpressure)->bool{
				const std::uint64_t projectionIdentity=
					OwnerProjectionIdentity(targetIdentity,projection);
				std::vector<float> contextState=state,contextTemperature=temperatureK;
				std::array<std::vector<float>,3> contextVelocity=projection.velocityMPerS;
				FireProductionProjectedHeunTransportContext context;
				context.stage=stage;context.attemptIdentity=request_.attemptIdentity;
				context.parentCandidateIdentity=parentCandidateIdentity;
				context.projectionIdentity=projectionIdentity;
				context.conservativeValues=&contextState;context.temperatureK=&contextTemperature;
				context.projectedVelocityMPerS=&contextVelocity;
				const FireProductionProjectedHeunTransportContext authorityContext=context;
				coefficients=FireProductionProjectedHeunTransportCoefficients();
				const bool evaluated=provider.Evaluate(context,coefficients,error);
				if(!SameOwnerTransportContext(context,authorityContext)||
					!SameOwnerFloatBits(contextState,state)||
					!SameOwnerFloatBits(contextTemperature,temperatureK)||
					!SameOwnerFloatBits(contextVelocity,projection.velocityMPerS))return Fail(error,
						"projected-Heun transport context was mutated");
				if(!evaluated)return false;
				if(coefficients.stage!=stage||
					coefficients.attemptIdentity!=request_.attemptIdentity||
					coefficients.parentCandidateIdentity!=parentCandidateIdentity||
					coefficients.projectionIdentity!=projectionIdentity||
					coefficients.diffusivityM2PerS.size()!=cells||
					coefficients.conductivityWPerMK.size()!=cells||
					coefficients.molecularKinematicViscosityM2PerS.size()!=cells)
					return Fail(error,"projected-Heun transport publication lineage differs");
				if(coefficients.publicationIdentity==0u||
					coefficients.publicationIdentity!=
						FireProductionProjectedHeunTransportPublicationIdentity(
							authorityContext,coefficients))
					return Fail(error,"projected-Heun transport publication payload differs");
				for(std::size_t cell=0u;cell<cells;++cell)if(
					!std::isfinite(coefficients.diffusivityM2PerS[cell])||
					coefficients.diffusivityM2PerS[cell]<0.0f||
					!std::isfinite(coefficients.conductivityWPerMK[cell])||
					coefficients.conductivityWPerMK[cell]<0.0f||
					!std::isfinite(coefficients.molecularKinematicViscosityM2PerS[cell])||
					coefficients.molecularKinematicViscosityM2PerS[cell]<0.0f)return Fail(error,
						"projected-Heun transport coefficient is invalid");
				scalar=request_.scalarContract;scalar.beginning=state;
				scalar.sourceDelta=request_.source.SourceDelta();
				scalar.frozenVelocityMPerS=projection.velocityMPerS;
				scalar.pressureOpenInflow=projection.pressureOpenInflow;
				physical=request_.physicalContract;
				if(physical.fuelRecordId.empty())physical.fuelRecordId=request_.source.MethaneRecordId();
				physical.conservativeValues=state;
				physical.temperatureK=temperatureK;
				physical.diffusivityM2PerS=coefficients.diffusivityM2PerS;
				physical.conductivityWPerMK=coefficients.conductivityWPerMK;
				physical.frozenVelocityMPerS=projection.velocityMPerS;
				physical.pressureOpenInflow=projection.pressureOpenInflow;
				const FireProductionScalarHeunFluxRole fluxRole=r0?
					FireProductionScalarHeunFluxRole::R0:FireProductionScalarHeunFluxRole::R1;
				if(!ComposeFireProductionScalarHeunFluxStageCPU(request_.attemptIdentity,
					fluxRole,scalar,physical,flux,error,request_.source.FastMode()))return false;
				FireProductionNonpressureMomentumRHSRequest force;
				force.force=request_.forceContract;
				force.bottomFuelMask=request_.physicalContract.bottomFuelMask;
				force.force.cellGasDensityKGPerM3=projectionRequest(0,0).gasDensityKGPerM3;
				force.force.molecularKinematicViscosityM2PerS=
					coefficients.molecularKinematicViscosityM2PerS;
				force.force.faceDensityKGPerM3=projection.faceDensityKGPerM3;
				force.force.beginningMomentumKGPerM2S=projection.momentumKGPerM2S;
				if(!request_.source.ChemGasSourceRateKGPerM3S().empty()){
					force.cellGasPhaseSourceRateKGPerM3S=request_.source.ChemGasSourceRateKGPerM3S();
				}else{
					force.cellGasPhaseSourceRateKGPerM3S.assign(cells,0.0f);
					for(std::size_t cell=0u;cell<cells;++cell){
						float rate=0.0f;for(std::size_t component=1u;component<=6u;++component)
							rate+=request_.source.SourceDelta()[component*cells+cell]/
								request_.source.TimeStepS();
						force.cellGasPhaseSourceRateKGPerM3S[cell]=rate;
					}
				}
				force.externalMomentumRateKGPerM2S2=request_.externalMomentumRateKGPerM2S2;
				return EvaluateFireProductionNonpressureMomentumRHSCPU(force,nonpressure,error);
			};

			FireProductionProjectionRequest firstProjectionRequest=projectionRequest(0,0);
			if(firstProjectionRequest.gasDensityKGPerM3.size()!=cells)return Fail(error,
				"projected-Heun gas density is invalid");
			FireProductionProjectionResult firstProjection;
			if(!ProjectFireProductionCPU(firstProjectionRequest,firstProjection,error))
				return Fail(error,"projected-Heun initial projection failed");
			if(OwnerTestFailure("projection-validation-initial"))
				firstProjection.validationPassed=false;
			if(
				!firstProjection.validationPassed)return Fail(error,
					"projected-Heun initial projection validation failed");
			FireProductionProjectedHeunTransportCoefficients firstCoefficients;
			FireProductionScalarFCTRequest firstScalar;
			FireProductionScalarPhysicalFluxPrerequisiteRequest firstPhysical;
			FireProductionScalarHeunFluxStage firstFlux;
			FireProductionNonpressureMomentumRHSResult firstNonpressure;
			if(!buildStage(firstProjection,0u,firstCoefficients,firstScalar,firstPhysical,
				firstFlux,firstNonpressure))return false;
			FireProductionScalarDivergenceTargetSeal base;
			if(!ComposeFireProductionBaseDivergenceTargetCPU(request_.attemptIdentity,
				r0?FireProductionScalarDivergenceTargetRole::R0Base:
					FireProductionScalarDivergenceTargetRole::R1Base,
				firstScalar,firstPhysical,request_.source,base,error))return false;
			FireProductionScalarProjectionTargetSeal target;
			if(!ComposeFireProductionInitialProjectionTargetCPU(base,target,error))return false;

			FireProductionProjectionResult priorProjection;
			FireProductionProjectedHeunTransportCoefficients priorCoefficients;
			using OpenClass=std::array<std::vector<unsigned char>,6>;
			std::vector<OpenClass> activeHistory,provedCycleBranches;
			float activeTrajectoryMaximum=OwnerOpenClassDiscrepancy(shape,
				request_.scalarContract.boundary,firstProjection.pressureOpenInflow,
				firstProjection.velocityMPerS,request_.endpointVelocityToleranceMPerS);
			bool frozenActiveCycle=false;
			bool havePrior=false;
			bool postFreezeThirdClassInjected=false;
			bool terminalFirstTransitionInjected=false,terminalFirstTransitionPending=false,
				terminalFirstTransitionTerminalPending=false;
			auto addCycleBranch=[&](const OpenClass& branch){
				if(std::find(provedCycleBranches.begin(),provedCycleBranches.end(),branch)==
					provedCycleBranches.end())provedCycleBranches.push_back(branch);
			};
			auto recordCycle=[&](){
				result.activeSetDiscontinuousClass=true;
				result.activeSetCycleLength=static_cast<std::uint32_t>(provedCycleBranches.size());
				result.activeSetDifferingFaceCount=0u;
				if(provedCycleBranches.empty())return;
				for(unsigned int side=0u;side<6u;++side)for(std::size_t face=0u;
					face<provedCycleBranches.front()[side].size();++face){
					bool differs=false;for(const OpenClass& branch:provedCycleBranches)
						differs=differs||branch[side][face]!=
							provedCycleBranches.front()[side][face];
					result.activeSetDifferingFaceCount+=differs?1u:0u;
				}
			};
			auto canonicalProjection=[&](const FireProductionScalarProjectionTargetSeal& ownerTarget,
				const OpenClass* terminalRejectedClass,FireProductionProjectionResult& selectedProjection,
				OpenClass& selectedClass)->bool{
				if(provedCycleBranches.empty())return Fail(error,
					"projected-Heun canonical active class set is empty");
				std::size_t selected=0u;float selectedDiscrepancy=0.0f;bool haveSelected=false;
				for(std::size_t i=0u;i<provedCycleBranches.size();++i){
					++result.activeSetCanonicalProjectionCount;
					FireProductionProjectionResult branchSeed,branchProjection;
					branchSeed.pressureOpenInflow=provedCycleBranches[i];
					FireProductionProjectionRequest branchRequest=
						projectionRequest(&ownerTarget,&branchSeed);
					branchRequest.outputClassificationMode=
						FireProductionProjectionPreserveOpenClassification;
					if(!ProjectFireProductionScalarTargetCPU(std::move(branchRequest),ownerTarget,
						branchProjection,error))return Fail(error,
							"projected-Heun canonical active class projection failed");
					if(OwnerTestFailure("projection-validation-selected-cycle"))
						branchProjection.validationPassed=false;
					if(!branchProjection.validationPassed)return Fail(error,
						"projected-Heun canonical active class validation failed");
					float discrepancy=OwnerOpenClassDiscrepancy(shape,
						request_.scalarContract.boundary,provedCycleBranches[i],
						branchProjection.velocityMPerS,request_.endpointVelocityToleranceMPerS);
					if(!terminalRejectedClass&&OwnerTestFailure("active-cycle-selection-bias")&&
						i==0u)
						discrepancy=std::numeric_limits<float>::max();
					activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,discrepancy);
					if(!haveSelected||discrepancy<selectedDiscrepancy||
						(discrepancy==selectedDiscrepancy&&OwnerActiveClassLess(
							provedCycleBranches[i],provedCycleBranches[selected]))){
						selected=i;selectedDiscrepancy=discrepancy;
						selectedProjection=std::move(branchProjection);haveSelected=true;
					}
				}
				if(terminalRejectedClass&&OwnerTestFailure("terminal-canonical-winner-bias")&&
					provedCycleBranches.size()>1u){
					selected=(selected+1u)%provedCycleBranches.size();
					++result.activeSetCanonicalProjectionCount;
					FireProductionProjectionResult branchSeed,alternate;
					branchSeed.pressureOpenInflow=provedCycleBranches[selected];
					FireProductionProjectionRequest alternateRequest=
						projectionRequest(&ownerTarget,&branchSeed);
					alternateRequest.outputClassificationMode=
						FireProductionProjectionPreserveOpenClassification;
					if(!ProjectFireProductionScalarTargetCPU(std::move(alternateRequest),ownerTarget,
						alternate,error))return Fail(error,
							"projected-Heun terminal canonical winner projection failed");
					if(!alternate.validationPassed)return Fail(error,
						"projected-Heun terminal canonical winner validation failed");
					activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,
						OwnerOpenClassDiscrepancy(shape,request_.scalarContract.boundary,
							provedCycleBranches[selected],alternate.velocityMPerS,
							request_.endpointVelocityToleranceMPerS));
					selectedProjection=std::move(alternate);
				}
				selectedClass=provedCycleBranches[selected];return true;
			};
			auto captureIterationTrace=[&](const std::uint32_t iteration,
				const FireProductionScalarProjectionTargetSeal& projectionTarget,
				const FireProductionScalarProjectionTargetSeal& producedTarget,
				const FireProductionProjectionResult& projection,
				const OpenClass& nextClass,
				const FireProductionProjectedHeunTransportCoefficients& coefficients,
				const FireProductionScalarFCTResult& scalarAcceptance,
				const FireProductionScalarHeunFluxStage& stageFlux,
				const FireProductionScalarHeunFluxStage& candidateFlux,
				const FireProductionNonpressureMomentumRHSResult& nonpressure,
				const std::array<std::vector<float>,3>& provisionalMomentum,
				const std::uint64_t candidateIdentity){
				if(!request_.qualificationCaptureIterationTrace)return true;
				FireProductionProjectedHeunIterationTrace trace;trace.iteration=iteration;
				trace.projectionTargetPerS=projectionTarget.TargetPerS();
				trace.producedTargetPerS=producedTarget.TargetPerS();
				trace.activeClass=projection.pressureOpenInflow;trace.nextActiveClass=nextClass;
				trace.sharedFaceAlpha=scalarAcceptance.sharedFaceAlpha;
				trace.projectedVelocityMPerS=projection.velocityMPerS;
				trace.provisionalMomentumKGPerM2S=provisionalMomentum;
				trace.transportConservativeValues=state;
				trace.acceptedConservativeValues=scalarAcceptance.accepted;
				trace.acceptedCandidateIdentity=candidateIdentity;
				trace.transportTemperatureK=temperatureK;
				trace.diffusivityM2PerS=coefficients.diffusivityM2PerS;
				trace.conductivityWPerMK=coefficients.conductivityWPerMK;
				trace.molecularKinematicViscosityM2PerS=
					coefficients.molecularKinematicViscosityM2PerS;
				OwnerGasDensity(shape,state,trace.gasDensityKGPerM3);
				trace.scalarLowFlux=candidateFlux.compositeFluxPair.lowFlux;
				trace.scalarFluxDelta=candidateFlux.compositeFluxPair.fluxDelta;
				trace.physicalMassFluxKGPerM2S=stageFlux.physicalMassFluxKGPerM2S;
				trace.physicalEnergyFluxWPerM2=stageFlux.physicalEnergyFluxWPerM2;
				trace.representedPressureRatio.resize(cells);
				for(std::size_t cell=0u;cell<cells;++cell){std::array<double,9> tuple={{}};
					for(std::size_t component=0u;component<9u;++component)tuple[component]=
						static_cast<double>(scalarAcceptance.accepted[component*cells+cell]);
					double ratio=0.0;
					const RISE::FireSimulationMethaneRecord* pTraceFuel=
						RISE::FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(
							request_.source.MethaneRecordId());
					(pTraceFuel?*pTraceFuel:RISE::FireSimulationMethaneRecord::PhysicalV1()).
						AcceptedConservativeVolumeRatioByComponentOrder(tuple.data(),tuple.size(),
							FireStateProducerPrecision::Binary32,ratio,0);
					trace.representedPressureRatio[cell]=static_cast<float>(ratio);}
				trace.faceDensityKGPerM3=projection.faceDensityKGPerM3;
				trace.projectedMomentumKGPerM2S=projection.momentumKGPerM2S;
				FireProductionCompatibleFCTMomentumResult compatible;
				std::vector<float> centeredStageGas,centeredBeginningGas;
				if(request_.centeredMomentumCarrier&&(!OwnerGasDensity(shape,state,centeredStageGas)||
					!OwnerGasDensity(shape,request_.beginningConservativeValues,centeredBeginningGas)))
					return Fail(error,"projected-Heun centred carrier gas density is invalid");
				if(!OwnerCompatibleMomentum(stageFlux,scalarAcceptance,projection.velocityMPerS,
					compatible,error,request_.centeredMomentumCarrier?&centeredStageGas:0))return false;
				trace.advectionMomentumRateKGPerM2S2=compatible.advectionRateKGPerM2S2;
				// Observer-only reconstruction of each CPU owner's own next-stage
				// output, retaining SolveR0/SolveR1 expression order. The Metal trace
				// copies its actual nextMomentum buffer instead; this is not a host
				// replacement for that device authority.
				if(!r0){FireProductionCompatibleFCTMomentumResult firstCompatible;
					if(!OwnerCompatibleMomentum(*firstStage,scalarAcceptance,
						work_.r0.projection.velocityMPerS,firstCompatible,error,
						request_.centeredMomentumCarrier?&centeredBeginningGas:0))return false;
					trace.heunR0AdvectionRateKGPerM2S2=firstCompatible.advectionRateKGPerM2S2;}
				const float diagnosticDt=request_.source.TimeStepS();
				const float diagnosticHalfDt=0.5f*diagnosticDt;
				for(unsigned int axis=0u;axis<3u;++axis){
					trace.nextCandidateMomentumKGPerM2S[axis].resize(
						request_.beginningMomentumKGPerM2S[axis].size());
					for(std::size_t face=0u;face<trace.nextCandidateMomentumKGPerM2S[axis].size();++face){
						const float value=r0?request_.beginningMomentumKGPerM2S[axis][face]+diagnosticDt*(
							nonpressure.combinedMomentumRateKGPerM2S2[axis][face]-
							compatible.advectionRateKGPerM2S2[axis][face]):
							request_.beginningMomentumKGPerM2S[axis][face]+diagnosticHalfDt*(
							work_.r0.nonpressure.combinedMomentumRateKGPerM2S2[axis][face]+
							nonpressure.combinedMomentumRateKGPerM2S2[axis][face]-
							trace.heunR0AdvectionRateKGPerM2S2[axis][face]-
							compatible.advectionRateKGPerM2S2[axis][face]);
						if(!std::isfinite(value))return Fail(error,"qualification next momentum overflowed");
						trace.nextCandidateMomentumKGPerM2S[axis][face]=value;}}
				trace.buoyancyMomentumRateKGPerM2S2=
					nonpressure.buoyancyMomentumRateKGPerM2S2;
				trace.stressMomentumRateKGPerM2S2=nonpressure.stressMomentumRateKGPerM2S2;
				trace.phaseSourceMomentumRateKGPerM2S2=
					nonpressure.phaseSourceMomentumRateKGPerM2S2;
				trace.maximumPostProjectionResidualPerS=
					projection.maximumPostProjectionResidualPerS;
				result.qualificationIterationTrace.push_back(std::move(trace));return true;
			};
			if(request_.qualificationCaptureIterationTrace){
				FireProductionProjectedHeunIterationTrace trace;
				trace.iteration=std::numeric_limits<std::uint32_t>::max();
				trace.projectionTargetPerS.assign(cells,0.0f);
				trace.producedTargetPerS=target.TargetPerS();
				trace.activeClass=firstProjection.pressureOpenInflow;
				trace.nextActiveClass=OwnerNextOpenClass(shape,request_.scalarContract.boundary,
					firstProjection.pressureOpenInflow,firstProjection.velocityMPerS,
					request_.endpointVelocityToleranceMPerS);
				trace.projectedVelocityMPerS=firstProjection.velocityMPerS;
				trace.provisionalMomentumKGPerM2S=provisionalMomentum;
				trace.transportConservativeValues=state;trace.transportTemperatureK=temperatureK;
				trace.diffusivityM2PerS=firstCoefficients.diffusivityM2PerS;
				trace.conductivityWPerMK=firstCoefficients.conductivityWPerMK;
				trace.molecularKinematicViscosityM2PerS=
					firstCoefficients.molecularKinematicViscosityM2PerS;
				OwnerGasDensity(shape,state,trace.gasDensityKGPerM3);
				trace.scalarLowFlux=firstFlux.compositeFluxPair.lowFlux;
				trace.scalarFluxDelta=firstFlux.compositeFluxPair.fluxDelta;
				trace.physicalMassFluxKGPerM2S=firstFlux.physicalMassFluxKGPerM2S;
				trace.physicalEnergyFluxWPerM2=firstFlux.physicalEnergyFluxWPerM2;
				trace.faceDensityKGPerM3=firstProjection.faceDensityKGPerM3;
				trace.projectedMomentumKGPerM2S=firstProjection.momentumKGPerM2S;
				FireProductionCompatibleFCTMomentumResult compatible;
				if(OwnerCompatibleMomentum(firstFlux,FireProductionScalarFCTResult(),
					firstProjection.velocityMPerS,compatible,0))trace.advectionMomentumRateKGPerM2S2=
						compatible.advectionRateKGPerM2S2;
				trace.buoyancyMomentumRateKGPerM2S2=
					firstNonpressure.buoyancyMomentumRateKGPerM2S2;
				trace.stressMomentumRateKGPerM2S2=firstNonpressure.stressMomentumRateKGPerM2S2;
				trace.phaseSourceMomentumRateKGPerM2S2=
					firstNonpressure.phaseSourceMomentumRateKGPerM2S2;
				trace.maximumPostProjectionResidualPerS=
					firstProjection.maximumPostProjectionResidualPerS;
				result.qualificationIterationTrace.push_back(std::move(trace));
			}
			for(std::uint32_t iteration=0u;iteration<request_.maximumPicardIterations;
				++iteration){
				FireProductionProjectionRequest projection=projectionRequest(&target,
					havePrior?&priorProjection:0);
				FireProductionProjectionResult projected;
				if(!ProjectFireProductionScalarTargetCPU(std::move(projection),target,
					projected,error))return Fail(error,"projected-Heun coupled projection failed");
				if(OwnerTestFailure("projection-validation-iterative"))
					projected.validationPassed=false;
				if(!projected.validationPassed)return Fail(error,
						"projected-Heun coupled projection validation failed");
				activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,
					OwnerOpenClassDiscrepancy(shape,request_.scalarContract.boundary,
						projected.pressureOpenInflow,projected.velocityMPerS,
						request_.endpointVelocityToleranceMPerS));
				std::array<std::vector<unsigned char>,6> nextClass=OwnerNextOpenClass(
					shape,request_.scalarContract.boundary,projected.pressureOpenInflow,
					projected.velocityMPerS,request_.endpointVelocityToleranceMPerS);
				if(terminalFirstTransitionPending){
					nextClass=projected.pressureOpenInflow;terminalFirstTransitionPending=false;
				}
				if((OwnerTestFailure("active-cycle")&&
					stage==FireProductionProjectedHeunStage::R0)||
					(OwnerTestFailure("active-cycle-r1")&&
					stage==FireProductionProjectedHeunStage::R1))
					for(unsigned int side=0u;side<6u;++side)if(
						request_.scalarContract.boundary[side]==FireProductionProjectionPressureOpen&&
						!nextClass[side].empty()){
						nextClass[side][0u]=static_cast<unsigned char>(
							projected.pressureOpenInflow[side][0u]^1u);break;
					}
				const char* postFreezeHook=r0?"post-freeze-third-class-r0":
					"post-freeze-third-class-r1";
				if(frozenActiveCycle&&!postFreezeThirdClassInjected&&
					OwnerTestFailure(postFreezeHook))
					for(unsigned int side=0u;side<6u;++side)if(
						request_.scalarContract.boundary[side]==
							FireProductionProjectionPressureOpen&&nextClass[side].size()>1u){
						nextClass[side][1u]=static_cast<unsigned char>(
							nextClass[side][1u]^1u);postFreezeThirdClassInjected=true;break;
					}
				bool classStable=frozenActiveCycle||nextClass==projected.pressureOpenInflow;
				if(frozenActiveCycle){
					addCycleBranch(projected.pressureOpenInflow);addCycleBranch(nextClass);
					recordCycle();
				}
				if(!frozenActiveCycle&&!classStable){
					const OpenClass solvedClass=projected.pressureOpenInflow;
					activeHistory.push_back(solvedClass);
					auto repeated=std::find(activeHistory.begin(),activeHistory.end(),nextClass);
					if(repeated!=activeHistory.end()){
						const std::size_t first=static_cast<std::size_t>(repeated-
							activeHistory.begin());
						provedCycleBranches.assign(activeHistory.begin()+first,activeHistory.end());
						FireProductionProjectionResult selectedProjection;
						if(!canonicalProjection(target,0,selectedProjection,nextClass))return false;
						frozenActiveCycle=true;
						projected=std::move(selectedProjection);
						recordCycle();
						classStable=true;
					}
				}
				FireProductionProjectedHeunTransportCoefficients coefficients;
				FireProductionScalarFCTRequest scalar;
				FireProductionScalarPhysicalFluxPrerequisiteRequest physical;
				FireProductionScalarHeunFluxStage flux;
				FireProductionNonpressureMomentumRHSResult nonpressure;
				if(!buildStage(projected,target.TargetIdentity(),coefficients,scalar,physical,
					flux,nonpressure))return false;
				FireProductionScalarFCTResult scalarAcceptance;
				FireProductionScalarHeunFluxStage averaged;
				std::uint64_t fluxIdentity=flux.compositionIdentity;
				if(r0){
					if(!SolveFireProductionScalarFCTFluxPairCPU(scalar,
						flux.compositeFluxPair,scalarAcceptance,error))return false;
				}else {
					if(!AverageFireProductionScalarHeunFluxStagesCPU(*firstStage,flux,
						averaged,error))return false;
					FireProductionScalarFCTRequest heunRequest=scalar;
					heunRequest.beginning=request_.beginningConservativeValues;
					if(!SolveFireProductionScalarFCTFluxPairCPU(
						heunRequest,averaged.compositeFluxPair,
						scalarAcceptance,error))return false;
					fluxIdentity=averaged.compositionIdentity;
				}
				const std::vector<float>& candidate=scalarAcceptance.accepted;
				const std::uint64_t candidateIdentity=OwnerCandidateIdentity(
					request_.attemptIdentity,stage,parentCandidateIdentity,fluxIdentity,
					candidate,scalarAcceptance.sharedFaceAlpha);
				FireProductionScalarProjectionTargetSeal corrected;
				std::uint64_t correctionCandidateIdentity=candidateIdentity;
				if(OwnerTestFailure("stale-candidate"))
					correctionCandidateIdentity^=UINT64_C(1);
				if(!FireProductionProjectedHeunTargetAuthority::Correct(target,
					candidate,correctionCandidateIdentity,static_cast<std::uint8_t>(stage),
					parentCandidateIdentity,fluxIdentity,scalarAcceptance.sharedFaceAlpha,
					corrected,error))return false;
				if(!captureIterationTrace(iteration,target,corrected,projected,nextClass,
					coefficients,scalarAcceptance,flux,r0?flux:averaged,nonpressure,provisionalMomentum,
					candidateIdentity))return false;
				float targetResidual=0.0f,momentumResidual=0.0f,coefficientResidual=0.0f;
				for(std::size_t cell=0u;cell<cells;++cell)targetResidual=std::max(
					targetResidual,std::fabs(corrected.TargetPerS()[cell]-target.TargetPerS()[cell]));
				if(havePrior){
					for(unsigned int axis=0u;axis<3u;++axis)for(std::size_t face=0u;
						face<projected.momentumKGPerM2S[axis].size();++face)
						momentumResidual=std::max(momentumResidual,std::fabs(
							projected.momentumKGPerM2S[axis][face]-
							priorProjection.momentumKGPerM2S[axis][face])/shape.cellWidthM);
					for(std::size_t cell=0u;cell<cells;++cell)coefficientResidual=std::max({
						coefficientResidual,std::fabs(coefficients.diffusivityM2PerS[cell]-
							priorCoefficients.diffusivityM2PerS[cell]),std::fabs(
							coefficients.conductivityWPerMK[cell]-
							priorCoefficients.conductivityWPerMK[cell]),std::fabs(
							coefficients.molecularKinematicViscosityM2PerS[cell]-
							priorCoefficients.molecularKinematicViscosityM2PerS[cell])});
				}
				const float residual=std::max({targetResidual,momentumResidual,
					coefficientResidual});
				result.picardResidualPerS.push_back(residual);
				if(havePrior&&classStable&&residual<=request_.projectionTolerancePerS){
					FireProductionProjectionRequest verificationRequest=
						projectionRequest(&corrected,&projected);
					verificationRequest.outputClassificationMode=
						FireProductionProjectionPreserveOpenClassification;
					FireProductionProjectionResult verifiedProjection;
					if(!ProjectFireProductionScalarTargetCPU(std::move(verificationRequest),
						corrected,verifiedProjection,error))return Fail(error,
							"projected-Heun terminal projection failed");
					if(OwnerTestFailure("projection-validation-terminal"))
						verifiedProjection.validationPassed=false;
					if(!verifiedProjection.validationPassed)
						return Fail(error,"projected-Heun terminal projection validation failed");
					const OpenClass terminalUsedClass=projected.pressureOpenInflow;
					OpenClass terminalNextClass=OwnerNextOpenClass(shape,
						request_.scalarContract.boundary,terminalUsedClass,
						verifiedProjection.velocityMPerS,
						request_.endpointVelocityToleranceMPerS);
					if(terminalFirstTransitionTerminalPending){
						terminalNextClass=terminalUsedClass;
						terminalFirstTransitionTerminalPending=false;
					}
					bool forcedTerminalFirstTransition=false;
					const char* terminalTransitionHook=r0?"terminal-first-transition-r0":
						"terminal-first-transition-r1";
					if(!terminalFirstTransitionInjected&&
						OwnerTestFailure(terminalTransitionHook)){
						for(unsigned int side=0u;side<6u;++side)if(
							request_.scalarContract.boundary[side]==
								FireProductionProjectionPressureOpen&&
							!terminalNextClass[side].empty()){
							terminalNextClass[side][0u]=static_cast<unsigned char>(
								terminalUsedClass[side][0u]^1u);break;
						}
						terminalFirstTransitionInjected=true;
						terminalFirstTransitionPending=true;
						terminalFirstTransitionTerminalPending=true;
						forcedTerminalFirstTransition=true;
					}
					bool terminalFirstTransition=false;
					if(forcedTerminalFirstTransition){
						activeHistory.clear();activeHistory.push_back(terminalNextClass);
						terminalFirstTransition=true;
					}else if(!frozenActiveCycle&&terminalNextClass!=terminalUsedClass){
						if(activeHistory.empty()||activeHistory.back()!=terminalUsedClass)
							activeHistory.push_back(terminalUsedClass);
						auto repeated=std::find(activeHistory.begin(),activeHistory.end(),
							terminalNextClass);
						if(repeated==activeHistory.end()){
							activeHistory.push_back(terminalNextClass);
							terminalFirstTransition=true;
						}else{
							provedCycleBranches.assign(repeated,activeHistory.end());
							frozenActiveCycle=true;
						}
					}
					if(frozenActiveCycle){
						if(!postFreezeThirdClassInjected&&OwnerTestFailure(postFreezeHook)){
							for(unsigned int side=0u;side<6u;++side)if(
								request_.scalarContract.boundary[side]==
									FireProductionProjectionPressureOpen&&terminalNextClass[side].size()>1u){
								terminalNextClass[side][1u]=static_cast<unsigned char>(
									terminalNextClass[side][1u]^1u);
								postFreezeThirdClassInjected=true;break;
							}
						}
						addCycleBranch(terminalUsedClass);addCycleBranch(terminalNextClass);
						OpenClass selectedClass;
						if(!canonicalProjection(corrected,&terminalUsedClass,
							verifiedProjection,selectedClass))return false;
						terminalNextClass=selectedClass;recordCycle();
					}
					activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,
						OwnerOpenClassDiscrepancy(shape,request_.scalarContract.boundary,
							verifiedProjection.pressureOpenInflow,verifiedProjection.velocityMPerS,
							request_.endpointVelocityToleranceMPerS));
					FireProductionProjectedHeunTransportCoefficients verifiedCoefficients;
					FireProductionScalarFCTRequest verifiedScalarRequest;
					FireProductionScalarPhysicalFluxPrerequisiteRequest verifiedPhysical;
					FireProductionScalarHeunFluxStage verifiedFlux;
					FireProductionNonpressureMomentumRHSResult verifiedNonpressure;
					if(!buildStage(verifiedProjection,corrected.TargetIdentity(),
						verifiedCoefficients,verifiedScalarRequest,verifiedPhysical,verifiedFlux,
						verifiedNonpressure))return false;
					FireProductionScalarFCTResult verifiedScalar;
					FireProductionScalarHeunFluxStage verifiedAverage;
					std::uint64_t verifiedFluxIdentity=verifiedFlux.compositionIdentity;
					if(r0){
						if(!SolveFireProductionScalarFCTFluxPairCPU(verifiedScalarRequest,
							verifiedFlux.compositeFluxPair,verifiedScalar,error))return false;
					}else{
						if(!AverageFireProductionScalarHeunFluxStagesCPU(*firstStage,
							verifiedFlux,verifiedAverage,error))return false;
						FireProductionScalarFCTRequest verifiedHeun=verifiedScalarRequest;
						verifiedHeun.beginning=request_.beginningConservativeValues;
						if(!SolveFireProductionScalarFCTFluxPairCPU(verifiedHeun,
							verifiedAverage.compositeFluxPair,verifiedScalar,error))return false;
						verifiedScalarRequest=std::move(verifiedHeun);
						verifiedFluxIdentity=verifiedAverage.compositionIdentity;
					}
					float limiterDiscrepancy=0.0f;
					std::array<std::vector<float>,3> selectedAlpha=verifiedScalar.sharedFaceAlpha;
					for(unsigned int axis=0u;axis<3u;++axis)for(std::size_t face=0u;
						face<selectedAlpha[axis].size();++face){
						const float discrepancy=std::fabs(scalarAcceptance.sharedFaceAlpha[
							axis][face]-verifiedScalar.sharedFaceAlpha[axis][face]);
						limiterDiscrepancy=std::max(limiterDiscrepancy,discrepancy);
					}
					bool limiterDiscontinuous=
						limiterDiscrepancy>request_.projectionTolerancePerS;
					if(limiterDiscontinuous)for(unsigned int axis=0u;axis<3u;++axis)
						for(std::size_t face=0u;face<selectedAlpha[axis].size();++face)
							selectedAlpha[axis][face]=std::min(scalarAcceptance.sharedFaceAlpha[
								axis][face],verifiedScalar.sharedFaceAlpha[axis][face]);
					if(OwnerTestFailure("limiter-discontinuity")&&
						stage==FireProductionProjectedHeunStage::R1){
						bool injected=false;
						const std::size_t allFaces=verifiedScalar.packedFaceOffset[2u]+
							FireProductionProjectionFaceCount(shape,2u);
						for(unsigned int axis=0u;axis<3u&&!injected;++axis)
							for(std::size_t face=0u;face<selectedAlpha[axis].size()&&!injected;++face){
								const std::size_t coordinate=axis==0u?face%(shape.nx+1u):
									(axis==1u?(face/shape.nx)%(shape.ny+1u):
										face/(shape.nx*shape.ny));
								const std::size_t extent=axis==0u?shape.nx:
									(axis==1u?shape.ny:shape.nz);
								if(coordinate==0u||coordinate==extent)continue;
								bool transports=false;
								for(std::size_t component=0u;component<9u;++component)
									transports=transports||verifiedScalar.fluxDelta[
										component*allFaces+verifiedScalar.packedFaceOffset[axis]+face]!=0.0f;
								if(transports&&selectedAlpha[axis][face]>0.0f){
									selectedAlpha[axis][face]*=0.5f;
									limiterDiscrepancy=std::max(limiterDiscrepancy,std::fabs(
										selectedAlpha[axis][face]-
										verifiedScalar.sharedFaceAlpha[axis][face]));
									injected=true;
								}
							}
						limiterDiscontinuous=limiterDiscontinuous||injected;
					}
					FireProductionScalarFCTResult certifiedScalar;
					if(!OwnerApplySelectedAlpha(verifiedScalarRequest,verifiedScalar,
						selectedAlpha,certifiedScalar,error))return false;
					const std::uint64_t certifiedIdentity=OwnerCandidateIdentity(
						request_.attemptIdentity,stage,parentCandidateIdentity,
						verifiedFluxIdentity,certifiedScalar.accepted,selectedAlpha);
					FireProductionScalarProjectionTargetSeal certifiedTarget;
					if(!FireProductionProjectedHeunTargetAuthority::Correct(corrected,
						certifiedScalar.accepted,certifiedIdentity,
						static_cast<std::uint8_t>(stage),parentCandidateIdentity,
						verifiedFluxIdentity,selectedAlpha,certifiedTarget,error))return false;
					if(!captureIterationTrace(iteration|UINT32_C(0x80000000),corrected,
						certifiedTarget,verifiedProjection,terminalNextClass,verifiedCoefficients,
						certifiedScalar,verifiedFlux,r0?verifiedFlux:verifiedAverage,
						verifiedNonpressure,provisionalMomentum,
						certifiedIdentity))return false;
					float verificationResidual=0.0f;
					for(std::size_t cell=0u;cell<cells;++cell)verificationResidual=std::max(
						verificationResidual,std::fabs(certifiedTarget.TargetPerS()[cell]-
							corrected.TargetPerS()[cell]));
					for(unsigned int axis=0u;axis<3u;++axis)for(std::size_t face=0u;
						face<verifiedProjection.momentumKGPerM2S[axis].size();++face)
						verificationResidual=std::max(verificationResidual,std::fabs(
							verifiedProjection.momentumKGPerM2S[axis][face]-
							projected.momentumKGPerM2S[axis][face])/shape.cellWidthM);
					for(std::size_t cell=0u;cell<cells;++cell)verificationResidual=std::max({
						verificationResidual,std::fabs(verifiedCoefficients.diffusivityM2PerS[cell]-
							coefficients.diffusivityM2PerS[cell]),std::fabs(verifiedCoefficients.
							conductivityWPerMK[cell]-coefficients.conductivityWPerMK[cell]),
						std::fabs(verifiedCoefficients.molecularKinematicViscosityM2PerS[cell]-
							coefficients.molecularKinematicViscosityM2PerS[cell])});
					if(terminalFirstTransition||
						verificationResidual>request_.projectionTolerancePerS){
						target=std::move(certifiedTarget);priorProjection=std::move(verifiedProjection);
						priorProjection.pressureOpenInflow=std::move(terminalNextClass);
						priorCoefficients=std::move(verifiedCoefficients);havePrior=true;continue;
					}
					acceptedCandidate=certifiedScalar.accepted;
					result.stage=stage;result.projection=std::move(verifiedProjection);
					result.flux=std::move(verifiedFlux);
					result.scalarAcceptance=std::move(certifiedScalar);
					result.nonpressure=std::move(verifiedNonpressure);
					result.projectionTarget=std::move(corrected);
					result.target=std::move(certifiedTarget);
					result.parentCandidateIdentity=parentCandidateIdentity;
					result.acceptedCandidateIdentity=certifiedIdentity;
					result.acceptedIterationCount=iteration+1u;
					result.maximumActiveSetComplementarityDiscrepancyMPerS=
						activeTrajectoryMaximum;
					result.maximumLimiterClassDiscrepancy=limiterDiscrepancy;
					result.limiterDiscontinuousClass=limiterDiscontinuous;
					if(error)error->clear();return true;
				}
				target=std::move(corrected);priorProjection=std::move(projected);
				priorProjection.pressureOpenInflow=std::move(nextClass);
				priorCoefficients=std::move(coefficients);havePrior=true;
			}
			return Fail(error,r0?"projected-Heun R0 Picard stage did not converge":
				"projected-Heun R1 Picard stage did not converge");
		} catch(const std::bad_alloc&){
			acceptedCandidate.clear();result=FireProductionProjectedHeunCoupledStageResult();
			return Fail(error,"projected-Heun coupled-stage allocation failed");
		}
	}

	// Stage R0: solves beginning-state coupled stage, gates predictor Q* via EOS,
	// and builds predictor provisional momentum u* = u^n + dt*(RHS_0 - adv_0).
	bool FireProductionProjectedHeunCPUOwner::SolveR0(
		const FireProductionProjectedHeunTransportProvider& provider,std::string* error)
	{
		if(state_!=State::Begun)return Fail(error,
			"projected-Heun R0 is out of order");
		OwnerStageStateGuard<State> stageGuard(state_,State::R0InProgress);
		try {
			FireProductionProjectedHeunCoupledStageResult r0;
			std::vector<float> predictor;
			if(!SolveCoupledStage(FireProductionProjectedHeunStage::R0,
				request_.beginningConservativeValues,request_.source.BeginningTemperatureK(),
				request_.beginningMomentumKGPerM2S,request_.source.PacketIdentity(),provider,0,
				predictor,r0,error))return false;
			FireProductionScalarEOSAcceptanceRequest eosRequest;
			eosRequest.shape=request_.source.Shape();eosRequest.timeStepS=request_.source.TimeStepS();
			eosRequest.attemptIdentity=request_.attemptIdentity;
			eosRequest.stage=FireProductionScalarEOSStage::QStar;
			eosRequest.producerPrecision=FireStateProducerPrecision::Binary32;
			eosRequest.methaneRecordId=request_.source.MethaneRecordId();
			eosRequest.caseRecordEnvelope=request_.caseRecordEnvelope;
			eosRequest.caseBracketInversion=request_.physicalContract.canonicalInversionUpperK!=0.0;
			eosRequest.conservativeValues=predictor;
			FireProductionScalarEOSAcceptanceResult predictorEOS;
			if(!EvaluateFireProductionScalarEOSAcceptanceCPU(eosRequest,predictorEOS,error))
				return false;
			if(predictorEOS.caseRecordId!=request_.source.CaseRecordId()||
				!predictorEOS.accepted)return Fail(error,
					"projected-Heun R0 EOS case lineage differs");
			FireProductionCompatibleFCTMomentumResult advection;
			std::vector<float> centeredGas;
			if(request_.centeredMomentumCarrier&&!OwnerGasDensity(request_.source.Shape(),
				request_.beginningConservativeValues,centeredGas))return Fail(error,
					"projected-Heun R0 centred carrier gas density is invalid");
			if(!OwnerCompatibleMomentum(r0.flux,r0.scalarAcceptance,
				r0.projection.velocityMPerS,advection,error,
				request_.centeredMomentumCarrier?&centeredGas:0))return false;
			std::array<std::vector<float>,3> predictorMomentum;
			const float dt=request_.source.TimeStepS();
			for(unsigned int axis=0u;axis<3u;++axis){
				predictorMomentum[axis].resize(request_.beginningMomentumKGPerM2S[axis].size());
				for(std::size_t face=0u;face<predictorMomentum[axis].size();++face){
					const float value=request_.beginningMomentumKGPerM2S[axis][face]+dt*(
						r0.nonpressure.combinedMomentumRateKGPerM2S2[axis][face]-
						advection.advectionRateKGPerM2S2[axis][face]);
					if(!std::isfinite(value))return Fail(error,
						"projected-Heun R0 provisional momentum overflowed");
					predictorMomentum[axis][face]=value;
				}
			}
			work_.r0=std::move(r0);work_.predictorEOS=std::move(predictorEOS);
			predictor_=std::move(predictor);predictorMomentum_=std::move(predictorMomentum);
			stageGuard.Commit(State::R0Complete);if(error)error->clear();return true;
		} catch(const std::bad_alloc&){return Fail(error,
			"projected-Heun R0 allocation failed");}
	}

	// Stage R1: solves predictor coupled stage, averages R0/R1 flux stages with
	// one fresh shared FCT alpha, gates committed Q^{n+1} via EOS, and forms
	// Heun provisional momentum u** = u^n + 0.5*dt*(RHS_0 + RHS_1 - adv_0 - adv_1).
	bool FireProductionProjectedHeunCPUOwner::SolveR1(
		const FireProductionProjectedHeunTransportProvider& provider,std::string* error)
	{
		if(state_!=State::R0Complete)return Fail(error,
			"projected-Heun R1 is out of order");
		OwnerStageStateGuard<State> stageGuard(state_,State::R1InProgress);
		try {
			FireProductionProjectedHeunCoupledStageResult r1;
			std::vector<float> committed;
			if(!SolveCoupledStage(FireProductionProjectedHeunStage::R1,predictor_,
				work_.predictorEOS.temperatureK,predictorMomentum_,
				work_.r0.acceptedCandidateIdentity,provider,&work_.r0.flux,committed,r1,error))
				return false;
			FireProductionScalarHeunFluxStage averaged;
			if(!AverageFireProductionScalarHeunFluxStagesCPU(work_.r0.flux,r1.flux,
				averaged,error))return false;
			FireProductionScalarFCTRequest heunRequest=request_.scalarContract;
			heunRequest.beginning=request_.beginningConservativeValues;
			heunRequest.sourceDelta=request_.source.SourceDelta();
			heunRequest.frozenVelocityMPerS=work_.r0.projection.velocityMPerS;
			heunRequest.pressureOpenInflow=work_.r0.projection.pressureOpenInflow;
			FireProductionScalarHeunSolveResult heunSolve;
			if(!SolveFireProductionScalarHeunFluxStageCPU(request_.attemptIdentity,
				heunRequest,averaged,heunSolve,error))return false;
			FireProductionScalarFCTResult selectedHeun;
			if(!OwnerApplySelectedAlpha(heunRequest,heunSolve.scalar,
				r1.scalarAcceptance.sharedFaceAlpha,selectedHeun,error))return false;
			heunSolve.scalar=std::move(selectedHeun);
			heunSolve.alphaIdentity=OwnerHeunAlphaIdentity(heunSolve.attemptIdentity,
				heunSolve.averageCompositionIdentity,heunSolve.parentCompositionIdentity,
				heunSolve.scalar.sharedFaceAlpha);
			if(!SameOwnerFloatBits(heunSolve.scalar.accepted,committed)||
				!heunSolve.scalar.commutingIdentityAvailable)
				return Fail(error,"projected-Heun R1 terminal alpha lineage differs");
			FireProductionScalarEOSAcceptanceRequest eosRequest;
			eosRequest.shape=request_.source.Shape();eosRequest.timeStepS=request_.source.TimeStepS();
			eosRequest.attemptIdentity=request_.attemptIdentity;
			eosRequest.stage=FireProductionScalarEOSStage::QNPlus1;
			eosRequest.producerPrecision=FireStateProducerPrecision::Binary32;
			eosRequest.methaneRecordId=request_.source.MethaneRecordId();
			eosRequest.caseRecordEnvelope=request_.caseRecordEnvelope;
			eosRequest.caseBracketInversion=request_.physicalContract.canonicalInversionUpperK!=0.0;
			eosRequest.conservativeValues=committed;
			FireProductionScalarEOSAcceptanceResult committedEOS;
			if(!EvaluateFireProductionScalarEOSAcceptanceCPU(eosRequest,committedEOS,error))
				return false;
			if(committedEOS.caseRecordId!=request_.source.CaseRecordId()||
				!committedEOS.accepted)return Fail(error,
					"projected-Heun R1 EOS case lineage differs");
			FireProductionCompatibleFCTMomentumResult advection0,advection1;
			if(request_.centeredMomentumCarrier){
				// r264: each Heun term carries momentum with its own stage state's
				// centred carrier (R0: Q^n, R1: the predictor) under the R1 alpha.
				std::vector<float> beginningGas,predictorGas;
				if(!OwnerGasDensity(request_.source.Shape(),request_.beginningConservativeValues,
					beginningGas)||!OwnerGasDensity(request_.source.Shape(),predictor_,predictorGas))
					return Fail(error,"projected-Heun R1 centred carrier gas density is invalid");
				if(!EvaluateFireProductionCompatibleHeunMomentumCenteredCPU(work_.r0.flux,heunSolve,
					work_.r0.projection.velocityMPerS,beginningGas,advection0,error)||
					!EvaluateFireProductionCompatibleHeunMomentumCenteredCPU(r1.flux,heunSolve,
						r1.projection.velocityMPerS,predictorGas,advection1,error))return false;
			}else if(!EvaluateFireProductionCompatibleHeunMomentumCPU(work_.r0.flux,heunSolve,
				work_.r0.projection.velocityMPerS,advection0,error)||
				!EvaluateFireProductionCompatibleHeunMomentumCPU(r1.flux,heunSolve,
					r1.projection.velocityMPerS,advection1,error))return false;
			std::array<std::vector<float>,3> heunMomentum;
			const float halfDt=0.5f*request_.source.TimeStepS();
			for(unsigned int axis=0u;axis<3u;++axis){
				heunMomentum[axis].resize(request_.beginningMomentumKGPerM2S[axis].size());
				for(std::size_t face=0u;face<heunMomentum[axis].size();++face){
					const float value=request_.beginningMomentumKGPerM2S[axis][face]+halfDt*(
						work_.r0.nonpressure.combinedMomentumRateKGPerM2S2[axis][face]+
						r1.nonpressure.combinedMomentumRateKGPerM2S2[axis][face]-
						advection0.advectionRateKGPerM2S2[axis][face]-
						advection1.advectionRateKGPerM2S2[axis][face]);
					if(!std::isfinite(value))return Fail(error,
						"projected-Heun Heun provisional momentum overflowed");
					heunMomentum[axis][face]=value;
				}
			}
			work_.r1=std::move(r1);work_.averagedFlux=std::move(averaged);
			work_.heunSolve=std::move(heunSolve);work_.committedEOS=std::move(committedEOS);
			work_.conservativeValues=std::move(committed);heunMomentum_=std::move(heunMomentum);
			stageGuard.Commit(State::R1Complete);if(error)error->clear();return true;
		} catch(const std::bad_alloc&){return Fail(error,
			"projected-Heun R1 allocation failed");}
	}

	// Stage R2: integrates open-boundary Bernoulli head from R0/R1, performs the
	// endpoint projection + endpoint physical-flux divergence target closure on
	// Q^{n+1}, publishes step-average pressure, and mints the owner seal.
	bool FireProductionProjectedHeunCPUOwner::SolveR2(
		const FireProductionProjectedHeunTransportProvider& provider,
		FireProductionProjectedHeunOwnerResult& result,std::string* error)
	{
		static_assert(std::is_nothrow_move_assignable<
			FireProductionProjectedHeunOwnerResult>::value,
			"projected-Heun publication commit must not throw");
		result=FireProductionProjectedHeunOwnerResult();
		OwnerResultPublicationGuard publicationGuard(result);
		if(state_!=State::R1Complete)return Fail(error,
			"projected-Heun R2 is out of order");
		OwnerStageStateGuard<State> stageGuard(state_,State::R2InProgress);
		try {
			const FireProductionProjectionShape& shape=request_.scalarContract.shape;
			const std::size_t cells=shape.CellCount();
			std::vector<float> gasDensity;
			if(!OwnerGasDensity(shape,work_.conservativeValues,gasDensity))
				return Fail(error,"projected-Heun R2 gas density is invalid");
			std::array<std::vector<float>,6> integratedHead;
			if(!OwnerIntegratedOpenHead(shape,request_.scalarContract.boundary,
				request_.forceContract.ambientDensityKGPerM3,work_.r0.projection,
				work_.r1.projection,integratedHead,error))return false;
			std::array<std::vector<unsigned char>,6> active=
				work_.r1.projection.pressureOpenInflow;
			auto projectionRequest=[&](const bool deriveEndpoint){
				FireProductionProjectionRequest projection;
				projection.shape=shape;projection.timeStepS=request_.source.TimeStepS();
				projection.ambientDensityKGPerM3=request_.forceContract.ambientDensityKGPerM3;
				projection.boundary=request_.scalarContract.boundary;
				projection.bottomFuelMask=request_.physicalContract.bottomFuelMask;
				projection.bottomFuelMassFluxKGPerM2S=request_.physicalContract.bottomFuelMassFluxKGPerM2S;
				if(!projection.bottomFuelMask.empty()){
					projection.injectedGasDensityKGPerM3=0.0f;
					for(std::size_t component=1u;component<=6u;++component)
						projection.injectedGasDensityKGPerM3+=request_.physicalContract.injectedConservative[component];}
				projection.gasDensityKGPerM3=gasDensity;
				projection.provisionalMomentumKGPerM2S=heunMomentum_;
				projection.cpuResidentSchedule=request_.residentProjectionSchedule;
				projection.fastAdaptiveVCycles=request_.fastAdaptiveVCycles;
				projection.openClassificationMode=
					FireProductionProjectionUseSealedOpenClassification;
				projection.openHeadMode=FireProductionProjectionUseSealedOpenHead;
				projection.outputClassificationMode=deriveEndpoint?
					FireProductionProjectionDeriveEndpointOpenClassification:
					FireProductionProjectionPreserveOpenClassification;
				projection.endpointVelocityToleranceMPerS=request_.endpointVelocityToleranceMPerS;
				projection.sealedPressureOpenInflow=active;
				projection.sealedPressureOpenDynamicPressurePa=integratedHead;
				return projection;
			};
			auto endpointFlux=[&](const FireProductionProjectionResult& projected,
				const std::uint64_t targetIdentity,
				FireProductionProjectedHeunTransportCoefficients& coefficients,
				FireProductionScalarPhysicalFluxPrerequisiteResult& flux)->bool{
				const std::uint64_t projectionIdentity=
					OwnerProjectionIdentity(targetIdentity,projected);
				std::vector<float> contextState=work_.conservativeValues;
				std::vector<float> contextTemperature=work_.committedEOS.temperatureK;
				std::array<std::vector<float>,3> contextVelocity=projected.velocityMPerS;
				FireProductionProjectedHeunTransportContext context;
				context.stage=FireProductionProjectedHeunStage::R2;
				context.attemptIdentity=request_.attemptIdentity;
				context.parentCandidateIdentity=work_.r1.acceptedCandidateIdentity;
				context.projectionIdentity=projectionIdentity;
				context.conservativeValues=&contextState;
				context.temperatureK=&contextTemperature;
				context.projectedVelocityMPerS=&contextVelocity;
				const FireProductionProjectedHeunTransportContext authorityContext=context;
				coefficients=FireProductionProjectedHeunTransportCoefficients();
				const bool evaluated=provider.Evaluate(context,coefficients,error);
				if(!SameOwnerTransportContext(context,authorityContext)||
					!SameOwnerFloatBits(contextState,work_.conservativeValues)||
					!SameOwnerFloatBits(contextTemperature,work_.committedEOS.temperatureK)||
					!SameOwnerFloatBits(contextVelocity,projected.velocityMPerS))return Fail(error,
						"projected-Heun R2 transport context was mutated");
				if(!evaluated)return false;
				if(coefficients.stage!=FireProductionProjectedHeunStage::R2||
					coefficients.attemptIdentity!=request_.attemptIdentity||
					coefficients.parentCandidateIdentity!=work_.r1.acceptedCandidateIdentity||
					coefficients.projectionIdentity!=projectionIdentity||
					coefficients.diffusivityM2PerS.size()!=cells||
					coefficients.conductivityWPerMK.size()!=cells||
					coefficients.molecularKinematicViscosityM2PerS.size()!=cells)
					return Fail(error,"projected-Heun R2 transport lineage differs");
				if(coefficients.publicationIdentity==0u||coefficients.publicationIdentity!=
					FireProductionProjectedHeunTransportPublicationIdentity(
						authorityContext,coefficients))
					return Fail(error,"projected-Heun R2 transport payload differs");
				FireProductionScalarPhysicalFluxPrerequisiteRequest physical=
					request_.physicalContract;
				if(physical.fuelRecordId.empty())physical.fuelRecordId=request_.source.MethaneRecordId();
				physical.conservativeValues=work_.conservativeValues;
				physical.temperatureK=work_.committedEOS.temperatureK;
				physical.diffusivityM2PerS=coefficients.diffusivityM2PerS;
				physical.conductivityWPerMK=coefficients.conductivityWPerMK;
				physical.frozenVelocityMPerS=projected.velocityMPerS;
				physical.pressureOpenInflow=projected.pressureOpenInflow;
				return BuildFireProductionScalarPhysicalFluxPrerequisiteCPU(physical,flux,error);
			};

			// Bootstrap the endpoint map from a force-inclusive projection.  The raw
			// zero target never crosses the owner boundary; only EndpointBase can mint
			// the first authenticated f_N,2 target.
			const std::array<std::vector<unsigned char>,6> bootstrapClass=active;
			FireProductionProjectionRequest bootstrap=projectionRequest(true);
			bootstrap.divergenceTargetPerS.assign(cells,0.0f);
			FireProductionProjectionResult bootstrapProjection;
			if(!ProjectFireProductionCPU(bootstrap,bootstrapProjection,error))return Fail(error,
				"projected-Heun R2 bootstrap projection failed");
			if(OwnerTestFailure("projection-validation-r2-bootstrap"))
				bootstrapProjection.validationPassed=false;
			if(
				!bootstrapProjection.validationPassed)return Fail(error,
					"projected-Heun R2 bootstrap projection validation failed");
			const std::array<std::vector<float>,3>* bootstrapDiscrepancyVelocity=
				&bootstrapProjection.velocityMPerS;
			std::array<std::vector<float>,3> injectedBootstrapDiscrepancyVelocity;
			if(OwnerTestFailure("r2-bootstrap-used-class-discrepancy")){
				injectedBootstrapDiscrepancyVelocity=bootstrapProjection.velocityMPerS;
				for(unsigned int side=0u;side<6u;++side)if(
					request_.scalarContract.boundary[side]==
						FireProductionProjectionPressureOpen&&
					!bootstrapClass[side].empty()){
					const unsigned int axis=side/2u;const bool positive=(side&1u)!=0u;
					const std::size_t x=axis==0u?(positive?shape.nx:0u):0u;
					const std::size_t y=axis==1u?(positive?shape.ny:0u):0u;
					const std::size_t z=axis==2u?(positive?shape.nz:0u):0u;
					const float outward=bootstrapClass[side][0u]?
						request_.endpointVelocityToleranceMPerS+0.25f:
						-request_.endpointVelocityToleranceMPerS-0.25f;
					injectedBootstrapDiscrepancyVelocity[axis][FaceIndex(
						shape,axis,x,y,z)]=(positive?1.0f:-1.0f)*outward;
					bootstrapProjection.pressureOpenInflow[side][0u]=
						static_cast<unsigned char>(bootstrapClass[side][0u]^1u);
					break;
				}
				bootstrapDiscrepancyVelocity=&injectedBootstrapDiscrepancyVelocity;
			}
			const float bootstrapTrajectoryMaximum=OwnerOpenClassDiscrepancy(shape,
				request_.scalarContract.boundary,bootstrapClass,
				*bootstrapDiscrepancyVelocity,request_.endpointVelocityToleranceMPerS);
			active=bootstrapProjection.pressureOpenInflow;
			FireProductionProjectedHeunTransportCoefficients bootstrapCoefficients;
			FireProductionScalarPhysicalFluxPrerequisiteResult bootstrapFlux;
			if(!endpointFlux(bootstrapProjection,0u,bootstrapCoefficients,bootstrapFlux))return false;
			FireProductionScalarProjectionTargetSeal endpointTarget;
			if(!FireProductionProjectedHeunTargetAuthority::EndpointBase(bootstrapFlux,
				work_.conservativeValues,work_.committedEOS.temperatureK,request_.source,
				endpointTarget,error))return false;

			FireProductionProjectedHeunCoupledStageResult r2;
			FireProductionProjectionResult priorProjection;
			FireProductionProjectedHeunTransportCoefficients priorCoefficients;
			FireProductionProjectedHeunTransportCoefficients acceptedCoefficients;
			using OpenClass=std::array<std::vector<unsigned char>,6>;
			std::vector<OpenClass> activeHistory,provedCycleBranches;
			float activeTrajectoryMaximum=bootstrapTrajectoryMaximum;
			bool havePrior=false,frozenCycle=false,accepted=false;
			bool postFreezeThirdClassInjected=false;
			bool terminalFirstTransitionInjected=false,terminalFirstTransitionPending=false,
				terminalFirstTransitionTerminalPending=false;
			auto captureIterationTrace=[&](const std::uint32_t iteration,
				const FireProductionScalarProjectionTargetSeal* projectionTarget,
				const FireProductionScalarProjectionTargetSeal& producedTarget,
				const FireProductionProjectionResult& projection,
				const OpenClass& activeClass,
				const OpenClass& nextClass,
				const FireProductionProjectedHeunTransportCoefficients& coefficients,
				const FireProductionScalarPhysicalFluxPrerequisiteResult& flux){
				if(!request_.qualificationCaptureIterationTrace)return;
				FireProductionProjectedHeunIterationTrace trace;trace.iteration=iteration;
				if(projectionTarget)trace.projectionTargetPerS=projectionTarget->TargetPerS();
				else trace.projectionTargetPerS.assign(cells,0.0f);
				trace.producedTargetPerS=producedTarget.TargetPerS();
				trace.activeClass=activeClass;trace.nextActiveClass=nextClass;
				trace.projectedVelocityMPerS=projection.velocityMPerS;
				trace.provisionalMomentumKGPerM2S=heunMomentum_;
				trace.sealedPressureOpenDynamicPressurePa=integratedHead;
				trace.transportConservativeValues=work_.conservativeValues;
				trace.acceptedConservativeValues=work_.conservativeValues;
				trace.acceptedCandidateIdentity=work_.committedEOS.acceptanceIdentity;
				trace.transportTemperatureK=work_.committedEOS.temperatureK;
				trace.diffusivityM2PerS=coefficients.diffusivityM2PerS;
				trace.conductivityWPerMK=coefficients.conductivityWPerMK;
				trace.molecularKinematicViscosityM2PerS=
					coefficients.molecularKinematicViscosityM2PerS;
				trace.gasDensityKGPerM3=gasDensity;
				trace.physicalMassFluxKGPerM2S=flux.physicalMassFluxKGPerM2S;
				trace.physicalEnergyFluxWPerM2=flux.physicalEnergyFluxWPerM2;
				trace.representedPressureRatio.resize(cells);
				for(std::size_t cell=0u;cell<cells;++cell){std::array<double,9> tuple={{}};
					for(std::size_t component=0u;component<9u;++component)tuple[component]=
						static_cast<double>(work_.conservativeValues[component*cells+cell]);
					double ratio=0.0;
					const RISE::FireSimulationMethaneRecord* pR2Fuel=
						RISE::FireSimulationMethaneRecord::FindPhysicalFuelByRecordId(
							request_.source.MethaneRecordId());
					(pR2Fuel?*pR2Fuel:RISE::FireSimulationMethaneRecord::PhysicalV1()).
						AcceptedConservativeVolumeRatioByComponentOrder(tuple.data(),tuple.size(),
							FireStateProducerPrecision::Binary32,ratio,0);
					trace.representedPressureRatio[cell]=static_cast<float>(ratio);}
				trace.faceDensityKGPerM3=projection.faceDensityKGPerM3;
				trace.projectedMomentumKGPerM2S=projection.momentumKGPerM2S;
				trace.maximumPostProjectionResidualPerS=
					projection.maximumPostProjectionResidualPerS;
				r2.qualificationIterationTrace.push_back(std::move(trace));
			};
			captureIterationTrace(std::numeric_limits<std::uint32_t>::max(),
				nullptr,endpointTarget,
				bootstrapProjection,bootstrapClass,active,bootstrapCoefficients,bootstrapFlux);
			auto addCycleBranch=[&](const OpenClass& branch){
				if(std::find(provedCycleBranches.begin(),provedCycleBranches.end(),branch)==
					provedCycleBranches.end())provedCycleBranches.push_back(branch);
			};
			auto recordCycle=[&](){
				r2.activeSetDiscontinuousClass=true;
				r2.activeSetCycleLength=static_cast<std::uint32_t>(provedCycleBranches.size());
				r2.activeSetDifferingFaceCount=0u;
				if(provedCycleBranches.empty())return;
				for(unsigned int side=0u;side<6u;++side)for(std::size_t face=0u;
					face<provedCycleBranches.front()[side].size();++face){
					bool differs=false;for(const OpenClass& branch:provedCycleBranches)
						differs=differs||branch[side][face]!=
							provedCycleBranches.front()[side][face];
					r2.activeSetDifferingFaceCount+=differs?1u:0u;
				}
			};
			auto canonicalProjection=[&](const FireProductionScalarProjectionTargetSeal& ownerTarget,
				const OpenClass* terminalRejectedClass,FireProductionProjectionResult& selectedProjection,
				OpenClass& selectedClass)->bool{
				if(provedCycleBranches.empty())return Fail(error,
					"projected-Heun R2 canonical active class set is empty");
				std::size_t selected=0u;float selectedDiscrepancy=0.0f;bool haveSelected=false;
				for(std::size_t i=0u;i<provedCycleBranches.size();++i){
					++r2.activeSetCanonicalProjectionCount;
					active=provedCycleBranches[i];FireProductionProjectionResult branch;
					if(!ProjectFireProductionScalarTargetCPU(projectionRequest(false),ownerTarget,
						branch,error))return Fail(error,
							"projected-Heun R2 canonical active class projection failed");
					if(OwnerTestFailure("projection-validation-selected-cycle"))
						branch.validationPassed=false;
					if(!branch.validationPassed)return Fail(error,
						"projected-Heun R2 canonical active class validation failed");
					float discrepancy=OwnerOpenClassDiscrepancy(shape,
						request_.scalarContract.boundary,provedCycleBranches[i],branch.velocityMPerS,
						request_.endpointVelocityToleranceMPerS);
					if(!terminalRejectedClass&&OwnerTestFailure("active-cycle-selection-bias")&&
						i==0u)
						discrepancy=std::numeric_limits<float>::max();
					activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,discrepancy);
					if(!haveSelected||discrepancy<selectedDiscrepancy||
						(discrepancy==selectedDiscrepancy&&OwnerActiveClassLess(
							provedCycleBranches[i],provedCycleBranches[selected]))){
						selected=i;selectedDiscrepancy=discrepancy;
						selectedProjection=std::move(branch);haveSelected=true;
					}
				}
				if(terminalRejectedClass&&
					OwnerTestFailure("terminal-canonical-winner-bias-r2")&&
					provedCycleBranches.size()>1u){
					selected=(selected+1u)%provedCycleBranches.size();
					++r2.activeSetCanonicalProjectionCount;active=provedCycleBranches[selected];
					FireProductionProjectionResult alternate;
					if(!ProjectFireProductionScalarTargetCPU(projectionRequest(false),ownerTarget,
						alternate,error))return Fail(error,
							"projected-Heun R2 terminal canonical winner projection failed");
					if(!alternate.validationPassed)return Fail(error,
						"projected-Heun R2 terminal canonical winner validation failed");
					activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,
						OwnerOpenClassDiscrepancy(shape,request_.scalarContract.boundary,
							provedCycleBranches[selected],alternate.velocityMPerS,
							request_.endpointVelocityToleranceMPerS));
					selectedProjection=std::move(alternate);
				}
				selectedClass=provedCycleBranches[selected];active=selectedClass;return true;
			};
			for(std::uint32_t iteration=0u;iteration<request_.maximumPicardIterations;
				++iteration){
				FireProductionProjectionResult projected;
				const OpenClass projectedClass=active;
				if(!ProjectFireProductionScalarTargetCPU(
					projectionRequest(!frozenCycle),endpointTarget,projected,error))
					return Fail(error,"projected-Heun R2 projection failed");
				if(OwnerTestFailure("projection-validation-r2-endpoint"))
					projected.validationPassed=false;
				if(!projected.validationPassed)return Fail(error,
						"projected-Heun R2 projection validation failed");
				if(terminalFirstTransitionPending){
					projected.pressureOpenInflow=projectedClass;
					terminalFirstTransitionPending=false;
				}
				if(OwnerTestFailure("active-cycle-r2")&&!frozenCycle){
					projected.pressureOpenInflow=active;
					for(unsigned int side=0u;side<6u;++side)if(
						request_.scalarContract.boundary[side]==
							FireProductionProjectionPressureOpen&&
						!projected.pressureOpenInflow[side].empty()){
						projected.pressureOpenInflow[side][0u]=static_cast<unsigned char>(
						projected.pressureOpenInflow[side][0u]^1u);break;
					}
				if(frozenCycle&&!postFreezeThirdClassInjected&&
					OwnerTestFailure("post-freeze-third-class-r2"))
					for(unsigned int side=0u;side<6u;++side)if(
						request_.scalarContract.boundary[side]==
							FireProductionProjectionPressureOpen&&
						projected.pressureOpenInflow[side].size()>1u){
						projected.pressureOpenInflow[side][1u]=static_cast<unsigned char>(
							projected.pressureOpenInflow[side][1u]^1u);
						postFreezeThirdClassInjected=true;break;
					}
				}
				const std::array<std::vector<float>,3>* discrepancyVelocity=
					&projected.velocityMPerS;
				std::array<std::vector<float>,3> injectedDiscrepancyVelocity;
				if(OwnerTestFailure("r2-used-class-discrepancy")){
					injectedDiscrepancyVelocity=projected.velocityMPerS;
					for(unsigned int side=0u;side<6u;++side)if(
						request_.scalarContract.boundary[side]==
							FireProductionProjectionPressureOpen&&
						!projectedClass[side].empty()){
						const unsigned int axis=side/2u;const bool positive=(side&1u)!=0u;
						const std::size_t x=axis==0u?(positive?shape.nx:0u):0u;
						const std::size_t y=axis==1u?(positive?shape.ny:0u):0u;
						const std::size_t z=axis==2u?(positive?shape.nz:0u):0u;
						const float outward=projectedClass[side][0u]?
							request_.endpointVelocityToleranceMPerS+0.25f:
							-request_.endpointVelocityToleranceMPerS-0.25f;
						injectedDiscrepancyVelocity[axis][FaceIndex(shape,axis,x,y,z)]=
							(positive?1.0f:-1.0f)*outward;
						break;
					}
					discrepancyVelocity=&injectedDiscrepancyVelocity;
				}
				activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,
					OwnerOpenClassDiscrepancy(shape,request_.scalarContract.boundary,
						projectedClass,*discrepancyVelocity,
						request_.endpointVelocityToleranceMPerS));
				bool classStable=frozenCycle||
					projected.pressureOpenInflow==projectedClass;
				if(frozenCycle){
					addCycleBranch(projectedClass);
					addCycleBranch(projected.pressureOpenInflow);recordCycle();
				}
				if(!frozenCycle&&!classStable){
					if(activeHistory.empty()||activeHistory.back()!=projectedClass)
						activeHistory.push_back(projectedClass);
					auto repeated=std::find(activeHistory.begin(),activeHistory.end(),
						projected.pressureOpenInflow);
					if(repeated!=activeHistory.end()){
						provedCycleBranches.assign(repeated,activeHistory.end());
						OpenClass selectedClass;
						if(!canonicalProjection(endpointTarget,0,projected,selectedClass))return false;
						active=selectedClass;frozenCycle=true;classStable=true;recordCycle();
					}else{
						activeHistory.push_back(projected.pressureOpenInflow);
						active=projected.pressureOpenInflow;
					}
				}else if(!frozenCycle)active=projected.pressureOpenInflow;
				FireProductionProjectedHeunTransportCoefficients coefficients;
				FireProductionScalarPhysicalFluxPrerequisiteResult flux;
				if(!endpointFlux(projected,endpointTarget.TargetIdentity(),coefficients,flux))
					return false;
				FireProductionScalarProjectionTargetSeal nextTarget;
				if(!FireProductionProjectedHeunTargetAuthority::EndpointBase(flux,
					work_.conservativeValues,work_.committedEOS.temperatureK,request_.source,
					nextTarget,error))return false;
				captureIterationTrace(iteration,&endpointTarget,nextTarget,projected,
					projectedClass,projected.pressureOpenInflow,coefficients,flux);
				float targetResidual=0.0f,momentumResidual=0.0f,coefficientResidual=0.0f;
				for(std::size_t cell=0u;cell<cells;++cell)targetResidual=std::max(
					targetResidual,std::fabs(nextTarget.TargetPerS()[cell]-
						endpointTarget.TargetPerS()[cell]));
				if(havePrior){
					for(unsigned int axis=0u;axis<3u;++axis)for(std::size_t face=0u;
						face<projected.momentumKGPerM2S[axis].size();++face)
						momentumResidual=std::max(momentumResidual,std::fabs(
							projected.momentumKGPerM2S[axis][face]-
							priorProjection.momentumKGPerM2S[axis][face])/shape.cellWidthM);
					for(std::size_t cell=0u;cell<cells;++cell)coefficientResidual=std::max({
						coefficientResidual,std::fabs(coefficients.diffusivityM2PerS[cell]-
							priorCoefficients.diffusivityM2PerS[cell]),std::fabs(
							coefficients.conductivityWPerMK[cell]-priorCoefficients.
							conductivityWPerMK[cell]),std::fabs(coefficients.
							molecularKinematicViscosityM2PerS[cell]-priorCoefficients.
							molecularKinematicViscosityM2PerS[cell])});
				}
				const float residual=std::max({targetResidual,momentumResidual,
					coefficientResidual});
				r2.picardResidualPerS.push_back(residual);
				if(havePrior&&classStable&&residual<=request_.projectionTolerancePerS){
					const OpenClass terminalUsedClass=active;
					FireProductionProjectionResult terminalProjection;
					if(!ProjectFireProductionScalarTargetCPU(projectionRequest(false),nextTarget,
						terminalProjection,error))return Fail(error,
							"projected-Heun R2 terminal projection failed");
					if(OwnerTestFailure("projection-validation-r2-terminal"))
						terminalProjection.validationPassed=false;
					if(!terminalProjection.validationPassed)return Fail(error,
						"projected-Heun R2 terminal projection validation failed");
					OpenClass terminalNextClass=OwnerNextOpenClass(shape,
						request_.scalarContract.boundary,terminalUsedClass,
						terminalProjection.velocityMPerS,
						request_.endpointVelocityToleranceMPerS);
					if(terminalFirstTransitionTerminalPending){
						terminalNextClass=terminalUsedClass;
						terminalFirstTransitionTerminalPending=false;
					}
					bool forcedTerminalFirstTransition=false;
					if(!terminalFirstTransitionInjected&&
						OwnerTestFailure("terminal-first-transition-r2")){
						for(unsigned int side=0u;side<6u;++side)if(
							request_.scalarContract.boundary[side]==
								FireProductionProjectionPressureOpen&&
							!terminalNextClass[side].empty()){
							terminalNextClass[side][0u]=static_cast<unsigned char>(
								terminalUsedClass[side][0u]^1u);break;
						}
						terminalFirstTransitionInjected=true;
						terminalFirstTransitionPending=true;
						terminalFirstTransitionTerminalPending=true;
						forcedTerminalFirstTransition=true;
					}
					bool terminalFirstTransition=false;
					if(forcedTerminalFirstTransition){
						activeHistory.clear();activeHistory.push_back(terminalNextClass);
						terminalFirstTransition=true;
					}else if(!frozenCycle&&terminalNextClass!=terminalUsedClass){
						if(activeHistory.empty()||activeHistory.back()!=terminalUsedClass)
							activeHistory.push_back(terminalUsedClass);
						auto repeated=std::find(activeHistory.begin(),activeHistory.end(),
							terminalNextClass);
						if(repeated==activeHistory.end()){
							activeHistory.push_back(terminalNextClass);
							terminalFirstTransition=true;
						}else{
							provedCycleBranches.assign(repeated,activeHistory.end());
							frozenCycle=true;
						}
					}
					if(frozenCycle){
						addCycleBranch(terminalUsedClass);addCycleBranch(terminalNextClass);
						OpenClass selectedClass;
						if(!canonicalProjection(nextTarget,&terminalUsedClass,
							terminalProjection,selectedClass))return false;
						terminalNextClass=selectedClass;recordCycle();
					}
					activeTrajectoryMaximum=std::max(activeTrajectoryMaximum,
						OwnerOpenClassDiscrepancy(shape,request_.scalarContract.boundary,
							terminalProjection.pressureOpenInflow,
							terminalProjection.velocityMPerS,
							request_.endpointVelocityToleranceMPerS));
					FireProductionProjectedHeunTransportCoefficients terminalCoefficients;
					FireProductionScalarPhysicalFluxPrerequisiteResult terminalFlux;
					if(!endpointFlux(terminalProjection,nextTarget.TargetIdentity(),
						terminalCoefficients,terminalFlux))return false;
					FireProductionScalarProjectionTargetSeal terminalTarget;
					if(!FireProductionProjectedHeunTargetAuthority::EndpointBase(terminalFlux,
						work_.conservativeValues,work_.committedEOS.temperatureK,request_.source,
						terminalTarget,error))return false;
					captureIterationTrace(iteration|UINT32_C(0x80000000),&nextTarget,
						terminalTarget,terminalProjection,terminalUsedClass,terminalNextClass,
						terminalCoefficients,terminalFlux);
					float verificationResidual=0.0f;
					for(std::size_t cell=0u;cell<cells;++cell)verificationResidual=std::max({
						verificationResidual,std::fabs(terminalTarget.TargetPerS()[cell]-
							nextTarget.TargetPerS()[cell]),
						std::fabs(terminalCoefficients.diffusivityM2PerS[cell]-
							coefficients.diffusivityM2PerS[cell]),
						std::fabs(terminalCoefficients.conductivityWPerMK[cell]-
							coefficients.conductivityWPerMK[cell]),
						std::fabs(terminalCoefficients.molecularKinematicViscosityM2PerS[cell]-
							coefficients.molecularKinematicViscosityM2PerS[cell])});
					for(unsigned int axis=0u;axis<3u;++axis)for(std::size_t face=0u;
						face<terminalProjection.momentumKGPerM2S[axis].size();++face)
						verificationResidual=std::max(verificationResidual,std::fabs(
							terminalProjection.momentumKGPerM2S[axis][face]-
							projected.momentumKGPerM2S[axis][face])/shape.cellWidthM);
					if(terminalFirstTransition||
						verificationResidual>request_.projectionTolerancePerS){
						endpointTarget=std::move(terminalTarget);
						priorProjection=std::move(terminalProjection);
						priorProjection.pressureOpenInflow=terminalNextClass;
						priorCoefficients=std::move(terminalCoefficients);
						active=std::move(terminalNextClass);havePrior=true;continue;
					}
					r2.stage=FireProductionProjectedHeunStage::R2;
					r2.projection=std::move(terminalProjection);
					r2.endpointPhysicalFlux=std::move(terminalFlux);
					r2.projectionTarget=std::move(nextTarget);
					r2.target=std::move(terminalTarget);
					r2.parentCandidateIdentity=work_.r1.acceptedCandidateIdentity;
					r2.acceptedCandidateIdentity=work_.r1.acceptedCandidateIdentity;
					r2.acceptedIterationCount=iteration+1u;
					r2.maximumActiveSetComplementarityDiscrepancyMPerS=
						activeTrajectoryMaximum;
					acceptedCoefficients=std::move(terminalCoefficients);
					accepted=true;break;
				}
				endpointTarget=std::move(nextTarget);priorProjection=std::move(projected);
				priorCoefficients=std::move(coefficients);havePrior=true;
			}
			if(!accepted)return Fail(error,"projected-Heun R2 endpoint Picard did not converge");
			FireProductionNonpressureMomentumRHSRequest force;
			force.force=request_.forceContract;
			force.force.cellGasDensityKGPerM3=gasDensity;
			force.force.molecularKinematicViscosityM2PerS=
				acceptedCoefficients.molecularKinematicViscosityM2PerS;
			force.force.faceDensityKGPerM3=r2.projection.faceDensityKGPerM3;
			force.force.beginningMomentumKGPerM2S=r2.projection.momentumKGPerM2S;
			if(!request_.source.ChemGasSourceRateKGPerM3S().empty()){
				force.cellGasPhaseSourceRateKGPerM3S=request_.source.ChemGasSourceRateKGPerM3S();
			}else{
				force.cellGasPhaseSourceRateKGPerM3S.assign(cells,0.0f);
				for(std::size_t cell=0u;cell<cells;++cell)for(std::size_t component=1u;
					component<=6u;++component)force.cellGasPhaseSourceRateKGPerM3S[cell]+=
						request_.source.SourceDelta()[component*cells+cell]/request_.source.TimeStepS();
			}
			force.externalMomentumRateKGPerM2S2=request_.externalMomentumRateKGPerM2S2;
			FireProductionNonpressureMomentumRHSResult endpointRHS;
			if(!EvaluateFireProductionNonpressureMomentumRHSCPU(force,endpointRHS,error))return false;
			r2.nonpressure=std::move(endpointRHS);
			FireProductionProjectedHeunOwnerResult completed=work_;
			completed.r2=std::move(r2);
			completed.momentumKGPerM2S=completed.r2.projection.momentumKGPerM2S;
			completed.velocityMPerS=completed.r2.projection.velocityMPerS;
			completed.stepAveragePressurePa=completed.r2.projection.pressurePa;
			completed.heunProvisionalMomentumKGPerM2S=heunMomentum_;
			completed.sourcePacketIdentity=request_.source.PacketIdentity();
			completed.accepted=true;completed.ownerIdentity_=OwnerResultIdentity(completed);
			if(OwnerTestFailure("result-copy"))
				throw std::bad_alloc();
			FireProductionProjectedHeunOwnerResult publication;
			CopyOwnerResultForPublication(completed,publication);
			publication.ownerIdentity_=completed.ownerIdentity_;
			work_=std::move(completed);result=std::move(publication);
			stageGuard.Commit(State::Complete);
			publicationGuard.Commit();
			if(error)error->clear();return true;
		} catch(const std::bad_alloc&){return Fail(error,
			"projected-Heun R2 allocation failed");}
	}

	bool FireProductionProjectedHeunOwnerResultMatches(
		const FireProductionProjectedHeunOwnerResult& result,
		const FireProductionFrozenSourcePacketSeal& expectedSource )
	{
		const std::uint64_t expectedAttempt=expectedSource.AttemptIdentity();
		if(!FireProductionFrozenSourcePacketSealMatches(expectedSource,0)||
			!result.accepted||result.ownerIdentity_==0u||expectedAttempt==0u||
			result.sourcePacketIdentity!=expectedSource.PacketIdentity()||
			!result.predictorEOS.accepted||!result.committedEOS.accepted||
			result.predictorEOS.attemptIdentity!=expectedAttempt||
			result.committedEOS.attemptIdentity!=expectedAttempt||
			result.r0.flux.attemptIdentity!=expectedAttempt||
			result.r1.flux.attemptIdentity!=expectedAttempt||
			result.averagedFlux.attemptIdentity!=expectedAttempt||
			result.heunSolve.attemptIdentity!=expectedAttempt||
			!FireProductionScalarProjectionTargetSealMatches(result.r0.projectionTarget,0)||
			!FireProductionScalarProjectionTargetSealMatches(result.r1.projectionTarget,0)||
			!FireProductionScalarProjectionTargetSealMatches(result.r2.projectionTarget,0)||
			!FireProductionScalarProjectionTargetSealMatches(result.r0.target,0)||
			!FireProductionScalarProjectionTargetSealMatches(result.r1.target,0)||
			!FireProductionScalarProjectionTargetSealMatches(result.r2.target,0)||
			result.r0.projectionTarget.AttemptIdentity()!=expectedAttempt||
			result.r1.projectionTarget.AttemptIdentity()!=expectedAttempt||
			result.r2.projectionTarget.AttemptIdentity()!=expectedAttempt||
			result.r0.target.AttemptIdentity()!=expectedAttempt||
			result.r1.target.AttemptIdentity()!=expectedAttempt||
			result.r2.target.AttemptIdentity()!=expectedAttempt||
			result.r0.acceptedCandidateIdentity==0u||
			result.r1.acceptedCandidateIdentity==0u)return false;
		return OwnerResultIdentity(result)==result.ownerIdentity_;
	}

	// =====================================================================
	// Phase 3a (Lane C): the V2 (11-component) CPU projected-Heun step.
	// =====================================================================

	bool EvaluateFireProductionCompatibleHeunMomentumV2CPU(
		const FireProductionScalarHeunFluxStageV2& stage,
		const FireProductionScalarFCTResult& solve,
		const std::array<std::vector<float>,3>& frozenVelocityMPerS,
		const std::vector<float>* centeredCellTotalDensityKGPerM3,
		FireProductionCompatibleFCTMomentumResult& result,std::string* error )
	{
		result=FireProductionCompatibleFCTMomentumResult();
		try {
			// §2.2.3: the carrier of the V2 MAC momentum is the total mixture
			// (components 2..9), never the gas-only J_g of V1.
			FireProductionCompatibleFCTMomentumRequest request;
			request.shape=stage.compositeFluxPair.shape;
			request.boundary=stage.compositeFluxPair.boundary;
			request.lowGasFluxKGPerM2S=stage.advectiveTotalLowFluxKGPerM2S;
			request.highGasFluxKGPerM2S=stage.advectiveTotalFluxDeltaKGPerM2S;
			request.physicalGasFluxKGPerM2S=stage.physicalTotalMassFluxKGPerM2S;
			request.sharedFaceAlpha=solve.sharedFaceAlpha;
			request.frozenVelocityMPerS=frozenVelocityMPerS;
			if(centeredCellTotalDensityKGPerM3)
				request.centeredCellGasDensityKGPerM3=*centeredCellTotalDensityKGPerM3;
			return EvaluateFireProductionCompatibleFCTMomentumDeltaCPU(request,result,error);
		} catch(const std::bad_alloc&){result=FireProductionCompatibleFCTMomentumResult();
			return Fail(error,"V2 compatible momentum allocation failed");}
	}

	bool ComposeFireProductionBaseDivergenceTargetV2CPU(
		const FireProductionScalarHeunFluxStageV2& stage,
		const std::vector<float>& conservativeValues,
		const std::vector<float>& temperatureK,
		const std::vector<float>& sourceDivergenceTargetPerS,
		std::vector<float>& targetPerS,std::string* error )
	{
		targetPerS.clear();
		try {
			const FireProductionProjectionShape& shape=stage.compositeFluxPair.shape;
			const std::size_t cells=shape.CellCount();
			const std::size_t components=RISE::FireManifoldV2::ComponentCount;
			const std::size_t mass=RISE::FireManifoldV2::MassStateDimension;
			const std::size_t energy=RISE::FireManifoldV2::EnergyComponent;
			const std::array<std::size_t,3>& offset=stage.compositeFluxPair.packedFaceOffset;
			const std::size_t allFaces=offset[2]+FireProductionProjectionFaceCount(shape,2u);
			const RISE::FireSimulationMethaneRecord* fuel=
				RISE::FireSimulationMethaneRecord::FindPhysicalFuelV2ByRecordId(stage.methaneRecordId);
			if(!fuel||cells==0u||conservativeValues.size()!=components*cells||
				temperatureK.size()!=cells||sourceDivergenceTargetPerS.size()!=cells||
				stage.physicalMassFluxKGPerM2S.size()!=mass*allFaces||
				stage.physicalEnergyFluxWPerM2.size()!=allFaces)
				return Fail(error,"V2 base divergence target inputs are malformed");
			const double inverseWidth=1.0/static_cast<double>(shape.cellWidthM);
			std::vector<float> computed(cells,0.0f);
			for(std::size_t cell=0u;cell<cells;++cell){
				std::size_t x=cell%shape.nx,y=(cell/shape.nx)%shape.ny,z=cell/(shape.nx*shape.ny);
				std::array<double,11> state={{}},rate={{}};
				for(std::size_t component=0u;component<components;++component)
					state[component]=static_cast<double>(conservativeValues[component*cells+cell]);
				// The cell's physical rate -div f_N (bed faces included: their f_N is
				// F_imposed minus the advective carrier).
				for(unsigned int axis=0u;axis<3u;++axis){
					std::size_t ux=x,uy=y,uz=z;
					if(axis==0u)++ux;else if(axis==1u)++uy;else ++uz;
					const std::size_t lower=offset[axis]+FaceIndex(shape,axis,x,y,z);
					const std::size_t upper=offset[axis]+FaceIndex(shape,axis,ux,uy,uz);
					for(std::size_t component=0u;component<mass;++component)
						rate[component]+=inverseWidth*(static_cast<double>(stage.physicalMassFluxKGPerM2S[
							component*allFaces+lower])-static_cast<double>(stage.physicalMassFluxKGPerM2S[
							component*allFaces+upper]));
					rate[energy]+=inverseWidth*(static_cast<double>(stage.physicalEnergyFluxWPerM2[lower])-
						static_cast<double>(stage.physicalEnergyFluxWPerM2[upper]));
				}
				double physicalPerS=0.0;
				if(!FireProductionV2DivergenceFromDiscreteRate(*fuel,state.data(),rate.data(),
					static_cast<double>(temperatureK[cell]),physicalPerS,error))return false;
				float target=static_cast<float>(physicalPerS+
					static_cast<double>(sourceDivergenceTargetPerS[cell]));
				if(!std::isfinite(target))return Fail(error,"V2 base divergence target is nonfinite");
				if(target==0.0f)target=0.0f;
				computed[cell]=target;
			}
			targetPerS=std::move(computed);if(error)error->clear();return true;
		} catch(const std::bad_alloc&){targetPerS.clear();
			return Fail(error,"V2 base divergence target allocation failed");}
	}

	bool CorrectFireProductionDivergenceTargetV2CPU(
		const std::vector<float>& baseTargetPerS,
		const std::vector<float>& candidatePressureRatio,
		const float timeStepS,
		const std::array<FireProductionProjectionBoundary,6>& boundary,
		std::vector<float>& targetPerS,std::string* error )
	{
		targetPerS.clear();
		try {
			const std::size_t cells=baseTargetPerS.size();
			if(cells==0u||candidatePressureRatio.size()!=cells)
				return Fail(error,"V2 r70 target correction inputs are malformed");
			std::vector<double> corrected(cells,0.0);
			double mean=0.0;
			for(std::size_t cell=0u;cell<cells;++cell){
				double drain=0.0;
				if(!FireProductionMonitoredManifoldPolicy::SignedTailDrainPerS(
					static_cast<double>(candidatePressureRatio[cell]),static_cast<double>(timeStepS),
					drain,error))return false;
				corrected[cell]=static_cast<double>(baseTargetPerS[cell])+drain;
				mean+=corrected[cell];
			}
			bool pressureOpen=false;
			for(const FireProductionProjectionBoundary value:boundary)
				pressureOpen=pressureOpen||value==FireProductionProjectionPressureOpen;
			// A closed or periodic domain admits only a zero-mean divergence.
			if(!pressureOpen)mean/=static_cast<double>(cells);else mean=0.0;
			std::vector<float> computed(cells,0.0f);
			for(std::size_t cell=0u;cell<cells;++cell){
				float value=static_cast<float>(corrected[cell]-mean);
				if(!std::isfinite(value))return Fail(error,"V2 r70 target overflowed");
				if(value==0.0f)value=0.0f;
				computed[cell]=value;
			}
			targetPerS=std::move(computed);if(error)error->clear();return true;
		} catch(const std::bad_alloc&){targetPerS.clear();
			return Fail(error,"V2 r70 target allocation failed");}
	}

	std::uint64_t FireProductionV2SourceIdentity(const FireProductionProjectedHeunV2Request& request)
	{
		std::uint64_t hash=UINT64_C(14695981039346656037);
		static const char domain[]="RISE V2 source step binding v1";
		for(const unsigned char byte:domain)OwnerHashByte(hash,byte);
		const FireProductionScalarFCTV2Request& contract=request.scalarContract;
		OwnerHashUInt64(hash,contract.shape.nx);OwnerHashUInt64(hash,contract.shape.ny);
		OwnerHashUInt64(hash,contract.shape.nz);OwnerHashFloat(hash,contract.shape.cellWidthM);
		OwnerHashFloat(hash,contract.timeStepS);
		OwnerHashFloats(hash,request.sourceDelta);
		OwnerHashFloats(hash,request.divergenceTargetPerS);
		OwnerHashUInt64(hash,contract.bottomBed.inletMask.size());
		for(const unsigned char value:contract.bottomBed.inletMask)OwnerHashByte(hash,value);
		OwnerHashFloats(hash,contract.bottomBed.fuelMassFluxKGPerM2S);
		OwnerHashFloats(hash,contract.bottomBed.waterMassFluxKGPerM2S);
		OwnerHashFloats(hash,contract.bottomBed.thermalFluxWPerM2);
		OwnerHashFloats(hash,request.bottomInjectionDensityKGPerM3);
		return hash==0u?1u:hash;
	}

	bool AdvanceFireProductionProjectedHeunV2CPU(
		const FireProductionProjectedHeunV2Request& request,
		const FireProductionV2TemperatureInversion& eos,
		FireProductionProjectedHeunV2Result& result,std::string* error )
	{
		result=FireProductionProjectedHeunV2Result();
		try {
			const FireProductionScalarFCTV2Request& contract=request.scalarContract;
			const FireProductionProjectionShape& shape=contract.shape;
			const std::size_t cells=shape.CellCount();
			const std::size_t components=RISE::FireManifoldV2::ComponentCount;
			const float dt=contract.timeStepS;
			if(!eos)return Fail(error,"V2 step has no accepted-state EOS");
			if(cells==0u||request.beginningConservativeValues.size()!=components*cells||
				request.beginningTemperatureK.size()!=cells||
				request.sourceDelta.size()!=components*cells||
				request.divergenceTargetPerS.size()!=cells||!(dt>0.0f)||!std::isfinite(dt))
				return Fail(error,"V2 step cell inputs are malformed");
			// The source increment, its S_div and the bed operands belong to this step.
			if(request.sourceIdentity==0u||request.sourceIdentity!=FireProductionV2SourceIdentity(request))
				return Fail(error,"V2 step source, divergence target and bed do not belong together");
			// A typed rejection (the driver halves on it, never on message text): a finite,
			// well-formed candidate the EOS refuses, a projection missing its band, an FCT
			// low (donor) state leaving the r60 envelope.  Everything else is hard, including
			// a malformed or non-finite EOS candidate.
			auto stateEOS=[&](const std::vector<float>& candidate,std::vector<float>& temperature,
				std::vector<float>& pressure)->bool{
				if(candidate.size()!=components*cells)return Fail(error,"V2 step EOS candidate is malformed");
				for(const float value:candidate)
					if(!std::isfinite(value))return Fail(error,"V2 step EOS candidate is non-finite");
				if(eos(candidate,temperature,pressure,error))return true;
				result.retryableRejection=FireProductionV2StepRejection::StateRefused;
				return false;
			};
			auto envelopeRejection=[&](const FireProductionScalarFCTV2Result& solve)->bool{
				if(solve.lowStateEnvelopeRefusal)
					result.retryableRejection=FireProductionV2StepRejection::LowStateEnvelope;
				return false;
			};
			const FireProductionBottomBedV2& bed=contract.bottomBed;
			bool bedInlet=false;
			for(const unsigned char value:bed.inletMask)bedInlet=bedInlet||value!=0u;
			if(bedInlet!=!request.bottomInjectionDensityKGPerM3.empty())
				return Fail(error,"V2 step bed injection density does not match its inlet mask");

			auto project=[&](const std::vector<float>& state,
				const std::array<std::vector<float>,3>& provisional,const std::vector<float>& target,
				FireProductionProjectionResult& projection,std::uint32_t* cycles)->bool{
				FireProductionProjectionRequest input;
				input.shape=shape;input.timeStepS=dt;
				input.ambientDensityKGPerM3=request.forceContract.ambientDensityKGPerM3;
				input.boundary=contract.boundary;
				if(bedInlet){
					// §4.4.2: the masked faces impose j_f + m_w at rho_inj (BurnerFace).
					input.bottomFuelMask=bed.inletMask;
					input.bottomFuelMassFluxKGPerM2S=bed.fuelMassFluxKGPerM2S;
					input.bottomWaterMassFluxKGPerM2S=bed.waterMassFluxKGPerM2S;
					input.bottomInjectionDensityKGPerM3=request.bottomInjectionDensityKGPerM3;
				}
				// §2.2.3: the MAC inertia is the total mixture rho_tot.
				if(!ComputeFireProductionTotalMixtureDensityV2CPU(shape,state,input.gasDensityKGPerM3))
					return Fail(error,"V2 step total-mixture density is not positive");
				input.provisionalMomentumKGPerM2S=provisional;
				input.divergenceTargetPerS=target;
				input.cpuResidentSchedule=true;
				input.residentPhysicalOpenVCycleCount=19u;
				input.fastAdaptiveVCycles=request.fastAdaptiveVCycles;
				// §4.3: every V2 projection escalates in place (19 -> 38 -> 64).  Each
				// derives its own open class and Bernoulli head from its velocity.
				input.multiphaseEscalation=true;
				input.projectionTolerancePerS=request.projectionTolerancePerS;
				if(!ProjectFireProductionCPU(input,projection,error))return false;
				if(cycles)*cycles=projection.executedVCycleCount;
				if(!projection.validationPassed){
					result.retryableRejection=FireProductionV2StepRejection::ProjectionBand;
					return Fail(error,"V2 step projection missed its residual band after 64 V-cycles");
				}
				return true;
			};
			struct Stage
			{
				FireProductionProjectionResult projection;
				FireProductionMolecularTransportV2Result transport;
				FireProductionScalarFCTV2Request scalar;
				FireProductionScalarHeunFluxStageV2 flux;
				FireProductionScalarFCTV2Result solve;
				FireProductionNonpressureMomentumRHSResult nonpressure;
				std::vector<float> totalDensity,target;
			};
			// Transport, flux stage and FCT solve at one projection's velocity and class.
			auto fluxAt=[&](const FireProductionScalarHeunFluxRole role,
				const std::vector<float>& state,const std::vector<float>& temperature,
				Stage& stage)->bool{
				FireProductionMolecularTransportV2Request transport;
				transport.shape=shape;transport.boundary=contract.boundary;
				transport.conservativeValues=state;transport.temperatureK=temperature;
				transport.velocityMPerS=stage.projection.velocityMPerS;
				transport.fuelRecordId=request.fuelRecordId;
				if(!EvaluateFireProductionMolecularTransportV2CPU(transport,stage.transport,error))
					return false;
				stage.scalar=contract;stage.scalar.beginning=state;
				stage.scalar.sourceDelta=request.sourceDelta;
				stage.scalar.frozenVelocityMPerS=stage.projection.velocityMPerS;
				stage.scalar.pressureOpenInflow=stage.projection.pressureOpenInflow;
				FireProductionScalarPhysicalFluxPrerequisiteV2Request physical;
				physical.shape=shape;physical.boundary=contract.boundary;
				physical.conservativeValues=state;physical.temperatureK=temperature;
				physical.diffusivityM2PerS=stage.transport.diffusivityM2PerS;
				physical.conductivityWPerMK=stage.transport.conductivityWPerMK;
				physical.frozenVelocityMPerS=stage.projection.velocityMPerS;
				physical.ambient=contract.ambient;physical.ambientTemperatureK=request.ambientTemperatureK;
				physical.pressureOpenInflow=stage.projection.pressureOpenInflow;
				physical.bottomBed=bed;physical.fuelRecordId=request.fuelRecordId;
				return ComposeFireProductionScalarHeunFluxStageV2CPU(role,stage.scalar,physical,
					stage.flux,error)&&
					(SolveFireProductionScalarHeunFluxStageV2CPU(stage.scalar,stage.flux,stage.solve,error)||
						envelopeRejection(stage.solve));
			};
			// One stage with one fixed-point pass of the §2.2.3 target authority:
			// project on S_src, compose the stage's f_N and its base target
			// S_src + D(f_N), correct it by the r70 drain of the stage candidate's
			// p/p0 (EOS-gated), re-project on the corrected target and rebuild the
			// stage there.
			// The first-pass target: S_src, made zero-mean on a domain with no open
			// side (the only feasible closed or periodic divergence).
			std::vector<float> initialTarget;
			{
				const std::vector<float> noDrain(cells,1.0f);
				if(!CorrectFireProductionDivergenceTargetV2CPU(request.divergenceTargetPerS,noDrain,dt,
					contract.boundary,initialTarget,error))return false;
			}
			auto buildStage=[&](const FireProductionScalarHeunFluxRole role,
				const std::vector<float>& state,const std::vector<float>& temperature,
				const std::array<std::vector<float>,3>& provisional,Stage& stage,
				std::uint32_t& cycles)->bool{
				if(!project(state,provisional,initialTarget,stage.projection,0)||
					!fluxAt(role,state,temperature,stage))return false;
				std::vector<float> base,candidateTemperature,candidatePressure;
				if(!ComposeFireProductionBaseDivergenceTargetV2CPU(stage.flux,state,temperature,
					request.divergenceTargetPerS,base,error)||
					!stateEOS(stage.solve.accepted,candidateTemperature,candidatePressure)||
					!CorrectFireProductionDivergenceTargetV2CPU(base,candidatePressure,dt,
						contract.boundary,stage.target,error))return false;
				if(!project(state,provisional,stage.target,stage.projection,&cycles)||
					!fluxAt(role,state,temperature,stage))return false;
				if(!ComputeFireProductionTotalMixtureDensityV2CPU(shape,state,stage.totalDensity))
					return Fail(error,"V2 step stage total-mixture density is not positive");
				FireProductionNonpressureMomentumRHSRequest force;
				force.force=request.forceContract;
				force.force.shape=shape;force.force.timeStepS=dt;force.force.boundary=contract.boundary;
				// §2.2.3: buoyancy (rho_tot,f - rho_amb) g and inertia on rho_tot; the
				// V2 chemistry and saturation conserve the total mixture, so the
				// mixture phase-source rate is identically zero.  The interphase mass's
				// momentum (at the cell velocity) is in Lane A's external rate.
				force.force.cellGasDensityKGPerM3=stage.totalDensity;
				force.force.molecularKinematicViscosityM2PerS=stage.transport.molecularKinematicViscosityM2PerS;
				force.force.faceDensityKGPerM3=stage.projection.faceDensityKGPerM3;
				force.force.beginningMomentumKGPerM2S=stage.projection.momentumKGPerM2S;
				if(bedInlet)force.bottomFuelMask=bed.inletMask;
				force.cellGasPhaseSourceRateKGPerM3S.assign(cells,0.0f);
				force.externalMomentumRateKGPerM2S2=request.externalMomentumRateKGPerM2S2;
				return EvaluateFireProductionNonpressureMomentumRHSCPU(force,stage.nonpressure,error);
			};
			auto momentumUpdate=[&](const std::vector<const std::array<std::vector<float>,3>*>& plus,
				const std::vector<const std::array<std::vector<float>,3>*>& minus,const float factor,
				std::array<std::vector<float>,3>& output)->bool{
				for(unsigned int axis=0u;axis<3u;++axis){
					output[axis].resize(request.beginningMomentumKGPerM2S[axis].size());
					for(std::size_t face=0u;face<output[axis].size();++face){
						float rate=0.0f;
						for(const auto* term:plus)rate+=(*term)[axis][face];
						for(const auto* term:minus)rate-=(*term)[axis][face];
						const float value=request.beginningMomentumKGPerM2S[axis][face]+factor*rate;
						if(!std::isfinite(value))return Fail(error,"V2 step momentum overflowed");
						output[axis][face]=value;
					}
				}
				return true;
			};

			// R0 at Q^n; Q* is EOS-gated.
			Stage r0;
			if(!buildStage(FireProductionScalarHeunFluxRole::R0,request.beginningConservativeValues,
				request.beginningTemperatureK,request.beginningMomentumKGPerM2S,r0,
				result.projectionVCycles[0]))return false;
			std::vector<float> predictorTemperature,predictorPressure;
			if(!stateEOS(r0.solve.accepted,predictorTemperature,predictorPressure))return false;
			if(predictorTemperature.size()!=cells||predictorPressure.size()!=cells)
				return Fail(error,"V2 step predictor EOS is malformed");
			FireProductionCompatibleFCTMomentumResult advection0;
			if(!EvaluateFireProductionCompatibleHeunMomentumV2CPU(r0.flux,r0.solve,
				r0.projection.velocityMPerS,request.centeredMomentumCarrier?&r0.totalDensity:0,
				advection0,error))return false;
			std::array<std::vector<float>,3> predictorMomentum;
			if(!momentumUpdate({&r0.nonpressure.combinedMomentumRateKGPerM2S2},
				{&advection0.advectionRateKGPerM2S2},dt,predictorMomentum))return false;

			// R1 at the predictor, then one fresh 13-row limiter on the Heun average
			// from Q^n (R0's velocity and open class, as the V1 owner); Q^{n+1} is
			// EOS-gated.
			Stage r1;
			if(!buildStage(FireProductionScalarHeunFluxRole::R1,r0.solve.accepted,predictorTemperature,
				predictorMomentum,r1,result.projectionVCycles[1]))return false;
			FireProductionScalarHeunFluxStageV2 averaged;
			if(!AverageFireProductionScalarHeunFluxStagesV2CPU(r0.flux,r1.flux,averaged,error))return false;
			FireProductionScalarFCTV2Result heun;
			if(!SolveFireProductionScalarHeunFluxStageV2CPU(r0.scalar,averaged,heun,error))
				return envelopeRejection(heun);
			std::vector<float> committedTemperature,committedPressure;
			if(!stateEOS(heun.accepted,committedTemperature,committedPressure))return false;
			if(committedTemperature.size()!=cells||committedPressure.size()!=cells)
				return Fail(error,"V2 step committed EOS is malformed");
			FireProductionCompatibleFCTMomentumResult heunAdvection0,heunAdvection1;
			if(!EvaluateFireProductionCompatibleHeunMomentumV2CPU(r0.flux,heun,r0.projection.velocityMPerS,
				request.centeredMomentumCarrier?&r0.totalDensity:0,heunAdvection0,error)||
				!EvaluateFireProductionCompatibleHeunMomentumV2CPU(r1.flux,heun,r1.projection.velocityMPerS,
					request.centeredMomentumCarrier?&r1.totalDensity:0,heunAdvection1,error))return false;
			std::array<std::vector<float>,3> heunMomentum;
			if(!momentumUpdate({&r0.nonpressure.combinedMomentumRateKGPerM2S2,
				&r1.nonpressure.combinedMomentumRateKGPerM2S2},
				{&heunAdvection0.advectionRateKGPerM2S2,&heunAdvection1.advectionRateKGPerM2S2},
				0.5f*dt,heunMomentum))return false;

			// The Heun momentum's carrier (the mean of its two stage carriers) is the
			// Heun solve's accepted total-mixture flux to rounding, so the momentum
			// moves exactly the mass the scalar solve moves.  The centred r264
			// carrier replaces interior faces by design; there the domain-boundary
			// faces are checked.
			{
				const std::array<std::size_t,3>& offset=heun.packedFaceOffset;
				const std::size_t allFaces=offset[2]+FireProductionProjectionFaceCount(shape,2u);
				const float epsilon=0x1p-23f;
				for(unsigned int axis=0u;axis<3u;++axis){
					const std::size_t faces=FireProductionProjectionFaceCount(shape,axis);
					const std::size_t extent=axis==0u?shape.nx:(axis==1u?shape.ny:shape.nz);
					result.momentumCarrierKGPerM2S[axis].assign(faces,0.0f);
					for(std::size_t face=0u;face<faces;++face){
						const float carrier=0.5f*(heunAdvection0.acceptedGasFluxKGPerM2S[axis][face]+
							heunAdvection1.acceptedGasFluxKGPerM2S[axis][face]);
						result.momentumCarrierKGPerM2S[axis][face]=carrier;
						std::size_t x=0u,y=0u,z=0u;
						if(axis==0u){x=face%(shape.nx+1u);y=(face/(shape.nx+1u))%shape.ny;z=face/((shape.nx+1u)*shape.ny);}
						else if(axis==1u){x=face%shape.nx;y=(face/shape.nx)%(shape.ny+1u);z=face/(shape.nx*(shape.ny+1u));}
						else{x=face%shape.nx;y=(face/shape.nx)%shape.ny;z=face/(shape.nx*shape.ny);}
						const std::size_t normal=axis==0u?x:(axis==1u?y:z);
						if(request.centeredMomentumCarrier&&normal!=0u&&normal!=extent)continue;
						const std::size_t packed=offset[axis]+face;
						float magnitude=std::fabs(heunAdvection0.acceptedGasFluxKGPerM2S[axis][face])+
							std::fabs(heunAdvection1.acceptedGasFluxKGPerM2S[axis][face])+
							std::fabs(r0.flux.physicalTotalMassFluxKGPerM2S[axis][face])+
							std::fabs(r1.flux.physicalTotalMassFluxKGPerM2S[axis][face]);
						for(std::size_t component=RISE::FireManifoldV2::SpeciesBegin;
							component<RISE::FireManifoldV2::EnergyComponent;++component)
							magnitude+=std::fabs(heun.lowFlux[component*allFaces+packed])+
								std::fabs(heun.fluxDelta[component*allFaces+packed]);
						const float bound=64.0f*epsilon*magnitude;
						const float mismatch=std::fabs(carrier-heun.acceptedTotalMassFluxKGPerM2S[axis][face]);
						const float ratio=mismatch>0.0f?(bound>0.0f?mismatch/bound:
							std::numeric_limits<float>::infinity()):0.0f;
						result.maximumCarrierMismatchRatio=std::max(result.maximumCarrierMismatchRatio,ratio);
					}
				}
				result.carrierIdentityPassed=result.maximumCarrierMismatchRatio<=1.0f;
				if(!result.carrierIdentityPassed)return Fail(error,
					"V2 step momentum carrier differs from the accepted total-mixture flux");
			}

			// R2: the endpoint target (S_src + D(f_N) of Q^{n+1} at T^{n+1}, the R1
			// velocity and class, r70 drain of p/p0(Q^{n+1})) and the endpoint
			// projection of the Heun momentum on rho_tot(Q^{n+1}).
			Stage endpoint;endpoint.projection=r1.projection;
			if(!fluxAt(FireProductionScalarHeunFluxRole::R1,heun.accepted,committedTemperature,endpoint))
				return false;
			std::vector<float> endpointBase,endpointTarget;
			if(!ComposeFireProductionBaseDivergenceTargetV2CPU(endpoint.flux,heun.accepted,
				committedTemperature,request.divergenceTargetPerS,endpointBase,error)||
				!CorrectFireProductionDivergenceTargetV2CPU(endpointBase,committedPressure,dt,
					contract.boundary,endpointTarget,error))return false;
			FireProductionProjectionResult endpointProjection;
			if(!project(heun.accepted,heunMomentum,endpointTarget,endpointProjection,&result.projectionVCycles[2]))
				return false;
			const float unit=0x1p-24f;
			const float gamma128=(128.0f*unit)/(1.0f-128.0f*unit);
			result.commutingIdentityBoundKGPerM3=gamma128*heun.commutingIdentityScaleKGPerM3;
			result.commutingIdentityPassed=heun.commutingIdentityAvailable&&
				heun.maximumCommutingResidualKGPerM3<=result.commutingIdentityBoundKGPerM3;
			if(!result.commutingIdentityPassed)return Fail(error,
				"V2 step commuting identity exceeds its gamma_128 bound");
			result.projectionTargetPerS[0]=std::move(r0.target);
			result.projectionTargetPerS[1]=std::move(r1.target);
			result.projectionTargetPerS[2]=std::move(endpointTarget);
			result.acceptedConservativeValues=heun.accepted;
			result.acceptedTemperatureK=std::move(committedTemperature);
			result.acceptedPressureRatio=std::move(committedPressure);
			result.acceptedMomentumKGPerM2S=endpointProjection.momentumKGPerM2S;
			result.acceptedVelocityMPerS=endpointProjection.velocityMPerS;
			result.faceTotalDensityKGPerM3=endpointProjection.faceDensityKGPerM3;
			result.pressurePa=endpointProjection.pressurePa;
			result.pressureOpenInflow=endpointProjection.pressureOpenInflow;
			result.scalar=std::move(heun);
			result.accepted=true;
			if(error)error->clear();return true;
		} catch(const std::bad_alloc&){result=FireProductionProjectedHeunV2Result();
			return Fail(error,"V2 step allocation failed");}
	}
}
