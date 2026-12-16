//////////////////////////////////////////////////////////////////////
//
//  FireRun.cpp - Fire run launch: the production temporal capstone
//
//  Moved verbatim from tests/FireSequenceTest.cpp (simulation M2, track B).
//  Compiled without fast-math or FP contraction (see the per-file rules in
//  build/make/rise/Makefile).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireRun.h"
#include "FireRunV2.h"
#include "../../Utilities/FireSequence.h"
#include "../../Utilities/FireFastMode.h"
#include "../../Utilities/FireOptics.h"
#include "../../Utilities/FireProductionForce.h"
#include "FireCPUBackend.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <system_error>

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE
{
	namespace FireRun
	{

	bool ProductionTemporalCapstoneTierSupported(const double resolutionTier)
	{
		// M8b: 4 is the coarse smoke tier (FireSolver), not a capstone tier.
		return resolutionTier==4.0||resolutionTier==6.0||resolutionTier==8.0||resolutionTier==10.0;
	}

	bool BuildProductionTemporalWindowPlan(const SolverFrameValues& geometry,
		const double frameCadenceS,const bool r246TopDouble,ProductionTemporalWindowPlan& plan,
		const double poolDiameterM)
	{
		plan=ProductionTemporalWindowPlan();
		if(!geometry.succeeded||frameCadenceS!=0.0625||
			!(geometry.flowThroughTimeS>0.0)||!std::isfinite(geometry.flowThroughTimeS)||
			!(poolDiameterM>0.0)||!std::isfinite(poolDiameterM))return false;
		const double clock=r246TopDouble?geometry.matchedScheduleFlowThroughTimeS:geometry.flowThroughTimeS;
		if(r246TopDouble&&(geometry.dimensions!=std::array<std::size_t,3>{{104u,104u,160u}}||
			clock!=0x1.0d9da03060ef6p+1||geometry.flowThroughTimeS!=2.0*clock||
			geometry.statisticsStartS!=5.0*clock))return false;
		plan.scheduleFlowThroughTimeS=clock;
		plan.statisticsStartS=5.0*clock;
		plan.statisticsDurationS=std::ceil((40.0/(1.5/std::sqrt(poolDiameterM)))/
			frameCadenceS)*frameCadenceS;
		plan.targetTimeS=plan.statisticsStartS+plan.statisticsDurationS;
		plan.frameCadenceS=frameCadenceS;
		return !r246TopDouble||(plan.statisticsStartS==10.531864278900095&&
			plan.statisticsDurationS==14.625&&plan.targetTimeS==25.156864278900095);
	}

	void WriteR246WindowIdentity(std::ostream& output,const SolverFrameValues& geometry,
		const ProductionTemporalWindowPlan& plan)
	{
		output<<std::setprecision(17)<<"domain_study r246-lateral-double-top-double-v1\n"
			<<"physical_flow_through_time_s "<<geometry.flowThroughTimeS<<'\n'
			<<"matched_schedule_flow_through_time_s "<<plan.scheduleFlowThroughTimeS<<'\n'
			<<"matched_schedule_flow_through_time_hex "<<std::hexfloat<<plan.scheduleFlowThroughTimeS
			<<std::defaultfloat<<'\n'
			<<"native_centerline_support layers_0_159\ncommon_height_support layers_0_79_separate_observation\n"
			<<"canonical_taller_qualification false\n";
	}

	bool ProductionTemporalEnvironmentAccepted(const FireRunConfig& config)
	{
		return !config.IsSet(FireRunSetting::TemporalResume)&&
			!config.IsSet(FireRunSetting::TemporalTargetS)&&
			!config.IsSet(FireRunSetting::RefusalClauses)&&OwnerCostPrefixEnvironmentAccepted(config);
	}
	bool ProductionTemporalHistoriesComplete(const SolverFrameValues& result)
	{
		const std::size_t count=result.acceptedTimeStepHistoryS.size();
		return count>0u&&result.monitoredManifoldMaximumHistory.size()==count&&
			result.monitoredManifoldP95History.size()==count&&
			result.monitoredManifoldP50History.size()==count&&
			result.monitoredTailCellHistory.size()==count&&
			result.monitoredTailDrainedVolumeHistoryM3.size()==count&&
			result.productionDeviceHistoryMS.size()==count&&result.productionWallHistoryMS.size()==count;
	}
	bool ProductionTemporalFramesComplete(const std::vector<double>& times,
		const std::uint64_t streamed,const double start,const double duration,const double cadence)
	{
		if(times.size()<2u||times.size()!=streamed||
			times.size()!=static_cast<std::size_t>(duration/cadence)+1u||
			times.front()<start||times.back()<start+duration)return false;
		for(std::size_t frame=0u;frame<times.size();++frame){
			const double offset=static_cast<double>(frame)*cadence;
			// Same pre-existing snapshot cadence enclosure, now anchored to the
			// statistics boundary rather than an arbitrary surviving first frame.
			const double tolerance=8.0*std::numeric_limits<float>::epsilon()*std::max(cadence,std::fabs(offset));
			if(!std::isfinite(times[frame])||std::fabs(times[frame]-(start+offset))>tolerance)return false;
		}
		return true;
	}

	int SealProductionTemporalStop(const std::filesystem::path& outputDirectory,
		const SolverFrameValues& result,const double targetTimeS)
	{
		std::string publicationError;
		std::ofstream stop(outputDirectory/"window_stop.v1");
		const bool resourceStop=result.structuredError=="solver_failure:host_memory_ceiling_checkpoint_sealed";
		const int exitCode=resourceStop?FireRunHostMemory::GracefulStopExitCode:94;
		stop<<std::setprecision(17)<<"schema rise.fire.full-window-stop.v1\n"
			<<"reason "<<result.structuredError<<"\nexit_code "<<exitCode<<'\n'
			<<"accepted_time_s "<<result.simulatedTimeS<<"\ntarget_time_s "<<targetTimeS<<'\n'
			<<"verdict incomplete\n";
		if(!ClosePublishedStream(stop)||!SealPublishedRunDirectory(outputDirectory,
			result.caseRecordId,publicationError))return 98;
		return exitCode;
	}

	bool ProductionTemporalOptionsAccepted(const FireCapstoneOptions& options)
	{
		const double resolutionTier=options.resolutionTier,frameCadenceS=options.frameCadenceS;
		const bool r244LateralDouble=options.r244LateralDouble,r245AcceptedBudget=options.r245AcceptedBudget,
			r246TopDouble=options.r246TopDouble;
		return !(!ProductionTemporalCapstoneTierSupported(resolutionTier)||frameCadenceS!=0.0625||
			(r245AcceptedBudget&&!r244LateralDouble&&resolutionTier!=8.0)||
			(r246TopDouble&&(!r244LateralDouble||!r245AcceptedBudget))||
			(r244LateralDouble&&resolutionTier!=6.0)||
			!std::isfinite(frameCadenceS)||
			static_cast<double>(static_cast<float>(frameCadenceS))!=frameCadenceS);
	}

	int PlanProductionTemporalLaunch(const FireCapstoneOptions& options,ProductionTemporalLaunch& launch)
	{
		launch=ProductionTemporalLaunch();
		const double resolutionTier=options.resolutionTier,frameCadenceS=options.frameCadenceS;
		const std::filesystem::path& outputDirectory=options.outputDirectory;
		const bool r244LateralDouble=options.r244LateralDouble,r245AcceptedBudget=options.r245AcceptedBudget,
			r246TopDouble=options.r246TopDouble;
		const FireRunConfig& config=options.config;
		if(!ProductionTemporalOptionsAccepted(options)||!ProductionTemporalEnvironmentAccepted(config))return 91;
		FireRunPersistenceOptions geometryOptions;geometryOptions.config=config;
		geometryOptions.r244LateralDouble=r244LateralDouble;
		geometryOptions.r246TopDouble=r246TopDouble;
		geometryOptions.productionMetal=r246TopDouble;
		geometryOptions.portedProductionTransport=r246TopDouble;
		geometryOptions.fuelId=options.fuelId;
		geometryOptions.manifoldV2=options.manifoldV2;
		geometryOptions.ambientRelativeHumidity=options.ambientRelativeHumidity;
		const double poolDiameterM=options.poolDiameterM;
		const double heatReleaseRateKW=options.heatReleaseRateKW;
		const SolverFrameValues beginning=RunFireMethaneDriver(1u,0u,0.0,
			r246TopDouble?25.156864278900095:1.0,r246TopDouble?16.0:1.0,
			resolutionTier,poolDiameterM,heatReleaseRateKW,geometryOptions);
		ProductionTemporalWindowPlan& window=launch.window;
		if(!BuildProductionTemporalWindowPlan(beginning,frameCadenceS,r246TopDouble,window,poolDiameterM))return 93;
		const double targetTimeS=window.targetTimeS;
		// The geometry probe uses the original window identity for r246, and a
		// one-second case for historical paths. The launch case binds publication.
		FireRunPersistenceOptions& persistence=launch.persistence;
		persistence.config=config;
		persistence.productionMetal=true;
		persistence.portedProductionTransport=true;
		// M8b: RISE_FIRE_BACKEND=cpu (the solver's backend parameter) selects the CPU step.
		persistence.cpuBackend=FireCPUBackendRequested(config);
		persistence.fuelId=options.fuelId;
		persistence.manifoldV2=options.manifoldV2;
		persistence.ambientRelativeHumidity=options.ambientRelativeHumidity;
		persistence.r244LateralDouble=r244LateralDouble;
		persistence.r246TopDouble=r246TopDouble;
		launch.launchCase=RunFireMethaneDriver(1u,0u,0.0,targetTimeS,1.0/frameCadenceS,
			resolutionTier,poolDiameterM,heatReleaseRateKW,persistence);
		const SolverFrameValues& launchCase=launch.launchCase;
		if(!launchCase.succeeded||launchCase.flowThroughTimeS!=beginning.flowThroughTimeS||
			(r246TopDouble&&(launchCase.caseRecordId!=beginning.caseRecordId||
			launchCase.matchedScheduleFlowThroughTimeS!=window.scheduleFlowThroughTimeS)))return 93;
		persistence.r246FullWindow=r246TopDouble;
		persistence.r245AcceptedBudget=r245AcceptedBudget;
		persistence.checkpointPath=outputDirectory/"production_run.checkpoint";
		persistence.finalCheckpointPath=outputDirectory/"production_final.checkpoint";
		persistence.retainedCheckpointDirectory=outputDirectory/"checkpoint_history";
		persistence.checkpointCadenceWallS=300.0;
		persistence.productionOnsetDiagnosticDirectory=outputDirectory/"budgets";
		persistence.temporalSnapshotDirectory=outputDirectory/"checkpoints";
		persistence.temporalSnapshotCadenceS=frameCadenceS;
		persistence.temporalFrameObserver=MakePartialTemporalManifestObserver(config,outputDirectory,
			persistence.temporalSnapshotDirectory,resolutionTier,frameCadenceS,targetTimeS,
			r244LateralDouble,r246TopDouble,poolDiameterM,heatReleaseRateKW,options.fuelId);
		// M2: bounded runs, observers and requests for identity drivers and the generic host.
		persistence.windowS=options.windowS;
		persistence.hasTemporalFrameOrigin=options.hasTemporalFrameOrigin;
		persistence.temporalFrameOriginS=options.temporalFrameOriginS;
		persistence.retainedSnapshotEvery=options.retainedSnapshotEvery;
		persistence.retainedSnapshotDirectory=options.retainedSnapshotDirectory;
		persistence.acceptedStepObserver=options.acceptedStepObserver;
		persistence.stopRequested=options.stopRequested;
		persistence.checkpointRequested=options.checkpointRequested;
		if(options.frameObserver){
			const auto partial=persistence.temporalFrameObserver;const auto user=options.frameObserver;
			persistence.temporalFrameObserver=[partial,user](const SolverFrameValues& values,const std::uint64_t frame){
				const bool partialOK=!partial||partial(values,frame);return user(values,frame)&&partialOK;};
		}
		// r175 certifies the nonzero Binary32 source producer and burning-tail
		// continuation at this represented step.  A source-bearing campaign may
		// select a smaller CFL step, but it must not extrapolate that certificate
		// to a larger source integration interval.
		persistence.maximumProductionSourceStepS=
			static_cast<double>(static_cast<float>(0.0016462659696117043));
		// The capstone's CPU-side source/target reductions retain their sealed
		// eight-worker owner; Metal still owns the resident full-grid work.
		launch.workers=FireRunWorkerCount(config,8u);
		return 0;
	}

	namespace
	{
		// One of PlanProductionTemporalLaunch's two RunFireMethaneDriver(1u,0u,0.0,...)
		// probes: the authored case duration and frame rate, and the driver options
		// that bear on the case.
		struct CaseProbe
		{
			double caseDurationS=0.0,caseFramesPerS=0.0;
			bool productionMetal=false,portedProductionTransport=false,cpuBackend=false;
		};

		// The bytes a probe of the launch plan holds in fields when RunFireMethaneDriver
		// samples the process's memory for its host-memory admission (FireRunDriver.cpp
		// allocates them first), from the same element types and shapes: the condensable
		// companion when its yield is positive, the cell states and reaction steps, the
		// momentum faces, the advanced velocity faces of a production-Metal probe, the pilot
		// mask, the source pattern, fuel mask and fuel flux planes, the centerline
		// integrals and the FCT inflow flags.  The admission adds them to its own sample,
		// which is taken with none of them allocated, so it is never laxer than the probe's.
		std::uint64_t ProbeFieldBytes(const FireCase::RecordV1& c,const CaseProbe& probe)
		{
			PeriodicMACShape shape;
			shape.nx=static_cast<std::size_t>(c.derived.nx);
			shape.ny=static_cast<std::size_t>(c.derived.ny);
			shape.nz=static_cast<std::size_t>(c.derived.nz);
			shape.cellWidthM=c.derived.cellWidthM;
			const std::uint64_t cells=shape.CellCount(),plane=shape.nx*shape.ny,nz=shape.nz;
			std::uint64_t faces=0u;
			for(unsigned int axis=0u;axis<3u;++axis)faces+=OpenMACFaceCount3D(shape,axis);
			using Face=decltype(PeriodicMACField::component)::value_type::value_type;
			std::uint64_t bytes=cells*(sizeof(MethaneCellState)+sizeof(MethaneReactionStep)+sizeof(std::uint8_t))+
				faces*sizeof(Face)*(probe.productionMetal?2u:1u)+
				plane*(2u*sizeof(double)+sizeof(std::uint8_t))+3u*nz*sizeof(double)+
				2u*(shape.ny*nz+shape.nx*nz+plane)*sizeof(unsigned char);
			if(c.authored.hasCondensableYield&&c.authored.condensableYield>0.0){
				using Condensable=decltype(FireCondensableFieldState::vaporKGPerM3)::value_type;
				bytes+=2u*cells*sizeof(Condensable);
			}
			return bytes;
		}

		// The frame the geometry probe returns (RunFireMethaneDriver's final field export),
		// which the launch plan holds while its launch probe runs.
		std::uint64_t ProbeFrameBytes(const FireCase::RecordV1& c)
		{
			const std::uint64_t cells=c.derived.nx*c.derived.ny*c.derived.nz;
			using Scalar=decltype(SolverFrameValues::temperature)::value_type;
			using Vector=decltype(SolverFrameValues::velocity)::value_type;
			using Profile=decltype(SolverFrameValues::centerlineHeightM)::value_type;
			return cells*(3u*sizeof(Scalar)+sizeof(Vector))+3u*c.derived.nz*sizeof(Profile);
		}

		// RunFireMethaneDriver's case derivation (FireRunDriver.cpp) for a probe that
		// takes no step, without the state it then allocates: the scope refusals such a
		// probe can reach, the fuel, the authored case with its identity-bearing options,
		// the case references, FireCase::BuildMethaneV1, the CPU backend's admission and the
		// production owner's process-memory admission (formulas and a memory sample plus
		// ProbeFieldBytes and the `heldBytes` the launch plan holds from an earlier probe;
		// no field).  structuredError is the driver's.  FireWindowMetadataTest holds the two
		// equal.  Not made here: the r246 study's Metal device and memory preallocation.
		bool DeriveProbeCase(const FireCapstoneOptions& options,const CaseProbe& probe,
			const std::uint64_t heldBytes,FireCase::RecordV1& caseRecord,std::string& structuredError)
		{
			const double resolutionTier=options.resolutionTier;
			const FireRunConfig& config=options.config;
			const bool r244LateralDouble=options.r244LateralDouble,r246TopDouble=options.r246TopDouble;
			if(r246TopDouble&&(!r244LateralDouble||!probe.productionMetal||!probe.portedProductionTransport||
				resolutionTier!=6.0||probe.caseDurationS!=25.156864278900095||probe.caseFramesPerS!=16.0)){
				structuredError="r246_engineering_probe_scope_conflict";return false;}
			if(r244LateralDouble&&(resolutionTier!=6.0||options.poolDiameterM!=CapstonePoolDiameterM||
				options.heatReleaseRateKW!=CapstoneHeatReleaseRateKW)){
				structuredError="r244_domain_study_scope_conflict";return false;}
			// The case is fire-case-v1 on the fuel's V1 record for both manifolds (Phase 3a
			// case binding), exactly as RunFireMethaneDriverV2 derives it.
			const FireSimulationMethaneRecord* pFuel=FireRunFuelRecord(options.fuelId,false);
			if(!pFuel){structuredError="unknown_fuel_id:"+options.fuelId;return false;}
			const FireSimulationMethaneRecord& fuel=*pFuel;
			// (The driver's non_methane_requires_projected_heun_owner refusal cannot be
			// reached: a probe with productionMetal also runs the ported transport.)
			FireCase::AuthoredV1 authored;
			std::string error;
			if(!BuildProductionCase(config,fuel,options.poolDiameterM,options.heatReleaseRateKW,
				probe.caseDurationS,resolutionTier,probe.caseFramesPerS,r244LateralDouble,
				r246TopDouble,probe.portedProductionTransport,authored,caseRecord,error,options.manifoldV2)){
				structuredError="case_derivation_failure:"+error;return false;}
			if(options.manifoldV2){
				// RunFireMethaneDriverV2's admissions: CPU or Metal options and the V2 working
				// set sized from the V2 descriptor (no V1 owner certificate).
				std::string reason;
				const FireSimulationMethaneRecord* fuelV2=FireRunFuelRecord(options.fuelId,true);
				FireManifoldDescriptor manifold;
				if(!fuelV2||!FireManifoldDescriptor::Build(*fuelV2,FireSimulationTransportRecord::ForFuel(*fuelV2),
					manifold,&reason)){structuredError="manifold_v2_descriptor_failure:"+reason;return false;}
				FireProductionProjectionShape shape;
				shape.nx=static_cast<std::size_t>(caseRecord.derived.nx);
				shape.ny=static_cast<std::size_t>(caseRecord.derived.ny);
				shape.nz=static_cast<std::size_t>(caseRecord.derived.nz);
				shape.cellWidthM=static_cast<float>(caseRecord.derived.cellWidthM);
				if(probe.cpuBackend){
					if(!FireCPUBackendOptionsSupported(config,reason)){
						structuredError="cpu_backend_option_unsupported:"+reason;return false;}
					// The planner has no coupling: the bed is the solver's char_bed, unknown here, so
					// it admits the larger (bed) working set the driver may need.
					if(!FireRunV2AdmitsSubstep(shape,manifold,true,reason)){
						structuredError="host_memory_preflight_refused:"+reason;return false;}
				}else{
					if(!FireRunV2AdmitsSubstepMetal(shape,manifold,true,true,false,reason)){
						structuredError="host_memory_preflight_refused:"+reason;return false;}
				}
				return true;
			}

			if(probe.cpuBackend){
				// The driver's CPU scope refusal, reachable here only by the r246 study.
				if(r246TopDouble){
					structuredError="cpu_backend_scope_conflict:the CPU fire backend runs the production "
						"projected-Heun owner only";return false;}
				std::string reason;
				if(!FireCPUBackendOptionsSupported(config,reason)){
					structuredError="cpu_backend_option_unsupported:"+reason;return false;}
				FireProductionProjectionShape shape;
				shape.nx=static_cast<std::size_t>(caseRecord.derived.nx);
				shape.ny=static_cast<std::size_t>(caseRecord.derived.ny);
				shape.nz=static_cast<std::size_t>(caseRecord.derived.nz);
				shape.cellWidthM=static_cast<float>(caseRecord.derived.cellWidthM);
				if(!FireCPUBackendAdmits(shape,reason)){
					structuredError="host_memory_preflight_refused:"+reason;return false;}
			}
			if(probe.portedProductionTransport){
				// The driver's host-memory admission for the projected-Heun owner: the next
				// step's certified working set (the CPU backend's, or the Metal owner's
				// reserve) plus 2 GiB under min(RAM/2, 32 GiB).  A probe takes no step, so
				// the driver accepts a missing Metal certificate (a build without Metal).
				PeriodicMACShape shape;
				shape.nx=static_cast<std::size_t>(caseRecord.derived.nx);
				shape.ny=static_cast<std::size_t>(caseRecord.derived.ny);
				shape.nz=static_cast<std::size_t>(caseRecord.derived.nz);
				shape.cellWidthM=caseRecord.derived.cellWidthM;
				FireProductionProjectionShape cpuShape;
				cpuShape.nx=shape.nx;cpuShape.ny=shape.ny;cpuShape.nz=shape.nz;
				cpuShape.cellWidthM=static_cast<float>(shape.cellWidthM);
				std::uint64_t ownerBytes=0u;
				const bool certified=probe.cpuBackend?FireCPUBackendWorkingSetBytes(cpuShape,ownerBytes):
					ProductionOwnerObservationReserveBytes(shape,false,ownerBytes);
				if(!certified&&probe.cpuBackend){
					structuredError="host_memory_certificate_unavailable";return false;}
				FireRunHostMemory::Sample sample=FireRunHostMemory::Read();
				const std::uint64_t probeBytes=ProbeFieldBytes(caseRecord,probe)+heldBytes;
				sample.rss=FireRunHostMemory::OffsetBytes(sample.rss,static_cast<std::int64_t>(probeBytes));
				sample.footprint=FireRunHostMemory::OffsetBytes(sample.footprint,static_cast<std::int64_t>(probeBytes));
				if(FireRunHostMemory::ProductionPolicy(ownerBytes).Stop(sample)){
					structuredError="host_memory_preflight_refused";return false;}
			}
			return true;
		}
	}

	int PlanProductionTemporalWindowMetadata(const FireCapstoneOptions& options,
		ProductionTemporalWindowMetadata& metadata)
	{
		metadata=ProductionTemporalWindowMetadata();
		if(!ProductionTemporalOptionsAccepted(options)||!ProductionTemporalEnvironmentAccepted(options.config))return 91;
		const bool r246TopDouble=options.r246TopDouble;
		// The geometry probe: the original r246 window identity, else a one-second case.
		CaseProbe geometryProbe;
		geometryProbe.caseDurationS=r246TopDouble?25.156864278900095:1.0;
		geometryProbe.caseFramesPerS=r246TopDouble?16.0:1.0;
		geometryProbe.productionMetal=geometryProbe.portedProductionTransport=r246TopDouble;
		FireCase::RecordV1 geometryCase;
		std::string geometryError;
		if(!DeriveProbeCase(options,geometryProbe,0u,geometryCase,geometryError))return 93;
		// What the probe's driver run returns for the window plan, and no field.
		SolverFrameValues geometry;
		geometry.succeeded=true;
		geometry.dimensions={{static_cast<std::size_t>(geometryCase.derived.nx),
			static_cast<std::size_t>(geometryCase.derived.ny),static_cast<std::size_t>(geometryCase.derived.nz)}};
		geometry.cellWidthM=geometryCase.derived.cellWidthM;
		geometry.caseRecordId=geometryCase.caseRecordId;
		geometry.flowThroughTimeS=geometryCase.derived.flowThroughTimeS;
		geometry.matchedScheduleFlowThroughTimeS=FireCase::ScheduleFlowThroughTimeS(geometryCase.derived);
		geometry.statisticsStartS=geometryCase.derived.preRollOrDiscardS;
		if(!BuildProductionTemporalWindowPlan(geometry,options.frameCadenceS,r246TopDouble,metadata.window,
			options.poolDiameterM))return 93;
		// The launch case binds publication: the full window, the frame rate, the ported
		// transport's burner policy and the requested backend.
		CaseProbe launchProbe;
		launchProbe.caseDurationS=metadata.window.targetTimeS;
		launchProbe.caseFramesPerS=1.0/options.frameCadenceS;
		launchProbe.productionMetal=launchProbe.portedProductionTransport=true;
		launchProbe.cpuBackend=FireCPUBackendRequested(options.config);
		FireCase::RecordV1 launchCase;
		if(!DeriveProbeCase(options,launchProbe,ProbeFrameBytes(geometryCase),launchCase,metadata.structuredError))
			return 93;
		const double launchScheduleS=FireCase::ScheduleFlowThroughTimeS(launchCase.derived);
		if(launchCase.derived.flowThroughTimeS!=geometry.flowThroughTimeS||
			(r246TopDouble&&(launchCase.caseRecordId!=geometry.caseRecordId||
			launchScheduleS!=metadata.window.scheduleFlowThroughTimeS)))return 93;
		metadata.dimensions={{static_cast<std::size_t>(launchCase.derived.nx),
			static_cast<std::size_t>(launchCase.derived.ny),static_cast<std::size_t>(launchCase.derived.nz)}};
		metadata.cellWidthM=launchCase.derived.cellWidthM;
		metadata.caseRecordId=launchCase.caseRecordId;
		metadata.flowThroughTimeS=launchCase.derived.flowThroughTimeS;
		metadata.matchedScheduleFlowThroughTimeS=launchScheduleS;
		metadata.statisticsStartS=launchCase.derived.preRollOrDiscardS;
		return 0;
	}

	std::string ProductionTemporalStartRefusal(const int planned,const ProductionTemporalLaunch& launch,
		const std::string& configuredCaseRecordId,const double configuredTargetTimeS)
	{
		if(planned==91)return "the production fire launch refuses this tier or these run settings";
		if(planned!=0)return "the production fire launch was refused at Start: "+
			(launch.launchCase.structuredError.empty()?std::string("its case or window could not be derived"):
			launch.launchCase.structuredError);
		if(launch.launchCase.caseRecordId!=configuredCaseRecordId||launch.window.targetTimeS!=configuredTargetTimeS)
			return "the fire case changed between Configure and Start";
		return std::string();
	}

	int WriteProductionTemporalLaunchReceipt(const FireCapstoneOptions& options,
		const ProductionTemporalLaunch& launch)
	{
		const double resolutionTier=options.resolutionTier,frameCadenceS=options.frameCadenceS;
		const std::filesystem::path& outputDirectory=options.outputDirectory;
		const bool r244LateralDouble=options.r244LateralDouble,r245AcceptedBudget=options.r245AcceptedBudget,
			r246TopDouble=options.r246TopDouble;
		const FireRunPersistenceOptions& persistence=launch.persistence;
		const FireRunConfig& config=persistence.config;
		const SolverFrameValues& launchCase=launch.launchCase;
		const ProductionTemporalWindowPlan& window=launch.window;
		const double statisticsStartS=window.statisticsStartS;
		const double statisticsDurationS=window.statisticsDurationS;
		const double targetTimeS=window.targetTimeS;
		const unsigned int workers=launch.workers;
		RISECBOR64::Bytes buildRecord;
		std::string buildId,executableDigest,publicationError;
		if(!CurrentRendererBuildIdentity(buildRecord,buildId)||
			!CurrentExecutableDigest(buildRecord,executableDigest,publicationError))return 92;
		std::ofstream receipt(outputDirectory/"window_launch.v1");
		if(r246TopDouble)WriteR246WindowIdentity(receipt,launchCase,window);
		else if(r244LateralDouble)receipt<<"domain_study r244-lateral-double-v1\n";
		if(r245AcceptedBudget)receipt<<"accepted_stage_budget r245-v1\n";
		// RISE_FIRE_FAST_MODE=1: uncertified arithmetic and no per-step seals; the trajectory is not reproducible.
		if(FireSim::FireFastMode(config))receipt<<"fast_mode r275-uncertified-v1\n";
		// M8b: the CPU backend's step is not byte-identical to Metal's; the receipt says which ran.
		if(persistence.cpuBackend)receipt<<"backend cpu-m8-v1\n";
		if(!options.fuelId.empty()&&options.fuelId!="methane")receipt<<"fuel "<<options.fuelId<<"\n";
		if(options.manifoldV2)receipt<<"manifold v2\nambient_rh "<<std::setprecision(17)<<
			options.ambientRelativeHumidity<<"\n";
		// r271 A/B: the opt-in compact viscous stencil does not change the case, and both
		// settings share one kernel source text, so the receipt records the selection.
		// v2 adds the compact-diagonal nu_t for heat, species and the combustion mixing
		// time (v1 was momentum only).
		if(FireProductionForceMetalCompactViscousStencil(config))receipt<<"viscous_stencil r271-compact-mac-v2\n";
		// r271 A/B: the opt-in FDS mixing time likewise leaves the case unchanged.
		if(FireFDSMixingTimeSelected(config))receipt<<"mixing_time r271-fds-v1\n";
		if(FireCase::InertPlumeSelected(config))receipt<<"inert_plume r271-v1\n";
		// r275 opt-ins: worker count leaves the state unchanged; a source-step cap other than
		// r175's is uncertified and changes the trajectory, so both are recorded.
		if(workers!=8u)receipt<<"cpu_workers "<<workers<<"\n";
		if(FireProductionSourceStepCapS(config,persistence.maximumProductionSourceStepS)!=
			persistence.maximumProductionSourceStepS)receipt<<std::setprecision(17)<<
			"uncertified_source_step_cap_s "<<
			FireProductionSourceStepCapS(config,persistence.maximumProductionSourceStepS)<<"\n";
		if(FireCase::InertPlumeSeedAmplitude(config)!=0.0)receipt<<"inert_seed "<<std::setprecision(17)<<
			FireCase::InertPlumeSeedAmplitude(config)<<"\n";
		receipt<<std::setprecision(17)<<"schema rise.fire.full-window-launch.v1\n"
			<<"producer_build_id "<<buildId<<"\nproducer_executable_sha256 "<<executableDigest<<'\n'
			<<"case_record_id "<<launchCase.caseRecordId<<"\nresolution_tier "<<resolutionTier<<'\n'
			<<"from_zero true\nstatistics_start_s "<<statisticsStartS<<'\n'
			<<"statistics_duration_s "<<statisticsDurationS<<"\ntarget_time_s "<<targetTimeS<<'\n'
			<<"frame_cadence_s "<<frameCadenceS<<"\ncheckpoint_cadence_wall_s "<<persistence.checkpointCadenceWallS<<'\n'
			<<"authored_case_frames_per_s "<<1.0/frameCadenceS<<'\n'
			<<"crossing_stop_enabled false\nempirical_claim_tier 10\n"
			<<"exclusive_host_rule no_builds_no_qualification_no_oracle_no_render\n";
		if(!ClosePublishedStream(receipt)||!PublishPayloadMerkleSidecar(
			outputDirectory/"window_launch.v1",launchCase.caseRecordId,publicationError))return 92;
		return 0;
	}

	int RunProductionTemporalCapstone(const FireCapstoneOptions& options)
	{
		const std::filesystem::path& outputDirectory=options.outputDirectory;
		// The capstone publishes legacy OpenVDB frames and their sealed manifest.
		if(!LegacyFrameExportAvailable()||!ProductionTemporalOptionsAccepted(options))return 91;
		// The standalone capstone publishes legacy OpenVDB frames, their .time records and the
		// partial manifest; the V2 manifold publishes none of them yet (its frames go through
		// the solver adapter's rendezvous), so it is refused here.
		if(options.manifoldV2)return 91;
		if(!ProductionTemporalEnvironmentAccepted(options.config)||std::filesystem::exists(outputDirectory)||
			std::filesystem::is_symlink(outputDirectory))return 91;
		std::error_code directoryError;
		std::filesystem::create_directories(outputDirectory/"checkpoints",directoryError);
		std::filesystem::create_directories(outputDirectory/"frames",directoryError);
		std::filesystem::create_directories(outputDirectory/"budgets",directoryError);
		if(directoryError)return 92;
		ProductionTemporalLaunch launch;
		const int planned=PlanProductionTemporalLaunch(options,launch);
		if(planned!=0)return planned;
		const int receipted=WriteProductionTemporalLaunchReceipt(options,launch);
		if(receipted!=0)return receipted;
		const double targetTimeS=launch.window.targetTimeS;
		const auto wallStart=std::chrono::steady_clock::now();
		const SolverFrameValues result=RunFireMethaneDriver(launch.workers,1u,targetTimeS,
			targetTimeS,1.0/options.frameCadenceS,options.resolutionTier,options.poolDiameterM,
			options.heatReleaseRateKW,launch.persistence);
		const double wallS=std::chrono::duration<double>(
			std::chrono::steady_clock::now()-wallStart).count();
		return FinishProductionTemporalRun(options,launch,result,wallS);
	}

	int FinishProductionTemporalRun(const FireCapstoneOptions& options,
		const ProductionTemporalLaunch& launch,const SolverFrameValues& result,const double wallS)
	{
		const double resolutionTier=options.resolutionTier,frameCadenceS=options.frameCadenceS;
		const std::filesystem::path& outputDirectory=options.outputDirectory;
		const bool r244LateralDouble=options.r244LateralDouble,r246TopDouble=options.r246TopDouble;
		const FireRunPersistenceOptions& persistence=launch.persistence;
		const SolverFrameValues& launchCase=launch.launchCase;
		const double statisticsStartS=launch.window.statisticsStartS;
		const double statisticsDurationS=launch.window.statisticsDurationS;
		const double targetTimeS=launch.window.targetTimeS;
		std::error_code directoryError;
		if(!result.succeeded){std::fprintf(stderr,"production temporal capstone failed: %s\n",
			result.structuredError.c_str());
			return SealProductionTemporalStop(outputDirectory,result,targetTimeS);}
		// The standing binary32 event selector rounds outward. Record that actual
		// endpoint; never relabel it as an exact-time composition or shorten it.
		if(!std::isfinite(result.simulatedTimeS)||(!options.sealPartialWindow&&result.simulatedTimeS<targetTimeS)||
			result.caseRecordId!=launchCase.caseRecordId||!ProductionTemporalHistoriesComplete(result))return 98;
		std::vector<std::filesystem::path> temporalFrames;
		for(const std::filesystem::directory_entry& entry:
			std::filesystem::directory_iterator(outputDirectory/"checkpoints"))
			if(entry.is_regular_file()&&entry.path().extension()==".vdb")
				temporalFrames.push_back(entry.path());
		std::sort(temporalFrames.begin(),temporalFrames.end());
		std::vector<std::string> frameDigests;
		std::vector<double> frameTimesS;
		std::string error;
		for(std::size_t frame=0u;frame<temporalFrames.size();++frame){
			std::ostringstream name;name<<"frame_"<<std::setw(5)<<std::setfill('0')<<frame<<".vdb";
			const std::filesystem::path framePath=outputDirectory/"frames"/name.str();
			if(temporalFrames[frame].filename()!=name.str())return 95;
			std::filesystem::copy_file(temporalFrames[frame],framePath,
				std::filesystem::copy_options::overwrite_existing,directoryError);
			if(directoryError)return 96;
			frameDigests.push_back(DigestFile(temporalFrames[frame]));
			if(frameDigests.back().empty())return 96;
			std::filesystem::path timePath=temporalFrames[frame];timePath.replace_extension(".time");
			std::ifstream timeRecord(timePath);double timeS=0.0;std::string recordedDigest;
			if(!(timeRecord>>timeS>>recordedDigest)||recordedDigest!=frameDigests.back()||
				!std::isfinite(timeS))return 95;
			frameTimesS.push_back(timeS);
		}
		if(!options.sealPartialWindow&&!ProductionTemporalFramesComplete(frameTimesS,result.streamedFrameCount,
			statisticsStartS,statisticsDurationS,frameCadenceS))return 95;
		std::ofstream frameTimes(outputDirectory/"frame_times.csv");
		frameTimes<<"frame,simulation_time_s,vdb_sha256\n";
		std::vector<std::pair<std::string,std::string> > manifestFrames;
		for(std::size_t frame=0u;frame<frameDigests.size();++frame){
			std::ostringstream name;name<<"frames/frame_"<<std::setw(5)<<
				std::setfill('0')<<frame<<".vdb";
			frameTimes<<frame<<','<<std::setprecision(17)<<frameTimesS[frame]<<','<<
				frameDigests[frame]<<'\n';
			manifestFrames.push_back({name.str(),frameDigests[frame]});
		}
		if(!ClosePublishedStream(frameTimes))return 98;
		std::string manifestDigest;
		if(manifestFrames.size()>=2u){
			const std::array<std::uint64_t,3> dimensions={{result.dimensions[0],
				result.dimensions[1],result.dimensions[2]}};
			const RISECBOR64::Bytes manifest=ManifestBytes("","","hold",true,true,
				dimensions,result.cellWidthM,frameTimesS.front(),frameCadenceS,1.0,0.0,
				true,options.poolDiameterM,options.heatReleaseRateKW,false,0.0,
				resolutionTier,true,manifestFrames,targetTimeS,1.0/frameCadenceS,true,r244LateralDouble,r246TopDouble,
				options.fuelId,persistence.config);
			const std::filesystem::path manifestPath=
				outputDirectory/"sequence_manifest.rise-fire.cbor";
			std::ofstream manifestOutput(manifestPath,std::ios::binary|std::ios::trunc);
			manifestOutput.write(reinterpret_cast<const char*>(manifest.data()),
				static_cast<std::streamsize>(manifest.size()));
			manifestOutput.close();
			if(!manifestOutput||DigestFile(manifestPath).empty())return 98;
			FireSequenceManifest verified;
			if(!verified.LoadCanonicalEnvelope(manifest,outputDirectory.string(),error)||
				verified.CaseRecordId()!=result.caseRecordId||
				!verified.PreflightAllFrames(error)||
				(r246TopDouble&&(!options.r246ManifestDomainCheck||!options.r246ManifestDomainCheck(manifest,error)))){
				std::fprintf(stderr,"production temporal capstone manifest refused: case=%s run=%s %s\n",
					verified.CaseRecordId().c_str(),result.caseRecordId.c_str(),error.c_str());
				return 98;
			}
			manifestDigest=DigestFile(manifestPath);
		}
		std::ofstream diagnostics(outputDirectory/"monitored_diagnostics.csv");
		diagnostics<<"step,dt_s,deviation_max,deviation_p95,deviation_p50,tail_cells,"
			"tail_drained_m3,device_ms,wall_ms\n";
		const std::size_t samples=result.acceptedTimeStepHistoryS.size();
		for(std::size_t sample=0u;sample<samples;++sample)diagnostics<<sample+1u<<','<<
			std::setprecision(17)<<result.acceptedTimeStepHistoryS[sample]<<','<<
			result.monitoredManifoldMaximumHistory[sample]<<','<<
			result.monitoredManifoldP95History[sample]<<','<<
			result.monitoredManifoldP50History[sample]<<','<<
			result.monitoredTailCellHistory[sample]<<','<<
			result.monitoredTailDrainedVolumeHistoryM3[sample]<<','<<
			result.productionDeviceHistoryMS[sample]<<','<<result.productionWallHistoryMS[sample]<<'\n';
		if(!ClosePublishedStream(diagnostics))return 98;
		std::ofstream summary(outputDirectory/"production_capstone_summary.txt");
		summary<<std::setprecision(17)<<"artifact_fidelity=simulation_evidence\n"
			<<"operator_mode=section_3_7_projected_heun_resident_owner\n"
			<<"formal_contract_verdict=pending_equal_time_composition\n"
			<<"resolution_tier="<<resolutionTier<<"\n"
			<<"maximum_source_step_s="<<persistence.maximumProductionSourceStepS<<"\n"
			<<"target_time_s="<<targetTimeS<<"\n"
			<<"accepted_time_s="<<result.simulatedTimeS<<"\n"
			<<"statistics_start_s="<<result.statisticsStartS<<"\n"
			<<"accepted_steps="<<result.acceptedTimeStepHistoryS.size()<<"\n"
			<<"snapshot_cadence_s="<<frameCadenceS<<"\n"
			<<"snapshot_count="<<frameDigests.size()<<"\n"
			<<"frame_times_sha256="<<DigestFile(outputDirectory/"frame_times.csv")<<"\n"
			<<"sequence_manifest_sha256="<<manifestDigest<<"\n"
			<<"wall_s="<<wallS<<"\n"
			<<"puffing_hz="<<result.puffingFrequencyHz<<"\n"
			<<"puffing_relative_error="<<result.puffingRelativeError<<"\n"
			<<"integrated_hrr_J="<<result.integratedHeatReleaseJ<<"\n"
			<<"integrated_fuel_kg="<<result.integratedFuelConsumptionKG<<"\n"
			<<"external_fuel_kg="<<result.externalFuelMassKG<<"\n"
			<<"integrated_radiative_fraction="<<result.integratedRadiativeFraction<<"\n"
			<<"hard_bound_retries="<<result.productionHardBoundRetryCount<<"\n"
			<<"physical_projection_retries="<<result.productionPhysicalProjectionRetryCount<<"\n"
			<<"diagnostics_sha256="<<DigestFile(outputDirectory/"monitored_diagnostics.csv")<<"\n";
		for(std::size_t frame=0u;frame<frameDigests.size();++frame)
			summary<<"frame_"<<std::setw(5)<<std::setfill('0')<<frame<<"_sha256="<<
				frameDigests[frame]<<"\n";
		summary.close();
		// The incremental manifest is a working file; the sealed final manifest above replaces it.
		std::filesystem::remove(outputDirectory/PartialTemporalManifestName,directoryError);
		std::filesystem::remove(outputDirectory/(std::string(PartialTemporalManifestName)+".tmp"),directoryError);
		if(!summary||!SealPublishedRunDirectory(outputDirectory,result.caseRecordId,error))return 98;
		std::fprintf(stderr,"PRODUCTION_TEMPORAL_CAPSTONE tier=%.0f time=%.17g steps=%zu "
			"frames=%zu wall_s=%.17g summary=%s\n",resolutionTier,result.simulatedTimeS,
			result.acceptedTimeStepHistoryS.size(),frameDigests.size(),wallS,
			(outputDirectory/"production_capstone_summary.txt").string().c_str());
		return frameDigests.empty()?97:0;
	}

	// r270: rebuilds a finished capstone's sequence manifest from its retained
	// frames, exactly as the capstone publishes it, and verifies the case
	// against both the run's sealed launch receipt and the launch case.  It
	// carries this binary's producer identity, not the run's.  Only the tier-8
	// standard domain is supported; the output file is separate so a run
	// directory is never overwritten in place.
	int RebuildProductionTemporalManifest(const FireRunConfig& config,
		const double resolutionTier,const double frameCadenceS,
		const std::filesystem::path& runDirectory,const std::filesystem::path& outputPath)
	{
		if(resolutionTier!=8.0||frameCadenceS!=0.0625||std::filesystem::exists(outputPath)||
			std::filesystem::is_symlink(runDirectory))return 91;
		std::string receiptCaseId;
		{
			std::ifstream receipt(runDirectory/"window_launch.v1");std::string key,value;
			bool receiptCompact=false,receiptFDSMixing=false,receiptInert=false;double receiptSeed=0.0;
			while(receipt>>key>>value){
				if(key=="domain_study")return 91;
				if(key=="fuel"&&value!="methane")return 91;
				// A V2 run publishes no legacy frames to rebuild a manifest from.
				if(key=="manifold"||key=="ambient_rh")return 91;
				if(key=="case_record_id")receiptCaseId=value;
				// A superseded stencil (v1, momentum only) cannot be rebuilt by this build.
				if(key=="viscous_stencil"){if(value!="r271-compact-mac-v2")return 91;receiptCompact=true;}
				if(key=="mixing_time"){if(value!="r271-fds-v1")return 91;receiptFDSMixing=true;}
				if(key=="inert_plume"){if(value!="r271-v1")return 91;receiptInert=true;}
				if(key=="inert_seed")receiptSeed=std::stod(value);
			}
			// A rebuild never mixes viscous stencils with the run it describes.
			if(receiptCompact!=FireProductionForceMetalCompactViscousStencil(config)||
				receiptFDSMixing!=FireFDSMixingTimeSelected(config)||receiptInert!=FireCase::InertPlumeSelected(config)||
				receiptSeed!=FireCase::InertPlumeSeedAmplitude(config))return 91;
		}
		if(receiptCaseId.size()!=64u)return 95;
		FireRunPersistenceOptions geometryOptions;geometryOptions.config=config;
		const SolverFrameValues beginning=RunFireMethaneDriver(1u,0u,0.0,1.0,1.0,
			resolutionTier,CapstonePoolDiameterM,CapstoneHeatReleaseRateKW,geometryOptions);
		ProductionTemporalWindowPlan window;
		if(!BuildProductionTemporalWindowPlan(beginning,frameCadenceS,false,window))return 93;
		FireRunPersistenceOptions persistence;persistence.config=config;
		persistence.productionMetal=true;persistence.portedProductionTransport=true;
		const SolverFrameValues launchCase=RunFireMethaneDriver(1u,0u,0.0,window.targetTimeS,
			1.0/frameCadenceS,resolutionTier,CapstonePoolDiameterM,CapstoneHeatReleaseRateKW,persistence);
		if(!launchCase.succeeded||launchCase.flowThroughTimeS!=beginning.flowThroughTimeS)return 93;
		std::ifstream csv(runDirectory/"frame_times.csv");std::string line;
		if(!std::getline(csv,line)||line!="frame,simulation_time_s,vdb_sha256")return 95;
		std::vector<double> frameTimesS;
		std::vector<std::pair<std::string,std::string> > manifestFrames;
		while(std::getline(csv,line)){
			std::istringstream row(line);std::string index,time,digest;
			if(!std::getline(row,index,',')||!std::getline(row,time,',')||!std::getline(row,digest))return 95;
			std::ostringstream name;name<<"frames/frame_"<<std::setw(5)<<std::setfill('0')<<
				manifestFrames.size()<<".vdb";
			char* indexEnd=nullptr;char* timeEnd=nullptr;
			const unsigned long long frame=std::strtoull(index.c_str(),&indexEnd,10);
			const double timeS=std::strtod(time.c_str(),&timeEnd);
			if(index.empty()||*indexEnd!='\0'||time.empty()||*timeEnd!='\0'||!std::isfinite(timeS)||
				frame!=manifestFrames.size()||DigestFile(runDirectory/name.str())!=digest)return 95;
			frameTimesS.push_back(timeS);manifestFrames.push_back({name.str(),digest});
		}
		if(manifestFrames.size()<2u)return 95;
		const std::array<std::uint64_t,3> dimensions={{launchCase.dimensions[0],
			launchCase.dimensions[1],launchCase.dimensions[2]}};
		const RISECBOR64::Bytes manifest=ManifestBytes("","","hold",true,true,
			dimensions,launchCase.cellWidthM,frameTimesS.front(),frameCadenceS,1.0,0.0,
			true,CapstonePoolDiameterM,CapstoneHeatReleaseRateKW,false,0.0,
			resolutionTier,true,manifestFrames,window.targetTimeS,1.0/frameCadenceS,true,false,false,"methane",
			config);
		FireSequenceManifest verified;std::string error;
		if(!verified.LoadCanonicalEnvelope(manifest,runDirectory.string(),error)||
			!verified.PreflightAllFrames(error)){
			std::fprintf(stderr,"manifest rebuild refused: %s\n",error.c_str());return 98;
		}
		std::fprintf(stderr,"MANIFEST_REBUILD case=%s launch_case=%s receipt_case=%s frames=%zu\n",
			verified.CaseRecordId().c_str(),launchCase.caseRecordId.c_str(),receiptCaseId.c_str(),
			manifestFrames.size());
		if(verified.CaseRecordId()!=launchCase.caseRecordId||verified.CaseRecordId()!=receiptCaseId)return 98;
		std::ofstream output(outputPath,std::ios::binary);
		output.write(reinterpret_cast<const char*>(manifest.data()),
			static_cast<std::streamsize>(manifest.size()));
		output.close();
		return output?0:98;
	}

	bool OwnerCostPrefixEnvironmentAccepted(const FireRunConfig& config)
	{
		// Same mutation surface refused by the sealed replay; only the timing
		// observer is permitted here, and only with its exact enabling value.
		using S=FireRunSetting;
		for(const S setting:{S::OnsetResumeCheckpoint,S::SingleStageFCTOnset,
			S::ForceTestFailure,S::ProductionRestorationCycleProbe,
			S::ProductionRestorationTest,S::ProductionStepFailure,
			S::Profile,S::ProjectionTestFailure,
			S::RestorationPlateauProbe,S::TimestepVelocityAudit,
			S::TimestepVelocityPackMode,S::MomentumAuditPath,
			S::TargetTemperatureIdentityRED,S::TargetMolecularIdentityRED,
			S::RequestLayoutIdentityRED,S::ManifoldTimestepProbe,
			S::ManifoldStageBudgetProbe,S::GoldenLongShadow,
			S::AdvectiveAnomalyClosureTest,S::ManifoldTailThresholdRED,
			S::AdvectiveAnomalyConvergenceProbe,S::AdvectiveAnomalyConvergencePasses,
			S::HostResidualProbe,S::PhysicalProjectionValidationProbe,
			S::OnsetTargetS,S::EOSRefusalInputs})if(config.IsSet(setting))return false;
		for(const S setting:{S::OwnerProfile,S::ProducerKernelProfile}){
			const char* profile=config.Get(setting);if(profile&&std::strcmp(profile,"1")!=0)return false;
		}
		return true;
	}
	}
}
