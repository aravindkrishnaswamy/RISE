//////////////////////////////////////////////////////////////////////
//
//  FireStepRunner.h - one fire.methane run's own state and its
//  synchronous driver invocation (Phase 0 slice 1c)
//
//  The fire library keeps no per-run state in the process: a run's
//  settings (FireRunConfig.h), the mutable state its diagnostics once kept
//  in statics (FireRunState: the noncanonical-detail memory, the fast-mode
//  conservation check count) and, for a host that keeps no side output, a
//  private working directory belong to one heap-owned FireStepRunner.  Two
//  runners -- two fire solvers -- can exist, configure and run in one
//  process.
//
//  Run() drives the production accepted-step loop synchronously on the
//  calling thread: it returns when the run ends, calling the launch's
//  rendezvous after every accepted step.  FireSolver hosts it on its driver
//  thread to hand frames across; the step loop itself is still the driver's
//  (FireRunDriver.h), so an externally stepped (macro-step) runner is a later
//  phase.
//
//  Process-wide state that remains (caches of immutable data, keyed so two
//  runs never share a mismatched entry): the compiled Metal pipeline
//  libraries per kernel variant, the EOS prefix table per (device, records,
//  node count), the fire worker pools, the profiling counters.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_STEP_RUNNER_H
#define RISE_SIMULATION_FIRE_STEP_RUNNER_H

#include "FireRun.h"
#include "../../Utilities/FireRunConfig.h"

#include <cstdint>
#include <filesystem>
#include <random>
#include <string>
#include <system_error>

namespace RISE
{
	namespace FireRun
	{
	class FireStepRunner
	{
	public:
		explicit FireStepRunner(const FireRunConfig& config) : config_(config) {}
		~FireStepRunner()
		{
			if(!scratch_.empty()){std::error_code ignored;std::filesystem::remove_all(scratch_,ignored);}
		}
		FireStepRunner(const FireStepRunner&)=delete;
		FireStepRunner& operator=(const FireStepRunner&)=delete;

		//! The run's settings.
		const FireRunConfig& Config() const { return config_; }
		//! The run's mutable state.
		FireRunState& State() { return state_; }

		//! A private working directory for the driver's run files (launch receipt,
		//! budgets, checkpoints) when the host keeps no side output; created on first
		//! use, removed with the runner.
		bool ScratchDirectory(std::filesystem::path& directory,std::string& error)
		{
			if(scratch_.empty()){
				std::error_code ec;
				const std::filesystem::path base=std::filesystem::temp_directory_path(ec);
				if(ec){error="no temporary directory for the fire run: "+ec.message();return false;}
				std::random_device entropy;
				for(unsigned int attempt=0u;attempt<16u&&scratch_.empty();++attempt){
					const std::uint64_t token=(static_cast<std::uint64_t>(entropy())<<32u)^entropy();
					const std::filesystem::path candidate=base/("rise-fire-run-"+std::to_string(token));
					if(std::filesystem::create_directory(candidate,ec)&&!ec)scratch_=candidate;
				}
				if(scratch_.empty()){error="cannot create the fire run's working directory";return false;}
			}
			directory=scratch_;
			return true;
		}

		//! Binds this run's settings and state to driver options.
		void Bind(FireRunPersistenceOptions& persistence)
		{
			persistence.config=config_;
			persistence.runState=&state_;
		}

		//! Runs the production driver for `launch` on the calling thread, bound to this
		//! run; returns when the run ends (target, window end, stop or failure).
		SolverFrameValues Run(ProductionTemporalLaunch& launch,const double targetTimeS,
			const double caseFramesPerS,const double resolutionTier,const double poolDiameterM,
			const double heatReleaseRateKW)
		{
			Bind(launch.persistence);
			return RunFireMethaneDriver(launch.workers,1u,targetTimeS,targetTimeS,caseFramesPerS,
				resolutionTier,poolDiameterM,heatReleaseRateKW,launch.persistence);
		}

	private:
		FireRunConfig config_;
		FireRunState state_;
		std::filesystem::path scratch_;
	};
	}
}

#endif
