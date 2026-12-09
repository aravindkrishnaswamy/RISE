//////////////////////////////////////////////////////////////////////
//
//  PremixedVenturiModel.h
//
//  Analytic incompressible orifice discharge + high-Re quadratic
//  ejector momentum balance for self-aspirating domestic gas burner
//  Venturi / air-shutter assemblies (Stage P3).
//
//  Physics classification:
//    - Fuel mass flow / rated thermal power: open-physics orifice
//      discharge Q_f = C_d * A_0 * sqrt(2 * dp / rho_f) with fixed
//      sharp-edged brass spud discharge coefficient C_d = 0.82.
//    - Primary air entrainment ratio R_v = Q_a / Q_f: preview_only
//      high-Re ejector momentum balance (single fuel-independent head
//      loss K_head and shutter loss K_shutter) producing near-constant
//      aeration across 4:1 turndown and realistic 45-70% primary
//      aeration (phi_prim in [1.43, 2.22]) for both natural gas (CH4)
//      and LPG (C3H8).
//
//////////////////////////////////////////////////////////////////////

#ifndef PREMIXED_VENTURI_MODEL_H_
#define PREMIXED_VENTURI_MODEL_H_

#include "../../Utilities/PremixedChemistryRecords.h"

namespace RISE
{
	//! Authored parameters of a self-aspirating domestic gas burner Venturi injector.
	struct PremixedVenturiInputs
	{
		PremixedFuelKind fuel = PremixedFuelKind::Methane;

		//! Supply manifold gauge pressure [Pa].
		//! Typical domestic values: 1740 Pa (7" WC) for natural gas (CH4),
		//! 2740 Pa (11" WC) for LPG (C3H8).
		double supplyPressurePa = 1740.0;

		//! Burner knob valve throttle in [0.10, 1.0]. Scales effective orifice
		//! pressure drop as dp = supplyPressurePa * throttle^2 so fuel flow
		//! and thermal power scale linearly with throttle across 4:1 turndown.
		double valveThrottle = 1.0;

		//! Brass injector spud orifice diameter [mm].
		//! Nominal ~3.0 kW spuds: 1.40 mm for CH4 @ 1740 Pa, 1.00 mm for C3H8 @ 2740 Pa.
		double orificeDiameterMm = 1.40;

		//! Fixed sharp-edged orifice discharge coefficient (textbook value ~0.82).
		double dischargeCoeff = 0.82;

		//! Venturi mixing tube throat diameter [mm].
		double mixingTubeDiameterMm = 14.0;

		//! Air shutter open fraction in [0.0, 1.0] (0.70 = nominal domestic setting).
		double airShutterOpenFraction = 0.70;

		//! Total open area of all burner crown flame ports [mm^2].
		//! E.g. 24 ports x 2.5 mm x 5.0 mm = 300.0 mm^2.
		double totalPortAreaMm2 = 300.0;

		//! Ambient gas/air temperature [K] and pressure [Pa].
		double ambientTempK = 300.0;
		double ambientPressurePa = 101325.0;

		//! Preview-only head/diffuser/port loss and shutter loss coefficients.
		//! Shared identically across fuels (not tuned per fuel).
		double headLossCoeff = 1.65;
		double shutterLossCoeff = 1.20;

		//! Construct canonical ~3.0 kW domestic burner defaults for Methane or Propane.
		static PremixedVenturiInputs DomesticDefaults( PremixedFuelKind fuelKind );
	};

	//! Output operating point produced by the analytic Venturi / air-shutter model.
	struct PremixedVenturiOperatingPoint
	{
		bool valid = false;

		double fuelDensityKgPerM3 = 0.0;
		double airDensityKgPerM3 = 0.0;
		double mixtureDensityKgPerM3 = 0.0;

		double effectiveDeltaPPa = 0.0;
		double fuelVolumeFlowM3PerS = 0.0;
		double airVolumeFlowM3PerS = 0.0;
		double fuelMassFlowKgPerS = 0.0;
		double airMassFlowKgPerS = 0.0;

		//! Rated thermal power m_fuel * LHV [kW].
		double thermalPowerKw = 0.0;

		//! Volumetric air-to-fuel ratio Q_a / Q_f and stoichiometric A/F_vol.
		double volumetricAirFuelRatio = 0.0;
		double stoichVolumetricAirFuelRatio = 0.0;

		//! Primary aeration fraction (0..1+) = (Q_a/Q_f) / (A/F)_stoich.
		//! Domestic self-aspirating burners operate around 0.45..0.70 (45..70%).
		double primaryAerationFraction = 0.0;

		//! Primary equivalence ratio phi_prim = 1 / primaryAerationFraction.
		double phiPrimary = 0.0;

		//! Bulk unburnt mixture velocity through the burner ports [m/s].
		double portVelocityMPerS = 0.0;

		//! Mixing-tube Reynolds number.
		double mixingTubeReynolds = 0.0;

		//! Advisory warnings (do not halt solver; 3D solver remains ground truth).
		bool yellowTippingAdvisory = false;   //!< primaryAerationFraction < 0.42 (phi > 2.38)
		bool flashbackRiskAdvisory = false;   //!< portVelocityMPerS < 1.2 * S_L(phi)
		bool blowoffRiskAdvisory = false;     //!< portVelocityMPerS > 28.0 * S_L(phi)
	};

	//! Evaluate the analytic Venturi orifice + ejector momentum model.
	PremixedVenturiOperatingPoint EvaluatePremixedVenturi( const PremixedVenturiInputs& in );
}

#endif // PREMIXED_VENTURI_MODEL_H_
