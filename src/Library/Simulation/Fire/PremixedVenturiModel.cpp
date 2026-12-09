//////////////////////////////////////////////////////////////////////
//
//  PremixedVenturiModel.cpp
//
//  Strict-FP implementation of the analytic domestic gas burner
//  orifice discharge + high-Re quadratic ejector momentum balance.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "PremixedVenturiModel.h"

#include <algorithm>
#include <cmath>

namespace RISE
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;
		constexpr double kRuJPerKmolK = 8314.462618;
		constexpr double kAirMolarMassKgPerKmol = 28.965;
		constexpr double kAirViscosityPaS = 1.85e-5; // dry air at 300 K

		// Lower heating values [J/kg] from NASA CEA 298.15 K formation enthalpies.
		constexpr double kLhvCh4JPerKg  = 50.009e6;
		constexpr double kLhvC3h8JPerKg = 46.357e6;

		// Stoichiometric volumetric air-to-fuel ratios (air = 21% O2 / 79% N2 by mole).
		// CH4 + 2 O2 -> 2 / 0.21 = 9.52381;  C3H8 + 5 O2 -> 5 / 0.21 = 23.80952.
		constexpr double kStoichVolAfCh4  = 2.0 / 0.21;
		constexpr double kStoichVolAfC3h8 = 5.0 / 0.21;

		// Rough laminar flame speed estimate [m/s] for advisory flashback/blowoff checks only.
		double AdvisorySlMPerS( const PremixedFuelKind fuel, const double phi )
		{
			const double sMax = ( fuel == PremixedFuelKind::Propane ) ? 0.42 : 0.39;
			const double phiPeak = 1.08;
			const double d = phi - phiPeak;
			const double width = ( d >= 0.0 ) ? 0.48 : 0.28;
			const double s = sMax * std::exp( -( d * d ) / ( 2.0 * width * width ) );
			return std::max( 0.02, s );
		}
	}

	PremixedVenturiInputs PremixedVenturiInputs::DomesticDefaults( const PremixedFuelKind fuelKind )
	{
		PremixedVenturiInputs in;
		in.fuel = fuelKind;
		if( fuelKind == PremixedFuelKind::Propane ) {
			// Standard domestic LPG manifold: 11" WC (2740 Pa), smaller 1.00 mm brass spud (~2.96 kW)
			in.supplyPressurePa = 2740.0;
			in.orificeDiameterMm = 1.00;
		} else {
			// Standard domestic natural gas manifold: 7" WC (1740 Pa), 1.40 mm brass spud (~3.01 kW)
			in.supplyPressurePa = 1740.0;
			in.orificeDiameterMm = 1.40;
		}
		in.valveThrottle = 1.0;
		in.dischargeCoeff = 0.82;
		in.mixingTubeDiameterMm = 14.0;
		in.airShutterOpenFraction = 0.70;
		in.totalPortAreaMm2 = 300.0; // 24 ports x 2.5 mm x 5.0 mm
		in.ambientTempK = 300.0;
		in.ambientPressurePa = 101325.0;
		in.headLossCoeff = 1.65;
		in.shutterLossCoeff = 1.20;
		return in;
	}

	PremixedVenturiOperatingPoint EvaluatePremixedVenturi( const PremixedVenturiInputs& in )
	{
		PremixedVenturiOperatingPoint out;
		if( !( in.supplyPressurePa > 0.0 ) || !( in.orificeDiameterMm > 0.0 ) ||
			!( in.dischargeCoeff > 0.0 ) || !( in.mixingTubeDiameterMm > 0.0 ) ||
			!( in.totalPortAreaMm2 > 0.0 ) || !( in.ambientTempK > 0.0 ) ||
			!( in.ambientPressurePa > 0.0 ) || !( in.valveThrottle > 0.0 ) ) {
			return out;
		}

		const double throttle = std::max( 0.05, std::min( 1.0, in.valveThrottle ) );
		const double shutter  = std::max( 0.15, std::min( 1.0, in.airShutterOpenFraction ) );

		const double fuelW = ( in.fuel == PremixedFuelKind::Propane )
			? PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::C3H8 )
			: PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::CH4 );
		const double lhv = ( in.fuel == PremixedFuelKind::Propane ) ? kLhvC3h8JPerKg : kLhvCh4JPerKg;
		const double afStoich = ( in.fuel == PremixedFuelKind::Propane ) ? kStoichVolAfC3h8 : kStoichVolAfCh4;

		const double rhoFuel = in.ambientPressurePa * fuelW / ( kRuJPerKmolK * in.ambientTempK );
		const double rhoAir  = in.ambientPressurePa * kAirMolarMassKgPerKmol / ( kRuJPerKmolK * in.ambientTempK );

		const double d0 = in.orificeDiameterMm * 1e-3;
		const double dm = in.mixingTubeDiameterMm * 1e-3;
		const double a0 = 0.25 * kPi * d0 * d0;
		const double am = 0.25 * kPi * dm * dm;
		const double ap = in.totalPortAreaMm2 * 1e-6;

		// 1. Open-physics incompressible orifice discharge
		const double dp = in.supplyPressurePa * throttle * throttle;
		const double qFuel = in.dischargeCoeff * a0 * std::sqrt( 2.0 * dp / rhoFuel );
		const double mFuel = rhoFuel * qFuel;
		const double powerKw = ( mFuel * lhv ) * 1e-3;

		// 2. High-Re quadratic ejector momentum balance (bisection on volumetric ratio Rv = Q_a / Q_f).
		//    Dividing the mixing-tube momentum balance by Q_f^2 yields:
		//      LHS = rho_f / A_0
		//      RHS(Rv) = (1 + Rv) * (rho_f + rho_a * Rv) * f_Re * [ 0.5*Am*K_head/Ap^2 + 0.5/Am ]
		//              + 0.5 * rho_a * Rv^2 * K_shutter / (shutter^2 * Am)
		//    which is strictly increasing in Rv and nearly invariant to Q_f across 4:1 turndown.
		const double lhs = rhoFuel / a0;
		const double geomHeadTerm = 0.5 * am * in.headLossCoeff / ( ap * ap ) + 0.5 / am;
		const double shutterTerm  = 0.5 * rhoAir * in.shutterLossCoeff / ( shutter * shutter * am );

		double lo = 0.0;
		double hi = 120.0;
		for( int iter = 0; iter < 80; ++iter ) {
			const double rv = 0.5 * ( lo + hi );
			const double rhoMix = ( rhoFuel + rhoAir * rv ) / ( 1.0 + rv );
			const double uMix = qFuel * ( 1.0 + rv ) / am;
			const double reMix = std::max( 100.0, rhoMix * uMix * dm / kAirViscosityPaS );
			const double fRe = 1.0 + 30.0 / reMix;
			const double rhs = ( 1.0 + rv ) * ( rhoFuel + rhoAir * rv ) * fRe * geomHeadTerm
			                 + ( rv * rv ) * shutterTerm;
			if( rhs < lhs ) lo = rv;
			else hi = rv;
		}
		const double rv = 0.5 * ( lo + hi );
		const double qAir = rv * qFuel;
		const double mAir = rhoAir * qAir;
		const double qTot = qFuel + qAir;
		const double rhoMix = ( mFuel + mAir ) / std::max( 1e-30, qTot );
		const double uMix = qTot / am;
		const double reMix = rhoMix * uMix * dm / kAirViscosityPaS;
		const double pa = rv / afStoich;
		const double phi = ( pa > 1e-6 ) ? ( 1.0 / pa ) : 100.0;
		const double uPort = qTot / ap;

		const double sL = AdvisorySlMPerS( in.fuel, phi );

		out.valid = true;
		out.fuelDensityKgPerM3 = rhoFuel;
		out.airDensityKgPerM3 = rhoAir;
		out.mixtureDensityKgPerM3 = rhoMix;
		out.effectiveDeltaPPa = dp;
		out.fuelVolumeFlowM3PerS = qFuel;
		out.airVolumeFlowM3PerS = qAir;
		out.fuelMassFlowKgPerS = mFuel;
		out.airMassFlowKgPerS = mAir;
		out.thermalPowerKw = powerKw;
		out.volumetricAirFuelRatio = rv;
		out.stoichVolumetricAirFuelRatio = afStoich;
		out.primaryAerationFraction = pa;
		out.phiPrimary = phi;
		out.portVelocityMPerS = uPort;
		out.mixingTubeReynolds = reMix;
		out.yellowTippingAdvisory = ( pa < 0.42 );
		out.flashbackRiskAdvisory = ( uPort < 1.2 * sL );
		out.blowoffRiskAdvisory   = ( uPort > 28.0 * sL );
		return out;
	}
}
