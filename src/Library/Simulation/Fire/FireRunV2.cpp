//////////////////////////////////////////////////////////////////////
//
//  FireRunV2.cpp - see FireRunV2.h
//
//  Phase 3a skeleton: the codec fails closed and V2 is refused until
//  Lane E integrates the V2 path.  No V1 path calls these functions.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireRunV2.h"

namespace RISE
{
	namespace FireRun
	{
		bool WriteFireRunV2CheckpointState(CheckpointWriter&,const FireRunV2CheckpointState&)
		{
			return false;   // Lane E: not implemented yet (Phase 3a)
		}

		bool ReadFireRunV2CheckpointState(CheckpointReader&,FireRunV2CheckpointState& state)
		{
			state=FireRunV2CheckpointState();
			return false;   // Lane E: not implemented yet (Phase 3a)
		}

		bool SelectFireRunManifoldPath(const bool manifoldV2,const bool cpuBackend,
			FireRunManifoldPath& path,std::string* error)
		{
			path=FireRunManifoldPath::V1;
			if(!manifoldV2)return true;
			if(error)*error=cpuBackend ?
				"the V2 manifold path is not available yet (Phase 3a integration, Lane E)" :
				"the V2 manifold needs backend cpu until Phase 3b";
			return false;
		}
	}
}
