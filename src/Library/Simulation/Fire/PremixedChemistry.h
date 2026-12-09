//////////////////////////////////////////////////////////////////////
//
//  PremixedChemistry.h - 7-species, non-negative-order 4-step reduced
//  kinetics (CH4 / C3H8 + H2), exact 7-species NASA CEA equilibrium
//  oracle, 0D constant-HP reactor, 1D planar premixed flame solver
//  (conservative total enthalpy + mole-fraction Hirschfelder-Curtiss
//  diffusion + fixed-stage RKC2), and 1D counterflow CO/H2 diffusion
//  flame solver for RISE fire.premixed.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_PREMIXED_CHEMISTRY_H
#define RISE_PREMIXED_CHEMISTRY_H

#include "../../Utilities/PremixedChemistryRecords.h"

#include <string>
#include <vector>

namespace RISE
{
	//! Smooth log-Gaussian phi-correction function applied strictly to fuel Steps 1 & 2
	//! inside premixed fronts (tapered smoothly to 1.0 outside [clampLo, clampHi]
	//! and weighted by Takeno premixed weight w_premixed in 3D).
	//!
	//! f(phi) = exp( clamp( wLo * wHi * sum_m amp_m * exp(-((phi - center_m)/width_m)^2), -10, 8 ) )
	struct PremixedPhiCorrection
	{
		static constexpr unsigned int kNumTerms = 5u;
		double amp[kNumTerms]   = { 0.0, 0.0, 0.0, 0.0, 0.0 };
		double center[kNumTerms]= { 0.70, 1.05, 1.35, 1.65, 2.15 };
		double width[kNumTerms] = { 0.25, 0.22, 0.22, 0.28, 0.45 };
		double clampLo          = 0.50;
		double clampHi          = 3.20;
		double clampTaper       = 0.40;

		double Evaluate( double phiLocal ) const;
	};

	//! Calibrated 4-step non-negative-order kinetic parameters (SI units: kmol, m, s, K, J/kmol).
	//! All reaction orders satisfy n >= 0 (no negative orders anywhere).
	//! Step 1: FUEL + (nC/2) O2 -> nC CO + (nH/2) H2                (irreversible)
	//! Step 2: FUEL + nC H2O    -> nC CO + (nC + nH/2) H2           (irreversible)
	//! Step 3: H2 + 0.5 O2 <-> H2O   r3 = kf3*(C_H2*C_O2 - C_H2O*sqrt(hypot(C_O2,1e-18))/Kc3)
	//! Step 4: CO + H2O <-> CO2 + H2 r4 = kf4*(C_CO*C_H2O - C_CO2*C_H2/Kc4)
	struct PremixedKineticsParams
	{
		PremixedFuelKind fuel = PremixedFuelKind::Methane;
		const char* recordId  = "premixed_ch4_4s_rise_v1";

		// Step 1 (partial fuel oxidation): A1 [ (kmol/m^3)^(1 - nFuel1 - nO2_1) / s ], Ea1 [J/kmol]
		double A1     = 0.0;
		double beta1  = 0.0;
		double Ea1    = 0.0;
		double nFuel1 = 0.5;
		double nO2_1  = 1.25;

		// Step 2 (steam reforming): A2 [ (kmol/m^3)^(1 - nFuel2 - nH2O_2) / s ], Ea2 [J/kmol]
		double A2      = 0.0;
		double beta2   = 0.0;
		double Ea2     = 0.0;
		double nFuel2  = 1.0;
		double nH2O_2  = 1.0;

		// Step 3 (reversible H2 oxidation, integer forward order C_H2^1 * C_O2^1):
		// A3 [ m^3 / (kmol * s) ], Ea3 [J/kmol]
		double A3    = 0.0;
		double beta3 = 0.0;
		double Ea3   = 0.0;

		// Step 4 (reversible water-gas shift, integer orders 1,1,1,1):
		// A4 [ m^3 / (kmol * s) ], Ea4 [J/kmol]
		double A4    = 0.0;
		double beta4 = 0.0;
		double Ea4   = 0.0;

		PremixedPhiCorrection f1;
		PremixedPhiCorrection f2;

		//! Default in-house calibrated preview_only parameter sets.
		static PremixedKineticsParams DefaultFor( PremixedFuelKind fuel );
	};

	//! Stoichiometric matrix nu[4][7] for the 4 reactions over the 7 gas species.
	struct PremixedStoichiometry
	{
		double nu[4][PremixedStateIndex::kCount];
		static PremixedStoichiometry ForFuel( PremixedFuelKind fuel );
	};

	//! Result of the exact 7-species-restricted NASA CEA constant-HP equilibrium solver.
	struct PremixedEquilibriumResult
	{
		bool converged = false;
		double temperatureK = 0.0;
		double Y[PremixedStateIndex::kCount] = { 0.0 };
		double C_kmolPerM3[PremixedStateIndex::kCount] = { 0.0 };
		double maxResidual = 0.0;
	};

	//! Result of the 0D constant-HP adiabatic reactor run.
	struct PremixedZeroDResult
	{
		bool converged = false;
		double finalTimeS = 0.0;
		unsigned int steps = 0u;
		double temperatureK = 0.0;
		double Y[PremixedStateIndex::kCount] = { 0.0 };
		double C_kmolPerM3[PremixedStateIndex::kCount] = { 0.0 };
		double maxElementRelError = 0.0;
		double enthalpyRelError = 0.0;
		double maxMassSumError = 0.0;
	};

	//! Configuration and result for 1D planar premixed flame solver.
	struct PremixedOneDConfig
	{
		double phi = 1.0;
		double unburntTempK = PremixedConstants::kReferenceTempK;
		double pressurePa = PremixedConstants::kStandardPressurePa;
		double domainLengthM = 0.030;
		unsigned int numCells = 600u;
		double dtS = 10e-6;
		unsigned int rkcStages = 5u;
		unsigned int chemSubsteps = 4u;
		unsigned int maxSteps = 12000u;
		double thickeningF0 = 1.0;
		bool enableRadiation = false;
		bool useFP32Rates = false;
		double targetFlamePositionFrac = 0.45;
	};

	struct PremixedOneDResult
	{
		bool converged = false;
		double laminarFlameSpeedMPerS = 0.0;
		double thermalThicknessM = 0.0;
		double burntTempK = 0.0;
		double peakTempK = 0.0;
		double maxElementRelError = 0.0;
		double maxMassSumError = 0.0;
		double maxEnthalpyRelError = 0.0;
		unsigned int stepsExecuted = 0u;
		std::vector<double> xM;
		std::vector<double> temperatureK;
		std::vector<double> heatReleaseWPerM3;
	};

	//! Configuration and result for 1D counterflow CO/H2 diffusion flame (Gate P0.4).
	struct PremixedCounterflowConfig
	{
		double phiRichFeed = 1.8;
		double strainRateNominal1PerS = 50.0;
		double widthM = 0.020;
		unsigned int numCells = 200u;
		double unburntAirTempK = PremixedConstants::kReferenceTempK;
		double pressurePa = PremixedConstants::kStandardPressurePa;
		double dtS = 20e-6;
		unsigned int rkcStages = 5u;
		unsigned int chemSubsteps = 4u;
		unsigned int maxSteps = 15000u;
	};

	struct PremixedCounterflowResult
	{
		bool converged = false;
		bool extinguished = false;
		double richInletTempK = 0.0;
		double peakTempK = 0.0;
		double integratedHrrWPerM2 = 0.0;
		double maxElementRelError = 0.0;
		unsigned int stepsExecuted = 0u;
	};

	class PremixedChemistry
	{
	public:
		//! Evaluate the 4 molar reaction rates r[0..3] [kmol/(m^3 * s)] and optional
		//! analytical 4x7 Jacobian dr_dC[4][7] in fp64 (useFP32Reg=false) or fp32-regularized
		//! mode (useFP32Reg=true, exercising exact Metal fp32 Step 1-2 thresholds and
		//! FTZ-safe Step 3 hypot(C_O2, 1e-18f)).
		static void EvaluateRates(
			const PremixedKineticsParams& params,
			const double C_kmolPerM3[PremixedStateIndex::kCount],
			double temperatureK,
			double phiLocal,
			double wPremixed,
			bool useFP32Reg,
			double outRates[4],
			double (*outDrDC)[PremixedStateIndex::kCount] = nullptr );

		//! Advance one cell at constant specific enthalpy h and constant pressure p0
		//! by dt using fixedSubsteps of 4x4 extent-space Rosenbrock-2 / implicit Euler.
		//! Preserves exact elemental mass (C, H, O, N) and positivity.
		static void AdvanceCellChemistryConstantHP(
			const PremixedKineticsParams& params,
			double Y[PremixedStateIndex::kCount],
			double& temperatureK,
			double specificEnthalpyJPerKg,
			double pressurePa,
			double dtS,
			unsigned int fixedSubsteps,
			double wPremixed,
			double thickeningF,
			bool useFP32Reg );

		//! Exact 7-species-restricted NASA CEA constant-HP equilibrium oracle.
		static PremixedEquilibriumResult SolveRestrictedEquilibriumHP(
			PremixedFuelKind fuel,
			const double YInit[PremixedStateIndex::kCount],
			double initTempK,
			double pressurePa = PremixedConstants::kStandardPressurePa );

		//! 0D constant-HP adiabatic reactor integrated from a 50%-reacted hot seed
		//! at exact specific total enthalpy h(phi, T_u) until steady state
		//! (|dT/dt| < 1e-2 K/s and max_k |dY_k/dt| < 1e-7 1/s).
		static PremixedZeroDResult RunZeroDReactorHP(
			const PremixedKineticsParams& params,
			double phi,
			double unburntTempK = PremixedConstants::kReferenceTempK,
			double pressurePa = PremixedConstants::kStandardPressurePa,
			bool useFP32Rates = false );

		//! 1D planar premixed flame solver (conservative total enthalpy H = rho*h,
		//! mole-fraction Hirschfelder-Curtiss diffusive fluxes with exact sum j_k = 0,
		//! fixed-stage RKC2 diffusion, fixed-substep 4x4 extent chemistry).
		static PremixedOneDResult SolveOneDPlanarFlame(
			const PremixedKineticsParams& params,
			const PremixedOneDConfig& cfg );

		//! 1D non-premixed CO/H2 counterflow diffusion flame (Gate P0.4):
		//! rich equilibrium inner-cone products opposed against 300 K dry 21/79 air.
		static PremixedCounterflowResult SolveOneDCounterflowDiffusion(
			const PremixedKineticsParams& params,
			const PremixedCounterflowConfig& cfg );

		//! Two-temperature optically thin HITEMP CO2/H2O radiative heat loss [W/m^3]
		//! (returns 0 for T <= max(T_inf, 300 K), matching FireSimulationGasOpacityRecord).
		static double EvaluateOpticallyThinGasRadiationWPerM3(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double temperatureK,
			double ambientTempK,
			double pressurePa );
	};
}

#endif // RISE_PREMIXED_CHEMISTRY_H
