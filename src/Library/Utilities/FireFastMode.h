// Opt-in fast mode for the fire production solver (FireRunSetting::FastMode,
// documented as RISE_FIRE_FAST_MODE=1).
//
// Same physical model and discretisation as the certified path, without the
// machinery that exists only to certify correctly-rounded results and per-step
// provenance: the resident EOS inversion and divergence-target terms use plain
// compensated binary32 arithmetic instead of interval-certified extended
// precision, and per-step identity hashing/seal re-checks are skipped. Physical
// guards (positivity, temperature range, pressure-ratio validity, finiteness)
// still fail the step, and an exact per-step conservation ledger is checked (see FireSequenceTest).
// Unset (or "0") leaves every code path and every output byte unchanged.
//
// The selection belongs to one run (FireRunConfig.h): a step's objects carry it
// (the source seal, the accepted-manifold token, the owner requests), and the
// helpers below read it from the run's configuration.
#ifndef RISE_FIRE_FAST_MODE_H
#define RISE_FIRE_FAST_MODE_H

#include "FireRunConfig.h"

#include <cstdio>
#include <cstring>

namespace RISE
{
	namespace FireSim
	{
		inline bool FireFastMode(const FireRunConfig& config)
		{
			const char* value=config.Get(FireRunSetting::FastMode);
			return value&&*value&&std::strcmp(value,"0")!=0&&std::strcmp(value,"1")==0;
		}

		// r271 opt-in (RISE_FIRE_LIMITED_MOMENTUM_CARRIER=1): carry momentum with the scalar
		// transport's accepted (limited) gas mass flux instead of the r264 centred carrier, the
		// production default. Shared by the Metal owner and the M8 CPU backend.
		inline bool FireLimitedMomentumCarrier(const FireRunConfig& config)
		{
			return config.Is(FireRunSetting::LimitedMomentumCarrier,"1");
		}

		// Fast mode stops the pressure projection's fixed V-cycle schedule once the unchanged validation
		// band is met. RISE_FIRE_FAST_FIXED_VCYCLES=1 keeps the certified fixed count instead, so fast mode
		// then differs from the certified path only by binary32 rounding (slower).
		inline bool FireFastAdaptiveVCycles(const FireRunConfig& config)
		{
			return FireFastMode(config)&&!config.Is(FireRunSetting::FastFixedVCycles,"1");
		}

		// The run's fast-mode notices (formerly printed once per process on first use).
		inline void ReportFireFastMode(const FireRunConfig& config)
		{
			const char* value=config.Get(FireRunSetting::FastMode);
			if(!value||!*value||std::strcmp(value,"0")==0)return;
			if(std::strcmp(value,"1")!=0){
				std::fprintf(stderr,"RISE_FIRE_FAST_MODE=%s is not 0 or 1; fast mode stays OFF\n",value);
				return;}
			std::fprintf(stderr,"RISE_FIRE_FAST_MODE=1: fire solver fast mode is ON; results are NOT certified "
				"(uncertified binary32 EOS/target arithmetic, no per-step seals or digests, not bit-reproducible)\n");
			if(config.Is(FireRunSetting::FastFixedVCycles,"1"))
				std::fprintf(stderr,"RISE_FIRE_FAST_FIXED_VCYCLES=1: fast mode keeps the fixed V-cycle count\n");
		}
	}
}

#endif
