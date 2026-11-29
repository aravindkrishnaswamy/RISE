//////////////////////////////////////////////////////////////////////
//
//  RayPrimitiveIntersectionTest.cpp
//  Consolidated ray-primitive intersection tests (box geometry, ray-box, ray-triangle).
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <cmath>
#include <vector>
#include "../src/Library/Geometry/BoxGeometry.h"
#include "../src/Library/Geometry/CircularDiskGeometry.h"
#include "../src/Library/Geometry/CylinderGeometry.h"
#include "../src/Library/Geometry/InfinitePlaneGeometry.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Geometry/SDFGeometry.h"
#include "../src/Library/Geometry/TorusGeometry.h"
#include "../src/Library/Geometry/TriangleMeshGeometryIndexed.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Utilities/GeometricUtilities.h"
#include "../src/Library/Intersection/RayPrimitiveIntersections.h"
#include "../src/Library/Utilities/MemoryBuffer.h"
#include "../src/Library/Utilities/Reference.h"


static int gRayPrimAssertFailures = 0;
static void RayPrimTestAssert(bool cond, const char* expr, int line) {
	if (!cond) {
		++gRayPrimAssertFailures;
		std::fprintf(stderr, "FAIL (line %d): %s\n", line, expr);
	}
}
#define TEST_CHECK(cond) RayPrimTestAssert(static_cast<bool>(cond), #cond, __LINE__)


// ============================================================================
//  Sub-suite: BoxGeometryTest (from BoxGeometryTest.cpp)
// ============================================================================
namespace Suite_BoxGeometryTest {
//////////////////////////////////////////////////////////////////////
//
//  BoxGeometryTest.cpp - regression guard for debt 25's root-cause fix
//  (docs/CLOTH_FABRIC_DESIGN.md section 15): `BoxGeometry::IntersectRay`
//  / `IntersectRay_IntersectionOnly` used to report a self-hit root for
//  a ray whose origin was PUBLISHED (Object::IntersectRay backs the hit
//  point off along the ray by SURFACE_INTERSEC_ERROR = 1e-12) on one of
//  the box's own faces -- a tiny, direction-dependent root that
//  straddled NEARZERO and either self-occluded the origin's own face or
//  discarded the box entirely (see `DropSelfHitRoot` in
//  src/Library/Geometry/BoxGeometry.cpp for the full mechanism).
//
//  This file exercises the fixed primitive DIRECTLY (no rasterizer, no
//  scene parse) at exactly the two publish conventions
//  `Object::IntersectRay` uses -- `p = ray.PointAtLength(ri.range -
//  1e-12)` from an entry (outside) hit and from an exit (inside) hit --
//  across a sweep of continuation-ray angles down to grazing incidence,
//  the three front/back-face flag combinations the fix's exit/entry
//  predicate governs ((false,false) rejects regardless), and one
//  coordinate-scale check (~1000) to confirm
//  the self-hit band's per-axis tolerance
//  (`4 * NEARZERO + 64 * DBL_EPSILON * |origin.axis|`) tracks genuine
//  faces at any scale rather than a fixed absolute threshold.
//
//  Style follows tests/ClippedPlaneGeometryTest.cpp: plain asserts,
//  the geometry class constructed directly, `RayIntersectionGeometric(
//  Ray(origin,dir), nullRasterizerState )` for the full-info entry
//  point.
//
//  Author: Claude Sonnet 5
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static bool IsClose( const Scalar a, const Scalar b, const Scalar epsilon = 1e-6 )
{
	return std::fabs(a - b) <= epsilon;
}

static bool IsVectorClose( const Vector3& a, const Vector3& b, const Scalar epsilon = 1e-6 )
{
	return IsClose(a.x, b.x, epsilon) &&
		IsClose(a.y, b.y, epsilon) &&
		IsClose(a.z, b.z, epsilon);
}

static RayIntersectionGeometric MakeIntersection( const Point3& origin, const Vector3& dir )
{
	return RayIntersectionGeometric( Ray(origin, dir), nullRasterizerState );
}

//////////////////////////////////////////////////////////////////////
// 1+2. Origin published from an OUTSIDE (entry) hit on the +Z face:
// p = ray.PointAtLength(ri.range - 1e-12), ~1e-12 outside the box.
//
// A sweep of INGOING continuation-ray angles from p, parameterized by
// cos(theta) = the angle to the +Z face normal, from normal incidence
// (1.0) down to grazing (0.02).  Below tan(theta) = halfWidth/depth =
// 1.4 (scale-invariant: both scale together) the ray's lateral drift
// while crossing the box's thin depth stays under the half-width and
// it exits through the OPPOSITE (-Z) face; above that angle the
// lateral drift exceeds the half-width first and it exits through the
// +X SIDE face instead.  Both are legitimate "the far root survives"
// outcomes for the fix (DropSelfHitRoot swaps in whatever the OTHER
// root is, not specifically the parallel opposite face), so the sweep
// deliberately covers both regimes with independently hand-derived
// expected ranges/normals -- not a call back into the code under test.
//
// Then: an OUTGOING ray from the same p (continuing through the face
// away from the box) must report NO HIT -- nothing remains ahead.
//////////////////////////////////////////////////////////////////////
static void RunFrontFaceIngoingSweep( double scale )
{
	std::cout << "Testing BoxGeometry ingoing/outgoing from a published front-face (outside) origin (scale "
		<< scale << ")..." << std::endl;

	const double W = 2.8 * scale, H = 2.8 * scale, D = 1.0 * scale;
	BoxGeometry* pBox = new BoxGeometry( W, H, D );

	// Oblique camera-like ray from far outside, aimed exactly at the +Z
	// face center so the analytic exit derivation below (which assumes
	// p == (0,0,0.5*scale) to the ~1e-12*scale backoff) holds.
	const Point3 camOrigin( 2.1 * scale, -1.7 * scale, 4.0 * scale );
	const Point3 target( 0.0, 0.0, 0.5 * scale );
	const Vector3 camDir = Vector3Ops::Normalize(
		Vector3( target.x - camOrigin.x, target.y - camOrigin.y, target.z - camOrigin.z ) );
	Ray camRay( camOrigin, camDir );

	RayIntersectionGeometric riCam = MakeIntersection( camOrigin, camDir );
	pBox->IntersectRay( riCam, true, false, false );
	TEST_CHECK( riCam.bHit );
	TEST_CHECK( IsVectorClose( riCam.vNormal, Vector3(0.0, 0.0, 1.0), 1e-9 ) );

	const Point3 p = camRay.PointAtLength( riCam.range - 1e-12 );

	const double halfWidth = 1.4 * scale;
	const double depth = 1.0 * scale;
	const double cosVals[] = { 1.0, 0.9, 0.7, 0.5, 0.3, 0.1, 0.02 };

	for( double cosT : cosVals )
	{
		const double sinT = std::sqrt( std::fmax( 0.0, 1.0 - cosT * cosT ) );

		bool viaOpposite;
		double expectedRange;
		Vector3 expectedNormal;
		if( sinT < 1e-12 ) {
			viaOpposite = true;
			expectedRange = depth / cosT;
			expectedNormal = Vector3( 0.0, 0.0, -1.0 );
		} else {
			const double tZFar  = depth / cosT;
			const double tXSide = halfWidth / sinT;
			viaOpposite = ( tZFar <= tXSide );
			expectedRange = viaOpposite ? tZFar : tXSide;
			expectedNormal = viaOpposite ? Vector3(0.0, 0.0, -1.0) : Vector3(1.0, 0.0, 0.0);
		}

		const Vector3 dir( sinT, 0.0, -cosT );
		const double tol = 1e-6 * expectedRange + 1e-9;

		RayIntersectionGeometric ri = MakeIntersection( p, dir );
		pBox->IntersectRay( ri, true, true, false );
		TEST_CHECK( ri.bHit );
		TEST_CHECK( ri.range >= 1e-6 );	// never the ~1e-12 self-hit root
		TEST_CHECK( IsClose( ri.range, expectedRange, tol ) );
		TEST_CHECK( IsVectorClose( ri.vNormal, expectedNormal, 1e-9 ) );

		const bool hitOnly = pBox->IntersectRay_IntersectionOnly(
			Ray(p, dir), expectedRange * 2.0, true, true );
		TEST_CHECK( hitOnly );
	}

	// OUTGOING: continuing straight away from the box through the same
	// face p sits on -- nothing remains ahead, so this must be NO HIT.
	// (Degenerate-case guard only: p sits OUTSIDE the box here, so both
	// slab roots are already behind the ray and the pre-fix code passes
	// this too.  The pre-fix self-occlusion failure mode is pinned by the
	// INSIDE-published outgoing check in RunBackFaceIngoingOutgoing.)
	{
		const Vector3 outDir( 0.0, 0.0, 1.0 );
		RayIntersectionGeometric ri = MakeIntersection( p, outDir );
		pBox->IntersectRay( ri, true, true, false );
		TEST_CHECK( !ri.bHit );

		const bool hitOnly = pBox->IntersectRay_IntersectionOnly(
			Ray(p, outDir), 1e6 * scale, true, true );
		TEST_CHECK( !hitOnly );
	}

	safe_release( pBox );
	std::cout << "  ...Passed! (scale " << scale << ")" << std::endl;
}

//////////////////////////////////////////////////////////////////////
// 3. Origin published from an INSIDE (exit) hit on the -Z face:
// p2 = ray.PointAtLength(ri.range - 1e-12), which now lies ~1e-12
// INSIDE the box (backing off an exit hit moves toward where the ray
// came from, i.e. further into the box it is leaving).
//
// OUTGOING (continuing the same direction, finishing the exit) must be
// NO HIT.  INGOING (reversing direction, back into the box) must hit
// the OPPOSITE (+Z) face, not a self-hit on the face p2 sits on.
//////////////////////////////////////////////////////////////////////
static void RunBackFaceIngoingOutgoing( double scale )
{
	std::cout << "Testing BoxGeometry ingoing/outgoing from a published back-face (inside) origin (scale "
		<< scale << ")..." << std::endl;

	const double W = 2.8 * scale, H = 2.8 * scale, D = 1.0 * scale;
	BoxGeometry* pBox = new BoxGeometry( W, H, D );

	// From the box center toward the -Z face, with a small lateral
	// component -- small enough that the lateral drift over the box's
	// depth stays well under its half-width, so this genuinely exits
	// through the -Z face and not a side.
	const Point3 insideOrigin( 0.0, 0.0, 0.0 );
	const Vector3 dir2 = Vector3Ops::Normalize( Vector3( 0.05, 0.03, -1.0 ) );
	Ray insideRay( insideOrigin, dir2 );

	RayIntersectionGeometric riInside = MakeIntersection( insideOrigin, dir2 );
	pBox->IntersectRay( riInside, true, true, false );
	TEST_CHECK( riInside.bHit );
	TEST_CHECK( IsVectorClose( riInside.vNormal, Vector3(0.0, 0.0, -1.0), 1e-9 ) );

	const Point3 p2 = insideRay.PointAtLength( riInside.range - 1e-12 );

	// OUTGOING: same direction, finishing the exit -- no hit.
	{
		RayIntersectionGeometric ri = MakeIntersection( p2, dir2 );
		pBox->IntersectRay( ri, true, true, false );
		TEST_CHECK( !ri.bHit );

		const bool hitOnly = pBox->IntersectRay_IntersectionOnly(
			Ray(p2, dir2), 1e6 * scale, true, true );
		TEST_CHECK( !hitOnly );
	}

	// INGOING: reversed direction, back into the box -- must hit the
	// OPPOSITE (+Z) face at depth / cos(angle to the Z axis), computed
	// from the ACTUAL normalized dir2 rather than hard-coded, so the
	// expectation doesn't depend on this file's own rounding of dir2.
	{
		const Vector3 backIn( -dir2.x, -dir2.y, -dir2.z );
		const double cosZ = std::fabs( dir2.z );
		const double expectedRange = ( 1.0 * scale ) / cosZ;
		const double tol = 1e-6 * expectedRange + 1e-9;

		RayIntersectionGeometric ri = MakeIntersection( p2, backIn );
		pBox->IntersectRay( ri, true, true, false );
		TEST_CHECK( ri.bHit );
		TEST_CHECK( ri.range >= 1e-6 );	// never the ~1e-12 self-hit root
		TEST_CHECK( IsClose( ri.range, expectedRange, tol ) );
		TEST_CHECK( IsVectorClose( ri.vNormal, Vector3(0.0, 0.0, 1.0), 1e-9 ) );

		const bool hitOnly = pBox->IntersectRay_IntersectionOnly(
			Ray(p2, backIn), expectedRange * 2.0, true, true );
		TEST_CHECK( hitOnly );
	}

	safe_release( pBox );
	std::cout << "  ...Passed! (scale " << scale << ")" << std::endl;
}

//////////////////////////////////////////////////////////////////////
// 4. Front/back-face flag rules at an on-face (published, outside)
// origin going IN (straight-in direction, the cos(theta)=1.0 case from
// the sweep above):
//   (front=true,  back=false) -> NO HIT.  An on-face origin going in is
//     treated as an EXIT hit (its own-face root was dropped), so
//     front-faces-only correctly rejects it.
//   (front=false, back=true)  -> the far (-Z) face IS hit.  This is the
//     strict-inside early-out the fix replaced: pre-fix, an on-face
//     origin read as "outside" (not strictly `RayBeginsInBox`) and
//     back-faces-only wrongly rejected the far face.
// And a genuinely OUTSIDE origin (the far camera origin) with
// (front=false, back=true) -> NO HIT: nothing to see without first
// crossing (and reporting) the front face.
//////////////////////////////////////////////////////////////////////
static void RunFrontBackFaceFlagRules( double scale )
{
	std::cout << "Testing BoxGeometry front/back-face flag rules (scale " << scale << ")..." << std::endl;

	const double W = 2.8 * scale, H = 2.8 * scale, D = 1.0 * scale;
	BoxGeometry* pBox = new BoxGeometry( W, H, D );

	const Point3 camOrigin( 2.1 * scale, -1.7 * scale, 4.0 * scale );
	const Point3 target( 0.0, 0.0, 0.5 * scale );
	const Vector3 camDir = Vector3Ops::Normalize(
		Vector3( target.x - camOrigin.x, target.y - camOrigin.y, target.z - camOrigin.z ) );
	Ray camRay( camOrigin, camDir );

	RayIntersectionGeometric riCam = MakeIntersection( camOrigin, camDir );
	pBox->IntersectRay( riCam, true, false, false );
	TEST_CHECK( riCam.bHit );
	const Point3 p = camRay.PointAtLength( riCam.range - 1e-12 );

	const Vector3 straightIn( 0.0, 0.0, -1.0 );

	// (front=true, back=false): on-face origin going in -> NO HIT.
	{
		const bool hitOnly = pBox->IntersectRay_IntersectionOnly(
			Ray(p, straightIn), 1e6 * scale, true, false );
		TEST_CHECK( !hitOnly );

		RayIntersectionGeometric ri = MakeIntersection( p, straightIn );
		pBox->IntersectRay( ri, true, false, false );
		TEST_CHECK( !ri.bHit );
	}

	// (front=false, back=true): the far (-Z) face IS hit.
	{
		const bool hitOnly = pBox->IntersectRay_IntersectionOnly(
			Ray(p, straightIn), 1e6 * scale, false, true );
		TEST_CHECK( hitOnly );

		RayIntersectionGeometric ri = MakeIntersection( p, straightIn );
		pBox->IntersectRay( ri, false, true, false );
		TEST_CHECK( ri.bHit );
		TEST_CHECK( IsVectorClose( ri.vNormal, Vector3(0.0, 0.0, -1.0), 1e-9 ) );
	}

	// Genuinely outside origin (the camera origin itself, far from any
	// face) with (front=false, back=true): NO HIT.
	{
		const bool hitOnly = pBox->IntersectRay_IntersectionOnly(
			camRay, 1e6 * scale, false, true );
		TEST_CHECK( !hitOnly );

		RayIntersectionGeometric ri = MakeIntersection( camOrigin, camDir );
		pBox->IntersectRay( ri, false, true, false );
		TEST_CHECK( !ri.bHit );
	}

	safe_release( pBox );
	std::cout << "  ...Passed! (scale " << scale << ")" << std::endl;
}

//////////////////////////////////////////////////////////////////////
// 6. Regression guard: an ORDINARY outside-to-outside ray (no self-hit
// involvement at all) with bComputeExitInfo=TRUE still reports range2 /
// vNormal2 exactly as before the fix -- the fix only changes behavior
// for an on-face origin, never for a clean two-face crossing.
//////////////////////////////////////////////////////////////////////
static void TestExitInfoRegression()
{
	std::cout << "Testing BoxGeometry bComputeExitInfo regression (ordinary outside origin)..." << std::endl;

	BoxGeometry* pBox = new BoxGeometry( 2.8, 2.8, 1.0 );
	const Point3 origin( 0.0, 0.0, 5.0 );
	const Vector3 dir( 0.0, 0.0, -1.0 );

	RayIntersectionGeometric ri = MakeIntersection( origin, dir );
	pBox->IntersectRay( ri, true, true, true );

	TEST_CHECK( ri.bHit );
	TEST_CHECK( IsClose( ri.range, 4.5, 1e-9 ) );
	TEST_CHECK( IsClose( ri.range2, 5.5, 1e-9 ) );
	TEST_CHECK( IsVectorClose( ri.vNormal, Vector3(0.0, 0.0, 1.0), 1e-9 ) );
	TEST_CHECK( IsVectorClose( ri.vNormal2, Vector3(0.0, 0.0, -1.0), 1e-9 ) );

	safe_release( pBox );
	std::cout << "  ...Passed!" << std::endl;
}

//////////////////////////////////////////////////////////////////////
// Standoff re-entry contract (debt-25 review rounds 1-2, P2-1 / P1).
//
// `CSGObject::AdoptCsgExitFacePayloadViaProbe` stands a probe origin a
// small margin PAST an operand's exit face and fires it straight back,
// accepting only a hit within ~2.1 x margin.  That is, by construction,
// an origin close to one of the box's own faces -- exactly what
// `DropSelfHitRoot` exists to suppress -- so the two sides share a
// contract: the box's own-face band is, per axis and in box-local
// units,  eps = 4 * NEARZERO + 64 * DBL_EPSILON * |origin.axis|,  and
// the CSG probe stands off by at least 2 * eps / |cos(exit angle)|
// (mapped through the operand's transform).  This pins the BOX side of
// that contract: a re-entry ray from a standoff of 2 * eps / |cos|
// outside a face must hit THAT face at range ~ standoff, and one from
// 0.5 * eps must NOT (it is inside the band and reads as the origin's
// own face).  The CSG side is pinned end-to-end by
// tests/CsgSurfacePayloadTest.cpp (Tests 4/11/15 go red if its floor
// shrinks below the band, Test 14 if it grows with a transverse
// coordinate), which is why a reduced floor or a coordinate-coupled
// floor cannot land silently.  Also pins the promoted-root publish
// convention (`range2 == 0`, the RaySphereIntersection / CSG
// inside-sentinel) at an on-face ingoing origin.
//////////////////////////////////////////////////////////////////////
static void RunStandoffReentryContract( double scale )
{
	std::cout << "Testing standoff re-entry contract (scale " << scale << ")..." << std::endl;

	BoxGeometry* pBox = new BoxGeometry( 2.8 * scale, 2.8 * scale, 1.0 * scale );
	const Vector3 exitNormal( 0.0, 0.0, -1.0 );   // the -Z face is the exit for a -Z-going ray
	const double kUlpFactor = 64.0 * 2.2204460492503131e-16;

	const Vector3 dirs[2] = {
		Vector3( 0.0, 0.0, -1.0 ),
		Vector3Ops::Normalize( Vector3( 0.0, 0.8, -0.6 ) )   // |cos| = 0.6 against -Z; y travel across the 1.0 depth is 1.33 < 2.8, so the ray still exits through -Z
	};
	for( int k = 0; k < 2; k++ )
	{
		const Vector3& dir = dirs[k];
		// Start the ray so it passes through the box centre (the oblique
		// direction would otherwise miss the box entirely).
		const Point3 origin( 0.0, -dir.y * ( 3.0 * scale / std::fabs( dir.z ) ), 3.0 * scale );
		RayIntersectionGeometric riCam = MakeIntersection( origin, dir );
		pBox->IntersectRay( riCam, true, true, true );
		TEST_CHECK( riCam.bHit );
		TEST_CHECK( IsVectorClose( riCam.vNormal2, exitNormal ) );

		// Object::IntersectRay publishes the exit point FORWARD-biased
		// (range2 + SURFACE_INTERSEC_ERROR); the exit plane is z = -0.5*scale.
		const Point3 ptExit = Ray( origin, dir ).PointAtLength( riCam.range2 + 1e-12 );
		const double eps = 4.0 * NEARZERO + kUlpFactor * std::fabs( ptExit.z );
		const double cosExit = std::fabs( dir.z );
		const Vector3 probeDir( -dir.x, -dir.y, -dir.z );

		// (a) standoff = 2 * eps / |cos|: OUTSIDE the band -> that face.
		{
			const double standoff = 2.0 * eps / cosExit;
			const Point3 probeOrigin( ptExit.x + dir.x * standoff, ptExit.y + dir.y * standoff, ptExit.z + dir.z * standoff );
			RayIntersectionGeometric probe = MakeIntersection( probeOrigin, probeDir );
			pBox->IntersectRay( probe, true, true, false );
			TEST_CHECK( probe.bHit );
			TEST_CHECK( probe.range <= 2.1 * standoff );          // the SAME face, not the far one
			TEST_CHECK( IsVectorClose( probe.vNormal, exitNormal ) );
			const bool hitOnly = pBox->IntersectRay_IntersectionOnly( Ray( probeOrigin, probeDir ), 2.1 * standoff, true, true );
			TEST_CHECK( hitOnly );
		}
		// (b) standoff = 0.5 * eps / |cos|: INSIDE the band -> reads as the
		//     origin's own face, so the re-entry lands on the FAR face.
		{
			const double standoff = 0.5 * eps / cosExit;
			const Point3 probeOrigin( ptExit.x + dir.x * standoff, ptExit.y + dir.y * standoff, ptExit.z + dir.z * standoff );
			RayIntersectionGeometric probe = MakeIntersection( probeOrigin, probeDir );
			pBox->IntersectRay( probe, true, true, false );
			TEST_CHECK( probe.bHit );
			// The opposite (+Z) face: the box's full depth along this
			// direction, 1.0*scale / |cos| (plus the sub-1e-11 standoff).
			TEST_CHECK( IsClose( probe.range, 1.0 * scale / cosExit, 1e-6 * scale ) );
			TEST_CHECK( IsVectorClose( probe.vNormal, Vector3( 0.0, 0.0, 1.0 ) ) );
		}
	}

	// Promoted-root publish convention: an on-face ingoing origin (the
	// PT shadow-ray case) reports the far face as `range` and 0 as
	// `range2`, never the ~1e-12 self-root as a second "exit" behind it.
	{
		const Vector3 dir( 0.0, 0.0, -1.0 );
		const Point3 origin( 0.0, 0.0, 3.0 * scale );
		RayIntersectionGeometric riCam = MakeIntersection( origin, dir );
		pBox->IntersectRay( riCam, true, true, false );
		const Point3 p = Ray( origin, dir ).PointAtLength( riCam.range - 1e-12 );
		RayIntersectionGeometric ri = MakeIntersection( p, dir );
		pBox->IntersectRay( ri, true, true, true );
		TEST_CHECK( ri.bHit );
		TEST_CHECK( IsClose( ri.range, 1.0 * scale, 1e-6 * scale ) );
		TEST_CHECK( ri.range2 == 0.0 );
		TEST_CHECK( IsVectorClose( ri.vNormal, exitNormal ) );
	}

	// Sibling of the above (review round 3, P2-2): a STRICTLY interior
	// origin publishes the same sentinel -- range = the exit face ahead,
	// range2 = 0 -- not the negative entry root behind it (which Object::
	// IntersectRay turned into a positive "exit behind the entry" that
	// CSGObject's interval ordering misread as a phantom interior wall).
	{
		const Vector3 dir( 0.0, 0.0, -1.0 );
		const Point3 inside( 0.1 * scale, 0.05 * scale, 0.0 );
		RayIntersectionGeometric ri = MakeIntersection( inside, dir );
		pBox->IntersectRay( ri, true, true, true );
		TEST_CHECK( ri.bHit );
		TEST_CHECK( IsClose( ri.range, 0.5 * scale, 1e-6 * scale ) );
		TEST_CHECK( ri.range2 == 0.0 );
		TEST_CHECK( IsVectorClose( ri.vNormal, exitNormal ) );
		// vNormal2 keeps naming the entry face BEHIND the origin (the box's
		// interior convention, unchanged); range2 = 0 is the "nothing
		// ahead" signal, so pin the pair rather than leave it implicit.
		TEST_CHECK( IsVectorClose( ri.vNormal2, Vector3( 0.0, 0.0, 1.0 ) ) );
	}

	safe_release( pBox );
	std::cout << "  ...Passed!" << std::endl;
}

//////////////////////////////////////////////////////////////////////
// SelfHitRootFloor contract, per geometry (adversarial review of
// a8bef210).
//
// a8bef210 made every primitive's self-hit gate SCALE-RELATIVE, which
// means a caller that deliberately stands a ray off a surface in order to
// re-hit it can no longer hard-code a constant: the required standoff now
// depends on the geometry, its size, and where on it the point sits.  A
// sphere of radius 4 rejects roots below ~5e-12; a 1000-unit one below
// ~2e-9.  `CSGObject::AdoptCsgExitFacePayloadViaProbe` is that caller, and
// it was standing off by a BOX-derived band -- correct for a box operand,
// short for every other primitive past a few units, at which point the
// probe missed and the composite silently reported the operand's ENTRY
// face payload on its EXIT face (the antipodal point of a carving sphere;
// see CsgSurfacePayloadTest Test 27 for the end-to-end version).
//
// The fix is `IGeometry::SelfHitRootFloor( localOrigin, localDir,
// localNormal )` -- each geometry reports its own gate -- and THIS test
// pins each override against the intersection routine it claims to
// describe, which is the only thing that keeps the two from drifting
// apart again:
//
//   (a) a re-entry ray standing off by 2 x floor MUST hit that same face,
//       at a range within ~2.1 x the standoff (not the far side);
//   (b) one standing off by 0.5 x floor MUST NOT report that face -- it
//       is inside the gate, so the routine drops the root and the ray
//       either reports the far surface or misses entirely.
//
// (b) is the half that matters: it proves the reported floor is not
// wildly over-stated (an over-stated floor would inflate CSG's same-face
// acceptance radius and re-open decoy-payload adoption, the trade
// CsgSurfacePayloadTest Test 15 guards).  Together they bracket the true
// gate within a factor of 4.
//
// Each case is run at unit scale AND at 1000x, because a floor that is
// accidentally absolute rather than scale-relative passes at one and
// fails at the other.  BoxGeometry is included even though its own
// standoff contract is pinned above, so that its `SelfHitRootFloor`
// (which must additionally divide the per-axis band by the incidence
// cosine) is checked against the same routine.
//////////////////////////////////////////////////////////////////////

// MEASURE the routine's real gate and compare the geometry's CLAIM to it.
//
// A fixed 2x-accept / 0.5x-reject bracket is a factor-of-four window, which
// is too loose to catch the mistakes that actually happen here: dropping
// the sphere's `+ radius` term, for instance, under-states its floor by at
// most 2x (a point on a sphere of radius R has |o|_1 in [R, sqrt(3) R], so
// the true and truncated floors are always within a factor of two) and
// would sail through such a bracket.  So instead of asserting AROUND the
// claim, BISECT for the smallest standoff the intersection routine actually
// accepts, and compare the claim to that measurement:
//
//   floor >= sMin   -- never UNDER-states.  This is the property CSGObject's
//                      exit-face probe depends on; violating it is the P1.
//   floor <= 4 sMin -- never wildly OVER-states.  An inflated floor inflates
//                      the probe's same-face acceptance radius and re-opens
//                      decoy-payload adoption (CsgSurfacePayloadTest Test 15's
//                      trade).  Measured maxima across every row below (both
//                      scales): sphere/cylinder/plane/disk/SDF ~1.00x, box
//                      oblique ~1.33x, indexed triangle ~1.91x, torus (the
//                      widest claim in the suite, R=1 r=0.4 oblique) ~2.02x --
//                      every shipped geometry sits in [1.00, 2.02].  4x keeps
//                      the deliberate slack a conservative bound needs (the
//                      mesh / patch classes bound every primitive at once via
//                      the bounding box) while closing most of the headroom
//                      an 8x window left for a second silent doubling on top
//                      of the torus override's own 2x (see TorusGeometry.h
//                      SelfHitRootFloor and CSGObject::
//                      AdoptCsgExitFacePayloadViaProbe's additional 2x --
//                      together already ~4x the bisected gate before this
//                      test's bracket is considered).
//
// `Accept(s)` is the probe the production caller performs: stand off `s`
// past the face along the original ray direction, fire back, and require a
// hit at range <= 2.1 s -- i.e. THIS face, not the far side (a rejected root
// makes the ray report the far surface, or nothing at all on an open one).
static bool AcceptsStandoff(
	const IGeometry* pGeom,
	const Point3& ptFace,
	const Vector3& exitDir,
	double standoff )
{
	const Vector3 probeDir( -exitDir.x, -exitDir.y, -exitDir.z );
	const Point3 o( ptFace.x + exitDir.x * standoff,
	                ptFace.y + exitDir.y * standoff,
	                ptFace.z + exitDir.z * standoff );
	RayIntersectionGeometric ri = MakeIntersection( o, probeDir );
	pGeom->IntersectRay( ri, true, true, false );
	return ri.bHit && ri.range <= 2.1 * standoff;
}

// `hiFrac` is the upper bisection bracket as a fraction of `scale` -- it must
// be a standoff the routine certainly ACCEPTS, and still far below any feature
// of the geometry under test.  1e-5 covers every analytic primitive's ulp-scale
// gate; the SDF row raises it, because a sphere-tracer's gate is m_epsFrac of
// the field's bounding-box diagonal (~1e-4 of the shape at the usual 1e-5
// fraction) rather than ulp-scale, i.e. six orders of magnitude coarser.
static void CheckFloorBrackets(
	const IGeometry* pGeom,
	const char* what,
	const Point3& ptFace,
	const Vector3& exitDir,       // the direction the original ray was travelling
	const Vector3& faceNormal,    // outward unit normal of the face being re-hit
	double scale,
	double hiFrac = 1e-5 )
{
	const Vector3 probeDir( -exitDir.x, -exitDir.y, -exitDir.z );
	const double floorAt = pGeom->SelfHitRootFloor( ptFace, probeDir, faceNormal );
	TEST_CHECK( floorAt > 0.0 );

	// Bracket the bisection: `lo` must be rejected, `hi` accepted.  Both are
	// generous (1e-18 is far below every gate in play; 1e-5 x scale is far
	// above them all, and still far below any feature these test geometries
	// have) so the bisection never runs on an unbracketed interval.
	double lo = 1e-18 * ( scale > 1.0 ? scale : 1.0 );
	double hi = hiFrac * ( scale > 1.0 ? scale : 1.0 );
	if( AcceptsStandoff( pGeom, ptFace, exitDir, lo ) ) {
		std::cout << "    FAILED bracket: lo accepted for " << what << " scale " << scale << std::endl;
	}
	TEST_CHECK( !AcceptsStandoff( pGeom, ptFace, exitDir, lo ) );
	if( !AcceptsStandoff( pGeom, ptFace, exitDir, hi ) ) {
		std::cout << "    FAILED bracket: hi rejected for " << what << " scale " << scale << std::endl;
	}
	TEST_CHECK( AcceptsStandoff( pGeom, ptFace, exitDir, hi ) );

	// 200 halvings of the log interval is far more than enough to pin the
	// crossing to well inside the 8x window asserted below.
	for( int i = 0; i < 200; i++ ) {
		const double mid = std::sqrt( lo * hi );
		if( AcceptsStandoff( pGeom, ptFace, exitDir, mid ) ) {
			hi = mid;
		} else {
			lo = mid;
		}
		if( hi <= lo * 1.000001 ) {
			break;
		}
	}
	const double sMin = hi;   // smallest standoff the routine actually accepts

	// 0.999, not 1.0: the bisection measures the smallest standoff whose
	// RECOMPUTED root survives the gate, and that root is recomputed from
	// coordinates carrying their own ulp of round-off, so the measurement
	// lands a few parts in 1e5 ABOVE the analytic gate (e.g. 9.00036e-12
	// measured against the sphere's exact 9e-12 at R = 4).  A 0.1 % slack
	// absorbs that and nothing else -- every mistake this assertion exists
	// to catch is a factor of two or more.
	if( !( floorAt >= sMin * 0.999 ) ) {
		std::cout << "    FAILED: claimed floor UNDER-states the routine's gate: " << what
		          << " scale " << scale << " claim " << floorAt << " measured " << sMin << std::endl;
	}
	TEST_CHECK( floorAt >= sMin * 0.999 );

	if( !( floorAt <= 4.0 * sMin ) ) {
		std::cout << "    FAILED: claimed floor OVER-states the routine's gate: " << what
		          << " scale " << scale << " claim " << floorAt << " measured " << sMin << std::endl;
	}
	TEST_CHECK( floorAt <= 4.0 * sMin );

	// And the contract as the caller uses it: standing off by the claim (with
	// the production probe's own 2x headroom) re-hits the SAME face.
	if( !AcceptsStandoff( pGeom, ptFace, exitDir, 2.0 * floorAt ) ) {
		std::cout << "    FAILED: 2x the claimed floor does not re-hit the face: " << what
		          << " scale " << scale << std::endl;
	}
	TEST_CHECK( AcceptsStandoff( pGeom, ptFace, exitDir, 2.0 * floorAt ) );
}

static void RunSelfHitRootFloorContract( double scale )
{
	std::cout << "Testing SelfHitRootFloor per-geometry contract (scale " << scale << ")..." << std::endl;

	// Ray direction used throughout: straight down -Z, so the exit face
	// of each closed primitive is its -Z pole / face, outward normal
	// (0,0,-1).  The exact surface point is read from the geometry's own
	// `range2` rather than assumed, so nothing here depends on a
	// hand-computed coordinate.
	const Vector3 dir( 0.0, 0.0, -1.0 );
	const Vector3 nOut( 0.0, 0.0, -1.0 );
	const Point3  camOrigin( 0.0, 0.0, 3.0 * scale );

	// --- SphereGeometry -> RaySphereIntersection ---
	// Radius deliberately > ~3.5 at unit scale: that is exactly where the
	// sphere's floor (NEARZERO*(1+|o|_1+R)) overtakes the box band the CSG
	// probe used to assume, i.e. the P1's own crossover.
	{
		SphereGeometry* g = new SphereGeometry( 4.0 * scale );
		RayIntersectionGeometric riCam = MakeIntersection( camOrigin, dir );
		// The camera origin must be outside a 4-unit sphere: push it out.
		const Point3 farOrigin( 0.0, 0.0, 12.0 * scale );
		riCam = MakeIntersection( farOrigin, dir );
		g->IntersectRay( riCam, true, true, true );
		TEST_CHECK( riCam.bHit );
		const Point3 ptExit = Ray( farOrigin, dir ).PointAtLength( riCam.range2 );
		CheckFloorBrackets( g, "sphere R=4", ptExit, dir, nOut, scale );
		safe_release( g );
	}

	// --- CylinderGeometry (capped solid) -> IntersectCappedSolid ---
	// Axis along Z so the -Z CAP is the exit face; radius 4 puts it past
	// the same crossover.
	{
		CylinderGeometry* g = new CylinderGeometry( 'z', 4.0 * scale, 6.0 * scale, true );
		const Point3 farOrigin( 0.5 * scale, 0.0, 12.0 * scale );
		RayIntersectionGeometric riCam = MakeIntersection( farOrigin, dir );
		g->IntersectRay( riCam, true, true, true );
		TEST_CHECK( riCam.bHit );
		const Point3 ptExit = Ray( farOrigin, dir ).PointAtLength( riCam.range2 );
		CheckFloorBrackets( g, "capped cylinder R=4", ptExit, dir, nOut, scale );
		safe_release( g );
	}

	// --- BoxGeometry -> DropSelfHitRoot's per-axis band / |cos| ---
	// Both normal AND oblique incidence, since the box is the one
	// geometry whose floor is angle-dependent.
	{
		BoxGeometry* g = new BoxGeometry( 8.0 * scale, 8.0 * scale, 8.0 * scale );
		const Vector3 dirs[2] = {
			Vector3( 0.0, 0.0, -1.0 ),
			Vector3Ops::Normalize( Vector3( 0.0, 0.8, -0.6 ) )
		};
		for( int k = 0; k < 2; k++ ) {
			const Vector3& d = dirs[k];
			const Point3 o( 0.0, -d.y * ( 12.0 * scale / std::fabs( d.z ) ), 12.0 * scale );
			RayIntersectionGeometric riCam = MakeIntersection( o, d );
			g->IntersectRay( riCam, true, true, true );
			TEST_CHECK( riCam.bHit );
			const Point3 ptExit = Ray( o, d ).PointAtLength( riCam.range2 );
			CheckFloorBrackets( g, k == 0 ? "box, normal incidence" : "box, oblique incidence",
				ptExit, d, nOut, scale );
		}
		safe_release( g );
	}

	// --- InfinitePlaneGeometry -> RayPlaneIntersection ---
	// The plane and the disk take IGeometry's DEFAULT floor, so these two
	// rows are what pins that default against RayPlaneIntersection.  The
	// probe point sits far out IN the plane (x, y ~ 8*scale), where the
	// routine's |o|_1 coordinate scale is eight times the perpendicular
	// one -- so a "tightening" of either side to the perpendicular
	// component alone (the shape an adversarial review of a8bef210
	// proposed, and which measurement rejected: see the note in
	// RayPlaneIntersection.cpp) shows up here as an over-statement rather
	// than passing silently.
	{
		InfinitePlaneGeometry* g = new InfinitePlaneGeometry( 1.0, 1.0 );
		const Point3 ptFace( 8.0 * scale, 8.0 * scale, 0.0 );
		CheckFloorBrackets( g, "infinite plane, offset in-plane", ptFace, dir, nOut, scale );
		safe_release( g );
	}

	// --- CircularDiskGeometry -> RayPlaneIntersection ---
	{
		CircularDiskGeometry* g = new CircularDiskGeometry( 16.0 * scale, 'z' );
		const Point3 ptFace( 8.0 * scale, 8.0 * scale, 0.0 );
		CheckFloorBrackets( g, "circular disk, offset in-plane", ptFace, dir, nOut, scale );
		safe_release( g );
	}

	// --- TorusGeometry -> RayTorusIntersection's QUARTIC DEFLATION test ---
	// The torus is the one primitive whose real gate is not a root
	// comparison at all.  RayTorusIntersection drops the near root outright
	// whenever the quartic's constant coefficient sits inside a RELATIVE
	// band of the quartic's own scale (|C[4]| <= 1e-10 * quartScale), on the
	// theory that only an on-surface origin can put it there.  A probe
	// standing off less than the width of that band is inside it and gets
	// the FAR wall, so a torus CSG operand's exit probe missed and the
	// composite adopted the entry face's payload.  Measured here: the real
	// gate is 1.20e-9 at R = 4, r = 1 unit scale (1.20e-6 at 1000x) against
	// the generic default's 9.0e-12 -- a 133x UNDER-statement, which is
	// exactly what the assertion below catches.  Two shapes (fat R/r = 4 and
	// slim R/r = 2.5) and two incidences, at both scales, because the band
	// width is a ratio of two position-dependent quantities and a formula
	// that happened to work at one geometry could fail at another.
	{
		const Scalar rr[2][2] = { { 4.0, 1.0 }, { 1.0, 0.4 } };
		const char* names[2][2] = {
			{ "torus R=4 r=1, normal incidence",   "torus R=4 r=1, oblique incidence"   },
			{ "torus R=1 r=0.4, normal incidence", "torus R=1 r=0.4, oblique incidence" }
		};
		for( int t = 0; t < 2; t++ ) {
			const Scalar R = rr[t][0] * scale;
			TorusGeometry* g = new TorusGeometry( R, rr[t][1] * scale );
			// Both rays travel -Z in the ring's own plane (y = 0), so they
			// really do cross the tube; the LATERAL OFFSET is what sets the
			// incidence at the exit wall.  x = 0 meets it head-on (cos 1); the
			// off-axis row meets it at cos 0.75 (R/r = 4) / 0.55 (R/r = 2.5),
			// which is what exercises the |grad F . dir| projection.  Tilting
			// the DIRECTION instead would not: a ray through the torus' axis
			// hits every wall normally, by rotational symmetry.  The offset is
			// R/2 rather than something closer to the hole: at exactly R - r the
			// ray is TANGENT to the inner wall, the quartic has a double root
			// there, and no standoff at all re-hits it cleanly (measured: the
			// bisection runs off its upper bracket).  R/2 clears R - r for every
			// R > 2r, which both shapes here are.
			const Scalar offsets[2] = { Scalar(0), Scalar(0.5) * R };
			for( int k = 0; k < 2; k++ ) {
				const Point3 o( offsets[k], 0.0, 20.0 * scale );
				RayIntersectionGeometric riCam = MakeIntersection( o, dir );
				g->IntersectRay( riCam, true, true, true );
				TEST_CHECK( riCam.bHit );
				TEST_CHECK( riCam.range2 > riCam.range );
				const Point3 ptExit = Ray( o, dir ).PointAtLength( riCam.range2 );
				// The torus floor is direction-driven, not normal-driven, so the
				// reported exit normal is passed through only for completeness.
				CheckFloorBrackets( g, names[t][k], ptExit, dir, riCam.vNormal2, scale );
			}
			safe_release( g );
		}
	}

	// --- SDFGeometry -> March's step-off band, DIVIDED by the part's
	//     Lipschitz shrink factor ---
	// A sphere part scaled (0.15, 1, 1) is an ellipsoid whose field, along
	// the two UN-squashed axes, grows at only 0.15 units per unit of travel
	// (partEval multiplies the unit-frame primitive distance by the part's
	// conservative minScale).  So March's `|Map(origin)| <= 2*m_eps`
	// step-off keeps firing until the standoff reaches 2*m_eps/0.15 -- 6.7x
	// the bare band the override used to claim.  Inside that, the step-off
	// marches the probe straight THROUGH the intended face to the far side.
	// A uniformly-scaled part would pass either way, which is why the row
	// is deliberately anisotropic.
	{
		std::vector<SDFGeometry::Part> parts;
		parts.push_back( SDFGeometry::MakePart(
			SDFGeometry::ePrimSphere, SDFGeometry::eOpUnion, 0,
			Point3( 0, 0, 0 ), 0, 0, 0,
			Vector3( 0.15, 1.0, 1.0 ),          // squashed in X only: minScale/maxScale = 0.15
			4.0 * scale, 0, 0, 0 ) );
		SDFGeometry* g = new SDFGeometry( parts, 512, Scalar(1e-5) );
		// Exit along -Z, the axis the part does NOT squash -- that is where
		// the field under-reports distance by the full 0.15.
		const Point3 farOrigin( 0.0, 0.0, 12.0 * scale );
		RayIntersectionGeometric riCam = MakeIntersection( farOrigin, dir );
		g->IntersectRay( riCam, true, true, true );
		TEST_CHECK( riCam.bHit );
		TEST_CHECK( riCam.range2 > riCam.range );
		const Point3 ptExit = Ray( farOrigin, dir ).PointAtLength( riCam.range2 );
		// hiFrac 1e-1: the sphere-tracer's gate is ~1e-3 at unit scale (see
		// CheckFloorBrackets' own note), far above the analytic rows' 1e-5.
		CheckFloorBrackets( g, "SDF sphere part scaled (0.15,1,1)", ptExit, dir, nOut, scale, 1e-1 );
		safe_release( g );
	}

	// --- SDFGeometry at OBLIQUE incidence ---
	// The step-off band is a PERPENDICULAR distance -- the field's value is
	// -- while the interface answers in RANGE along the ray, so the override
	// must divide by the incidence cosine the way BoxGeometry does with its
	// own plane-distance band.  It did not, and the shortfall is exactly
	// 1/cos and therefore unbounded: measured claim/gate on this very
	// geometry was 1.00 at normal incidence, 0.866 at 30 deg, 0.707 at 45,
	// 0.500 at 60, 0.26 at 75 -- i.e. past 30 deg the claim is BELOW the
	// standoff the sphere-tracer enforces, and the probe that trusts it is
	// marched straight past its own face.  The rows use a UNIFORMLY scaled
	// part so the Lipschitz shrink is exactly 1 and the incidence divisor is
	// the only thing under test; the anisotropic row above pins the other
	// factor at normal incidence.  Exit points are placed by lateral offset
	// on a sphere, where the outward normal is analytic (ptExit / R) rather
	// than a finite-difference gradient: offset R/sqrt(2) meets the exit
	// wall at 45 deg, offset R*sqrt(3)/2 at 60 deg.
	{
		const Scalar R = 4.0 * scale;
		std::vector<SDFGeometry::Part> parts;
		parts.push_back( SDFGeometry::MakePart(
			SDFGeometry::ePrimSphere, SDFGeometry::eOpUnion, 0,
			Point3( 0, 0, 0 ), 0, 0, 0, Vector3( 1.0, 1.0, 1.0 ), R, 0, 0, 0 ) );
		SDFGeometry* g = new SDFGeometry( parts, 512, Scalar(1e-5) );

		const Scalar offsets[2] = { R * Scalar(0.70710678118654752),      // 45 deg
		                            R * Scalar(0.86602540378443865) };    // 60 deg
		const char* names[2] = { "SDF sphere, 45 deg incidence", "SDF sphere, 60 deg incidence" };
		for( int k = 0; k < 2; k++ ) {
			const Point3 o( offsets[k], 0.0, 12.0 * scale );
			RayIntersectionGeometric riCam = MakeIntersection( o, dir );
			g->IntersectRay( riCam, true, true, true );
			TEST_CHECK( riCam.bHit );
			TEST_CHECK( riCam.range2 > riCam.range );
			const Point3 ptExit = Ray( o, dir ).PointAtLength( riCam.range2 );
			const Scalar m = std::sqrt( ptExit.x*ptExit.x + ptExit.y*ptExit.y + ptExit.z*ptExit.z );
			TEST_CHECK( m > 0.0 );
			const Vector3 nExit( ptExit.x / m, ptExit.y / m, ptExit.z / m );
			CheckFloorBrackets( g, names[k], ptExit, dir, nExit, scale, 1e-1 );
		}
		safe_release( g );
	}

	// --- TriangleMeshGeometryIndexed -> RayTriangleIntersection ---
	// One big triangle in the z = 0 plane whose FAR corner carries a much
	// larger coordinate than the first-stored vertex -- the P2-2 shape:
	// charging vPt1's L1 alone would under-state the floor here, and (a)
	// would then pass at a standoff the routine actually rejects.
	{
		TriangleMeshGeometryIndexed* g = new TriangleMeshGeometryIndexed(
			true,    // double sided
			true );  // use face normals
		g->BeginIndexedTriangles();
		g->AddVertex( Point3( -1.0 * scale, -1.0 * scale, 0.0 ) );
		g->AddVertex( Point3( 40.0 * scale, -1.0 * scale, 0.0 ) );
		g->AddVertex( Point3( -1.0 * scale, 40.0 * scale, 0.0 ) );
		g->AddTexCoord( Point2( 0, 0 ) );
		g->AddTexCoord( Point2( 1, 0 ) );
		g->AddTexCoord( Point2( 0, 1 ) );
		IndexedTriangle t;
		t.iVertices[0] = 0; t.iVertices[1] = 1; t.iVertices[2] = 2;
		t.iCoords[0]   = 0; t.iCoords[1]   = 1; t.iCoords[2]   = 2;
		g->AddIndexedTriangle( t );
		g->DoneIndexedTriangles();
		const Point3 ptFace( 1.0 * scale, 1.0 * scale, 0.0 );
		CheckFloorBrackets( g, "indexed triangle, far corner dominates", ptFace, dir, nOut, scale );
		safe_release( g );
	}

	std::cout << "  ...Passed!" << std::endl;
}

int Run()
{
	RunStandoffReentryContract( 1.0 );
	RunStandoffReentryContract( 1000.0 );

	RunSelfHitRootFloorContract( 1.0 );
	RunSelfHitRootFloorContract( 1000.0 );

	RunFrontFaceIngoingSweep( 1.0 );
	RunBackFaceIngoingOutgoing( 1.0 );
	RunFrontBackFaceFlagRules( 1.0 );

	// Coordinate-scale check (~1000): the self-hit band is
	// 4 * NEARZERO + 64 * DBL_EPSILON * |origin.axis|, so re-running the same
	// suites at 1000x scale confirms it tracks genuine faces rather than
	// firing on a fixed absolute threshold that would be swamped at this
	// scale, or failing to fire on a scale that would swamp it.
	RunFrontFaceIngoingSweep( 1000.0 );
	RunBackFaceIngoingOutgoing( 1000.0 );
	RunFrontBackFaceFlagRules( 1000.0 );

	TestExitInfoRegression();

	std::cout << "All BoxGeometryTest cases passed!" << std::endl;
	return gRayPrimAssertFailures ? 1 : 0;
}

} // namespace Suite_BoxGeometryTest

// ============================================================================
//  Sub-suite: RayBoxIntersectionTest (from RayBoxIntersectionTest.cpp)
// ============================================================================
namespace Suite_RayBoxIntersectionTest {
//////////////////////////////////////////////////////////////////////
//
//  RayBoxIntersectionTest.cpp - Thorough regression tests for
//  RayBoxIntersection including edge cases, consistency with BSP
//  tree traversal, and comparison of old vs new implementations.
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	bool IsClose( const Scalar a, const Scalar b, const Scalar epsilon = 1e-6 )
	{
		return std::fabs( a - b ) < epsilon;
	}

	// =====================================================================
	// Test 1: Basic hit/miss cases
	// =====================================================================
	void TestBasicHitMiss()
	{
		std::cout << "Testing RayBoxIntersection basic hit/miss..." << std::endl;

		const Point3 ll( 0, 0, 0 );
		const Point3 ur( 1, 1, 1 );

		// Ray along +X hitting center of box
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-2, 0.5, 0.5), Vector3(1, 0, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( IsClose( h.dRange, 2.0 ) );
			TEST_CHECK( IsClose( h.dRange2, 3.0 ) );
		}

		// Ray along -X hitting center of box
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(3, 0.5, 0.5), Vector3(-1, 0, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( IsClose( h.dRange, 2.0 ) );
			TEST_CHECK( IsClose( h.dRange2, 3.0 ) );
		}

		// Ray along +Y
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(0.5, -5, 0.5), Vector3(0, 1, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( IsClose( h.dRange, 5.0 ) );
			TEST_CHECK( IsClose( h.dRange2, 6.0 ) );
		}

		// Ray along +Z
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(0.5, 0.5, -3), Vector3(0, 0, 1) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( IsClose( h.dRange, 3.0 ) );
			TEST_CHECK( IsClose( h.dRange2, 4.0 ) );
		}

		// Clear miss: ray parallel to box face, outside
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-1, 2, 0.5), Vector3(1, 0, 0) ), h, ll, ur );
			TEST_CHECK( !h.bHit );
		}

		// Clear miss: ray pointing away from box
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-2, 0.5, 0.5), Vector3(-1, 0, 0) ), h, ll, ur );
			TEST_CHECK( !h.bHit );
		}

		// Miss: ray passes beside box
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-2, 1.5, 0.5), Vector3(1, 0, 0) ), h, ll, ur );
			TEST_CHECK( !h.bHit );
		}

		std::cout << "RayBoxIntersection basic hit/miss Passed!" << std::endl;
	}

	// =====================================================================
	// Test 2: Origin inside box
	// =====================================================================
	void TestOriginInside()
	{
		std::cout << "Testing RayBoxIntersection origin inside..." << std::endl;

		const Point3 ll( 0, 0, 0 );
		const Point3 ur( 2, 2, 2 );

		// Origin at center, ray along +X
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(1, 1, 1), Vector3(1, 0, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			// tmin should be negative (behind), tmax = 1.0 (exit at x=2)
			TEST_CHECK( h.dRange > 0 );
			TEST_CHECK( IsClose( h.dRange, 1.0 ) );
		}

		// Origin at center, ray along -Y
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(1, 1, 1), Vector3(0, -1, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( h.dRange > 0 );
			TEST_CHECK( IsClose( h.dRange, 1.0 ) );
		}

		std::cout << "RayBoxIntersection origin inside Passed!" << std::endl;
	}

	// =====================================================================
	// Test 3: Diagonal rays
	// =====================================================================
	void TestDiagonalRays()
	{
		std::cout << "Testing RayBoxIntersection diagonal rays..." << std::endl;

		const Point3 ll( 0, 0, 0 );
		const Point3 ur( 1, 1, 1 );

		// Diagonal ray towards corner
		{
			const Scalar inv_sqrt3 = 1.0 / std::sqrt(3.0);
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-1, -1, -1), Vector3(inv_sqrt3, inv_sqrt3, inv_sqrt3) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( IsClose( h.dRange, std::sqrt(3.0) ) );
		}

		// Diagonal ray that misses the box corner
		{
			BOX_HIT h;
			const Scalar d = 1.0 / std::sqrt(2.0);
			RayBoxIntersection( Ray( Point3(-1, 1.5, 0.5), Vector3(d, d, 0) ), h, ll, ur );
			TEST_CHECK( !h.bHit );
		}

		std::cout << "RayBoxIntersection diagonal rays Passed!" << std::endl;
	}

	// =====================================================================
	// Test 4: Edge-grazing rays
	// =====================================================================
	void TestEdgeGrazing()
	{
		std::cout << "Testing RayBoxIntersection edge-grazing rays..." << std::endl;

		const Point3 ll( 0, 0, 0 );
		const Point3 ur( 1, 1, 1 );

		// Ray exactly along the edge of the box (y=0, z=0)
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-1, 0, 0), Vector3(1, 0, 0) ), h, ll, ur );
			// This may or may not hit depending on boundary handling; just don't crash
			(void)h;
		}

		// Ray along box face (z=0 plane)
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-1, 0.5, 0), Vector3(1, 0, 0) ), h, ll, ur );
			// Boundary case - just verify no crash
			(void)h;
		}

		std::cout << "RayBoxIntersection edge-grazing rays Passed!" << std::endl;
	}

	// =====================================================================
	// Test 5: Axis-aligned box at various positions
	// =====================================================================
	void TestVariousBoxPositions()
	{
		std::cout << "Testing RayBoxIntersection various box positions..." << std::endl;

		// Negative coordinate box
		{
			const Point3 ll( -5, -5, -5 );
			const Point3 ur( -3, -3, -3 );
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-10, -4, -4), Vector3(1, 0, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( IsClose( h.dRange, 5.0 ) );
		}

		// Large box
		{
			const Point3 ll( -1000, -1000, -1000 );
			const Point3 ur( 1000, 1000, 1000 );
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-2000, 0, 0), Vector3(1, 0, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( IsClose( h.dRange, 1000.0 ) );
		}

		// Very thin box (degenerate)
		{
			const Point3 ll( 0, 0, 0 );
			const Point3 ur( 10, 10, 0.001 );
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(5, 5, -1), Vector3(0, 0, 1) ), h, ll, ur );
			TEST_CHECK( h.bHit );
		}

		std::cout << "RayBoxIntersection various box positions Passed!" << std::endl;
	}

	// =====================================================================
	// Test 6: Side identification
	// =====================================================================
	void TestSideIdentification()
	{
		std::cout << "Testing RayBoxIntersection side identification..." << std::endl;

		const Point3 ll( 0, 0, 0 );
		const Point3 ur( 1, 1, 1 );

		// Hit from -X side (should enter on SIDE_X0=0)
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(-2, 0.5, 0.5), Vector3(1, 0, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( h.sideA == 0 );  // SIDE_X0
			TEST_CHECK( h.sideB == 1 );  // SIDE_X1
		}

		// Hit from +Y side
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(0.5, 5, 0.5), Vector3(0, -1, 0) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( h.sideA == 3 );  // SIDE_Y1
			TEST_CHECK( h.sideB == 2 );  // SIDE_Y0
		}

		// Hit from -Z side
		{
			BOX_HIT h;
			RayBoxIntersection( Ray( Point3(0.5, 0.5, -5), Vector3(0, 0, 1) ), h, ll, ur );
			TEST_CHECK( h.bHit );
			TEST_CHECK( h.sideA == 4 );  // SIDE_Z0
			TEST_CHECK( h.sideB == 5 );  // SIDE_Z1
		}

		std::cout << "RayBoxIntersection side identification Passed!" << std::endl;
	}

	// =====================================================================
	// Test 7: BSP tree traversal correctness with many random-ish rays
	// Uses the existing BSPTreeSAH test infrastructure to verify that
	// tree traversal results match naive (brute-force) results.
	// Test 8: Symmetric rays - verify consistent results when direction
	// is negated (ray comes from opposite side)
	// =====================================================================
	void TestSymmetry()
	{
		std::cout << "Testing RayBoxIntersection symmetry..." << std::endl;

		const Point3 ll( 2, 2, 2 );
		const Point3 ur( 4, 4, 4 );

		// Rays from opposite directions should both hit at the same distance
		// from the box surface
		const Point3 center( 3, 3, 3 );
		const Scalar dist = 10.0;

		struct { Vector3 dir; } cases[] = {
			{ Vector3(1, 0, 0) },
			{ Vector3(0, 1, 0) },
			{ Vector3(0, 0, 1) },
			{ Vector3(0.577, 0.577, 0.577) },
			{ Vector3(1, 0.5, 0.25) },
		};

		for( int i = 0; i < 5; i++ ) {
			Vector3 dir = cases[i].dir;
			const Scalar len = Vector3Ops::Magnitude( dir );
			dir = dir * (1.0 / len);

			const Point3 o1 = Point3Ops::mkPoint3( center, dir * (-dist) );
			const Point3 o2 = Point3Ops::mkPoint3( center, dir * dist );

			BOX_HIT h1, h2;
			RayBoxIntersection( Ray( o1, dir ), h1, ll, ur );
			RayBoxIntersection( Ray( o2, dir * (-1.0) ), h2, ll, ur );

			TEST_CHECK( h1.bHit == h2.bHit );
			if( h1.bHit ) {
				// Both should enter at the same distance from center minus half-extent
				TEST_CHECK( IsClose( h1.dRange, h2.dRange, 1e-6 ) );
			}
		}

		std::cout << "RayBoxIntersection symmetry Passed!" << std::endl;
	}
}

int Run()
{
	TestBasicHitMiss();
	TestOriginInside();
	TestDiagonalRays();
	TestEdgeGrazing();
	TestVariousBoxPositions();
	TestSideIdentification();
	TestSymmetry();

	std::cout << "All RayBoxIntersection tests passed!" << std::endl;
	return gRayPrimAssertFailures ? 1 : 0;
}

} // namespace Suite_RayBoxIntersectionTest

// ============================================================================
//  Sub-suite: RayTriangleIntersectionTest (from RayTriangleIntersectionTest.cpp)
// ============================================================================
namespace Suite_RayTriangleIntersectionTest {



using namespace RISE;

namespace
{
	bool IsClose( const Scalar a, const Scalar b, const Scalar epsilon = 1e-6 )
	{
		return std::fabs( a - b ) <= epsilon;
	}

	void TestInteriorHit()
	{
		std::cout << "Testing RayTriangleIntersection interior hit..." << std::endl;

		const Point3 v0( 0, 0, 0 );
		const Vector3 edgeA( 1, 0, 0 );
		const Vector3 edgeB( 0, 1, 0 );
		const Ray ray( Point3( 0.25, 0.25, 1.0 ), Vector3( 0, 0, -1 ) );

		TRIANGLE_HIT hit;
		RayTriangleIntersection( ray, hit, v0, edgeA, edgeB );

		TEST_CHECK( hit.bHit );
		TEST_CHECK( IsClose( hit.dRange, 1.0 ) );
		TEST_CHECK( IsClose( hit.dRange2, 1.0 ) );
		TEST_CHECK( IsClose( hit.alpha, 0.25 ) );
		TEST_CHECK( IsClose( hit.beta, 0.25 ) );

		std::cout << "RayTriangleIntersection interior hit Passed!" << std::endl;
	}

	void TestBoundaryHits()
	{
		std::cout << "Testing RayTriangleIntersection edge and vertex hits..." << std::endl;

		const Point3 v0( 0, 0, 0 );
		const Vector3 edgeA( 1, 0, 0 );
		const Vector3 edgeB( 0, 1, 0 );

		{
			const Ray ray( Point3( 0.5, 0.5, 2.0 ), Vector3( 0, 0, -2 ) );
			TRIANGLE_HIT hit;
			RayTriangleIntersection( ray, hit, v0, edgeA, edgeB );

			TEST_CHECK( hit.bHit );
			TEST_CHECK( IsClose( hit.dRange, 1.0 ) );
			TEST_CHECK( IsClose( hit.alpha, 0.5 ) );
			TEST_CHECK( IsClose( hit.beta, 0.5 ) );
		}

		{
			const Ray ray( Point3( 1.0, 0.0, 3.0 ), Vector3( 0, 0, -3 ) );
			TRIANGLE_HIT hit;
			RayTriangleIntersection( ray, hit, v0, edgeA, edgeB );

			TEST_CHECK( hit.bHit );
			TEST_CHECK( IsClose( hit.dRange, 1.0 ) );
			TEST_CHECK( IsClose( hit.alpha, 1.0 ) );
			TEST_CHECK( IsClose( hit.beta, 0.0 ) );
		}

		std::cout << "RayTriangleIntersection edge and vertex hits Passed!" << std::endl;
	}

	void TestMissCases()
	{
		std::cout << "Testing RayTriangleIntersection miss cases..." << std::endl;

		const Point3 v0( 0, 0, 0 );
		const Vector3 edgeA( 1, 0, 0 );
		const Vector3 edgeB( 0, 1, 0 );

		{
			const Ray ray( Point3( 0.75, 0.75, 1.0 ), Vector3( 0, 0, -1 ) );
			TRIANGLE_HIT hit;
			RayTriangleIntersection( ray, hit, v0, edgeA, edgeB );
			TEST_CHECK( !hit.bHit );
		}

		{
			const Ray ray( Point3( 0.25, 0.25, -1.0 ), Vector3( 0, 0, -1 ) );
			TRIANGLE_HIT hit;
			RayTriangleIntersection( ray, hit, v0, edgeA, edgeB );
			TEST_CHECK( !hit.bHit );
		}

		{
			const Ray ray( Point3( 0.25, 0.25, 1.0 ), Vector3( 1, 0, 0 ) );
			TRIANGLE_HIT hit;
			RayTriangleIntersection( ray, hit, v0, edgeA, edgeB );
			TEST_CHECK( !hit.bHit );
		}

		std::cout << "RayTriangleIntersection miss cases Passed!" << std::endl;
	}

	void TestWindingIndependence()
	{
		std::cout << "Testing RayTriangleIntersection winding independence..." << std::endl;

		const Point3 v0( 0, 0, 0 );
		const Ray ray( Point3( 0.2, 0.3, 1.0 ), Vector3( 0, 0, -1 ) );

		TRIANGLE_HIT forwardHit;
		RayTriangleIntersection( ray, forwardHit, v0, Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ) );
		TEST_CHECK( forwardHit.bHit );

		TRIANGLE_HIT reversedHit;
		RayTriangleIntersection( ray, reversedHit, v0, Vector3( 0, 1, 0 ), Vector3( 1, 0, 0 ) );
		TEST_CHECK( reversedHit.bHit );
		TEST_CHECK( IsClose( reversedHit.dRange, forwardHit.dRange ) );

		std::cout << "RayTriangleIntersection winding independence Passed!" << std::endl;
	}
}

int Run()
{
	TestInteriorHit();
	TestBoundaryHits();
	TestMissCases();
	TestWindingIndependence();
	return gRayPrimAssertFailures ? 1 : 0;
}

} // namespace Suite_RayTriangleIntersectionTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BoxGeometryTest") == 0) {
		++ran;
		std::printf("\n--- [BoxGeometryTest] ---\n");
		const int rc = Suite_BoxGeometryTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BoxGeometryTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RayBoxIntersectionTest") == 0) {
		++ran;
		std::printf("\n--- [RayBoxIntersectionTest] ---\n");
		const int rc = Suite_RayBoxIntersectionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RayBoxIntersectionTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "RayTriangleIntersectionTest") == 0) {
		++ran;
		std::printf("\n--- [RayTriangleIntersectionTest] ---\n");
		const int rc = Suite_RayTriangleIntersectionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite RayTriangleIntersectionTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== RayPrimitiveIntersectionTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
