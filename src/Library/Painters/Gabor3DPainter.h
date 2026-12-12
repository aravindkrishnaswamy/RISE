//////////////////////////////////////////////////////////////////////
//
//  Gabor3DPainter.h - Painter using 3D Gabor noise for
//  anisotropic, directionally-structured volumes.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: April 13, 2026
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef GABOR_3D_PAINTER_
#define GABOR_3D_PAINTER_

#include "Painter.h"
#include "../Noise/GaborNoise.h"
#include "../Interfaces/ISimpleInterpolator.h"

namespace RISE
{
	namespace Implementation
	{
		class Gabor3DPainter : public Painter
		{
		protected:
			virtual ~Gabor3DPainter();

			const IPainter&			a;
			const IPainter&			b;

			Vector3					vScale;
			Vector3					vShift;

			Scalar					dFrequency;
			Scalar					dBandwidth;
			Vector3					vOrientation;
			Scalar					dImpulseDensity;

			GaborNoise3D*					pFunc;
			ISimpleInterpolator<Scalar>*	pInterp;
			ISimpleInterpolator<RISEPel>*	pColorInterp;

		public:
            const IPainter& GetEmissionChildA() const { return a; }
            const IPainter& GetEmissionChildB() const { return b; }
			Gabor3DPainter(
				const Scalar dFrequency,
				const Scalar dBandwidth,
				const Vector3& vOrientation,
				const Scalar dImpulseDensity,
				const IPainter& cA_,
				const IPainter& cB_,
				const Vector3& vScale_,
				const Vector3& vShift_
			);

			RISEPel							GetColor( const RayIntersectionGeometric& ri  ) const;

			//! DL-292: the field is a function of the hit position, so an
			//! `ior` driven by it is refused as an ungradable index.
			bool							ReadsWorldPosition() const { return true; }
			Scalar							GetColorNM( const RayIntersectionGeometric& ri, const Scalar nm ) const;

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
