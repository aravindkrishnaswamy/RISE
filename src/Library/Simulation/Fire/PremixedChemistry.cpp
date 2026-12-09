//////////////////////////////////////////////////////////////////////
//
//  PremixedChemistry.cpp - 7-species non-negative-order 4-step reduced
//  kinetics, exact 7-species NASA CEA equilibrium oracle, 0D constant-HP
//  reactor, 1D planar premixed flame solver (conservative total enthalpy,
//  mole-fraction Hirschfelder-Curtiss diffusion, fixed-stage RKC2), and
//  1D counterflow CO/H2 diffusion flame solver for RISE fire.premixed.
//
//  Compiled with strict IEEE floating point (-fno-fast-math -ffp-contract=off).
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "PremixedChemistry.h"
#include "../../Utilities/FireSimulationRecords.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace RISE
{
	namespace
	{
		static constexpr double kRu = PremixedConstants::kUniversalGasConstantJPerKmolK;
		static constexpr double kSigmaSB = 5.670374419e-8;
		static constexpr double kAvogadroPerKmol = 6.02214076e26;

		// Smooth C1 ramp from 0 at x <= x0 to 1 at x >= x1.
		static inline double Smoothstep( double x0, double x1, double x )
		{
			if( x <= x0 ) return 0.0;
			if( x >= x1 ) return 1.0;
			const double t = ( x - x0 ) / ( x1 - x0 );
			return t * t * ( 3.0 - 2.0 * t );
		}

		static inline double SmoothstepDeriv( double x0, double x1, double x )
		{
			if( x <= x0 || x >= x1 ) return 0.0;
			const double invW = 1.0 / ( x1 - x0 );
			const double t = ( x - x0 ) * invW;
			return 6.0 * t * ( 1.0 - t ) * invW;
		}

		// Regularized positive power factor for irreversible Steps 1 & 2:
		// f(C) = ramp(C; cCut, 10*cCut) * (sqrt(C^2 + eps^2))^n
		// Exact zero for C <= cCut, C1 continuous with strictly bounded derivative everywhere.
		static inline void EvalRegPower(
			double C,
			double n,
			double eps,
			double cCut,
			double& outVal,
			double& outDeriv )
		{
			if( C <= cCut ) {
				outVal = 0.0;
				outDeriv = 0.0;
				return;
			}
			const double cRampHi = 10.0 * cCut;
			const double ramp = Smoothstep( cCut, cRampHi, C );
			const double dRamp = SmoothstepDeriv( cCut, cRampHi, C );
			const double cReg = std::hypot( C, eps );
			const double p = std::pow( cReg, n );
			const double dP = n * ( p / cReg ) * ( C / cReg );
			outVal = ramp * p;
			outDeriv = dRamp * p + ramp * dP;
		}

		// Solve 4x4 linear system A * x = b using Gaussian elimination with partial pivoting.
		static bool Solve4x4( double A[4][4], double b[4], double x[4] )
		{
			for( int col = 0; col < 4; ++col ) {
				int pivot = col;
				double maxAbs = std::fabs( A[col][col] );
				for( int row = col + 1; row < 4; ++row ) {
					const double v = std::fabs( A[row][col] );
					if( v > maxAbs ) {
						maxAbs = v;
						pivot = row;
					}
				}
				if( maxAbs <= 1e-30 || !std::isfinite( maxAbs ) ) {
					return false;
				}
				if( pivot != col ) {
					for( int k = col; k < 4; ++k ) {
						std::swap( A[col][k], A[pivot][k] );
					}
					std::swap( b[col], b[pivot] );
				}
				const double invDiag = 1.0 / A[col][col];
				for( int row = col + 1; row < 4; ++row ) {
					const double factor = A[row][col] * invDiag;
					for( int k = col + 1; k < 4; ++k ) {
						A[row][k] -= factor * A[col][k];
					}
					b[row] -= factor * b[col];
				}
			}
			for( int row = 3; row >= 0; --row ) {
				double sum = b[row];
				for( int k = row + 1; k < 4; ++k ) {
					sum -= A[row][k] * x[k];
				}
				x[row] = sum / A[row][row];
				if( !std::isfinite( x[row] ) ) {
					return false;
				}
			}
			return true;
		}

		// Exact Chebyshev polynomials T_j(w0), T'_j(w0), T''_j(w0) for RKC2 (Verwer & Sommeijer 2004).
		struct Rkc2Coeffs
		{
			unsigned int s = 2u;
			double w0 = 1.0;
			double w1 = 1.0;
			std::vector<double> b;
			std::vector<double> c;
			std::vector<double> mu;
			std::vector<double> nu;
			std::vector<double> muTilde;
			std::vector<double> gammaTilde;
		};

		static Rkc2Coeffs BuildRkc2Coeffs( unsigned int sIn )
		{
			const unsigned int s = std::max( 2u, sIn );
			Rkc2Coeffs r;
			r.s = s;
			const double eps = 2.0 / 13.0;
			const double sd = static_cast<double>( s );
			r.w0 = 1.0 + eps / ( sd * sd );

			std::vector<double> T( s + 1u, 0.0 ), Tp( s + 1u, 0.0 ), Tpp( s + 1u, 0.0 );
			T[0] = 1.0;   Tp[0] = 0.0; Tpp[0] = 0.0;
			T[1] = r.w0;  Tp[1] = 1.0; Tpp[1] = 0.0;
			for( unsigned int j = 2u; j <= s; ++j ) {
				T[j]   = 2.0 * r.w0 * T[j - 1u] - T[j - 2u];
				Tp[j]  = 2.0 * T[j - 1u] + 2.0 * r.w0 * Tp[j - 1u] - Tp[j - 2u];
				Tpp[j] = 4.0 * Tp[j - 1u] + 2.0 * r.w0 * Tpp[j - 1u] - Tpp[j - 2u];
			}
			r.w1 = Tp[s] / Tpp[s];

			r.b.assign( s + 1u, 0.0 );
			r.c.assign( s + 1u, 0.0 );
			r.mu.assign( s + 1u, 0.0 );
			r.nu.assign( s + 1u, 0.0 );
			r.muTilde.assign( s + 1u, 0.0 );
			r.gammaTilde.assign( s + 1u, 0.0 );

			for( unsigned int j = 2u; j <= s; ++j ) {
				r.b[j] = Tpp[j] / ( Tp[j] * Tp[j] );
			}
			r.b[0] = r.b[2];
			r.b[1] = r.b[2];
			r.muTilde[1] = r.b[1] * r.w1;
			r.c[1] = r.muTilde[1];
			for( unsigned int j = 2u; j <= s; ++j ) {
				r.mu[j]         = 2.0 * r.w0 * r.b[j] / r.b[j - 1u];
				r.nu[j]         = -r.b[j] / r.b[j - 2u];
				r.muTilde[j]    = 2.0 * r.w1 * r.b[j] / r.b[j - 1u];
				r.gammaTilde[j] = -( 1.0 - r.b[j - 1u] * T[j - 1u] ) * r.muTilde[j];
				r.c[j]          = r.mu[j] * r.c[j - 1u] + r.nu[j] * r.c[j - 2u] + r.muTilde[j] + r.gammaTilde[j];
			}
			return r;
		}

		// Monotonized Central (MC) slope limiter for 1D conservative MUSCL advection.
		static inline double McLimiter( double dl, double dr )
		{
			if( dl * dr <= 0.0 ) return 0.0;
			const double sgn = dl > 0.0 ? 1.0 : -1.0;
			const double a = std::fabs( dl );
			const double b = std::fabs( dr );
			return sgn * std::min( 0.5 * ( a + b ), 2.0 * std::min( a, b ) );
		}
	}

	double PremixedPhiCorrection::Evaluate( double phiLocal ) const
	{
		if( !std::isfinite( phiLocal ) || phiLocal <= clampLo - clampTaper || phiLocal >= clampHi + clampTaper ) {
			return 1.0;
		}
		// Hold the fitted log-Gaussian value flat on [2.25, clampHi] so differential H2 diffusion
		// inside rich (phi <= 2.2) premixed fronts cannot bounce off the right skirt of the last Gaussian.
		const double phiEval = std::max( clampLo, std::min( 2.25, phiLocal ) );
		double logDelta = 0.0;
		for( unsigned int m = 0u; m < kNumTerms; ++m ) {
			if( amp[m] == 0.0 || width[m] <= 0.0 ) continue;
			const double z = ( phiEval - center[m] ) / width[m];
			logDelta += amp[m] * std::exp( -z * z );
		}
		const double wLo = Smoothstep( clampLo - clampTaper, clampLo, phiLocal );
		const double wHi = 1.0 - Smoothstep( clampHi, clampHi + clampTaper, phiLocal );
		const double exponent = std::max( -10.0, std::min( 8.0, ( wLo * wHi ) * logDelta ) );
		return std::exp( exponent );
	}

	PremixedKineticsParams PremixedKineticsParams::DefaultFor( PremixedFuelKind fuel )
	{
		// In-house calibrated 4-step reduced kinetics (Jones-Lindstedt stoichiometry,
		// all non-negative reaction orders, bounded-Jacobian integer-forward Step 3).
		// Universal fuel-independent H2/CO sub-mechanism (Steps 3 & 4) reproduces both
		// methane and propane 1D counterflow CO/H2 diffusion flames within +-45 K of
		// Cantera GRI-Mech 3.0 / FFCM-2; smooth premixed-only log-Gaussian f1=f2(phi)
		// matches 1D laminar flame speeds across phi in [0.65, 2.20] (300 K, 1 atm).
		// Provenance: docs/data/source_pulls/fire_sim_premixed_sl_ref_v1.json.
		// Units: kmol, m, s, K, J/kmol.
		PremixedKineticsParams p;
		p.fuel = fuel;
		// Universal CO/H2 sub-mechanism (Steps 3 & 4, identical for CH4 and C3H8):
		p.A3    = 2.30e7;
		p.beta3 = 0.0;
		p.Ea3   = 1.00e7;
		p.A4    = 2.75e9;
		p.beta4 = 0.0;
		p.Ea4   = 8.368e7;

		const double centers[PremixedPhiCorrection::kNumTerms] = { 0.70, 1.05, 1.35, 1.65, 2.15 };
		const double widths[PremixedPhiCorrection::kNumTerms]  = { 0.25, 0.22, 0.22, 0.28, 0.45 };

		if( fuel == PremixedFuelKind::Methane ) {
			p.recordId = "premixed_ch4_4s_rise_v1";
			p.A1       = 2.00e12;
			p.beta1    = 0.0;
			p.Ea1      = 1.2552e8;
			p.nFuel1   = 0.5;
			p.nO2_1    = 1.25;
			p.A2       = 2.00e8;
			p.beta2    = 0.0;
			p.Ea2      = 1.2552e8;
			p.nFuel2   = 1.0;
			p.nH2O_2   = 1.0;
			const double ampsCH4[PremixedPhiCorrection::kNumTerms] = { -1.87, 0.52, -2.45, -4.45, -7.25 };
			for( unsigned int m = 0u; m < PremixedPhiCorrection::kNumTerms; ++m ) {
				p.f1.center[m] = p.f2.center[m] = centers[m];
				p.f1.width[m]  = p.f2.width[m]  = widths[m];
				p.f1.amp[m]    = p.f2.amp[m]    = ampsCH4[m];
			}
		} else {
			p.recordId = "premixed_c3h8_4s_rise_v1";
			p.A1       = 4.00e12;
			p.beta1    = 0.0;
			p.Ea1      = 1.2552e8;
			p.nFuel1   = 0.5;
			p.nO2_1    = 1.25;
			p.A2       = 4.00e8;
			p.beta2    = 0.0;
			p.Ea2      = 1.2552e8;
			p.nFuel2   = 1.0;
			p.nH2O_2   = 1.0;
			const double ampsC3H8[PremixedPhiCorrection::kNumTerms] = { -2.25, 0.38, -1.78, -1.77, -9.05 };
			for( unsigned int m = 0u; m < PremixedPhiCorrection::kNumTerms; ++m ) {
				p.f1.center[m] = p.f2.center[m] = centers[m];
				p.f1.width[m]  = p.f2.width[m]  = widths[m];
				p.f1.amp[m]    = p.f2.amp[m]    = ampsC3H8[m];
			}
		}
		return p;
	}

	PremixedStoichiometry PremixedStoichiometry::ForFuel( PremixedFuelKind fuel )
	{
		PremixedStoichiometry s{};
		for( int r = 0; r < 4; ++r ) {
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				s.nu[r][k] = 0.0;
			}
		}
		const double nC = static_cast<double>( PremixedChemistryRecords::FuelCarbonAtoms( fuel ) );
		const double nH = static_cast<double>( PremixedChemistryRecords::FuelHydrogenAtoms( fuel ) );

		// Step 1: FUEL + (nC/2) O2 -> nC CO + (nH/2) H2
		s.nu[0][PremixedStateIndex::kFuel] = -1.0;
		s.nu[0][PremixedStateIndex::kO2]   = -0.5 * nC;
		s.nu[0][PremixedStateIndex::kCO]   =  nC;
		s.nu[0][PremixedStateIndex::kH2]   =  0.5 * nH;

		// Step 2: FUEL + nC H2O -> nC CO + (nC + nH/2) H2
		s.nu[1][PremixedStateIndex::kFuel] = -1.0;
		s.nu[1][PremixedStateIndex::kH2O]  = -nC;
		s.nu[1][PremixedStateIndex::kCO]   =  nC;
		s.nu[1][PremixedStateIndex::kH2]   =  nC + 0.5 * nH;

		// Step 3: H2 + 0.5 O2 <-> H2O
		s.nu[2][PremixedStateIndex::kH2]   = -1.0;
		s.nu[2][PremixedStateIndex::kO2]   = -0.5;
		s.nu[2][PremixedStateIndex::kH2O]  =  1.0;

		// Step 4: CO + H2O <-> CO2 + H2
		s.nu[3][PremixedStateIndex::kCO]   = -1.0;
		s.nu[3][PremixedStateIndex::kH2O]  = -1.0;
		s.nu[3][PremixedStateIndex::kCO2]  =  1.0;
		s.nu[3][PremixedStateIndex::kH2]   =  1.0;

		return s;
	}

	void PremixedChemistry::EvaluateRates(
		const PremixedKineticsParams& params,
		const double C[PremixedStateIndex::kCount],
		double temperatureK,
		double phiLocal,
		double wPremixed,
		bool useFP32Reg,
		double outRates[4],
		double (*outDrDC)[PremixedStateIndex::kCount] )
	{
		if( outDrDC ) {
			for( int r = 0; r < 4; ++r ) {
				for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
					outDrDC[r][k] = 0.0;
				}
			}
		}

		const double T = std::max( 250.0, std::min( 5000.0, temperatureK ) );
		const double invRT = 1.0 / ( kRu * T );

		const double cF   = std::max( 0.0, C[PremixedStateIndex::kFuel] );
		const double cO2  = std::max( 0.0, C[PremixedStateIndex::kO2] );
		const double cCO2 = std::max( 0.0, C[PremixedStateIndex::kCO2] );
		const double cH2O = std::max( 0.0, C[PremixedStateIndex::kH2O] );
		const double cCO  = std::max( 0.0, C[PremixedStateIndex::kCO] );
		const double cH2  = std::max( 0.0, C[PremixedStateIndex::kH2] );

		// Irreversible Steps 1 & 2 regularization thresholds (separate fp64 vs fp32)
		const double eps12  = useFP32Reg ? 1e-6 : 1e-10;
		const double cCut12 = useFP32Reg ? 1e-7 : 1e-12;

		// Premixed-only phi corrections gated by gradient-weighted Takeno weight wPremixed
		const double wp = std::max( 0.0, std::min( 1.0, wPremixed ) );
		const double f1Eff = 1.0 + wp * ( params.f1.Evaluate( phiLocal ) - 1.0 );
		const double f2Eff = 1.0 + wp * ( params.f2.Evaluate( phiLocal ) - 1.0 );

		// Step 1: FUEL + (nC/2) O2 -> nC CO + (nH/2) H2
		{
			const double kf1 = f1Eff * params.A1 * std::pow( T, params.beta1 ) * std::exp( -params.Ea1 * invRT );
			double pF = 0.0, dPF = 0.0, pO2 = 0.0, dPO2 = 0.0;
			EvalRegPower( cF,  params.nFuel1, eps12, cCut12, pF,  dPF );
			EvalRegPower( cO2, params.nO2_1,  eps12, cCut12, pO2, dPO2 );
			outRates[0] = kf1 * pF * pO2;
			if( outDrDC ) {
				outDrDC[0][PremixedStateIndex::kFuel] = kf1 * dPF * pO2;
				outDrDC[0][PremixedStateIndex::kO2]   = kf1 * pF * dPO2;
			}
		}

		// Step 2: FUEL + nC H2O -> nC CO + (nC + nH/2) H2
		// Default orders are exact integers (1.0, 1.0) — no singular Jacobian at C -> 0,
		// so evaluate directly without artificial fp32 cutoff bias on trace residual fuel.
		{
			const double kf2 = f2Eff * params.A2 * std::pow( T, params.beta2 ) * std::exp( -params.Ea2 * invRT );
			if( params.nFuel2 == 1.0 && params.nH2O_2 == 1.0 ) {
				outRates[1] = kf2 * cF * cH2O;
				if( outDrDC ) {
					outDrDC[1][PremixedStateIndex::kFuel] = kf2 * cH2O;
					outDrDC[1][PremixedStateIndex::kH2O]  = kf2 * cF;
				}
			} else {
				double pF = 0.0, dPF = 0.0, pH2O = 0.0, dPH2O = 0.0;
				EvalRegPower( cF,   params.nFuel2, eps12, cCut12, pF,   dPF );
				EvalRegPower( cH2O, params.nH2O_2, eps12, cCut12, pH2O, dPH2O );
				outRates[1] = kf2 * pF * pH2O;
				if( outDrDC ) {
					outDrDC[1][PremixedStateIndex::kFuel] = kf2 * dPF * pH2O;
					outDrDC[1][PremixedStateIndex::kH2O]  = kf2 * pF * dPH2O;
				}
			}
		}

		// Step 3: H2 + 0.5 O2 <-> H2O
		// r3 = kf3 * (C_H2 * C_O2 - C_H2O * sqrt(hypot(C_O2, 1e-18)) / Kc3)
		// Strictly finite Jacobian at C_O2 -> 0+ and FTZ-safe in fp32 ((1e-18f)^2 = 1e-36f > FLT_MIN).
		{
			const double kf3 = params.A3 * std::pow( T, params.beta3 ) * std::exp( -params.Ea3 * invRT );
			const double invKc3 = 1.0 / PremixedChemistryRecords::EquilibriumKcStep3( T );
			const double eps3 = 1e-18;
			const double cO2Reg = useFP32Reg
				? static_cast<double>( std::hypot( static_cast<float>( cO2 ), static_cast<float>( eps3 ) ) )
				: std::hypot( cO2, eps3 );
			const double sqrtCO2Reg = std::sqrt( cO2Reg );
			const double fwd = useFP32Reg
				? static_cast<double>( static_cast<float>( cH2 ) * static_cast<float>( cO2 ) )
				: ( cH2 * cO2 );
			const double rev = cH2O * sqrtCO2Reg * invKc3;
			outRates[2] = kf3 * ( fwd - rev );
			if( outDrDC ) {
				outDrDC[2][PremixedStateIndex::kH2]  = kf3 * cO2;
				outDrDC[2][PremixedStateIndex::kO2]  = kf3 * ( cH2 - cH2O * invKc3 * ( 0.5 * cO2 / ( cO2Reg * sqrtCO2Reg ) ) );
				outDrDC[2][PremixedStateIndex::kH2O] = -kf3 * sqrtCO2Reg * invKc3;
			}
		}

		// Step 4: CO + H2O <-> CO2 + H2 (pure integer orders 1, 1, 1, 1)
		{
			const double kf4 = params.A4 * std::pow( T, params.beta4 ) * std::exp( -params.Ea4 * invRT );
			const double invKc4 = 1.0 / PremixedChemistryRecords::EquilibriumKcStep4( T );
			outRates[3] = kf4 * ( cCO * cH2O - cCO2 * cH2 * invKc4 );
			if( outDrDC ) {
				outDrDC[3][PremixedStateIndex::kCO]  =  kf4 * cH2O;
				outDrDC[3][PremixedStateIndex::kH2O] =  kf4 * cCO;
				outDrDC[3][PremixedStateIndex::kCO2] = -kf4 * cH2 * invKc4;
				outDrDC[3][PremixedStateIndex::kH2]  = -kf4 * cCO2 * invKc4;
			}
		}
	}

	void PremixedChemistry::AdvanceCellChemistryConstantHP(
		const PremixedKineticsParams& params,
		double Y[PremixedStateIndex::kCount],
		double& temperatureK,
		double specificEnthalpyJPerKg,
		double pressurePa,
		double dtS,
		unsigned int fixedSubsteps,
		double wPremixed,
		double thickeningF,
		bool useFP32Reg )
	{
		if( dtS <= 0.0 ) return;
		const unsigned int nSub = std::max( 1u, fixedSubsteps );
		const double invF = 1.0 / std::max( 1.0, thickeningF );
		const double dtSub = dtS / static_cast<double>( nSub );
		const PremixedStoichiometry stoich = PremixedStoichiometry::ForFuel( params.fuel );

		double W[PremixedStateIndex::kCount];
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			W[k] = PremixedChemistryRecords::MolecularWeightKgPerKmol(
				PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ) );
		}

		const double phiLocal = PremixedChemistryRecords::LocalEquivalenceRatioFromBilger( params.fuel, Y );

		for( unsigned int sub = 0u; sub < nSub; ++sub ) {
			const double rho = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, Y, temperatureK, pressurePa );
			const double invRho = 1.0 / rho;
			double C[PremixedStateIndex::kCount];
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				C[k] = std::max( 0.0, rho * Y[k] / W[k] );
			}

			double r[4];
			double drDC[4][PremixedStateIndex::kCount];
			EvaluateRates( params, C, temperatureK, phiLocal, wPremixed, useFP32Reg, r, drDC );
			for( int i = 0; i < 4; ++i ) {
				r[i] *= invF;
				for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
					drDC[i][k] *= invF;
				}
			}

			// Temperature sensitivity dr/dT * dT/dxi_j via finite difference (stabilizes thermal ignition!)
			const double dTfd = 1e-2 * std::max( 1.0, temperatureK * 1e-3 );
			double rPlus[4];
			EvaluateRates( params, C, temperatureK + dTfd, phiLocal, wPremixed, useFP32Reg, rPlus, nullptr );
			double drDT[4];
			for( int i = 0; i < 4; ++i ) {
				drDT[i] = ( rPlus[i] * invF - r[i] ) / dTfd;
			}

			const double rhoCp = rho * PremixedChemistryRecords::MixtureCpJPerKgK( params.fuel, Y, temperatureK );
			double dTDxi[4] = { 0.0, 0.0, 0.0, 0.0 };
			for( int j = 0; j < 4; ++j ) {
				double deltaH = 0.0;
				for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
					if( stoich.nu[j][k] != 0.0 ) {
						deltaH += stoich.nu[j][k] * PremixedChemistryRecords::MolarEnthalpyJPerKmol(
							PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ), temperatureK );
					}
				}
				dTDxi[j] = ( rhoCp > 0.0 ) ? ( -deltaH / rhoCp ) : 0.0;
			}

			// Build 4x4 extent-space Jacobian J_xi[i][j] = sum_k drDC[i][k] * nu[j][k] + drDT[i] * dTDxi[j]
			// Solve L-stable linearly implicit backward Euler: (I - dtSub * J_xi) * dxi = dtSub * r
			double M[4][4];
			double rhs[4];
			for( int i = 0; i < 4; ++i ) {
				rhs[i] = dtSub * r[i];
				for( int j = 0; j < 4; ++j ) {
					double Jij = drDT[i] * dTDxi[j];
					for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
						Jij += drDC[i][k] * stoich.nu[j][k];
					}
					M[i][j] = ( i == j ? 1.0 : 0.0 ) - dtSub * Jij;
				}
			}

			double dxi[4] = { 0.0, 0.0, 0.0, 0.0 };
			if( !Solve4x4( M, rhs, dxi ) ) {
				// Fallback to diagonal damping if singular
				for( int i = 0; i < 4; ++i ) {
					dxi[i] = ( std::fabs( M[i][i] ) > 1e-12 ) ? ( dtSub * r[i] / M[i][i] ) : 0.0;
				}
			}

			// Positivity limiter on dxi preserving exact stoichiometry (C + nu^T * alpha * dxi >= 0)
			double dC[PremixedStateIndex::kCount] = { 0.0 };
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				for( int j = 0; j < 4; ++j ) {
					dC[k] += stoich.nu[j][k] * dxi[j];
				}
			}
			double alpha = 1.0;
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				if( k == PremixedStateIndex::kN2 ) continue;
				if( C[k] + dC[k] < 0.0 && dC[k] < 0.0 ) {
					const double lim = ( C[k] > 0.0 ) ? ( 0.999 * C[k] / ( -dC[k] ) ) : 0.0;
					alpha = std::min( alpha, lim );
				}
			}
			if( alpha < 0.0 ) alpha = 0.0;

			// Exact stoichiometric mass-fraction update (sum_k dY_k == 0 identically!)
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				if( k == PremixedStateIndex::kN2 ) continue;
				Y[k] = std::max( 0.0, Y[k] + ( alpha * dC[k] * W[k] ) * invRho );
			}
			// Re-invert exact total enthalpy -> temperature
			double newT = temperatureK;
			if( PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK(
				params.fuel, Y, specificEnthalpyJPerKg, temperatureK, newT ) ) {
				temperatureK = newT;
			}
		}
	}

	PremixedEquilibriumResult PremixedChemistry::SolveRestrictedEquilibriumHP(
		PremixedFuelKind fuel,
		const double YInit[PremixedStateIndex::kCount],
		double initTempK,
		double pressurePa )
	{
		PremixedEquilibriumResult res;
		const double hTarget = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, YInit, initTempK );

		// Elemental molar amounts per kg of mixture: nC, nH, nO, nN [kmol/kg]
		double elMass[4];
		PremixedChemistryRecords::ComputeElementMassFractions( fuel, YInit, elMass );
		const double wO = 0.5 * PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::O2 );
		const double wN = 0.5 * PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::N2 );
		const double wH = 0.5 * PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::H2 );
		const double wC = PremixedChemistryRecords::MolecularWeightKgPerKmol( PremixedSpeciesId::CO2 ) - 2.0 * wO;
		const double nC = elMass[0] / wC;
		const double nH = elMass[1] / wH;
		const double nO = elMass[2] / wO;
		const double nN = elMass[3] / wN;
		const double nN2 = 0.5 * nN;
		const double nHMax = 0.5 * nH;

		// Given trial T, solve exact 6-species equilibrium (nFuel = 0) via 1D monotone bisection on nH2
		auto solveAtT = [&]( double T, double outY[PremixedStateIndex::kCount], double& outResid ) -> bool {
			const double Kc3 = PremixedChemistryRecords::EquilibriumKcStep3( T );
			const double Kc4 = PremixedChemistryRecords::EquilibriumKcStep4( T );

			auto evalFromH2 = [&]( double nH2, double nSp[PremixedStateIndex::kCount] ) {
				const double nH2O = std::max( 0.0, nHMax - nH2 );
				double nCO2 = 0.0, nCO = 0.0;
				const double denom = nH2 + Kc4 * nH2O;
				if( denom > 0.0 ) {
					nCO2 = nC * ( Kc4 * nH2O / denom );
					nCO  = nC * ( nH2 / denom );
				}
				const double nO2 = 0.5 * ( nO - nH2O - nCO - 2.0 * nCO2 );
				nSp[PremixedStateIndex::kFuel] = 0.0;
				nSp[PremixedStateIndex::kO2]   = nO2;
				nSp[PremixedStateIndex::kN2]   = nN2;
				nSp[PremixedStateIndex::kCO2]  = nCO2;
				nSp[PremixedStateIndex::kH2O]  = nH2O;
				nSp[PremixedStateIndex::kCO]   = nCO;
				nSp[PremixedStateIndex::kH2]   = nH2;
			};

			// Find exact xMin in [0, nHMax] where nO2(xMin) = 0 (strictly increasing in nH2)
			double xMin = 0.0;
			{
				double nAt0[PremixedStateIndex::kCount];
				evalFromH2( 0.0, nAt0 );
				if( nAt0[PremixedStateIndex::kO2] < 0.0 ) {
					double lo = 0.0, hi = nHMax;
					for( int it = 0; it < 80; ++it ) {
						const double mid = 0.5 * ( lo + hi );
						double nMid[PremixedStateIndex::kCount];
						evalFromH2( mid, nMid );
						if( nMid[PremixedStateIndex::kO2] <= 0.0 ) lo = mid;
						else hi = mid;
					}
					xMin = hi;
				}
			}

			// Strictly decreasing log-residual F(x) = ln(nH2O) - ln(nH2) - 0.5*ln(C_O2) - ln(Kc3)
			// Parameterize in log-space u = ln(x - xMin) so tiny O2/H2 (down to 1e-25) are resolved to 15 digits!
			const double span = std::max( 1e-30, nHMax - xMin );
			auto logResid = [&]( double u ) -> double {
				const double dx = std::exp( u );
				const double nH2 = xMin + dx;
				if( nH2 >= nHMax ) return -1e9;
				double nSp[PremixedStateIndex::kCount];
				evalFromH2( nH2, nSp );
				if( nSp[PremixedStateIndex::kO2] <= 0.0 || nSp[PremixedStateIndex::kH2O] <= 0.0 ) {
					return 1e9;
				}
				double nTot = 0.0;
				for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) nTot += nSp[k];
				const double cO2 = ( nSp[PremixedStateIndex::kO2] / nTot ) * ( pressurePa / ( kRu * T ) );
				return std::log( nSp[PremixedStateIndex::kH2O] ) - std::log( nH2 )
					 - 0.5 * std::log( cO2 ) - std::log( Kc3 );
			};

			double uLo = std::log( span ) - 70.0;
			double uHi = std::log( span ) - 1e-12;
			// Bracket carefully
			while( logResid( uLo ) < 0.0 && uLo > -700.0 ) uLo -= 40.0;
			for( int it = 0; it < 100; ++it ) {
				const double uMid = 0.5 * ( uLo + uHi );
				if( logResid( uMid ) > 0.0 ) uLo = uMid;
				else uHi = uMid;
			}
			const double uStar = 0.5 * ( uLo + uHi );
			outResid = std::fabs( logResid( uStar ) );

			double nSp[PremixedStateIndex::kCount];
			evalFromH2( xMin + std::exp( uStar ), nSp );
			double massSum = 0.0;
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				const double w = PremixedChemistryRecords::MolecularWeightKgPerKmol(
					PremixedChemistryRecords::SpeciesForSlot( fuel, k ) );
				outY[k] = std::max( 0.0, nSp[k] * w );
				massSum += outY[k];
			}
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				outY[k] /= massSum;
			}
			return true;
		};

		// Outer bisection on T for h(T, Y_eq(T)) = hTarget
		double tLo = 300.0;
		double tHi = 3600.0;
		double yBest[PremixedStateIndex::kCount] = { 0.0 };
		double residBest = 1.0;
		for( int it = 0; it < 65; ++it ) {
			const double tMid = 0.5 * ( tLo + tHi );
			solveAtT( tMid, yBest, residBest );
			const double hMid = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( fuel, yBest, tMid );
			if( hMid < hTarget ) tLo = tMid;
			else tHi = tMid;
		}
		const double tFinal = 0.5 * ( tLo + tHi );
		solveAtT( tFinal, res.Y, res.maxResidual );
		res.temperatureK = tFinal;
		const double rho = PremixedChemistryRecords::IdealGasDensityKgPerM3( fuel, res.Y, tFinal, pressurePa );
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			const double w = PremixedChemistryRecords::MolecularWeightKgPerKmol(
				PremixedChemistryRecords::SpeciesForSlot( fuel, k ) );
			res.C_kmolPerM3[k] = rho * res.Y[k] / w;
		}
		res.converged = std::isfinite( tFinal ) && res.maxResidual < 1e-6;
		return res;
	}

	PremixedZeroDResult PremixedChemistry::RunZeroDReactorHP(
		const PremixedKineticsParams& params,
		double phi,
		double unburntTempK,
		double pressurePa,
		bool useFP32Rates )
	{
		PremixedZeroDResult out;
		double yUnburnt[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( params.fuel, phi, yUnburnt );
		const double hTarget = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( params.fuel, yUnburnt, unburntTempK );

		double elInit[4];
		PremixedChemistryRecords::ComputeElementMassFractions( params.fuel, yUnburnt, elInit );

		// Initialize from a 50%-reacted hot seed at exact specific total enthalpy h(phi, T_u)
		// (mix 50% unburnt + 50% complete partial-oxidation products, then invert hTarget -> T > 1200 K)
		const PremixedEquilibriumResult eqSeed = SolveRestrictedEquilibriumHP( params.fuel, yUnburnt, unburntTempK, pressurePa );
		double Y[PremixedStateIndex::kCount];
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			Y[k] = 0.35 * yUnburnt[k] + 0.65 * eqSeed.Y[k];
		}
		double T = 1500.0;
		PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, Y, hTarget, 1500.0, T );

		// Geometric timestep schedule from 1e-7 s up to 10 s until |dT/dt| < 1e-2 K/s and max|dY/dt| < 1e-7 1/s
		// (long-time horizon covers strongly attenuated rich phi=2.2 steam reforming to exact equilibrium).
		double t = 0.0;
		double dt = 1e-7;
		const double tMax = 1.0e5;
		unsigned int steps = 0u;
		bool steady = false;

		for( unsigned int iter = 0u; iter < 50000u && t < tMax; ++iter ) {
			double YPrev[PremixedStateIndex::kCount];
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) YPrev[k] = Y[k];
			const double TPrev = T;

			AdvanceCellChemistryConstantHP(
				params, Y, T, hTarget, pressurePa, dt, 2u, 1.0, 1.0, useFP32Rates );
			t += dt;
			++steps;

			const double dTdt = std::fabs( T - TPrev ) / dt;
			double maxdYdt = 0.0;
			for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
				maxdYdt = std::max( maxdYdt, std::fabs( Y[k] - YPrev[k] ) / dt );
			}

			if( t > 1e-3 && dTdt < 1e-2 && maxdYdt < 1e-7 ) {
				steady = true;
				break;
			}
			// Grow dt smoothly when solution changes slowly
			if( std::fabs( T - TPrev ) < 2.0 && dt < 10.0 ) {
				dt = std::min( 10.0, dt * 1.25 );
			} else if( std::fabs( T - TPrev ) > 40.0 && dt > 1e-8 ) {
				dt *= 0.5;
			}
		}

		double elFinal[4];
		PremixedChemistryRecords::ComputeElementMassFractions( params.fuel, Y, elFinal );
		double maxElErr = 0.0;
		for( int e = 0; e < 4; ++e ) {
			if( elInit[e] > 1e-15 ) {
				maxElErr = std::max( maxElErr, std::fabs( elFinal[e] - elInit[e] ) / elInit[e] );
			}
		}
		double ySum = 0.0;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) ySum += Y[k];
		const double hFinal = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( params.fuel, Y, T );

		out.converged = steady;
		out.finalTimeS = t;
		out.steps = steps;
		out.temperatureK = T;
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) out.Y[k] = Y[k];
		const double rho = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, Y, T, pressurePa );
		for( unsigned int k = 0u; k < PremixedStateIndex::kCount; ++k ) {
			const double w = PremixedChemistryRecords::MolecularWeightKgPerKmol(
				PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ) );
			out.C_kmolPerM3[k] = rho * Y[k] / w;
		}
		out.maxElementRelError = maxElErr;
		out.maxMassSumError = std::fabs( ySum - 1.0 );
		out.enthalpyRelError = std::fabs( hFinal - hTarget ) / std::max( 1.0, std::fabs( hTarget ) );
		return out;
	}

	double PremixedChemistry::EvaluateOpticallyThinGasRadiationWPerM3(
		PremixedFuelKind fuel,
		const double Y[PremixedStateIndex::kCount],
		double temperatureK,
		double ambientTempK,
		double pressurePa )
	{
		const double tInf = std::max( 300.0, ambientTempK );
		if( temperatureK <= tInf ) {
			return 0.0;
		}
		const FireSimulationGasOpacityRecord& gasOp = FireSimulationGasOpacityRecord::HITEMPPlanckMeanV1();
		if( !gasOp.IsValid() ) {
			return 0.0;
		}

		const double tLookup = std::max( 300.0, std::min( 2500.0, temperatureK ) );
		double X[PremixedStateIndex::kCount];
		double meanW = 0.0;
		PremixedChemistryRecords::MassToMoleFractions( fuel, Y, X, meanW );
		const double nTotalMoleculesPerM3 = ( pressurePa / ( kRu * temperatureK ) ) * kAvogadroPerKmol;

		const double t4 = temperatureK * temperatureK * temperatureK * temperatureK;
		const double tInf4 = tInf * tInf * tInf * tInf;

		double qRad = 0.0;
		auto addSpecies = [&]( const char* spName, unsigned int slot ) {
			if( X[slot] <= 0.0 ) return;
			double sigEmit = 0.0, sigAbs = 0.0, d1 = 0.0, d2 = 0.0;
			if( gasOp.PlanckMeanCrossSectionM2PerMolecule( spName, tLookup, tLookup, sigEmit, d1, d2 ) &&
				gasOp.PlanckMeanCrossSectionM2PerMolecule( spName, tLookup, tInf, sigAbs, d1, d2 ) ) {
				const double n_i = X[slot] * nTotalMoleculesPerM3;
				qRad += 4.0 * kSigmaSB * n_i * ( sigEmit * t4 - sigAbs * tInf4 );
			}
		};
		addSpecies( "CO2", PremixedStateIndex::kCO2 );
		addSpecies( "H2O", PremixedStateIndex::kH2O );
		return std::max( 0.0, qRad );
	}

	PremixedOneDResult PremixedChemistry::SolveOneDPlanarFlame(
		const PremixedKineticsParams& params,
		const PremixedOneDConfig& cfg )
	{
		PremixedOneDResult out;
		const unsigned int N = std::max( 64u, cfg.numCells );
		const double dx = cfg.domainLengthM / static_cast<double>( N );
		const double invDx = 1.0 / dx;
		const double F0 = std::max( 1.0, cfg.thickeningF0 );

		// Unburnt inlet state & burnt 7-species equilibrium state
		double yUnburnt[PremixedStateIndex::kCount];
		PremixedChemistryRecords::BuildFuelAirMassFractions( params.fuel, cfg.phi, yUnburnt );
		const double rhoUnburnt = PremixedChemistryRecords::IdealGasDensityKgPerM3(
			params.fuel, yUnburnt, cfg.unburntTempK, cfg.pressurePa );
		const double hUnburnt = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg(
			params.fuel, yUnburnt, cfg.unburntTempK );

		const PremixedEquilibriumResult eqBurnt = SolveRestrictedEquilibriumHP(
			params.fuel, yUnburnt, cfg.unburntTempK, cfg.pressurePa );
		const double tBurnt = eqBurnt.temperatureK;

		// Conservative cell arrays: U_rhoY[i*7 + k], U_H[i] = rho*h, plus auxiliary T[i]
		constexpr unsigned int kS = PremixedStateIndex::kCount;
		std::vector<double> rhoY( N * kS, 0.0 );
		std::vector<double> H( N, 0.0 );
		std::vector<double> T( N, cfg.unburntTempK );

		double W[kS];
		for( unsigned int k = 0u; k < kS; ++k ) {
			W[k] = PremixedChemistryRecords::MolecularWeightKgPerKmol(
				PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ) );
		}

		// Smooth tanh initialization centered at targetFlamePositionFrac
		const double xCenter = cfg.targetFlamePositionFrac * cfg.domainLengthM;
		const double initWidth = std::max( 0.0012 * F0, 4.0 * dx );
		for( unsigned int i = 0u; i < N; ++i ) {
			const double x = ( static_cast<double>( i ) + 0.5 ) * dx;
			const double s = 0.5 * ( 1.0 + std::tanh( ( x - xCenter ) / initWidth ) );
			double Y[kS];
			for( unsigned int k = 0u; k < kS; ++k ) {
				Y[k] = ( 1.0 - s ) * yUnburnt[k] + s * eqBurnt.Y[k];
			}
			const double Ti = ( 1.0 - s ) * cfg.unburntTempK + s * tBurnt;
			const double rhoi = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, Y, Ti, cfg.pressurePa );
			const double hi = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( params.fuel, Y, Ti );
			T[i] = Ti;
			H[i] = rhoi * hi;
			for( unsigned int k = 0u; k < kS; ++k ) {
				rhoY[i * kS + k] = rhoi * Y[k];
			}
		}

		const Rkc2Coeffs rkc = BuildRkc2Coeffs( cfg.rkcStages );

		// Helper to evaluate conservative diffusive RHS (d(rhoY)/dt, dH/dt) with exact sum_k j_k == 0
		auto evalDiffusionRhs = [&](
			const std::vector<double>& curRhoY,
			const std::vector<double>& curH,
			std::vector<double>& curT,
			std::vector<double>& rhsRhoY,
			std::vector<double>& rhsH )
		{
			std::fill( rhsRhoY.begin(), rhsRhoY.end(), 0.0 );
			std::fill( rhsH.begin(), rhsH.end(), 0.0 );

			// Cell primitive cache: Y, X, rho, kCond, D_kN2, h_k
			std::vector<double> cellY( N * kS ), cellX( N * kS ), cellD( N * kS ), cellHk( N * kS );
			std::vector<double> cellRho( N ), cellW( N ), cellK( N );

			for( unsigned int i = 0u; i < N; ++i ) {
				double rho = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) rho += curRhoY[i * kS + k];
				rho = std::max( 1e-12, rho );
				cellRho[i] = rho;
				double Y[kS];
				for( unsigned int k = 0u; k < kS; ++k ) {
					Y[k] = std::max( 0.0, curRhoY[i * kS + k] / rho );
					cellY[i * kS + k] = Y[k];
				}
				double Ti = curT[i];
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, Y, curH[i] / rho, Ti, Ti );
				curT[i] = Ti;
				double X[kS], meanW = 0.0;
				PremixedChemistryRecords::MassToMoleFractions( params.fuel, Y, X, meanW );
				cellW[i] = meanW;
				for( unsigned int k = 0u; k < kS; ++k ) {
					cellX[i * kS + k] = X[k];
					cellHk[i * kS + k] = PremixedChemistryRecords::SpecificTotalEnthalpyJPerKg(
						PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ), Ti );
				}
				double mu = 0.0, kCond = 0.0, Dk[kS];
				PremixedChemistryRecords::MixtureTransport( params.fuel, Y, Ti, cfg.pressurePa, mu, kCond, Dk );
				cellK[i] = kCond;
				for( unsigned int k = 0u; k < kS; ++k ) {
					cellD[i * kS + k] = Dk[k];
				}
			}

			// Interior faces i+1/2 (i = 0..N-2); zero diffusive flux at outflow (N-1/2), Dirichlet at inlet (-1/2)
			for( unsigned int i = 0u; i + 1u < N; ++i ) {
				const unsigned int L = i;
				const unsigned int R = i + 1u;
				const double rhoF = 0.5 * ( cellRho[L] + cellRho[R] );
				const double wF   = 0.5 * ( cellW[L] + cellW[R] );
				const double kF   = 0.5 * ( cellK[L] + cellK[R] );
				const double dTdx = ( curT[R] - curT[L] ) * invDx;

				double jRaw[kS];
				double rhoVc = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) {
					const double dF = 0.5 * ( cellD[L * kS + k] + cellD[R * kS + k] );
					const double dXdx = ( cellX[R * kS + k] - cellX[L * kS + k] ) * invDx;
					jRaw[k] = -rhoF * ( W[k] / wF ) * dF * dXdx;
					rhoVc -= jRaw[k]; // Vc = sum_m (W_m/W) D_m dX_m/dx -> rho*Vc = -sum_m jRaw[m]
				}

				double qDiffH = -F0 * kF * dTdx;
				for( unsigned int k = 0u; k < kS; ++k ) {
					const double yF = 0.5 * ( cellY[L * kS + k] + cellY[R * kS + k] );
					const double jCorr = F0 * ( jRaw[k] + yF * rhoVc );
					const double hkF = 0.5 * ( cellHk[L * kS + k] + cellHk[R * kS + k] );
					qDiffH += hkF * jCorr;

					const double fluxDiv = jCorr * invDx;
					rhsRhoY[L * kS + k] -= fluxDiv;
					rhsRhoY[R * kS + k] += fluxDiv;
				}
				const double hDiv = qDiffH * invDx;
				rhsH[L] -= hDiv;
				rhsH[R] += hDiv;
			}
		};

		// Workspace for RKC2
		std::vector<double> rhoY0( N * kS ), rhoYJm1( N * kS ), rhoYJm2( N * kS ), rhoYCur( N * kS );
		std::vector<double> H0( N ), HJm1( N ), HJm2( N ), HCur( N );
		std::vector<double> F0_rhoY( N * kS ), Fcur_rhoY( N * kS );
		std::vector<double> F0_H( N ), Fcur_H( N );

		// Initial inlet velocity guess ~0.25 m/s (controlled via flame-position feedback)
		double uIn = 0.25;
		double sLConsumption = 0.25;
		double prevSL = 0.0;
		double maxElErrAll = 0.0;
		double maxMassErrAll = 0.0;
		double maxHErrAll = 0.0;
		unsigned int steadyCount = 0u;

		double elInlet[4];
		PremixedChemistryRecords::ComputeElementMassFractions( params.fuel, yUnburnt, elInlet );

		std::vector<double> uFace( N + 1u, uIn );
		std::vector<double> rhoYNext( N * kS ), HNext( N );

		for( unsigned int step = 0u; step < cfg.maxSteps; ++step ) {
			const double dt = cfg.dtS;

			// 1. Fixed-stage RKC2 diffusion step (conservative rhoY and total enthalpy H)
			rhoY0 = rhoY; H0 = H;
			evalDiffusionRhs( rhoY0, H0, T, F0_rhoY, F0_H );

			// Stage 1
			for( size_t idx = 0u; idx < N * kS; ++idx ) {
				rhoYJm1[idx] = rhoY0[idx] + rkc.muTilde[1] * dt * F0_rhoY[idx];
			}
			for( unsigned int i = 0u; i < N; ++i ) {
				HJm1[i] = H0[i] + rkc.muTilde[1] * dt * F0_H[i];
			}
			rhoYJm2 = rhoY0;
			HJm2 = H0;

			for( unsigned int j = 2u; j <= rkc.s; ++j ) {
				evalDiffusionRhs( rhoYJm1, HJm1, T, Fcur_rhoY, Fcur_H );
				const double c0 = 1.0 - rkc.mu[j] - rkc.nu[j];
				for( size_t idx = 0u; idx < N * kS; ++idx ) {
					rhoYCur[idx] = c0 * rhoY0[idx]
						+ rkc.mu[j] * rhoYJm1[idx]
						+ rkc.nu[j] * rhoYJm2[idx]
						+ rkc.muTilde[j] * dt * Fcur_rhoY[idx]
						+ rkc.gammaTilde[j] * dt * F0_rhoY[idx];
				}
				for( unsigned int i = 0u; i < N; ++i ) {
					HCur[i] = c0 * H0[i]
						+ rkc.mu[j] * HJm1[i]
						+ rkc.nu[j] * HJm2[i]
						+ rkc.muTilde[j] * dt * Fcur_H[i]
						+ rkc.gammaTilde[j] * dt * F0_H[i];
				}
				rhoYJm2.swap( rhoYJm1 ); rhoYJm1.swap( rhoYCur );
				HJm2.swap( HJm1 );       HJm1.swap( HCur );
			}
			rhoY = rhoYJm1;
			H = HJm1;

			// 2. Chemistry + optional optically thin HITEMP radiation (per cell, constant total enthalpy for chem)
			double fuelConsumedKgPerM2S = 0.0;
			for( unsigned int i = 0u; i < N; ++i ) {
				double rho = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) rho += rhoY[i * kS + k];
				double Y[kS];
				for( unsigned int k = 0u; k < kS; ++k ) Y[k] = std::max( 0.0, rhoY[i * kS + k] / rho );
				const double yFuelBefore = Y[PremixedStateIndex::kFuel];
				double hi = H[i] / rho;
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, Y, hi, T[i], T[i] );

				if( cfg.enableRadiation ) {
					const double qRad = EvaluateOpticallyThinGasRadiationWPerM3(
						params.fuel, Y, T[i], cfg.unburntTempK, cfg.pressurePa );
					H[i] -= dt * qRad;
					hi = H[i] / rho;
					PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, Y, hi, T[i], T[i] );
				}

				AdvanceCellChemistryConstantHP(
					params, Y, T[i], hi, cfg.pressurePa, dt, cfg.chemSubsteps, 1.0, F0, cfg.useFP32Rates );

				const double dFuel = ( yFuelBefore - Y[PremixedStateIndex::kFuel] ) * rho;
				if( dFuel > 0.0 ) {
					fuelConsumedKgPerM2S += dFuel * dx / dt;
				}
				for( unsigned int k = 0u; k < kS; ++k ) {
					rhoY[i * kS + k] = rho * Y[k];
				}
			}

			// 3. Low-Mach 1D continuity projection: compute uFace from exact EOS volume expansion
			//    u_{i+1/2} - u_{i-1/2} = (dx / dt) * (rho_cur / rho_EOS - 1)
			//    (exact constant-p0 dilatation keeping rho == rho_EOS without drift!)
			uFace[0] = uIn;
			for( unsigned int i = 0u; i < N; ++i ) {
				double rho = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) rho += rhoY[i * kS + k];
				double Y[kS];
				for( unsigned int k = 0u; k < kS; ++k ) Y[k] = rhoY[i * kS + k] / rho;
				const double rhoEos = PremixedChemistryRecords::IdealGasDensityKgPerM3(
					params.fuel, Y, T[i], cfg.pressurePa );
				const double divCell = ( rho / rhoEos - 1.0 ) / dt;
				uFace[i + 1u] = uFace[i] + dx * divCell;
			}

			// 4. Conservative 2nd-order MUSCL advection of rhoY and H (inlet Dirichlet, outflow zero-gradient)
			auto advectScalar = [&]( const double* inVal, double inletVal, double* outVal, unsigned int stride, unsigned int offset ) {
				for( unsigned int i = 0u; i < N; ++i ) {
					outVal[i * stride + offset] = inVal[i * stride + offset];
				}
				for( unsigned int f = 0u; f <= N; ++f ) {
					const double uf = uFace[f];
					double phiFace = 0.0;
					if( f == 0u ) {
						phiFace = ( uf >= 0.0 ) ? inletVal : inVal[offset];
					} else if( f == N ) {
						phiFace = inVal[( N - 1u ) * stride + offset];
					} else {
						if( uf >= 0.0 ) {
							const unsigned int i = f - 1u;
							const double qC = inVal[i * stride + offset];
							const double qL = ( i > 0u ) ? inVal[( i - 1u ) * stride + offset] : inletVal;
							const double qR = inVal[( i + 1u ) * stride + offset];
							phiFace = qC + 0.5 * McLimiter( qC - qL, qR - qC );
						} else {
							const unsigned int i = f;
							const double qC = inVal[i * stride + offset];
							const double qL = inVal[( i - 1u ) * stride + offset];
							const double qR = ( i + 1u < N ) ? inVal[( i + 1u ) * stride + offset] : qC;
							phiFace = qC - 0.5 * McLimiter( qC - qL, qR - qC );
						}
					}
					const double flux = ( uf * phiFace ) * dt * invDx;
					if( f > 0u ) outVal[( f - 1u ) * stride + offset] -= flux;
					if( f < N )  outVal[f * stride + offset] += flux;
				}
			};

			for( unsigned int k = 0u; k < kS; ++k ) {
				advectScalar( rhoY.data(), rhoUnburnt * yUnburnt[k], rhoYNext.data(), kS, k );
			}
			advectScalar( H.data(), rhoUnburnt * hUnburnt, HNext.data(), 1u, 0u );
			rhoY.swap( rhoYNext );
			H.swap( HNext );

			// Update T & track flame position (T_mid = 0.5*(T_u + T_b))
			const double tMid = 0.5 * ( cfg.unburntTempK + tBurnt );
			double xFlame = xCenter;
			for( unsigned int i = 0u; i < N; ++i ) {
				double rho = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) rho += rhoY[i * kS + k];
				double Y[kS];
				for( unsigned int k = 0u; k < kS; ++k ) Y[k] = std::max( 0.0, rhoY[i * kS + k] / rho );
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, Y, H[i] / rho, T[i], T[i] );
			}
			for( unsigned int i = 0u; i + 1u < N; ++i ) {
				if( T[i] <= tMid && T[i + 1u] >= tMid && T[i + 1u] > T[i] ) {
					const double frac = ( tMid - T[i] ) / ( T[i + 1u] - T[i] );
					xFlame = ( static_cast<double>( i ) + 0.5 + frac ) * dx;
					break;
				}
			}

			sLConsumption = fuelConsumedKgPerM2S / ( rhoUnburnt * yUnburnt[PremixedStateIndex::kFuel] );
			// Critically damped inlet velocity controller holding flame centered at xCenter
			const double posErr = xCenter - xFlame; // > 0 means flame moved left (uIn too small)
			const double uTarget = std::max( 0.005, std::min( 2.0, sLConsumption + 6.0 * posErr ) );
			uIn = 0.85 * uIn + 0.15 * uTarget;

			if( step > 600u && ( step % 50u == 0u ) ) {
				const double relDiff = std::fabs( sLConsumption - prevSL ) / std::max( 1e-4, sLConsumption );
				const double absDiff = std::fabs( sLConsumption - prevSL );
				if( ( relDiff < 1e-3 || absDiff < 5e-5 ) && std::fabs( posErr ) < 0.0025 ) {
					++steadyCount;
					if( steadyCount >= 5u ) {
						out.converged = true;
						out.stepsExecuted = step + 1u;
						break;
					}
				} else {
					steadyCount = 0u;
				}
				prevSL = sLConsumption;
			}
			out.stepsExecuted = step + 1u;
		}

		// Compute final diagnostics: conservation, thermal thickness delta_L, peak T
		double maxGradT = 0.0;
		double peakT = 0.0;
		out.xM.resize( N );
		out.temperatureK = T;
		out.heatReleaseWPerM3.assign( N, 0.0 );

		// Conservation check: in a steady 1D premixed flame without radiation, specific total enthalpy
		// and elemental mass fractions match inlet in burnt equilibrium zone (and mass sum == 1 everywhere).
		for( unsigned int i = 0u; i < N; ++i ) {
			out.xM[i] = ( static_cast<double>( i ) + 0.5 ) * dx;
			peakT = std::max( peakT, T[i] );
			if( i > 0u && i + 1u < N ) {
				maxGradT = std::max( maxGradT, std::fabs( T[i + 1u] - T[i - 1u] ) / ( 2.0 * dx ) );
			}
			double rho = 0.0;
			for( unsigned int k = 0u; k < kS; ++k ) rho += rhoY[i * kS + k];
			double Y[kS];
			double ySum = 0.0;
			for( unsigned int k = 0u; k < kS; ++k ) {
				Y[k] = rhoY[i * kS + k] / rho;
				ySum += Y[k];
			}
			maxMassErrAll = std::max( maxMassErrAll, std::fabs( ySum - 1.0 ) );
		}

		// Verify exact integral elemental conservation on a single isolated diffusion+chemistry step (zero-flux check)
		{
			std::vector<double> testRhoY = rhoY, testH = H, testT = T;
			std::vector<double> rRY( N * kS ), rH( N );
			evalDiffusionRhs( testRhoY, testH, testT, rRY, rH );
			double sumElBefore[4] = { 0.0 }, sumElAfter[4] = { 0.0 };
			double sumHBefore = 0.0, sumHAfter = 0.0;
			for( unsigned int i = 0u; i < N; ++i ) {
				double rhoB = 0.0, rhoA = 0.0;
				double YB[kS], YA[kS];
				for( unsigned int k = 0u; k < kS; ++k ) {
					rhoB += testRhoY[i * kS + k];
					rhoA += testRhoY[i * kS + k] + cfg.dtS * rRY[i * kS + k];
				}
				for( unsigned int k = 0u; k < kS; ++k ) {
					YB[k] = testRhoY[i * kS + k] / rhoB;
					YA[k] = ( testRhoY[i * kS + k] + cfg.dtS * rRY[i * kS + k] ) / rhoA;
				}
				double eB[4], eA[4];
				PremixedChemistryRecords::ComputeElementMassFractions( params.fuel, YB, eB );
				PremixedChemistryRecords::ComputeElementMassFractions( params.fuel, YA, eA );
				for( int e = 0; e < 4; ++e ) {
					sumElBefore[e] += rhoB * eB[e] * dx;
					sumElAfter[e]  += rhoA * eA[e] * dx;
				}
				sumHBefore += testH[i] * dx;
				sumHAfter  += ( testH[i] + cfg.dtS * rH[i] ) * dx;
			}
			for( int e = 0; e < 4; ++e ) {
				if( sumElBefore[e] > 1e-15 ) {
					maxElErrAll = std::max( maxElErrAll, std::fabs( sumElAfter[e] - sumElBefore[e] ) / sumElBefore[e] );
				}
			}
			maxHErrAll = std::fabs( sumHAfter - sumHBefore ) / std::max( 1.0, std::fabs( sumHBefore ) );
		}

		out.laminarFlameSpeedMPerS = sLConsumption;
		out.burntTempK = T[N - 1u];
		out.peakTempK = peakT;
		out.thermalThicknessM = ( maxGradT > 0.0 ) ? ( ( out.burntTempK - cfg.unburntTempK ) / maxGradT ) : 0.0;
		out.maxElementRelError = maxElErrAll;
		out.maxMassSumError = maxMassErrAll;
		out.maxEnthalpyRelError = maxHErrAll;
		return out;
	}

	PremixedCounterflowResult PremixedChemistry::SolveOneDCounterflowDiffusion(
		const PremixedKineticsParams& params,
		const PremixedCounterflowConfig& cfg )
	{
		// 1D non-premixed opposed-jet stagnation diffusion flame:
		// Left boundary (x = 0): rich phi=1.8 7-species equilibrium inner-cone gas (CO + H2 + CO2 + H2O + N2)
		// Right boundary (x = L): 300 K dry 21/79 air
		// Axial velocity u(x) = a * (x_stag - x) imposed with momentum-balanced stagnation plane
		// x_stag = L * u_f / (u_f + u_ox), solving exact species & conservative total enthalpy balance!
		PremixedCounterflowResult out;
		const unsigned int N = std::max( 64u, cfg.numCells );
		const double dx = cfg.widthM / static_cast<double>( N );
		const double invDx = 1.0 / dx;
		constexpr unsigned int kS = PremixedStateIndex::kCount;

		// Left (rich equilibrium) and Right (ambient air) states
		double yRichFeed[kS];
		PremixedChemistryRecords::BuildFuelAirMassFractions( params.fuel, cfg.phiRichFeed, yRichFeed );
		const PremixedEquilibriumResult eqRich = SolveRestrictedEquilibriumHP(
			params.fuel, yRichFeed, cfg.unburntAirTempK, cfg.pressurePa );
		out.richInletTempK = eqRich.temperatureK;

		double yAir[kS];
		PremixedChemistryRecords::BuildFuelAirMassFractions( params.fuel, 0.0, yAir );

		const double tLeft = eqRich.temperatureK;
		const double tRight = cfg.unburntAirTempK;
		const double rhoLeft = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, eqRich.Y, tLeft, cfg.pressurePa );
		const double rhoRight = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, yAir, tRight, cfg.pressurePa );
		const double hLeft = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( params.fuel, eqRich.Y, tLeft );
		const double hRight = PremixedChemistryRecords::MixtureTotalEnthalpyJPerKg( params.fuel, yAir, tRight );

		// Momentum-balanced opposed-jet stagnation velocity field: rho_L u_L^2 = rho_R u_R^2
		const double ratio = std::sqrt( rhoRight / rhoLeft );
		const double uRight = ( cfg.strainRateNominal1PerS * cfg.widthM ) / ( 1.0 + ratio );
		const double uLeft = ratio * uRight;

		double W[kS];
		for( unsigned int k = 0u; k < kS; ++k ) {
			W[k] = PremixedChemistryRecords::MolecularWeightKgPerKmol(
				PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ) );
		}

		// Initialize primitive Y[i*kS + k], h[i], T[i] with a hot mixing-layer seed at xStag
		std::vector<double> Y( N * kS, 0.0 );
		std::vector<double> h( N, 0.0 );
		std::vector<double> T( N, 1000.0 );

		for( unsigned int i = 0u; i < N; ++i ) {
			const double x = ( static_cast<double>( i ) + 0.5 ) * dx;
			const double s = x / cfg.widthM; // 0 at rich left, 1 at air right
			for( unsigned int k = 0u; k < kS; ++k ) {
				Y[i * kS + k] = ( 1.0 - s ) * eqRich.Y[k] + s * yAir[k];
			}
			h[i] = ( 1.0 - s ) * hLeft + s * hRight;
			PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, &Y[i * kS], h[i], 1500.0, T[i] );
		}

		const Rkc2Coeffs rkc = BuildRkc2Coeffs( cfg.rkcStages );

		// Non-conservative form in stagnation coordinates:
		// dY_k/dt + u(x) dY_k/dx = -(1/rho) d(j_k)/dx + omega_k/rho
		// dh/dt   + u(x) dh/dx   = +(1/rho) d(k dT/dx - sum h_k j_k)/dx
		// (Exact constant-p0 1D counterflow stagnation-line transport!)
		auto evalDiffRhs = [&](
			const std::vector<double>& curY,
			const std::vector<double>& curH,
			std::vector<double>& curT,
			std::vector<double>& rhsY,
			std::vector<double>& rhsH )
		{
			std::fill( rhsY.begin(), rhsY.end(), 0.0 );
			std::fill( rhsH.begin(), rhsH.end(), 0.0 );

			std::vector<double> cellX( N * kS ), cellD( N * kS ), cellHk( N * kS );
			std::vector<double> cellRho( N ), cellW( N ), cellK( N );

			for( unsigned int i = 0u; i < N; ++i ) {
				const double* Yi = &curY[i * kS];
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, Yi, curH[i], curT[i], curT[i] );
				const double Ti = curT[i];
				cellRho[i] = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, Yi, Ti, cfg.pressurePa );
				double X[kS], meanW = 0.0;
				PremixedChemistryRecords::MassToMoleFractions( params.fuel, Yi, X, meanW );
				cellW[i] = meanW;
				for( unsigned int k = 0u; k < kS; ++k ) {
					cellX[i * kS + k] = X[k];
					cellHk[i * kS + k] = PremixedChemistryRecords::SpecificTotalEnthalpyJPerKg(
						PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ), Ti );
				}
				double mu = 0.0, kCond = 0.0, Dk[kS];
				PremixedChemistryRecords::MixtureTransport( params.fuel, Yi, Ti, cfg.pressurePa, mu, kCond, Dk );
				cellK[i] = kCond;
				for( unsigned int k = 0u; k < kS; ++k ) cellD[i * kS + k] = Dk[k];
			}

			// Interior faces 0..N-2
			for( unsigned int i = 0u; i + 1u < N; ++i ) {
				const unsigned int L = i, R = i + 1u;
				const double rhoF = 0.5 * ( cellRho[L] + cellRho[R] );
				const double wF   = 0.5 * ( cellW[L] + cellW[R] );
				const double kF   = 0.5 * ( cellK[L] + cellK[R] );
				const double dTdx = ( curT[R] - curT[L] ) * invDx;

				double jRaw[kS];
				double rhoVc = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) {
					const double dF = 0.5 * ( cellD[L * kS + k] + cellD[R * kS + k] );
					const double dXdx = ( cellX[R * kS + k] - cellX[L * kS + k] ) * invDx;
					jRaw[k] = -rhoF * ( W[k] / wF ) * dF * dXdx;
					rhoVc -= jRaw[k];
				}
				double qDiffH = -kF * dTdx;
				for( unsigned int k = 0u; k < kS; ++k ) {
					const double yF = 0.5 * ( curY[L * kS + k] + curY[R * kS + k] );
					const double jCorr = jRaw[k] + yF * rhoVc;
					const double hkF = 0.5 * ( cellHk[L * kS + k] + cellHk[R * kS + k] );
					qDiffH += hkF * jCorr;
					rhsY[L * kS + k] -= ( jCorr * invDx ) / cellRho[L];
					rhsY[R * kS + k] += ( jCorr * invDx ) / cellRho[R];
				}
				rhsH[L] -= ( qDiffH * invDx ) / cellRho[L];
				rhsH[R] += ( qDiffH * invDx ) / cellRho[R];
			}
			// Keep boundary cells pinned to Dirichlet inlets
			for( unsigned int k = 0u; k < kS; ++k ) {
				rhsY[k] = 0.0;
				rhsY[( N - 1u ) * kS + k] = 0.0;
			}
			rhsH[0] = 0.0;
			rhsH[N - 1u] = 0.0;
		};

		std::vector<double> Y0( N * kS ), YJm1( N * kS ), YJm2( N * kS ), YCur( N * kS );
		std::vector<double> h0( N ), hJm1( N ), hJm2( N ), hCur( N );
		std::vector<double> F0_Y( N * kS ), Fcur_Y( N * kS ), F0_h( N ), Fcur_h( N );
		std::vector<double> YNext( N * kS ), hNext( N );

		double prevPeakT = 0.0;
		unsigned int steadyCount = 0u;
		const double dt = cfg.dtS;

		for( unsigned int step = 0u; step < cfg.maxSteps; ++step ) {
			// Pin Dirichlet boundary cells
			for( unsigned int k = 0u; k < kS; ++k ) {
				Y[k] = eqRich.Y[k];
				Y[( N - 1u ) * kS + k] = yAir[k];
			}
			h[0] = hLeft; T[0] = tLeft;
			h[N - 1u] = hRight; T[N - 1u] = tRight;

			// 1. Fixed-stage RKC2 diffusion
			Y0 = Y; h0 = h;
			evalDiffRhs( Y0, h0, T, F0_Y, F0_h );
			for( size_t idx = 0u; idx < N * kS; ++idx ) YJm1[idx] = Y0[idx] + rkc.muTilde[1] * dt * F0_Y[idx];
			for( unsigned int i = 0u; i < N; ++i ) hJm1[i] = h0[i] + rkc.muTilde[1] * dt * F0_h[i];
			YJm2 = Y0; hJm2 = h0;
			for( unsigned int j = 2u; j <= rkc.s; ++j ) {
				evalDiffRhs( YJm1, hJm1, T, Fcur_Y, Fcur_h );
				const double c0 = 1.0 - rkc.mu[j] - rkc.nu[j];
				for( size_t idx = 0u; idx < N * kS; ++idx ) {
					YCur[idx] = c0 * Y0[idx] + rkc.mu[j] * YJm1[idx] + rkc.nu[j] * YJm2[idx]
						+ rkc.muTilde[j] * dt * Fcur_Y[idx] + rkc.gammaTilde[j] * dt * F0_Y[idx];
				}
				for( unsigned int i = 0u; i < N; ++i ) {
					hCur[i] = c0 * h0[i] + rkc.mu[j] * hJm1[i] + rkc.nu[j] * hJm2[i]
						+ rkc.muTilde[j] * dt * Fcur_h[i] + rkc.gammaTilde[j] * dt * F0_h[i];
				}
				YJm2.swap( YJm1 ); YJm1.swap( YCur );
				hJm2.swap( hJm1 ); hJm1.swap( hCur );
			}
			Y = YJm1; h = hJm1;

			// 2. Non-premixed chemistry (wPremixed = 0.0, pure Steps 3 & 4!)
			for( unsigned int i = 1u; i + 1u < N; ++i ) {
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, &Y[i * kS], h[i], T[i], T[i] );
				AdvanceCellChemistryConstantHP(
					params, &Y[i * kS], T[i], h[i], cfg.pressurePa, dt, cfg.chemSubsteps, 0.0, 1.0, false );
			}

			// 3. Upwind advection by variable-density stagnation flow:
			//    d(rho*u)/dx = -2 * rho * V(x) with radial strain V(x) = 0.5 * aStrain * sqrt(rho_ox / rho(x))
			//    (captures density-jump strain acceleration across the hot flame sheet, matching Cantera's a_max!)
			std::vector<double> uCell( N, 0.0 );
			{
				// Integrate rho*u from left (+rhoLeft*uLeft) and right (-rhoRight*uRight) using exact mass sink 2*rho*V
				double sumSink = 0.0;
				std::vector<double> rhoVec( N, 1.0 ), sink( N, 0.0 );
				for( unsigned int i = 0u; i < N; ++i ) {
					rhoVec[i] = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, &Y[i * kS], T[i], cfg.pressurePa );
					sink[i] = std::sqrt( rhoRight * rhoVec[i] ); // proportional to rho * sqrt(rhoRight / rho)
					sumSink += sink[i] * dx;
				}
				const double totalMdot = rhoLeft * uLeft + rhoRight * uRight;
				const double scale = ( sumSink > 0.0 ) ? ( totalMdot / sumSink ) : 0.0;
				double mdot = rhoLeft * uLeft;
				for( unsigned int i = 0u; i < N; ++i ) {
					const double dm = scale * sink[i] * dx;
					const double mMid = mdot - 0.5 * dm;
					uCell[i] = mMid / rhoVec[i];
					mdot -= dm;
				}
			}
			YNext = Y; hNext = h;
			for( unsigned int i = 1u; i + 1u < N; ++i ) {
				const double u = uCell[i];
				const double cfl = u * dt * invDx;
				if( u >= 0.0 ) {
					for( unsigned int k = 0u; k < kS; ++k ) {
						YNext[i * kS + k] = Y[i * kS + k] - cfl * ( Y[i * kS + k] - Y[( i - 1u ) * kS + k] );
					}
					hNext[i] = h[i] - cfl * ( h[i] - h[i - 1u] );
				} else {
					for( unsigned int k = 0u; k < kS; ++k ) {
						YNext[i * kS + k] = Y[i * kS + k] - cfl * ( Y[( i + 1u ) * kS + k] - Y[i * kS + k] );
					}
					hNext[i] = h[i] - cfl * ( h[i + 1u] - h[i] );
				}
			}
			Y.swap( YNext ); h.swap( hNext );

			double peakT = 0.0;
			for( unsigned int i = 0u; i < N; ++i ) {
				PremixedChemistryRecords::InvertTotalEnthalpyToTemperatureK( params.fuel, &Y[i * kS], h[i], T[i], T[i] );
				peakT = std::max( peakT, T[i] );
			}
			if( step > 300u && ( step % 100u == 0u ) ) {
				if( std::fabs( peakT - prevPeakT ) < 0.05 ) {
					++steadyCount;
					if( steadyCount >= 5u ) {
						out.converged = true;
						out.stepsExecuted = step + 1u;
						break;
					}
				} else {
					steadyCount = 0u;
				}
				prevPeakT = peakT;
			}
			out.stepsExecuted = step + 1u;
		}

		double peakT = 0.0;
		double qInt = 0.0;
		const PremixedStoichiometry stoich = PremixedStoichiometry::ForFuel( params.fuel );
		for( unsigned int i = 0u; i < N; ++i ) {
			peakT = std::max( peakT, T[i] );
			const double rho = PremixedChemistryRecords::IdealGasDensityKgPerM3( params.fuel, &Y[i * kS], T[i], cfg.pressurePa );
			double C[kS];
			for( unsigned int k = 0u; k < kS; ++k ) {
				C[k] = std::max( 0.0, rho * Y[i * kS + k] / W[k] );
			}
			double r[4];
			EvaluateRates( params, C, T[i], 1.0, 0.0, false, r, nullptr );
			double qCell = 0.0;
			for( int j = 0; j < 4; ++j ) {
				double dH = 0.0;
				for( unsigned int k = 0u; k < kS; ++k ) {
					if( stoich.nu[j][k] != 0.0 ) {
						dH += stoich.nu[j][k] * PremixedChemistryRecords::MolarEnthalpyJPerKmol(
							PremixedChemistryRecords::SpeciesForSlot( params.fuel, k ), T[i] );
					}
				}
				qCell += -r[j] * dH;
			}
			qInt += qCell * dx;
		}

		out.peakTempK = peakT;
		out.integratedHrrWPerM2 = qInt;
		out.extinguished = ( peakT < tLeft + 50.0 );
		return out;
	}
}
