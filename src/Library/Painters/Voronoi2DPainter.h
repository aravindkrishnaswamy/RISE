//////////////////////////////////////////////////////////////////////
//
//  Voronoi2DPainter.h - Declaration of a painter which returns a 
//  checker pattern
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: November 14, 2003
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef Voronoi2DPainter_
#define Voronoi2DPainter_

#include "Painter.h"
#include <vector>

namespace RISE
{
	namespace Implementation
	{
		class Voronoi2DPainter : public Painter
		{
		public:
			typedef std::pair<Point2,IPainter*> Generator;
			typedef std::vector<Generator>		GeneratorsList;

		protected:		
			const IPainter& border;
			const Scalar border_size;
			GeneratorsList	generators;

			virtual ~Voronoi2DPainter( );

			inline const IPainter& ComputeWhich( const RayIntersectionGeometric& ri ) const;

		public:
			Voronoi2DPainter( const GeneratorsList& g, const IPainter& border_, const Scalar border_size_ );

			RISEPel							GetColor( const RayIntersectionGeometric& ri  ) const;
			SpectralPacket					GetSpectrum( const RayIntersectionGeometric& ri ) const;
			Scalar							GetColorNM( const RayIntersectionGeometric& ri, const Scalar nm ) const;

			//! SINGLE-SOURCE SELECTOR (Stage C slice 2): `ComputeWhich`
			//! picks ONE child and this forwards to that child's
			//! `GetRadianceNM`.  The generic composed-`GetColor` default is
			//! for painters that BLEND several sources; a selector emits
			//! exactly one child's spectrum, so forwarding preserves a
			//! physical SPD bound to an emissive slot (the default would
			//! re-uplift its RGB projection, a different spectrum).
			Scalar							GetRadianceNM( const RayIntersectionGeometric& ri, const Scalar nm ) const;
			RISEPel							GetRadianceColor( const RayIntersectionGeometric& ri ) const;	//!< DL-396: forwards like GetRadianceNM

			// Keyframable interface
			IKeyframeParameter* KeyframeFromParameters( const String& name, const String& value ){ return 0;};
			void SetIntermediateValue( const IKeyframeParameter& val ){};
			void RegenerateData( ){};
			//! DL-203 (docs/DEBT_LEDGER.md): `ComputeWhich` selects ONE child
			//! (border or a generator's painter) per query and forwards to its
			//! TRUE `GetColorNM` -- since which child is selected varies with
			//! position, this must OR over EVERY child that could be selected,
			//! not just `border`.  See IPainter::IsSpectrallyDefined's own doc
			//! comment for the full rationale.
            const IPainter& GetEmissionBorder() const { return border; }
            const GeneratorsList& GetEmissionGenerators() const { return generators; }
			bool IsSpectrallyDefined() const
			{
				if( border.IsSpectrallyDefined() ) { return true; }
				for( GeneratorsList::const_iterator it = generators.begin(), e = generators.end(); it != e; ++it ) {
					if( it->second && it->second->IsSpectrallyDefined() ) { return true; }
				}
				return false;
			}
			unsigned int GetPathDependence() const
			{
				unsigned int mask = border.GetPathDependence();
				for( GeneratorsList::const_iterator it = generators.begin(), e = generators.end(); it != e; ++it ) {
					if( it->second ) { mask |= it->second->GetPathDependence(); }
				}
				return mask;
			}

			//! DL-292: reads P when the border or a generator colour does.
			bool ReadsWorldPosition() const
			{
				bool reads = border.ReadsWorldPosition();
				for( GeneratorsList::const_iterator it = generators.begin(), e = generators.end(); it != e; ++it ) {
					if( it->second ) { reads = reads || it->second->ReadsWorldPosition(); }
				}
				return reads;
			}
		};
	}
}

#endif
