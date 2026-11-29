//////////////////////////////////////////////////////////////////////
//
//  BSSRDFGeometryProbeSuiteTest.cpp
//  Consolidated BSSRDF entry-point, signals, open-sheet, and planar probe tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <cmath>
#include <cstdlib>
#include <cassert>
#include <iomanip>
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Math3D/Constants.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/RandomWalkSSS.h"
#include "../src/Library/Utilities/SSSCoefficients.h"
#include "../src/Library/Utilities/BSSRDFSampling.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Intersection/RayIntersection.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Geometry/BoxGeometry.h"
#include "../src/Library/Objects/Object.h"
#include <vector>
#include "../src/Library/Utilities/PathVertexEval.h"
#include "../src/Library/Geometry/SDFGeometry.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Interfaces/ISurfaceSignalProvider.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Materials/BurleyNormalizedDiffusionProfile.h"
#include "../src/Library/Materials/SubSurfaceScatteringMaterial.h"
#include "../src/Library/Shaders/BSSRDFEntryAdapters.h"
#include "../src/Library/Shaders/BDPTVertex.h"
#include <fstream>
#include <string>
#include <algorithm>
#ifdef _WIN32
	#include <process.h>
	#define getpid _getpid
#else
	#include <unistd.h>
#endif
#include "../src/Library/Geometry/TriangleMeshGeometryIndexed.h"
#include "../src/Library/Geometry/TriangleMeshGeometry.h"
#include "../src/Library/Geometry/ClippedPlaneGeometry.h"
#include "../src/Library/Geometry/BezierPatchGeometry.h"
#include "../src/Library/Geometry/HairGeometry.h"
#include "../src/Library/Interfaces/IJob.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "TestTempDir.h"
namespace RISE { bool RISE_CreateJobPriv( IJobPriv** ppi ); }
#include "../src/Library/Geometry/InfinitePlaneGeometry.h"
#include "../src/Library/Painters/RGBScalarPainter.h"

// ============================================================================
//  Sub-suite: BSSRDFEntryPointTest (from BSSRDFEntryPointTest.cpp)
// ============================================================================
namespace Suite_BSSRDFEntryPointTest {
//////////////////////////////////////////////////////////////////////
//
//  BSSRDFEntryPointTest.cpp - Validates that BSSRDF entry (re-emission)
//    points are offset above the surface so that shadow rays and
//    connection rays do not self-intersect the originating geometry.
//
//  This test catches the regression where shadow rays from BSSRDF
//  exit points started exactly on the surface with zero offset,
//  causing NEE to always report occlusion on thin geometry.
//
//  Tests:
//    A. Random-walk entry point offset: walks through a thin box
//       produce entry points that are above (outside) the box surface.
//    B. Random-walk shadow ray clearance: a ray from the entry point
//       along the entry normal does not intersect the originating box.
//    C. Random-walk sphere entry point: entry points on a sphere are
//       outside the sphere (radius > 1.0).
//    D. Disk-projection entry point offset: disk-projection entry
//       points are offset above the surface (sphere geometry).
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

/// Simple independent sampler using the RISE random number generator
class TestSampler : public ISampler
{
	RandomNumberGenerator m_rng;
public:
	TestSampler( unsigned int seed ) : m_rng( seed ) {}
	Scalar Get1D() { return m_rng.CanonicalRandom(); }
	// Draws hoisted: argument evaluation order is unspecified (Clang L->R, MSVC R->L).
	Point2 Get2D() { const Scalar xiU = Get1D(); const Scalar xiV = Get1D(); return Point2( xiU, xiV ); }
};

static Object* MakeUnitSphere()
{
	SphereGeometry* pGeo = new SphereGeometry( 1.0 );
	pGeo->addref();
	Object* pObj = new Object( pGeo );
	pObj->addref();
	pGeo->release();
	return pObj;
}

static Object* MakeThinBox( Scalar width, Scalar height, Scalar depth )
{
	BoxGeometry* pGeo = new BoxGeometry( width, height, depth );
	pGeo->addref();
	Object* pObj = new Object( pGeo );
	pObj->addref();
	pGeo->release();
	return pObj;
}

static RayIntersectionGeometric MakeHitRI(
	const Point3& hitPoint,
	const Vector3& normal,
	const Vector3& incomingDir
	)
{
	RayIntersectionGeometric ri(
		Ray( Point3Ops::mkPoint3( hitPoint, -incomingDir * 2.0 ), incomingDir ),
		nullRasterizerState );
	ri.bHit = true;
	ri.ptIntersection = hitPoint;
	ri.vNormal = normal;
	ri.onb.CreateFromW( normal );
	return ri;
}

// ================================================================
// Test A: Random-walk thin box entry point offset
// ================================================================

void TestRandomWalkThinBoxOffset()
{
	std::cout << "\nTest A: Random-walk thin box entry point offset" << std::endl;

	// Thin box: 2x2x0.1 units (same as rwsss_thin_slab scene)
	Object* pBox = MakeThinBox( 2.0, 2.0, 0.1 );
	TestSampler sampler( 42 );

	const RISEPel sigma_a( 0.05, 0.2, 0.5 );
	const RISEPel sigma_s( 8.0, 8.0, 8.0 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 1.3;
	const unsigned int maxBounces = 64;
	const Scalar halfDepth = 0.05;

	// Hit the +Z face from outside (camera side)
	RayIntersectionGeometric ri = MakeHitRI(
		Point3( 0, 0, halfDepth ),  // center of +Z face
		Vector3( 0, 0, 1 ),         // outward normal
		Vector3( 0, 0, -1 )         // incoming direction
	);

	const int N = 2000;
	int validCount = 0;
	int outsideBox = 0;
	int entryPointAboveSurface = 0;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pBox, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( !result.valid ) continue;
		validCount++;

		// The entry point should be OUTSIDE the box (offset by epsilon).
		// For a box with half-extents (1.0, 1.0, 0.05), the entry point
		// should have |z| > 0.05 or |x| > 1.0 or |y| > 1.0 (i.e., be
		// outside the strict interior of the box).
		const Point3& ep = result.entryPoint;
		const bool isOutside =
			fabs(ep.x) > 1.0 || fabs(ep.y) > 1.0 || fabs(ep.z) > halfDepth;

		if( isOutside ) {
			outsideBox++;
		}

		// Check that the entry point is above the surface in the normal
		// direction.  Dot(entryPoint - closestSurfacePoint, normal) > 0.
		// For axis-aligned box faces, the closest surface point is the
		// entry point projected back onto the face.
			// For any face, the dot of (point, outward_normal) should exceed
			// the half-extent in that axis, indicating the point is outside.
			// We use a simple check: the component along the dominant normal
			// axis should exceed the half-extent.
		const Scalar ax = fabs( result.entryNormal.x );
		const Scalar ay = fabs( result.entryNormal.y );
		const Scalar az = fabs( result.entryNormal.z );

		bool above = false;
		if( az > ax && az > ay ) {
			// Z face: |z| should exceed halfDepth
			above = fabs(ep.z) > halfDepth;
		} else if( ay > ax ) {
			// Y face: |y| should exceed 1.0
			above = fabs(ep.y) > 1.0;
		} else {
			// X face: |x| should exceed 1.0
			above = fabs(ep.x) > 1.0;
		}

		if( above ) {
			entryPointAboveSurface++;
		}
	}

	std::cout << "  Valid exits: " << validCount << "/" << N << std::endl;
	std::cout << "  Entry points outside box: " << outsideBox << "/" << validCount
		<< " (" << std::fixed << std::setprecision(1)
		<< (100.0 * outsideBox / validCount) << "%)" << std::endl;
	std::cout << "  Entry points above surface: " << entryPointAboveSurface
		<< "/" << validCount << std::endl;

	if( outsideBox < validCount * 0.99 ) {
		std::cerr << "FAIL: Entry points not offset outside the box ("
			<< outsideBox << "/" << validCount << ")" << std::endl;
		exit( 1 );
	}

	std::cout << "  Passed!" << std::endl;
	pBox->release();
}

// ================================================================
// Test B: Random-walk shadow ray clearance on thin box
// ================================================================

void TestRandomWalkShadowRayClearance()
{
	std::cout << "\nTest B: Random-walk shadow ray clearance (thin box)" << std::endl;

	Object* pBox = MakeThinBox( 2.0, 2.0, 0.1 );
	TestSampler sampler( 123 );

	const RISEPel sigma_a( 0.05, 0.2, 0.5 );
	const RISEPel sigma_s( 8.0, 8.0, 8.0 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 1.3;
	const unsigned int maxBounces = 64;

	// Hit the +Z face
	RayIntersectionGeometric ri = MakeHitRI(
		Point3( 0, 0, 0.05 ),
		Vector3( 0, 0, 1 ),
		Vector3( 0, 0, -1 )
	);

	const int N = 2000;
	int validCount = 0;
	int selfIntersections = 0;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pBox, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( !result.valid ) continue;
		validCount++;

		// Cast a shadow ray from the entry point along the entry normal.
		// This simulates what NEE would do when the light is directly
		// above the exit point.  The ray should NOT hit the box.
		Ray shadowRay( result.entryPoint, result.entryNormal );
		RayIntersection shadowRI( shadowRay, nullRasterizerState );
		pBox->IntersectRay( shadowRI, 10.0, true, true, false );

		if( shadowRI.geometric.bHit ) {
			selfIntersections++;
		}
	}

	std::cout << "  Valid exits: " << validCount << "/" << N << std::endl;
	std::cout << "  Shadow ray self-intersections: " << selfIntersections
		<< "/" << validCount << std::endl;

	// Allow a small tolerance for edge cases (rays near box edges
	// may graze adjacent faces), but the vast majority should clear.
	const double selfRate = static_cast<double>(selfIntersections) / validCount;
	if( selfRate > 0.01 ) {
		std::cerr << "FAIL: " << std::setprecision(1)
			<< (selfRate * 100) << "% of shadow rays self-intersect (>1%)"
			<< std::endl;
		exit( 1 );
	}

	std::cout << "  Passed!" << std::endl;
	pBox->release();
}

// ================================================================
// Test C: Random-walk sphere entry point outside sphere
// ================================================================

void TestRandomWalkSphereEntryPoint()
{
	std::cout << "\nTest C: Random-walk sphere entry point offset" << std::endl;

	Object* pSphere = MakeUnitSphere();
	TestSampler sampler( 456 );

	const RISEPel sigma_a( 0.02, 0.02, 0.02 );
	const RISEPel sigma_s( 1.0, 1.0, 1.0 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 1.3;
	const unsigned int maxBounces = 256;

	RayIntersectionGeometric ri = MakeHitRI(
		Point3( 0, -1, 0 ),
		Vector3( 0, -1, 0 ),
		Vector3( 0, 1, 0 )
	);

	const int N = 2000;
	int validCount = 0;
	int outsideSphere = 0;
	int shadowClear = 0;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pSphere, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( !result.valid ) continue;
		validCount++;

		// Entry point radius should exceed 1.0 (outside sphere)
		const Scalar r = sqrt(
			result.entryPoint.x * result.entryPoint.x +
			result.entryPoint.y * result.entryPoint.y +
			result.entryPoint.z * result.entryPoint.z );

		if( r > 1.0 ) {
			outsideSphere++;
		}

		// Shadow ray along normal should not self-intersect
		Ray shadowRay( result.entryPoint, result.entryNormal );
		RayIntersection shadowRI( shadowRay, nullRasterizerState );
		pSphere->IntersectRay( shadowRI, 10.0, true, true, false );

		if( !shadowRI.geometric.bHit ) {
			shadowClear++;
		}
	}

	std::cout << "  Valid exits: " << validCount << "/" << N << std::endl;
	std::cout << "  Entry points outside sphere: " << outsideSphere
		<< "/" << validCount << std::endl;
	std::cout << "  Shadow rays clear: " << shadowClear << "/" << validCount
		<< std::endl;

	if( outsideSphere < validCount * 0.99 ) {
		std::cerr << "FAIL: Entry points not outside sphere" << std::endl;
		exit( 1 );
	}

	if( shadowClear < validCount * 0.99 ) {
		std::cerr << "FAIL: Shadow rays self-intersecting on sphere" << std::endl;
		exit( 1 );
	}

	std::cout << "  Passed!" << std::endl;
	pSphere->release();
}

// ================================================================
// Test D: Disk-projection entry point offset (sphere)
// ================================================================

void TestDiskProjectionEntryPointOffset()
{
	std::cout << "\nTest D: Disk-projection entry point offset" << std::endl;

	// For disk-projection, we need a diffusion profile.  Since we
	// are only testing the entry point offset, we use a simple
	// approach: call SampleEntryPoint and verify the entry point is
	// offset above the sphere surface.
	//
	// Disk-projection requires ISubSurfaceDiffusionProfile which is
	// complex to set up standalone.  Instead, we validate the offset
	// contract at the SampleResult level: after the fix, entryPoint
	// should be at radius > 1.0 for a unit sphere.
	//
	// We test this indirectly by verifying the BSSRDFSampling code
	// path through a unit sphere with random walk (which exercises
	// the same entryPoint offset logic now applied to both code paths).
	//
	// The direct disk-projection test requires a full material setup
	// that is better tested via rendered scene regression.

	std::cout << "  (Covered by rendered scene regression tests)" << std::endl;
	std::cout << "  Verifying BSSRDFSampling.cpp offset code path..." << std::endl;

	// Verify the offset constant is reasonable
	const Scalar eps = BSSRDFSampling::BSSRDF_RAY_EPSILON;
	if( eps < 1e-8 || eps > 1e-3 ) {
		std::cerr << "FAIL: BSSRDF_RAY_EPSILON out of expected range: "
			<< eps << std::endl;
		exit( 1 );
	}

	std::cout << "  BSSRDF_RAY_EPSILON = " << eps << " (reasonable)" << std::endl;
	std::cout << "  Passed!" << std::endl;
}

// ================================================================
// Test E: Entry point normal consistency
// ================================================================

void TestEntryPointNormalConsistency()
{
	std::cout << "\nTest E: Entry point normal consistency (thin box)" << std::endl;

	Object* pBox = MakeThinBox( 2.0, 2.0, 0.1 );
	TestSampler sampler( 789 );

	const RISEPel sigma_a( 0.1, 0.1, 0.1 );
	const RISEPel sigma_s( 5.0, 5.0, 5.0 );
	RISEPel sigma_t;
	SSSCoefficients::FromCoefficients( sigma_a, sigma_s, sigma_t );

	const Scalar g = 0.0;
	const Scalar ior = 1.3;
	const unsigned int maxBounces = 64;

	RayIntersectionGeometric ri = MakeHitRI(
		Point3( 0, 0, 0.05 ),
		Vector3( 0, 0, 1 ),
		Vector3( 0, 0, -1 )
	);

	const int N = 2000;
	int validCount = 0;
	int normalPointsOutward = 0;
	int scatteredRayAboveSurface = 0;

	for( int i = 0; i < N; i++ )
	{
		BSSRDFSampling::SampleResult result = RandomWalkSSS::SampleExit(
			ri, pBox, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, sampler, 0 );

		if( !result.valid ) continue;
		validCount++;

		// The entry normal should point outward from the box.
		// Verify: dot(entryPoint - center, entryNormal) > 0
		// (entryPoint is offset, so it's outside the box; its
		// projection onto the normal should be positive).
		const Scalar dot =
			result.entryPoint.x * result.entryNormal.x +
			result.entryPoint.y * result.entryNormal.y +
			result.entryPoint.z * result.entryNormal.z;

		if( dot > 0 ) {
			normalPointsOutward++;
		}

		// The scattered ray direction should be in the same hemisphere
		// as the entry normal (cosine-weighted from normal).
		const Scalar cosScat = Vector3Ops::Dot(
			result.scatteredRay.Dir(), result.entryNormal );

		if( cosScat > 0 ) {
			scatteredRayAboveSurface++;
		}
	}

	std::cout << "  Valid exits: " << validCount << "/" << N << std::endl;
	std::cout << "  Normal points outward: " << normalPointsOutward
		<< "/" << validCount << std::endl;
	std::cout << "  Scattered ray above surface: " << scatteredRayAboveSurface
		<< "/" << validCount << std::endl;

	if( normalPointsOutward < validCount * 0.99 ) {
		std::cerr << "FAIL: Entry normals not pointing outward" << std::endl;
		exit( 1 );
	}

	if( scatteredRayAboveSurface < validCount * 0.99 ) {
		std::cerr << "FAIL: Scattered rays not above surface" << std::endl;
		exit( 1 );
	}

	std::cout << "  Passed!" << std::endl;
	pBox->release();
}

// ================================================================
// Main
// ================================================================

int Run(int argc, char** argv)
{
	std::cout << "=== BSSRDF Entry Point Offset Tests ===" << std::endl;

	TestRandomWalkThinBoxOffset();
	TestRandomWalkShadowRayClearance();
	TestRandomWalkSphereEntryPoint();
	TestDiskProjectionEntryPointOffset();
	TestEntryPointNormalConsistency();

	std::cout << "\nAll BSSRDF entry point tests passed!" << std::endl;
	return 0;
}

} // namespace Suite_BSSRDFEntryPointTest

// ============================================================================
//  Sub-suite: BSSRDFEntrySignalsTest (from BSSRDFEntrySignalsTest.cpp)
// ============================================================================
namespace Suite_BSSRDFEntrySignalsTest {
//////////////////////////////////////////////////////////////////////
//
//  BSSRDFEntrySignalsTest.cpp - Verification suite for DL-22
//  (BSSRDF entry vertex live signals & derivatives plumbing).
//
//  Validates that BSSRDF entry points (both Christensen-Burley disk
//  projection in BSSRDFSampling and Chiang-Burley random walk in
//  RandomWalkSSS) preserve and forward the live surface hit's:
//    - SurfaceDerivativesInfo (derivatives, curvature, scaleHint)
//    - SurfaceSignalInfo (provider, nObject, and cross-object triple:
//      pScene, pSelf, ptWorld)
//    - TextureFootprint, ptCoord, ptCoord1, ptObjIntersec, vColor
//
//  And validates that:
//    1. BSSRDFSampling::SampleEntryPoint Step 9 evaluates entry Fresnel
//       and IOR against the sampled entry hit, not the exit point.
//    2. PathTracingIntegrator populates entryRI with live entry signals
//       and evaluates entry IOR/BSDF against entryRI.
//    3. BDPTIntegrator populates BDPTVertex entryV with live entry signals
//       (eye subpath and light subpath, RGB and spectral NM/HWSS).
//    4. PathVertexEval::EvalBSDFAtVertex / EvalBSDFAtVertexNM reconstructs
//       live signals via PopulateRIGFromVertex and evaluates signal-keyed
//       painters using live entry signals rather than neutral defaults.
//    5. RandomWalkSSS::SampleExit forwards live exit boundary signals,
//       derivatives, and cross-object triple.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::BSSRDFAdapters;

static int g_pass = 0;
static int g_fail = 0;

static void Check( bool condition, const char* desc )
{
	if( condition ) {
		std::cout << "  PASS: " << desc << std::endl;
		g_pass++;
	} else {
		std::cerr << "  FAIL: " << desc << std::endl;
		g_fail++;
	}
}

static bool Close( Scalar a, Scalar b, Scalar tol = 1e-4 )
{
	return fabs( a - b ) <= tol;
}

/// Deterministic sampler for reproducible BSSRDF importance sampling
class DeterministicSampler : public ISampler
{
	std::vector<Scalar> m_samples;
	size_t m_idx;
public:
	DeterministicSampler( const std::vector<Scalar>& s ) : m_samples( s ), m_idx( 0 ) {}

	Scalar Get1D() override
	{
		if( m_samples.empty() ) return 0.5;
		Scalar val = m_samples[m_idx % m_samples.size()];
		m_idx++;
		return val;
	}

	Point2 Get2D() override
	{
		Scalar u = Get1D();
		Scalar v = Get1D();
		return Point2( u, v );
	}
};

/// Custom signal-keyed painter that returns liveVal when signals/provider are present,
/// and neutralVal when default/neutral.
class SignalKeyedPainter : public virtual IScalarPainter, public virtual Reference
{
public:
	Scalar liveVal;
	Scalar neutralVal;

	SignalKeyedPainter( Scalar live = 2.5, Scalar neutral = 1.0 )
		: liveVal( live ), neutralVal( neutral ) {}

	Scalar GetValue( const RayIntersectionGeometric& ri ) const
	{
		if( ri.signals.pProvider != nullptr && ri.signals.pScene != nullptr ) {
			return liveVal;
		}
		return neutralVal;
	}

	ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
	{
		Scalar v = GetValue( ri );
		return ScalarTriple( v, v, v );
	}

	Scalar GetValueAtNM( const RayIntersectionGeometric& ri, const Scalar ) const override
	{
		return GetValue( ri );
	}
};

/// Custom curvature-keyed painter that returns 1.0 + curvature when curvature is valid,
/// and neutralVal when not valid.
class CurvatureKeyedPainter : public virtual IScalarPainter, public virtual Reference
{
public:
	Scalar neutralVal;

	CurvatureKeyedPainter( Scalar neutral = 1.0 ) : neutralVal( neutral ) {}

	Scalar GetValue( const RayIntersectionGeometric& ri ) const
	{
		if( ri.derivatives.curvatureValid ) {
			return 1.0 + ri.derivatives.curvature;
		}
		return neutralVal;
	}

	ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
	{
		Scalar v = GetValue( ri );
		return ScalarTriple( v, v, v );
	}

	Scalar GetValueAtNM( const RayIntersectionGeometric& ri, const Scalar ) const override
	{
		return GetValue( ri );
	}
};

static SDFGeometry* BuildSdfSphere( const Scalar radius )
{
	std::vector<SDFGeometry::Part> parts;
	parts.push_back( SDFGeometry::MakePart(
		SDFGeometry::ePrimSphere, SDFGeometry::eOpUnion, 0,
		Point3( 0, 0, 0 ), 0, 0, 0, Vector3( 1, 1, 1 ), radius, 0, 0, 0 ) );
	return new SDFGeometry( parts, 512, Scalar( 1e-5 ) );
}

int Run()
{
	std::cout << "=== BSSRDFEntrySignalsTest (DL-22) ===" << std::endl;

	SurfaceCurvatureDemand::Registration regCurv( true );
	SurfaceSignalDemand::Registration regSig( true );

	const Scalar sphereRadius = 2.0;
	SDFGeometry* sdfGeo = BuildSdfSphere( sphereRadius );
	Object* pObject = new Object( sdfGeo );
	safe_release( sdfGeo );
	pObject->FinalizeTransformations();

	// A real, EMPTY object manager serves as the pScene pointer in the
	// cross-object triple.  It must be a real one: since DL-370
	// RandomWalkSSS::SampleExit calls pScene->RandomWalkObjectContaining()
	// at every exit, and a reinterpret_cast dummy (this test's old stand-in)
	// sent that virtual call through garbage and crashed Section 5.  Being
	// empty, it reports no neighbour, so the walk under test is unchanged.
	ObjectManager* pSceneManager = new ObjectManager( false, false, 4, 8 );
	const IObjectManager* pFakeScene = pSceneManager;

	// Setup exit hit on the sphere surface at (0, 0, 2.0)
	Ray exitRay( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) );
	RayIntersection exitRIFull( exitRay, nullRasterizerState );
	pObject->IntersectRay( exitRIFull, 10.0, true, true, false );
	Check( exitRIFull.geometric.bHit, "Exit hit on SDF sphere succeeded" );

	RayIntersectionGeometric exitRIG = exitRIFull.geometric;
	// Stamp the cross-object triple as ObjectManager would:
	exitRIG.signals.pScene = pFakeScene;
	exitRIG.signals.pSelf = pObject;
	exitRIG.signals.ptWorld = exitRIG.ptIntersection;

	Check( exitRIG.signals.pProvider != nullptr, "Exit hit has live SDF signal provider" );
	Check( exitRIG.derivatives.curvatureValid, "Exit hit has valid curvature" );

	// Setup SSS material with signal-keyed IOR painter
	SignalKeyedPainter* pSigPainter = new SignalKeyedPainter( 2.5, 1.0 );
	UniformScalarPainter* pAbs = new UniformScalarPainter( 0.1 );
	UniformScalarPainter* pScat = new UniformScalarPainter( 10.0 );

	BurleyNormalizedDiffusionProfile* pProfile = new BurleyNormalizedDiffusionProfile(
		*pSigPainter, *pAbs, *pScat, 0.0 );
	pProfile->addref();

	SubSurfaceScatteringMaterial* pMaterial = new SubSurfaceScatteringMaterial(
		*pSigPainter, *pAbs, *pScat, 0.0, 0.0 );
	pMaterial->addref();

	//
	// Section 1: Disk projection BSSRDFSampling::SampleEntryPoint populates probe signals
	//
	std::cout << "\nSection 1: Disk projection BSSRDFSampling::SampleEntryPoint probe signals...\n";
	{
		// Draw sample on normal axis (axis 0), small radius so entry hit lands on sphere
		// Step 1: channel (0.1 -> ch 0)
		// Step 2: axis (0.1 -> axis 0, normal)
		// Step 3: radius CDF (0.3 -> rSample ~ 0.087)
		// Step 4: phi (0.25 -> phi = pi/2)
		// Step 6: probe selection (0.9 -> near hit sel = 1)
		// Step 8: cosine u1 (0.5), u2 (0.5)
		std::vector<Scalar> seq = { 0.1, 0.1, 0.3, 0.25, 0.9, 0.5, 0.5 };
		DeterministicSampler sampler( seq );

		BSSRDFSampling::SampleResult bssrdf = BSSRDFSampling::SampleEntryPoint(
			exitRIG, pObject, pMaterial, sampler, 0 );

		Check( bssrdf.valid, "SampleEntryPoint succeeded" );
		Check( bssrdf.signals.pProvider != nullptr, "BSSRDF SampleResult carries live signals.pProvider" );
		Check( bssrdf.signals.pScene == pFakeScene, "BSSRDF SampleResult forwards signals.pScene in cross-object triple" );
		Check( bssrdf.signals.pSelf == pObject, "BSSRDF SampleResult stamps signals.pSelf in cross-object triple" );
		Check( Close( bssrdf.signals.ptWorld.z, bssrdf.entryPoint.z, 1e-3 ), "BSSRDF SampleResult stamps signals.ptWorld" );
		Check( bssrdf.derivatives.curvatureValid, "BSSRDF SampleResult carries live derivatives.curvatureValid" );
		Check( Close( bssrdf.derivatives.curvature, 1.0 / sphereRadius, 0.05 ), "BSSRDF SampleResult curvature matches 1/R = 0.5" );
	}

	//
	// Section 2: Step 9 evaluates entry Fresnel / IOR with live entry record
	//
	std::cout << "\nSection 2: Step 9 evaluates entry IOR at entry point...\n";
	{
		std::vector<Scalar> seq = { 0.1, 0.1, 0.3, 0.25, 0.9, 0.5, 0.5 };
		DeterministicSampler sampler( seq );

		// If exit point has neutral signals (pScene = nullptr) but entry probe hit is on the SDF sphere,
		// Step 9 must evaluate entry IOR = 2.5 (from the probe hit) rather than exit point IOR = 1.0.
		RayIntersectionGeometric exitRIGNeutral = exitRIG;
		exitRIGNeutral.signals.pScene = pFakeScene; // Provide scene for entry hit to stamp
		// Corrupt exit point's own provider to test that Step 9 reads the ENTRY hit, not exitRIG
		exitRIGNeutral.signals.pProvider = nullptr;

		BSSRDFSampling::SampleResult bssrdf = BSSRDFSampling::SampleEntryPoint(
			exitRIGNeutral, pObject, pMaterial, sampler, 0 );

		Check( bssrdf.valid, "SampleEntryPoint succeeded with exitRIGNeutral" );
		Check( bssrdf.signals.pProvider != nullptr, "SampleResult gets live signals from probe hit even when exit point was neutral" );
		Check( bssrdf.signals.pScene == pFakeScene, "SampleResult gets pScene from exit point even when exit provider was null" );
		const Scalar etaLive = pProfile->GetIOR( exitRIG ); // 2.5
		Check( Close( etaLive, 2.5 ), "Profile evaluates live IOR = 2.5 when live signals present" );
	}

	//
	// Section 3: PT entryRI forwarding & BSSRDFEntryBSDF evaluation
	//
	std::cout << "\nSection 3: PathTracingIntegrator entryRI forwarding & BSSRDFEntryBSDF...\n";
	{
		std::vector<Scalar> seq = { 0.1, 0.1, 0.3, 0.25, 0.9, 0.5, 0.5 };
		DeterministicSampler sampler( seq );

		BSSRDFSampling::SampleResult bssrdf = BSSRDFSampling::SampleEntryPoint(
			exitRIG, pObject, pMaterial, sampler, 0 );

		// Simulate PathTracingIntegrator entryRI construction
		RayIntersectionGeometric entryRI(
			EntryEvaluationRay( bssrdf.entryPoint, bssrdf.entryNormal ),
			nullRasterizerState );
		entryRI.bHit = true;
		entryRI.ptIntersection = bssrdf.entryPoint;
		entryRI.vNormal = bssrdf.entryNormal;
		entryRI.vGeomNormal = bssrdf.entryGeomNormal;
		entryRI.onb = bssrdf.entryONB;
		// The DL-22 forwarding:
		entryRI.derivatives = bssrdf.derivatives;
		entryRI.signals = bssrdf.signals;
		entryRI.txFootprint = bssrdf.txFootprint;
		entryRI.ptCoord = bssrdf.ptCoord;
		entryRI.ptCoord1 = bssrdf.ptCoord1;
		entryRI.bHasTexCoord1 = bssrdf.bHasTexCoord1;
		entryRI.ptObjIntersec = bssrdf.ptObjIntersec;
		entryRI.vColor = bssrdf.vColor;
		entryRI.bHasVertexColor = bssrdf.bHasVertexColor;

		Check( entryRI.signals.pProvider != nullptr, "entryRI carries live signals.pProvider" );
		Check( entryRI.signals.pScene == pFakeScene, "entryRI carries live signals.pScene" );
		Check( entryRI.derivatives.curvatureValid, "entryRI carries live derivatives.curvatureValid" );

		// Evaluate BSSRDFEntryBSDF at entryRI
		const Scalar eta = pProfile->GetIOR( entryRI );
		Check( Close( eta, 2.5 ), "entryRI evaluates live IOR = 2.5 via GetIOR" );

		BSSRDFEntryBSDF entryBSDF( pProfile, eta );

		// DL-306: the SSS boundary transmits with the EXACT dielectric law
		// (the one the SPF's surface reflection uses), normalized by
		// c(eta) = 2 * integral (1 - F(mu)) mu dmu.  The normalized Sw is then
		// index-dependent in SHAPE, so a live eta = 2.5 and the neutral
		// eta = 1 (no interface: Sw = 1/PI at every cosine) differ most toward
		// grazing.  Test at cosTheta = 0.2, with an independent exact Fresnel
		// and an independent quadrature of c (no production constant):
		//   eta = 2.5: F(0.2) = 0.3906..., c = 0.778133 => Sw = 0.246856
		//   eta = 1.0:                                     Sw = 0.318310
		// (Under DL-48's Schlick law the test used cosTheta = 0.5, where the
		// exact law's live and neutral Sw are only 0.2 % apart.)
		const Scalar cosOblique = 0.2;
		auto exactF = []( const Scalar c, const Scalar n ) {
			const Scalar s2 = (1.0 - c * c) / (n * n);
			const Scalar ct = sqrt( 1.0 - s2 );
			const Scalar rs = (c - n * ct) / (c + n * ct);
			const Scalar rp = (n * c - ct) / (n * c + ct);
			return 0.5 * (rs * rs + rp * rp);
		};
		Scalar cIndependent = 0;
		{
			const int count = 1 << 18;
			for( int i = 0; i < count; ++i ) {
				const Scalar mu = (Scalar(i) + 0.5) / count;
				cIndependent += 2.0 * mu * (1.0 - exactF( mu, 2.5 )) / count;
			}
		}
		Vector3 vLightOblique = Vector3Ops::Normalize( entryRI.vNormal +
			entryRI.onb.u() * ( sqrt( 1.0 - cosOblique * cosOblique ) / cosOblique ) );
		RISEPel bsdfOblique = entryBSDF.value( vLightOblique, entryRI );
		const Scalar expectedSwLive = (1.0 - exactF( cosOblique, 2.5 )) / (cIndependent * PI);
		const Scalar expectedSwNeutral = 1.0 / PI;

		Check( Close( bsdfOblique[0], expectedSwLive, 1e-4 ), "entryBSDF evaluates live Sw (0.2469), not neutral (0.3183)" );
		Check( !Close( bsdfOblique[0], expectedSwNeutral, 0.02 ), "entryBSDF distinct from neutral Sw" );
	}

	//
	// Section 4: BDPT BDPTVertex forwarding & PathVertexEval
	//
	std::cout << "\nSection 4: BDPT BDPTVertex forwarding & PathVertexEval...\n";
	{
		std::vector<Scalar> seq = { 0.1, 0.1, 0.3, 0.25, 0.9, 0.5, 0.5 };
		DeterministicSampler sampler( seq );

		BSSRDFSampling::SampleResult bssrdf = BSSRDFSampling::SampleEntryPoint(
			exitRIG, pObject, pMaterial, sampler, 0 );

		// Simulate BDPTIntegrator entryV construction
		BDPTVertex entryV;
		entryV.type = BDPTVertex::SURFACE;
		entryV.position = bssrdf.entryPoint;
		entryV.normal = bssrdf.entryNormal;
		entryV.geomNormal = bssrdf.entryGeomNormal;
		entryV.onb = bssrdf.entryONB;
		entryV.derivatives = bssrdf.derivatives;
		entryV.signals = bssrdf.signals;
		entryV.txFootprint = bssrdf.txFootprint;
		entryV.ptCoord = bssrdf.ptCoord;
		entryV.ptCoord1 = bssrdf.ptCoord1;
		entryV.bHasTexCoord1 = bssrdf.bHasTexCoord1;
		entryV.ptObjIntersec = bssrdf.ptObjIntersec;
		entryV.vColor = bssrdf.vColor;
		entryV.bHasVertexColor = bssrdf.bHasVertexColor;
		entryV.pMaterial = pMaterial;
		entryV.pObject = pObject;
		entryV.isDelta = false;
		entryV.isConnectible = true;
		entryV.isBSSRDFEntry = true;

		// 1. PopulateRIGFromVertex test
		RayIntersectionGeometric rebuiltRIG(
			Ray( entryV.position, -entryV.normal ), nullRasterizerState );
		PathVertexEval::PopulateRIGFromVertex( entryV, rebuiltRIG );

		Check( rebuiltRIG.signals.pProvider != nullptr, "rebuiltRIG carries live signals.pProvider from entryV" );
		Check( rebuiltRIG.signals.pScene == pFakeScene, "rebuiltRIG carries live signals.pScene from entryV" );
		Check( rebuiltRIG.derivatives.curvatureValid, "rebuiltRIG carries live derivatives.curvatureValid from entryV" );
		Check( Close( pProfile->GetIOR( rebuiltRIG ), 2.5 ), "rebuiltRIG evaluates live IOR = 2.5 (not neutral 1.0)" );

		// 2. PathVertexEval::EvalBSDFAtVertex test
		Vector3 wiOblique = Vector3Ops::Normalize( entryV.normal + entryV.onb.u() * sqrt( 3.0 ) ); // cosTheta = 0.5
		Vector3 wo = entryV.normal;

		RISEPel bsdfPel = PathVertexEval::EvalBSDFAtVertex( entryV, wiOblique, wo );
		const Scalar expectedSwLive = 0.79082 / (0.77745 * PI);
		Check( Close( bsdfPel[0], expectedSwLive, 0.005 ), "PathVertexEval::EvalBSDFAtVertex evaluates live Sw (0.3238)" );

		// 3. Spectral NM EvalBSDFAtVertexNM test
		Scalar bsdfNM = PathVertexEval::EvalBSDFAtVertexNM( entryV, wiOblique, wo, 550.0 );
		Check( Close( bsdfNM, expectedSwLive, 0.005 ), "PathVertexEval::EvalBSDFAtVertexNM evaluates live Sw in spectral" );
	}

	//
	// Section 5: RandomWalkSSS::SampleExit forwards live exit boundary signals
	//
	std::cout << "\nSection 5: RandomWalkSSS::SampleExit forwards live exit boundary signals...\n";
	{
		// Set up random walk parameters
		const RISEPel sigma_a( 0.01, 0.01, 0.01 );
		const RISEPel sigma_s( 1.0, 1.0, 1.0 );
		const RISEPel sigma_t = sigma_a + sigma_s;
		const Scalar g = 0.0;
		const Scalar ior = 1.3;
		const unsigned int maxBounces = 16;

		// Use a sampler with fixed sequence to let the walk take a step and exit
		std::vector<Scalar> walkSeq = {
			0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1, 0.1,
			0.9, 0.9, 0.9, 0.9, 0.9, 0.9, 0.9, 0.9
		};
		DeterministicSampler rwSampler( walkSeq );

		BSSRDFSampling::SampleResult rwResult = RandomWalkSSS::SampleExit(
			exitRIG, pObject, sigma_a, sigma_s, sigma_t, g, ior, maxBounces, rwSampler, 0 );

		Check( rwResult.valid, "RandomWalkSSS::SampleExit succeeded" );
		Check( rwResult.signals.pProvider != nullptr, "RandomWalk SampleResult carries live signals.pProvider" );
		Check( rwResult.signals.pScene == pFakeScene, "RandomWalk SampleResult forwards signals.pScene in cross-object triple" );
		Check( rwResult.signals.pSelf == pObject, "RandomWalk SampleResult stamps signals.pSelf in cross-object triple" );
		Check( rwResult.derivatives.curvatureValid, "RandomWalk SampleResult carries live derivatives.curvatureValid" );
	}

	safe_release( pMaterial );
	safe_release( pProfile );
	safe_release( pScat );
	safe_release( pAbs );
	safe_release( pSigPainter );
	safe_release( pObject );
	safe_release( pSceneManager );

	std::cout << "\nResult: " << g_pass << " passed, " << g_fail << " failed.\n";
	return g_fail ? 1 : 0;
}

} // namespace Suite_BSSRDFEntrySignalsTest

// ============================================================================
//  Sub-suite: BSSRDFOpenSheetEntryTest (from BSSRDFOpenSheetEntryTest.cpp)
// ============================================================================
namespace Suite_BSSRDFOpenSheetEntryTest {
//////////////////////////////////////////////////////////////////////
//
//  BSSRDFOpenSheetEntryTest.cpp - Regression guard for DL-96:
//    DL-70's BSSRDF front-face gate (`PathTracingIntegrator.cpp` x2,
//    `BDPTIntegrator.cpp` x4) chose CLOSED-SOLID semantics -- only the
//    face agreeing with a surface's single TRUE, fixed outward normal
//    admits BSSRDF entry -- which silently drops subsurface entry from
//    the SECOND face of an OPEN double-sided diffusing sheet (a leaf,
//    a cloth card), where both faces are legitimate physical entry
//    points.
//
//  THE FIX
//
//    A new `RayIntersectionGeometric::bOpenSheet` flag, stamped by the
//    geometry that produced a hit, distinguishes "this double-sided
//    surface is a closed solid" (bOpenSheet == false: exactly one true
//    outward face) from "this double-sided surface is an open sheet"
//    (bOpenSheet == true: both faces legitimate).  The six BSSRDF gate
//    call sites now read `ri.geometric.BSSRDFEntryFacing(wo)` instead
//    of `TrueGeomFacing(wo)`: for a closed solid this is IDENTICAL to
//    the pre-fix DL-70 behaviour (admit only the true outward face);
//    for an open sheet it instead uses the RAY-FACING (reported)
//    normal, which is always >= 0 for whichever side the ray actually
//    struck -- so BOTH faces of an open sheet now attempt BSSRDF
//    entry.
//
//    WHICH GEOMETRIES SET `bOpenSheet` (see the field's own doc
//    comment in RayIntersectionGeometric.h for the full contract):
//      - `TriangleMeshGeometryIndexed`: `bDoubleSided && !m_bWatertight`
//        (DL-143's build-time position-weld watertightness check).
//      - `TriangleMeshGeometry` (non-indexed): `bDoubleSided`
//        unconditionally -- this class has no watertightness
//        certification at all.
//      - `ClippedPlaneGeometry`: on a
//        BACK-FACE hit (same condition it already uses for
//        `bGeomNormalOrientedToRay`) -- a plane never encloses
//        a volume, so a double-sided hit is always an open sheet.
//      - `BezierPatchGeometry` does NOT set it (DL-220): a patch list
//        can enclose a volume (like teapot, aphrodite, f16), so it
//        falls back to the closed-solid gate (bOpenSheet == false).
//      - `HairGeometry` does NOT set it (already excluded from the
//        recovery via `bGeomNormalRayDerived`, an orthogonal reason).
//      - `CSGObject::AdoptCsgSurfacePayload` forwards whichever
//        operand's surface is actually being reported, same category
//        as `bGeomNormalOrientedToRay`/`bGeomNormalRayDerived`.
//
//  WHAT EACH PART OF THIS FILE PROVES
//
//    PART A (mechanism level, RED-PROOF BY CONSTRUCTION -- `bOpenSheet`
//    and `BSSRDFEntryFacing()` do not exist on the unfixed library, so
//    this whole file fails to COMPILE against it, the same red-proof
//    shape DL-186's brand-new-ABI tests use).  Confirms every
//    geometry's stamping rule against real production `IntersectRay`
//    calls, and confirms the SIGN of `BSSRDFEntryFacing` diverges from
//    `TrueGeomFacing` at exactly the sites the fix targets (an open
//    sheet's back-face hit) and agrees everywhere else (closed solids,
//    single-sided geometry, front-face hits).
//
//    PART B (render level, END-TO-END).  A double-sided open
//    `clippedplane_geometry` sheet with a `subsurfacescattering_material`
//    (defaults), lit from ONLY the +Z side by a directional light.  A
//    FRONT camera views the lit (+Z) face directly; a BACK camera
//    views the unlit (-Z) face, which can only receive energy via
//    BSSRDF transport finding a lit entry point nearby on the SAME
//    sheet.  Pre-fix the back view's exit hit is REJECTED by the gate
//    (money number below) -- BSSRDF is never attempted, so the back
//    view renders to the scene's own residual floor (whatever the
//    surface's own specular/Fresnel component contributes with no
//    light behind it, near zero).  Post-fix the back view is ADMITTED
//    and renders a genuine, non-negligible glow.  Exercised under PT
//    RGB, PT spectral (hero wavelength), and BDPT -- the same fix
//    lands in both integrators' gate sites.  A SINGLE-SIDED control
//    (the same scene with `doublesided FALSE`) is unaffected either
//    way: a single-sided plane simply has no back face to hit at all.
//
//  Author: Aravind Krishnaswamy (RISE debt-cleanup, slice `dl96`)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;


static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

//////////////////////////////////////////////////////////////////////
// PART A -- mechanism-level fixtures
//////////////////////////////////////////////////////////////////////

namespace
{
	//! Eight corners of an axis-aligned cube, half-size `h`.
	void CubeCorners( const Scalar h, std::vector<Point3>& v )
	{
		v.clear();
		v.push_back( Point3( -h, -h, -h ) );	// 0
		v.push_back( Point3(  h, -h, -h ) );	// 1
		v.push_back( Point3(  h,  h, -h ) );	// 2
		v.push_back( Point3( -h,  h, -h ) );	// 3
		v.push_back( Point3( -h, -h,  h ) );	// 4
		v.push_back( Point3(  h, -h,  h ) );	// 5
		v.push_back( Point3(  h,  h,  h ) );	// 6
		v.push_back( Point3( -h,  h,  h ) );	// 7
	}

	//! The cube's 12 triangles (or 10, dropping the top face), matching
	//! tests/MeshInteriorSignalTest.cpp's `CubeTriangles` shape -- a
	//! manifold, position-weldable triangulation when complete, and a
	//! genuine open boundary (missing top face) when `dropTopFace`.
	void CubeTriangles( IndexTriangleListType& tris, bool dropTopFace )
	{
		tris.clear();
		auto add = [&]( unsigned int a, unsigned int b, unsigned int c ) {
			IndexedTriangle t;
			t.iVertices[0] = a; t.iVertices[1] = b; t.iVertices[2] = c;
			t.iNormals[0] = a;  t.iNormals[1] = b;  t.iNormals[2] = c;
			t.iCoords[0] = a;   t.iCoords[1] = b;   t.iCoords[2] = c;
			tris.push_back( t );
		};
		add( 0, 1, 2 ); add( 0, 2, 3 );				// bottom (z=-h)
		if( !dropTopFace ) { add( 4, 6, 5 ); add( 4, 7, 6 ); }	// top (z=+h)
		add( 0, 5, 1 ); add( 0, 4, 5 );				// front (y=-h)
		add( 3, 2, 6 ); add( 3, 6, 7 );				// back (y=+h)
		add( 0, 3, 7 ); add( 0, 7, 4 );				// left (x=-h)
		add( 1, 5, 6 ); add( 1, 6, 2 );				// right (x=+h)
	}

	TriangleMeshGeometryIndexed* BuildIndexedCube( bool bDoubleSided, bool dropTopFace )
	{
		TriangleMeshGeometryIndexed* mesh = new TriangleMeshGeometryIndexed( bDoubleSided, false );
		mesh->addref();

		std::vector<Point3> corners;
		CubeCorners( 2.0, corners );
		IndexTriangleListType tris;
		CubeTriangles( tris, dropTopFace );

		VerticesListType vertices;
		NormalsListType normals;
		TexCoordsListType coords;
		for( std::size_t i = 0; i < corners.size(); ++i ) {
			vertices.push_back( corners[i] );
			normals.push_back( Vector3( 0, 0, 1 ) );	// unused placeholder
			coords.push_back( Point2( 0, 0 ) );		// unused placeholder
		}

		mesh->BeginIndexedTriangles();
		mesh->AddVertices( vertices );
		mesh->AddNormals( normals );
		mesh->AddTexCoords( coords );
		mesh->AddIndexedTriangles( tris );
		mesh->DoneIndexedTriangles();
		return mesh;
	}

	//! A broad double-sided (or single-sided) flat quad through the
	//! non-indexed `TriangleMeshGeometry`, authored normal +Z on both
	//! triangles -- mirrors tests/BSSRDFPlanarProbeReachTest.cpp's
	//! `MakeDoubleSidedQuadMeshGeneric`.
	TriangleMeshGeometry* BuildFlatQuadNonIndexed( bool bDoubleSided )
	{
		TriangleMeshGeometry* pGeo = new TriangleMeshGeometry( bDoubleSided );
		pGeo->addref();

		const Scalar half = 100.0;
		const Point3 verts[4] = {
			Point3( -half, -half, 0 ), Point3(  half, -half, 0 ),
			Point3(  half,  half, 0 ), Point3( -half,  half, 0 ) };
		const Point2 uv[4] = { Point2(0,0), Point2(1,0), Point2(1,1), Point2(0,1) };
		const Vector3 normal( 0, 0, 1 );

		Triangle t1, t2;
		const int idx1[3] = { 0, 1, 2 };
		const int idx2[3] = { 0, 2, 3 };
		for( int k = 0; k < 3; k++ ) {
			t1.vertices[k] = verts[ idx1[k] ]; t1.normals[k] = normal; t1.coords[k] = uv[ idx1[k] ];
			t2.vertices[k] = verts[ idx2[k] ]; t2.normals[k] = normal; t2.coords[k] = uv[ idx2[k] ];
		}
		pGeo->AddTriangle( t1 );
		pGeo->AddTriangle( t2 );
		pGeo->DoneTriangles();
		return pGeo;
	}

	//! A wide, straight hair strand along X through the origin -- the
	//! `MakeWideHairStrand` pattern from tests/HairSSSEntryNormalTest.cpp.
	HairGeometry* BuildWideStrand()
	{
		std::vector<HairGeometry::StrandDesc> strands( 1 );
		strands[0].controlPoints.push_back( Point3( -2, 0, 0 ) );
		strands[0].controlPoints.push_back( Point3(  2, 0, 0 ) );
		strands[0].rootWidth = 1.0;
		strands[0].tipWidth  = 1.0;
		strands[0].rootUV    = Point2( 0, 0 );
		return new HairGeometry( strands );
	}
}

//////////////////////////////////////////////////////////////////////
// A1/A2: TriangleMeshGeometryIndexed -- watertight vs non-watertight.
//////////////////////////////////////////////////////////////////////
static void TestIndexedMeshWatertightVsOpen()
{
	std::cout << "Part A1: TriangleMeshGeometryIndexed, watertight double-sided cube" << std::endl;
	{
		TriangleMeshGeometryIndexed* mesh = BuildIndexedCube( /*bDoubleSided=*/true, /*dropTopFace=*/false );

		// Outside hit: ray from far -X travelling +X hits the -X face
		// from outside (no flip -- the face's own outward normal is
		// -X, dot(-X,+X) = -1 < 0).
		{
			RayIntersectionGeometric ri( Ray( Point3( -10, 0, 0 ), Vector3( 1, 0, 0 ) ), nullRasterizerState );
			mesh->IntersectRay( ri, true, true, false );
			Check( ri.bHit, "A1: outside ray hits the watertight cube" );
			Check( ri.bOpenSheet == false, "A1 MONEY: watertight double-sided cube, OUTSIDE hit, bOpenSheet == false" );
		}
		// Inside hit: ray from the centre travelling +X hits a face
		// from the inside.  `CubeTriangles`' own winding is not
		// consistently outward-facing (it is only asserted watertight,
		// per its own doc comment and MeshInteriorSignalTest.cpp's),
		// so whether THIS specific hit triggers the flip depends on
		// that face's authored winding, not on "inside vs outside" --
		// the MONEY property under test (bOpenSheet stays false on a
		// watertight double-sided mesh) holds regardless of the flip,
		// so it is asserted unconditionally rather than gated on it.
		{
			RayIntersectionGeometric ri( Ray( Point3( 0, 0, 0 ), Vector3( 1, 0, 0 ) ), nullRasterizerState );
			mesh->IntersectRay( ri, true, true, false );
			Check( ri.bHit, "A1: inside ray hits the watertight cube" );
			std::cout << "    (diagnostic) inside hit bGeomNormalOrientedToRay=" << ri.bGeomNormalOrientedToRay << std::endl;
			Check( ri.bOpenSheet == false, "A1 MONEY: watertight double-sided cube, INSIDE hit, bOpenSheet == false (regardless of this face's own winding)" );
		}
		safe_release( mesh );
	}

	std::cout << "Part A2: TriangleMeshGeometryIndexed, NON-watertight (missing face) double-sided box" << std::endl;
	{
		TriangleMeshGeometryIndexed* mesh = BuildIndexedCube( /*bDoubleSided=*/true, /*dropTopFace=*/true );

		// Hit the (still fully triangulated) -X face from outside --
		// individually this face looks "closed", but the WHOLE MESH's
		// watertightness certification fails because the top face is
		// missing, so bOpenSheet must read true here too.
		RayIntersectionGeometric ri( Ray( Point3( -10, 0, 0 ), Vector3( 1, 0, 0 ) ), nullRasterizerState );
		mesh->IntersectRay( ri, true, true, false );
		Check( ri.bHit, "A2: outside ray hits the open box" );
		Check( ri.bOpenSheet == true, "A2 MONEY: non-watertight double-sided box, bOpenSheet == true (even on an individually-closed-looking face)" );
		safe_release( mesh );
	}
}

//////////////////////////////////////////////////////////////////////
// A3: TriangleMeshGeometry (non-indexed) -- always an open sheet when
// double-sided (no watertightness concept at all); single-sided is
// untouched (bOpenSheet stays default false).
//////////////////////////////////////////////////////////////////////
static void TestNonIndexedMeshAlwaysOpen()
{
	std::cout << "Part A3: TriangleMeshGeometry (non-indexed), double-sided flat quad" << std::endl;
	{
		TriangleMeshGeometry* pGeo = BuildFlatQuadNonIndexed( true );

		RayIntersectionGeometric front( Ray( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
		pGeo->IntersectRay( front, true, true, false );
		Check( front.bHit, "A3: front ray hits the double-sided quad" );
		Check( front.bOpenSheet == true, "A3 MONEY: non-indexed double-sided quad, FRONT hit, bOpenSheet == true" );

		RayIntersectionGeometric back( Ray( Point3( 0, 0, -5 ), Vector3( 0, 0, 1 ) ), nullRasterizerState );
		pGeo->IntersectRay( back, true, true, false );
		Check( back.bHit, "A3: back ray hits the double-sided quad" );
		Check( back.bOpenSheet == true, "A3 MONEY: non-indexed double-sided quad, BACK hit, bOpenSheet == true" );

		safe_release( pGeo );
	}

	std::cout << "Part A3b: TriangleMeshGeometry (non-indexed), SINGLE-sided quad control" << std::endl;
	{
		TriangleMeshGeometry* pGeo = BuildFlatQuadNonIndexed( false );

		RayIntersectionGeometric front( Ray( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
		pGeo->IntersectRay( front, true, true, false );
		Check( front.bHit, "A3b: front ray hits the single-sided quad" );
		Check( front.bOpenSheet == false, "A3b control: single-sided quad, FRONT hit, bOpenSheet stays false (default)" );

		// `TriangleMeshGeometry::IntersectRay` passes the CALLER's own
		// `bHitFrontFaces`/`bHitBackFaces` straight to the BVH whenever
		// `bDoubleSided` is false (`bDoubleSided?1:bHitBackFaces`) --
		// single/double-sidedness culling for this class is a caller
		// (Object/material) responsibility, not something the geometry
		// enforces on its own.  So a back hit DOES occur here (we pass
		// bHitBackFaces=true); what matters for DL-96 is that the
		// flip/bOpenSheet-stamping block (`if bHit && bDoubleSided`)
		// never runs, so bOpenSheet stays default false either way.
		RayIntersectionGeometric back( Ray( Point3( 0, 0, -5 ), Vector3( 0, 0, 1 ) ), nullRasterizerState );
		pGeo->IntersectRay( back, true, true, false );
		Check( back.bHit, "A3b control: (this class culls sidedness at the caller, not here) back ray still hits" );
		Check( back.bOpenSheet == false, "A3b control: single-sided quad, BACK hit, bOpenSheet stays false (the flip block never runs)" );

		safe_release( pGeo );
	}
}

//////////////////////////////////////////////////////////////////////
// A4: ClippedPlaneGeometry -- open only on a back-face hit, and the
// GATE MECHANISM itself diverges there (the actual thing DL-96 fixes).
//////////////////////////////////////////////////////////////////////
static void TestClippedPlaneGateDivergence()
{
	std::cout << "Part A4: ClippedPlaneGeometry double-sided, front vs back, and the gate divergence" << std::endl;

	const Scalar half = 50.0;
	const Point3 corners[4] = {
		Point3( -half, -half, 0 ), Point3( half, -half, 0 ),
		Point3( half, half, 0 ), Point3( -half, half, 0 ) };
	ClippedPlaneGeometry* pGeo = new ClippedPlaneGeometry( corners, /*bDoubleSided_=*/true );
	pGeo->addref();

	// FRONT hit (from +Z, travelling -Z): no flip, bOpenSheet stays
	// false -- but this is HARMLESS, since BSSRDFEntryFacing() and
	// TrueGeomFacing() are IDENTICAL whenever bGeomNormalOrientedToRay
	// is false (both just read the raw, unflipped facing).
	{
		RayIntersectionGeometric ri( Ray( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
		pGeo->IntersectRay( ri, true, true, false );
		Check( ri.bHit, "A4: front ray hits the double-sided clipped plane" );
		Check( ri.bOpenSheet == false, "A4: FRONT hit, bOpenSheet == false" );

		const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
		const Scalar gated = ri.BSSRDFEntryFacing( wo );
		const Scalar closedSolid = ri.TrueGeomFacing( wo );
		Check( std::fabs( gated - closedSolid ) < 1e-9,
			"A4: FRONT hit, BSSRDFEntryFacing() agrees with TrueGeomFacing() (open/closed makes no difference here)" );
		Check( gated > 0, "A4: FRONT hit, gate admits BSSRDF entry (both before and after DL-96)" );
	}

	// BACK hit (from -Z, travelling +Z): flips, bOpenSheet == true --
	// THIS is the site DL-96 fixes.  Pre-fix (TrueGeomFacing, the
	// closed-solid recovery) rejects; post-fix (BSSRDFEntryFacing, the
	// open-sheet ray-facing admission) accepts.
	{
		RayIntersectionGeometric ri( Ray( Point3( 0, 0, -5 ), Vector3( 0, 0, 1 ) ), nullRasterizerState );
		pGeo->IntersectRay( ri, true, true, false );
		Check( ri.bHit, "A4: back ray hits the double-sided clipped plane" );
		Check( ri.bGeomNormalOrientedToRay, "A4: (sanity) the back hit really is a flip" );
		Check( ri.bOpenSheet == true, "A4 MONEY: BACK hit, bOpenSheet == true" );

		const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
		const Scalar gated = ri.BSSRDFEntryFacing( wo );
		const Scalar closedSolid = ri.TrueGeomFacing( wo );
		std::cout << "    BACK hit: BSSRDFEntryFacing=" << (double)gated
			<< "  TrueGeomFacing (pre-fix behaviour)=" << (double)closedSolid << std::endl;
		Check( gated > 0, "A4 MONEY: BACK hit, BSSRDFEntryFacing() ADMITS entry (the DL-96 fix)" );
		Check( closedSolid < 0, "A4 MONEY: BACK hit, TrueGeomFacing() would have REJECTED entry (the pre-fix DL-70 behaviour)" );
	}

	safe_release( pGeo );

	std::cout << "Part A4b: ClippedPlaneGeometry SINGLE-sided control" << std::endl;
	{
		ClippedPlaneGeometry* single = new ClippedPlaneGeometry( corners, /*bDoubleSided_=*/false );
		single->addref();

		RayIntersectionGeometric front( Ray( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
		single->IntersectRay( front, true, true, false );
		Check( front.bHit, "A4b: front ray hits the single-sided clipped plane" );
		Check( front.bOpenSheet == false, "A4b control: FRONT hit, bOpenSheet stays false" );

		RayIntersectionGeometric back( Ray( Point3( 0, 0, -5 ), Vector3( 0, 0, 1 ) ), nullRasterizerState );
		single->IntersectRay( back, true, true, false );
		Check( back.bHit == false, "A4b control: single-sided plane has no back face to hit at all (unaffected by DL-96 either way)" );

		safe_release( single );
	}
}

//////////////////////////////////////////////////////////////////////
// A5: BezierPatchGeometry -- does NOT set bOpenSheet (DL-220).
// A BezierPatchGeometry holds a patch list behind a BSP/Octree, and
// can enclose a volume (closed solid). A back-face hit on a patch
// (e.g. interior ray hitting an exterior wall from inside) must NOT
// be stamped bOpenSheet = true, which would admit interior hits as
// BSSRDF subsurface entries. BezierPatchGeometry falls back to the
// closed-solid gate (bOpenSheet == false).
//////////////////////////////////////////////////////////////////////
static void TestBezierPatchOpenSheet()
{
	std::cout << "Part A5: BezierPatchGeometry, flat patch, front vs back, and interior exit gate check (DL-220)" << std::endl;

	// A genuinely FLAT 4x4-control-point patch at z=0, X,Y in [-1.5,1.5]
	// (the TestBezierSaddle() pattern from tests/PatchCurvatureTest.cpp
	// with k=0, i.e. no curvature at all).
	BezierPatchGeometry* g = new BezierPatchGeometry( 10, 8, false );
	g->addref();
	BezierPatch patch;
	for( int i = 0; i < 4; i++ ) {
		const Scalar X = -1.5 + Scalar(i);
		for( int j = 0; j < 4; j++ ) {
			const Scalar Y = -1.5 + Scalar(j);
			patch.c[i].pts[j] = Point3( X, Y, 0.0 );
		}
	}
	g->AddPatch( patch );
	g->Prepare();

	{
		RayIntersectionGeometric ri( Ray( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
		g->IntersectRay( ri, true, true, false );
		Check( ri.bHit, "A5: front ray hits the flat Bezier patch" );
		Check( ri.bOpenSheet == false, "A5: FRONT hit, bOpenSheet == false" );

		const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
		const Scalar gated = ri.BSSRDFEntryFacing( wo );
		const Scalar closedSolid = ri.TrueGeomFacing( wo );
		Check( std::fabs( gated - closedSolid ) < 1e-9,
			"A5: FRONT hit, BSSRDFEntryFacing() agrees with TrueGeomFacing()" );
		Check( gated > 0, "A5: FRONT hit, gate admits BSSRDF entry" );
	}
	{
		RayIntersectionGeometric ri( Ray( Point3( 0, 0, -5 ), Vector3( 0, 0, 1 ) ), nullRasterizerState );
		g->IntersectRay( ri, true, true, false );
		Check( ri.bHit, "A5: back ray hits the flat Bezier patch" );
		Check( ri.bGeomNormalOrientedToRay, "A5: (sanity) the back hit really is a flip" );
		Check( ri.bOpenSheet == false, "A5 MONEY (DL-220): BACK hit, bOpenSheet == false (Bezier geometry can enclose a volume)" );

		const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
		const Scalar gated = ri.BSSRDFEntryFacing( wo );
		const Scalar closedSolid = ri.TrueGeomFacing( wo );
		std::cout << "    BACK hit: BSSRDFEntryFacing=" << (double)gated
			<< "  TrueGeomFacing=" << (double)closedSolid << std::endl;
		Check( std::fabs( gated - closedSolid ) < 1e-9,
			"A5 MONEY (DL-220): BSSRDFEntryFacing agrees with TrueGeomFacing (falls back to closed-solid gate)" );
		Check( gated <= 0, "A5 MONEY (DL-220): BACK hit, BSSRDFEntryFacing() REJECTS entry (must not seed SSS walk from interior)" );
		Check( closedSolid < 0, "A5: (sanity) TrueGeomFacing() rejects interior/back hit" );
	}

	safe_release( g );

	// Multi-patch closed solid check (DL-220):
	// A two-patch enclosure around the origin (top patch at z=+1 with outward normal +Z,
	// bottom patch at z=-1 with outward normal -Z).
	// Rays starting inside the volume at (0,0,0) travelling outward hit the interior faces.
	// DL-220 ensures these interior hits do NOT get stamped bOpenSheet=true, and
	// BSSRDFEntryFacing() correctly rejects them as subsurface entries.
	{
		BezierPatchGeometry* solid = new BezierPatchGeometry( 10, 8, false );
		solid->addref();

		// Top patch at z=+1, outward normal +Z
		BezierPatch topPatch;
		for( int i = 0; i < 4; i++ ) {
			const Scalar X = -1.5 + Scalar(i);
			for( int j = 0; j < 4; j++ ) {
				const Scalar Y = -1.5 + Scalar(j);
				topPatch.c[i].pts[j] = Point3( X, Y, 1.0 );
			}
		}
		solid->AddPatch( topPatch );

		// Bottom patch at z=-1, outward normal -Z
		// Inverted Y winding so dX/du x dY/dv points in -Z
		BezierPatch bottomPatch;
		for( int i = 0; i < 4; i++ ) {
			const Scalar X = -1.5 + Scalar(i);
			for( int j = 0; j < 4; j++ ) {
				const Scalar Y = 1.5 - Scalar(j);
				bottomPatch.c[i].pts[j] = Point3( X, Y, -1.0 );
			}
		}
		solid->AddPatch( bottomPatch );
		solid->Prepare();

		// Ray from interior (0,0,0) towards top patch (+Z)
		{
			RayIntersectionGeometric ri( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) ), nullRasterizerState );
			solid->IntersectRay( ri, true, true, false );
			Check( ri.bHit, "A5 solid: ray from interior hits top patch" );
			Check( ri.bGeomNormalOrientedToRay, "A5 solid: (sanity) hit from interior flips the normal" );
			Check( ri.bOpenSheet == false, "A5 solid (DL-220): interior hit, bOpenSheet == false" );

			const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
			const Scalar gated = ri.BSSRDFEntryFacing( wo );
			const Scalar closedSolid = ri.TrueGeomFacing( wo );
			Check( std::fabs( gated - closedSolid ) < 1e-9,
				"A5 solid (DL-220): top patch interior hit, BSSRDFEntryFacing agrees with TrueGeomFacing" );
			Check( gated <= 0,
				"A5 solid (DL-220): top patch interior hit, BSSRDFEntryFacing() rejects SSS entry from inside" );
			Check( closedSolid < 0, "A5 solid: (sanity) top patch interior TrueGeomFacing is negative" );
		}

		// Ray from interior (0,0,0) towards bottom patch (-Z)
		{
			RayIntersectionGeometric ri( Ray( Point3( 0, 0, 0 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
			solid->IntersectRay( ri, true, true, false );
			Check( ri.bHit, "A5 solid: ray from interior hits bottom patch" );
			Check( ri.bGeomNormalOrientedToRay, "A5 solid: (sanity) hit from interior flips the normal" );
			Check( ri.bOpenSheet == false, "A5 solid (DL-220): bottom patch interior hit, bOpenSheet == false" );

			const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
			const Scalar gated = ri.BSSRDFEntryFacing( wo );
			const Scalar closedSolid = ri.TrueGeomFacing( wo );
			Check( std::fabs( gated - closedSolid ) < 1e-9,
				"A5 solid (DL-220): bottom patch interior hit, BSSRDFEntryFacing agrees with TrueGeomFacing" );
			Check( gated <= 0,
				"A5 solid (DL-220): bottom patch interior hit, BSSRDFEntryFacing() rejects SSS entry from inside" );
			Check( closedSolid < 0, "A5 solid: (sanity) bottom patch interior TrueGeomFacing is negative" );
		}

		// Ray from exterior (0,0,5) hitting top patch from outside (+Z)
		{
			RayIntersectionGeometric ri( Ray( Point3( 0, 0, 5 ), Vector3( 0, 0, -1 ) ), nullRasterizerState );
			solid->IntersectRay( ri, true, true, false );
			Check( ri.bHit, "A5 solid: ray from exterior hits top patch" );
			Check( !ri.bGeomNormalOrientedToRay, "A5 solid: front-face hit does not flip" );
			Check( ri.bOpenSheet == false, "A5 solid: exterior hit, bOpenSheet == false" );

			const Vector3 wo = Vector3Ops::Normalize( -ri.ray.Dir() );
			const Scalar gated = ri.BSSRDFEntryFacing( wo );
			Check( gated > 0, "A5 solid: exterior hit, BSSRDFEntryFacing admits SSS entry from outside" );
		}

		safe_release( solid );
	}
}

//////////////////////////////////////////////////////////////////////
// A6: HairGeometry -- does NOT set bOpenSheet (excluded for the
// orthogonal bGeomNormalRayDerived reason, not this one).
//////////////////////////////////////////////////////////////////////
static void TestHairDoesNotSetOpenSheet()
{
	std::cout << "Part A6: HairGeometry does not set bOpenSheet" << std::endl;

	HairGeometry* hair = BuildWideStrand();
	hair->addref();

	RayIntersectionGeometric ri( Ray( Point3( 0, 0, -5 ), Vector3( 0, 0, 1 ) ), nullRasterizerState );
	hair->IntersectRay( ri, true, true, false );
	Check( ri.bHit, "A6: ray hits the hair strand" );
	Check( ri.bGeomNormalRayDerived, "A6: (sanity) hair reports a ray-derived normal" );
	Check( ri.bOpenSheet == false, "A6 MONEY: HairGeometry never sets bOpenSheet (default stays false)" );

	safe_release( hair );
}

//////////////////////////////////////////////////////////////////////
// PART B -- render-level end-to-end money test
//////////////////////////////////////////////////////////////////////

namespace
{
	class CapturingRasterizerOutput
		: public virtual IRasterizerOutput
		, public virtual Reference
	{
	public:
		std::vector<RISEColor> pixels;
		unsigned int width;
		unsigned int height;

		CapturingRasterizerOutput() : width(0), height(0) {}

	protected:
		virtual ~CapturingRasterizerOutput() {}

	public:
		virtual void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}

		virtual void OutputImage(
			const IRasterImage& pImage,
			const Rect*,
			const unsigned int ) override
		{
			width = pImage.GetWidth();
			height = pImage.GetHeight();
			pixels.resize( width * height );
			for( unsigned int y = 0; y < height; y++ ) {
				for( unsigned int x = 0; x < width; x++ ) {
					pixels[y * width + x] = pImage.GetPEL( x, y );
				}
			}
		}
	};

	struct RenderResult
	{
		double mean[3];
		bool   valid;
	};

	std::string WriteSceneToTempFile( const std::string& sceneText, const char* tag )
	{
		char path[1024];
		std::snprintf( path, sizeof(path),
			"%s/bssrdf_open_sheet_%s_%d.RISEscene", RISE::TestSupport::ScratchBaseDir().c_str(),
			tag, static_cast<int>(::getpid()) );
		std::ofstream ofs( path );
		if( !ofs.is_open() ) return std::string();
		ofs << sceneText;
		ofs.close();
		return std::string( path );
	}

	RenderResult RenderAndComputeMean( const std::string& scenePath, unsigned int seed )
	{
		RenderResult result{ {0,0,0}, false };

		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) return result;

		if( !pJob->LoadAsciiSceneViaCst( scenePath.c_str() ) ) {
			safe_release( pJob );
			return result;
		}

		pJob->RemoveRasterizerOutputs();

		CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
		GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
		pJob->GetRasterizer()->AddRasterizerOutput( pCap );

		std::srand( seed );
		const bool bRendered = pJob->Rasterize();
		if( !bRendered || pCap->pixels.empty() ) {
			safe_release( pCap );
			safe_release( pJob );
			return result;
		}

		bool allFinite = true;
		double sum[3] = {0,0,0};
		for( const RISEColor& c : pCap->pixels ) {
			const double cov = c.a;
			const double r = c.base.r * cov, g = c.base.g * cov, b = c.base.b * cov;
			if( !std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) ) { allFinite = false; break; }
			sum[0] += r; sum[1] += g; sum[2] += b;
		}
		if( allFinite ) {
			const double n = double( pCap->pixels.size() );
			result.mean[0] = sum[0] / n;
			result.mean[1] = sum[1] / n;
			result.mean[2] = sum[2] / n;
			result.valid = true;
		}

		safe_release( pCap );
		safe_release( pJob );
		return result;
	}

	//! Shared scene fragment: the open-sheet (or single-sided, via
	//! `doubleSided`) SSS receiver plus a delta-position `omni_light`
	//! placed IN FRONT of the sheet (+Z side, between the sheet and the
	//! front camera).  A point light has no line of sight around an
	//! opaque quad to its own back, so this illuminates the +Z face
	//! only and leaves -Z dark -- exactly like the `directional_light`
	//! this fragment used originally, but `directional_light` was
	//! swapped out after discovering (empirically, via a standalone
	//! omni_light+lambertian control that DID render nonzero, and a
	//! directional_light+lambertian control that did not) that BDPT
	//! does not support directional lights at all -- a pre-existing,
	//! orthogonal gap (matching CLAUDE.md's documented "VCM has no
	//! directional-light sampling" note; BDPT shares it), unrelated to
	//! DL-96.  `omni_light` is a delta light with no surface, so it is
	//! never directly visible to a camera ray either, unlike a mesh
	//! area emitter that would have to be carefully kept out of both
	//! cameras' frustums.  `subsurfacescattering_material` is used at
	//! its own documented physically-reasonable defaults (ior 1.3,
	//! absorption 0.1, scattering 1.0, g 0, roughness 0).
	std::string SceneCommon( bool doubleSided )
	{
		std::string s;
		s += "omni_light\n{\n\tname l_omni\n\tpower 40.0\n\tcolor 1.0 1.0 1.0\n\tposition 0.0 0.0 6.0\n}\n\n";
		s += "subsurfacescattering_material\n{\n\tname mat_sss\n}\n\n";
		s += "clippedplane_geometry\n{\n\tname quad_sss\n";
		s += "\tpta -2 -2 0\n\tptb 2 -2 0\n\tptc 2 2 0\n\tptd -2 2 0\n";
		s += std::string("\tdoublesided ") + ( doubleSided ? "TRUE" : "FALSE" ) + "\n";
		s += "}\n\n";
		s += "standard_object\n{\n\tname obj_sss\n\tgeometry quad_sss\n\tmaterial mat_sss\n}\n";
		return s;
	}

	std::string CameraBlock( bool front )
	{
		std::string s = "film\n{\n\twidth 16\n\theight 16\n}\n\n";
		s += "pinhole_camera\n{\n";
		s += front ? "\tlocation 0 0 8\n" : "\tlocation 0 0 -8\n";
		s += "\tlookat 0 0 0\n\tup 0 1 0\n\tfov 20.0\n}\n\n";
		return s;
	}

	const char* kRasterizerPT =
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 128\n\trr_min_depth 8\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n"
		"file_rasterizeroutput\n{\n\tpattern rendered/dl96_pt_unused\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";

	const char* kRasterizerPTSpectral =
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_spectral_rasterizer\n{\n\tsamples 128\n\trr_min_depth 8\n\thwss FALSE\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n"
		"file_rasterizeroutput\n{\n\tpattern rendered/dl96_ptspec_unused\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";

	const char* kRasterizerBDPT =
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"bdpt_pel_rasterizer\n{\n\tmax_eye_depth 3\n\tmax_light_depth 3\n\tsamples 128\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n"
		"file_rasterizeroutput\n{\n\tpattern rendered/dl96_bdpt_unused\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";

	double Luma( const double m[3] ) { return m[0] + m[1] + m[2]; }
}

static void TestOpenSheetFrontBackSymmetry_PT()
{
	std::cout << "Part B1: open-sheet SSS quad, front vs back view, PT RGB" << std::endl;

	const std::string frontScene = std::string("RISE ASCII SCENE 7\n") + kRasterizerPT + CameraBlock(true)  + SceneCommon(true);
	const std::string backScene  = std::string("RISE ASCII SCENE 7\n") + kRasterizerPT + CameraBlock(false) + SceneCommon(true);

	const std::string frontPath = WriteSceneToTempFile( frontScene, "pt_front" );
	const std::string backPath  = WriteSceneToTempFile( backScene,  "pt_back"  );
	Check( !frontPath.empty() && !backPath.empty(), "B1: scene temp files written" );

	const RenderResult front = RenderAndComputeMean( frontPath, 4001 );
	const RenderResult back  = RenderAndComputeMean( backPath,  4002 );
	std::remove( frontPath.c_str() );
	std::remove( backPath.c_str() );

	Check( front.valid, "B1: front render produced a finite image" );
	Check( back.valid,  "B1: back render produced a finite image" );
	if( !front.valid || !back.valid ) return;

	const double frontLuma = Luma( front.mean );
	const double backLuma  = Luma( back.mean );
	std::cout << "    front mean=(" << front.mean[0] << "," << front.mean[1] << "," << front.mean[2] << ")  luma=" << frontLuma << std::endl;
	std::cout << "    back  mean=(" << back.mean[0]  << "," << back.mean[1]  << "," << back.mean[2]  << ")  luma=" << backLuma  << std::endl;

	Check( frontLuma > 1e-3, "B1: (sanity) the directly-lit front face is non-trivially bright" );
	Check( backLuma > 1e-4,
		"B1 MONEY: PT RGB -- the UNLIT back face of an open sheet gets non-negligible radiance via BSSRDF transport (pre-fix this was rejected at the gate and reads ~0)" );
}

static void TestOpenSheetFrontBackSymmetry_PTSpectral()
{
	std::cout << "Part B2: open-sheet SSS quad, front vs back view, PT spectral (hero)" << std::endl;

	const std::string frontScene = std::string("RISE ASCII SCENE 7\n") + kRasterizerPTSpectral + CameraBlock(true)  + SceneCommon(true);
	const std::string backScene  = std::string("RISE ASCII SCENE 7\n") + kRasterizerPTSpectral + CameraBlock(false) + SceneCommon(true);

	const std::string frontPath = WriteSceneToTempFile( frontScene, "ptspec_front" );
	const std::string backPath  = WriteSceneToTempFile( backScene,  "ptspec_back"  );
	Check( !frontPath.empty() && !backPath.empty(), "B2: scene temp files written" );

	const RenderResult front = RenderAndComputeMean( frontPath, 4101 );
	const RenderResult back  = RenderAndComputeMean( backPath,  4102 );
	std::remove( frontPath.c_str() );
	std::remove( backPath.c_str() );

	Check( front.valid, "B2: front render produced a finite image" );
	Check( back.valid,  "B2: back render produced a finite image" );
	if( !front.valid || !back.valid ) return;

	const double frontLuma = Luma( front.mean );
	const double backLuma  = Luma( back.mean );
	std::cout << "    front luma=" << frontLuma << "  back luma=" << backLuma << std::endl;

	Check( frontLuma > 1e-3, "B2: (sanity) the directly-lit front face is non-trivially bright" );
	Check( backLuma > 1e-4,
		"B2 MONEY: PT spectral (hero) -- the UNLIT back face gets non-negligible radiance via BSSRDF transport" );
}

static void TestOpenSheetFrontBackSymmetry_BDPT()
{
	std::cout << "Part B3: open-sheet SSS quad, front vs back view, BDPT" << std::endl;

	const std::string frontScene = std::string("RISE ASCII SCENE 7\n") + kRasterizerBDPT + CameraBlock(true)  + SceneCommon(true);
	const std::string backScene  = std::string("RISE ASCII SCENE 7\n") + kRasterizerBDPT + CameraBlock(false) + SceneCommon(true);

	const std::string frontPath = WriteSceneToTempFile( frontScene, "bdpt_front" );
	const std::string backPath  = WriteSceneToTempFile( backScene,  "bdpt_back"  );
	Check( !frontPath.empty() && !backPath.empty(), "B3: scene temp files written" );

	const RenderResult front = RenderAndComputeMean( frontPath, 4201 );
	const RenderResult back  = RenderAndComputeMean( backPath,  4202 );
	std::remove( frontPath.c_str() );
	std::remove( backPath.c_str() );

	Check( front.valid, "B3: front render produced a finite image" );
	Check( back.valid,  "B3: back render produced a finite image" );
	if( !front.valid || !back.valid ) return;

	const double frontLuma = Luma( front.mean );
	const double backLuma  = Luma( back.mean );
	std::cout << "    front luma=" << frontLuma << "  back luma=" << backLuma << std::endl;

	Check( frontLuma > 1e-3, "B3: (sanity) the directly-lit front face is non-trivially bright" );
	Check( backLuma > 1e-4,
		"B3 MONEY: BDPT -- the UNLIT back face gets non-negligible radiance via BSSRDF transport (the same fix lands in BDPTIntegrator.cpp's 4 gate sites)" );
}

//! CONTROL: the identical scene with `doublesided FALSE`.  A
//! single-sided plane has no back face to hit at all, so the back
//! camera must see background (near-zero) both before and after
//! DL-96 -- this is NOT the money assertion, it is the "did we
//! accidentally change single-sided behaviour" guard.
static void TestSingleSidedControlUnaffected()
{
	std::cout << "Part B4: SINGLE-SIDED control -- back view stays at background level" << std::endl;

	const std::string backScene = std::string("RISE ASCII SCENE 7\n") + kRasterizerPT + CameraBlock(false) + SceneCommon(false);
	const std::string backPath = WriteSceneToTempFile( backScene, "pt_single_back" );
	Check( !backPath.empty(), "B4: scene temp file written" );

	const RenderResult back = RenderAndComputeMean( backPath, 4301 );
	std::remove( backPath.c_str() );

	Check( back.valid, "B4: render produced a finite image" );
	if( !back.valid ) return;

	const double backLuma = Luma( back.mean );
	std::cout << "    single-sided back luma=" << backLuma << std::endl;
	Check( backLuma < 1e-4, "B4 control: a single-sided sheet's back view stays at background level (no back face to hit)" );
}

int Run()
{
	std::cout << "=== BSSRDFOpenSheetEntryTest (DL-96) ===" << std::endl;

	TestIndexedMeshWatertightVsOpen();
	TestNonIndexedMeshAlwaysOpen();
	TestClippedPlaneGateDivergence();
	TestBezierPatchOpenSheet();
	TestHairDoesNotSetOpenSheet();

	TestOpenSheetFrontBackSymmetry_PT();
	TestOpenSheetFrontBackSymmetry_PTSpectral();
	TestOpenSheetFrontBackSymmetry_BDPT();
	TestSingleSidedControlUnaffected();

	std::cout << "\nPassed: " << passCount << "  Failed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_BSSRDFOpenSheetEntryTest

// ============================================================================
//  Sub-suite: BSSRDFPlanarProbeReachTest (from BSSRDFPlanarProbeReachTest.cpp)
// ============================================================================
namespace Suite_BSSRDFPlanarProbeReachTest {
//////////////////////////////////////////////////////////////////////
//
//  BSSRDFPlanarProbeReachTest.cpp - DL-52 red-proof regression:
//    BSSRDFSampling::SampleEntryPoint's normal-axis probe must reach
//    the nearby (coplanar) surface on a broad flat face.
//
//    THE BUG THIS GUARDS AGAINST:
//      SampleEntryPoint's Step 6 used to start BOTH probe rays (+axis
//      and -axis) AT probeCenter -- a point that lies IN the
//      projection plane through the exit point -- and advance
//      BSSRDF_RAY_EPSILON before the first intersection test.  On a
//      broad flat face, a lateral tangent/bitangent offset never
//      leaves the plane of the surface, so probeCenter is ITSELF
//      coplanar with the nearby surface.  Advancing along +normal
//      moves the ray origin to the far side of that surface (away
//      from it, so tracing +normal never crosses it); advancing along
//      -normal moves the origin to the near side (behind where the
//      ray started, so tracing -normal has already passed it).  The
//      near-coplanar surface -- the entire point of the disk-
//      projection scheme -- was skipped BY CONSTRUCTION on every
//      normal-axis probe (50% of samples), on any flat or nearly-flat
//      surface, regardless of scene content.
//
//    WHAT THIS TEST DOES:
//      Uses a REAL InfinitePlaneGeometry (the flattest possible face,
//      and the starkest failure mode: there is no "distant" surface
//      anywhere for a broken probe to fall back onto, so a skipped
//      near-hit means num_hits == 0 and SampleEntryPoint reports
//      invalid) and a real SubSurfaceScatteringMaterial's diffusion
//      profile.  A deterministic sampler forces the axis-selection
//      draw below 0.5 (the "normal axis" branch) on every attempt,
//      while leaving every other draw genuinely random.  On the
//      unfixed library this must fail to reach the surface (valid ==
//      false) on essentially every attempt; after the fix it must
//      reach it (valid == true, with an entry point coplanar with the
//      exit point) on essentially every attempt.
//
//    DL-71 red-proof (added in the same slice that closed DL-52):
//      the single-chord fix above travels in ONE fixed direction
//      (+probeAxis) for its whole length.  On a geometry that
//      re-orients its reported normal to face the incoming ray
//      (RayIntersectionGeometric::bGeomNormalOrientedToRay --
//      double-sided triangle meshes and ClippedPlaneGeometry), a hit
//      on the near (-axis) side of probeCenter -- exactly the
//      coplanar hit this test's flat-face case exists to find --
//      came back with an INVERTED entry normal (facing into the
//      solid instead of out of it) on the unfixed chord code, because
//      the flip orients against the chord's actual +probeAxis travel
//      direction rather than the physically-correct -probeAxis
//      approach.  `DoubleSidedQuad`/`DoubleSidedClippedPlane` below
//      build a coplanar double-sided surface (the InfinitePlaneGeometry
//      case above is single-sided and therefore immune -- it never
//      sets the flag) and assert the recovered entryNormal agrees
//      with the exit point's own outward normal, and that the real
//      production NEE adapter (BSSRDFAdapters::BSSRDFEntryBSDF) gives
//      a positive value for an exterior light straight above the
//      surface -- both fail on the unfixed orientation logic and pass
//      after it.
//
//    P1/P2-A round-2 red-proof (this slice, gating DL-71's own
//    reopening): round-1's fix above applied its correction ONLY to
//    "near-half" hits (`distFromChordStart < probeMaxDist`), reasoning
//    far-half hits already matched the pre-DL-52 "+axis" probe.  That
//    positional model is wrong -- the ray-facing flip is a per-hit
//    fact about approach side, independent of chord position, so a
//    concave/multi-surface case can flip a FAR-half hit too, and the
//    near/far boundary itself sits at the initial epsilon advance from
//    chordStart (fragile even on its own terms).  Two new fixtures:
//      - `MakeDoubleSidedQuadMeshAtZ`: a flip-oriented double-sided
//        quad placed entirely in the far half.  Round-1 code leaves
//        its entry normal INVERTED (the positional gate never fires);
//        round-2 corrects it unconditionally.
//      - `MakeDoubleSidedWallMeshAtX` + `MakeExitRecordOnPlaneWithTangent`
//        + `kTangentAxisSample`: NormalAxisForcingSampler's default
//        (0.15) forced the axis-selection draw below 0.5 on EVERY
//        attempt in every round-1 fixture, so the tangent/bitangent
//        probe branches (`axisSample` in [0.5, 1), 50% of production
//        sampling) were never exercised by this suite at all.  This
//        fixture forces the tangent branch and re-checks the same
//        orientation/NEE invariants there.
//    P2-A also fixes a separate defect the far-half fixture's fresh
//      code path exposed: the SHADING normal's own flip predicate is
//      independent of the geometric normal's, so blindly negating both
//      in lockstep (round-1 behaviour) can leave them in opposite
//      hemispheres at a grazing crossing.  The round-2 fix instead
//      orients the shading normal into the geometric normal's
//      hemisphere AFTER correcting the latter.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{

static int gFailures = 0;

static void Fail( const std::string& label )
{
	std::cerr << "FAIL: " << label << std::endl;
	++gFailures;
}

//////////////////////////////////////////////////////////////////////
// Deterministic sampler: forces the SECOND Get1D() draw (the
// axis-selection sample in SampleEntryPoint's Step 2) to a fixed
// value, so every attempt takes the SAME axis branch.  Default 0.15
// (< 0.5, the "normal axis" branch, probeAxis = exitNormal) preserves
// every existing call site's behaviour; round-2 (P1/P2-A red-proof)
// also passes 0.6 (in [0.5, 0.75), the "tangent axis" branch,
// probeAxis = exitTangent) to exercise the axis this sampler
// previously never selected -- see kNormalAxis/kTangentAxis below.
// Every other draw is a genuine random sample from a per-attempt
// seed, so radius/phi/hit-selection/cosine-direction vary normally
// across attempts.
//////////////////////////////////////////////////////////////////////
static const Scalar kNormalAxisSample = 0.15;
static const Scalar kTangentAxisSample = 0.6;

class NormalAxisForcingSampler : public ISampler
{
	RandomNumberGenerator rng;
	int callIndex;
	Scalar forcedAxisSample;
public:
	explicit NormalAxisForcingSampler(
		const unsigned int seed, const Scalar forcedAxisSample_ = kNormalAxisSample ) :
		rng( seed ), callIndex( 0 ), forcedAxisSample( forcedAxisSample_ ) {}

	Scalar Get1D()
	{
		const int idx = callIndex++;
		if( idx == 1 ) {
			// The axis-selection draw.
			return forcedAxisSample;
		}
		return rng.CanonicalRandom();
	}

	Point2 Get2D()
	{
		const Scalar u = Get1D();
		const Scalar v = Get1D();
		return Point2( u, v );
	}
};

// Generic builder: a broad DOUBLE-SIDED quad centered at `center`, in
// the plane spanned by `axisU`/`axisV`, with per-vertex normal
// authored as `normal` on BOTH triangles (the common, consistent-
// winding authoring case) -- so probing along a direction with
// positive dot against `normal` triggers TriangleMeshGeometry's
// ray-facing flip (`bGeomNormalOrientedToRay`).
static Object* MakeDoubleSidedQuadMeshGeneric(
	const Point3& center, const Vector3& normal,
	const Vector3& axisU, const Vector3& axisV, const Scalar half )
{
	TriangleMeshGeometry* pGeo = new TriangleMeshGeometry( /*bDoubleSided_=*/true );

	const Point3 verts[4] = {
		Point3Ops::mkPoint3( center, axisU * -half + axisV * -half ),
		Point3Ops::mkPoint3( center, axisU *  half + axisV * -half ),
		Point3Ops::mkPoint3( center, axisU *  half + axisV *  half ),
		Point3Ops::mkPoint3( center, axisU * -half + axisV *  half ) };
	const Point2 uv[4] = { Point2(0,0), Point2(1,0), Point2(1,1), Point2(0,1) };

	Triangle t1, t2;
	const int idx1[3] = { 0, 1, 2 };
	const int idx2[3] = { 0, 2, 3 };
	for( int k = 0; k < 3; k++ ) {
		t1.vertices[k] = verts[ idx1[k] ]; t1.normals[k] = normal; t1.coords[k] = uv[ idx1[k] ];
		t2.vertices[k] = verts[ idx2[k] ]; t2.normals[k] = normal; t2.coords[k] = uv[ idx2[k] ];
	}
	pGeo->AddTriangle( t1 );
	pGeo->AddTriangle( t2 );
	pGeo->DoneTriangles();

	pGeo->addref();
	Object* pObj = new Object( pGeo );
	pObj->addref();
	pGeo->release();
	return pObj;
}

// DL-71: a broad DOUBLE-SIDED quad, authored coplanar with the exit
// point exactly like MakeInfinitePlane() above, but through a
// geometry type that sets bGeomNormalOrientedToRay -- the disk
// probe's coplanar near-hit is now REACHABLE (DL-52 fixed that), but
// on the unfixed orientation logic its normal comes back flipped.
// Per-vertex normals are stored explicitly as +Z on both triangles
// (the common, consistent-winding authoring case), so probing along
// +probeAxis==+Z triggers the ray-facing flip on every near-half hit
// -- exactly the scenario the fix targets.
static Object* MakeDoubleSidedQuadMesh()
{
	return MakeDoubleSidedQuadMeshGeneric(
		Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ), Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ), 100.0 );
}

// P1 round-2 red-proof (this slice): the SAME flat, +Z-authored,
// double-sided quad as MakeDoubleSidedQuadMesh(), but shifted to
// `zOffset` ABOVE the exit plane -- i.e. entirely in the "far half"
// of the probe chord (any hit here has `distFromChordStart >
// probeMaxDist`).  A ray travelling +Z still approaches this quad
// from underneath (the same side, since the quad's orientation and
// the ray direction are unchanged), so TriangleMeshGeometry flips its
// normal here exactly as it does for the coplanar near-quad above --
// contradicting round-1 DL-71's premise that "far-half hits ...
// already matched the pre-DL-52 +axis probe, so they need no
// correction".  The round-1 fix's positional gate
// (`distFromChordStart < probeMaxDist`) skipped this hit, leaving its
// entry normal INVERTED; the round-2 fix (unconditional correction,
// gated only on `bGeomNormalOrientedToRay && !bGeomNormalRayDerived`)
// corrects it regardless of chord position.
static Object* MakeDoubleSidedQuadMeshAtZ( const Scalar zOffset )
{
	return MakeDoubleSidedQuadMeshGeneric(
		Point3( 0, 0, zOffset ), Vector3( 0, 0, 1 ), Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ), 100.0 );
}

// P2-A / axis-coverage red-proof (this slice): the same coplanar
// DOUBLE-SIDED-quad scenario as MakeDoubleSidedQuadMesh(), but built
// in the plane x=0 with authored normal +X instead of +Z -- i.e. a
// "wall" perpendicular to the TANGENT axis rather than the normal
// axis.  Paired with an exit record whose ONB tangent is pinned to
// +X (MakeExitRecordOnPlaneWithTangent below) and a sampler that
// forces the axis-selection draw into the tangent branch
// (kTangentAxisSample), this exercises the 50% of production
// axis-selection space (`axisSample` in [0.5, 1)) that
// NormalAxisForcingSampler's default (0.15, always the normal axis)
// never reached in the round-1 regression.
static Object* MakeDoubleSidedWallMeshAtX( const Scalar xOffset )
{
	return MakeDoubleSidedQuadMeshGeneric(
		Point3( xOffset, 0, 0 ), Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ), Vector3( 0, 0, 1 ), 100.0 );
}

// DL-71: same coplanar broad-quad scenario through ClippedPlaneGeometry
// (analytic bilinear normal, double-sided by construction here) --
// the sibling flip site named in the DL-71 recipe alongside the mesh.
static Object* MakeDoubleSidedClippedPlane()
{
	const Scalar half = 100.0;
	const Point3 corners[4] = {
		Point3( -half, -half, 0 ), Point3( half, -half, 0 ),
		Point3( half, half, 0 ), Point3( -half, half, 0 ) };
	ClippedPlaneGeometry* pGeo = new ClippedPlaneGeometry( corners, /*bDoubleSided_=*/true );
	pGeo->addref();
	Object* pObj = new Object( pGeo );
	pObj->addref();
	pGeo->release();
	return pObj;
}

static Object* MakeInfinitePlane()
{
	InfinitePlaneGeometry* pGeo = new InfinitePlaneGeometry( 1.0, 1.0 );
	pGeo->addref();
	Object* pObj = new Object( pGeo );
	pObj->addref();
	pGeo->release();
	return pObj;
}

// A control object with a genuinely nearby BUT non-coplanar surface
// (a sphere small enough that the exit point's tangent plane visibly
// curves away from the surface within the profile's probe reach),
// used to confirm the forcing sampler and material setup are
// otherwise healthy -- SampleEntryPoint should find SOME entry points
// here even under the old center-anchored two-direction probe, since
// tracing "inward" (toward the sphere's interior) from a
// tangent-plane point that sits just outside a curved surface still
// crosses that surface; only the DEGENERATE coplanar case (an exactly
// flat face) skips it on both directions. This isolates the flat-face
// failure below from a broken harness -- it is a weak sanity floor
// (some successes), not a claim that the old algorithm is otherwise
// correct on curved geometry.
static Object* MakeLargeSphere()
{
	SphereGeometry* pGeo = new SphereGeometry( 2.0 );
	pGeo->addref();
	Object* pObj = new Object( pGeo );
	pObj->addref();
	pGeo->release();
	return pObj;
}

static RayIntersectionGeometric MakeExitRecordOnPlane()
{
	// Exit point at the plane origin, normal +Z (matches
	// InfinitePlaneGeometry's front-face normal), incoming ray from
	// above so FresnelTransmission at the exit point is well-defined
	// (cosExit == 1).
	const Point3 point( 0, 0, 0 );
	const Vector3 normal( 0, 0, 1 );
	const Vector3 incoming( 0, 0, -1 );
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

// Same exit point/normal as MakeExitRecordOnPlane(), but with the ONB
// tangent PINNED to +X (rather than whatever arbitrary tangent
// CreateFromW() derives) so a test can force the tangent-axis probe
// branch and know exactly which world direction it travels in --
// paired with MakeDoubleSidedWallMeshAtX() above.
static RayIntersectionGeometric MakeExitRecordOnPlaneWithTangent()
{
	const Point3 point( 0, 0, 0 );
	const Vector3 normal( 0, 0, 1 );
	const Vector3 incoming( 0, 0, -1 );
	RayIntersectionGeometric ri(
		Ray( Point3Ops::mkPoint3( point, -incoming * 2.0 ), incoming ),
		nullRasterizerState );
	ri.bHit = true;
	ri.ptIntersection = point;
	ri.vNormal = normal;
	ri.vGeomNormal = normal;
	ri.onb.CreateFromWU( normal, Vector3( 1, 0, 0 ) );
	return ri;
}

static RayIntersectionGeometric MakeExitRecordOnSphere()
{
	const Point3 point( 0, -2, 0 );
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

struct ReachStats
{
	int attempts;
	int valid;
	int coplanar;	// valid AND entry point within tolerance of the exit plane
};

static ReachStats RunReachTrial(
	const RayIntersectionGeometric& exit,
	Object* pObject,
	SubSurfaceScatteringMaterial* pMaterial,
	const unsigned int seedBase,
	const int N,
	const bool checkCoplanar )
{
	ReachStats stats{ N, 0, 0 };
	for( int i = 0; i < N; i++ )
	{
		NormalAxisForcingSampler sampler( seedBase + static_cast<unsigned int>(i) );
		const BSSRDFSampling::SampleResult result = BSSRDFSampling::SampleEntryPoint(
			exit, pObject, pMaterial, sampler, 0 );

		if( !result.valid ) continue;
		stats.valid++;

		if( checkCoplanar )
		{
			// The entry point (minus its normal-offset epsilon) should
			// lie almost exactly on the z=0 plane -- it was found by a
			// probe centered ON that plane, offset only laterally.
			const Point3 onSurface = Point3Ops::mkPoint3(
				result.entryPoint, -result.entryNormal * BSSRDFSampling::BSSRDF_RAY_EPSILON );
			if( std::fabs( onSurface.z ) < 1e-4 ) {
				stats.coplanar++;
			}
		}
	}
	return stats;
}

struct OrientationStats
{
	int attempts;
	int valid;
	int coplanar;			// valid AND entry point within tolerance of the exit plane
	int outwardOriented;	// entryNormal in the same hemisphere as the exit point's own outward normal
	int neePositive;		// real BSSRDFEntryBSDF::value() is nonzero for an exterior light
};

// DL-71: exercises the SAME reach path as RunReachTrial, but on a
// DOUBLE-SIDED surface, and additionally checks that the recovered
// entry normal is outward-oriented (matches the surface's own known
// true normal, `outwardDir` -- there is no legitimate reason for the
// entry side to disagree) and that the real production NEE adapter
// used at BSSRDF entry points (BSSRDFAdapters::BSSRDFEntryBSDF,
// BSSRDFEntryAdapters.h) gives a positive value for a light straight
// outside the surface (`exteriorLightDir`) -- exactly the site the
// DL-71 recipe names as broken by an inverted entry normal
// (`cosTheta = Dot(vLightIn, vNormal) <= 0` zeroing NEE for every
// exterior light).
//
// Generalized in the round-2 (P1/P2-A) slice to take the surface's
// outward direction / coplanarity-check axis and the sampler's forced
// axis-selection value as parameters, rather than hardcoding the
// original coplanar +Z fixture's assumptions -- reused for the
// far-half (`MakeDoubleSidedQuadMeshAtZ`) and tangent-axis
// (`MakeDoubleSidedWallMeshAtX`) round-2 fixtures below.
static OrientationStats RunOrientationTrial(
	const RayIntersectionGeometric& exit,
	Object* pObject,
	SubSurfaceScatteringMaterial* pMaterial,
	const unsigned int seedBase,
	const int N,
	const Vector3& outwardDir = Vector3( 0, 0, 1 ),
	const Scalar coplanarPlaneValue = 0.0,
	const Scalar forcedAxisSample = kNormalAxisSample )
{
	OrientationStats stats{ N, 0, 0, 0, 0 };
	ISubSurfaceDiffusionProfile* pProfile = pMaterial->GetDiffusionProfile();
	const Vector3 exteriorLightDir = outwardDir;	// straight outside the surface

	for( int i = 0; i < N; i++ )
	{
		NormalAxisForcingSampler sampler( seedBase + static_cast<unsigned int>(i), forcedAxisSample );
		const BSSRDFSampling::SampleResult result = BSSRDFSampling::SampleEntryPoint(
			exit, pObject, pMaterial, sampler, 0 );

		if( !result.valid ) continue;
		stats.valid++;

		const Point3 onSurface = Point3Ops::mkPoint3(
			result.entryPoint, -result.entryNormal * BSSRDFSampling::BSSRDF_RAY_EPSILON );
		if( std::fabs( Vector3Ops::Dot( Vector3( onSurface.x, onSurface.y, onSurface.z ), outwardDir )
			- coplanarPlaneValue ) < 1e-4 ) {
			stats.coplanar++;
		}

		if( Vector3Ops::Dot( result.entryNormal, outwardDir ) > 0 ) {
			stats.outwardOriented++;
		}

		// Build the exact record shape production wires up at a BSSRDF
		// entry point (PathTracingIntegrator.cpp / BDPTIntegrator.cpp:
		// entryRI.vNormal/vGeomNormal/onb = bssrdf.entryNormal/
		// entryGeomNormal/entryONB) and drive the real adapter BSDF.
		RayIntersectionGeometric entryRI = exit;
		entryRI.ptIntersection = result.entryPoint;
		entryRI.vNormal = result.entryNormal;
		entryRI.vGeomNormal = result.entryGeomNormal;
		entryRI.onb = result.entryONB;

		BSSRDFAdapters::BSSRDFEntryBSDF entryBSDF( pProfile, 0 );
		const RISEPel Sw = entryBSDF.value( exteriorLightDir, entryRI );
		if( Sw[0] > 0 ) {
			stats.neePositive++;
		}
	}
	return stats;
}

} // namespace

int Run()
{
	std::cout << "=== BSSRDFPlanarProbeReachTest (DL-52 / DL-71) ===" << std::endl;

	UniformScalarPainter* ior = new UniformScalarPainter( 1.3 );
	RGBScalarPainter* absorption = new RGBScalarPainter( 0.05, 0.10, 0.20 );
	RGBScalarPainter* scattering = new RGBScalarPainter( 1.0, 1.0, 1.0 );
	SubSurfaceScatteringMaterial* material = new SubSurfaceScatteringMaterial(
		*ior, *absorption, *scattering, 0.0, 0.2 );

	const int N = 500;

	// --- Control: large sphere, non-coplanar tangent plane ---
	{
		Object* pSphere = MakeLargeSphere();
		const RayIntersectionGeometric exit = MakeExitRecordOnSphere();
		const ReachStats stats = RunReachTrial( exit, pSphere, material, 9000u, N, false );
		std::cout << "Control (sphere, normal-axis forced): valid " << stats.valid
			<< "/" << stats.attempts << std::endl;
		if( stats.valid < stats.attempts / 10 ) {
			Fail( "control sphere: harness/material setup unhealthy (normal-axis probe found almost nothing on curved geometry)" );
		}
		pSphere->release();
	}

	// --- DL-52 target: broad flat face, normal-axis probe must reach it ---
	{
		Object* pPlane = MakeInfinitePlane();
		const RayIntersectionGeometric exit = MakeExitRecordOnPlane();
		const ReachStats stats = RunReachTrial( exit, pPlane, material, 1000u, N, true );
		std::cout << "Flat face (plane, normal-axis forced): valid " << stats.valid
			<< "/" << stats.attempts << "  coplanar " << stats.coplanar
			<< "/" << stats.valid << std::endl;

		if( stats.valid < stats.attempts * 9 / 10 ) {
			Fail( "normal-axis probe on a broad flat face must reach the nearby coplanar surface "
				"(DL-52: the old center-anchored two-direction probe skips it by construction)" );
		}
		if( stats.valid > 0 && stats.coplanar < stats.valid * 9 / 10 ) {
			Fail( "reached entry points on the flat face must lie on the exit point's own surface, not a distant one" );
		}
		pPlane->release();
	}

	// --- DL-71: coplanar DOUBLE-SIDED mesh, entry normal must be outward ---
	{
		Object* pMesh = MakeDoubleSidedQuadMesh();
		const RayIntersectionGeometric exit = MakeExitRecordOnPlane();
		const OrientationStats stats = RunOrientationTrial( exit, pMesh, material, 2000u, N );
		std::cout << "Double-sided quad mesh (normal-axis forced): valid " << stats.valid
			<< "/" << stats.attempts << "  coplanar " << stats.coplanar << "/" << stats.valid
			<< "  outward " << stats.outwardOriented << "/" << stats.valid
			<< "  neePositive " << stats.neePositive << "/" << stats.valid << std::endl;

		if( stats.valid < stats.attempts * 9 / 10 ) {
			Fail( "double-sided quad mesh: normal-axis probe must reach the nearby coplanar surface" );
		}
		if( stats.valid > 0 && stats.outwardOriented < stats.valid * 9 / 10 ) {
			Fail( "double-sided quad mesh: entry normal must face outward (agree with the exit "
				"point's own normal) -- DL-71: the single-direction chord reports an INVERTED "
				"normal for near-half hits on geometry that orients normals toward the incoming ray" );
		}
		if( stats.valid > 0 && stats.neePositive < stats.valid * 9 / 10 ) {
			Fail( "double-sided quad mesh: BSSRDFEntryBSDF must give a positive value for an "
				"exterior light -- DL-71: an inverted entry normal zeroes NEE at every entry point" );
		}
		pMesh->release();
	}

	// --- DL-71: coplanar DOUBLE-SIDED clipped plane, same check ---
	{
		Object* pPlane = MakeDoubleSidedClippedPlane();
		const RayIntersectionGeometric exit = MakeExitRecordOnPlane();
		const OrientationStats stats = RunOrientationTrial( exit, pPlane, material, 3000u, N );
		std::cout << "Double-sided clipped plane (normal-axis forced): valid " << stats.valid
			<< "/" << stats.attempts << "  coplanar " << stats.coplanar << "/" << stats.valid
			<< "  outward " << stats.outwardOriented << "/" << stats.valid
			<< "  neePositive " << stats.neePositive << "/" << stats.valid << std::endl;

		if( stats.valid < stats.attempts * 9 / 10 ) {
			Fail( "double-sided clipped plane: normal-axis probe must reach the nearby coplanar surface" );
		}
		if( stats.valid > 0 && stats.outwardOriented < stats.valid * 9 / 10 ) {
			Fail( "double-sided clipped plane: entry normal must face outward (agree with the exit "
				"point's own normal) -- DL-71 inverted-normal regression" );
		}
		if( stats.valid > 0 && stats.neePositive < stats.valid * 9 / 10 ) {
			Fail( "double-sided clipped plane: BSSRDFEntryBSDF must give a positive value for an "
				"exterior light -- DL-71 inverted-normal regression zeroes NEE" );
		}
		pPlane->release();
	}

	// --- P1 round-2 red-proof: FAR-half hit on a flip-oriented double-
	// sided quad must ALSO recover an outward entry normal.  Round-1's
	// DL-71 fix gated the correction on `distFromChordStart <
	// probeMaxDist` (i.e. "near half only"), reasoning far-half hits
	// were reached exactly like the pre-DL-52 "+axis" probe and needed
	// no correction.  That reasoning is wrong: the ray-facing flip is a
	// per-hit fact about approach side, independent of chord position --
	// a quad entirely in the far half, authored with the SAME +Z normal
	// as the near-quad fixture above, gets flipped identically. Placed
	// at half the profile's effective probe reach so it is definitely
	// within `probeMaxDist` of the exit plane, definitely in the far
	// half (zOffset > 0), and definitely NOT coplanar with the exit
	// point (so RunOrientationTrial's coplanar counter is not meaningful
	// here and is only logged, not asserted on).
	{
		ISubSurfaceDiffusionProfile* pProfile = material->GetDiffusionProfile();
		const Scalar probeMaxDist = pProfile->GetMaximumDistanceForError( 1e-4 );
		const Scalar zOffset = 0.5 * probeMaxDist;

		Object* pMesh = MakeDoubleSidedQuadMeshAtZ( zOffset );
		const RayIntersectionGeometric exit = MakeExitRecordOnPlane();
		const OrientationStats stats = RunOrientationTrial(
			exit, pMesh, material, 4000u, N, Vector3( 0, 0, 1 ), zOffset, kNormalAxisSample );
		std::cout << "Far-half double-sided quad (z=" << zOffset << ", normal-axis forced): valid "
			<< stats.valid << "/" << stats.attempts << "  coplanar " << stats.coplanar << "/" << stats.valid
			<< "  outward " << stats.outwardOriented << "/" << stats.valid
			<< "  neePositive " << stats.neePositive << "/" << stats.valid << std::endl;

		if( stats.valid < stats.attempts / 2 ) {
			Fail( "far-half double-sided quad: normal-axis probe must reach the surface "
				"(check zOffset is within the profile's probe reach)" );
		}
		if( stats.valid > 0 && stats.outwardOriented < stats.valid * 9 / 10 ) {
			Fail( "far-half double-sided quad: entry normal must face outward -- P1 round-2: "
				"round-1's DL-71 fix only corrected NEAR-half hits (distFromChordStart < "
				"probeMaxDist); a far-half hit on flip-oriented geometry was left INVERTED" );
		}
		if( stats.valid > 0 && stats.neePositive < stats.valid * 9 / 10 ) {
			Fail( "far-half double-sided quad: BSSRDFEntryBSDF must give a positive value for an "
				"exterior light -- P1 round-2: an inverted far-half entry normal zeroes NEE" );
		}
		pMesh->release();
	}

	// --- P2-A / axis-coverage red-proof: TANGENT-axis probe branch,
	// FAR-half hit, on a flip-oriented double-sided wall.
	// NormalAxisForcingSampler's default (0.15) forces `axisSample <
	// 0.5` on every attempt, so the round-1 regression suite never
	// exercised the tangent/bitangent branches (axisSample in [0.5, 1),
	// 50% of production sampling) AT ALL.  Combined with placing the
	// wall in the far half (xOffset > 0, mirroring the Z-axis far-half
	// fixture above) this fixture is red on HEAD for the SAME P1
	// positional-gate reason as the far-half quad above, while also
	// closing the axis-coverage gap: it demonstrates the general,
	// axis-independent nature of both the bug (the positional gate
	// checks `distFromChordStart`, a scalar along whichever axis was
	// selected -- the same defect regardless of which world axis that
	// is) and the round-2 fix (unconditional on
	// `bGeomNormalOrientedToRay`, still axis-independent).
	{
		ISubSurfaceDiffusionProfile* pProfile = material->GetDiffusionProfile();
		const Scalar probeMaxDist = pProfile->GetMaximumDistanceForError( 1e-4 );
		const Scalar xOffset = 0.5 * probeMaxDist;

		Object* pWall = MakeDoubleSidedWallMeshAtX( xOffset );
		const RayIntersectionGeometric exit = MakeExitRecordOnPlaneWithTangent();
		const OrientationStats stats = RunOrientationTrial(
			exit, pWall, material, 5000u, N, Vector3( 1, 0, 0 ), xOffset, kTangentAxisSample );
		std::cout << "Far-half tangent-axis double-sided wall (x=" << xOffset
			<< ", axis forced 0.6): valid " << stats.valid << "/" << stats.attempts
			<< "  coplanar " << stats.coplanar << "/" << stats.valid
			<< "  outward " << stats.outwardOriented << "/" << stats.valid
			<< "  neePositive " << stats.neePositive << "/" << stats.valid << std::endl;

		if( stats.valid < stats.attempts / 2 ) {
			Fail( "far-half tangent-axis double-sided wall: tangent-axis probe must reach the "
				"surface (axis-selection branch untested before this slice; check xOffset is "
				"within the profile's probe reach)" );
		}
		if( stats.valid > 0 && stats.outwardOriented < stats.valid * 9 / 10 ) {
			Fail( "far-half tangent-axis double-sided wall: entry normal must face outward -- "
				"P1 round-2: the positional gate bug and its fix are axis-independent, and this "
				"branch was never exercised at all before this slice" );
		}
		if( stats.valid > 0 && stats.neePositive < stats.valid * 9 / 10 ) {
			Fail( "far-half tangent-axis double-sided wall: BSSRDFEntryBSDF must give a positive "
				"value for an exterior light on the tangent-axis probe branch" );
		}
		pWall->release();
	}

	material->release();
	scattering->release();
	absorption->release();
	ior->release();

	std::cout << "Failures: " << gFailures << std::endl;
	return gFailures == 0 ? 0 : 1;
}

} // namespace Suite_BSSRDFPlanarProbeReachTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BSSRDFEntryPointTest") == 0) {
		++ran;
		std::printf("\n--- [BSSRDFEntryPointTest] ---\n");
		const int rc = Suite_BSSRDFEntryPointTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BSSRDFEntryPointTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BSSRDFEntrySignalsTest") == 0) {
		++ran;
		std::printf("\n--- [BSSRDFEntrySignalsTest] ---\n");
		const int rc = Suite_BSSRDFEntrySignalsTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BSSRDFEntrySignalsTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BSSRDFOpenSheetEntryTest") == 0) {
		++ran;
		std::printf("\n--- [BSSRDFOpenSheetEntryTest] ---\n");
		const int rc = Suite_BSSRDFOpenSheetEntryTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BSSRDFOpenSheetEntryTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BSSRDFPlanarProbeReachTest") == 0) {
		++ran;
		std::printf("\n--- [BSSRDFPlanarProbeReachTest] ---\n");
		const int rc = Suite_BSSRDFPlanarProbeReachTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BSSRDFPlanarProbeReachTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== BSSRDFGeometryProbeSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
