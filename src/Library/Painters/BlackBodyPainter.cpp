//////////////////////////////////////////////////////////////////////
//
//  BlackBodyPainter.cpp - Implements the black body emitter class
//
//  Author: Aravind Krishnaswamy
//  Date of Birth: June 5, 2003
//  Tabs: 4
//  Comments:  
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "../Utilities/Transformable.h"
#include "BlackBodyPainter.h"
#include "../Interfaces/ILog.h"
#include "../Utilities/GeometricUtilities.h"
#include "../Utilities/PiecewiseLinearFunction.h"
#include "../Animation/KeyframableHelper.h"

using namespace RISE;
using namespace RISE::Implementation;

static const Scalar NM_to_M = 1e-9;			// Convert an expression in nanometers to meters

Scalar BlackBodyPainter::IntensityForWavelength( const Scalar T, const Scalar lambda )
{
	static const Scalar speed_of_light = 2.99792458e8;
	static const Scalar planck_constant = 6.6260755e-34;
	static const Scalar boltzmann_constant = 1.380658e-23;

	static const Scalar sqr_c = speed_of_light*speed_of_light;

	// Planck's radiation function
	// From "Introduction to Classical and Modern Optics" Meyer-Ardent, Jurgen R.

	static const Scalar C1 = TWO_PI * planck_constant * sqr_c;
	static const Scalar C2 = (planck_constant * speed_of_light) / boltzmann_constant;

	const Scalar first = C1 / (pow( lambda, 5.0 ) );
	const Scalar second = 1.0 / (exp(C2/(lambda*T)) - 1.0);

	return first * second;
}

Scalar BlackBodyPainter::TotalRadiationOutput( const Scalar T )
{
	static const Scalar stefan_boltzmann_constant = 5.6051e-8;
	
	return (stefan_boltzmann_constant * pow( T, 4.0 ) );
}

Scalar BlackBodyPainter::TemperatureFromPeakNM( const Scalar nm )
{
	static const Scalar wien_constant = 2.8978e6;

	return (wien_constant/nm);
}

Scalar BlackBodyPainter::PeakNMFromTemperature( const Scalar T )
{
	return (0.0029/T);
}

BlackBodyPainter::BlackBodyPainter( 
		const Scalar temp, 
		const Scalar lambda_begin_, 
		const Scalar lambda_end_, 
		const unsigned int numfreq_, 
		const bool normalize_,
		const Scalar scale_ ) : 
  temperature( temp ),
  scale( scale_ ),
  effectiveScale( scale_ ),
  lambda_begin( lambda_begin_ ),
  lambda_end( lambda_end_ ),
  numfreq( numfreq_ ),
  normalize( normalize_ )
{
	RegenerateData();
}

BlackBodyPainter::BlackBodyPainter(Scalar temp, Scalar begin, Scalar end, unsigned int count,
 bool norm, Scalar authoredScale, const IScalarPainter* painter, bool perNM, Scalar cutoff)
 : BlackBodyPainter(temp,begin,end,count,norm,authoredScale) {
 temperaturePainter=painter; if(temperaturePainter) temperaturePainter->addref();
 version2=true; perNanometer=perNM; cutoffKelvin=cutoff;
}

/*
BlackBodyPainter::BlackBodyPainter( const Scalar peak_lambda, const Scalar lambda_begin, const Scalar lambda_end, const unsigned int num_freq, const Scalar scale=1.0 )
{
	BlackBodyPainter::BlackBodyPainter( TemperatureFromPeakNM(peak_lambda), lambda_begin, lambda_end, num_freq, scale );
}
*/

BlackBodyPainter::~BlackBodyPainter( )
{
 if(temperaturePainter) temperaturePainter->release();
}

RISEPel BlackBodyPainter::GetColor( const RayIntersectionGeometric& ) const
{
	return reflectanceRGB;
}

RISEPel BlackBodyPainter::GetRadianceColor( const RayIntersectionGeometric& ) const
{
	return radianceRGB;
}

SpectralPacket BlackBodyPainter::GetSpectrum( const RayIntersectionGeometric& ri ) const
{
	return spectrum;
}

Scalar BlackBodyPainter::GetColorNM( const RayIntersectionGeometric& ri, const Scalar nm ) const
{
	return IntensityForWavelength(temperature, nm*NM_to_M) * effectiveScale;
}


static const unsigned int TEMPERATURE_ID = 100;
static const unsigned int SCALE_ID = 101;

IKeyframeParameter* BlackBodyPainter::KeyframeFromParameters( const String& name, const String& value )
{
	IKeyframeParameter* p = 0;

	// Check the name and see if its something we recognize
	if( name == "temperature" ) {
		p = new Parameter<Scalar>( atof(value.c_str()), TEMPERATURE_ID );
	} else if( name == "scale" ) {
		p = new Parameter<Scalar>( atof(value.c_str()), SCALE_ID );
	} else {
		return 0;
	}

	GlobalLog()->PrintNew( p, __FILE__, __LINE__, "keyframe parameter" );
	return p;
}

void BlackBodyPainter::SetIntermediateValue( const IKeyframeParameter& val )
{
	Transformable::PreparedExternalMutationScope preparedMutation; if( !preparedMutation.IsValid() ) return;
	switch( val.getID() )
	{
	case TEMPERATURE_ID:
		{
			temperature = *(Scalar*)val.getValue();
		}
		break;
	case SCALE_ID:
		{
			scale = *(Scalar*)val.getValue();
		}
		break;
	}
}

namespace
{
	struct PlanckCtx
	{
		Scalar T;
		Scalar s;
	};
}

static Scalar EvalPlanck( const void* ctx, const Scalar nm )
{
	const PlanckCtx* c = static_cast<const PlanckCtx*>( ctx );
	return BlackBodyPainter::SpectralExitance( c->T, nm*NM_to_M ) * c->s;
}

void BlackBodyPainter::RegenerateData( )
{
	Transformable::PreparedExternalMutationScope preparedMutation; if( !preparedMutation.IsValid() ) return;
	// DL-464: the normalisation is recomputed from the AUTHORED scale every
	// time (this used to divide `scale` in place, so each keyframed
	// RegenerateData divided it by the peak again).
	effectiveScale = scale;
	if( normalize ) {
		const Scalar maxima = IntensityForWavelength( temperature, PeakNMFromTemperature( temperature ) );
		if( maxima > 0 ) {
			effectiveScale = scale / maxima;
		}
	}

	// Using planck's formula
	PiecewiseLinearFunction1D function;
	const Scalar delta = numfreq ? (lambda_end-lambda_begin) / Scalar(numfreq) : 0;
	Scalar freq = lambda_begin;

	for( unsigned int i=0; i<numfreq; i++, freq += delta ) {
		function.addControlPoint( std::make_pair( freq, IntensityForWavelength(temperature, freq*NM_to_M) * effectiveScale ) );
	}

	spectrum = SpectralPacket( lambda_begin, lambda_end, numfreq, &function );

	// The RGB views project exactly what GetColorNM returns (continuous
	// Planck, not the binned packet).
	const PlanckCtx ctx = { temperature, effectiveScale };
	reflectanceRGB = ProjectPhysicalSpectrumToRGB( &EvalPlanck, &ctx, false );
	radianceRGB = ProjectPhysicalSpectrumToRGB( &EvalPlanck, &ctx, true );
}
