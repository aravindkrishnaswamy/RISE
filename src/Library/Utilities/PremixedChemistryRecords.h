//////////////////////////////////////////////////////////////////////
//
//  PremixedChemistryRecords.h - Pinned NASA-9 (full 9-coeff with b1, b2)
//  thermochemistry and Cantera gri30.yaml molecular transport + binary
//  diffusion into N2 for the RISE premixed gas burner solver
//  (fire.premixed).
//
//  Standalone from FireSimulationRecords.{h,cpp} so all existing
//  fire.methane v5 records, CBOR digests, and caches remain bit-for-bit
//  untouched.
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_PREMIXED_CHEMISTRY_RECORDS_H
#define RISE_PREMIXED_CHEMISTRY_RECORDS_H

#include <array>
#include <cstddef>
#include <string>

namespace RISE
{
	//! All 9 pinned NASA-9 thermochemistry species in PremixedChemistryRecordData.inc.
	enum class PremixedSpeciesId : unsigned int
	{
		CH4  = 0u,
		C3H8 = 1u,
		O2   = 2u,
		N2   = 3u,
		CO2  = 4u,
		H2O  = 5u,
		CO   = 6u,
		H2   = 7u,
		O    = 8u,
		Count = 9u
	};

	//! Supported premixed hydrocarbon fuels (indexed identically in the 7-species gas state).
	enum class PremixedFuelKind : unsigned int
	{
		Methane = 0u,
		Propane = 1u
	};

	//! Active 7-species transported gas state indices:
	//! [0: FUEL, 1: O2, 2: N2, 3: CO2, 4: H2O, 5: CO, 6: H2].
	struct PremixedStateIndex
	{
		static constexpr unsigned int kFuel = 0u;
		static constexpr unsigned int kO2   = 1u;
		static constexpr unsigned int kN2   = 2u;
		static constexpr unsigned int kCO2  = 3u;
		static constexpr unsigned int kH2O  = 4u;
		static constexpr unsigned int kCO   = 5u;
		static constexpr unsigned int kH2   = 6u;
		static constexpr unsigned int kCount = 7u;
	};

	//! Exact physical constants (SI, CODATA / NASA CEA consistent).
	struct PremixedConstants
	{
		static constexpr double kUniversalGasConstantJPerKmolK = 8314.46261815324;
		static constexpr double kStandardPressurePa            = 101325.0;
		static constexpr double kReferenceTempK                = 300.0;
		static constexpr double kAirO2MoleFraction             = 0.21;
		static constexpr double kAirN2MoleFraction             = 0.79;
	};

	//! Pinned provenance hashes and thermodynamic / transport evaluators for fire.premixed.
	class PremixedChemistryRecords
	{
	public:
		//! Map active 7-species index [0..6] to PremixedSpeciesId.
		static PremixedSpeciesId SpeciesForSlot( PremixedFuelKind fuel, unsigned int slot );

		//! Fuel stoichiometry: C_nC H_nH.
		static unsigned int FuelCarbonAtoms( PremixedFuelKind fuel );
		static unsigned int FuelHydrogenAtoms( PremixedFuelKind fuel );
		static double StoichiometricO2MolesPerMoleFuel( PremixedFuelKind fuel );
		static double StoichiometricMassRatioAirToFuel( PremixedFuelKind fuel );
		static double StoichiometricMixtureFraction( PremixedFuelKind fuel );
		static const char* FuelName( PremixedFuelKind fuel );

		//! Species molecular weight [kg/kmol] and 298.15 K formation enthalpy [J/kmol].
		static double MolecularWeightKgPerKmol( PremixedSpeciesId sp );
		static double FormationEnthalpyJPerKmol298( PremixedSpeciesId sp );

		//! Full 9-coefficient NASA-9 thermochemistry at temperature T [K] (clamped to [200, 6000] K):
		//! - MolarCpJPerKmolK:   c_p(T)  [J / (kmol * K)]
		//! - MolarEnthalpyJPerKmol: h(T) [J / kmol] (total enthalpy including h_f^0 via b1)
		//! - MolarEntropyJPerKmolK: s^0(T) [J / (kmol * K)] at p^0 = 1 bar (100000 Pa, NASA-9 standard)
		//! - MolarGibbsJPerKmol: g^0(T) = h(T) - T * s^0(T) [J / kmol] at p^0 = 1 bar
		static double MolarCpJPerKmolK( PremixedSpeciesId sp, double temperatureK );
		static double MolarEnthalpyJPerKmol( PremixedSpeciesId sp, double temperatureK );
		static double MolarEntropyJPerKmolK( PremixedSpeciesId sp, double temperatureK );
		static double MolarGibbsJPerKmol( PremixedSpeciesId sp, double temperatureK );

		//! Mass-specific wrappers [J/(kg*K)] and [J/kg].
		static double SpecificCpJPerKgK( PremixedSpeciesId sp, double temperatureK );
		static double SpecificTotalEnthalpyJPerKg( PremixedSpeciesId sp, double temperatureK );

		//! Exact concentration-based equilibrium constants from NASA-9 Delta G^0(T)
		//! (accounting for p^0 = 100000 Pa NASA-9 standard state):
		//! - EquilibriumKcStep3: H2 + 0.5 O2 <-> H2O  [ (kmol/m^3)^(-0.5) ]
		//! - EquilibriumKcStep4: CO + H2O <-> CO2 + H2 [ dimensionless ]
		//! - EquilibriumKcOAtom: 0.5 O2 <-> O          [ (kmol/m^3)^(+0.5) ]
		static double EquilibriumKcStep3( double temperatureK );
		static double EquilibriumKcStep4( double temperatureK );
		static double EquilibriumKcOAtom( double temperatureK );

		//! Mixture thermodynamic helpers for the 7-species state Y[0..6].
		static double MixtureMeanMolecularWeightKgPerKmol(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount] );

		static void MassToMoleFractions(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double X[PremixedStateIndex::kCount],
			double& meanWKgPerKmol );

		static void MoleToMassFractions(
			PremixedFuelKind fuel,
			const double X[PremixedStateIndex::kCount],
			double Y[PremixedStateIndex::kCount] );

		static double IdealGasDensityKgPerM3(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double temperatureK,
			double pressurePa = PremixedConstants::kStandardPressurePa );

		static double MixtureCpJPerKgK(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double temperatureK );

		static double MixtureTotalEnthalpyJPerKg(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double temperatureK );

		//! Invert total specific enthalpy h [J/kg] -> T [K] via bracketed Newton-Raphson.
		//! Returns false only if h is non-finite or outside [200 K, 6000 K].
		static bool InvertTotalEnthalpyToTemperatureK(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double targetEnthalpyJPerKg,
			double initialGuessK,
			double& outTemperatureK );

		//! Molecular transport from pinned Cantera gri30.yaml tables (300..3000 K, 25 K knots):
		static double SpeciesViscosityPaS( PremixedSpeciesId sp, double temperatureK );
		static double SpeciesConductivityWMK( PremixedSpeciesId sp, double temperatureK );
		static double SpeciesBinaryDiffN2M2S(
			PremixedSpeciesId sp,
			double temperatureK,
			double pressurePa = PremixedConstants::kStandardPressurePa );

		//! Wilke mixture viscosity [Pa*s] and Mathur/Mason-Saxena mixture conductivity [W/(m*K)].
		static void MixtureTransport(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double temperatureK,
			double pressurePa,
			double& outViscosityPaS,
			double& outConductivityWMK,
			double outBinaryDiffN2M2S[PremixedStateIndex::kCount] );

		//! Build dry 21/79 molar air + fuel mass fractions at equivalence ratio phi.
		static void BuildFuelAirMassFractions(
			PremixedFuelKind fuel,
			double phi,
			double outY[PremixedStateIndex::kCount] );

		//! Elemental mass fractions [C, H, O, N] of a 7-species state Y.
		static void ComputeElementMassFractions(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount],
			double outCHON[4] );

		//! Bilger elemental mixture fraction Z and local equivalence ratio phi_local.
		static double BilgerMixtureFraction(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount] );

		static double LocalEquivalenceRatioFromBilger(
			PremixedFuelKind fuel,
			const double Y[PremixedStateIndex::kCount] );

		//! Provenance digests (pinned SHA-256 strings).
		static const char* ThermoInpSha256();
		static const char* Gri30YamlSha256();
		static const char* PremixedSourcePullSha256();
	};
}

#endif // RISE_PREMIXED_CHEMISTRY_RECORDS_H
