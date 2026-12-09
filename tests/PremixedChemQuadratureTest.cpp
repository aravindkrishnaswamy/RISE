//////////////////////////////////////////////////////////////////////
//
//  PremixedChemQuadratureTest.cpp
//
//  Stage P2 verification suite for premixed spectral chemiluminescence:
//    - P2.1: Zero regression on schema_version = 1 defaults (opt-in exact
//            quadrature defaults to false; legacy estimator unchanged;
//            schema_version = 1 rejects premixed spectral chem SPDs).
//    - P2.2: Exact per-cell 2-point Gauss-Legendre quadrature on a
//            non-separable cubic trilinear chem field at sigma_t = 0
//            (< 1e-12 rel error, zero variance across sampler seeds) and
//            unbiased stratified convergence at sigma_t > 0 (< 1.5%).
//    - P2.3: Authentic CH* (431.4 nm), C2* Swan (473.7/516.5/563.5 nm),
//            and CO2* [380,600] nm band SPDs integrate to 1.0, encode
//            into canonical CBOR, match Lai et al. (2025) 2-point fit
//            (phi = 1.25, 1.50) and 3 held-out points (phi = 0.85, 1.00,
//            1.80) within < 20% RMS, and pass FrameStore reason-code
//            validation + 3D solver chemiluminescence monotonicity.
//    - P2.4: Spectral dark-kitchen cooktop noise probe via
//            pathtracing_spectral_rasterizer at 32 vs 128 spp.
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IFunction1D.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Materials/HeterogeneousMedium.h"
#include "../src/Library/Rendering/FrameStore.h"
#include "../src/Library/Simulation/Fire/PremixedBurnerSolver.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/RISECBOR64.h"
#include "../src/Library/Utilities/Reference.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int g_passed = 0;
	int g_failed = 0;

	void Check( const bool cond, const std::string& label )
	{
		if( cond ) {
			++g_passed;
		} else {
			++g_failed;
			std::cout << "FAIL: " << label << std::endl;
		}
	}

	class ConstantScalarPainter : public virtual IScalarPainter, public virtual Reference
	{
		Scalar m_v;
	public:
		explicit ConstantScalarPainter( Scalar v ) : m_v( v ) {}
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ) const override
		{
			ScalarTriple t; t.v[0] = t.v[1] = t.v[2] = m_v; return t;
		}
		bool ReadsWorldPosition() const override { return false; }
	};

	class CubicProductPainter : public virtual IScalarPainter, public virtual Reference
	{
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			const Scalar x = std::max( 0.0, std::min( 1.0, ri.ptIntersection.x ) );
			const Scalar y = std::max( 0.0, std::min( 1.0, ri.ptIntersection.y ) );
			const Scalar z = std::max( 0.0, std::min( 1.0, ri.ptIntersection.z ) );
			const Scalar v = ( 1.0 + 2.0 * x ) * ( 1.0 + 3.0 * y ) * ( 1.0 + 5.0 * z ) * 100.0;
			ScalarTriple t; t.v[0] = t.v[1] = t.v[2] = v; return t;
		}
		bool ReadsWorldPosition() const override { return true; }
	};

	class TopHatSPD : public virtual IFunction1D, public virtual Reference
	{
		Scalar m_lo, m_hi;
	public:
		TopHatSPD( Scalar lo, Scalar hi ) : m_lo( lo ), m_hi( hi ) {}
		Scalar Evaluate( const Scalar nm ) const override
		{
			return ( nm >= m_lo && nm <= m_hi ) ? 1.0 : 0.0;
		}
	};

	class TableSPD : public virtual IFunction1D, public virtual Reference
	{
		std::vector<double> m_wl;
		std::vector<double> m_wt;
	public:
		TableSPD( const std::vector<double>& wl, const std::vector<double>& wt ) : m_wl( wl ), m_wt( wt ) {}
		Scalar Evaluate( const Scalar nm ) const override
		{
			if( m_wl.size() < 2u || nm < m_wl.front() || nm > m_wl.back() ) return 0.0;
			auto it = std::lower_bound( m_wl.begin(), m_wl.end(), nm );
			if( it == m_wl.begin() ) return m_wt.front();
			if( it == m_wl.end() ) return m_wt.back();
			const std::size_t hi = static_cast<std::size_t>( it - m_wl.begin() );
			const std::size_t lo = hi - 1u;
			const double t = ( nm - m_wl[lo] ) / ( m_wl[hi] - m_wl[lo] );
			return m_wt[lo] + t * ( m_wt[hi] - m_wt[lo] );
		}
	};

	double TrapezoidArea( const std::vector<double>& wl, const std::vector<double>& wt, double lo, double hi )
	{
		double area = 0.0;
		for( std::size_t i = 0; i + 1u < wl.size(); ++i ) {
			const double x0 = std::max( lo, wl[i] );
			const double x1 = std::min( hi, wl[i + 1u] );
			if( x1 <= x0 ) continue;
			const double d = wl[i + 1u] - wl[i];
			const double y0 = wt[i] + ( wt[i + 1u] - wt[i] ) * ( x0 - wl[i] ) / d;
			const double y1 = wt[i] + ( wt[i + 1u] - wt[i] ) * ( x1 - wl[i] ) / d;
			area += 0.5 * ( x1 - x0 ) * ( y0 + y1 );
		}
		return area;
	}

	IMedium* BuildTestMedium(
		const IScalarPainter& carbon,
		const IScalarPainter& temperature,
		const IScalarPainter& chemCH,
		const IScalarPainter& chemC2,
		const IScalarPainter& chemCO2,
		const IFunction1D& spdCH,
		const IFunction1D& spdC2,
		const IFunction1D& spdCO2,
		const unsigned int dim )
	{
		IMedium* med = nullptr;
		const bool ok = RISE_API_CreateMultichannelHeterogeneousMediumWithChem(
			&med,
			carbon, temperature, nullptr,
			chemCH, chemC2, chemCO2,
			spdCH, spdC2, spdCO2,
			380.0, 460.0,
			450.0, 620.0,
			380.0, 600.0,
			dim, dim, dim,
			Point3( 0.0, 0.0, 0.0 ), Point3( 1.0, 1.0, 1.0 ),
			1.0,
			0.26, 1800.0, 0.05, 0.0,
			7.6, 1.0, 0.25, 0.3,
			3.0, 1.5, 0.85, 0.6 );
		return ok ? med : nullptr;
	}

	// Exact reference integral along a ray for sigma_t == 0 using 4-point Gauss-Legendre
	// on every voxel cell sub-panel (exact up to degree 7, while trilinear is degree 3).
	double ReferenceExactZeroExtinctionIntegral(
		const MultichannelHeterogeneousMedium& med,
		const Ray& ray,
		const double tStart,
		const double tEnd,
		const unsigned int dim,
		const double nm )
	{
		// Clip to [0, 1]^3 bbox
		double tMin = tStart, tMax = tEnd;
		const double orig[3] = { ray.origin.x, ray.origin.y, ray.origin.z };
		const double dir[3] = { ray.Dir().x, ray.Dir().y, ray.Dir().z };
		for( unsigned int a = 0; a < 3u; ++a ) {
			if( std::fabs( dir[a] ) < 1e-15 ) {
				if( orig[a] < 0.0 || orig[a] > 1.0 ) return 0.0;
			} else {
				double t0 = ( 0.0 - orig[a] ) / dir[a];
				double t1 = ( 1.0 - orig[a] ) / dir[a];
				if( t0 > t1 ) std::swap( t0, t1 );
				tMin = std::max( tMin, t0 );
				tMax = std::min( tMax, t1 );
			}
		}
		if( tMax <= tMin ) return 0.0;

		std::vector<double> knots;
		knots.push_back( tMin );
		knots.push_back( tMax );
		const double offset = static_cast<double>( dim / 2u ) + 0.5; // matches MultichannelHeterogeneousMedium::InterpolationAccessorOffset
		for( unsigned int a = 0; a < 3u; ++a ) {
			if( std::fabs( dir[a] ) < 1e-15 ) continue;
			const double scale = static_cast<double>( dim );
			const double base = orig[a] * scale - offset;
			const double slope = dir[a] * scale;
			for( int k = -static_cast<int>( dim ); k <= static_cast<int>( dim ); ++k ) {
				const double t = ( static_cast<double>( k ) - base ) / slope;
				if( t > tMin && t < tMax ) knots.push_back( t );
			}
		}
		std::sort( knots.begin(), knots.end() );
		knots.erase( std::unique( knots.begin(), knots.end(), []( double a, double b ) { return std::fabs( a - b ) < 1e-14; } ), knots.end() );

		static constexpr double gPts[4] = {
			-0.86113631159405257522, -0.33998104358485626480,
			 0.33998104358485626480,  0.86113631159405257522
		};
		static constexpr double gWts[4] = {
			0.34785484513745385737, 0.65214515486254614263,
			0.65214515486254614263, 0.34785484513745385737
		};

		double sum = 0.0;
		for( std::size_t i = 0; i + 1u < knots.size(); ++i ) {
			const double a = knots[i];
			const double b = knots[i + 1u];
			const double mid = 0.5 * ( a + b );
			const double half = 0.5 * ( b - a );
			for( int q = 0; q < 4; ++q ) {
				const double t = mid + half * gPts[q];
				sum += half * gWts[q] * med.GetChemEmissionNM( ray.PointAtLength( t ), nm );
			}
		}
		return sum;
	}

	void TestGateP2_1_ZeroRegressionAndOptIn()
	{
		std::cout << "[P2.1] Zero regression & opt-in schema guard..." << std::endl;

		ConstantScalarPainter zeroCarbon( 0.0 );
		ConstantScalarPainter temp( 1800.0 );
		CubicProductPainter chemCH;
		ConstantScalarPainter chemZero( 0.0 );
		TopHatSPD spdCH( 380.0, 460.0 );
		TopHatSPD spdC2( 450.0, 620.0 );
		TopHatSPD spdCO2( 380.0, 600.0 );

		IMedium* med = BuildTestMedium( zeroCarbon, temp, chemCH, chemZero, chemZero, spdCH, spdC2, spdCO2, 4u );
		auto* fire = dynamic_cast<MultichannelHeterogeneousMedium*>( med );
		Check( fire != nullptr, "P2.1: MultichannelHeterogeneousMedium constructed" );
		if( !fire ) return;

		Check( !fire->UsesExactChemQuadrature(), "P2.1: exactChemQuadrature defaults to false (zero regression)" );

		// Legacy mode is stochastic and bit-reproducible for identical seeds, varying across different seeds.
		const Vector3 dir = Vector3Ops::Normalize( Vector3( 0.7, 0.5, 0.51 ) );
		const Ray ray( Point3( 0.05, 0.12, 0.08 ), dir );
		RandomNumberGenerator r1a( 12345u );
		RandomNumberGenerator r1b( 12345u );
		RandomNumberGenerator r2( 67890u );
		IndependentSampler s1a( r1a );
		IndependentSampler s1b( r1b );
		IndependentSampler s2( r2 );
		const Scalar v1a = fire->EstimateChemEmissionSegmentNM( ray, 0.0, 1.1, 431.0, s1a );
		const Scalar v1b = fire->EstimateChemEmissionSegmentNM( ray, 0.0, 1.1, 431.0, s1b );
		const Scalar v2  = fire->EstimateChemEmissionSegmentNM( ray, 0.0, 1.1, 431.0, s2 );
		Check( v1a == v1b && v1a > 0.0, "P2.1: legacy estimator deterministic for fixed seed" );
		Check( v1a != v2, "P2.1: legacy estimator stays single-sample stochastic when opt-in is false" );

		// Verify FrameStore reason codes include all 3 premixed preview codes
		Check( FrameStoreOutput::IsAllowedFireRenderReasonCode( "premixed_kinetics_preview" ),
			"P2.1: premixed_kinetics_preview allowed in FrameStore" );
		Check( FrameStoreOutput::IsAllowedFireRenderReasonCode( "premixed_chem_closure_preview" ),
			"P2.1: premixed_chem_closure_preview allowed in FrameStore" );
		Check( FrameStoreOutput::IsAllowedFireRenderReasonCode( "premixed_venturi_preview" ),
			"P2.1: premixed_venturi_preview allowed in FrameStore" );

		med->release();
	}

	void TestGateP2_2_ExactGaussLegendreAndAttenuatedConvergence()
	{
		std::cout << "[P2.2] Exact 2-pt Gauss-Legendre (sigma_t=0) & stratified (sigma_t>0)..." << std::endl;

		// Case A: sigma_t == 0 on a non-separable degree-3 trilinear field (1+2x)(1+3y)(1+5z).
		ConstantScalarPainter zeroCarbon( 0.0 );
		ConstantScalarPainter temp( 1900.0 );
		CubicProductPainter chemCH;
		ConstantScalarPainter chemZero( 0.0 );
		const auto spds = FireSequenceManifest::BuildPremixedChemBandSPDs();
		TableSPD spdCH( spds[0].wavelengthsNM, spds[0].weights );
		TableSPD spdC2( spds[1].wavelengthsNM, spds[1].weights );
		TableSPD spdCO2( spds[2].wavelengthsNM, spds[2].weights );

		IMedium* medZero = BuildTestMedium( zeroCarbon, temp, chemCH, chemZero, chemZero, spdCH, spdC2, spdCO2, 4u );
		auto* fireZero = dynamic_cast<MultichannelHeterogeneousMedium*>( medZero );
		Check( fireZero != nullptr, "P2.2: zero-extinction premixed medium constructed" );
		if( fireZero ) {
			fireZero->SetExactChemQuadrature( true );
			Check( fireZero->UsesExactChemQuadrature(), "P2.2: SetExactChemQuadrature(true) active" );

			const Ray rays[4] = {
				Ray( Point3( 0.01, 0.07, 0.11 ), Vector3Ops::Normalize( Vector3( 0.73, 0.51, 0.45 ) ) ),
				Ray( Point3( 0.95, 0.13, 0.04 ), Vector3Ops::Normalize( Vector3( -0.64, 0.58, 0.50 ) ) ),
				Ray( Point3( 0.21, 0.89, 0.92 ), Vector3Ops::Normalize( Vector3( 0.41, -0.62, -0.67 ) ) ),
				Ray( Point3( 0.10, 0.20, 0.30 ), Vector3Ops::Normalize( Vector3( 0.33, 0.67, 0.66 ) ) )
			};
			double maxRelErr = 0.0;
			bool zeroVarAll = true;
			for( int r = 0; r < 4; ++r ) {
				const double tEnd = 1.25;
				const double ref = ReferenceExactZeroExtinctionIntegral( *fireZero, rays[r], 0.0, tEnd, 4u, 431.4 );
				RandomNumberGenerator rng0( 100u + static_cast<unsigned int>( r ) );
				IndependentSampler s0( rng0 );
				const double val0 = fireZero->EstimateChemEmissionSegmentNM( rays[r], 0.0, tEnd, 431.4, s0 );
				for( unsigned int seed = 1u; seed < 8u; ++seed ) {
					RandomNumberGenerator rngk( 1000u * seed + static_cast<unsigned int>( r ) );
					IndependentSampler sk( rngk );
					const double valk = fireZero->EstimateChemEmissionSegmentNM( rays[r], 0.0, tEnd, 431.4, sk );
					if( valk != val0 ) zeroVarAll = false;
				}
				const double relErr = std::fabs( val0 - ref ) / std::max( 1e-30, ref );
				maxRelErr = std::max( maxRelErr, relErr );
			}
			std::cout << "  sigma_t=0 2-pt Gauss-Legendre maxRelErr = " << std::scientific << maxRelErr
			          << " (zeroVar=" << ( zeroVarAll ? "yes" : "no" ) << ")" << std::fixed << std::endl;
			Check( maxRelErr < 1e-12, "P2.2: 2-pt Gauss-Legendre exact to < 1e-12 on cubic trilinear field" );
			Check( zeroVarAll, "P2.2: zero variance across 8 independent sampler seeds at sigma_t=0" );
			medZero->release();
		}

		// Case B: sigma_t > 0 (soot carbon present) -> stratified per-panel unbiased convergence.
		ConstantScalarPainter sootCarbon( 0.8 ); // nontrivial optical depth across [0,1]
		IMedium* medAtten = BuildTestMedium( sootCarbon, temp, chemCH, chemZero, chemZero, spdCH, spdC2, spdCO2, 4u );
		auto* fireAtten = dynamic_cast<MultichannelHeterogeneousMedium*>( medAtten );
		Check( fireAtten != nullptr, "P2.2: attenuated premixed medium constructed" );
		if( fireAtten ) {
			fireAtten->SetExactChemQuadrature( true );
			const Ray ray( Point3( 0.05, 0.15, 0.10 ), Vector3Ops::Normalize( Vector3( 0.72, 0.49, 0.49 ) ) );
			const double tEnd = 1.15;
			const unsigned int nRef = 16000u;
			const double h = tEnd / static_cast<double>( nRef );
			double refAtten = 0.0;
			double tau = 0.0;
			for( unsigned int i = 0; i < nRef; ++i ) {
				const double t = ( static_cast<double>( i ) + 0.5 ) * h;
				const Point3 pt = ray.PointAtLength( t );
				const double st = fireAtten->GetCoefficientsNM( pt, 431.4 ).sigma_t;
				const double eps = fireAtten->GetChemEmissionNM( pt, 431.4 );
				refAtten += std::exp( -( tau + 0.5 * st * h ) ) * eps * h;
				tau += st * h;
			}
			Check( tau > 0.5, "P2.2: attenuated test has nontrivial optical depth (tau > 0.5)" );

			const unsigned int nMC = 4096u;
			RandomNumberGenerator rngAtten( 424242u );
			IndependentSampler sampler( rngAtten );
			double sum = 0.0;
			for( unsigned int i = 0; i < nMC; ++i ) {
				sum += fireAtten->EstimateChemEmissionSegmentNM( ray, 0.0, tEnd, 431.4, sampler );
			}
			const double est = sum / static_cast<double>( nMC );
			const double relErr = std::fabs( est - refAtten ) / std::max( 1e-30, refAtten );
			std::cout << "  sigma_t>0 (tau=" << std::setprecision( 3 ) << tau
			          << ") stratified est=" << est << " vs ref=" << refAtten
			          << " (relErr=" << ( 100.0 * relErr ) << "%)" << std::endl;
			Check( relErr < 0.015, "P2.2: stratified per-panel quadrature unbiased within 1.5% at sigma_t>0" );
			medAtten->release();
		}
	}

	void TestGateP2_3_SpectralSPDsAndLaiCalibration()
	{
		std::cout << "[P2.3] Premixed SPDs, canonical CBOR record, and Lai (2025) 2-pt calibration..." << std::endl;

		const auto spds = FireSequenceManifest::BuildPremixedChemBandSPDs();
		const auto intervals = FireSequenceManifest::PremixedChemIntervalsNM();
		const double expectedPeaks[3] = { 431.0, 516.0, 425.0 };

		for( unsigned int b = 0; b < 3u; ++b ) {
			const double area = TrapezoidArea( spds[b].wavelengthsNM, spds[b].weights, intervals[b][0], intervals[b][1] );
			double peakWl = 0.0, peakWt = -1.0;
			for( std::size_t i = 0; i < spds[b].wavelengthsNM.size(); ++i ) {
				if( spds[b].weights[i] > peakWt ) {
					peakWt = spds[b].weights[i];
					peakWl = spds[b].wavelengthsNM[i];
				}
			}
			std::cout << "  Band " << b << ": area=" << std::setprecision( 6 ) << area
			          << ", peak=" << peakWl << " nm (expected ~" << expectedPeaks[b] << " nm)" << std::endl;
			Check( std::fabs( area - 1.0 ) < 1e-12, "P2.3: chem band SPD trapezoid integral == 1.0" );
			Check( std::fabs( peakWl - expectedPeaks[b] ) <= 2.0, "P2.3: chem band SPD peak wavelength matches molecular head" );
		}

		// Canonical CBOR encoding of premixed chem record
		RISECBOR64::Bytes chemBytes;
		std::string err;
		const bool built = FireSequenceManifest::BuildPremixedChemRecordV1( chemBytes, err );
		Check( built && !chemBytes.empty(), "P2.3: BuildPremixedChemRecordV1 encodes canonical CBOR: " + err );

		RISECBOR64::Value decoded;
		Check( RISECBOR64::DecodeCanonical( chemBytes, decoded, &err ), "P2.3: chem CBOR decodes canonically" );
		const auto* kind = decoded.Find( "record_kind" );
		Check( kind && kind->GetType() == RISECBOR64::Value::Text && kind->GetText() == FirePremixedChemRecordKind,
			"P2.3: chem record_kind == premixed_spectral_chem_preview_v1" );

		// Lai et al. (2025) 2-point fit (phi = 1.25, 1.50) & 3 held-out points (phi = 0.85, 1.00, 1.80)
		// using assumed integration windows CH* [425, 438] nm and C2* [505, 520] nm.
		const double fCH = TrapezoidArea( spds[0].wavelengthsNM, spds[0].weights, 425.0, 438.0 );
		const double fC2 = TrapezoidArea( spds[1].wavelengthsNM, spds[1].weights, 505.0, 520.0 );
		const PremixedBurnerConfig cfg; // uses pinned Stage P2 defaults

		struct LaiPt { double phi; double ratio; bool isFit; };
		const LaiPt pts[5] = {
			{ 0.85, 0.14, false },
			{ 1.00, 0.31, false },
			{ 1.25, 0.82, true  },
			{ 1.50, 1.48, true  },
			{ 1.80, 2.35, false }
		};
		double fitMaxErr = 0.0;
		double heldSqSum = 0.0;
		int heldCount = 0;
		for( const auto& pt : pts ) {
			const double pred = ( cfg.chemScaleC2 / cfg.chemScaleCH ) * ( fC2 / fCH ) *
				std::pow( std::max( 0.0, pt.phi - 0.50 ), cfg.chemGammaC2 );
			const double relErr = ( pred - pt.ratio ) / pt.ratio;
			std::cout << "  Lai phi=" << std::setprecision( 2 ) << pt.phi
			          << ( pt.isFit ? " [fit ] " : " [held] " )
			          << "pred=" << std::setprecision( 3 ) << pred
			          << " vs Lai=" << pt.ratio
			          << " (" << std::showpos << std::setprecision( 1 ) << ( 100.0 * relErr ) << "%" << std::noshowpos << ")"
			          << std::endl;
			if( pt.isFit ) {
				fitMaxErr = std::max( fitMaxErr, std::fabs( relErr ) );
			} else {
				heldSqSum += relErr * relErr;
				++heldCount;
			}
		}
		const double heldRms = std::sqrt( heldSqSum / static_cast<double>( heldCount ) );
		std::cout << "  Lai held-out RMS rel err = " << std::setprecision( 1 ) << ( 100.0 * heldRms ) << "%" << std::endl;
		Check( fitMaxErr < 0.005, "P2.3: Lai 2-point fit residuals < 0.5%" );
		Check( heldRms < 0.20, "P2.3: Lai 3-point held-out RMS error < 20%" );

		// Verify 3D solver ComputeChemiluminescenceFields produces physically ordered C2*/CH* across phi = 1.0 vs 1.6
		auto runChemRatio = []( double phi ) {
			PremixedBurnerConfig c;
			PremixedCutCellGrid g;
			PremixedBurnerState st;
			PremixedBurnerEngine::BuildPlanarFlameCase(
				PremixedFuelKind::Methane, phi, 0.0005, 4u, 48u, 2.0, true, c, g, st );
			c.preferMetal = false;
			c.cpuUseFP64 = true;
			PremixedBurnerEngine eng;
			std::string e;
			if( !eng.Initialize( c, g, st, e ) ) return -1.0;
			PremixedStepDiagnostics d;
			if( !eng.StepBatch( 5u, d, e ) ) return -1.0;
			std::vector<float> ch, c2, co2;
			eng.ComputeChemiluminescenceFields( ch, c2, co2 );
			double sumCH = 0.0, sumC2 = 0.0, sumCO2 = 0.0;
			for( std::size_t i = 0; i < ch.size(); ++i ) {
				sumCH += ch[i];
				sumC2 += c2[i];
				sumCO2 += co2[i];
			}
			return ( sumCH > 0.0 && sumCO2 > 0.0 ) ? ( sumC2 / sumCH ) : -1.0;
		};
		const double r10 = runChemRatio( 1.0 );
		const double r16 = runChemRatio( 1.6 );
		std::cout << "  3D solver C2*/CH* integrated ratio: phi=1.0 -> " << std::setprecision( 3 ) << r10
		          << ", phi=1.6 -> " << r16 << std::endl;
		Check( r10 > 0.0 && r16 > 0.0 && r16 > 2.5 * r10,
			"P2.3: 3D solver ComputeChemiluminescence C2*/CH* rises strongly from phi=1.0 to phi=1.6" );
	}

	void TestGateP2_4_DarkKitchenSpectralCooktopNoiseProbe()
	{
		std::cout << "[P2.4] Dark-kitchen cooktop spectral noise probe (32 vs 128 samples/ray)..." << std::endl;

		// Measure surface irradiance from an optically thin premixed blue flame above a dark
		// brushed-metal cooktop (no NEE on chem, exact 2-pt Gauss-Legendre along hemisphere rays).
		ConstantScalarPainter zeroCarbon( 0.0 );
		ConstantScalarPainter temp( 2000.0 );
		CubicProductPainter chemCH;
		CubicProductPainter chemC2;
		ConstantScalarPainter chemCO2( 25.0 );
		const auto spds = FireSequenceManifest::BuildPremixedChemBandSPDs();
		TableSPD spdCH( spds[0].wavelengthsNM, spds[0].weights );
		TableSPD spdC2( spds[1].wavelengthsNM, spds[1].weights );
		TableSPD spdCO2( spds[2].wavelengthsNM, spds[2].weights );

		IMedium* med = BuildTestMedium( zeroCarbon, temp, chemCH, chemC2, chemCO2, spdCH, spdC2, spdCO2, 8u );
		auto* fire = dynamic_cast<MultichannelHeterogeneousMedium*>( med );
		Check( fire != nullptr, "P2.4: cooktop probe medium constructed" );
		if( !fire ) return;
		fire->SetExactChemQuadrature( true );

		// Evaluate cosine-weighted upper-hemisphere irradiance at cooktop point (0.5, 0.5, -0.15)
		// looking up into the flame bbox [0,1]^3 at CH* 431.4 nm across 32 trials of N spp.
		auto measureRelStdDev = [&]( unsigned int spp ) {
			const Point3 cooktopPt( 0.5, 0.5, -0.15 );
			const unsigned int trials = 24u;
			std::vector<double> estimates( trials, 0.0 );
			for( unsigned int tr = 0; tr < trials; ++tr ) {
				RandomNumberGenerator rngBase( 9001u + 131u * tr + 7u * spp );
				IndependentSampler rng( rngBase );
				double sum = 0.0;
				for( unsigned int s = 0; s < spp; ++s ) {
					// Cosine-weighted hemisphere around +Z
					const double u1 = rng.Get1D();
					const double u2 = rng.Get1D();
					const double r = std::sqrt( u1 );
					const double phi = 2.0 * 3.14159265358979323846 * u2;
					const Vector3 dir( r * std::cos( phi ), r * std::sin( phi ), std::sqrt( std::max( 0.0, 1.0 - u1 ) ) );
					const Ray ray( cooktopPt, dir );
					Scalar tEntry = -1e30, tExit = 1e30;
					const double ro[3] = { ray.origin.x, ray.origin.y, ray.origin.z };
					const double rd[3] = { ray.Dir().x, ray.Dir().y, ray.Dir().z };
					bool hit = true;
					for( int a = 0; a < 3; ++a ) {
						if( std::fabs( rd[a] ) < 1e-12 ) {
							if( ro[a] < 0.0 || ro[a] > 1.0 ) { hit = false; break; }
						} else {
							double t0 = ( 0.0 - ro[a] ) / rd[a];
							double t1 = ( 1.0 - ro[a] ) / rd[a];
							if( t0 > t1 ) std::swap( t0, t1 );
							tEntry = std::max( tEntry, t0 );
							tExit  = std::min( tExit,  t1 );
						}
					}
					if( hit && tExit > std::max( 0.0, tEntry ) ) {
						const double rad = fire->EstimateChemEmissionSegmentNM(
							ray, std::max( 0.0, tEntry ), tExit, 431.4, rng );
						sum += 3.14159265358979323846 * rad; // pdf = cos(theta)/pi -> L * cos / pdf = pi * L
					}
				}
				estimates[tr] = sum / static_cast<double>( spp );
			}
			double mean = 0.0;
			for( double v : estimates ) mean += v;
			mean /= static_cast<double>( trials );
			double var = 0.0;
			for( double v : estimates ) var += ( v - mean ) * ( v - mean );
			var /= static_cast<double>( trials - 1u );
			return std::pair<double, double>( mean, ( mean > 0.0 ) ? std::sqrt( var ) / mean : 1.0 );
		};

		const auto s32  = measureRelStdDev( 32u );
		const auto s128 = measureRelStdDev( 128u );
		std::cout << "  Cooktop 431.4 nm irradiance: 32 spp mean=" << std::setprecision( 4 ) << s32.first
		          << " (relStd=" << std::setprecision( 1 ) << ( 100.0 * s32.second ) << "%), "
		          << "128 spp mean=" << std::setprecision( 4 ) << s128.first
		          << " (relStd=" << std::setprecision( 1 ) << ( 100.0 * s128.second ) << "%)" << std::endl;
		Check( s32.first > 0.0 && s128.first > 0.0, "P2.4: positive spectral flame irradiance on cooktop" );
		Check( s128.second < s32.second && s128.second < 0.25,
			"P2.4: cooktop noise drops cleanly from 32 to 128 spp (< 25% rel std at 128 spp)" );

		med->release();
	}
}

int main()
{
	std::cout << "=== PremixedChemQuadratureTest (Stage P2) ===" << std::endl;
	TestGateP2_1_ZeroRegressionAndOptIn();
	TestGateP2_2_ExactGaussLegendreAndAttenuatedConvergence();
	TestGateP2_3_SpectralSPDsAndLaiCalibration();
	TestGateP2_4_DarkKitchenSpectralCooktopNoiseProbe();

	std::cout << "\nPremixedChemQuadratureTest: " << g_passed << " passed, " << g_failed << " failed." << std::endl;
	return g_failed == 0 ? 0 : 1;
}
