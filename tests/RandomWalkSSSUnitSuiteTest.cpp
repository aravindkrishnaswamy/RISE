//////////////////////////////////////////////////////////////////////
//
//  RandomWalkSSSUnitSuiteTest.cpp
//  Consolidated random-walk SSS unit, survival, cutoff, fallback, and spectral colour tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <vector>
#include "../src/Library/Utilities/BSSRDFSampling.h"
#include "../src/Library/Utilities/RandomWalkSSS.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Intersection/RayIntersection.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/Object.h"
#include <cstdlib>
#include "../src/Library/Utilities/Math3D/Constants.h"
#include <fstream>
#include <sstream>
#include <string>
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Painters/RGBScalarPainter.h"
#include "../src/Library/Materials/RandomWalkSSSMaterial.h"
#include "TestTempDir.h"
namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }
#include <cassert>
#include <numeric>
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/SSSCoefficients.h"

// ============================================================================
//  Sub-suite: RandomWalkDensityCutoffTest (from RandomWalkDensityCutoffTest.cpp)
// ============================================================================
namespace Suite_RandomWalkDensityCutoffTest {
//////////////////////////////////////////////////////////////////////
//
//  RandomWalkDensityCutoffTest.cpp - DL-57 dimensional density cutoff.
//
//  A collision density is dimensionful.  For neutral sigma_s=sigma_t,
//  its conditional importance weight is exactly one even when its numeric
//  value is below 1e-20.  These real closed-sphere fixtures make that
//  condition reachable, then retain a geometrically scaled counterpart
//  with the same optical depth and the same inverse-CDF variate.
//
//  Author: GPT-5.6 Terra <noreply@anthropic.com>
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{

int gFailures = 0;

class SequenceSampler : public ISampler
{
public:
	explicit SequenceSampler( const std::vector<Scalar>& values ) :
		m_values(values), m_next(0), m_exhausted(false)
	{}

	Scalar Get1D() override
	{
		if( m_next == m_values.size() ) {
			m_exhausted = true;
			return 0.5;
		}
		const Scalar value = m_values[m_next++];
		if( !( value >= 0.0 && value < 1.0 ) ) {
			m_exhausted = true;
		}
		return value;
	}

	Point2 Get2D() override
	{
		const Scalar first = Get1D();
		const Scalar second = Get1D();
		return Point2( first, second );
	}

	bool Exhausted() const { return m_exhausted; }
	std::size_t Consumed() const { return m_next; }

private:
	const std::vector<Scalar> m_values;
	std::size_t m_next;
	bool m_exhausted;
};

bool Require( const bool condition, const char* message )
{
	if( !condition ) {
		std::cerr << "FAIL: " << message << std::endl;
		++gFailures;
	}
	return condition;
}

bool Finite( const Scalar value )
{
	return std::isfinite( value );
}

bool Close( const Scalar actual, const Scalar expected,
	const Scalar tolerance = 2e-12 )
{
	return Finite(actual) && Finite(expected) &&
		std::fabs(actual - expected) <= tolerance *
		std::fmax(Scalar(1.0), std::fabs(expected));
}

// A new Reference starts with one ownership reference. Object retains the
// geometry, so releasing the local geometry reference here is sufficient.
Object* MakeClosedSphere( const Scalar radius )
{
	SphereGeometry* geometry = new SphereGeometry( radius );
	Object* object = new Object( geometry );
	geometry->release();
	return object;
}

RayIntersectionGeometric MakeSouthPoleEntry( const Scalar radius )
{
	const Point3 point( 0, -radius, 0 );
	const Vector3 normal( 0, -1, 0 );
	const Vector3 incoming( 0, 1, 0 );
	RayIntersectionGeometric entry(
		Ray(Point3Ops::mkPoint3(point, -incoming * 2.0), incoming),
		nullRasterizerState );
	entry.bHit = true;
	entry.ptIntersection = point;
	entry.vNormal = normal;
	entry.vGeomNormal = normal;
	entry.onb.CreateFromW( normal );
	return entry;
}

bool MeasureBackFaceDistance( const Object& object, const Point3& origin,
	const Vector3& direction, Scalar& distance )
{
	RayIntersection hit( Ray(origin,direction), nullRasterizerState );
	object.IntersectRay( hit, RISE_INFINITY, false, true, false );
	if( !Require(hit.geometric.bHit,
		"closed sphere must have a real back-face continuation hit") ) {
		return false;
	}
	distance = hit.geometric.range;
	return Require(Finite(distance) && distance > 0.0,
		"measured closed-sphere continuation range must be finite and positive");
}

Scalar CollisionDistance( const Scalar rate, const Scalar xi )
{
	return -std::log( 1.0 - xi ) / rate;
}

Scalar IndependentAngularWeight( const BSSRDFSampling::SampleResult& sample )
{
	const Scalar cosine = Vector3Ops::Dot(sample.scatteredRay.Dir(),sample.entryNormal);
	// Every walk here runs at IOR 1: no interface.  Since DL-306 the SSS
	// boundary transmits with the exact dielectric law, which is 1 at every
	// cosine with unit cosine-hemisphere normalization, so Sw's angular
	// weight is exactly 1.  (DL-48's Schlick oracle was
	// (1-(1-mu)^5)/(20/21): Schlick "reflects" even at a matched index.)
	return ( std::isfinite( cosine ) && cosine > 0 ) ? Scalar( 1.0 ) : Scalar( -1.0 );
}

struct DensityCase
{
	Scalar radius;
	Scalar rate;
	Scalar wantedCollisionDistance;
	Scalar xi;
	Scalar initialDistance;
	Scalar collisionDistance;
	Scalar remainingDistance;
};

bool PrepareCase( const Object& sphere, const RayIntersectionGeometric& entry,
	DensityCase& testCase )
{
	const Vector3 direction = Vector3Ops::Normalize( entry.ray.Dir() );
	const Point3 initial = Point3Ops::mkPoint3(entry.ptIntersection,
		direction * BSSRDFSampling::BSSRDF_RAY_EPSILON);
	// Subtracting xi from one quantizes this tiny optical depth. Verify
	// the resulting physical scale, and use the actual sampled distance
	// (not the requested distance) in every density and geometry oracle.
	testCase.collisionDistance = CollisionDistance(testCase.rate,testCase.xi);
	const Point3 collision = Point3Ops::mkPoint3(initial,
		direction * testCase.collisionDistance);
	return MeasureBackFaceDistance(sphere,initial,direction,testCase.initialDistance) &&
		Require(Finite(testCase.collisionDistance) &&
			testCase.collisionDistance > 0.0 &&
			testCase.collisionDistance < testCase.initialDistance,
			"sampled collision must lie strictly inside the measured closed sphere") &&
		MeasureBackFaceDistance(sphere,collision,direction,testCase.remainingDistance) &&
		Require(std::fabs(testCase.collisionDistance / testCase.wantedCollisionDistance - 1.0) < 2e-4,
			"quantized inverse-CDF collision must reach the intended physical scale");
}

bool RequireActiveAndFinite( const BSSRDFSampling::SampleResult& sample,
	const SequenceSampler& sampler, const std::size_t expectedDraws, const char* label )
{
	if( !Require(sample.valid,label) ||
		!Require(!sampler.Exhausted() && sampler.Consumed() == expectedDraws,
			"active sample must consume exactly the specified finite draw sequence") ) {
		return false;
	}
	if( !Require(Finite(sample.weightNM) && Finite(sample.weightSpatialNM) &&
		Finite(sample.cosinePdf), "active scalar fields must be finite") ) {
		return false;
	}
	for( int channel = 0; channel < 3; ++channel ) {
		if( !Require(Finite(sample.weight[channel]) && Finite(sample.weightSpatial[channel]),
			"active RGB fields must be finite") ) {
			return false;
		}
	}
	return true;
}

bool RequireNeutralRGBWeights( const BSSRDFSampling::SampleResult& sample,
	const char* label )
{
	const Scalar angular = IndependentAngularWeight( sample );
	if( !Require(Finite(angular) && angular > 0.0,
		"independent angular continuation factor must be finite and positive") ) {
		return false;
	}
	bool correct = true;
	for( int channel = 0; channel < 3; ++channel ) {
		std::cout << "  RGB channel=" << channel << " spatial="
			<< sample.weightSpatial[channel] << " full=" << sample.weight[channel]
			<< " Sw=" << angular << std::endl;
		correct = Require(Close(sample.weightSpatial[channel],1.0),label) && correct;
		correct = Require(Close(sample.weight[channel],angular),
			"neutral RGB full weight must equal the independently derived Sw") && correct;
	}
	return correct;
}

void TestRGBDensityCutoffAndScaleInvariance()
{
	std::cout << "Test A: RGB collision density cutoff has a unit conditional weight" << std::endl;
	const Scalar xi = -std::expm1( -5e-13 );
	DensityCase large = { 1e8, 1e-20, 5e7, xi, 0.0, 0.0, 0.0 };
	DensityCase scaled = { 1.0, 1e-12, 0.5, xi, 0.0, 0.0, 0.0 };
	Object* largeSphere = MakeClosedSphere( large.radius );
	Object* scaledSphere = MakeClosedSphere( scaled.radius );
	const RayIntersectionGeometric largeEntry = MakeSouthPoleEntry(large.radius);
	const RayIntersectionGeometric scaledEntry = MakeSouthPoleEntry(scaled.radius);
	if( !PrepareCase(*largeSphere,largeEntry,large) ||
		!PrepareCase(*scaledSphere,scaledEntry,scaled) ||
		!Require(large.xi == scaled.xi,
			"scale-paired cases must use the same inverse-CDF variate") ||
		!Require(std::fabs((large.rate * large.collisionDistance) /
			(scaled.rate * scaled.collisionDistance) - 1.0) < 1e-12,
			"scale-paired sampled collisions must have the same optical depth") ||
		!Require(large.initialDistance > 1e8 && large.remainingDistance > 1e8,
			"large case must prove real initial and post-collision continuation ranges") ||
		!Require(scaled.initialDistance > 1.0 && scaled.remainingDistance > 1.0,
			"scaled case must prove real initial and post-collision continuation ranges") ) {
		largeSphere->release();
		scaledSphere->release();
		return;
	}

	BSSRDFSampling::SampleResult samples[2];
	bool active[2] = { false, false };
	for( int caseIndex = 0; caseIndex < 2; ++caseIndex ) {
		const DensityCase& testCase = caseIndex ? scaled : large;
		const Object* sphere = caseIndex ? scaledSphere : largeSphere;
		const RayIntersectionGeometric& entry = caseIndex ? scaledEntry : largeEntry;
		const Scalar density = testCase.rate * std::exp(-testCase.rate * testCase.collisionDistance);
		Require(Finite(density) && density > 0.0 &&
			(caseIndex ? density > 1e-20 : density < 1e-20),
			"measured collision density must straddle the old cutoff across scales");
		std::cout << "  radius=" << testCase.radius << " rate=" << testCase.rate
			<< " collision=" << testCase.collisionDistance << " initial=" << testCase.initialDistance
			<< " remaining=" << testCase.remainingDistance << " density=" << density << std::endl;
		const RISEPel zero( 0.0 );
		const RISEPel neutral( testCase.rate );
		// RGB channel, collision distance, HG forward polar/azimuth, next
		// channel, exit distance (.99), Fresnel (.5), cosine polar/azimuth.
		const std::vector<Scalar> draws = {
			0.0, testCase.xi, 0.0, 0.0, 0.0, 0.99, 0.5, 0.25, 0.75
		};
		SequenceSampler sampler( draws );
		const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
			entry, sphere, zero, neutral, neutral, 0.0, 1.0, 2, sampler, 0.0 );
		const char* activeLabel = caseIndex ?
			"scaled RGB collision followed by real exit must be active" :
			"sub-cutoff RGB collision followed by real exit must be active";
		active[caseIndex] = RequireActiveAndFinite(sample,sampler,draws.size(),activeLabel);
		if( active[caseIndex] ) {
			samples[caseIndex] = sample;
			RequireNeutralRGBWeights(sample,
				"neutral RGB collision spatial weight must equal one in every channel");
		}
	}
	if( active[0] && active[1] ) {
		for( int channel = 0; channel < 3; ++channel ) {
			Require(Close(samples[0].weightSpatial[channel],samples[1].weightSpatial[channel]),
				"same-optical-depth scale pair must retain equal RGB spatial weights");
			Require(Close(samples[0].weight[channel],samples[1].weight[channel]),
				"same-optical-depth scale pair must retain equal RGB full weights");
		}
	}
	largeSphere->release();
	scaledSphere->release();
}

void TestNMNeutralControlAndPureAbsorption()
{
	std::cout << "Test B: NM neutral control and pure-absorption collision control" << std::endl;
	const Scalar radius = 1e8;
	const Scalar rate = 1e-20;
	const Scalar xi = -std::expm1( -5e-13 );
	DensityCase testCase = { radius, rate, 5e7, xi, 0.0, 0.0, 0.0 };
	Object* sphere = MakeClosedSphere( radius );
	const RayIntersectionGeometric entry = MakeSouthPoleEntry(radius);
	if( !PrepareCase(*sphere,entry,testCase) ||
		!Require(testCase.initialDistance > 1e8 && testCase.remainingDistance > 1e8,
			"NM control must prove real initial and post-collision ranges before weights") ) {
		sphere->release();
		return;
	}

	const RISEPel zero( 0.0 );
	const RISEPel neutral( rate );
	const std::vector<Scalar> nmDraws = { xi, 0.0, 0.0, 0.99, 0.5, 0.25, 0.75 };
	SequenceSampler nmSampler( nmDraws );
	const BSSRDFSampling::SampleResult nm = RandomWalkSSS::SampleExit(
		entry, sphere, zero, neutral, neutral, 0.0, 1.0, 2, nmSampler, 550.0 );
	if( RequireActiveAndFinite(nm,nmSampler,nmDraws.size(),
		"neutral NM collision followed by real exit must be active") ) {
		const Scalar angular = IndependentAngularWeight( nm );
		std::cout << "  NM spatial=" << nm.weightSpatialNM << " full=" << nm.weightNM
			<< " Sw=" << angular << std::endl;
		Require(Close(nm.weightSpatialNM,1.0),
			"neutral NM collision spatial weight must equal one");
		Require(Close(nm.weightNM,angular),
			"neutral NM full weight must equal the independently derived Sw");
	}

	const std::vector<Scalar> rgbAbsorptionDraws = { 0.0, xi };
	SequenceSampler rgbAbsorptionSampler( rgbAbsorptionDraws );
	const BSSRDFSampling::SampleResult rgbAbsorption = RandomWalkSSS::SampleExit(
		entry, sphere, neutral, zero, neutral, 0.0, 1.0, 1,
		rgbAbsorptionSampler, 0.0 );
	Require(!rgbAbsorption.valid && !rgbAbsorptionSampler.Exhausted() &&
		rgbAbsorptionSampler.Consumed() == rgbAbsorptionDraws.size(),
		"pure-absorption RGB collision must remain inactive after its collision draws");

	const std::vector<Scalar> nmAbsorptionDraws = { xi };
	SequenceSampler nmAbsorptionSampler( nmAbsorptionDraws );
	const BSSRDFSampling::SampleResult nmAbsorption = RandomWalkSSS::SampleExit(
		entry, sphere, neutral, zero, neutral, 0.0, 1.0, 1,
		nmAbsorptionSampler, 550.0 );
	Require(!nmAbsorption.valid && !nmAbsorptionSampler.Exhausted() &&
		nmAbsorptionSampler.Consumed() == nmAbsorptionDraws.size(),
		"pure-absorption NM collision must remain inactive after its collision draw");
	sphere->release();
}

} // namespace

int Run()
{
	std::cout << std::setprecision(17);
	std::cout << "=== DL-57 random-walk density cutoff tests ===" << std::endl;
	TestRGBDensityCutoffAndScaleInvariance();
	TestNMNeutralControlAndPureAbsorption();
	if( gFailures ) {
		std::cerr << "=== DL-57 density cutoff failures: " << gFailures << " ===" << std::endl;
		return 1;
	}
	std::cout << "=== All DL-57 density cutoff tests passed ===" << std::endl;
	return 0;
}

} // namespace Suite_RandomWalkDensityCutoffTest

// ============================================================================
//  Sub-suite: RandomWalkFallbackProposalTest (from RandomWalkFallbackProposalTest.cpp)
// ============================================================================
namespace Suite_RandomWalkFallbackProposalTest {
//////////////////////////////////////////////////////////////////////
//
//  RandomWalkFallbackProposalTest.cpp - DL-55 fallback proposal density.
//
//  The RGB distance sampler substitutes sigma_t_max for a channel whose
//  physical extinction is tiny.  These checks use the *substituted* rates
//  in an independent mixture-density oracle; the original physical rates
//  remain only in the numerator.  The NM rows do the analogous scalar
//  physical/proposal calculation for a collision.
//
//  Author: GPT-5.6 Terra <noreply@anthropic.com>
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{

int gFailures = 0;

class SequenceSampler : public ISampler
{
public:
	explicit SequenceSampler( std::vector<Scalar> values ) :
		m_values( values ), m_next( 0 ), m_exhausted( false )
	{}

	Scalar Get1D() override
	{
		if( m_next >= m_values.size() ) {
			m_exhausted = true;
			return 0.5;
		}
		return m_values[m_next++];
	}

	Point2 Get2D() override
	{
		const Scalar first = Get1D();
		const Scalar second = Get1D();
		return Point2( first, second );
	}

	bool Exhausted() const { return m_exhausted; }
	std::size_t Consumed() const { return m_next; }

private:
	const std::vector<Scalar> m_values;
	std::size_t m_next;
	bool m_exhausted;
};

bool Require( const bool condition, const char* message )
{
	if( !condition ) {
		std::cerr << "FAIL: " << message << std::endl;
		++gFailures;
	}
	return condition;
}

bool Finite( const Scalar value )
{
	return std::isfinite( value );
}

bool Close( const Scalar actual, const Scalar expected,
	const Scalar tolerance = 1e-11 )
{
	return Finite(actual) && Finite(expected) &&
		std::fabs( actual - expected ) <= tolerance *
		std::fmax( Scalar(1.0), std::fabs(expected) );
}

// New Reference objects begin with one reference. Object's constructor retains
// its geometry, so the immediately following geometry release leaves exactly
// the owning Object reference and does not need an addref() before it.
Object* MakeClosedSphere( const Scalar radius )
{
	SphereGeometry* geometry = new SphereGeometry( radius );
	Object* object = new Object( geometry );
	geometry->release();
	return object;
}

RayIntersectionGeometric MakeSouthPoleEntry( const Scalar radius )
{
	const Point3 point( 0, -radius, 0 );
	const Vector3 normal( 0, -1, 0 );
	const Vector3 incoming( 0, 1, 0 );
	RayIntersectionGeometric entry(
		Ray( Point3Ops::mkPoint3(point, -incoming * 2.0), incoming ),
		nullRasterizerState );
	entry.bHit = true;
	entry.ptIntersection = point;
	entry.vNormal = normal;
	entry.vGeomNormal = normal;
	entry.onb.CreateFromW( normal );
	return entry;
}

bool MeasureBackFaceDistance( const Object& object, const Point3& origin,
	const Vector3& direction, Scalar& distance )
{
	RayIntersection hit( Ray(origin, direction), nullRasterizerState );
	object.IntersectRay( hit, RISE_INFINITY, false, true, false );
	if( !Require(hit.geometric.bHit,
		"closed sphere must provide the requested back-face hit") ) {
		return false;
	}
	distance = hit.geometric.range;
	return Require( Finite(distance) && distance > 0,
		"closed sphere back-face distance must be finite and positive" );
}

bool RequireActiveSample( const BSSRDFSampling::SampleResult& sample,
	const SequenceSampler& sampler, const std::size_t expectedDraws,
	const char* label )
{
	if( !Require(sample.valid, label) ||
		!Require(!sampler.Exhausted() && sampler.Consumed() == expectedDraws,
			"active sample must consume exactly its explicit draw sequence") ) {
		return false;
	}
	if( !Require(Finite(sample.weightSpatialNM) && Finite(sample.weightNM) &&
		Finite(sample.cosinePdf), "active NM fields must be finite") ) {
		return false;
	}
	for( int channel = 0; channel < 3; ++channel ) {
		if( !Require(Finite(sample.weightSpatial[channel]) && Finite(sample.weight[channel]),
			"active RGB fields must be finite") ) {
			return false;
		}
	}
	return true;
}

Scalar IndependentAngularWeight( const BSSRDFSampling::SampleResult& sample )
{
	const Scalar cosine = Vector3Ops::Dot(
		sample.scatteredRay.Dir(), sample.entryNormal );
	// Every walk here runs at IOR 1: no interface.  Since DL-306 the SSS
	// boundary transmits with the exact dielectric law, which is 1 at every
	// cosine with unit cosine-hemisphere normalization, so Sw's angular
	// weight is exactly 1.  (DL-48's Schlick oracle was
	// (1-(1-mu)^5)/(20/21): Schlick "reflects" even at a matched index.)
	return ( std::isfinite( cosine ) && cosine > 0 ) ? Scalar( 1.0 ) : Scalar( -1.0 );
}

Scalar EffectiveRGBRate( const RISEPel& sigmaT, const int channel )
{
	const Scalar sigmaTMax = ColorMath::MaxValue( sigmaT );
	return sigmaT[channel] < 1e-20 ? sigmaTMax : sigmaT[channel];
}

Scalar RGBProposalCollision( const RISEPel& sigmaT, const Scalar distance )
{
	Scalar sum = 0;
	for( int channel = 0; channel < 3; ++channel ) {
		const Scalar rate = EffectiveRGBRate( sigmaT, channel );
		sum += rate * std::exp( -rate * distance );
	}
	return sum / 3.0;
}

Scalar RGBProposalSurvival( const RISEPel& sigmaT, const Scalar distance )
{
	Scalar sum = 0;
	for( int channel = 0; channel < 3; ++channel ) {
		sum += std::exp( -EffectiveRGBRate(sigmaT,channel) * distance );
	}
	return sum / 3.0;
}

Scalar SampledDistance( const Scalar proposalRate, const Scalar draw )
{
	return -std::log( std::fmax(Scalar(1e-20),1.0-draw) ) / proposalRate;
}

bool RequireRGBFields( const BSSRDFSampling::SampleResult& sample,
	const Scalar expectedSpatial[3], const Scalar tolerance,
	const char* label )
{
	const Scalar angular = IndependentAngularWeight( sample );
	if( !Require(Finite(angular), "independent angular continuation factor must be finite") ) {
		return false;
	}
	bool matches = true;
	for( int channel = 0; channel < 3; ++channel ) {
		std::cout << "  RGB channel=" << channel
			<< " spatial=" << sample.weightSpatial[channel]
			<< " expected=" << expectedSpatial[channel]
			<< " full=" << sample.weight[channel]
			<< " expected-full=" << expectedSpatial[channel] * angular << std::endl;
		const bool spatialOK = Require(Close(sample.weightSpatial[channel],
			expectedSpatial[channel],tolerance), label);
		const bool fullOK = Require(Close(sample.weight[channel],
			expectedSpatial[channel] * angular,tolerance),
			"RGB full field must equal independent spatial proposal weight times Sw");
		matches = spatialOK && fullOK && matches;
	}
	return matches;
}

bool RequireNMFields( const BSSRDFSampling::SampleResult& sample,
	const Scalar expectedSpatial, const Scalar tolerance, const char* label )
{
	const Scalar angular = IndependentAngularWeight( sample );
	if( !Require(Finite(angular), "independent angular continuation factor must be finite") ) {
		return false;
	}
	std::cout << "  NM spatial=" << sample.weightSpatialNM
		<< " expected=" << expectedSpatial << " full=" << sample.weightNM
		<< " expected-full=" << expectedSpatial * angular << std::endl;
	const bool spatialOK = Require(Close(sample.weightSpatialNM,expectedSpatial,tolerance), label);
	const bool fullOK = Require(Close(sample.weightNM,expectedSpatial * angular,tolerance),
		"NM full field must equal independent spatial proposal weight times Sw");
	return spatialOK && fullOK;
}

// The zero red channel is sampled for the boundary and falls back to rate 1.
// Green retains rate .4. Thus the actual survival proposal is the nonuniform
// mixture (exp(-d) + exp(-.4d) + exp(-d))/3, not a selected-channel density
// and not the mixture formed from the physical zero channel.
void TestRGBFallbackBoundaryMixture()
{
	std::cout << "Test A: RGB fallback boundary uses actual nonuniform mixture" << std::endl;
	Object* sphere = MakeClosedSphere( 1.0 );
	const RayIntersectionGeometric entry = MakeSouthPoleEntry( 1.0 );
	const Vector3 direction = Vector3Ops::Normalize( entry.ray.Dir() );
	Scalar distance = 0;
	const Point3 origin = Point3Ops::mkPoint3(entry.ptIntersection,
		direction * BSSRDFSampling::BSSRDF_RAY_EPSILON);
	if( !MeasureBackFaceDistance(*sphere,origin,direction,distance) ) {
		sphere->release();
		return;
	}

	const RISEPel sigmaA( 0.0, 0.2, 0.2 );
	const RISEPel sigmaS( 0.0, 0.2, 0.8 );
	const RISEPel sigmaT( 0.0, 0.4, 1.0 );
	const std::vector<Scalar> draws = { 0.0, 0.99, 0.5, 0.25, 0.75 };
	SequenceSampler sampler( draws );
	const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
		entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 1, sampler, 0.0 );
	if( RequireActiveSample(sample,sampler,draws.size(),
		"zero-channel RGB fallback boundary must exit") ) {
		const Scalar proposal = RGBProposalSurvival( sigmaT, distance );
		Scalar expected[3];
		for( int channel = 0; channel < 3; ++channel ) {
			expected[channel] = std::exp(-sigmaT[channel] * distance) / proposal;
		}
		if( Require(Finite(proposal) && proposal > 0,
			"actual RGB fallback survival mixture must be finite and positive") ) {
			RequireRGBFields(sample,expected,1e-12,
				"RGB boundary spatial field must divide by the actual fallback mixture");
		}
	}
	sphere->release();
}

// The collision selects the nonzero green channel, then deliberately keeps
// its phase direction forward so a real, independently retraced sphere
// distance supplies the second (exit) proposal factor.
void TestRGBFallbackCollisionMixture()
{
	std::cout << "Test B: RGB fallback collision uses actual nonuniform mixture" << std::endl;
	Object* sphere = MakeClosedSphere( 1.0 );
	const RayIntersectionGeometric entry = MakeSouthPoleEntry( 1.0 );
	const Vector3 direction = Vector3Ops::Normalize( entry.ray.Dir() );
	const Point3 initial = Point3Ops::mkPoint3(entry.ptIntersection,
		direction * BSSRDFSampling::BSSRDF_RAY_EPSILON);
	const RISEPel sigmaA( 0.0, 0.2, 0.2 );
	const RISEPel sigmaS( 0.0, 0.2, 0.8 );
	const RISEPel sigmaT( 0.0, 0.4, 1.0 );
	const Scalar collisionDraw = 1.0 - std::exp( -0.4 * 0.25 );
	const Scalar collisionDistance = SampledDistance( 0.4, collisionDraw );
	const Point3 collisionPoint = Point3Ops::mkPoint3(initial,
		direction * collisionDistance);
	Scalar remainingDistance = 0;
	if( !Require(Finite(collisionDistance) && collisionDistance > 0 &&
		collisionDistance < 1.0,
		"nonzero-channel RGB collision distance must be finite and inside sphere") ||
		!MeasureBackFaceDistance(*sphere,collisionPoint,direction,remainingDistance) ) {
		sphere->release();
		return;
	}

	// channel, collision distance, HG polar/azimuth (forward), then
	// channel, exit distance, Fresnel, cosine polar/azimuth.
	const std::vector<Scalar> draws = {
		0.5, collisionDraw, 0.0, 0.0, 0.0, 0.99, 0.5, 0.25, 0.75
	};
	SequenceSampler sampler( draws );
	const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
		entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 2, sampler, 0.0 );
	if( RequireActiveSample(sample,sampler,draws.size(),
		"nonzero-channel RGB collision followed by exit must be active") ) {
		const Scalar collisionProposal = RGBProposalCollision(sigmaT,collisionDistance);
		const Scalar exitProposal = RGBProposalSurvival(sigmaT,remainingDistance);
		if( Require(Finite(collisionProposal) && collisionProposal > 0 &&
			Finite(exitProposal) && exitProposal > 0,
			"actual RGB collision and survival mixtures must be finite and positive") ) {
			Scalar expected[3];
			for( int channel = 0; channel < 3; ++channel ) {
				expected[channel] = sigmaS[channel] *
					std::exp(-sigmaT[channel] * collisionDistance) / collisionProposal *
					std::exp(-sigmaT[channel] * remainingDistance) / exitProposal;
			}
			RequireRGBFields(sample,expected,1e-12,
				"RGB collision spatial field must use actual fallback mixture densities");
		}
	}
	sphere->release();
}

// Midpoint strata deterministically integrate the discrete RGB channel choice
// and free-flight draw. This is quadrature, explicitly not a confidence
// interval or a stochastic-render variance claim.
void TestRGBFallbackUnconditionalBeer()
{
	std::cout << "Test C: RGB fallback unconditional Beer quadrature" << std::endl;
	Object* sphere = MakeClosedSphere( 1.0 );
	const RayIntersectionGeometric entry = MakeSouthPoleEntry( 1.0 );
	const Vector3 direction = Vector3Ops::Normalize( entry.ray.Dir() );
	const Point3 origin = Point3Ops::mkPoint3(entry.ptIntersection,
		direction * BSSRDFSampling::BSSRDF_RAY_EPSILON);
	Scalar distance = 0;
	if( !MeasureBackFaceDistance(*sphere,origin,direction,distance) ) {
		sphere->release();
		return;
	}

	const RISEPel sigmaA( 0.0, 0.4, 1.0 );
	const RISEPel sigmaS( 0.0 );
	const RISEPel sigmaT( 0.0, 0.4, 1.0 );
	const Scalar channelDraws[] = { 0.0, 0.5, 0.9 };
	const int strata = 4096;
	double sum[3] = { 0, 0, 0 };
	int active = 0;
	for( int index = 0; index < strata; ++index ) {
		const Scalar flightDraw = (Scalar(index) + 0.5) / strata;
		for( int choice = 0; choice < 3; ++choice ) {
			const std::vector<Scalar> draws = {
				channelDraws[choice], flightDraw, 0.5, 0.25, 0.75
			};
			SequenceSampler sampler( draws );
			const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
				entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 1, sampler, 0.0 );
			if( !sample.valid ) {
				Require(!sampler.Exhausted() && sampler.Consumed() == 2,
					"zero-scatter collision stratum must stop after its explicit collision draws");
				continue;
			}
			if( !RequireActiveSample(sample,sampler,draws.size(),
				"pure-absorption RGB survival stratum must exit") ) {
				continue;
			}
			++active;
			for( int channel = 0; channel < 3; ++channel ) {
				sum[channel] += sample.weightSpatial[channel];
			}
		}
	}

	const int total = strata * 3;
	std::cout << "  Beer active=" << active << "/" << total << std::endl;
	Require(active > 0 && active < total,
		"pure-absorption quadrature must exercise both collision and survival events");
	const Scalar tolerance = 2.0 / strata;
	for( int channel = 0; channel < 3; ++channel ) {
		const Scalar expectedBeer = std::exp( -sigmaT[channel] * distance );
		const Scalar observed = sum[channel] / total;
		std::cout << "  Beer channel=" << channel << " observed=" << observed
			<< " expected=" << expectedBeer << " tolerance=" << tolerance << std::endl;
		Require(Finite(expectedBeer) && Finite(observed),
			"independent RGB Beer values must be finite before comparison");
		Require(Close(observed,expectedBeer,tolerance),
			"unconditional RGB fallback estimate must equal one physical Beer attenuation");
	}
	sphere->release();
}

void TestZeroScatterZeroChannelCollision()
{
	std::cout << "Test D: zero-scatter zero-channel collisions remain inactive" << std::endl;
	Object* sphere = MakeClosedSphere( 1.0 );
	const RayIntersectionGeometric entry = MakeSouthPoleEntry( 1.0 );
	const RISEPel sigmaA( 0.0, 0.4, 1.0 );
	const RISEPel sigmaS( 0.0 );
	const RISEPel sigmaT( 0.0, 0.4, 1.0 );
	const Scalar rgbCollisionDraw = 1.0 - std::exp(-0.25);
	const std::vector<Scalar> rgbDraws = { 0.0, rgbCollisionDraw };
	SequenceSampler rgbSampler( rgbDraws );
	const BSSRDFSampling::SampleResult rgb = RandomWalkSSS::SampleExit(
		entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 1, rgbSampler, 0.0 );
	Require(!rgb.valid && !rgbSampler.Exhausted() &&
		rgbSampler.Consumed() == rgbDraws.size(),
		"zero-scatter RGB fallback collision must not fabricate an active exit");

	const Scalar nmCollisionDraw = 1.0 - std::exp(-0.25);
	const std::vector<Scalar> nmDraws = { nmCollisionDraw };
	SequenceSampler nmSampler( nmDraws );
	const BSSRDFSampling::SampleResult nm = RandomWalkSSS::SampleExit(
		entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 1, nmSampler, 550.0 );
	Require(!nm.valid && !nmSampler.Exhausted() &&
		nmSampler.Consumed() == nmDraws.size(),
		"zero-scatter NM collision must not fabricate an active exit");
	sphere->release();
}

// A 1e8-radius closed sphere keeps BSSRDF_RAY_EPSILON representable while
// making (q-s)*t observable. The requested collision is near 5e7; its real
// continuation distance is retraced before any weight comparison. q=1.3e-19
// exposes the missing ratio by about 4e-13 in the final weight. q=1e-20 pins
// the source's strict `> 1e-20` collision gate.
void TestNMFallbackCollision( const Scalar proposalRate, const char* label )
{
	std::cout << "  " << label << std::endl;
	const Scalar radius = 1e8;
	const Scalar wantedCollisionDistance = 5e7;
	Object* sphere = MakeClosedSphere( radius );
	const RayIntersectionGeometric entry = MakeSouthPoleEntry( radius );
	const Vector3 direction = Vector3Ops::Normalize( entry.ray.Dir() );
	const Point3 initial = Point3Ops::mkPoint3(entry.ptIntersection,
		direction * BSSRDFSampling::BSSRDF_RAY_EPSILON);
	const Scalar collisionDraw = 1.0 - std::exp(-proposalRate * wantedCollisionDistance);
	const Scalar collisionDistance = SampledDistance(proposalRate,collisionDraw);
	const Point3 collisionPoint = Point3Ops::mkPoint3(initial,
		direction * collisionDistance);
	Scalar initialDistance = 0;
	Scalar remainingDistance = 0;
	if( !MeasureBackFaceDistance(*sphere,initial,direction,initialDistance) ||
		!Require(Finite(collisionDistance) && collisionDistance > 4e7 &&
			collisionDistance < 6e7,
			"NM fallback collision must be active at its intended real scale") ||
		!MeasureBackFaceDistance(*sphere,collisionPoint,direction,remainingDistance) ) {
		sphere->release();
		return;
	}
	if( !Require(initialDistance > 1e8 && remainingDistance > 1e8,
		"large closed sphere must provide real finite activity distances") ) {
		sphere->release();
		return;
	}

	std::cout << "  NM q=" << proposalRate << " collision-distance=" << collisionDistance
		<< " initial-distance=" << initialDistance << " remaining-distance=" << remainingDistance
		<< " missing-collision-factor=" << std::exp((proposalRate - 0.0722 * proposalRate) * collisionDistance) << std::endl;
	const RISEPel sigmaA( 0.0 );
	const RISEPel sigmaS( 0.0, 0.0, proposalRate );
	const RISEPel sigmaT( 0.0, 0.0, proposalRate );
	const Scalar sigmaSNM = 0.0722 * proposalRate;
	const Scalar sigmaTNM = sigmaSNM;
	// collision distance, HG polar/azimuth (forward), exit distance,
	// Fresnel, cosine polar/azimuth. SequenceSampler owns this exact order.
	const std::vector<Scalar> draws = {
		collisionDraw, 0.0, 0.0, 0.99, 0.5, 0.25, 0.75
	};
	SequenceSampler sampler( draws );
	const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
		entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 2, sampler, 550.0 );
	if( RequireActiveSample(sample,sampler,draws.size(),
		"NM fallback collision followed by a real exit must be active") ) {
		const Scalar physicalCollision = sigmaSNM *
			std::exp(-sigmaTNM * collisionDistance);
		const Scalar proposalCollision = proposalRate *
			std::exp(-proposalRate * collisionDistance);
		const Scalar physicalSurvival = std::exp(-sigmaTNM * remainingDistance);
		const Scalar proposalSurvival = std::exp(-proposalRate * remainingDistance);
		if( Require(Finite(physicalCollision) && Finite(proposalCollision) &&
			Finite(physicalSurvival) && Finite(proposalSurvival) &&
			proposalCollision > 0 && proposalSurvival > 0,
			"independent NM physical and proposal factors must be finite and positive") ) {
			const Scalar expected = physicalCollision / proposalCollision *
				physicalSurvival / proposalSurvival;
			// 1e-13 is well below the ~4e-13 above-threshold missing-collision
			// signal, yet accommodates independent elementary-function rounding.
			RequireNMFields(sample,expected,1e-13,
				"NM collision must include its physical-to-fallback-proposal ratio");
		}
	}
	sphere->release();
}

void TestNMFallbackCollisions()
{
	std::cout << "Test E: NM fallback collision proposal ratios" << std::endl;
	TestNMFallbackCollision( 1.3e-19,
		"above threshold: physical NM rate is 9.386e-21 and q is 1.3e-19" );
	TestNMFallbackCollision( 1.0e-20,
		"exact threshold: fallback q=1e-20 must not skip collision weighting" );
}

} // namespace

int Run()
{
	std::cout << std::setprecision(17);
	std::cout << "=== DL-55 random-walk fallback proposal tests ===" << std::endl;
	TestRGBFallbackBoundaryMixture();
	TestRGBFallbackCollisionMixture();
	TestRGBFallbackUnconditionalBeer();
	TestZeroScatterZeroChannelCollision();
	TestNMFallbackCollisions();
	if( gFailures ) {
		std::cerr << "=== DL-55 fallback proposal failures: " << gFailures << " ===" << std::endl;
		return 1;
	}
	std::cout << "=== All DL-55 fallback proposal tests passed ===" << std::endl;
	return 0;
}

} // namespace Suite_RandomWalkFallbackProposalTest

// ============================================================================
//  Sub-suite: RandomWalkSSSSpectralColourTest (from RandomWalkSSSSpectralColourTest.cpp)
// ============================================================================
namespace Suite_RandomWalkSSSSpectralColourTest {
//////////////////////////////////////////////////////////////////////
//
//  RandomWalkSSSSpectralColourTest.cpp - Regression guard for DL-374:
//    `randomwalk_sss_material` rendered ACHROMATIC under every spectral
//    integrator, path tracing included.
//
//  THE DEFECT
//
//    `RandomWalkSSSMaterial::GetRandomWalkSSSParamsNM` returned the
//    material's construction-time RGB coefficient snapshot unchanged
//    (only the boundary IOR was evaluated at lambda), and
//    `RandomWalkSSS::SampleExit`'s NM mode collapsed that RGB triple to
//    its Rec. 709 luminance.  Every wavelength therefore walked the SAME
//    grey medium: a strongly chromatic sphere (absorption 3.0/0.5/0.02)
//    read 0.275/0.277/0.277 spectrally against the RGB renderer's
//    0.116/0.437/0.950.  The fix evaluates absorption and scattering at
//    lambda (IScalarPainter::GetValueAtNM -- the query the diffusion
//    profiles' EvaluateProfileNM already makes), broadcast per
//    IMaterial's documented contract, and the walk reads a broadcast
//    triple exactly.
//
//  WHAT EACH PART PROVES
//
//    A1 (deterministic): the material's NM parameters are the painters'
//       values AT lambda, broadcast, with sigma_t = sigma_a + sigma_s, and
//       they vary with lambda for a chromatic painter.
//    A2 (Monte Carlo, the walk itself): through the material's NM
//       parameters, the walk's mean NM weight at 650/550/450 nm --
//       exactly the RGBScalarPainter's R/G/B nodes -- equals the RGB
//       walk's mean per-channel weight (the RGB walk is unbiased for each
//       channel's expectation), and it is ordered by absorption across a
//       wavelength sweep.
//    B  (rendered): a chromatic random-walk sphere in a white furnace;
//       PT spectral, BDPT spectral and VCM spectral must reproduce the
//       PT RGB render's chromaticity (G/R and B/R) and per-channel level.
//       The spectral reconstruction of a 3-node coefficient curve is not
//       the RGB model, so the bands are measured, not "noise".  The hwss
//       TRUE BDPT and VCM rows are gated since DL-357 (2026-10-02).
//
//    Usage: [--unit-only]
//
//  Author: RISE debt-cleanup, slice `debt-dl374`
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;


namespace
{
	int passCount = 0;
	int failCount = 0;

	void Check( const bool condition, const std::string& label )
	{
		if( condition ) {
			++passCount;
		} else {
			++failCount;
			std::cout << "  FAILED: " << label << std::endl;
		}
	}

	class TestSampler : public ISampler
	{
		RandomNumberGenerator rng;
	public:
		explicit TestSampler( const unsigned int seed ) : rng( seed ) {}
		Scalar Get1D() { return rng.CanonicalRandom(); }
		// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
		Point2 Get2D() { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
	};

	// The chromatic medium of the DL-374 report.
	const Scalar kAbs[3] = { 3.0, 0.5, 0.02 };
	const Scalar kScat = 4.0;
	const Scalar kIOR = 1.3;

	struct Bundle
	{
		UniformScalarPainter* ior;
		RGBScalarPainter* absorption;
		UniformScalarPainter* scattering;
		RandomWalkSSSMaterial* material;
		Bundle()
		{
			ior = new UniformScalarPainter( kIOR ); ior->addref();
			absorption = new RGBScalarPainter( kAbs[0], kAbs[1], kAbs[2] ); absorption->addref();
			scattering = new UniformScalarPainter( kScat ); scattering->addref();
			material = new RandomWalkSSSMaterial( *ior, *absorption, *scattering, 0.0, 0.0, 256 );
			material->addref();
		}
		~Bundle()
		{
			material->release();
			scattering->release();
			absorption->release();
			ior->release();
		}
	};

	RayIntersectionGeometric ProbeRI()
	{
		RayIntersectionGeometric ri( Ray( Point3( 0, 0, 0 ), Vector3( 0, 1, 0 ) ), nullRasterizerState );
		ri.bHit = true;
		ri.vNormal = Vector3( 0, 1, 0 );
		ri.onb.CreateFromW( ri.vNormal );
		return ri;
	}

	//////////////////////////////////////////////////////////////////
	// A1 -- the material's NM parameters are the coefficients at lambda
	//////////////////////////////////////////////////////////////////
	void TestParamsAtWavelength()
	{
		std::cout << "A1: GetRandomWalkSSSParamsNM evaluates the coefficients at lambda" << std::endl;
		Bundle b;
		const RayIntersectionGeometric ri = ProbeRI();
		Scalar prevSigmaA = -1;
		bool monotone = true;
		for( const Scalar nm : { 450.0, 500.0, 550.0, 600.0, 650.0 } ) {
			RandomWalkSSSParams p;
			const bool ok = b.material->GetRandomWalkSSSParamsNM( nm, p );
			const Scalar sa = b.absorption->GetValueAtNM( ri, nm );
			char buf[256];
			std::snprintf( buf, sizeof( buf ), "A1: nm=%.0f sigma_a (%g %g %g) == painter %g broadcast, sigma_s %g, sigma_t %g",
				nm, p.sigma_a[0], p.sigma_a[1], p.sigma_a[2], sa, p.sigma_s[0], p.sigma_t[0] );
			std::cout << "    " << buf << std::endl;
			Check( ok, std::string( buf ) + " (query answered)" );
			Check( p.sigma_a[0] == sa && p.sigma_a[1] == sa && p.sigma_a[2] == sa, buf );
			Check( p.sigma_s[0] == kScat && p.sigma_s[1] == kScat && p.sigma_s[2] == kScat, std::string( buf ) + " (sigma_s)" );
			Check( p.sigma_t[0] == sa + kScat && p.sigma_t[1] == sa + kScat && p.sigma_t[2] == sa + kScat, std::string( buf ) + " (sigma_t)" );
			Check( p.ior == kIOR, std::string( buf ) + " (ior)" );
			if( prevSigmaA >= 0 && !( p.sigma_a[0] > prevSigmaA ) ) monotone = false;
			prevSigmaA = p.sigma_a[0];
		}
		Check( monotone, "A1: the NM absorption rises from 450 to 650 nm with the chromatic painter" );
		// The RGB parameters are unchanged: the construction-time snapshot.
		const RandomWalkSSSParams* rgb = b.material->GetRandomWalkSSSParams();
		Check( rgb && rgb->sigma_a[0] == kAbs[0] && rgb->sigma_a[1] == kAbs[1] && rgb->sigma_a[2] == kAbs[2],
			"A1: RGB parameters are the per-channel snapshot (unchanged)" );
	}

	Object* MakeUnitSphere()
	{
		SphereGeometry* geometry = new SphereGeometry( 1.0 );
		geometry->addref();
		Object* object = new Object( geometry );
		object->addref();
		geometry->release();
		return object;
	}

	//! A front-face hit at the bottom of the unit sphere, ray travelling +Y.
	RayIntersectionGeometric MakeSurfaceRI()
	{
		const Point3 point( 0, -1, 0 );
		const Vector3 normal( 0, -1, 0 );
		const Vector3 incoming( 0, 1, 0 );
		RayIntersectionGeometric ri(
			Ray( Point3Ops::mkPoint3( point, -incoming * 2.0 ), incoming ),
			nullRasterizerState );
		ri.bHit = true;
		ri.ptIntersection = point;
		ri.vNormal = normal;
		ri.vGeomNormal = normal;
		ri.onb.CreateFromW( normal );
		ri.ambientIOR = 1.0;
		return ri;
	}

	struct Moments { double mean, se; };
	Moments Summ( const std::vector<double>& v )
	{
		double m = 0; for( double x : v ) m += x; m /= double( v.size() );
		double ss = 0; for( double x : v ) ss += ( x - m ) * ( x - m );
		return Moments{ m, std::sqrt( ss / double( v.size() - 1 ) / double( v.size() ) ) };
	}

	//////////////////////////////////////////////////////////////////
	// A2 -- the walk's NM weight at a channel node equals the RGB walk's
	//       channel weight, and orders with absorption across lambda
	//////////////////////////////////////////////////////////////////
	void TestWalkWavelengthSweep()
	{
		std::cout << "A2: random-walk NM weight vs the RGB walk's channel weight" << std::endl;
		Bundle b;
		Object* sphere = MakeUnitSphere();
		const RayIntersectionGeometric ri = MakeSurfaceRI();
		const int kWalks = 10000;
		const RandomWalkSSSParams* rgb = b.material->GetRandomWalkSSSParams();

		std::vector<double> rgbW[3];
		{
			TestSampler s( 37401 );
			for( int i = 0; i < kWalks; ++i ) {
				const BSSRDFSampling::SampleResult r = RandomWalkSSS::SampleExit(
					ri, sphere, rgb->sigma_a, rgb->sigma_s, rgb->sigma_t, rgb->g, rgb->ior, rgb->maxBounces, s, 0.0 );
				for( int c = 0; c < 3; ++c ) rgbW[c].push_back( r.valid ? double( r.weightSpatial[c] ) : 0.0 );
			}
		}
		const Scalar sweep[] = { 450.0, 500.0, 550.0, 600.0, 650.0 };
		double sweepMean[5];
		for( int k = 0; k < 5; ++k ) {
			RandomWalkSSSParams p;
			b.material->GetRandomWalkSSSParamsNM( sweep[k], p );
			TestSampler s( 37402 + k );
			std::vector<double> w;
			for( int i = 0; i < kWalks; ++i ) {
				const BSSRDFSampling::SampleResult r = RandomWalkSSS::SampleExit(
					ri, sphere, p.sigma_a, p.sigma_s, p.sigma_t, p.g, p.ior, p.maxBounces, s, sweep[k] );
				w.push_back( r.valid ? double( r.weightSpatialNM ) : 0.0 );
			}
			const Moments m = Summ( w );
			sweepMean[k] = m.mean;
			// 650/550/450 nm are exactly the RGBScalarPainter's R/G/B nodes.
			const int ch = sweep[k] == 650.0 ? 0 : sweep[k] == 550.0 ? 1 : sweep[k] == 450.0 ? 2 : -1;
			char buf[256];
			if( ch >= 0 ) {
				const Moments mc = Summ( rgbW[ch] );
				const double z = ( m.mean - mc.mean ) / std::sqrt( m.se * m.se + mc.se * mc.se );
				std::snprintf( buf, sizeof( buf ), "A2: nm=%.0f NM walk %.5f +/- %.5f vs RGB channel %d %.5f +/- %.5f (z %+.2f, |z| <= 4)",
					sweep[k], m.mean, m.se, ch, mc.mean, mc.se, z );
				std::cout << "    " << buf << std::endl;
				Check( std::isfinite( z ) && std::fabs( z ) <= 4.0, buf );
			} else {
				std::snprintf( buf, sizeof( buf ), "A2: nm=%.0f NM walk %.5f +/- %.5f", sweep[k], m.mean, m.se );
				std::cout << "    " << buf << std::endl;
			}
		}
		bool ordered = true;
		for( int k = 1; k < 5; ++k ) if( !( sweepMean[k] < sweepMean[k - 1] ) ) ordered = false;
		Check( ordered, "A2: the walk weight falls monotonically 450 -> 650 nm as absorption rises" );
		Check( sweepMean[0] > 2.0 * sweepMean[4], "A2: the 450 nm walk weight is more than twice the 650 nm one" );
		sphere->release();
	}

	//////////////////////////////////////////////////////////////////
	// B -- rendered chromaticity, spectral vs RGB
	//////////////////////////////////////////////////////////////////
	class CapturingRasterizerOutput
		: public virtual IRasterizerOutput
		, public virtual Reference
	{
	public:
		std::vector<RISEColor> pixels;
		CapturingRasterizerOutput() {}
	protected:
		virtual ~CapturingRasterizerOutput() {}
	public:
		virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		virtual void OutputImage( const IRasterImage& image, const Rect*, const unsigned int ) override
		{
			pixels.resize( size_t( image.GetWidth() ) * image.GetHeight() );
			for( unsigned int y = 0; y < image.GetHeight(); y++ )
				for( unsigned int x = 0; x < image.GetWidth(); x++ )
					pixels[size_t( y ) * image.GetWidth() + x] = image.GetPEL( x, y );
		}
	};

	std::string ChromaticAbsorption()
	{
		std::ostringstream a;
		a << kAbs[0] << " " << kAbs[1] << " " << kAbs[2];
		return a.str();
	}

	std::string BuildScene( const std::string& rasterizer, const std::string& absorption )
	{
		std::ostringstream s;
		s << "RISE ASCII SCENE 7\n";
		s << "film\n{\n\twidth 16\n\theight 16\n}\n\n";
		s << "pinhole_camera\n{\n\tlocation 0 0 3.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 30.0\n}\n\n";
		s << "uniformcolor_painter\n{\n\tname env\n\tcolor 1 1 1\n}\n\n";
		s << "randomwalk_sss_material\n{\n\tname subject\n\tior " << kIOR << "\n\tabsorption "
		  << absorption << "\n\tscattering " << kScat
		  << "\n\tg 0\n\troughness 0\n\tmax_bounces 256\n}\n\n";
		s << "sphere_geometry\n{\n\tname subject_geo\n\tradius 0.8\n}\n\n";
		s << "standard_object\n{\n\tname subject_obj\n\tgeometry subject_geo\n\tmaterial subject\n}\n\n";
		s << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
		s << rasterizer;
		s << "file_rasterizeroutput\n{\n\tpattern rendered/dl374_unused\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";
		return s.str();
	}

	std::string Rasterizer( const char* kind, const int spp, const bool hwss )
	{
		const std::string env = "\tradiance_map env\n\tradiance_background FALSE\n\tpixel_filter box\n\toidn_denoise FALSE\n";
		std::ostringstream s;
		s << kind << "\n{\n\tsamples " << spp << "\n";
		if( std::strstr( kind, "bdpt" ) || std::strstr( kind, "vcm" ) ) {
			s << "\tmax_eye_depth 16\n\tmax_light_depth 16\n";
		} else {
			s << "\trr_min_depth 8\n";
		}
		if( std::strstr( kind, "spectral" ) ) s << "\thwss " << ( hwss ? "TRUE" : "FALSE" ) << "\n";
		s << env << "}\n\n";
		return s.str();
	}

	bool RenderChannelMeans( const std::string& scene, double out[3] )
	{
		char path[1024];
		std::snprintf( path, sizeof( path ), "%s/dl374_colour_%d.RISEscene", RISE::TestSupport::ScratchBaseDir().c_str(), static_cast<int>( ::getpid() ) );
		{
			std::ofstream ofs( path );
			if( !ofs.is_open() ) return false;
			ofs << scene;
		}
		IJobPriv* job = nullptr;
		if( !RISE_CreateJobPriv( &job ) || !job ) return false;
		bool ok = job->LoadAsciiSceneViaCst( path );
		std::remove( path );
		if( !ok ) { safe_release( job ); return false; }
		job->RemoveRasterizerOutputs();
		CapturingRasterizerOutput* cap = new CapturingRasterizerOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "dl374 capture" );
		job->GetRasterizer()->AddRasterizerOutput( cap );
		ok = job->Rasterize() && !cap->pixels.empty();
		out[0] = out[1] = out[2] = 0;
		if( ok ) {
			for( const RISEColor& c : cap->pixels ) {
				out[0] += c.base.r * c.a; out[1] += c.base.g * c.a; out[2] += c.base.b * c.a;
			}
			for( int k = 0; k < 3; ++k ) {
				out[k] /= double( cap->pixels.size() );
				ok = ok && std::isfinite( out[k] ) && out[k] > 0;
			}
		}
		safe_release( cap );
		safe_release( job );
		return ok;
	}

	void PrintRow( const char* label, const double sp[3], const double pel[3], const char* note, char* buf, const size_t n )
	{
		std::snprintf( buf, n, "%-20s R %.5f G %.5f B %.5f  G/R %.3f B/R %.3f  vs RGB: R x%.3f G x%.3f B x%.3f%s",
			label, sp[0], sp[1], sp[2], sp[1] / sp[0], sp[2] / sp[0],
			sp[0] / pel[0], sp[1] / pel[1], sp[2] / pel[2], note );
		std::cout << "    " << buf << std::endl;
	}

	void TestRenderedChromaticity()
	{
		std::cout << "B: random-walk sphere in a white furnace, spectral vs RGB (single renders, 16x16, 128-256 spp)" << std::endl;
		const int kSpp = 128;
		char buf[512];

		double pel[3];
		const bool okPel = RenderChannelMeans( BuildScene( Rasterizer( "pathtracing_pel_rasterizer", kSpp, false ), ChromaticAbsorption() ), pel );
		Check( okPel, "B: PT RGB render produced output" );
		if( !okPel ) return;
		std::printf( "    PT RGB               R %.5f G %.5f B %.5f  G/R %.3f B/R %.3f\n",
			pel[0], pel[1], pel[2], pel[1] / pel[0], pel[2] / pel[0] );

		struct Row { const char* label; const char* kind; int spp; bool hwss; bool gated; };
		const Row rows[] = {
			{ "PT spectral",          "pathtracing_spectral_rasterizer", 128, false, true },
			{ "PT spectral hwss",     "pathtracing_spectral_rasterizer", 128, true,  true },
			{ "BDPT spectral",        "bdpt_spectral_rasterizer",        256, false, true },
			{ "VCM spectral",         "vcm_spectral_rasterizer",         256, false, true },
		};
		// Bands, measured on the fixed build (see docs/DEBT_LEDGER.md DL-374).
		// The spectral medium is the RGBScalarPainter's 3-node piecewise-linear
		// absorption curve (nodes 450/550/650 nm), integrated against the CMFs
		// -- not three independent RGB media -- so it does NOT reproduce the RGB
		// render to noise: G and B agree within ~5%, while R reads ~0.60-0.67x
		// (a saturated blue-green spectrum loses red to the Rec.709 red matching
		// function's negative lobe; the red channel is also the noisiest, a
		// small difference of large terms).  The walk itself is exact per
		// wavelength (A2).  Pre-fix every spectral row read grey: R x2.65-2.78,
		// G x0.89, B x0.46-0.47.
		for( const Row& r : rows ) {
			double sp[3];
			const bool ok = RenderChannelMeans( BuildScene( Rasterizer( r.kind, r.spp, r.hwss ), ChromaticAbsorption() ), sp );
			Check( ok || !r.gated, std::string( "B: render produced output: " ) + r.label );
			if( !ok ) continue;
			PrintRow( r.label, sp, pel, r.gated ? "" : "  (printed only)", buf, sizeof( buf ) );
			if( !r.gated ) continue;
			Check( std::fabs( sp[1] / pel[1] - 1.0 ) <= 0.10, std::string( "B: green channel within 10% of RGB: " ) + buf );
			Check( std::fabs( sp[2] / pel[2] - 1.0 ) <= 0.10, std::string( "B: blue channel within 10% of RGB: " ) + buf );
			Check( sp[0] / pel[0] >= 0.45 && sp[0] / pel[0] <= 0.85, std::string( "B: red channel in [0.45, 0.85] of RGB: " ) + buf );
			Check( sp[2] / sp[0] >= 5.0, std::string( "B: spectral render is chromatic (B/R >= 5): " ) + buf );
		}
	}
}

int Run(int argc, char** argv)
{
	const bool unitOnly = argc >= 2 && std::strcmp( argv[1], "--unit-only" ) == 0;
	TestParamsAtWavelength();
	TestWalkWavelengthSweep();
	if( !unitOnly ) TestRenderedChromaticity();
	std::cout << "Passed: " << passCount << "\nFailed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_RandomWalkSSSSpectralColourTest

// ============================================================================
//  Sub-suite: RandomWalkSSSTest (from RandomWalkSSSTest.cpp)
// ============================================================================
namespace Suite_RandomWalkSSSTest {
//////////////////////////////////////////////////////////////////////
//
//  RandomWalkSSSTest.cpp - Validates the random-walk subsurface
//    scattering algorithm and coefficient conversion utilities.
//
//  Tests:
//    A. Walk exits unit sphere: random walks inside a unit sphere
//       produce valid exit points on the sphere surface.
//    B. Energy conservation: average walk weight matches the expected
//       single-scatter albedo for thick geometry.
//    C. Pure absorption: walks in a purely absorbing medium produce
//       weights strictly less than 1.0.
//    D. Coefficient conversion: ConvertBurleyToVolume round-trip
//       consistency (sigma_a + sigma_s == sigma_t, sigma_s/sigma_t == A).
//    E. TIR handling: walks at high IOR do not produce NaN/Inf
//       despite frequent total internal reflection events.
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

/// Simple independent sampler using the RISE random number generator
class TestSampler : public ISampler
{
	RandomNumberGenerator m_rng;
public:
	TestSampler( unsigned int seed ) : m_rng( seed ) {}
	Scalar Get1D() { return m_rng.CanonicalRandom(); }
	Point2 Get2D() { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
};

/// Create a unit sphere centered at origin as an IObject
static Object* MakeUnitSphere()
{
	SphereGeometry* pGeo = new SphereGeometry( 1.0 );
	pGeo->addref();

	Object* pObj = new Object( pGeo );
	pObj->addref();

	pGeo->release();  // Object holds a reference
	return pObj;
}

/// Create a RayIntersectionGeometric for a ray hitting the unit sphere
/// at the south pole from below (hitting front face).
static RayIntersectionGeometric MakeSphereHitRI(
	const Point3& hitPoint,
	const Vector3& normal,
	const Vector3& incomingDir
	)
{
	RayIntersectionGeometric ri( Ray( Point3Ops::mkPoint3( hitPoint, -incomingDir * 2.0 ), incomingDir ), nullRasterizerState );
	ri.bHit = true;
	ri.ptIntersection = hitPoint;
	ri.vNormal = normal;
	ri.onb.CreateFromW( normal );
	return ri;
}

// ================================================================
// Test A: Walk exits unit sphere
// ================================================================

void TestWalkExitsSphere()
{
	std::cout << "\nTest A: Walk exits unit sphere" << std::endl;

	Object* pSphere = MakeUnitSphere();
	TestSampler sampler( 42 );

	const RISEPel sigma_a( 0.02, 0.02, 0.02 );
	const RISEPel sigma_s( 1.0, 1.0, 1.0 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 1.3;
	const unsigned int maxBounces = 256;

	// Hit at south pole, ray coming from below
	RayIntersectionGeometric ri = MakeSphereHitRI(
		Point3( 0, -1, 0 ),   // south pole
		Vector3( 0, -1, 0 ),  // outward normal
		Vector3( 0, 1, 0 )    // incoming direction (upward)
	);

	const int N = 1000;
	int validCount = 0;
	int surfaceOK = 0;
	int finiteWeightOK = 0;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pSphere, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( result.valid )
		{
			validCount++;

			// Check exit point is on the sphere surface (radius ~1.0)
			const Scalar r = sqrt(
				result.entryPoint.x * result.entryPoint.x +
				result.entryPoint.y * result.entryPoint.y +
				result.entryPoint.z * result.entryPoint.z );

			if( fabs( r - 1.0 ) < 0.05 ) {
				surfaceOK++;
			}

			// Check weights are finite and positive
			if( std::isfinite( result.weight[0] ) && result.weight[0] >= 0 &&
				std::isfinite( result.weight[1] ) && result.weight[1] >= 0 &&
				std::isfinite( result.weight[2] ) && result.weight[2] >= 0 )
			{
				finiteWeightOK++;
			}
		}
	}

	const double validRate = static_cast<double>(validCount) / N;
	std::cout << "  " << validCount << "/" << N << " valid exits ("
		<< std::fixed << std::setprecision(1) << (validRate * 100) << "%)" << std::endl;
	std::cout << "  " << surfaceOK << "/" << validCount
		<< " on sphere surface" << std::endl;
	std::cout << "  " << finiteWeightOK << "/" << validCount
		<< " finite positive weights" << std::endl;

	if( validRate < 0.50 ) {
		std::cerr << "FAIL: Exit rate too low (" << (validRate*100) << "% < 50%)" << std::endl;
		exit( 1 );
	}
	if( surfaceOK < validCount * 0.90 ) {
		std::cerr << "FAIL: Too many exits off sphere surface" << std::endl;
		exit( 1 );
	}
	if( finiteWeightOK < validCount ) {
		std::cerr << "FAIL: Non-finite weights detected" << std::endl;
		exit( 1 );
	}

	std::cout << "  Passed!" << std::endl;
	pSphere->release();
}

// ================================================================
// Test B: Energy conservation (thick sphere)
// ================================================================

void TestEnergyConservation()
{
	std::cout << "\nTest B: Energy conservation (thick sphere)" << std::endl;

	Object* pSphere = MakeUnitSphere();
	TestSampler sampler( 123 );

	// Albedo = sigma_s / sigma_t = 0.8
	const RISEPel sigma_a( 0.2, 0.2, 0.2 );
	const RISEPel sigma_s( 0.8, 0.8, 0.8 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 1.0;  // No Fresnel for clean energy test
	const unsigned int maxBounces = 256;

	// Hit at south pole
	RayIntersectionGeometric ri = MakeSphereHitRI(
		Point3( 0, -1, 0 ),
		Vector3( 0, -1, 0 ),
		Vector3( 0, 1, 0 )
	);

	const int N = 50000;
	double sumWeight = 0;
	int validCount = 0;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pSphere, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( result.valid )
		{
			validCount++;
			// Use spatial weight (no Sw factor) for energy test
			sumWeight += (result.weightSpatial[0] + result.weightSpatial[1] + result.weightSpatial[2]) / 3.0;
		}
	}

	// Average weight over all attempts (valid + absorbed)
	const double avgWeight = sumWeight / N;
	const double expectedAlbedo = 0.8;

	std::cout << "  Valid exits: " << validCount << "/" << N
		<< " (" << std::fixed << std::setprecision(1)
		<< (100.0 * validCount / N) << "%)" << std::endl;
	std::cout << "  Average weight: " << std::setprecision(4) << avgWeight
		<< " (expected ~" << expectedAlbedo << ")" << std::endl;

	// Relaxed tolerance: random walk energy should be in the right
	// ballpark but exact match depends on geometry and IOR
	if( fabs( avgWeight - expectedAlbedo ) > 0.25 ) {
		std::cerr << "FAIL: Average weight " << avgWeight
			<< " too far from expected " << expectedAlbedo << std::endl;
		exit( 1 );
	}

	std::cout << "  Passed!" << std::endl;
	pSphere->release();
}

// ================================================================
// Test C: Pure absorption
// ================================================================

void TestPureAbsorption()
{
	std::cout << "\nTest C: Pure absorption (sigma_s = 0)" << std::endl;

	Object* pSphere = MakeUnitSphere();
	TestSampler sampler( 456 );

	const RISEPel sigma_a( 1.0, 1.0, 1.0 );
	const RISEPel sigma_s( 0.0, 0.0, 0.0 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 1.0;
	const unsigned int maxBounces = 256;

	RayIntersectionGeometric ri = MakeSphereHitRI(
		Point3( 0, -1, 0 ),
		Vector3( 0, -1, 0 ),
		Vector3( 0, 1, 0 )
	);

	const int N = 1000;
	int validCount = 0;

	double sumWeight = 0;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pSphere, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( result.valid ) {
			validCount++;
			const double w = (result.weightSpatial[0] + result.weightSpatial[1] + result.weightSpatial[2]) / 3.0;
			sumWeight += w;

			// Weights should be finite
			if( !std::isfinite( w ) ) {
				std::cerr << "FAIL: Non-finite weight with sigma_s=0" << std::endl;
				exit( 1 );
			}
		}
	}

	// With zero scattering, the walk traverses the medium without
	// scattering and exits with Beer-Lambert attenuation.  The exit
	// direction is still cosine-weighted (not ballistic) because
	// the walk models multiple scattering only — ballistic
	// transmission belongs in a separate dielectric BSDF layer.
	// The average weight should be small (exp(-sigma_a * ~2.0)).
	const double avgWeight = validCount > 0 ? sumWeight / N : 0;
	std::cout << "  Valid exits: " << validCount << "/" << N << std::endl;
	std::cout << "  Average weight: " << std::fixed << std::setprecision(4) << avgWeight
		<< " (expected small, Beer-Lambert)" << std::endl;
	std::cout << "  Passed!" << std::endl;
	pSphere->release();
}

// ================================================================
// Test D: Coefficient conversion round-trip
// ================================================================

void TestCoefficientConversion()
{
	std::cout << "\nTest D: Coefficient conversion consistency" << std::endl;

	struct TestCase {
		RISEPel A;  // albedo
		RISEPel d;  // mean free path
		Scalar g;
		const char* name;
	};

	TestCase cases[] = {
		{ RISEPel(0.5, 0.5, 0.5), RISEPel(1.0, 1.0, 1.0), 0.0, "medium-iso" },
		{ RISEPel(0.9, 0.8, 0.7), RISEPel(0.5, 0.5, 0.5), 0.0, "high-A-iso" },
		{ RISEPel(1.0, 1.0, 1.0), RISEPel(2.0, 2.0, 2.0), 0.0, "unit-A" },
		{ RISEPel(0.0, 0.0, 0.0), RISEPel(1.0, 1.0, 1.0), 0.0, "zero-A" },
		{ RISEPel(0.5, 0.5, 0.5), RISEPel(1.0, 1.0, 1.0), 0.8, "medium-g0.8" },
		{ RISEPel(0.9, 0.9, 0.9), RISEPel(0.1, 0.1, 0.1), -0.3, "high-A-neg-g" },
	};

	bool allPassed = true;

	for( const auto& tc : cases )
	{
		RISEPel sa, ss, st;
		SSSCoefficients::ConvertBurleyToVolume( tc.A, tc.d, tc.g, sa, ss, st );

		for( int ch = 0; ch < 3; ch++ )
		{
			// sigma_a + sigma_s == sigma_t
			if( !IsClose( sa[ch] + ss[ch], st[ch], 1e-10 ) )
			{
				std::cerr << "FAIL: " << tc.name << " ch" << ch
					<< " sigma_a+sigma_s=" << (sa[ch]+ss[ch])
					<< " != sigma_t=" << st[ch] << std::endl;
				allPassed = false;
			}

			// All coefficients non-negative
			if( sa[ch] < -1e-10 || ss[ch] < -1e-10 || st[ch] < -1e-10 )
			{
				std::cerr << "FAIL: " << tc.name << " ch" << ch
					<< " negative coefficient" << std::endl;
				allPassed = false;
			}

			// Albedo consistency: sigma_s / sigma_t == effective albedo
			// (with similarity relation, effective albedo may differ from input A)
			if( st[ch] > 1e-10 )
			{
				const Scalar effAlbedo = ss[ch] / st[ch];
				if( fabs(tc.g) < 1e-6 )
				{
					// Without similarity, should match input A
					if( !IsClose( effAlbedo, tc.A[ch], 1e-6 ) )
					{
						std::cerr << "FAIL: " << tc.name << " ch" << ch
							<< " effAlbedo=" << effAlbedo
							<< " != A=" << tc.A[ch] << std::endl;
						allPassed = false;
					}
				}
			}
		}
		std::cout << "  " << tc.name << " OK" << std::endl;
	}

	if( !allPassed ) {
		std::cerr << "FAIL: Coefficient conversion" << std::endl;
		exit( 1 );
	}

	std::cout << "  Passed!" << std::endl;
}

// ================================================================
// Test E: TIR handling at high IOR
// ================================================================

void TestTIRHandling()
{
	std::cout << "\nTest E: TIR handling at high IOR" << std::endl;

	Object* pSphere = MakeUnitSphere();
	TestSampler sampler( 789 );

	const RISEPel sigma_a( 0.05, 0.05, 0.05 );
	const RISEPel sigma_s( 1.0, 1.0, 1.0 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 2.5;  // High IOR => many TIR events
	const unsigned int maxBounces = 256;

	RayIntersectionGeometric ri = MakeSphereHitRI(
		Point3( 0, -1, 0 ),
		Vector3( 0, -1, 0 ),
		Vector3( 0, 1, 0 )
	);

	const int N = 500;
	int validCount = 0;
	bool anyNaN = false;
	bool anyInf = false;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pSphere, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( result.valid )
		{
			validCount++;

			for( int ch = 0; ch < 3; ch++ )
			{
				if( std::isnan( result.weight[ch] ) ) anyNaN = true;
				if( std::isinf( result.weight[ch] ) ) anyInf = true;
			}
		}
	}

	std::cout << "  Valid exits: " << validCount << "/" << N
		<< " (" << std::fixed << std::setprecision(1)
		<< (100.0 * validCount / N) << "%)" << std::endl;

	if( anyNaN ) {
		std::cerr << "FAIL: NaN weights detected" << std::endl;
		exit( 1 );
	}
	if( anyInf ) {
		std::cerr << "FAIL: Infinite weights detected" << std::endl;
		exit( 1 );
	}

	std::cout << "  No NaN/Inf weights" << std::endl;
	std::cout << "  Passed!" << std::endl;
	pSphere->release();
}

// ================================================================
// Main
// ================================================================

int Run(int argc, char** argv)
{
	std::cout << "=== Random Walk SSS Tests ===" << std::endl;

	TestWalkExitsSphere();
	TestEnergyConservation();
	TestPureAbsorption();
	TestCoefficientConversion();
	TestTIRHandling();

	std::cout << "\nAll random walk SSS tests passed!" << std::endl;
	return 0;
}

} // namespace Suite_RandomWalkSSSTest

// ============================================================================
//  Sub-suite: RandomWalkSurvivalTest (from RandomWalkSurvivalTest.cpp)
// ============================================================================
namespace Suite_RandomWalkSurvivalTest {
//////////////////////////////////////////////////////////////////////
//
//  RandomWalkSurvivalTest.cpp - DL-50 spectral free-flight survival.
//
//  The random-walk distance sampler already conditions an exit on no
//  volume collision.  For neutral coefficients that conditional spatial
//  weight is one; Beer attenuation belongs in the unconditional estimate
//  through the frequency of surviving free-flight samples.
//
//  Author: GPT-5.6 Terra <noreply@anthropic.com>
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{

int gFailures = 0;

class SequenceSampler : public ISampler
{
public:
	explicit SequenceSampler( const std::vector<Scalar>& values ) :
		m_values( values ), m_next( 0 ), m_exhausted( false )
	{}

	Scalar Get1D() override
	{
		if( m_next >= m_values.size() ) {
			m_exhausted = true;
			return 0.5;
		}
		return m_values[m_next++];
	}

	Point2 Get2D() override
	{
		const Scalar u = Get1D();
		const Scalar v = Get1D();
		return Point2( u, v );
	}

	bool Exhausted() const { return m_exhausted; }
	std::size_t Consumed() const { return m_next; }

private:
	const std::vector<Scalar>& m_values;
	std::size_t m_next;
	bool m_exhausted;
};

void Require( const bool condition, const char* message )
{
	if( !condition ) {
		std::cerr << "FAIL: " << message << std::endl;
		++gFailures;
	}
}

bool Close( const Scalar actual, const Scalar expected,
	const Scalar tolerance = 1e-11 )
{
	return std::fabs( actual - expected ) <= tolerance *
		std::fmax( Scalar( 1 ), std::fabs( expected ) );
}

bool Finite( const Scalar value )
{
	return std::isfinite( value );
}

Object* MakeClosedUnitSphere( const Scalar radius = 1.0 )
{
	SphereGeometry* geometry = new SphereGeometry( radius );
	Object* object = new Object( geometry );
	geometry->release();
	return object;
}

RayIntersectionGeometric MakeSurfaceHit( const Scalar radius = 1.0 )
{
	const Point3 point( 0, -radius, 0 );
	const Vector3 normal( 0, -1, 0 );
	const Vector3 incoming( 0, 1, 0 );
	RayIntersectionGeometric ri(
		Ray( Point3Ops::mkPoint3( point, -incoming * 2.0 ), incoming ),
		nullRasterizerState );
	ri.bHit = true;
	ri.ptIntersection = point;
	ri.vNormal = normal;
	ri.vGeomNormal = normal;
	ri.onb.CreateFromW( normal );
	return ri;
}

// Measure the actual chord selected by the same closed object after the
// documented walk-origin offset.  This keeps the Beer oracle independent of
// a guessed diameter or of an assumed epsilon-to-surface distance.
Scalar MeasureWalkExitDistance( const Object& object,
	const RayIntersectionGeometric& entry )
{
	const Vector3 direction = Vector3Ops::Normalize( entry.ray.Dir() );
	const Point3 origin = Point3Ops::mkPoint3( entry.ptIntersection,
		direction * BSSRDFSampling::BSSRDF_RAY_EPSILON );
	RayIntersection exitRI( Ray( origin, direction ), nullRasterizerState );
	object.IntersectRay( exitRI, RISE_INFINITY, false, true, false );
	Require( exitRI.geometric.bHit && Finite(exitRI.geometric.range) &&
		exitRI.geometric.range > 0,
		"real closed object must provide a finite back-face exit distance" );
	return exitRI.geometric.range;
}

Scalar IndependentAngularWeight( const BSSRDFSampling::SampleResult& sample )
{
	const Scalar cosine = Vector3Ops::Dot(
		sample.scatteredRay.Dir(), sample.entryNormal );
	// At IOR 1 there is no interface: the exact dielectric transmission the
	// SSS boundary uses since DL-306 is 1 at every cosine and its
	// cosine-hemisphere normalization is 1, so the angular weight is exactly
	// 1.  (Under DL-48's Schlick law it was (1-(1-mu)^5)/(20/21) -- Schlick
	// still "reflects" (1-mu)^5 at a matched index.)  The cosine is still
	// required to be a real exit direction.
	Require( Finite( cosine ) && cosine > 0, "angular oracle needs an outward exit direction" );
	return 1.0;
}

void RequireFiniteSample( const BSSRDFSampling::SampleResult& sample,
	const char* label )
{
	Require( sample.valid, label );
	Require( Finite(sample.weightSpatialNM) && Finite(sample.weightNM) &&
		Finite(sample.cosinePdf), "NM result must stay finite" );
	for( int channel = 0; channel < 3; ++channel ) {
		Require( Finite(sample.weightSpatial[channel]) && Finite(sample.weight[channel]),
			"RGB result must stay finite" );
	}
}

// Exact conditional contract.  All deterministic free-flight draws are in
// the exit branch, so the event probability has already been paid by the
// sampler.  The angular term is checked separately through full/spatial.
void TestNeutralConditionalSurvival()
{
	std::cout << "Test A: neutral conditional survival is one in RGB and NM" << std::endl;
	Object* sphere = MakeClosedUnitSphere();
	const RayIntersectionGeometric entry = MakeSurfaceHit();
	const Scalar exitDistance = MeasureWalkExitDistance( *sphere, entry );
	const RISEPel sigmaA( 1.0, 1.0, 1.0 );
	const RISEPel sigmaS( 0.0, 0.0, 0.0 );
	const RISEPel sigmaT( 1.0, 1.0, 1.0 );

	// exp(-t) < 0.01, whereas the measured exit event requires no collision
	// before the real chord.  The following three draws transmit at IOR 1
	// and select a fixed outgoing cosine direction.
	Require( 0.99 > 1.0 - std::exp( -exitDistance ),
		"deterministic free-flight draw must select the exit event" );
	const std::vector<Scalar> nmDraws = { 0.99, 0.5, 0.25, 0.75 };
	const std::vector<Scalar> rgbDraws = { 0.5, 0.99, 0.5, 0.25, 0.75 };

	SequenceSampler rgbSampler( rgbDraws );
	const BSSRDFSampling::SampleResult rgb = RandomWalkSSS::SampleExit(
		entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 1, rgbSampler, 0.0 );
	RequireFiniteSample( rgb, "neutral RGB exit must be active" );
	Require( !rgbSampler.Exhausted() && rgbSampler.Consumed() == rgbDraws.size(),
		"RGB exit must consume its deterministic sampler sequence" );
	const Scalar rgbAngular = IndependentAngularWeight( rgb );
	for( int channel = 0; channel < 3; ++channel ) {
		Require( Close(rgb.weightSpatial[channel],1.0),
			"neutral RGB conditional spatial survival must be one" );
		Require( Close(rgb.weight[channel] / rgb.weightSpatial[channel],rgbAngular),
			"RGB full/spatial must contain only the independently checked angular term" );
	}

	const Scalar wavelengths[] = { 450.0, 550.0, 650.0 };
	for( const Scalar wavelength : wavelengths ) {
		SequenceSampler nmSampler( nmDraws );
		const BSSRDFSampling::SampleResult nm = RandomWalkSSS::SampleExit(
			entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 1, nmSampler, wavelength );
		RequireFiniteSample( nm, "neutral NM exit must be active" );
		Require( !nmSampler.Exhausted() && nmSampler.Consumed() == nmDraws.size(),
			"NM exit must consume its deterministic sampler sequence" );
		Require( Close(nm.weightSpatialNM,1.0),
			"neutral NM conditional spatial survival must be one" );
		const Scalar nmAngular = IndependentAngularWeight( nm );
		Require( Close(nm.weightNM / nm.weightSpatialNM,nmAngular),
			"NM full/spatial must contain only the independently checked angular term" );
		Require( Close(nm.weightNM / nm.weightSpatialNM,
			rgb.weight[0] / rgb.weightSpatial[0]),
			"neutral RGB and NM must agree on the actual angular continuation weight" );
		std::cout << "  wavelength=" << wavelength
			<< " spatial=" << nm.weightSpatialNM
			<< " angular=" << (nm.weightNM / nm.weightSpatialNM) << std::endl;
	}

	sphere->release();
}

// Unconditional contract.  A pure absorber returns a valid walk exactly for
// the no-collision strata; averaging the conditional weights over every
// stratum must therefore recover Beer-Lambert attenuation once, not twice.
void TestStratifiedUnconditionalBeerAttenuation()
{
	std::cout << "Test B: stratified unconditional pure-absorption Beer attenuation" << std::endl;
	Object* sphere = MakeClosedUnitSphere();
	const RayIntersectionGeometric entry = MakeSurfaceHit();
	const Scalar exitDistance = MeasureWalkExitDistance( *sphere, entry );
	const Scalar sigma = 0.7;
	const Scalar expectedBeer = std::exp( -sigma * exitDistance );
	const RISEPel sigmaA( sigma, sigma, sigma );
	const RISEPel sigmaS( 0.0, 0.0, 0.0 );
	const RISEPel sigmaT( sigma, sigma, sigma );
	const int strata = 4096;
	int active = 0;
	double unconditional = 0;

	for( int index = 0; index < strata; ++index ) {
		const Scalar freeFlight = ( Scalar(index) + 0.5 ) / strata;
		const std::vector<Scalar> draws = { freeFlight, 0.5, 0.25, 0.75 };
		SequenceSampler sampler( draws );
		const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
			entry, sphere, sigmaA, sigmaS, sigmaT, 0.0, 1.0, 1, sampler, 550.0 );
		Require( !sampler.Exhausted(), "stratified sampler must not overrun" );
		if( !sample.valid ) continue;
		++active;
		Require( sampler.Consumed() == draws.size(),
			"each surviving stratum must reach the exit continuation draws" );
		Require( Finite(sample.weightSpatialNM) && Finite(sample.weightNM),
			"surviving pure-absorption result must stay finite" );
		unconditional += sample.weightSpatialNM;
	}

	unconditional /= strata;
	const Scalar stratificationTolerance = 2.0 / strata;
	std::cout << "  distance=" << exitDistance << " expected Beer=" << expectedBeer
		<< " observed=" << unconditional << " active=" << active << "/" << strata
		<< std::endl;
	Require( active > 0 && active < strata,
		"stratified free flights must exercise both collision and exit branches" );
	Require( std::fabs( unconditional - expectedBeer ) <= stratificationTolerance,
		"unconditional pure-absorption estimator must match one Beer attenuation" );

	sphere->release();
}

// A collision pays albedo once; an internally reflected boundary pays no
// additional conditional survival factor. Draw counts and exit hemisphere
// distinguish these histories from an accidental direct exit.
void TestPriorCollisionAndReflection()
{
	std::cout << "Test C: survival after a collision and internal reflection" << std::endl;
	Object* sphere = MakeClosedUnitSphere();
	const RayIntersectionGeometric entry = MakeSurfaceHit();
	const Scalar wavelengths[] = { 0.0, 450.0, 550.0, 650.0 };
	for( int reflected = 0; reflected < 2; ++reflected ) {
		for( const Scalar wavelength : wavelengths ) {
			std::vector<Scalar> draws;
			if( wavelength == 0 ) draws.push_back( 0.5 );
			if( reflected ) {
				draws.push_back( 0.99 ); // first boundary
				draws.push_back( 0.0 );  // Fresnel reflection, F0 = 0.04
			} else {
				draws.push_back( 1.0 - std::exp( -0.25 ) );
				draws.push_back( 0.0 );  // forward isotropic phase direction
				draws.push_back( 0.25 ); // azimuth
			}
			if( wavelength == 0 ) draws.push_back( 0.5 );
			draws.insert( draws.end(), { 0.99, 0.9, 0.25, 0.75 } );
			SequenceSampler sampler( draws );
			const Scalar scattering = reflected ? 0.0 : 0.8;
			const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
				entry, sphere, RISEPel(1.0-scattering), RISEPel(scattering),
				RISEPel(1.0), 0.0, reflected ? 1.5 : 1.0, 2, sampler, wavelength );
			RequireFiniteSample( sample, "two-segment history must exit" );
			Require( !sampler.Exhausted() && sampler.Consumed() == draws.size(),
				"two-segment history must consume every prescribed draw exactly" );
			Require( reflected ? sample.entryPoint.y < -0.99 : sample.entryPoint.y > 0.99,
				"exit hemisphere must identify the intended history" );
			const Scalar expected = reflected ? 1.0 : scattering;
			const Scalar actual = wavelength > 0 ? sample.weightSpatialNM : sample.weightSpatial[0];
			Require( Close(actual,expected),
				"survival after collision/reflection must retain only prior albedo" );
			if( wavelength == 0 ) {
				Require( Close(sample.weightSpatial[1],expected) &&
					Close(sample.weightSpatial[2],expected), "all neutral RGB channels must agree" );
			}
			std::cout << "  reflected=" << reflected << " wavelength=" << wavelength
				<< " spatial=" << actual << " expected=" << expected << std::endl;
		}
	}
	sphere->release();
}

// The tiny-extinction proposal uses the largest RGB rate, even in NM.
// A large physical chord makes that otherwise invisible difference testable.
// Keep the inward epsilon representable at this scale, and verify the real
// sphere's far hit before accepting any estimator observation. The expected
// deviation from one is still many thousands of double-precision ULPs.
void TestFallbackSurvivalProbability()
{
	std::cout << "Test D: NM fallback uses its actual survival probability" << std::endl;
	const Scalar radius = 1e8;
	Object* sphere = MakeClosedUnitSphere( radius );
	const RayIntersectionGeometric entry = MakeSurfaceHit( radius );
	const Ray ray( Point3Ops::mkPoint3( entry.ptIntersection,
		Vector3(0,BSSRDFSampling::BSSRDF_RAY_EPSILON,0) ), Vector3(0,1,0) );
	RayIntersection measured( ray, nullRasterizerState );
	sphere->IntersectRay( measured, RISE_INFINITY, false, true, false );
	if( !measured.geometric.bHit ) {
		RayIntersection fallback( ray, nullRasterizerState );
		sphere->IntersectRay( fallback, RISE_INFINITY, true, false, false );
		measured = fallback;
	}
	const Scalar distance = measured.geometric.range;
	Require( measured.geometric.bHit && Finite(distance) && Close(distance/(2*radius),1.0),
		"large sphere must yield its finite far boundary, not a self-hit" );
	const Scalar proposalRate = 1e-19;
	const Scalar physicalRate = 0.0722 * proposalRate;
	const Scalar physicalTr = std::exp( -physicalRate * distance );
	const Scalar survivalProbability = std::exp( -proposalRate * distance );
	const Scalar expected = physicalTr / survivalProbability;
	Require( physicalRate < 1e-20 && proposalRate > 1e-20 &&
		0.99 > 1.0-survivalProbability && expected > 1.0 + 1e-11,
		"fallback fixture must exercise a distinct surviving proposal" );
	const Scalar wavelengths[] = { 450.0, 550.0, 650.0 };
	for( const Scalar wavelength : wavelengths ) {
		const std::vector<Scalar> draws = {0.99,0.5,0.25,0.75};
		SequenceSampler sampler( draws );
		const BSSRDFSampling::SampleResult sample = RandomWalkSSS::SampleExit(
			entry, sphere, RISEPel(0,0,proposalRate), RISEPel(0.0),
			RISEPel(0,0,proposalRate), 0.0, 1.0, 1, sampler, wavelength );
		RequireFiniteSample( sample, "fallback survival must produce an actual exit" );
		Require( !sampler.Exhausted() && sampler.Consumed() == 4 &&
			Close(sample.entryPoint.y/radius,1.0),
			"fallback survival must reach the far boundary with the intended draws" );
		Require( Close(sample.weightSpatialNM,expected,1e-12),
			"NM fallback survival weight must divide by actual proposal probability" );
		std::cout << "  wavelength=" << wavelength << " spatial=" << sample.weightSpatialNM
			<< " expected=" << expected << " distance=" << distance
			<< " consumed=" << sampler.Consumed() << " valid=" << sample.valid
			<< " measuredNormalY=" << measured.geometric.vNormal.y << std::endl;
	}
	sphere->release();
}

} // namespace

int Run()
{
	std::cout << std::setprecision(17);
	std::cout << "=== DL-50 random-walk survival tests ===" << std::endl;
	TestNeutralConditionalSurvival();
	TestStratifiedUnconditionalBeerAttenuation();
	TestPriorCollisionAndReflection();
	TestFallbackSurvivalProbability();
	if( gFailures ) {
		std::cerr << "=== DL-50 survival failures: " << gFailures << " ===" << std::endl;
		return 1;
	}
	std::cout << "=== All DL-50 survival tests passed ===" << std::endl;
	return 0;
}

} // namespace Suite_RandomWalkSurvivalTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "RandomWalkDensityCutoffTest") == 0) {
		++ran;
		std::printf("\n--- [RandomWalkDensityCutoffTest] ---\n");
		const int rc = Suite_RandomWalkDensityCutoffTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RandomWalkDensityCutoffTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RandomWalkFallbackProposalTest") == 0) {
		++ran;
		std::printf("\n--- [RandomWalkFallbackProposalTest] ---\n");
		const int rc = Suite_RandomWalkFallbackProposalTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RandomWalkFallbackProposalTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RandomWalkSSSSpectralColourTest") == 0) {
		++ran;
		std::printf("\n--- [RandomWalkSSSSpectralColourTest] ---\n");
		const int rc = Suite_RandomWalkSSSSpectralColourTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RandomWalkSSSSpectralColourTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RandomWalkSSSTest") == 0) {
		++ran;
		std::printf("\n--- [RandomWalkSSSTest] ---\n");
		const int rc = Suite_RandomWalkSSSTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RandomWalkSSSTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RandomWalkSurvivalTest") == 0) {
		++ran;
		std::printf("\n--- [RandomWalkSurvivalTest] ---\n");
		const int rc = Suite_RandomWalkSurvivalTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RandomWalkSurvivalTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== RandomWalkSSSUnitSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
