//////////////////////////////////////////////////////////////////////
//
//  FireCPUBackend.h - the CPU backend of the fire.methane production step
//  (simulation M8, part A).
//
//  The production step is the r190 resident projected-Heun owner.  Metal runs
//  it on the GPU (AttemptFireProductionProjectedHeunResidentStepMetal); this
//  backend runs the same discretisation on the CPU through the r190 CPU owner
//  (FireProductionProjectedHeunCPUOwner, with the r264 centred momentum
//  carrier the Metal owner uses by default) and publishes the same accepted-
//  step result, so the driver's outputs, frames and checkpoints are produced
//  by the same code for both backends.  It needs no Metal.
//
//  Selection: the run's RISE_FIRE_BACKEND=cpu (FireRunConfig.h; the fire
//  solver's `backend` parameter sets it; unset = Metal).  The worker count
//  (RISE_FIRE_WORKERS, default eight in the production launch) threads the
//  step and never changes a byte.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_CPU_BACKEND_H
#define RISE_SIMULATION_FIRE_CPU_BACKEND_H

#include "../../Utilities/FireManifoldDescriptor.h"
#include "../../Utilities/FireProductionForce.h"

#include <cstdint>
#include <string>

namespace RISE
{
	namespace FireRun
	{
		//! True when the run's RISE_FIRE_BACKEND is "cpu".
		bool FireCPUBackendRequested(const FireRunConfig& config);
		//! Refuses (returns false, with the reason) the Metal-only opt-in operators the
		//! CPU owner does not implement: compact viscous stencil (and the WALE,
		//! hyper-Vreman and Vreman-zone variants that need it), the scalar Vreman
		//! coefficient override, the forced FCT alpha, and the scalar/wall slope variants.
		bool FireCPUBackendOptionsSupported(const FireRunConfig& config,std::string& reason);
		//! Host-side peak of one CPU production step (owner certificate plus the
		//! backend's request copies and result staging), in bytes.
		bool FireCPUBackendWorkingSetBytes(const FireProductionProjectionShape& shape,
			std::uint64_t& bytes);
		//! The admission ceiling for one CPU fire process: half of physical memory,
		//! at most 32 GiB (the FireRunHostMemory production ceiling). Zero when the
		//! host memory size is unknown.
		std::uint64_t FireCPUBackendHostCeilingBytes();
		//! Clear refusal when the step cannot fit under the ceiling.
		bool FireCPUBackendAdmits(const FireProductionProjectionShape& shape,std::string& reason);

		//! Phase 3a (Lane C, Appendix A §2.2.4): host-side peak of one V2 CPU step
		//! (AdvanceFireProductionProjectedHeunV2CPU), every array sized from the
		//! run's FireManifoldDescriptor (component count, mass dimension, FCT rows,
		//! bottom-bed words), never from V1 literals.  False for a V1 descriptor.
		bool FireCPUBackendWorkingSetBytesV2(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,std::uint64_t& bytes);
		//! The V2 step under the same ceiling (FireCPUBackendHostCeilingBytes, plus
		//! the 2 GiB scratch reserve); a clear refusal otherwise.
		bool FireCPUBackendAdmitsV2(const FireProductionProjectionShape& shape,
			const FireManifoldDescriptor& manifold,std::string& reason);
		//! The production V2 accepted-state EOS for the step: every cell must pass
		//! Lane A's ValidateAcceptedConservativeStateV2 (binary32 producer) and is
		//! inverted by InvertAcceptedConservativeStateV2 over [lowerK, upperK] (the
		//! case's accepted bracket), returning T and the represented p/p0.
		FireProductionV2TemperatureInversion MakeFireProductionV2AcceptedStateEOS(
			const FireManifoldDescriptor& manifold,double lowerTemperatureK,double upperTemperatureK);
		//! Owner-pending: the V2 records carry no accepted-state feasibility
		//! envelope; callers fill the V2 FCT contract's feasibilityFactor and
		//! assemblyReserveFactor with the V1 record's binary32 producer factors
		//! (kappa 1024 eps32, remap 256 eps32), as Lane A's kFireV2AcceptedState*
		//! constants do (recorded in the plan doc).
		//! The V2 CPU step entry point Lane E calls: admits the step, opens the
		//! worker scope (the result does not depend on `workers`) and runs
		//! AdvanceFireProductionProjectedHeunV2CPU.  `manifold` must be the V2
		//! descriptor of request.fuelRecordId.
		bool AttemptFireProductionProjectedHeunV2StepCPU(
			const FireProductionProjectedHeunV2Request& request,
			const FireManifoldDescriptor& manifold,
			const FireProductionV2TemperatureInversion& inversion,
			FireProductionProjectedHeunV2Result& result,
			unsigned int workers,std::string* error=nullptr);
	}
}

#endif
