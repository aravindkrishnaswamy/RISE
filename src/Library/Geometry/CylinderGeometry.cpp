//////////////////////////////////////////////////////////////////////
//
//  CylinderGeometry.cpp - Implementation of the cylinder class
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: August 20, 2001
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "../Utilities/Transformable.h"
#include "CylinderGeometry.h"
#include "GeometryUtilities.h"
#include "../Intersection/RayPrimitiveIntersections.h"
#include "../Utilities/GeometricUtilities.h"
#include "../Interfaces/ILog.h"
#include "../Animation/KeyframableHelper.h"
#include "../Utilities/SurfaceCurvature.h"

using namespace RISE;
using namespace RISE::Implementation;

CylinderGeometry::CylinderGeometry( const int chAxis, const Scalar dRadius, const Scalar dHeight, const bool capped ) :
  m_chAxis( chAxis ),
  m_dRadius( dRadius ),
  m_dHeight( dHeight ),
  m_bCapped( capped )
{
	RegenerateData();
}

CylinderGeometry::~CylinderGeometry( )
{
}

bool CylinderGeometry::TessellateToMesh(
	IndexTriangleListType& tris,
	VerticesListType&      vertices,
	NormalsListType&       normals,
	TexCoordsListType&     coords,
	const unsigned int     detail ) const
{
	if( detail < 3 ) {
		return false;
	}

	const unsigned int nU = detail;
	const unsigned int nV = detail;
	const unsigned int baseIdx = static_cast<unsigned int>( vertices.size() );
	const unsigned int rowStride = nU + 1;

	const Scalar height = m_dAxisMax - m_dAxisMin;

	for( unsigned int j = 0; j <= nV; j++ ) {
		const Scalar v     = Scalar(j) / Scalar(nV);
		const Scalar axial = m_dAxisMin + v * height;

		for( unsigned int i = 0; i <= nU; i++ ) {
			const Scalar u        = Scalar(i) / Scalar(nU);
			const Scalar theta    = u * TWO_PI;
			const Scalar cosTheta = cos(theta);
			const Scalar sinTheta = sin(theta);

			Point3  pos;
			Vector3 nrm;
			switch( m_chAxis ) {
				case 'x':
					pos = Point3( axial,             m_dRadius * cosTheta, m_dRadius * sinTheta );
					nrm = Vector3( 0.0,              cosTheta,             sinTheta );
					break;
				case 'y':
					pos = Point3( m_dRadius * cosTheta, axial,             m_dRadius * sinTheta );
					nrm = Vector3( cosTheta,            0.0,               sinTheta );
					break;
				case 'z':
				default:
					pos = Point3( m_dRadius * cosTheta, m_dRadius * sinTheta, axial );
					nrm = Vector3( cosTheta,            sinTheta,             0.0 );
					break;
			}

			vertices.push_back( pos );
			normals.push_back( nrm );
			coords.push_back( Point2( u, v ) );
		}
	}

	for( unsigned int j = 0; j < nV; j++ ) {
		for( unsigned int i = 0; i < nU; i++ ) {
			const unsigned int a = baseIdx + j     * rowStride + i;
			const unsigned int b = baseIdx + j     * rowStride + (i + 1);
			const unsigned int c = baseIdx + (j+1) * rowStride + i;
			const unsigned int d = baseIdx + (j+1) * rowStride + (i + 1);

			tris.push_back( MakeIndexedTriangleSameIdx( a, c, b ) );
			tris.push_back( MakeIndexedTriangleSameIdx( b, c, d ) );
		}
	}

	if( m_bCapped ) {
		// Append a triangle fan for each end cap.  Fresh vertices carry the
		// axis-aligned cap normal and the planar disk UV matching
		// FillSurfaceNormalUV, so the tessellation is a closed solid consistent
		// with the analytic intersection.
		const Scalar caps[2]    = { m_dAxisMin, m_dAxisMax };
		const Scalar capSgn[2]  = { -1.0,       1.0        };

		// Handedness of the (ra, rb) radial parametrisation w.r.t. +axis:
		//   x: (ra,rb)=(y,z), cross(+y,+z)=+x  -> +1
		//   y: (ra,rb)=(x,z), cross(+x,+z)=-y  -> -1  (left-handed)
		//   z: (ra,rb)=(x,y), cross(+x,+y)=+z  -> +1
		// A CCW-in-(ra,rb) fan therefore yields a face normal along hf*axis.
		const Scalar hf = ( m_chAxis == 'y' ) ? -1.0 : 1.0;

		for( int cap = 0; cap < 2; cap++ ) {
			const Scalar  axial = caps[cap];
			const Scalar  sgn   = capSgn[cap];

			Vector3 nrm;
			Point3  center;
			switch( m_chAxis ) {
				case 'x': nrm = Vector3( sgn, 0.0, 0.0 ); center = Point3( axial, 0.0, 0.0 ); break;
				case 'y': nrm = Vector3( 0.0, sgn, 0.0 ); center = Point3( 0.0, axial, 0.0 ); break;
				case 'z':
				default:  nrm = Vector3( 0.0, 0.0, sgn ); center = Point3( 0.0, 0.0, axial ); break;
			}

			const unsigned int centerIdx = static_cast<unsigned int>( vertices.size() );
			vertices.push_back( center );
			normals.push_back( nrm );
			coords.push_back( Point2( 0.5, 0.5 ) );

			const unsigned int rimBase = static_cast<unsigned int>( vertices.size() );
			for( unsigned int i = 0; i <= nU; i++ ) {
				const Scalar theta = ( Scalar(i) / Scalar(nU) ) * TWO_PI;
				const Scalar ra    = m_dRadius * cos( theta );
				const Scalar rb    = m_dRadius * sin( theta );

				Point3 pos;
				switch( m_chAxis ) {
					case 'x': pos = Point3( axial, ra, rb ); break;
					case 'y': pos = Point3( ra, axial, rb ); break;
					case 'z':
					default:  pos = Point3( ra, rb, axial ); break;
				}

				vertices.push_back( pos );
				normals.push_back( nrm );
				coords.push_back( Point2( 0.5*(cos(theta) + 1.0), 0.5*(sin(theta) + 1.0) ) );
			}

			// Wind so the geometric face normal points outward (= sgn*axis).  A
			// CCW-in-(ra,rb) fan (center, r0, r1) has face normal hf*axis, so use
			// it when sgn*hf > 0 and the reversed winding otherwise.  Per-vertex
			// normals are outward regardless, but keeping the winding consistent
			// makes the winding-derived geometric normal correct too.
			const bool ccw = ( sgn * hf > 0.0 );
			for( unsigned int i = 0; i < nU; i++ ) {
				const unsigned int r0 = rimBase + i;
				const unsigned int r1 = rimBase + i + 1;
				if( ccw ) {
					tris.push_back( MakeIndexedTriangleSameIdx( centerIdx, r0, r1 ) );
				} else {
					tris.push_back( MakeIndexedTriangleSameIdx( centerIdx, r1, r0 ) );
				}
			}
		}
	}

	return true;
}

bool CylinderGeometry::IntersectCappedSolid( const Ray& ray, Scalar& tNear, int& surfNear, Scalar& tFar, int& surfFar ) const
{
	// Decompose the ray into (axial, radialA, radialB) for the cylinder axis.
	// The radial pair is only used for the (rotation-invariant) side quadratic
	// and cap-disk membership, so its internal ordering is immaterial here; the
	// axial component is the one that must lie along the cylinder axis.  The
	// pairing below matches FillSurfaceNormalUV's decomposition so cap UVs are
	// consistent between intersection and area sampling.
	Scalar axO, raO, rbO, axD, raD, rbD;
	switch( m_chAxis )
	{
	case 'x':
		axO = ray.origin.x; raO = ray.origin.y; rbO = ray.origin.z;
		axD = ray.Dir().x;  raD = ray.Dir().y;  rbD = ray.Dir().z;
		break;
	case 'y':
		axO = ray.origin.y; raO = ray.origin.x; rbO = ray.origin.z;
		axD = ray.Dir().y;  raD = ray.Dir().x;  rbD = ray.Dir().z;
		break;
	case 'z':
	default:
		axO = ray.origin.z; raO = ray.origin.x; rbO = ray.origin.y;
		axD = ray.Dir().z;  raD = ray.Dir().x;  rbD = ray.Dir().y;
		break;
	}

	// A finite capped cylinder is convex, so a ray crosses its boundary at most
	// twice.  Gather every valid candidate (up to 2 side + 2 cap) and take the
	// nearest as entry, the farthest as exit — robust to grazing/rim cases.
	Scalar	candT[4];
	int		candS[4];
	int		n = 0;

	// Scale-relative self-intersection floor for every candidate root --
	// same mechanism and same floor as RaySphereIntersection (see its
	// note) and RayBilinearPatchIntersection (debt 21): a ray published
	// from a hit on this cylinder that crosses it has a ~1e-12 self root
	// which the fixed NEARZERO gate let through.  Measured 2026-09-05
	// (docs/CLOTH_FABRIC_DESIGN.md section 15, debt 25 sibling audit): a
	// unit cylinder carrying a full-sphere transmissive weave lit from
	// behind read PT 0.46x (capped) / 0.35x (open tube, side-on) of BDPT.
	const Scalar coordScale = fabs( axO ) + fabs( raO ) + fabs( rbO ) + fabs( m_dRadius );
	const Scalar tMin = NEARZERO * ( Scalar(1) + coordScale );

	// --- Side wall: infinite cylinder of radius m_dRadius about the axis ---
	// Reduced quadratic A t^2 + 2 B t + C = 0 (B is the half coefficient),
	// matching Ray?CylinderIntersection's convention.
	const Scalar A = raD*raD + rbD*rbD;
	if( A > NEARZERO ) {
		const Scalar B = raO*raD + rbO*rbD;
		const Scalar C = raO*raO + rbO*rbO - m_dRadius*m_dRadius;
		const Scalar disc = B*B - A*C;
		if( disc >= 0.0 ) {
			const Scalar sq   = sqrt( disc );
			const Scalar inva = 1.0 / A;
			const Scalar tt[2] = { (-B - sq)*inva, (-B + sq)*inva };
			// Drop the wall root at the origin's own surface by DISTANCE --
			// the t-floor cannot at a grazing exit (QuadricSelfRoot; f = C,
			// |grad f| = 2 |radial offset|).
			const int selfSide = QuadricSelfRoot( C, 2 * sqrt( raO*raO + rbO*rbO ),
				ImplicitSelfHitBand( coordScale ), tt[0], tt[1] );
			for( int i = 0; i < 2; i++ ) {
				const Scalar t = tt[i];
				if( t > tMin && i != selfSide ) {
					const Scalar ax = axO + t*axD;
					if( ax >= m_dAxisMin && ax <= m_dAxisMax ) {
						candT[n] = t; candS[n] = SURF_SIDE; n++;
					}
				}
			}
		}
	}

	// --- End caps: planes axial = axisMin / axisMax, disk of radius m_dRadius ---
	if( fabs(axD) > NEARZERO ) {
		const Scalar invAxD   = 1.0 / axD;
		const Scalar planes[2] = { m_dAxisMin, m_dAxisMax };
		const int    surfs[2]  = { SURF_CAPMIN, SURF_CAPMAX };
		const Scalar r2        = m_dRadius*m_dRadius;
		// A cap is a plane: an origin published from it sits within the
		// box's plane-distance band of it (BoxGeometry::DropSelfHitRoot).
		const Scalar capBand = ImplicitSelfHitBand( fabs( axO ) );
		for( int i = 0; i < 2; i++ ) {
			const Scalar t = (planes[i] - axO)*invAxD;
			if( t > tMin && fabs( axO - planes[i] ) > capBand ) {
				const Scalar ra = raO + t*raD;
				const Scalar rb = rbO + t*rbD;
				if( ra*ra + rb*rb <= r2 ) {
					candT[n] = t; candS[n] = surfs[i]; n++;
				}
			}
		}
	}

	if( n == 0 ) {
		return false;
	}

	// Nearest candidate is always the entry (or, when the origin is inside, the
	// single exit crossing).
	int iMin = 0;
	for( int i = 1; i < n; i++ ) {
		if( candT[i] < candT[iMin] ) iMin = i;
	}
	tNear = candT[iMin]; surfNear = candS[iMin];

	// Distinguish "origin inside the solid" (one crossing ahead => leave the exit
	// range at 0, matching the open-tube convention) from "origin outside"
	// (entry + exit).  Use an explicit inside test rather than counting distinct
	// candidates: when the exit lands exactly on the rim, the side wall and a cap
	// disk BOTH list that single point at all-but-identical t, and a
	// count-distinct test would wrongly report a phantom entry+exit segment of
	// FP-rounding width.
	const bool originInside =
		( raO*raO + rbO*rbO <= m_dRadius*m_dRadius ) &&
		( axO >= m_dAxisMin && axO <= m_dAxisMax );

	if( originInside ) {
		tFar = 0.0; surfFar = surfNear;
	} else {
		int iMax = 0;
		for( int i = 1; i < n; i++ ) {
			if( candT[i] > candT[iMax] ) iMax = i;
		}
		if( iMax != iMin ) {
			tFar = candT[iMax]; surfFar = candS[iMax];
		} else {
			// A single distinct crossing from outside (a grazing/tangent touch):
			// no meaningful exit — leave the exit range at 0 (open-tube convention).
			tFar = 0.0; surfFar = surfNear;
		}
	}
	return true;
}

void CylinderGeometry::FillSurfaceNormalUV( const Point3& pt, int surf, Vector3& normal, Point2* coord ) const
{
	if( surf == SURF_SIDE ) {
		GeometricUtilities::CylinderNormal( pt, m_chAxis, normal );
		if( coord ) {
			GeometricUtilities::CylinderTextureCoord( pt, m_chAxis, m_dOVRadius, m_dAxisMin, m_dAxisMax, *coord );
		}
		return;
	}

	// End cap: outward axis-aligned normal; a planar disk UV in [0,1]^2 keyed off
	// the two radial coordinates (u,v) = ( (ra/r+1)/2, (rb/r+1)/2 ).  This is the
	// same mapping TessellateToMesh stamps on the cap fan, so the two agree.
	const Scalar sgn = (surf == SURF_CAPMAX) ? 1.0 : -1.0;
	Scalar ra = 0.0, rb = 0.0;
	switch( m_chAxis )
	{
	case 'x': normal = Vector3( sgn, 0.0, 0.0 ); ra = pt.y; rb = pt.z; break;
	case 'y': normal = Vector3( 0.0, sgn, 0.0 ); ra = pt.x; rb = pt.z; break;
	case 'z':
	default:  normal = Vector3( 0.0, 0.0, sgn ); ra = pt.x; rb = pt.y; break;
	}

	if( coord ) {
		*coord = Point2( 0.5*(ra*m_dOVRadius + 1.0), 0.5*(rb*m_dOVRadius + 1.0) );
	}
}

void CylinderGeometry::IntersectRay( RayIntersectionGeometric& ri, const bool bHitFrontFaces, const bool bHitBackFaces, const bool bComputeExitInfo ) const
{
	if( m_bCapped )
	{
		Scalar	tNear = 0.0, tFar = 0.0;
		int		surfNear = SURF_SIDE, surfFar = SURF_SIDE;
		if( IntersectCappedSolid( ri.ray, tNear, surfNear, tFar, surfFar ) )
		{
			// Honour the front/back-face filter like Sphere / Box / SDF (the
			// IGeometry contract): the capped cylinder is CONVEX, so a from-outside
			// ray has an entry (FRONT: outward normal opposes the ray) then an exit
			// (BACK); a from-inside ray has only the exit ahead.  Report the NEAREST
			// crossing whose facing the caller asked for -- stepping past a
			// disallowed nearer crossing to the farther one -- so a front-only ray
			// started inside doesn't report the back exit and (false,false) misses.
			const Vector3& dir = ri.ray.Dir();
			const bool   hasFar = ( tFar > tNear );

			Vector3 nNear; FillSurfaceNormalUV( ri.ray.PointAtLength( tNear ), surfNear, nNear, 0 );
			const bool frontNear = ( nNear.x*dir.x + nNear.y*dir.y + nNear.z*dir.z ) < 0.0;

			bool   got     = ( frontNear && bHitFrontFaces ) || ( !frontNear && bHitBackFaces );
			Scalar tHit    = tNear;  int surfHit   = surfNear;
			Scalar tOther  = tFar;   int surfOther = surfFar;   // the remaining crossing = exit info

			if( !got && hasFar )
			{
				Vector3 nFar; FillSurfaceNormalUV( ri.ray.PointAtLength( tFar ), surfFar, nFar, 0 );
				const bool frontFar = ( nFar.x*dir.x + nFar.y*dir.y + nFar.z*dir.z ) < 0.0;
				if( ( frontFar && bHitFrontFaces ) || ( !frontFar && bHitBackFaces ) ) {
					tHit = tFar; surfHit = surfFar; tOther = 0.0; surfOther = surfFar;  // nothing beyond the exit
					got  = true;
				}
			}

			if( got )
			{
				ri.bHit   = true;
				ri.range  = tHit;
				ri.range2 = ( tOther > tHit ) ? tOther : 0.0;   // 0 = no exit beyond (open-tube sentinel)

				ri.ptIntersection = ri.ray.PointAtLength( ri.range );
				FillSurfaceNormalUV( ri.ptIntersection, surfHit, ri.vNormal, &ri.ptCoord );
				ri.vGeomNormal = ri.vNormal;	// analytical surface: shading == geometric

				if( bComputeExitInfo ) {
					ri.ptExit = ri.ray.PointAtLength( ri.range2 );
					FillSurfaceNormalUV( ri.ptExit, ( ri.range2 > 0.0 ) ? surfOther : surfHit, ri.vNormal2, 0 );
					ri.vGeomNormal2 = ri.vNormal2;	// analytical: shading == geometric
				}

				// PHASE-1 GEOMETRY-DERIVED SHADING SIGNALS
				// (docs/GEOMETRY_SHADING_SIGNALS_DESIGN.md 5.4) -- see the
				// identical block in SphereGeometry::IntersectRay for the full
				// rationale.  ComputeSurfaceDerivatives handles BOTH surfaces of
				// a capped cylinder: it identifies an end cap by an axis-aligned
				// normal and returns dndu = dndv = 0 there, so a cap correctly
				// reads as flat (H = 0) while the side wall reports its genuine
				// 1/(2r).  No cap special-case is needed here.
				{
					const SurfaceDerivatives sd = ComputeSurfaceDerivatives( ri.ptIntersection, ri.vNormal );
					if( sd.valid ) {
						ri.derivatives.dpdu = sd.dpdu;
						ri.derivatives.dpdv = sd.dpdv;
						ri.derivatives.dndu = sd.dndu;
						ri.derivatives.dndv = sd.dndv;
						ri.derivatives.valid = true;
						// The texcoord chart map travels with the derivatives: the
						// footprint solve needs to know how this primitive's own (u, v)
						// parameters relate to the (s, t) stamped into ptCoord above.
						// Without it SolveFootprintUV publishes radians where the
						// texture sampler expects [0, 1] -- see the chart-map comment on
						// SurfaceDerivativesInfo.
						ri.derivatives.dsdu = sd.dsdu;
						ri.derivatives.dsdv = sd.dsdv;
						ri.derivatives.dtdu = sd.dtdu;
						ri.derivatives.dtdv = sd.dtdv;
						ri.derivatives.texChartValid = sd.texChartValid;
						if( SurfaceCurvatureDemand::Any() ) {
							ri.derivatives.scaleHint = SurfaceCurvature::ScaleHintFromBoundingBox( GenerateBoundingBox() );
						}
						// docs/CLOTH_FABRIC_DESIGN.md 9.1: this dpdu is a
						// genuine surface parameterization with no
						// discontinuous fallback branch (unlike the mesh
						// sites, and true on caps too -- the cap's dpdu is
						// still the primitive's own closed-form tangent),
						// so hand it to the shading ONB unconditionally on
						// sd.valid.
						ri.bShadingTangentFromGeometry = true;
						ri.vShadingTangent             = sd.dpdu;	// object space
						ri.bHasShadingTangent          = true;
					}
				}
			}
			else
			{
				ri.bHit   = false;
				ri.range  = RISE_INFINITY;
				ri.range2 = RISE_INFINITY;
			}
		}
		else
		{
			ri.bHit   = false;
			ri.range  = RISE_INFINITY;
			ri.range2 = RISE_INFINITY;
		}
		return;
	}

	// --- Open-tube path (m_bCapped == false): side wall only, unchanged ---

	/* IMPLEMENT THIS OPTO!
	// If the point is inside the sphere and we are to ONLY hit the front faces, then
	// we cannot possible hit a front face, so beat it!
	bool RayBeginsInCylinder = IsPointInsideCylinder( ri.ray.origin, m_dRadius, m_ptCenter );
	if( bHitFrontFaces && !bHitBackFaces && RayBeginsInCylinder )
		return;

	// Accordingly, if we are outside the sphere but we are not supposed to hit front faces and 
	// only back faces, then we can't hit anything!
	if( !bHitFrontFaces && bHitBackFaces && !RayBeginsInCylinder )
		return;
	*/

	HIT	h;
	bool bHitFarSide = false;
	switch( m_chAxis )
	{
	case 'x':
	default:
		RayXCylinderIntersection( ri.ray, h, m_dAxisMin, m_dAxisMax, 0, 0, m_dRadius, bHitFarSide );
		break;
	case 'y':
		RayYCylinderIntersection( ri.ray, h, m_dAxisMin, m_dAxisMax, 0, 0, m_dRadius, bHitFarSide );
		break;
	case 'z':
		RayZCylinderIntersection( ri.ray, h, m_dAxisMin, m_dAxisMax, 0, 0, m_dRadius, bHitFarSide );
		break;
	}

	// Honour the front/back-face filter (IGeometry contract), consistent with the
	// capped path above and with Sphere/Box/SDF.  The side-wall helper reports a
	// FRONT face from OUTSIDE (bHitFarSide==false, the near wall) or the BACK exit
	// from INSIDE (bHitFarSide==true); a from-outside ray also has a far BACK
	// crossing at h.dRange2 (0 when from inside).  Report the nearest crossing
	// whose facing the caller asked for.
	if( h.bHit )
	{
		const bool frontNear = !bHitFarSide;
		bool   got  = ( frontNear && bHitFrontFaces ) || ( !frontNear && bHitBackFaces );
		Scalar tHit = h.dRange, tExit = h.dRange2;   // dRange2>0 only from outside (its far BACK exit)
		if( !got && h.dRange2 > 0.0 && bHitBackFaces ) {   // step past the front near wall to the back exit
			tHit = h.dRange2; tExit = 0.0; got = true;
		}
		if( got ) {
			ri.bHit   = true;
			ri.range  = tHit;
			ri.range2 = ( tExit > tHit ) ? tExit : 0.0;
		} else {
			ri.bHit   = false;
			ri.range  = RISE_INFINITY;
			ri.range2 = RISE_INFINITY;
		}
	}
	else
	{
		ri.bHit   = false;
		ri.range  = h.dRange;    // RISE_INFINITY sentinel from the helper
		ri.range2 = h.dRange2;
	}

	// Now compute the normal and texture mapping co-ordinates.
	//
	// Normal convention: ALWAYS outward (away from the cylinder axis),
	// matching SphereGeometry / EllipsoidGeometry / other analytic
	// primitives.  Earlier revisions flipped the normal to face the
	// ray (i.e. inward at back-face hits) but that breaks
	// `DielectricSPF::GenerateScatteredRay`'s post-refraction
	// direction check at lines 141-145 (DielectricSPF.cpp), which
	// assumes the standard "vNormal points out of the medium" path-
	// tracer convention.  With the inward-pointing normal at a
	// back-face exit, the refracted-ray sign test rejects every
	// valid exit, leaving only Fresnel reflection and rendering the
	// cylinder dielectric as solid black after a few bounces.
	// `Optics::CalculateRefractedRay` / `CalculateDielectricReflectance`
	// are sign-symmetric (they flip the normal internally if it
	// faces the ray), so leaving the normal outward at back-face
	// hits is consistent across both code paths.
	if( ri.bHit )
	{
		ri.ptIntersection = ri.ray.PointAtLength( ri.range );
		GeometricUtilities::CylinderNormal( ri.ptIntersection, m_chAxis, ri.vNormal );
		ri.vGeomNormal = ri.vNormal;	// analytical surface: shading == geometric

		if( bComputeExitInfo ) {
			ri.ptExit = ri.ray.PointAtLength( ri.range2 );
			GeometricUtilities::CylinderNormal( ri.ptExit, m_chAxis, ri.vNormal2 );
			ri.vGeomNormal2 = ri.vNormal2;	// analytical: shading == geometric
		}

		// Calculate UV co-ordinates
		GeometricUtilities::CylinderTextureCoord( ri.ptIntersection, m_chAxis, m_dOVRadius, m_dAxisMin, m_dAxisMax, ri.ptCoord );

		// PHASE-1 GEOMETRY-DERIVED SHADING SIGNALS -- see the capped-path
		// block above (and SphereGeometry::IntersectRay) for the rationale.
		// Open-tube path: every hit is on the side wall, so the derivatives
		// are unconditionally the curved ones.
		{
			const SurfaceDerivatives sd = ComputeSurfaceDerivatives( ri.ptIntersection, ri.vNormal );
			if( sd.valid ) {
				ri.derivatives.dpdu = sd.dpdu;
				ri.derivatives.dpdv = sd.dpdv;
				ri.derivatives.dndu = sd.dndu;
				ri.derivatives.dndv = sd.dndv;
				ri.derivatives.valid = true;
				// The texcoord chart map travels with the derivatives: the
				// footprint solve needs to know how this primitive's own (u, v)
				// parameters relate to the (s, t) stamped into ptCoord above.
				// Without it SolveFootprintUV publishes radians where the
				// texture sampler expects [0, 1] -- see the chart-map comment on
				// SurfaceDerivativesInfo.
				ri.derivatives.dsdu = sd.dsdu;
				ri.derivatives.dsdv = sd.dsdv;
				ri.derivatives.dtdu = sd.dtdu;
				ri.derivatives.dtdv = sd.dtdv;
				ri.derivatives.texChartValid = sd.texChartValid;
				if( SurfaceCurvatureDemand::Any() ) {
					ri.derivatives.scaleHint = SurfaceCurvature::ScaleHintFromBoundingBox( GenerateBoundingBox() );
				}
				// docs/CLOTH_FABRIC_DESIGN.md 9.1: this dpdu is a genuine
				// surface parameterization with no discontinuous fallback
				// branch (unlike the mesh sites), so hand it to the shading
				// ONB unconditionally on sd.valid.
				ri.bShadingTangentFromGeometry = true;
				ri.vShadingTangent             = sd.dpdu;	// object space
				ri.bHasShadingTangent          = true;
			}
		}
	}
}

bool CylinderGeometry::IntersectRay_IntersectionOnly( const Ray& ray, const Scalar dHowFar, const bool bHitFrontFaces, const bool bHitBackFaces ) const
{
	if( m_bCapped )
	{
		Scalar	tNear = 0.0, tFar = 0.0;
		int		surfNear = SURF_SIDE, surfFar = SURF_SIDE;
		if( IntersectCappedSolid( ray, tNear, surfNear, tFar, surfFar ) ) {
			// IntersectCappedSolid only returns candidates above its scale-relative self-hit floor.
			// Honour the front/back-face filter (IGeometry contract, and consistent
			// with the detailed IntersectRay above): occlude only if a crossing of
			// the requested facing lies within dHowFar.  Front = outward normal
			// opposes the ray (entry); back = exit.
			const Vector3& dir = ray.Dir();
			Vector3 nNear; FillSurfaceNormalUV( ray.PointAtLength( tNear ), surfNear, nNear, 0 );
			const bool frontNear = ( nNear.x*dir.x + nNear.y*dir.y + nNear.z*dir.z ) < 0.0;
			if( ( ( frontNear && bHitFrontFaces ) || ( !frontNear && bHitBackFaces ) ) && tNear <= dHowFar )
				return true;

			if( tFar > tNear ) {
				Vector3 nFar; FillSurfaceNormalUV( ray.PointAtLength( tFar ), surfFar, nFar, 0 );
				const bool frontFar = ( nFar.x*dir.x + nFar.y*dir.y + nFar.z*dir.z ) < 0.0;
				if( ( ( frontFar && bHitFrontFaces ) || ( !frontFar && bHitBackFaces ) ) && tFar <= dHowFar )
					return true;
			}
			return false;
		}
		return false;
	}

	/* IMPLEMENT THIS OPTO!
	// If the point is inside the sphere and we are to ONLY hit the front faces, then
	// we cannot possible hit a front face, so beat it!
	bool RayBeginsInCylinder = IsPointInsideCylinder( ray.origin, m_dRadius, m_ptCenter );
	if( bHitFrontFaces && !bHitBackFaces && RayBeginsInCylinder )
		return false;

	// Accordingly, if we are outside the sphere but we are not supposed to hit front faces and 
	// only back faces, then we can't hit anything!
	if( !bHitFrontFaces && bHitBackFaces && !RayBeginsInCylinder )
		return false;
		*/

	HIT	h;
	bool bHitFarSide = false;
	switch( m_chAxis )
	{
	case 'x':
		RayXCylinderIntersection( ray, h, m_dAxisMin, m_dAxisMax, 0, 0, m_dRadius, bHitFarSide );
		break;
	case 'y':
		RayYCylinderIntersection( ray, h, m_dAxisMin, m_dAxisMax, 0, 0, m_dRadius, bHitFarSide );
		break;
	case 'z':
		RayZCylinderIntersection( ray, h, m_dAxisMin, m_dAxisMax, 0, 0, m_dRadius, bHitFarSide );
		break;
	}

	if( !h.bHit ) {
		return false;
	}

	// Honour the front/back-face filter (IGeometry contract), consistent with the
	// capped path.  The reported near crossing is a FRONT face from outside
	// (bHitFarSide==false) or the BACK exit from inside (bHitFarSide==true); a
	// from-outside ray also has a far BACK crossing at h.dRange2 (0 from inside).
	// Occlude only if a requested-facing crossing lies within (NEARZERO, dHowFar].
	const bool frontNear = !bHitFarSide;
	if( ( ( frontNear && bHitFrontFaces ) || ( !frontNear && bHitBackFaces ) )
	    && h.dRange > NEARZERO && h.dRange <= dHowFar )
		return true;
	if( h.dRange2 > 0.0 && bHitBackFaces && h.dRange2 > NEARZERO && h.dRange2 <= dHowFar )   // far BACK exit
		return true;
	return false;
}

void CylinderGeometry::GenerateBoundingSphere( Point3& ptCenter, Scalar& radius ) const
{
	ptCenter = Point3( 0, 0, 0 );
	radius = m_dRadius > m_dHeight ? m_dRadius : m_dHeight;
}

BoundingBox CylinderGeometry::GenerateBoundingBox() const
{
	// Bounding box will depend on the axis of the cylinder
	Point3 ll, ur;
	switch( m_chAxis )
	{
	case 'x':
		ll = Point3( m_dAxisMin, -m_dRadius, -m_dRadius );
		ur = Point3( m_dAxisMax, m_dRadius, m_dRadius );
		break;
	case 'y':
		ll = Point3( -m_dRadius, m_dAxisMin, -m_dRadius );
		ur = Point3( m_dRadius, m_dAxisMax, m_dRadius );
		break;
	case 'z':
		ll = Point3( -m_dRadius, -m_dRadius, m_dAxisMin );
		ur = Point3( m_dRadius, m_dRadius, m_dAxisMax );
		break;
	}

	return BoundingBox( ll, ur );
}

void CylinderGeometry::UniformRandomPoint( Point3* point, Vector3* normal, Point2* coord, const Point3& prand ) const
{
	// For the capped solid, split the sample between the side wall and the two
	// caps in proportion to their areas so the point density stays uniform and
	// consistent with GetArea() (required for correct area-light / MIS weights).
	if( m_bCapped ) {
		const Scalar sideA = 2.0 * PI * m_dRadius * m_dHeight;
		const Scalar capA  = PI * m_dRadius * m_dRadius;			// per cap
		const Scalar total = sideA + 2.0 * capA;
		const Scalar sel   = prand.z * total;

		if( sel >= sideA ) {
			// A cap.  Pick which end, then sample the disk uniformly:
			//   r = R*sqrt(u),  theta = 2*pi*v   (area-uniform on the disk).
			const bool   bMaxCap = ( sel >= sideA + capA );
			const Scalar rr = m_dRadius * sqrt( prand.x );
			const Scalar th = TWO_PI * prand.y;
			const Scalar ra = rr * cos( th );
			const Scalar rb = rr * sin( th );
			const Scalar axial = bMaxCap ? m_dAxisMax : m_dAxisMin;

			Point3 pt;
			switch( m_chAxis )
			{
			case 'x': pt = Point3( axial, ra, rb ); break;
			case 'y': pt = Point3( ra, axial, rb ); break;
			case 'z':
			default:  pt = Point3( ra, rb, axial ); break;
			}

			if( point )  { *point = pt; }
			if( normal ) { FillSurfaceNormalUV( pt, bMaxCap ? SURF_CAPMAX : SURF_CAPMIN, *normal, 0 ); }
			if( coord )  {
				Vector3 tmp;
				FillSurfaceNormalUV( pt, bMaxCap ? SURF_CAPMAX : SURF_CAPMIN, tmp, coord );
			}
			return;
		}
		// else fall through to the side-wall sample below.
	}

	Point3 pt;
	GeometricUtilities::PointOnCylinder( Point2(prand.x,prand.y), m_chAxis, m_dRadius, m_dAxisMin, m_dAxisMax, pt );

	if( point ) {
		*point = pt;
	}

	if( normal ) {
		GeometricUtilities::CylinderNormal( pt, m_chAxis, *normal );
	}

	if( coord ) {
		GeometricUtilities::CylinderTextureCoord( pt, m_chAxis, m_dOVRadius, m_dAxisMin, m_dAxisMax, *coord );
	}
}

SurfaceDerivatives CylinderGeometry::ComputeSurfaceDerivatives( const Point3& objSpacePoint, const Vector3& objSpaceNormal ) const
{
	SurfaceDerivatives sd;

	const Scalar r = m_dRadius;

	// End-cap points (only possible when m_bCapped): the shading frame lies in
	// the cap plane.  A cap is identified by an axis-aligned normal (axial
	// component ~1); the side wall always has a zero axial component.  Build a
	// right-handed frame for the planar disk UV of FillSurfaceNormalUV:
	//   u = (ra/r + 1)/2,  v = (rb/r + 1)/2   =>   dP/du = 2r along +ra, dP/dv = 2r along +rb.
	if( m_bCapped ) {
		Scalar axialN = 0.0;
		switch( m_chAxis ) {
			case 'x': axialN = objSpaceNormal.x; break;
			case 'y': axialN = objSpaceNormal.y; break;
			case 'z':
			default:  axialN = objSpaceNormal.z; break;
		}

		if( fabs(axialN) > 0.5 ) {
			const Scalar twoR = 2.0 * r;
			Vector3 dpdu, dpdv;
			Scalar  ra = 0.0, rb = 0.0;
			switch( m_chAxis ) {
				case 'x':
					dpdu = Vector3( 0.0, twoR, 0.0 ); dpdv = Vector3( 0.0, 0.0, twoR );
					ra = objSpacePoint.y; rb = objSpacePoint.z;
					break;
				case 'y':
					dpdu = Vector3( twoR, 0.0, 0.0 ); dpdv = Vector3( 0.0, 0.0, twoR );
					ra = objSpacePoint.x; rb = objSpacePoint.z;
					break;
				case 'z':
				default:
					dpdu = Vector3( twoR, 0.0, 0.0 ); dpdv = Vector3( 0.0, twoR, 0.0 );
					ra = objSpacePoint.x; rb = objSpacePoint.y;
					break;
			}

			// THE CHART MAP for the cap (docs/GEOMETRY_DERIVATIVES.md "The
			// texcoord chart map").  FillSurfaceNormalUV stamps exactly the
			// (ra, rb) disk coordinate this branch differentiates --
			// s = (ra/r + 1)/2, t = (rb/r + 1)/2 -- so before the handedness
			// swap below the map is the IDENTITY (unlike the side wall and
			// every other analytic primitive, whose charts are normalised
			// angles).  The swap exchanges which of the two the derivative
			// `u` is, and the map has to follow.
			sd.dsdu = 1.0; sd.dsdv = 0.0;
			sd.dtdu = 0.0; sd.dtdv = 1.0;
			sd.texChartValid = true;

			// Orient (dpdu, dpdv, n) right-handed: swap if the frame is left-handed
			// WHICH cap this fires on is NOT "the -axis one" (this comment
			// said that until fix round 2, and so did
			// docs/GEOMETRY_DERIVATIVES.md and TextureFootprintTest).  It is
			// whichever cap's outward normal opposes `dpdu x dpdv`, and the
			// (ra, rb) pairs above are not consistently cyclic:
			//
			//     axis 'x'  (ra, rb) = (y, z)  dpdu x dpdv = +X  -> swaps on -x
			//     axis 'y'  (ra, rb) = (x, z)  dpdu x dpdv = -Y  -> swaps on +y
			//     axis 'z'  (ra, rb) = (x, y)  dpdu x dpdv = +Z  -> swaps on -z
			//
			// 'y' is the odd one out because its pair is (x, z) where the
			// cyclic choice would be (z, x).  Measured by instrumenting this
			// branch and driving all six caps through
			// TextureFootprintTest's chart oracle (fix round 2); the FD
			// oracle's own cap case is the +y cylinder, so the swapped
			// branch IS the one under test.
			if( Vector3Ops::Dot( Vector3Ops::Cross( dpdu, dpdv ), objSpaceNormal ) < 0.0 ) {
				Vector3 tmp = dpdu; dpdu = dpdv; dpdv = tmp;
				sd.dsdu = 0.0; sd.dsdv = 1.0;
				sd.dtdu = 1.0; sd.dtdv = 0.0;
			}

			sd.dpdu = dpdu;
			sd.dpdv = dpdv;
			sd.dndu = Vector3( 0.0, 0.0, 0.0 );
			sd.dndv = Vector3( 0.0, 0.0, 0.0 );
			sd.uv   = Point2( 0.5*(ra*m_dOVRadius + 1.0), 0.5*(rb*m_dOVRadius + 1.0) );
			sd.valid = true;
			return sd;
		}
	}

	// Extract the two radial coordinates and the axial coordinate based on axis orientation
	Scalar radA, radB, axial;
	switch( m_chAxis )
	{
	case 'x':
		radA = objSpacePoint.y;
		radB = objSpacePoint.z;
		axial = objSpacePoint.x;
		break;
	case 'z':
		radA = objSpacePoint.x;
		radB = objSpacePoint.y;
		axial = objSpacePoint.z;
		break;
	case 'y':
	default:
		radA = objSpacePoint.x;
		radB = objSpacePoint.z;
		axial = objSpacePoint.y;
		break;
	}

	const Scalar theta = atan2( radB, radA );
	const Scalar cosT = cos(theta);
	const Scalar sinT = sin(theta);

	// Build derivatives then assign to the correct components based on axis
	// For a Y-axis cylinder:
	//   P(theta,h) = (r*cos(theta), h, r*sin(theta))
	//   dpdu = (-r*sin(theta), 0, r*cos(theta))
	//   dpdv = (0, 1, 0)
	//   N = (cos(theta), 0, sin(theta))
	//   dndu = (-sin(theta), 0, cos(theta))
	//   dndv = (0, 0, 0)
	// For other axes, permute accordingly.

	// Convention: (dpdu, dpdv, n) must be right-handed per
	// docs/GEOMETRY_DERIVATIVES.md.  Swap (theta, axial) ordering so that
	// u = axial (along the cylinder axis) and v = theta (around the axis);
	// then (dpdu × dpdv) · n > 0 at every side point.
	// Convention: (dpdu, dpdv, n) must be right-handed per
	// docs/GEOMETRY_DERIVATIVES.md.  With u = axial and v = theta, the
	// rotation direction of dpdv around the axis depends on axis choice
	// due to the axis permutation (each case's sign worked out below).
	switch( m_chAxis )
	{
	case 'x':
		// P = (h, r*cos(theta), r*sin(theta)).  v rotates CW viewed from +X
		// to make the frame right-handed with the outward normal.
		sd.dpdu = Vector3( 1.0, 0.0, 0.0 );
		sd.dpdv = Vector3( 0.0, r * sinT, -r * cosT );
		sd.dndu = Vector3( 0.0, 0.0, 0.0 );
		sd.dndv = Vector3( 0.0, sinT, -cosT );
		break;
	case 'z':
		// P = (r*cos(theta), r*sin(theta), h).  v rotates CW viewed from +Z.
		sd.dpdu = Vector3( 0.0, 0.0, 1.0 );
		sd.dpdv = Vector3( r * sinT, -r * cosT, 0.0 );
		sd.dndu = Vector3( 0.0, 0.0, 0.0 );
		sd.dndv = Vector3( sinT, -cosT, 0.0 );
		break;
	case 'y':
	default:
		// P = (r*cos(theta), h, r*sin(theta)).  v rotates CCW viewed from +Y.
		sd.dpdu = Vector3( 0.0, 1.0, 0.0 );
		sd.dpdv = Vector3( -r * sinT, 0.0, r * cosT );
		sd.dndu = Vector3( 0.0, 0.0, 0.0 );
		sd.dndv = Vector3( -sinT, 0.0, cosT );
		break;
	}

	sd.uv = Point2( axial, theta );  // matches the u↔axial, v↔theta swap
	sd.valid = true;

	// THE CHART MAP for the side wall (docs/GEOMETRY_DERIVATIVES.md
	// "The texcoord chart map").  GeometricUtilities::CylinderTextureCoord
	// emits, from the SAME (a, b, axial) axis decomposition used above,
	//     s = atan2(b, a) / (2*PI),   t = (axial - axisMin) / height
	// while the right-handedness swap makes the DERIVATIVE parameters
	// (u, v) = (axial, theta).  So the map is transposed -- the axial
	// parameter drives t and the angular one drives s -- and carries
	// the two very different scale factors 1/height and 1/(2*PI) that
	// the un-mapped solve was silently omitting.
	//
	// SIGN: the per-axis right-handedness fix-ups above rotate dpdv the
	// OPPOSITE way from increasing atan2(b, a) on the x- and z-axis
	// cylinders (compare each case's dpdv against the natural
	// d/dtheta (-r sin, r cos) in that case's (a, b) pair); only the
	// y-axis case rotates with it.  Getting this backwards would leave
	// |dudx| right and its sign wrong -- invisible to mip LOD, which
	// squares, and visible to the finite-difference oracle in
	// tests/TextureFootprintTest.cpp.
	const Scalar height = m_dAxisMax - m_dAxisMin;
	if( fabs( height ) > NEARZERO ) {
		const Scalar thetaSign = ( m_chAxis == 'y' ) ? 1.0 : -1.0;
		sd.dsdu = 0.0;
		sd.dsdv = thetaSign / TWO_PI;
		sd.dtdu = 1.0 / height;
		sd.dtdv = 0.0;
		sd.texChartValid = true;
	}

	return sd;
}

Scalar CylinderGeometry::GetArea( ) const
{
	const Scalar side = 2.0 * PI * m_dRadius * m_dHeight;
	if( m_bCapped ) {
		// Two end-cap disks, each of area PI r^2.
		return side + 2.0 * PI * m_dRadius * m_dRadius;
	}
	return side;
}

static const unsigned int RADIUS_ID = 100;
static const unsigned int HEIGHT_ID = 101;

IKeyframeParameter* CylinderGeometry::KeyframeFromParameters( const String& name, const String& value )
{
	IKeyframeParameter* p = 0;

	// Check the name and see if its something we recognize
	if( name == "pta" ) {
		p = new Parameter<Scalar>( atof(value.c_str()), RADIUS_ID );
	} else if( name == "ptb" ) {
		p = new Parameter<Scalar>( atof(value.c_str()), HEIGHT_ID );
	} else {
		return 0;
	}

	GlobalLog()->PrintNew( p, __FILE__, __LINE__, "keyframe parameter" );
	return p;
}

void CylinderGeometry::SetIntermediateValue( const IKeyframeParameter& val )
{
	Transformable::PreparedExternalMutationScope preparedMutation; if( !preparedMutation.IsValid() ) return;
	switch( val.getID() )
	{
	case RADIUS_ID:
		{
			m_dRadius = *(Scalar*)val.getValue();
			BumpShapeRevision();
		}
		break;
	case HEIGHT_ID:
		{
			m_dHeight = *(Scalar*)val.getValue();
			BumpShapeRevision();
		}
		break;
	}
}

void CylinderGeometry::RegenerateData( )
{
	Transformable::PreparedExternalMutationScope preparedMutation; if( !preparedMutation.IsValid() ) return;
	m_dAxisMin = -m_dHeight/2;
	m_dAxisMax = m_dHeight/2;

	if( m_dRadius > 0 ) {
		m_dOVRadius = 1.0 / m_dRadius;
	} else {
		GlobalLog()->PrintSourceError( "CylinderGeometry:: m_dRadius is <= 0", __FILE__, __LINE__ );
	}
	BumpShapeRevision();
}


//! IGeometry::DistanceToSurface -- EXACT for BOTH of this class's forms.
//!
//! `m_bCapped` picks between two genuinely different SURFACES, and they get
//! two different closed forms rather than one with a fudge:
//!
//!   * CAPPED (a closed solid: side wall plus two cap disks).  In the
//!     (radial, axial) half-plane the solid is a rectangle, so the standard
//!     exact 2D box field in those coordinates is the exact 3D signed
//!     distance, inside as well as outside -- but what is REPORTED is that
//!     field CLAMPED AT ZERO, so a point inside the solid answers 0
//!     (interpenetration is contact, design §2) rather than its depth.
//!   * OPEN (a tube: the side wall only, no caps).  The surface is an
//!     annulus-free cylinder of finite length, so a point level with the
//!     tube is `|rho - R|` away and a point past either end is the
//!     hypotenuse of that radial offset and the axial overhang.  There is
//!     no "inside" -- an open tube encloses nothing -- so a point on the
//!     axis is `R` away, which is right.
//!
//! The axis is whichever of x / y / z `m_chAxis` names, and the axial
//! extent is [m_dAxisMin, m_dAxisMax] -- the same convention
//! GenerateBoundingBox uses, read from the same two members, so the two
//! cannot disagree about which cylinder this is.
bool CylinderGeometry::DistanceToSurface( const Point3& ptObject, const Scalar maxDistObject, Scalar& outDist ) const
{
	(void)maxDistObject;

	Scalar axial = 0, r1 = 0, r2 = 0;
	switch( m_chAxis )
	{
	case 'x': axial = ptObject.x; r1 = ptObject.y; r2 = ptObject.z; break;
	case 'y': axial = ptObject.y; r1 = ptObject.x; r2 = ptObject.z; break;
	case 'z': axial = ptObject.z; r1 = ptObject.x; r2 = ptObject.y; break;
	default:  return false;		// an axis this class does not model: refuse rather than guess
	}

	const Scalar rho = std::sqrt( r1*r1 + r2*r2 );
	const Scalar dRadial = rho - m_dRadius;

	Scalar d = Scalar( 0 );
	if( m_bCapped ) {
		const Scalar centre = ( m_dAxisMin + m_dAxisMax ) * Scalar( 0.5 );
		const Scalar half   = ( m_dAxisMax - m_dAxisMin ) * Scalar( 0.5 );
		const Scalar dAxial = std::fabs( axial - centre ) - half;

		const Scalar ox = ( dRadial > Scalar( 0 ) ) ? dRadial : Scalar( 0 );
		const Scalar oy = ( dAxial  > Scalar( 0 ) ) ? dAxial  : Scalar( 0 );
		const Scalar outside = std::sqrt( ox*ox + oy*oy );
		const Scalar qmax = std::max( dRadial, dAxial );
		const Scalar inside = ( qmax < Scalar( 0 ) ) ? qmax : Scalar( 0 );
		// CLAMPED AT ZERO rather than fabs: a point inside the closed solid
		// reads 0 ("interpenetration IS contact").  The OPEN tube below
		// needs no such clause -- it encloses nothing, so it has no inside.
		const Scalar sgn = outside + inside;
		d = ( sgn > Scalar( 0 ) ) ? sgn : Scalar( 0 );
	} else {
		// Overhang past whichever end the point is beyond; zero when it is
		// level with the tube.
		Scalar over = Scalar( 0 );
		if( axial < m_dAxisMin )      over = m_dAxisMin - axial;
		else if( axial > m_dAxisMax ) over = axial - m_dAxisMax;

		if( over <= Scalar( 0 ) ) {
			d = std::fabs( dRadial );
		} else {
			d = std::sqrt( dRadial*dRadial + over*over );
		}
	}

	if( !RISE::IsFiniteDouble( (double)d ) ) {
		return false;
	}
	outDist = d;
	return true;
}

//! IGeometry::SignedDistanceLower -- the CAPPED form's field, UNCLAMPED;
//! the OPEN form REFUSES.
//!
//! That split is not a convenience, it is the sheet rule
//! (docs/CROSS_OBJECT_PROXIMITY_DESIGN.md §5.6).  A capped cylinder is a
//! closed solid and the (radial, axial) 2D box field is its exact signed
//! distance on both sides, so the flag is set.  An OPEN tube encloses
//! nothing: there is no "inside" for a sign to be exact about, and a
//! family that cannot decide inside from outside must refuse -- the same
//! refusal a plane, a disk and a mesh give.
bool CylinderGeometry::SignedDistanceLower( const Point3& ptObject, const Scalar maxDistObject,
	Scalar& outSigned, bool& outExact ) const
{
	(void)maxDistObject;
	outExact = false;
	if( !m_bCapped ) {
		return false;			// a SHEET: no inside to sign
	}
	if( !( m_dRadius > Scalar( 0 ) ) || !( m_dAxisMax > m_dAxisMin ) ) {
		return false;			// degenerate: no interior points near a landing
	}

	Scalar axial = 0, r1 = 0, r2 = 0;
	switch( m_chAxis )
	{
	case 'x': axial = ptObject.x; r1 = ptObject.y; r2 = ptObject.z; break;
	case 'y': axial = ptObject.y; r1 = ptObject.x; r2 = ptObject.z; break;
	case 'z': axial = ptObject.z; r1 = ptObject.x; r2 = ptObject.y; break;
	default:  return false;		// an axis this class does not model: refuse rather than guess
	}

	const Scalar rho = std::sqrt( r1*r1 + r2*r2 );
	const Scalar dRadial = rho - m_dRadius;

	const Scalar centre = ( m_dAxisMin + m_dAxisMax ) * Scalar( 0.5 );
	const Scalar half   = ( m_dAxisMax - m_dAxisMin ) * Scalar( 0.5 );
	const Scalar dAxial = std::fabs( axial - centre ) - half;

	const Scalar ox = ( dRadial > Scalar( 0 ) ) ? dRadial : Scalar( 0 );
	const Scalar oy = ( dAxial  > Scalar( 0 ) ) ? dAxial  : Scalar( 0 );
	const Scalar outside = std::sqrt( ox*ox + oy*oy );
	const Scalar qmax = std::max( dRadial, dAxial );
	const Scalar inside = ( qmax < Scalar( 0 ) ) ? qmax : Scalar( 0 );

	const Scalar sgn = outside + inside;
	if( !RISE::IsFiniteDouble( (double)sgn ) ) {
		return false;
	}
	outSigned = sgn;
	outExact  = true;
	return true;
}
