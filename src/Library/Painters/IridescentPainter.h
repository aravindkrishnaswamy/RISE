//////////////////////////////////////////////////////////////////////
//
//  IridescentPainter.h - Declaration of a painter which returns a 
//  checker pattern
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 19, 2001
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef IridescentPainter_
#define IridescentPainter_

#include "Painter.h"
#include "../Interfaces/ISimpleInterpolator.h"

namespace RISE
{
	namespace Implementation
	{
		class IridescentPainter : public Painter
		{
		protected:
			const IPainter&	a;
			const IPainter&	b;

			Scalar			bias;

			ISimpleInterpolator<Scalar>*			pScalarInterp;
			ISimpleInterpolator<RISEPel>*			pInterp;

			virtual ~IridescentPainter( );

		public:
            const IPainter& GetEmissionChildA() const { return a; }
            const IPainter& GetEmissionChildB() const { return b; }
			IridescentPainter( const IPainter& a_, const IPainter& b_, const Scalar bias_ );

			RISEPel							GetColor( const RayIntersectionGeometric& ri  ) const;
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
			//! DL-292: reads P when an operand does.
			bool ReadsWorldPosition() const { return a.ReadsWorldPosition() || b.ReadsWorldPosition(); }
		};
	}
}

#endif
