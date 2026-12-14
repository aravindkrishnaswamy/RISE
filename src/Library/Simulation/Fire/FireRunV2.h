//////////////////////////////////////////////////////////////////////
//
//  FireRunV2.h - Phase 3 V2 run integration interface (fire-private)
//
//  Interface skeleton (Phase 3a, Lane 0) for Lane E: the V2 manifold
//  path selection and the V2 checkpoint slot and state (Appendix A
//  §2.2.3 carries, §4.4.2 bed).  Checkpoint codec versions 14
//  (condensable organics) and 15 (Phase 2 wet companion and char bed) are
//  already taken, so V2 runs write version 16; V1 runs keep writing 13..15
//  exactly as before.  Until Lane E fills them, the codec functions fail
//  closed and the path selection refuses V2.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_RUN_V2_H
#define RISE_SIMULATION_FIRE_RUN_V2_H

#include "FireRunCheckpoint.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireRun
	{
		//! Lane E (checkpoint v2): the codec version a V2 run writes (14 and 15 are taken).
		constexpr std::uint64_t FireRunCheckpointV2Version=16u;

		//! Lane E (§2.2.3, §4.2.2, §4.4.2): V2 state a checkpoint must carry beside the
		//! V1 prefix: the 11-component tuple, the staggered interphase carries, the
		//! radiation sync carry and the V2 bed.
		struct FireRunV2CheckpointState
		{
			std::vector<double> conservativeV2;                  // [11][cells], component-major
			std::vector<double> interphaseMassCarryKGPerM3;      // per cell, <= 0
			std::vector<double> interphaseEnthalpyCarryJPerM3;   // per cell
			std::array<std::vector<double>,3> interphaseMomentumCarryKGPerM2S; // MAC faces x, y, z
			std::vector<double> radSyncCarryJPerM3;              // per cell
			FireSim::FireCharBedState bedState;                  // V2 bed (hasBottomBed)

			bool Active() const { return !conservativeV2.empty(); }
		};

		//! Lane E (checkpoint v2): the V2 section of a version-16 checkpoint payload.
		bool WriteFireRunV2CheckpointState(CheckpointWriter& writer,
			const FireRunV2CheckpointState& state);
		bool ReadFireRunV2CheckpointState(CheckpointReader& reader,
			FireRunV2CheckpointState& state);

		//! Lane E (§2.2.3): the step path a run takes.
		enum class FireRunManifoldPath : std::uint8_t
		{
			V1=1u,      // the byte-frozen 9-component path (Metal or CPU)
			V2CPU=2u    // the 11-component CPU path (Phase 3a; Metal V2 is Phase 3b)
		};

		//! Lane E (§2.2.3): selects the path from the configured manifold and backend.
		//! V1 is always selectable; V2 needs the CPU backend and is refused until the
		//! V2 path is integrated (FireSolverManifoldV2Available).
		bool SelectFireRunManifoldPath(bool manifoldV2,bool cpuBackend,
			FireRunManifoldPath& path,std::string* error=nullptr);
	}
}

#endif
