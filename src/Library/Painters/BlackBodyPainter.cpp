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
#include "PainterChannelScalarPainter.h"
#include "VertexColorPainter.h"
#include "../Interfaces/ILog.h"
#include "../Utilities/GeometricUtilities.h"
#include "../Utilities/PiecewiseLinearFunction.h"
#include "../Animation/KeyframableHelper.h"
#include "../Utilities/Color/RGBSpectra.h"
#include "../Utilities/Color/ColorUtils.h"
#include "ControlledSmoothness2DPainter.h"
#include "CheckerPainter.h"
#include "ReactionDiffusion3DPainter.h"
#include "CurlNoise3DPainter.h"
#include "Perlin2DPainter.h"
#include "Turbulence3DPainter.h"
#include "Gabor3DPainter.h"
#include "MandelbrotPainter.h"
#include "PerlinWorley3DPainter.h"
#include "GerstnerWavePainter.h"
#include "SDF3DPainter.h"
#include "IridescentPainter.h"
#include "Worley3DPainter.h"
#include "Wavelet3DPainter.h"
#include "LinesPainter.h"
#include "Simplex3DPainter.h"
#include "DomainWarp3DPainter.h"
#include "Perlin3DPainter.h"
#include "PolynomialFunction2DPainter.h"
#include "MappingPainter.h"
#include "UVTransformPainter.h"
#include "TexCoord1Painter.h"
#include "StochasticTilePainter.h"
#include "ScatterPainter.h"
#include "CompositeFunction2DPainter.h"
#include "Voronoi2DPainter.h"
#include "Voronoi3DPainter.h"
#include "BlendPainter.h"
#include "SpectralColorPainter.h"
#include "Function1DSpectralPainter.h"
#include "../Interfaces/IScene.h"
#include "../Interfaces/IObjectManager.h"
#include "../Interfaces/IMaterial.h"
#include "../Geometry/SimulatedPointsGeometry.h"
#include "../Materials/HeterogeneousMedium.h"
#include "../Materials/LambertianEmitter.h"
#include "../Materials/PhongEmitter.h"
#include "../Materials/CompositeEmitter.h"
#include "../Materials/MixMaterial.h"
#include "../Objects/CSGObject.h"
#include "../Rendering/HosekWilkieSpectralRadianceMap.h"
#include "../Rendering/RadianceMap.h"
#include <unordered_set>
#include <array>
#include <cmath>

using namespace RISE;
using namespace RISE::Implementation;

static const Scalar NM_to_M = 1e-9;			// Convert an expression in nanometers to meters


namespace {
// V2 only. Keep the legacy constants and arithmetic in IntensityForWavelength.
double PlanckExitance2019SI(double nm,double T,bool perNM) {
 if(!(nm>0) || !std::isfinite(nm) || !(T>0) || !std::isfinite(T)) return 0;
 constexpr double h=6.62607015e-34,c=299792458.0,k=1.380649e-23;
 const double lambda=nm*1e-9, exponent=h*c/(lambda*k*T);
 if(exponent>709.0) return 0;
 return (2*PI*h*c*c)/(lambda*lambda*lambda*lambda*lambda*std::expm1(exponent))*(perNM?1e-9:1.0);
}
using LogXYZ=std::array<double,3>;
constexpr unsigned BlackBodyTableSize=4096;
XYZPel Integrate2019XYZ(double T,bool source) {
 XYZPel sum(0,0,0);double ySum=0;
 for(int nm=380;nm<=780;++nm) {
  XYZPel cmf(0,0,0);if(!ColorUtils::XYZFromNM(cmf,Scalar(nm))) continue;
  ySum+=cmf.Y;
  const double weight=source?1:RGBIlluminantSpectrum::ReferenceIlluminant(nm);
  sum=sum+cmf*(PlanckExitance2019SI(nm,T,true)*weight);
 }
 return sum*(1/ySum);
}
struct BlackBodyTables {
 std::array<LogXYZ,BlackBodyTableSize> source,reflectance;
 BlackBodyTables() {
  for(unsigned i=0;i<BlackBodyTableSize;++i) {
   const double T=200*std::exp(std::log(75.0)*i/(BlackBodyTableSize-1));
   const auto a=Integrate2019XYZ(T,true),b=Integrate2019XYZ(T,false);
   source[i]={{std::log(a.X),std::log(a.Y),std::log(a.Z)}};
   reflectance[i]={{std::log(b.X),std::log(b.Y),std::log(b.Z)}};
  }
 }
};
static_assert(sizeof(BlackBodyTables)==192u*1024u,"two binary64 log-XYZ tables occupy192KiB");
RISEPel Project2019(double T,bool source) {
 RISEPel rgb;
 if(T<200 || T>15000) {
  rgb = ColorUtils::XYZtoRec709RGB(Integrate2019XYZ(T,source));
 } else {
  static const BlackBodyTables tables;
  const auto& table=source?tables.source:tables.reflectance;
  const double x=std::log(T/200)/std::log(75.0)*(BlackBodyTableSize-1);
  const unsigned index=std::min(unsigned(x),BlackBodyTableSize-2);
  const double fraction=x-index;
  const auto& a=table[index];const auto& b=table[index+1];
  rgb = ColorUtils::XYZtoRec709RGB(XYZPel(
   std::exp(a[0]+fraction*(b[0]-a[0])),std::exp(a[1]+fraction*(b[1]-a[1])),std::exp(a[2]+fraction*(b[2]-a[2]))));
 }
 // MoveXYZIntoRec709RGBGamut projects onto the Rec.709 gamut edge where
 // matrix roundoff can leave ~-1e-9 in blue at low Planckian temperatures
 // (e.g. 1200 K).  Clamp strictly non-negative so V2 blackbodies and V2
 // Kirchhoff thermal emission never emit negative Pel channels.
 return RISEPel( std::max( Scalar(0.0), rgb[0] ), std::max( Scalar(0.0), rgb[1] ), std::max( Scalar(0.0), rgb[2] ) );
}
}
RISEPel BlackBodyPainter::EvaluateRadianceColorV2( const Scalar T, const bool perNM, const Scalar cutoff )
{
	if( !(T > 0.0) || !std::isfinite(T) || T < cutoff || T < 50.0 ) {
		return RISEPel( 0.0, 0.0, 0.0 );
	}
	return Project2019( T, true ) * (perNM ? Scalar(1.0) : Scalar(1e9));
}

Scalar BlackBodyPainter::SampleTemperature(const RayIntersectionGeometric& ri) const {
 const double T=temperaturePainter?temperaturePainter->GetValuesAt(ri).v[0]:temperature;
 return (!(T>0) || !std::isfinite(T) || T<cutoffKelvin || T<50)?0:T;
}
Scalar BlackBodyPainter::V2Scale(Scalar T) const {
 if(!std::isfinite(scale) || scale<0) return 0;
 if(!normalize) return scale;
 const double peakNM=2.897771955185172e6/T;
 const double peak=PlanckExitance2019SI(peakNM,T,perNanometer);
 return peak>0?scale/peak:0;
}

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

RISEPel BlackBodyPainter::GetColor( const RayIntersectionGeometric& ri ) const
{
 if(version2) { const double T=SampleTemperature(ri); return T>0?Project2019(T,false)*(V2Scale(T)*(perNanometer?1.0:1e9)):RISEPel(0,0,0); }
	return reflectanceRGB;
}

RISEPel BlackBodyPainter::GetRadianceColor( const RayIntersectionGeometric& ri ) const
{
 if(version2) { const double T=SampleTemperature(ri); return T>0?Project2019(T,true)*(V2Scale(T)*(perNanometer?1.0:1e9)):RISEPel(0,0,0); }
	return radianceRGB;
}

SpectralPacket BlackBodyPainter::GetSpectrum( const RayIntersectionGeometric& ri ) const
{
 if(version2) {
  SpectralPacket packet(lambda_begin,lambda_end,numfreq); const double T=SampleTemperature(ri);
  const double factor=T>0?V2Scale(T):0,delta=numfreq?(lambda_end-lambda_begin)/numfreq:0;
  for(unsigned i=0;i<numfreq;++i) packet.SetAtIndex(i,T>0?PlanckExitance2019SI(lambda_begin+i*delta,T,perNanometer)*factor:0);
  return packet;
 }
	return spectrum;
}

Scalar BlackBodyPainter::GetColorNM( const RayIntersectionGeometric& ri, const Scalar nm ) const
{
 if(version2) { const double T=SampleTemperature(ri); return T>0?PlanckExitance2019SI(nm,T,perNanometer)*V2Scale(T):0; }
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
 if(version2) return;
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



namespace {
bool GatherBlackBodies(const IPainter& painter,std::vector<const BlackBodyPainter*>& found,
 std::unordered_set<const IPainter*>& visited) {
 if(!visited.insert(&painter).second) return true;
 if(const auto* blackBody=dynamic_cast<const BlackBodyPainter*>(&painter)) { found.push_back(blackBody);return true; }
 if(!painter.IsSpectrallyDefined()) return true;
 const auto visit=[&](const IPainter& child) {return GatherBlackBodies(child,found,visited);};
 if(const auto* wrapper=dynamic_cast<const ControlledSmoothness2DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const CheckerPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const ReactionDiffusion3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const CurlNoise3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const Perlin2DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const Turbulence3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const Gabor3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const MandelbrotPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const PerlinWorley3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const GerstnerWavePainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const SDF3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const IridescentPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const Worley3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const Wavelet3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const LinesPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const Simplex3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const DomainWarp3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const Perlin3DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const PolynomialFunction2DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const ScatterPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const CompositeFunction2DPainter*>(&painter)) return visit(wrapper->GetEmissionChildA()) && visit(wrapper->GetEmissionChildB());
 if(const auto* wrapper=dynamic_cast<const MappingPainter*>(&painter)) return visit(wrapper->GetEmissionSource());
 if(const auto* wrapper=dynamic_cast<const UVTransformPainter*>(&painter)) return visit(wrapper->GetEmissionSource());
 if(const auto* wrapper=dynamic_cast<const TexCoord1Painter*>(&painter)) return visit(wrapper->GetEmissionSource());
 if(const auto* wrapper=dynamic_cast<const StochasticTilePainter*>(&painter)) return visit(wrapper->GetEmissionSource());
 if(const auto* wrapper=dynamic_cast<const BlendPainter*>(&painter)) return visit(wrapper->GetA()) && visit(wrapper->GetB()) && visit(wrapper->GetMask());
 if(const auto* wrapper=dynamic_cast<const Voronoi2DPainter*>(&painter)) {
  if(!visit(wrapper->GetEmissionBorder())) return false;
  for(const auto& generator:wrapper->GetEmissionGenerators()) if(generator.second && !visit(*generator.second)) return false;
  return true;
 }
 if(const auto* wrapper=dynamic_cast<const Voronoi3DPainter*>(&painter)) {
  if(!visit(wrapper->GetEmissionBorder())) return false;
  for(const auto& generator:wrapper->GetEmissionGenerators()) if(generator.second && !visit(*generator.second)) return false;
  return true;
 }
 // These are physical spectral leaves with no black-body child.
 return dynamic_cast<const SpectralColorPainter*>(&painter) || dynamic_cast<const Function1DSpectralPainter*>(&painter);
}
// Establish support structurally, including unbaked sources and future
// frames. A matching numeric cutoff alone says nothing about the value
// passed to the painter. The temperature attribute is scalar, so each
// unmodified RGB channel carries the same value as the area CDF.
bool CheckExitance( const IPainter& painter, bool mixed, bool overrideUnits, Scalar cutoff, std::string& error )
{
	if( cutoff >= 0 ) {
		const auto* bb = dynamic_cast<const BlackBodyPainter*>(&painter);
		const auto* field = bb ? dynamic_cast<const PainterChannelScalarPainter*>(bb->TemperaturePainter()) : nullptr;
		if( !bb || !bb->IsVersion2() || cutoff < 50 || !field ||
			field->GetChannel() == PainterChannelScalarPainter::Channel_A ||
			field->GetScale() != 1 || field->GetBias() != 0 || field->IsClamped() || field->IsSquared() ||
			!dynamic_cast<const VertexColorPainter*>(&field->GetSource()) ) {
			error = "particle area light requires a V2 blackbody driven by an unmodified vertex "
				"temperature channel and an area_light_min_temperature_k of at least 50 K";
			return false;
		}
	}
	return BlackBodyPainter::ValidateEmissionPainter( painter, mixed, overrideUnits, cutoff, error );
}

bool CheckEmitter( const IEmitter& emitter, bool mixed, bool overrideUnits, Scalar cutoff, std::string& error )
{
	if( const auto* lambertian = dynamic_cast<const LambertianEmitter*>(&emitter) ) {
		return !(lambertian->GetScale()>0) || CheckExitance( lambertian->GetRadEx(), mixed, overrideUnits, cutoff, error );
	}
	if( const auto* phong = dynamic_cast<const PhongEmitter*>(&emitter) ) {
		return !(phong->GetScale()>0) || CheckExitance( phong->GetRadEx(), mixed, overrideUnits, cutoff, error );
	}
	if( const auto* composite = dynamic_cast<const CompositeEmitter*>(&emitter) ) {
		return CheckEmitter( composite->GetTopEmitter(), mixed, overrideUnits, cutoff, error ) &&
			CheckEmitter( composite->GetBottomEmitter(), mixed, overrideUnits, cutoff, error );
	}
	error = "unsupported emitter classification for thermal emission preflight";
	return false;
}
bool CheckMaterial(const IMaterial* material,bool mixed,bool overrideUnits,Scalar cutoff,std::string& error) {
 if(!material)return true;
 if(const auto* mix=dynamic_cast<const MixMaterial*>(material)) {
  for(unsigned i=0;i<mix->GetChildCount();++i) {
   const auto& child=mix->GetChild(i);
   if(child.pWeight && child.pWeight->IsPositionIndependent()) {
    const RayIntersectionGeometric ri(Ray(),nullRasterizerState);
    if(!(child.pWeight->GetValuesAt(ri).v[ScalarPainterRGB::kSingleSampleChannel]>0))continue;
   }
   if(!CheckMaterial(child.pMaterial,mixed,overrideUnits,cutoff,error))return false;
  }
  return true;
 }
 return !material->GetEmitter() || CheckEmitter(*material->GetEmitter(),mixed,overrideUnits,cutoff,error);
}
bool CheckObject(const IObject& object,bool mixed,bool overrideUnits,Scalar cutoff,std::string& error) {
 if(!CheckMaterial(object.GetMaterial(),mixed,overrideUnits,cutoff,error))return false;
 // A material-less CSG surface inherits the selected operand's material.
 if(!object.GetMaterial()) if(const auto* csg=dynamic_cast<const CSGObject*>(&object)) {
  for(const IObject* operand:{csg->GetOperandA(),csg->GetOperandB()})
   if(operand && !CheckObject(*operand,mixed,overrideUnits,-1,error))return false;
 }
 return true;
}
}
bool BlackBodyPainter::ValidateEmissionPainter(const IPainter& painter,bool mixed,bool overrideUnits,Scalar cutoff,std::string& error) {
 error.clear();
 if((!mixed || overrideUnits) && cutoff<0) return true;
 std::vector<const BlackBodyPainter*> found;std::unordered_set<const IPainter*> visited;
 if(!GatherBlackBodies(painter,found,visited)) {error="unsupported physical painter classification for thermal emission preflight";return false;}
 for(const auto* bb:found) {
  if(!(bb->scale>0)) continue;
  if(!bb->temperaturePainter && (!(bb->temperature>0) || !std::isfinite(bb->temperature) ||
     (bb->version2 && (bb->temperature<50 || bb->temperature<bb->cutoffKelvin)))) continue;
  if(cutoff>=0 && (!bb->version2 || bb->cutoffKelvin!=cutoff)) {
   error="particle area-light emission requires blackbody cutoff_kelvin == area_light_min_temperature_k";return false;
  }
  if(mixed && !overrideUnits && !bb->normalize && !bb->UsesPerNanometer()) {
   error="active unnormalized per_meter blackbody cannot be co-rendered with a multichannel thermal medium; use units per_nm or the preview uplift override";return false;
  }
 }
 return true;
}
bool BlackBodyPainter::ValidateAreaLightMaterial( const IGeometry* geometry, const IMaterial* material, std::string& error )
{
	const auto* cloud = dynamic_cast<const SimulatedPointsGeometry*>(geometry);
	if( !cloud || !cloud->CanBeAreaLight() || !material ) return true;
	if( material->GetEmitter() && cloud->SourceOptions().colorAttribute != cloud->SourceOptions().temperatureAttribute ) {
		error = "particle area light requires color_attribute to name the same Kelvin field as temperature_attribute";
		return false;
	}
	return CheckMaterial( material, false, false, cloud->AreaLightMinimumTemperatureK(), error );
}
bool BlackBodyPainter::ValidateSceneEmission(const IScene& scene,bool overrideUnits,std::string& error) {
 struct Objects : IEnumCallback<IObject> {
  std::vector<const IObject*> visible;
  bool operator()(const IObject& object) override {if(object.IsWorldVisible())visible.push_back(&object);return true;}
 } objects;
 if(scene.GetObjects())scene.GetObjects()->EnumerateObjects(objects);
 const auto thermal=[](const IMedium* medium) {return medium && dynamic_cast<const MultichannelHeterogeneousMedium*>(medium) && medium->IsFireMedium();};
 bool mixed=thermal(scene.GetGlobalMedium());
 for(const IObject* object:objects.visible)mixed=mixed || thermal(object->GetInteriorMedium());
 for(const IObject* object:objects.visible) {
  if(!ValidateAreaLightMaterial(object->GetGeometry(),object->GetMaterial(),error))return false;
  if(mixed && !overrideUnits && !CheckObject(*object,mixed,overrideUnits,-1,error))return false;
 }
 if(mixed && !overrideUnits && scene.GetGlobalRadianceMap()) {
  if(const auto* environment=dynamic_cast<const RadianceMap*>(scene.GetGlobalRadianceMap())) {
   if(environment->GetScale()>0 && !ValidateEmissionPainter(environment->GetPainter(),true,false,-1,error))return false;
  } else if(!dynamic_cast<const HosekWilkieSpectralRadianceMap*>(scene.GetGlobalRadianceMap())) {
   error="unsupported environment classification for thermal emission preflight";return false;
  }
 }
 error.clear();return true;
}
