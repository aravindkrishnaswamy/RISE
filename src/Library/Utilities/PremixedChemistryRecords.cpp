//////////////////////////////////////////////////////////////////////
//
//  PremixedChemistryRecords.cpp - Pinned NASA-9 thermochemistry and
//  Cantera gri30.yaml molecular transport + binary diffusion into N2
//  for the RISE premixed gas burner solver (fire.premixed).
//
//  Compiled with strict IEEE floating point (-fno-fast-math -ffp-contract=off).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "PremixedChemistryRecords.h"

#include <algorithm>
#include <cmath>

namespace RISE
{
	namespace
	{
#include "PremixedChemistryRecordData.inc"

		// NASA-9 reference pressure is 1 bar = 100000 Pa (McBride, Zehe & Gordon, NASA/TP-2002-211556).
		static constexpr double kNasa9StandardPressurePa = 100000.0;
		static constexpr double kMinTempK = 200.0;
		static constexpr double kMaxTempK = 6000.0;

		static inline unsigned int SpeciesIdx( PremixedSpeciesId sp )
		{
			const unsigned int idx = static_cast<unsigned int>( sp );
			return idx < 9u ? idx : 3u;
		}

		static inline unsigned int GasSpeciesIdx( PremixedSpeciesId sp )
		{
			const unsigned int idx = static_cast<unsigned int>( sp );
			return idx < 8u ? idx : 3u;
		}

		static inline const RawPremixedNasa9Segment& SelectNasa9Segment(
			const RawPremixedSpeciesThermo& entry,
			double& clampedT )
		{
			const double lo = entry.segments[0].tMinK;
			const double hi = entry.segments[entry.segmentCount - 1u].tMaxK;
			if( clampedT < lo ) clampedT = lo;
			if( clampedT > hi ) clampedT = hi;
			for( unsigned int s = 0u; s < entry.segmentCount; ++s ) {
				if( clampedT <= entry.segments[s].tMaxK || s + 1u == entry.segmentCount ) {
					return entry.segments[s];
				}
			}
			return entry.segments[entry.segmentCount - 1u];
		}

		// Piecewise cubic Hermite (Catmull-Rom / monotone PCHIP) interpolation on uniform 25 K grid.
		static double EvalUniformTransportTable(
			const double (&table)[kPremixedTransportKnots],
			double temperatureK )
		{
			if( temperatureK <= kPremixedTransportTMinK ) {
				return table[0];
			}
			if( temperatureK >= kPremixedTransportTMaxK ) {
				return table[kPremixedTransportKnots - 1u];
			}
			const double u = ( temperatureK - kPremixedTransportTMinK ) / kPremixedTransportDTStepK;
			const unsigned int i = static_cast<unsigned int>( u );
			if( i + 1u >= kPremixedTransportKnots ) {
				return table[kPremixedTransportKnots - 1u];
			}
			const double t = u - static_cast<double>( i );

			const double y0 = table[i];
			const double y1 = table[i + 1u];
			const double d_mid = y1 - y0;

			// Fritsch-Carlson monotone Hermite slopes at endpoints i and i+1
			auto slopeAt = [&]( unsigned int k ) -> double {
				if( k == 0u ) {
					return table[1] - table[0];
				}
				if( k + 1u >= kPremixedTransportKnots ) {
					return table[kPremixedTransportKnots - 1u] - table[kPremixedTransportKnots - 2u];
				}
				const double dm = table[k] - table[k - 1u];
				const double dp = table[k + 1u] - table[k];
				if( dm * dp <= 0.0 ) {
					return 0.0;
				}
				return 2.0 * dm * dp / ( dm + dp );
			};

			const double m0 = slopeAt( i );
			const double m1 = slopeAt( i + 1u );
			const double t2 = t * t;
			const double t3 = t2 * t;
			const double h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
			const double h10 = t3 - 2.0 * t2 + t;
			const double h01 = -2.0 * t3 + 3.0 * t2;
			const double h11 = t3 - t2;
			const double val = h00 * y0 + h10 * m0 + h01 * y1 + h11 * m1;
			(void)d_mid;
			return val > 0.0 ? val : std::min( y0, y1 );
		}

		// Elemental atom counts (C, H, O, N) per PremixedSpeciesId [0..8]
		static constexpr double kSpeciesAtoms[9][4] = {
			{ 1.0, 4.0, 0.0, 0.0 }, // CH4
			{ 3.0, 8.0, 0.0, 0.0 }, // C3H8
			{ 0.0, 0.0, 2.0, 0.0 }, // O2
			{ 0.0, 0.0, 0.0, 2.0 }, // N2
			{ 1.0, 0.0, 2.0, 0.0 }, // CO2
			{ 0.0, 2.0, 1.0, 0.0 }, // H2O
			{ 1.0, 0.0, 1.0, 0.0 }, // CO
			{ 0.0, 2.0, 0.0, 0.0 }, // H2
			{ 0.0, 0.0, 1.0, 0.0 }  // O
		};

		// Exact atomic weights derived consistently from the pinned NASA CEA molecular weights
		// so that sum_e (element_mass_fraction_e) == 1.0 identically for every species.
		static inline void AtomicWeights( double outW[4] )
		{
			const double wO = 0.5 * kRawPremixedThermo[static_cast<unsigned int>(PremixedSpeciesId::O2)].molecularWeightKgPerKmol;
			const double wN = 0.5 * kRawPremixedThermo[static_cast<unsigned int>(PremixedSpeciesId::N2)].molecularWeightKgPerKmol;
			const double wH = 0.5 * kRawPremixedThermo[static_cast<unsigned int>(PremixedSpeciesId::H2)].molecularWeightKgPerKmol;
			const double wC = kRawPremixedThermo[static_cast<unsigned int>(PremixedSpeciesId::CO2)].molecularWeightKgPerKmol - 2.0 * wO;
			outW[0] = wC;
			outW[1] = wH;
			outW[2] = wO;
			outW[3] = wN;
		}
	}

	PremixedSpeciesId PremixedChemistryRecords::SpeciesForSlot(
		PremixedFuelKind fuel,
		unsigned int slot )
	{
		switch( slot ) {
			case PremixedStateIndex::kFuel:
				return fuel == PremixedFuelKind::Methane ? PremixedSpeciesId::CH4 : PremixedSpeciesId::C3H8;
			case PremixedStateIndex::kO2:  return PremixedSpeciesId::O2;
			case PremixedStateIndex::kN2:  return PremixedSpeciesId::N2;
			case PremixedStateIndex::kCO2: return PremixedSpeciesId::CO2;
			case PremixedStateIndex::kH2O: return PremixedSpeciesId::H2O;
			case PremixedStateIndex::kCO:  return PremixedSpeciesId::CO;
			case PremixedStateIndex::kH2:  return PremixedSpeciesId::H2;
			default:                       return PremixedSpeciesId::N2;
		}
	}

	unsigned int PremixedChemistryRecords::FuelCarbonAtoms( PremixedFuelKind fuel )
	{
		return fuel == PremixedFuelKind::Methane ? 1u : 3u;
	}

	unsigned int PremixedChemistryRecords::FuelHydrogenAtoms( PremixedFuelKind fuel )
	{
		return fuel == PremixedFuelKind::Methane ? 4u : 8u;
	}

	double PremixedChemistryRecords::StoichiometricO2MolesPerMoleFuel( PremixedFuelKind fuel )
	{
		return fuel == PremixedFuelKind::Methane ? 2.0 : 5.0;
	}

	double PremixedChemistryRecords::StoichiometricMassRatioAirToFuel( PremixedFuelKind fuel )
	{
		const double nuO2 = StoichiometricO2MolesPerMoleFuel( fuel );
		const double nuN2 = nuO2 * ( PremixedConstants::kAirN2MoleFraction / PremixedConstants::kAirO2MoleFraction );
		const double wFuel = MolecularWeightKgPerKmol( SpeciesForSlot( fuel, PremixedStateIndex::kFuel ) );
		const double wO2 = MolecularWeightKgPerKmol( PremixedSpeciesId::O2 );
		const double wN2 = MolecularWeightKgPerKmol( PremixedSpeciesId::N2 );
		return ( nuO2 * wO2 + nuN2 * wN2 ) / wFuel;
	}

	double PremixedChemistryRecords::StoichiometricMixtureFraction( PremixedFuelKind fuel )
	{
		const double s = StoichiometricMassRatioAirToFuel( fuel );
		return 1.0 / ( 1.0 + s );
	}

	const char* PremixedChemistryRecords::FuelName( PremixedFuelKind fuel )
	{
		return fuel == PremixedFuelKind::Methane ? "methane" : "propane";
	}

	double PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId sp )
	{
		return kRawPremixedThermo[SpeciesIdx( sp )].molecularWeightKgPerKmol;
	}

	double PremixedChemistryRecords::FormationEnthalpyJPerKmol298( PremixedSpeciesId sp )
	{
		return kRawPremixedThermo[SpeciesIdx( sp )].formationEnthalpyJPerKmol298;
	}

	double PremixedChemistryRecords::MolarCpJPerKmolK( PremixedSpeciesId sp, double temperatureK )
	{
		const RawPremixedSpeciesThermo& entry = kRawPremixedThermo[SpeciesIdx( sp )];
		double T = temperatureK;
		const RawPremixedNasa9Segment& seg = SelectNasa9Segment( entry, T );
		const double invT = 1.0 / T;
		const double invT2 = invT * invT;
		const double T2 = T * T;
		const double T3 = T2 * T;
		const double T4 = T2 * T2;
		const double cpOverR =
			seg.a[0] * invT2 +
			seg.a[1] * invT +
			seg.a[2] +
			seg.a[3] * T +
			seg.a[4] * T2 +
			seg.a[5] * T3 +
			seg.a[6] * T4;
		return cpOverR * PremixedConstants::kUniversalGasConstantJPerKmolK;
	}

	double PremixedChemistryRecords::MolarEnthalpyJPerKmol( PremixedSpeciesId sp, double temperatureK )
	{
		const RawPremixedSpeciesThermo& entry = kRawPremixedThermo[SpeciesIdx( sp )];
		double T = temperatureK;
		const RawPremixedNasa9Segment& seg = SelectNasa9Segment( entry, T );
		const double invT = 1.0 / T;
		const double invT2 = invT * invT;
		const double lnT = std::log( T );
		const double T2 = T * T;
		const double T3 = T2 * T;
		const double T4 = T2 * T2;
		const double hOverRT =
			-seg.a[0] * invT2 +
			 seg.a[1] * lnT * invT +
			 seg.a[2] +
			 seg.a[3] * ( 0.5 * T ) +
			 seg.a[4] * ( T2 / 3.0 ) +
			 seg.a[5] * ( 0.25 * T3 ) +
			 seg.a[6] * ( 0.2 * T4 ) +
			 seg.a[7] * invT;
		return hOverRT * PremixedConstants::kUniversalGasConstantJPerKmolK * T;
	}

	double PremixedChemistryRecords::MolarEntropyJPerKmolK( PremixedSpeciesId sp, double temperatureK )
	{
		const RawPremixedSpeciesThermo& entry = kRawPremixedThermo[SpeciesIdx( sp )];
		double T = temperatureK;
		const RawPremixedNasa9Segment& seg = SelectNasa9Segment( entry, T );
		const double invT = 1.0 / T;
		const double invT2 = invT * invT;
		const double lnT = std::log( T );
		const double T2 = T * T;
		const double T3 = T2 * T;
		const double T4 = T2 * T2;
		const double sOverR =
			-0.5 * seg.a[0] * invT2 -
			 seg.a[1] * invT +
			 seg.a[2] * lnT +
			 seg.a[3] * T +
			 0.5 * seg.a[4] * T2 +
			 ( seg.a[5] / 3.0 ) * T3 +
			 0.25 * seg.a[6] * T4 +
			 seg.a[8];
		return sOverR * PremixedConstants::kUniversalGasConstantJPerKmolK;
	}

	double PremixedChemistryRecords::MolarGibbsJPerKmol( PremixedSpeciesId sp, double temperatureK )
	{
		return MolarEnthalpyJPerKmol( sp, temperatureK ) - temperatureK * MolarEntropyJPerKmolK( sp, temperatureK );
	}

	double PremixedChemistryRecords::SpecificCpJPerKgK( PremixedSpeciesId sp, double temperatureK )
	{
		return MolarCpJPerKmolK( sp, temperatureK ) / MolecularWeightKgPerKmol( sp );
	}

	double PremixedChemistryRecords::SpecificTotalEnthalpyJPerKg( PremixedSpeciesId sp, double temperatureK )
	{
		return MolarEnthalpyJPerKmol( sp, temperatureK ) / MolecularWeightKgPerKmol( sp );
	}

	double PremixedChemistryRecords::EquilibriumKcStep3( double temperatureK )
	{
		// H2 + 0.5 O2 <-> H2O  (Delta nu = 1 - 1.5 = -0.5)
		// K_p = exp(-Delta G^0 / (R T)),  K_c = K_p * (p^0 / (R T))^(-Delta nu) = K_p * (R T / p^0)^(+0.5)
		const double T = std::max( kMinTempK, std::min( kMaxTempK, temperatureK ) );
		const double dG = MolarGibbsJPerKmol( PremixedSpeciesId::H2O, T )
			- MolarGibbsJPerKmol( PremixedSpeciesId::H2, T )
			- 0.5 * MolarGibbsJPerKmol( PremixedSpeciesId::O2, T );
		const double RT = PremixedConstants::kUniversalGasConstantJPerKmolK * T;
		const double lnKp = std::max( -300.0, std::min( 300.0, -dG / RT ) );
		// Note: concentrations in kmol/m^3, so p^0 / (R_u * T) has units kmol/m^3!
		// K_c = K_p * (p^0 / (R_u * T))^(Delta nu) = K_p * (R_u * T / p^0)^(+0.5)
		return std::exp( lnKp ) * std::sqrt( RT / kNasa9StandardPressurePa );
	}

	double PremixedChemistryRecords::EquilibriumKcStep4( double temperatureK )
	{
		// CO + H2O <-> CO2 + H2  (Delta nu = 0, so K_c == K_p dimensionless)
		const double T = std::max( kMinTempK, std::min( kMaxTempK, temperatureK ) );
		const double dG = MolarGibbsJPerKmol( PremixedSpeciesId::CO2, T )
			+ MolarGibbsJPerKmol( PremixedSpeciesId::H2, T )
			- MolarGibbsJPerKmol( PremixedSpeciesId::CO, T )
			- MolarGibbsJPerKmol( PremixedSpeciesId::H2O, T );
		const double RT = PremixedConstants::kUniversalGasConstantJPerKmolK * T;
		const double lnKp = std::max( -300.0, std::min( 300.0, -dG / RT ) );
		return std::exp( lnKp );
	}

	double PremixedChemistryRecords::EquilibriumKcOAtom( double temperatureK )
	{
		// 0.5 O2 <-> O  (Delta nu = +0.5)
		// K_c = [O] / sqrt([O2]) = K_p * (p^0 / (R_u * T))^(+0.5)  [ (kmol/m^3)^(+0.5) ]
		const double T = std::max( kMinTempK, std::min( kMaxTempK, temperatureK ) );
		const double dG = MolarGibbsJPerKmol( PremixedSpeciesId::O, T )
			- 0.5 * MolarGibbsJPerKmol( PremixedSpeciesId::O2, T );
		const double RT = PremixedConstants::kUniversalGasConstantJPerKmolK * T;
		const double lnKp = std::max( -300.0, std::min( 300.0, -dG / RT ) );
		return std::exp( lnKp ) * std::sqrt( kNasa9StandardPressurePa / RT );
	}

	double PremixedChemistryRecords::MixtureMeanMolecularWeightKgPerKmol(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount] )
	{
		double sumYOverW = 0.0;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			const double w = MolecularWeightKgPerKmol( SpeciesForSlot( fuel, k ) );
			sumYOverW += Y[k] / w;
		}
		return sumYOverW > 0.0 ? ( 1.0 / sumYOverW ) : MolecularWeightKgPerKmol( PremixedSpeciesId::N2 );
	}

	void PremixedChemistryRecords::MassToMoleFractions(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double X[PremixedStateIndex::kCount],
		double& meanWKgPerKmol )
	{
		double invW = 0.0;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			invW += Y[k] / MolecularWeightKgPerKmol( SpeciesForSlot( fuel, k ) );
		}
		meanWKgPerKmol = invW > 0.0 ? ( 1.0 / invW ) : MolecularWeightKgPerKmol( PremixedSpeciesId::N2 );
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			X[k] = ( Y[k] / MolecularWeightKgPerKmol( SpeciesForSlot( fuel, k ) ) ) * meanWKgPerKmol;
		}
	}

	void PremixedChemistryRecords::MoleToMassFractions(
		PremixedFuelKind fuel,
		const double X[PremixedStateIndex::kCount],
		double Y[PremixedStateIndex::kCount] )
	{
		double meanW = 0.0;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			meanW += X[k] * MolecularWeightKgPerKmol( SpeciesForSlot( fuel, k ) );
		}
		const double invMeanW = meanW > 0.0 ? ( 1.0 / meanW ) : 0.0;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			Y[k] = X[k] * MolecularWeightKgPerKmol( SpeciesForSlot( fuel, k ) ) * invMeanW;
		}
	}

	double PremixedChemistryRecords::IdealGasDensityKgPerM3(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double temperatureK,
		double pressurePa )
	{
		const double meanW = MixtureMeanMolecularWeightKgPerKmol( fuel, Y );
		return ( pressurePa * meanW ) / ( PremixedConstants::kUniversalGasConstantJPerKmolK * temperatureK );
	}

	double PremixedChemistryRecords::MixtureCpJPerKgK(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double temperatureK )
	{
		double cp = 0.0;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			cp += Y[k] * SpecificCpJPerKgK( SpeciesForSlot( fuel, k ), temperatureK );
		}
		return cp;
	}

	double PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double temperatureK )
	{
		double h = 0.0;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			h += Y[k] * SpecificTotalEnthalpyJPerKg( SpeciesForSlot( fuel, k ), temperatureK );
		}
		return h;
	}

	bool PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double targetEnthalpyJPerKg,
		double initialGuessK,
		double& outTemperatureK )
	{
		if( !std::isfinite( targetEnthalpyJPerKg ) ) {
			return false;
		}
		const double hLo = MixtureTotalEnthalpyJPerKg( fuel, Y, kMinTempK );
		const double hHi = MixtureTotalEnthalpyJPerKg( fuel, Y, kMaxTempK );
		if( targetEnthalpyJPerKg <= hLo ) {
			outTemperatureK = kMinTempK;
			return targetEnthalpyJPerKg >= hLo - 1e-6 * std::fabs( hLo ) - 1.0;
		}
		if( targetEnthalpyJPerKg >= hHi ) {
			outTemperatureK = kMaxTempK;
			return targetEnthalpyJPerKg <= hHi + 1e-6 * std::fabs( hHi ) + 1.0;
		}

		double lo = kMinTempK;
		double hi = kMaxTempK;
		double T = std::isfinite( initialGuessK )
			? std::max( lo + 1.0, std::min( hi - 1.0, initialGuessK ) )
			: 1000.0;

		for( int iter = 0; iter < 50; ++iter ) {
			const double h = MixtureTotalEnthalpyJPerKg( fuel, Y, T );
			const double err = h - targetEnthalpyJPerKg;
			if( err < 0.0 ) {
				lo = T;
			} else {
				hi = T;
			}
			const double cp = MixtureCpJPerKgK( fuel, Y, T );
			if( std::fabs( err ) <= 1e-14 * std::max( 1.0, std::max( std::fabs( targetEnthalpyJPerKg ), cp * T ) ) ) {
				outTemperatureK = T;
				return true;
			}
			double nextT = ( cp > 0.0 ) ? ( T - err / cp ) : 0.5 * ( lo + hi );
			if( !( nextT > lo && nextT < hi ) ) {
				nextT = 0.5 * ( lo + hi );
			}
			if( std::fabs( nextT - T ) <= 1e-14 * std::max( 1.0, T ) ) {
				outTemperatureK = nextT;
				return true;
			}
			T = nextT;
		}
		outTemperatureK = 0.5 * ( lo + hi );
		return true;
	}

	double PremixedChemistryRecords::SpeciesViscosityPaS( PremixedSpeciesId sp, double temperatureK )
	{
		return EvalUniformTransportTable( kRawPremixedViscosityPaS[GasSpeciesIdx( sp )], temperatureK );
	}

	double PremixedChemistryRecords::SpeciesConductivityWMK( PremixedSpeciesId sp, double temperatureK )
	{
		return EvalUniformTransportTable( kRawPremixedConductivityWMK[GasSpeciesIdx( sp )], temperatureK );
	}

	double PremixedChemistryRecords::SpeciesBinaryDiffN2M2S(
		PremixedSpeciesId sp,
		double temperatureK,
		double pressurePa )
	{
		const double dRef = EvalUniformTransportTable( kRawPremixedBinaryDiffN2M2S[GasSpeciesIdx( sp )], temperatureK );
		return dRef * ( kPremixedDiffusionRefPressurePa / pressurePa );
	}

	void PremixedChemistryRecords::MixtureTransport(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double temperatureK,
		double pressurePa,
		double& outViscosityPaS,
		double& outConductivityWMK,
		double outBinaryDiffN2M2S[PremixedStateIndex::kCount] )
	{
		double X[PremixedStateIndex::kCount];
		double meanW = 0.0;
		MassToMoleFractions( fuel, Y, X, meanW );

		double mu[PremixedStateIndex::kCount];
		double cond[PremixedStateIndex::kCount];
		double W[PremixedStateIndex::kCount];
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			const PremixedSpeciesId sp = SpeciesForSlot( fuel, k );
			mu[k] = SpeciesViscosityPaS( sp, temperatureK );
			cond[k] = SpeciesConductivityWMK( sp, temperatureK );
			W[k] = MolecularWeightKgPerKmol( sp );
			outBinaryDiffN2M2S[k] = SpeciesBinaryDiffN2M2S( sp, temperatureK, pressurePa );
		}

		// Wilke mixing rule for viscosity
		double muMix = 0.0;
		for( unsigned int i = 0u; i < PremixedStateIndex::kCount; ++i ) {
			if( X[i] <= 0.0 ) continue;
			double denom = 0.0;
			for( unsigned int j = 0u; j < PremixedStateIndex::kCount; ++j ) {
				if( X[j] <= 0.0 ) continue;
				if( i == j ) {
					denom += X[j];
				} else {
					const double wr = W[i] / W[j];
					const double term = 1.0 + std::sqrt( mu[i] / mu[j] ) * std::pow( W[j] / W[i], 0.25 );
					const double phi_ij = ( term * term ) / std::sqrt( 8.0 * ( 1.0 + wr ) );
					denom += X[j] * phi_ij;
				}
			}
			if( denom > 0.0 ) {
				muMix += ( X[i] * mu[i] ) / denom;
			}
		}

		// Mathur-Todon-Saxena mixing rule for thermal conductivity (Cantera mixture-averaged default)
		double sumXk = 0.0;
		double sumXOverK = 0.0;
		for( unsigned int i = 0u; i < PremixedStateIndex::kCount; ++i ) {
			if( X[i] <= 0.0 ) continue;
			sumXk += X[i] * cond[i];
			sumXOverK += X[i] / cond[i];
		}
		const double kMix = ( sumXOverK > 0.0 ) ? 0.5 * ( sumXk + 1.0 / sumXOverK ) : cond[PremixedStateIndex::kN2];

		outViscosityPaS = muMix;
		outConductivityWMK = kMix;
	}

	void PremixedChemistryRecords::BuildFuelAirMassFractions(
		PremixedFuelKind fuel,
		double phi,
		double outY[PremixedStateIndex::kCount] )
	{
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			outY[k] = 0.0;
		}
		const double nuO2 = StoichiometricO2MolesPerMoleFuel( fuel );
		const double nFuel = std::max( 0.0, phi );
		const double nO2 = nuO2;
		const double nN2 = nuO2 * ( PremixedConstants::kAirN2MoleFraction / PremixedConstants::kAirO2MoleFraction );
		const double nTot = nFuel + nO2 + nN2;
		double X[PremixedStateIndex::kCount] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
		X[PremixedStateIndex::kFuel] = nFuel / nTot;
		X[PremixedStateIndex::kO2]   = nO2 / nTot;
		X[PremixedStateIndex::kN2]   = nN2 / nTot;
		MoleToMassFractions( fuel, X, outY );
	}

	void PremixedChemistryRecords::ComputeElementMassFractions(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double outCHON[4] )
	{
		double wAtom[4];
		AtomicWeights( wAtom );
		for( int e = 0; e < 4; ++e ) {
			outCHON[e] = 0.0;
		}
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			const PremixedSpeciesId sp = SpeciesForSlot( fuel, k );
			const unsigned int spIdx = SpeciesIdx( sp );
			const double wSp = MolecularWeightKgPerKmol( sp );
			const double molesPerKg = Y[k] / wSp;
			for( int e = 0; e < 4; ++e ) {
				outCHON[e] += molesPerKg * kSpeciesAtoms[spIdx][e] * wAtom[e];
			}
		}
	}

	double PremixedChemistryRecords::BilgerMixtureFraction(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount] )
	{
		double wAtom[4];
		AtomicWeights( wAtom );
		double eState[4], eAir[4], eFuel[4];
		ComputeElementMassFractions( fuel, Y, eState );

		double yAir[PremixedStateIndex::kCount] = { 0.0 };
		BuildFuelAirMassFractions( fuel, 0.0, yAir );
		ComputeElementMassFractions( fuel, yAir, eAir );

		double yFuel[PremixedStateIndex::kCount] = { 0.0 };
		yFuel[PremixedStateIndex::kFuel] = 1.0;
		ComputeElementMassFractions( fuel, yFuel, eFuel );

		auto beta = [&]( const double el[4] ) -> double {
			return 2.0 * ( el[0] / wAtom[0] ) + 0.5 * ( el[1] / wAtom[1] ) - ( el[2] / wAtom[2] );
		};
		const double bAir = beta( eAir );
		const double bFuel = beta( eFuel );
		const double denom = bFuel - bAir;
		if( std::fabs( denom ) <= 1e-30 ) {
			return 0.0;
		}
		const double Z = ( beta( eState ) - bAir ) / denom;
		return std::max( 0.0, std::min( 1.0, Z ) );
	}

	double PremixedChemistryRecords::LocalEquivalenceRatioFromBilger(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount] )
	{
		const double Z = BilgerMixtureFraction( fuel, Y );
		const double Zst = StoichiometricMixtureFraction( fuel );
		if( Z <= 0.0 ) return 0.0;
		if( Z >= 0.999 ) return 1000.0;
		return ( Z / ( 1.0 - Z ) ) / ( Zst / ( 1.0 - Zst ) );
	}

	const char* PremixedChemistryRecords::ThermoInpSha256()
	{
		return kPremixedThermoInpSha256;
	}

	const char* PremixedChemistryRecords::Gri30YamlSha256()
	{
		return kPremixedGri30YamlSha256;
	}

	const char* PremixedChemistryRecords::PremixedSourcePullSha256()
	{
		return kPremixedSourcePullSha256;
	}
}
