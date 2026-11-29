//////////////////////////////////////////////////////////////////////
//
//  BSSRDFSamplingSuiteTest.cpp
//  Consolidated BSSRDF sampling, normalization, and projection normal tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cassert>
#include <cmath>
#include <iomanip>
#include <iostream>
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Interfaces/IRasterImageAccessor.h"
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Math3D/Constants.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/BSSRDFSampling.h"
#include "../src/Library/Utilities/RandomWalkSSS.h"
#include "../src/Library/Utilities/SSSCoefficients.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Painters/RGBScalarPainter.h"
#include "../src/Library/Materials/BurleyNormalizedDiffusionProfile.h"
#include "../src/Library/Materials/SubSurfaceScatteringMaterial.h"
#include "../src/Library/Materials/SubSurfaceScatteringSPF.h"
#include "../src/Library/Utilities/IORStack.h"
#include "../src/Library/Shaders/BSSRDFEntryAdapters.h"
#include <algorithm>
#include <vector>
#include "../src/Library/Intersection/RayIntersection.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Modifiers/NormalMap.h"
#include <cstdlib>
#include <numeric>
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Interfaces/IScalarPainter.h"

// ============================================================================
//  Sub-suite: BSSRDFNormalizationTest (from BSSRDFNormalizationTest.cpp)
// ============================================================================
namespace Suite_BSSRDFNormalizationTest {
//////////////////////////////////////////////////////////////////////
//
//  BSSRDFNormalizationTest.cpp - DL-48 directional Sw normalization.
//
//  The reference integrates the exact dielectric transmission law directly
//  (DL-306; it was the Schlick law until then).  It intentionally does not
//  copy a production normalization coefficient.  Test E (DL-306) checks that
//  the SSS surface reflection and the subsurface transmission partition the
//  interface: R + T = 1.
//  The profile-backed adapter uses Burley; constructing Donner-Jensen's
//  multipole fit here would add unrelated test cost to its shared Fresnel law.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{

static int gFailures = 0;
// The normalized cosine integrand has |second derivative| <= 21.
// Composite midpoint error is therefore <= 21/(24*N*N), below 3.3e-9
// at 16K bins. These tolerances cover that bound, the 32K reference
// quadrature, and floating-point direction/ratio evaluation.
static const Scalar kQuadratureTolerance = 2e-8;
static const Scalar kRatioTolerance = 5e-8;

class TestSampler : public ISampler
{
	RandomNumberGenerator rng;
public:
	explicit TestSampler( const unsigned int seed ) : rng( seed ) {}
	Scalar Get1D() { return rng.CanonicalRandom(); }
	// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
	Point2 Get2D() { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
};

static bool Close( const Scalar actual, const Scalar expected,
	const Scalar tolerance = kQuadratureTolerance )
{
	return std::fabs( actual - expected ) <= tolerance *
		std::fmax( Scalar(1), std::fabs(expected) );
}

static void RequireFinitePositive( const Scalar value, const char* label )
{
	if( !std::isfinite(value) || value <= 0 ) {
		std::cerr << "FAIL: " << label << " must be finite and positive, got "
			<< value << std::endl;
		++gFailures;
	}
}

// Unpolarized dielectric Fresnel reflectance from ni into nt at incidence
// cosine cosI -- an independent transcription of the textbook formula
// (not Optics::CalculateDielectricReflectanceCosine).
static Scalar IndependentExactReflectance( const Scalar cosI, const Scalar ni, const Scalar nt )
{
	const Scalar sin2T = (ni / nt) * (ni / nt) * (1.0 - cosI * cosI);
	if( sin2T >= 1.0 ) {
		return 1.0;
	}
	const Scalar cosT = sqrt( 1.0 - sin2T );
	const Scalar rs = (ni * cosI - nt * cosT) / (ni * cosI + nt * cosT);
	const Scalar rp = (nt * cosI - ni * cosT) / (nt * cosI + ni * cosT);
	return 0.5 * (rs * rs + rp * rp);
}

// DL-306: the SSS boundary transmits with the EXACT dielectric law (the one
// SubSurfaceScatteringSPF reflects with).  DL-48 wrote this oracle for the
// Schlick law the profiles used until then.
static Scalar IndependentTransmission( const Scalar cosine, const Scalar eta )
{
	return 1.0 - IndependentExactReflectance( cosine, 1.0, eta );
}

// c = integral(Ft(w) cos(theta) dw) / PI = 2 * integral_0^1 Ft(mu) mu dmu,
// by a 2^20-bin midpoint rule.  The integrand is continuous (a square-root
// edge at the critical cosine for eta < 1), so the rule's error is below
// 1e-9.  This quadrature is the oracle for the normalized directional law
// and has no production constant.
static Scalar IndependentCosineNormalization( const Scalar eta )
{
	const int count = 1 << 20;
	Scalar sum = 0;
	for( int i = 0; i < count; ++i ) {
		const Scalar cosine = (Scalar(i) + 0.5) / count;
		sum += 2.0 * cosine * IndependentTransmission( cosine, eta );
	}
	return sum / count;
}

static RayIntersectionGeometric MakeSurfaceRI()
{
	const Point3 point( 0, -1, 0 );
	const Vector3 normal( 0, -1, 0 );
	const Vector3 incoming( 0, 1, 0 );
	RayIntersectionGeometric ri(
		Ray( Point3Ops::mkPoint3(point, -incoming * 2.0), incoming ),
		nullRasterizerState );
	ri.bHit = true;
	ri.ptIntersection = point;
	ri.vNormal = normal;
	ri.vGeomNormal = normal;
	ri.onb.CreateFromW( normal );
	return ri;
}

static Object* MakeUnitSphere()
{
	SphereGeometry* geometry = new SphereGeometry( 1.0 );
	geometry->addref();
	Object* object = new Object( geometry );
	object->addref();
	geometry->release();
	return object;
}

template<typename Evaluate>
static Scalar IntegrateActual( const Evaluate& evaluate, const char* label )
{
	const int count = 16384;
	Scalar sum = 0;
	for( int i = 0; i < count; ++i ) {
		const Scalar cosine = (Scalar(i) + 0.5) / count;
		const Scalar value = evaluate( cosine );
		RequireFinitePositive( value, label );
		sum += TWO_PI * cosine * value;
	}
	return sum / count;
}

static void RequireUnitIntegral( const char* label, const Scalar eta,
	const Scalar integral )
{
	std::cout << "  " << label << " eta=" << eta
		<< " integral=" << std::setprecision(10) << integral << std::endl;
	if( !Close(integral, 1.0) ) {
		std::cerr << "FAIL: " << label << " eta=" << eta
			<< " has cosine-hemisphere integral " << integral
			<< ", expected 1" << std::endl;
		++gFailures;
	}
}

static Vector3 DirectionForCosine( const Scalar cosine )
{
	return Vector3( sqrt(1.0 - cosine*cosine), -cosine, 0 );
}

static void TestDirectionalEvaluators()
{
	std::cout << "Test A: helper and RGB/NM entry adapters integrate to one" << std::endl;
	const Scalar iors[] = { 1.00, 1.10, 1.30, 1.50, 2.00 };
	const RayIntersectionGeometric ri = MakeSurfaceRI();

	for( const Scalar eta : iors )
	{
		UniformScalarPainter* ior = new UniformScalarPainter( eta ); ior->addref();
		RGBScalarPainter* absorption =
			new RGBScalarPainter( 0.05, 0.10, 0.20 ); absorption->addref();
		RGBScalarPainter* scattering =
			new RGBScalarPainter( 1.0, 1.0, 1.0 ); scattering->addref();
		BurleyNormalizedDiffusionProfile* profile =
			new BurleyNormalizedDiffusionProfile( *ior, *absorption, *scattering, 0.0 );
		profile->addref();

		const Scalar independentNormalization =
			IndependentCosineNormalization( eta );
		RequireFinitePositive( independentNormalization, "independent normalization" );
		RequireUnitIntegral( "independent normalized law", eta, IntegrateActual(
			[&]( const Scalar cosine ) {
				return IndependentTransmission(cosine, eta) /
					(independentNormalization * PI);
			}, "independent normalized law" ) );

		RequireUnitIntegral( "BSSRDFSampling::EvaluateSwWithFresnel", eta,
			IntegrateActual( [&]( const Scalar cosine ) {
				return BSSRDFSampling::EvaluateSwWithFresnel(
					profile->FresnelTransmission(cosine, ri), eta );
			}, "BSSRDFSampling::EvaluateSwWithFresnel" ) );

		BSSRDFAdapters::BSSRDFEntryBSDF diffusionEntry( profile, eta );
		RequireUnitIntegral( "BSSRDFEntryBSDF RGB", eta,
			IntegrateActual( [&]( const Scalar cosine ) {
				return diffusionEntry.value(DirectionForCosine(cosine), ri)[0];
			}, "BSSRDFEntryBSDF RGB" ) );
		RequireUnitIntegral( "BSSRDFEntryBSDF NM", eta,
			IntegrateActual( [&]( const Scalar cosine ) {
				return diffusionEntry.valueNM(DirectionForCosine(cosine), ri, 550.0);
			}, "BSSRDFEntryBSDF NM" ) );

		BSSRDFAdapters::RandomWalkEntryBSDF randomWalkEntry( eta );
		RequireUnitIntegral( "RandomWalkEntryBSDF RGB", eta,
			IntegrateActual( [&]( const Scalar cosine ) {
				return randomWalkEntry.value(DirectionForCosine(cosine), ri)[0];
			}, "RandomWalkEntryBSDF RGB" ) );
		RequireUnitIntegral( "RandomWalkEntryBSDF NM", eta,
			IntegrateActual( [&]( const Scalar cosine ) {
				return randomWalkEntry.valueNM(DirectionForCosine(cosine), ri, 550.0);
			}, "RandomWalkEntryBSDF NM" ) );

		profile->release();
		ior->release();
		absorption->release();
		scattering->release();
	}
}

static void RequireRatio( const char* label, const Scalar actual,
	const Scalar expected, const Scalar eta, bool& reported )
{
	if( !std::isfinite(actual) || !Close(actual, expected, kRatioTolerance) ) {
		if( reported ) return;
		std::cerr << "FAIL: " << label << " eta=" << eta
			<< " actual=" << actual << " expected=" << expected << std::endl;
		reported = true;
		++gFailures;
	}
}

// A real two-by-two texture makes the original and entry IOR differ.
// Both UV records are explicitly supplied: missing entry UV/signals is not needed
// to trigger the original-hit denominator / entry-hit numerator mismatch.
static void TestTexturedIORAdapter()
{
	std::cout << "Test D: textured IOR uses one record for Ft and normalization" << std::endl;
	IRasterImage* image = nullptr;
	RISE_API_CreateRISEColorRasterImage( &image, 2, 2, RISEColor(RISEPel(0,0,0),1) );
	image->SetPEL( 0, 0, RISEColor(RISEPel(1,1,1),1) );
	IRasterImageAccessor* accessor = nullptr;
	RISE_API_CreateNNBRasterImageAccessor( &accessor, *image );
	IScalarPainter* ior = nullptr;
	RISE_API_CreateTextureScalarPainterAffine( &ior, accessor, 0, 0.5, 1.5 );
	accessor->release(); image->release();
	RGBScalarPainter* absorption = new RGBScalarPainter(0.05,0.10,0.20); absorption->addref();
	RGBScalarPainter* scattering = new RGBScalarPainter(1,1,1); scattering->addref();
	SubSurfaceScatteringMaterial* material = new SubSurfaceScatteringMaterial(
		*ior, *absorption, *scattering, 0.0, 0.2 ); material->addref();
	ISubSurfaceDiffusionProfile* profile = material->GetDiffusionProfile();
	Object* sphere = MakeUnitSphere();
	for( int reverse = 0; reverse < 2; ++reverse ) {
		RayIntersectionGeometric original = MakeSurfaceRI();
		RayIntersectionGeometric entry = MakeSurfaceRI();
		original.ptCoord = reverse ? Point2(0.1,0.1) : Point2(0.75,0.75);
		entry.ptCoord = reverse ? Point2(0.75,0.75) : Point2(0.1,0.1);
		const Scalar originalEta = profile->GetIOR(original);
		const Scalar entryEta = profile->GetIOR(entry);
		const Scalar expectedOriginal = reverse ? 2.0 : 1.5;
		const Scalar expectedEntry = reverse ? 1.5 : 2.0;
		if( !Close(originalEta,expectedOriginal) || !Close(entryEta,expectedEntry) ) {
			std::cerr << "FAIL: real IOR texture must select distinct known texels" << std::endl;
			++gFailures;
		}
		std::cout << "  original IOR=" << originalEta << " entry IOR=" << entryEta << std::endl;
		BSSRDFAdapters::BSSRDFEntryBSDF adapter(profile, originalEta);
		RequireUnitIntegral("textured same-record RGB control", originalEta,
			IntegrateActual([&](Scalar mu) { return adapter.value(DirectionForCosine(mu),original)[0]; }, "textured control"));
		RequireUnitIntegral("textured entry RGB", entryEta,
			IntegrateActual([&](Scalar mu) { return adapter.value(DirectionForCosine(mu),entry)[0]; }, "textured RGB"));
		RequireUnitIntegral("textured entry NM", entryEta,
			IntegrateActual([&](Scalar mu) { return adapter.valueNM(DirectionForCosine(mu),entry,550); }, "textured NM"));
		for( int spectral = 0; spectral < 2; ++spectral ) {
			TestSampler sampler(3000 + reverse*2 + spectral);
			int active = 0;
			int sampleIORs[2] = { 0, 0 };
			bool reportedMismatch = false;
			for( int attempt = 0; attempt < 256; ++attempt ) {
				const auto sample = BSSRDFSampling::SampleEntryPoint(
					original,sphere,material,sampler,spectral ? 550.0 : 0.0);
				if( !sample.valid ) continue;
				++active;
				// DL-306: the adapter must evaluate the record the sample
				// was PRICED at -- the real probe hit, carrying its own
				// texture coordinates (exactly what PT's entry NEE record
				// and BDPT's entry vertex carry).  Under DL-48's Schlick
				// law the normalized Sw did not depend on the index at all
				// (1 - F0 cancelled against c), so this fixture could pair
				// the sample with the test's synthetic `entry` UV; under the
				// exact law Sw depends on the index, and the sphere's real
				// UV at the probe hit selects its own texel.
				RayIntersectionGeometric evaluated = entry;
				evaluated.vNormal = sample.entryNormal;
				evaluated.ptCoord = sample.ptCoord;
				evaluated.ptCoord1 = sample.ptCoord1;
				evaluated.bHasTexCoord1 = sample.bHasTexCoord1;
				const Scalar sampleEta = profile->GetIOR( evaluated );
				if( !Close( sampleEta, 1.5 ) && !Close( sampleEta, 2.0 ) ) {
					std::cerr << "FAIL: textured sample IOR must be one of the two texels" << std::endl;
					++gFailures;
				}
				sampleIORs[ Close( sampleEta, 2.0 ) ? 1 : 0 ]++;
				const Vector3 direction = sample.scatteredRay.Dir();
				if( spectral ) {
					RequireFinitePositive(sample.weightSpatialNM,"textured NM spatial weight");
					const Scalar continuation = sample.weightNM / sample.weightSpatialNM;
					RequireFinitePositive(continuation,"textured NM continuation");
					RequireRatio("textured NM adapter/continuation", adapter.valueNM(direction,evaluated,550)*PI,
						continuation,sampleEta,reportedMismatch);
				} else {
					const RISEPel sw = adapter.value(direction,evaluated);
					for( int channel = 0; channel < 3; ++channel ) {
						RequireFinitePositive(sample.weightSpatial[channel],"textured RGB spatial weight");
						const Scalar continuation = sample.weight[channel] / sample.weightSpatial[channel];
						RequireFinitePositive(continuation,"textured RGB continuation");
						RequireRatio("textured RGB adapter/continuation",sw[channel]*PI,
							continuation,sampleEta,reportedMismatch);
					}
				}
			}
			std::cout << "  textured " << (spectral ? "NM" : "RGB") << " original=" << originalEta
				<< " entry=" << entryEta << " active=" << active << "/256"
				<< " (priced at IOR 1.5 / 2: " << sampleIORs[0] << " / " << sampleIORs[1] << ")" << std::endl;
			if( active < 16 ) { ++gFailures; std::cerr << "FAIL: textured sample activity" << std::endl; }
		}
	}
	sphere->release(); material->release(); ior->release(); absorption->release(); scattering->release();
}

static void TestDiffusionSampleRatios()
{
	std::cout << "Test B: BSSRDF samples full/spatial ratio is normalized Sw" << std::endl;
	const Scalar iors[] = { 1.10, 1.30, 1.50 };
	const RayIntersectionGeometric ri = MakeSurfaceRI();
	Object* sphere = MakeUnitSphere();

	for( const Scalar eta : iors )
	{
		UniformScalarPainter* ior = new UniformScalarPainter( eta ); ior->addref();
		RGBScalarPainter* absorption =
			new RGBScalarPainter( 0.05, 0.10, 0.20 ); absorption->addref();
		RGBScalarPainter* scattering =
			new RGBScalarPainter( 1.0, 1.0, 1.0 ); scattering->addref();
		SubSurfaceScatteringMaterial* material = new SubSurfaceScatteringMaterial(
			*ior, *absorption, *scattering, 0.0, 0.2 );
		material->addref();
		const Scalar normalization = IndependentCosineNormalization( eta );

		for( int spectral = 0; spectral < 2; ++spectral )
		{
			TestSampler sampler( unsigned(1000 + eta*100 + spectral) );
			int active = 0;
			bool reportedMismatch = false;
			for( int attempt = 0; attempt < 512; ++attempt )
			{
				const Scalar nm = spectral ? 550.0 : 0.0;
				const BSSRDFSampling::SampleResult sample =
					BSSRDFSampling::SampleEntryPoint(ri, sphere, material, sampler, nm);
				if( !sample.valid ) continue;
				++active;
				const Scalar cosine = Vector3Ops::Dot(
					sample.scatteredRay.Dir(), sample.entryNormal );
				RequireFinitePositive( cosine, "BSSRDF sampled cosine" );
				const Scalar expected = IndependentTransmission(cosine, eta) / normalization;
				if( spectral ) {
					RequireFinitePositive( sample.weightSpatialNM, "BSSRDF NM spatial weight" );
					RequireRatio( "BSSRDF NM full/spatial", sample.weightNM /
						sample.weightSpatialNM, expected, eta, reportedMismatch );
				} else {
					for( int channel = 0; channel < 3; ++channel ) {
						RequireFinitePositive( sample.weightSpatial[channel],
							"BSSRDF RGB spatial weight" );
						RequireRatio( "BSSRDF RGB full/spatial", sample.weight[channel] /
							sample.weightSpatial[channel], expected, eta, reportedMismatch );
					}
				}
			}
			std::cout << "  BSSRDF " << (spectral ? "NM" : "RGB")
				<< " eta=" << eta << " active=" << active << "/512" << std::endl;
			if( active < 16 ) {
				std::cerr << "FAIL: BSSRDF " << (spectral ? "NM" : "RGB")
					<< " eta=" << eta << " did not produce enough valid samples"
					<< std::endl;
				++gFailures;
			}
		}

		material->release();
		ior->release();
		absorption->release();
		scattering->release();
	}
	sphere->release();
}

static void TestRandomWalkSampleRatios()
{
	std::cout << "Test C: random-walk samples full/spatial ratio isolates Sw" << std::endl;
	const Scalar iors[] = { 1.10, 1.30, 1.50 };
	const RayIntersectionGeometric ri = MakeSurfaceRI();
	Object* sphere = MakeUnitSphere();
	const RISEPel sigmaA( 0.0, 0.0, 0.0 );
	const RISEPel sigmaS( 0.05, 0.05, 0.05 );
	RISEPel sigmaT;
	SSSCoefficients::FromCoefficients( sigmaA, sigmaS, sigmaT );

	for( const Scalar eta : iors )
	{
		const Scalar normalization = IndependentCosineNormalization( eta );
		for( int spectral = 0; spectral < 2; ++spectral )
		{
			TestSampler sampler( unsigned(2000 + eta*100 + spectral) );
			int active = 0;
			bool reportedMismatch = false;
			for( int attempt = 0; attempt < 512; ++attempt )
			{
				const Scalar nm = spectral ? 550.0 : 0.0;
				const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
					ri, sphere, sigmaA, sigmaS, sigmaT, 0.0, eta, 16, sampler, nm );
				if( !sample.valid ) continue;
				++active;
				const Scalar cosine = Vector3Ops::Dot(
					sample.scatteredRay.Dir(), sample.entryNormal );
				RequireFinitePositive( cosine, "random-walk sampled cosine" );
				const Scalar expected = IndependentTransmission(cosine, eta) / normalization;

				// The division deliberately cancels the spatial survival weight.
				// DL-50 owns that estimator; this test covers only directional Sw.
				if( spectral ) {
					RequireFinitePositive( sample.weightSpatialNM,
						"random-walk NM spatial weight" );
					RequireRatio( "random-walk NM full/spatial", sample.weightNM /
						sample.weightSpatialNM, expected, eta, reportedMismatch );
				} else {
					for( int channel = 0; channel < 3; ++channel ) {
						RequireFinitePositive( sample.weightSpatial[channel],
							"random-walk RGB spatial weight" );
						RequireRatio( "random-walk RGB full/spatial", sample.weight[channel] /
							sample.weightSpatial[channel], expected, eta, reportedMismatch );
					}
				}
			}
			std::cout << "  random-walk " << (spectral ? "NM" : "RGB")
				<< " eta=" << eta << " active=" << active << "/512" << std::endl;
			if( active < 16 ) {
				std::cerr << "FAIL: random-walk " << (spectral ? "NM" : "RGB")
					<< " eta=" << eta << " did not produce enough valid samples"
					<< std::endl;
				++gFailures;
			}
		}
	}
	sphere->release();
}

// ================================================================
// Test E (DL-306): reflection + transmission partition at ONE interface.
//
// SubSurfaceScatteringSPF prices the surface REFLECTION of an SSS
// boundary with the exact dielectric Fresnel law; the integrators price
// the TRANSMISSION into the subsurface event with the profile's
// FresnelTransmission (diffusion) or the Sw adapters' law (random walk).
// Both halves describe the same interface, so at every exterior cosine
// R(mu) + T(mu) must be 1, and over a cosine-weighted incident hemisphere
// <R> + <T> must be 1.  Before DL-306 T was Schlick's approximation:
// <R> + <T> = 0.966 / 0.980 / 0.9992 / 1.006 at eta 1.05 / 1.128 / 1.33 /
// 1.5 (independent quadrature, recorded in docs/DEBT_LEDGER.md).
//
// Every quantity comes from production code EXCEPT the oracles:
//   R      the real SubSurfaceScatteringSPF (smooth), RGB kray and NM krayNM,
//          at an IOR stack whose top is the exterior index;
//   T      the real Burley profile's FresnelTransmission at a record whose
//          ambientIOR is that exterior index;
//   shape  the RandomWalkEntryBSDF / BSSRDFEntryBSDF adapters: pi*Sw(mu)
//          must be (1 - R(mu)) / c for ONE constant c at every mu (the
//          random walk's T lives only in this shape and in the integrators'
//          entry coin, which call the same helper);
//   c      that constant must equal an independent quadrature of
//          2 * integral (1 - F_exact(mu)) mu dmu.
// eta < 1 (a denser exterior) is included: past the critical angle the
// SPF reflects totally and T must be exactly 0.
// ================================================================

static RayIntersectionGeometric MakeIncidentRI( const Scalar mu, const Scalar exterior )
{
	RayIntersectionGeometric ri = MakeSurfaceRI();
	const Vector3 incoming = -DirectionForCosine( mu );
	ri.ray = Ray( Point3Ops::mkPoint3( ri.ptIntersection, -incoming * 2.0 ), incoming );
	ri.ambientIOR = exterior;
	return ri;
}

static void TestReflectionTransmissionPartition()
{
	std::cout << "Test E: SPF reflection + subsurface transmission partition (DL-306)" << std::endl;
	struct Case { Scalar interior, exterior; };
	// Relative indices 1.05 / 1.128 / 1.33 / 1.5 in air; 1.128 immersed
	// (1.5 in water); and the eta < 1 direction (1.33 in 1.5 glass, 1.5 in
	// 1.575).
	const Case cases[] = {
		{ 1.05, 1.0 }, { 1.128, 1.0 }, { 1.33, 1.0 }, { 1.5, 1.0 },
		{ 1.5, 1.33 }, { 1.33, 1.5 }, { 1.5, 1.575 } };
	const int count = 4096;

	for( const Case& cs : cases )
	{
		const Scalar eta = cs.interior / cs.exterior;
		UniformScalarPainter* ior = new UniformScalarPainter( cs.interior ); ior->addref();
		RGBScalarPainter* absorption = new RGBScalarPainter( 0.05, 0.10, 0.20 ); absorption->addref();
		RGBScalarPainter* scattering = new RGBScalarPainter( 1.0, 1.0, 1.0 ); scattering->addref();
		BurleyNormalizedDiffusionProfile* profile =
			new BurleyNormalizedDiffusionProfile( *ior, *absorption, *scattering, 0.0 );
		profile->addref();
		SubSurfaceScatteringSPF* spf = new SubSurfaceScatteringSPF( *ior, 0.0, 0.0, true );
		spf->addref();
		BSSRDFAdapters::BSSRDFEntryBSDF diffusionEntry( profile, cs.interior );
		BSSRDFAdapters::RandomWalkEntryBSDF walkEntry( cs.interior );
		const IORStack stack( cs.exterior );
		TestSampler sampler( 7000 );

		Scalar worstPoint = 0, meanR = 0, meanT = 0;
		Scalar cMinW = RISE_INFINITY, cMaxW = 0, cMinD = RISE_INFINITY, cMaxD = 0;
		bool tirExact = true;
		for( int i = 0; i < count; ++i )
		{
			const Scalar mu = (Scalar(i) + 0.5) / count;
			const RayIntersectionGeometric ri = MakeIncidentRI( mu, cs.exterior );

			ScatteredRayContainer rays, raysNM;
			spf->Scatter( ri, sampler, rays, stack );
			spf->ScatterNM( ri, sampler, 550.0, raysNM, stack );
			const Scalar R = rays.Count() == 1 ? rays[0].kray[0] : -1.0;
			const Scalar RNM = raysNM.Count() == 1 ? raysNM[0].krayNM : -1.0;
			const Scalar T = profile->FresnelTransmission( mu, ri );
			if( R < 0 || RNM < 0 || !std::isfinite(T) ) {
				std::cerr << "FAIL: partition eta=" << eta << " mu=" << mu
					<< " SPF did not emit one reflection ray" << std::endl;
				++gFailures;
				break;
			}
			worstPoint = std::fmax( worstPoint, std::fabs( R + T - 1.0 ) );
			worstPoint = std::fmax( worstPoint, std::fabs( RNM + T - 1.0 ) );
			meanR += 2.0 * mu * R / count;
			meanT += 2.0 * mu * T / count;
			if( R >= 1.0 && T != 0.0 ) tirExact = false;

			// Adapter shape: (1 - R) / (pi * Sw) must be one constant c.
			const Scalar oneMinusR = 1.0 - R;
			if( oneMinusR > 1e-3 ) {
				const Vector3 wi = DirectionForCosine( mu );
				const Scalar swW = walkEntry.value( wi, ri )[0];
				const Scalar swD = diffusionEntry.value( wi, ri )[0];
				if( swW > 0 && swD > 0 ) {
					const Scalar cW = oneMinusR / (PI * swW);
					const Scalar cD = oneMinusR / (PI * swD);
					cMinW = std::fmin( cMinW, cW ); cMaxW = std::fmax( cMaxW, cW );
					cMinD = std::fmin( cMinD, cD ); cMaxD = std::fmax( cMaxD, cD );
				} else {
					tirExact = false;
				}
			}
		}

		const Scalar cIndependent = IndependentCosineNormalization( eta );
		const Scalar hemi = meanR + meanT;
		std::cout << std::setprecision(9)
			<< "  n_s=" << cs.interior << " n_e=" << cs.exterior << " eta=" << eta
			<< "  <R>=" << meanR << " <T>=" << meanT << " <R>+<T>=" << hemi
			<< "  worst |R+T-1|=" << worstPoint
			<< "  c walk [" << cMinW << "," << cMaxW << "] diffusion [" << cMinD << "," << cMaxD << "]"
			<< " independent " << cIndependent << std::endl;

		if( !(worstPoint < 1e-4) ) {
			std::cerr << "FAIL: partition eta=" << eta << " pointwise |R+T-1| = " << worstPoint << std::endl;
			++gFailures;
		}
		if( !(std::fabs( hemi - 1.0 ) < 1e-4) ) {
			std::cerr << "FAIL: partition eta=" << eta << " hemispherical <R>+<T> = " << hemi << std::endl;
			++gFailures;
		}
		if( !tirExact ) {
			std::cerr << "FAIL: partition eta=" << eta << " transmission past total reflection" << std::endl;
			++gFailures;
		}
		// One constant across mu (the Sw SHAPE is 1 - R), equal to the
		// independent normalization of the exact law.
		const bool shapeW = cMaxW > 0 && (cMaxW - cMinW) <= 1e-7 * cMaxW &&
			std::fabs( cMaxW - cIndependent ) <= 1e-7;
		const bool shapeD = cMaxD > 0 && (cMaxD - cMinD) <= 1e-7 * cMaxD &&
			std::fabs( cMaxD - cIndependent ) <= 1e-7;
		if( !shapeW ) {
			std::cerr << "FAIL: partition eta=" << eta << " RandomWalkEntryBSDF Sw is not (1-R)/(c pi) with c = "
				<< cIndependent << std::endl;
			++gFailures;
		}
		if( !shapeD ) {
			std::cerr << "FAIL: partition eta=" << eta << " BSSRDFEntryBSDF Sw is not (1-R)/(c pi) with c = "
				<< cIndependent << std::endl;
			++gFailures;
		}

		spf->release();
		profile->release();
		ior->release();
		absorption->release();
		scattering->release();
	}

	// Near a matched index the production normalization switches from its
	// closed form to a linear interpolation (the closed form's log terms
	// cancel within 1e-3 of eta = 1).  Pin the whole neighbourhood, both
	// directions, against the independent quadrature; c is read through
	// the Sw helper, whose denominator it is (Sw at Ft = 1 is 1/(c pi)).
	const Scalar offsets[] = { 1e-6, 1e-5, 3e-5, 1e-4, 3e-4, 6e-4, 9.99e-4, 1e-3, 1.5e-3, 3e-3 };
	Scalar worstNearOne = 0;
	for( const Scalar e : offsets ) {
		for( int side = 0; side < 2; ++side ) {
			const Scalar eta = side ? 1.0 / (1.0 + e) : 1.0 + e;
			const Scalar cProduction = 1.0 / (PI * BSSRDFSampling::EvaluateSwWithFresnel( 1.0, eta ));
			worstNearOne = std::fmax( worstNearOne,
				std::fabs( cProduction - IndependentCosineNormalization( eta ) ) );
		}
	}
	std::cout << "  near eta = 1 (|eta - 1| in [1e-6, 3e-3], both sides): worst |c - c_independent| = "
		<< worstNearOne << std::endl;
	if( !(worstNearOne < 1e-6) ) {
		std::cerr << "FAIL: partition normalization near eta = 1 off by " << worstNearOne << std::endl;
		++gFailures;
	}
}

} // namespace

int Run()
{
	std::cout << "=== DL-48 BSSRDF Sw normalization ===" << std::endl;
	TestDirectionalEvaluators();
	TestDiffusionSampleRatios();
	TestRandomWalkSampleRatios();
	TestTexturedIORAdapter();
	TestReflectionTransmissionPartition();
	if( gFailures ) {
		std::cerr << "=== DL-48 normalization failures: " << gFailures << " ==="
			<< std::endl;
		return 1;
	}
	std::cout << "=== All DL-48 normalization tests passed ===" << std::endl;
	return 0;
}

} // namespace Suite_BSSRDFNormalizationTest

// ============================================================================
//  Sub-suite: BSSRDFProjectionNormalTest (from BSSRDFProjectionNormalTest.cpp)
// ============================================================================
namespace Suite_BSSRDFProjectionNormalTest {
//////////////////////////////////////////////////////////////////////
//
//  BSSRDFProjectionNormalTest.cpp - DL-54 geometric projection PDF.
//
//  SampleEntryPoint samples a disk, then converts that disk density to
//  surface area.  That conversion is geometry, so its three cosines use
//  the geometric normal.  A normal map changes the scattering frame but
//  cannot change how likely the unmodified sphere was to be probed.
//
//  The fixed exit record is synthetic, but the entry probe hits are produced
//  by a real SphereGeometry and NormalMap.  Paired samplers make the selected
//  probe hit and local cosine sample identical, while a retraced geometric
//  disk-to-area oracle checks the reported PDF itself.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{

static int gFailures = 0;
static const Scalar kTolerance = 5e-10;

class RecordingSampler : public ISampler
{
	RandomNumberGenerator rng;
	std::vector<Scalar> draws;

public:
	explicit RecordingSampler( const unsigned int seed ) : rng( seed ) {}

	Scalar Get1D()
	{
		const Scalar value = rng.CanonicalRandom();
		draws.push_back( value );
		return value;
	}

	Point2 Get2D()
	{
		const Scalar u = Get1D();
		const Scalar v = Get1D();
		return Point2( u, v );
	}
	const std::vector<Scalar>& Draws() const { return draws; }
};

static void Fail( const char* const label )
{
	std::cerr << "FAIL: " << label << std::endl;
	++gFailures;
}

static bool Close( const Scalar actual, const Scalar expected,
	const Scalar tolerance = kTolerance )
{
	return std::fabs( actual - expected ) <= tolerance *
		std::max( Scalar(1), std::fabs(expected) );
}

static void RequireFinitePositive( const Scalar value, const char* const label )
{
	if( !std::isfinite(value) || value <= 0 ) {
		std::cerr << "FAIL: " << label << " must be finite and positive, got "
			<< value << std::endl;
		++gFailures;
	}
}

static void RequireClose( const Scalar actual, const Scalar expected,
	const char* const label )
{
	if( !std::isfinite(actual) || !std::isfinite(expected) || !Close(actual,expected) ) {
		std::cerr << "FAIL: " << label << " actual=" << actual
			<< " expected=" << expected << std::endl;
		++gFailures;
	}
}

static Scalar Distance( const Point3& a, const Point3& b )
{
	return Vector3Ops::Magnitude( Vector3Ops::mkVector3(a,b) );
}

static Scalar Distance( const Vector3& a, const Vector3& b )
{
	return Vector3Ops::Magnitude( a - b );
}

static bool RequireDistanceAtMost( const Point3& actual, const Point3& expected,
	const Scalar tolerance, const char* const label )
{
	const Scalar distance = Distance( actual, expected );
	if( !std::isfinite(distance) || distance > tolerance ) {
		std::cerr << "FAIL: " << label << " distance=" << distance
			<< " tolerance=" << tolerance << std::endl;
		++gFailures;
		return false;
	}
	return true;
}

static bool RequireDistanceAtMost( const Vector3& actual, const Vector3& expected,
	const Scalar tolerance, const char* const label )
{
	const Scalar distance = Distance( actual, expected );
	if( !std::isfinite(distance) || distance > tolerance ) {
		std::cerr << "FAIL: " << label << " distance=" << distance
			<< " tolerance=" << tolerance << std::endl;
		++gFailures;
		return false;
	}
	return true;
}

static Object* MakeUnitSphere()
{
	SphereGeometry* geometry = new SphereGeometry( 1.0 );
	Object* object = new Object( geometry );
	geometry->release();
	return object;
}

static RayIntersectionGeometric MakeExitRecord()
{
	const Point3 point( 0, -1, 0 );
	const Vector3 normal( 0, -1, 0 );
	const Vector3 incoming( 0, 1, 0 );
	RayIntersectionGeometric ri(
		Ray( Point3Ops::mkPoint3(point, -incoming * 2.0), incoming ),
		nullRasterizerState );
	ri.bHit = true;
	ri.ptIntersection = point;
	ri.vNormal = normal;
	ri.vGeomNormal = normal;
	ri.onb.CreateFromW( normal );
	return ri;
}

struct ProbeReference
{
	Point3 point;
	Vector3 geometricNormal;
	int numHits;
};

// Reconstruct the probe traversal from the fixed sampler prefix.  It does
// not read SampleResult::pdfSurface: the geometric PDF oracle below is
// calculated from the selected geometric normal and retraced hit chain.
static bool SelectedProbeHit(
	const RayIntersectionGeometric& ri,
	const IObject* const sphere,
	const ISubSurfaceDiffusionProfile* const profile,
	const std::vector<Scalar>& draws,
	ProbeReference& result )
{
	if( draws.size() < 5 ) return false;

	const int channel = std::min( 2, static_cast<int>(draws[0] * 3.0) );
	const Scalar axisSample = draws[1];
	Vector3 probeAxis, perpU, perpV;
	if( axisSample < 0.5 ) {
		probeAxis = ri.onb.w();
		perpU = ri.onb.u();
		perpV = ri.onb.v();
	} else if( axisSample < 0.75 ) {
		probeAxis = ri.onb.u();
		perpU = ri.onb.w();
		perpV = ri.onb.v();
	} else {
		probeAxis = ri.onb.v();
		perpU = ri.onb.w();
		perpV = ri.onb.u();
	}

	const Scalar radius = profile->SampleRadius( draws[2], channel, ri );
	if( radius <= 0 ) return false;
	const Scalar phi = TWO_PI * draws[3];
	const Point3 probeCenter = Point3Ops::mkPoint3( ri.ptIntersection,
		perpU * (radius * cos(phi)) + perpV * (radius * sin(phi)) );

	// DL-52: mirrors BSSRDFSampling.cpp's Step 6 -- a SINGLE chord per
	// axis, starting maxDistance back along -probeAxis from probeCenter
	// (a point IN the projection plane) and travelling forward through
	// 2*maxDistance, rather than two half-lines starting AT probeCenter.
	// Must stay in lockstep with production: same draw count/order (this
	// loop consumes no sampler draws), same physical hit enumeration, so
	// draws[4]'s hit-selection index picks the SAME entry point in both.
	//
	// P3-5 (round-2 review, this slice): this oracle does NOT reproduce
	// production's DL-71/DL-75 orientation correction (`oriented ?
	// -vGeomNormal : vGeomNormal`, skipped for `bGeomNormalRayDerived`
	// geometry) -- it reads `probeRI.geometric.vGeomNormal` straight off
	// the hit record below, unconditionally. This is SAFE for the fixture
	// this file actually uses (a `SphereGeometry`, which never sets
	// `bGeomNormalOrientedToRay`, so the raw and corrected normals are
	// identical here), but this oracle would silently diverge from
	// production if ever pointed at a double-sided/flip-oriented geometry
	// (a mesh, `ClippedPlaneGeometry`, `BezierPatchGeometry`) or hair --
	// it is not a general-purpose lockstep reference for those cases.
	struct RawHit { Point3 point; Vector3 normal; };
	std::vector<RawHit> hits;
	const Scalar maxDistance = profile->GetMaximumDistanceForError( 1e-4 );
	{
		const Point3 chordStart = Point3Ops::mkPoint3( probeCenter, -probeAxis * maxDistance );
		Ray probeRay( chordStart, probeAxis );
		probeRay.Advance( BSSRDFSampling::BSSRDF_RAY_EPSILON );
		const Scalar chordLength = 2.0 * maxDistance;
		Scalar traveled = 0;
		for( int bounce = 0; bounce < 64; ++bounce ) {
			const Scalar remaining = chordLength - traveled;
			if( remaining < BSSRDFSampling::BSSRDF_RAY_EPSILON ) break;
			RayIntersection probeRI( probeRay, nullRasterizerState );
			sphere->IntersectRay( probeRI, remaining, true, true, false );
			if( !probeRI.geometric.bHit ) break;
			hits.push_back( RawHit{ probeRI.geometric.ptIntersection,
				probeRI.geometric.vGeomNormal } );
			traveled += probeRI.geometric.range;
			probeRay = Ray( probeRI.geometric.ptIntersection, probeAxis );
			probeRay.Advance( BSSRDFSampling::BSSRDF_RAY_EPSILON );
			traveled += BSSRDFSampling::BSSRDF_RAY_EPSILON;
		}
	}

	if( hits.empty() ) return false;
	const int selected = std::min( static_cast<int>(hits.size()) - 1,
		static_cast<int>(draws[4] * hits.size()) );
	result.point = hits[selected].point;
	result.geometricNormal = hits[selected].normal;
	result.numHits = static_cast<int>( hits.size() );
	return true;
}

// Independent disk-to-area Jacobian.  The normal is intentionally supplied
// by the retraced geometry, never by SampleResult::entryNormal.
static Scalar GeometricSurfacePdf(
	const RayIntersectionGeometric& exit,
	const ProbeReference& entry,
	const ISubSurfaceDiffusionProfile* const profile )
{
	const Vector3 offset = Vector3Ops::mkVector3( exit.ptIntersection, entry.point );
	const Scalar dN = Vector3Ops::Dot( offset, exit.onb.w() );
	const Scalar dT = Vector3Ops::Dot( offset, exit.onb.u() );
	const Scalar dB = Vector3Ops::Dot( offset, exit.onb.v() );
	const Scalar radii[3] = {
		sqrt(dT*dT + dB*dB), sqrt(dN*dN + dB*dB), sqrt(dN*dN + dT*dT)
	};
	const Scalar cosines[3] = {
		fabs(Vector3Ops::Dot(entry.geometricNormal,exit.onb.w())),
		fabs(Vector3Ops::Dot(entry.geometricNormal,exit.onb.u())),
		fabs(Vector3Ops::Dot(entry.geometricNormal,exit.onb.v()))
	};
	const Scalar axisProbability[3] = { 0.5, 0.25, 0.25 };
	Scalar pdf = 0;
	for( int axis = 0; axis < 3; ++axis ) {
		if( radii[axis] < 1e-10 || cosines[axis] < 1e-6 ) continue;
		Scalar meanRadialPdf = 0;
		for( int channel = 0; channel < 3; ++channel ) {
			meanRadialPdf += profile->PdfRadius( radii[axis], channel, exit );
		}
		pdf += axisProbability[axis] * (meanRadialPdf / 3.0) * cosines[axis] /
			(TWO_PI * radii[axis]);
	}
	return pdf / entry.numHits;
}

static bool SameDraws( const RecordingSampler& a, const RecordingSampler& b )
{
	const std::vector<Scalar>& left = a.Draws();
	const std::vector<Scalar>& right = b.Draws();
	if( left.size() != right.size() ) return false;
	for( size_t i = 0; i < left.size(); ++i ) {
		if( left[i] != right[i] ) return false;
	}
	return true;
}

static void TestGeometricProjectionPdf( const Scalar nm, const char* const label )
{
	std::cout << "Test " << label
		<< ": curved-sphere projection PDF ignores normal-map tilt" << std::endl;

	Object* plainSphere = MakeUnitSphere();
	Object* tiltedSphere = MakeUnitSphere();
	UniformColorPainter* normalMap = new UniformColorPainter( RISEPel(0.8,0.5,1.0) );
	NormalMap* modifier = new NormalMap( *normalMap, 1.0 );
	tiltedSphere->AssignModifier( *modifier );
	modifier->release();
	normalMap->release();

	UniformScalarPainter* ior = new UniformScalarPainter( 1.3 );
	RGBScalarPainter* absorption = new RGBScalarPainter(0.05,0.10,0.20);
	RGBScalarPainter* scattering = new RGBScalarPainter(1.0,1.0,1.0);
	SubSurfaceScatteringMaterial* material = new SubSurfaceScatteringMaterial(
		*ior, *absorption, *scattering, 0.0, 0.2 );
	ISubSurfaceDiffusionProfile* profile = material->GetDiffusionProfile();
	const RayIntersectionGeometric exit = MakeExitRecord();

	int active = 0;
	int matchingActivity = 0;
	int tiltedNormals = 0;
	int changedDirections = 0;
	int axisActivity[3] = { 0, 0, 0 };
	for( unsigned int attempt = 0; attempt < 128; ++attempt ) {
		RecordingSampler plainSampler( 5400u + attempt );
		RecordingSampler tiltedSampler( 5400u + attempt );
		const BSSRDFSampling::SampleResult plain = BSSRDFSampling::SampleEntryPoint(
			exit, plainSphere, material, plainSampler, nm );
		const BSSRDFSampling::SampleResult tilted = BSSRDFSampling::SampleEntryPoint(
			exit, tiltedSphere, material, tiltedSampler, nm );

		if( !SameDraws(plainSampler,tiltedSampler) ) Fail( "paired samplers consumed different draws" );
		if( plain.valid != tilted.valid ) {
			Fail( "normal-map modifier changed probe-hit activity" );
			continue;
		}
		if( !plain.valid ) continue;
		if( plainSampler.Draws().size() != 7 || tiltedSampler.Draws().size() != 7 ) {
			Fail( "valid BSSRDF sample must use the fixed seven-draw sequence" );
			continue;
		}
		++active;

		const Point3 plainSurface = Point3Ops::mkPoint3( plain.entryPoint,
			-plain.entryNormal * BSSRDFSampling::BSSRDF_RAY_EPSILON );
		const Point3 tiltedSurface = Point3Ops::mkPoint3( tilted.entryPoint,
			-tilted.entryNormal * BSSRDFSampling::BSSRDF_RAY_EPSILON );
		if( RequireDistanceAtMost(plainSurface,tiltedSurface,2e-8,
			"paired modifier samples selected different geometric surface points") ) {
			++matchingActivity;
		}
		const Scalar axisDraw = plainSampler.Draws()[1];
		const int axis = axisDraw < 0.5 ? 0 : (axisDraw < 0.75 ? 1 : 2);
		++axisActivity[axis];

		ProbeReference reference;
		if( !SelectedProbeHit(exit,plainSphere,profile,plainSampler.Draws(),reference) ) {
			Fail( "retraced probe chain did not recover selected hit" );
			continue;
		}
		RequireDistanceAtMost(plainSurface,reference.point,2e-8,
			"plain reported entry point disagrees with retraced sphere hit");
		RequireDistanceAtMost(tiltedSurface,reference.point,2e-8,
			"tilted reported entry point disagrees with retraced sphere hit");
		RequireDistanceAtMost(plain.entryGeomNormal,reference.geometricNormal,2e-10,
			"plain entry geometric normal must remain the sphere normal");
		RequireDistanceAtMost(tilted.entryGeomNormal,reference.geometricNormal,2e-10,
			"tilted entry geometric normal must remain the sphere normal");
		const Scalar tiltedGeomDot = Vector3Ops::Dot(
			tilted.entryNormal,tilted.entryGeomNormal);
		if( std::isfinite(tiltedGeomDot) && tiltedGeomDot < 0.90 ) {
			++tiltedNormals;
		} else {
			Fail( "normal-map modifier did not tilt the shading normal" );
		}

		const Scalar referencePdf = GeometricSurfacePdf( exit, reference, profile );
		RequireFinitePositive( referencePdf, "retraced geometric surface PDF" );
		RequireFinitePositive( plain.pdfSurface, "plain reported surface PDF" );
		RequireFinitePositive( tilted.pdfSurface, "tilted reported surface PDF" );
		RequireClose( plain.pdfSurface, referencePdf,
			"plain PDF must equal retraced geometric Jacobian" );
		RequireClose( tilted.pdfSurface, referencePdf,
			"tilted PDF must equal retraced geometric Jacobian" );
		RequireClose( tilted.pdfSurface, plain.pdfSurface,
			"shading-normal tilt must not change surface PDF" );

		const Scalar localPlain = Vector3Ops::Dot(plain.scatteredRay.Dir(),plain.entryNormal);
		const Scalar localTilted = Vector3Ops::Dot(tilted.scatteredRay.Dir(),tilted.entryNormal);
		RequireFinitePositive( localPlain, "plain local continuation cosine" );
		RequireFinitePositive( localTilted, "tilted local continuation cosine" );
		RequireClose( localPlain, localTilted,
			"paired samples retain the same local cosine draw" );
		const Scalar directionDistance = Distance(
			plain.scatteredRay.Dir(),tilted.scatteredRay.Dir());
		if( std::isfinite(directionDistance) && directionDistance > 1e-5 ) {
			++changedDirections;
		} else {
			Fail( "normal-map modifier did not rotate the continuation direction" );
		}

		// Spatial weights depend on the disk-to-area PDF and therefore must be
		// invariant.  The full-weight equality here follows only because this
		// paired fixture keeps the local cosine sample identical; it is not a
		// claim that Sw is invariant for one fixed world-space direction.
		for( int channel = 0; channel < 3; ++channel ) {
			RequireFinitePositive( plain.weightSpatial[channel], "plain RGB spatial weight" );
			RequireFinitePositive( tilted.weightSpatial[channel], "tilted RGB spatial weight" );
			RequireFinitePositive( plain.weight[channel], "plain RGB full weight" );
			RequireFinitePositive( tilted.weight[channel], "tilted RGB full weight" );
			RequireClose( tilted.weightSpatial[channel], plain.weightSpatial[channel],
				"shading-normal tilt must not change RGB spatial weight" );
			RequireClose( tilted.weight[channel], plain.weight[channel],
				"paired RGB full weight must preserve its local Sw sample" );
		}
		RequireFinitePositive( plain.weightSpatialNM, "plain NM spatial weight" );
		RequireFinitePositive( tilted.weightSpatialNM, "tilted NM spatial weight" );
		RequireFinitePositive( plain.weightNM, "plain NM full weight" );
		RequireFinitePositive( tilted.weightNM, "tilted NM full weight" );
		RequireClose( tilted.weightSpatialNM, plain.weightSpatialNM,
			"shading-normal tilt must not change NM spatial weight" );
		RequireClose( tilted.weightNM, plain.weightNM,
			"paired NM full weight must preserve its local Sw sample" );
	}

	std::cout << "  active=" << active << "/128 matched=" << matchingActivity
		<< " tilted-normals=" << tiltedNormals
		<< " rotated-directions=" << changedDirections
		<< " axes=" << axisActivity[0] << "/" << axisActivity[1]
		<< "/" << axisActivity[2] << std::endl;
	if( active < 16 ) Fail( "curved BSSRDF fixture produced too few valid samples" );
	if( matchingActivity != active ) Fail( "valid samples must have matching geometric activity" );
	if( tiltedNormals != active ) Fail( "every valid tilted sample must carry the modifier normal" );
	if( changedDirections != active ) Fail( "every valid tilted sample must use its shading frame" );
	for( int axis = 0; axis < 3; ++axis ) {
		if( axisActivity[axis] == 0 ) Fail( "all three disk-projection axes need valid activity" );
	}

	material->release();
	ior->release();
	absorption->release();
	scattering->release();
	plainSphere->release();
	tiltedSphere->release();
}

} // namespace

int Run()
{
	std::cout << "=== DL-54 BSSRDF geometric projection normal ===" << std::endl;
	TestGeometricProjectionPdf( 0.0, "RGB" );
	TestGeometricProjectionPdf( 550.0, "NM 550nm" );
	if( gFailures ) {
		std::cerr << "=== DL-54 failures: " << gFailures << " ===" << std::endl;
		return 1;
	}
	std::cout << "=== All DL-54 projection-normal tests passed ===" << std::endl;
	return 0;
}

} // namespace Suite_BSSRDFProjectionNormalTest

// ============================================================================
//  Sub-suite: BSSRDFSamplingTest (from BSSRDFSamplingTest.cpp)
// ============================================================================
namespace Suite_BSSRDFSamplingTest {
//////////////////////////////////////////////////////////////////////
//
//  BSSRDFSamplingTest.cpp - Validates BSSRDF diffusion profile
//    normalization, importance sampling consistency, and weight
//    correctness for the Burley normalized diffusion model.
//
//  Tests:
//    A. Profile normalization: integral of Rd(r)*2*pi*r dr = A
//       for each channel (numerical quadrature).
//    B. Sampling/PDF consistency: SampleRadius + PdfRadius obey
//       the importance sampling identity.
//    C. Fresnel energy conservation: R + Ft = 1.
//    D. Sw normalization: integral of Sw(wi)*cos(theta) dw over
//       the hemisphere equals the expected Ft hemispherical average.
//    E. Weight consistency: continuation weight * cosinePdf equals
//       Rd * Ft_exit * Sw(cosine_dir) at the sampled point.
//
//  Build (from project root):
//    make -C build/make/rise tests
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

// ================================================================
// Helpers
// ================================================================

static bool IsClose( double a, double b, double relTol = 0.02, double absTol = 1e-6 )
{
	const double diff = std::fabs( a - b );
	const double ref = std::fmax( std::fabs(a), std::fabs(b) );
	return diff < absTol || diff < relTol * ref;
}

/// Local EXACT dielectric Fresnel reflectance from air into a medium of
/// relative index eta -- an independent transcription of the textbook
/// formula.  DL-306: the SSS boundary transmits with this law (the one
/// SubSurfaceScatteringSPF reflects with); it was Schlick's approximation
/// until then.
static Scalar ExactFresnel( Scalar cosTheta, Scalar eta )
{
	const Scalar sin2T = (1.0 - cosTheta * cosTheta) / (eta * eta);
	if( sin2T >= 1.0 ) {
		return 1.0;
	}
	const Scalar cosT = sqrt( 1.0 - sin2T );
	const Scalar rs = (cosTheta - eta * cosT) / (cosTheta + eta * cosT);
	const Scalar rp = (eta * cosTheta - cosT) / (eta * cosTheta + cosT);
	return 0.5 * (rs * rs + rp * rp);
}

/// c = 2 * integral_0^1 (1 - F(mu)) mu dmu by a 64-panel 4-point Gauss-Legendre
/// quadrature with the u = cos(theta_t) critical-angle substitution when eta < 1.
static Scalar ExactNormalization( Scalar eta )
{
	static const double kGL4X[4] = {
		-0.86113631159405257522, -0.33998104358485626480,
		 0.33998104358485626480,  0.86113631159405257522
	};
	static const double kGL4W[4] = {
		 0.34785484513745385737,  0.65214515486254614263,
		 0.65214515486254614263,  0.34785484513745385737
	};
	const int nPanels = 64;
	Scalar sum = 0;
	for( int i = 0; i < nPanels; ++i ) {
		const Scalar a = Scalar( i ) / nPanels;
		const Scalar b = Scalar( i + 1 ) / nPanels;
		const Scalar mid = 0.5 * ( a + b );
		const Scalar half = 0.5 * ( b - a );
		for( int g = 0; g < 4; ++g ) {
			const Scalar u = mid + half * kGL4X[g];
			const Scalar w = half * kGL4W[g];
			if( eta < 1.0 ) {
				const Scalar arg = 1.0 - eta * eta * ( 1.0 - u * u );
				const Scalar mu = sqrt( arg > 0.0 ? arg : 0.0 );
				sum += w * 2.0 * eta * eta * u * ( 1.0 - ExactFresnel( mu, eta ) );
			} else {
				sum += w * 2.0 * u * ( 1.0 - ExactFresnel( u, eta ) );
			}
		}
	}
	return sum;
}

/// Helper to create a heap-allocated BurleyNormalizedDiffusionProfile
/// (destructor is protected, so stack allocation is forbidden).
/// Caller is responsible for calling release().
static BurleyNormalizedDiffusionProfile* MakeProfile(
	const IScalarPainter& ior, const IScalarPainter& abs, const IScalarPainter& scat, Scalar g )
{
	BurleyNormalizedDiffusionProfile* p =
		new BurleyNormalizedDiffusionProfile( ior, abs, scat, g );
	p->addref();
	return p;
}

/// Create a dummy RayIntersectionGeometric at the origin with
/// normal (0,1,0).  Used to give painters a valid ri for GetColor().
static RayIntersectionGeometric MakeDummyRI()
{
	RayIntersectionGeometric ri( Ray( Point3(0,0,0), Vector3(0,-1,0) ), nullRasterizerState );
	ri.bHit = true;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 1, 0 );
	ri.onb.CreateFromW( ri.vNormal );
	return ri;
}

/// Compute reduced albedo per channel from absorption & scattering
static void ComputeChannelParams(
	const RISEPel& sa, const RISEPel& ss, Scalar g,
	Scalar albedo[3], Scalar mfp[3], Scalar sParam[3] )
{
	for( int c = 0; c < 3; c++ )
	{
		const Scalar ss_prime = ss[c] * (1.0 - g);
		const Scalar st_prime = ss_prime + sa[c];
		albedo[c] = st_prime > 1e-10 ? ss_prime / st_prime : 0.0;
		mfp[c] = st_prime > 1e-10 ? 1.0 / st_prime : 0.0;
		// Burley scaling factor
		const Scalar diff = albedo[c] - 0.8;
		sParam[c] = 1.9 - albedo[c] + 3.5 * diff * diff;
	}
}

// ================================================================
// Test A: Profile normalization
// ================================================================
//
// The Burley profile should integrate to the surface albedo A:
//   integral_0^inf Rd(r) * 2*pi*r dr = A
//
// This is a fundamental requirement for energy conservation.
// We verify by numerical trapezoidal quadrature.
// ================================================================

void TestProfileNormalization()
{
	std::cout << "Test A: Profile normalization (integral Rd*2*pi*r dr = A)" << std::endl;

	struct TestCase {
		RISEPel absorption;
		RISEPel scattering;
		Scalar g;
		const char* name;
	};

	TestCase cases[] = {
		// Wax-like: moderate absorption variation across channels
		{ RISEPel(0.01, 0.3, 1.0), RISEPel(2.0, 2.0, 2.0), 0.0, "wax" },
		// Skin-like: anisotropic scattering
		{ RISEPel(1.2, 0.6, 0.06), RISEPel(1.2, 1.5, 1.8), 0.0, "skin" },
		// Near-zero absorption (high albedo)
		{ RISEPel(0.001, 0.001, 0.001), RISEPel(2.0, 2.0, 2.0), 0.0, "high-albedo" },
		// High absorption (low albedo)
		{ RISEPel(5.0, 5.0, 5.0), RISEPel(1.0, 1.0, 1.0), 0.0, "low-albedo" },
		// Anisotropic phase function (g=0.8)
		{ RISEPel(0.01, 0.3, 1.0), RISEPel(2.0, 2.0, 2.0), 0.8, "aniso-g0.8" },
	};

	RayIntersectionGeometric ri = MakeDummyRI();

	for( const auto& tc : cases )
	{
		UniformScalarPainter* pIOR = new UniformScalarPainter(1.3);  pIOR->addref();
		RGBScalarPainter* pAbs = new RGBScalarPainter(
			tc.absorption[0], tc.absorption[1], tc.absorption[2] );  pAbs->addref();
		RGBScalarPainter* pScat = new RGBScalarPainter(
			tc.scattering[0], tc.scattering[1], tc.scattering[2] );  pScat->addref();

		BurleyNormalizedDiffusionProfile* pProfile = MakeProfile( *pIOR, *pAbs, *pScat, tc.g );

		Scalar albedo[3], mfpArr[3], sArr[3];
		ComputeChannelParams( tc.absorption, tc.scattering, tc.g, albedo, mfpArr, sArr );

		// Numerical integration with fine trapezoidal rule
		// Use adaptive range based on profile width
		const Scalar maxR = pProfile->GetMaximumDistanceForError( 1e-8 );
		const int N = 100000;
		const Scalar dr = maxR / N;

		Scalar integral[3] = { 0, 0, 0 };
		for( int i = 1; i < N; i++ )
		{
			const Scalar r = i * dr;
			const RISEPel Rd = pProfile->EvaluateProfile( r, ri );
			for( int c = 0; c < 3; c++ ) {
				integral[c] += Rd[c] * 2.0 * PI * r * dr;
			}
		}

		bool pass = true;
		for( int c = 0; c < 3; c++ )
		{
			const bool ok = IsClose( integral[c], albedo[c], 0.01 );
			if( !ok ) pass = false;
			std::cout << "  " << tc.name << " ch" << c
				<< ": integral=" << std::setprecision(6) << integral[c]
				<< " albedo=" << albedo[c]
				<< " err=" << std::fabs(integral[c] - albedo[c]) / albedo[c] * 100 << "%"
				<< (ok ? " OK" : " FAIL") << std::endl;
		}
		assert( pass );

		pProfile->release();
		pIOR->release();
		pAbs->release();
		pScat->release();
	}

	std::cout << "  PASSED" << std::endl;
}

// ================================================================
// Test B: Sampling/PDF consistency
// ================================================================
//
// For each channel, sample many radii via SampleRadius(u, ch) and
// check that the histogram matches the PDF from PdfRadius(r, ch).
// Also verify: E[Rd(r)*2*pi*r / pdfRadius(r)] = A (importance
// sampling identity for the profile integral).
// ================================================================

void TestSamplingPDFConsistency()
{
	std::cout << "Test B: Sampling/PDF consistency" << std::endl;

	UniformScalarPainter* pIOR = new UniformScalarPainter(1.3);  pIOR->addref();
	RGBScalarPainter* pAbs  = new RGBScalarPainter( 0.01, 0.3, 1.0 );  pAbs->addref();
	RGBScalarPainter* pScat = new RGBScalarPainter( 2.0, 2.0, 2.0 );   pScat->addref();

	BurleyNormalizedDiffusionProfile* pProfile = MakeProfile( *pIOR, *pAbs, *pScat, 0.0 );

	RayIntersectionGeometric ri = MakeDummyRI();

	Scalar albedo[3], mfpArr[3], sArr[3];
	ComputeChannelParams( RISEPel(0.01, 0.3, 1.0), RISEPel(2.0, 2.0, 2.0), 0.0,
		albedo, mfpArr, sArr );

	RandomNumberGenerator rng( 12345 );

	for( int ch = 0; ch < 3; ch++ )
	{
		const int N = 500000;
		double isEstimate = 0;  // importance sampling estimate of integral

		for( int i = 0; i < N; i++ )
		{
			const Scalar u = rng.CanonicalRandom();
			const Scalar r = pProfile->SampleRadius( u, ch, ri );
			if( r <= 0 ) continue;

			const Scalar pdf = pProfile->PdfRadius( r, ch, ri );
			assert( pdf > 0 );

			const RISEPel Rd = pProfile->EvaluateProfile( r, ri );

			// IS estimate: E[Rd(r) * 2*pi*r / pdfR(r)] should = A per channel
			isEstimate += Rd[ch] * 2.0 * PI * r / pdf;
		}
		isEstimate /= N;

		const bool ok = IsClose( isEstimate, albedo[ch], 0.02 );
		std::cout << "  ch" << ch << ": IS_estimate=" << std::setprecision(6) << isEstimate
			<< " albedo=" << albedo[ch]
			<< " err=" << std::fabs(isEstimate - albedo[ch]) / albedo[ch] * 100 << "%"
			<< (ok ? " OK" : " FAIL") << std::endl;
		assert( ok );
	}

	pProfile->release();
	pIOR->release();
	pAbs->release();
	pScat->release();

	std::cout << "  PASSED" << std::endl;
}

// ================================================================
// Test C: Fresnel energy conservation
// ================================================================
//
// For any angle, Ft is the exact dielectric transmission: Ft + F = 1 with
// F an independent exact Fresnel reflectance (DL-306: the law the SSS SPF's
// surface reflection uses, so the two halves of the boundary partition).
// Test at several angles and IOR values.
// ================================================================

void TestFresnelConservation()
{
	std::cout << "Test C: Fresnel energy conservation (R + Ft = 1)" << std::endl;

	RayIntersectionGeometric ri = MakeDummyRI();

	const Scalar iors[] = { 1.0, 1.1, 1.3, 1.5, 2.0, 2.5 };
	const Scalar cosThetas[] = { 0.01, 0.1, 0.3, 0.5, 0.7, 0.9, 1.0 };

	bool allPass = true;
	for( Scalar eta : iors )
	{
		UniformScalarPainter* pIOR  = new UniformScalarPainter( eta );  pIOR->addref();
		UniformScalarPainter* pAbs  = new UniformScalarPainter( 0.1 ); pAbs->addref();
		UniformScalarPainter* pScat = new UniformScalarPainter( 1.0 ); pScat->addref();

		BurleyNormalizedDiffusionProfile* pProfile = MakeProfile( *pIOR, *pAbs, *pScat, 0.0 );

		for( Scalar cosT : cosThetas )
		{
			const Scalar Ft = pProfile->FresnelTransmission( cosT, ri );
			const Scalar R = ExactFresnel( cosT, eta );
			const Scalar sum = R + Ft;

			if( !IsClose( sum, 1.0, 1e-10 ) ) {
				std::cout << "  FAIL: eta=" << eta << " cos=" << cosT
					<< " R+Ft=" << sum << std::endl;
				allPass = false;
			}

			// Verify R is non-negative and at most 1
			assert( R >= -1e-10 && R <= 1.0 + 1e-10 );
			// Verify Ft is non-negative and at most 1
			assert( Ft >= -1e-10 && Ft <= 1.0 + 1e-10 );
		}

		// Check F0 = ((eta-1)/(eta+1))^2 at normal incidence
		const Scalar Ft_normal = pProfile->FresnelTransmission( 1.0, ri );
		const Scalar R_normal = 1.0 - Ft_normal;
		const Scalar F0_expected = ((eta - 1.0) / (eta + 1.0)) * ((eta - 1.0) / (eta + 1.0));
		if( !IsClose( R_normal, F0_expected, 1e-8 ) ) {
			std::cout << "  FAIL: eta=" << eta
				<< " R(normal)=" << R_normal << " vs F0=" << F0_expected << std::endl;
			allPass = false;
		}

		pProfile->release();
		pIOR->release();
		pAbs->release();
		pScat->release();
	}

	assert( allPass );
	std::cout << "  PASSED" << std::endl;
}

// ================================================================
// Test D: Sw normalization
// ================================================================
//
// The directional scattering function Sw(wi) = Ft(cos_theta) / (c*pi)
// should satisfy (PBRT, Christensen & Burley):
//   integral_hemisphere Sw(wi) * cos(theta) dw = 1
// This is the normalization property that ensures the BSSRDF
// factorization is correct.
//
// We verify by MC integration over the hemisphere.
// ================================================================

void TestSwNormalization()
{
	std::cout << "Test D: Sw normalization (integral Sw*cos dw = 1)" << std::endl;

	// This is a normalization contract, not an empirical approximation.
	// Keep the existing helper coverage strict: production Sw must integrate
	// to one for ordinary material IORs.  The DL-48 companion test derives
	// the independent directional law and also covers adapters and samples.
	const Scalar iors[] = { 1.1, 1.3, 1.5 };

	RandomNumberGenerator rng( 54321 );

	for( Scalar eta : iors )
	{
		// MC integration of Sw(wi)*cos(theta) over hemisphere
		// using cosine-weighted sampling: pdf = cos(theta)/pi
		// Estimator: (1/N) * sum[ Sw(wi) * cos(theta) / (cos/pi) ]
		//          = (1/N) * sum[ Sw(wi) * pi ]
		// But Sw = Ft/(c*pi), so estimator = (1/N) * sum[ Ft(cos) / c ]
		const int N = 1000000;
		double estimate = 0;

		for( int i = 0; i < N; i++ )
		{
			// Cosine-weighted hemisphere sampling
			const Scalar u1 = rng.CanonicalRandom();
			const Scalar cosTheta = sqrt( u1 );

			// Evaluate Sw at this angle using the shared function
			const Scalar Ft = 1.0 - ExactFresnel( cosTheta, eta );
			const Scalar Sw = BSSRDFSampling::EvaluateSwWithFresnel( Ft, eta );

			// Cosine-weighted estimator: f / pdf = Sw*cos / (cos/pi) = Sw*pi
			estimate += Sw * PI;
		}
		estimate /= N;

		const bool ok = std::isfinite( estimate ) && IsClose( estimate, 1.0, 0.001 );
		std::cout << "  eta=" << eta << ": integral=" << std::setprecision(6) << estimate
			<< " expected=1.0"
			<< " err=" << std::fabs(estimate - 1.0) * 100 << "%"
			<< (ok ? " OK" : " FAIL") << std::endl;
		assert( ok );
	}

	std::cout << "  PASSED" << std::endl;
}

// ================================================================
// Test E: Weight consistency
// ================================================================
//
// The continuation weight from SampleEntryPoint should satisfy:
//   weight * cosinePdf = Rd(r) * Ft_exit * Sw(cosine_dir)
//
// And the spatial weight should satisfy:
//   weightSpatial = Rd(r) * Ft_exit / pdfSurface
//
// We verify by comparing the weight components against independent
// evaluation of the profile and Fresnel terms, without needing
// actual probe rays (we test the formula consistency directly).
// ================================================================

void TestWeightConsistency()
{
	std::cout << "Test E: Weight formula consistency" << std::endl;

	const Scalar eta = 1.3;
	// 2 integral_0^1 mu*(1-F(mu)) dmu for the exact law (DL-306), by an
	// independent quadrature; the helper's closed form agrees to ~1e-12.
	const Scalar c = ExactNormalization( eta );

	// Test that Sw = Ft / (c*pi) for various angles
	bool allPass = true;

	const Scalar angles[] = { 0.1, 0.3, 0.5, 0.7, 0.9, 1.0 };
	for( Scalar cosTheta : angles )
	{
		const Scalar R = ExactFresnel( cosTheta, eta );
		const Scalar Ft = 1.0 - R;

		// Compute Sw via shared function
		const Scalar Sw = BSSRDFSampling::EvaluateSwWithFresnel( Ft, eta );

		// Expected: Ft / (c * pi)
		const Scalar expected = Ft / (c * PI);

		if( !IsClose( Sw, expected, 1e-10 ) ) {
			std::cout << "  FAIL: cos=" << cosTheta
				<< " Sw=" << Sw << " vs Ft/(c*pi)=" << expected << std::endl;
			allPass = false;
		}
	}

	// Verify weight formula:
	// weight        = Rd * Ft_exit * SwFactor / pdfSurface
	// weightSpatial = Rd * Ft_exit / pdfSurface
	// where SwFactor = Ft_entry / SwNorm = Ft_entry / c
	//
	// So: weight / weightSpatial = SwFactor = Ft_entry / c
	//
	// And: weight * cosinePdf = Rd * Ft_exit * Ft_entry / (c * pdfSurface) * cos/pi
	//    = weightSpatial * Ft_entry / c * cos/pi
	//    = weightSpatial * Sw(entry_dir) * cos
	//
	// This is exactly Rd * Ft_exit * Sw(entry_dir) * cos / pdfSurface,
	// which is the correct integrand divided by the spatial PDF.

	// Simulate the weight computation with known values
	RandomNumberGenerator rng( 99999 );

	for( int trial = 0; trial < 100; trial++ )
	{
		const Scalar cosEntry = 0.1 + 0.9 * rng.CanonicalRandom();
		const Scalar FtEntry = 1.0 - ExactFresnel( cosEntry, eta );
		const Scalar SwFactor = FtEntry / c;
		const Scalar FtExit = 1.0 - ExactFresnel(
			0.1 + 0.9 * rng.CanonicalRandom(), eta );

		// Simulate Rd and pdfSurface as arbitrary positive values
		const Scalar Rd = 0.01 + 10.0 * rng.CanonicalRandom();
		const Scalar pdfSurface = 0.001 + 5.0 * rng.CanonicalRandom();

		// Compute weights as the code does
		const Scalar weight = Rd * FtExit * SwFactor / pdfSurface;
		const Scalar weightSpatial = Rd * FtExit / pdfSurface;

		// Verify relationship
		const Scalar cosinePdf = cosEntry / PI;
		const Scalar Sw = BSSRDFSampling::EvaluateSwWithFresnel( FtEntry, eta );

		// weight * cosinePdf should equal weightSpatial * Sw * cosEntry
		const Scalar lhs = weight * cosinePdf;
		const Scalar rhs = weightSpatial * Sw * cosEntry;

		if( !IsClose( lhs, rhs, 1e-10 ) ) {
			std::cout << "  FAIL: trial=" << trial
				<< " w*pdf=" << lhs << " vs wSpatial*Sw*cos=" << rhs << std::endl;
			allPass = false;
		}
	}

	assert( allPass );
	std::cout << "  PASSED" << std::endl;
}

// ================================================================
// Test F: Flat-slab energy conservation
// ================================================================
//
// For a semi-infinite flat slab in a uniform environment, the
// expected BSSRDF contribution per unit incident radiance is:
//   ratio = R + Ft * A
// where R = Fresnel reflectance (hemispherical average) and
// A = surface albedo per channel.
//
// We verify this by MC integration:
//   (1/N) * sum_i[ Ft(cos_i) * Rd_ch(r_i) * 2*pi*r_i / pdfR(r_i) * Sw(cos_entry) * pi ]
// should approach Ft * A per channel (the BSSRDF contribution).
//
// When added to the Fresnel reflectance R, the total should be:
//   R + Ft * A
// which for zero absorption (A=1) gives R + Ft = 1.
// ================================================================

void TestFlatSlabEnergyConservation()
{
	std::cout << "Test F: Flat-slab energy conservation (R + Ft*A)" << std::endl;

	RayIntersectionGeometric ri = MakeDummyRI();

	UniformScalarPainter* pIOR = new UniformScalarPainter(1.3);  pIOR->addref();
	RGBScalarPainter* pAbs  = new RGBScalarPainter( 0.01, 0.3, 1.0 );  pAbs->addref();
	RGBScalarPainter* pScat = new RGBScalarPainter( 2.0, 2.0, 2.0 );   pScat->addref();

	BurleyNormalizedDiffusionProfile* pProfile = MakeProfile( *pIOR, *pAbs, *pScat, 0.0 );

	const Scalar eta = 1.3;
	const Scalar F0 = ((eta - 1.0) / (eta + 1.0)) * ((eta - 1.0) / (eta + 1.0));

	Scalar albedo[3], mfpArr[3], sArr[3];
	ComputeChannelParams( RISEPel(0.01, 0.3, 1.0), RISEPel(2.0, 2.0, 2.0), 0.0,
		albedo, mfpArr, sArr );

	// Expected flat-slab values: R + Ft*A per channel
	// where R and Ft are hemispherical averages, which for the Sw
	// normalization approach reduces to just A per channel for the
	// subsurface contribution (since integral of Sw*cos dw = 1).
	//
	// More precisely, for normal-incidence illumination:
	//   subsurface = Ft(normal) * A * integral_hemisphere[ Sw(wi)*cos(wi) dw ]
	//              = Ft(normal) * A * 1.0
	//              = Ft(normal) * A

	const Scalar Ft_normal = 1.0 - F0;  // Fresnel transmission at normal incidence

	// MC estimate: for each sample, pick a radius from profile CDF,
	// evaluate Rd*2*pi*r/pdf, and average over channels
	RandomNumberGenerator rng( 77777 );
	const int N = 500000;

	for( int ch = 0; ch < 3; ch++ )
	{
		double isEstimate = 0;
		for( int i = 0; i < N; i++ )
		{
			const Scalar u = rng.CanonicalRandom();
			const Scalar r = pProfile->SampleRadius( u, ch, ri );
			if( r <= 0 ) continue;

			const Scalar pdf = pProfile->PdfRadius( r, ch, ri );
			if( pdf <= 0 ) continue;

			const RISEPel Rd = pProfile->EvaluateProfile( r, ri );

			// The profile integrand: Rd(r) * 2*pi*r
			// IS estimate: Rd * 2*pi*r / pdf
			isEstimate += Rd[ch] * 2.0 * PI * r / pdf;
		}
		isEstimate /= N;  // This should equal albedo[ch]

		// Total energy at normal incidence: R + Ft * A
		const Scalar total = F0 + Ft_normal * isEstimate;
		const Scalar expected = F0 + Ft_normal * albedo[ch];

		const bool ok = IsClose( total, expected, 0.02 );
		std::cout << "  ch" << ch << ": R+Ft*A=" << std::setprecision(6) << total
			<< " expected=" << expected
			<< " albedo_IS=" << isEstimate << " albedo=" << albedo[ch]
			<< (ok ? " OK" : " FAIL") << std::endl;
		assert( ok );
	}

	pProfile->release();
	pIOR->release();
	pAbs->release();
	pScat->release();

	// Also test zero absorption: total should = 1.0
	std::cout << "  Zero absorption (A=1): ";

	UniformScalarPainter* pIOR2  = new UniformScalarPainter( 1.3 );  pIOR2->addref();
	UniformScalarPainter* pAbs2  = new UniformScalarPainter( 0.0 );  pAbs2->addref();
	UniformScalarPainter* pScat2 = new UniformScalarPainter( 2.0 );  pScat2->addref();

	BurleyNormalizedDiffusionProfile* pProfile2 = MakeProfile( *pIOR2, *pAbs2, *pScat2, 0.0 );

	double isEstimate = 0;
	const int N2 = 500000;
	for( int i = 0; i < N2; i++ )
	{
		const Scalar u = rng.CanonicalRandom();
		const Scalar r = pProfile2->SampleRadius( u, 0, ri );
		if( r <= 0 ) continue;

		const Scalar pdf = pProfile2->PdfRadius( r, 0, ri );
		if( pdf <= 0 ) continue;

		const RISEPel Rd = pProfile2->EvaluateProfile( r, ri );
		isEstimate += Rd[0] * 2.0 * PI * r / pdf;
	}
	isEstimate /= N2;

	const Scalar totalZero = F0 + Ft_normal * isEstimate;
	const bool okZero = IsClose( totalZero, 1.0, 0.02 );
	std::cout << "R+Ft*A=" << std::setprecision(6) << totalZero
		<< " expected=1.0"
		<< (okZero ? " OK" : " FAIL") << std::endl;
	assert( okZero );

	pProfile2->release();
	pIOR2->release();
	pAbs2->release();
	pScat2->release();

	std::cout << "  PASSED" << std::endl;
}

// ================================================================

int Run()
{
	std::cout << "=== BSSRDF Sampling Correctness Tests ===" << std::endl;
	std::cout << std::endl;

	TestProfileNormalization();
	std::cout << std::endl;

	TestSamplingPDFConsistency();
	std::cout << std::endl;

	TestFresnelConservation();
	std::cout << std::endl;

	TestSwNormalization();
	std::cout << std::endl;

	TestWeightConsistency();
	std::cout << std::endl;

	TestFlatSlabEnergyConservation();
	std::cout << std::endl;

	std::cout << "=== All BSSRDF tests passed ===" << std::endl;
	return 0;
}

} // namespace Suite_BSSRDFSamplingTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BSSRDFNormalizationTest") == 0) {
		++ran;
		std::printf("\n--- [BSSRDFNormalizationTest] ---\n");
		const int rc = Suite_BSSRDFNormalizationTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BSSRDFNormalizationTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BSSRDFProjectionNormalTest") == 0) {
		++ran;
		std::printf("\n--- [BSSRDFProjectionNormalTest] ---\n");
		const int rc = Suite_BSSRDFProjectionNormalTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BSSRDFProjectionNormalTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BSSRDFSamplingTest") == 0) {
		++ran;
		std::printf("\n--- [BSSRDFSamplingTest] ---\n");
		const int rc = Suite_BSSRDFSamplingTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BSSRDFSamplingTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== BSSRDFSamplingSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
