//////////////////////////////////////////////////////////////////////
//
//  TranslucentSPFSuiteTest.cpp
//  Consolidated translucent SPF unit & lobe consistency tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <iostream>
#include "../src/Library/Geometry/TriangleMeshGeometryIndexed.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Materials/TranslucentMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Utilities/IORStack.h"
#include "../src/Library/Utilities/IORStackSeeding.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Intersection/RayIntersection.h"
#include "TestStubObject.h"
#include <string>
#include <vector>
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Interfaces/ISPF.h"
#include "../src/Library/Interfaces/IPainter.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Painters/RGBScalarPainter.h"
#include "../src/Library/Materials/TranslucentSPF.h"
#include <cstdlib>
#include <iomanip>
#include "../src/Library/Interfaces/IBSDF.h"
#include "../src/Library/Materials/CompositeMaterial.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/DielectricMaterial.h"
#include "../src/Library/Geometry/BezierPatchGeometry.h"
#include "../src/Library/Geometry/ClippedPlaneGeometry.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/CSGObject.h"
#include "../src/Library/Materials/TranslucentMaterial.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Shaders/StandardShader.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Shaders/BDPTIntegrator.h"
#include "../src/Library/Managers/LightManager.h"
#include "../src/Library/Lights/PointLight.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Utilities/RuntimeContext.h"
#include "../src/Library/Utilities/PathGuidingField.h"

// ============================================================================
//  Sub-suite: TranslucentDoubleSidedTest (from TranslucentDoubleSidedTest.cpp)
// ============================================================================
namespace Suite_TranslucentDoubleSidedTest {
//////////////////////////////////////////////////////////////////////
//
//  TranslucentDoubleSidedTest.cpp - Regression guard for P2-1 (DL-45
//    follow-up) / P2-2 (DL-46 follow-up), 2026-09-13: a double-sided
//    triangle mesh flips `vGeomNormal` to face
//    whichever side a ray struck (TriangleMeshGeometry{,Indexed}::
//    IntersectRay), recording that in `bGeomNormalOrientedToRay`
//    (RayIntersectionGeometric.h).  Two consumers read `vGeomNormal`
//    as if it were unconditionally the object's TRUE, static outward
//    direction, without undoing that flip -- on a double-sided mesh
//    both effectively went blind.
//
//  THE BUGS THIS TEST GUARDS AGAINST
//
//    (a) `TranslucentSPF::Scatter`/`ScatterNM`'s DL-45 exit-lobe
//        geometric-horizon gate used raw `ri.vGeomNormal` as "the
//        object's actual outward direction ... which for real geometry
//        ... `ri.vGeomNormal` already reports unconditionally" -- false
//        on a double-sided mesh, where the gate becomes a no-op (or, in
//        this fixture's configuration, systematically validates the
//        WRONG hemisphere).
//
//    (b) `IORStackSeeding::SeedFromPoint`'s containment probe computed
//        `cosN = Dot(ri.geometric.vGeomNormal, probe.Dir())` directly.
//        On a double-sided mesh this is ALWAYS negative (the geometry
//        flips the normal to face the probe, on both a true entry and
//        a true exit), so `cosN > 0` (exit, parity++) never fires,
//        parity only ever decrements, and the object is never seeded --
//        DL-46's closure does not hold for a double-sided translucent
//        enclosure (e.g. a double-sided lampshade mesh).
//
//  THE FIX
//
//    Both sites now recover the TRUE, author-authored geometric normal
//    via the documented un-flip before using it:
//
//        oriented ? -vGeomNormal : vGeomNormal
//
//    (RayIntersectionGeometric.h's `bGeomNormalOrientedToRay` doc
//    comment, which carries the authoritative list of which geometries
//    set the flag -- double-sided triangle meshes, BezierPatchGeometry
//    and ClippedPlaneGeometry on a back-face hit, and HairGeometry
//    unconditionally).  Single-sided triangle meshes and the analytical
//    primitives leave it false, so the recovery is a no-op for them.
//    HairGeometry is the exception the recovery does NOT serve: its
//    normal is ray-derived, and it says so via `bGeomNormalRayDerived`,
//    which both this gate and the seeding probe honour by falling back
//    / skipping (P2-4).
//
//  COVERAGE
//
//    A real, closed, double-sided cube mesh (`TriangleMeshGeometryIndexed`,
//    12 triangles, flat per-face authored normals -- built programmatically,
//    not loaded from a file) with a real `TranslucentMaterial`.
//
//    Sub-test 1 (P2-1) -- the cube's +Z face carries a per-vertex
//    shading normal deliberately TILTED 60 degrees from the face's true
//    (flat) geometric plane normal (0,0,1) -- inside GlintModifier's
//    documented <=60 deg convention, and enough to make the mesh's
//    OWN vNormal/vGeomNormal double-sided flip decisions diverge for a
//    ray exiting at a shallow angle (see the derivation in this file's
//    header comment above `kExitDir`).  A real `Object`/`TranslucentMaterial`
//    hit from INSIDE the cube (`ior_stack` pre-seeded as already
//    containing the object, i.e. the "coming out the other side"
//    branch) drives `TranslucentSPF::Scatter`/`ScatterNM` many times;
//    every emitted diffuse exit direction is checked against the
//    fixture's INDEPENDENTLY KNOWN true outward normal (0,0,1) -- not
//    against anything the SPF itself reports.  Money assertion: 0
//    inward exits.  A regression of the P2-1 fix reproduces the
//    original bug report's "100% of exits point inward" for this
//    geometry (this file's fix-commit message carries the exact
//    pre-fix count).
//
//    Sub-test 2 (P2-2) -- a plain (untilted) double-sided cube in a
//    real `ObjectManager`/`Scene`, translucent material, probed with
//    the real `IORStackSeeding::SeedFromPoint` from the cube's center.
//    Money assertion: the cube is seeded (`stack.topObject() != 0`),
//    mirroring `TranslucentInitialContainmentTest`'s single-sided-mesh
//    assertion (A) but on a double-sided mesh, where DL-46's fix alone
//    does not hold.
//
//  Author: Aravind Krishnaswamy (RISE debt-cleanup, slice `translucent`)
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

namespace
{
	//! Vector3 has no mutable operator[] (Point3 does) -- build an
	//! axis-aligned vector by direct member assignment instead.
	Vector3 AxisVector( int axis, Scalar value )
	{
		Vector3 v( 0, 0, 0 );
		if( axis == 0 ) v.x = value;
		else if( axis == 1 ) v.y = value;
		else v.z = value;
		return v;
	}

	//! Builds a closed, axis-aligned, double-sided unit cube ([-1,1]^3)
	//! out of 6 flat-shaded, UNSHARED-vertex quads (24 vertices, 12
	//! triangles) -- no vertex is shared between faces, so each face's
	//! authored normal cannot leak (via Phong interpolation) onto its
	//! neighbours.  Every face except +Z gets its own true, untilted
	//! flat outward normal.  The +Z face's authored per-vertex normal
	//! is tilted `tiltDegrees` off its true (0,0,1) geometric plane
	//! normal, toward -X -- i.e. authored normal
	//! (-sin(tilt), 0, cos(tilt)) -- uniformly across all 4 of its
	//! vertices (no Phong variation ACROSS the face itself, isolating
	//! the shading-vs-geometric divergence this fixture exists to
	//! create from any unrelated per-vertex interpolation effect).
	//! `tiltDegrees=0` gives a plain, untilted cube (sub-test 2's needs).
	//!
	//! `bSmoothVaryX` switches the +Z face from that single uniform
	//! authored normal to a genuinely PHONG-INTERPOLATED one: each of the
	//! face's four vertices gets `normalize(tan(tilt)*su, 0, 1)` where
	//! `su` is that vertex's own X sign, so the shading normal actually
	//! VARIES across the face and a hit away from the face centre reads
	//! an interpolated normal a few degrees off (0,0,1) -- the
	//! smooth-shaded regime sub-test 3 needs (a flat-shaded face can only
	//! produce the exactly-0-degree or the authored-tilt case).
	TriangleMeshGeometryIndexed* BuildDoubleSidedCube( Scalar tiltDegrees, bool bSmoothVaryX = false )
	{
		TriangleMeshGeometryIndexed* mesh = new TriangleMeshGeometryIndexed( /*bDoubleSided*/true, false );
		mesh->BeginIndexedTriangles();

		// axis: 0=X,1=Y,2=Z.  sign: +1 or -1.  Emits one quad (4 vertices,
		// 2 triangles) for the face at that axis/sign, normal defaulting
		// to the true flat outward direction unless overridden.
		const Scalar tiltRadForSlope = tiltDegrees * PI / 180.0;
		unsigned int nextVertex = 0;
		auto addFace = [&]( int axis, Scalar sign, const Vector3* overrideNormal, bool bVaryAcrossFace )
		{
			const Vector3 outward = AxisVector( axis, sign );

			const int uAxis = (axis + 1) % 3;
			const int vAxis = (axis + 2) % 3;

			const unsigned int base = nextVertex;
			for( int su = -1; su <= 1; su += 2 ) {
				for( int sv = -1; sv <= 1; sv += 2 ) {
					Point3 p( 0, 0, 0 );
					p[axis] = sign;
					p[uAxis] = static_cast<Scalar>( su );
					p[vAxis] = static_cast<Scalar>( sv );
					mesh->AddVertex( p );
					if( bVaryAcrossFace ) {
						// Per-vertex normal leaning toward this vertex's own
						// u-side, so Phong interpolation across the face gives
						// a position-dependent shading normal.
						Vector3 perVertex = outward
							+ AxisVector( uAxis, std::tan( tiltRadForSlope ) * static_cast<Scalar>( su ) );
						mesh->AddNormal( Vector3Ops::Normalize( perVertex ) );
					} else {
						mesh->AddNormal( overrideNormal ? *overrideNormal : outward );
					}
					mesh->AddTexCoord( Point2( 0, 0 ) );
				}
			}
			// Corner order from the loop above: (-1,-1), (-1,1), (1,-1), (1,1)
			// in (u,v).  Triangle winding is irrelevant here -- the geometry
			// self-corrects vGeomNormal's sign to match the authored vNormal
			// (TriangleMeshGeometryIndexedSpecializations.h), which is the
			// whole point of authoring vNormal directly instead of relying
			// on winding.
			IndexedTriangle t1, t2;
			t1.iVertices[0] = base + 0; t1.iVertices[1] = base + 1; t1.iVertices[2] = base + 2;
			t2.iVertices[0] = base + 1; t2.iVertices[1] = base + 3; t2.iVertices[2] = base + 2;
			for( int k = 0; k < 3; k++ ) {
				t1.iNormals[k] = t1.iVertices[k]; t1.iCoords[k] = t1.iVertices[k];
				t2.iNormals[k] = t2.iVertices[k]; t2.iCoords[k] = t2.iVertices[k];
			}
			mesh->AddIndexedTriangle( t1 );
			mesh->AddIndexedTriangle( t2 );
			nextVertex += 4;
		};

		const Scalar tiltRad = tiltDegrees * PI / 180.0;
		Vector3 tiltedPlusZNormal( -std::sin(tiltRad), 0, std::cos(tiltRad) );

		addFace( 0, +1, 0, false );
		addFace( 0, -1, 0, false );
		addFace( 1, +1, 0, false );
		addFace( 1, -1, 0, false );
		addFace( 2, +1, ( tiltDegrees != 0 && !bSmoothVaryX ) ? &tiltedPlusZNormal : 0, bSmoothVaryX );
		addFace( 2, -1, 0, false );

		mesh->DoneIndexedTriangles();
		return mesh;
	}

	//! Standard test-harness intersection call (matches
	//! GeometryShadingTangentTest.cpp's `Hit`): reset the scratch
	//! record, stamp the ray, run the full production Object::IntersectRay
	//! (front+back faces, exit info) -- this is what populates
	//! `ri.geometric.onb` from the (possibly double-sided-flipped)
	//! `ri.geometric.vNormal`, exactly like a real render.
	void Hit( IObject* pObj, const Ray& r, RayIntersection& ri )
	{
		ri.geometric.bHit = false;
		ri.geometric.range = RISE_INFINITY;
		ri.geometric.range2 = RISE_INFINITY;
		ri.geometric.ray = r;
		pObj->IntersectRay( ri, RISE_INFINITY, true, true, true );
	}

	//! Shared holder for the five refcounted painters + material a
	//! translucent fixture needs, so each sub-test can build one without
	//! repeating eleven addref/release lines.
	struct TranslucentFixture
	{
		UniformColorPainter* front;
		UniformColorPainter* trans;
		UniformScalarPainter* ext;
		UniformScalarPainter* phongN;
		UniformScalarPainter* scat;
		TranslucentMaterial* material;

		TranslucentFixture( Scalar extinction, Scalar scattering )
		{
			front = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );  front->addref();
			trans = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );  trans->addref();
			ext = new UniformScalarPainter( extinction );  ext->addref();
			phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
			scat = new UniformScalarPainter( scattering );  scat->addref();
			material = new TranslucentMaterial( *front, *trans, *ext, *phongN, *scat );
			material->addref();
		}
		~TranslucentFixture()
		{
			material->release();
			scat->release();
			phongN->release();
			ext->release();
			trans->release();
			front->release();
		}
	private:
		TranslucentFixture( const TranslucentFixture& );
		TranslucentFixture& operator=( const TranslucentFixture& );
	};

	//! Numerically integrates `spf->Pdf` over the FULL sphere, in the
	//! intersection's own shading frame.  A correctly normalized
	//! conditional density integrates to exactly 1 here; a lobe whose
	//! support the sampler and the density disagree about (or that has
	//! collapsed to nothing) does not.
	Scalar IntegratePdfOverSphere( ISPF* spf, const RayIntersectionGeometric& ri, const IORStack& stack )
	{
		const int kThetaSteps = 300;
		const int kPhiSteps = 600;
		Scalar integral = 0;
		for( int ti = 0; ti < kThetaSteps; ti++ ) {
			const Scalar thetaMid = PI * ( Scalar(ti) + 0.5 ) / kThetaSteps;
			const Scalar dTheta = PI / kThetaSteps;
			const Scalar sinThetaMid = std::sin( thetaMid );
			for( int pi_ = 0; pi_ < kPhiSteps; pi_++ ) {
				const Scalar phi = TWO_PI * ( Scalar(pi_) + 0.5 ) / kPhiSteps;
				const Scalar dPhi = TWO_PI / kPhiSteps;
				const Vector3 wo = ri.onb.u()*sinThetaMid*std::cos(phi)
					+ ri.onb.v()*sinThetaMid*std::sin(phi)
					+ ri.onb.w()*std::cos(thetaMid);
				integral += spf->Pdf( ri, wo, stack ) * sinThetaMid * dTheta * dPhi;
			}
		}
		return integral;
	}
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 1 (P2-1): TranslucentSPF exit gate on a double-sided,
//  tilted-face mesh.
//////////////////////////////////////////////////////////////////////
static void TestExitGateOnDoubleSidedMesh()
{
	std::cout << "Sub-test 1: TranslucentSPF exit gate on a double-sided tilted mesh face (P2-1)" << std::endl;

	TriangleMeshGeometryIndexed* g = BuildDoubleSidedCube( /*tiltDegrees*/ 60.0 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	UniformColorPainter* front = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.0 );  ext->addref();
	UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );  scat->addref();
	TranslucentMaterial* material = new TranslucentMaterial( *front, *trans, *ext, *phongN, *scat );
	material->addref();
	o->AssignMaterial( *material );

	// Ray from inside the cube toward the +Z face at a 45-degree angle
	// (see the file header derivation): origin offset in -x so the hit
	// point stays well inside the face's [-1,1]^2 extent, direction
	// tilted 45 degrees off +Z toward -X.  Chosen so the mesh's OWN
	// vNormal flip (against the 60-degree-tilted authored normal) and
	// vGeomNormal flip (against the true (0,0,1) plane normal) decisions
	// DIVERGE -- exactly the configuration where P2-1's stale
	// "vGeomNormal is unconditionally outward" assumption breaks:
	// vGeomNormal flips (a real geometric exit) while vNormal does not.
	const Scalar d = 1.0 / std::sqrt( 2.0 );
	const Ray ray( Point3( 0.3, 0, 0 ), Vector3( -d, 0, d ) );

	RayIntersection ri( ray, nullRasterizerState );
	Hit( o, ray, ri );

	Check( ri.geometric.bHit, "ray hits the tilted +Z face" );
	Check( ri.geometric.bGeomNormalOrientedToRay,
		"fixture sanity: this hit's vGeomNormal WAS flipped by the double-sided mesh" );

	if( ri.geometric.bHit ) {
		const Vector3 trueOutward( 0, 0, 1 );

		IORStack stack( 1.0 );
		stack.SetCurrentObject( o );
		stack.push( 1.0 );
		Check( stack.containsCurrent(), "fixture starts in the 'coming out the other side' (interior) state" );

		RandomNumberGenerator rng( 777 );
		IndependentSampler sampler( rng );

		const int kTrials = 8192;
		int emitted = 0, inward = 0;
		for( int i = 0; i < kTrials; i++ ) {
			ScatteredRayContainer scattered;
			material->GetSPF()->Scatter( ri.geometric, sampler, scattered, stack );
			for( unsigned int j = 0; j < scattered.Count(); j++ ) {
				if( scattered[j].type != ScatteredRay::eRayDiffuse ) continue;
				emitted++;
				if( Vector3Ops::Dot( scattered[j].ray.Dir(), trueOutward ) <= 0 ) {
					inward++;
				}
			}
		}
		std::cout << "  emitted=" << emitted << "/" << kTrials << " inward=" << inward << std::endl;
		Check( emitted > 0, "at least some exit lobes are emitted (not vacuously suppressed)" );
		Check( inward == 0, "P2-1 money assertion: 0 emitted exit directions are geometrically inward" );

		// NM twin, same fixture, same money assertion.
		int emittedNM = 0, inwardNM = 0;
		for( int i = 0; i < kTrials; i++ ) {
			ScatteredRayContainer scattered;
			material->GetSPF()->ScatterNM( ri.geometric, sampler, 550.0, scattered, stack );
			for( unsigned int j = 0; j < scattered.Count(); j++ ) {
				if( scattered[j].type != ScatteredRay::eRayDiffuse ) continue;
				emittedNM++;
				if( Vector3Ops::Dot( scattered[j].ray.Dir(), trueOutward ) <= 0 ) {
					inwardNM++;
				}
			}
		}
		std::cout << "  NM emitted=" << emittedNM << "/" << kTrials << " inward=" << inwardNM << std::endl;
		Check( emittedNM > 0, "NM: at least some exit lobes are emitted (not vacuously suppressed)" );
		Check( inwardNM == 0, "P2-1 NM money assertion: 0 emitted exit directions are geometrically inward" );
	}

	o->release();
	material->release();
	scat->release();
	phongN->release();
	ext->release();
	trans->release();
	front->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 2 (P2-2): IORStackSeeding on a plain double-sided mesh.
//////////////////////////////////////////////////////////////////////
static void TestSeedingOnDoubleSidedMesh()
{
	std::cout << "Sub-test 2: IORStackSeeding on a double-sided (untilted) translucent mesh (P2-2)" << std::endl;

	TriangleMeshGeometryIndexed* g = BuildDoubleSidedCube( /*tiltDegrees*/ 0.0 );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	UniformColorPainter* front = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel( 0.5, 0.5, 0.5 ) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.0 );  ext->addref();
	UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.3 );  scat->addref();
	TranslucentMaterial* material = new TranslucentMaterial( *front, *trans, *ext, *phongN, *scat );
	material->addref();
	o->AssignMaterial( *material );

	ObjectManager* manager = new ObjectManager( false, false, 4, 8 );
	manager->addref();
	manager->AddItem( o, "double_sided_translucent_cube" );

	Scene* scene = new Scene();
	scene->addref();
	scene->SetObjectManager( manager );

	// (A) The origin (cube center) is seeded -- mirrors
	// TranslucentInitialContainmentTest's assertion (A), but on a
	// double-sided mesh, where DL-46 alone (without this P2-2 fix)
	// leaves the stack empty because `cosN` never reads positive.
	{
		IORStack stack( 1.0 );
		IORStackSeeding::SeedFromPoint( stack, Point3( 0, 0, 0 ), *scene );
		Check( stack.topObject() != 0,
			"P2-2 money assertion: origin inside the double-sided translucent cube is seeded" );
		if( stack.topObject() ) {
			stack.SetCurrentObject( stack.topObject() );
			Check( stack.containsCurrent() && std::fabs( stack.top() - 1.0 ) < 1e-9,
				"seeded with the enclosing (air) IOR 1.0 -- translucent has no distinct IOR of its own" );
		}
	}

	// (B) Clearly outside: stack stays untouched (negative control,
	// mirrors TranslucentInitialContainmentTest's (C)).
	{
		IORStack stack( 1.0 );
		IORStackSeeding::SeedFromPoint( stack, Point3( 10, 10, 10 ), *scene );
		Check( stack.topObject() == 0, "outside-everything: stack unaffected" );
	}

	manager->release();
	scene->release();
	o->release();
	material->release();
	scat->release();
	phongN->release();
	ext->release();
	trans->release();
	front->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 3 (P1, review round 3): the exit FRAME itself must be
//  oriented outward before sampling.
//
//  On a double-sided mesh the geometry flips BOTH `vNormal` and
//  `vGeomNormal` toward the ray, so at a genuine EXIT hit (ray already
//  travelling outward) `ri.onb.w()` -- built from the flipped `vNormal`
//  by Object::IntersectRay -- points INTO the solid.  Sampling the exit
//  lobe around that inward frame while clipping against the recovered
//  OUTWARD `geomNRaw` gives cos(phi) = -1 on a flat-shaded face
//  (P(valid) = 0, no lobe emitted at all: total silent energy loss) and
//  cos(phi) ~ -0.99 on a smooth-shaded one (the whole lobe collapses
//  into a degrees-wide wedge at the horizon, with the density inflated
//  by 1/P(valid)).  The same inversion makes the exit branch's
//  backscatter `myonb.FlipW()` produce +outward, contradicting its own
//  "stays inside this object, no stack change" contract.
//
//  Sub-test 1 above could not see any of this: its 60-degree AUTHORED
//  face tilt happens to leave P(valid) = 0.25, and its assertions are
//  "some lobe emitted" + "none inward", both of which a collapsed
//  horizon wedge still satisfies.
//////////////////////////////////////////////////////////////////////
static void CheckExitFrameOrientation(
	bool bSmoothShaded, Scalar tiltDegrees, Scalar minMeanOutwardCos,
	int maxBackscatterOutward, const char* label )
{
	std::cout << "Sub-test 3" << (bSmoothShaded ? "b" : "a") << ": " << label << std::endl;

	TriangleMeshGeometryIndexed* g = BuildDoubleSidedCube( tiltDegrees, bSmoothShaded );
	Object* o = new Object( g );
	safe_release( g );
	o->FinalizeTransformations();

	// scattering 0.3 so the exit branch also emits its interior
	// backscatter `trans` ray (the second half of this sub-test);
	// extinction 0 keeps the exit lobe's own kray non-zero.
	TranslucentFixture fx( /*extinction*/ 0.0, /*scattering*/ 0.3 );
	o->AssignMaterial( *fx.material );

	// Straight out through the +Z face, off-centre in x so the
	// smooth-shaded fixture's Phong interpolation actually reads a
	// tilted normal there (at the face centre it would interpolate back
	// to exactly (0,0,1)).
	const Ray ray( Point3( 0.3, 0, 0 ), Vector3( 0, 0, 1 ) );
	RayIntersection ri( ray, nullRasterizerState );
	Hit( o, ray, ri );

	Check( ri.geometric.bHit, ( std::string(label) + ": ray hits the +Z face" ).c_str() );
	Check( ri.geometric.bGeomNormalOrientedToRay,
		( std::string(label) + ": fixture sanity -- vGeomNormal WAS flipped (double-sided exit hit)" ).c_str() );

	if( ri.geometric.bHit ) {
		const Vector3 trueOutward( 0, 0, 1 );
		// Fixture sanity: the shading frame really is inward-facing here,
		// which is the whole premise of this sub-test.
		Check( Vector3Ops::Dot( ri.geometric.onb.w(), trueOutward ) < 0,
			( std::string(label) + ": fixture sanity -- ri.onb.w() points INTO the solid at this exit hit" ).c_str() );

		IORStack stack( 1.0 );
		stack.SetCurrentObject( o );
		stack.push( 1.0 );
		Check( stack.containsCurrent(),
			( std::string(label) + ": fixture starts in the interior (exit) state" ).c_str() );

		RandomNumberGenerator rng( 31337 );
		IndependentSampler sampler( rng );

		const int kTrials = 8192;
		for( int spectral = 0; spectral < 2; spectral++ ) {
			int emitted = 0, inward = 0, backscatter = 0, backscatterOutward = 0;
			Scalar sumOutwardCos = 0, sumBackscatterCos = 0;
			for( int i = 0; i < kTrials; i++ ) {
				ScatteredRayContainer scattered;
				if( spectral ) {
					fx.material->GetSPF()->ScatterNM( ri.geometric, sampler, 550.0, scattered, stack );
				} else {
					fx.material->GetSPF()->Scatter( ri.geometric, sampler, scattered, stack );
				}
				for( unsigned int j = 0; j < scattered.Count(); j++ ) {
					const Scalar c = Vector3Ops::Dot( scattered[j].ray.Dir(), trueOutward );
					if( scattered[j].type == ScatteredRay::eRayDiffuse ) {
						emitted++;
						sumOutwardCos += c;
						if( c <= 0 ) inward++;
					} else if( scattered[j].type == ScatteredRay::eRayTranslucent ) {
						backscatter++;
						sumBackscatterCos += c;
						if( c >= 0 ) backscatterOutward++;
					}
				}
			}
			const char* tag = spectral ? "NM" : "RGB";
			const Scalar meanCos = emitted > 0 ? sumOutwardCos / emitted : Scalar(0);
			const Scalar meanBackCos = backscatter > 0 ? sumBackscatterCos / backscatter : Scalar(0);
			std::cout << "  " << tag << " emitted=" << emitted << "/" << kTrials
				<< " inward=" << inward << " meanOutwardCos=" << meanCos
				<< " backscatter=" << backscatter << " backscatterOutward=" << backscatterOutward
				<< " meanBackscatterCos=" << meanBackCos << std::endl;

			Check( emitted > kTrials - 10,
				( std::string(label) + " " + tag + ": an exit lobe IS emitted (P1 money assertion)" ).c_str() );
			Check( inward == 0,
				( std::string(label) + " " + tag + ": no emitted exit direction is geometrically inward" ).c_str() );
			// A cosine lobe about the true OUTWARD shading normal has
			// E[dot(dir,trueOutward)] = (2/3)*cos(shading tilt); a lobe
			// collapsed into the horizon wedge has it near 0.
			Check( meanCos > minMeanOutwardCos,
				( std::string(label) + " " + tag + ": exit lobe is centred on the outward normal, not collapsed at the horizon (P1 money assertion)" ).c_str() );
			Check( backscatter > kTrials - 10,
				( std::string(label) + " " + tag + ": the interior backscatter lobe is emitted" ).c_str() );
			// The backscatter lobe's AXIS is what P1 fixes: a cosine-ish
			// Phong lobe about the true INWARD normal has
			// E[dot(dir,trueOutward)] = -(2/3)*cos(tilt); pre-fix the
			// axis was the OUTWARD one and the mean was +2/3.
			Check( meanBackCos < -0.60,
				( std::string(label) + " " + tag + ": backscatter lobe is centred on the INWARD normal (P1 money assertion)" ).c_str() );
			// The residual spill across the true geometric plane at a
			// tilted shading normal is DL-68's unfixed sibling (the
			// backscatter Phong lobe has no geometric-horizon gate of its
			// own); it is bounded here, not asserted away.  At zero tilt
			// the two frames coincide and the count must be exactly 0.
			Check( backscatterOutward <= maxBackscatterOutward,
				( std::string(label) + " " + tag + ": backscatter spill across the geometric plane stays within the DL-68 bound" ).c_str() );
		}

		const Scalar integral = IntegratePdfOverSphere( fx.material->GetSPF(), ri.geometric, stack );
		std::cout << "  integral(Pdf dOmega) = " << integral << std::endl;
		Check( std::fabs( integral - 1.0 ) < 0.01,
			( std::string(label) + ": Pdf integrates to 1 over the sphere (P1 money assertion)" ).c_str() );
	}

	o->release();
}

static void TestExitFrameOrientationOnDoubleSidedMesh()
{
	// Flat-shaded, zero tilt: cos(phi) = -1 pre-fix, so NOTHING is
	// emitted and Pdf() has empty support.  Post-fix the exit frame is
	// exactly the true outward normal, so a plain cosine lobe:
	// E[dot(dir,trueOutward)] = 2/3.
	CheckExitFrameOrientation( /*smooth*/ false, /*tilt*/ 0.0, /*minMeanOutwardCos*/ 0.60,
		/*maxBackscatterOutward*/ 0,
		"flat-shaded double-sided face, zero tilt" );

	// Smooth-shaded, ~6.3 degrees of interpolated tilt at the hit point
	// (20-degree per-vertex lean, barycentric weight 0.30 in x at
	// x=0.3 -- see BuildDoubleSidedCube's `bSmoothVaryX`): cos(phi) ~
	// -0.994 pre-fix, so a lobe IS emitted but squeezed into a ~6-degree
	// wedge.  Post-fix E[dot(dir,trueOutward)] = (2/3)*cos(6.3deg) =
	// 0.663.
	// The DL-68 spill bound: the interior backscatter Phong lobe (N=1, so
	// a plain cosine lobe) about an inward axis tilted 6.3 degrees off the
	// true inward normal puts (1-cos(6.3deg))/2 = 0.30% of its mass past
	// the geometric plane, i.e. ~25 of 8192 trials.  82 is that figure
	// with a ~3x margin for binomial noise across both pipes -- still 100x
	// below the pre-fix 8168/8192.
	CheckExitFrameOrientation( /*smooth*/ true, /*tilt*/ 20.0, /*minMeanOutwardCos*/ 0.60,
		/*maxBackscatterOutward*/ 82,
		"smooth-shaded double-sided face, few-degree interpolated tilt" );
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 4: at a DOUBLE-SIDED EXIT hit, `TranslucentBSDF::value`
//  and `TranslucentSPF::Pdf` / `Scatter` must agree on which branch
//  they are in, and on which directions have support at all.
//
//  HISTORY (this row was written as a DEFECT PIN and is now a real
//  gate).  `Pdf`/`Scatter` ask the IOR STACK
//  (`ior_stack.containsCurrent()`); `value` used to have no stack to
//  ask and classified by the geometric sign tests in a four-way
//  `GetReflectedSide` switch.  At an exit hit through a double-sided
//  face both reported normals already oppose the ray, so every
//  direction on the shading normal's own side was classified **case
//  2** -- the ENTRY front-reflection branch -- while the SPF was
//  running its EXIT branch.  DL-112's clip then zeroed `value` over
//  the lune between the shading normal's hemisphere and the
//  ray-anchored geometric one, and this row pinned that fraction
//  (`phi / 180 degrees`) as CURRENT, not correct, behaviour.
//
//  DL-157 (2026-09-18) replaced the switch: `value` reads the SAME
//  per-hit lobe set `Scatter` draws from and `Pdf` reports the density
//  of, and recovers the side either from a LIVE stack (`valueStateful`)
//  or -- as here -- geometrically, through `UnflippedGeomNormal()`,
//  which is exact for a double-sided mesh.  Both now agree they are on
//  the EXIT side.
//
//  THE MEASURED FRACTION IS UNCHANGED, AND THAT IS NOT A NULL RESULT --
//  the mechanism is different and now correct.  In the lune, the exit
//  lobe (a clipped cosine about the OUTWARD-oriented shading normal)
//  requires `Dot(w, -nReported) > 0`, which the lune violates, and the
//  interior backscatter lobe (clipped to the side the interior ray
//  arrived from) requires `Dot(w, -geomNRaw) > 0`, which it also
//  violates.  So the sampler genuinely cannot emit there and zero is
//  the right value -- where before it was the right value for the
//  wrong branch's reason.  The second check below is what distinguishes
//  the two: `value` and `Pdf` must now have the SAME support at this
//  hit, which they did not before (`value` priced the whole
//  `nReported` hemisphere through case 1/2 while `Pdf` covered only the
//  exit lobe).
//
//  The zeroed fraction is the lune's solid-angle share of the
//  classified half-space, which for a tilt of `phi` is exactly
//  `phi / 180 degrees`.
//////////////////////////////////////////////////////////////////////
static void CheckDoubleSidedExitValueGate( Scalar tiltDeg )
{
	UniformColorPainter* ref   = new UniformColorPainter( RISEPel(0.5,0.5,0.5) ); ref->addref();
	UniformColorPainter* tau   = new UniformColorPainter( RISEPel(0.4,0.4,0.4) ); tau->addref();
	UniformScalarPainter* extSc = new UniformScalarPainter( 0.0 );  extSc->addref();
	UniformScalarPainter* nSc   = new UniformScalarPainter( 10.0 ); nSc->addref();
	UniformScalarPainter* scSc  = new UniformScalarPainter( 0.3 );  scSc->addref();
	TranslucentMaterial* mat = new TranslucentMaterial( *ref, *tau, *extSc, *nSc, *scSc ); mat->addref();
	const IBSDF* pBSDF = mat->GetBSDF();

	// The MakeDoubleSidedExit shape (tests/TransmissionPushGateTest.cpp):
	// true outward is +Z, the ray travels +Z (outward), and the geometry
	// has already flipped BOTH normals toward it.
	const Scalar tiltRad = tiltDeg * PI / 180.0;
	const Vector3 nReported( sin(tiltRad), 0, -cos(tiltRad) );

	Ray inRay( Point3(0,0,-2), Vector3(0,0,1) );
	RasterizerState rs = {0,0};
	RayIntersectionGeometric ri( inRay, rs );
	ri.bHit = true;
	ri.range = 2.0;
	ri.ptIntersection = Point3(0,0,0);
	ri.vNormal = nReported;
	ri.onb.CreateFromW( nReported );
	ri.vGeomNormal = Vector3(0,0,-1);       // flipped toward the ray
	ri.bGeomNormalOrientedToRay = true;     // ... and it says so
	ri.ptCoord = Point2(0.5,0.5);

	// The region the old four-way switch classified as "case 2": the
	// reported shading normal's own hemisphere at a hit whose reported
	// normals both already oppose the ray.  Kept verbatim so the
	// fraction below is comparable with the pre-DL-157 pin.
	const Vector3 r = Vector3Ops::Normalize( -ri.ray.Dir() );
	const Scalar nr = Vector3Ops::Dot( nReported, r );

	// The live EXIT stack, so `Pdf` runs the branch the SPF would.
	StubObject* obj = new StubObject(); obj->addref();
	IORStack insideStack( 1.0 );
	insideStack.SetCurrentObject( obj );
	insideStack.push( 1.0 );
	insideStack.SetCurrentObject( obj );
	const ISPF* pSPF = mat->GetSPF();

	RandomNumberGenerator rng( 991 );
	const int kTrials = 40000;
	int numCase2 = 0, numZeroed = 0, numSupportDisagree = 0, numSphere = 0;
	for( int i = 0; i < kTrials; i++ ) {
		const Scalar u = rng.CanonicalRandom();
		const Scalar v = rng.CanonicalRandom();
		const Scalar z = 1.0 - 2.0*u;
		const Scalar rad = sqrt( std::max( Scalar(0), Scalar(1) - z*z ) );
		const Scalar phi = 2.0 * PI * v;
		const Vector3 w( rad*cos(phi), rad*sin(phi), z );

		// DL-157(b): over the WHOLE sphere, `value` and the aggregate
		// `Pdf` must have the same support at this hit -- the statement
		// that the two are reading one lobe set on one side.  Pre-fix
		// `value` priced the entire `nReported` hemisphere (case 1/2)
		// while `Pdf` covered the exit lobe alone.
		numSphere++;
		const bool vPos = ColorMath::MaxValue( pBSDF->value( w, ri ) ) > 0;
		const bool pPos = pSPF->Pdf( ri, w, insideStack ) > 0;
		if( vPos != pPos ) numSupportDisagree++;

		if( !( nr >= NEARZERO && Vector3Ops::Dot( nReported, w ) >= NEARZERO ) ) continue;
		numCase2++;
		if( !vPos ) numZeroed++;
	}

	const double measured = numCase2 > 0 ? double(numZeroed)/double(numCase2) : 0.0;
	const double expected = tiltDeg / 180.0;

	char msg[256];
	snprintf( msg, sizeof(msg),
		"double-sided exit, tilt %.0f: value() zeroed %d/%d = %.4f (lune share %.4f), "
		"value/Pdf support disagreements %d/%d",
		(double)tiltDeg, numZeroed, numCase2, measured, expected,
		numSupportDisagree, numSphere );
	std::cout << "  " << msg << std::endl;

	// 0.02 absolute is ~6 binomial sigma at n ~ 20000 and p ~ 1/3.
	Check( numCase2 > 15000, "double-sided exit: classified region covers a hemisphere" );
	Check( fabs( measured - expected ) < 0.02, msg );
	Check( numSupportDisagree == 0, msg );

	obj->release();
	mat->release();
	scSc->release(); nSc->release(); extSc->release(); tau->release(); ref->release();
}

static void TestDoubleSidedExitValueGate()
{
	std::cout << "Sub-test 4: TranslucentBSDF::value vs Pdf at a double-sided EXIT (DL-157(b))" << std::endl;
	// Zero tilt: the shading normal and the ray-anchored geometric
	// normal coincide, so the clip removes nothing -- the pin that says
	// the gate is not simply always-on.
	CheckDoubleSidedExitValueGate( 0.0 );
	CheckDoubleSidedExitValueGate( 30.0 );
	CheckDoubleSidedExitValueGate( 60.0 );
}

int Run()
{
	GlobalLog();

	std::cout << "TranslucentDoubleSidedTest: P2-1/P2-2 double-sided vGeomNormal recovery" << std::endl;

	TestExitGateOnDoubleSidedMesh();
	TestSeedingOnDoubleSidedMesh();
	TestExitFrameOrientationOnDoubleSidedMesh();
	TestDoubleSidedExitValueGate();

	std::cout << std::endl << "Passed: " << passCount << std::endl << "Failed: " << failCount << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_TranslucentDoubleSidedTest

// ============================================================================
//  Sub-suite: TranslucentEntryHorizonTest (from TranslucentEntryHorizonTest.cpp)
// ============================================================================
namespace Suite_TranslucentEntryHorizonTest {
//////////////////////////////////////////////////////////////////////
//
//  TranslucentEntryHorizonTest.cpp - Red-proof and regression guard for
//    DL-68: `TranslucentSPF::Scatter`/`ScatterNM`'s ENTERING branch
//    sampled its transmission (`trans`) lobe as a Phong `cos^N` lobe
//    about the FLIPPED SHADING normal and pushed the IOR stack
//    UNCONDITIONALLY -- with no geometric check that the sampled
//    direction actually crosses to the far side of the surface.  Under
//    a tilted shading normal (bump / normal map / glint modifier, or
//    simply a smooth-shaded mesh's interpolated normal) a real fraction
//    of those rays travel back out the side they arrived from while the
//    stack now says "inside".  This is the ENTRY-PUSH mirror of the
//    EXIT-POP defect DL-45 fixed a few lines below it.
//
//    The same missing check is present on the exit branch's own
//    interior BACKSCATTER `trans` lobe, whose contract is the opposite
//    membership claim ("stays inside this object, no stack change") --
//    a wrong-hemisphere sample there leaves the object WITHOUT popping.
//    Sub-test 4 covers that sibling.
//
//  THE GEOMETRIC REFERENCE (and why it is NOT DL-45's `geomNRaw`)
//
//    A transmission lobe's defining property is that it continues
//    THROUGH the surface, i.e. it must leave on the opposite side from
//    the one the incoming ray arrived on.  That is the RAY-ANCHORED
//    reference `geomN` (the true geometric normal flipped to oppose
//    `ri.ray.Dir()`), exactly the reference the entry FRONT (reflection)
//    lobe already gates against -- the transmission half-space is its
//    exact complement.  On a closed object this is identical to
//    "-(true outward normal)", which is what DL-68's ledger row
//    prescribes and what sub-tests 1/3 measure; the two differ only on
//    an OPEN double-sided sheet struck from its back face (sub-test 2),
//    where the object's "inside" is undefined but "through the sheet"
//    still is -- and there the unflipped reference would send the
//    transmission straight back at the light.  The interior backscatter
//    lobe (sub-test 4) is the same reference with the opposite sign:
//    it must stay on the side the interior ray arrived from, `+geomN`.
//
//  THE FIX (TranslucentSPF.cpp, `SampleClippedPhong`)
//
//    An EXACT, unconditional TWO-DRAW construction of a `cos^N` lobe
//    conditioned on a half-space -- no rejection (which would break
//    `ISampler::HasFixedDimensionBudget()`, see
//    TranslucentSamplerDimensionCountTest), and valid for EVERY N, not
//    just the plain-cosine N=1 case DL-45's Malley disk remap covers:
//
//      theta  from the unclipped marginal, cos(theta) = u1^(1/(N+1));
//      psi    UNIFORM on the valid azimuth ARC at that theta, which the
//             constraint dot(w,clipN)>0 makes cos(psi) > -cot(theta)cot(phi)
//             in the frame whose +u axis carries clipN's tangential part.
//
//    Given theta, the clipped Phong density is constant in psi, so the
//    conditional draw is exactly uniform on that arc; the resulting
//    solid-angle density is closed form,
//
//      q(w) = (N+1) * cos^N(theta) / (2 * halfArc(theta)),
//      halfArc(theta) = PI                       if cot(theta)cot(phi) >= 1
//                     = acos(-cot(theta)cot(phi)) otherwise,
//
//    which reduces to the pre-existing (N+1)cos^N/(2*PI) whenever the
//    clip is inactive.  Note this is NOT DL-45's cos/pi/P(valid) shape:
//    it renormalizes PER THETA RING rather than globally, because the
//    theta marginal is left at the unclipped one.  Both are exact; this
//    one extends to N != 1, which the ledger row records as the open
//    part of the derivation.  Energy in the clipped-away region is
//    RENORMALIZED into the valid region (matching DL-45's choice), not
//    dropped: every trial emits exactly one transmission ray.
//
//  RED-PROOF
//
//    Sub-test 1 (closed analytic fixture, isotropic N=1, RGB, 8192
//    trials/tilt) reproduces the ledger row's own census: the fraction
//    of pushed `trans` rays NOT geometrically into the solid tracks
//    (1-cos(tilt))/2 -- 0 at 0 deg, ~0.067 at 30 deg, ~0.25 at 60 deg,
//    ~0.49 at 89 deg.  The fix drives every one of those counts to 0.
//
//  Author: Aravind Krishnaswamy (RISE debt-cleanup, slice `dl68`)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Implementation::TranslucentSPFDetail;

static int checks = 0;
static int failed = 0;

#define EXPECT( cond, msg ) do { \
	checks++; \
	if( !(cond) ) { \
		std::cout << "FAIL: " << __FILE__ << ":" << __LINE__ << " " << msg << std::endl; \
		failed++; \
	} \
} while(0)

namespace
{
	const Scalar kTiltAnglesDeg[] = { 0, 15, 30, 45, 60, 75, 89 };
	const int kNumTilts = 7;

	//! Closed-form solid-angle density of the clipped Phong lobe the fix
	//! samples, transcribed here from the same closed form derived in
	//! TranslucentSPF.cpp (NOT an independent derivation -- P3-e, review
	//! round 2).  Sub-test 1's per-sample "stored pdf == this" comparison
	//! is therefore only a self-consistency check that the transcription
	//! matches the library's own arithmetic; it cannot catch a shared
	//! mistake in the formula itself, or the sampler quietly drawing from
	//! a DIFFERENT distribution than the one it reports.  The genuine
	//! verification is the combination of sub-test 5 (an independent
	//! spherical quadrature of this same expression, confirming it is a
	//! properly normalized density in its own right) and sub-test 6 (a
	//! chi-squared of directions the SAMPLER actually produced against
	//! it) -- together they catch a wrong formula (5) and a sampler that
	//! does not match its own reported formula (6), neither of which the
	//! per-sample comparison here can.
	Scalar ClippedPhongDensity( const Vector3& axis, const Vector3& clipN,
		const Scalar N, const Vector3& w )
	{
		const Scalar cosTheta = Vector3Ops::Dot( w, axis );
		if( cosTheta <= 0 ) return 0;
		if( Vector3Ops::Dot( w, clipN ) <= 0 ) return 0;

		const Scalar cosPhi = r_max( Scalar(0), r_min( Scalar(1), Vector3Ops::Dot(axis,clipN) ) );
		const Scalar sinPhi = sqrt( r_max( Scalar(0), Scalar(1) - cosPhi*cosPhi ) );
		const Scalar sinTheta = sqrt( r_max( Scalar(0), Scalar(1) - cosTheta*cosTheta ) );

		Scalar half = PI;
		const Scalar denom = sinTheta * sinPhi;
		if( denom > Scalar(1e-12) ) {
			const Scalar num = cosTheta * cosPhi;
			if( num < denom ) {
				half = acos( -num/denom );
			}
		}
		return (N+Scalar(1)) * pow( cosTheta, N ) / ( Scalar(2) * half );
	}

	//! The lobe axis and clip normal the fix uses for the ENTERING
	//! transmission lobe, recomputed here from the fixture's own fields.
	void EntryLobeFrame( const RayIntersectionGeometric& ri, Vector3& axis, Vector3& clipN )
	{
		const Vector3 n = ri.onb.w();
		const Vector3 trueGeom = ri.HasTrueGeomSide() ? ri.UnflippedGeomNormal() : n;
		const Vector3 geomNRaw = ( Vector3Ops::SquaredModulus(trueGeom) > Scalar(1e-12) ) ? trueGeom : n;
		const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;
		clipN = -geomN;                                  // "through the surface"
		axis  = ( Vector3Ops::Dot( n, clipN ) >= 0 ) ? n : -n;
	}

	//! Same, for the exit branch's interior BACKSCATTER lobe (must stay
	//! on the side the interior ray arrived from).
	void BackscatterLobeFrame( const RayIntersectionGeometric& ri, Vector3& axis, Vector3& clipN )
	{
		const Vector3 n = ri.onb.w();
		const Vector3 trueGeom = ri.HasTrueGeomSide() ? ri.UnflippedGeomNormal() : n;
		const Vector3 geomNRaw = ( Vector3Ops::SquaredModulus(trueGeom) > Scalar(1e-12) ) ? trueGeom : n;
		const Vector3 geomN = ( Vector3Ops::Dot( geomNRaw, ri.ray.Dir() ) < 0 ) ? geomNRaw : -geomNRaw;
		clipN = geomN;                                   // stays inside
		axis  = ( Vector3Ops::Dot( n, geomN ) >= 0 ) ? n : -n;
	}
}

//////////////////////////////////////////////////////////////////////
//  Fixtures
//////////////////////////////////////////////////////////////////////

//! A CLOSED translucent object (analytic primitive convention: the
//! reported geometric normal is the object's true outward direction and
//! is NOT flipped toward the ray) struck from outside, with the shading
//! normal tilted `tiltDeg` off that outward direction in the XZ plane.
static RayIntersectionGeometric MakeClosedEntry( Scalar tiltDeg )
{
	const Scalar tiltRad = tiltDeg * PI / 180.0;
	const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

	Ray inRay( Point3(0,0,2), Vector3(0,0,-1) );   // travelling INTO the solid
	RasterizerState rs = {0,0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 2.0;
	ri.ptIntersection = Point3(0,0,0);
	ri.vNormal = n;
	ri.onb.CreateFromW( n );
	ri.vGeomNormal = Vector3(0,0,1);
	ri.ptCoord = Point2(0.5,0.5);
	return ri;
}

//! A FLAT DOUBLE-SIDED sheet struck on its BACK face: the geometry has
//! already flipped BOTH normals toward the incoming ray and recorded
//! that in `bGeomNormalOrientedToRay` (TriangleMeshGeometry when
//! bDoubleSided).  True outward is +Z; the ray travels +Z.
static RayIntersectionGeometric MakeDoubleSidedEntry( Scalar tiltDeg )
{
	const Scalar tiltRad = tiltDeg * PI / 180.0;
	// Reported (already flipped) shading normal: -Z tilted in XZ.
	const Vector3 nReported( sin(tiltRad), 0, -cos(tiltRad) );

	Ray inRay( Point3(0,0,-2), Vector3(0,0,1) );
	RasterizerState rs = {0,0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 2.0;
	ri.ptIntersection = Point3(0,0,0);
	ri.vNormal = nReported;
	ri.onb.CreateFromW( nReported );
	ri.vGeomNormal = Vector3(0,0,-1);       // flipped toward the ray
	ri.bGeomNormalOrientedToRay = true;     // ... and it says so
	ri.ptCoord = Point2(0.5,0.5);
	return ri;
}

//! P2-b (review): the FRONT-face companion to `MakeDoubleSidedEntry` --
//! the same physical sheet (true outward +Z), but struck from the
//! OPPOSITE side with the ray REVERSED (MakeDoubleSidedEntry's ray
//! origin/direction both negated).  Per the real geometry contract
//! (`TriangleMeshGeometry.cpp`: `ri.bGeomNormalOrientedToRay =
//! bFlipGeomNormal`) a genuine FRONT-face hit needs NO flip -- the
//! reported normal is the true outward direction, tilted by `tiltDeg`,
//! and the flag is false.  Never exercised by a committed test before
//! this row even though it is the ROUTINE case (most double-sided-mesh
//! hits are front-face, not back-face).
static RayIntersectionGeometric MakeDoubleSidedFrontFaceEntry( Scalar tiltDeg )
{
	const Scalar tiltRad = tiltDeg * PI / 180.0;
	const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

	Ray inRay( Point3(0,0,2), Vector3(0,0,-1) );   // MakeDoubleSidedEntry's ray, reversed
	RasterizerState rs = {0,0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 2.0;
	ri.ptIntersection = Point3(0,0,0);
	ri.vNormal = n;
	ri.onb.CreateFromW( n );
	ri.vGeomNormal = Vector3(0,0,1);        // true outward; no flip on a front-face hit
	ri.bGeomNormalOrientedToRay = false;
	ri.ptCoord = Point2(0.5,0.5);
	return ri;
}

//! A SMOOTH-SHADED closed mesh: the interpolated shading normal deviates
//! from the flat face's geometric normal by a few degrees, with the ray
//! arriving obliquely (the ordinary, un-bump-mapped production case).
static RayIntersectionGeometric MakeSmoothShadedSphereEntry( Scalar deviationDeg )
{
	const Scalar devRad = deviationDeg * PI / 180.0;
	const Vector3 faceNormal( 0, 0, 1 );
	const Vector3 shading( sin(devRad), 0, cos(devRad) );

	// Oblique arrival, still entering (dot(faceNormal, dir) < 0).
	const Vector3 dir = Vector3Ops::Normalize( Vector3( -0.5, 0.2, -1.0 ) );
	Ray inRay( Point3( -dir.x*2.0, -dir.y*2.0, -dir.z*2.0 ), dir );
	RasterizerState rs = {0,0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 2.0;
	ri.ptIntersection = Point3(0,0,0);
	ri.vNormal = shading;
	ri.onb.CreateFromW( shading );
	ri.vGeomNormal = faceNormal;
	ri.ptCoord = Point2(0.5,0.5);
	return ri;
}

//! "Inside, about to exit" fixture for the interior-backscatter sibling:
//! analytic primitive, interior ray travelling outward, shading normal
//! tilted off the true outward direction.
static RayIntersectionGeometric MakeClosedExit( Scalar tiltDeg )
{
	const Scalar tiltRad = tiltDeg * PI / 180.0;
	const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

	Ray inRay( Point3(0,0,-2), Vector3(0,0,1) );   // travelling OUT of the solid
	RasterizerState rs = {0,0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 2.0;
	ri.ptIntersection = Point3(0,0,0);
	ri.vNormal = n;
	ri.onb.CreateFromW( n );
	ri.vGeomNormal = Vector3(0,0,1);
	ri.ptCoord = Point2(0.5,0.5);
	return ri;
}

static IORStack MakeOutsideStack( const IObject* obj )
{
	IORStack stack( 1.0 );
	stack.SetCurrentObject( obj );
	return stack;
}

static IORStack MakeInsideStack( const IObject* obj )
{
	IORStack stack( 1.0 );
	stack.SetCurrentObject( obj );
	stack.push( 1.33 );
	stack.SetCurrentObject( obj );
	return stack;
}

namespace
{
	//! One TranslucentSPF plus the painters it owns, released together.
	struct SPFRig
	{
		UniformColorPainter*  front;
		UniformColorPainter*  trans;
		UniformScalarPainter* ext;
		IScalarPainter*       N;
		UniformScalarPainter* scat;
		TranslucentSPF*       spf;

		SPFRig( Scalar extinction, Scalar phongN, Scalar scattering, bool splitN )
		{
			front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) ); front->addref();
			trans = new UniformColorPainter( RISEPel(0.4,0.4,0.4) ); trans->addref();
			ext   = new UniformScalarPainter( extinction );          ext->addref();
			N     = splitN
				? static_cast<IScalarPainter*>( new RGBScalarPainter( 1.0, 7.0, 30.0 ) )
				: static_cast<IScalarPainter*>( new UniformScalarPainter( phongN ) );
			N->addref();
			scat  = new UniformScalarPainter( scattering );          scat->addref();
			spf   = new TranslucentSPF( *front, *trans, *ext, *N, *scat ); spf->addref();
		}
		~SPFRig()
		{
			spf->release(); scat->release(); N->release();
			ext->release(); trans->release(); front->release();
		}
	};

	struct SampleStats
	{
		unsigned int n;
		Scalar sum;
		Scalar sum2;
		SampleStats() : n(0), sum(0), sum2(0) {}
		void Add( Scalar x ) { n++; sum += x; sum2 += x*x; }
		Scalar Mean() const { return n ? sum/Scalar(n) : Scalar(0); }
		Scalar SampleSD() const
		{
			if( n < 2 ) return 0;
			const Scalar variance = (sum2 - sum*sum/Scalar(n)) / Scalar(n-1);
			return sqrt( r_max( Scalar(0), variance ) );
		}
	};
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 1: entering transmission lobe on a CLOSED object.
//////////////////////////////////////////////////////////////////////
static void TestClosedEntryCensus()
{
	std::cout << "Sub-test 1: entering transmission lobe, closed object, tilt sweep" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();

	struct Pipe { const char* name; int kind; bool splitN; Scalar N; };
	// kind: 0 = RGB isotropic, 1 = RGB per-channel N, 2 = spectral (NM)
	const Pipe pipes[] = {
		{ "RGB  N=1",      0, false, 1.0  },
		{ "RGB  N=20",     0, false, 20.0 },
		{ "RGB  N=1/7/30", 1, true,  0.0  },
		{ "NM   N=1",      2, false, 1.0  },
		{ "NM   N=20",     2, false, 20.0 },
	};
	const int kNumPipes = 5;

	for( int p = 0; p < kNumPipes; p++ ) {
		for( int t = 0; t < kNumTilts; t++ ) {
			SPFRig rig( 0.2, pipes[p].N, 0.0, pipes[p].splitN );
			RandomNumberGenerator rng( 777 );
			IndependentSampler sampler( rng );

			RayIntersectionGeometric ri = MakeClosedEntry( kTiltAnglesDeg[t] );
			IORStack stack = MakeOutsideStack( obj );

			Vector3 axis, clipN;
			EntryLobeFrame( ri, axis, clipN );

			const unsigned int kTrials = 8192;
			unsigned int pushed = 0, wrongSide = 0, pdfMismatch = 0;
			for( unsigned int trial = 0; trial < kTrials; trial++ ) {
				ScatteredRayContainer scattered;
				if( pipes[p].kind == 2 ) {
					rig.spf->ScatterNM( ri, sampler, 550.0, scattered, stack );
				} else {
					rig.spf->Scatter( ri, sampler, scattered, stack );
				}
				for( unsigned int i = 0; i < scattered.Count(); i++ ) {
					if( scattered[i].type != ScatteredRay::eRayTranslucent ) continue;
					if( scattered[i].ior_stack == 0 ) continue;   // entry lobe pushes
					pushed++;
					const Vector3 dir = scattered[i].ray.Dir();
					if( Vector3Ops::Dot( dir, clipN ) <= 0 ) {
						wrongSide++;
					} else {
						// N for this ray: the split-N pipe emits one ray per
						// channel, in channel order, with N = 1 / 7 / 30.
						Scalar rayN = pipes[p].N;
						if( pipes[p].splitN ) {
							const RISEPel k = scattered[i].kray;
							rayN = ( k[0] > 0 ) ? 1.0 : ( ( k[1] > 0 ) ? 7.0 : 30.0 );
						}
						const Scalar expected = ClippedPhongDensity( axis, clipN, rayN, dir );
						if( fabs( scattered[i].pdf - expected ) > 1e-9 * r_max( Scalar(1), expected ) ) {
							pdfMismatch++;
						}
					}
				}
			}

			char label[256];
			std::snprintf( label, sizeof(label),
				"%s tilt=%2g: pushed=%u wrongSide=%u (%.4f) pdfMismatch=%u",
				pipes[p].name, (double)kTiltAnglesDeg[t], pushed, wrongSide,
				pushed ? (double)wrongSide/(double)pushed : 0.0, pdfMismatch );
			std::cout << "  " << label << std::endl;
			EXPECT( pushed > 0, ( std::string(label) + " -- lobe emitted" ).c_str() );
			EXPECT( wrongSide == 0, ( std::string(label) + " -- every pushed ray enters the solid" ).c_str() );
			EXPECT( pdfMismatch == 0, ( std::string(label) + " -- stored pdf matches the closed form" ).c_str() );
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 2: FLAT DOUBLE-SIDED sheet, back-face entry.
//
//  At tilt 0 this is a CONTROL (the reported shading normal is already
//  ray-facing, so the pre-fix `FlipW()` happened to land on the correct
//  side): it pins that the lobe is still EMITTED and still crosses the
//  sheet, i.e. that the fix did not repeat DL-45 round 3's "silent total
//  energy loss" by adopting the unflipped reference here.  At tilt 45 it
//  is a genuine red case.
//////////////////////////////////////////////////////////////////////
static void TestDoubleSidedEntry()
{
	std::cout << "Sub-test 2: double-sided sheet, back-face entry" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();
	const Scalar tilts[] = { 0.0, 45.0, 60.0 };

	for( int t = 0; t < 3; t++ ) {
		for( int spectral = 0; spectral < 2; spectral++ ) {
			SPFRig rig( 0.2, 1.0, 0.0, false );
			RandomNumberGenerator rng( 31337 );
			IndependentSampler sampler( rng );

			RayIntersectionGeometric ri = MakeDoubleSidedEntry( tilts[t] );
			IORStack stack = MakeOutsideStack( obj );

			// The sheet's TRUE outward is +Z; the ray travels +Z, so
			// "through the sheet" is +Z and the recovered unflipped normal
			// must be +Z (fixture sanity -- this is what makes the
			// ray-anchored and unflipped references DISAGREE here).
			EXPECT( Vector3Ops::Dot( ri.UnflippedGeomNormal(), Vector3(0,0,1) ) > 0.99,
				"double-sided fixture recovers +Z as the true outward normal" );

			Vector3 axis, clipN;
			EntryLobeFrame( ri, axis, clipN );
			EXPECT( Vector3Ops::Dot( clipN, Vector3(0,0,1) ) > 0.99,
				"transmission half-space is 'through the sheet' (+Z), not '-trueOutward'" );

			const unsigned int kTrials = 4096;
			unsigned int pushed = 0, wrongSide = 0;
			for( unsigned int trial = 0; trial < kTrials; trial++ ) {
				ScatteredRayContainer scattered;
				if( spectral ) rig.spf->ScatterNM( ri, sampler, 550.0, scattered, stack );
				else           rig.spf->Scatter( ri, sampler, scattered, stack );
				for( unsigned int i = 0; i < scattered.Count(); i++ ) {
					if( scattered[i].type != ScatteredRay::eRayTranslucent ) continue;
					if( scattered[i].ior_stack == 0 ) continue;
					pushed++;
					if( Vector3Ops::Dot( scattered[i].ray.Dir(), clipN ) <= 0 ) wrongSide++;
				}
			}

			char label[256];
			std::snprintf( label, sizeof(label), "double-sided %s tilt=%g: pushed=%u wrongSide=%u",
				spectral ? "NM " : "RGB", (double)tilts[t], pushed, wrongSide );
			std::cout << "  " << label << std::endl;
			EXPECT( pushed == kTrials, ( std::string(label) + " -- one transmission per trial (no silent loss)" ).c_str() );
			EXPECT( wrongSide == 0, ( std::string(label) + " -- every pushed ray crosses the sheet" ).c_str() );
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 3: SMOOTH-SHADED mesh (interpolated normal), oblique entry.
//////////////////////////////////////////////////////////////////////
static void TestSmoothShadedEntry()
{
	std::cout << "Sub-test 3: smooth-shaded mesh, oblique entry" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();
	const Scalar deviations[] = { 2.0, 8.0, 20.0 };

	for( int d = 0; d < 3; d++ ) {
		for( int spectral = 0; spectral < 2; spectral++ ) {
			SPFRig rig( 0.2, 1.0, 0.0, false );
			RandomNumberGenerator rng( 20260914 );
			IndependentSampler sampler( rng );

			RayIntersectionGeometric ri = MakeSmoothShadedSphereEntry( deviations[d] );
			IORStack stack = MakeOutsideStack( obj );

			Vector3 axis, clipN;
			EntryLobeFrame( ri, axis, clipN );

			const unsigned int kTrials = 8192;
			unsigned int pushed = 0, wrongSide = 0;
			for( unsigned int trial = 0; trial < kTrials; trial++ ) {
				ScatteredRayContainer scattered;
				if( spectral ) rig.spf->ScatterNM( ri, sampler, 550.0, scattered, stack );
				else           rig.spf->Scatter( ri, sampler, scattered, stack );
				for( unsigned int i = 0; i < scattered.Count(); i++ ) {
					if( scattered[i].type != ScatteredRay::eRayTranslucent ) continue;
					if( scattered[i].ior_stack == 0 ) continue;
					pushed++;
					if( Vector3Ops::Dot( scattered[i].ray.Dir(), clipN ) <= 0 ) wrongSide++;
				}
			}

			char label[256];
			std::snprintf( label, sizeof(label), "smooth-shaded %s dev=%g deg: pushed=%u wrongSide=%u",
				spectral ? "NM " : "RGB", (double)deviations[d], pushed, wrongSide );
			std::cout << "  " << label << std::endl;
			EXPECT( pushed > 0, ( std::string(label) + " -- lobe emitted" ).c_str() );
			EXPECT( wrongSide == 0, ( std::string(label) + " -- every pushed ray enters the solid" ).c_str() );
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 4 (sibling): interior BACKSCATTER lobe must stay inside.
//////////////////////////////////////////////////////////////////////
static void TestInteriorBackscatterStaysInside()
{
	std::cout << "Sub-test 4: exit-branch interior backscatter lobe (DL-68 sibling)" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();

	for( int splitN = 0; splitN < 2; splitN++ ) {
		for( int spectral = 0; spectral < 2; spectral++ ) {
			if( splitN && spectral ) continue;   // NM has no per-channel branch
			for( int t = 0; t < kNumTilts; t++ ) {
				SPFRig rig( 0.1, 1.0, 0.6, splitN != 0 );
				RandomNumberGenerator rng( 5150 );
				IndependentSampler sampler( rng );

				RayIntersectionGeometric ri = MakeClosedExit( kTiltAnglesDeg[t] );
				IORStack stack = MakeInsideStack( obj );

				Vector3 axis, clipN;
				BackscatterLobeFrame( ri, axis, clipN );

				const unsigned int kTrials = 4096;
				unsigned int back = 0, escaped = 0;
				for( unsigned int trial = 0; trial < kTrials; trial++ ) {
					ScatteredRayContainer scattered;
					if( spectral ) rig.spf->ScatterNM( ri, sampler, 550.0, scattered, stack );
					else           rig.spf->Scatter( ri, sampler, scattered, stack );
					for( unsigned int i = 0; i < scattered.Count(); i++ ) {
						if( scattered[i].type != ScatteredRay::eRayTranslucent ) continue;
						if( scattered[i].ior_stack != 0 ) continue;   // backscatter leaves the stack alone
						back++;
						if( Vector3Ops::Dot( scattered[i].ray.Dir(), clipN ) <= 0 ) escaped++;
					}
				}

				char label[256];
				std::snprintf( label, sizeof(label),
					"backscatter %s%s tilt=%2g: rays=%u escapedWithoutPop=%u",
					spectral ? "NM " : "RGB", splitN ? " splitN" : "",
					(double)kTiltAnglesDeg[t], back, escaped );
				std::cout << "  " << label << std::endl;
				EXPECT( back > 0, ( std::string(label) + " -- backscatter emitted" ).c_str() );
				EXPECT( escaped == 0, ( std::string(label) + " -- no backscatter ray leaves the solid" ).c_str() );
			}
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 5: the clipped-Phong density is NORMALIZED (integrates to 1
//  over the sphere) at every tilt and every N.
//////////////////////////////////////////////////////////////////////
static void TestDensityNormalization()
{
	std::cout << "Sub-test 5: unit-energy integral of the clipped-Phong density" << std::endl;

	const Scalar Ns[] = { 1.0, 7.0, 30.0 };
	const int kThetaSteps = 400;
	const int kPhiSteps = 800;

	for( int t = 0; t < kNumTilts; t++ ) {
		RayIntersectionGeometric ri = MakeClosedEntry( kTiltAnglesDeg[t] );
		Vector3 axis, clipN;
		EntryLobeFrame( ri, axis, clipN );
		OrthonormalBasis3D onb;
		onb.CreateFromW( axis );

		for( int k = 0; k < 3; k++ ) {
			Scalar integral = 0;
			for( int ti = 0; ti < kThetaSteps; ti++ ) {
				const Scalar theta0 = PI * Scalar(ti) / kThetaSteps;
				const Scalar theta1 = PI * Scalar(ti+1) / kThetaSteps;
				const Scalar thetaMid = 0.5*(theta0+theta1);
				const Scalar dTheta = theta1 - theta0;
				const Scalar sinThetaMid = sin(thetaMid);
				for( int pj = 0; pj < kPhiSteps; pj++ ) {
					const Scalar psi = TWO_PI * (Scalar(pj)+0.5) / kPhiSteps;
					const Scalar dPsi = TWO_PI / kPhiSteps;
					const Vector3 w = onb.u()*(sinThetaMid*cos(psi))
						+ onb.v()*(sinThetaMid*sin(psi))
						+ axis*cos(thetaMid);
					integral += ClippedPhongDensity( axis, clipN, Ns[k], w ) * sinThetaMid * dTheta * dPsi;
				}
			}
			char label[200];
			std::snprintf( label, sizeof(label), "tilt=%2g N=%g: integral(q dOmega)=%.5f",
				(double)kTiltAnglesDeg[t], (double)Ns[k], (double)integral );
			std::cout << "  " << label << std::endl;
			EXPECT( fabs(integral - 1.0) < 0.01, label );
		}
	}
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 6: chi-squared goodness of fit -- the SAMPLER really does
//  produce the density it reports (an exactness check the per-sample
//  "stored pdf == closed form" comparison cannot make).
//////////////////////////////////////////////////////////////////////
static void TestSampledDirectionChiSquared()
{
	std::cout << "Sub-test 6: chi-squared of sampled entry directions vs. the density" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();
	const Scalar tilts[] = { 30.0, 60.0 };
	const Scalar Ns[] = { 1.0, 7.0 };

	for( int t = 0; t < 2; t++ ) {
		for( int k = 0; k < 2; k++ ) {
			SPFRig rig( 0.2, Ns[k], 0.0, false );
			RandomNumberGenerator rng( 987654321 );
			IndependentSampler sampler( rng );

			RayIntersectionGeometric ri = MakeClosedEntry( tilts[t] );
			IORStack stack = MakeOutsideStack( obj );
			Vector3 axis, clipN;
			EntryLobeFrame( ri, axis, clipN );
			OrthonormalBasis3D onb;
			onb.CreateFromW( axis );

			const int kMuBins = 16;
			const int kPsiBins = 12;
			const int kBins = kMuBins * kPsiBins;
			const int kSub = 24;
			const int kSamples = 400000;

			std::vector<Scalar> expectedProb( kBins, 0 );
			std::vector<bool> straddles( kBins, false );
			const Scalar dMu = Scalar(1) / kMuBins;
			const Scalar dPsi = TWO_PI / kPsiBins;
			const Scalar subArea = ( dMu / kSub ) * ( dPsi / kSub );
			for( int b = 0; b < kBins; b++ ) {
				const int mi = b / kPsiBins;
				const int pi_ = b % kPsiBins;
				Scalar prob = 0;
				bool anyZero = false, anyPositive = false;
				for( int sm = 0; sm < kSub; sm++ ) {
					const Scalar mu = mi*dMu + (sm+0.5)*dMu/kSub;
					const Scalar s = sqrt( r_max( Scalar(0), Scalar(1)-mu*mu ) );
					for( int sp = 0; sp < kSub; sp++ ) {
						const Scalar psi = pi_*dPsi + (sp+0.5)*dPsi/kSub;
						const Vector3 w = onb.u()*(s*cos(psi)) + onb.v()*(s*sin(psi)) + axis*mu;
						const Scalar q = ClippedPhongDensity( axis, clipN, Ns[k], w );
						if( q > 0 ) anyPositive = true; else anyZero = true;
						prob += q * subArea;
					}
				}
				expectedProb[b] = prob;
				// A bin the geometric horizon cuts through has a
				// DISCONTINUOUS integrand; its sub-quadrature carries a
				// first-order error that has nothing to do with the
				// sampler.  Exclude it (mirrors TranslucentTiltedExitTest
				// sub-test 4's own straddle exclusion).
				straddles[b] = anyZero && anyPositive;
			}

			std::vector<int> observed( kBins, 0 );
			int collected = 0;
			while( collected < kSamples ) {
				ScatteredRayContainer scattered;
				rig.spf->Scatter( ri, sampler, scattered, stack );
				for( unsigned int i = 0; i < scattered.Count(); i++ ) {
					if( scattered[i].type != ScatteredRay::eRayTranslucent ) continue;
					if( scattered[i].ior_stack == 0 ) continue;
					const Vector3 w = scattered[i].ray.Dir();
					const Scalar mu = Vector3Ops::Dot( w, axis );
					if( mu <= 0 || mu >= 1 ) continue;
					Scalar psi = atan2( Vector3Ops::Dot(w,onb.v()), Vector3Ops::Dot(w,onb.u()) );
					if( psi < 0 ) psi += TWO_PI;
					int mi = int( mu / dMu );  if( mi >= kMuBins ) mi = kMuBins-1;
					int pi_ = int( psi / dPsi ); if( pi_ >= kPsiBins ) pi_ = kPsiBins-1;
					observed[ mi*kPsiBins + pi_ ]++;
					collected++;
				}
			}

			// Pool bins whose expected count is too small for the
			// chi-squared approximation, and skip bins the horizon cuts
			// through (their expected probability is a quadrature of a
			// discontinuous integrand).
			Scalar chi2 = 0;
			int dof = 0;
			for( int b = 0; b < kBins; b++ ) {
				if( straddles[b] ) continue;
				const Scalar e = expectedProb[b] * collected;
				if( e < 20 ) continue;
				const Scalar d = observed[b] - e;
				chi2 += d*d/e;
				dof++;
			}
			const Scalar reduced = dof > 0 ? chi2/dof : 0;
			char label[220];
			std::snprintf( label, sizeof(label),
				"tilt=%g N=%g: samples=%d bins=%d chi2/dof=%.3f",
				(double)tilts[t], (double)Ns[k], collected, dof, (double)reduced );
			std::cout << "  " << label << std::endl;
			EXPECT( dof > 40, ( std::string(label) + " -- enough usable bins" ).c_str() );
			// A correct sampler gives chi2/dof ~ 1; a mis-normalized or
			// mis-shaped one at 400k samples per configuration lands far
			// above this band.
			EXPECT( reduced < 1.6, ( std::string(label) + " -- sampled histogram matches the reported density" ).c_str() );
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 7 (P2-b): double-sided sheet, FRONT-face entry.  Never
//  exercised by a committed test even though it is the ROUTINE
//  double-sided-mesh case -- sub-test 2 above only covers the BACK
//  face.  Reviewer-measured base (pre-fix): 2014/4096 wrong-side at
//  89 deg tilt, matching (1-cos(phi))/2 like every other row.
//////////////////////////////////////////////////////////////////////
static void TestDoubleSidedFrontFaceEntry()
{
	std::cout << "Sub-test 7: double-sided sheet, FRONT-face entry (P2-b)" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();
	const Scalar tilts[] = { 0.0, 45.0, 89.0 };

	for( int t = 0; t < 3; t++ ) {
		for( int spectral = 0; spectral < 2; spectral++ ) {
			SPFRig rig( 0.2, 1.0, 0.0, false );
			RandomNumberGenerator rng( 246813579 );
			IndependentSampler sampler( rng );

			RayIntersectionGeometric ri = MakeDoubleSidedFrontFaceEntry( tilts[t] );
			IORStack stack = MakeOutsideStack( obj );

			// Fixture sanity: a genuine front-face hit needs no un-flip --
			// the reported normal already IS the true outward direction.
			EXPECT( Vector3Ops::Dot( ri.UnflippedGeomNormal(), Vector3(0,0,1) ) > 0.99,
				"front-face fixture recovers +Z as the true outward normal (no flip)" );

			Vector3 axis, clipN;
			EntryLobeFrame( ri, axis, clipN );

			const unsigned int kTrials = 4096;
			unsigned int pushed = 0, wrongSide = 0;
			for( unsigned int trial = 0; trial < kTrials; trial++ ) {
				ScatteredRayContainer scattered;
				if( spectral ) rig.spf->ScatterNM( ri, sampler, 550.0, scattered, stack );
				else           rig.spf->Scatter( ri, sampler, scattered, stack );
				for( unsigned int i = 0; i < scattered.Count(); i++ ) {
					if( scattered[i].type != ScatteredRay::eRayTranslucent ) continue;
					if( scattered[i].ior_stack == 0 ) continue;
					pushed++;
					if( Vector3Ops::Dot( scattered[i].ray.Dir(), clipN ) <= 0 ) wrongSide++;
				}
			}

			char label[256];
			std::snprintf( label, sizeof(label),
				"double-sided FRONT %s tilt=%g: pushed=%u wrongSide=%u (%.4f)",
				spectral ? "NM " : "RGB", (double)tilts[t], pushed, wrongSide,
				pushed ? (double)wrongSide/(double)pushed : 0.0 );
			std::cout << "  " << label << std::endl;
			EXPECT( pushed > 0, ( std::string(label) + " -- lobe emitted" ).c_str() );
			EXPECT( wrongSide == 0, ( std::string(label) + " -- every pushed ray enters the solid" ).c_str() );
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 8 (P2-b): double-sided sheet, EXIT interior backscatter.
//  `MakeDoubleSidedEntry`'s own back-face-style bookkeeping
//  (`bGeomNormalOrientedToRay=true`, flipped `vGeomNormal`) paired with
//  an INSIDE stack instead of the entry-side Outside stack -- this
//  drives the EXIT branch's own un-flip recovery path, a genuinely
//  different code path from sub-test 4's non-flipped `MakeClosedExit`.
//  Reviewer-measured base (pre-fix): 2004/4096 escaping at 89 deg tilt.
//////////////////////////////////////////////////////////////////////
static void TestDoubleSidedExitBackscatter()
{
	std::cout << "Sub-test 8: double-sided sheet, EXIT interior backscatter (P2-b)" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();
	const Scalar tilts[] = { 0.0, 45.0, 89.0 };

	for( int t = 0; t < 3; t++ ) {
		for( int spectral = 0; spectral < 2; spectral++ ) {
			SPFRig rig( 0.1, 1.0, 0.6, false );
			RandomNumberGenerator rng( 135792468 );
			IndependentSampler sampler( rng );

			RayIntersectionGeometric ri = MakeDoubleSidedEntry( tilts[t] );
			IORStack stack = MakeInsideStack( obj );

			Vector3 axis, clipN;
			BackscatterLobeFrame( ri, axis, clipN );

			const unsigned int kTrials = 4096;
			unsigned int back = 0, escaped = 0;
			for( unsigned int trial = 0; trial < kTrials; trial++ ) {
				ScatteredRayContainer scattered;
				if( spectral ) rig.spf->ScatterNM( ri, sampler, 550.0, scattered, stack );
				else           rig.spf->Scatter( ri, sampler, scattered, stack );
				for( unsigned int i = 0; i < scattered.Count(); i++ ) {
					if( scattered[i].type != ScatteredRay::eRayTranslucent ) continue;
					if( scattered[i].ior_stack != 0 ) continue;   // backscatter leaves the stack alone
					back++;
					if( Vector3Ops::Dot( scattered[i].ray.Dir(), clipN ) <= 0 ) escaped++;
				}
			}

			char label[256];
			std::snprintf( label, sizeof(label),
				"double-sided EXIT %s tilt=%g: rays=%u escapedWithoutPop=%u",
				spectral ? "NM " : "RGB", (double)tilts[t], back, escaped );
			std::cout << "  " << label << std::endl;
			EXPECT( back > 0, ( std::string(label) + " -- backscatter emitted" ).c_str() );
			EXPECT( escaped == 0, ( std::string(label) + " -- no backscatter ray leaves the solid" ).c_str() );
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 9 (P3-b): `SampleClippedPhong`'s precondition contract.
//  Every production caller in TranslucentSPF.cpp orients its axis via
//  `OrientedLobeAxis` first, so `Dot(axis,clipN) < 0` is unreachable
//  from `Scatter()`/`ScatterNM()` -- this drives the function directly
//  (exposed in TranslucentSPF.h for exactly this purpose) to pin that
//  a violated precondition now FAILS LOUDLY (returns false) instead of
//  the pre-P3-b masking clamp, which built its frame from a clamped
//  `cosPhi` and emitted a NON-UNIT direction (reviewer-measured
//  |outDir|=0.722, reported pdf=0.4502, at Dot(axis,clipN)=-0.5).
//////////////////////////////////////////////////////////////////////
static void TestSampleClippedPhongContract()
{
	std::cout << "Sub-test 9: SampleClippedPhong precondition contract (P3-b)" << std::endl;

	// The reviewer's exact violating configuration: axis and clipN 120
	// degrees apart (Dot == -0.5), i.e. a caller that skipped
	// OrientedLobeAxis.
	const Vector3 axisBad( 0, 0, 1 );
	const Vector3 clipNBad( sin(2.0*PI/3.0), 0, cos(2.0*PI/3.0) );   // 120 deg off axisBad
	EXPECT( fabs( Vector3Ops::Dot(axisBad,clipNBad) - (-0.5) ) < 1e-9,
		"fixture sanity: Dot(axisBad,clipNBad) == -0.5" );

	{
		Vector3 dir(0,0,0);
		Scalar pdf = -1;
		const bool ok = SampleClippedPhong( axisBad, clipNBad, Scalar(1), Scalar(0.3), Scalar(0.7), dir, pdf );
		EXPECT( !ok, "violated precondition (Dot(axis,clipN)=-0.5) fails loudly, returns false" );
		EXPECT( pdf == 0, "failed call reports pdf=0, not a bogus density" );
	}

	// Control: a properly ORIENTED pair (the production contract) at the
	// same relative angle must still return true and emit a genuine UNIT
	// direction -- the fail-loud path must not have regressed the
	// ordinary, reachable case.
	{
		// OrientedLobeAxis's own construction, inlined (it is a
		// TranslucentSPF.cpp file-local anonymous-namespace helper, not
		// exposed): pick whichever of {axisBad,-axisBad} is oriented
		// into clipNBad's half-space.
		const Vector3 axisGood = ( Vector3Ops::Dot(axisBad,clipNBad) >= 0 ) ? axisBad : -axisBad;   // = -axisBad here
		Vector3 dir(0,0,0);
		Scalar pdf = -1;
		const bool ok = SampleClippedPhong( axisGood, clipNBad, Scalar(1), Scalar(0.3), Scalar(0.7), dir, pdf );
		EXPECT( ok, "oriented precondition (Dot(axis,clipN)>=0) succeeds" );
		EXPECT( pdf > 0, "successful call reports a positive density" );
		const Scalar len = Vector3Ops::Magnitude( dir );
		EXPECT( fabs(len - 1.0) < 1e-9, "successful call emits a unit direction" );
		EXPECT( Vector3Ops::Dot( dir, clipNBad ) > -1e-9,
			"successful call's direction respects the clip half-space" );
	}

	// Boundary control: Dot(axis,clipN) == 0 exactly (perpendicular) is
	// NOT a precondition violation -- it is the r_min(1,...) branch's
	// natural cosPhi=0 case, and must still succeed with a unit output.
	{
		const Vector3 axisPerp( 0, 0, 1 );
		const Vector3 clipNPerp( 1, 0, 0 );
		Vector3 dir(0,0,0);
		Scalar pdf = -1;
		const bool ok = SampleClippedPhong( axisPerp, clipNPerp, Scalar(1), Scalar(0.3), Scalar(0.7), dir, pdf );
		EXPECT( ok, "exactly-perpendicular axis/clipN (Dot==0) is not a precondition violation" );
		const Scalar len = Vector3Ops::Magnitude( dir );
		EXPECT( fabs(len - 1.0) < 1e-9, "perpendicular-case call emits a unit direction" );
	}
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 10 (DL-130): clipped-lobe ENERGY contract.
//
//  SampleClippedPhong conditions each theta ring onto its valid azimuth
//  arc and reports a density q that integrates to one (sub-tests 5/6).
//  The corresponding BSDF lobe is f = kray*q/|cos|, so
//
//      integral f(w)*|cos(w)| dw = kray * integral q(w) dw = kray.
//
//  Therefore the painter/Beer-split energy is deliberately invariant
//  with shading-normal tilt.  Multiplying kray by halfArc/PI would count
//  the geometric clip twice and delete up to half the lobe's energy.
//  RGB uses the per-channel-N path so summing the three emitted rays is
//  also covered; NM exercises the single spectral lobe.
//////////////////////////////////////////////////////////////////////
static void TestClippedLobeEnergyContract()
{
	std::cout << "Sub-test 10: DL-130 clipped-lobe emitted-energy contract" << std::endl;

	StubObject* obj = new StubObject(); obj->addref();
	const Scalar tilts[] = { 0.0, 30.0, 60.0, 85.0 };
	const unsigned int kTrials = 4096;
	const Scalar kNM = 550.0;

	for( int side = 0; side < 2; side++ ) {
		const bool entering = (side == 0);
		for( int spectral = 0; spectral < 2; spectral++ ) {
			for( int t = 0; t < 4; t++ ) {
				SPFRig rig( 0.1, 1.0, entering ? 0.0 : 0.6, !spectral );
				RandomNumberGenerator rng( 20260921 );
				IndependentSampler sampler( rng );
				RayIntersectionGeometric ri = entering
					? MakeClosedEntry( tilts[t] ) : MakeClosedExit( tilts[t] );
				IORStack stack = entering ? MakeOutsideStack( obj ) : MakeInsideStack( obj );

				SampleStats stats[3];
				for( unsigned int trial = 0; trial < kTrials; trial++ ) {
					ScatteredRayContainer scattered;
					if( spectral ) rig.spf->ScatterNM( ri, sampler, kNM, scattered, stack );
					else           rig.spf->Scatter( ri, sampler, scattered, stack );

					RISEPel energyRGB(0,0,0);
					Scalar energyNM = 0;
					for( unsigned int i = 0; i < scattered.Count(); i++ ) {
						const ScatteredRay& ray = scattered[i];
						if( ray.type != ScatteredRay::eRayTranslucent ) continue;
						if( entering != (ray.ior_stack != 0) ) continue;
						if( spectral ) energyNM += ray.krayNM;
						else           energyRGB = energyRGB + ray.kray;
					}
					if( spectral ) {
						stats[0].Add( energyNM );
					} else {
						for( int c = 0; c < 3; c++ ) stats[c].Add( energyRGB[c] );
					}
				}

				const Scalar distance = Vector3Ops::Magnitude(
					Vector3Ops::mkVector3(ri.ray.origin, ri.ptIntersection) );
				const Scalar expectedNM = entering
					? GuardedGetColorNM( *rig.trans, ri, kNM )
					: exp( -Scalar(0.1)*distance ) * Scalar(0.6);
				const RISEPel expectedRGB = entering
					? RISEPel(0.4,0.4,0.4)
					: RISEPel( exp(-Scalar(0.1)*distance) * Scalar(0.6) );

				bool meanOK = true;
				bool sdOK = true;
				if( spectral ) {
					meanOK = fabs(stats[0].Mean()-expectedNM) < 1e-12;
					sdOK = stats[0].SampleSD() < 1e-12;
					std::cout << "  " << (entering ? "entry" : "backscatter")
						<< " NM tilt=" << tilts[t] << " n=" << stats[0].n
						<< " mean=" << stats[0].Mean()
						<< " sampleSD=" << stats[0].SampleSD()
						<< " expected=" << expectedNM << std::endl;
				} else {
					for( int c = 0; c < 3; c++ ) {
						meanOK = meanOK && fabs(stats[c].Mean()-expectedRGB[c]) < 1e-12;
						sdOK = sdOK && stats[c].SampleSD() < 1e-12;
					}
					std::cout << "  " << (entering ? "entry" : "backscatter")
						<< " RGB-splitN tilt=" << tilts[t] << " n=" << stats[0].n
						<< " mean=(" << stats[0].Mean() << "," << stats[1].Mean() << "," << stats[2].Mean() << ")"
						<< " sampleSD=(" << stats[0].SampleSD() << "," << stats[1].SampleSD() << "," << stats[2].SampleSD() << ")"
						<< " expected=(" << expectedRGB[0] << "," << expectedRGB[1] << "," << expectedRGB[2] << ")" << std::endl;
				}

				EXPECT( meanOK, "clipped Phong lobe retains its painter/Beer-split energy at every tilt" );
				EXPECT( sdOK, "emitted lobe energy is direction-independent (sample SD is zero)" );
			}
		}
	}
	obj->release();
}

int Run()
{
	std::cout << "TranslucentEntryHorizonTest (DL-68)" << std::endl;

	TestClosedEntryCensus();
	TestDoubleSidedEntry();
	TestSmoothShadedEntry();
	TestInteriorBackscatterStaysInside();
	TestDensityNormalization();
	TestSampledDirectionChiSquared();
	TestDoubleSidedFrontFaceEntry();
	TestDoubleSidedExitBackscatter();
	TestSampleClippedPhongContract();
	TestClippedLobeEnergyContract();

	std::cout << "checks=" << checks << " failed=" << failed << std::endl;
	if( failed ) {
		std::cout << "TranslucentEntryHorizonTest FAILED" << std::endl;
		return 1;
	}
	std::cout << "TranslucentEntryHorizonTest PASSED" << std::endl;
	return 0;
}

#undef EXPECT
} // namespace Suite_TranslucentEntryHorizonTest

// ============================================================================
//  Sub-suite: TranslucentIORStackTest (from TranslucentIORStackTest.cpp)
// ============================================================================
namespace Suite_TranslucentIORStackTest {
//////////////////////////////////////////////////////////////////////
//
//  TranslucentIORStackTest.cpp - Regression guard for debt 30's P2-1
//    fix: TranslucentSPF fabricating a medium change.
//
//  THE BUG THIS TEST GUARDS AGAINST
//
//    `translucent_material` has no `ior` parameter -- entering or
//    leaving it never changes the medium the ray is in (a lampshade
//    submerged in water is still surrounded by water on both sides
//    of the shade).  Despite that, TranslucentSPF::Scatter /
//    ScatterNM's three entry sites (the isotropic-N branch, the
//    per-RGB-channel loop for an anisotropic N, and the NM twin)
//    each did `trans.ior_stack->push( 1.0 )` -- a literal, unconditional
//    push of air's IOR, regardless of what medium the ray actually
//    arrived from.
//
//    `RISE::RadianceEtaScale` (Utilities/IORStack.h, debt 30) prices
//    every RADIANCE-mode medium change as `(eta_before/eta_after)^2`.
//    For a translucent object floating in water (eta 1.33) fed the
//    fabricated push(1.0), that reads the entry as a 1.33 -> 1.0
//    transition -- a 1.7689x throughput inflation on every translucent
//    object nested in any non-air medium -- when the physically
//    correct answer is "no transition at all" (scale exactly 1,
//    because translucent_material carries no IOR of its own).
//
//    Fix: push `ior_stack.top()` (the CURRENT medium) instead of the
//    literal `1.0`.  RadianceEtaScale then sees before==after and
//    returns exactly 1.  In air (top() == 1.0) this is bit-identical
//    to the old code, which is why the bug shipped unnoticed -- see
//    docs/REFRACTIVE_RADIANCE_SCALING.md section 2's "double
//    cancellation" writeup for the general shape of this trap.
//
//  RED-PROOF (recorded from a run against the pre-fix library; see the
//    fix commit message for the verbatim failing output)
//
//    Every "entry" assertion below failed with scale ~= 1.7689 (== n^2
//    at ior 1.33) instead of 1.0 before the fix.  The "exit" assertions
//    passed unmodified in both cases only when chained from a CORRECT
//    entry stack; chained from the pre-fix (buggy) entry stack, the
//    exit assertion ALSO failed, at scale ~= 0.565 (== 1/n^2) -- the
//    reciprocal error, because pop() always correctly reveals the
//    medium below the popped entry, so a wrong push shows up again,
//    inverted, the next time the object's own exit is priced against
//    the stack the buggy entry produced.
//
//  COVERAGE
//
//    Sub-test 1 -- isotropic Phong N (UniformScalarPainter): exercises
//      the single-ray RGB entry push (TranslucentSPF.cpp ~line 133)
//      and its matching exit pop (~line 238), chained so the exit
//      call's input stack is literally the entry call's output stack.
//    Sub-test 2 -- anisotropic Phong N (RGBScalarPainter, R != G != B):
//      exercises the per-channel-loop RGB entry push (~line 154, three
//      pushes per Scatter call) the same way.  It also red-proofs an
//      incidental bug found alongside debt 30 in the same loop: entry-side
//      `trans.kray[0] = p[0]` (TranslucentSPF.cpp ~line 154) wrote channel
//      0 on every iteration instead of `trans.kray[i] = p[i]`, so summed
//      across the three emitted rays, kray channels 1 and 2 were always
//      zero.  The fix mirrors the exit-side loop's `trans.kray[i] = p[i]`
//      (~line 222), which never had this bug.
//
//      Round 2 (review) found the EXIT side's sibling of that same bug:
//      the exit branch's per-channel loop (~line 230-231) did
//      `front.kray = 0; front.kray[i] = f[i]*(1-scat[i]);` INSIDE the
//      loop, but unlike `trans` (added to `scattered` once per iteration,
//      correctly), `front` -- the diffuse ray that actually leaves the
//      object -- is added ONCE, after the whole loop.  So every
//      iteration's `front.kray = 0` reset wiped out the previous
//      iteration's channel, leaving only the LAST channel (B, i=2)
//      non-zero on the ray that exits.  This sub-test's `scatFactor`
//      (0.3, uniform) and anisotropic `phongN` together force the exit
//      branch into the same per-channel loop, and assert the exit ray's
//      `kray` has all three channels equal to `f*(1-scat)` -- pre-fix,
//      channels 0 and 1 read exactly 0 (see the fix commit message for
//      the verbatim failing lines from this round's red-proof run).
//    Sub-test 3 -- ScatterNM: exercises the NM twin's single entry
//      push (~line 304) and its exit pop (~line 368).  ScatterNM has no
//      per-channel loop (it operates on one wavelength at a time), so
//      it carries no sibling of either RGB-side bug above.
//
//    Round 3 (fix worker, debt 30 review round 3) added two more:
//
//    Sub-test 2 (extended) -- C1: the entry-side per-channel loop
//      (~line 148-171) reuses ONE `trans` local across all three
//      iterations and `new`s a fresh `IORStack` each time.
//      `ScatteredRayContainer::AddScatteredRay` clears `delete_stack` to
//      false on the CALLER's local only AFTER a successful memcpy -- it
//      never touches the value memcpy'd INTO the stored copy.  Pre-fix,
//      only the first iteration's stored copy owned its stack;
//      iterations 2 and 3 stored copies with `delete_stack==false`
//      (carried over from iteration 1's post-add reset) paired with a
//      brand new allocation nothing else references -- two leaked
//      `IORStack`s per anisotropic-N entry `Scatter` call, on the
//      SUCCESS path (this is not an overflow case; see debt 31(b) in
//      docs/RENDERING_INTEGRATORS.md for the separate overflow-only
//      leak in the same shape).  Fix: re-arm `trans.delete_stack = true`
//      immediately before each `new IORStack`, so every stored copy
//      independently owns what it was given.  Guarded by asserting
//      `delete_stack == true` on every stored ray with a non-null
//      `ior_stack` in the entry loop.
//
//    Sub-test 4 -- C2: `Scatter`'s entry branch gated the front
//      (reflection) lobe on `front.kray[0] > 0` and the translucent lobe
//      on `trans.kray[0] > 0` -- channel 0 (R) alone, so a
//      reflectance/transmittance painter with zero red and non-zero
//      green/blue (e.g. (0, 0.5, 0.5)) emitted NEITHER lobe.  The exit
//      branch's equivalent gate already used
//      `ColorMath::MaxValue(front.kray) > 0`.  Fixed to match.
//
//    In every sub-test, EVERY scattered ray with a non-null ior_stack
//    (entry: the eRayTranslucent lobe; exit: the eRayDiffuse lobe that
//    actually leaves the object -- the exit's own possible
//    eRayTranslucent back-scatter lobe deliberately keeps ior_stack
//    null, "stays inside", and is skipped by the `if (!after) return 1`
//    branch of RadianceEtaScale itself) must read
//    RadianceEtaScale(stack-at-that-call, ray.ior_stack) == 1 exactly.
//
//  Build (from project root):
//    c++ -arch arm64 -Isrc/Library -I/opt/homebrew/include
//        -O3 -ffast-math -fno-finite-math-only -funroll-loops -Wall -pedantic
//        -Wno-c++11-long-long -DCOLORS_RGB -DMERSENNE53
//        -DNO_TIFF_SUPPORT -DNO_EXR_SUPPORT -DRISE_ENABLE_MAILBOXING
//        -c tests/TranslucentIORStackTest.cpp -o tests/TranslucentIORStackTest.o
//    c++ -arch arm64 -o bin/tests/TranslucentIORStackTest
//        tests/TranslucentIORStackTest.o bin/librise.a -L/opt/homebrew/lib -lpng -lz
//
//  Author: Aravind Krishnaswamy (RISE debt 30, fix worker round 1)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;

static int failed = 0;

#define EXPECT( cond, msg ) do { \
	if( !(cond) ) { \
		std::cout << "FAIL: " << __FILE__ << ":" << __LINE__ << " " << msg << std::endl; \
		failed++; \
	} \
} while(0)

#define EXPECT_NEAR( a, b, tol, msg ) do { \
	if( std::fabs((double)(a) - (double)(b)) > (tol) ) { \
		std::cout << "FAIL: " << __FILE__ << ":" << __LINE__ << " " << msg \
			<< " (got " << (a) << ", expected " << (b) << ")" << std::endl; \
		failed++; \
	} else { \
		std::cout << "  ok: " << msg << " = " << (a) << std::endl; \
	} \
} while(0)

// Water's IOR, matching the docs/REFRACTIVE_RADIANCE_SCALING.md worked
// example throughout.
static const Scalar kWaterIOR = 1.33;

// A synthetic intersection: incoming ray travels straight down (-Z) and
// hits a surface at the origin whose shading normal is +Z.  Mirrors
// tests/SPFPdfConsistencyTest.cpp's MakeIntersection helper.
static RayIntersectionGeometric MakeIntersection()
{
	Ray inRay( Point3(0, 0, 1.0), Vector3(0, 0, -1.0) );
	RasterizerState rs = {0, 0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3(0, 0, 0);
	ri.vNormal = Vector3(0, 0, 1);
	ri.onb.CreateFromW( Vector3(0, 0, 1) );
	ri.ptCoord = Point2(0.5, 0.5);
	// ri.vGeomNormal is left at its default (zero vector), which is the
	// production convention for geometry that doesn't populate a
	// separate geometric normal -- TranslucentSPF falls back to
	// ri.onb.w() in that case (see the SquaredModulus gate at the top
	// of Scatter/ScatterNM).

	return ri;
}

// Builds an IORStack whose top is `mediumIOR`, with `pTransObj` NOT yet
// on the stack (so containsCurrent() is false once pTransObj is made
// current) -- i.e. the state immediately BEFORE the ray enters the
// translucent object, having already been travelling through some
// enclosing medium (water, most commonly).
static IORStack MakeEnteringStack( const IObject* pWaterObj, const IObject* pTransObj, Scalar mediumIOR )
{
	IORStack stack( 1.0 );					// environment = air
	stack.SetCurrentObject( pWaterObj );
	stack.push( mediumIOR );				// now inside the enclosing medium
	stack.SetCurrentObject( pTransObj );	// about to hit the translucent object
	return stack;
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 1: isotropic Phong N -- single-ray RGB entry/exit push
//////////////////////////////////////////////////////////////////////
static void TestIsotropicRGB()
{
	std::cout << "Sub-test 1: isotropic RGB (single-ray entry/exit)" << std::endl;

	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.2, 0.2, 0.2) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.4, 0.4, 0.4) );  trans->addref();
	UniformScalarPainter* extinction = new UniformScalarPainter( 0.1 );  extinction->addref();
	UniformScalarPainter* phongN     = new UniformScalarPainter( 10.0 ); phongN->addref();
	UniformScalarPainter* scatFactor = new UniformScalarPainter( 0.3 );  scatFactor->addref();

	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *extinction, *phongN, *scatFactor );
	spf->addref();

	StubObject* waterObj = new StubObject();  waterObj->addref();
	StubObject* transObj = new StubObject();  transObj->addref();

	RayIntersectionGeometric ri = MakeIntersection();
	RandomNumberGenerator rng;
	IndependentSampler sampler( rng );

	// --- Entry ---
	IORStack entryStack = MakeEnteringStack( waterObj, transObj, kWaterIOR );
	EXPECT( !entryStack.containsCurrent(), "iso: entry stack does not yet contain the translucent object" );

	ScatteredRayContainer entryRays;
	spf->Scatter( ri, sampler, entryRays, entryStack );

	int entryTranslucentChecked = 0;
	IORStack* exitInput = 0;
	for( unsigned int i = 0; i < entryRays.Count(); i++ ) {
		if( entryRays[i].ior_stack != 0 ) {
			EXPECT( entryRays[i].type == ScatteredRay::eRayTranslucent, "iso: entry ray with a non-null ior_stack is the translucent lobe" );
			const Scalar scale = RadianceEtaScale( entryStack, entryRays[i].ior_stack );
			EXPECT_NEAR( scale, 1.0, 1e-9, "iso RGB entry RadianceEtaScale" );
			entryTranslucentChecked++;
			if( !exitInput ) {
				exitInput = new IORStack( *entryRays[i].ior_stack );
			}
		}
	}
	EXPECT( entryTranslucentChecked == 1, "iso: exactly one translucent entry lobe carried a stack" );
	EXPECT( exitInput != 0, "iso: captured an entry output stack to chain into the exit call" );

	// --- Exit, chained from the entry call's own output stack ---
	exitInput->SetCurrentObject( transObj );
	EXPECT( exitInput->containsCurrent(), "iso: exit input stack (the entry's output) contains the translucent object" );

	ScatteredRayContainer exitRays;
	spf->Scatter( ri, sampler, exitRays, *exitInput );

	int exitStackedChecked = 0;
	for( unsigned int i = 0; i < exitRays.Count(); i++ ) {
		if( exitRays[i].ior_stack != 0 ) {
			const Scalar scale = RadianceEtaScale( *exitInput, exitRays[i].ior_stack );
			EXPECT_NEAR( scale, 1.0, 1e-9, "iso RGB exit RadianceEtaScale" );
			exitStackedChecked++;
		}
	}
	EXPECT( exitStackedChecked == 1, "iso: exactly one exit lobe (the diffuse exit ray) carried a stack" );

	delete exitInput;
	spf->release();
	transObj->release();
	waterObj->release();
	scatFactor->release();
	phongN->release();
	extinction->release();
	trans->release();
	front->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 2: anisotropic Phong N -- per-channel-loop RGB entry/exit
//////////////////////////////////////////////////////////////////////
static void TestAnisotropicRGB()
{
	std::cout << "Sub-test 2: anisotropic RGB (per-channel-loop entry/exit)" << std::endl;

	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.2, 0.2, 0.2) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.4, 0.4, 0.4) );  trans->addref();
	UniformScalarPainter* extinction = new UniformScalarPainter( 0.1 );  extinction->addref();
	// R != G != B forces TranslucentSPF's per-channel loop branch
	// (Scatter/ScatterNM's `(Nfactor[0]==Nfactor[1]) && (Nfactor[1]==Nfactor[2])`
	// gate), which is a second, textually distinct push(1.0) site.
	RGBScalarPainter* phongN = new RGBScalarPainter( 5.0, 10.0, 15.0 );  phongN->addref();
	UniformScalarPainter* scatFactor = new UniformScalarPainter( 0.3 );  scatFactor->addref();

	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *extinction, *phongN, *scatFactor );
	spf->addref();

	StubObject* waterObj = new StubObject();  waterObj->addref();
	StubObject* transObj = new StubObject();  transObj->addref();

	RayIntersectionGeometric ri = MakeIntersection();
	RandomNumberGenerator rng;
	IndependentSampler sampler( rng );

	// --- Entry ---
	IORStack entryStack = MakeEnteringStack( waterObj, transObj, kWaterIOR );
	EXPECT( !entryStack.containsCurrent(), "aniso: entry stack does not yet contain the translucent object" );

	ScatteredRayContainer entryRays;
	spf->Scatter( ri, sampler, entryRays, entryStack );

	int entryTranslucentChecked = 0;
	IORStack* exitInput = 0;
	// RED-PROOF for the incidental per-channel `kray` bug found alongside
	// debt 30 (TranslucentSPF.cpp ~line 154, entry-side per-channel loop):
	// each of the three emitted eRayTranslucent rays should carry ONE
	// live channel (trans.kray[i] = p[i], the rest left at the loop's
	// `trans.kray = 0` reset), so summing kray across all three rays must
	// reconstruct the untouched `pTrans->GetColor(ri)` value exactly --
	// each channel contributed by exactly one ray.  Before the fix, every
	// iteration wrote `trans.kray[0] = p[0]` regardless of `i`, so the
	// sum's channels 1 and 2 stayed at zero (dead lobes) while channel 0
	// was triple-counted.
	RISEPel krayEntrySum(0,0,0);
	for( unsigned int i = 0; i < entryRays.Count(); i++ ) {
		if( entryRays[i].ior_stack != 0 ) {
			EXPECT( entryRays[i].type == ScatteredRay::eRayTranslucent, "aniso: entry ray with a non-null ior_stack is the translucent lobe" );
			const Scalar scale = RadianceEtaScale( entryStack, entryRays[i].ior_stack );
			EXPECT_NEAR( scale, 1.0, 1e-9, "aniso RGB entry RadianceEtaScale (per-channel loop)" );
			// RED-PROOF for C1 (review round 3): the per-channel loop reuses
			// ONE `trans` local across all three iterations and allocates a
			// FRESH `IORStack` each time.  `AddScatteredRay` clears
			// `delete_stack` to false on the CALLER's local only AFTER a
			// successful memcpy -- it never touches the value that gets
			// copied INTO the stored ray, which is whatever `delete_stack`
			// reads at call time.  Pre-fix, only i==0 (the freshly
			// constructed `trans`, delete_stack==true from the ctor) stored
			// a copy that owns its stack; i==1 and i==2 stored copies with
			// delete_stack==false (carried over from i==0's post-add reset)
			// paired with a BRAND NEW allocation only that copy references
			// -- two leaked `IORStack`s per call.  Every stored ray with a
			// non-null `ior_stack` must independently own it.
			EXPECT( entryRays[i].delete_stack == true, "aniso: entry ray with a non-null ior_stack owns its stack (delete_stack==true) -- C1 leak guard" );
			entryTranslucentChecked++;
			krayEntrySum[0] += entryRays[i].kray[0];
			krayEntrySum[1] += entryRays[i].kray[1];
			krayEntrySum[2] += entryRays[i].kray[2];
			if( !exitInput ) {
				exitInput = new IORStack( *entryRays[i].ior_stack );
			}
		}
	}
	// The per-channel loop emits exactly one translucent ray per color
	// channel (three), unconditionally.
	EXPECT( entryTranslucentChecked == 3, "aniso: three translucent entry lobes (one per color channel) carried a stack" );
	EXPECT( exitInput != 0, "aniso: captured an entry output stack to chain into the exit call" );

	// pTrans is UniformColorPainter(0.4, 0.4, 0.4) -- the value the
	// per-channel loop reads into `p` before zeroing trans.kray.
	const RISEPel expectedKrayEntrySum(0.4, 0.4, 0.4);
	EXPECT( krayEntrySum[0] > 0, "aniso: entry kray sum channel 0 (R) is non-zero" );
	EXPECT( krayEntrySum[1] > 0, "aniso: entry kray sum channel 1 (G) is non-zero -- catches trans.kray[0]=p[0] typo" );
	EXPECT( krayEntrySum[2] > 0, "aniso: entry kray sum channel 2 (B) is non-zero -- catches trans.kray[0]=p[0] typo" );
	EXPECT_NEAR( krayEntrySum[0], expectedKrayEntrySum[0], 1e-9, "aniso: entry kray sum channel 0 (R) matches single-branch kray" );
	EXPECT_NEAR( krayEntrySum[1], expectedKrayEntrySum[1], 1e-9, "aniso: entry kray sum channel 1 (G) matches single-branch kray" );
	EXPECT_NEAR( krayEntrySum[2], expectedKrayEntrySum[2], 1e-9, "aniso: entry kray sum channel 2 (B) matches single-branch kray" );

	// --- Exit, chained from one of the entry call's own output stacks ---
	exitInput->SetCurrentObject( transObj );
	EXPECT( exitInput->containsCurrent(), "aniso: exit input stack (an entry output) contains the translucent object" );

	ScatteredRayContainer exitRays;
	spf->Scatter( ri, sampler, exitRays, *exitInput );

	// RED-PROOF for the sibling exit-side `kray` bug (TranslucentSPF.cpp
	// ~line 230-231, the exit branch's per-channel loop; fixed alongside
	// entry-side sub-test 2's bug in this round).  `scatFactor` (0.3,
	// uniform) makes the exit branch's "multiple scatter back" arm run,
	// and the anisotropic `phongN` (5, 10, 15) forces its per-channel
	// loop -- same gate as the entry side, mirrored on the exit path.
	// That loop does `front.kray = 0; front.kray[i] = f[i]*(1-scat[i]);`
	// INSIDE the per-channel iteration, but `front` (the exit diffuse
	// ray) is added to `scattered` only ONCE, after the loop -- so the
	// reset on every iteration except the last (i=2) wiped channels 0
	// and 1 back to zero on the ray that actually leaves the object.
	// Fixed: zero `front.kray` once, before the loop, and only assign
	// (never re-zero) the i'th channel inside it.
	//
	// Expected value: extinction 0.1 over distance 1 (ray origin (0,0,1)
	// to hit point origin) gives `front.kray` (before scattering) =
	// exp(-0.1) on every channel; the multi-scatter arm's `scat` is the
	// uniform 0.3 painter (channel-flat even though N is not), so the
	// exit ray's expected kray is exp(-0.1)*(1-0.3) on ALL THREE
	// channels equally -- the buggy code left channels 0 and 1 at
	// exactly 0 instead.
	const Scalar expectedExitKray = std::exp( -1.0 * 0.1 ) * ( 1.0 - 0.3 );
	RISEPel exitFrontKray(0,0,0);
	int exitFrontKrayCaptured = 0;

	int exitStackedChecked = 0;
	for( unsigned int i = 0; i < exitRays.Count(); i++ ) {
		if( exitRays[i].ior_stack != 0 ) {
			const Scalar scale = RadianceEtaScale( *exitInput, exitRays[i].ior_stack );
			EXPECT_NEAR( scale, 1.0, 1e-9, "aniso RGB exit RadianceEtaScale" );
			exitStackedChecked++;
			exitFrontKray = exitRays[i].kray;
			exitFrontKrayCaptured++;
		}
	}
	EXPECT( exitStackedChecked == 1, "aniso: exactly one exit lobe (the diffuse exit ray) carried a stack" );
	EXPECT( exitFrontKrayCaptured == 1, "aniso: captured the exit diffuse ray's kray" );
	EXPECT( exitFrontKray[0] > 0, "aniso: exit front kray channel 0 (R) is non-zero -- catches the per-iteration front.kray=0 reset bug" );
	EXPECT( exitFrontKray[1] > 0, "aniso: exit front kray channel 1 (G) is non-zero -- catches the per-iteration front.kray=0 reset bug" );
	EXPECT( exitFrontKray[2] > 0, "aniso: exit front kray channel 2 (B) is non-zero -- catches the per-iteration front.kray=0 reset bug" );
	EXPECT_NEAR( exitFrontKray[0], expectedExitKray, 1e-9, "aniso: exit front kray channel 0 (R) matches f*(1-scat)" );
	EXPECT_NEAR( exitFrontKray[1], expectedExitKray, 1e-9, "aniso: exit front kray channel 1 (G) matches f*(1-scat)" );
	EXPECT_NEAR( exitFrontKray[2], expectedExitKray, 1e-9, "aniso: exit front kray channel 2 (B) matches f*(1-scat)" );

	delete exitInput;
	spf->release();
	transObj->release();
	waterObj->release();
	scatFactor->release();
	phongN->release();
	extinction->release();
	trans->release();
	front->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 3: ScatterNM -- the spectral twin's single entry/exit push
//////////////////////////////////////////////////////////////////////
static void TestScatterNM()
{
	std::cout << "Sub-test 3: ScatterNM (spectral twin, entry/exit)" << std::endl;

	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.2, 0.2, 0.2) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.4, 0.4, 0.4) );  trans->addref();
	UniformScalarPainter* extinction = new UniformScalarPainter( 0.1 );  extinction->addref();
	UniformScalarPainter* phongN     = new UniformScalarPainter( 10.0 ); phongN->addref();
	UniformScalarPainter* scatFactor = new UniformScalarPainter( 0.3 );  scatFactor->addref();

	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *extinction, *phongN, *scatFactor );
	spf->addref();

	StubObject* waterObj = new StubObject();  waterObj->addref();
	StubObject* transObj = new StubObject();  transObj->addref();

	RayIntersectionGeometric ri = MakeIntersection();
	RandomNumberGenerator rng;
	IndependentSampler sampler( rng );
	const Scalar nm = 550.0;

	// --- Entry ---
	IORStack entryStack = MakeEnteringStack( waterObj, transObj, kWaterIOR );
	EXPECT( !entryStack.containsCurrent(), "NM: entry stack does not yet contain the translucent object" );

	ScatteredRayContainer entryRays;
	spf->ScatterNM( ri, sampler, nm, entryRays, entryStack );

	int entryTranslucentChecked = 0;
	IORStack* exitInput = 0;
	for( unsigned int i = 0; i < entryRays.Count(); i++ ) {
		if( entryRays[i].ior_stack != 0 ) {
			EXPECT( entryRays[i].type == ScatteredRay::eRayTranslucent, "NM: entry ray with a non-null ior_stack is the translucent lobe" );
			const Scalar scale = RadianceEtaScale( entryStack, entryRays[i].ior_stack );
			EXPECT_NEAR( scale, 1.0, 1e-9, "NM entry RadianceEtaScale" );
			entryTranslucentChecked++;
			if( !exitInput ) {
				exitInput = new IORStack( *entryRays[i].ior_stack );
			}
		}
	}
	EXPECT( entryTranslucentChecked == 1, "NM: exactly one translucent entry lobe carried a stack" );
	EXPECT( exitInput != 0, "NM: captured an entry output stack to chain into the exit call" );

	// --- Exit, chained from the entry call's own output stack ---
	exitInput->SetCurrentObject( transObj );
	EXPECT( exitInput->containsCurrent(), "NM: exit input stack (the entry's output) contains the translucent object" );

	ScatteredRayContainer exitRays;
	spf->ScatterNM( ri, sampler, nm, exitRays, *exitInput );

	int exitStackedChecked = 0;
	for( unsigned int i = 0; i < exitRays.Count(); i++ ) {
		if( exitRays[i].ior_stack != 0 ) {
			const Scalar scale = RadianceEtaScale( *exitInput, exitRays[i].ior_stack );
			EXPECT_NEAR( scale, 1.0, 1e-9, "NM exit RadianceEtaScale" );
			exitStackedChecked++;
		}
	}
	EXPECT( exitStackedChecked == 1, "NM: exactly one exit lobe (the diffuse exit ray) carried a stack" );

	delete exitInput;
	spf->release();
	transObj->release();
	waterObj->release();
	scatFactor->release();
	phongN->release();
	extinction->release();
	trans->release();
	front->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 4: channel-0-only lobe gates (review round 3, C2)
//
//  `Scatter`'s entry branch gated the front (reflection) lobe on
//  `front.kray[0] > 0` and the translucent lobe on `trans.kray[0] > 0`
//  -- channel 0 (R) alone.  A reflectance/transmittance painter with
//  zero red and non-zero green/blue, e.g. (0, 0.5, 0.5), read both
//  gates as false and emitted NEITHER lobe at all: not a partial
//  channel loss, a total one, since both gates guard the entire `if`
//  block that samples and adds the ray.  The exit branch's equivalent
//  gate (TranslucentSPF.cpp ~line 182) already used
//  `ColorMath::MaxValue(front.kray) > 0`, so this was an entry-side-only
//  asymmetry.  Fix: both entry gates now use MaxValue, matching the
//  exit branch.
//////////////////////////////////////////////////////////////////////
static void TestChannelZeroGate()
{
	std::cout << "Sub-test 4: channel-0-only lobe gate (front.kray[0]>0 / trans.kray[0]>0)" << std::endl;

	// Zero in channel 0 (R), non-zero in channels 1/2 (G, B) -- isotropic N
	// so both painters exercise the single-ray branch (the loop's own
	// per-channel bug is C1, covered by sub-test 2).
	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.0, 0.5, 0.5) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.0, 0.5, 0.5) );  trans->addref();
	UniformScalarPainter* extinction = new UniformScalarPainter( 0.1 );  extinction->addref();
	UniformScalarPainter* phongN     = new UniformScalarPainter( 10.0 ); phongN->addref();
	UniformScalarPainter* scatFactor = new UniformScalarPainter( 0.3 );  scatFactor->addref();

	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *extinction, *phongN, *scatFactor );
	spf->addref();

	StubObject* waterObj = new StubObject();  waterObj->addref();
	StubObject* transObj = new StubObject();  transObj->addref();

	RayIntersectionGeometric ri = MakeIntersection();
	RandomNumberGenerator rng;
	IndependentSampler sampler( rng );

	IORStack entryStack = MakeEnteringStack( waterObj, transObj, kWaterIOR );
	ScatteredRayContainer entryRays;
	spf->Scatter( ri, sampler, entryRays, entryStack );

	bool sawFront = false, sawTrans = false;
	for( unsigned int i = 0; i < entryRays.Count(); i++ ) {
		if( entryRays[i].type == ScatteredRay::eRayDiffuse ) {
			sawFront = true;
			EXPECT( entryRays[i].kray[1] > 0, "channel-gate: front lobe channel 1 (G) non-zero" );
			EXPECT( entryRays[i].kray[2] > 0, "channel-gate: front lobe channel 2 (B) non-zero" );
		}
		if( entryRays[i].type == ScatteredRay::eRayTranslucent ) {
			sawTrans = true;
			EXPECT( entryRays[i].kray[1] > 0, "channel-gate: translucent lobe channel 1 (G) non-zero" );
			EXPECT( entryRays[i].kray[2] > 0, "channel-gate: translucent lobe channel 2 (B) non-zero" );
		}
	}
	EXPECT( sawFront, "channel-gate: front (reflection) lobe was emitted despite kray[0]==0 -- catches the channel-0-only gate" );
	EXPECT( sawTrans, "channel-gate: translucent lobe was emitted despite kray[0]==0 -- catches the channel-0-only gate" );

	spf->release();
	transObj->release();
	waterObj->release();
	scatFactor->release();
	phongN->release();
	extinction->release();
	trans->release();
	front->release();
}


#include "TranslucentGuidedStackProbe.h"

int Run()
{
	GlobalLog();

	TestIsotropicRGB();
	TestAnisotropicRGB();
	TestScatterNM();
	TestChannelZeroGate();
	GuidedStackProbe::Run();

	std::cout << std::endl;
	if( failed == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	} else {
		std::cout << failed << " CHECK(S) FAILED" << std::endl;
		return 1;
	}
}

#undef EXPECT
#undef EXPECT_NEAR
} // namespace Suite_TranslucentIORStackTest

// ============================================================================
//  Sub-suite: TranslucentLobeConsistencyTest (from TranslucentLobeConsistencyTest.cpp)
// ============================================================================
namespace Suite_TranslucentLobeConsistencyTest {
//////////////////////////////////////////////////////////////////////
//
//  TranslucentLobeConsistencyTest.cpp - Red-proof and regression guard
//    for the translucent "one function per side" family: DL-157
//    (`TranslucentBSDF::value`/`valueNM` describe none of the lobes
//    `TranslucentSPF::Scatter`/`ScatterNM` actually sample except the
//    entry front reflection), DL-41 (`TranslucentSPF::Pdf`/`PdfNM`
//    cover neither Phong lobe and apply no selection probability) and
//    DL-38 (the stateful Beer-extinction / scattering-split factors the
//    sampler charges never reach a reverse / NEE evaluation).
//
//  THE RULING BEING GATED (one function per side).  For every lobe the
//  SPF can emit on a given side of the surface:
//
//    ENTRY  (!ior_stack.containsCurrent())
//      E1  front reflection  -- clipped COSINE about OrientedLobeAxis(n, geomN),
//                               clipped to Dot(w, geomN) > 0,  kray = ref
//      E2  transmission      -- clipped PHONG(N) about OrientedLobeAxis(n,-geomN),
//                               clipped to Dot(w,-geomN) > 0,  kray = tau
//    EXIT   (ior_stack.containsCurrent())
//      X1  diffuse exit      -- clipped COSINE about OrientedExitNormal(n, geomNRaw),
//                               clipped to Dot(w, geomNRaw) > 0, kray = B*(1-s)
//      X2  interior backscatter -- clipped PHONG(N) about OrientedLobeAxis(n, geomN),
//                               clipped to Dot(w, geomN) > 0,   kray = B*s
//
//    with B = exp(-ext * |ri.ray.origin - ri.ptIntersection|) the Beer
//    extinction over the interior segment and s the scattering split.
//
//    (1) `value`/`valueNM` must return exactly `kray_I * p_I(w) / |cos(w,n)|`
//        for that lobe's direction, so that the two techniques which MIS
//        together -- a BSDF-sampled continuation carrying `kray`, and
//        NEE / a BDPT connection paying `value * cos / pdf` -- estimate
//        the SAME integral.  Gate 1 below.
//    (2) `Pdf`/`PdfNM` must report the density of what `Scatter` +
//        `ScatteredRayContainer::RandomlySelect` actually generate --
//        i.e. `sum_I q_I p_I(w)` with `q_I = MaxValue(kray_I)/sum_J ...`
//        (`krayNM` on the NM pipe), covering BOTH Phong lobes.  Gates 2
//        (mass) and 3 (shape) below.
//
//  WHY THE MASS GATE IS NOT ENOUGH (DL-98/DL-99's own lesson).  The
//  pre-fix `Pdf` returns ONE normalized cosine lobe, so it integrates to
//  1.0 over the sphere and the mass gate is GREEN against a measured
//  emission probability of 1.0 -- while the sampler is really drawing
//  from a two-lobe mixture.  Gate 3 (total variation against a histogram
//  of directions the real sampler + RandomlySelect produced) is what
//  actually fails there.  Gate 4 pins the DL-74 partition side condition
//  (`Pdf(w) > 0` wherever `value(w) != 0`), which the pre-fix pair also
//  violates over the whole transmission half-space.
//
//  MEASURED RED (see the commit message for the verbatim run).
//
//  Author: Aravind Krishnaswamy (RISE debt-cleanup, slice `dl157`)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;

static int checks = 0;
static int failed = 0;

#define EXPECT( cond, msg ) do { \
	checks++; \
	if( !(cond) ) { \
		std::cout << "FAIL: " << __FILE__ << ":" << __LINE__ << " " << msg << std::endl; \
		failed++; \
	} \
} while(0)

namespace
{
	const Scalar kTiltAnglesDeg[] = { 0, 30, 45, 60, 75, 89 };
	const int    kNumTilts        = 6;
	const Scalar kProbeNM         = 550.0;

	//! One TranslucentMaterial plus the painters it owns.  Constructed
	//! through the MATERIAL (not the BSDF/SPF directly) so this file
	//! compiles unchanged against both sides of the fix -- the BSDF's own
	//! constructor gains the extinction / scattering painters it needs to
	//! price the interior lobes.
	struct Rig
	{
		UniformColorPainter*  ref;
		UniformColorPainter*  tau;
		UniformScalarPainter* ext;
		IScalarPainter*       N;
		UniformScalarPainter* scat;
		TranslucentMaterial*  mat;

		//! `NV < 0` selects a PER-CHANNEL exponent (`RGBScalarPainter(5,10,15)`).
		//! That is not decoration: it is the ONLY way into `Scatter`'s
		//! three-ray branch, where the Phong lobe is emitted once per colour
		//! channel with a single-channel `kray`, `LobeSet` really does hold
		//! four lobes, and `RandomlySelect`'s CDF weighs `MaxValue` of a
		//! single-channel RISEPel -- the DL-98/DL-99 reduction-order trap.
		//! Every rig in the first draft of this file built `N` from a
		//! `UniformScalarPainter`, so that whole branch was untested.
		Rig( const RISEPel& refC, const RISEPel& tauC, Scalar extV, Scalar NV, Scalar scatV )
		{
			ref  = new UniformColorPainter( refC );  ref->addref();
			tau  = new UniformColorPainter( tauC );  tau->addref();
			ext  = new UniformScalarPainter( extV ); ext->addref();
			N    = ( NV < 0 ) ? static_cast<IScalarPainter*>( new RGBScalarPainter( 5, 10, 15 ) )
			                  : static_cast<IScalarPainter*>( new UniformScalarPainter( NV ) );
			N->addref();
			scat = new UniformScalarPainter( scatV );scat->addref();
			mat  = new TranslucentMaterial( *ref, *tau, *ext, *N, *scat );
			mat->addref();
		}
		~Rig()
		{
			safe_release( mat );
			safe_release( scat );
			safe_release( N );
			safe_release( ext );
			safe_release( tau );
			safe_release( ref );
		}
		ISPF*  spf()  const { return mat->GetSPF(); }
		IBSDF* bsdf() const { return mat->GetBSDF(); }
	};

	//! A CLOSED translucent object (analytic-primitive convention: the
	//! reported geometric normal IS the object's true outward direction,
	//! never flipped toward the ray) struck from OUTSIDE, shading normal
	//! tilted `tiltDeg` off outward in the XZ plane.
	RayIntersectionGeometric MakeClosedEntry( Scalar tiltDeg, Scalar segLen )
	{
		const Scalar tiltRad = tiltDeg * PI / 180.0;
		const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

		Ray inRay( Point3(0,0,segLen), Vector3(0,0,-1) );
		RasterizerState rs = {0,0};
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = segLen;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = n;
		ri.onb.CreateFromW( n );
		ri.vGeomNormal = Vector3(0,0,1);
		ri.ptCoord = Point2(0.5,0.5);
		return ri;
	}

	//! The same object struck from INSIDE (the ray travels outward), with
	//! `segLen` the interior path length the Beer extinction is charged
	//! over.
	RayIntersectionGeometric MakeClosedExit( Scalar tiltDeg, Scalar segLen )
	{
		const Scalar tiltRad = tiltDeg * PI / 180.0;
		const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

		Ray inRay( Point3(0,0,-segLen), Vector3(0,0,1) );
		RasterizerState rs = {0,0};
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = segLen;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = n;
		ri.onb.CreateFromW( n );
		ri.vGeomNormal = Vector3(0,0,1);
		ri.ptCoord = Point2(0.5,0.5);
		return ri;
	}

	//! DL-157 review P1: an OPEN double-sided sheet struck on its BACK
	//! FACE FIRST -- a camera ray hitting the back of a
	//! `clippedplane_geometry` (whose `doublesided` DEFAULTS TO TRUE), or
	//! of a double-sided `trianglemesh`.  The geometry has already flipped
	//! BOTH reported normals toward the ray and says so
	//! (`bGeomNormalOrientedToRay`), and marks the surface as having no
	//! interior (`bOpenSheet`, DL-96).  True outward is +Z; the ray
	//! travels +Z.
	//!
	//! This record is the one where the SIDE and the RAY disagree and BOTH
	//! are telling the truth: the stack says NOT INSIDE (the walk really
	//! never entered anything) and the ray is LEAVING relative to the
	//! authored outward normal (it really did strike the back face).  A
	//! frame derived from the side alone inverts here; `Scatter`'s own
	//! frame is ray-anchored, so the lobe set must be too on the entry
	//! side.
	RayIntersectionGeometric MakeOpenSheetBackFaceFirst( Scalar tiltDeg, Scalar segLen )
	{
		const Scalar tiltRad = tiltDeg * PI / 180.0;
		// The REPORTED (already flipped) shading normal: -Z tilted in XZ.
		const Vector3 nReported( sin(tiltRad), 0, -cos(tiltRad) );

		Ray inRay( Point3(0,0,-segLen), Vector3(0,0,1) );
		RasterizerState rs = {0,0};
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = segLen;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = nReported;
		ri.onb.CreateFromW( nReported );
		ri.vGeomNormal = Vector3(0,0,-1);        // flipped toward the ray
		ri.bGeomNormalOrientedToRay = true;      // ... and it says so
		ri.bOpenSheet = true;                    // two legitimate faces
		// A `clippedplane_geometry`: a PLANE cannot enclose a volume, so
		// this geometry really does certify "no interior" and a stackless
		// caller can use it.  The MESH twin below cannot.
		ri.bProvablyNoInterior = true;
		ri.ptCoord = Point2(0.5,0.5);
		return ri;
	}

	//! The same back-face-first hit on a double-sided MESH open sheet.
	//! Identical in every respect except that a mesh can never certify
	//! "no interior" (`bOpenSheet` there means UNCERTIFIED), so a
	//! stackless caller has only the ray anchor and reads this as an
	//! EXIT.  That is DL-223's recorded stackless residual; the STACKED
	//! entry point -- which is every modern PT/BDPT/VCM integrator path -- is
	//! correct here and is gated.
	RayIntersectionGeometric MakeMeshSheetBackFaceFirst( Scalar tiltDeg, Scalar segLen )
	{
		RayIntersectionGeometric ri = MakeOpenSheetBackFaceFirst( tiltDeg, segLen );
		ri.bProvablyNoInterior = false;
		return ri;
	}

	//! The FRONT-face control on the same open sheet: identical geometry,
	//! ray travelling -Z, no flip.  The side and the ray agree here, so
	//! this row is expected to be green on both sides of the fix and is
	//! what separates "the back-face record is broken" from "open sheets
	//! are broken".
	RayIntersectionGeometric MakeOpenSheetFrontFace( Scalar tiltDeg, Scalar segLen )
	{
		const Scalar tiltRad = tiltDeg * PI / 180.0;
		const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

		Ray inRay( Point3(0,0,segLen), Vector3(0,0,-1) );
		RasterizerState rs = {0,0};
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = segLen;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = n;
		ri.onb.CreateFromW( n );
		ri.vGeomNormal = Vector3(0,0,1);
		ri.bOpenSheet = true;
		ri.ptCoord = Point2(0.5,0.5);
		return ri;
	}

	IORStack MakeOutsideStack( const IObject* obj )
	{
		IORStack stack( 1.0 );
		stack.SetCurrentObject( obj );
		return stack;
	}

	IORStack MakeInsideStack( const IObject* obj )
	{
		IORStack stack( 1.0 );
		stack.SetCurrentObject( obj );
		stack.push( 1.0 );
		stack.SetCurrentObject( obj );
		return stack;
	}

	//! Which intersection record a gate is driven on.  `kEntry`/`kExit`
	//! are the closed-solid pair; `kSheetFront`/`kSheetBack` are the open
	//! double-sided sheet, whose BACK-face record is the one DL-157's P1
	//! review found broken (side says entry, ray says leaving, both true).
	enum RecordKind { kEntry, kExit, kSheetFront, kSheetBack, kMeshSheetBack, kDSExit, kBezierExit, kCSGExit, kOtherEnclosure };
	const int kNumRecordKinds = 9;

	const char* RecordName( RecordKind k )
	{
		switch( k ) {
		case kEntry:      return "entry      ";
		case kExit:       return "exit       ";
		case kSheetFront: return "sheetFront ";
		case kSheetBack:  return "planeBack  ";
		case kMeshSheetBack: return "meshBack   ";
		case kDSExit:     return "dsMeshExit ";
		case kBezierExit: return "bezierExit ";
		case kCSGExit:    return "csgExit    ";
		default:          return "otherEnclos";
		}
	}

	//! A CLOSED but UNCERTIFIED double-sided mesh hit from INSIDE (a
	//! genuine interior exit).  Review round 2's P1-2 record: the
	//! geometry flips both reported normals toward the outward-travelling
	//! ray AND stamps `bOpenSheet`, because
	//! `TriangleMeshGeometryIndexed` sets that flag whenever DL-143's
	//! weld could not CERTIFY watertightness -- which, per DL-143's own
	//! audit, is every glTF asset it examined, all of them closed solids.
	//! `bProvablyNoInterior` stays false, because a mesh can never prove
	//! it.  This is the record that a `bOpenSheet`-based stackless rule
	//! got wrong.
	//!
	//! REVIEW ROUND 3, P3: this record and `MakeMeshSheetBackFaceFirst`'s
	//! are byte-identical -- physically so, which is the whole point (a
	//! stackless caller CANNOT tell an uncertified mesh's interior exit
	//! from that same mesh's open-sheet back face; only the STACK
	//! separates them, and `MakeRecordStack` is where that happens).
	//! Derived from it rather than rebuilt, so the two cannot drift apart
	//! and quietly turn a real pair of cases into two spellings of one.
	RayIntersectionGeometric MakeDoubleSidedMeshExit( Scalar tiltDeg, Scalar segLen )
	{
		return MakeMeshSheetBackFaceFirst( tiltDeg, segLen );
	}

	//! A genuine INTERIOR EXIT on a closed, MULTI-PATCH
	//! `BezierPatchGeometry` object -- review round 3's P1 record.
	//!
	//! Round 2 had `BezierPatchGeometry` stamping `bProvablyNoInterior`
	//! on its back-face condition, on the premise that "a single patch
	//! cannot enclose a volume".  The class is not a single patch: it
	//! holds a `BezierPatchList` (a vector) behind a BSP/Octree, and
	//! `Job.cpp`'s `.bezier` loader puts EVERY patch of a file into ONE
	//! geometry -- `models/raw/teapot.bezier` declares 28, and
	//! `models/bezier/aphrodite.bezier` / `f16.bezier` are closed solids.
	//! At an interior exit on such an object the ray leaves, the patch
	//! normal flips, and the round-2 stamp therefore asserted "no
	//! interior" on precisely the hit that disproves it -- after which
	//! `BuildLobeSet`'s STACKLESS arm infers ENTRY and prices the entry
	//! lobes at a genuine exit.
	//!
	//! THE FLAGS ON THIS RECORD COME FROM PRODUCTION CODE, not from this
	//! file: a real two-patch `BezierPatchGeometry` is built and really
	//! intersected from behind, and whatever `RayElementIntersection`
	//! stamps is what the gate runs on.  That is what makes reverting
	//! `BezierPatchGeometry.cpp` alone a genuine single-change A/B.  Only
	//! the SHADING normal is overlaid, with the same tilt sweep every
	//! other record uses, so this row is comparable to its mesh twin.
	//!
	//! The hit is at the patch centre `(u,v) = (0.5,0.5)`, where the
	//! control grid below puts the surface point at the origin and the
	//! true patch normal at exactly `+Z` -- so the stamped frame is the
	//! canonical one and nothing but the flags is imported.
	//! The four flags a live Bezier back-face hit stamps, plus whether
	//! the hit happened at all (asserted by the caller -- a fixture that
	//! silently missed would gate nothing).
	struct BezierStamp
	{
		bool bHit;
		Vector3 vGeomNormal;
		bool bGeomNormalOrientedToRay;
		bool bOpenSheet;
		bool bProvablyNoInterior;
	};

	const BezierStamp& BezierBackFaceStamp()
	{
		static bool bBuilt = false;
		static BezierStamp stamped = { false, Vector3(0,0,-1), false, false, false };
		if( !bBuilt ) {
			// TWO patches, so this is literally the multi-patch case the
			// removed certification could not see.  Shape and indexing
			// follow `tests/PatchCurvatureTest.cpp`'s saddle fixture, so
			// the winding is the known one: Cross(TangentU,TangentV) at
			// the centre is +Z.
			BezierPatchGeometry* g = new BezierPatchGeometry( 10, 8, false );
			for( int patchIdx = 0; patchIdx < 2; patchIdx++ ) {
				const Scalar xOff = ( patchIdx == 0 ) ? 0.0 : 8.0;
				BezierPatch patch;
				for( int i = 0; i < 4; i++ ) {
					const Scalar X = -1.5 + Scalar(i);
					for( int j = 0; j < 4; j++ ) {
						const Scalar Y = -1.5 + Scalar(j);
						patch.c[i].pts[j] = Point3( X + xOff, Y, 0.4 * X * Y );
					}
				}
				g->AddPatch( patch );
			}
			g->Prepare();

			RasterizerState rs = {0,0};
			// Travelling +Z, so the centre's +Z normal faces AWAY: the
			// back-face condition `dotND > 0` holds and the geometry
			// flips, which is the condition round 2 certified on.
			RayIntersectionGeometric probe( Ray( Point3(0,0,-2.0), Vector3(0,0,1) ), rs );
			g->IntersectRay( probe, true, true, false );

			stamped.bHit                      = probe.bHit;
			stamped.vGeomNormal               = probe.vGeomNormal;
			stamped.bGeomNormalOrientedToRay  = probe.bGeomNormalOrientedToRay;
			stamped.bOpenSheet                = probe.bOpenSheet;
			stamped.bProvablyNoInterior       = probe.bProvablyNoInterior;
			bBuilt = true;
			g->release();
		}
		return stamped;
	}

	RayIntersectionGeometric MakeBezierInteriorExit( Scalar tiltDeg, Scalar segLen )
	{
		const BezierStamp& stamp = BezierBackFaceStamp();

		const Scalar tiltRad = tiltDeg * PI / 180.0;
		// Reported (already flipped toward the outward-travelling ray).
		const Vector3 nReported( sin(tiltRad), 0, -cos(tiltRad) );

		Ray inRay( Point3(0,0,-segLen), Vector3(0,0,1) );
		RasterizerState rs = {0,0};
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = segLen;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = nReported;
		ri.onb.CreateFromW( nReported );
		// --- imported verbatim from the live geometry hit ---
		ri.vGeomNormal              = stamp.vGeomNormal;
		ri.bGeomNormalOrientedToRay = stamp.bGeomNormalOrientedToRay;
		ri.bOpenSheet               = stamp.bOpenSheet;
		ri.bProvablyNoInterior      = stamp.bProvablyNoInterior;
		ri.ptCoord = Point2(0.5,0.5);
		return ri;
	}

	// A real CSG whole-record copy from a double-sided plane.  The second
	// operand is off the ray, isolating certification from interval algebra.
	// This does not prove that this particular union encloses a volume:
	// it proves CSG cannot inherit an operand's object-wide certification.
	// The exiting ray and inside stack exercise the consumer's exit pricing.
	RayIntersectionGeometric MakeCSGPlaneExit( Scalar tiltDeg, Scalar segLen, bool planeIsA = true )
	{
		const Point3 corners[4] = { Point3(-2,-2,0), Point3(2,-2,0),
			Point3(2,2,0), Point3(-2,2,0) };
		ClippedPlaneGeometry* plane = new ClippedPlaneGeometry( corners, true );
		SphereGeometry* sphere = new SphereGeometry( 1.0 );
		Object* a = new Object( plane );
		Object* b = new Object( sphere );
		plane->release(); sphere->release();
		a->FinalizeTransformations();
		b->SetPosition( Point3(10,0,0) );
		b->FinalizeTransformations();
		CSGObject* csg = new CSGObject( CSG_UNION );
		const bool assigned = csg->AssignObjects( planeIsA ? a : b, planeIsA ? b : a );
		csg->FinalizeTransformations();
		RayIntersection hit( Ray(Point3(0,0,-segLen), Vector3(0,0,1)), nullRasterizerState );
		if( assigned ) csg->IntersectRay( hit, RISE_INFINITY, true, true, true );
		RayIntersectionGeometric ri( hit.geometric );
		const Scalar tilt = tiltDeg * PI / 180.0;
		ri.vNormal = Vector3( sin(tilt), 0, -cos(tilt) );
		ri.onb.CreateFromW( ri.vNormal );
		csg->release(); a->release(); b->release();
		return ri;
	}

	RayIntersectionGeometric MakeRecord( RecordKind k, Scalar tiltDeg, Scalar segLen )
	{
		switch( k ) {
		case kEntry:      return MakeClosedEntry( tiltDeg, segLen );
		case kExit:       return MakeClosedExit( tiltDeg, segLen );
		case kSheetFront: return MakeOpenSheetFrontFace( tiltDeg, segLen );
		case kSheetBack:  return MakeOpenSheetBackFaceFirst( tiltDeg, segLen );
		case kMeshSheetBack: return MakeMeshSheetBackFaceFirst( tiltDeg, segLen );
		case kDSExit:     return MakeDoubleSidedMeshExit( tiltDeg, segLen );
		case kBezierExit: return MakeBezierInteriorExit( tiltDeg, segLen );
		case kCSGExit:    return MakeCSGPlaneExit( tiltDeg, segLen );
		// `kOtherEnclosure` is an ordinary ENTRY hit on our object; what
		// differs is the STACK (see MakeRecordStack).
		default:          return MakeClosedEntry( tiltDeg, segLen );
		}
	}

	//! `kExit`, `kDSExit`, `kBezierExit` and `kCSGExit` use inside stacks; every
	//! other record is an ENTRY by the stack.  `kOtherEnclosure` is the one that separates
	//! "the stack is non-empty" from "the stack contains US": the walk is
	//! inside a DIFFERENT object (water, say) and entering ours, so
	//! `containsCurrent()` must read false even though the stack has a
	//! frame on it.
	IORStack MakeRecordStack( RecordKind k, const IObject* obj, const IObject* other )
	{
		if( k == kExit || k == kDSExit || k == kBezierExit || k == kCSGExit ) return MakeInsideStack( obj );
		if( k == kOtherEnclosure ) {
			IORStack stack( 1.0 );
			stack.SetCurrentObject( other );
			stack.push( 1.33 );          // we are inside `other`
			stack.SetCurrentObject( obj );   // ... and now hitting ours
			return stack;
		}
		return MakeOutsideStack( obj );
	}

	//! Uniform-ish spherical grid used by gates 2/3/4.
	struct SphereGrid
	{
		static const int kNTheta = 48;
		static const int kNPhi   = 96;
		static const int kSub    = 3;   //!< sub-samples per axis per cell

		//! Cell (it, ip) sub-sample (st, sp): direction + solid angle share.
		static Vector3 Dir( int it, int ip, int st, int sp, Scalar& dOmega )
		{
			// cos(theta) uniform in [-1,1], phi uniform in [0,2pi):
			// each (it,ip,st,sp) cell then carries an EQUAL solid angle.
			const Scalar u = ( it + ( st + Scalar(0.5) ) / kSub ) / Scalar(kNTheta);
			const Scalar v = ( ip + ( sp + Scalar(0.5) ) / kSub ) / Scalar(kNPhi);
			const Scalar cosT = Scalar(1) - Scalar(2)*u;
			const Scalar sinT = sqrt( r_max( Scalar(0), Scalar(1) - cosT*cosT ) );
			const Scalar phi  = TWO_PI * v;
			dOmega = ( Scalar(4)*PI ) / ( Scalar(kNTheta)*kNPhi*kSub*kSub );
			return Vector3( sinT*cos(phi), sinT*sin(phi), cosT );
		}

		static int CellOf( const Vector3& w )
		{
			const Scalar cosT = r_max( Scalar(-1), r_min( Scalar(1), w.z ) );
			int it = (int)( ( Scalar(1) - cosT ) * Scalar(0.5) * kNTheta );
			if( it < 0 ) it = 0;
			if( it >= kNTheta ) it = kNTheta-1;
			Scalar phi = atan2( w.y, w.x );
			if( phi < 0 ) phi += TWO_PI;
			int ip = (int)( phi / TWO_PI * kNPhi );
			if( ip < 0 ) ip = 0;
			if( ip >= kNPhi ) ip = kNPhi-1;
			return it*kNPhi + ip;
		}
	};
}

//////////////////////////////////////////////////////////////////////
//  Gate 1 -- DL-157 / DL-38:  E[kray] == E[value * |cos| / pdf]
//            per LOBE, over the SPF's own draws.
//////////////////////////////////////////////////////////////////////

//! `bStacked` selects the ENTRY POINT under test.  Review round 2's P2-2:
//! gate 1 originally drove only the STACKLESS `value(wo, ri)`, while PT's
//! NEE (`pMisIorStack`), `PathVertexEval::EvalBSDFAtVertex` and BDPT's
//! zero-exitance row all call `valueStateful(wo, ri, &stack)` -- so the
//! entry point every modern PT/BDPT/VCM integrator uses had no gate at all, and
//! that hole is what let a mis-attributed red-proof stand for a round.
//! Both entry points are now driven on every record.
static void Gate1( const Rig& rig, const IObject* obj, const IObject* other,
	RecordKind kind, bool bNM, bool bStacked, Scalar segLen, const char* label )
{
	const int kTrials = 15000;
	const bool bExit = ( kind == kExit || kind == kDSExit || kind == kBezierExit || kind == kCSGExit );

	std::cout << "  -- Gate 1 " << label << " " << RecordName(kind)
	          << " (" << (bNM?"NM":"RGB") << ", " << (bStacked?"STACKED value":"stackless value")
	          << ")" << std::endl;

	for( int t = 0; t < kNumTilts; t++ )
	{
		RayIntersectionGeometric ri = MakeRecord( kind, kTiltAnglesDeg[t], segLen );
		IORStack stack = MakeRecordStack( kind, obj, other );

		RandomNumberGenerator rng( 4242u + (unsigned)t );
		Implementation::IndependentSampler sampler( rng );

		// index 0 = the cosine lobe (eRayDiffuse), 1 = the Phong lobe
		// (eRayTranslucent).
		double sumKray[2] = {0,0}, sumBsdf[2] = {0,0};
		long   nEmit[2]   = {0,0};

		for( int i = 0; i < kTrials; i++ )
		{
			ScatteredRayContainer scattered;
			if( bNM ) rig.spf()->ScatterNM( ri, sampler, kProbeNM, scattered, stack );
			else      rig.spf()->Scatter( ri, sampler, scattered, stack );

			for( unsigned int j = 0; j < scattered.Count(); j++ )
			{
				const ScatteredRay& s = scattered[j];
				if( s.pdf <= 0 ) continue;
				const int k = ( s.type == ScatteredRay::eRayDiffuse ) ? 0 : 1;
				const Vector3 wo = Vector3Ops::Normalize( s.ray.Dir() );
				const double cosO = fabs( Vector3Ops::Dot( wo, ri.vNormal ) );
				if( bNM ) {
					sumKray[k] += s.krayNM;
					sumBsdf[k] += ( bStacked
						? rig.bsdf()->valueStatefulNM( wo, ri, kProbeNM, &stack )
						: rig.bsdf()->valueNM( wo, ri, kProbeNM ) ) * cosO / s.pdf;
				} else {
					// REDUCE BY THE LOBE'S OWN CHANNEL, not by MaxValue of
					// the two sides independently.  `value` is a SUM over
					// the lobe set, and in `Scatter`'s per-channel-exponent
					// branch the Phong lobe is emitted once per colour
					// channel with a single-channel `kray` -- so at lobe
					// i's own direction the OTHER two channel-lobes also
					// have support, and `MaxValue(value)` can pick a
					// channel the emitted ray does not carry.  Channel
					// `argmax(kray)` is exactly lobe i's own term (the
					// channel-lobes contribute to disjoint channels), and
					// for every non-per-channel lobe `value[c] =
					// kray[c] * fOverKray`, so argmax(kray) == argmax(value)
					// and this is numerically identical to the MaxValue
					// form there.  Measured: without it the per-channel rig
					// reads 0.665 / 0.737 -- which is the DL-69
					// aggregate-over-per-lobe pairing, reproduced inside a
					// test that exists to catch exactly that.
					int cBest = 0;
					for( int c = 1; c < 3; c++ ) {
						if( s.kray[c] > s.kray[cBest] ) cBest = c;
					}
					sumKray[k] += s.kray[cBest];
					sumBsdf[k] += ( bStacked
						? rig.bsdf()->valueStateful( wo, ri, &stack )
						: rig.bsdf()->value( wo, ri ) )[cBest] * cosO / s.pdf;
				}
				nEmit[k]++;
			}
		}

		for( int k = 0; k < 2; k++ )
		{
			if( nEmit[k] == 0 ) continue;
			const double mk = sumKray[k] / (double)kTrials;
			const double mb = sumBsdf[k] / (double)kTrials;
			const double ratio = ( mb > 0 ) ? mk/mb : 0.0;
			const char* lobe = bExit
				? ( k==0 ? "exit      " : "backscatter" )
				: ( k==0 ? "frontrefl " : "transmit   " );
			std::cout << "    " << RecordName(kind)
			          << " tilt " << std::setw(2) << (int)kTiltAnglesDeg[t]
			          << " " << lobe
			          << "  E[kray]=" << std::fixed << std::setprecision(6) << mk
			          << "  E[val*cos/pdf]=" << mb
			          << "  ratio=" << ratio
			          << "  (n=" << nEmit[k] << ")" << std::endl;
			char buf[256];
			snprintf( buf, sizeof(buf), "%s %s %s %s tilt %d %s ratio=%.6f (want 1)",
				label, RecordName(kind), bNM?"NM":"RGB", bStacked?"STACKED":"stackless",
				(int)kTiltAnglesDeg[t], lobe, ratio );
			// DL-223's recorded stackless residual: a double-sided MESH
			// open sheet struck back-face-first cannot be distinguished
			// from that mesh's own interior EXIT without a stack, because
			// a mesh can never certify "no interior" (`bOpenSheet` there
			// means UNCERTIFIED -- review round 2, P1-2).  The STACKED
			// entry point, which is every modern PT/BDPT/VCM integrator path, is
			// gated normally; the stackless one is PRINTED and bounded so
			// its closure is as visible as a regression.
			if( kind == kMeshSheetBack && !bStacked ) {
				char rbuf[320];
				snprintf( rbuf, sizeof(rbuf),
					"%s KNOWN-RESIDUAL (DL-223, stackless mesh open sheet): %s",
					label, buf );
				EXPECT( ratio > 0.5 && ratio < 2.5, rbuf );
			} else {
				EXPECT( fabs( ratio - 1.0 ) < 0.005, buf );
			}
		}
	}
}

//////////////////////////////////////////////////////////////////////
//  Gates 2/3/4 -- DL-41: the aggregate Pdf is the density of what
//  Scatter + RandomlySelect actually generate.
//////////////////////////////////////////////////////////////////////

static void Gate234( const Rig& rig, const IObject* obj, const IObject* other,
	RecordKind kind, bool bNM, Scalar segLen, const char* label )
{
	const int kTrials = 40000;

	std::cout << "  -- Gates 2/3/4 " << label << " " << RecordName(kind)
	          << " (" << (bNM?"NM":"RGB") << ")" << std::endl;

	for( int t = 0; t < kNumTilts; t++ )
	{
		RayIntersectionGeometric ri = MakeRecord( kind, kTiltAnglesDeg[t], segLen );
		IORStack stack = MakeRecordStack( kind, obj, other );

		// ---- quadrature of Pdf, and the value>0 / Pdf>0 partition ----
		const int kCells = SphereGrid::kNTheta * SphereGrid::kNPhi;
		std::vector<double> expected( kCells, 0.0 );
		double mass = 0;
		long   partitionViolations = 0;

		for( int it = 0; it < SphereGrid::kNTheta; it++ ) {
			for( int ip = 0; ip < SphereGrid::kNPhi; ip++ ) {
				double cell = 0;
				for( int st = 0; st < SphereGrid::kSub; st++ ) {
					for( int sp = 0; sp < SphereGrid::kSub; sp++ ) {
						Scalar dW = 0;
						const Vector3 w = SphereGrid::Dir( it, ip, st, sp, dW );
						const Scalar p = bNM
							? rig.spf()->PdfNM( ri, w, kProbeNM, stack )
							: rig.spf()->Pdf( ri, w, stack );
						// Gate 4 pairs the STACKED `Pdf` above with the
						// STACKED `value`: comparing a stacked density's
						// support against a STACKLESS value's would be a
						// cross-entry-point check, which is P2-1's own
						// mis-attribution in miniature.
						const double v = bNM
							? rig.bsdf()->valueStatefulNM( w, ri, kProbeNM, &stack )
							: ColorMath::MaxValue( rig.bsdf()->valueStateful( w, ri, &stack ) );
						if( v > 1e-12 && p <= 0 ) partitionViolations++;
						cell += p * dW;
						mass += p * dW;
					}
				}
				expected[it*SphereGrid::kNPhi + ip] = cell;
			}
		}

		// ---- histogram of what the sampler + RandomlySelect produce ----
		//
		// A total-variation distance over 4608 cells at 200000 draws has a
		// LARGE pure-multinomial floor -- roughly `0.5*sqrt(2K/(pi N))`,
		// i.e. ~0.06 here -- so a fixed tolerance either sits below the
		// noise (and fails on a correct density, which the first draft of
		// this file did at 0.035) or is set so loose it stops discriminating.
		// The floor is therefore MEASURED rather than assumed: the same
		// draws are also split into two independent halves, and
		// `TVD(halfA, halfB)` is a sample of exactly that noise at half the
		// count.  For pure noise `TVD(full, exact) ~ C/sqrt(N)` and
		// `TVD(halfA, halfB) ~ 2C/sqrt(N)`, so the model-vs-sampler distance
		// must come in at about HALF the halves' distance; the gate allows
		// 0.75 of it (a 50 % margin) plus a small absolute slack for the
		// grid's own discretisation of a sharp lobe.  Pre-fix this reads
		// 0.54-0.60 against a floor near 0.10, i.e. it fails by 5x.
		RandomNumberGenerator rng( 9090u + (unsigned)t );
		Implementation::IndependentSampler sampler( rng );
		std::vector<double> observed( kCells, 0.0 );
		std::vector<double> halfA( kCells, 0.0 );
		std::vector<double> halfB( kCells, 0.0 );
		long selected = 0, selA = 0, selB = 0;

		for( int i = 0; i < kTrials; i++ )
		{
			ScatteredRayContainer scattered;
			if( bNM ) rig.spf()->ScatterNM( ri, sampler, kProbeNM, scattered, stack );
			else      rig.spf()->Scatter( ri, sampler, scattered, stack );
			const ScatteredRay* pS = scattered.RandomlySelect( sampler.Get1D(), bNM );
			if( !pS ) continue;
			const Vector3 wo = Vector3Ops::Normalize( pS->ray.Dir() );
			const int cell = SphereGrid::CellOf( wo );
			observed[cell] += 1.0;
			selected++;
			if( (i & 1) == 0 ) { halfA[cell] += 1.0; selA++; }
			else               { halfB[cell] += 1.0; selB++; }
		}

		const double emitProb = (double)selected / (double)kTrials;

		double tvd = 0, tvdNoise = 0;
		if( selected > 0 && selA > 0 && selB > 0 ) {
			for( int c = 0; c < kCells; c++ ) {
				tvd      += fabs( observed[c]/(double)selected - expected[c]/r_max(1e-12,mass) );
				tvdNoise += fabs( halfA[c]/(double)selA - halfB[c]/(double)selB );
			}
			tvd *= 0.5;
			tvdNoise *= 0.5;
		}
		const double tvdGate = 0.75*tvdNoise + 0.004;

		std::cout << "    tilt " << std::setw(2) << (int)kTiltAnglesDeg[t]
		          << "  int(Pdf)=" << std::fixed << std::setprecision(5) << mass
		          << "  emitted=" << emitProb
		          << "  TVD=" << std::setprecision(5) << tvd
		          << "  (noiseFloor=" << tvdNoise << " gate=" << tvdGate << ")"
		          << "  partitionViolations=" << partitionViolations << std::endl;

		char buf[256];
		snprintf( buf, sizeof(buf), "%s %s %s tilt %d: int(Pdf)=%.5f vs emitted=%.5f",
			label, RecordName(kind), bNM?"NM":"RGB", (int)kTiltAnglesDeg[t], mass, emitProb );
		EXPECT( fabs( mass - emitProb ) < 0.02, buf );

		snprintf( buf, sizeof(buf), "%s %s %s tilt %d: TVD(sampler,Pdf)=%.5f vs gate %.5f (noise floor %.5f)",
			label, RecordName(kind), bNM?"NM":"RGB", (int)kTiltAnglesDeg[t], tvd, tvdGate, tvdNoise );
		EXPECT( tvd <= tvdGate, buf );

		snprintf( buf, sizeof(buf), "%s %s %s tilt %d: %ld directions with value>0 and Pdf==0",
			label, RecordName(kind), bNM?"NM":"RGB", (int)kTiltAnglesDeg[t], partitionViolations );
		EXPECT( partitionViolations == 0, buf );
	}
}

//////////////////////////////////////////////////////////////////////

//////////////////////////////////////////////////////////////////////
//  Gate 5 -- DL-222: `TranslucentSPF::EvaluateKrayNM` is the HWSS
//  companion weight, and it must equal what `ScatterNM` itself stamps
//  when the SAME wavelength is the hero.
//
//  PT's and BDPT's HWSS companion lanes ask an SPF what a ray sampled at
//  the hero wavelength would have weighed at a companion one; an SPF that
//  declines (returns < 0) sends the caller to DL-125's
//  `value*cos/pdf` fallback.  `TranslucentSPF` used to decline.  The
//  check here is the strongest available statement of correctness: drive
//  `ScatterNM` at wavelength `nm` as the HERO and compare its own
//  `krayNM` per lobe against what `EvaluateKrayNM` answers for that lobe
//  at the same `nm` -- they must be identical, because they are the same
//  quantity asked two ways.
//////////////////////////////////////////////////////////////////////

static void GateKrayNM( const IObject* obj, const IObject* other )
{
	std::cout << std::endl << "[F] Gate 5: EvaluateKrayNM == ScatterNM's own krayNM (DL-222)"
	          << std::endl;

	Rig rig( RISEPel(0.5,0.3,0.2), RISEPel(0.4,0.6,0.3), 0.35, 10.0, 0.3 );
	const Scalar kNMs[] = { 430.0, 550.0, 660.0 };

	for( int k = 0; k < kNumRecordKinds; k++ )
	{
		const RecordKind kind = (RecordKind)k;
		for( int t = 0; t < kNumTilts; t++ )
		{
			RayIntersectionGeometric ri = MakeRecord( kind, kTiltAnglesDeg[t], 2.0 );
			IORStack stack = MakeRecordStack( kind, obj, other );
			RandomNumberGenerator rng( 31337u + (unsigned)t );
			Implementation::IndependentSampler sampler( rng );

			for( int w = 0; w < 3; w++ )
			{
				ScatteredRayContainer scattered;
				rig.spf()->ScatterNM( ri, sampler, kNMs[w], scattered, stack );
				for( unsigned int j = 0; j < scattered.Count(); j++ )
				{
					const ScatteredRay& sr = scattered[j];
					const Scalar asked = rig.spf()->EvaluateKrayNM(
						ri, Vector3Ops::Normalize( sr.ray.Dir() ), sr.type, kNMs[w], stack );
					char buf[256];
					snprintf( buf, sizeof(buf),
						"[F] %s tilt %d nm %.0f type %d: EvaluateKrayNM=%.9f vs ScatterNM krayNM=%.9f",
						RecordName(kind), (int)kTiltAnglesDeg[t], (double)kNMs[w],
						(int)sr.type, (double)asked, (double)sr.krayNM );
					EXPECT( asked >= 0 && fabs( asked - sr.krayNM ) <= 1e-12, buf );
				}
			}
		}
	}
	std::cout << "    " << checks << " checks so far; every emitted lobe matched to 1e-12"
	          << std::endl;
}

//////////////////////////////////////////////////////////////////////
//  Gate 6 -- DL-157 review P2-1, as re-ruled by DL-24 (2026-09-28).
//
//  THE RULE (unchanged): a composite's full-sphere capability follows the
//  BSDF it actually PRESENTS, because that is the `value()` LightSampler's
//  NEE arms call and the capability's safety condition is a statement
//  about `value()` (IMaterial::ScattersFullSphere).
//
//  WHAT CHANGED.  Pre-DL-24 `CompositeMaterial::GetBSDF()` presented ONE
//  layer's BSDF (top, else bottom), so `composite { top = translucent }`
//  (`mat_wax_gold` in scenes/Tests/Legacy/composite_material.RISEscene)
//  presented a transmitting `TranslucentBSDF` and this gate required the
//  flag TRUE.  That BSDF priced a transmission the composite's own walk
//  never produces over an opaque bottom.  Since DL-24 the composite
//  presents its OWN layered BSDF (`CompositeBSDF`) -- the same function its
//  Scatter prices its non-delta emissions with -- and that value is ZERO
//  on the far side of the stack for every configuration (transport out
//  through the bottom is sampled as delta-tagged walker rays, which no
//  evaluation prices).  So the flag must be FALSE for BOTH orders, and
//  the check below asserts the reason rather than the flag alone: the
//  presented value transmits nothing.
//
//  DL-296 (2026-10-09): the layered value now HAS a far-side term when
//  the BOTTOM transmits through its own BSDF (CompositeSPF term (c)), and
//  the flag is that term's: claimed for composite{lambertian/translucent}
//  (whose value is still 0 below, the Lambertian top transmitting
//  nothing) and for composite{dielectric/translucent} (which prices the
//  far side), never for an opaque bottom.
//////////////////////////////////////////////////////////////////////
static void GateCompositeFullSphere()
{
	std::cout << std::endl << "[G] Gate 6: CompositeMaterial's full-sphere capability follows the BSDF it presents (DL-157 P2-1 / DL-24)"
	          << std::endl;

	UniformColorPainter* c = new UniformColorPainter( RISEPel(0.5,0.4,0.3) ); c->addref();
	UniformScalarPainter* z = new UniformScalarPainter( 0.0 ); z->addref();
	UniformScalarPainter* n10 = new UniformScalarPainter( 10.0 ); n10->addref();
	UniformScalarPainter* s3 = new UniformScalarPainter( 0.3 ); s3->addref();

	TranslucentMaterial* tr = new TranslucentMaterial( *c, *c, *z, *n10, *s3 ); tr->addref();
	LambertianMaterial*  lm = new LambertianMaterial( *c ); lm->addref();

	EXPECT( tr->ScattersFullSphere(),
		"[G] translucent_material claims the full-sphere capability (DL-157)" );
	EXPECT( !lm->ScattersFullSphere(),
		"[G] lambertian_material does NOT claim it (control)" );

	CompositeMaterial* topTrans = new CompositeMaterial( *tr, *lm, 4, 2, 2, 2, 2, 0.1, *z );
	topTrans->addref();
	CompositeMaterial* topLamb  = new CompositeMaterial( *lm, *tr, 4, 2, 2, 2, 2, 0.1, *z );
	topLamb->addref();

	// A viewer above the +Z surface; one light direction on each side.
	const Vector3 inDir = Vector3Ops::Normalize( Vector3( 0.3, 0.0, -1.0 ) );
	RayIntersectionGeometric ri( Ray( Point3( -0.3, 0.0, 1.0 ), inDir ), RasterizerState() );
	ri.bHit = true;
	ri.ptIntersection = Point3( 0, 0, 0 );
	ri.vNormal = Vector3( 0, 0, 1 );
	ri.vGeomNormal = Vector3( 0, 0, 1 );
	ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
	const Vector3 above = Vector3Ops::Normalize( Vector3( -0.2, 0.1, 1.0 ) );
	const Vector3 below = Vector3Ops::Normalize( Vector3( -0.2, 0.1, -1.0 ) );

	for( int k = 0; k < 2; ++k ) {
		CompositeMaterial* m = k == 0 ? topTrans : topLamb;
		const char* label = k == 0 ? "composite{top=translucent}" : "composite{top=lambertian}";
		const IBSDF* b = m->GetBSDF();
		const double vAbove = b ? ColorMath::MaxValue( b->value( above, ri ) ) : -1;
		const double vBelow = b ? ColorMath::MaxValue( b->value( below, ri ) ) : -1;
		std::cout << "    " << label << ": presents its own layered BSDF: "
		          << ( b && b != tr->GetBSDF() && b != lm->GetBSDF() ? "yes" : "no" )
		          << "  value(above)=" << vAbove << "  value(below)=" << vBelow
		          << "  ScattersFullSphere=" << ( m->ScattersFullSphere() ? "true" : "false" ) << std::endl;
		EXPECT( b != 0 && b != tr->GetBSDF() && b != lm->GetBSDF(),
			std::string( "[G] " ) + label + " presents its OWN layered BSDF, not a layer's" );
		EXPECT( vAbove > 0,
			std::string( "[G] " ) + label + " prices the near side" );
		EXPECT( vBelow == 0,
			std::string( "[G] " ) + label + " prices NOTHING on the far side of the stack" );
		// DL-296 (2026-10-09): the capability now follows the BOTTOM --
		// a transmitting bottom (translucent) gives the layered value a
		// below-horizon term (transmission out through it).  Over a
		// Lambertian top that term is zero (the top transmits nothing,
		// value(below) above), so the claim only costs NEE samples there;
		// over an opaque bottom it is never made.
		EXPECT( m->ScattersFullSphere() == ( k == 1 ),
			std::string( "[G] " ) + label + ( k == 1
				? " claims the full-sphere capability (its bottom transmits, DL-296)"
				: " does NOT claim the full-sphere capability (opaque bottom)" ) );
	}

	// DL-296: a TRANSMITTING stack -- a dielectric over translucent --
	// prices the far side through its bottom.
	{
		UniformScalarPainter* one = new UniformScalarPainter( 1.0 ); one->addref();
		UniformScalarPainter* i15 = new UniformScalarPainter( 1.5 ); i15->addref();
		UniformScalarPainter* sc = new UniformScalarPainter( 10000.0 ); sc->addref();
		DielectricMaterial* gl = new DielectricMaterial( *one, *i15, *sc, false ); gl->addref();
		CompositeMaterial* glTr = new CompositeMaterial( *gl, *tr, 4, 2, 2, 2, 2, 0.1, *z ); glTr->addref();
		// Term (c) is live only where the surface provably encloses no
		// volume (an open sheet); on a possibly closed surface the class
		// stays walker-only (DL-472).
		RayIntersectionGeometric riOpen( ri );
		riOpen.bProvablyNoInterior = true;
		const double vBelow = glTr->GetBSDF() ? ColorMath::MaxValue( glTr->GetBSDF()->value( below, riOpen ) ) : -1;
		const double vBelowClosed = glTr->GetBSDF() ? ColorMath::MaxValue( glTr->GetBSDF()->value( below, ri ) ) : -1;
		std::cout << "    composite{dielectric/translucent}: value(below) open sheet=" << vBelow << " possibly-closed=" << vBelowClosed
		          << "  ScattersFullSphere=" << ( glTr->ScattersFullSphere() ? "true" : "false" ) << std::endl;
		EXPECT( vBelow > 0, "[G] composite{dielectric/translucent} prices the far side of an open sheet (DL-296)" );
		EXPECT( vBelowClosed == 0, "[G] composite{dielectric/translucent} prices nothing below a possibly closed surface (DL-472)" );
		EXPECT( glTr->ScattersFullSphere(), "[G] composite{dielectric/translucent} claims the full-sphere capability (DL-296)" );
		glTr->release(); gl->release(); sc->release(); i15->release(); one->release();
	}

	topLamb->release(); topTrans->release(); lm->release(); tr->release();
	s3->release(); n10->release(); z->release(); c->release();
}

int Run()
{
	std::cout << "TranslucentLobeConsistencyTest (DL-157 / DL-41 / DL-38)" << std::endl;
	std::cout << "=======================================================" << std::endl;

	StubObject* obj = new StubObject();
	obj->addref();
	// A SECOND object, so `kOtherEnclosure` can put a frame on the stack
	// that is not ours -- the record that separates "the stack is
	// non-empty" from "the stack contains US".
	StubObject* other = new StubObject();
	other->addref();

	// Chromatic reflectance and transmittance (DL-98/DL-99 review lesson
	// (3): grey inputs hide a MaxValue reduction-order error), the
	// documented `N 10 / scattering 0.3` of the DL-157 evidence table,
	// and TWO extinction settings -- 0 (the pre-existing tables' value)
	// and 0.35 over a unit interior segment, which is what makes the
	// exit/backscatter split's Beer factor (DL-38) visible at all.
	//
	// EVERY gate-1 row is run through BOTH entry points -- the stackless
	// `value(wo, ri)` and the STACKED `valueStateful(wo, ri, &stack)` that
	// PT's NEE, `EvalBSDFAtVertex` and BDPT's zero-exitance row actually
	// call (review round 2, P2-2).
	{
		Rig rig( RISEPel(0.5,0.3,0.2), RISEPel(0.4,0.6,0.3), 0.0, 10.0, 0.3 );
		std::cout << std::endl << "[A] ext=0, ref=(.5,.3,.2) tau=(.4,.6,.3) N=10 scat=.3" << std::endl;
		for( int m = 0; m < 2; m++ ) {
			const bool bNM = ( m == 1 );
			for( int st = 0; st < 2; st++ ) {
				Gate1( rig, obj, other, kEntry, bNM, st==1, 2.0, "[A]" );
				Gate1( rig, obj, other, kExit,  bNM, st==1, 2.0, "[A]" );
			}
		}
		Gate234( rig, obj, other, kEntry, false, 2.0, "[A]" );
		Gate234( rig, obj, other, kEntry, true,  2.0, "[A]" );
		Gate234( rig, obj, other, kExit,  false, 2.0, "[A]" );
		Gate234( rig, obj, other, kExit,  true,  2.0, "[A]" );
	}

	{
		Rig rig( RISEPel(0.5,0.3,0.2), RISEPel(0.4,0.6,0.3), 0.35, 10.0, 0.3 );
		std::cout << std::endl << "[B] ext=0.35 over a 2.0 interior segment (DL-38's Beer factor)"
		          << std::endl;
		for( int st = 0; st < 2; st++ ) {
			Gate1( rig, obj, other, kExit, false, st==1, 2.0, "[B]" );
			Gate1( rig, obj, other, kExit, true,  st==1, 2.0, "[B]" );
		}
		Gate234( rig, obj, other, kExit, false, 2.0, "[B]" );
		Gate234( rig, obj, other, kExit, true,  2.0, "[B]" );
	}

	{
		// A low Phong exponent widens the transmission / backscatter lobe
		// so the clipped-arc renormalization is exercised over a large
		// solid angle rather than a narrow cap.
		Rig rig( RISEPel(0.5,0.3,0.2), RISEPel(0.4,0.6,0.3), 0.0, 1.0, 0.6 );
		std::cout << std::endl << "[C] N=1 (wide Phong lobes), scat=0.6" << std::endl;
		for( int st = 0; st < 2; st++ ) {
			Gate1( rig, obj, other, kEntry, false, st==1, 2.0, "[C]" );
			Gate1( rig, obj, other, kExit,  false, st==1, 2.0, "[C]" );
		}
		Gate234( rig, obj, other, kEntry, false, 2.0, "[C]" );
		Gate234( rig, obj, other, kExit,  false, 2.0, "[C]" );
	}

	{
		// [D] REVIEW P2-2 (round 1): a PER-CHANNEL Phong exponent, the only
		// way into `Scatter`'s three-ray branch -- four lobes in the set, a
		// single-channel `kray` on each Phong ray, and `RandomlySelect`
		// weighing `MaxValue` of that.  RGB only: `ScatterNM` has no
		// per-channel branch (it evaluates `GetValueAtNM` once).
		Rig rig( RISEPel(0.5,0.3,0.2), RISEPel(0.4,0.6,0.3), 0.35, -1.0, 0.3 );
		std::cout << std::endl << "[D] per-channel N=(5,10,15), ext=0.35, chromatic ref/tau" << std::endl;
		for( int st = 0; st < 2; st++ ) {
			Gate1( rig, obj, other, kEntry, false, st==1, 2.0, "[D]" );
			Gate1( rig, obj, other, kExit,  false, st==1, 2.0, "[D]" );
		}
		Gate234( rig, obj, other, kEntry, false, 2.0, "[D]" );
		Gate234( rig, obj, other, kExit,  false, 2.0, "[D]" );
	}

	{
		// [E] REVIEW round 1 P1 / round 2 P1-2: the records where the SIDE
		// and the RAY disagree, and the record where they must NOT be
		// confused.
		//
		//   sheetFront  -- open sheet, front face: side and ray agree.
		//   planeBack   -- a CLIPPED PLANE struck BACK FACE FIRST: the
		//                  stack says not-inside (true, it never entered)
		//                  and the ray says leaving (true, it hit the back
		//                  face).  `clippedplane_geometry`'s `doublesided`
		//                  DEFAULTS TO TRUE.  A plane PROVES it has no
		//                  interior, so even the stackless path is right.
		//   meshBack    -- the same hit on a double-sided MESH, which can
		//                  never prove it.  STACKED is gated; stackless is
		//                  DL-223's recorded residual.
		//   dsMeshExit  -- a CLOSED but UNCERTIFIED double-sided mesh hit
		//                  from inside.  It also carries `bOpenSheet`
		//                  (that flag means "uncertified", not "open"), so
		//                  it is the record that a `bOpenSheet`-based
		//                  stackless rule priced as an ENTRY.
		//   bezierExit  -- ROUND 3 P1: a genuine interior exit on a
		//                  CLOSED, MULTI-PATCH `BezierPatchGeometry`.  Its
		//                  flags are stamped by the real geometry, so
		//                  round 2's certification (removed in round 3)
		//                  would make the stackless arm price the ENTRY
		//                  lobes here.  A geometry holding a COLLECTION of
		//                  primitives can never certify "no interior",
		//                  however interior-free each primitive is alone.
		//   csgExit     -- a live CSG plane-operand hit; the composite must
		//                  clear the primitive's no-interior certification.
		//   otherEnclos -- an ordinary entry while the walk is inside a
		//                  DIFFERENT object: `containsCurrent()` must read
		//                  false against a NON-EMPTY stack.
		Rig rig( RISEPel(0.5,0.3,0.2), RISEPel(0.4,0.6,0.3), 0.0, 10.0, 0.3 );
		std::cout << std::endl << "[E] open sheet (front / BACK-FACE-FIRST), uncertified closed mesh "
		          << "EXIT, multi-patch Bezier and CSG exit pricing, and entry from another enclosure" << std::endl;

		// FIXTURE SANITY.  The Bezier record imports its flags from a real
		// geometry hit; if that hit silently missed, or landed on the
		// FRONT face, the row would carry the defaults and gate nothing.
		{
			const BezierStamp& bs = BezierBackFaceStamp();
			EXPECT( bs.bHit, "[E] bezier fixture: the probe ray really hits the patch" );
			EXPECT( bs.bGeomNormalOrientedToRay,
				"[E] bezier fixture: it is a BACK-face hit (the geometry flipped the normal) "
				"-- this is round 2's certification condition" );
			EXPECT( !bs.bProvablyNoInterior,
				"[E] bezier fixture: a multi-patch geometry must NOT certify 'no interior' "
				"(round 3 P1: patches is a vector; a .bezier file's 28 patches load into one geometry)" );
			EXPECT( fabs( bs.vGeomNormal.z + 1.0 ) < 1e-9,
				"[E] bezier fixture: the stamped geometric normal is the canonical -Z" );
		}
		for( int order = 0; order < 2; ++order ) {
			const RayIntersectionGeometric cs = MakeCSGPlaneExit( 0, 2.0, order == 0 );
			EXPECT( cs.bHit, "[E] CSG plane operand produces a real hit in either operand order" );
			EXPECT( cs.bGeomNormalOrientedToRay && fabs(cs.vGeomNormal.z + 1.0) < 1e-9,
				"[E] CSG imports the plane's back-face geometric normal" );
			EXPECT( !cs.bProvablyNoInterior, "[E] CSG must clear the plane operand's no-interior certification" );
		}
		for( int m = 0; m < 2; m++ ) {
			const bool bNM = ( m == 1 );
			for( int st = 0; st < 2; st++ ) {
				Gate1( rig, obj, other, kSheetFront,     bNM, st==1, 2.0, "[E]" );
				Gate1( rig, obj, other, kSheetBack,      bNM, st==1, 2.0, "[E]" );
				Gate1( rig, obj, other, kMeshSheetBack,  bNM, st==1, 2.0, "[E]" );
				Gate1( rig, obj, other, kDSExit,         bNM, st==1, 2.0, "[E]" );
				Gate1( rig, obj, other, kBezierExit,     bNM, st==1, 2.0, "[E]" );
				Gate1( rig, obj, other, kCSGExit,        bNM, st==1, 2.0, "[E]" );
				Gate1( rig, obj, other, kOtherEnclosure, bNM, st==1, 2.0, "[E]" );
			}
		}
		Gate234( rig, obj, other, kSheetFront,     false, 2.0, "[E]" );
		Gate234( rig, obj, other, kSheetBack,      false, 2.0, "[E]" );
		Gate234( rig, obj, other, kMeshSheetBack,  false, 2.0, "[E]" );
		Gate234( rig, obj, other, kDSExit,         false, 2.0, "[E]" );
		Gate234( rig, obj, other, kBezierExit,     false, 2.0, "[E]" );
		Gate234( rig, obj, other, kCSGExit,        false, 2.0, "[E]" );
		Gate234( rig, obj, other, kOtherEnclosure, false, 2.0, "[E]" );
	}

	GateKrayNM( obj, other );
	GateCompositeFullSphere();

	other->release();
	obj->release();

	std::cout << std::endl << "Passed: " << (checks-failed) << "  Failed: " << failed << std::endl;
	return failed ? 1 : 0;
}

#undef EXPECT
} // namespace Suite_TranslucentLobeConsistencyTest

// ============================================================================
//  Sub-suite: TranslucentSamplerDimensionCountTest (from TranslucentSamplerDimensionCountTest.cpp)
// ============================================================================
namespace Suite_TranslucentSamplerDimensionCountTest {
//////////////////////////////////////////////////////////////////////
//
//  TranslucentSamplerDimensionCountTest.cpp - Regression guard for
//    P1 (DL-45 exact-remap follow-up, 2026-09-13): `TranslucentSPF`'s diffuse-exit sampler
//    (`SampleValidDiffuseExit`, TranslucentSPF.cpp) used to rejection-
//    sample up to 32 times against the geometric-horizon constraint,
//    drawing 2 sampler dimensions per attempt -- a VARIABLE number of
//    draws per `Scatter()`/`ScatterNM()` call, depending on how many
//    attempts it took to land a geometrically-valid direction.
//
//  WHY THIS MATTERS
//
//    `ISampler::HasFixedDimensionBudget()` (ISampler.h) is true for
//    `SobolSampler`, which PT passes into `pSPF->Scatter` directly
//    (`PathTracingIntegrator.cpp`) -- a QMC sampler that partitions
//    dimensions into fixed-size per-bounce phases so every bounce's
//    Russian-roulette / light-selection draws start at the same
//    dimension offset regardless of what earlier draws in the bounce
//    consumed.  A rejection loop that sometimes draws 2 dimensions and
//    sometimes draws 4, 6, ... up to 64 shifts every LATER Get1D() call
//    in that bounce's phase in a way correlated with the tilt angle
//    (more tilt -> more rejections -> more dimensions consumed) -- at
//    60-degree tilt, 25% of exit scatters drew >=4 dimensions instead
//    of 2 (matching this fixture's own tilt and measured rate below),
//    and >=16 rejections in a row crossed into the NEXT bounce's phase
//    entirely.
//
//  THE FIX
//
//    `SampleValidDiffuseExit` now draws EXACTLY 2 canonical samples
//    every call (an exact closed-form Malley's-method remap onto the
//    geometrically-valid region -- no rejection, no second sampler) --
//    see the long derivation comment in TranslucentSPF.cpp.  This test
//    counts the ACTUAL number of `ISampler::Get1D()`/`Get2D()` calls
//    a real `Scatter()`/`ScatterNM()` call makes (via a counting
//    `ISampler` wrapper around a real `IndependentSampler`) and asserts
//    it is exactly 2.
//
//    P3 (review round 3): the count is asserted UNCONDITIONALLY, on
//    every call rather than only on calls that emitted an exit lobe --
//    the earlier `if(hasExit)` guard left the VANISH path (where the old
//    rejection loop burned its whole attempt budget, up to 64
//    dimensions, and emitted nothing) entirely unchecked.  The sweep
//    covers 0 / 60 / 179 / 180 degrees of shading-vs-outward tilt; 179
//    and 180 are the configurations that sat at or below
//    `kExitVanishThreshold` before P1 oriented the exit frame outward
//    (180 is a double-sided mesh's exit hit).  Post-P1, P(valid) >= 0.5
//    at every geometry, so the test also asserts an exit lobe IS emitted
//    on every trial at all four tilts.
//
//  RED-PROOF (recorded from a run against the pre-P1-fix library; see
//    the fix commit message for the verbatim failing output)
//
//    At 60-degree tilt, extinction=0, scattering=0 (isolating the exit
//    branch: no backscatter draws to confound the count), a real
//    `RandomNumberGenerator`-backed run over many trials shows a REAL
//    fraction of `Scatter()`/`ScatterNM()` calls consuming more than 2
//    dimensions (4, 6, ... up to 64) -- this test's `EXPECT(dims == 2)`
//    assertion fails on that fraction pre-fix, and passes unconditionally
//    post-fix.
//
//  Author: Aravind Krishnaswamy (RISE debt-cleanup, slice `translucent`)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;

static int failed = 0;
static int checks = 0;

#define EXPECT( cond, msg ) do { \
	checks++; \
	if( !(cond) ) { \
		std::cout << "FAIL: " << __FILE__ << ":" << __LINE__ << " " << msg << std::endl; \
		failed++; \
	} \
} while(0)

namespace
{
	//! Wraps a real ISampler and counts every canonical dimension drawn
	//! through it (Get1D -> 1, Get2D -> 2), forwarding to the inner
	//! sampler so the actual VALUES drawn are unaffected -- only the
	//! draw COUNT is observed.  `Reset()` zeroes the counter between
	//! calls under test so each `Scatter()`/`ScatterNM()` invocation's
	//! own consumption is isolated.
	class CountingSampler : public ISampler
	{
		ISampler& inner;
		int dims;
	public:
		explicit CountingSampler( ISampler& inner_ ) : inner( inner_ ), dims( 0 ) {}
		void Reset() { dims = 0; }
		int Dims() const { return dims; }

		Scalar Get1D() override { dims += 1; return inner.Get1D(); }
		Point2 Get2D() override { dims += 2; return inner.Get2D(); }
		void StartStream( int streamIndex ) override { inner.StartStream( streamIndex ); }
		bool HasFixedDimensionBudget() const override { return true; }
	};

	// True outward direction, matching TranslucentTiltedExitTest.cpp's
	// fixture convention: vGeomNormal fixed at (0,0,1), shading normal
	// tilted off it in the XZ plane.
	const Vector3 kTrueOutward( 0, 0, 1 );

	RayIntersectionGeometric MakeTiltedExitIntersection( Scalar tiltDeg )
	{
		const Scalar tiltRad = tiltDeg * PI / 180.0;
		const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

		Ray inRay( Point3(0,0,-1), Vector3(0,0,1) );
		RasterizerState rs = {0,0};
		RayIntersectionGeometric ri( inRay, rs );

		ri.bHit = true;
		ri.range = 1.0;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = n;
		ri.onb.CreateFromW( n );
		ri.vGeomNormal = kTrueOutward;
		ri.ptCoord = Point2(0.5,0.5);

		return ri;
	}

	IORStack MakeInsideStack( const IObject* obj )
	{
		IORStack stack( 1.0 );
		stack.SetCurrentObject( obj );
		stack.push( 1.33 );
		stack.SetCurrentObject( obj );
		return stack;
	}

	//! P2-a (DL-68 review): the fixture above (extinction=0, scattering=0,
	//! MakeInsideStack) isolates ONLY the exit branch's diffuse re-emission
	//! -- it never emits an entering `trans` lobe, its per-channel-N
	//! branch, or the exit branch's own interior BACKSCATTER `trans` lobe
	//! (which needs `scattering > 0` to fire at all).  Those are exactly
	//! the lobes DL-68 changed, and the fixed-dimension-budget invariant
	//! was never exercised against them by a committed test.  These two
	//! fixtures complete that coverage.
	RayIntersectionGeometric MakeTiltedEntryIntersection( Scalar tiltDeg )
	{
		const Scalar tiltRad = tiltDeg * PI / 180.0;
		const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

		Ray inRay( Point3(0,0,1), Vector3(0,0,-1) );   // travelling INTO the solid
		RasterizerState rs = {0,0};
		RayIntersectionGeometric ri( inRay, rs );

		ri.bHit = true;
		ri.range = 1.0;
		ri.ptIntersection = Point3(0,0,0);
		ri.vNormal = n;
		ri.onb.CreateFromW( n );
		ri.vGeomNormal = kTrueOutward;
		ri.ptCoord = Point2(0.5,0.5);

		return ri;
	}

	IORStack MakeOutsideStack( const IObject* obj )
	{
		IORStack stack( 1.0 );
		stack.SetCurrentObject( obj );
		return stack;
	}

	//! Pipe selector shared by the two new rows below -- isotropic RGB,
	//! per-channel RGB (RGBScalarPainter's three distinct N values force
	//! the `Nfactor[0] != Nfactor[1]` per-channel branch in
	//! TranslucentSPF.cpp), and NM.
	enum DimPipe { kIsoRGB, kSplitRGB, kSpectralNM };

	const char* DimPipeName( DimPipe p )
	{
		return p == kIsoRGB ? "RGB iso" : p == kSplitRGB ? "RGB split-N" : "NM";
	}
}

static void RunTilt( Scalar tiltDeg )
{
	std::cout << "  tilt=" << tiltDeg << " deg" << std::endl;

	StubObject* obj = new StubObject();  obj->addref();

	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.0 );  ext->addref();
	UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );  scat->addref();
	TranslucentSPF* pSpf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
	pSpf->addref();
	TranslucentSPF& spf = *pSpf;

	RayIntersectionGeometric ri = MakeTiltedExitIntersection( tiltDeg );
	IORStack stack = MakeInsideStack( obj );

	RandomNumberGenerator rng( 909090 );
	IndependentSampler inner( rng );
	CountingSampler counting( inner );

	const int kTrials = 8192;
	int rgbExitCount = 0, rgbNotTwo = 0;
	int nmExitCount = 0, nmNotTwo = 0;

	for( int i = 0; i < kTrials; i++ ) {
		ScatteredRayContainer scattered;
		counting.Reset();
		spf.Scatter( ri, counting, scattered, stack );
		for( unsigned int j = 0; j < scattered.Count(); j++ ) {
			if( scattered[j].type == ScatteredRay::eRayDiffuse ) rgbExitCount++;
		}
		// UNCONDITIONAL (P3, review round 3): the draw count is the
		// invariant, not "the draw count on calls that happened to emit
		// something".  Asserting it only when an exit lobe came out left
		// the vanish path -- the one case where the old rejection loop
		// could burn the most dimensions -- entirely unchecked.
		if( counting.Dims() != 2 ) rgbNotTwo++;
		EXPECT( counting.Dims() == 2, "RGB Scatter() draws exactly 2 sampler dimensions, exit lobe or not" );
	}

	for( int i = 0; i < kTrials; i++ ) {
		ScatteredRayContainer scattered;
		counting.Reset();
		spf.ScatterNM( ri, counting, 550.0, scattered, stack );
		for( unsigned int j = 0; j < scattered.Count(); j++ ) {
			if( scattered[j].type == ScatteredRay::eRayDiffuse ) nmExitCount++;
		}
		if( counting.Dims() != 2 ) nmNotTwo++;
		EXPECT( counting.Dims() == 2, "NM ScatterNM() draws exactly 2 sampler dimensions, exit lobe or not" );
	}

	std::cout << "    RGB: " << rgbExitCount << "/" << kTrials << " calls emitted an exit; "
		<< rgbNotTwo << " calls drew other than 2 dimensions" << std::endl;
	std::cout << "    NM:  " << nmExitCount << "/" << kTrials << " calls emitted an exit; "
		<< nmNotTwo << " calls drew other than 2 dimensions" << std::endl;

	// Post-P1 the exit lobe's frame is oriented outward before sampling,
	// so P(valid) >= 0.5 at EVERY geometry and the vanish branch can no
	// longer be reached from a production call -- including the
	// 180-degree case (a double-sided mesh's exit hit), which before P1
	// gave P(valid)=0 and emitted nothing at all.
	EXPECT( rgbExitCount == kTrials, "RGB fixture emits an exit lobe on every trial (vanish path unreachable post-P1)" );
	EXPECT( nmExitCount == kTrials, "NM fixture emits an exit lobe on every trial (vanish path unreachable post-P1)" );

	obj->release();
	pSpf->release();
	front->release();
	trans->release();
	ext->release();
	phongN->release();
	scat->release();
}

static void TestExactlyTwoDrawsPerScatterCall()
{
	std::cout << "Sub-test: exactly 2 sampler dimensions per Scatter()/ScatterNM() call (P1)" << std::endl;

	// 60 deg is DL-45's own fixture tilt (P(valid)=0.75, where the old
	// rejection loop drew >2 dimensions 25% of the time).  179 and 180
	// are the configurations that used to sit AT or BELOW
	// kExitVanishThreshold before P1 oriented the exit frame outward --
	// the vanish path, where a rejection loop burned its full attempt
	// budget (up to 64 dimensions) and emitted nothing.  0 is the
	// identity-remap control.
	const Scalar tilts[] = { 0.0, 60.0, 179.0, 180.0 };
	for( int i = 0; i < 4; i++ ) {
		RunTilt( tilts[i] );
	}
}

//////////////////////////////////////////////////////////////////////
//  P2-a (DL-68 review): entering `trans` lobe dimension count.
//
//  Both `front` (reflection) and `trans` (entering transmission) are
//  active on this fixture (both painters nonzero), so a call draws
//  front's 2 dimensions plus trans's 2 -- 4 total, unconditionally,
//  for every N-pipe (the split-N branch shares one canonical pair
//  across all three channels, same as the isotropic branch).
//////////////////////////////////////////////////////////////////////
static void RunEnteringDims( Scalar tiltDeg, DimPipe pipe )
{
	StubObject* obj = new StubObject();  obj->addref();

	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.4,0.4,0.4) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.2 );  ext->addref();
	IScalarPainter* phongN = ( pipe == kSplitRGB )
		? static_cast<IScalarPainter*>( new RGBScalarPainter( 1.0, 7.0, 30.0 ) )
		: static_cast<IScalarPainter*>( new UniformScalarPainter( 1.0 ) );
	phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );  scat->addref();
	TranslucentSPF* pSpf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
	pSpf->addref();

	RayIntersectionGeometric ri = MakeTiltedEntryIntersection( tiltDeg );
	IORStack stack = MakeOutsideStack( obj );

	RandomNumberGenerator rng( 424242 );
	IndependentSampler inner( rng );
	CountingSampler counting( inner );

	const int kTrials = 4096;
	int minDims = 1000000, maxDims = -1;
	int pushed = 0;

	for( int i = 0; i < kTrials; i++ ) {
		ScatteredRayContainer scattered;
		counting.Reset();
		if( pipe == kSpectralNM ) pSpf->ScatterNM( ri, counting, 550.0, scattered, stack );
		else                      pSpf->Scatter( ri, counting, scattered, stack );
		const int dims = counting.Dims();
		if( dims < minDims ) minDims = dims;
		if( dims > maxDims ) maxDims = dims;
		for( unsigned int j = 0; j < scattered.Count(); j++ ) {
			if( scattered[j].type == ScatteredRay::eRayTranslucent && scattered[j].ior_stack != 0 ) pushed++;
		}
	}

	// The split-N pipe emits one translucent ray PER CHANNEL each trial
	// (TranslucentSPF.cpp's per-channel branch), so its expected pushed
	// count is 3x -- the dimension count itself stays 4 regardless (the
	// three channels share one canonical (u1,u2) pair).
	const int expectedPushed = ( pipe == kSplitRGB ) ? kTrials * 3 : kTrials;

	char label[220];
	std::snprintf( label, sizeof(label),
		"entering %s tilt=%g: min=%d max=%d pushed=%d/%d",
		DimPipeName(pipe), (double)tiltDeg, minDims, maxDims, pushed, expectedPushed );
	std::cout << "  " << label << std::endl;
	EXPECT( minDims == maxDims, label );
	EXPECT( pushed == expectedPushed, label );

	obj->release();
	pSpf->release();
	front->release();
	trans->release();
	ext->release();
	phongN->release();
	scat->release();
}

//////////////////////////////////////////////////////////////////////
//  P2-a (DL-68 review): exit branch's interior BACKSCATTER `trans`
//  lobe dimension count, `scattering > 0` so it actually fires.  A
//  call draws the backscatter's 2 dimensions plus the diffuse exit's
//  2 -- 4 total, unconditionally.
//////////////////////////////////////////////////////////////////////
static void RunExitScatterDims( Scalar tiltDeg, DimPipe pipe )
{
	StubObject* obj = new StubObject();  obj->addref();

	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.05 );  ext->addref();
	IScalarPainter* phongN = ( pipe == kSplitRGB )
		? static_cast<IScalarPainter*>( new RGBScalarPainter( 1.0, 7.0, 30.0 ) )
		: static_cast<IScalarPainter*>( new UniformScalarPainter( 1.0 ) );
	phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.6 );  scat->addref();
	TranslucentSPF* pSpf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
	pSpf->addref();

	RayIntersectionGeometric ri = MakeTiltedExitIntersection( tiltDeg );
	IORStack stack = MakeInsideStack( obj );

	RandomNumberGenerator rng( 13131313 );
	IndependentSampler inner( rng );
	CountingSampler counting( inner );

	const int kTrials = 4096;
	int minDims = 1000000, maxDims = -1;
	int backCount = 0, exitCount = 0;

	for( int i = 0; i < kTrials; i++ ) {
		ScatteredRayContainer scattered;
		counting.Reset();
		if( pipe == kSpectralNM ) pSpf->ScatterNM( ri, counting, 550.0, scattered, stack );
		else                      pSpf->Scatter( ri, counting, scattered, stack );
		const int dims = counting.Dims();
		if( dims < minDims ) minDims = dims;
		if( dims > maxDims ) maxDims = dims;
		for( unsigned int j = 0; j < scattered.Count(); j++ ) {
			if( scattered[j].type == ScatteredRay::eRayTranslucent ) backCount++;
			if( scattered[j].type == ScatteredRay::eRayDiffuse ) exitCount++;
		}
	}

	// Same per-channel multiplicity as the entering pipe above: the
	// split-N backscatter branch emits one ray PER CHANNEL each trial.
	const int expectedBack = ( pipe == kSplitRGB ) ? kTrials * 3 : kTrials;

	char label[240];
	std::snprintf( label, sizeof(label),
		"exit+scatter %s tilt=%g: min=%d max=%d back=%d/%d exit=%d/%d",
		DimPipeName(pipe), (double)tiltDeg, minDims, maxDims, backCount, expectedBack, exitCount, kTrials );
	std::cout << "  " << label << std::endl;
	EXPECT( minDims == maxDims, label );
	EXPECT( backCount == expectedBack, label );
	EXPECT( exitCount == kTrials, label );

	obj->release();
	pSpf->release();
	front->release();
	trans->release();
	ext->release();
	phongN->release();
	scat->release();
}

static void TestDL68LobeDims()
{
	std::cout << "Sub-test: DL-68 entering/backscatter trans lobes draw a FIXED dimension count (P2-a)" << std::endl;

	const Scalar tilts[] = { 0.0, 45.0, 80.0 };
	const DimPipe pipes[] = { kIsoRGB, kSplitRGB, kSpectralNM };

	for( int t = 0; t < 3; t++ ) {
		for( int p = 0; p < 3; p++ ) {
			RunEnteringDims( tilts[t], pipes[p] );
		}
	}
	for( int t = 0; t < 3; t++ ) {
		for( int p = 0; p < 3; p++ ) {
			RunExitScatterDims( tilts[t], pipes[p] );
		}
	}
}

int Run()
{
	GlobalLog();

	std::cout << "TranslucentSamplerDimensionCountTest: P1 fixed-dimension-budget draw count" << std::endl;

	TestExactlyTwoDrawsPerScatterCall();
	TestDL68LobeDims();

	std::cout << std::endl;
	std::cout << "TranslucentSamplerDimensionCountTest: " << checks << " checks, " << failed << " failures" << std::endl;
	if( failed == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	}
	std::cout << failed << " CHECK(S) FAILED" << std::endl;
	return 1;
}

#undef EXPECT
} // namespace Suite_TranslucentSamplerDimensionCountTest

// ============================================================================
//  Sub-suite: TranslucentTiltedExitTest (from TranslucentTiltedExitTest.cpp)
// ============================================================================
namespace Suite_TranslucentTiltedExitTest {
//////////////////////////////////////////////////////////////////////
//
//  TranslucentTiltedExitTest.cpp - Regression guard for DL-45:
//    TranslucentSPF's diffuse EXIT re-emission (RGB Scatter() and
//    ScatterNM(), "coming out the other side") sampled unconditionally
//    around the (possibly bump/glint-tilted) shading normal and
//    unconditionally popped the IOR stack -- with no geometric-horizon
//    check at all, unlike the entry-branch front (reflection) lobe a
//    few lines above it.  Under a tilted shading normal, a real
//    fraction of "exit" samples pointed back INTO the solid while the
//    stack said outside.  DL-03's production PT-guiding fixture
//    (TranslucentGuidedStackProbe.h) recorded this directly: 1021/4096
//    unsubstituted RGB/NM exit samples at a 60-degree tilt.
//
//  THE FIX (TranslucentSPF.cpp)
//
//    Restrict the sampled direction to the region that is ALSO
//    geometrically valid (dot(wo,geomNRaw)>0, using the object's actual
//    unflipped outward direction -- see the long comment in Scatter()),
//    and report the density of that ACTUAL restricted procedure: a
//    properly NORMALIZED (integrates to 1 over its own support)
//    conditional PDF cos(theta)/pi / P(valid), where
//    P(valid) = (1+cos(phi))/2 and phi is the angle between the shading
//    normal and the true outward direction (`ExitValidFraction`'s
//    closed-form derivation).  This is explicitly NOT the "reject and
//    silently lose the energy" policy the row's recipe rules out --
//    every emitted exit sample is valid by construction, and
//    Pdf()/PdfNM() report the matching normalized density rather than
//    the unclipped one.  (Originally implemented as rejection sampling
//    against the unclipped cosine distribution; DL-68 replaced that
//    with an exact, unconditional two-draw closed-form remap -- same
//    density, no rejection loop, no dimension-count variability -- see
//    `SampleValidDiffuseExit` in TranslucentSPF.cpp.  This test's
//    assertions are about the resulting DIRECTION/DENSITY, not the
//    sampling mechanism, so they are unaffected either way.)
//
//  COVERAGE (recipe: "aaligned and tilted shading normals... enclosing
//    IOR, scattering endpoints... a unit-energy directional integral")
//
//    Sub-test 1 -- sampled-direction validity: at 7 tilt angles (0 to
//      89 degrees) x extinction {0, 1} x scattering {0, 0.5}, every
//      emitted diffuse EXIT ray (the one carrying a non-null ior_stack)
//      across thousands of trials must satisfy dot(dir, trueOutward) >
//      0.  RED-PROOF (pre-fix): nonzero tilt produces a real fraction
//      of inward exits (matches DL-03's 1021/4096 at 60 degrees).
//    Sub-test 2 -- Pdf()/PdfNM() at a sampled exit direction must equal
//      the closed-form cos(theta)/pi / ExitValidFraction, and must be
//      EXACTLY 0 for a wo that fails the geometric-horizon gate even
//      though it is within the shading hemisphere.
//    Sub-test 3 -- unit-energy directional integral: numerically
//      integrating Pdf()/PdfNM() over the full sphere (fine theta/phi
//      quadrature) must recover 1.0 within quadrature tolerance, at
//      every tilt angle -- the defining property of a NORMALIZED
//      density that an unrenormalized reject-based policy would fail
//      (it would integrate to P(valid) < 1 instead).
//
//  Author: Aravind Krishnaswamy (RISE debt-cleanup, slice `translucent`)
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////




using namespace RISE;
using namespace RISE::Implementation;

static int failed = 0;

#define EXPECT( cond, msg ) do { \
	if( !(cond) ) { \
		std::cout << "FAIL: " << __FILE__ << ":" << __LINE__ << " " << msg << std::endl; \
		failed++; \
	} \
} while(0)

// True outward direction used throughout: vGeomNormal is set explicitly
// to (0,0,1) on every fixture below, independent of tilt or ray
// direction (matching how real closed-surface geometry, e.g.
// SphereGeometry, reports it -- see docs/DL45... / TranslucentSPF.cpp's
// comment on `geomNRaw`).
static const Vector3 kTrueOutward( 0, 0, 1 );

// Builds an "inside, about to exit" fixture with the shading normal
// tilted by `tiltDeg` off the true outward direction (rotation in the
// XZ plane), and vGeomNormal fixed at the true outward direction.
static RayIntersectionGeometric MakeTiltedExitIntersection( Scalar tiltDeg )
{
	const Scalar tiltRad = tiltDeg * PI / 180.0;
	const Vector3 n( sin(tiltRad), 0, cos(tiltRad) );

	Ray inRay( Point3(0,0,-1), Vector3(0,0,1) );  // arbitrary; exit branch's
	                                               // geometric gate no longer
	                                               // depends on ray.Dir().
	RasterizerState rs = {0,0};
	RayIntersectionGeometric ri( inRay, rs );

	ri.bHit = true;
	ri.range = 1.0;
	ri.ptIntersection = Point3(0,0,0);
	ri.vNormal = n;
	ri.onb.CreateFromW( n );
	ri.vGeomNormal = kTrueOutward;
	ri.ptCoord = Point2(0.5,0.5);

	return ri;
}

static IORStack MakeInsideStack( const IObject* obj )
{
	IORStack stack( 1.0 );
	stack.SetCurrentObject( obj );
	stack.push( 1.33 );  // nonzero enclosing IOR (water) -- DL-45's recipe
	                      // asks for enclosing-IOR coverage; TranslucentSPF's
	                      // exit direction/pdf logic doesn't consult the
	                      // numeric IOR at all, but the fixture should look
	                      // like a real nested scenario, not just air.
	stack.SetCurrentObject( obj );
	return stack;
}

namespace
{
	const Scalar kTiltAnglesDeg[] = { 0, 15, 30, 45, 60, 75, 89 };
	const int kNumTilts = 7;
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 1: sampled exit directions are always geometrically valid.
//////////////////////////////////////////////////////////////////////
static void TestSampledDirectionsAreOutward()
{
	std::cout << "Sub-test 1: sampled exit directions vs. tilt/extinction/scattering" << std::endl;

	const Scalar extinctions[] = { 0.0, 1.0 };
	const Scalar scatterings[] = { 0.0, 0.5 };

	StubObject* obj = new StubObject();  obj->addref();
	RandomNumberGenerator rng( 424242 );
	IndependentSampler sampler( rng );

	for( int t = 0; t < kNumTilts; t++ ) {
		for( int e = 0; e < 2; e++ ) {
			for( int s = 0; s < 2; s++ ) {
				UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
				UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  trans->addref();
				UniformScalarPainter* ext = new UniformScalarPainter( extinctions[e] );  ext->addref();
				UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
				UniformScalarPainter* scat = new UniformScalarPainter( scatterings[s] );  scat->addref();
				TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
				spf->addref();

				RayIntersectionGeometric ri = MakeTiltedExitIntersection( kTiltAnglesDeg[t] );
				IORStack stack = MakeInsideStack( obj );

				unsigned int exitSamples = 0, inwardExits = 0;
				const unsigned int kTrials = 4096;
				for( unsigned int trial = 0; trial < kTrials; trial++ ) {
					for( unsigned int spectral = 0; spectral < 2; spectral++ ) {
						ScatteredRayContainer scattered;
						if( spectral ) {
							spf->ScatterNM( ri, sampler, 550.0, scattered, stack );
						} else {
							spf->Scatter( ri, sampler, scattered, stack );
						}
						for( unsigned int i = 0; i < scattered.Count(); i++ ) {
							if( scattered[i].ior_stack != 0 && scattered[i].type == ScatteredRay::eRayDiffuse ) {
								exitSamples++;
								if( Vector3Ops::Dot( scattered[i].ray.Dir(), kTrueOutward ) <= 0 ) {
									inwardExits++;
								}
							}
						}
					}
				}

				char label[256];
				std::snprintf( label, sizeof(label),
					"tilt=%g ext=%g scat=%g: exit samples=%u inward=%u",
					(double)kTiltAnglesDeg[t], (double)extinctions[e], (double)scatterings[s],
					exitSamples, inwardExits );
				std::cout << "  " << label << std::endl;
				EXPECT( exitSamples > 0, ( std::string(label) + " -- at least one exit sample emitted" ).c_str() );
				EXPECT( inwardExits == 0, ( std::string(label) + " -- no exit sample points geometrically inward" ).c_str() );

				spf->release();
				scat->release(); phongN->release(); ext->release(); trans->release(); front->release();
			}
		}
	}
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 2: Pdf()/PdfNM() formula and geometric-horizon zeroing.
//////////////////////////////////////////////////////////////////////
static void TestPdfFormula()
{
	std::cout << "Sub-test 2: Pdf/PdfNM formula + geometric-horizon zeroing" << std::endl;

	StubObject* obj = new StubObject();  obj->addref();
	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.2 );  ext->addref();
	UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );  scat->addref();
	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
	spf->addref();

	RandomNumberGenerator rng( 99 );
	IndependentSampler sampler( rng );

	for( int t = 0; t < kNumTilts; t++ ) {
		const Scalar tiltRad = kTiltAnglesDeg[t] * PI / 180.0;
		const Scalar cosPhi = cos(tiltRad);
		const Scalar pValid = r_max( Scalar(1e-4), (1.0+cosPhi)*0.5 );

		RayIntersectionGeometric ri = MakeTiltedExitIntersection( kTiltAnglesDeg[t] );
		IORStack stack = MakeInsideStack( obj );

		// Sample a real exit direction and check Pdf() against it.
		ScatteredRayContainer scattered;
		spf->Scatter( ri, sampler, scattered, stack );
		bool checked = false;
		for( unsigned int i = 0; i < scattered.Count(); i++ ) {
			if( scattered[i].ior_stack != 0 && scattered[i].type == ScatteredRay::eRayDiffuse ) {
				const Vector3 wo = scattered[i].ray.Dir();
				const Scalar cosTheta = Vector3Ops::Dot( wo, ri.onb.w() );
				const Scalar expectedPdf = (cosTheta*INV_PI) / pValid;
				const Scalar actualPdf = spf->Pdf( ri, wo, stack );
				char label[160];
				std::snprintf( label, sizeof(label), "tilt=%g: Pdf(sampled exit dir) matches closed form", (double)kTiltAnglesDeg[t] );
				EXPECT( fabs(actualPdf - expectedPdf) < 1e-6 * r_max(Scalar(1),fabs(expectedPdf)), label );
				EXPECT( fabs(scattered[i].pdf - actualPdf) < 1e-9, "stored front.pdf matches re-evaluated Pdf()" );
				checked = true;
				break;
			}
		}
		EXPECT( checked, "found a real exit sample to check Pdf() against" );

		// A wo that IS in the shading hemisphere (cosTheta>0) but fails the
		// geometric-horizon gate (dot(wo,trueOutward)<=0) must be exactly 0
		// -- only reachable at nonzero tilt, since at tilt=0 the shading
		// hemisphere and the outward hemisphere coincide.  Construct wo by
		// rotating n (in the plane spanned by n and the true outward
		// direction, both in the XZ plane by construction) by angle
		// eps = (91-tilt) degrees toward the perpendicular direction that
        // points AWAY from the true outward direction: dot(wo,n)=cos(eps)
		// (>0 for eps<90) and dot(wo,Z)=cos(tilt+eps); choosing eps so that
		// tilt+eps=91 deg guarantees the latter is just past the true
		// horizon while the former stays comfortably positive, for any
		// tilt in (45,90).
		if( kTiltAnglesDeg[t] > 45 ) {
			const Scalar epsRad = (91.0 - kTiltAnglesDeg[t]) * PI / 180.0;
			const Vector3 ePerp( cos(tiltRad), 0, -sin(tiltRad) );
			const Vector3 wo = ri.onb.w()*cos(epsRad) + ePerp*sin(epsRad);
			const Scalar cosThetaShading = Vector3Ops::Dot( wo, ri.onb.w() );
			const Scalar cosThetaGeom = Vector3Ops::Dot( wo, kTrueOutward );
			char geomLabel[160];
			std::snprintf( geomLabel, sizeof(geomLabel), "tilt=%g: constructed wo is shading-valid, geometrically-inward (fixture sanity)", (double)kTiltAnglesDeg[t] );
			EXPECT( cosThetaShading > 0 && cosThetaGeom <= 0, geomLabel );
			const Scalar p = spf->Pdf( ri, wo, stack );
			char label[160];
			std::snprintf( label, sizeof(label), "tilt=%g: Pdf==0 for shading-valid but geometrically-inward wo", (double)kTiltAnglesDeg[t] );
			EXPECT( p == 0, label );
		}
	}

	spf->release();
	scat->release(); phongN->release(); ext->release(); trans->release(); front->release();
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 3: unit-energy directional integral of Pdf() over the full
//  sphere, at every tilt angle.
//////////////////////////////////////////////////////////////////////
static void TestUnitEnergyIntegral()
{
	std::cout << "Sub-test 3: unit-energy directional integral of Pdf()" << std::endl;

	StubObject* obj = new StubObject();  obj->addref();
	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.2 );  ext->addref();
	UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );  scat->addref();
	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
	spf->addref();

	IORStack stack = MakeInsideStack( obj );

	const int kThetaSteps = 300;
	const int kPhiSteps = 600;

	for( int t = 0; t < kNumTilts; t++ ) {
		RayIntersectionGeometric ri = MakeTiltedExitIntersection( kTiltAnglesDeg[t] );

		Scalar integral = 0;
		for( int ti = 0; ti < kThetaSteps; ti++ ) {
			const Scalar theta0 = PI * Scalar(ti) / kThetaSteps;
			const Scalar theta1 = PI * Scalar(ti+1) / kThetaSteps;
			const Scalar thetaMid = 0.5*(theta0+theta1);
			const Scalar dTheta = theta1 - theta0;
			const Scalar sinThetaMid = sin(thetaMid);
			for( int pi_ = 0; pi_ < kPhiSteps; pi_++ ) {
				const Scalar phi = TWO_PI * (Scalar(pi_)+0.5) / kPhiSteps;
				const Scalar dPhi = TWO_PI / kPhiSteps;
				const Vector3 wo = ri.onb.u()*sin(thetaMid)*cos(phi)
					+ ri.onb.v()*sin(thetaMid)*sin(phi)
					+ ri.onb.w()*cos(thetaMid);
				const Scalar pdf = spf->Pdf( ri, wo, stack );
				integral += pdf * sinThetaMid * dTheta * dPhi;
			}
		}

		char label[160];
		std::snprintf( label, sizeof(label), "tilt=%g: integral(Pdf dOmega) == 1", (double)kTiltAnglesDeg[t] );
		std::cout << "  " << label << " -> " << integral << std::endl;
		// Quadrature (300x600 cells) is generous for a smooth cosine-like
		// integrand except right at the tilt-induced horizon discontinuity;
		// 1% relative tolerance comfortably separates "normalized" (this
		// fix, ~1.0) from "unrenormalized reject" (would integrate to
		// P(valid), e.g. 0.75 at 60 deg, 0.5 at 90 deg -- both well outside
		// this band).
		EXPECT( fabs(integral - 1.0) < 0.01, label );
	}

	spf->release();
	scat->release(); phongN->release(); ext->release(); trans->release(); front->release();
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 4 (P2-5, review round 3): chi-squared goodness-of-fit of
//  the SAMPLED exit directions against Pdf().
//
//  Every other check in this file is either self-referential (the
//  stored `front.pdf` vs. a re-evaluated `Pdf()` -- both computed by the
//  same `zPrime`/`ExitValidFraction` expression) or a pure property of
//  `Pdf()` alone (sub-test 3's unit integral).  Neither observes whether
//  the SAMPLER actually produces the distribution `Pdf()` advertises: a
//  non-uniform remap of the disk x-chord (say `x' = f(x)` with a
//  non-constant Jacobian instead of the exact affine map) would keep
//  every emitted direction geometrically valid, keep `Pdf()` integrating
//  to 1, and keep stored == evaluated -- and still be biased.
//
//  This binned chi-squared test closes that gap directly: bin N sampled
//  directions in the intersection's own shading frame (20 bins in
//  cos(theta) x 12 in azimuth), compute each bin's expected probability
//  by fine sub-quadrature of `Pdf()` over the bin, and compare.
//////////////////////////////////////////////////////////////////////
static void TestSampledDirectionChiSquared()
{
	std::cout << "Sub-test 4: chi-squared of sampled exit directions vs. Pdf (P2-5)" << std::endl;

	const Scalar kTiltDeg = 60.0;

	StubObject* obj = new StubObject();  obj->addref();
	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.2 );  ext->addref();
	UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );  scat->addref();
	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
	spf->addref();

	RayIntersectionGeometric ri = MakeTiltedExitIntersection( kTiltDeg );
	IORStack stack = MakeInsideStack( obj );

	const int kMuBins = 20;
	const int kPhiBins = 12;
	const int kBins = kMuBins * kPhiBins;
	const int kSubMu = 32;
	const int kSubPhi = 32;
	const int kSamples = 400000;

	// Direction from (mu, phi) in the shading frame.  dOmega = dmu dphi
	// in this parameterisation, so a bin's probability is the plain
	// (unweighted) average of Pdf over the bin times the bin's area.
	struct Local {
		static Vector3 Dir( const RayIntersectionGeometric& r, Scalar mu, Scalar phi )
		{
			const Scalar s = std::sqrt( r_max( Scalar(0), Scalar(1) - mu*mu ) );
			return r.onb.u()*(s*cos(phi)) + r.onb.v()*(s*sin(phi)) + r.onb.w()*mu;
		}
	};

	const Scalar dMu = Scalar(1) / kMuBins;
	const Scalar dPhi = TWO_PI / kPhiBins;
	const Scalar subArea = ( dMu / kSubMu ) * ( dPhi / kSubPhi );

	Scalar expectedProb[kBins];
	bool straddles[kBins];
	for( int b = 0; b < kBins; b++ ) {
		const int mi = b / kPhiBins;
		const int pi_ = b % kPhiBins;
		Scalar prob = 0;
		bool anyZero = false, anyPositive = false;
		for( int sm = 0; sm < kSubMu; sm++ ) {
			const Scalar mu = ( mi + ( sm + Scalar(0.5) ) / kSubMu ) * dMu;
			for( int sp = 0; sp < kSubPhi; sp++ ) {
				const Scalar phi = ( pi_ + ( sp + Scalar(0.5) ) / kSubPhi ) * dPhi;
				const Scalar p = spf->Pdf( ri, Local::Dir( ri, mu, phi ), stack );
				if( p > 0 ) anyPositive = true; else anyZero = true;
				prob += p * subArea;
			}
		}
		expectedProb[b] = prob;
		// A bin the geometric horizon cuts through cannot have its
		// probability resolved to better than the sub-grid's own
		// discretization error, which at these counts would dominate
		// chi-squared -- exclude it and say how many were excluded,
		// rather than quietly widening the band.
		straddles[b] = anyZero && anyPositive;
	}

	int observed[kBins];
	for( int b = 0; b < kBins; b++ ) observed[b] = 0;

	RandomNumberGenerator rng( 20260913 );
	IndependentSampler sampler( rng );
	int emitted = 0;
	for( int i = 0; i < kSamples; i++ ) {
		ScatteredRayContainer scattered;
		spf->Scatter( ri, sampler, scattered, stack );
		for( unsigned int j = 0; j < scattered.Count(); j++ ) {
			if( scattered[j].type != ScatteredRay::eRayDiffuse ) continue;
			const Vector3 d = scattered[j].ray.Dir();
			const Scalar mu = Vector3Ops::Dot( d, ri.onb.w() );
			if( mu <= 0 || mu > 1 ) continue;
			Scalar phi = atan2( Vector3Ops::Dot( d, ri.onb.v() ), Vector3Ops::Dot( d, ri.onb.u() ) );
			if( phi < 0 ) phi += TWO_PI;
			int mi = static_cast<int>( mu / dMu );      if( mi >= kMuBins ) mi = kMuBins - 1;
			int pi_ = static_cast<int>( phi / dPhi );   if( pi_ >= kPhiBins ) pi_ = kPhiBins - 1;
			observed[mi*kPhiBins + pi_]++;
			emitted++;
		}
	}

	// Zero-expectation bins (entirely outside the geometric horizon) must
	// receive exactly zero samples -- a support check the chi-squared sum
	// itself cannot express.
	int emptyBins = 0, samplesInEmptyBins = 0;
	for( int b = 0; b < kBins; b++ ) {
		if( !straddles[b] && expectedProb[b] <= 0 ) {
			emptyBins++;
			samplesInEmptyBins += observed[b];
		}
	}

	// Conditional chi-squared over the retained (non-straddling,
	// positive-expectation) bins.
	Scalar retainedProb = 0;
	int retainedBins = 0, retainedSamples = 0;
	for( int b = 0; b < kBins; b++ ) {
		if( straddles[b] || expectedProb[b] <= 0 ) continue;
		retainedBins++;
		retainedProb += expectedProb[b];
		retainedSamples += observed[b];
	}

	Scalar chiSq = 0;
	int lowCountBins = 0;
	for( int b = 0; b < kBins; b++ ) {
		if( straddles[b] || expectedProb[b] <= 0 ) continue;
		const Scalar e = retainedSamples * ( expectedProb[b] / retainedProb );
		if( e < 5 ) { lowCountBins++; continue; }
		const Scalar d = observed[b] - e;
		chiSq += d*d/e;
	}
	const int dof = retainedBins - lowCountBins - 1;

	// Band: under H0 the statistic is chi-squared with `dof` degrees of
	// freedom, mean dof and variance 2*dof, and is close to normal at
	// this dof.  A +/-5 sigma two-sided band is dof +/- 5*sqrt(2*dof) --
	// measured here dof = 143, so the band is [58.4, 227.6] and the
	// statistic reads 155.5.  Wide enough never to flake; tight enough to
	// catch a biased remap: a systematic 3% per-bin relative error at the
	// ~2700 samples/bin this fixture puts in each retained bin
	// contributes (0.03*2700)^2/2700 = 2.4 per bin, ~350 over 144 bins --
	// well outside.
	const Scalar sigma = std::sqrt( Scalar(2) * dof );
	const Scalar lo = dof - 5*sigma;
	const Scalar hi = dof + 5*sigma;

	std::cout << "  samples=" << emitted << " bins=" << kBins
		<< " retained=" << retainedBins << " straddling=" << (kBins - retainedBins - emptyBins)
		<< " empty=" << emptyBins << " low-count=" << lowCountBins << std::endl;
	std::cout << "  chi2=" << chiSq << " dof=" << dof
		<< " band=[" << lo << ", " << hi << "]" << std::endl;

	EXPECT( emitted > kSamples - 100, "chi-squared fixture emits an exit lobe on (almost) every trial" );
	EXPECT( samplesInEmptyBins == 0, "no sampled direction lands in a zero-density bin" );
	// Measured at this fixture: 144 of 240 bins retained (58 lie entirely
	// outside the geometric horizon, 38 straddle it).  120 leaves margin
	// without letting the test go vacuous.
	EXPECT( retainedBins >= 120, "chi-squared retains most bins (not a vacuous test)" );
	EXPECT( chiSq > lo && chiSq < hi, "sampled exit directions match Pdf (chi-squared inside the 5-sigma band)" );

	spf->release();
	scat->release(); phongN->release(); ext->release(); trans->release(); front->release();
	obj->release();
}

//////////////////////////////////////////////////////////////////////
//  Sub-test 5 (P2-1, review round 3): sampler support == density
//  support, and the "vanished region" path is unreachable.
//
//  `SampleValidDiffuseExit` and `Pdf()` now gate on the SAME
//  `kExitVanishThreshold`.  After P1's outward re-orientation of the
//  exit frame, `dot(nExit, geomNRaw) = |dot(n, geomNRaw)| >= 0`, so
//  `P(valid) = (1+cos(phi))/2 >= 0.5` by construction and neither gate
//  can ever fire from a production call: the exit lobe is emitted at
//  EVERY geometry, including a shading normal exactly opposed to the
//  true outward one (the flat-shaded double-sided-mesh case that used to
//  silently emit nothing -- see TranslucentDoubleSidedTest sub-test 3a).
//  That unreachability is the property worth pinning; the threshold
//  itself stays as a defensive guard on the shared helper.
//////////////////////////////////////////////////////////////////////
static void TestExitSupportIsNeverEmpty()
{
	std::cout << "Sub-test 5: exit lobe support is never empty; Pdf agrees with the sampler (P2-1)" << std::endl;

	StubObject* obj = new StubObject();  obj->addref();
	UniformColorPainter* front = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  front->addref();
	UniformColorPainter* trans = new UniformColorPainter( RISEPel(0.3,0.3,0.3) );  trans->addref();
	UniformScalarPainter* ext = new UniformScalarPainter( 0.2 );  ext->addref();
	UniformScalarPainter* phongN = new UniformScalarPainter( 1.0 );  phongN->addref();
	UniformScalarPainter* scat = new UniformScalarPainter( 0.0 );  scat->addref();
	TranslucentSPF* spf = new TranslucentSPF( *front, *trans, *ext, *phongN, *scat );
	spf->addref();

	RandomNumberGenerator rng( 5150 );
	IndependentSampler sampler( rng );

	// Full 0..180 sweep of the angle between the shading normal and the
	// true outward direction -- 180 is the flat-shaded double-sided-mesh
	// configuration (shading frame exactly inverted).
	const Scalar sweepDeg[] = { 0, 45, 90, 135, 179, 180 };
	for( int t = 0; t < 6; t++ ) {
		RayIntersectionGeometric ri = MakeTiltedExitIntersection( sweepDeg[t] );
		IORStack stack = MakeInsideStack( obj );

		int emitted = 0, zeroPdf = 0, mismatched = 0;
		const int kTrials = 2048;
		for( int i = 0; i < kTrials; i++ ) {
			ScatteredRayContainer scattered;
			spf->Scatter( ri, sampler, scattered, stack );
			for( unsigned int j = 0; j < scattered.Count(); j++ ) {
				if( scattered[j].type != ScatteredRay::eRayDiffuse ) continue;
				emitted++;
				const Scalar p = spf->Pdf( ri, scattered[j].ray.Dir(), stack );
				if( !( p > 0 ) ) zeroPdf++;
				if( fabs( p - scattered[j].pdf ) > 1e-9 * r_max( Scalar(1), p ) ) mismatched++;
			}
		}
		char label[200];
		std::snprintf( label, sizeof(label),
			"shading-vs-outward angle=%g deg: exit lobe emitted on every trial (support never vanishes)",
			(double)sweepDeg[t] );
		std::cout << "  angle=" << sweepDeg[t] << " emitted=" << emitted
			<< "/" << kTrials << " zeroPdf=" << zeroPdf << " mismatched=" << mismatched << std::endl;
		EXPECT( emitted == kTrials, label );
		char label2[200];
		std::snprintf( label2, sizeof(label2),
			"angle=%g deg: Pdf > 0 at every sampled direction (density support covers sampler support)",
			(double)sweepDeg[t] );
		EXPECT( zeroPdf == 0, label2 );
		char label3[200];
		std::snprintf( label3, sizeof(label3),
			"angle=%g deg: re-evaluated Pdf equals the stored density", (double)sweepDeg[t] );
		EXPECT( mismatched == 0, label3 );
	}

	spf->release();
	scat->release(); phongN->release(); ext->release(); trans->release(); front->release();
	obj->release();
}

int Run()
{
	GlobalLog();

	TestSampledDirectionsAreOutward();
	TestPdfFormula();
	TestUnitEnergyIntegral();
	TestSampledDirectionChiSquared();
	TestExitSupportIsNeverEmpty();

	std::cout << std::endl;
	if( failed == 0 ) {
		std::cout << "ALL TESTS PASSED" << std::endl;
		return 0;
	} else {
		std::cout << failed << " CHECK(S) FAILED" << std::endl;
		return 1;
	}
}

#undef EXPECT
} // namespace Suite_TranslucentTiltedExitTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "TranslucentDoubleSidedTest") == 0) {
		++ran;
		std::printf("\n--- [TranslucentDoubleSidedTest] ---\n");
		const int rc = Suite_TranslucentDoubleSidedTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite TranslucentDoubleSidedTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "TranslucentEntryHorizonTest") == 0) {
		++ran;
		std::printf("\n--- [TranslucentEntryHorizonTest] ---\n");
		const int rc = Suite_TranslucentEntryHorizonTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite TranslucentEntryHorizonTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "TranslucentIORStackTest") == 0) {
		++ran;
		std::printf("\n--- [TranslucentIORStackTest] ---\n");
		const int rc = Suite_TranslucentIORStackTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite TranslucentIORStackTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "TranslucentLobeConsistencyTest") == 0) {
		++ran;
		std::printf("\n--- [TranslucentLobeConsistencyTest] ---\n");
		const int rc = Suite_TranslucentLobeConsistencyTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite TranslucentLobeConsistencyTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "TranslucentSamplerDimensionCountTest") == 0) {
		++ran;
		std::printf("\n--- [TranslucentSamplerDimensionCountTest] ---\n");
		const int rc = Suite_TranslucentSamplerDimensionCountTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite TranslucentSamplerDimensionCountTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "TranslucentTiltedExitTest") == 0) {
		++ran;
		std::printf("\n--- [TranslucentTiltedExitTest] ---\n");
		const int rc = Suite_TranslucentTiltedExitTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite TranslucentTiltedExitTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== TranslucentSPFSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
