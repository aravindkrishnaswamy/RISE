// Test-side bridge from the historical RISE_FIRE_* fixture variables to the
// fire library's explicit run configuration (src/Library/Utilities/FireRunConfig.h).
//
// The fire library never reads the process environment.  Several fixtures and
// RED tests steer a single library call by setting a RISE_FIRE_* variable just
// before it (fault injection, probes, audits); these entry points hand that
// call the process environment's settings as its request's runConfig, so the
// fixtures keep their meaning.  The request's own runConfig, if any, is
// replaced for the call and restored afterwards.
#ifndef RISE_TESTS_FIRE_RUN_CONFIG_TEST_ENVIRONMENT_H
#define RISE_TESTS_FIRE_RUN_CONFIG_TEST_ENVIRONMENT_H

#include "../tools/FireRunConfigEnvironment.h"
#include "../src/Library/Utilities/FireProductionForce.h"
#include "../src/Library/Utilities/FireProductionProjection.h"

#include <string>
#include <vector>

namespace FireTestEnvironment
{
	//! The process environment's fire settings, read now (one snapshot per wrapped call).
	inline const RISE::FireRunConfig* Snapshot()
	{
		static RISE::FireRunConfig snapshot;
		snapshot=RISE::FireRunConfigFromEnvironment();
		return &snapshot;
	}

	//! Points a request's runConfig (and its force request's, when it has one) at the
	//! environment snapshot for the lifetime of the binding.
	class StepBinding
	{
	public:
		explicit StepBinding(RISE::FireProductionResidentStepRequest& request) :
			request_(request),saved_(request.runConfig),savedForce_(request.force.runConfig)
		{
			const RISE::FireRunConfig* config=Snapshot();
			request.runConfig=config;request.force.runConfig=config;
		}
		~StepBinding() { request_.runConfig=saved_;request_.force.runConfig=savedForce_; }
		StepBinding(const StepBinding&)=delete;
		StepBinding& operator=(const StepBinding&)=delete;
	private:
		RISE::FireProductionResidentStepRequest& request_;
		const RISE::FireRunConfig* saved_;
		const RISE::FireRunConfig* savedForce_;
	};

	inline bool AttemptFireProductionResidentStepMetal(RISE::FireProductionResidentStepRequest& request,
		RISE::FireProductionResidentStepResult& result,std::string* error=0)
	{
		const StepBinding binding(request);
		return RISE::AttemptFireProductionResidentStepMetal(request,result,error);
	}
	inline bool AttemptFireProductionResidentStepMetal(const RISE::FireProductionResidentStepRequest& request,
		RISE::FireProductionResidentStepResult& result,std::string* error=0)
	{
		RISE::FireProductionResidentStepRequest copy=request;
		return AttemptFireProductionResidentStepMetal(copy,result,error);
	}
	inline bool AdvanceFireProductionResidentStepMetal(RISE::FireProductionResidentStepRequest& request,
		RISE::FireProductionResidentStepResult& result,std::string* error=0)
	{
		const StepBinding binding(request);
		return RISE::AdvanceFireProductionResidentStepMetal(request,result,error);
	}
	inline bool AdvanceFireProductionResidentStepMetal(const RISE::FireProductionResidentStepRequest& request,
		RISE::FireProductionResidentStepResult& result,std::string* error=0)
	{
		RISE::FireProductionResidentStepRequest copy=request;
		return AdvanceFireProductionResidentStepMetal(copy,result,error);
	}
	inline bool AttemptFireProductionSingleStageFCTDiagnosticMetal(
		RISE::FireProductionResidentStepRequest& request,
		const RISE::FireProductionSingleStageFCTBoundaryState& boundaryState,
		RISE::FireProductionSingleStageFCTDiagnosticResult& result,std::string* error=0)
	{
		const StepBinding binding(request);
		return RISE::AttemptFireProductionSingleStageFCTDiagnosticMetal(request,boundaryState,result,error);
	}

	//! Force and projection fault injection: a copy of the request carries the snapshot.
	inline RISE::FireProductionFrozenForceRequest WithEnvironment(const RISE::FireProductionFrozenForceRequest& request)
	{
		RISE::FireProductionFrozenForceRequest copy=request;copy.runConfig=Snapshot();return copy;
	}
	inline RISE::FireProductionProjectionRequest WithEnvironment(const RISE::FireProductionProjectionRequest& request)
	{
		RISE::FireProductionProjectionRequest copy=request;copy.runConfig=Snapshot();return copy;
	}
}

#endif
