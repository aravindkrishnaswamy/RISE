//////////////////////////////////////////////////////////////////////
//
//  FireCharBedV2.cpp - see FireCharBedV2.h
//
//  Phase 3a skeleton: every entry point fails closed until Lane B
//  implements it.  No V1 path calls these functions.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "FireCharBedV2.h"

namespace RISE
{
	namespace FireSim
	{
		namespace
		{
			bool NotImplemented(std::string* error,const char* what)
			{
				if(error)*error=std::string(what)+" is not implemented yet (Phase 3a, Lane B)";
				return false;
			}
		}

		bool SolveFireCharBedV2Column(
			const FireCharBedV2StepInput&,std::size_t,const FireBedRadiationClosureV2&,
			FireCharBedV2ColumnResult&,std::string* error )
		{
			return NotImplemented(error,"SolveFireCharBedV2Column");
		}

		bool FireCharBedV2InjectionDensityKGPerM3(
			double,double,double,double,double,double,double,double&,std::string* error )
		{
			return NotImplemented(error,"FireCharBedV2InjectionDensityKGPerM3");
		}

		bool ClampFireCharBedV2HostCooling(
			const std::vector<double>&,const std::vector<double>&,double,double,
			std::vector<FireCharBedV2ColumnResult>&,std::vector<double>&,std::string* error )
		{
			return NotImplemented(error,"ClampFireCharBedV2HostCooling");
		}

		bool PackFireCharBedV2Faces(
			const std::vector<FireCharBedV2ColumnResult>&,std::vector<FireCharBedV2Face>&,
			std::string* error )
		{
			return NotImplemented(error,"PackFireCharBedV2Faces");
		}
	}
}
