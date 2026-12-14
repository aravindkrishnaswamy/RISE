//////////////////////////////////////////////////////////////////////
//
//  FireSixFluxRadiationV2.cpp - see FireSixFluxRadiationV2.h
//
//  Phase 3a skeleton: every entry point fails closed until Lane B
//  implements it.  No V1 path calls these functions.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireSixFluxRadiationV2.h"

#include <limits>

namespace RISE
{
	namespace FireSim
	{
		double FireSixFluxPsi0(double)
		{
			return std::numeric_limits<double>::quiet_NaN();
		}

		double FireSixFluxPsi1(double)
		{
			return std::numeric_limits<double>::quiet_NaN();
		}

		bool SolveFireSixFluxRadiationV2(
			const FireSixFluxRadiationV2Input&,FireSixFluxRadiationV2Result& result,
			std::string* error )
		{
			result=FireSixFluxRadiationV2Result();
			if(error)*error="SolveFireSixFluxRadiationV2 is not implemented yet (Phase 3a, Lane B)";
			return false;
		}
	}
}
