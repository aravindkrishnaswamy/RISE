//////////////////////////////////////////////////////////////////////
//
//  EllipsoidGeometry.h - Definition of an ellipsoid
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: May 7, 2004
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef ELLIPSOID_GEOMETRY_
#define ELLIPSOID_GEOMETRY_

#include "Geometry.h"

namespace RISE
{
	namespace Implementation
	{
		class EllipsoidGeometry : public Geometry
		{
		protected:
			Vector3			m_vRadius;
			Matrix4			Q;					// Matrix representation of ellipsoid
			Scalar			m_OVmaxRadius;		// Inverse of max radius (for fast spherical UV)

			//! Inverse of TessellateToMesh's parameterisation.
			//! Given a point on the ellipsoid surface in object space,
			//! returns (u, v) so that paramToPos(u, v) ≈ pt.  Used by both
			//! IntersectRay and UniformRandomPoint so the UV they emit is
			//! consistent with the tessellated mesh and with each other.
			void EllipsoidUVFromPosition( const Point3& pt, Point2& uv ) const;

			// DL-448: area-uniform sampling by REJECTION from the uniform unit
			// sphere: x = diag(a,b,c) s, accepted with probability
			// J(s)/Jmax, J(s) = |(bc s_x, ac s_y, ab s_z)| the area stretch
			// (Nanson) -- acceptance >= 1/2.  The old marginal-theta CDF with
			// uniform phi was area-uniform only for a == b, and GetArea()
			// was a ~1 % approximation (Thomsen) the sampler never matched.
			// m_dArea is the area by a 256 x 64 midpoint quadrature (~1e-5;
			// periodic in phi, so phi converges spectrally).
			Scalar			m_dArea;
			Scalar			m_dJacobianMax;

			virtual ~EllipsoidGeometry( );

		public:
			EllipsoidGeometry( const Vector3& vRadius );

			// Tessellates the ellipsoid to a triangle mesh with (detail+1) x (detail+1) vertices.
			// Same parameterization as sphere, scaled by the ellipsoid's semi-axes.
			// Note: m_vRadius stores the per-axis radii (semi-axes), like sphere_geometry's radius.
			bool TessellateToMesh( IndexTriangleListType& tris, VerticesListType& vertices, NormalsListType& normals, TexCoordsListType& coords, const unsigned int detail ) const override;

			void IntersectRay( RayIntersectionGeometric& ri, const bool bHitFrontFaces, const bool bHitBackFaces, const bool bComputeExitInfo ) const override;
			bool IntersectRay_IntersectionOnly( const Ray& ray, const Scalar dHowFar, const bool bHitFrontFaces, const bool bHitBackFaces ) const override;

			void GenerateBoundingSphere( Point3& ptCenter, Scalar& radius ) const override;
			BoundingBox GenerateBoundingBox() const override;
			inline bool DoPreHitTest( ) const override { return true; };

			void UniformRandomPoint( Point3* point, Vector3* normal, Point2* coord, const Point3& prand ) const override;
			Scalar GetArea( ) const override;

			SurfaceDerivatives ComputeSurfaceDerivatives( const Point3& objSpacePoint, const Vector3& objSpaceNormal ) const override;

			//! IGeometry::DistanceToSurface -- an UPPER BOUND, not exact: there is no closed form
			//! for point-to-ellipsoid distance, so this maps the query onto the
			//! unit sphere and scales the answer back by the LARGEST semi-axis.
			//! Over-reports by at most the ratio of largest to smallest
			//! semi-axis, which is the safe direction
			//! (docs/CROSS_OBJECT_PROXIMITY_DESIGN.md 5.2).
			bool DistanceToSurface( const Point3& ptObject, const Scalar maxDistObject, Scalar& outDist ) const override;

			//! IGeometry::SignedDistanceLower -- the SIGN is exact
			//! (`sum (p_i/a_i)^2 <= 1` is the exact inside test), the
			//! MAGNITUDE is a lower bound: the unit-sphere signed distance
			//! scaled by the SMALLEST semi-axis, the mirror of the
			//! unsigned query's `x max`.  NEVER exact, so a CSG composite
			//! reaching an ellipsoid always takes the strict arm.
			bool SignedDistanceLower( const Point3& ptObject, const Scalar maxDistObject,
				Scalar& outSigned, bool& outExact ) const override;

			//! IGeometry::SelfHitRootFloor -- RayQuadricIntersection's two
			//! gates: the root floor `NEARZERO * (1 + |origin|_1)` (the
			//! generic default) and the surface-distance self-root band
			//! (ImplicitSurfaceRootFloor).
			Scalar SelfHitRootFloor( const Point3& localOrigin, const Vector3& localDir, const Vector3& localNormal ) const override
			{
				return ImplicitSurfaceRootFloor(
					std::fabs( localOrigin.x ) + std::fabs( localOrigin.y ) + std::fabs( localOrigin.z ),
					localDir, localNormal );
			}

			// Smoothing is a no-op on ellipsoids — there's no high-frequency
			// detail to attenuate.  Same analytical formulas at any s.
			bool ComputeAnalyticalDerivatives(
				const Point2& uv,
				Scalar        smoothing,
				Point3&       outPosition,
				Vector3&      outNormal,
				Vector3&      outDpdu,
				Vector3&      outDpdv,
				Vector3&      outDndu,
				Vector3&      outDndv
				) const override;

			// Keyframable interface
			IKeyframeParameter* KeyframeFromParameters( const String& name, const String& value ) override;
			void SetIntermediateValue( const IKeyframeParameter& val ) override;
			void RegenerateData( ) override;
		};
	}
}

#endif
