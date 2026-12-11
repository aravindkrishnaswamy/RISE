//////////////////////////////////////////////////////////////////////
//
//  Worley3DPainter.h - Declaration of a painter that uses
//  3D Worley (cellular) noise to blend between two painters.
//  Produces cell/bubble/vein patterns depending on the
//  distance metric and output mode.
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: April 13, 2026
//  Tabs: 4
//  Comments:
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef WORLEY_3D_PAINTER_
#define WORLEY_3D_PAINTER_

#include "Painter.h"
#include "../Noise/WorleyNoise.h"
#include "../Interfaces/ISimpleInterpolator.h"

namespace RISE
{
	namespace Implementation
	{
		class Worley3DPainter : public Painter
		{
		protected:
			virtual ~Worley3DPainter();

			const IPainter&			a;
			const IPainter&			b;

			Vector3					vScale;
			Vector3					vShift;

			Scalar					dJitter;
			WorleyDistanceMetric	eMetric;
			WorleyOutputMode		eOutput;

			//! Evaluates the configured (metric, output mode) via the shared
			//! ProceduralNoiseCore free functions -- see EvaluateField's
			//! definition for the bit-identity note.
			Scalar							EvaluateField( const Scalar x, const Scalar y, const Scalar z ) const;

			ISimpleInterpolator<Scalar>*	pInterp;
			ISimpleInterpolator<RISEPel>*	pColorInterp;

		public:
            const IPainter& GetEmissionChildA() const { return a; }
            const IPainter& GetEmissionChildB() const { return b; }
			Worley3DPainter(
				const Scalar dJitter,
				const WorleyDistanceMetric eMetric,
				const WorleyOutputMode eOutput,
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
