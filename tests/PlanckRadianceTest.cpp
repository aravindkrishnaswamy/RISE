//////////////////////////////////////////////////////////////////////
//
//  PlanckRadianceTest.cpp - Numeric gates for the absolute Planck kernel
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <type_traits>
#include <cstddef>
#include <algorithm>
#include "../src/Library/Painters/BlackBodyPainter.h"
#include "../src/Library/Painters/UVTransformPainter.h"
#include "../src/Library/Painters/CheckerPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Scene.h"
#include "../src/Library/Materials/HeterogeneousMedium.h"
#include "../src/Library/Rendering/RadianceMap.h"
#include "../src/Library/Rendering/HyperspectralRadiometricRasterizer.h"
#include "../src/Library/Managers/ObjectManager.h"
#include "../src/Library/Objects/Object.h"
#include "../src/Library/Objects/CSGObject.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/LambertianLuminaireMaterial.h"
#include "../src/Library/Materials/MixMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Utilities/Reference.h"
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <fstream>
#include "TestTempDir.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IPainterManager.h"
#include "../src/Library/Interfaces/IScalarPainterManager.h"

#include "../src/Library/RISE_API.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Utilities/PlanckRadiance.h"

using namespace RISE;

namespace
{
	int failures = 0;

	void Check( const bool condition, const char* message )
	{
		if( !condition ) {
			++failures;
			std::cerr << "FAIL: " << message << std::endl;
		}
	}

	bool IsFiniteBits( const Scalar value )
	{
		static_assert( sizeof(Scalar) == sizeof(std::uint64_t),
			"Planck gates require binary64 Scalar" );
		std::uint64_t bits = 0;
		std::memcpy( &bits, &value, sizeof(bits) );
		return ( bits & UINT64_C(0x7ff0000000000000) ) !=
			UINT64_C(0x7ff0000000000000);
	}

	bool IsRelativeClose( const Scalar actual, const Scalar expected, const Scalar tolerance )
	{
		return IsFiniteBits( actual ) && IsFiniteBits( expected ) &&
			std::fabs( actual - expected ) <= tolerance * std::fabs( expected );
	}

	// Give the legacy one-past-end lookup a deterministic nonzero guard value.
	// The production packet still sees exactly num_freq valid bins; the extra
	// allocation exists only so this boundary regression is observable without
	// relying on allocator contents.
	class GuardedSpectralPacket : public SpectralPacket
	{
	public:
		GuardedSpectralPacket(
			const Scalar wavelengthBegin,
			const Scalar wavelengthEnd,
			const unsigned int frequencyCount ) :
			SpectralPacket( wavelengthBegin, wavelengthEnd, frequencyCount )
		{
			GlobalLog()->PrintDelete( amplitudes, __FILE__, __LINE__ );
			delete [] amplitudes;
			amplitudes = new Scalar[num_freq + 1];
			GlobalLog()->PrintNew( amplitudes, __FILE__, __LINE__, "guarded amplitudes" );
			for( unsigned int i=0; i<num_freq; ++i ) {
				amplitudes[i] = Scalar(i + 1);
			}
			amplitudes[num_freq] = 12345.0;
		}
	};

	Scalar IntegratePlanckOverWavelengthNM( const Scalar temperatureKelvin )
	{
		// Composite Simpson integration in log(lambda). This covers the
		// effectively infinite wavelength domain without concentrating samples
		// in the long Rayleigh-Jeans tail. Since lambda=exp(u), d lambda=lambda du.
		static const Scalar lowerNM = 1e-3;
		static const Scalar upperNM = 1e8;
		static const unsigned int intervals = 2000;
		const Scalar lowerU = std::log( lowerNM );
		const Scalar upperU = std::log( upperNM );
		const Scalar deltaU = ( upperU - lowerU ) / intervals;

		auto integrand = [temperatureKelvin]( const Scalar u ) {
			const Scalar wavelengthNM = std::exp( u );
			return PlanckSpectralRadianceNM( wavelengthNM, temperatureKelvin ) * wavelengthNM;
		};

		Scalar sum = integrand( lowerU ) + integrand( upperU );
		for( unsigned int i=1; i<intervals; ++i ) {
			sum += ( i % 2 == 0 ? 2.0 : 4.0 ) * integrand( lowerU + i * deltaU );
		}
		return sum * deltaU / 3.0;
	}
}

static void TestPinnedPointAnchor()
{
	const Scalar actual = PlanckSpectralRadianceNM( 500.0, 1800.0 );
	const Scalar expected = 0.43477836;
	std::cout << "B(500 nm, 1800 K) = " << actual << std::endl;
	Check( IsRelativeClose( actual, expected, 1e-8 ),
		"B(500 nm, 1800 K) matches the pinned per-nm radiance anchor" );
}

static void TestStefanBoltzmannIntegralIdentity()
{
	static const Scalar stefanBoltzmann = 5.670374419e-8;
	static const Scalar temperatureKelvin = 1800.0;
	const Scalar integratedExitance = PI * IntegratePlanckOverWavelengthNM( temperatureKelvin );
	const Scalar expected = stefanBoltzmann * std::pow( temperatureKelvin, 4.0 );
	std::cout << "pi integral(B dlambda) = " << integratedExitance
		<< ", sigma T^4 = " << expected << std::endl;
	Check( IsRelativeClose( integratedExitance, expected, 1e-8 ),
		"pi integral(B dlambda) matches sigma T^4" );
}

static void TestNonPositivePhysicalInputs()
{
	Check( PlanckSpectralRadianceNM( 0.0, 1800.0 ) == 0.0,
		"zero wavelength returns zero" );
	Check( PlanckSpectralRadianceNM( -500.0, 1800.0 ) == 0.0,
		"negative wavelength returns zero" );
	Check( PlanckSpectralRadianceNM( 500.0, 0.0 ) == 0.0,
		"zero temperature returns zero" );
	Check( PlanckSpectralRadianceNM( 500.0, -1800.0 ) == 0.0,
		"negative temperature returns zero" );
}

static void TestNonFiniteComparisonCannotPass()
{
	std::uint64_t nanBits = UINT64_C(0x7ff8000000000000);
	Scalar quietNaN = 0.0;
	std::memcpy( &quietNaN, &nanBits, sizeof(quietNaN) );
	Check( !IsRelativeClose( quietNaN, 1.0, 1e-8 ),
		"numeric gate rejects NaN under fast-math" );
}

static RayIntersectionGeometric MakeDummyIntersection()
{
	return RayIntersectionGeometric( Ray(), nullRasterizerState );
}

// The painter follows master's legacy constants and per-metre exitance
// convention (SpectralPainterScaleTest pins it); the fire medium instead
// calls the shared PlanckSpectralRadianceNM kernel directly.
static Scalar LegacyPainterExitancePerMetre( const Scalar T, const Scalar lambdaMetres )
{
	const Scalar c = 2.99792458e8, h = 6.6260755e-34, k = 1.380658e-23;
	const Scalar C1 = TWO_PI * h * c * c;
	const Scalar C2 = ( h * c ) / k;
	return C1 / std::pow( lambdaMetres, 5.0 ) / ( std::exp( C2 / ( lambdaMetres * T ) ) - 1.0 );
}

static void TestBlackBodyPainterBoundaryAndNormalization()
{
	const RayIntersectionGeometric ri = MakeDummyIntersection();

	IPainter* absolutePainter = 0;
	Check( RISE_API_CreateBlackBodyPainter(
		&absolutePainter, 1800.0, 400.0, 700.0, 3, false, 2.0 ) && absolutePainter,
		"absolute blackbody painter is created" );
	if( absolutePainter ) {
		const Scalar expected = 2.0 * LegacyPainterExitancePerMetre( 1800.0, 500.0e-9 );
		Check( IsRelativeClose( absolutePainter->GetColorNM( ri, 500.0 ), expected, 1e-12 ),
			"blackbody painter uses master's legacy-constant per-metre exitance" );
		const SpectralPacket spectrum = absolutePainter->GetSpectrum( ri );
		Check( IsRelativeClose( spectrum.ValueAtNM( 500.0 ), expected, 1e-12 ),
			"blackbody packet uses the same legacy-constant exitance convention" );
		absolutePainter->release();
	}

	// Master's painter normalises at the Wien peak 0.0029 / T metres.
	static const Scalar legacyWienNMKelvin = 2.9e6;
	const Scalar temperature = legacyWienNMKelvin / 500.0;
	IPainter* normalizedPainter = 0;
	Check( RISE_API_CreateBlackBodyPainter(
		&normalizedPainter, temperature, 400.0, 700.0, 3, true, 2.0 ) && normalizedPainter,
		"normalized blackbody painter is created" );
	if( normalizedPainter ) {
		const Scalar expectedPeak = 2.0;
		Check( IsRelativeClose( normalizedPainter->GetColorNM( ri, 500.0 ), expectedPeak, 1e-12 ),
			"normalized GetColorNM preserves the authored peak scale" );
		SpectralPacket spectrum = normalizedPainter->GetSpectrum( ri );
		Check( IsRelativeClose( spectrum.ValueAtNM( 500.0 ), expectedPeak, 1e-12 ),
			"normalized GetSpectrum agrees with GetColorNM at a packet bin" );

		normalizedPainter->RegenerateData();
		normalizedPainter->RegenerateData();
		Check( IsRelativeClose( normalizedPainter->GetColorNM( ri, 500.0 ), expectedPeak, 1e-12 ),
			"repeated regeneration does not attenuate normalized GetColorNM" );
		spectrum = normalizedPainter->GetSpectrum( ri );
		Check( IsRelativeClose( spectrum.ValueAtNM( 500.0 ), expectedPeak, 1e-12 ),
			"repeated regeneration does not attenuate normalized GetSpectrum" );
		normalizedPainter->release();
	}

	const GuardedSpectralPacket guardedSpectrum( 400.0, 700.0, 3 );
	// Master's convention (pinned by SpectralPainterScaleTest): the upper endpoint is included in the last bin.
	Check( guardedSpectrum.ValueAtNM( 700.0 ) == 3.0,
		"spectral packet upper endpoint is inside its last stored bin" );

	const GuardedSpectralPacket roundoffSpectrum( 0.0, 0.1, 3 );
	const Scalar lastInteriorWavelength = std::nextafter( 0.1, 0.0 );
	Check( roundoffSpectrum.ValueAtNM( lastInteriorWavelength ) == 3.0,
		"spectral packet clamps a rounded last-bin index" );
}

static void TestSpectralPacketAssignmentUpdatesRange()
{
	SpectralPacket destination( 0.0, 10.0, 2 );
	SpectralPacket source( 0.0, 20.0, 2 );
	source.SetAtIndex( 0, 1.0 );
	source.SetAtIndex( 1, 2.0 );
	destination = source;

	const bool spacingUpdated = destination.deltaLambda() == 10.0;
	Check( spacingUpdated,
		"spectral packet assignment updates spacing when the range changes" );
	if( spacingUpdated ) {
		Check( destination.ValueAtNM( 15.0 ) == 2.0,
			"assigned spectral packet indexes the copied range" );
	}

	const SpectralPacket& destinationAlias = destination;
	const SpectralPacket& selfAssignmentResult = ( destination = destinationAlias );
	Check( &selfAssignmentResult == &destination,
		"spectral packet self-assignment returns the original packet" );
	Check( destination.ValueAtNM( 15.0 ) == 2.0,
		"spectral packet self-assignment preserves amplitudes" );

	VisibleSpectralPacket fixedPacket;
	fixedPacket.SetIndex( 0, 7.0 );
	const VisibleSpectralPacket& fixedPacketAlias = fixedPacket;
	const VisibleSpectralPacket& fixedSelfAssignmentResult =
		( fixedPacket = fixedPacketAlias );
	Check( &fixedSelfAssignmentResult == &fixedPacket,
		"fixed spectral packet self-assignment returns the original packet" );
	Check( fixedPacket.ValueAtNM( 380 ) == 7.0,
		"fixed spectral packet self-assignment preserves amplitudes" );
	// Master's convention (pinned by SpectralPainterScaleTest): 780 nm belongs to the last bin.
	fixedPacket.SetIndex( 39, 5.0 );
	Check( fixedPacket.ValueAtNM( 780 ) == 5.0,
		"fixed spectral packet upper endpoint is inside its last stored bin" );
}


class TemperatureField : public virtual IScalarPainter, public Implementation::Reference {
public:
 Scalar value = 1200;
 ScalarTriple GetValuesAt(const RayIntersectionGeometric& ri) const override { return ScalarTriple(value + ri.ptIntersection.x); }
 bool ReadsWorldPosition() const override { return true; }
 unsigned int GetPathDependence() const override { return 2u; }
};
static Scalar ReferenceExitance(const void* context, Scalar nm) {
 return PI * PlanckSpectralRadianceNM(nm,*static_cast<const Scalar*>(context));
}
static void TestV2BlackBody() {
 using Implementation::BlackBodyPainter;
 TemperatureField* field=new TemperatureField;
 BlackBodyPainter* nm=new BlackBodyPainter(1200,400,700,3,false,1,field,true,500);
 BlackBodyPainter* metre=new BlackBodyPainter(1200,400,700,3,false,1,field,false,500);
 auto ri=MakeDummyIntersection(); ri.ptIntersection.x=73.15;
 const Scalar temp=1273.15, expected=ReferenceExitance(&temp,500);
 Check(IsRelativeClose(nm->GetColorNM(ri,500),expected,2e-13),"V2 SI per_nm dynamic temperature oracle");
 Check(IsRelativeClose(nm->GetRadianceNM(ri,500),expected,2e-13),"V2 spectral radiance uses identical SI exitance");
 Check(IsRelativeClose(nm->GetSpectrum(ri).ValueAtNM(500),expected,2e-13),"V2 packet respects dynamic temperature and units");
 Check(IsRelativeClose(metre->GetColorNM(ri,500),expected*1e9,2e-13),"V2 per_meter conversion exactly1e9");
 Check(nm->ReadsWorldPosition() && nm->GetPathDependence()==2u && nm->IsSpectrallyDefined(),"V2 scalar dependency flags forward");
 ri.ptIntersection.x=0;
 for(Scalar t:{0.,-1.,49.99,499.99}) {
  field->value=t;
  const auto color=nm->GetColor(ri),radiance=nm->GetRadianceColor(ri);
  Check(nm->GetColorNM(ri,500)==0 && nm->GetRadianceNM(ri,500)==0 && nm->GetSpectrum(ri).ValueAtNM(500)==0 &&
    color[0]==0 && color[1]==0 && color[2]==0 && radiance[0]==0 && radiance[1]==0 && radiance[2]==0,
    "V2 all five accessors enforce cutoff and positive temperature");
 }
 std::uint64_t bits=UINT64_C(0x7ff8000000000000); std::memcpy(&field->value,&bits,sizeof(bits));
 Check(nm->GetColorNM(ri,500)==0 && nm->GetColor(ri)[0]==0 && nm->GetRadianceColor(ri)[0]==0 && nm->GetSpectrum(ri).ValueAtNM(500)==0,
  "V2 NaN temperature becomes zero across all accessors");
 bits=UINT64_C(0x7ff0000000000000);std::memcpy(&field->value,&bits,sizeof(bits));
 Check(nm->GetColorNM(ri,500)==0 && nm->GetRadianceNM(ri,500)==0 && nm->GetColor(ri)[0]==0 && nm->GetRadianceColor(ri)[0]==0 && nm->GetSpectrum(ri).ValueAtNM(500)==0,
  "V2 infinite temperature becomes zero across all accessors");
 field->value=500;
 Check(nm->GetColorNM(ri,500)>0,"V2 cutoff endpoint remains active");
 nm->release();metre->release();
 BlackBodyPainter* lut=new BlackBodyPainter(1200,380,780,40,false,1,field,true,0);
 field->value=49.99;
 Check(lut->GetColorNM(ri,100000)==0 && lut->GetSpectrum(ri).ValueAtNM(500)==0 && lut->GetRadianceColor(ri)[0]==0,"V2 50 K guard is independent of authored cutoff");
 double worst=0;
 for(unsigned i=0;i<350;++i) {
  const Scalar t=50*std::pow(400.0,(i+.37)/350); field->value=t;
  for(bool source:{false,true}) {
   const auto actual=source?lut->GetRadianceColor(ri):lut->GetColor(ri);
   const auto reference=Implementation::ProjectPhysicalSpectrumToRGB(&ReferenceExitance,&t,source);
   const Scalar norm=std::max({std::abs(reference[0]),std::abs(reference[1]),std::abs(reference[2])});
   for(unsigned c=0;c<3;++c) if(norm>0) worst=std::max(worst,std::abs(actual[c]-reference[c])/norm);
  }
 }
 Check(worst<0.000018,"V2 both log-XYZ LUTs and direct fallback agree within0.0018percent");
 std::cout<<"V2 maximum RGB projection relative error: "<<worst<<'\n';
 lut->release();field->release();
}

class UnknownPhysicalPainter : public Implementation::UniformColorPainter {
public:
 UnknownPhysicalPainter():UniformColorPainter(RISEPel(1)) {}
 bool IsSpectrallyDefined() const override {return true;}
};
static void TestEmissionUnitPolicy() {
 using namespace Implementation;
 auto* perMeter=new BlackBodyPainter(1200,380,780,40,false,1);
 auto* perNM=new BlackBodyPainter(1200,380,780,40,false,1,nullptr,true,500);
 auto* normalized=new BlackBodyPainter(1200,380,780,40,true,1,nullptr,false,500);
 auto* checker=new CheckerPainter(1,*perNM,*perMeter);
 auto* wrapped=new UVTransformPainter(*checker,.1,.2,.3,2,2);
 std::string error;
 auto* unknown=new UnknownPhysicalPainter;
 Check(!BlackBodyPainter::ValidateEmissionPainter(*unknown,true,false,-1,error),"unclassified physical painter fails closed during mixed units validation");
 unknown->release();
 Check(!BlackBodyPainter::ValidateEmissionPainter(*perMeter,true,false,-1,error),"mixed thermal medium refuses legacy per-meter blackbody");
 Check(!BlackBodyPainter::ValidateEmissionPainter(*wrapped,true,false,-1,error),"mixed thermal medium refuses nested per-meter blackbody");
 Check(BlackBodyPainter::ValidateEmissionPainter(*wrapped,true,true,-1,error),"explicit preview override permits per-meter emission");
 Check(BlackBodyPainter::ValidateEmissionPainter(*perNM,true,false,500,error),"per-nm matching-cutoff blackbody accepted");
 Check(!BlackBodyPainter::ValidateEmissionPainter(*perNM,false,false,501,error),"particle light cutoff mismatch refused");
 Check(BlackBodyPainter::ValidateEmissionPainter(*normalized,true,false,500,error),"normalized per-meter blackbody has no unit mismatch");
 auto* scene=new Scene;
 auto* carbon=new UniformScalarPainter(.001);
 auto* temperature=new UniformScalarPainter(1200);
 IPhaseFunction* phase=nullptr;RISE_API_CreateIsotropicPhaseFunction(&phase);
 auto* medium=new MultichannelHeterogeneousMedium(*carbon,*temperature,2,2,2,
  Point3(0,0,0),Point3(1,1,1),1,.26,1800,.1,.5,8.7,1.2,.6,.6,*phase);
 Check(medium->IsValid(),"mixed units thermal fixture valid");
 scene->SetGlobalMedium(medium);
 auto* environment=new RadianceMap(*wrapped,1);
 scene->SetGlobalRadianceMap(environment);
 Check(!BlackBodyPainter::ValidateSceneEmission(*scene,false,error),"mixed units scene traverses thermal medium and nested environment painter");
 Check(BlackBodyPainter::ValidateSceneEmission(*scene,true,error),"mixed units scene permits explicit preview override");
 auto* legacyScene=new Scene;legacyScene->SetGlobalRadianceMap(environment);
 Check(BlackBodyPainter::ValidateSceneEmission(*legacyScene,false,error),"legacy per-meter scene remains accepted without thermal medium");
 legacyScene->release();
 auto* objectScene=new Scene;objectScene->SetGlobalMedium(medium);
 auto* objects=new ObjectManager(false,false,4,8);objectScene->SetObjectManager(objects);
 auto* geometry=new SphereGeometry(1);auto* object=new Object(geometry);
 auto* base=new LambertianMaterial(*perNM);
 auto* luminaire=new LambertianLuminaireMaterial(*wrapped,1,*base);
 const IMaterial* children[]={luminaire};const IScalarPainter* weights[]={temperature};
 auto* mix=new MixMaterial(children,weights,nullptr,1,nullptr);
 object->AssignMaterial(*mix);object->FinalizeTransformations();objects->AddItem(object,"mixed_emitter");
 Check(!BlackBodyPainter::ValidateSceneEmission(*objectScene,false,error),"mixed units validation traverses effective mix-material emission");
 object->SetWorldVisible(false);
 Check(BlackBodyPainter::ValidateSceneEmission(*objectScene,false,error),"hidden emitter is inactive in mixed units validation");
 object->SetWorldVisible(true);
 auto* other=new Object(geometry);other->AssignMaterial(*base);other->FinalizeTransformations();objects->AddItem(other,"other");
 auto* csg=new CSGObject(CsgOpFromChar('u'));Check(csg->AssignObjects(object,other),"mixed units CSG fixture binds");objects->AddItem(csg,"union");
 Check(!BlackBodyPainter::ValidateSceneEmission(*objectScene,false,error),"mixed units validation traverses inherited CSG operand emission");
 csg->AssignMaterial(*base);
 Check(BlackBodyPainter::ValidateSceneEmission(*objectScene,false,error),"CSG material override removes inactive operand emitter");
 csg->release();other->release();object->release();geometry->release();mix->release();luminaire->release();base->release();objects->release();objectScene->release();
 environment->release();medium->release();phase->release();carbon->release();temperature->release();scene->release();
 wrapped->release();checker->release();perMeter->release();perNM->release();normalized->release();
}

template<typename T, typename = void>
struct HasAreaLightMethod : std::false_type {};
template<typename T>
struct HasAreaLightMethod<T, std::void_t<decltype(&T::SampleAreaLightPoint)>> : std::true_type {};

template<typename T, typename = void>
struct VersionGate
{
	static bool CheckLayoutAndRefusal( IJob& ) { return false; }
};
template<typename T>
struct VersionGate<T, std::void_t<decltype(T::version)>>
{
	static bool CheckLayoutAndRefusal( IJob& job )
	{
		// The leading version is the struct's current layout, pinned per struct (points options:
		// 2 since Phase 3's multiplicity fields); the next one is unknown and must be refused.
		constexpr std::uint32_t current = std::is_same_v<T,BlackBodyPainterV2Options> ? 1u : 2u;
		T options;
		if( offsetof(T,version) != 0 || options.version != current ) return false;
		options.version = current + 1;
		auto refused = []( auto add ) {
			std::string diag;
			auto* old = g_cstFinalizeDiagSink;
			g_cstFinalizeDiagSink = &diag;
			const bool accepted = add();
			g_cstFinalizeDiagSink = old;
			return !accepted && diag.find("version") != std::string::npos;
		};
		if constexpr (std::is_same_v<T,BlackBodyPainterV2Options>) {
			return refused( [&] { return job.AddBlackBodyPainterV2("future",options); } );
		} else {
			return refused( [&] { return job.AddSimulatedPointsGeometryV2("future",nullptr,options); } )
				&& refused( [&] { return job.AddSimulatedPointsGeometryFromSimulationV2("future",nullptr,options); } );
		}
	}
};

static void TestV2JobAndParser() {
 IJobPriv* job=nullptr;Check(RISE_CreateJobPriv(&job) && job,"V2 API test job created");
 if(!job)return;
 Check(!HasAreaLightMethod<IObject>::value,"particle sampling must leave the public IObject vtable unchanged");
 Check(VersionGate<BlackBodyPainterV2Options>::CheckLayoutAndRefusal(*job),"leading blackbody options version and unknown-version refusal");
 Check(VersionGate<SimulatedPointsGeometryV2Options>::CheckLayoutAndRefusal(*job),"leading points options version and both unknown-version refusals");
 auto* temperature=new TemperatureField;temperature->value=1200;
 job->GetScalarPainters()->AddItem(temperature,"temperature");
 BlackBodyPainterV2Options options;options.temperaturePainter="temperature";options.cutoffKelvin=500;
 Check(job->AddBlackBodyPainterV2("api_bb",options),"V2 public job method creates dynamic per-nm blackbody");
 auto* apiPainter=job->GetPainters()->GetItem("api_bb");
 auto ri=MakeDummyIntersection();const Scalar t=1200;
 if(apiPainter)Check(IsRelativeClose(apiPainter->GetRadianceNM(ri,500),ReferenceExitance(&t,500),2e-13),"V2 public job units default to per_nm");
 options.units="invalid";Check(!job->AddBlackBodyPainterV2("invalid_units",options),"V2 API rejects unknown units");
 options.units="per_nm";options.cutoffKelvin=std::numeric_limits<double>::quiet_NaN();
 Check(!job->AddBlackBodyPainterV2("nan_cutoff",options),"V2 API rejects NaN cutoff");
 options.temperature=std::numeric_limits<double>::infinity();options.cutoffKelvin=500;
 Check(!job->AddBlackBodyPainterV2("infinite_temperature",options),"V2 API rejects infinite fallback temperature");
 options.temperature=6500;
 options.units="per_nm";options.cutoffKelvin=-1;Check(!job->AddBlackBodyPainterV2("invalid_cutoff",options),"V2 API rejects negative cutoff");
 options.cutoffKelvin=500;options.temperaturePainter="missing";Check(!job->AddBlackBodyPainterV2("missing_temperature",options),"V2 API rejects unresolved scalar temperature");
 temperature->release();job->release();
 const auto root=std::filesystem::path(TestSupport::ScratchRunDir("rise_planck_v2_","parser"));
 std::filesystem::create_directories(root);
 unsigned serial=0;
 const auto load=[&](const std::string& body) {
  const auto path=root/(std::to_string(serial++)+".RISEscene");
  {std::ofstream out(path);out<<"RISE ASCII SCENE 7\n\n"<<body;}
  IJobPriv* parsed=nullptr;RISE_CreateJobPriv(&parsed);
  if(parsed && !parsed->LoadAsciiSceneViaCst(path.string().c_str())) {parsed->release();parsed=nullptr;}
  return parsed;
 };
 // The parser has one normalization default, including a units-only upgrade.
 for( const std::string units : {"", " units per_nm\n", " units per_meter\n"} ) {
	const std::string header = "blackbody_painter\n{\n name bb\n temperature 5500\n" + units;
	auto* implicit = load(header + "}\n");
	auto* on = load(header + " normalize TRUE\n}\n");
	auto* off = load(header + " normalize FALSE\n}\n");
	const auto radiance = [&]( IJobPriv* j ) {
		const auto* p = j ? j->GetPainters()->GetItem("bb") : nullptr;
		return p ? p->GetRadianceNM(ri,500) : 0;
	};
	Check(radiance(implicit)>0 && radiance(implicit)==radiance(on) && radiance(implicit)!=radiance(off),
		"omitting normalize keeps V1's TRUE default with and without V2 units");
	safe_release(implicit);
	safe_release(on);
	safe_release(off);
 }
 auto* legacy=load("blackbody_painter\n{\n name bb\n temperature 1200\n normalize FALSE\n}\n");
 Check(legacy!=nullptr,"legacy blackbody parser still loads");
 if(legacy) {
  const auto* bb=dynamic_cast<const Implementation::BlackBodyPainter*>(legacy->GetPainters()->GetItem("bb"));
  Check(bb && !bb->IsVersion2() && IsRelativeClose(bb->GetColorNM(ri,500),LegacyPainterExitancePerMetre(1200,500e-9),1e-12),"no authored V2 parameter retains legacy constants and per-meter units");
  legacy->release();
 }
 const std::string prefix="scalar_painter\n{\n name temperature\n value 1200\n}\nblackbody_painter\n{\n name bb\n temperature_painter temperature\n normalize FALSE\n cutoff_kelvin 500\n";
 auto* parsed=load(prefix+"}\n");
 Check(parsed!=nullptr,"temperature_painter dispatches blackbody parser to V2");
 if(parsed) {
  const auto* bb=dynamic_cast<const Implementation::BlackBodyPainter*>(parsed->GetPainters()->GetItem("bb"));
  Check(bb && bb->IsVersion2() && bb->UsesPerNanometer() && IsRelativeClose(bb->GetColorNM(ri,500),ReferenceExitance(&t,500),2e-13),"V2 parser default units match SI per-nm oracle");
  parsed->release();
 }
 parsed=load(prefix+" units invalid\n}\n");Check(!parsed,"V2 parser rejects unknown units");safe_release(parsed);
 parsed=load("blackbody_painter\n{\n name bb\n temperature 1200\n units per_nm\n normalize FALSE\n}\n");
 Check(parsed!=nullptr,"units alone selects V2 without temperature painter");safe_release(parsed);
 parsed=load("film\n{\n width 1\n height 1\n}\n"
  "orthographic_camera\n{\n location 0 0 2\n lookat 0 0 0\n up 0 1 0\n viewport_scale 2 2\n exposure 0\n}\n"
  "blackbody_painter\n{\n name bb\n temperature 1200\n normalize FALSE\n}\n"
  "standard_shader\n{\n name global\n shaderop DefaultPathTracing\n}\n"
  "pathtracing_pel_rasterizer\n{\n samples 1\n oidn_denoise FALSE\n radiance_map bb\n radiance_scale 1\n}\n");
 Check(parsed!=nullptr,"mixed-unit render preflight fixture loads");
 if(parsed) {
  using namespace Implementation;
  Check(parsed->Rasterize(),"legacy per-meter render without thermal medium remains accepted");
  auto* carbon=new UniformScalarPainter(.001);auto* kelvin=new UniformScalarPainter(1200);
  IPhaseFunction* phase=nullptr;RISE_API_CreateIsotropicPhaseFunction(&phase);
  auto* medium=new MultichannelHeterogeneousMedium(*carbon,*kelvin,2,2,2,
   Point3(0,0,0),Point3(1,1,1),1,.26,1800,.1,.5,8.7,1.2,.6,.6,*phase);
  parsed->GetScene()->SetGlobalMedium(medium);
  Check(!parsed->Rasterize(),"Job render preflight refuses active mixed-unit emission");
  HyperspectralRadiometricConfig config;config.wavelengthsNm={500};config.samplesPerPixel=1;
  config.outputPrefix=(root/"unit-policy").string();
  Check(parsed->SetHyperspectralRadiometricRasterizer(config),"mixed-unit hyperspectral fixture installs");
  auto* raster=dynamic_cast<HyperspectralRadiometricRasterizer*>(parsed->GetRasterizer());
  std::vector<double> wavelengths;std::string error;
  Check(raster && !raster->ValidateSceneAndConfig(*parsed->GetScene(),wavelengths,error) &&
   error.find("per_meter")!=std::string::npos,"hyperspectral preflight diagnoses per-meter thermal mix");
  config.allowRGBUpliftSources=true;
  Check(parsed->SetHyperspectralRadiometricRasterizer(config),"preview override hyperspectral fixture installs");
  raster=dynamic_cast<HyperspectralRadiometricRasterizer*>(parsed->GetRasterizer());
  Check(raster && raster->ValidateSceneAndConfig(*parsed->GetScene(),wavelengths,error),"hyperspectral preview override permits mixed units");
  medium->release();phase->release();carbon->release();kelvin->release();parsed->release();
 }
 std::filesystem::remove_all(root);
}

int main()
{
 TestV2JobAndParser();
 TestEmissionUnitPolicy();
	TestV2BlackBody();
	std::cout << std::setprecision( std::numeric_limits<Scalar>::max_digits10 );
	TestPinnedPointAnchor();
	TestStefanBoltzmannIntegralIdentity();
	TestNonPositivePhysicalInputs();
	TestNonFiniteComparisonCannotPass();
	TestBlackBodyPainterBoundaryAndNormalization();
	TestSpectralPacketAssignmentUpdatesRange();
	if( failures == 0 ) {
		std::cout << "All Planck radiance tests passed." << std::endl;
	}
	return failures == 0 ? 0 : 1;
}
