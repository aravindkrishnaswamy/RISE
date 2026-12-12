//////////////////////////////////////////////////////////////////////
//
//  LambertianEmitter.cpp - Implements the lambertian
//  emitter class
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: May 21, 2003
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "LambertianEmitter.h"
#include "../Interfaces/ILog.h"
#include "../Utilities/GeometricUtilities.h"

using namespace RISE;
using namespace RISE::Implementation;

LambertianEmitter::LambertianEmitter( const IPainter& radEx, const Scalar scale_ ) :
  pRadEx( &radEx ),
  scale( scale_ )
{
	pRadEx->addref();
	RefreshAverages();
}

LambertianEmitter::~LambertianEmitter( )
{
	safe_release( pRadEx );
}

void LambertianEmitter::RefreshAverages()
{
	// Re-initialise then accumulate — important on Set so we don't add
	// on top of the previous painter's contribution.
	averageRadEx = RISEPel( 0, 0, 0 );
	averageSpectrum = VisibleSpectralPacket();

	// Sample the texture space of the radiance exitance to compute the average radiant exitance
	RayIntersectionGeometric rig( Ray(), nullRasterizerState );
	// Deterministic 32x32 stratified UV grid (cell centres, the same grid LightSampler uses), NOT GlobalRNG samples: reproducible and
	// consumes no render-RNG at parse (this runs at emitter construction).  averageRadEx/averageSpectrum feed
	// light-importance weights (LightSampler) + photon power/budget (PhotonTracer / SpectralPhotonTracer /
	// SMSPhotonMap), NOT the emitted radiance (emittedRadiance reads the painter at the hit point) -- so this
	// is not a DIRECT emitted-radiance change.  For a UNIFORM emissive painter the grid mean is bit-identical
	// to the old RNG mean; for a NON-uniform (textured) painter it is a different deterministic estimate of
	// the same integral, so a FINITE photon-map / SMS render of a textured emitter can differ slightly
	// (converging to the same result), and a regular grid can alias a painter whose period resonates with
	// the 1/32-UV pitch.  The determinism is required for a reproducible parse (the v6->v7 cutover gate).
	for( int gy=0; gy<32; gy++ ) for( int gx=0; gx<32; gx++ ) {
		rig.ptCoord = Point2( (Scalar(gx)+Scalar(0.5))/Scalar(32), (Scalar(gy)+Scalar(0.5))/Scalar(32) );
		averageRadEx = averageRadEx + pRadEx->GetRadianceColor(rig);
		// Sampled through GetRadianceNM, NOT GetSpectrum (Stage C slice 2).
		// `averageSpectrum` is the per-wavelength EMITTED power that
		// SpectralPhotonTracer turns into photon energy; it has to carry the
		// same illuminant shape `emittedRadianceNM` now does, or a spectral
		// photon render would light the scene with a reflectance-shaped
		// spectrum while direct NEE used a D65-shaped one.
		// VisibleSpectralPacket is <Scalar, 380, 780, 40> with an INTEGER
		// delta of (780-380)/(40-1) == 10, so bin i sits at 380 + 10*i --
		// the same indexing CompositeEmitter's constructor uses.
		VisibleSpectralPacket radSp;
		for( unsigned int i = 0; i < 40; i++ ) {
			radSp.SetIndex( i, pRadEx->GetRadianceNM( rig, Scalar(380 + i * 10) ) );
		}
		averageSpectrum = averageSpectrum + radSp;
	}

	averageRadEx = averageRadEx * (scale/Scalar(1024.0));
	averageSpectrum = averageSpectrum * (scale/Scalar(1024.0));
}

void LambertianEmitter::SetRadEx( const IPainter& v )
{
	v.addref();
	safe_release( pRadEx );
	pRadEx = &v;
	RefreshAverages();
}

RISEPel LambertianEmitter::emittedRadiance( const RayIntersectionGeometric& ri, const Vector3& out, const Vector3& N) const
{
	// One-sided emission: only emit from the front hemisphere (where
	// the outgoing direction is on the same side as the surface normal).
	if( Vector3Ops::Dot( out, N ) <= 0 ) {
		return RISEPel( 0, 0, 0 );
	}
	return (pRadEx->GetRadianceColor( ri ) * INV_PI * scale);
}

Scalar LambertianEmitter::emittedRadianceNM( const RayIntersectionGeometric& ri, const Vector3& out, const Vector3& N, const Scalar nm ) const
{
	if( Vector3Ops::Dot( out, N ) <= 0 ) {
		return 0;
	}
	// SOURCE term -> GetRadianceNM, not GetColorNM (Stage C slice 2).  The
	// exitance painter is authored as "the colour this panel glows", which
	// under the Stage C convention means reflectance-under-D65 TIMES D65 --
	// so a white panel radiates D65 and resolves through the film to the
	// authored white, instead of a flat spectrum landing on a reddish
	// (1.20, 0.95, 0.91).  docs/SPECTRAL_ILLUMINANT_CONVENTION.md.
	return (pRadEx->GetRadianceNM( ri, nm ) * INV_PI * scale);
}

RISEPel LambertianEmitter::averageRadiantExitance() const
{
	return averageRadEx;
}

Scalar LambertianEmitter::averageRadiantExitanceNM( const Scalar nm ) const 
{
	return averageSpectrum.ValueAtNM( int(nm) );
}

RISEPel LambertianEmitter::radiantExitanceAt( const RayIntersectionGeometric& ri ) const
{
	return pRadEx->GetRadianceColor( ri ) * scale;
}

Scalar LambertianEmitter::radiantExitanceAtNM( const RayIntersectionGeometric& ri, const Scalar nm ) const
{
	return pRadEx->GetRadianceNM( ri, nm ) * scale;
}

Vector3 LambertianEmitter::getEmmittedPhotonDir( const RayIntersectionGeometric& ri, const Point2& random ) const
{
	return GeometricUtilities::CreateDiffuseVector( ri.onb, random );
}
