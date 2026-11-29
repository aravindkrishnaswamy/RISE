//////////////////////////////////////////////////////////////////////
//
//  RayQuadricIntersection.cpp - Implements a ray ellipsoid intersection
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: May 7, 2004
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "RayPrimitiveIntersections.h"

#include "math.h"			// for sqrt

namespace RISE
{

	void RayQuadricIntersection( const Ray& ray, HIT& hit, const Point3& center, const Matrix4& Q )
	{
		hit.bHit = false;
		hit.dRange = RISE_INFINITY;

		const Scalar qa = Q._00;
		const Scalar qb = Q._01 + Q._10;
		const Scalar qc = Q._02 + Q._20;
		const Scalar qd = Q._03 + Q._30;
		const Scalar qe = Q._11;
		const Scalar qf = Q._12 + Q._21;
		const Scalar qg = Q._13 + Q._31;
		const Scalar qh = Q._22;
		const Scalar qi = Q._23 + Q._32;
		const Scalar qj = Q._33;

		const Scalar k2 =	ray.Dir().x * (ray.Dir().x*qa + ray.Dir().y*qb) + 
							ray.Dir().y * (ray.Dir().y*qe + ray.Dir().z*qf) + 
							ray.Dir().z * (ray.Dir().z*qh + ray.Dir().z*qc);

		const Scalar k1 =	ray.Dir().x * ((ray.origin.x*2.0*qa + ray.origin.y*qb + ray.origin.z*qc) + qd) + 
							ray.Dir().y * ((ray.origin.x*qb + ray.origin.y*2.0*qe + ray.origin.z*qf) + qg) + 
							ray.Dir().z * ((ray.origin.x*qc + ray.origin.y*qg + ray.origin.z*2.0*qh) + qi);

		const Scalar k0 =	ray.origin.x * (ray.origin.x*qa + ray.origin.y*qb + ray.origin.z*qc + qd) + 
							ray.origin.y * (                  ray.origin.y*qe + ray.origin.z*qf + qg) + 
							ray.origin.z * (                                    ray.origin.z*qh + qi) + 
							qj;

		Scalar discriminant = k1*k1 - 4.0*k2*k0;

		hit.bHit = (discriminant >= 0.0);

		// Scale-relative self-intersection floor -- see the note in
		// RaySphereIntersection.cpp (same mechanism, same floor: a point
		// published from this surface at coordinates ~1e3 can sit inside
		// it by the eye hit's own ~1e-12 round-off, and the exit root then
		// straddles the fixed NEARZERO; measured on a 1000-unit ellipsoid,
		// PT 0.69x of BDPT, 1.000 at unit scale).
		const Scalar coordScale = fabs( ray.origin.x ) + fabs( ray.origin.y ) + fabs( ray.origin.z );
		const Scalar tMin = NEARZERO * ( Scalar(1) + coordScale );

		if( hit.bHit ) {
			discriminant = sqrt( discriminant );
			Scalar t0 = (-k1 - discriminant) / (2.0*k2);
			Scalar t1 = (-k1 + discriminant) / (2.0*k2);

			// Drop the root at the origin's own surface by DISTANCE, which
			// the t-floor cannot do at a grazing exit (QuadricSelfRoot):
			// f(o) = k0, grad f(o) from the same coefficients.
			const Scalar gx = 2.0*qa*ray.origin.x + qb*ray.origin.y + qc*ray.origin.z + qd;
			const Scalar gy = qb*ray.origin.x + 2.0*qe*ray.origin.y + qf*ray.origin.z + qg;
			const Scalar gz = qc*ray.origin.x + qf*ray.origin.y + 2.0*qh*ray.origin.z + qi;
			const int self = QuadricSelfRoot( k0, sqrt( gx*gx + gy*gy + gz*gz ),
				ImplicitSelfHitBand( coordScale ), t0, t1 );
			if( self == 0 ) {
				t0 = -RISE_INFINITY;
			} else if( self == 1 ) {
				t1 = -RISE_INFINITY;
			}

			if( t0 > tMin ) {
				hit.dRange = t0;
				hit.dRange2 = t1;
			} else if( t1 > tMin ) {
				hit.dRange = t1;
				hit.dRange2 = 0.0;
			} else {
				hit.bHit = false;
			}
		}
	}

}
