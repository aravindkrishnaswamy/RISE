//////////////////////////////////////////////////////////////////////
//
//  Perlin3DPainter.h - Declaration of a painter that can paint
//  a 3D perlin noise function.  The painter looks at 
//  the ray's intersection point to determine the 3D paramters
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: February 21, 2001
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef PERLIN_3D_PAINTER_
#define PERLIN_3D_PAINTER_

#include "Painter.h"
#include "../Interfaces/ISimpleInterpolator.h"

namespace RISE
{
	namespace Implementation
	{
		class Perlin3DPainter : public Painter
		{
		protected:
			virtual ~Perlin3DPainter();

			const IPainter&			a;
			const IPainter&			b;

			Vector3					vScale;
			Vector3					vShift;

			Scalar					dPersistence;
			unsigned int			nOctaves;

			//! Layered-octave sum matching the historical PerlinNoise3D
			//! engine's LUT construction bit-for-bit (see
			//! ProceduralNoiseCore.h for the shared single-octave primitive).
			Scalar							EvaluateField( const Scalar x, const Scalar y, const Scalar z ) const;

			ISimpleInterpolator<Scalar>*	pInterp;
			ISimpleInterpolator<RISEPel>*	pColorInterp;

		public:
            const IPainter& GetEmissionChildA() const { return a; }
            const IPainter& GetEmissionChildB() const { return b; }
			Perlin3DPainter( const Scalar dPersistence, const unsigned int nOctaves, const IPainter& cA_, const IPainter& cB_, const Vector3& vScale_, const Vector3& vShift_ );

			RISEPel							GetColor( const RayIntersectionGeometric& ri  ) const;

			//! DL-292: the field is a function of the hit position, so an
			//! `ior` driven by it is refused as an ungradable index.
			bool							ReadsWorldPosition() const { return true; }
			Scalar							GetColorNM( const RayIntersectionGeometric& ri, const Scalar nm ) const;

			// Keyframable interface
			IKeyframeParameter* KeyframeFromParameters( const String& name, const String& value );
			void SetIntermediateValue( const IKeyframeParameter& val );
			void RegenerateData( );
			//! DL-203 (docs/DEBT_LEDGER.md): this class's `a`/`b` operands genuinely combine or select
			//! among their own TRUE `GetColorNM` (see this class's own GetColorNM),
			//! so this recurses -- see IPainter::IsSpectrallyDefined's own doc
			//! comment for the full rationale and which composites do NOT recurse.
			bool IsSpectrallyDefined() const { return a.IsSpectrallyDefined() || b.IsSpectrallyDefined(); }
			unsigned int GetPathDependence() const { return a.GetPathDependence() | b.GetPathDependence(); }
		};
	}
}

#endif
