//////////////////////////////////////////////////////////////////////
//
//  FireCondensableStream.h - Stage W2 companion condensable-organics
//  vapor (q_cv) and condensed-aerosol (c_condensed) transport and
//  Clausius-Clapeyron phase-transfer module (preview_only).
//
//  Implements the FIRE_SMOKE_DESIGN.md section 3.4 saturation and
//  mixing-limited phase-transfer equations for the levoglucosan
//  (C6H10O5) wood-smoke condensable surrogate (Oja & Suuberg 1999
//  vapor-pressure curve, Kabo et al. 2015 enthalpy/Cp anchor) as a
//  strict-FP zero-regression companion to the 9-component core solver.
//
//  Active only when condensable_yield > 0 (fuel == "wood"); when
//  inactive, zero buffers are allocated and the 9-component methane,
//  propane, and Stage W1 wood paths are bit-for-bit untouched.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_SIMULATION_FIRE_CONDENSABLE_STREAM_H
#define RISE_SIMULATION_FIRE_CONDENSABLE_STREAM_H

#include "../../Utilities/FireRunConfig.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace RISE
{
	namespace FireSim
	{
		//! Pinned preview_only thermophysical & saturation constants for the
		//! wood-smoke condensable organic surrogate (levoglucosan, C6H10O5).
		struct FireCondensableSurrogateSpec
		{
			const char* id;
			const char* formula;
			double molarMassKGPerKMol;            //!< W_cv [kg/kmol]
			double carbonMassFraction;            //!< w_C in C6H10O5
			double hydrogenMassFraction;          //!< w_H in C6H10O5
			double oxygenMassFraction;            //!< w_O in C6H10O5
			double stoichiometricOxygenKGPerKG;   //!< s_cv [kg O2 / kg cv]
			double heatOfCombustionVaporJPerKG;   //!< Delta h_cv [J/kg] reference metadata (Kabo 2015 gas + CEA CO2/H2O; unused by one-way preview step)
			double tSatRefK;                      //!< T_sat,ref [K] (Oja & Suuberg 1999 crystal II, 386-405 K fit)
			double pSatRefPa;                     //!< p_sat,ref [Pa] at T_sat,ref = exp(31.19 - 12066/400)
			double latentHeatJPerKG;              //!< L_cv [J/kg] (Delta H_sub / W_cv)
			double cpJPerKGK;                     //!< preview_only reference metadata (Kabo 2015 ThermoML 370 K value; archived Cp extends to 384 K; unused by one-way preview step)
			double referencePressurePa;           //!< p_0 = 101325 Pa
			double universalGasConstantJPerKMolK; //!< R = 8314.46261815324 J/(kmol*K)
			double maxAllowedYieldKGPerKGFuel;    //!< upper bound on y_cond [kg/kg fuel]

			static const FireCondensableSurrogateSpec& LevoglucosanPreviewV1();
		};

		//! Boundary classification matching FireProductionProjectionBoundaryKind.
		enum FireCondensableBoundaryKind : unsigned int
		{
			FireCondensableBoundaryAdiabaticWall = 0u,
			FireCondensableBoundaryPressureOpen = 1u
		};

		//! Conservative companion state for condensable organic vapor q_cv
		//! (kg/m^3) and condensed organic aerosol c_condensed (kg/m^3),
		//! x-fast cell-major (z*ny+y)*nx+x.
		struct FireCondensableFieldState
		{
			std::array<std::size_t,3> dimensions = {{0u, 0u, 0u}};
			double cellWidthM = 0.0;
			double yieldKGPerKGFuel = 0.0;
			std::vector<double> vaporKGPerM3;
			std::vector<double> condensedKGPerM3;
			double cumulativeProducedKG = 0.0;
			double cumulativeOutflowVaporKG = 0.0;
			double cumulativeOutflowCondensedKG = 0.0;
			double cumulativeNetCondensedKG = 0.0;
			double lastConservationResidualRel = 0.0;

			bool Active() const { return yieldKGPerKGFuel > 0.0 && !vaporKGPerM3.empty(); }
			std::size_t CellCount() const { return dimensions[0] * dimensions[1] * dimensions[2]; }

			void Reset(const std::array<std::size_t,3>& dims, double dxM, double yield);
			void Clear();

			double TotalVaporMassKG() const;
			double TotalCondensedMassKG() const;
			double TotalInventoryMassKG() const { return TotalVaporMassKG() + TotalCondensedMassKG(); }
			double ConservationRelativeError() const;
		};

		//! Evaluates the §3.4 Clausius-Clapeyron saturation mole fraction x_sat(T) in [0, 1].
		double ComputeCondensableSaturationMoleFraction(
			double temperatureK,
			const FireCondensableSurrogateSpec& spec = FireCondensableSurrogateSpec::LevoglucosanPreviewV1());

		//! Evaluates the §3.4 saturation mass fraction Y_sat(T) for carrier molar mass W_c [kg/kmol].
		double ComputeCondensableSaturationMassFraction(
			double temperatureK,
			double carrierMolarMassKGPerKMol,
			const FireCondensableSurrogateSpec& spec = FireCondensableSurrogateSpec::LevoglucosanPreviewV1());

		//! Applies one §3.4 local mixing-limited condensation/evaporation step in a single cell.
		//! Preserves q_cv + c_condensed to IEEE-754 rounding, keeps both nonnegative,
		//! and reports transferredMassKGPerM3 (+ condensation, - evaporation) and
		//! latentHeatDeltaJPerM3 (+L_cv * deltaC for condensation, -L_cv * deltaC for evaporation).
		bool ApplyCondensablePhaseStepCell(
			double& qCvKGPerM3,
			double& cCondensedKGPerM3,
			double carrierGasDensityKGPerM3,
			double carrierMolarMassKGPerKMol,
			double temperatureK,
			double mixingTimeS,
			double dtS,
			const FireCondensableSurrogateSpec& spec,
			double& latentHeatDeltaJPerM3,
			double& transferredMassKGPerM3,
			std::string* error = nullptr);

		//! Per-step inputs supplied by FireRunDriver (identical on CPU and Metal backends).
		struct FireCondensableStepInput
		{
			std::array<std::size_t,3> dimensions = {{0u, 0u, 0u}};
			double cellWidthM = 0.0;
			std::array<FireCondensableBoundaryKind,6> boundary = {{
				FireCondensableBoundaryPressureOpen, FireCondensableBoundaryPressureOpen,
				FireCondensableBoundaryPressureOpen, FireCondensableBoundaryPressureOpen,
				FireCondensableBoundaryAdiabaticWall, FireCondensableBoundaryPressureOpen}};
			//! Optional bottom-vented enclosure skirt z-cell threshold (0 = disabled).
			std::size_t sideWallMinZ = 0u;
			//! Staggered MAC face velocities (m/s), x-fast:
			//! axis 0: (nx+1)*ny*nz, axis 1: nx*(ny+1)*nz, axis 2: nx*ny*(nz+1).
			std::array<const std::vector<double>*,3> faceVelocityMPerS = {{nullptr, nullptr, nullptr}};
			const std::vector<double>* diffusivityM2PerS = nullptr;          //!< D_mol + D_sgs per cell
			const std::vector<double>* mixingTimeS = nullptr;                //!< tau_mix per cell
			const std::vector<double>* carrierGasDensityKGPerM3 = nullptr;   //!< rho_g from 9-row state
			const std::vector<double>* carrierMolarMassKGPerKMol = nullptr;  //!< W_c from 9-row state
			const std::vector<double>* temperatureK = nullptr;               //!< accepted cell T [K]
			const std::vector<double>* reactedFuelKGPerM3 = nullptr;         //!< accepted delta m_F [kg/m^3]
			double dtS = 0.0;
			unsigned int workerCount = 1u;
		};

		//! Advances the companion condensable vapor and condensed-aerosol fields over one
		//! accepted solver timestep:
		//!   1. Production: q_cv += y_cond * reactedFuelKGPerM3
		//!   2. Positivity-preserving conservative finite-volume advection + diffusion
		//!      (subcycled MC-limited upwind with donor fallback + central diffusion)
		//!   3. Exact §3.4 Clausius-Clapeyron mixing-limited condensation/evaporation
		//!   4. Conservation ledger update
		bool AdvanceCondensableStreamStep(
			FireCondensableFieldState& state,
			const FireCondensableStepInput& input,
			const FireCondensableSurrogateSpec& spec = FireCondensableSurrogateSpec::LevoglucosanPreviewV1(),
			std::string* error = nullptr);

		//! Parses a RISE_FIRE_CONDENSABLE_YIELD value ("" / "off" / "0" -> 0.0).
		//! Returns false with error text if the value is malformed or outside [0, maxAllowedYield].
		bool ParseCondensableYieldString(
			const std::string& text,
			double& yieldKGPerKGFuel,
			std::string* error = nullptr);

		//! Reads the run's RISE_FIRE_CONDENSABLE_YIELD (FireRunSetting::CondensableYield).
		bool ReadCondensableYieldSetting(
			const FireRunConfig& config,
			double& yieldKGPerKGFuel,
			bool& explicitlySet,
			std::string* error = nullptr);

		//! Conservative upper bound on mid-IR thermal radiative power [W] emitted by the
		//! condensed-organic smoke field using Oxford ARIA (Sutherland & Khanna 1991,
		//! 2-19 um) optical constants: while the narrowband Rayleigh absorption spectrum
		//! reaches ~340 m^2/kg near 5.71 um, the Planck-mean mass absorption over 300-500 K
		//! is ~47-94 m^2/kg, so kappa_P,max = 250 m^2/kg (0.25 m^2/g) is a >2.5x conservative
		//! upper bound on Planck-mean emission. Used for diagnostic/documentation bounds only;
		//! predictive mode remains gated on `condensed_organics_ir_unclosed`.
		double EstimateCondensedOrganicsMidIRUpperBoundW(
			const FireCondensableFieldState& state,
			const std::vector<double>& temperatureK,
			double ambientTemperatureK = 300.0);
	}
}

#endif // RISE_SIMULATION_FIRE_CONDENSABLE_STREAM_H
