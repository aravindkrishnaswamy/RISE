//////////////////////////////////////////////////////////////////////
//
//  GGXWhiteFurnaceSuiteTest.cpp
//  Consolidated GGX white furnace, Fresnel mode, conductor ambient IOR, and tangent rotation tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/Optics.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Materials/GGXBRDF.h"
#include "../src/Library/Materials/GGXSPF.h"
#include "TestStubObject.h"
#include "../src/Library/Utilities/MicrofacetEnergyLUT.h"
#include "../src/Library/Utilities/GaussLegendreQuadrature.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include <fstream>
#include <sstream>
#include <string>
#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Utilities/Math3D/VectorsOps.h"
#include "../src/Library/Materials/GGXMaterial.h"
#include "../src/Library/Materials/FabricMaterial.h"
#include "../src/Library/Interfaces/IBSDF.h"
#include "TestTempDir.h"
#include <cassert>
#include "../src/Library/Utilities/MicrofacetUtils.h"

// ============================================================================
//  Sub-suite: GGXConductorAmbientIORTest (from GGXConductorAmbientIORTest.cpp)
// ============================================================================
namespace Suite_GGXConductorAmbientIORTest {
//////////////////////////////////////////////////////////////////////
//
//  GGXConductorAmbientIORTest.cpp - G6 regression: the GGX conductor
//    Fresnel must use the AMBIENT (incident-medium) IOR carried on
//    RayIntersectionGeometric::ambientIOR, NOT a hardcoded air constant.
//
//    Physics: a conductor viewed THROUGH a dielectric (e.g. silver under
//    n~1.5 enamel glass) reflects LESS at every angle than the same
//    conductor in air, because the Fresnel-conductor reflectance shrinks
//    as the incident-medium index approaches the metal's index.
//    Optics::CalculateConductorReflectance already takes an explicit Ni;
//    the bug was that GGXSPF / GGXBRDF fed it 1.0 unconditionally.  The G6
//    fix stamps ri.ambientIOR from the IOR stack at hit production and the
//    GGX conductor branches read it.
//
//    This test proves, at the MATERIAL level (no scene render needed):
//      1. Optics oracle: R(glass->metal) < R(air->metal) at normal
//         incidence, by the exact Fresnel-conductor amount.
//      2. GGXBRDF::value   (RGB) reflects strictly LESS with ambientIOR
//         = 1.5 than with ambientIOR = 1.0, and the ratio matches the
//         Optics oracle within microfacet tolerance.
//      3. GGXBRDF::valueNM (spectral) — same, and dispersion-correct
//         (ambientIOR is the per-wavelength n(lambda) in the NM path).
//      4. GGXSPF::Scatter  (RGB) sampling weight kray likewise drops.
//      5. BYTE-IDENTICAL in air: the default-constructed ri.ambientIOR
//         (1.0) yields the SAME value as an explicitly air-stamped ri —
//         i.e. every existing (vacuum) scene is unchanged.
//
//  Build (from project root):
//    c++ -arch arm64 -Isrc/Library -I/opt/homebrew/include
//        -O3 -ffast-math -fno-finite-math-only -funroll-loops -Wall -pedantic
//        (-fno-finite-math-only is REQUIRED to match production since
//         2026-07-29; without it std::isfinite/isnan fold to constants
//         and NaN-sentinel assertions silently pass -- see CLAUDE.md.)
//        -Wno-c++11-long-long -DCOLORS_RGB -DMERSENNE53
//        -DNO_TIFF_SUPPORT -DNO_EXR_SUPPORT -DRISE_ENABLE_MAILBOXING
//        -c tests/GGXConductorAmbientIORTest.cpp -o tests/GGXConductorAmbientIORTest.o
//    c++ -arch arm64 -o tests/ggx_ambient_ior_test
//        tests/GGXConductorAmbientIORTest.o bin/librise.a -L/opt/homebrew/lib -lpng -lz
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;

// Silver-like conductor (representative n,k in the visible band).
static const Scalar N_METAL = 0.15;
static const Scalar K_METAL = 3.50;

static const Scalar N_AIR   = 1.0;
static const Scalar N_GLASS = 1.5;

// The GGX single-scatter lobe carries the Fresnel F linearly, but the
// Kulla-Conty multiscatter tail adds a second (also F-decreasing) term and
// the microfacet NDF/G weighting introduces a small residual, so the
// material-level ratio need not equal the pure-Fresnel ratio to machine
// precision.  We assert (a) STRICT monotonicity glass < air and (b) the
// ratio is in the neighbourhood of the Optics oracle.
static const double RATIO_TOL = 0.05;

static int g_failures = 0;

static void Check( bool cond, const char* msg )
{
	if( !cond ) {
		std::cout << "  [FAIL] " << msg << std::endl;
		g_failures++;
	} else {
		std::cout << "  [ok]   " << msg << std::endl;
	}
}

// Build a near-mirror GGX conductor material.  diffuse=0 isolates the
// specular (Fresnel-bearing) response; alpha is small so the lobe is a
// tight near-specular peak evaluated at the perfect-reflection direction.
struct Mat
{
	UniformColorPainter*  diffuse;
	UniformColorPainter*  specular;
	UniformScalarPainter* alphaX;
	UniformScalarPainter* alphaY;
	UniformScalarPainter* ior;
	UniformScalarPainter* ext;
	GGXBRDF*              brdf;
	GGXSPF*               spf;

	Mat( Scalar alpha )
	{
		diffuse  = new UniformColorPainter( RISEPel(0.0, 0.0, 0.0) );  diffuse->addref();
		specular = new UniformColorPainter( RISEPel(1.0, 1.0, 1.0) );  specular->addref();
		alphaX   = new UniformScalarPainter( alpha );  alphaX->addref();
		alphaY   = new UniformScalarPainter( alpha );  alphaY->addref();
		ior      = new UniformScalarPainter( N_METAL ); ior->addref();
		ext      = new UniformScalarPainter( K_METAL ); ext->addref();
		brdf = new GGXBRDF( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext, eFresnelConductor );  brdf->addref();
		spf  = new GGXSPF ( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext, eFresnelConductor );  spf->addref();
	}

	~Mat()
	{
		brdf->release(); spf->release();
		diffuse->release(); specular->release();
		alphaX->release(); alphaY->release();
		ior->release(); ext->release();
	}
};

// A hit at normal incidence: ray travels along -Z, surface normal +Z.
static RayIntersectionGeometric MakeNormalHit()
{
	Vector3 inDir( 0, 0, -1 );
	Ray inRay( Point3(0, 0, 1), inDir );
	RasterizerState rs = {0, 0};
	RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3(0, 0, 0);
	ri.vNormal = Vector3(0, 0, 1);
	ri.vGeomNormal = Vector3(0, 0, 1);
	ri.onb.CreateFromW( Vector3(0, 0, 1) );
	ri.ptCoord = Point2(0.5, 0.5);
	// ambientIOR intentionally left at its default (1.0) so a caller who
	// forgets to stamp it gets air — the byte-identical guarantee.
	return ri;
}

// -----------------------------------------------------------------
// Test 1: Optics oracle — the exact Fresnel-conductor ratio.
// -----------------------------------------------------------------
static void TestOpticsOracle()
{
	std::cout << "Test 1: Optics::CalculateConductorReflectance oracle" << std::endl;

	// At normal incidence v is anti-parallel to n; |v.n| = 1.
	const Vector3 n( 0, 0, 1 );
	const Vector3 v( 0, 0, -1 );

	const Scalar Rair   = Optics::CalculateConductorReflectance<Scalar>( v, n, N_AIR,   N_METAL, K_METAL );
	const Scalar Rglass = Optics::CalculateConductorReflectance<Scalar>( v, n, N_GLASS, N_METAL, K_METAL );

	std::cout << "  R(air->metal)   = " << std::setprecision(6) << Rair   << std::endl;
	std::cout << "  R(glass->metal) = " << std::setprecision(6) << Rglass << std::endl;
	std::cout << "  ratio glass/air = " << (Rglass / Rair) << std::endl;

	Check( Rglass < Rair,
		"silver reflects LESS through glass than through air (normal incidence)" );
	Check( Rair > 0.9 && Rair < 1.0,
		"air->silver normal-incidence reflectance is high (>0.9) and physical (<1)" );
	Check( Rglass > 0.8 && Rglass < Rair,
		"glass->silver reflectance stays high but strictly below the air value" );
}

// -----------------------------------------------------------------
// Test 2 + 5: GGXBRDF::value (RGB) drops with glass ambient, and the
// default-air path is byte-identical to an explicit air stamp.
// -----------------------------------------------------------------
static void TestBRDFValueRGB()
{
	std::cout << "Test 2/5: GGXBRDF::value (RGB) ambient-IOR response" << std::endl;

	Mat mat( 0.02 );  // near-specular

	// Perfect mirror reflection direction of the incident ray.
	// Incident -Z, normal +Z -> reflected light direction is +Z.
	const Vector3 vLightIn( 0, 0, 1 );

	RayIntersectionGeometric riAir = MakeNormalHit();      // default ambientIOR = 1.0
	RayIntersectionGeometric riAirExplicit = MakeNormalHit();
	riAirExplicit.ambientIOR = N_AIR;                      // explicit air
	RayIntersectionGeometric riGlass = MakeNormalHit();
	riGlass.ambientIOR = N_GLASS;                          // enamel glass

	const RISEPel vAir      = mat.brdf->value( vLightIn, riAir );
	const RISEPel vAirExpl  = mat.brdf->value( vLightIn, riAirExplicit );
	const RISEPel vGlass    = mat.brdf->value( vLightIn, riGlass );

	const double air   = ColorMath::MaxValue( vAir );
	const double glass = ColorMath::MaxValue( vGlass );

	std::cout << "  value(air)   = " << std::setprecision(6) << air   << std::endl;
	std::cout << "  value(glass) = " << std::setprecision(6) << glass << std::endl;
	std::cout << "  ratio        = " << (glass / air) << std::endl;

	Check( air > 0.0, "air BRDF value is positive (sanity)" );
	Check( glass < air, "GGXBRDF::value(glass) < GGXBRDF::value(air)" );

	// Byte-identical-in-air: default construction == explicit air stamp.
	Check( ColorMath::MaxValue( vAir - vAirExpl ) == 0.0 &&
	       ColorMath::MinValue( vAir - vAirExpl ) == 0.0,
		"BYTE-IDENTICAL: default ambientIOR (1.0) == explicit air (1.0)" );

	// Ratio neighbourhood check against the Fresnel oracle.
	const Vector3 n( 0, 0, 1 );
	const Vector3 v( 0, 0, -1 );
	const Scalar Rair   = Optics::CalculateConductorReflectance<Scalar>( v, n, N_AIR,   N_METAL, K_METAL );
	const Scalar Rglass = Optics::CalculateConductorReflectance<Scalar>( v, n, N_GLASS, N_METAL, K_METAL );
	const double predicted = Rglass / Rair;
	const double measured  = glass / air;
	std::cout << "  predicted (Fresnel) ratio = " << predicted << std::endl;
	Check( std::fabs( measured - predicted ) < RATIO_TOL,
		"RGB value ratio matches the Fresnel-conductor prediction within tol" );
}

// -----------------------------------------------------------------
// Test 3: GGXBRDF::valueNM (spectral) drops with glass ambient.
// -----------------------------------------------------------------
static void TestBRDFValueNM()
{
	std::cout << "Test 3: GGXBRDF::valueNM (spectral) ambient-IOR response" << std::endl;

	Mat mat( 0.02 );
	const Vector3 vLightIn( 0, 0, 1 );
	const Scalar nm = 550.0;

	RayIntersectionGeometric riAir = MakeNormalHit();       // default 1.0
	RayIntersectionGeometric riGlass = MakeNormalHit();
	riGlass.ambientIOR = N_GLASS;

	const Scalar air   = mat.brdf->valueNM( vLightIn, riAir,   nm );
	const Scalar glass = mat.brdf->valueNM( vLightIn, riGlass, nm );

	std::cout << "  valueNM(air)   = " << std::setprecision(6) << air   << std::endl;
	std::cout << "  valueNM(glass) = " << std::setprecision(6) << glass << std::endl;
	std::cout << "  ratio          = " << (glass / air) << std::endl;

	Check( air > 0.0, "air NM value is positive (sanity)" );
	Check( glass < air, "GGXBRDF::valueNM(glass) < GGXBRDF::valueNM(air)" );

	const Vector3 n( 0, 0, 1 );
	const Vector3 v( 0, 0, -1 );
	const Scalar Rair   = Optics::CalculateConductorReflectance<Scalar>( v, n, N_AIR,   N_METAL, K_METAL );
	const Scalar Rglass = Optics::CalculateConductorReflectance<Scalar>( v, n, N_GLASS, N_METAL, K_METAL );
	const double predicted = (double)(Rglass / Rair);
	const double measured  = (double)(glass / air);
	Check( std::fabs( measured - predicted ) < RATIO_TOL,
		"NM value ratio matches the Fresnel-conductor prediction within tol" );
}

// -----------------------------------------------------------------
// Test 4: GGXSPF::Scatter (RGB) sampling weight drops with glass ambient.
//   Averages the specular-lobe kray over many samples so the Fresnel
//   factor (the only difference between the two ambients) shows through.
// -----------------------------------------------------------------
static void TestSPFScatterRGB()
{
	std::cout << "Test 4: GGXSPF::Scatter (RGB) ambient-IOR response" << std::endl;

	Mat mat( 0.1 );
	StubObject* stub = new StubObject();  stub->addref();

	RandomNumberGenerator rng;
	IndependentSampler sampler( rng );

	auto meanSpecKray = [&]( Scalar ambientIOR ) -> double
	{
		RayIntersectionGeometric ri = MakeNormalHit();
		ri.ambientIOR = ambientIOR;
		IORStack iorStack = MakeTestIORStack( stub );
		double accum = 0.0;
		int    count = 0;
		const int N = 40000;
		for( int i = 0; i < N; i++ ) {
			ScatteredRayContainer scattered;
			mat.spf->Scatter( ri, sampler, scattered, iorStack );
			for( unsigned int r = 0; r < scattered.Count(); r++ ) {
				const ScatteredRay& scat = scattered[r];
				if( scat.isDelta ) continue;
				if( scat.type != ScatteredRay::eRayReflection ) continue;
				accum += ColorMath::MaxValue( scat.kray );
				count++;
			}
		}
		return count > 0 ? accum / count : 0.0;
	};

	const double air   = meanSpecKray( N_AIR );
	const double glass = meanSpecKray( N_GLASS );

	std::cout << "  mean spec kray(air)   = " << std::setprecision(6) << air   << std::endl;
	std::cout << "  mean spec kray(glass) = " << std::setprecision(6) << glass << std::endl;
	std::cout << "  ratio                 = " << (glass / air) << std::endl;

	Check( air > 0.0, "air SPF spec kray is positive (sanity)" );
	Check( glass < air, "GGXSPF::Scatter spec kray(glass) < kray(air)" );

	stub->release();
}

int Run()
{
	std::cout << "=============================================================" << std::endl;
	std::cout << " GGX Conductor Ambient-IOR (G6) Regression Test" << std::endl;
	std::cout << "=============================================================" << std::endl;

	TestOpticsOracle();
	TestBRDFValueRGB();
	TestBRDFValueNM();
	TestSPFScatterRGB();

	std::cout << "=============================================================" << std::endl;
	if( g_failures == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	}
	std::cout << g_failures << " TEST(S) FAILED" << std::endl;
	return 1;
}

} // namespace Suite_GGXConductorAmbientIORTest

// ============================================================================
//  Sub-suite: GGXFresnelModeTest (from GGXFresnelModeTest.cpp)
// ============================================================================
namespace Suite_GGXFresnelModeTest {
//////////////////////////////////////////////////////////////////////
//
//  GGXFresnelModeTest.cpp - Analytical oracles for the GGX BRDF's
//    Fresnel-mode selector (added in Phase 3 of the glTF import work).
//
//  Mirrors the test plan documented in docs/GLTF_IMPORT.md §13:
//    1. Schlick-at-normal-incidence: F0=0.04 cosθ=1 → F=0.04 ± 1e-9.
//                                    F0=baseColor cosθ=1 → F=baseColor.
//    2. Schlick-at-grazing: cosθ=0.001 → F ≈ 1 regardless of F0.
//    3. Reciprocity: BRDF(wi,wo) ≈ BRDF(wo,wi) at random sample directions
//       (within 1e-6 relative error per glTF / energy-conservation theory).
//    4. Energy bound: hemispherical-directional reflectance ≤ 1.
//    5. Hemispherical Schlick-Fresnel-average closed form:
//         F_avg = F0 + (1 - F0) / 21
//       compared against numerical 21-pt Gauss-Legendre quadrature of
//       Schlick(F0, μ) over the hemisphere.
//
//  Run alongside GGXWhiteFurnaceTest -- this catches Schlick-mode-specific
//  regressions that the broader furnace test would miss because its
//  oracles were designed for the conductor path.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

// ============================================================
//  Test 1: Schlick at known cosθ values
// ============================================================

static bool TestSchlickAnalytical()
{
	std::cout << "--- Test 1: Schlick analytical oracles ---" << std::endl;
	bool allPassed = true;

	// At cosθ=1 (normal incidence): F = F0
	{
		const Scalar F0 = 0.04;
		const Scalar F = Optics::CalculateFresnelReflectanceSchlick<Scalar>( F0, 1.0 );
		const double err = fabs( F - F0 );
		std::cout << "  cosθ=1, F0=0.04: F=" << std::setprecision(9) << F
				  << " err=" << err;
		if( err > 1e-9 ) { std::cout << "  FAIL" << std::endl; allPassed = false; }
		else std::cout << "  OK" << std::endl;
	}

	// At cosθ=1 with vector F0 (e.g., gold): F = F0
	{
		const RISEPel F0( 1.00, 0.71, 0.29 );
		const RISEPel F = Optics::CalculateFresnelReflectanceSchlick<RISEPel>( F0, 1.0 );
		const double err = fabs(F.r - F0.r) + fabs(F.g - F0.g) + fabs(F.b - F0.b);
		std::cout << "  cosθ=1, F0=(1.00,0.71,0.29): F=("
				  << F.r << "," << F.g << "," << F.b << ") err=" << err;
		if( err > 1e-9 ) { std::cout << "  FAIL" << std::endl; allPassed = false; }
		else std::cout << "  OK" << std::endl;
	}

	// At cosθ=0 (grazing): F = 1.0 regardless of F0
	{
		const Scalar F0 = 0.04;
		const Scalar F = Optics::CalculateFresnelReflectanceSchlick<Scalar>( F0, 0.0 );
		const double err = fabs( F - 1.0 );
		std::cout << "  cosθ=0, F0=0.04: F=" << std::setprecision(9) << F
				  << " err=" << err;
		if( err > 1e-9 ) { std::cout << "  FAIL" << std::endl; allPassed = false; }
		else std::cout << "  OK" << std::endl;
	}

	// At cosθ=0 with metal F0: still F=1
	{
		const Scalar F0 = 0.95;
		const Scalar F = Optics::CalculateFresnelReflectanceSchlick<Scalar>( F0, 0.0 );
		const double err = fabs( F - 1.0 );
		std::cout << "  cosθ=0, F0=0.95: F=" << std::setprecision(9) << F
				  << " err=" << err;
		if( err > 1e-9 ) { std::cout << "  FAIL" << std::endl; allPassed = false; }
		else std::cout << "  OK" << std::endl;
	}

	// At cosθ=0.5: F = F0 + (1-F0) * (0.5)^5 = F0 + (1-F0)*0.03125
	{
		const Scalar F0 = 0.10;
		const Scalar F = Optics::CalculateFresnelReflectanceSchlick<Scalar>( F0, 0.5 );
		const Scalar expected = F0 + (1.0 - F0) * pow(0.5, 5.0);
		const double err = fabs( F - expected );
		std::cout << "  cosθ=0.5, F0=0.10: F=" << std::setprecision(9) << F
				  << " expected=" << expected << " err=" << err;
		if( err > 1e-9 ) { std::cout << "  FAIL" << std::endl; allPassed = false; }
		else std::cout << "  OK" << std::endl;
	}

	return allPassed;
}

// ============================================================
//  Test 2: Schlick hemispherical average closed form
//          F_avg = F0 + (1 - F0) / 21
//          compared against numerical Gauss-Legendre quadrature of
//          Schlick(F0, μ) over the hemisphere.
// ============================================================

static Scalar SchlickFavgQuadrature( const Scalar F0 )
{
	// Same quadrature ComputeFresnelAvg uses for the conductor path.
	// F_avg = 2 * integral_0^1 F(μ) * μ dμ
	Scalar sum = 0;
	for( unsigned int i = 0; i < GaussLegendre21::NodeCount; i++ )
	{
		const Scalar mu = GaussLegendre21::Nodes[i];
		const Scalar F = Optics::CalculateFresnelReflectanceSchlick<Scalar>( F0, mu );
		sum += F * (2.0 * mu * GaussLegendre21::Weights[i]);
	}
	return sum;
}

static bool TestSchlickHemisphericalAverage()
{
	std::cout << std::endl << "--- Test 2: Schlick hemispherical average closed form ---" << std::endl;
	bool allPassed = true;

	const Scalar F0_values[] = { 0.0, 0.04, 0.1, 0.5, 0.9, 1.0 };
	for( int i = 0; i < 6; i++ )
	{
		const Scalar F0 = F0_values[i];
		const Scalar closedForm = F0 + (1.0 - F0) / 21.0;
		const Scalar quadrature = SchlickFavgQuadrature( F0 );
		const Scalar err = fabs( closedForm - quadrature );

		std::cout << "  F0=" << std::fixed << std::setprecision(2) << F0
				  << ": closed=" << std::setprecision(8) << closedForm
				  << " quad=" << quadrature << " err=" << err;
		// Gauss-Legendre N=21 on a smooth Schlick should converge below 1e-5.
		if( err > 1e-5 ) { std::cout << "  FAIL" << std::endl; allPassed = false; }
		else std::cout << "  OK" << std::endl;
	}
	return allPassed;
}

// ============================================================
//  Test 3: Reciprocity of GGX::value in schlick_f0 mode
//          BRDF(wi → wo) ≈ BRDF(wo → wi) for non-delta lobes.
//          (Holds analytically for Schlick + symmetric NDF + height-
//          correlated G2 + symmetric multiscatter.)
// ============================================================

static RayIntersectionGeometric MakeRIWithRay(
	const Vector3& rayDir,
	const Point3& origin
	)
{
	Ray inRay( origin, rayDir );
	RasterizerState rs = {0, 0};
	RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3(0, 0, 0);
	ri.vNormal = Vector3(0, 0, 1);
	ri.onb.CreateFromW( Vector3(0, 0, 1) );
	ri.ptCoord = Point2(0.5, 0.5);
	return ri;
}

static bool TestReciprocity( FresnelMode mode, const char* modeName )
{
	std::cout << std::endl << "--- Test 3: BRDF reciprocity [" << modeName << "] ---" << std::endl;

	UniformColorPainter* diffuse = new UniformColorPainter( RISEPel(0.3, 0.3, 0.3) );  diffuse->addref();
	UniformColorPainter* specular = new UniformColorPainter( RISEPel(0.5, 0.5, 0.5) );  specular->addref();
	UniformScalarPainter* alphaX = new UniformScalarPainter(0.4);  alphaX->addref();
	UniformScalarPainter* alphaY = new UniformScalarPainter(0.4);  alphaY->addref();
	UniformScalarPainter* ior = new UniformScalarPainter(2.5);  ior->addref();
	UniformScalarPainter* ext = new UniformScalarPainter(3.0);  ext->addref();

	GGXBRDF* brdf = new GGXBRDF( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext, mode );
	brdf->addref();

	RandomNumberGenerator rng;
	const int N = 1024;
	double maxRelErr = 0;
	int largeFailures = 0;
	int validCount = 0;

	for( int i = 0; i < N; i++ )
	{
		// Two random directions on the upper hemisphere.
		const Scalar u1 = rng.CanonicalRandom();
		const Scalar u2 = rng.CanonicalRandom();
		const Scalar theta1 = acos( 1.0 - u1 * 0.95 );	// avoid grazing
		const Scalar phi1 = u2 * TWO_PI;
		const Vector3 wi(
			sin(theta1) * cos(phi1),
			sin(theta1) * sin(phi1),
			cos(theta1)
		);

		const Scalar u3 = rng.CanonicalRandom();
		const Scalar u4 = rng.CanonicalRandom();
		const Scalar theta2 = acos( 1.0 - u3 * 0.95 );
		const Scalar phi2 = u4 * TWO_PI;
		const Vector3 wo(
			sin(theta2) * cos(phi2),
			sin(theta2) * sin(phi2),
			cos(theta2)
		);

		// Forward eval: ray comes from -wo direction (toward the surface),
		// integrating the light coming in from wi.
		RayIntersectionGeometric riForward = MakeRIWithRay( -wo, Point3(0,0,1) );
		const RISEPel f1 = brdf->value( wi, riForward );

		// Reverse eval: swap roles.
		RayIntersectionGeometric riReverse = MakeRIWithRay( -wi, Point3(0,0,1) );
		const RISEPel f2 = brdf->value( wo, riReverse );

		const Scalar f1Max = ColorMath::MaxValue( f1 );
		const Scalar f2Max = ColorMath::MaxValue( f2 );
		if( f1Max < 1e-6 && f2Max < 1e-6 ) continue;

		const Scalar denom = (f1Max > f2Max) ? f1Max : f2Max;
		const Scalar relErr = fabs(f1Max - f2Max) / r_max( denom, Scalar(1e-10) );

		if( relErr > maxRelErr ) maxRelErr = relErr;
		if( relErr > 1e-4 ) largeFailures++;
		validCount++;
	}

	std::cout << "  [" << modeName << "] valid=" << validCount
			  << " maxRelErr=" << std::fixed << std::setprecision(8) << maxRelErr
			  << " >1e-4 failures=" << largeFailures;

	brdf->release();
	diffuse->release();
	specular->release();
	alphaX->release();
	alphaY->release();
	ior->release();
	ext->release();

	// Allow a handful of failures due to Monte Carlo edge effects on grazing
	// directions; require <0.5% large failures and overall maxErr < 1e-3.
	if( largeFailures > validCount / 200 || maxRelErr > 1e-3 ) {
		std::cout << "  FAIL" << std::endl;
		return false;
	}
	std::cout << "  OK" << std::endl;
	return true;
}

// ============================================================
//  Test 4: Energy bound — hemispherical-directional reflectance ≤ 1.
//          For each fixed wi, MC-integrate ∫ BRDF·cosθ dωo using cosine-
//          weighted hemisphere sampling.  The integral must not exceed
//          1.0 in either Fresnel mode (energy conservation).
// ============================================================

static bool TestEnergyBound( FresnelMode mode, const char* modeName )
{
	std::cout << std::endl << "--- Test 4: Energy bound [" << modeName << "] ---" << std::endl;

	UniformColorPainter* diffuse = new UniformColorPainter( RISEPel(0.5, 0.5, 0.5) );  diffuse->addref();
	UniformColorPainter* specular = new UniformColorPainter( RISEPel(0.5, 0.5, 0.5) );  specular->addref();
	UniformScalarPainter* alphaX = new UniformScalarPainter(0.3);  alphaX->addref();
	UniformScalarPainter* alphaY = new UniformScalarPainter(0.3);  alphaY->addref();
	UniformScalarPainter* ior = new UniformScalarPainter(2.5);  ior->addref();
	UniformScalarPainter* ext = new UniformScalarPainter(3.0);  ext->addref();

	GGXBRDF* brdf = new GGXBRDF( *diffuse, *specular, *alphaX, *alphaY, *ior, *ext, mode );
	brdf->addref();

	RandomNumberGenerator rng;
	bool allPassed = true;

	const Scalar incomingThetas[] = { 0.0, 0.3, 0.6, 1.0, 1.3 };
	const int M = 8192;	// MC samples per wi direction

	for( int t = 0; t < 5; t++ )
	{
		const Scalar theta_i = incomingThetas[t];
		const Vector3 wi( sin(theta_i), 0, cos(theta_i) );

		// Ray comes "in toward the surface", i.e. dir = -wi rotated to the
		// shading frame.  Construct an RI where ray.Dir() = -wi.
		RayIntersectionGeometric ri = MakeRIWithRay( -wi, Point3(0,0,1) );

		// Cosine-weighted hemisphere sampling: pdf(wo) = cosθ_o / π.
		Scalar accum = 0;
		int validCount = 0;
		for( int s = 0; s < M; s++ )
		{
			const Scalar u1 = rng.CanonicalRandom();
			const Scalar u2 = rng.CanonicalRandom();
			const Scalar phi = TWO_PI * u1;
			const Scalar cosTheta = sqrt( u2 );
			const Scalar sinTheta = sqrt( 1.0 - cosTheta * cosTheta );
			const Vector3 wo( sinTheta * cos(phi), sinTheta * sin(phi), cosTheta );

			const RISEPel f = brdf->value( wo, ri );
			const Scalar fMax = ColorMath::MaxValue( f );
			// integrand = BRDF * cosθ_o; pdf = cosθ_o / π
			// MC estimator = BRDF * cosθ_o / pdf = BRDF * π
			accum += fMax * PI;
			validCount++;
		}

		const Scalar reflectance = (validCount > 0) ? accum / validCount : 0;

		std::cout << "  [" << modeName << "] θ_i="
				  << std::fixed << std::setprecision(2) << theta_i
				  << ": ∫BRDF·cosθ dω = " << std::setprecision(4) << reflectance;
		// Allow 5% Monte Carlo slack.
		if( reflectance > 1.05 ) {
			std::cout << "  FAIL (>1)" << std::endl;
			allPassed = false;
		}
		else std::cout << "  OK" << std::endl;
	}

	brdf->release();
	diffuse->release();
	specular->release();
	alphaX->release();
	alphaY->release();
	ior->release();
	ext->release();
	return allPassed;
}

// ============================================================
//  Main
// ============================================================

int Run()
{
	std::cout << "=== GGX Fresnel Mode Test ===" << std::endl;
	GlobalLog();	// initialize the global log

	bool allPassed = true;

	allPassed &= TestSchlickAnalytical();
	allPassed &= TestSchlickHemisphericalAverage();
	allPassed &= TestReciprocity( eFresnelConductor, "conductor" );
	allPassed &= TestReciprocity( eFresnelSchlickF0, "schlick_f0" );
	allPassed &= TestEnergyBound( eFresnelConductor, "conductor" );
	allPassed &= TestEnergyBound( eFresnelSchlickF0, "schlick_f0" );

	std::cout << std::endl << "=== "
			  << (allPassed ? "ALL TESTS PASSED" : "SOME TESTS FAILED")
			  << " ===" << std::endl;
	return allPassed ? 0 : 1;
}

} // namespace Suite_GGXFresnelModeTest

// ============================================================================
//  Sub-suite: GGXTangentRotationScalarTest (from GGXTangentRotationScalarTest.cpp)
// ============================================================================
namespace Suite_GGXTangentRotationScalarTest {
//////////////////////////////////////////////////////////////////////
//
//  GGXTangentRotationScalarTest.cpp - DL-16 regression
//    (docs/DEBT_LEDGER.md, docs/CLOTH_FABRIC_DESIGN.md sec 15 item 4).
//
//  `ggx_material.tangent_rotation` was Color-pipe ONLY -- the promised
//  Scalar-pipe alias (so a `fabric_material`'s `weave_rotation` and its
//  substrate's own rotation could share ONE painter) was never added.
//  Pre-fix, `ggx_material { ... tangent_rotation_scalar <name> ... }`
//  is an undeclared parameter and the scene HARD-FAILS to parse
//  ("not declared in `ggx_material` descriptor").
//
//  This file proves:
//    1. MONEY: a scene binding ONE scalar_painter to both a
//       `fabric_material`'s `weave_rotation` and its GGX base's new
//       `tangent_rotation_scalar` parses, and both rotations read back
//       IDENTICAL (the additive weave-then-substrate convention needs
//       them to be readable from the SAME source to compose sanely).
//    2. The legacy Color-pipe `tangent_rotation` keeps working
//       (deprecated, not removed) -- a plain regression pin.
//    3. Preferring Scalar: when BOTH `tangent_rotation` (Color) and
//       `tangent_rotation_scalar` (Scalar) are set to DIFFERENT values,
//       the Scalar one wins.
//    4. MONEY render-parity row: a GGX material with an anisotropic
//       lobe (alphax != alphay) rotated by `tangent_rotation` bound to
//       a colour painter and an IDENTICAL material rotated by
//       `tangent_rotation_scalar` bound to a scalar_painter of the SAME
//       numeric value produce the SAME BSDF value at a fixed
//       (incoming, outgoing) direction pair that only degenerates to
//       the same answer when the tangent frame is actually rotated
//       identically by both pipes.
//    5. Review round 2 (P2): the per-channel-varying-scalar-painter
//       REJECTION branch in `ResolveRotationPainterDual` (Job.cpp) had
//       zero coverage.  A `scalar_painter { values a b c }` (distinct
//       per-channel values) bound to `tangent_rotation_scalar`, to the
//       legacy `tangent_rotation`, and to
//       `pbr_metallic_roughness_material.anisotropy_rotation` (the DL-17
//       sibling widened to the same helper) must all REFUSE to parse --
//       this slot reads one angle, `.v[0]`, and a per-channel triple
//       would silently pick "the red channel" rather than what the
//       author actually authored.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int s_pass = 0;
	int s_fail = 0;

	void Check( bool ok, const std::string& what )
	{
		if( ok ) { ++s_pass; std::printf( "  ok  : %s\n", what.c_str() ); }
		else     { ++s_fail; std::printf( "  FAIL: %s\n", what.c_str() ); }
	}

	std::string TempPath( const char* name )
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
		return dir + name;
	}

	//! Loads `body` as a scene via the canonical CST path.  Returns
	//! nullptr (and leaves nothing to release) on a parse/derive
	//! failure -- exactly the outcome the pre-fix "undeclared parameter"
	//! path produces.
	Job* LoadScene( const std::string& body, const char* tag )
	{
		const std::string path = TempPath( ( std::string( "rise_ggxtanrot_" ) + tag + ".RISEscene" ).c_str() );
		{ std::ofstream o( path.c_str(), std::ios::binary | std::ios::trunc ); o << body; }
		Job* job = new Job();
		if( !job->LoadAsciiSceneViaCst( path.c_str() ) ) {
			job->release();
			std::remove( path.c_str() );
			return nullptr;
		}
		std::remove( path.c_str() );
		return job;
	}

	//! A fixed shading point + probe, mirroring FabricMaterialChunkTest.cpp's
	//! MakeProbe idiom: an oblique incidence so an anisotropic lobe's
	//! rotation actually changes the answer (a normal-incidence probe
	//! can't distinguish a rotated frame from an unrotated one for an
	//! isotropic-looking slice).
	RayIntersectionGeometric MakeProbe()
	{
		const double th = 35.0 * 3.14159265358979323846 / 180.0;
		const Vector3 inDir( sin(th), 0, -cos(th) );
		Ray inRay( Point3( sin(th), 0, 1.0 ), inDir );
		RasterizerState rs = { 0, 0 };
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = 1.0;
		ri.ptIntersection = Point3( 0, 0, 0 );
		ri.vNormal = Vector3( 0, 0, 1 );
		ri.vGeomNormal = ri.vNormal;
		ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
		ri.ptCoord = Point2( 0.5, 0.5 );
		return ri;
	}

	Vector3 OutgoingProbeDir()
	{
		const double th2 = 20.0 * 3.14159265358979323846 / 180.0;
		const double phi2 = 55.0 * 3.14159265358979323846 / 180.0;
		return Vector3Ops::Normalize( Vector3( sin(th2)*cos(phi2), sin(th2)*sin(phi2), cos(th2) ) );
	}

	std::string CommonPreamble()
	{
		return
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\n\tname\tgrey\n\tcolor\t0.6 0.6 0.6\n}\n"
			"uniformcolor_painter\n{\n\tname\tf0\n\tcolor\t0.9 0.9 0.9\n}\n";
	}
}

//! Test 1 + 2 + 3: parser/plumbing.
static void TestSharedPainterAndPreference()
{
	std::printf( "-- DL-16 shared scalar_painter + preference order --\n" );

	// Test 1 MONEY: one scalar_painter drives BOTH fabric_material's
	// weave_rotation AND the GGX base's tangent_rotation_scalar.
	{
		std::ostringstream o;
		o << CommonPreamble();
		o << "scalar_painter\n{\n\tname\tshared_rot\n\tvalue\t0.35\n}\n";
		o << "ggx_material\n{\n\tname\tbase1\n\trd\tgrey\n\trs\tf0\n"
		     "\talphax\t0.05\n\talphay\t0.30\n\tfresnel_mode\tschlick_f0\n"
		     "\ttangent_rotation_scalar\tshared_rot\n}\n";
		o << "fabric_material\n{\n\tname\tcloth1\n\tbase\tbase1\n\tweave_rotation\tshared_rot\n}\n";

		Job* job = LoadScene( o.str(), "shared" );
		Check( job != nullptr,
			"MONEY: ggx_material.tangent_rotation_scalar + fabric_material.weave_rotation "
			"bound to the SAME scalar_painter parses (pre-DL-16: `tangent_rotation_scalar` "
			"undeclared -> hard parse error)" );
		if( job ) {
			IMaterial* base = job->GetMaterials()->GetItem( "base1" );
			GGXMaterial* ggx = base ? dynamic_cast<GGXMaterial*>( base ) : nullptr;
			Check( ggx != nullptr, "base1 registered as a live GGXMaterial" );

			IMaterial* cloth = job->GetMaterials()->GetItem( "cloth1" );
			FabricMaterial* fab = cloth ? dynamic_cast<FabricMaterial*>( cloth ) : nullptr;
			Check( fab != nullptr, "cloth1 registered as a live FabricMaterial" );

			if( ggx && fab ) {
				const RayIntersectionGeometric probe = MakeProbe();
				const IScalarPainter* ggxRotScalar = ggx->GetTangentRotationScalar();
				Check( ggxRotScalar != nullptr,
					"ggx_material's tangent_rotation_scalar resolved to a live IScalarPainter" );
				if( ggxRotScalar ) {
					const double ggxAngle = ggxRotScalar->GetValuesAt( probe ).v[0];
					const double fabAngle = fab->GetWeaveRotation().GetValuesAt( probe ).v[0];
					Check( std::fabs( ggxAngle - 0.35 ) < 1e-12,
						"ggx tangent_rotation_scalar reads back 0.35 -- got " + std::to_string( ggxAngle ) );
					Check( std::fabs( fabAngle - 0.35 ) < 1e-12,
						"fabric weave_rotation reads back 0.35 -- got " + std::to_string( fabAngle ) );
					Check( std::fabs( ggxAngle - fabAngle ) < 1e-15,
						"MONEY: both rotations read back IDENTICAL from the ONE shared "
						"scalar_painter -- ggx=" + std::to_string( ggxAngle ) +
						" fabric=" + std::to_string( fabAngle ) );
				}
				// Legacy Color-pipe slot stays untouched (nullptr) when only
				// the scalar alias was authored.
				Check( ggx->GetTangentRotation() == nullptr,
					"legacy Color-pipe tangent_rotation stays null when only "
					"tangent_rotation_scalar was authored (no accidental cross-binding)" );
			}
			job->release();
		}
	}

	// Test 2: the legacy Color-pipe `tangent_rotation` still works
	// (deprecated, not removed) -- a plain regression pin.
	{
		std::ostringstream o;
		o << CommonPreamble();
		o << "uniformcolor_painter\n{\n\tname\trot_col\n\tcolor\t0.42 0.42 0.42\n}\n";
		o << "ggx_material\n{\n\tname\tbase2\n\trd\tgrey\n\trs\tf0\n"
		     "\talphax\t0.05\n\talphay\t0.30\n\tfresnel_mode\tschlick_f0\n"
		     "\ttangent_rotation\trot_col\n}\n";
		Job* job = LoadScene( o.str(), "legacycolor" );
		Check( job != nullptr, "legacy Color-pipe tangent_rotation (named painter) still parses" );
		if( job ) {
			GGXMaterial* ggx = dynamic_cast<GGXMaterial*>( job->GetMaterials()->GetItem( "base2" ) );
			Check( ggx != nullptr, "base2 registered as a live GGXMaterial" );
			if( ggx ) {
				Check( ggx->GetTangentRotationScalar() == nullptr,
					"tangent_rotation_scalar stays null when only the legacy field was authored" );
				Check( ggx->GetTangentRotation() != nullptr,
					"legacy tangent_rotation resolved to the named colour painter" );
			}
			job->release();
		}
	}

	// Test 3: preferring Scalar.  Both fields set to DIFFERENT values --
	// the Scalar one must win.
	{
		std::ostringstream o;
		o << CommonPreamble();
		o << "uniformcolor_painter\n{\n\tname\trot_col2\n\tcolor\t0.10 0.10 0.10\n}\n";
		o << "scalar_painter\n{\n\tname\trot_sc2\n\tvalue\t0.60\n}\n";
		o << "ggx_material\n{\n\tname\tbase3\n\trd\tgrey\n\trs\tf0\n"
		     "\talphax\t0.05\n\talphay\t0.30\n\tfresnel_mode\tschlick_f0\n"
		     "\ttangent_rotation\trot_col2\n\ttangent_rotation_scalar\trot_sc2\n}\n";
		Job* job = LoadScene( o.str(), "prefer" );
		Check( job != nullptr, "ggx_material with BOTH tangent_rotation and tangent_rotation_scalar parses" );
		if( job ) {
			GGXMaterial* ggx = dynamic_cast<GGXMaterial*>( job->GetMaterials()->GetItem( "base3" ) );
			if( ggx ) {
				const RayIntersectionGeometric probe = MakeProbe();
				const Vector3 wo = OutgoingProbeDir();
				IBSDF* bsdf = ggx->GetBSDF();
				const RISEPel valBoth = bsdf->value( wo, probe );

				// Compare against a scalar-ONLY material at 0.60 -- must match
				// (scalar wins over the 0.10 colour value).
				std::ostringstream o2;
				o2 << CommonPreamble();
				o2 << "scalar_painter\n{\n\tname\trot_sc2b\n\tvalue\t0.60\n}\n";
				o2 << "ggx_material\n{\n\tname\tbase3b\n\trd\tgrey\n\trs\tf0\n"
				      "\talphax\t0.05\n\talphay\t0.30\n\tfresnel_mode\tschlick_f0\n"
				      "\ttangent_rotation_scalar\trot_sc2b\n}\n";
				Job* job2 = LoadScene( o2.str(), "prefer_scalaronly" );
				Check( job2 != nullptr, "scalar-only 0.60 comparison material parses" );
				if( job2 ) {
					GGXMaterial* ggx2 = dynamic_cast<GGXMaterial*>( job2->GetMaterials()->GetItem( "base3b" ) );
					if( ggx2 ) {
						const RISEPel valScalarOnly = ggx2->GetBSDF()->value( wo, probe );
						Check( std::fabs( valBoth[0] - valScalarOnly[0] ) < 1e-9 &&
						       std::fabs( valBoth[1] - valScalarOnly[1] ) < 1e-9 &&
						       std::fabs( valBoth[2] - valScalarOnly[2] ) < 1e-9,
							"MONEY: tangent_rotation_scalar (0.60) WINS over tangent_rotation "
							"(0.10) when both are set on the same material" );
					}
					job2->release();
				}
			}
			job->release();
		}
	}
}

//! Test 4 MONEY: render-parity between the Color pipe and the new
//! Scalar pipe at an EQUAL numeric rotation.
static void TestRenderParity()
{
	std::printf( "-- DL-16 render-parity: Color pipe vs Scalar pipe at equal value --\n" );

	const double angle = 0.7123;	// radians; arbitrary non-special value

	std::ostringstream oColor;
	oColor << CommonPreamble();
	oColor << "uniformcolor_painter\n{\n\tname\trotc\n\tcolor\t" << angle << " " << angle << " " << angle << "\n}\n";
	oColor << "ggx_material\n{\n\tname\tggxc\n\trd\tgrey\n\trs\tf0\n"
	          "\talphax\t0.04\n\talphay\t0.35\n\tfresnel_mode\tschlick_f0\n"
	          "\ttangent_rotation\trotc\n}\n";

	std::ostringstream oScalar;
	oScalar << CommonPreamble();
	oScalar << "scalar_painter\n{\n\tname\trots\n\tvalue\t" << angle << "\n}\n";
	oScalar << "ggx_material\n{\n\tname\tggxs\n\trd\tgrey\n\trs\tf0\n"
	           "\talphax\t0.04\n\talphay\t0.35\n\tfresnel_mode\tschlick_f0\n"
	           "\ttangent_rotation_scalar\trots\n}\n";

	Job* jobC = LoadScene( oColor.str(), "parity_color" );
	Job* jobS = LoadScene( oScalar.str(), "parity_scalar" );
	Check( jobC != nullptr && jobS != nullptr, "both parity fixtures parse" );
	if( jobC && jobS ) {
		GGXMaterial* ggxC = dynamic_cast<GGXMaterial*>( jobC->GetMaterials()->GetItem( "ggxc" ) );
		GGXMaterial* ggxS = dynamic_cast<GGXMaterial*>( jobS->GetMaterials()->GetItem( "ggxs" ) );
		Check( ggxC != nullptr && ggxS != nullptr, "both GGX materials registered" );
		if( ggxC && ggxS ) {
			const RayIntersectionGeometric probe = MakeProbe();
			const Vector3 wo = OutgoingProbeDir();
			const RISEPel valC = ggxC->GetBSDF()->value( wo, probe );
			const RISEPel valS = ggxS->GetBSDF()->value( wo, probe );
			std::printf( "     colour-pipe value = (%.10f, %.10f, %.10f)\n", valC[0], valC[1], valC[2] );
			std::printf( "     scalar-pipe  value = (%.10f, %.10f, %.10f)\n", valS[0], valS[1], valS[2] );
			Check( std::fabs( valC[0] - valS[0] ) < 1e-9 &&
			       std::fabs( valC[1] - valS[1] ) < 1e-9 &&
			       std::fabs( valC[2] - valS[2] ) < 1e-9,
				"MONEY: identical numeric rotation via Color pipe vs Scalar pipe produces "
				"the SAME anisotropic GGX BSDF value (same rotated tangent frame either way)" );

			// Sanity: the rotation must actually MATTER at this probe -- an
			// unrotated (angle 0) anisotropic lobe must differ from both,
			// otherwise this whole test would pass vacuously regardless of
			// whether rotation is applied at all.
			std::ostringstream oZero;
			oZero << CommonPreamble();
			oZero << "ggx_material\n{\n\tname\tggxz\n\trd\tgrey\n\trs\tf0\n"
			         "\talphax\t0.04\n\talphay\t0.35\n\tfresnel_mode\tschlick_f0\n}\n";
			Job* jobZ = LoadScene( oZero.str(), "parity_zero" );
			if( jobZ ) {
				GGXMaterial* ggxZ = dynamic_cast<GGXMaterial*>( jobZ->GetMaterials()->GetItem( "ggxz" ) );
				if( ggxZ ) {
					const RISEPel valZ = ggxZ->GetBSDF()->value( wo, probe );
					Check( std::fabs( valZ[0] - valC[0] ) > 1e-6 || std::fabs( valZ[1] - valC[1] ) > 1e-6,
						"self-check: the rotated (0.7123 rad) lobe differs from the "
						"unrotated one at this probe -- the parity check above is not vacuous" );
				}
				jobZ->release();
			}
		}
	}
	if( jobC ) jobC->release();
	if( jobS ) jobS->release();
}

//! Test 5 (review round 2, P2 MONEY): the per-channel-varying-scalar-
//! painter REJECTION branch in `ResolveRotationPainterDual` (Job.cpp) --
//! this slot reads a single angle (`.v[0]`), so a `scalar_painter` whose
//! three channels differ must be refused, not silently narrowed to one
//! channel.  Covers all three call sites that route through the shared
//! helper: ggx_material.tangent_rotation_scalar (the new Scalar-pipe
//! slot), ggx_material.tangent_rotation (the legacy Color-pipe slot,
//! which DL-16 also widened to accept -- and reject -- a scalar_painter),
//! and pbr_metallic_roughness_material.anisotropy_rotation (the DL-17
//! sibling).
static void TestPerChannelRejection()
{
	std::printf( "-- DL-16/DL-17 per-channel scalar_painter REJECTION (review round 2, P2) --\n" );

	// 5a: tangent_rotation_scalar (new Scalar-pipe slot).
	{
		std::ostringstream o;
		o << CommonPreamble();
		o << "scalar_painter\n{\n\tname\tpc_rot\n\tvalues\t0.1 0.2 0.3\n}\n";
		o << "ggx_material\n{\n\tname\tbase5a\n\trd\tgrey\n\trs\tf0\n"
		     "\talphax\t0.05\n\talphay\t0.30\n\tfresnel_mode\tschlick_f0\n"
		     "\ttangent_rotation_scalar\tpc_rot\n}\n";
		Job* job = LoadScene( o.str(), "perchan_scalar" );
		Check( job == nullptr,
			"5a MONEY: a per-channel scalar_painter (values 0.1 0.2 0.3) bound to "
			"tangent_rotation_scalar is REFUSED, not silently narrowed to one channel" );
		if( job ) job->release();
	}

	// 5b: legacy tangent_rotation (Color pipe, but DL-16 widened its real
	// resolution to also try the Scalar pipe first) -- the SAME per-channel
	// painter bound to the OLD field must be refused identically.
	{
		std::ostringstream o;
		o << CommonPreamble();
		o << "scalar_painter\n{\n\tname\tpc_rot_legacy\n\tvalues\t0.1 0.2 0.3\n}\n";
		o << "ggx_material\n{\n\tname\tbase5b\n\trd\tgrey\n\trs\tf0\n"
		     "\talphax\t0.05\n\talphay\t0.30\n\tfresnel_mode\tschlick_f0\n"
		     "\ttangent_rotation\tpc_rot_legacy\n}\n";
		Job* job = LoadScene( o.str(), "perchan_legacy" );
		Check( job == nullptr,
			"5b: the SAME per-channel scalar_painter bound to the LEGACY tangent_rotation "
			"field is also REFUSED (ResolveRotationPainterDual is one helper for both fields)" );
		if( job ) job->release();
	}

	// 5c: pbr_metallic_roughness_material.anisotropy_rotation (the DL-17
	// sibling widened to the same ResolveRotationPainterDual helper).
	{
		std::ostringstream o;
		o << CommonPreamble();
		o << "scalar_painter\n{\n\tname\tpc_rot_pbr\n\tvalues\t0.1 0.2 0.3\n}\n";
		o << "pbr_metallic_roughness_material\n{\n\tname\tpbr5c\n\tbase_color\tgrey\n"
		     "\tmetallic\t0.0\n\troughness\t0.3\n"
		     "\tanisotropy_factor\t0.6\n\tanisotropy_rotation\tpc_rot_pbr\n}\n";
		Job* job = LoadScene( o.str(), "perchan_pbr" );
		Check( job == nullptr,
			"5c MONEY: a per-channel scalar_painter bound to "
			"pbr_metallic_roughness_material.anisotropy_rotation is REFUSED (same shared "
			"helper as ggx_material.tangent_rotation_scalar)" );
		if( job ) job->release();
	}

	// Sanity companion: the SAME per-channel painter's single-valued sibling
	// (equal r=g=b) is a legal, single-valued scalar_painter and must NOT be
	// refused -- proves 5a/5b/5c are testing per-channel-ness specifically,
	// not merely "a scalar_painter was named".
	{
		std::ostringstream o;
		o << CommonPreamble();
		o << "scalar_painter\n{\n\tname\tsingle_rot\n\tvalues\t0.4 0.4 0.4\n}\n";
		o << "ggx_material\n{\n\tname\tbase5d\n\trd\tgrey\n\trs\tf0\n"
		     "\talphax\t0.05\n\talphay\t0.30\n\tfresnel_mode\tschlick_f0\n"
		     "\ttangent_rotation_scalar\tsingle_rot\n}\n";
		Job* job = LoadScene( o.str(), "perchan_control" );
		Check( job != nullptr,
			"5d control: a scalar_painter whose 3 channels are EQUAL (0.4 0.4 0.4) is NOT "
			"per-channel-varying and parses fine -- confirms 5a/5b/5c reject on variation, "
			"not on the `values` form alone" );
		if( job ) job->release();
	}
}

int Run()
{
	std::printf( "===== DL-16 GGX tangent_rotation_scalar test =====\n" );
	TestSharedPainterAndPreference();
	TestRenderParity();
	TestPerChannelRejection();
	std::printf( "\n%d passed, %d failed\n", s_pass, s_fail );
	return s_fail == 0 ? 0 : 1;
}

} // namespace Suite_GGXTangentRotationScalarTest

// ============================================================================
//  Sub-suite: GGXWhiteFurnaceTest (from GGXWhiteFurnaceTest.cpp)
// ============================================================================
namespace Suite_GGXWhiteFurnaceTest {
//////////////////////////////////////////////////////////////////////
//
//  GGXWhiteFurnaceTest.cpp - Validates anisotropic GGX math and
//    the GGXBRDF/GGXSPF material implementations:
//
//    1. NDF normalization: integral of D_aniso(h)*cos(h) = 1
//    2. VNDF PDF cross-validation: BRDF*cos/pdf == G2/G1(wi)
//    3. Energy conservation: E_ss = mean(G2/G1) via VNDF <= 1
//    4. Isotropic consistency: aniso(a,a) matches iso(a)
//    5. Height-correlated vs separable: G2 >= G1*G1 - epsilon
//    6. Material pointwise: GGXSPF.Scatter().pdf == GGXSPF.Pdf()
//
//  Build (from project root):
//    c++ -arch arm64 -Isrc/Library -I/opt/homebrew/include
//        -O3 -ffast-math -fno-finite-math-only -funroll-loops -Wall -pedantic
//        (-fno-finite-math-only is REQUIRED to match production since
//         2026-07-29; without it std::isfinite/isnan fold to constants
//         and NaN-sentinel assertions silently pass -- see CLAUDE.md.)
//        -Wno-c++11-long-long -DCOLORS_RGB -DMERSENNE53
//        -DNO_TIFF_SUPPORT -DNO_EXR_SUPPORT -DRISE_ENABLE_MAILBOXING
//        -c tests/GGXWhiteFurnaceTest.cpp -o tests/GGXWhiteFurnaceTest.o
//    c++ -arch arm64 -o tests/ggx_furnace_test tests/GGXWhiteFurnaceTest.o
//        bin/librise.a -L/opt/homebrew/lib -lpng -lz
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;

// ============================================================
//  Configuration
// ============================================================

static const int NDF_QUAD_THETA  = 200;
static const int NDF_QUAD_PHI    = 400;
static const double NDF_TOL      = 0.02;     // 2% tolerance for NDF normalization

static const int VNDF_SAMPLES    = 500000;

static const int ESS_SAMPLES     = 200000;
static const double ESS_TOL      = 0.02;     // E_ss must be <= 1.0 + tolerance

static const int ISO_SAMPLES     = 100000;
static const double ISO_TOL      = 0.03;     // 3% tolerance for iso vs aniso comparison

static const int G2_SAMPLES      = 100000;

// ============================================================
//  Stub object for IOR stack operations
// ============================================================

static StubObject* g_stubObject = 0;

// ============================================================
//  Test 1: Anisotropic NDF normalization
//  integral_hemisphere D(h) * cos(theta_h) dw_h = 1
// ============================================================

static bool TestNDFNormalization(
	Scalar alpha_x,
	Scalar alpha_y
	)
{
	double sum = 0;
	const double dTheta = PI_OV_TWO / NDF_QUAD_THETA;
	const double dPhi   = TWO_PI / NDF_QUAD_PHI;

	for( int t = 0; t < NDF_QUAD_THETA; t++ )
	{
		const double theta = (t + 0.5) * dTheta;
		const double sinTheta = sin( theta );
		const double cosTheta = cos( theta );

		for( int p = 0; p < NDF_QUAD_PHI; p++ )
		{
			const double phi = (p + 0.5) * dPhi;
			const Vector3 h_local(
				sinTheta * cos(phi),
				sinTheta * sin(phi),
				cosTheta
			);

			const double D = MicrofacetUtils::GGX_D_Aniso<Scalar>( alpha_x, alpha_y, h_local );
			sum += D * cosTheta * sinTheta * dTheta * dPhi;
		}
	}

	const double err = fabs( sum - 1.0 );
	std::cout << "  NDF norm (ax=" << alpha_x << ", ay=" << alpha_y << "): "
	          << std::fixed << std::setprecision(6) << sum
	          << "  err=" << err;

	if( err > NDF_TOL ) {
		std::cout << "  FAIL" << std::endl;
		return false;
	}
	std::cout << "  OK" << std::endl;
	return true;
}

// ============================================================
//  Test 2: VNDF PDF pointwise cross-validation
//  For each VNDF-sampled direction, verify that:
//    BRDF_spec * cosWo / pdf  ==  G2 / G1(wi)
//  where BRDF_spec = D * G2 / (4 * cosWi * cosWo) with F=1.
//  Both expressions compute the same quantity analytically;
//  agreement validates that VNDF_Pdf_Aniso is consistent with
//  the sampling density of VNDF_Sample_Aniso.
// ============================================================

static bool TestVNDFCrossValidation(
	Scalar alpha_x,
	Scalar alpha_y,
	Scalar incomingTheta
	)
{
	OrthonormalBasis3D onb;
	onb.CreateFromW( Vector3(0,0,1) );

	const Scalar sinT = sin( incomingTheta );
	const Scalar cosT = cos( incomingTheta );
	const Vector3 wi( sinT, 0, cosT );
	const Scalar cosWi = cosT;

	RandomNumberGenerator rng;
	int validCount = 0;
	int mismatchCount = 0;
	double maxRelErr = 0;

	for( int i = 0; i < VNDF_SAMPLES; i++ )
	{
		const Scalar u1 = rng.CanonicalRandom();
		const Scalar u2 = rng.CanonicalRandom();
		const Vector3 m = MicrofacetUtils::VNDF_Sample_Aniso( wi, onb, alpha_x, alpha_y, u1, u2 );

		const Scalar wiDotM = Vector3Ops::Dot( wi, m );
		if( wiDotM <= 0 ) continue;

		const Vector3 wo = Vector3Ops::Normalize( m * (2.0 * wiDotM) - wi );
		const Scalar cosWo = Vector3Ops::Dot( wo, onb.w() );
		if( cosWo <= 0 ) continue;

		const Vector3 wi_local(
			Vector3Ops::Dot( wi, onb.u() ),
			Vector3Ops::Dot( wi, onb.v() ),
			Vector3Ops::Dot( wi, onb.w() )
		);
		const Vector3 wo_local(
			Vector3Ops::Dot( wo, onb.u() ),
			Vector3Ops::Dot( wo, onb.v() ),
			Vector3Ops::Dot( wo, onb.w() )
		);
		const Vector3 h_local(
			Vector3Ops::Dot( m, onb.u() ),
			Vector3Ops::Dot( m, onb.v() ),
			Vector3Ops::Dot( m, onb.w() )
		);

		const Scalar D = MicrofacetUtils::GGX_D_Aniso<Scalar>( alpha_x, alpha_y, h_local );
		const Scalar G2 = MicrofacetUtils::GGX_G2_Aniso( alpha_x, alpha_y, wi_local, wo_local );
		const Scalar G1wi = MicrofacetUtils::GGX_G1_Aniso( alpha_x, alpha_y, wi_local );
		const Scalar pdf = MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, onb, alpha_x, alpha_y );

		if( pdf < 1e-20 || G1wi < 1e-10 || cosWi < 1e-10 ) continue;

		// BRDF_spec with F=1: D * G2 / (4 * cosWi * cosWo)
		const Scalar brdfVal = D * G2 / (4.0 * cosWi * cosWo);

		// Two equivalent expressions for the importance weight:
		const Scalar weight_analytic = G2 / G1wi;
		const Scalar weight_brdfpdf = brdfVal * cosWo / pdf;

		const Scalar denom = (weight_analytic > 1e-10) ? weight_analytic : 1.0;
		const Scalar relErr = fabs( weight_analytic - weight_brdfpdf ) / denom;

		if( relErr > maxRelErr ) maxRelErr = relErr;

		if( relErr > 1e-4 ) {
			mismatchCount++;
		}

		validCount++;
	}

	std::cout << "  VNDF cross-val (ax=" << alpha_x << ", ay=" << alpha_y
	          << ", theta=" << std::fixed << std::setprecision(1) << (incomingTheta * 180.0 / PI)
	          << "): maxErr=" << std::setprecision(8) << maxRelErr
	          << " mismatches=" << mismatchCount << "/" << validCount;

	if( mismatchCount > validCount / 1000 ) {
		std::cout << "  FAIL" << std::endl;
		return false;
	}
	std::cout << "  OK" << std::endl;
	return true;
}

// ============================================================
//  Test 3: Energy conservation (E_ss via VNDF sampling)
//  E_ss = (1/N) * sum[ G2(wi,wo) / G1(wi) ] <= 1.0
// ============================================================

static bool TestEnergyConservation(
	Scalar alpha_x,
	Scalar alpha_y,
	Scalar incomingTheta
	)
{
	OrthonormalBasis3D onb;
	onb.CreateFromW( Vector3(0,0,1) );

	const Scalar sinT = sin( incomingTheta );
	const Scalar cosT = cos( incomingTheta );
	const Vector3 wi( sinT, 0, cosT );

	RandomNumberGenerator rng;
	double sum = 0;
	int validCount = 0;

	for( int i = 0; i < ESS_SAMPLES; i++ )
	{
		const Scalar u1 = rng.CanonicalRandom();
		const Scalar u2 = rng.CanonicalRandom();
		const Vector3 m = MicrofacetUtils::VNDF_Sample_Aniso( wi, onb, alpha_x, alpha_y, u1, u2 );

		const Scalar wiDotM = Vector3Ops::Dot( wi, m );
		if( wiDotM <= 0 ) continue;

		const Vector3 wo = Vector3Ops::Normalize( m * (2.0 * wiDotM) - wi );
		const Scalar cosWo = Vector3Ops::Dot( wo, onb.w() );
		if( cosWo <= 0 ) continue;

		// Transform to local for G2 evaluation
		const Vector3 wi_local(
			Vector3Ops::Dot( wi, onb.u() ),
			Vector3Ops::Dot( wi, onb.v() ),
			Vector3Ops::Dot( wi, onb.w() )
		);
		const Vector3 wo_local(
			Vector3Ops::Dot( wo, onb.u() ),
			Vector3Ops::Dot( wo, onb.v() ),
			Vector3Ops::Dot( wo, onb.w() )
		);

		const Scalar G2 = MicrofacetUtils::GGX_G2_Aniso( alpha_x, alpha_y, wi_local, wo_local );
		const Scalar G1wi = MicrofacetUtils::GGX_G1_Aniso( alpha_x, alpha_y, wi_local );

		if( G1wi > 1e-10 )
		{
			sum += G2 / G1wi;
			validCount++;
		}
	}

	const double Ess = (validCount > 0) ? sum / validCount : 0;

	std::cout << "  E_ss (ax=" << alpha_x << ", ay=" << alpha_y
	          << ", theta=" << std::fixed << std::setprecision(1) << (incomingTheta * 180.0 / PI)
	          << "): " << std::setprecision(6) << Ess;

	if( Ess > 1.0 + ESS_TOL ) {
		std::cout << "  FAIL (exceeds 1.0)" << std::endl;
		return false;
	}
	std::cout << "  OK" << std::endl;
	return true;
}

// ============================================================
//  Test 4: Isotropic consistency
//  When alpha_x == alpha_y == alpha, aniso functions should
//  match isotropic functions.
// ============================================================

static bool TestIsotropicConsistency( Scalar alpha )
{
	OrthonormalBasis3D onb;
	onb.CreateFromW( Vector3(0,0,1) );

	RandomNumberGenerator rng;
	bool passed = true;

	// 4a. Pointwise NDF comparison
	for( int i = 0; i < 100; i++ )
	{
		const Scalar theta = rng.CanonicalRandom() * PI_OV_TWO * 0.99;
		const Scalar phi = rng.CanonicalRandom() * TWO_PI;
		const Vector3 h_local(
			sin(theta) * cos(phi),
			sin(theta) * sin(phi),
			cos(theta)
		);

		const Scalar D_iso  = MicrofacetUtils::GGX_D<Scalar>( alpha, h_local.z );
		const Scalar D_aniso = MicrofacetUtils::GGX_D_Aniso<Scalar>( alpha, alpha, h_local );

		if( D_iso > 1e-10 ) {
			const double relErr = fabs( D_iso - D_aniso ) / D_iso;
			if( relErr > 1e-6 ) {
				std::cout << "  NDF iso/aniso mismatch: D_iso=" << D_iso
				          << " D_aniso=" << D_aniso << std::endl;
				passed = false;
			}
		}
	}

	// 4b. G1 comparison
	for( int i = 0; i < 100; i++ )
	{
		const Scalar cosTheta = 0.01 + rng.CanonicalRandom() * 0.98;
		const Scalar phi = rng.CanonicalRandom() * TWO_PI;
		const Scalar sinTheta = sqrt( 1.0 - cosTheta * cosTheta );
		const Vector3 v_local( sinTheta * cos(phi), sinTheta * sin(phi), cosTheta );

		const Scalar G1_iso  = MicrofacetUtils::GGX_G1( alpha, cosTheta );
		const Scalar G1_aniso = MicrofacetUtils::GGX_G1_Aniso( alpha, alpha, v_local );

		if( G1_iso > 1e-10 ) {
			const double relErr = fabs( G1_iso - G1_aniso ) / G1_iso;
			if( relErr > 1e-4 ) {
				std::cout << "  G1 iso/aniso mismatch: G1_iso=" << G1_iso
				          << " G1_aniso=" << G1_aniso
				          << " cosTheta=" << cosTheta << std::endl;
				passed = false;
			}
		}
	}

	// 4c. G2 vs separable comparison -- G2 should generally be >= G1*G1
	//     (height-correlated is less lossy than separable)
	for( int i = 0; i < 100; i++ )
	{
		const Scalar cosWi = 0.05 + rng.CanonicalRandom() * 0.9;
		const Scalar cosWo = 0.05 + rng.CanonicalRandom() * 0.9;

		const Scalar G2_hc = MicrofacetUtils::GGX_G2( alpha, cosWi, cosWo );
		const Scalar G_sep = MicrofacetUtils::GGX_G( alpha, cosWi, cosWo );

		if( G2_hc < G_sep - 1e-6 ) {
			std::cout << "  G2_hc < G_sep: G2=" << G2_hc << " G_sep=" << G_sep
			          << " cosWi=" << cosWi << " cosWo=" << cosWo << std::endl;
			passed = false;
		}
	}

	// 4d. VNDF PDF comparison (MC: same distribution test)
	{
		const Vector3 wi( sin(0.5), 0, cos(0.5) );
		double pdfIsoSum = 0, pdfAnisoSum = 0;
		int count = 0;

		for( int i = 0; i < ISO_SAMPLES; i++ )
		{
			const Scalar u1 = rng.CanonicalRandom();
			const Scalar u2 = rng.CanonicalRandom();

			// Sample using isotropic method, evaluate both PDFs
			const Vector3 m = MicrofacetUtils::VNDF_Sample( wi, onb, alpha, u1, u2 );
			const Scalar wiDotM = Vector3Ops::Dot( wi, m );
			if( wiDotM <= 0 ) continue;

			const Vector3 wo = Vector3Ops::Normalize( m * (2.0 * wiDotM) - wi );
			const Scalar cosWo = Vector3Ops::Dot( wo, onb.w() );
			if( cosWo <= 0 ) continue;

			const Scalar pdf_iso  = MicrofacetUtils::VNDF_Pdf( wi, wo, onb.w(), alpha );
			const Scalar pdf_aniso = MicrofacetUtils::VNDF_Pdf_Aniso( wi, wo, onb, alpha, alpha );

			if( pdf_iso > 1e-10 ) {
				pdfIsoSum += pdf_iso;
				pdfAnisoSum += pdf_aniso;
				count++;
			}
		}

		if( count > 0 ) {
			const double relErr = fabs( pdfIsoSum - pdfAnisoSum ) / pdfIsoSum;
			if( relErr > ISO_TOL ) {
				std::cout << "  VNDF PDF iso/aniso mean mismatch: rel_err=" << relErr << std::endl;
				passed = false;
			}
		}
	}

	std::cout << "  Isotropic consistency (alpha=" << alpha << "): "
	          << (passed ? "OK" : "FAIL") << std::endl;
	return passed;
}

// ============================================================
//  Test 5: Height-correlated G2 >= separable G1*G1
// ============================================================

static bool TestG2VsSeparable( Scalar alpha )
{
	RandomNumberGenerator rng;
	int violations = 0;

	for( int i = 0; i < G2_SAMPLES; i++ )
	{
		const Scalar cosWi = 0.01 + rng.CanonicalRandom() * 0.98;
		const Scalar cosWo = 0.01 + rng.CanonicalRandom() * 0.98;

		const Scalar G2_hc = MicrofacetUtils::GGX_G2( alpha, cosWi, cosWo );
		const Scalar G_sep = MicrofacetUtils::GGX_G( alpha, cosWi, cosWo );

		if( G2_hc < G_sep - 1e-6 ) {
			violations++;
		}
	}

	std::cout << "  G2 >= G_sep (alpha=" << alpha << "): violations=" << violations;
	if( violations > 0 ) {
		std::cout << "  FAIL" << std::endl;
		return false;
	}
	std::cout << "  OK" << std::endl;
	return true;
}

// ============================================================
//  Test 6: Material-level BRDF/SPF pointwise consistency
//  Instantiate actual GGXBRDF and GGXSPF classes, scatter via
//  SPF, then verify kray * pdf == BRDF::value(wo,ri) * cosWo.
//  This catches Fresnel-path and weight-derivation bugs that
//  the MicrofacetUtils-only tests above cannot detect.
// ============================================================

static RayIntersectionGeometric MakeRI( double incomingTheta )
{
	double sinT = sin(incomingTheta);
	double cosT = cos(incomingTheta);
	Vector3 inDir( sinT, 0, -cosT );

	Ray inRay( Point3(sinT, 0, 1.0), inDir );
	RasterizerState rs = {0, 0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 1.0 / cosT;
	ri.ptIntersection = Point3(0, 0, 0);
	ri.vNormal = Vector3(0, 0, 1);
	ri.onb.CreateFromW( Vector3(0, 0, 1) );
	ri.ptCoord = Point2(0.5, 0.5);

	return ri;
}

static bool TestMaterialPointwiseConsistency(
	Scalar alphaXval,
	Scalar alphaYval,
	Scalar incomingTheta,
	int numSamples,
	FresnelMode fresnelMode = eFresnelConductor
	)
{
	// Create painters.  In schlick_f0 mode `specular` is interpreted as F0
	// directly; we use 0.5 to give a clear specular contribution that's
	// neither pure-dielectric (0.04) nor pure-metal (~baseColor).
	const Scalar specVal = (fresnelMode == eFresnelSchlickF0) ? 0.5 : 0.8;
	UniformColorPainter* diffuse = new UniformColorPainter( RISEPel(0.3, 0.3, 0.3) );  diffuse->addref();
	UniformColorPainter* specular = new UniformColorPainter( RISEPel(specVal, specVal, specVal) );  specular->addref();
	UniformScalarPainter* pAlphaX = new UniformScalarPainter( alphaXval );  pAlphaX->addref();
	UniformScalarPainter* pAlphaY = new UniformScalarPainter( alphaYval );  pAlphaY->addref();
	UniformScalarPainter* ior = new UniformScalarPainter(2.5);  ior->addref();
	UniformScalarPainter* ext = new UniformScalarPainter(3.0);  ext->addref();

	GGXBRDF* brdf = new GGXBRDF( *diffuse, *specular, *pAlphaX, *pAlphaY, *ior, *ext, fresnelMode );  brdf->addref();
	GGXSPF*  spf = new GGXSPF( *diffuse, *specular, *pAlphaX, *pAlphaY, *ior, *ext, fresnelMode );   spf->addref();

	RayIntersectionGeometric ri = MakeRI( incomingTheta );

	RandomNumberGenerator rng;
	IndependentSampler sampler( rng );
	IORStack iorStack = MakeTestIORStack( g_stubObject );
	const Vector3 n = ri.onb.w();

	int validSamples = 0;
	int pdfFailures = 0;
	double maxPdfErr = 0;

	// Accumulate two independent MC estimates of directional albedo:
	//   spfEstimate = mean(kray)              [SPF importance sampling]
	//   brdfEstimate = mean(BRDF*cos/mixPdf)  [BRDF evaluated at SPF-sampled directions]
	// Both should converge to integral(BRDF * cos dw) if kray and BRDF are consistent.
	double spfAccum = 0;
	double brdfAccum = 0;
	int furnaceSamples = 0;

	for( int i = 0; i < numSamples; i++ )
	{
		ScatteredRayContainer scattered;
		spf->Scatter( ri, sampler, scattered, iorStack );

		for( unsigned int r = 0; r < scattered.Count(); r++ )
		{
			const ScatteredRay& scat = scattered[r];
			if( scat.isDelta ) continue;

			const Vector3 wo = scat.ray.Dir();
			const Scalar cosWo = Vector3Ops::Dot( wo, n );
			if( cosWo <= 0 ) continue;

			// Evaluate BRDF at this direction
			const RISEPel brdfVal = brdf->value( wo, ri );
			const Scalar brdfMax = ColorMath::MaxValue( brdfVal );
			const Scalar krayMax = ColorMath::MaxValue( scat.kray );

			if( brdfMax < 1e-10 && krayMax < 1e-10 ) continue;

			const Scalar spfPdf = spf->Pdf( ri, wo, iorStack );
			if( spfPdf < 1e-10 ) continue;

			validSamples++;

			// Check 1: scat.pdf == SPF::Pdf(wo) (PDF self-consistency)
			const Scalar pdfErr = (scat.pdf > 1e-10) ?
				fabs(scat.pdf - spfPdf) / scat.pdf : 0;
			if( pdfErr > 1e-4 ) pdfFailures++;
			if( pdfErr > maxPdfErr ) maxPdfErr = pdfErr;

			// Accumulate both MC estimates of the directional albedo.
			// kray is the per-lobe throughput weight (includes 1/pSelect);
			// BRDF*cos/mixPdf is the full-BRDF importance weight.
			// They differ per-sample (kray is for one lobe, BRDF is all lobes)
			// but their means must converge to the same integral.
			spfAccum += krayMax;
			brdfAccum += brdfMax * cosWo / spfPdf;
			furnaceSamples++;
		}
	}

	// Mean of both MC estimators
	const double spfAlbedo = (furnaceSamples > 0) ? spfAccum / furnaceSamples : 0;
	const double brdfAlbedo = (furnaceSamples > 0) ? brdfAccum / furnaceSamples : 0;

	const char* modeLabel = (fresnelMode == eFresnelSchlickF0) ? "schlick" : "cond";
	std::cout << "  Material test [" << modeLabel << "] (ax=" << alphaXval << ", ay=" << alphaYval
	          << ", theta=" << std::fixed << std::setprecision(1) << (incomingTheta * 180.0 / PI)
	          << "): valid=" << validSamples
	          << " pdfFail=" << pdfFailures
	          << " maxPdfErr=" << std::setprecision(6) << maxPdfErr
	          << " spfAlbedo=" << std::setprecision(4) << spfAlbedo
	          << " brdfAlbedo=" << std::setprecision(4) << brdfAlbedo;

	brdf->release();
	spf->release();
	diffuse->release();
	specular->release();
	pAlphaX->release();
	pAlphaY->release();
	ior->release();
	ext->release();

	bool passed = true;

	// PDF consistency: no more than 1% failures at 1e-4 tolerance
	if( pdfFailures > validSamples / 100 ) {
		std::cout << "  FAIL (pdf)" << std::endl;
		passed = false;
	}
	// SPF and BRDF estimators must agree within 5% (statistical convergence)
	else if( brdfAlbedo > 1e-3 && fabs(spfAlbedo - brdfAlbedo) / brdfAlbedo > 0.05 ) {
		std::cout << "  FAIL (SPF/BRDF mismatch: " << spfAlbedo << " vs " << brdfAlbedo << ")" << std::endl;
		passed = false;
	}
	// Energy conservation: albedo must not exceed 1.0 + tolerance
	else if( spfAlbedo > 1.05 ) {
		std::cout << "  FAIL (energy gain: " << spfAlbedo << ")" << std::endl;
		passed = false;
	}
	else {
		std::cout << "  OK" << std::endl;
	}
	return passed;
}

// ============================================================
//  Test 8: Dispersive thin-film conductor interface range (DL-37)
//  A passive dispersive spectrum can yield an out-of-gamut RGB
//  preview component > 1; GGXInterfaceFresnel::Directional must
//  project to [0,1] before complements so (1-A_i)(1-A_o) stays
//  non-negative and Mean() integrates the projected directional
//  function consistently.
// ============================================================

namespace
{
	class NotchedIOR : public UniformScalarPainter
	{
	public:
		NotchedIOR() : UniformScalarPainter( 2.0 ) {}
		Scalar GetValueAtNM( const RayIntersectionGeometric&, Scalar nm ) const override
		{
			return ( nm >= 505.0 && nm <= 530.0 ) ? Scalar( 1.0 ) : Scalar( 2.0 );
		}
	};

	class DiffuseDraw : public ISampler
	{
		unsigned int count = 0;
	public:
		Scalar Get1D() override { return count++ == 0 ? Scalar( 0.0 ) : Scalar( 0.5 ); }
		Point2 Get2D() override { const Scalar u = Get1D(); const Scalar v = Get1D(); return Point2( u, v ); }
		void StartStream( int ) override {}
	};
}

static bool TestThinFilmDispersiveRange()
{
	auto* white = new UniformColorPainter( RISEPel( 1.0 ) );
	auto* black = new UniformColorPainter( RISEPel( 0.0 ) );
	auto* alpha = new UniformScalarPainter( 0.16 );
	auto* eta   = new NotchedIOR();
	auto* zero  = new UniformScalarPainter( 0.0 );
	auto* film  = new UniformScalarPainter( 1.5 );
	auto* spf   = new GGXSPF( *white, *white, *alpha, *alpha, *eta, *zero, eFresnelThinFilmConductor, nullptr, film, zero, zero );
	auto* bare  = new GGXBRDF( *black, *white, *alpha, *alpha, *eta, *zero, eFresnelThinFilmConductor, nullptr, film, zero, zero );
	auto* mixed = new GGXBRDF( *white, *white, *alpha, *alpha, *eta, *zero, eFresnelThinFilmConductor, nullptr, film, zero, zero );

	const Scalar mu = 0.001;
	Ray ray( Point3( 0, 0, 1 ), Vector3( std::sqrt( 1.0 - mu * mu ), 0, -mu ) );
	RasterizerState state = { 0, 0 };
	RayIntersectionGeometric ri( ray, state );
	ri.bHit = true;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.vGeomNormal = ri.vNormal;
	ri.ambientIOR = 1.0;

	bool good = true;
	const GGXInterfaceFresnel iface { ri, eFresnelThinFilmConductor, *white, *eta, *zero, film, zero, zero };
	const RISEPel grazingA = iface.Directional( mu );
	const RISEPel ifaceMean = iface.Mean();
	const RISEPel transGrazing = GGXInterfaceFresnel::Transmission( grazingA, ifaceMean );
	for( int c = 0; c < 3; ++c ) {
		if( !std::isfinite( grazingA[c] ) || grazingA[c] < 0.0 || grazingA[c] > 1.0 ) good = false;
		if( !std::isfinite( ifaceMean[c] ) || ifaceMean[c] < 0.0 || ifaceMean[c] > 1.0 ) good = false;
		if( !std::isfinite( transGrazing[c] ) || transGrazing[c] < 0.0 || transGrazing[c] > 1.0 ) good = false;
	}

	DiffuseDraw sampler;
	ScatteredRayContainer rays;
	IORStack stack = MakeTestIORStack( g_stubObject );
	spf->Scatter( ri, sampler, rays, stack );
	if( rays.Count() != 1 ) good = false;
	for( unsigned int i = 0; i < rays.Count(); ++i ) {
		for( int c = 0; c < 3; ++c ) {
			if( !std::isfinite( rays[i].kray[c] ) || rays[i].kray[c] < 0.0 ) good = false;
		}
	}

	RISEPel integrated( 0.0 );
	const int quadrature = 2048;
	for( int i = 0; i < quadrature; ++i ) {
		const Scalar cosine = ( i + 0.5 ) / quadrature;
		const RISEPel value = iface.Directional( cosine );
		for( int c = 0; c < 3; ++c ) {
			if( !std::isfinite( value[c] ) || value[c] < 0.0 || value[c] > 1.0 ) good = false;
		}
		integrated = integrated + value * ( 2.0 * cosine / quadrature );
	}

	RISEPel bareMean( 0.0 ), mixedMean( 0.0 );
	if( !bare->hemisphericalAlbedo( ri, bareMean ) || !mixed->hemisphericalAlbedo( ri, mixedMean ) ) good = false;
	Scalar maxMeanErr = 0.0;
	Scalar maxGuideErr = 0.0;
	for( int c = 0; c < 3; ++c ) {
		const Scalar meanErr = std::fabs( ifaceMean[c] - integrated[c] );
		if( !std::isfinite( meanErr ) || meanErr > 2e-4 ) good = false;
		maxMeanErr = r_max( maxMeanErr, meanErr );

		const Scalar reference = ( 1.0 - integrated[c] ) * ( 1.0 - integrated[c] );
		const Scalar guideErr = std::fabs( ( mixedMean[c] - bareMean[c] ) - reference );
		if( !std::isfinite( guideErr ) || guideErr > 2e-4 ) good = false;
		maxGuideErr = r_max( maxGuideErr, guideErr );
	}

	if( rays.Count() == 1 ) {
		const Vector3 light = rays[0].ray.Dir();
		const RISEPel diffuse = mixed->value( light, ri ) - bare->value( light, ri );
		for( int c = 0; c < 3; ++c ) {
			if( !std::isfinite( diffuse[c] ) || diffuse[c] < -1e-12 ) good = false;
		}
		const Scalar testNMs[3] = { 450.0, 517.5, 650.0 };
		for( int k = 0; k < 3; ++k ) {
			DiffuseDraw nmSampler;
			ScatteredRayContainer nmRays;
			spf->ScatterNM( ri, nmSampler, testNMs[k], nmRays, stack );
			if( nmRays.Count() != 1 ) good = false;
			for( unsigned int i = 0; i < nmRays.Count(); ++i ) {
				if( !std::isfinite( nmRays[i].krayNM ) || nmRays[i].krayNM < 0.0 ) good = false;
			}
		}
	}

	std::cout << "  Thin-film dispersive range: maxMeanErr=" << std::setprecision(6) << maxMeanErr
	          << " maxGuideErr=" << maxGuideErr << ( good ? "  OK" : "  FAIL" ) << std::endl;

	mixed->release();
	bare->release();
	spf->release();
	film->release();
	zero->release();
	eta->release();
	alpha->release();
	black->release();
	white->release();
	return good;
}

// ============================================================
//  Main
// ============================================================

int Run()
{
	std::cout << "=== GGX White Furnace Test ===" << std::endl;
	bool allPassed = true;

	// Stub object for IOR stack operations (mimics scene object identity)
	g_stubObject = new StubObject();
	g_stubObject->addref();

	// Test 1: NDF normalization
	std::cout << std::endl << "--- Test 1: NDF Normalization ---" << std::endl;
	{
		Scalar alphaX[] = { 0.1, 0.3, 0.5, 0.8, 1.0, 0.05, 0.1, 0.3 };
		Scalar alphaY[] = { 0.1, 0.3, 0.5, 0.8, 1.0, 0.5,  0.8, 0.05 };
		for( int i = 0; i < 8; i++ ) {
			allPassed &= TestNDFNormalization( alphaX[i], alphaY[i] );
		}
	}

	// Test 2: VNDF PDF cross-validation
	std::cout << std::endl << "--- Test 2: VNDF PDF Cross-Validation ---" << std::endl;
	{
		Scalar alphaX[] = { 0.1, 0.3, 0.5, 0.1, 0.3 };
		Scalar alphaY[] = { 0.1, 0.3, 0.5, 0.5, 0.05 };
		Scalar thetas[] = { 0.0, 0.3, 0.8, 1.2, 1.4 };

		for( int a = 0; a < 5; a++ ) {
			for( int t = 0; t < 5; t++ ) {
				allPassed &= TestVNDFCrossValidation( alphaX[a], alphaY[a], thetas[t] );
			}
		}
	}

	// Test 3: Energy conservation
	std::cout << std::endl << "--- Test 3: Energy Conservation (E_ss) ---" << std::endl;
	{
		Scalar alphaX[] = { 0.1, 0.3, 0.5, 0.8, 0.1, 0.3 };
		Scalar alphaY[] = { 0.1, 0.3, 0.5, 0.8, 0.5, 0.05 };
		Scalar thetas[] = { 0.0, 0.5, 1.0, 1.4 };

		for( int a = 0; a < 6; a++ ) {
			for( int t = 0; t < 4; t++ ) {
				allPassed &= TestEnergyConservation( alphaX[a], alphaY[a], thetas[t] );
			}
		}
	}

	// Test 4: Isotropic consistency
	std::cout << std::endl << "--- Test 4: Isotropic Consistency ---" << std::endl;
	{
		Scalar alphas[] = { 0.05, 0.1, 0.3, 0.5, 0.8, 1.0 };
		for( int i = 0; i < 6; i++ ) {
			allPassed &= TestIsotropicConsistency( alphas[i] );
		}
	}

	// Test 5: G2 >= G_separable
	std::cout << std::endl << "--- Test 5: G2 Height-Correlated >= G Separable ---" << std::endl;
	{
		Scalar alphas[] = { 0.05, 0.1, 0.3, 0.5, 0.8, 1.0 };
		for( int i = 0; i < 6; i++ ) {
			allPassed &= TestG2VsSeparable( alphas[i] );
		}
	}

	// Test 6: Material-level pointwise consistency (exercises GGXBRDF + GGXSPF
	// in eFresnelConductor mode — preserves the existing regression coverage)
	std::cout << std::endl << "--- Test 6: Material BRDF/SPF Pointwise Consistency [conductor] ---" << std::endl;
	{
		// Initialize the global log to prevent null pointer crashes
		GlobalLog();

		// P3-f (debt-ggx3 review): the last row (0.8,0.1) is the P1's
		// blind spot fixed elsewhere in this slice -- every prior row
		// here has alphaX<=alphaY, so none of them exercised
		// GGXBRDF/GGXSPF's Kulla-Conty energy-compensation lookup with
		// alphaX the LARGER of the pair (e.g. every glTF
		// pbrmetallicroughness_material's convention).
		Scalar alphaX[] = { 0.2, 0.5, 0.2, 0.1, 0.8 };
		Scalar alphaY[] = { 0.2, 0.5, 0.5, 0.8, 0.1 };
		Scalar thetas[] = { 0.3, 0.8, 1.2 };

		for( int a = 0; a < 5; a++ ) {
			for( int t = 0; t < 3; t++ ) {
				allPassed &= TestMaterialPointwiseConsistency( alphaX[a], alphaY[a], thetas[t], 10000, eFresnelConductor );
			}
		}
	}

	// Test 7: Same battery, schlick_f0 mode.  Validates that PDF / kray
	// derivation, multiscatter compensation, and the reciprocal interface diffuse
	// split all preserve PDF-self-consistency, SPF/BRDF agreement, and
	// energy conservation when the BRDF uses Schlick-from-F0 instead of
	// conductor Fresnel.
	std::cout << std::endl << "--- Test 7: Material BRDF/SPF Pointwise Consistency [schlick_f0] ---" << std::endl;
	{
		// P3-f (debt-ggx3 review): same alphaX>alphaY addition as Test 6.
		Scalar alphaX[] = { 0.2, 0.5, 0.2, 0.1, 0.8 };
		Scalar alphaY[] = { 0.2, 0.5, 0.5, 0.8, 0.1 };
		Scalar thetas[] = { 0.3, 0.8, 1.2 };

		for( int a = 0; a < 5; a++ ) {
			for( int t = 0; t < 3; t++ ) {
				allPassed &= TestMaterialPointwiseConsistency( alphaX[a], alphaY[a], thetas[t], 10000, eFresnelSchlickF0 );
			}
		}
	}

	// Test 8: Dispersive thin-film conductor interface range (DL-37)
	std::cout << std::endl << "--- Test 8: Dispersive Thin-Film Conductor Interface Range ---" << std::endl;
	allPassed &= TestThinFilmDispersiveRange();

	g_stubObject->release();

	// Summary
	std::cout << std::endl << "=== " << (allPassed ? "ALL TESTS PASSED" : "SOME TESTS FAILED") << " ===" << std::endl;
	return allPassed ? 0 : 1;
}

} // namespace Suite_GGXWhiteFurnaceTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "GGXConductorAmbientIORTest") == 0) {
		++ran;
		std::printf("\n--- [GGXConductorAmbientIORTest] ---\n");
		const int rc = Suite_GGXConductorAmbientIORTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GGXConductorAmbientIORTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GGXFresnelModeTest") == 0) {
		++ran;
		std::printf("\n--- [GGXFresnelModeTest] ---\n");
		const int rc = Suite_GGXFresnelModeTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GGXFresnelModeTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GGXTangentRotationScalarTest") == 0) {
		++ran;
		std::printf("\n--- [GGXTangentRotationScalarTest] ---\n");
		const int rc = Suite_GGXTangentRotationScalarTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GGXTangentRotationScalarTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GGXWhiteFurnaceTest") == 0) {
		++ran;
		std::printf("\n--- [GGXWhiteFurnaceTest] ---\n");
		const int rc = Suite_GGXWhiteFurnaceTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GGXWhiteFurnaceTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== GGXWhiteFurnaceSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
