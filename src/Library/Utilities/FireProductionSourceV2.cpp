//////////////////////////////////////////////////////////////////////
//
//  FireProductionSourceV2.cpp - see FireProductionSourceV2.h
//
//  Phase 3a skeleton: every entry point fails closed until Lane A
//  implements it.  No V1 path calls these functions.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireProductionSourceV2.h"

namespace RISE
{
	namespace FireSim
	{
		namespace
		{
			bool NotImplemented(std::string* error,const char* what)
			{
				if(error)*error=std::string(what)+" is not implemented yet (Phase 3a, Lane A)";
				return false;
			}
		}

		bool ValidateAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord&,const FireManifoldDescriptor&,
			const double*,std::size_t,FireStateProducerPrecision,std::string* error )
		{
			return NotImplemented(error,"ValidateAcceptedConservativeStateV2");
		}

		bool InvertAcceptedConservativeStateV2(
			const FireSimulationMethaneRecord&,const double*,std::size_t,double,double,
			FireStateProducerPrecision,double&,double&,std::string* error )
		{
			return NotImplemented(error,"InvertAcceptedConservativeStateV2");
		}

		bool SaturationAdjustmentV2(
			const FireSimulationMethaneRecord&,const FireSaturationAdjustmentInputV2&,
			FireSaturationAdjustmentResultV2&,std::string* error )
		{
			return NotImplemented(error,"SaturationAdjustmentV2");
		}

		bool ValidateFrozenMethaneSourcePacketLedgerV2(
			const FireSimulationMethaneRecord&,const double*,std::size_t,
			const MethaneSourcePacketV2&,FireStateProducerPrecision,std::string* error )
		{
			return NotImplemented(error,"ValidateFrozenMethaneSourcePacketLedgerV2");
		}

		bool BuildCanonicalSourceAuthorityV2(
			const FireProductionFrozenMethaneSourceRequest&,const FireSourceAuthorityV2Inputs&,
			FireSourceAuthorityV2Result& result,std::string* error )
		{
			result=FireSourceAuthorityV2Result();
			return NotImplemented(error,"BuildCanonicalSourceAuthorityV2");
		}
	}
}
