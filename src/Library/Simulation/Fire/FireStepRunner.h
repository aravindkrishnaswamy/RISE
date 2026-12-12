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

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>
#if defined(_WIN32)
#include <process.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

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

		//! The name prefix of private run directories in the temporary directory.
		static constexpr const char* ScratchPrefix="rise-fire-run-";
		FireStepRunner(const FireStepRunner&)=delete;
		FireStepRunner& operator=(const FireStepRunner&)=delete;

		//! The run's settings.
		const FireRunConfig& Config() const { return config_; }
		//! The run's mutable state.
		FireRunState& State() { return state_; }

		//! A private working directory for the driver's run files (launch receipt,
		//! budgets, checkpoints) when the host keeps no side output; created on first
		//! use, removed with the runner.  `reset` empties it first (a fresh start after
		//! a failed restore begins from an empty directory).  The directory is
		//! <temp>/rise-fire-run-<pid>-<token>/run, beside an owner.pid marker; creating
		//! one first sweeps stale directories that crashed processes left behind
		//! (POSIX: owned by this user, older than a day, owner process gone; Windows
		//! keeps them, to be removed by the system's temporary-file cleanup).
		bool ScratchDirectory(std::filesystem::path& directory,std::string& error,const bool reset=false)
		{
			namespace fs=std::filesystem;
			std::error_code ec;
			if(scratch_.empty()){
				const fs::path base=fs::temp_directory_path(ec);
				if(ec){error="no temporary directory for the fire run's private working directory ("+ec.message()+
					"); set TMPDIR to a writable directory, or give the host a side-output directory";return false;}
				SweepStaleScratch(base);
				const unsigned long long pid=ProcessId();
				for(unsigned int attempt=0u;attempt<16u&&scratch_.empty();++attempt){
					const fs::path candidate=base/(std::string(ScratchPrefix)+std::to_string(pid)+"-"+
						std::to_string(Token(attempt)));
					if(fs::create_directory(candidate,ec)&&!ec)scratch_=candidate;
				}
				if(scratch_.empty()){error="cannot create the fire run's working directory in "+base.string();return false;}
				// Owner-only, whatever the umask, as the hosts make side-output directories.
				fs::permissions(scratch_,fs::perms::owner_all,fs::perm_options::replace,ec);
				if(ec){error="cannot make the fire run's working directory owner-only: "+ec.message();return false;}
				std::ofstream marker(scratch_/"owner.pid",std::ios::trunc);
				marker<<pid<<"\n";
				marker.close();
				if(!marker||!fs::create_directory(scratch_/"run",ec)||ec){
					error="cannot prepare the fire run's working directory "+scratch_.string();return false;}
				fs::permissions(scratch_/"run",fs::perms::owner_all,fs::perm_options::replace,ec);
				if(ec){error="cannot make the fire run's working directory owner-only: "+ec.message();return false;}
			}else if(reset){
				fs::remove_all(scratch_/"run",ec);
				if(ec||!fs::create_directory(scratch_/"run",ec)||ec){
					error="cannot empty the fire run's working directory "+(scratch_/"run").string()+
						(ec?": "+ec.message():std::string());return false;}
				fs::permissions(scratch_/"run",fs::perms::owner_all,fs::perm_options::replace,ec);
				if(ec){error="cannot make the fire run's working directory owner-only: "+ec.message();return false;}
			}
			directory=scratch_/"run";
			return true;
		}

		//! Marks the private directory as in use (its top-level time), so the stale
		//! sweep of another process never removes a long run's directory on age alone;
		//! the solver calls it on every Advance.  No effect without a private directory.
		void TouchScratch()
		{
			if(scratch_.empty())return;
			std::error_code ignored;
			std::filesystem::last_write_time(scratch_,std::filesystem::file_time_type::clock::now(),ignored);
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
		static unsigned long long ProcessId()
		{
#if defined(_WIN32)
			return static_cast<unsigned long long>(_getpid());
#else
			return static_cast<unsigned long long>(::getpid());
#endif
		}
		//! A directory-name token: entropy when the platform has it, always mixed with
		//! the clock, this object's address and the attempt, so a failing
		//! std::random_device never stops a run.
		std::uint64_t Token(const unsigned int attempt) const
		{
			std::uint64_t token=0u;
			try{
				std::random_device entropy;
				token=(static_cast<std::uint64_t>(entropy())<<32u)^entropy();
			}catch(...){token=0u;}
			token^=static_cast<std::uint64_t>(
				std::chrono::steady_clock::now().time_since_epoch().count());
			token^=static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(this))<<7u;
			token^=UINT64_C(0x9e3779b97f4a7c15)*(attempt+1u);
			return token;
		}
		//! Removes private run directories that crashed processes left in `base`.
#if defined(_WIN32)
		static void SweepStaleScratch(const std::filesystem::path&) {}
#else
		static void SweepStaleScratch(const std::filesystem::path& base)
		{
			namespace fs=std::filesystem;
			std::error_code ec;
			const std::string prefix=ScratchPrefix;
			const auto now=fs::file_time_type::clock::now();
			for(fs::directory_iterator it(base,ec),end;!ec&&it!=end;it.increment(ec)){
				const fs::path path=it->path();
				if(path.filename().string().rfind(prefix,0)!=0)continue;
				struct stat info;
				if(::lstat(path.c_str(),&info)!=0||!S_ISDIR(info.st_mode)||info.st_uid!=::getuid())continue;
				std::error_code timeError;
				const auto written=fs::last_write_time(path,timeError);
				if(timeError||now-written<std::chrono::hours(24))continue;
				unsigned long long owner=0u;
				{std::ifstream marker(path/"owner.pid");marker>>owner;}
				if(owner!=0u&&(::kill(static_cast<pid_t>(owner),0)==0||errno==EPERM))continue;
				std::error_code ignored;
				fs::remove_all(path,ignored);
			}
		}
#endif

		FireRunConfig config_;
		FireRunState state_;
		std::filesystem::path scratch_;
	};
	}
}

#endif
