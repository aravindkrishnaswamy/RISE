//////////////////////////////////////////////////////////////////////
//
//  SurfaceCurvatureSuiteTest.cpp
//  Consolidated surface, geometry, and CSG curvature convention tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <cmath>
#include <vector>
#include <string>
#include "../src/Library/Utilities/SurfaceCurvature.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Geometry/BoxGeometry.h"
#include "../src/Library/Geometry/CylinderGeometry.h"
#include "../src/Library/Geometry/SDFGeometry.h"
#include "../src/Library/Geometry/TriangleMeshGeometryIndexed.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Modifiers/ReliefModifier.h"
#include "../src/Library/Painters/Function2DScalarPainter.h"
#include "../src/Library/Painters/ExpressionEval.h"
#include "../src/Library/Painters/ExpressionPainter.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Utilities/Reference.h"
#include <iomanip>
#include "../src/Library/Objects/CSGObject.h"
#include "../src/Library/Intersection/RayIntersection.h"
#include "../src/Library/Geometry/DisplacedGeometry.h"
#include "../src/Library/Geometry/EllipsoidGeometry.h"
#include "../src/Library/SceneEditor/ChunkDescriptorRegistry.h"
#include "../src/Library/Interfaces/IFunction2D.h"

// ============================================================================
//  Sub-suite: SurfaceCurvatureTest (from SurfaceCurvatureTest.cpp)
// ============================================================================
namespace Suite_SurfaceCurvatureTest {
//////////////////////////////////////////////////////////////////////
//
//  SurfaceCurvatureTest.cpp - Phase-1 exit gate for the geometry-derived
//  shading signals arc (docs/GEOMETRY_SHADING_SIGNALS_DESIGN.md §13).
//
//  What this pins, in the order the design doc's exit gate lists it:
//
//    (a) the SIGN CONVENTION -- an outward-normal unit sphere reports
//        H = +1/r, positive = convex -- on BOTH an analytic sphere hit
//        and a smooth-shaded tessellated mesh sphere.  This is the one
//        thing the design doc insists must be pinned by a test rather
//        than asserted in a comment, because every downstream mask
//        (`clamp(curv,0,1)` = wear, `clamp(-curv,0,1)` = crevice) is
//        built on it.
//    (b) a FLAT surface reads zero -- both a genuinely flat one that
//        publishes derivatives (a capped cylinder's end cap) and a
//        primitive that publishes none at all (box), which must read 0
//        as an ABSENCE rather than produce a NaN.
//    (c) the SCALED-SPHERE transform: H_world == H_obj / s.  Doubles as
//        a regression guard for the 2026-08-29 quotient-rule fix
//        (commits 3f495c25..da92af3e), whose pre-fix bug gave H_obj/s².
//    (d) `curv` INVARIANCE across two instances of one geometry at
//        different world scales -- the whole point of the scaleHint
//        normalization.
//    (e) `curv` INVARIANCE under an applied normal-perturbing
//        modifier (relief) -- design doc §14
//        item 6, a REQUIREMENT: a wear mask must follow the form, not
//        the texture.
//    (f) DEGENERATE parameterizations return the invalid path, never a
//        NaN.
//    (g) the SDF family's DIRECT curvature (div n̂ / 2) ≈ 1/r, and the
//        CONSUMPTION GATE that keeps its ~18 extra field evaluations
//        per hit off every scene that doesn't ask for curvature.
//    (h) the whole thing END TO END through the painter API:
//        `scalar_painter { expression "curv" }` on a sphere.
//
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool cond, const std::string& name )
{
	if( cond ) { ++passCount; }
	else { ++failCount; std::cout << "  FAIL: " << name << std::endl; }
}

static void CheckClose( Scalar got, Scalar want, Scalar tol, const std::string& name )
{
	if( std::fabs( got - want ) <= tol ) { ++passCount; }
	else {
		++failCount;
		std::cout.precision( 12 );
		std::cout << "  FAIL: " << name << "  got " << got << "  want " << want
			<< "  |d| " << std::fabs( got - want ) << "  (tol " << tol << ")" << std::endl;
	}
}

//======================================================================
// Helpers
//======================================================================

//! Fire a WORLD-space ray at an object.  RayIntersection has no default
//! constructor (it carries the ray), so the caller builds the record with
//! MkRI below and this only drives the cast.
static RayIntersection MkRI( const Point3& origin, const Vector3& dir )
{
	return RayIntersection( Ray( origin, dir ), nullRasterizerState );
}

static bool HitObject( const Object* obj, RayIntersection& ri )
{
	obj->IntersectRay( ri, RISE_INFINITY, true, true, false );
	return ri.geometric.bHit;
}

//! The curvature the expression VM would see at this hit -- i.e. exactly
//! what ExpressionPainter::BuildContext computes, expressed here in terms
//! of the same public helper so the test cannot drift from the painter and
//! still cannot merely restate it (test (h) drives the real painter).
static bool RecordH( const RayIntersectionGeometric& ri, Scalar& outH )
{
	if( ri.derivatives.curvatureValid ) { outH = ri.derivatives.curvature; return true; }
	if( ri.derivatives.valid ) {
		return SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.derivatives.dpdu, ri.derivatives.dpdv,
			ri.derivatives.dndu, ri.derivatives.dndv, outH );
	}
	return false;
}

//! Smooth-shaded tessellated sphere, built through SphereGeometry's own
//! tessellator so the vertex normals are the analytic ones (a face-normal
//! mesh would give dndu = dndv = 0 identically and test nothing).  Same
//! construction GeometryUVRoundtripTest uses.
static TriangleMeshGeometryIndexed* BuildTessellatedSphereMesh( Scalar radius, unsigned int detail )
{
	SphereGeometry* g = new SphereGeometry( radius );
	IndexTriangleListType tris;
	VerticesListType verts;
	NormalsListType norms;
	TexCoordsListType coords;
	const bool ok = g->TessellateToMesh( tris, verts, norms, coords, detail );
	g->release();
	if( !ok ) return 0;

	TriangleMeshGeometryIndexed* pMesh = new TriangleMeshGeometryIndexed( true, false );
	pMesh->BeginIndexedTriangles();
	pMesh->AddVertices( verts );
	pMesh->AddNormals( norms );
	pMesh->AddTexCoords( coords );
	pMesh->AddIndexedTriangles( tris );
	pMesh->DoneIndexedTriangles();
	return pMesh;
}

//! A trivial non-constant IFunction2D for the relief test.  Non-constant
//! matters: a constant field has zero gradient, so the modifier would
//! leave vNormal untouched and test (e) would pass vacuously.
class RampField : public virtual IFunction2D, public virtual Reference
{
protected:
	virtual ~RampField() {}
public:
	Scalar Evaluate( const Scalar x, const Scalar y ) const override
	{
		return std::sin( Scalar( 12.0 ) * x ) * std::cos( Scalar( 9.0 ) * y );
	}
};

//! Compile one expression body with the full 3D context enabled -- the
//! same configuration expression_painter / scalar_painter{expression} use.
static bool CompileWithContext( const std::string& body, ExpressionProgram& out )
{
	ExpressionProgram::Builder b;
	b.EnableContextVars( true );
	return b.Finalize( body, out );
}

//======================================================================
// (a) Sign convention: outward-normal sphere -> H = +1/r
//======================================================================

static void TestAnalyticSphereSignAndMagnitude()
{
	std::cout << "(a) analytic sphere: H == +1/r, positive == convex" << std::endl;

	const Scalar r = 2.5;
	SphereGeometry* g = new SphereGeometry( r );
	Object* o = new Object( g );
	g->release();
	o->FinalizeTransformations();

	// Deliberately OFF-AXIS: a ray down the polar axis lands on the
	// parameterization's singular point, where dpdu collapses and the
	// shape operator is legitimately undefined.
	RayIntersection ri = MkRI( Point3( 0.4, 0.7, 20.0 ), Vector3( 0, 0, -1 ) );
	const bool hit = HitObject( o, ri );
	Check( hit, "(a) analytic sphere hit" );
	Check( ri.geometric.derivatives.valid, "(a) analytic sphere publishes derivatives at intersection time" );

	Scalar H = 0;
	Check( RecordH( ri.geometric, H ), "(a) analytic sphere curvature well-defined" );
	Check( H > 0, "(a) analytic sphere H is POSITIVE (outward normal => convex)" );
	CheckClose( H, 1.0 / r, 1e-9, "(a) analytic sphere H == 1/r exactly (closed form)" );

	o->release();
}

static void TestMeshSphereSignAndMagnitude()
{
	std::cout << "(a) mesh sphere: H ~= +1/r, positive == convex" << std::endl;

	const Scalar r = 1.5;
	TriangleMeshGeometryIndexed* mesh = BuildTessellatedSphereMesh( r, 40 );
	Check( mesh != 0, "(a) tessellated sphere mesh built" );
	if( !mesh ) return;

	Object* o = new Object( mesh );
	mesh->release();
	o->FinalizeTransformations();

	RayIntersection ri = MkRI( Point3( 0.35, 0.22, 20.0 ), Vector3( 0, 0, -1 ) );
	const bool hit = HitObject( o, ri );
	Check( hit, "(a) mesh sphere hit" );
	Check( ri.geometric.derivatives.valid, "(a) mesh sphere publishes derivatives" );

	Scalar H = 0;
	Check( RecordH( ri.geometric, H ), "(a) mesh sphere curvature well-defined" );
	Check( H > 0, "(a) mesh sphere H is POSITIVE -- the mesh path shares the sign convention" );
	// Discretized: 5% is the same band GeometryUVRoundtripTest uses for
	// this construction at detail=40.
	CheckClose( H, 1.0 / r, 0.05 / r, "(a) mesh sphere H ~= 1/r" );

	o->release();
}

//======================================================================
// (b) Flat reads zero; a primitive that publishes nothing reads zero
//     as an ABSENCE (and never a NaN)
//======================================================================

static void TestFlatSurfacesReadZero()
{
	std::cout << "(b) flat surfaces read 0 / honest absence" << std::endl;

	// A CAPPED CYLINDER's end cap publishes real derivatives whose dndu /
	// dndv are identically zero -- a genuinely flat surface that IS
	// described, so H must come out exactly 0 rather than invalid.
	{
		CylinderGeometry* g = new CylinderGeometry( 'y', 1.0, 2.0, true );
		Object* o = new Object( g );
		g->release();
		o->FinalizeTransformations();

		RayIntersection ri = MkRI( Point3( 0.3, 20.0, 0.2 ), Vector3( 0, -1, 0 ) );
		// Straight down onto the +Y cap, off the axis so we are on the cap
		// interior rather than its rim.
		const bool hit = HitObject( o, ri );
		Check( hit, "(b) cylinder cap hit" );
		Check( ri.geometric.derivatives.valid, "(b) cylinder cap publishes derivatives" );
		Scalar H = 1234.0;
		Check( RecordH( ri.geometric, H ), "(b) cylinder cap curvature well-defined" );
		CheckClose( H, 0.0, 1e-12, "(b) cylinder cap H == 0 (flat)" );

		// ...and the side wall of the SAME primitive is genuinely curved,
		// so the zero above is a property of the cap and not of the wiring.
		RayIntersection riSide = MkRI( Point3( 20.0, 0.0, 0.0 ), Vector3( -1, 0, 0 ) );
		const bool hitSide = HitObject( o, riSide );
		Check( hitSide, "(b) cylinder side-wall hit" );
		Scalar Hs = 0;
		Check( RecordH( riSide.geometric, Hs ), "(b) cylinder side-wall curvature well-defined" );
		// A cylinder of radius r has k1 = 1/r, k2 = 0 => H = 1/(2r).
		CheckClose( Hs, 0.5 / 1.0, 1e-9, "(b) cylinder side wall H == 1/(2r)" );
		Check( Hs > 0, "(b) cylinder side wall H POSITIVE (convex)" );

		o->release();
	}

	// A BOX publishes no derivatives at all -- correct, it is flat, but the
	// point here is the CONTRACT: valid stays false, curvatureValid stays
	// false, and every consumer reads the documented 0 rather than a NaN.
	{
		BoxGeometry* g = new BoxGeometry( 2.0, 2.0, 2.0 );
		Object* o = new Object( g );
		g->release();
		o->FinalizeTransformations();

		RayIntersection ri = MkRI( Point3( 0.1, 0.2, 20.0 ), Vector3( 0, 0, -1 ) );
		const bool hit = HitObject( o, ri );
		Check( hit, "(b) box hit" );
		Check( !ri.geometric.derivatives.valid, "(b) box publishes NO derivatives (honest absence)" );
		Check( !ri.geometric.derivatives.curvatureValid, "(b) box publishes NO direct curvature" );
		Scalar H = 999.0;
		Check( !RecordH( ri.geometric, H ), "(b) box curvature reports UNAVAILABLE, not a fabricated value" );

		o->release();
	}
}

//======================================================================
// (c) Scaled sphere: H_world == H_obj / s
//======================================================================

static void TestScaledSphereTransform()
{
	std::cout << "(c) scaled sphere: H_world == H_obj / s" << std::endl;

	const Scalar r = 2.0;
	const Scalar s = 2.0;

	Scalar H_identity = 0;
	{
		SphereGeometry* g = new SphereGeometry( r );
		Object* o = new Object( g );
		g->release();
		o->FinalizeTransformations();
		RayIntersection ri = MkRI( Point3( 0.4, 0.5, 20.0 ), Vector3( 0, 0, -1 ) );
		Check( HitObject( o, ri ), "(c) identity sphere hit" );
		Check( RecordH( ri.geometric, H_identity ), "(c) identity sphere H defined" );
		o->release();
	}

	Scalar H_scaled = 0;
	{
		SphereGeometry* g = new SphereGeometry( r );
		Object* o = new Object( g );
		g->release();
		o->SetScale( s );
		o->FinalizeTransformations();
		RayIntersection ri = MkRI( Point3( 0.4 * s, 0.5 * s, 40.0 ), Vector3( 0, 0, -1 ) );
		// The scaled sphere has world radius r*s; aim at the same RELATIVE
		// spot so we are comparing the same surface point.
		Check( HitObject( o, ri ), "(c) scaled sphere hit" );
		Check( RecordH( ri.geometric, H_scaled ), "(c) scaled sphere H defined" );
		o->release();
	}

	CheckClose( H_scaled, 1.0 / ( r * s ), 1e-9, "(c) scaled sphere H == 1/(r*s)" );
	const Scalar ratio = H_identity / H_scaled;
	CheckClose( ratio, s, 1e-9, "(c) H_identity / H_scaled == s (quotient-rule transform)" );
	Check( std::fabs( ratio - s * s ) > 1e-6,
		"(c) ratio is NOT the pre-2026-08-29 buggy s^2" );
}

//======================================================================
// (d) `curv` is invariant across instances at different world scales
//======================================================================

//! Drive the FULL painter path, which is where scaleHint is actually
//! consumed.  Returns the scalar `curv` an expression would read.
static bool CurvThroughPainter( const Object* obj, const Point3& origin, const Vector3& dir,
	const std::string& body, Scalar& outValue )
{
	ExpressionProgram prog = ExpressionProgram::Invalid();
	if( !CompileWithContext( body, prog ) ) return false;

	std::vector<ParamSpec> specs;
	ExpressionScalarPainter* painter = new ExpressionScalarPainter( prog, specs );

	RayIntersection ri = MkRI( origin, dir );
	const bool hit = HitObject( obj, ri );
	if( hit ) {
		outValue = painter->GetValuesAt( ri.geometric ).v[0];
	}
	painter->release();
	return hit;
}

static void TestCurvInvariantAcrossInstanceScales()
{
	std::cout << "(d) curv invariant across two instances of one geometry at different scales" << std::endl;

	const Scalar r = 1.25;
	// ONE shared geometry, two objects -- the instancing case scaleHint's
	// world-scale fold exists for.
	SphereGeometry* g = new SphereGeometry( r );

	Object* oA = new Object( g );
	oA->FinalizeTransformations();

	Object* oB = new Object( g );
	oB->SetScale( 4.0 );
	oB->FinalizeTransformations();
	g->release();

	Scalar curvA = 0, curvB = 0;
	Check( CurvThroughPainter( oA, Point3( 0.2, 0.3, 20.0 ), Vector3( 0, 0, -1 ), "curv", curvA ),
		"(d) instance A hit through painter" );
	Check( CurvThroughPainter( oB, Point3( 0.8, 1.2, 40.0 ), Vector3( 0, 0, -1 ), "curv", curvB ),
		"(d) instance B hit through painter" );

	Check( curvA > 0, "(d) curv positive on a convex sphere" );
	CheckClose( curvB, curvA, 1e-9, "(d) curv IDENTICAL at scale 1 and scale 4" );

	// And the raw variant is deliberately NOT invariant -- that is the whole
	// reason two variables exist.  Without this the check above could pass
	// on a `curv` that was accidentally wired to a constant.
	Scalar curvRA = 0, curvRB = 0;
	Check( CurvThroughPainter( oA, Point3( 0.2, 0.3, 20.0 ), Vector3( 0, 0, -1 ), "curvR", curvRA ),
		"(d) instance A curvR" );
	Check( CurvThroughPainter( oB, Point3( 0.8, 1.2, 40.0 ), Vector3( 0, 0, -1 ), "curvR", curvRB ),
		"(d) instance B curvR" );
	CheckClose( curvRA, 1.0 / r, 1e-9, "(d) curvR == 1/r at scale 1" );
	CheckClose( curvRB, 1.0 / ( r * 4.0 ), 1e-9, "(d) curvR == 1/(4r) at scale 4 -- raw stays physical" );

	oA->release();
	oB->release();
}

//======================================================================
// (e) `curv` is invariant under an applied normal-perturbing modifier
//     (design doc §14.6)
//======================================================================

static void TestCurvInvariantUnderNormalPerturbation()
{
	std::cout << "(e) curv invariant under an applied relief modifier" << std::endl;

	const Scalar r = 2.0;
	SphereGeometry* g = new SphereGeometry( r );
	Object* o = new Object( g );
	g->release();
	o->FinalizeTransformations();

	// The UV-domain relief modifier over the ramp -- the shape the removed
	// `bumpmap_modifier` chunk now lowers to (2026-09-06, design 7.5), with
	// its amplitude fold applied to the (0.75, 0.01, normalize FALSE) this
	// case used to pass: S' = -0.75*2*0.01 = -0.015.  What matters to (e) is
	// only that the shading normal MOVES, which the assertion below pins.
	RampField* field = new RampField();
	Function2DScalarPainter* height = new Function2DScalarPainter( field );
	field->release();
	ReliefModifier* bump = new ReliefModifier( *height, -0.015, ReliefDomain::UV, 0.01, 0.0 );
	height->release();

	ExpressionProgram prog = ExpressionProgram::Invalid();
	Check( CompileWithContext( "curv", prog ), "(e) `curv` compiles" );
	std::vector<ParamSpec> specs;
	ExpressionScalarPainter* painter = new ExpressionScalarPainter( prog, specs );

	RayIntersection ri = MkRI( Point3( 0.4, 0.6, 20.0 ), Vector3( 0, 0, -1 ) );
	Check( HitObject( o, ri ), "(e) sphere hit" );

	const Scalar before = painter->GetValuesAt( ri.geometric ).v[0];
	const Vector3 nBefore = ri.geometric.vNormal;

	// Apply the modifier exactly as RayCaster does, in place, before
	// material shading.
	bump->Modify( ri.geometric );

	const Vector3 nAfter = ri.geometric.vNormal;
	const Scalar after = painter->GetValuesAt( ri.geometric ).v[0];

	// The modifier must have actually MOVED the shading normal, or the
	// invariance below is vacuous.
	const Scalar normalMove = std::fabs( nBefore.x - nAfter.x )
		+ std::fabs( nBefore.y - nAfter.y ) + std::fabs( nBefore.z - nAfter.z );
	Check( normalMove > 1e-6, "(e) the relief modifier genuinely perturbed vNormal (non-vacuous)" );

	CheckClose( after, before, 1e-12, "(e) curv UNCHANGED by the relief modifier" );
	Check( before > 0, "(e) curv still reads convex after the perturbation" );

	painter->release();
	bump->release();
	o->release();
}

//======================================================================
// (f) Degenerate parameterizations: invalid, never NaN
//======================================================================

static void TestDegenerateParameterization()
{
	std::cout << "(f) degenerate parameterizations return invalid, never NaN" << std::endl;

	Scalar H = 1234.5;
	const Scalar sentinel = H;

	// Collapsed tangent (a pole).
	Check( !SurfaceCurvature::MeanCurvatureFromDerivatives(
		Vector3( 0, 0, 0 ), Vector3( 0, 1, 0 ), Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ), H ),
		"(f) zero dpdu -> invalid" );
	Check( H == sentinel, "(f) outH untouched on the zero-dpdu path" );

	// Parallel tangents (a pinched chart): E*G - F*F == 0.
	Check( !SurfaceCurvature::MeanCurvatureFromDerivatives(
		Vector3( 2, 0, 0 ), Vector3( 3, 0, 0 ), Vector3( 0, 1, 0 ), Vector3( 0, 1, 0 ), H ),
		"(f) parallel dpdu/dpdv -> invalid" );

	// NEARLY parallel -- below the relative gate, which is the case an
	// absolute NEARZERO compare would wrongly wave through on a large
	// object.  1e-9 of relative skew leaves det/(E*G) ~ 1e-18 << 1e-12.
	Check( !SurfaceCurvature::MeanCurvatureFromDerivatives(
		Vector3( 1000, 0, 0 ), Vector3( 1000, 1e-6, 0 ), Vector3( 0, 1, 0 ), Vector3( 0, 1, 0 ), H ),
		"(f) near-parallel tangents on a LARGE object -> invalid (relative gate)" );

	// The same relative skew on a WELL-CONDITIONED frame must still be
	// accepted, or the gate would be rejecting legitimate geometry.
	Check( SurfaceCurvature::MeanCurvatureFromDerivatives(
		Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ), Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ), H ),
		"(f) orthonormal frame accepted" );
	CheckClose( H, 1.0, 1e-12, "(f) orthonormal frame H == 1" );

	// A NaN anywhere in the inputs must come out as "invalid", not as a
	// NaN handed to a painter.
	const Scalar nan = std::numeric_limits<Scalar>::quiet_NaN();
	H = sentinel;
	Check( !SurfaceCurvature::MeanCurvatureFromDerivatives(
		Vector3( 1, 0, 0 ), Vector3( 0, 1, 0 ), Vector3( nan, 0, 0 ), Vector3( 0, 1, 0 ), H ),
		"(f) NaN in dndu -> invalid, not a NaN result" );
	Check( H == sentinel, "(f) outH untouched on the NaN path" );
}

//======================================================================
// (g) SDF direct curvature + the consumption gate
//======================================================================

static void TestSdfDirectCurvatureAndGate()
{
	std::cout << "(g) SDF direct curvature and the consumption gate" << std::endl;

	const Scalar R = 3.0;
	std::vector<SDFGeometry::Part> parts;
	parts.push_back( SDFGeometry::MakePart(
		SDFGeometry::ePrimSphere, SDFGeometry::eOpUnion, 0,
		Point3( 0, 0, 0 ), 0, 0, 0, Vector3( 1, 1, 1 ), R, 0, 0, 0 ) );

	SDFGeometry* g = new SDFGeometry( parts, 512, Scalar( 1e-5 ) );
	Object* o = new Object( g );
	g->release();
	o->FinalizeTransformations();

	// --- THE GATE, closed.  No expression in this process is asking for
	//     curvature right now, so the SDF must not have paid for it.
	Check( !SurfaceCurvatureDemand::Any(),
		"(g) demand counter starts at zero (no live curvature-reading painter)" );
	{
		RayIntersection ri = MkRI( Point3( 0.5, 0.6, 30.0 ), Vector3( 0, 0, -1 ) );
		Check( HitObject( o, ri ), "(g) gated SDF hit" );
		Check( !ri.geometric.derivatives.curvatureValid,
			"(g) GATE CLOSED: SDF skipped the curvature FD entirely" );
		CheckClose( ri.geometric.derivatives.scaleHint, 1.0, 1e-12,
			"(g) GATE CLOSED: scaleHint left at its default too" );
	}

	// --- THE GATE, open.  A live registration is exactly what an
	//     ExpressionScalarPainter compiled from "curv" installs.
	{
		SurfaceCurvatureDemand::Registration demand( true );
		Check( SurfaceCurvatureDemand::Any(), "(g) demand counter opens the gate" );

		RayIntersection ri = MkRI( Point3( 0.5, 0.6, 30.0 ), Vector3( 0, 0, -1 ) );
		Check( HitObject( o, ri ), "(g) ungated SDF hit" );
		Check( ri.geometric.derivatives.curvatureValid, "(g) GATE OPEN: SDF published direct curvature" );
		Check( !ri.geometric.derivatives.valid,
			"(g) SDF leaves dpdu/dpdv invalid -- an implicit surface has no natural (u,v)" );

		Scalar H = 0;
		Check( RecordH( ri.geometric, H ), "(g) SDF curvature readable" );
		Check( H > 0, "(g) SDF sphere H POSITIVE (outward gradient normal => convex)" );
		// Finite-difference stencil on a sphere-traced surface: 2% is
		// generous but still an order of magnitude tighter than any wrong
		// answer (e.g. a missing /2 would be 100% off).
		CheckClose( H, 1.0 / R, 0.02 / R, "(g) SDF sphere H ~= 1/R (div n_hat / 2)" );

		// A missing factor of 2 is the single most likely wiring slip here,
		// so exclude it explicitly.
		Check( std::fabs( H - 2.0 / R ) > 0.1 / R, "(g) H is div/2, NOT div" );
	}

	Check( !SurfaceCurvatureDemand::Any(), "(g) demand released with the registration (RAII)" );
	o->release();
}

static void TestDemandRegistrationFollowsTheProgram()
{
	std::cout << "(g) demand registration keys off the COMPILED program" << std::endl;

	ExpressionProgram plain  = ExpressionProgram::Invalid();
	ExpressionProgram curvy  = ExpressionProgram::Invalid();
	ExpressionProgram viaDef = ExpressionProgram::Invalid();
	Check( CompileWithContext( "u * v + P.x", plain ), "(g) plain body compiles" );
	Check( CompileWithContext( "clamp(-curv, 0, 1)", curvy ), "(g) curvature body compiles" );

	Check( !plain.UsesSurfaceCurvature(), "(g) a body that never says curv does not demand it" );
	Check( curvy.UsesSurfaceCurvature(), "(g) a body that says curv demands it" );
	Check( curvy.UsesContextVar( ExpressionProgram::kContextSlotCurv ), "(g) curv slot recorded" );
	Check( !curvy.UsesContextVar( ExpressionProgram::kContextSlotCurvR ), "(g) curvR slot NOT recorded" );

	// A `def` stage counts -- the mask is accumulated across every body the
	// Builder compiled, not just the final expression.
	{
		ExpressionProgram::Builder b;
		b.EnableContextVars( true );
		Check( b.AddDef( "wear", "clamp(curv, 0, 1)" ), "(g) def compiles" );
		Check( b.Finalize( "wear * 0.5", viaDef ), "(g) program with a curv-reading def compiles" );
		Check( viaDef.UsesSurfaceCurvature(), "(g) a curv reference inside a `def` still demands it" );
	}

	// And a user `param` named `curv` SHADOWS the context var, so it must
	// not raise demand -- the mask is set only where the context slot is
	// actually emitted.
	{
		ExpressionProgram shadowed = ExpressionProgram::Invalid();
		ExpressionProgram::Builder b;
		b.EnableContextVars( true );
		Check( b.AddParam( "curv", 0.5 ), "(g) `param curv` accepted (shadowing is load-bearing back-compat)" );
		Check( b.Finalize( "curv * 2", shadowed ), "(g) shadowed program compiles" );
		Check( !shadowed.UsesSurfaceCurvature(),
			"(g) a user param named `curv` shadows the context var and raises NO demand" );
	}

	// The painters are what actually hold the demand in production.
	{
		Check( !SurfaceCurvatureDemand::Any(), "(g) counter clear before painter construction" );
		std::vector<ParamSpec> specs;
		ExpressionScalarPainter* p1 = new ExpressionScalarPainter( plain, specs );
		Check( !SurfaceCurvatureDemand::Any(), "(g) a plain painter raises no demand" );
		ExpressionScalarPainter* p2 = new ExpressionScalarPainter( curvy, specs );
		Check( SurfaceCurvatureDemand::Any(), "(g) a curvature painter raises demand" );
		p2->release();
		Check( !SurfaceCurvatureDemand::Any(), "(g) demand drops when that painter dies" );
		p1->release();
	}
}

//======================================================================
// (h) End to end through the painter API
//======================================================================

static void TestExpressionEndToEnd()
{
	std::cout << "(h) scalar_painter { expression \"curv\" } end to end on a sphere" << std::endl;

	const Scalar r = 2.0;
	SphereGeometry* g = new SphereGeometry( r );
	Object* o = new Object( g );
	g->release();
	o->FinalizeTransformations();

	// scaleHint for a sphere is its bbox diagonal, 2r*sqrt(3); H is 1/r; so
	// curv is 2*sqrt(3) INDEPENDENT of r -- which is exactly the "O(1) at
	// object scale" property the normalization exists to give.
	const Scalar expectedCurv = 2.0 * std::sqrt( 3.0 );

	Scalar curv = 0;
	Check( CurvThroughPainter( o, Point3( 0.3, 0.4, 20.0 ), Vector3( 0, 0, -1 ), "curv", curv ),
		"(h) painter evaluated at a sphere hit" );
	CheckClose( curv, expectedCurv, 1e-9, "(h) curv == 2*sqrt(3) on any sphere" );

	// Composition: the two documented mask idioms must behave.
	Scalar wear = 0, crevice = 0;
	Check( CurvThroughPainter( o, Point3( 0.3, 0.4, 20.0 ), Vector3( 0, 0, -1 ), "clamp(curv,0,1)", wear ),
		"(h) wear mask evaluated" );
	Check( CurvThroughPainter( o, Point3( 0.3, 0.4, 20.0 ), Vector3( 0, 0, -1 ), "clamp(-curv,0,1)", crevice ),
		"(h) crevice mask evaluated" );
	CheckClose( wear, 1.0, 1e-12, "(h) clamp(curv,0,1) saturates on a convex sphere" );
	CheckClose( crevice, 0.0, 1e-12, "(h) clamp(-curv,0,1) is 0 on a convex sphere" );

	// A radius change must NOT move `curv` (scale-free) but MUST move
	// `curvR` (physical).
	{
		SphereGeometry* g2 = new SphereGeometry( 10.0 );
		Object* o2 = new Object( g2 );
		g2->release();
		o2->FinalizeTransformations();
		Scalar curv2 = 0, curvR2 = 0;
		Check( CurvThroughPainter( o2, Point3( 1.0, 1.5, 40.0 ), Vector3( 0, 0, -1 ), "curv", curv2 ),
			"(h) larger sphere curv" );
		Check( CurvThroughPainter( o2, Point3( 1.0, 1.5, 40.0 ), Vector3( 0, 0, -1 ), "curvR", curvR2 ),
			"(h) larger sphere curvR" );
		CheckClose( curv2, expectedCurv, 1e-9, "(h) curv is radius-INDEPENDENT" );
		CheckClose( curvR2, 0.1, 1e-9, "(h) curvR == 1/10 on a radius-10 sphere" );
		o2->release();
	}

	// A body that never mentions curvature must be byte-unaffected.
	{
		Scalar plain = 0;
		Check( CurvThroughPainter( o, Point3( 0.3, 0.4, 20.0 ), Vector3( 0, 0, -1 ), "0.25", plain ),
			"(h) constant body evaluated" );
		CheckClose( plain, 0.25, 1e-15, "(h) a body with no curvature reference is unchanged" );
	}

	// expression_function2d's frozen UV-only surface must NOT see the new
	// names (design doc §14 item 7): context vars off => `curv` is an
	// ordinary unknown identifier and a hard compile error.
	{
		ExpressionProgram::Builder b;	// EnableContextVars deliberately NOT called
		ExpressionProgram out = ExpressionProgram::Invalid();
		Check( !b.Finalize( "curv", out ),
			"(h) `curv` is a compile ERROR without EnableContextVars (expression_function2d stays frozen)" );
		Check( b.Error().find( "unknown variable" ) != std::string::npos,
			"(h) ...and the diagnostic is the ordinary unknown-variable one" );
	}

	o->release();
}

//======================================================================

int Run()
{
	std::cout << "SurfaceCurvatureTest -- geometry-derived shading signals, Phase 1" << std::endl << std::endl;

	TestAnalyticSphereSignAndMagnitude();
	TestMeshSphereSignAndMagnitude();
	TestFlatSurfacesReadZero();
	TestScaledSphereTransform();
	TestCurvInvariantAcrossInstanceScales();
	TestCurvInvariantUnderNormalPerturbation();
	TestDegenerateParameterization();
	TestSdfDirectCurvatureAndGate();
	TestDemandRegistrationFollowsTheProgram();
	TestExpressionEndToEnd();

	std::cout << std::endl << "Results: " << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount > 0 ? 1 : 0;
}

} // namespace Suite_SurfaceCurvatureTest

// ============================================================================
//  Sub-suite: CSGCurvatureConventionTest (from CSGCurvatureConventionTest.cpp)
// ============================================================================
namespace Suite_CSGCurvatureConventionTest {
//////////////////////////////////////////////////////////////////////
//
//  CSGCurvatureConventionTest.cpp - Verification suite for DL-21
//  (CSG boundary curvature convention).
//
//  Pins the convention for differential geometry and curvature at a
//  CSG boundary:
//  1. Ray-surface intersection resolves to a specific operand's surface.
//     The composite forwards the contributing surface's differential
//     geometry and curvature (derivatives.dpdu, dpdv, dndu, dndv,
//     curvature, scaleHint) from whichever operand generated the active
//     boundary surface hit.
//  2. For unsubtracted boundary surfaces (CSG_UNION, CSG_INTERSECTION,
//     and operand A in CSG_SUBTRACTION), curvature retains the operand's
//     native sign (H = H_operand).
//  3. For subtracted cavity walls (operand B in CSG_SUBTRACTION A - B),
//     the reported outward normal is negated alongside dndu/dndv and
//     direct curvature, so the reported curvature inverts sign
//     (H_composite = -H_B), correctly presenting a convex operand as
//     a concave cavity.
//  4. Curvature is NOT invalidated at the seam: differential geometry
//     remains valid and continuous on each contributing operand's
//     surface right up to the boundary seam.
//  5. Direct curvature from the SDF family (curvatureValid, curvature)
//     obeys the identical forwarding and sign inversion rules.
//  6. Object-level scaling (worldLinearScale) divides world-space
//     curvature by s (H_world = H_local / s) for both operands.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_pass = 0;
static int g_fail = 0;

static void Check( bool c, const char* msg )
{
	if( c ) {
		++g_pass;
		std::cout << "  PASS: " << msg << "\n";
	} else {
		++g_fail;
		std::cout << "  FAIL: " << msg << "\n";
	}
}

namespace
{
	const Scalar kEps = 1e-4;

	bool Close( Scalar a, Scalar b, Scalar eps = kEps )
	{
		return std::fabs( a - b ) < eps;
	}

	void Hit( IObject* pObj, const Ray& r, RayIntersection& ri )
	{
		ri.geometric.bHit = false;
		ri.geometric.range = RISE_INFINITY;
		ri.geometric.range2 = RISE_INFINITY;
		ri.geometric.ray = r;
		pObj->IntersectRay( ri, RISE_INFINITY, true, true, true );
	}
}

//
// Part 1: CSG_INTERSECTION analytic curvature forwarding
//
static void TestIntersection_AnalyticCurvature()
{
	std::cout << "Part 1: CSG_INTERSECTION analytic curvature forwarding...\n";
	SurfaceCurvatureDemand::Registration reg( true );

	const Scalar rA = 2.0;   // H_A = 1/2 = 0.5
	const Scalar rB = 1.0;   // H_B = 1/1 = 1.0

	SphereGeometry* gA = new SphereGeometry( rA );
	SphereGeometry* gB = new SphereGeometry( rB );
	Object* oA = new Object( gA );
	Object* oB = new Object( gB );
	safe_release( gA );
	safe_release( gB );

	// Sphere A centered at (0, 0, -0.5) -> z in [-2.5, 1.5]
	// Sphere B centered at (0, 0,  0.5) -> z in [-0.5, 1.5]
	// Intersection span along z is [-0.5, 1.5]
	oA->SetPosition( Point3( 0, 0, -0.5 ) );
	oB->SetPosition( Point3( 0, 0,  0.5 ) );
	oA->FinalizeTransformations();
	oB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_INTERSECTION );
	Check( csg->AssignObjects( oA, oB ), "Part 1: CSG_INTERSECTION assigned operands" );
	csg->FinalizeTransformations();

	// +Z ray: enters A at z = -2.5, enters B at z = -0.5 while inside A.
	// Active entry boundary is Sphere B!
	{
		Ray r( Point3( 0.1, 0.05, -5.0 ), Vector3( 0, 0, 1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 1: +Z ray hits intersection" );
		Check( ri.geometric.derivatives.valid, "Part 1: +Z entry derivatives valid" );

		Scalar H = 0;
		bool ok = SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
			ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H );
		Check( ok, "Part 1: +Z mean curvature successfully computed" );
		Check( Close( H, 1.0 / rB ), "Part 1: +Z entry forwards Sphere B curvature H = 1.0" );
	}

	// -Z ray: from (0.1, 0.05, 5.0) along -Z
	// Enters B at z = 1.5. But A also ends at z = 1.5.
	// Let's offset A slightly so A enters while inside B from the other side:
	// Let Sphere A be at (0, 0, -0.8), radius 2.0 -> z in [-2.8, 1.2]
	// Sphere B at (0, 0, 0.8), radius 1.0 -> z in [-0.2, 1.8]
	// Along -Z: enters B at z = 1.8, enters A at z = 1.2 while inside B.
	// Active entry boundary is Sphere A!
	{
		oA->SetPosition( Point3( 0, 0, -0.8 ) );
		oB->SetPosition( Point3( 0, 0,  0.8 ) );
		oA->FinalizeTransformations();
		oB->FinalizeTransformations();
		csg->FinalizeTransformations();

		Ray r( Point3( 0.1, 0.05, 5.0 ), Vector3( 0, 0, -1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 1: -Z ray hits intersection" );
		Check( ri.geometric.derivatives.valid, "Part 1: -Z entry derivatives valid" );

		Scalar H = 0;
		bool ok = SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
			ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H );
		Check( ok, "Part 1: -Z mean curvature successfully computed" );
		Check( Close( H, 1.0 / rA ), "Part 1: -Z entry forwards Sphere A curvature H = 0.5" );
	}

	safe_release( csg );
	safe_release( oA );
	safe_release( oB );
}

//
// Part 2: CSG_UNION analytic curvature forwarding
//
static void TestUnion_AnalyticCurvature()
{
	std::cout << "Part 2: CSG_UNION analytic curvature forwarding...\n";
	SurfaceCurvatureDemand::Registration reg( true );

	const Scalar rA = 2.0;   // H_A = 0.5
	const Scalar rB = 1.0;   // H_B = 1.0

	SphereGeometry* gA = new SphereGeometry( rA );
	SphereGeometry* gB = new SphereGeometry( rB );
	Object* oA = new Object( gA );
	Object* oB = new Object( gB );
	safe_release( gA );
	safe_release( gB );

	oA->SetPosition( Point3( -1.5, 0, 0 ) );
	oB->SetPosition( Point3(  1.5, 0, 0 ) );
	oA->FinalizeTransformations();
	oB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_UNION );
	Check( csg->AssignObjects( oA, oB ), "Part 2: CSG_UNION assigned operands" );
	csg->FinalizeTransformations();

	// Ray hitting Sphere A
	{
		Ray r( Point3( -1.5, 0, -5.0 ), Vector3( 0, 0, 1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 2: ray hits Sphere A in union" );
		Check( ri.geometric.derivatives.valid, "Part 2: Sphere A derivatives valid" );

		Scalar H = 0;
		bool ok = SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
			ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H );
		Check( ok, "Part 2: Sphere A mean curvature computed" );
		Check( Close( H, 1.0 / rA ), "Part 2: Sphere A in union forwards H = 0.5" );
	}

	// Ray hitting Sphere B
	{
		Ray r( Point3( 1.5, 0, -5.0 ), Vector3( 0, 0, 1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 2: ray hits Sphere B in union" );
		Check( ri.geometric.derivatives.valid, "Part 2: Sphere B derivatives valid" );

		Scalar H = 0;
		bool ok = SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
			ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H );
		Check( ok, "Part 2: Sphere B mean curvature computed" );
		Check( Close( H, 1.0 / rB ), "Part 2: Sphere B in union forwards H = 1.0" );
	}

	safe_release( csg );
	safe_release( oA );
	safe_release( oB );
}

//
// Part 3: CSG_SUBTRACTION cavity wall curvature sign inversion
//
static void TestSubtraction_CurvatureSign()
{
	std::cout << "Part 3: CSG_SUBTRACTION cavity wall curvature sign inversion...\n";
	SurfaceCurvatureDemand::Registration reg( true );

	const Scalar rA = 2.0;   // Outer sphere
	const Scalar rB = 1.0;   // Carving sphere

	SphereGeometry* gA = new SphereGeometry( rA );
	SphereGeometry* gB = new SphereGeometry( rB );
	Object* oA = new Object( gA );
	Object* oB = new Object( gB );
	safe_release( gA );
	safe_release( gB );

	oA->SetPosition( Point3( 0, 0, 0 ) );
	oB->SetPosition( Point3( 0, 0, 1.5 ) );   // cuts into front face of A
	oA->FinalizeTransformations();
	oB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_SUBTRACTION );
	Check( csg->AssignObjects( oA, oB ), "Part 3: CSG_SUBTRACTION assigned operands" );
	csg->FinalizeTransformations();

	// Ray hitting un-carved exterior of A (from -Z)
	{
		Ray r( Point3( 0, 0, -5.0 ), Vector3( 0, 0, 1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 3: ray hits un-carved exterior of A" );
		Scalar H = 0;
		bool ok = SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
			ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H );
		Check( ok, "Part 3: exterior curvature computed" );
		Check( Close( H, 1.0 / rA ), "Part 3: exterior of A reads convex H = +0.5" );
	}

	// Ray hitting cavity wall (from +Z, through B's excavation into A)
	{
		// Ray from (0.1, 0.05, 5.0) along -Z
		// Hits the carved notch from B inside A
		Ray r( Point3( 0.1, 0.05, 5.0 ), Vector3( 0, 0, -1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 3: ray hits carved cavity wall" );
		Scalar H = 0;
		bool ok = SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
			ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H );
		Check( ok, "Part 3: cavity wall curvature computed" );
		Check( Close( H, -1.0 / rB ), "Part 3: cavity wall reads CONCAVE H = -1.0 (inverted sign)" );
	}

	safe_release( csg );
	safe_release( oA );
	safe_release( oB );
}

static SDFGeometry* BuildSdfSphere( const Scalar radius )
{
	std::vector<SDFGeometry::Part> parts;
	parts.push_back( SDFGeometry::MakePart(
		SDFGeometry::ePrimSphere, SDFGeometry::eOpUnion, 0,
		Point3( 0, 0, 0 ), 0, 0, 0, Vector3( 1, 1, 1 ), radius, 0, 0, 0 ) );
	return new SDFGeometry( parts, 512, Scalar( 1e-5 ) );
}

//
// Part 4: SDF Surfaces under CSG
//
static void TestSDF_CSGCurvature()
{
	std::cout << "Part 4: SDF surfaces under CSG direct curvature...\n";
	SurfaceCurvatureDemand::Registration reg( true );

	const Scalar rA = 2.0;
	const Scalar rB = 1.0;

	SDFGeometry* gA = BuildSdfSphere( rA );
	SDFGeometry* gB = BuildSdfSphere( rB );

	Object* oA = new Object( gA );
	Object* oB = new Object( gB );
	safe_release( gA );
	safe_release( gB );

	oA->SetPosition( Point3( -1.5, 0, 0 ) );
	oB->SetPosition( Point3(  1.5, 0, 0 ) );
	oA->FinalizeTransformations();
	oB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_UNION );
	Check( csg->AssignObjects( oA, oB ), "Part 4: SDF CSG_UNION assigned operands" );
	csg->FinalizeTransformations();

	// Ray hitting SDF Sphere A
	{
		Ray r( Point3( -1.5, 0, -5.0 ), Vector3( 0, 0, 1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 4: ray hits SDF A in union" );
		Check( ri.geometric.derivatives.curvatureValid, "Part 4: SDF A curvatureValid is true" );
		Check( Close( ri.geometric.derivatives.curvature, 1.0 / rA, 0.05 ), "Part 4: SDF A curvature matches 1/rA = 0.5" );
	}

	// Ray hitting SDF Sphere B
	{
		Ray r( Point3( 1.5, 0, -5.0 ), Vector3( 0, 0, 1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		Check( ri.geometric.bHit, "Part 4: ray hits SDF B in union" );
		Check( ri.geometric.derivatives.curvatureValid, "Part 4: SDF B curvatureValid is true" );
		Check( Close( ri.geometric.derivatives.curvature, 1.0 / rB, 0.05 ), "Part 4: SDF B curvature matches 1/rB = 1.0" );
	}

	safe_release( csg );
	safe_release( oA );
	safe_release( oB );
}

//
// Part 5: CSG scale transformation divides curvature by s
//
static void TestTransform_ScaleCurvature()
{
	std::cout << "Part 5: CSG object scale transformation divides curvature by s...\n";
	SurfaceCurvatureDemand::Registration reg( true );

	const Scalar rA = 1.0;
	const Scalar s = 2.0;

	SphereGeometry* gA = new SphereGeometry( rA );
	SphereGeometry* gB = new SphereGeometry( rA );
	Object* oA = new Object( gA );
	Object* oB = new Object( gB );
	safe_release( gA );
	safe_release( gB );

	oA->SetPosition( Point3( -1.0, 0, 0 ) );
	oB->SetPosition( Point3(  1.0, 0, 0 ) );
	oA->FinalizeTransformations();
	oB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_UNION );
	csg->AssignObjects( oA, oB );
	csg->SetScale( s );
	csg->FinalizeTransformations();

	Ray r( Point3( -s, 0, -10.0 ), Vector3( 0, 0, 1 ) );
	RayIntersection ri( r, nullRasterizerState );
	Hit( csg, r, ri );

	Check( ri.geometric.bHit, "Part 5: ray hits scaled CSG object" );
	Check( ri.geometric.derivatives.valid, "Part 5: derivatives valid on scaled CSG" );

	Scalar H = 0;
	bool ok = SurfaceCurvature::MeanCurvatureFromDerivatives(
		ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
		ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H );
	Check( ok, "Part 5: mean curvature computed on scaled CSG" );
	// Local H = 1.0; after uniform scale s = 2.0, world H = 1.0 / 2.0 = 0.5
	Check( Close( H, ( 1.0 / rA ) / s ), "Part 5: scaled CSG curvature H = H_local / s = 0.5" );

	safe_release( csg );
	safe_release( oA );
	safe_release( oB );
}

//
// Part 6: Seam continuity: rays approaching the seam from either side
//
static void TestSeam_Continuity()
{
	std::cout << "Part 6: Seam continuity right up to boundary...\n";
	SurfaceCurvatureDemand::Registration reg( true );

	const Scalar rA = 2.0;
	const Scalar rB = 1.0;

	SphereGeometry* gA = new SphereGeometry( rA );
	SphereGeometry* gB = new SphereGeometry( rB );
	Object* oA = new Object( gA );
	Object* oB = new Object( gB );
	safe_release( gA );
	safe_release( gB );

	oA->SetPosition( Point3( 0, 0, -0.8 ) );
	oB->SetPosition( Point3( 0, 0,  0.8 ) );
	oA->FinalizeTransformations();
	oB->FinalizeTransformations();

	CSGObject* csg = new CSGObject( CSG_INTERSECTION );
	csg->AssignObjects( oA, oB );
	csg->FinalizeTransformations();

	// Sweep across the seam at multiple offsets
	int validCurvatureCount = 0;
	for( Scalar y = -0.5; y <= 0.5; y += 0.1 )
	{
		Ray r( Point3( 0.05, y, -5.0 ), Vector3( 0, 0, 1 ) );
		RayIntersection ri( r, nullRasterizerState );
		Hit( csg, r, ri );

		if( ri.geometric.bHit && ri.geometric.derivatives.valid ) {
			Scalar H = 0;
			if( SurfaceCurvature::MeanCurvatureFromDerivatives(
				ri.geometric.derivatives.dpdu, ri.geometric.derivatives.dpdv,
				ri.geometric.derivatives.dndu, ri.geometric.derivatives.dndv, H ) )
			{
				if( !std::isnan( H ) && !std::isinf( H ) && H > 0.1 ) {
					++validCurvatureCount;
				}
			}
		}
	}

	Check( validCurvatureCount == 11, "Part 6: all 11 ray hits across boundary seam evaluate valid curvature" );

	safe_release( csg );
	safe_release( oA );
	safe_release( oB );
}

int Run()
{
	std::cout << "=== CSGCurvatureConventionTest (DL-21) ===\n";
	TestIntersection_AnalyticCurvature();
	TestUnion_AnalyticCurvature();
	TestSubtraction_CurvatureSign();
	TestSDF_CSGCurvature();
	TestTransform_ScaleCurvature();
	TestSeam_Continuity();

	std::cout << "\nResult: " << g_pass << " passed, " << g_fail << " failed.\n";
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_CSGCurvatureConventionTest

// ============================================================================
//  Sub-suite: GeometryCurvatureConventionTest (from GeometryCurvatureConventionTest.cpp)
// ============================================================================
namespace Suite_GeometryCurvatureConventionTest {
//////////////////////////////////////////////////////////////////////
//
//  GeometryCurvatureConventionTest.cpp - Verification suite for DL-13
//  (displaced-geometry curvature ambiguity).
//
//  Pins the curvature convention for displaced geometry:
//  - Ray hits and shading expressions evaluate the displaced surface
//    curvature by default (smoothing=0, what rays hit and wear masks see).
//  - Analytical queries via ComputeAnalyticalDerivatives support both:
//    * smoothing=0: displaced analytic surface curvature, verified
//      against closed form for uniform displacement and against a
//      finite-difference oracle for non-uniform displacement.
//    * smoothing=1: base surface curvature, verified against closed form.
//  - The descriptor for displaced_geometry explicitly documents this
//    convention.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int g_passed = 0;
static int g_failed = 0;

#define CHECK( cond, msg ) \
	do { \
		if( (cond) ) { \
			std::cout << "  PASS: " << (msg) << "\n"; \
			++g_passed; \
		} else { \
			std::cout << "  FAIL: " << (msg) << "\n"; \
			++g_failed; \
		} \
	} while(0)

class ConstantFunc2D : public IFunction2D, public Reference
{
public:
	Scalar m_val;
	ConstantFunc2D( Scalar v ) : m_val(v) {}
	Scalar Evaluate( const Scalar, const Scalar ) const override { return m_val; }
};

class SinusoidalFunc2D : public IFunction2D, public Reference
{
public:
	Scalar Evaluate( const Scalar u, const Scalar v ) const override
	{
		return sin( u * TWO_PI ) * sin( v * PI );
	}
};

// Test 2: Uniform radial displacement on sphere (closed form)
// Base sphere radius R=2.0 -> H_base = 1/2.0 = 0.5.
// Displacement delta = 0.5 -> displaced sphere radius 2.5 -> H_disp = 1/2.5 = 0.4.
static void TestUniformDisplacedSphereClosedForm()
{
	std::cout << "Test 2: Uniformly displaced sphere matches closed-form curvatures...\n";

	const Scalar R = 2.0;
	const Scalar delta = 0.5;
	EllipsoidGeometry* base = new EllipsoidGeometry( Vector3( R, R, R ) );
	ConstantFunc2D* func = new ConstantFunc2D( 1.0 );

	DisplacedGeometry* disp = new DisplacedGeometry(
		base,
		32,
		func,
		delta,
		false,
		false,
		true
	);

	const Point2 testPoints[] = {
		Point2( 0.2, 0.3 ),
		Point2( 0.35, 0.65 ),
		Point2( 0.72, 0.24 ),
		Point2( 0.81, 0.77 )
	};

	for( size_t i = 0; i < 4; ++i ) {
		const Point2& uv = testPoints[i];
		Point3 P;
		Vector3 N, dpdu, dpdv, dndu, dndv;
		Scalar H = 0.0;

		// smoothing = 1.0 (base surface)
		bool ok = disp->ComputeAnalyticalDerivatives( uv, 1.0, P, N, dpdu, dpdv, dndu, dndv );
		CHECK( ok, "smoothing=1 ComputeAnalyticalDerivatives succeeded" );
		if( ok ) {
			bool curvOk = SurfaceCurvature::MeanCurvatureFromDerivatives( dpdu, dpdv, dndu, dndv, H );
			CHECK( curvOk, "smoothing=1 MeanCurvatureFromDerivatives succeeded" );
			const Scalar err = std::fabs( H - (1.0 / R) );
			CHECK( err < 1e-5, "smoothing=1 curvature matches base sphere closed form (0.5)" );
		}

		// smoothing = 0.0 (displaced surface)
		ok = disp->ComputeAnalyticalDerivatives( uv, 0.0, P, N, dpdu, dpdv, dndu, dndv );
		CHECK( ok, "smoothing=0 ComputeAnalyticalDerivatives succeeded" );
		if( ok ) {
			bool curvOk = SurfaceCurvature::MeanCurvatureFromDerivatives( dpdu, dpdv, dndu, dndv, H );
			CHECK( curvOk, "smoothing=0 MeanCurvatureFromDerivatives succeeded" );
			const Scalar expectedH = 1.0 / (R + delta);
			const Scalar err = std::fabs( H - expectedH );
			CHECK( err < 1e-5, "smoothing=0 curvature matches displaced sphere closed form (0.4)" );
		}

		// Intermediate smoothing s=0.5 -> effScale = delta * 0.5 = 0.25 -> R_eff = 2.25 -> H = 1/2.25
		ok = disp->ComputeAnalyticalDerivatives( uv, 0.5, P, N, dpdu, dpdv, dndu, dndv );
		if( ok ) {
			bool curvOk = SurfaceCurvature::MeanCurvatureFromDerivatives( dpdu, dpdv, dndu, dndv, H );
			CHECK( curvOk, "smoothing=0.5 MeanCurvatureFromDerivatives succeeded" );
			const Scalar expectedH = 1.0 / (R + delta * 0.5);
			const Scalar err = std::fabs( H - expectedH );
			CHECK( err < 1e-5, "smoothing=0.5 curvature matches intermediate sphere closed form" );
		}
	}

	safe_release( disp );
	safe_release( func );
	safe_release( base );
}

// Test 3: Non-uniform sinusoidal displacement vs Finite-Difference Oracle
static void TestNonUniformDisplacementOracle()
{
	std::cout << "Test 3: Non-uniform displacement vs finite-difference oracle...\n";

	const Scalar R = 1.0;
	const Scalar dispScale = 0.08;
	EllipsoidGeometry* base = new EllipsoidGeometry( Vector3( R, R, R ) );
	SinusoidalFunc2D* func = new SinusoidalFunc2D();

	DisplacedGeometry* disp = new DisplacedGeometry(
		base,
		32,
		func,
		dispScale,
		false,
		false,
		false // no seam fold for smooth differentiation
	);

	// Evaluate displaced surface position analytically:
	auto evalDisplaced = [&]( const Point2& uv ) -> Point3 {
		Point3 Pb;
		Vector3 Nb, dua, dva, dnua, dnva;
		base->ComputeAnalyticalDerivatives( uv, 0.0, Pb, Nb, dua, dva, dnua, dnva );
		const Scalar f = func->Evaluate( uv.x, uv.y );
		return Point3Ops::mkPoint3( Pb, Nb * (dispScale * f) );
	};

	// Finite-difference oracle for (dpdu, dpdv, dndu, dndv)
	auto evalOracleCurvature = [&]( const Point2& uv ) -> Scalar {
		const Scalar eps = 1e-4;
		const Point3 Pu_plus  = evalDisplaced( Point2( uv.x + eps, uv.y ) );
		const Point3 Pu_minus = evalDisplaced( Point2( uv.x - eps, uv.y ) );
		const Point3 Pv_plus  = evalDisplaced( Point2( uv.x, uv.y + eps ) );
		const Point3 Pv_minus = evalDisplaced( Point2( uv.x, uv.y - eps ) );

		const Vector3 dpdu = Vector3( Pu_plus.x - Pu_minus.x, Pu_plus.y - Pu_minus.y, Pu_plus.z - Pu_minus.z ) * (1.0 / (2.0 * eps));
		const Vector3 dpdv = Vector3( Pv_plus.x - Pv_minus.x, Pv_plus.y - Pv_minus.y, Pv_plus.z - Pv_minus.z ) * (1.0 / (2.0 * eps));

		auto evalNormal = [&]( const Point2& p ) -> Vector3 {
			const Point3 pup = evalDisplaced( Point2( p.x + eps, p.y ) );
			const Point3 pum = evalDisplaced( Point2( p.x - eps, p.y ) );
			const Point3 pvp = evalDisplaced( Point2( p.x, p.y + eps ) );
			const Point3 pvm = evalDisplaced( Point2( p.x, p.y - eps ) );
			Vector3 tu = Vector3( pup.x - pum.x, pup.y - pum.y, pup.z - pum.z ) * (1.0 / (2.0 * eps));
			Vector3 tv = Vector3( pvp.x - pvm.x, pvp.y - pvm.y, pvp.z - pvm.z ) * (1.0 / (2.0 * eps));
			Vector3 n = Vector3Ops::Normalize( Vector3Ops::Cross( tu, tv ) );
			// Orient outward (dot with position > 0)
			Point3 pos = evalDisplaced( p );
			if( Vector3Ops::Dot( n, Vector3( pos.x, pos.y, pos.z ) ) < 0 ) {
				n = n * -1.0;
			}
			return n;
		};

		const Vector3 Nu_plus  = evalNormal( Point2( uv.x + eps, uv.y ) );
		const Vector3 Nu_minus = evalNormal( Point2( uv.x - eps, uv.y ) );
		const Vector3 Nv_plus  = evalNormal( Point2( uv.x, uv.y + eps ) );
		const Vector3 Nv_minus = evalNormal( Point2( uv.x, uv.y - eps ) );

		const Vector3 dndu = (Nu_plus - Nu_minus) * (1.0 / (2.0 * eps));
		const Vector3 dndv = (Nv_plus - Nv_minus) * (1.0 / (2.0 * eps));

		Scalar Horacle = 0.0;
		SurfaceCurvature::MeanCurvatureFromDerivatives( dpdu, dpdv, dndu, dndv, Horacle );
		return Horacle;
	};

	const Point2 testPoints[] = {
		Point2( 0.22, 0.35 ),
		Point2( 0.65, 0.40 ),
		Point2( 0.30, 0.70 )
	};

	for( size_t i = 0; i < 3; ++i ) {
		const Point2& uv = testPoints[i];
		Point3 P;
		Vector3 N, dpdu, dpdv, dndu, dndv;
		Scalar H_disp = 0.0;
		Scalar H_base = 0.0;

		// smoothing = 1.0 (base)
		disp->ComputeAnalyticalDerivatives( uv, 1.0, P, N, dpdu, dpdv, dndu, dndv );
		SurfaceCurvature::MeanCurvatureFromDerivatives( dpdu, dpdv, dndu, dndv, H_base );
		CHECK( std::fabs( H_base - 1.0 ) < 1e-5, "smoothing=1 gives base sphere curvature (1.0)" );

		// smoothing = 0.0 (displaced)
		disp->ComputeAnalyticalDerivatives( uv, 0.0, P, N, dpdu, dpdv, dndu, dndv );
		SurfaceCurvature::MeanCurvatureFromDerivatives( dpdu, dpdv, dndu, dndv, H_disp );

		const Scalar H_oracle = evalOracleCurvature( uv );
		const Scalar relErr = std::fabs( H_disp - H_oracle ) / std::fabs( H_oracle );
		CHECK( relErr < 0.01, "smoothing=0 matches finite-difference oracle within 1%" );
		CHECK( std::fabs( H_disp - H_base ) > 0.001, "displaced curvature differs from base curvature" );
	}

	safe_release( disp );
	safe_release( func );
	safe_release( base );
}

// Test 4: Ray hit on baked displaced mesh reflects displaced curvature
static void TestRayHitReflectsDisplacedCurvature()
{
	std::cout << "Test 4: Ray hit on baked mesh reflects displaced curvature (smoothing=0)...\n";

	const Scalar R = 2.0;
	const Scalar delta = 0.5;
	EllipsoidGeometry* base = new EllipsoidGeometry( Vector3( R, R, R ) );
	ConstantFunc2D* func = new ConstantFunc2D( 1.0 );

	DisplacedGeometry* disp = new DisplacedGeometry(
		base,
		64, // fine tessellation
		func,
		delta,
		false,
		false,
		true
	);

	disp->Realize();

	Object* obj = new Object( disp );

	// Cast ray toward displaced sphere along +Z axis hit at (0, 0, 2.5)
	Ray ray( Point3( 0, 0, 5.0 ), Vector3( 0, 0, -1.0 ) );
	RayIntersection ri( ray, nullRasterizerState );

	obj->IntersectRay( ri, INFINITY, true, false, false );
	CHECK( ri.geometric.bHit, "Ray hits displaced mesh" );

	if( ri.geometric.bHit ) {
		// Hit position should be at z ≈ 2.5 (displaced radius)
		CHECK( std::fabs( ri.geometric.ptIntersection.z - 2.5 ) < 0.05, "Hit position is on displaced surface (z ≈ 2.5)" );
		CHECK( ri.geometric.derivatives.valid, "Hit derivatives are valid" );

		Scalar H = 0.0;
		bool curvOk = SurfaceCurvature::MeanCurvatureFromDerivatives(
			ri.geometric.derivatives.dpdu,
			ri.geometric.derivatives.dpdv,
			ri.geometric.derivatives.dndu,
			ri.geometric.derivatives.dndv,
			H
		);
		CHECK( curvOk, "MeanCurvatureFromDerivatives succeeded on ray hit" );
		// Displaced curvature should be ~ 1/2.5 = 0.4, NOT base curvature 1/2.0 = 0.5
		const Scalar expectedH = 1.0 / (R + delta);
		const Scalar baseH = 1.0 / R;
		CHECK( std::fabs( H - expectedH ) < 0.05, "Ray hit curvature reflects displaced surface (0.4), not base (0.5)" );
		CHECK( std::fabs( H - baseH ) > 0.04, "Ray hit curvature significantly differs from base sphere curvature" );
	}

	safe_release( obj );
	safe_release( disp );
	safe_release( func );
	safe_release( base );
}

// Test 5: Base geometry accessor
static void TestBaseGeometryAccessor()
{
	std::cout << "Test 5: Base geometry accessor GetBaseGeometry()...\n";

	EllipsoidGeometry* base = new EllipsoidGeometry( Vector3( 2.0, 2.0, 2.0 ) );
	ConstantFunc2D* func = new ConstantFunc2D( 1.0 );

	DisplacedGeometry* disp = new DisplacedGeometry(
		base,
		16,
		func,
		0.2,
		false,
		false,
		true
	);

	CHECK( disp->GetBaseGeometry() == base, "GetBaseGeometry() returns base geometry pointer" );

	// Query base directly via GetBaseGeometry
	Point3 P;
	Vector3 N, dpdu, dpdv, dndu, dndv;
	const bool ok = disp->GetBaseGeometry()->ComputeAnalyticalDerivatives(
		Point2( 0.25, 0.5 ), 0.0, P, N, dpdu, dpdv, dndu, dndv );
	CHECK( ok, "base ComputeAnalyticalDerivatives via GetBaseGeometry succeeded" );
	if( ok ) {
		Scalar H = 0.0;
		SurfaceCurvature::MeanCurvatureFromDerivatives( dpdu, dpdv, dndu, dndv, H );
		CHECK( std::fabs( H - 0.5 ) < 1e-5, "base curvature via GetBaseGeometry matches base sphere closed form (0.5)" );
	}

	safe_release( disp );
	safe_release( func );
	safe_release( base );
}

int Run()
{
	std::cout << "=== GeometryCurvatureConventionTest (DL-13) ===\n";

	TestUniformDisplacedSphereClosedForm();
	TestNonUniformDisplacementOracle();
	TestRayHitReflectsDisplacedCurvature();
	TestBaseGeometryAccessor();

	std::cout << "\nResults: " << g_passed << " passed, " << g_failed << " failed.\n";
	return g_failed == 0 ? 0 : 1;
}

#undef CHECK
} // namespace Suite_GeometryCurvatureConventionTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SurfaceCurvatureTest") == 0) {
		++ran;
		std::printf("\n--- [SurfaceCurvatureTest] ---\n");
		const int rc = Suite_SurfaceCurvatureTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SurfaceCurvatureTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "CSGCurvatureConventionTest") == 0) {
		++ran;
		std::printf("\n--- [CSGCurvatureConventionTest] ---\n");
		const int rc = Suite_CSGCurvatureConventionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite CSGCurvatureConventionTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "GeometryCurvatureConventionTest") == 0) {
		++ran;
		std::printf("\n--- [GeometryCurvatureConventionTest] ---\n");
		const int rc = Suite_GeometryCurvatureConventionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite GeometryCurvatureConventionTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SurfaceCurvatureSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
