//////////////////////////////////////////////////////////////////////
//
//  FireV2IntegrationGateTest.cpp - Phase 3 V2 integration gates
//  (Appendix A §7 Phase 3; docs/MULTI_SIMULATION_MOLECULAR_INTERACTION.md
//  "Phase 3 plan (2026-12-14)"), scaffolding by Lane E.
//
//  Every gate needs the integrated CPU V2 path (Lane A's source authority,
//  Lane B's radiation and bed, Lane C's D = 11 transport).  Until then each
//  gate reports SKIP, never PASS: a gate runs only when
//  FireSolverManifoldV2Available() is true AND no V2 entry point still
//  answers "not implemented yet"; a gate whose body is not wired yet then
//  FAILS ("not wired"), so integration cannot leave one silently green.
//
//  Gates (the independent references are computed here, now):
//   1. 1-cell open-domain isobaric control volume to 250 K: the exact
//      saturated equilibrium (T_eq, Y_H2O,eq, V_eq/V0) from mole balance.
//   2. Closed reflective and periodic 3D First/Second Law (8^3).
//   3. Moving-plume 360 K flue-gas hail condensation (commuting identity,
//      no FCT failure 64u/128u): the flue gas's dew point.
//   4. Condense-advect-reevaporate 3D small grid (|Delta E| < 1e-12 of the
//      binary64 ledger, to 5000 K).
//   5. 16^3 fuel-free wet bed, and mixed pyrolysis + wet char.
//   6. 64^3 (RISE_TEST_EXTENDED=1 only): 32 steps, the working-set
//      certificate and the 1x steam-expansion ledger.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "../src/Library/Simulation/Fire/FireRunV2.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Fire/FireSixFluxRadiationV2.h"
#include "../src/Library/Utilities/FireProductionSourceV2.h"
#include "../src/Library/Utilities/FireSimulationRecords.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

using namespace RISE;
using namespace RISE::FireRun;

namespace
{
	enum class Outcome { Pass, Fail, Skip };
	int passed=0,failed=0,skipped=0;

	// Why V2 cannot run yet ("" when every V2 entry point is integrated).
	std::string V2Unavailable()
	{
		std::string reasons;
		if(!Simulation::FireSolverManifoldV2Available())reasons+="FireSolverManifoldV2Available() is false";
		std::string error;
		FireSim::FireSourceAuthorityV2Result authority;
		FireSim::BuildCanonicalSourceAuthorityV2(RISE::FireProductionFrozenMethaneSourceRequest(),
			FireSim::FireSourceAuthorityV2Inputs(),authority,&error);
		if(error.find("not implemented yet")!=std::string::npos)reasons+=(reasons.empty()?"":"; ")+error;
		error.clear();
		FireSim::FireSixFluxRadiationV2Result radiation;
		FireSim::SolveFireSixFluxRadiationV2(FireSim::FireSixFluxRadiationV2Input(),radiation,&error);
		if(error.find("not implemented yet")!=std::string::npos)reasons+=(reasons.empty()?"":"; ")+error;
		error.clear();
		FireRunV2TransportStepRequest step;FireRunV2TransportStepResult result;
		FireManifoldDescriptor v2;v2.version=FireManifoldVersion::V2;step.manifold=&v2;
		FireRunV2TransportStep(step,result,&error);
		if(error.find("not integrated yet")!=std::string::npos)reasons+=(reasons.empty()?"":"; ")+error;
		return reasons;
	}

	void Report(const char* gate,const Outcome outcome,const std::string& detail)
	{
		switch(outcome){
		case Outcome::Pass:++passed;std::printf("PASS: %s\n",gate);break;
		case Outcome::Fail:++failed;std::printf("FAIL: %s: %s\n",gate,detail.c_str());break;
		case Outcome::Skip:++skipped;std::printf("SKIP: %s: %s\n",gate,detail.c_str());break;
		}
	}

	// A gate: its independent reference (always computed) and its V2 run (only when V2 runs).
	void Gate(const char* name,const std::string& unavailable,const std::function<bool(std::string&)>& reference,
		const std::function<Outcome(std::string&)>& run)
	{
		std::string detail;
		if(!reference(detail)){Report(name,Outcome::Fail,"reference: "+detail);return;}
		if(!unavailable.empty()){Report(name,Outcome::Skip,"V2 unavailable ("+unavailable+"); reference: "+detail);return;}
		std::string runDetail;
		const Outcome outcome=run(runDetail);
		Report(name,outcome,runDetail);
	}

	Outcome NotWired(std::string& detail)
	{
		detail="the V2 path is available but this gate's run is not wired yet (Phase 3a integration)";
		return Outcome::Fail;
	}

	// 1. Isobaric CV: saturated humid air at T0 cooled at p0 to T1 = 250 K.  Mole balance:
	// dry moles n_d fixed; vapour at saturation x_s = p_sat(T1)/p0, n_v1 = n_d x_s/(1 - x_s);
	// the rest condenses.  V1/V0 = (n_d + n_v1) T1 / ((n_d + n_v0) T0).
	bool IsobaricReference(std::string& detail)
	{
		const FireSimulationMethaneRecord& fuel=FireSimulationMethaneRecord::PhysicalMethaneV2();
		const double t0=300.0,t1=250.0,p0=fuel.ThermodynamicPressurePa();
		double ps0=0.0,ps1=0.0;
		// The run's one saturation curve: the record's (LiquidWaterSaturationPressurePaV2).
		if(!FireSim::LiquidWaterSaturationPressurePaV2(fuel,t0,ps0,&detail)||
			!FireSim::LiquidWaterSaturationPressurePaV2(fuel,t1,ps1,&detail))
			return false;
		const double x0=ps0/p0,x1=ps1/p0;
		const double dryMoles=1.0-x0,vapourMoles0=x0,vapourMoles1=dryMoles*x1/(1.0-x1);
		const double condensedFraction=(vapourMoles0-vapourMoles1)/vapourMoles0;
		const double volumeRatio=(dryMoles+vapourMoles1)*t1/((dryMoles+vapourMoles0)*t0);
		char text[256];
		std::snprintf(text,sizeof(text),"x_H2O 300 K %.6g -> 250 K %.6g, condensed %.6g of the vapour, V_eq/V0 %.9g",
			x0,x1,condensedFraction,volumeRatio);
		detail=text;
		return x1>0.0&&x1<x0&&condensedFraction>0.9&&volumeRatio<t1/t0;
	}

	// 3. The 360 K flue gas: stoichiometric methane products in air (CO2 + 2 H2O + 7.52 N2),
	// dew point where p_sat(T_dew) = x_H2O p0, found by bisection.
	bool FlueGasReference(std::string& detail)
	{
		const FireSimulationMethaneRecord& fuel=FireSimulationMethaneRecord::PhysicalMethaneV2();
		const double xH2O=2.0/(1.0+2.0+7.52),p0=fuel.ThermodynamicPressurePa();
		double lo=250.0,hi=373.0;
		for(int i=0;i<100;++i){const double mid=0.5*(lo+hi);double p=0.0;
			if(!FireSim::LiquidWaterSaturationPressurePaV2(fuel,mid,p,&detail))return false;
			(p<xH2O*p0?lo:hi)=mid;}
		char text[160];
		std::snprintf(text,sizeof(text),"stoichiometric methane flue gas x_H2O %.6g, dew point %.4f K (the 360 K plume is "
			"above it; hail and mixing with ambient cross it)",xH2O,lo);
		detail=text;
		return lo>320.0&&lo<340.0;
	}

	bool NoReference(std::string& detail){detail="the run's own ledgers";return true;}
}

int main()
{
	const char* extended=std::getenv("RISE_TEST_EXTENDED");
	const bool extendedTier=extended&&std::string(extended)=="1";
	const std::string unavailable=V2Unavailable();
	std::printf("FireV2IntegrationGateTest: %s\n",unavailable.empty()?"V2 is available":
		("V2 is unavailable: "+unavailable).c_str());
	Gate("isobaric open-domain 1-cell CV to 250 K",unavailable,IsobaricReference,NotWired);
	Gate("closed reflective 3D First/Second Law (8^3)",unavailable,NoReference,NotWired);
	Gate("periodic thin/transparent 3D First/Second Law (8^3)",unavailable,NoReference,NotWired);
	Gate("moving-plume 360 K flue-gas hail (commuting identity, no failure 64u/128u)",unavailable,FlueGasReference,NotWired);
	Gate("condense-advect-reevaporate 3D small grid (|dE| < 1e-12 binary64 ledger, to 5000 K)",unavailable,NoReference,NotWired);
	Gate("16^3 fuel-free wet bed",unavailable,NoReference,NotWired);
	Gate("16^3 mixed pyrolysis + wet char",unavailable,NoReference,NotWired);
	if(extendedTier)
		Gate("64^3 wet bed, 32 steps: working-set certificate and 1x steam-expansion ledger",unavailable,NoReference,NotWired);
	else Report("64^3 wet bed, 32 steps",Outcome::Skip,"extended tier only (RISE_TEST_EXTENDED=1)");
	std::printf("FireV2IntegrationGateTest: %d passed, %d skipped, %d failed\n",passed,skipped,failed);
	return failed?1:0;
}
