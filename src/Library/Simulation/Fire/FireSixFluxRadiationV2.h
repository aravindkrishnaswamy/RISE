//////////////////////////////////////////////////////////////////////
//
//  FireSixFluxRadiationV2.h - Phase 3 V2 monotone 6-flux radiation
//  interface (Appendix A §4.2.2)
//
//  Interface skeleton (Phase 3a, Lane 0) for Lane B: the deterministic
//  3-stage block Gauss-Seidel sub-solution sweep with explicit
//  spray_rad_emit, the conservative final sweep, the bed co-iteration and
//  the spray-sync clamp.  A pure function over frozen per-cell inputs; the
//  V1 soot six-flux in FireProductionSourceKernel.h is unchanged.  Until
//  Lane B fills it, every function fails closed with a "not implemented"
//  error (the escape functions return NaN).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_SIX_FLUX_RADIATION_V2_H
#define RISE_SIMULATION_FIRE_SIX_FLUX_RADIATION_V2_H

#include "FireCharBedV2.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireSim
	{
		//! Lane B (§4.2.2): Taylor-guarded cell escape moments psi_0(tau), psi_1(tau).
		double FireSixFluxPsi0(double opticalThickness);
		double FireSixFluxPsi1(double opticalThickness);

		//! Lane B (§4.2.2): per-side column closure.
		enum class FireSixFluxBoundaryV2 : std::uint8_t
		{
			Open=0u,       // transparent to the ambient at ambientTemperatureK
			Wall=1u,       // F_in = (1 - eps_w) F_out + eps_w (2/3) sigma T_w^4
			Periodic=2u    // Delta_per = -expm1(-tau_col)
		};

		//! Lane B (§4.2.2): the frozen inputs of one substep's sweep, cell-major
		//! (z*ny+y)*nx+x.  `cellEnthalpy` evaluates H_s,c(T) at the cell's frozen
		//! composition (Lane A supplies it from the V2 record).
		struct FireSixFluxRadiationV2Input
		{
			std::array<std::size_t,3> dims{{0u,0u,0u}};
			double cellWidthM=0.0;
			double timeStepS=0.0;
			double ambientTemperatureK=0.0;
			double acceptedTemperatureMinK=0.0, acceptedTemperatureMaxK=0.0;
			std::array<FireSixFluxBoundaryV2,6> boundary{{FireSixFluxBoundaryV2::Open,
				FireSixFluxBoundaryV2::Open,FireSixFluxBoundaryV2::Open,FireSixFluxBoundaryV2::Open,
				FireSixFluxBoundaryV2::Open,FireSixFluxBoundaryV2::Open}};
			std::array<double,6> wallEmissivity{{0.0,0.0,0.0,0.0,0.0,0.0}};
			std::array<double,6> wallTemperatureK{{0.0,0.0,0.0,0.0,0.0,0.0}};
			const std::vector<double>* eulerAbsorptionPerM=nullptr;     // kappa*_Euler,c (HITEMP + soot)
			const std::vector<double>* sprayAbsorptionPerM=nullptr;     // kappa*_spray,c
			const std::vector<double>* sprayRadEmitWPerM3=nullptr;      // e^real_spray,c (spray_rad_emit)
			const std::vector<double>* sprayRadNetRateWPerM3=nullptr;   // served spray_rad_net_rate
			const std::vector<double>* startTemperatureK=nullptr;       // T*_c
			const std::vector<double>* startSensibleEnthalpyJPerM3=nullptr; // H*_s,c
			std::function<bool(std::size_t cell,double temperatureK,double& enthalpyJPerM3)> cellEnthalpy;
			//! The -z floor bed co-iterated at the same T_bed (null: no bed).
			const FireCharBedV2StepInput* bed=nullptr;
			unsigned int maximumSweeps=64u;                             // M_max
			unsigned int workerCount=1u;
		};

		//! Lane B (§4.2.2): the conservative (M+1) sweep's publication.
		struct FireSixFluxRadiationV2Result
		{
			std::vector<double> radiationEnthalpyDeltaJPerM3;  // Delta H_s,rad per cell
			std::vector<double> incidentRadiationWPerM2;       // G_c^real (radiation_G)
			std::vector<double> spraySyncRateWPerM3;           // delta q_spray-sync^eff
			std::vector<double> spraySyncClipWPerM3;           // delta q - delta q^eff (carry / veto)
			std::vector<FireCharBedV2ColumnResult> bedColumns; // at T_bed^{m+1}; empty without a bed
			unsigned int sweeps=0u;                            // M
			bool retryableRejection=false;                     // stiffness or cone breach: halve trialStep
			bool couplingVeto=false;                           // a clipped spray-sync rate (policy implicit)
		};

		//! Lane B (§4.2.2): the monotone sub-solution 6-flux solve.
		bool SolveFireSixFluxRadiationV2(
			const FireSixFluxRadiationV2Input& input,
			FireSixFluxRadiationV2Result& result,
			std::string* error=nullptr );
	}
}

#endif
