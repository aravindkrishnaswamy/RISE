//////////////////////////////////////////////////////////////////////
//
//  VolumeEmissionNEETest.cpp - Phase-B gate 2 numeric regressions.
//
//  Gates the shared visible-band quadrature, exact emission-bin ownership,
//  support-safe two-level CDF, labeled multi-medium density, and the
//  standalone spectral volume-NEE estimator before MIS activation.
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/Interfaces/IContinuationClosure.h"
#include "../src/Library/Lights/LightSampler.h"
#include "../src/Library/Materials/HeterogeneousMedium.h"
#include "../src/Library/Materials/NullBoundaryMaterial.h"
#include "../src/Library/Materials/GGXMaterial.h"
#include "../src/Library/Materials/CoatedMaterial.h"
#include "../src/Library/Materials/HairMaterial.h"
#include "../src/Library/Materials/DielectricMaterial.h"
#include "../src/Library/Materials/RoughDielectricMaterial.h"
#include "../src/Library/Materials/MixMaterial.h"
#include "../src/Library/Materials/LambertianMaterial.h"
#include "../src/Library/Materials/IsotropicPhongMaterial.h"
#include "../src/Library/Materials/OrenNayarMaterial.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Utilities/StabilityConfig.h"
#include "../src/Library/Utilities/Color/RGBSpectra.h"
#include "../src/Library/Utilities/EquiangularSampler.h"
#include "../src/Library/Utilities/GaussLegendreQuadrature.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/MISWeights.h"
#include "../src/Library/Utilities/PlanckRadiance.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/Reference.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE
{
	bool RISE_CreateJobPriv( IJobPriv** ppi );
}

namespace
{
	int passed = 0;
	int failed = 0;
	unsigned int fixtureSerial = 0;

	void Check( const bool condition, const char* label )
	{
		if( condition ) ++passed;
		else {
			++failed;
			std::cout << "FAIL: " << label << std::endl;
		}
	}

	void CheckRelative(
		const Scalar actual,
		const Scalar expected,
		const Scalar tolerance,
		const char* label
		)
	{
		const Scalar scale = std::fmax( std::fabs(expected), Scalar(1e-300) );
		const bool ok = std::fabs(actual - expected) <= tolerance * scale;
		Check( ok, label );
		if( !ok ) std::cout << "  got " << actual << ", expected " << expected << std::endl;
	}

	std::filesystem::path FindRepoRoot()
	{
		const char* candidates[] = { ".", "..", "../..", "../../.." };
		for( const char* candidate : candidates ) {
			const std::filesystem::path root( candidate );
			if( std::filesystem::exists(root/"docs"/"FIRE_SMOKE_DESIGN.md") &&
				std::filesystem::exists(root/"src"/"Library"/"Utilities"/
					"GaussLegendreQuadrature.cpp") ) return root;
		}
		return std::filesystem::path();
	}

	std::string ReadFile( const std::filesystem::path& path )
	{
		std::ifstream input( path, std::ios::binary );
		return std::string(
			std::istreambuf_iterator<char>(input),
			std::istreambuf_iterator<char>() );
	}

	unsigned int CountOccurrences(
		const std::string& text,
		const std::string& needle
		)
	{
		unsigned int count = 0;
		std::string::size_type at = 0;
		while( (at=text.find(needle,at)) != std::string::npos ) {
			++count;
			at += needle.size();
		}
		return count;
	}

	class IsolatedCarbonPainter :
		public virtual IScalarPainter,
		public virtual Reference
	{
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			const Scalar tolerance = 1e-12;
			return ScalarTriple(
				std::fabs(ri.ptIntersection.x - 0.125) < tolerance &&
				std::fabs(ri.ptIntersection.y - 0.125) < tolerance &&
				std::fabs(ri.ptIntersection.z - 0.125) < tolerance ? 1.0 : 0.0 );
		}
		bool HasPerChannelVariation() const override { return false; }
	protected:
		~IsolatedCarbonPainter() override = default;
	};

	class RampCarbonPainter :
		public virtual IScalarPainter,
		public virtual Reference
	{
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			return ScalarTriple( 0.01 + 3.0*ri.ptIntersection.x*ri.ptIntersection.x );
		}
		bool HasPerChannelVariation() const override { return false; }
	protected:
		~RampCarbonPainter() override = default;
	};

	class ExtremeContrastCarbonPainter :
		public virtual IScalarPainter,
		public virtual Reference
	{
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			return ScalarTriple( ri.ptCoord.x < 0.5 ? 1.0e-250 : 1.0 );
		}
		bool HasPerChannelVariation() const override { return false; }
	protected:
		~ExtremeContrastCarbonPainter() override = default;
	};

	class ProbabilityUnderflowCarbonPainter :
		public virtual IScalarPainter,
		public virtual Reference
	{
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			return ScalarTriple( ri.ptCoord.x < 0.5 ? 1.0e-200 : 1.0e200 );
		}
		bool HasPerChannelVariation() const override { return false; }
	protected:
		~ProbabilityUnderflowCarbonPainter() override = default;
	};

	class OffsetStepCarbonPainter :
		public virtual IScalarPainter,
		public virtual Reference
	{
	public:
		ScalarTriple GetValuesAt( const RayIntersectionGeometric& ri ) const override
		{
			return ScalarTriple( ri.ptCoord.x < 1.0e16+8.0 ? 0.1 : 0.4 );
		}
		bool HasPerChannelVariation() const override { return false; }
	protected:
		~OffsetStepCarbonPainter() override = default;
	};

	class SpectralResponseBSDF :
		public virtual IBSDF,
		public virtual Reference
	{
	public:
		RISEPel value( const Vector3&, const RayIntersectionGeometric& ) const override
		{
			return RISEPel( 1, 1, 1 );
		}
		Scalar valueNM(
			const Vector3&,
			const RayIntersectionGeometric&,
			const Scalar nm
			) const override { return 0.25 + 0.001*nm; }
	protected:
		~SpectralResponseBSDF() override = default;
	};

	class FixedSampler : public ISampler
	{
	public:
		explicit FixedSampler( const std::vector<Scalar>& values_ ) :
		  values( values_ ), index( 0 )
		{}
		Scalar Get1D() override
		{
			const Scalar value = values[index % values.size()];
			++index;
			return value;
		}
		// Two statements: Point2( Get1D(), Get1D() ) evaluates its arguments
		// in an unspecified order, and MSVC swapped the scripted pair.
		Point2 Get2D() override { const Scalar a = Get1D(); const Scalar b = Get1D(); return Point2( a, b ); }
		unsigned int Consumed() const { return index; }
	private:
		std::vector<Scalar> values;
		unsigned int index;
	};

	class RecordingSampler : public ISampler
	{
	public:
		explicit RecordingSampler( const unsigned int seed ) :
		  rng( seed ), sampler( rng )
		{}
		Scalar Get1D() override
		{
			const Scalar value = sampler.Get1D();
			values.push_back( value );
			return value;
		}
		// Two statements: Point2( Get1D(), Get1D() ) evaluates its arguments
		// in an unspecified order, and MSVC swapped the scripted pair.
		Point2 Get2D() override { const Scalar a = Get1D(); const Scalar b = Get1D(); return Point2( a, b ); }
		const std::vector<Scalar>& Values() const { return values; }
	private:
		RandomNumberGenerator rng;
		IndependentSampler sampler;
		std::vector<Scalar> values;
	};

	std::filesystem::path WriteScene( const std::string& text )
	{
		std::ostringstream name;
		name << "rise_volume_nee_" << static_cast<int>(::getpid()) <<
			"_" << fixtureSerial++ << ".RISEscene";
		const std::filesystem::path path =
			std::filesystem::temp_directory_path() / name.str();
		std::ofstream output( path );
		output << text;
		return path;
	}

	IJobPriv* LoadScene( const std::string& text )
	{
		const std::filesystem::path path = WriteScene( text );
		IJobPriv* job = nullptr;
		const bool ok = RISE_CreateJobPriv( &job ) && job &&
			job->LoadAsciiSceneViaCst( path.string().c_str() );
		std::filesystem::remove( path );
		if( !ok ) safe_release( job );
		return ok ? job : nullptr;
	}

	IMedium* CreateUniformFire(
		const Scalar carbon,
		const Scalar temperature,
		const unsigned int resolution = 4,
		const Point3& bboxMin = Point3(0,0,0),
		const Point3& bboxMax = Point3(1,1,1),
		const Scalar sceneUnitMeters = 1.0
		)
	{
		IScalarPainter* carbonPainter = nullptr;
		IScalarPainter* temperaturePainter = nullptr;
		IMedium* medium = nullptr;
		const bool ok = RISE_API_CreateUniformScalarPainter( &carbonPainter, carbon ) &&
			RISE_API_CreateUniformScalarPainter( &temperaturePainter, temperature ) &&
			RISE_API_CreateMultichannelHeterogeneousMedium(
				&medium, *carbonPainter, *temperaturePainter,
				resolution, resolution, resolution,
				bboxMin, bboxMax, sceneUnitMeters,
				0.26, 1800.0, 0.1, 0.5, 8.7, 1.2, 0.6, 0.6 );
		safe_release( carbonPainter );
		safe_release( temperaturePainter );
		if( !ok ) safe_release( medium );
		return ok ? medium : nullptr;
	}

	void TestSharedQuadratureStructure()
	{
		std::cout << "TestSharedQuadratureStructure" << std::endl;
		const std::filesystem::path root = FindRepoRoot();
		Check( !root.empty(), "repository root found for shared-rule source gate" );
		if( root.empty() ) return;

		unsigned int nodeAnchorCount = 0;
		unsigned int weightAnchorCount = 0;
		unsigned int nodeDefinitionCount = 0;
		unsigned int weightDefinitionCount = 0;
		const std::filesystem::path library = root/"src"/"Library";
		for( const auto& entry : std::filesystem::recursive_directory_iterator(library) ) {
			if( !entry.is_regular_file() ) continue;
			const std::filesystem::path& path = entry.path();
			if( path.extension() != ".cpp" && path.extension() != ".h" ) continue;
			const std::string source = ReadFile( path );
			nodeAnchorCount += CountOccurrences(source,"0.0031239146898053");
			weightAnchorCount += CountOccurrences(source,"0.0080086141288871");
			nodeDefinitionCount += CountOccurrences(source,
				"const Scalar GaussLegendre21::Nodes");
			weightDefinitionCount += CountOccurrences(source,
				"const Scalar GaussLegendre21::Weights");
		}
		// The symmetric endpoint weight appears at both ends of the one table.
		Check( nodeAnchorCount == 1 && weightAnchorCount == 2 &&
			nodeDefinitionCount == 1 && weightDefinitionCount == 1,
			"GL21 nodes and weights have one shared definition and no copied table" );

		const std::string mediumSource = ReadFile(
			library/"Materials"/"HeterogeneousMedium.cpp" );
		const std::string lightSource = ReadFile(
			library/"Interfaces"/"ILight.h" );
		const std::string importanceSignature =
			"bool MultichannelHeterogeneousMedium::BuildThermalEmissionImportance()";
		const std::string nextFunctionSignature =
			"Scalar MultichannelHeterogeneousMedium::LookupChannel(";
		const size_t importanceBegin = mediumSource.find(importanceSignature);
		const size_t importanceEnd = importanceBegin == std::string::npos ?
			std::string::npos : mediumSource.find(nextFunctionSignature,importanceBegin);
		const std::string importanceSource = importanceBegin != std::string::npos &&
			importanceEnd != std::string::npos ?
			mediumSource.substr(importanceBegin,importanceEnd-importanceBegin) : std::string();
		Check( !importanceSource.empty() && CountOccurrences(importanceSource,
			"GaussLegendre21::IntegrateVisibleBand(") == 1,
			"thermal-emission importance calls the shared visible-band integrator" );
		Check( CountOccurrences(lightSource,
			"GaussLegendre21::IntegrateVisibleBand(") == 1,
			"positional-light band power calls the shared visible-band integrator" );
	}

	void TestSharedVisibleBandRule()
	{
		std::cout << "TestSharedVisibleBandRule" << std::endl;
		const Scalar integral = GaussLegendre21::IntegrateVisibleBand(
			[]( const Scalar nm ) {
				return PlanckSpectralRadianceNM( nm, 1800.0 ) * 500.0 / nm;
			} );
		CheckRelative( integral, 1090.4051857, 2e-11,
			"shared GL21 rule matches the r37 soot-Planck anchor" );

		IJobPriv* job = LoadScene(
			"RISE ASCII SCENE 7\n"
			"omni_light\n{\nname key\npower 3\ncolor 0.8 0.3 0.1\nposition 0 0 0\n}\n" );
		Check( job != nullptr, "visible-band point-light fixture loads" );
		if( job ) {
			const ILightManager::LightsList& lights = job->GetScene()->GetLights()->getLights();
			Check( lights.size() == 1, "point-light fixture has one light" );
			if( lights.size() == 1 ) {
				const RGBIlluminantSpectrum spectrum =
					RGBIlluminantSpectrum::FromRGB( lights[0]->radiantExitance() );
				const Scalar expected = GaussLegendre21::IntegrateVisibleBand(
					[&spectrum]( const Scalar nm ) { return spectrum.Eval(nm); } );
				CheckRelative( lights[0]->EstimateVisibleBandPower(), expected, 1e-15,
					"positional-light band power routes through the shared GL21 implementation" );
			}
		}
		safe_release( job );

		IMedium* medium = CreateUniformFire( 0.2, 1800.0 );
		MultichannelHeterogeneousMedium* fire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( medium );
		Check( fire != nullptr, "shared-rule medium fixture builds" );
		if( fire ) {
			const Scalar spatialNodes[2] = {
				0.5*(1.0-1.0/std::sqrt(3.0)),
				0.5*(1.0+1.0/std::sqrt(3.0))
			};
			Scalar proposal = 0.0;
			for( unsigned int z = 0; z < 4; ++z )
				for( unsigned int y = 0; y < 4; ++y )
					for( unsigned int x = 0; x < 4; ++x )
						for( unsigned int gz = 0; gz < 2; ++gz )
							for( unsigned int gy = 0; gy < 2; ++gy )
								for( unsigned int gx = 0; gx < 2; ++gx ) {
									const Point3 samplePoint(
										(Scalar(x)+spatialNodes[gx])/4.0,
										(Scalar(y)+spatialNodes[gy])/4.0,
										(Scalar(z)+spatialNodes[gz])/4.0 );
									proposal += GaussLegendre21::IntegrateVisibleBand(
										[fire,&samplePoint]( const Scalar nm ) {
											return fire->GetThermalEmissionNM( samplePoint, nm );
										} ) / (64.0*8.0);
								}
			const Scalar hotAbsorption633 =
				6.0 * PI * 0.26 * 1.0e-3 / (633.0e-9 * 1800.0);
			const Scalar upper = 400.0 * 0.2 * hotAbsorption633 *
				(633.0/380.0) * PlanckSpectralRadianceNM(780.0,1800.0);
			const Scalar expectedW = (1.0-1.0/1024.0)*proposal +
				(1.0/1024.0)*upper;
			CheckRelative( fire->GetThermalEmissionImportance(), expectedW, 3e-14,
				"W_m proposal uses the same shared GL21 band integral" );
		}
		safe_release( medium );
	}

	void TestCDFNormalizationSamplingAndOwnership()
	{
		std::cout << "TestCDFNormalizationSamplingAndOwnership" << std::endl;
		IMedium* medium = CreateUniformFire( 0.2, 1800.0 );
		MultichannelHeterogeneousMedium* fire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( medium );
		Check( fire && fire->GetThermalEmissionImportance() > 0.0,
			"uniform fire builds a nonzero emission importance structure" );
		if( fire ) {
			unsigned int nx = 0, ny = 0, nz = 0;
			fire->GetThermalEmissionBinDimensions( nx, ny, nz );
			Scalar probabilitySum = 0.0;
			for( unsigned int z = 0; z < nz; ++z )
				for( unsigned int y = 0; y < ny; ++y )
					for( unsigned int x = 0; x < nx; ++x )
						probabilitySum += fire->GetThermalEmissionBinProbability(x,y,z);
			CheckRelative( probabilitySum, 1.0, 2e-14,
				"emission-bin probabilities normalize to one" );

			const Scalar binVolume = 1.0 / Scalar(nx*ny*nz);
			const Point3 center( 0.125, 0.125, 0.125 );
			CheckRelative( fire->ThermalEmissionPdf(center) * binVolume,
				fire->GetThermalEmissionBinProbability(0,0,0), 2e-15,
				"O(1) point pdf agrees with its bin probability" );

			const Scalar below = std::nextafter( Scalar(0.25), Scalar(0.0) );
			const Scalar above = std::nextafter( Scalar(0.25), Scalar(1.0) );
			CheckRelative( fire->ThermalEmissionPdf(Point3(below,0.125,0.125))*binVolume,
				fire->GetThermalEmissionBinProbability(0,0,0), 2e-15,
				"point below a knot plane belongs to the lower half-open bin" );
			CheckRelative( fire->ThermalEmissionPdf(Point3(0.25,0.125,0.125))*binVolume,
				fire->GetThermalEmissionBinProbability(1,0,0), 2e-15,
				"knot plane belongs to the upper half-open bin" );
			CheckRelative( fire->ThermalEmissionPdf(Point3(above,0.125,0.125))*binVolume,
				fire->GetThermalEmissionBinProbability(1,0,0), 2e-15,
				"point above a knot plane stays in the upper bin" );
			Check( fire->ThermalEmissionPdf(Point3(1,1,1)) > 0.0,
				"closed global upper face clamps to the final bin" );
			Check( fire->ThermalEmissionPdf(Point3(std::nextafter(1.0,2.0),1,1)) == 0.0,
				"point beyond the closed upper face is outside the medium" );
			Check( fire->ThermalEmissionPdf(Point3(
				std::numeric_limits<Scalar>::quiet_NaN(),0,0)) == 0.0,
				"non-finite endpoint coordinates have zero density" );

			RandomNumberGenerator rng( 0xcdf21u );
			IndependentSampler sampler( rng );
			std::vector<unsigned int> counts( nx*ny*nz, 0u );
			const unsigned int samples = 64000;
			bool samplesValid = true;
			for( unsigned int i = 0; i < samples; ++i ) {
				Point3 p;
				Scalar pdf = 0.0;
				if( !fire->SampleThermalEmission(sampler,p,pdf) ||
					std::fabs(pdf-fire->ThermalEmissionPdf(p)) > 1e-12*pdf ) {
					samplesValid = false;
					break;
				}
				const unsigned int x = std::min(
					static_cast<unsigned int>(p.x*nx), nx-1u );
				const unsigned int y = std::min(
					static_cast<unsigned int>(p.y*ny), ny-1u );
				const unsigned int z = std::min(
					static_cast<unsigned int>(p.z*nz), nz-1u );
				++counts[z*nx*ny+y*nx+x];
			}
			Check( samplesValid, "two-level samples report their exact O(1) pdf" );
			Scalar maxFrequencyError = 0.0;
			for( unsigned int z = 0; z < nz; ++z )
				for( unsigned int y = 0; y < ny; ++y )
					for( unsigned int x = 0; x < nx; ++x ) {
						const unsigned int idx = z*nx*ny+y*nx+x;
						const Scalar observed = Scalar(counts[idx])/Scalar(samples);
						const Scalar expected = fire->GetThermalEmissionBinProbability(x,y,z);
						maxFrequencyError = std::fmax(maxFrequencyError,std::fabs(observed-expected));
					}
			Check( maxFrequencyError < 0.003,
				"two-level sampled frequencies match the reported bin pmf" );
		}
		safe_release( medium );
	}

	void TestNonuniformTwoLevelDistribution()
	{
		std::cout << "TestNonuniformTwoLevelDistribution" << std::endl;
		RampCarbonPainter* carbon = new RampCarbonPainter();
		IScalarPainter* temperature = nullptr;
		RISE_API_CreateUniformScalarPainter( &temperature, 1800.0 );
		IMedium* medium = nullptr;
		const bool created = RISE_API_CreateMultichannelHeterogeneousMedium(
			&medium, *carbon, *temperature, 8, 8, 8,
			Point3(0,0,0), Point3(1,1,1), 1.0,
			0.26, 1800.0, 0.1, 0.5, 8.7, 1.2, 0.6, 0.6 );
		MultichannelHeterogeneousMedium* fire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( medium );
		Check( created && fire, "nonuniform 8-cubed two-level fixture builds" );
		if( fire ) {
			const Scalar spatialNodes[2] = {
				0.5*(1.0-1.0/std::sqrt(3.0)),
				0.5*(1.0+1.0/std::sqrt(3.0))
			};
			const Scalar binVolume = 1.0/512.0;
			const Scalar hotAbsorption633 =
				6.0 * PI * 0.26 * 1.0e-3 / (633.0e-9 * 1800.0);
			const Scalar commonUpperFactor = binVolume * 400.0 *
				hotAbsorption633 * (633.0/380.0) *
				PlanckSpectralRadianceNM(780.0,1800.0);
			std::vector<Scalar> expectedWeights( 512, 0.0 );
			Scalar expectedTotal = 0.0;
			for( unsigned int z = 0; z < 8; ++z )
				for( unsigned int y = 0; y < 8; ++y )
					for( unsigned int x = 0; x < 8; ++x ) {
						Scalar proposalAverage = 0.0;
						for( unsigned int gz = 0; gz < 2; ++gz )
							for( unsigned int gy = 0; gy < 2; ++gy )
								for( unsigned int gx = 0; gx < 2; ++gx ) {
									const Point3 samplePoint(
										(Scalar(x)+spatialNodes[gx])/8.0,
										(Scalar(y)+spatialNodes[gy])/8.0,
										(Scalar(z)+spatialNodes[gz])/8.0 );
									proposalAverage += GaussLegendre21::IntegrateVisibleBand(
										[fire,&samplePoint]( const Scalar nm ) {
											return fire->GetThermalEmissionNM(samplePoint,nm);
										} ) / 8.0;
								}
						const unsigned int maxLatticeX = std::min(x+1u,7u);
						const Scalar centerX = (Scalar(maxLatticeX)+0.5)/8.0;
						const Scalar maxCarbon = 0.01 + 3.0*centerX*centerX;
						const Scalar proposal = binVolume*proposalAverage;
						const Scalar upper = commonUpperFactor*maxCarbon;
						const Scalar weight = (1.0-1.0/1024.0)*proposal +
							(1.0/1024.0)*upper;
						const unsigned int index = z*64u+y*8u+x;
						expectedWeights[index] = weight;
						expectedTotal += weight;
					}

			bool storedProbabilitiesAgree = true;
			for( unsigned int z = 0; z < 8; ++z )
				for( unsigned int y = 0; y < 8; ++y )
					for( unsigned int x = 0; x < 8; ++x ) {
						const Scalar expected = expectedWeights[z*64u+y*8u+x]/expectedTotal;
						const Scalar actual = fire->GetThermalEmissionBinProbability(x,y,z);
						storedProbabilitiesAgree = storedProbabilitiesAgree &&
							std::fabs(actual-expected) <= 4e-14*expected;
					}
			Check( storedProbabilitiesAgree,
				"nonuniform bin pmf matches independent GL21 plus support construction" );

			RandomNumberGenerator rng( 0x2c0ffeeu );
			IndependentSampler sampler( rng );
			const unsigned int sampleCount = 200000;
			std::vector<unsigned int> counts(512,0u);
			bool sampledPdfsAgree = true;
			for( unsigned int i = 0; i < sampleCount; ++i ) {
				Point3 point;
				Scalar pdf = 0.0;
				if( !fire->SampleThermalEmission(sampler,point,pdf) ||
					std::fabs(pdf-fire->ThermalEmissionPdf(point)) > 2e-14*pdf ) {
					sampledPdfsAgree = false;
					break;
				}
				const unsigned int x = std::min(static_cast<unsigned int>(point.x*8),7u);
				const unsigned int y = std::min(static_cast<unsigned int>(point.y*8),7u);
				const unsigned int z = std::min(static_cast<unsigned int>(point.z*8),7u);
				++counts[z*64u+y*8u+x];
			}
			Check( sampledPdfsAgree,
				"nonuniform two-level samples return the matching point density" );
			Scalar maxFrequencyError = 0.0;
			for( unsigned int i = 0; i < 512; ++i ) {
				const Scalar observed = Scalar(counts[i])/Scalar(sampleCount);
				const Scalar expected = expectedWeights[i]/expectedTotal;
				maxFrequencyError = std::fmax(maxFrequencyError,std::fabs(observed-expected));
			}
			Check( maxFrequencyError < 0.0008,
				"cell and within-cell alias draws follow the independent nonuniform pmf" );
		}
		safe_release( medium );
		safe_release( carbon );
		safe_release( temperature );
	}

	void TestSampledBoundaryOwnership()
	{
		std::cout << "TestSampledBoundaryOwnership" << std::endl;
		RampCarbonPainter* carbon = new RampCarbonPainter();
		IScalarPainter* temperature = nullptr;
		RISE_API_CreateUniformScalarPainter( &temperature, 1800.0 );
		IMedium* medium = nullptr;
		const bool created = RISE_API_CreateMultichannelHeterogeneousMedium(
			&medium, *carbon, *temperature, 17, 2, 2,
			Point3(0,0,0), Point3(1,1,1), 1.0,
			0.26, 1800.0, 0.1, 0.5, 8.7, 1.2, 0.6, 0.6 );
		MultichannelHeterogeneousMedium* fire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( medium );
		Check( created && fire, "17-bin nonuniform boundary fixture builds" );
		bool foundThirdBoundary = false;
		bool densityMatchesSelectedBin = true;
		unsigned int selectedCellRoll = 0u;
		unsigned int selectedBinRoll = 0u;
		unsigned int selectedY = 0u;
		unsigned int selectedZ = 0u;
		if( fire ) {
			const Scalar binVolume = (1.0/17.0)*0.5*0.5;
			for( unsigned int cellRoll = 0; cellRoll < 256 && !foundThirdBoundary;
				++cellRoll ) {
				for( unsigned int binRoll = 0; binRoll < 256; ++binRoll ) {
					FixedSampler sampler( {
						(Scalar(cellRoll)+0.5)/256.0,
						(Scalar(binRoll)+0.5)/256.0,
						0.0, 0.5, 0.5 } );
					Point3 point;
					Scalar sampledPdf = 0.0;
					if( !fire->SampleThermalEmission(sampler,point,sampledPdf) ) continue;
					const unsigned int selectedX = static_cast<unsigned int>(
						std::llround(point.x*17.0) );
					if( selectedX != 3u ) continue;
					foundThirdBoundary = true;
					selectedCellRoll = cellRoll;
					selectedBinRoll = binRoll;
					selectedY = std::min(
						static_cast<unsigned int>(point.y*2.0), 1u );
					selectedZ = std::min(
						static_cast<unsigned int>(point.z*2.0), 1u );
					const Scalar expectedPdf =
						fire->GetThermalEmissionBinProbability(
							selectedX,selectedY,selectedZ ) / binVolume;
					densityMatchesSelectedBin =
						std::fabs(sampledPdf-expectedPdf) <= 2e-14*expectedPdf &&
						std::fabs(fire->ThermalEmissionPdf(point)-expectedPdf) <=
							2e-14*expectedPdf;
					break;
				}
			}
		}
		Check( foundThirdBoundary,
			"fixed-zero spatial draw reaches the lower face of nonuniform bin three" );
		Check( densityMatchesSelectedBin,
			"sampled and evaluated density retain the selected half-open bin at its lower face" );
		bool upperRoundingMatchesSelectedBin = false;
		if( fire && foundThirdBoundary ) {
			FixedSampler sampler( {
				(Scalar(selectedCellRoll)+0.5)/256.0,
				(Scalar(selectedBinRoll)+0.5)/256.0,
				std::nextafter(Scalar(1.0),Scalar(0.0)), 0.5, 0.5 } );
			Point3 point;
			Scalar sampledPdf = 0.0;
			const Scalar expectedPdf = fire->GetThermalEmissionBinProbability(
				3u,selectedY,selectedZ ) / ((1.0/17.0)*0.5*0.5);
			upperRoundingMatchesSelectedBin =
				fire->SampleThermalEmission(sampler,point,sampledPdf) &&
				point.x < 4.0/17.0 &&
				std::fabs(sampledPdf-expectedPdf) <= 2e-14*expectedPdf &&
				std::fabs(fire->ThermalEmissionPdf(point)-expectedPdf) <=
					2e-14*expectedPdf;
		}
		Check( upperRoundingMatchesSelectedBin,
			"maximal [0,1) draw stays inside its selected nonuniform bin" );
		safe_release( medium );
		safe_release( carbon );
		safe_release( temperature );
	}

	void TestSceneUnitInvariantImportance()
	{
		std::cout << "TestSceneUnitInvariantImportance" << std::endl;
		IMedium* meterMedium = CreateUniformFire(
			0.2, 1800.0, 4, Point3(0,0,0), Point3(1,1,1), 1.0 );
		IMedium* centimeterMedium = CreateUniformFire(
			0.2, 1800.0, 4, Point3(0,0,0), Point3(100,100,100), 0.01 );
		MultichannelHeterogeneousMedium* meter =
			dynamic_cast<MultichannelHeterogeneousMedium*>( meterMedium );
		MultichannelHeterogeneousMedium* centimeter =
			dynamic_cast<MultichannelHeterogeneousMedium*>( centimeterMedium );
		Check( meter && centimeter,
			"metre and centimetre importance fixtures build" );
		if( meter && centimeter ) {
			CheckRelative( centimeter->GetThermalEmissionPowerProxy(),
				meter->GetThermalEmissionPowerProxy(), 3e-14,
				"A_m=4pi s^2 W_m is invariant under metre-to-centimetre scene scaling" );
			bool probabilitiesAgree = true;
			for( unsigned int z = 0; z < 4; ++z )
				for( unsigned int y = 0; y < 4; ++y )
					for( unsigned int x = 0; x < 4; ++x )
						probabilitiesAgree = probabilitiesAgree &&
							std::fabs(meter->GetThermalEmissionBinProbability(x,y,z) -
							centimeter->GetThermalEmissionBinProbability(x,y,z)) < 3e-15;
			Check( probabilitiesAgree,
				"q_v is unchanged by metre-to-centimetre scene scaling" );
			const Point3 meterPoint(0.37,0.42,0.81);
			const Point3 centimeterPoint(37,42,81);
			CheckRelative( centimeter->ThermalEmissionPdf(centimeterPoint) * 1.0e6,
				meter->ThermalEmissionPdf(meterPoint), 3e-14,
				"per-scene-volume density transforms by the coordinate Jacobian" );
		}

		IMedium* overflowIntermediateMedium = CreateUniformFire(
			0.2, 1800.0, 4, Point3(0,0,0),
			Point3(1.0e-100,1.0e-100,1.0e-100), 1.0e155 );
		IMedium* underflowIntermediateMedium = CreateUniformFire(
			0.2, 1800.0, 4, Point3(0,0,0),
			Point3(1.0e98,1.0e98,1.0e98), 1.0e-200 );
		MultichannelHeterogeneousMedium* overflowIntermediate =
			dynamic_cast<MultichannelHeterogeneousMedium*>( overflowIntermediateMedium );
		MultichannelHeterogeneousMedium* underflowIntermediate =
			dynamic_cast<MultichannelHeterogeneousMedium*>( underflowIntermediateMedium );
		Check( overflowIntermediate && underflowIntermediate,
			"power-proxy range fixtures build" );
		if( overflowIntermediate && underflowIntermediate ) {
			const Scalar overflowExpected = std::exp(
				std::log(FOUR_PI) + 2.0*std::log(1.0e155) +
				std::log(overflowIntermediate->GetThermalEmissionImportance()) );
			const Scalar underflowExpected = std::exp(
				std::log(FOUR_PI) + 2.0*std::log(1.0e-200) +
				std::log(underflowIntermediate->GetThermalEmissionImportance()) );
			CheckRelative( overflowIntermediate->GetThermalEmissionPowerProxy(),
				overflowExpected, 2e-13,
				"A_m remains finite when the left-associated scene-scale square overflows" );
			CheckRelative( underflowIntermediate->GetThermalEmissionPowerProxy(),
				underflowExpected, 2e-13,
				"A_m remains positive when the left-associated scene-scale square underflows" );
		}
		safe_release( meterMedium );
		safe_release( centimeterMedium );
		safe_release( overflowIntermediateMedium );
		safe_release( underflowIntermediateMedium );
	}

	void TestTinyFiniteBBoxDensityFormulation()
	{
		std::cout << "TestTinyFiniteBBoxDensityFormulation" << std::endl;
		const Scalar side = 1.0e-55;
		IMedium* medium = CreateUniformFire(
			0.2, 1800.0, 4, Point3(0,0,0), Point3(side,side,side), 1.0 );
		MultichannelHeterogeneousMedium* fire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( medium );
		Check( fire && fire->GetThermalEmissionImportance() > 0.0,
			"tiny finite bbox retains representable positive importance" );
		if( fire ) {
			const Scalar pointPdf = fire->ThermalEmissionPdf(
				Point3(0.125*side,0.125*side,0.125*side) );
			const Scalar binSide = side/4.0;
			const Scalar binVolume = binSide*binSide*binSide;
			Check( RISE::IsFiniteDouble(pointPdf) && pointPdf > 0.0,
				"q_v divided by V_v stays finite when W_m times V_v underflows" );
			CheckRelative( pointPdf*binVolume,
				fire->GetThermalEmissionBinProbability(0,0,0), 3e-14,
				"tiny-bbox density still equals its bin probability per volume" );
		}
		safe_release( medium );

		IMedium* unrepresentable = CreateUniformFire(
			0.2, 1800.0, 4, Point3(0,0,0),
			Point3(1.0e-106,1.0e-106,1.0e-106), 1.0 );
		Check( unrepresentable == nullptr,
			"medium construction rejects a bbox whose q_v per-volume density overflows" );
		safe_release( unrepresentable );

		IMedium* collapsedBoundary = CreateUniformFire(
			0.2, 1800.0, 2, Point3(1.0e16,0,0),
			Point3(1.0e16+2.0,1,1), 1.0 );
		Check( collapsedBoundary == nullptr,
			"medium construction rejects a bin with no representable spatial interior" );
		safe_release( collapsedBoundary );

		IMedium* adjacentBoundaries = CreateUniformFire(
			0.2, 1800.0, 2, Point3(1.0e16,0,0),
			Point3(1.0e16+4.0,1,1), 1.0 );
		Check( adjacentBoundaries == nullptr,
			"medium construction rejects adjacent boundaries with no interior value" );
		safe_release( adjacentBoundaries );

		ExtremeContrastCarbonPainter* contrast = new ExtremeContrastCarbonPainter();
		IScalarPainter* temperature = nullptr;
		RISE_API_CreateUniformScalarPainter( &temperature, 1800.0 );
		IMedium* underflowingDensity = nullptr;
		const bool contrastCreated = RISE_API_CreateMultichannelHeterogeneousMedium(
			&underflowingDensity, *contrast, *temperature, 8, 8, 8,
			Point3(0,0,0), Point3(1e33,1e33,1e33), 1.0,
			0.26, 1800.0, 0.1, 0.5, 8.7, 1.2, 0.6, 0.6 );
		Check( !contrastCreated && underflowingDensity == nullptr,
			"positive bin support whose q_v per-volume density underflows is rejected" );
		safe_release( underflowingDensity );
		safe_release( contrast );

		ProbabilityUnderflowCarbonPainter* probabilityContrast =
			new ProbabilityUnderflowCarbonPainter();
		IMedium* underflowingProbability = nullptr;
		const bool probabilityCreated = RISE_API_CreateMultichannelHeterogeneousMedium(
			&underflowingProbability, *probabilityContrast, *temperature, 8, 8, 8,
			Point3(0,0,0), Point3(1,1,1), 1.0,
			0.26, 1800.0, 0.1, 0.5, 8.7, 1.2, 0.6, 0.6 );
		Check( !probabilityCreated && underflowingProbability == nullptr,
			"positive raw bin support whose normalized q_v underflows is rejected" );
		safe_release( underflowingProbability );
		safe_release( probabilityContrast );
		safe_release( temperature );
	}

	void TestRepresentedBinVolumeNormalization()
	{
		std::cout << "TestRepresentedBinVolumeNormalization" << std::endl;
		OffsetStepCarbonPainter* carbon = new OffsetStepCarbonPainter();
		IScalarPainter* temperature = nullptr;
		RISE_API_CreateUniformScalarPainter( &temperature, 1800.0 );
		IMedium* medium = nullptr;
		const bool created = RISE_API_CreateMultichannelHeterogeneousMedium(
			&medium, *carbon, *temperature, 2, 2, 2,
			Point3(1.0e16,0,0), Point3(1.0e16+14.0,1,1), 1.0,
			0.26, 1800.0, 0.1, 0.5, 8.7, 1.2, 0.6, 0.6 );
		MultichannelHeterogeneousMedium* fire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( medium );
		Check( created && fire,
			"unequal represented-width emission-bin fixture builds" );
		if( fire ) {
			Scalar integral = 0.0;
			for( unsigned int z = 0; z < 2; ++z ) {
				for( unsigned int y = 0; y < 2; ++y ) {
					const Scalar py = Scalar(y)*0.5 + 0.25;
					const Scalar pz = Scalar(z)*0.5 + 0.25;
					integral += fire->ThermalEmissionPdf(
						Point3(1.0e16+2.0,py,pz) ) * (8.0*0.5*0.5);
					integral += fire->ThermalEmissionPdf(
						Point3(1.0e16+10.0,py,pz) ) * (6.0*0.5*0.5);
				}
			}
			CheckRelative( integral, 1.0, 3e-14,
				"piecewise density normalizes over unequal represented bin volumes" );
			Check( fire->GetThermalEmissionBinProbability(0,0,0) !=
				fire->GetThermalEmissionBinProbability(1,0,0),
				"offset normalization fixture has nonuniform bin probabilities" );
		}
		safe_release( medium );
		safe_release( carbon );
		safe_release( temperature );
	}

	void TestAnisotropicBinVolumeFormulation()
	{
		std::cout << "TestAnisotropicBinVolumeFormulation" << std::endl;
		IMedium* overflowOrder = CreateUniformFire(
			0.2, 1800.0, 2, Point3(0,0,0),
			Point3(1.0e200,1.0e200,1.0e-200), 1.0 );
		IMedium* underflowOrder = CreateUniformFire(
			0.2, 1800.0, 2, Point3(0,0,0),
			Point3(1.0e-200,1.0e-200,1.0e200), 1.0 );
		MultichannelHeterogeneousMedium* overflowFire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( overflowOrder );
		MultichannelHeterogeneousMedium* underflowFire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( underflowOrder );
		Check( overflowFire && underflowFire,
			"finite anisotropic bin volumes build in both multiplication orders" );
		if( overflowFire ) {
			const Point3 center(2.5e199,2.5e199,2.5e-201);
			CheckRelative( overflowFire->ThermalEmissionPdf(center) *
				(8.0*1.25e199), 1.0, 4e-14,
				"overflow-prone anisotropic represented-bin density normalizes" );
		}
		if( underflowFire ) {
			const Point3 center(2.5e-201,2.5e-201,2.5e199);
			CheckRelative( underflowFire->ThermalEmissionPdf(center) *
				(8.0*1.25e-201), 1.0, 4e-14,
				"underflow-prone anisotropic represented-bin density normalizes" );
		}
		safe_release( overflowOrder );
		safe_release( underflowOrder );
	}

	void TestPositiveSupportUnderflowRejection()
	{
		std::cout << "TestPositiveSupportUnderflowRejection" << std::endl;
		IMedium* medium = CreateUniformFire(
			1.0e-200, 1800.0, 2,
			Point3(0,0,0), Point3(1.0e-50,1.0e-50,1.0e-50), 1.0 );
		Check( medium == nullptr,
			"positive subnormal thermal support cannot silently become a zero strategy" );
		safe_release( medium );
	}

	void TestSupportInflationAtBoundary()
	{
		std::cout << "TestSupportInflationAtBoundary" << std::endl;
		IsolatedCarbonPainter* carbon = new IsolatedCarbonPainter();
		IScalarPainter* temperature = nullptr;
		RISE_API_CreateUniformScalarPainter( &temperature, 1800.0 );
		IMedium* medium = nullptr;
		const bool created = RISE_API_CreateMultichannelHeterogeneousMedium(
			&medium, *carbon, *temperature, 4, 4, 4,
			Point3(0,0,0), Point3(1,1,1), 1.0,
			0.26, 1800.0, 0.1, 0.5, 8.7, 1.2, 0.6, 0.6 );
		MultichannelHeterogeneousMedium* fire =
			dynamic_cast<MultichannelHeterogeneousMedium*>( medium );
		Check( created && fire, "isolated boundary-lattice fire fixture builds" );
		if( fire ) {
			bool completeSupport = true;
			for( unsigned int z = 0; z <= 1; ++z )
				for( unsigned int y = 0; y <= 1; ++y )
					for( unsigned int x = 0; x <= 1; ++x )
						completeSupport = completeSupport &&
							fire->GetThermalEmissionBinProbability(x,y,z) > 0.0;
			Check( completeSupport,
				"support component covers every boundary bin touched by isolated trilinear emission" );
			Check( fire->GetThermalEmissionBinProbability(2,0,0) == 0.0,
				"support component does not inflate beyond the trilinear stencil" );
		}
		safe_release( medium );
		safe_release( carbon );
		safe_release( temperature );
	}

	std::string TwoMediumScene()
	{
		return
			"RISE ASCII SCENE 7\nstandard_shader\n{\nname global\n}\n"
			"scalar_painter\n{\nname carbon_a\nvalue 0.1\n}\n"
			"scalar_painter\n{\nname carbon_b\nvalue 0.3\n}\n"
			"scalar_painter\n{\nname temperature\nvalue 1800\n}\n"
			"multichannel_heterogeneous_medium\n{\nname fire_a\nchannel_carbon painter carbon_a\n"
			"channel_temperature painter temperature\nchem_model none\nbake_resolution 4 4 4\n"
			"bbox_min -3 -1 -1\nbbox_max -1 1 1\noptical_record synthetic_regression_v1\n"
			"}\n"
			"multichannel_heterogeneous_medium\n{\nname fire_b\nchannel_carbon painter carbon_b\n"
			"channel_temperature painter temperature\nchem_model none\nbake_resolution 4 4 4\n"
			"bbox_min 1 -1 -1\nbbox_max 3 1 1\noptical_record synthetic_regression_v1\n"
			"}\n"
			"box_geometry\n{\nname box_geom\nwidth 2\nheight 2\ndepth 2\n}\n"
			"standard_object\n{\nname box_a\ngeometry box_geom\nmaterial none\nposition -2 0 0\n"
			"interior_medium fire_a\ncasts_shadows FALSE\n}\n"
			"standard_object\n{\nname box_b\ngeometry box_geom\nmaterial none\nposition 2 0 0\n"
			"interior_medium fire_b\ncasts_shadows FALSE\n}\n";
	}

	std::string TwoMediumPointPivotScene()
	{
		return TwoMediumScene() +
			"omni_light\n{\nname forced_point_pivot\npower 1e14\n"
			"color 0.8 0.3 0.1\nposition -2 2 0\n}\n";
	}

	std::string TwoScaleMediumScene(
		const char* sideA,
		const char* sideB,
		const char* carbonA = "0.2",
		const char* carbonB = "0.2"
		)
	{
		std::ostringstream scene;
		scene <<
			"RISE ASCII SCENE 7\nstandard_shader\n{\nname global\n}\n"
			"scalar_painter\n{\nname carbon_a\nvalue " << carbonA << "\n}\n"
			"scalar_painter\n{\nname carbon_b\nvalue " << carbonB << "\n}\n"
			"scalar_painter\n{\nname temperature\nvalue 1800\n}\n"
			"multichannel_heterogeneous_medium\n{\nname fire_a\nchannel_carbon painter carbon_a\n"
			"channel_temperature painter temperature\nchem_model none\nbake_resolution 4 4 4\n"
			"bbox_min 0 0 0\nbbox_max " << sideA << " " << sideA << " " << sideA <<
			"\noptical_record synthetic_regression_v1\n"
			"}\n"
			"multichannel_heterogeneous_medium\n{\nname fire_b\nchannel_carbon painter carbon_b\n"
			"channel_temperature painter temperature\nchem_model none\nbake_resolution 4 4 4\n"
			"bbox_min 0 0 0\nbbox_max " << sideB << " " << sideB << " " << sideB <<
			"\noptical_record synthetic_regression_v1\n"
			"}\n"
			"box_geometry\n{\nname box_geom\nwidth 1\nheight 1\ndepth 1\n}\n"
			"standard_object\n{\nname box_a\ngeometry box_geom\nmaterial none\nposition -2 0 0\n"
			"interior_medium fire_a\ncasts_shadows FALSE\n}\n"
			"standard_object\n{\nname box_b\ngeometry box_geom\nmaterial none\nposition 2 0 0\n"
			"interior_medium fire_b\ncasts_shadows FALSE\n}\n";
		return scene.str();
	}

	const LightSampler* PrepareLightSampler(
		IJobPriv* job,
		IRayCaster*& caster
		)
	{
		caster = nullptr;
		if( !job ) return nullptr;
		IShader* shader = job->GetShaders()->GetItem("global");
		if( !shader || !RISE_API_CreateRayCaster(&caster,false,0,*shader,true) || !caster )
			return nullptr;
		caster->AttachScene( job->GetScene() );
		const RayCaster* concrete = dynamic_cast<const RayCaster*>(caster);
		return concrete ? concrete->GetLightSampler() : nullptr;
	}

	void TestScaleSafeCrossMediumNormalization()
	{
		std::cout << "TestScaleSafeCrossMediumNormalization" << std::endl;
		IJobPriv* overflowJob = LoadScene( TwoScaleMediumScene("6e101","6e101") );
		IRayCaster* overflowCaster = nullptr;
		const LightSampler* overflowLights = PrepareLightSampler(
			overflowJob, overflowCaster );
		Check( overflowLights && overflowLights->GetVolumeEmissionMediumCount() == 2 &&
			overflowLights->IsVolumeEmissionDistributionValid(),
			"two finite W_m values remain selectable when their raw sum overflows" );
		if( overflowLights ) {
			RandomNumberGenerator rng( 0x5ca1eu );
			IndependentSampler sampler( rng );
			bool finiteHalfDensities = true;
			for( unsigned int i = 0; i < 64; ++i ) {
				VolumeEmissionSample sample;
				finiteHalfDensities = finiteHalfDensities &&
					overflowLights->SampleVolumeEmission(sampler,sample) &&
					std::fabs(sample.mediumSelectionPdf-0.5) < 2e-15 &&
					RISE::IsFiniteDouble(sample.pdf) && sample.pdf > 0.0;
			}
			Check( finiteHalfDensities,
				"max-scaled cross-medium alias preserves the finite equal-weight ratio" );
		}
		safe_release( overflowCaster );
		safe_release( overflowJob );

		IJobPriv* rangeJob = LoadScene( TwoScaleMediumScene("1e50","1e-50") );
		IRayCaster* rangeCaster = nullptr;
		const LightSampler* rangeLights = PrepareLightSampler(rangeJob,rangeCaster);
		const IObject* smallObject = rangeJob ?
			rangeJob->GetScene()->GetObjects()->GetItem("box_b") : nullptr;
		const IMedium* smallMedium = smallObject ? smallObject->GetInteriorMedium() : nullptr;
		Check( rangeLights && rangeLights->IsVolumeEmissionDistributionValid() &&
			smallMedium && rangeLights->VolumeEmissionPdf(
				*smallMedium,Point3(5e-51,5e-51,5e-51)) > 0.0,
			"a representable 1e-300 medium-selection ratio stays positive" );
		safe_release( rangeCaster );
		safe_release( rangeJob );

		IJobPriv* productJob = LoadScene(
			TwoScaleMediumScene("1e33","1e33","1","1e-250") );
		IRayCaster* productCaster = nullptr;
		const LightSampler* productLights = PrepareLightSampler(
			productJob,productCaster );
		RandomNumberGenerator productRng( 0x5ca20u );
		IndependentSampler productSampler( productRng );
		VolumeEmissionSample productSample;
		Check( productLights && !productLights->IsVolumeEmissionDistributionValid() &&
			!productLights->SampleVolumeEmission(productSampler,productSample),
			"q_m and p_m that are separately positive cannot form a zero labeled density" );
		safe_release( productCaster );
		safe_release( productJob );

		IJobPriv* rejectedJob = LoadScene( TwoScaleMediumScene("1e100","1e-100") );
		IRayCaster* rejectedCaster = nullptr;
		const LightSampler* rejectedLights = PrepareLightSampler(
			rejectedJob,rejectedCaster );
		RandomNumberGenerator rejectedRng( 0x5ca1fu );
		IndependentSampler rejectedSampler( rejectedRng );
		VolumeEmissionSample rejectedSample;
		Check( rejectedLights && !rejectedLights->IsVolumeEmissionDistributionValid() &&
			!rejectedLights->SampleVolumeEmission(rejectedSampler,rejectedSample),
			"unrepresentable positive labeled ratio fails preparation instead of becoming zero" );
		safe_release( rejectedCaster );
		safe_release( rejectedJob );
	}

	void TestLabeledMultiMediumDensity()
	{
		std::cout << "TestLabeledMultiMediumDensity" << std::endl;
		IJobPriv* job = LoadScene( TwoMediumScene() );
		IRayCaster* caster = nullptr;
		Check( job != nullptr, "two-emissive-medium fixture loads" );
		if( job ) {
			IShader* shader = job->GetShaders()->GetItem("global");
			Check( shader && RISE_API_CreateRayCaster(&caster,false,0,*shader,true) && caster,
				"two-emissive-medium caster initializes" );
			if( caster ) caster->AttachScene( job->GetScene() );
		}
		const RayCaster* concrete = dynamic_cast<const RayCaster*>(caster);
		const LightSampler* lights = concrete ? concrete->GetLightSampler() : nullptr;
		Check( lights && lights->GetVolumeEmissionMediumCount() == 2,
			"prepared sampler deduplicates two labeled emissive media" );
		if( lights ) {
			RandomNumberGenerator rng( 0x1abe1u );
			IndependentSampler sampler( rng );
			const unsigned int samples = 40000;
			const IMedium* labels[2] = { nullptr, nullptr };
			unsigned int counts[2] = { 0, 0 };
			bool densitiesAgree = true;
			for( unsigned int i = 0; i < samples; ++i ) {
				VolumeEmissionSample sample;
				if( !lights->SampleVolumeEmission(sampler,sample) ) {
					densitiesAgree = false;
					break;
				}
				unsigned int label = 0;
				if( labels[0] && labels[0] != sample.pMedium ) label = 1;
				if( !labels[label] ) labels[label] = sample.pMedium;
				++counts[label];
				const Scalar evaluated = lights->VolumeEmissionPdf(
					*sample.pMedium, sample.point );
				if( std::fabs(evaluated-sample.pdf) > 2e-14*sample.pdf ||
					std::fabs(sample.pdf-sample.mediumSelectionPdf*sample.pointPdf) >
					2e-14*sample.pdf ) densitiesAgree = false;
			}
			Check( densitiesAgree,
				"every endpoint carries q_m^V times its per-medium point density" );
			if( labels[0] && labels[1] ) {
				const Scalar w0 = labels[0]->GetThermalEmissionImportance();
				const Scalar w1 = labels[1]->GetThermalEmissionImportance();
				const Scalar expected0 = w0/(w0+w1);
				const Scalar observed0 = Scalar(counts[0])/Scalar(samples);
				Check( std::fabs(observed0-expected0) < 0.012,
					"labeled medium frequency follows W_m over the cross-medium sum" );
			}
		}
		safe_release( caster );
		safe_release( job );
	}

	std::string NestedMediumScene()
	{
		return
			"RISE ASCII SCENE 7\nstandard_shader\n{\nname global\n}\n"
			"null_boundary_material\n{\nname medium_boundary\n}\n"
			"scalar_painter\n{\nname carbon_outer\nvalue 0.01\n}\n"
			"scalar_painter\n{\nname carbon_inner\nvalue 0.03\n}\n"
			"scalar_painter\n{\nname temperature\nvalue 1800\n}\n"
			"multichannel_heterogeneous_medium\n{\nname outer_fire\nchannel_carbon painter carbon_outer\n"
			"channel_temperature painter temperature\nchem_model none\nbake_resolution 4 4 4\n"
			"bbox_min -2 -2 -2\nbbox_max 2 2 2\noptical_record synthetic_regression_v1\n"
			"}\n"
			"multichannel_heterogeneous_medium\n{\nname inner_fire\nchannel_carbon painter carbon_inner\n"
			"channel_temperature painter temperature\nchem_model none\nbake_resolution 4 4 4\n"
			"bbox_min -0.5 -0.5 -0.5\nbbox_max 0.5 0.5 0.5\noptical_record synthetic_regression_v1\n"
			"}\n"
			"box_geometry\n{\nname outer_geom\nwidth 4\nheight 4\ndepth 4\n}\n"
			"box_geometry\n{\nname inner_geom\nwidth 1\nheight 1\ndepth 1\n}\n"
			"standard_object\n{\nname outer_box\ngeometry outer_geom\nmaterial medium_boundary\n"
			"interior_medium outer_fire\ncasts_shadows FALSE\n}\n"
			"standard_object\n{\nname inner_box\ngeometry inner_geom\nmaterial medium_boundary\n"
			"interior_medium inner_fire\ncasts_shadows FALSE\n}\n";
	}

	void TestInactiveNestedLabelReturnsZero()
	{
		std::cout << "TestInactiveNestedLabelReturnsZero" << std::endl;
		IJobPriv* job = LoadScene( NestedMediumScene() );
		IRayCaster* caster = nullptr;
		if( job ) {
			IShader* shader = job->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(&caster,false,0,*shader,true) && caster )
				caster->AttachScene( job->GetScene() );
		}
		const RayCaster* concrete = dynamic_cast<const RayCaster*>(caster);
		const LightSampler* lights = concrete ? concrete->GetLightSampler() : nullptr;
		const IObject* outerObject = job ?
			job->GetScene()->GetObjects()->GetItem("outer_box") : nullptr;
		const IObject* innerObject = job ?
			job->GetScene()->GetObjects()->GetItem("inner_box") : nullptr;
		const IMedium* outer = outerObject ? outerObject->GetInteriorMedium() : nullptr;
		const IMedium* inner = innerObject ? innerObject->GetInteriorMedium() : nullptr;
		Check( lights && outer && inner && lights->GetVolumeEmissionMediumCount() == 2,
			"nested fixture prepares both labeled emissive media" );
		std::vector<Scalar> inactiveReplayValues;
		std::vector<Scalar> activeReplayValues;
		Point3 inactivePoint;
		if( lights && outer && inner ) {
			for( unsigned int seed = 1; seed <= 4096 &&
				(inactiveReplayValues.empty() || activeReplayValues.empty()); ++seed ) {
				RecordingSampler sampler( seed );
				VolumeEmissionSample endpoint;
				if( lights->SampleVolumeEmission(sampler,endpoint) &&
					endpoint.pMedium == outer &&
					std::fabs(endpoint.point.x) < 0.5 &&
					std::fabs(endpoint.point.y) < 0.5 &&
					std::fabs(endpoint.point.z) < 0.5 ) {
					inactiveReplayValues = sampler.Values();
					inactivePoint = endpoint.point;
				}
				if( endpoint.pMedium == inner && activeReplayValues.empty() ) {
					activeReplayValues = sampler.Values();
				}
			}
		}
		Check( !inactiveReplayValues.empty() && outer &&
			lights->VolumeEmissionPdf(*outer,inactivePoint) > 0.0,
			"outer labeled density remains positive inside the nested medium" );
		Check( !activeReplayValues.empty(),
			"nested fixture finds an endpoint labeled with the active inner medium" );
		if( !inactiveReplayValues.empty() && !activeReplayValues.empty() &&
			lights && caster && outer && inner ) {
			const RasterizerState rast = {0,0};
			const Ray viewRay( Point3(-3,0,0), Vector3(-1,0,0) );
			RayIntersectionGeometric ri( viewRay, rast );
			ri.ptIntersection = Point3(-3,0,0);
			ri.vNormal = Vector3(1,0,0);
			SpectralResponseBSDF* unit = new SpectralResponseBSDF();
			FixedSampler sampler( inactiveReplayValues );
			const Scalar contribution = lights->EvaluateVolumeDirectLightingNM(
				ri, *unit, 550.0, sampler,
				nullptr, true, nullptr, nullptr );
			Check( contribution == 0.0,
				"outer label inside nested exact-null medium returns zero after stack resolution" );

			FixedSampler endpointSampler( activeReplayValues );
			VolumeEmissionSample endpoint;
			const bool endpointSampled = lights->SampleVolumeEmission(
				endpointSampler, endpoint );
			Vector3 direction = endpointSampled ? Vector3Ops::mkVector3(
				endpoint.point, ri.ptIntersection ) : Vector3(0,0,0);
			const Scalar distance = endpointSampled ?
				Vector3Ops::NormalizeMag(direction) : 0.0;
			const Scalar tOuter = endpointSampled ? 1.0/direction.x : 0.0;
			const Scalar tInner = endpointSampled ? 2.5/direction.x : 0.0;
			Scalar expected = 0.0;
			if( endpointSampled && endpoint.pMedium==inner &&
				distance > tInner && tInner > tOuter ) {
				const Ray outerRay(
					Ray(ri.ptIntersection,direction).PointAtLength(tOuter), direction );
				const Ray innerRay(
					Ray(ri.ptIntersection,direction).PointAtLength(tInner), direction );
				const Scalar transmittance = outer->EvalDistancePdfNM(
					outerRay,tInner-tOuter,false,tInner-tOuter,550.0) *
					inner->EvalDistancePdfNM(
						innerRay,distance-tInner,false,distance-tInner,550.0);
				expected = 0.8 * transmittance *
					inner->GetThermalEmissionNM(endpoint.point,550.0) /
					(distance*distance*endpoint.pdf);
			}
			Scalar activeContribution = 0.0;
			const unsigned int trials = 20000;
			for( unsigned int i = 0; i < trials; ++i ) {
				FixedSampler activeSampler( activeReplayValues );
				activeContribution += lights->EvaluateVolumeDirectLightingNM(
					ri, *unit, 550.0, activeSampler,
					nullptr, true, nullptr, nullptr );
			}
			activeContribution /= static_cast<Scalar>(trials);
			Check( expected > 0.0,
				"nested exact-null reference has positive piecewise attenuation" );
			CheckRelative( activeContribution, expected, 0.02,
				"nested exact-null walk applies outer then inner attenuation and active label" );
			safe_release( unit );
		}
		safe_release( caster );
		safe_release( job );
	}

	std::string GlobalMediumScene(
		const bool addBlocker = false,
		const bool castsShadows = true,
		const bool exactNullBoundary = false
		)
	{
		std::string scene =
			"RISE ASCII SCENE 7\nstandard_shader\n{\nname global\n}\n"
			"scalar_painter\n{\nname carbon\nvalue 1e-12\n}\n"
			"scalar_painter\n{\nname temperature\nvalue 1800\n}\n"
			"multichannel_heterogeneous_medium\n{\nname fire\nchannel_carbon painter carbon\n"
			"channel_temperature painter temperature\nchem_model none\nbake_resolution 4 4 4\n"
			"bbox_min -1 -1 -1\nbbox_max 1 1 1\noptical_record synthetic_regression_v1\n"
			"}\n"
			"global_medium\n{\nmedium fire\n}\n";
		if( addBlocker ) {
			if( exactNullBoundary ) {
				scene += "null_boundary_material\n{\nname medium_boundary\n}\n";
			}
			scene +=
				"box_geometry\n{\nname blocker_geom\nwidth 4\nheight 4\ndepth 0.1\n}\n"
				"standard_object\n{\nname blocker\ngeometry blocker_geom\nmaterial ";
			scene += exactNullBoundary ? "medium_boundary\n" : "none\n";
			scene += "position 0 0 -0.5\ncasts_shadows ";
			scene += castsShadows ? "TRUE\n}\n" : "FALSE\n}\n";
		}
		return scene;
	}

	std::string ScaledMixedPivotScene(
		const Scalar sceneUnitMeters,
		const Scalar coordinateScale
		)
	{
		std::ostringstream scene;
		scene << std::setprecision(17) <<
			"RISE ASCII SCENE 7\nscene_options\n{\nscene_unit " <<
			sceneUnitMeters << "\n}\nstandard_shader\n{\nname global\n}\n"
			"scalar_painter\n{\nname carbon\nvalue 1e-12\n}\n"
			"scalar_painter\n{\nname temperature\nvalue 1800\n}\n"
			"multichannel_heterogeneous_medium\n{\nname fire\n"
			"channel_carbon painter carbon\nchannel_temperature painter temperature\nchem_model none\n"
			"bake_resolution 4 4 4\nbbox_min " << -coordinateScale << " " <<
			-coordinateScale << " " << -coordinateScale << "\nbbox_max " <<
			coordinateScale << " " << coordinateScale << " " << coordinateScale <<
			"\noptical_record synthetic_regression_v1\n"
			"}\n"
			"global_medium\n{\nmedium fire\n}\nomni_light\n{\nname key\n"
			"power 3\ncolor 0.8 0.3 0.1\nposition " << 2.0*coordinateScale <<
			" 0 0\n}\n";
		return scene.str();
	}

	void TestCombinedPivotSceneUnitInvariance()
	{
		std::cout << "TestCombinedPivotSceneUnitInvariance" << std::endl;
		IJobPriv* meterJob = LoadScene( ScaledMixedPivotScene(1.0,1.0) );
		IJobPriv* centimeterJob = LoadScene( ScaledMixedPivotScene(0.01,100.0) );
		IRayCaster* meterCaster = nullptr;
		IRayCaster* centimeterCaster = nullptr;
		if( meterJob ) {
			IShader* shader = meterJob->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(
				&meterCaster,false,0,*shader,true) && meterCaster ) {
				meterCaster->AttachScene( meterJob->GetScene() );
			}
		}
		if( centimeterJob ) {
			IShader* shader = centimeterJob->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(
				&centimeterCaster,false,0,*shader,true) && centimeterCaster ) {
				centimeterCaster->AttachScene( centimeterJob->GetScene() );
			}
		}
		const RayCaster* meterConcrete =
			dynamic_cast<const RayCaster*>(meterCaster);
		const RayCaster* centimeterConcrete =
			dynamic_cast<const RayCaster*>(centimeterCaster);
		const LightSampler* meter = meterConcrete ?
			meterConcrete->GetLightSampler() : nullptr;
		const LightSampler* centimeter = centimeterConcrete ?
			centimeterConcrete->GetLightSampler() : nullptr;
		Check( meter && centimeter && meter->GetEquiangularPivotEntryCount()==2 &&
			centimeter->GetEquiangularPivotEntryCount()==2,
			"mixed metre/centimetre pivot fixtures prepare the same two labels" );
		if( meter && centimeter && meter->GetEquiangularPivotEntryCount()==2 &&
			centimeter->GetEquiangularPivotEntryCount()==2 ) {
			for( unsigned int i = 0; i < 2; ++i ) {
				CheckRelative( centimeter->GetEquiangularPivotSelectionPdf(i),
					meter->GetEquiangularPivotSelectionPdf(i), 3e-14,
					"mixed light/medium pivot PMF is scene-unit invariant" );
			}

			const std::vector<Scalar> draws = {
				0.11,0.23,0.31,0.41,0.53,0.67,0.73,0.79 };
			FixedSampler meterSampler(draws);
			FixedSampler centimeterSampler(draws);
			VolumeEmissionPivotState meterPivots;
			VolumeEmissionPivotState centimeterPivots;
			const bool sampledPivots =
				meter->SampleVolumeEmissionPivots(meterSampler,meterPivots) &&
				centimeter->SampleVolumeEmissionPivots(
					centimeterSampler,centimeterPivots);
			Check( sampledPivots && meterPivots.mediumPivots.size()==1 &&
				centimeterPivots.mediumPivots.size()==1,
				"paired scene-unit fixtures retain one shared-U medium pivot" );
			if( sampledPivots ) {
				const Point3& meterMediumPivot = meterPivots.mediumPivots[0];
				const Point3& centimeterMediumPivot = centimeterPivots.mediumPivots[0];
				CheckRelative( centimeterMediumPivot.x, 100.0*meterMediumPivot.x,
					3e-14, "medium pivot x coordinate scales by 100" );
				CheckRelative( centimeterMediumPivot.y, 100.0*meterMediumPivot.y,
					3e-14, "medium pivot y coordinate scales by 100" );
				CheckRelative( centimeterMediumPivot.z, 100.0*meterMediumPivot.z,
					3e-14, "medium pivot z coordinate scales by 100" );

				Point3 meterSelected;
				Point3 centimeterSelected;
				Scalar meterSelectionPdf = 0.0;
				Scalar centimeterSelectionPdf = 0.0;
				const Scalar entryXi = 0.73;
				const bool selected = meter->SampleEquiangularPivot(
					meterPivots,entryXi,meterSelected,meterSelectionPdf) &&
					centimeter->SampleEquiangularPivot(
						centimeterPivots,entryXi,centimeterSelected,
						centimeterSelectionPdf);
				Check( selected, "paired scene-unit fixtures select the same pivot label" );
				if( selected ) {
					CheckRelative( centimeterSelectionPdf,meterSelectionPdf,3e-14,
						"selected pivot label has the same probability" );
					CheckRelative( centimeterSelected.x,100.0*meterSelected.x,3e-14,
						"selected pivot x coordinate scales by 100" );
					CheckRelative( centimeterSelected.y,100.0*meterSelected.y,3e-14,
						"selected pivot y coordinate scales by 100" );
					CheckRelative( centimeterSelected.z,100.0*meterSelected.z,3e-14,
						"selected pivot z coordinate scales by 100" );
					const Ray meterRay(Point3(0,0,-3),Vector3(0,0,1));
					const Ray centimeterRay(Point3(0,0,-300),Vector3(0,0,1));
					const EquiangularSampling::Sample meterSample =
						EquiangularSampling::SampleDistance(
							meterRay,meterSelected,0.0,600.0/100.0,true,0.37);
					const EquiangularSampling::Sample centimeterSample =
						EquiangularSampling::SampleDistance(
							centimeterRay,centimeterSelected,0.0,600.0,true,0.37);
					CheckRelative( centimeterSample.t,100.0*meterSample.t,5e-14,
						"paired equiangular sample distance scales by 100" );
					CheckRelative( centimeterSample.pdf*100.0,meterSample.pdf,5e-14,
						"paired equiangular sample PDF carries the inverse-length Jacobian" );
					const Scalar meterQuery = 2.25;
					const Scalar meterDensity = meter->EquiangularDistancePdf(
						meterPivots,meterRay,0.0,6.0,true,meterQuery);
					const Scalar centimeterDensity = centimeter->EquiangularDistancePdf(
						centimeterPivots,centimeterRay,0.0,600.0,true,
						100.0*meterQuery);
					CheckRelative( centimeterDensity*100.0,meterDensity,5e-14,
						"complete fixed-U mixture density carries the inverse-length Jacobian" );
				}
			}
		}
		safe_release( meterCaster );
		safe_release( centimeterCaster );
		safe_release( meterJob );
		safe_release( centimeterJob );
	}

	void TestIndependentPivotVectorAndPowerMixture()
	{
		std::cout << "TestIndependentPivotVectorAndPowerMixture" << std::endl;
		const std::string scene = GlobalMediumScene() +
			"omni_light\n{\nname key\npower 3\ncolor 0.8 0.3 0.1\nposition 2 0 0\n}\n";
		IJobPriv* job = LoadScene( scene );
		IRayCaster* caster = nullptr;
		if( job ) {
			IShader* shader = job->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(&caster,false,0,*shader,true) && caster )
				caster->AttachScene( job->GetScene() );
		}
		const RayCaster* concrete = dynamic_cast<const RayCaster*>(caster);
		const LightSampler* lights = concrete ? concrete->GetLightSampler() : nullptr;
		const IMedium* fire = job ? job->GetScene()->GetGlobalMedium() : nullptr;
		const ILightManager::LightsList* sceneLights = job ?
			&job->GetScene()->GetLights()->getLights() : nullptr;
		Check( lights && fire && sceneLights && sceneLights->size()==1,
			"point-light plus flame pivot fixture prepares" );
		if( lights && fire && sceneLights && sceneLights->size()==1 ) {
			Check( lights->IsEquiangularPivotDistributionValid() &&
				lights->GetEquiangularPivotEntryCount()==2,
				"one positional light and one emissive medium form two pivot entries" );
			const Scalar lightPower = (*sceneLights)[0]->EstimateVisibleBandPower();
			const Scalar mediumPower = fire->GetThermalEmissionPowerProxy();
			const Scalar totalPower = lightPower + mediumPower;
			CheckRelative( lights->GetEquiangularPivotPower(0), lightPower, 1e-15,
				"positional pivot uses visible-band power rather than RGB exitance" );
			CheckRelative( lights->GetEquiangularPivotPower(1), mediumPower, 1e-15,
				"medium pivot uses the 4-pi-s-squared thermal power proxy" );
			CheckRelative( lights->GetEquiangularPivotSelectionPdf(0),
				lightPower/totalPower, 2e-15,
				"positional pivot pmf is normalized in the shared watt measure" );
			CheckRelative( lights->GetEquiangularPivotSelectionPdf(1),
				mediumPower/totalPower, 2e-15,
				"medium pivot pmf is normalized in the shared watt measure" );

			const std::vector<Scalar> vertexDraws = {
				0.11, 0.23, 0.31, 0.41, 0.53,
				0.67, 0.73, 0.79, 0.83, 0.89, 0.97 };
			FixedSampler sampler( vertexDraws );
			VolumeEmissionVertexSample vertexSample;
			const bool sampledVertex = lights->SampleVolumeEmissionVertex(
				sampler,vertexSample);
			const VolumeEmissionPivotState& pivots = vertexSample.Pivots();
			Check( sampledVertex && vertexSample.HasPivots() &&
				pivots.mediumPivots.size()==1,
				"pivot vector draws one unconditional point per emissive medium" );
			const VolumeEmissionSample& endpoint = vertexSample.Endpoint();
			Check( vertexSample.WasEndpointAttempted() && vertexSample.HasEndpoint() &&
				sampler.Consumed()==11,
				"NEE endpoint consumes a distinct draw after the complete pivot vector" );
			if( sampledVertex ) {
				FixedSampler expectedPivotSampler( std::vector<Scalar>(
					vertexDraws.begin(), vertexDraws.begin()+5) );
				VolumeEmissionPivotState expectedPivots;
				FixedSampler expectedEndpointSampler( std::vector<Scalar>(
					vertexDraws.begin()+5, vertexDraws.end()) );
				VolumeEmissionSample expectedEndpoint;
				const bool expectedPivotReady = lights->SampleVolumeEmissionPivots(
					expectedPivotSampler,expectedPivots);
				const bool expectedEndpointReady = lights->SampleVolumeEmission(
					expectedEndpointSampler,expectedEndpoint);
				Check( expectedPivotReady && expectedEndpointReady &&
					expectedPivots.mediumPivots.size()==1,
					"fixed draw ranges independently prepare the expected U and Y" );
				if( expectedPivotReady && expectedEndpointReady &&
					expectedPivots.mediumPivots.size()==1 ) {
					const Vector3 pivotError = Vector3Ops::mkVector3(
						pivots.mediumPivots[0], expectedPivots.mediumPivots[0] );
					const Vector3 endpointError = Vector3Ops::mkVector3(
						endpoint.point, expectedEndpoint.point );
					Check( Vector3Ops::Magnitude(pivotError) == 0.0 &&
						Vector3Ops::Magnitude(endpointError) == 0.0 &&
						endpoint.pdf == expectedEndpoint.pdf,
						"vertex sampling assigns the first five draws to U and the final six to Y" );
				}
				const Vector3 delta = Vector3Ops::mkVector3(
					endpoint.point, pivots.mediumPivots[0] );
				Check( Vector3Ops::Magnitude(delta) > 1e-12,
					"auxiliary medium pivot and NEE endpoint are different random variables" );

				FixedSampler unusedSampler( { 0.02, 0.04, 0.06, 0.08, 0.10 } );
				VolumeEmissionPivotState resolvedPivots;
				const bool resolved = lights->ResolveVolumeEmissionPivots(
					unusedSampler,&pivots,resolvedPivots);
				Check( resolved && unusedSampler.Consumed()==0 &&
					resolvedPivots.mediumPivots.size()==1 &&
					Vector3Ops::Magnitude(Vector3Ops::mkVector3(
						resolvedPivots.mediumPivots[0],pivots.mediumPivots[0]))==0.0,
					"march reuses the immutable vertex U without consuming replacement draws" );
				{
					const VolumeEmissionSegmentStateScope stateScope(
						VolumeEmissionSegmentState(true,false,&pivots) );
					Check( CurrentVolumeEmissionSegmentState().pivots==&pivots,
						"recursive segment state preserves the exact originating U identity" );
				}

				VolumeEmissionPivotState invalidSharedPivots;
				FixedSampler forbiddenFallback( { 0.12, 0.14, 0.16, 0.18, 0.20 } );
				Check( !lights->ResolveVolumeEmissionPivots(
						forbiddenFallback,&invalidSharedPivots,resolvedPivots) &&
					forbiddenFallback.Consumed()==0,
					"invalid shared U fails closed instead of regenerating a different conditioning state" );
			}

			Point3 selectedPivot;
			Scalar selectedPdf = 0.0;
			const bool selected = lights->SampleEquiangularPivot(
				pivots, 0.0, selectedPivot, selectedPdf );
			Check( selected && selectedPdf > 0.0 &&
				Vector3Ops::Magnitude(Vector3Ops::mkVector3(
					selectedPivot,lights->GetPositionalLightPosition(0)))==0.0 &&
				vertexSample.WasEndpointAttempted(),
				"point-light pivot label is forced while an independent flame endpoint was attempted" );

			const Ray ray( Point3(0,0,-3), Vector3(0,0,1) );
			const Scalar tMin = 0.0;
			const Scalar tMax = 6.0;
			const Scalar t = 2.25;
			const Scalar expectedDensity =
				lights->GetEquiangularPivotSelectionPdf(0) *
					EquiangularSampling::Pdf(
						ray, lights->GetPositionalLightPosition(0),
						tMin, tMax, true, t ) +
				lights->GetEquiangularPivotSelectionPdf(1) *
					EquiangularSampling::Pdf(
						ray, pivots.mediumPivots[0],
						tMin, tMax, true, t );
			CheckRelative( lights->EquiangularDistancePdf(
				pivots, ray, tMin, tMax, true, t ), expectedDensity, 2e-15,
				"fixed-U distance density sums every light and medium pivot entry" );

			Scalar integral = 0.0;
			const unsigned int bins = 20000;
			const Scalar dt = (tMax-tMin)/static_cast<Scalar>(bins);
			for( unsigned int i = 0; i < bins; ++i ) {
				integral += lights->EquiangularDistancePdf(
					pivots, ray, tMin, tMax, true,
					tMin+(static_cast<Scalar>(i)+0.5)*dt ) * dt;
			}
			CheckRelative( integral, 1.0, 2e-7,
				"combined fixed-U equiangular density is normalized" );
		}
		safe_release( caster );
		safe_release( job );
	}

	void TestForcedPointPivotMarchUsesLabeledEndpointDensity()
	{
		std::cout << "TestForcedPointPivotMarchUsesLabeledEndpointDensity" << std::endl;
		IJobPriv* job = LoadScene( TwoMediumPointPivotScene() );
		IRayCaster* caster = nullptr;
		const LightSampler* lights = PrepareLightSampler(job,caster);
		const IObject* objectA = job ?
			job->GetScene()->GetObjects()->GetItem("box_a") : nullptr;
		const IMedium* fireA = objectA ? objectA->GetInteriorMedium() : nullptr;
		Check( lights && fireA && lights->GetPositionalLightCount()==1 &&
			lights->GetVolumeEmissionMediumCount()==2 &&
			lights->GetEquiangularPivotEntryCount()==3,
			"forced point-pivot fixture prepares one light and two labeled fire media" );
		if( lights && fireA ) {
			FixedSampler vertexSampler( {
				0.11,0.17,0.23,0.29,0.31,
				0.37,0.41,0.43,0.47,0.53,
				0.59,0.61,0.67,0.71,0.73,0.79 } );
			VolumeEmissionVertexSample vertex;
			Check( lights->SampleVolumeEmissionVertex(vertexSampler,vertex) &&
				vertex.WasEndpointAttempted() && vertex.HasEndpoint() &&
				vertex.Pivots().mediumPivots.size()==2,
				"forced point-pivot collision retains independent U and labeled Y" );

			Point3 selectedPivot;
			Scalar selectedPdf = 0.0;
			const bool selected = lights->SampleEquiangularPivot(
				vertex.Pivots(),0.0,selectedPivot,selectedPdf);
			const Point3 expectedPointPivot = lights->GetPositionalLightPosition(0);
			Check( selected && selectedPdf>0.0 &&
				Vector3Ops::Magnitude(Vector3Ops::mkVector3(
					selectedPivot,expectedPointPivot))==0.0,
				"equiangular technique deterministically selects the point-light label" );

			const Ray marchRay(Point3(-2.9,0,0),Vector3(1,0,0));
			const Scalar segmentLength = 1.8;
			const EquiangularSampling::Sample pointSample =
				EquiangularSampling::SampleDistance(
					marchRay,selectedPivot,0.0,segmentLength,true,0.43);
			const Point3 collision = marchRay.PointAtLength(pointSample.t);
			const Scalar nm = 550.0;
			const MediumCoefficientsNM coefficients =
				fireA->GetCoefficientsNM(collision,nm);
			const MISWeights::LogDensity distanceDensity =
				lights->EvaluateVolumeEmissionDistanceLogDensityNM(
					*fireA,marchRay,segmentLength,true,&vertex.Pivots(),nm,
					pointSample.t,true);
			const MISWeights::LogDensity expectedDistanceDensity =
				MISWeights::EqualMixtureLogDensity(
					MISWeights::MakeLogDensityFromLogValue(
						fireA->EvalLogDistancePdfNM(
							marchRay,pointSample.t,true,segmentLength,nm)),
					MISWeights::MakeLogDensity(lights->EquiangularDistancePdf(
						vertex.Pivots(),marchRay,0.0,segmentLength,true,
						pointSample.t)));
			Check( pointSample.t>0.0 && pointSample.t<segmentLength &&
				coefficients.sigma_t>0.0 && distanceDensity.hasSupport &&
				expectedDistanceDensity.hasSupport,
				"forced point-pivot proposal produces a real fire collision" );
			CheckRelative( distanceDensity.value,expectedDistanceDensity.value,2e-14,
				"forced collision uses the full point-plus-media distance marginal" );

			const Scalar directionPdf = 0.25;
			const MISWeights::LogDensity marchDensity(
				true,log(directionPdf)+distanceDensity.value-
					2.0*log(pointSample.t));
			const Scalar perMediumPdf = fireA->ThermalEmissionPdf(collision);
			const Scalar labeledPdf = lights->VolumeEmissionPdf(*fireA,collision);
			const Scalar qMedium = labeledPdf/perMediumPdf;
			const Scalar aMedium = lights->GetEquiangularPivotSelectionPdf(1);
			CheckRelative( lights->GetEquiangularPivotPower(1),
				fireA->GetThermalEmissionPowerProxy(),2e-15,
				"a_m label belongs to the same fire medium as q_m^V" );
			const Scalar marchWeight =
				MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
					marchDensity,MISWeights::MakeLogDensity(labeledPdf),true,false);
			const Scalar neeWeight =
				MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
					MISWeights::MakeLogDensity(labeledPdf),marchDensity);
			const Scalar wrongAMediumWeight =
				MISWeights::VolumeEmissionMarchFamilyWeightFromLogDensities(
					marchDensity,MISWeights::MakeLogDensity(aMedium*perMediumPdf),
					true,false);
			Check( perMediumPdf>0.0 && labeledPdf>0.0 && qMedium>0.0 &&
				aMedium>0.0 && std::fabs(qMedium-aMedium)>0.05,
				"endpoint q_m^V and pivot a_m are materially different labels" );
			CheckRelative( marchWeight+neeWeight,1.0,2e-14,
				"forced point-pivot collision has complementary march and NEE weights" );
			Check( std::fabs(marchWeight-wrongAMediumWeight)>0.01,
				"substituting pivot a_m for labeled endpoint q_m^V is a RED control" );
		}
		safe_release(caster);
		safe_release(job);
	}

	void TestOpaqueGeometricVisibility()
	{
		std::cout << "TestOpaqueGeometricVisibility" << std::endl;
		IJobPriv* clearJob = LoadScene( GlobalMediumScene(false) );
		IJobPriv* blockedJob = LoadScene( GlobalMediumScene(true) );
		IJobPriv* shadowDisabledJob = LoadScene(
			GlobalMediumScene(true,false,false) );
		IJobPriv* nullBoundaryJob = LoadScene(
			GlobalMediumScene(true,false,true) );
		IRayCaster* clearCaster = nullptr;
		IRayCaster* blockedCaster = nullptr;
		IRayCaster* shadowDisabledCaster = nullptr;
		IRayCaster* nullBoundaryCaster = nullptr;
		if( clearJob ) {
			IShader* shader = clearJob->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(&clearCaster,false,0,*shader,true) && clearCaster )
				clearCaster->AttachScene( clearJob->GetScene() );
		}
		if( blockedJob ) {
			IShader* shader = blockedJob->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(&blockedCaster,false,0,*shader,true) && blockedCaster )
				blockedCaster->AttachScene( blockedJob->GetScene() );
		}
		if( shadowDisabledJob ) {
			IShader* shader = shadowDisabledJob->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(
				&shadowDisabledCaster,false,0,*shader,true) && shadowDisabledCaster )
				shadowDisabledCaster->AttachScene( shadowDisabledJob->GetScene() );
		}
		if( nullBoundaryJob ) {
			IShader* shader = nullBoundaryJob->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(
				&nullBoundaryCaster,false,0,*shader,true) && nullBoundaryCaster )
				nullBoundaryCaster->AttachScene( nullBoundaryJob->GetScene() );
		}
		const RayCaster* clearConcrete = dynamic_cast<const RayCaster*>(clearCaster);
		const RayCaster* blockedConcrete = dynamic_cast<const RayCaster*>(blockedCaster);
		const LightSampler* clearLights = clearConcrete ? clearConcrete->GetLightSampler() : nullptr;
		const LightSampler* blockedLights = blockedConcrete ? blockedConcrete->GetLightSampler() : nullptr;
		const RayCaster* shadowDisabledConcrete =
			dynamic_cast<const RayCaster*>(shadowDisabledCaster);
		const RayCaster* nullBoundaryConcrete =
			dynamic_cast<const RayCaster*>(nullBoundaryCaster);
		const LightSampler* shadowDisabledLights = shadowDisabledConcrete
			? shadowDisabledConcrete->GetLightSampler() : nullptr;
		const LightSampler* nullBoundaryLights = nullBoundaryConcrete
			? nullBoundaryConcrete->GetLightSampler() : nullptr;
		Check( clearLights && blockedLights && shadowDisabledLights && nullBoundaryLights,
			"clear, ordinary-interface, and exact-null visibility fixtures prepare" );

		std::vector<Scalar> replayValues;
		if( clearLights ) {
			for( unsigned int seed = 1; seed <= 256 && replayValues.empty(); ++seed ) {
				RecordingSampler sampler( seed );
				VolumeEmissionSample endpoint;
				if( clearLights->SampleVolumeEmission(sampler,endpoint) &&
					endpoint.point.z > 0.25 ) replayValues = sampler.Values();
			}
		}
		Check( !replayValues.empty(),
			"visibility fixture finds an endpoint beyond the blocker plane" );
		if( !replayValues.empty() && clearLights && blockedLights &&
			shadowDisabledLights && nullBoundaryLights && clearJob && blockedJob &&
			shadowDisabledJob && nullBoundaryJob ) {
			const RasterizerState rast = {0,0};
			const Ray viewRay( Point3(0,0,-1), Vector3(0,0,-1) );
			RayIntersectionGeometric ri( viewRay, rast );
			ri.ptIntersection = Point3(0,0,-1);
			ri.vNormal = Vector3(0,0,1);
			SpectralResponseBSDF* response = new SpectralResponseBSDF();
			FixedSampler clearSampler( replayValues );
			const Scalar clearContribution = clearLights->EvaluateVolumeDirectLightingNM(
				ri, *response, 550.0, clearSampler,
				clearJob->GetScene()->GetGlobalMedium(), true, nullptr, nullptr );
			FixedSampler blockedSampler( replayValues );
			const Scalar blockedContribution = blockedLights->EvaluateVolumeDirectLightingNM(
				ri, *response, 550.0, blockedSampler,
				blockedJob->GetScene()->GetGlobalMedium(), true, nullptr, nullptr );
			FixedSampler shadowDisabledSampler( replayValues );
			const Scalar shadowDisabledContribution =
				shadowDisabledLights->EvaluateVolumeDirectLightingNM(
					ri, *response, 550.0, shadowDisabledSampler,
					shadowDisabledJob->GetScene()->GetGlobalMedium(), true, nullptr, nullptr );
			FixedSampler nullBoundarySampler( replayValues );
			const Scalar nullBoundaryContribution =
				nullBoundaryLights->EvaluateVolumeDirectLightingNM(
					ri, *response, 550.0, nullBoundarySampler,
					nullBoundaryJob->GetScene()->GetGlobalMedium(), true, nullptr, nullptr );
			Check( clearContribution > 0.0,
				"unobstructed paired endpoint contributes positive volume NEE" );
			Check( blockedContribution == 0.0,
				"opaque geometry supplies the estimator visibility factor" );
			Check( shadowDisabledContribution == 0.0,
				"non-null interface blocks volume NEE independent of casts_shadows" );
			CheckRelative( nullBoundaryContribution, clearContribution, 2e-14,
				"exact null boundary passes volume NEE independent of casts_shadows" );
			safe_release( response );
		}
		safe_release( clearCaster );
		safe_release( blockedCaster );
		safe_release( shadowDisabledCaster );
		safe_release( nullBoundaryCaster );
		safe_release( clearJob );
		safe_release( blockedJob );
		safe_release( shadowDisabledJob );
		safe_release( nullBoundaryJob );
	}

	void TestConnectionMarchDensityThroughNullBoundaries()
	{
		std::cout << "TestConnectionMarchDensityThroughNullBoundaries" << std::endl;
		IJobPriv* clearJob = LoadScene( GlobalMediumScene(false) );
		IJobPriv* nullJob = LoadScene( GlobalMediumScene(true,false,true) );
		IJobPriv* blockedJob = LoadScene( GlobalMediumScene(true,false,false) );
		IRayCaster* clearCaster = nullptr;
		IRayCaster* nullCaster = nullptr;
		IRayCaster* blockedCaster = nullptr;
		const LightSampler* clearLights = PrepareLightSampler(clearJob,clearCaster);
		const LightSampler* nullLights = PrepareLightSampler(nullJob,nullCaster);
		const LightSampler* blockedLights = PrepareLightSampler(blockedJob,blockedCaster);
		const IMedium* fire = nullJob ? nullJob->GetScene()->GetGlobalMedium() : nullptr;
		Check( clearLights && nullLights && blockedLights && fire,
			"connection-density boundary fixtures prepare" );
		if( clearLights && nullLights && blockedLights && fire ) {
			FixedSampler pivotSampler( { 0.17, 0.29, 0.43, 0.61, 0.79 } );
			VolumeEmissionPivotState pivots;
			Check( nullLights->SampleVolumeEmissionPivots(pivotSampler,pivots),
				"connection-density fixture prepares shared U" );
			const Scalar nm = 550.0;
			const Scalar directionPdf = 0.25;
			const Ray fullRay( Point3(0,0,-0.9), Vector3(0,0,1) );
			const Scalar fullDistance = 1.4;
			Scalar transmittance = 0.0;
			const IMedium* endpointMedium = nullptr;
			MISWeights::LogDensity actual;
			const bool walked = nullLights->EvaluateVolumeEmissionConnectionNM(
				fullRay,fullDistance,fire,nullptr,nullptr,nm,pivots,directionPdf,
				transmittance,&endpointMedium,actual);
			const MISWeights::LogDensity firstNoEvent =
				nullLights->EvaluateVolumeEmissionDistanceLogDensityNM(
					*fire,fullRay,0.35,true,&pivots,nm,0.35,false);
			const Ray insideRay( Point3(0,0,-0.55), Vector3(0,0,1) );
			const MISWeights::LogDensity secondNoEvent =
				nullLights->EvaluateVolumeEmissionDistanceLogDensityNM(
					*fire,insideRay,0.10,true,&pivots,nm,0.10,false);
			const Ray finalRay( Point3(0,0,-0.45), Vector3(0,0,1) );
			const MISWeights::LogDensity finalScatter =
				nullLights->EvaluateVolumeEmissionDistanceLogDensityNM(
					*fire,finalRay,RISE_INFINITY,false,&pivots,nm,0.95,true);
			const Scalar expectedLog = log(directionPdf) + firstNoEvent.value +
				secondNoEvent.value + finalScatter.value - 2.0*log(fullDistance);
			Check( walked && transmittance > 0.0 && endpointMedium==fire &&
				actual.hasSupport && firstNoEvent.hasSupport &&
				secondNoEvent.hasSupport && finalScatter.hasSupport,
				"two exact-null crossings retain physical and proposal support" );
			CheckRelative( actual.value, expectedLog, 2e-13,
				"connection density carries both no-event atoms and originating r-squared" );

			Scalar blockedTr = 1.0;
			MISWeights::LogDensity blockedDensity(true,0.0);
			const IMedium* blockedEndpoint = fire;
			const IMedium* blockedFire = blockedJob->GetScene()->GetGlobalMedium();
			Check( blockedLights->EvaluateVolumeEmissionConnectionNM(
				fullRay,fullDistance,blockedFire,nullptr,nullptr,nm,pivots,
				directionPdf,blockedTr,&blockedEndpoint,blockedDensity) &&
				blockedTr==0.0 && !blockedDensity.hasSupport,
				"non-null interface terminates NEE and march support despite shadow flags" );

			const Scalar nearDistance = 0.2;
			Scalar nearTr = 0.0;
			const IMedium* nearEndpoint = nullptr;
			MISWeights::LogDensity nearDensity;
			const IMedium* clearFire = clearJob->GetScene()->GetGlobalMedium();
			Check( blockedLights->EvaluateVolumeEmissionConnectionNM(
				fullRay,nearDistance,blockedFire,nullptr,nullptr,nm,pivots,
				directionPdf,nearTr,&nearEndpoint,nearDensity) &&
				nearDensity.hasSupport && nearEndpoint==blockedFire,
				"endpoint before a non-null interface remains in march support" );
			const MISWeights::LogDensity boundedFinal =
				blockedLights->EvaluateVolumeEmissionDistanceLogDensityNM(
					*blockedFire,fullRay,0.35,true,&pivots,nm,nearDistance,true);
			const Scalar boundedExpected = log(directionPdf)+boundedFinal.value-
				2.0*log(nearDistance);
			CheckRelative( nearDensity.value,boundedExpected,2e-13,
				"NEE-side density normalizes against the downstream segment boundary" );

			Scalar clearTr = 0.0;
			const IMedium* clearEndpoint = nullptr;
			MISWeights::LogDensity clearDensity;
			Check( clearLights->EvaluateVolumeEmissionConnectionNM(
				fullRay,fullDistance,clearFire,nullptr,nullptr,nm,pivots,0.0,
				clearTr,&clearEndpoint,clearDensity) && !clearDensity.hasSupport,
				"zero direction marginal gives structural zero march support" );
		}
		safe_release( clearCaster );
		safe_release( nullCaster );
		safe_release( blockedCaster );
		safe_release( clearJob );
		safe_release( nullJob );
		safe_release( blockedJob );
	}

	void TestSurfaceClosureMISPartition()
	{
		std::cout << "TestSurfaceClosureMISPartition" << std::endl;
		IJobPriv* job = LoadScene( GlobalMediumScene(false) );
		IRayCaster* caster = nullptr;
		const LightSampler* lights = PrepareLightSampler(job,caster);
		const IMedium* fire = job ? job->GetScene()->GetGlobalMedium() : nullptr;
		Check( lights && fire, "surface closure MIS fixture prepares" );
		if( lights && fire ) {
			FixedSampler sampler( {
				0.13,0.23,0.31,0.47,0.59,
				0.67,0.71,0.79,0.83,0.89,0.97 } );
			VolumeEmissionVertexSample vertex;
			Check( lights->SampleVolumeEmissionVertex(sampler,vertex),
				"surface closure MIS draws U before independent Y" );
			const Scalar nm = 550.0;
			const Ray viewRay( Point3(0,0,-1), Vector3(0,0,-1) );
			const RasterizerState rast = {0,0};
			RayIntersectionGeometric ri( viewRay, rast );
			ri.ptIntersection = Point3(0,0,-1);
			ri.vNormal = Vector3(0,0,1);
			ri.vGeomNormal = ri.vNormal;
			ContinuationPathState noRoulette;
			noRoulette.pathDepth = 0;
			noRoulette.rrMinDepth = 8;
			noRoulette.rrThreshold = 0.5;
			noRoulette.importance = 1.0;
			const IContinuationClosureNM* lambert =
				CreateLambertianContinuationClosureNM(ri,0.8,noRoulette);
			ContinuationAvailability allAllowed;
			allAllowed.vertexMask = eContinuationLobeDiffuse;
			allAllowed.marchMask = eContinuationLobeDiffuse;
			Check( lambert != nullptr, "Lambertian spectral closure constructs" );
			if( lambert && vertex.HasEndpoint() ) {
				const VolumeEmissionSample& endpoint = vertex.Endpoint();
				Vector3 direction = Vector3Ops::mkVector3(
					endpoint.point,ri.ptIntersection);
				const Scalar distance = Vector3Ops::NormalizeMag(direction);
				const Scalar directionPdf = lambert->PdfReachMarginal(
					allAllowed.marchMask,direction);
				Scalar tr = 0.0;
				const IMedium* endpointMedium = nullptr;
				MISWeights::LogDensity marchDensity;
				const bool connected = lights->EvaluateVolumeEmissionConnectionNM(
					Ray(ri.ptIntersection,direction),distance,fire,nullptr,nullptr,nm,
					vertex.Pivots(),directionPdf,tr,&endpointMedium,marchDensity);
				const Scalar weight = MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
					MISWeights::MakeLogDensity(endpoint.pdf),marchDensity);
				const Scalar common = Vector3Ops::Dot(direction,ri.vNormal)*tr*
					endpoint.pMedium->GetThermalEmissionNM(endpoint.point,nm)/
					(distance*distance*endpoint.pdf);
				const Scalar expected = common*
					lambert->EvaluateSubset(allAllowed.marchMask,direction)*weight;
				const Scalar actual = lights->EvaluateVolumeDirectLightingFromClosureNM(
					ri,*lambert,allAllowed,nm,vertex,fire,nullptr,nullptr);
				Check( connected && endpointMedium==endpoint.pMedium &&
					marchDensity.hasSupport && weight > 0.0 && weight < 1.0,
					"allowed Lambertian response has a genuine march competitor" );
				CheckRelative( actual,expected,2e-14,
					"closure NEE applies the complementary family weight to f_A" );

				ContinuationAvailability capped;
				const Scalar cappedActual =
					lights->EvaluateVolumeDirectLightingFromClosureNM(
						ri,*lambert,capped,nm,vertex,fire,nullptr,nullptr);
				const Scalar cappedExpected = common*
					lambert->EvaluateSubset(lambert->GetLobeMask(),direction);
				CheckRelative( cappedActual,cappedExpected,2e-14,
					"per-type-capped response is confined to weight-one f_D" );

				// Back-face transport uses the closure's incident-ray-oriented frame.
				// The raw shading normal therefore has the opposite sign from the
				// valid outgoing cosine; §7.2.1 requires |cos(theta_x)|.
				RayIntersectionGeometric backRi(
					Ray(Point3(0,0,1),Vector3(0,0,1)),rast);
				backRi.bHit = true;
				backRi.ptIntersection = Point3(0,0,1);
				backRi.vNormal = Vector3(0,0,1);
				backRi.vGeomNormal = backRi.vNormal;
				backRi.onb.CreateFromW(backRi.vNormal);
				const IContinuationClosureNM* backLambert =
					CreateLambertianContinuationClosureNM(
						backRi,0.8,noRoulette);
				if( backLambert ) {
					Vector3 backDirection = Vector3Ops::mkVector3(
						endpoint.point,backRi.ptIntersection);
					const Scalar backDistance =
						Vector3Ops::NormalizeMag(backDirection);
					const Scalar backDirectionPdf =
						backLambert->PdfReachMarginal(
							allAllowed.marchMask,backDirection);
					Scalar backTr = 0.0;
					const IMedium* backEndpointMedium = nullptr;
					MISWeights::LogDensity backMarchDensity;
					const bool backConnected =
						lights->EvaluateVolumeEmissionConnectionNM(
							Ray(backRi.ptIntersection,backDirection),backDistance,
							fire,nullptr,nullptr,nm,vertex.Pivots(),
							backDirectionPdf,backTr,&backEndpointMedium,
							backMarchDensity);
					const Scalar backWeight =
						MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
							MISWeights::MakeLogDensity(endpoint.pdf),
							backMarchDensity);
					const Scalar backExpected =
						backLambert->EvaluateSubset(
							allAllowed.marchMask,backDirection)*
						std::fabs(Vector3Ops::Dot(
							backDirection,backRi.vNormal))*backTr*
						endpoint.pMedium->GetThermalEmissionNM(
							endpoint.point,nm)*backWeight/
						(backDistance*backDistance*endpoint.pdf);
					const Scalar backActual =
						lights->EvaluateVolumeDirectLightingFromClosureNM(
							backRi,*backLambert,allAllowed,nm,vertex,
							fire,nullptr,nullptr);
					Check( backConnected && backEndpointMedium==endpoint.pMedium &&
						backDirectionPdf>0.0 &&
						Vector3Ops::Dot(backDirection,backRi.vNormal)<0.0 &&
						backExpected>0.0,
						"back-face fixture has genuine closure and march support" );
					CheckRelative( backActual,backExpected,2e-14,
						"back-face surface volume NEE uses the absolute cosine" );
				}
				safe_release( backLambert );
			}

			const IContinuationClosureNM* phong =
				CreateIsotropicPhongContinuationClosureNM(
					ri,0.25,0.75,8.0,noRoulette);
			ContinuationAvailability diffuseOnly;
			diffuseOnly.vertexMask = eContinuationLobeDiffuse;
			diffuseOnly.marchMask = eContinuationLobeDiffuse;
			Check( phong != nullptr, "mixed Phong spectral closure constructs" );
			if( phong && vertex.HasEndpoint() ) {
				const VolumeEmissionSample& endpoint = vertex.Endpoint();
				Vector3 direction = Vector3Ops::mkVector3(
					endpoint.point,ri.ptIntersection);
				const Scalar distance = Vector3Ops::NormalizeMag(direction);
				const Scalar directionPdf = phong->PdfReachMarginal(
					diffuseOnly.marchMask,direction);
				Scalar tr = 0.0;
				const IMedium* endpointMedium = nullptr;
				MISWeights::LogDensity marchDensity;
				lights->EvaluateVolumeEmissionConnectionNM(
					Ray(ri.ptIntersection,direction),distance,fire,nullptr,nullptr,nm,
					vertex.Pivots(),directionPdf,tr,&endpointMedium,marchDensity);
				const Scalar weight = MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
					MISWeights::MakeLogDensity(endpoint.pdf),marchDensity);
				const Scalar common = Vector3Ops::Dot(direction,ri.vNormal)*tr*
					endpoint.pMedium->GetThermalEmissionNM(endpoint.point,nm)/
					(distance*distance*endpoint.pdf);
				const Scalar expected = common*(phong->EvaluateSubset(
					eContinuationLobeDiffuse,direction)*weight +
					phong->EvaluateSubset(eContinuationLobeGlossy,direction));
				const Scalar actual = lights->EvaluateVolumeDirectLightingFromClosureNM(
					ri,*phong,diffuseOnly,nm,vertex,fire,nullptr,nullptr);
				CheckRelative( actual,expected,2e-14,
					"mixed allowed+capped lobes add weighted f_A and weight-one f_D" );
			}

			ContinuationPathState rouletteState;
			rouletteState.pathDepth = 3;
			rouletteState.rrMinDepth = 3;
			rouletteState.rrThreshold = 2.0;
			rouletteState.importance = 1.0;
			const IContinuationClosureNM* terminalClosure =
				CreateLambertianContinuationClosureNM(ri,0.8,rouletteState);
			ContinuationAvailability totalTerminal;
			totalTerminal.vertexMask = 0;
			totalTerminal.marchMask = eContinuationLobeDiffuse;
			if( terminalClosure && vertex.HasEndpoint() ) {
				const VolumeEmissionSample& endpoint = vertex.Endpoint();
				Vector3 direction = Vector3Ops::mkVector3(
					endpoint.point,ri.ptIntersection);
				const Scalar distance = Vector3Ops::NormalizeMag(direction);
				const Scalar marchPdf = terminalClosure->PdfMarchMarginal(
					totalTerminal.marchMask,direction);
				const Scalar reachPdf = terminalClosure->PdfReachMarginal(
					totalTerminal.marchMask,direction);
				Scalar tr = 0.0;
				const IMedium* endpointMedium = nullptr;
				MISWeights::LogDensity marchDensity;
				lights->EvaluateVolumeEmissionConnectionNM(
					Ray(ri.ptIntersection,direction),distance,fire,nullptr,nullptr,nm,
					vertex.Pivots(),marchPdf,tr,&endpointMedium,marchDensity);
				const Scalar weight = MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
					MISWeights::MakeLogDensity(endpoint.pdf),marchDensity);
				const Scalar common = Vector3Ops::Dot(direction,ri.vNormal)*tr*
					endpoint.pMedium->GetThermalEmissionNM(endpoint.point,nm)/
					(distance*distance*endpoint.pdf);
				const Scalar expected = common*terminalClosure->EvaluateSubset(
					totalTerminal.marchMask,direction)*weight;
				const Scalar actual = lights->EvaluateVolumeDirectLightingFromClosureNM(
					ri,*terminalClosure,totalTerminal,nm,vertex,
					fire,nullptr,nullptr);
				ContinuationAvailability rouletteNonterminal;
				rouletteNonterminal.vertexMask = eContinuationLobeDiffuse;
				rouletteNonterminal.marchMask = eContinuationLobeDiffuse;
				Scalar reachTr = 0.0;
				const IMedium* reachEndpointMedium = nullptr;
				MISWeights::LogDensity reachDensity;
				lights->EvaluateVolumeEmissionConnectionNM(
					Ray(ri.ptIntersection,direction),distance,fire,nullptr,nullptr,nm,
					vertex.Pivots(),reachPdf,reachTr,&reachEndpointMedium,reachDensity);
				const Scalar reachWeight =
					MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
						MISWeights::MakeLogDensity(endpoint.pdf),reachDensity);
				const Scalar reachExpected = common*terminalClosure->EvaluateSubset(
					rouletteNonterminal.marchMask,direction)*reachWeight;
				const Scalar reachActual = lights->EvaluateVolumeDirectLightingFromClosureNM(
					ri,*terminalClosure,rouletteNonterminal,nm,vertex,
					fire,nullptr,nullptr);
				Check( marchPdf > reachPdf && reachPdf > 0.0,
					"terminal total-depth direction density omits ordinary roulette survival" );
				CheckRelative( actual,expected,2e-14,
					"terminal source-only segment competes at genuine roulette-free p_march" );
				Check( reachDensity.hasSupport && reachEndpointMedium==endpoint.pMedium &&
					reachWeight > weight && reachActual > actual,
					"nonterminal march density includes roulette survival before family MIS" );
				CheckRelative( reachActual,reachExpected,2e-14,
					"nonterminal closure NEE uses PdfReachMarginal rather than PdfMarchMarginal" );
			}
			safe_release( lambert );
			safe_release( phong );
			safe_release( terminalClosure );
		}
		safe_release( caster );
		safe_release( job );
	}

	void TestMediumPhaseClosureMISPartition()
	{
		std::cout << "TestMediumPhaseClosureMISPartition" << std::endl;
		IJobPriv* job = LoadScene( GlobalMediumScene(false) );
		IRayCaster* caster = nullptr;
		const LightSampler* lights = PrepareLightSampler(job,caster);
		const IMedium* fire = job ? job->GetScene()->GetGlobalMedium() : nullptr;
		const Point3 scatterPoint(0,0,-0.75);
		const Scalar nm = 550.0;
		const IPhaseFunction* phase = fire ?
			fire->MakeContinuationPhaseClosureNM(scatterPoint,nm) : nullptr;
		Check( lights && fire && phase,
			"medium phase-closure MIS fixture prepares retained fire closure" );
		if( lights && fire && phase ) {
			FixedSampler sampler( {
				0.19,0.27,0.37,0.49,0.57,
				0.63,0.69,0.77,0.81,0.91,0.95 } );
			VolumeEmissionVertexSample vertex;
			Check( lights->SampleVolumeEmissionVertex(sampler,vertex),
				"medium phase-closure MIS draws shared U and independent Y" );
			if( vertex.HasEndpoint() ) {
				const VolumeEmissionSample& endpoint = vertex.Endpoint();
				const Vector3 incomingDirection(0,0,1);
				Vector3 direction = Vector3Ops::mkVector3(
					endpoint.point,scatterPoint);
				const Scalar distance = Vector3Ops::NormalizeMag(direction);
				const Scalar phasePdf = phase->Pdf(incomingDirection,direction);
				const Scalar response = phase->Evaluate(incomingDirection,direction);
				const Scalar rrSurvival = 0.25;
				Scalar reachTr = 0.0;
				const IMedium* reachEndpoint = nullptr;
				MISWeights::LogDensity reachDensity;
				lights->EvaluateVolumeEmissionConnectionNM(
					Ray(scatterPoint,direction),distance,fire,nullptr,nullptr,nm,
					vertex.Pivots(),phasePdf*rrSurvival,reachTr,
					&reachEndpoint,reachDensity);
				const Scalar reachWeight =
					MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
						MISWeights::MakeLogDensity(endpoint.pdf),reachDensity);
				const Scalar common = reachTr*endpoint.pMedium->GetThermalEmissionNM(
					endpoint.point,nm)/(distance*distance*endpoint.pdf);
				MediumContinuationAvailability nonterminal;
				nonterminal.vertexAllowed = true;
				nonterminal.marchAllowed = true;
				const Scalar reachActual =
					lights->EvaluateVolumeDirectLightingFromPhaseClosureNM(
						scatterPoint,incomingDirection,*phase,nonterminal,rrSurvival,
						nm,vertex,fire,nullptr,nullptr);
				Check( reachDensity.hasSupport && reachEndpoint==endpoint.pMedium &&
					phasePdf > 0.0 && response > 0.0,
					"nonterminal medium closure has phase-times-RR march support" );
				CheckRelative( reachActual,common*response*reachWeight,2e-14,
					"medium closure NEE uses phase response and RR-weighted reach density" );

				Scalar terminalTr = 0.0;
				const IMedium* terminalEndpoint = nullptr;
				MISWeights::LogDensity terminalDensity;
				lights->EvaluateVolumeEmissionConnectionNM(
					Ray(scatterPoint,direction),distance,fire,nullptr,nullptr,nm,
					vertex.Pivots(),phasePdf,terminalTr,
					&terminalEndpoint,terminalDensity);
				const Scalar terminalWeight =
					MISWeights::VolumeEmissionFamilyWeightFromLogDensities(
						MISWeights::MakeLogDensity(endpoint.pdf),terminalDensity);
				MediumContinuationAvailability terminal;
				terminal.vertexAllowed = false;
				terminal.marchAllowed = true;
				const Scalar terminalActual =
					lights->EvaluateVolumeDirectLightingFromPhaseClosureNM(
						scatterPoint,incomingDirection,*phase,terminal,rrSurvival,
						nm,vertex,fire,nullptr,nullptr);
				Check( terminalDensity.hasSupport && terminalWeight < reachWeight &&
					terminalActual < reachActual,
					"terminal medium source segment omits ordinary roulette survival" );
				CheckRelative( terminalActual,common*response*terminalWeight,2e-14,
					"terminal medium NEE competes against roulette-free phase density" );

				MediumContinuationAvailability capped;
				const Scalar cappedActual =
					lights->EvaluateVolumeDirectLightingFromPhaseClosureNM(
						scatterPoint,incomingDirection,*phase,capped,rrSurvival,
						nm,vertex,fire,nullptr,nullptr);
				CheckRelative( cappedActual,common*response,2e-14,
					"volume-capped phase response is NEE-only at weight one" );
			}
		}
		safe_release( phase );
		safe_release( caster );
		safe_release( job );
	}

	void TestStandaloneEstimatorFormula()
	{
		std::cout << "TestStandaloneEstimatorFormula" << std::endl;
		IJobPriv* job = LoadScene( GlobalMediumScene() );
		IRayCaster* caster = nullptr;
		if( job ) {
			IShader* shader = job->GetShaders()->GetItem("global");
			if( shader && RISE_API_CreateRayCaster(&caster,false,0,*shader,true) && caster )
				caster->AttachScene( job->GetScene() );
		}
		const RayCaster* concrete = dynamic_cast<const RayCaster*>(caster);
		const LightSampler* lights = concrete ? concrete->GetLightSampler() : nullptr;
		Check( lights && lights->GetVolumeEmissionMediumCount() == 1,
			"global-fire estimator fixture prepares one emitter" );
		if( lights && job && caster ) {
			const std::vector<Scalar> randomValues = {
				0.21, 0.63, 0.42, 0.31, 0.57, 0.83
			};
			FixedSampler endpointSampler( randomValues );
			VolumeEmissionSample endpoint;
			const bool sampled = lights->SampleVolumeEmission(endpointSampler,endpoint);
			Check( sampled, "standalone estimator endpoint draw succeeds" );
			if( sampled ) {
				const Scalar nm = 550.0;
				const RasterizerState rast = {0,0};
				const Ray viewRay( Point3(0,0,-1), Vector3(0,0,-1) );
				RayIntersectionGeometric ri( viewRay, rast );
				ri.ptIntersection = Point3(0,0,-1);
				ri.vNormal = Vector3(0,0,1);
				Vector3 direction = Vector3Ops::mkVector3(endpoint.point,ri.ptIntersection);
				const Scalar distance = Vector3Ops::NormalizeMag(direction);
				Scalar tr = 0.0;
				const bool walked = EvaluateShadowMediumTransmittanceNM(
					Ray(ri.ptIntersection,direction), distance,
					job->GetScene()->GetGlobalMedium(), nullptr, job->GetScene(),
					false, nm, tr, nullptr );
				const Scalar expected = 0.8 * Vector3Ops::Dot(direction,ri.vNormal) * tr *
					endpoint.pMedium->GetThermalEmissionNM(endpoint.point,nm) /
					(distance*distance*endpoint.pdf);
				SpectralResponseBSDF* unit = new SpectralResponseBSDF();
				FixedSampler estimatorSampler( randomValues );
				const Scalar actual = lights->EvaluateVolumeDirectLightingNM(
					ri, *unit, nm, estimatorSampler,
					job->GetScene()->GetGlobalMedium(), false, nullptr, nullptr );
				Check( walked, "standalone estimator uses the complete shadow-medium walk" );
				CheckRelative( actual, expected, 2e-14,
					"surface volume NEE equals f cos Tr epsilon over r^2 labeled-pdf" );

				FixedSampler volumeEstimatorSampler( randomValues );
				const Scalar volumeActual = lights->EvaluateVolumeDirectLightingNM(
					ri, *unit, nm, volumeEstimatorSampler,
					job->GetScene()->GetGlobalMedium(), true, nullptr, nullptr );
				const Scalar volumeExpected = expected /
					Vector3Ops::Dot(direction,ri.vNormal);
				CheckRelative( volumeActual, volumeExpected, 2e-14,
					"medium volume NEE uses phase response without a second sigma_s or cosine" );
				safe_release( unit );
			}
		}
		safe_release( caster );
		safe_release( job );
	}

	// Proxy medium identical to an underlying fire medium except its thermal-
	// emission importance is zeroed so LightSampler omits volume NEE (pure
	// collision-march reference).
	class MarchOnlyMediumProxy final :
		public virtual IMedium,
		public virtual Reference
	{
	public:
		explicit MarchOnlyMediumProxy( const IMedium& inner ) : inner_(inner)
		{
			inner_.addref();
		}
		MediumCoefficients GetCoefficients( const Point3& pt ) const override { return inner_.GetCoefficients(pt); }
		MediumCoefficientsNM GetCoefficientsNM( const Point3& pt, const Scalar nm ) const override { return inner_.GetCoefficientsNM(pt, nm); }
		const IPhaseFunction* GetPhaseFunction() const override { return inner_.GetPhaseFunction(); }
		Scalar SampleDistance( const Ray& ray, const Scalar maxDist, ISampler& sampler, bool& scattered ) const override { return inner_.SampleDistance(ray, maxDist, sampler, scattered); }
		Scalar SampleDistanceNM( const Ray& ray, const Scalar maxDist, const Scalar nm, ISampler& sampler, bool& scattered ) const override { return inner_.SampleDistanceNM(ray, maxDist, nm, sampler, scattered); }
		RISEPel EvalTransmittance( const Ray& ray, const Scalar dist ) const override { return inner_.EvalTransmittance(ray, dist); }
		Scalar EvalTransmittanceNM( const Ray& ray, const Scalar dist, const Scalar nm ) const override { return inner_.EvalTransmittanceNM(ray, dist, nm); }
		bool IsHomogeneous() const override { return inner_.IsHomogeneous(); }
		DistanceSample SampleDistanceWithPdf( const Ray& ray, const Scalar maxDist, ISampler& sampler ) const override { return inner_.SampleDistanceWithPdf(ray, maxDist, sampler); }
		DistanceSample SampleDistanceWithPdfNM( const Ray& ray, const Scalar maxDist, const Scalar nm, ISampler& sampler ) const override { return inner_.SampleDistanceWithPdfNM(ray, maxDist, nm, sampler); }
		Scalar EvalDistancePdf( const Ray& ray, const Scalar t, const bool scattered, const Scalar maxDist ) const override { return inner_.EvalDistancePdf(ray, t, scattered, maxDist); }
		Scalar EvalDistancePdfNM( const Ray& ray, const Scalar t, const bool scattered, const Scalar maxDist, const Scalar nm ) const override { return inner_.EvalDistancePdfNM(ray, t, scattered, maxDist, nm); }
		bool GetBoundingBox( Point3& bbMin, Point3& bbMax ) const override { return inner_.GetBoundingBox(bbMin, bbMax); }
		bool IsFireMedium() const override { return inner_.IsFireMedium(); }
		Scalar GetThermalEmissionNM( const Point3& pt, const Scalar nm ) const override { return inner_.GetThermalEmissionNM(pt, nm); }
		Scalar EvalLogDistancePdfNM( const Ray& ray, const Scalar t, const bool scattered, const Scalar maxDist, const Scalar nm ) const override { return inner_.EvalLogDistancePdfNM(ray, t, scattered, maxDist, nm); }
		const IPhaseFunction* MakePhaseClosure( const Point3& pt, const Scalar nm ) const override { return inner_.MakePhaseClosure(pt, nm); }
		Scalar GetThermalEmissionImportance() const override { return 0.0; }
		Scalar GetThermalEmissionPowerProxy() const override { return 0.0; }
		bool SampleThermalEmission( ISampler&, Point3&, Scalar& pdf ) const override { pdf = 0.0; return false; }
		Scalar ThermalEmissionPdf( const Point3& ) const override { return 0.0; }
		Scalar GetMinimumPositiveThermalEmissionPdf() const override { return 0.0; }
		const IPhaseFunction* MakeContinuationPhaseClosurePel( const Point3& pt ) const override { return inner_.MakeContinuationPhaseClosurePel(pt); }
		const IPhaseFunction* MakeContinuationPhaseClosureNM( const Point3& pt, const Scalar nm ) const override { return inner_.MakeContinuationPhaseClosureNM(pt, nm); }
		Scalar EstimateChemEmissionSegmentNM( const Ray& ray, const Scalar a, const Scalar b, const Scalar nm, ISampler& s ) const override { return inner_.EstimateChemEmissionSegmentNM(ray, a, b, nm, s); }
		const IPhaseFunction* MakePhaseClosurePel( const Point3& pt ) const override { return inner_.MakePhaseClosurePel(pt); }
		RISEPel GetThermalEmissionPel( const Point3& pt ) const override { return inner_.GetThermalEmissionPel(pt); }
		RISEPel EvalDeterministicTransmittancePel( const Ray& ray, const Scalar dist ) const override { return inner_.EvalDeterministicTransmittancePel(ray, dist); }
		Scalar EvalEquiangularStrategyWeight( const Ray& ray, const Scalar a, const Scalar b ) const override { return inner_.EvalEquiangularStrategyWeight(ray, a, b); }
		Scalar EvalLogDistancePdf( const Ray& ray, const Scalar t, const bool scattered, const Scalar maxDist ) const override { return inner_.EvalLogDistancePdf(ray, t, scattered, maxDist); }
		bool HasActiveVolumeEmission( const bool spectralDomain ) const override { return inner_.HasActiveVolumeEmission(spectralDomain); }
		Scalar GetChemEmissionNM( const Point3& pt, const Scalar nm ) const override { return inner_.GetChemEmissionNM(pt, nm); }
	protected:
		~MarchOnlyMediumProxy() override { inner_.release(); }
	private:
		const IMedium& inner_;
	};

	std::string Phase1ReceiverFireScene(
		const bool withPassthroughCurtain,
		const Scalar curtainZ = 0.5,
		const bool withAreaLight = false )
	{
		std::ostringstream s;
		s << "RISE ASCII SCENE 7\n"
		  << "standard_shader\n{\nname global\n}\n"
		  << "null_boundary_material\n{\nname medium_boundary\n}\n"
		  << "uniformcolor_painter\n{\nname p_white\ncolor 0.8 0.8 0.8\n}\n"
		  << "lambertian_material\n{\nname m_placeholder\nreflectance p_white\n}\n"
		  << "scalar_painter\n{\nname carbon\nvalue 0.06\n}\n"
		  << "scalar_painter\n{\nname temperature\nvalue 1800\n}\n"
		  << "multichannel_heterogeneous_medium\n{\n"
		  << "name fire\nchannel_carbon painter carbon\nchannel_temperature painter temperature\n"
		  << "chem_model none\nbake_resolution 4 4 4\n"
		  << "bbox_min -0.35 -0.35 1.0\nbbox_max 0.35 0.35 1.7\n"
		  << "optical_record synthetic_regression_v1\n}\n"
		  << "box_geometry\n{\nname fire_geom\nwidth 0.7\nheight 0.7\ndepth 0.7\n}\n"
		  << "standard_object\n{\nname fire_box\ngeometry fire_geom\nmaterial medium_boundary\n"
		  << "position 0 0 1.35\ninterior_medium fire\ncasts_shadows FALSE\n}\n"
		  << "box_geometry\n{\nname receiver_geom\nwidth 2.0\nheight 2.0\ndepth 0.1\n}\n"
		  << "standard_object\n{\nname receiver_obj\ngeometry receiver_geom\nmaterial m_placeholder\n"
		  << "position 0 0 -0.05\n}\n";
		if( withPassthroughCurtain ) {
			const Scalar cw = ( curtainZ > 1.0 && curtainZ < 1.7 ) ? 0.6 : 2.0;
			s << "box_geometry\n{\nname curtain_geom\nwidth " << cw << "\nheight " << cw << "\ndepth 0.01\n}\n"
			  << "standard_object\n{\nname curtain_obj\ngeometry curtain_geom\nmaterial m_placeholder\n"
			  << "position 0 0 " << curtainZ << "\n}\n";
		}
		if( withAreaLight ) {
			s << "uniformcolor_painter\n{\nname p_emit\ncolor 1.0 1.0 1.0\n}\n"
			  << "lambertian_luminaire_material\n{\nname m_light\nexitance p_emit\nscale 0.25\nmaterial none\n}\n"
			  << "box_geometry\n{\nname light_geom\nwidth 1.2\nheight 1.2\ndepth 0.02\n}\n"
			  << "standard_object\n{\nname light_obj\ngeometry light_geom\nmaterial m_light\n"
			  << "position 0 0 2.4\n}\n";
		}
		return s.str();
	}

	void TestPhase1MaterialVolumeNEEUnbiasednessNM()
	{
		std::cout << "TestPhase1MaterialVolumeNEEUnbiasednessNM" << std::endl;

		UniformColorPainter* diff = new UniformColorPainter(RISEPel(0.4, 0.3, 0.2)); diff->addref();
		UniformColorPainter* spec = new UniformColorPainter(RISEPel(0.7, 0.6, 0.5)); spec->addref();
		UniformColorPainter* tint = new UniformColorPainter(RISEPel(0.95, 0.9, 0.85)); tint->addref();
		UniformScalarPainter* ax = new UniformScalarPainter(0.32); ax->addref();
		UniformScalarPainter* ay = new UniformScalarPainter(0.32); ay->addref();
		UniformScalarPainter* ior15 = new UniformScalarPainter(1.5); ior15->addref();
		UniformScalarPainter* ext0 = new UniformScalarPainter(0.0); ext0->addref();
		UniformScalarPainter* w08 = new UniformScalarPainter(0.8); w08->addref();
		UniformScalarPainter* r018 = new UniformScalarPainter(0.18); r018->addref();
		UniformScalarPainter* r045 = new UniformScalarPainter(0.45); r045->addref();
		UniformScalarPainter* th01 = new UniformScalarPainter(0.1); th01->addref();
		UniformScalarPainter* ab02 = new UniformScalarPainter(0.2); ab02->addref();
		UniformScalarPainter* alpha2 = new UniformScalarPainter(2.0); alpha2->addref();
		UniformScalarPainter* medRatio = new UniformScalarPainter(0.4); medRatio->addref();
		UniformScalarPainter* medScat = new UniformScalarPainter(3.0); medScat->addref();
		UniformScalarPainter* medG = new UniformScalarPainter(0.25); medG->addref();
		UniformScalarPainter* tau95 = new UniformScalarPainter(0.95); tau95->addref();
		UniformScalarPainter* scatSharp = new UniformScalarPainter(1000000.0); scatSharp->addref();
		UniformScalarPainter* w028 = new UniformScalarPainter(0.28); w028->addref();
		UniformScalarPainter* w072 = new UniformScalarPainter(0.72); w072->addref();

		GGXMaterial* ggx = new GGXMaterial(*diff, *spec, *ax, *ay, *ior15, *ext0, eFresnelSchlickF0); ggx->addref();
		OrenNayarMaterial* oren = new OrenNayarMaterial(*diff, *r045); oren->addref();
		CoatedMaterial* coatedOren = new CoatedMaterial(*oren, *w08, *ior15, *r018, *th01, *ab02, *tint); coatedOren->addref();
		CoatedMaterial* coatedGGX = new CoatedMaterial(*ggx, *w08, *ior15, *r018, *th01, *ab02, *tint); coatedGGX->addref();
		HairPainters hp = {};
		hp.color = diff; hp.beta_m = ax; hp.beta_n = r045; hp.alpha = alpha2; hp.ior = ior15;
		hp.medulla_ratio = medRatio; hp.medulla_scatter = medScat; hp.medulla_g = medG;
		HairMaterial* hairMed = new HairMaterial(hp); hairMed->addref();
		RoughDielectricMaterial* rdiel = new RoughDielectricMaterial(*ior15, *ax, *ay); rdiel->addref();
		DielectricMaterial* diel = new DielectricMaterial(*tau95, *ior15, *scatSharp, false); diel->addref();
		const IMaterial* rainChildren[1] = { ggx };
		const IScalarPainter* rainWeights[1] = { w028 };
		const IRayIntersectionModifier* rainMods[1] = { nullptr };
		MixMaterial* mixRain = new MixMaterial(rainChildren, rainWeights, rainMods, 1, w072); mixRain->addref();

		struct CaseSpec {
			const char* name;
			IMaterial* receiverMat;
			IMaterial* curtainMat;
			Scalar curtainZ;
			bool withAreaLight;
			Ray cameraRay;
			unsigned int maxDepth;
			unsigned int maxDiffuseBounce;
			bool expectVarianceReduction;
		};

		const Ray frontViewRay(Point3(0.0, 0.0, 0.5), Vector3(0.0, 0.0, -1.0));
		const Ray obliqueFrontRay(Point3(0.25, 0.1, 0.5), Vector3Ops::Normalize(Vector3(-0.25, -0.1, -0.5)));
		// For transmissive glass / rough dielectric: look from z=-0.5 in +z direction THROUGH slab at z=[-0.1, 0] toward fire at z=[1.0, 1.7]
		const Ray throughSlabRay(Point3(0.0, 0.0, -0.5), Vector3(0.0, 0.0, 1.0));

		const CaseSpec cases[] = {
			{ "GGX", ggx, nullptr, 0.5, false, obliqueFrontRay, 3, 4, true },
			{ "Coated(OrenNayar)", coatedOren, nullptr, 0.5, false, obliqueFrontRay, 3, 4, true },
			{ "Coated(GGX)", coatedGGX, nullptr, 0.5, false, obliqueFrontRay, 3, 4, true },
			{ "Hair(YanMedulla)", hairMed, nullptr, 0.5, false, obliqueFrontRay, 3, 4, true },
			{ "RoughDielectric(transmissive)", rdiel, nullptr, 0.5, false, throughSlabRay, 4, 4, false },
			{ "Dielectric(pure-delta slab)", diel, nullptr, 0.5, false, throughSlabRay, 4, 4, false },
			{ "Mix(GGX+passthrough curtain front)", oren, mixRain, 0.5, false, frontViewRay, 3, 4, false },
			// [P0 #1]: passthrough curtain BISECTING the fire box (z = 1.35 inside [1.0, 1.7])
			{ "Mix(GGX+passthrough bisecting fire)", oren, mixRain, 1.35, false, frontViewRay, 3, 4, false },
			// [P0 #3]: area light + fire under per-type bounce cap (maxDiffuseBounce = 0 on GGX & OrenNayar)
			{ "GGX + area light (maxDiffuse=0)", ggx, nullptr, 0.5, true, obliqueFrontRay, 3, 0, false },
			{ "OrenNayar + area light (maxDiffuse=0)", oren, nullptr, 0.5, true, obliqueFrontRay, 3, 0, false },
			// Round 2 [P0 #2]: terminal depth (maxDepth = 1) with area light + fire
			{ "OrenNayar + area light (maxDepth=1)", oren, nullptr, 0.5, true, obliqueFrontRay, 1, 4, false },
			// Round 2 [P0 #1]: multi-bounce volume scatter -> area light behind fire box (depth=3, diffuse=4)
			{ "OrenNayar + area light (multi-bounce through fire)", oren, nullptr, 0.5, true, obliqueFrontRay, 3, 4, true }
		};

		const Scalar nm = 580.0;
		const RasterizerState rast = {0, 0};

		for( const CaseSpec& tc : cases ) {
			const bool hasCurtain = (tc.curtainMat != nullptr);
			IJobPriv* neeJob = LoadScene( Phase1ReceiverFireScene(hasCurtain, tc.curtainZ, tc.withAreaLight) );
			IJobPriv* refJob = LoadScene( Phase1ReceiverFireScene(hasCurtain, tc.curtainZ, tc.withAreaLight) );
			Check(neeJob && refJob, (std::string(tc.name) + " scenes load").c_str());
			if( !neeJob || !refJob ) {
				safe_release(neeJob); safe_release(refJob);
				continue;
			}
			IObjectPriv* neeRecv = neeJob->GetScene()->GetObjects()->GetItem("receiver_obj");
			IObjectPriv* refRecv = refJob->GetScene()->GetObjects()->GetItem("receiver_obj");
			if( neeRecv ) neeRecv->AssignMaterial(*tc.receiverMat);
			if( refRecv ) refRecv->AssignMaterial(*tc.receiverMat);
			if( hasCurtain ) {
				IObjectPriv* neeCurt = neeJob->GetScene()->GetObjects()->GetItem("curtain_obj");
				IObjectPriv* refCurt = refJob->GetScene()->GetObjects()->GetItem("curtain_obj");
				if( neeCurt ) neeCurt->AssignMaterial(*tc.curtainMat);
				if( refCurt ) refCurt->AssignMaterial(*tc.curtainMat);
			}

			// Swap refJob's fire box interior medium to MarchOnlyMediumProxy
			IObjectPriv* refFireBox = refJob->GetScene()->GetObjects()->GetItem("fire_box");
			if( refFireBox && refFireBox->GetInteriorMedium() ) {
				MarchOnlyMediumProxy* proxy = new MarchOnlyMediumProxy(*refFireBox->GetInteriorMedium());
				refFireBox->AssignInteriorMedium(*proxy);
				safe_release(proxy);
			}

			IRayCaster* neeCaster = nullptr;
			IRayCaster* refCaster = nullptr;
			const LightSampler* neeLights = PrepareLightSampler(neeJob, neeCaster);
			const LightSampler* refLights = PrepareLightSampler(refJob, refCaster);
			Check(neeLights && neeLights->GetVolumeEmissionMediumCount() == 1 &&
				refLights && refLights->GetVolumeEmissionMediumCount() == 0,
				(std::string(tc.name) + " NEE vs march-only casters prepared").c_str());

			if( neeCaster && refCaster ) {
				StabilityConfig sc;
				sc.maxDiffuseBounce = tc.maxDiffuseBounce;
				sc.maxGlossyBounce = 4;
				sc.maxTransmissionBounce = 4;
				sc.maxTranslucentBounce = 4;
				PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
				pt->SetMaxPathDepth(tc.maxDepth);

				auto runStats = [&]( const IScene& scene, const IRayCaster& caster,
					const unsigned int N, const unsigned int seed, Scalar& mean, Scalar& se, Scalar& var ) {
					RandomNumberGenerator rng(seed);
					RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
					IndependentSampler sampler(rng);
					long double s1 = 0.0, s2 = 0.0;
					for( unsigned int i = 0; i < N; ++i ) {
						const Scalar v = pt->IntegrateRayNM(rc, rast, tc.cameraRay, nm, scene, caster, sampler, nullptr, nullptr);
						s1 += v;
						s2 += static_cast<long double>(v) * v;
					}
					const long double n = static_cast<long double>(N);
					const long double m = s1 / n;
					const long double v = (s2 - s1 * s1 / n) / (n - 1.0);
					mean = static_cast<Scalar>(m);
					var = static_cast<Scalar>(v > 0.0 ? v : 0.0);
					se = std::sqrt(var / static_cast<Scalar>(N));
				};

				Scalar neeMean = 0, neeSE = 0, neeVar = 0;
				Scalar refMean = 0, refSE = 0, refVar = 0;
				runStats(*neeJob->GetScene(), *neeCaster, 12000u, 202601u, neeMean, neeSE, neeVar);
				runStats(*refJob->GetScene(), *refCaster, 36000u, 202602u, refMean, refSE, refVar);

				const Scalar combinedSE = std::sqrt(neeSE * neeSE + refSE * refSE);
				const Scalar zScore = combinedSE > 0.0 ? std::fabs(neeMean - refMean) / combinedSE : 0.0;
				std::cout << "  [" << tc.name << "] NEE=" << neeMean << " (SE=" << neeSE << ") vs REF="
				          << refMean << " (SE=" << refSE << ") z=" << zScore
				          << " varRatio=" << (refVar > 0 ? neeVar / refVar : 0) << std::endl;

				Check(refMean > 0.0 && neeMean > 0.0, (std::string(tc.name) + " positive fire radiance").c_str());
				Check(zScore < 3.5 || std::fabs(neeMean - refMean) <= 0.02 * refMean,
					(std::string(tc.name) + " NEE-on matches high-SPP NEE-off (unbiased)").c_str());
				if( tc.expectVarianceReduction ) {
					Check(neeVar < refVar, (std::string(tc.name) + " volume NEE reduces variance").c_str());
				}
				safe_release(pt);
			}
			safe_release(refCaster); safe_release(neeCaster);
			safe_release(refJob); safe_release(neeJob);
		}

		safe_release(mixRain); safe_release(diel); safe_release(rdiel);
		safe_release(hairMed); safe_release(coatedGGX); safe_release(coatedOren);
		safe_release(oren); safe_release(ggx);
		safe_release(w072); safe_release(w028); safe_release(scatSharp); safe_release(tau95);
		safe_release(medG); safe_release(medScat); safe_release(medRatio); safe_release(alpha2);
		safe_release(ab02); safe_release(th01); safe_release(r045); safe_release(r018);
		safe_release(w08); safe_release(ext0); safe_release(ior15); safe_release(ay); safe_release(ax);
		safe_release(tint); safe_release(spec); safe_release(diff);
	}

	void TestPhase2MaterialVolumeNEEUnbiasednessPel()
	{
		std::cout << "TestPhase2MaterialVolumeNEEUnbiasednessPel" << std::endl;

		UniformColorPainter* diff = new UniformColorPainter(RISEPel(0.45, 0.32, 0.18)); diff->addref();
		UniformColorPainter* spec = new UniformColorPainter(RISEPel(0.70, 0.55, 0.40)); spec->addref();
		UniformColorPainter* tint = new UniformColorPainter(RISEPel(0.95, 0.90, 0.85)); tint->addref();
		UniformScalarPainter* ax = new UniformScalarPainter(0.32); ax->addref();
		UniformScalarPainter* ay = new UniformScalarPainter(0.32); ay->addref();
		UniformScalarPainter* ior15 = new UniformScalarPainter(1.5); ior15->addref();
		UniformScalarPainter* ext0 = new UniformScalarPainter(0.0); ext0->addref();
		UniformScalarPainter* w08 = new UniformScalarPainter(0.8); w08->addref();
		UniformScalarPainter* r018 = new UniformScalarPainter(0.18); r018->addref();
		UniformScalarPainter* r045 = new UniformScalarPainter(0.45); r045->addref();
		UniformScalarPainter* th01 = new UniformScalarPainter(0.1); th01->addref();
		UniformScalarPainter* ab02 = new UniformScalarPainter(0.2); ab02->addref();
		UniformScalarPainter* alpha2 = new UniformScalarPainter(2.0); alpha2->addref();
		UniformScalarPainter* medRatio = new UniformScalarPainter(0.4); medRatio->addref();
		UniformScalarPainter* medScat = new UniformScalarPainter(3.0); medScat->addref();
		UniformScalarPainter* medG = new UniformScalarPainter(0.25); medG->addref();
		UniformScalarPainter* tau95 = new UniformScalarPainter(0.95); tau95->addref();
		UniformScalarPainter* scatSharp = new UniformScalarPainter(1000000.0); scatSharp->addref();
		UniformScalarPainter* w028 = new UniformScalarPainter(0.28); w028->addref();
		UniformScalarPainter* w072 = new UniformScalarPainter(0.72); w072->addref();
		UniformScalarPainter* phongExp = new UniformScalarPainter(24.0); phongExp->addref();

		LambertianMaterial* lamb = new LambertianMaterial(*diff); lamb->addref();
		OrenNayarMaterial* oren = new OrenNayarMaterial(*diff, *r045); oren->addref();
		IsotropicPhongMaterial* phong = new IsotropicPhongMaterial(*diff, *spec, *phongExp); phong->addref();
		GGXMaterial* ggx = new GGXMaterial(*diff, *spec, *ax, *ay, *ior15, *ext0, eFresnelSchlickF0); ggx->addref();
		CoatedMaterial* coatedOren = new CoatedMaterial(*oren, *w08, *ior15, *r018, *th01, *ab02, *tint); coatedOren->addref();
		CoatedMaterial* coatedGGX = new CoatedMaterial(*ggx, *w08, *ior15, *r018, *th01, *ab02, *tint); coatedGGX->addref();
		HairPainters hp = {};
		hp.color = diff; hp.beta_m = ax; hp.beta_n = r045; hp.alpha = alpha2; hp.ior = ior15;
		hp.medulla_ratio = medRatio; hp.medulla_scatter = medScat; hp.medulla_g = medG;
		HairMaterial* hairMed = new HairMaterial(hp); hairMed->addref();
		RoughDielectricMaterial* rdiel = new RoughDielectricMaterial(*ior15, *ax, *ay); rdiel->addref();
		DielectricMaterial* diel = new DielectricMaterial(*tau95, *ior15, *scatSharp, false); diel->addref();
		const IMaterial* rainChildren[1] = { ggx };
		const IScalarPainter* rainWeights[1] = { w028 };
		const IRayIntersectionModifier* rainMods[1] = { nullptr };
		MixMaterial* mixRain = new MixMaterial(rainChildren, rainWeights, rainMods, 1, w072); mixRain->addref();

		struct CaseSpec {
			const char* name;
			IMaterial* receiverMat;
			IMaterial* curtainMat;
			Scalar curtainZ;
			bool withAreaLight;
			Ray cameraRay;
			unsigned int maxDepth;
			unsigned int maxDiffuseBounce;
			unsigned int rrMinDepth;
			Scalar rrThreshold;
			bool expectVarianceReduction;
		};

		const Ray frontViewRay(Point3(0.0, 0.0, 0.5), Vector3(0.0, 0.0, -1.0));
		const Ray obliqueFrontRay(Point3(0.25, 0.1, 0.5), Vector3Ops::Normalize(Vector3(-0.25, -0.1, -0.5)));
		const Ray throughSlabRay(Point3(0.0, 0.0, -0.5), Vector3(0.0, 0.0, 1.0));
		// Direct view into the fire box to test chromatic fire phase-closure scatter + RR
		const Ray intoFireRay(Point3(0.0, 0.0, 0.5), Vector3(0.0, 0.0, 1.0));

		const CaseSpec cases[] = {
			{ "Pel Lambertian", lamb, nullptr, 0.5, false, obliqueFrontRay, 3, 4, 3, 0.05, true },
			{ "Pel OrenNayar", oren, nullptr, 0.5, false, obliqueFrontRay, 3, 4, 3, 0.05, true },
			{ "Pel IsotropicPhong", phong, nullptr, 0.5, false, obliqueFrontRay, 3, 4, 3, 0.05, true },
			{ "Pel GGX", ggx, nullptr, 0.5, false, obliqueFrontRay, 3, 4, 3, 0.05, true },
			{ "Pel Coated(OrenNayar)", coatedOren, nullptr, 0.5, false, obliqueFrontRay, 3, 4, 3, 0.05, true },
			{ "Pel Coated(GGX)", coatedGGX, nullptr, 0.5, false, obliqueFrontRay, 3, 4, 3, 0.05, true },
			{ "Pel Hair(YanMedulla)", hairMed, nullptr, 0.5, false, obliqueFrontRay, 3, 4, 3, 0.05, true },
			{ "Pel RoughDielectric(transmissive)", rdiel, nullptr, 0.5, false, throughSlabRay, 4, 4, 3, 0.05, false },
			{ "Pel Dielectric(pure-delta slab)", diel, nullptr, 0.5, false, throughSlabRay, 4, 4, 3, 0.05, false },
			{ "Pel Mix(GGX+passthrough bisecting)", oren, mixRain, 1.35, false, frontViewRay, 3, 4, 3, 0.05, false },
			{ "Pel GGX + area light (maxDiffuse=0)", ggx, nullptr, 0.5, true, obliqueFrontRay, 3, 0, 3, 0.05, false },
			{ "Pel OrenNayar + area light (maxDepth=1)", oren, nullptr, 0.5, true, obliqueFrontRay, 1, 4, 3, 0.05, false },
			// [P0 #4]: chromatic fire phase scatter with aggressive RR (rrMinDepth=0, rrThreshold=2.0)
			{ "Pel ChromaticPhaseScatter(intermediateRR)", oren, nullptr, 0.5, false, intoFireRay, 4, 4, 0, 2.0, false }
		};

		const RasterizerState rast = {0, 0};

		for( const CaseSpec& tc : cases ) {
			const bool hasCurtain = (tc.curtainMat != nullptr);
			IJobPriv* neeJob = LoadScene( Phase1ReceiverFireScene(hasCurtain, tc.curtainZ, tc.withAreaLight) );
			IJobPriv* refJob = LoadScene( Phase1ReceiverFireScene(hasCurtain, tc.curtainZ, tc.withAreaLight) );
			Check(neeJob && refJob, (std::string(tc.name) + " scenes load").c_str());
			if( !neeJob || !refJob ) {
				safe_release(neeJob); safe_release(refJob);
				continue;
			}
			IObjectPriv* neeRecv = neeJob->GetScene()->GetObjects()->GetItem("receiver_obj");
			IObjectPriv* refRecv = refJob->GetScene()->GetObjects()->GetItem("receiver_obj");
			if( neeRecv ) neeRecv->AssignMaterial(*tc.receiverMat);
			if( refRecv ) refRecv->AssignMaterial(*tc.receiverMat);
			if( hasCurtain ) {
				IObjectPriv* neeCurt = neeJob->GetScene()->GetObjects()->GetItem("curtain_obj");
				IObjectPriv* refCurt = refJob->GetScene()->GetObjects()->GetItem("curtain_obj");
				if( neeCurt ) neeCurt->AssignMaterial(*tc.curtainMat);
				if( refCurt ) refCurt->AssignMaterial(*tc.curtainMat);
			}

			IObjectPriv* refFireBox = refJob->GetScene()->GetObjects()->GetItem("fire_box");
			if( refFireBox && refFireBox->GetInteriorMedium() ) {
				MarchOnlyMediumProxy* proxy = new MarchOnlyMediumProxy(*refFireBox->GetInteriorMedium());
				refFireBox->AssignInteriorMedium(*proxy);
				safe_release(proxy);
			}

			IRayCaster* neeCaster = nullptr;
			IRayCaster* refCaster = nullptr;
			const LightSampler* neeLights = PrepareLightSampler(neeJob, neeCaster);
			const LightSampler* refLights = PrepareLightSampler(refJob, refCaster);
			Check(neeLights && neeLights->GetVolumeEmissionMediumCount() == 1 &&
				refLights && refLights->GetVolumeEmissionMediumCount() == 0,
				(std::string(tc.name) + " NEE vs march-only casters prepared").c_str());

			if( neeCaster && refCaster ) {
				StabilityConfig sc;
				sc.maxDiffuseBounce = tc.maxDiffuseBounce;
				sc.maxGlossyBounce = 4;
				sc.maxTransmissionBounce = 4;
				sc.maxTranslucentBounce = 4;
				sc.rrMinDepth = tc.rrMinDepth;
				sc.rrThreshold = tc.rrThreshold;
				PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
				pt->SetMaxPathDepth(tc.maxDepth);

				auto runStats = [&]( const IScene& scene, const IRayCaster& caster,
					const unsigned int N, const unsigned int seed,
					RISEPel& mean, RISEPel& se, RISEPel& var ) {
					RandomNumberGenerator rng(seed);
					RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
					IndependentSampler sampler(rng);
					long double s1[3] = {0, 0, 0}, s2[3] = {0, 0, 0};
					for( unsigned int i = 0; i < N; ++i ) {
						const RISEPel v = pt->IntegrateRay(rc, rast, tc.cameraRay, scene, caster, sampler, nullptr, nullptr);
						for( int c = 0; c < 3; ++c ) {
							s1[c] += v[c];
							s2[c] += static_cast<long double>(v[c]) * v[c];
						}
					}
					const long double n = static_cast<long double>(N);
					for( int c = 0; c < 3; ++c ) {
						const long double m = s1[c] / n;
						const long double v = (s2[c] - s1[c] * s1[c] / n) / (n - 1.0);
						mean[c] = static_cast<Scalar>(m);
						var[c] = static_cast<Scalar>(v > 0.0 ? v : 0.0);
						se[c] = std::sqrt(var[c] / static_cast<Scalar>(N));
					}
				};

				RISEPel neeMean(0,0,0), neeSE(0,0,0), neeVar(0,0,0);
				RISEPel refMean(0,0,0), refSE(0,0,0), refVar(0,0,0);
				runStats(*neeJob->GetScene(), *neeCaster, 12000u, 302601u, neeMean, neeSE, neeVar);
				runStats(*refJob->GetScene(), *refCaster, 36000u, 302602u, refMean, refSE, refVar);

				Scalar maxZ = 0.0;
				bool allChannelsOk = true;
				for( int c = 0; c < 3; ++c ) {
					const Scalar cSE = std::sqrt(neeSE[c] * neeSE[c] + refSE[c] * refSE[c]);
					const Scalar z = cSE > 0.0 ? std::fabs(neeMean[c] - refMean[c]) / cSE : 0.0;
					if( z > maxZ ) maxZ = z;
					if( !(z < 3.5 || std::fabs(neeMean[c] - refMean[c]) <= 0.02 * std::fabs(refMean[c])) ) {
						allChannelsOk = false;
					}
				}
				const Scalar vr = (refVar[0] > 0.0) ? (neeVar[0] / refVar[0]) : 0.0;
				std::cout << "  [" << tc.name << "] R: NEE=" << neeMean[0] << " vs REF=" << refMean[0]
				          << " maxZ(RGB)=" << maxZ << " varRatio(R)=" << vr << std::endl;

				Check(refMean[0] > 0.0 && neeMean[0] > 0.0, (std::string(tc.name) + " positive Pel fire radiance").c_str());
				Check(allChannelsOk, (std::string(tc.name) + " Pel NEE-on matches high-SPP Pel NEE-off on all RGB channels").c_str());
				if( tc.expectVarianceReduction ) {
					Check(neeVar[0] < refVar[0] && neeVar[1] < refVar[1],
						(std::string(tc.name) + " Pel volume NEE reduces variance").c_str());
				}
				safe_release(pt);
			}
			safe_release(refCaster); safe_release(neeCaster);
			safe_release(refJob); safe_release(neeJob);
		}

		safe_release(mixRain); safe_release(diel); safe_release(rdiel);
		safe_release(hairMed); safe_release(coatedGGX); safe_release(coatedOren);
		safe_release(ggx); safe_release(phong); safe_release(oren); safe_release(lamb);
		safe_release(phongExp); safe_release(w072); safe_release(w028); safe_release(scatSharp); safe_release(tau95);
		safe_release(medG); safe_release(medScat); safe_release(medRatio); safe_release(alpha2);
		safe_release(ab02); safe_release(th01); safe_release(r045); safe_release(r018);
		safe_release(w08); safe_release(ext0); safe_release(ior15); safe_release(ay); safe_release(ax);
		safe_release(tint); safe_release(spec); safe_release(diff);

		// Phase 2 Round 1 [P1 #1]: global HomogeneousMedium + fire_box at maxVolumeBounce == 0
		// AND [P1 #2]: SetIndirectOnly(true) keeps direct + indirect == beauty without splitting MIS pair!
		{
			std::ostringstream fogScene;
			fogScene << Phase1ReceiverFireScene(false, 0.5, false)
			         << "homogeneous_medium\n{\nname global_fog\n"
			         << "absorption 0.35 0.35 0.35\nscattering 0.25 0.25 0.25\n"
			         << "phase isotropic\n}\n"
			         << "global_medium\n{\nmedium global_fog\n}\n";
			IJobPriv* neeJob = LoadScene( fogScene.str() );
			IJobPriv* refJob = LoadScene( fogScene.str() );
			Check(neeJob && refJob, "Pel fog+fire maxVolumeBounce=0 scenes load");
			if( neeJob && refJob ) {
				IObjectPriv* refFireBox = refJob->GetScene()->GetObjects()->GetItem("fire_box");
				if( refFireBox && refFireBox->GetInteriorMedium() ) {
					MarchOnlyMediumProxy* proxy = new MarchOnlyMediumProxy(*refFireBox->GetInteriorMedium());
					refFireBox->AssignInteriorMedium(*proxy);
					safe_release(proxy);
				}
				IRayCaster* neeCaster = nullptr;
				IRayCaster* refCaster = nullptr;
				const LightSampler* neeLights = PrepareLightSampler(neeJob, neeCaster);
				const LightSampler* refLights = PrepareLightSampler(refJob, refCaster);
				if( neeLights && refLights && neeCaster && refCaster ) {
					StabilityConfig sc;
					sc.maxVolumeBounce = 0;
					PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
					pt->SetMaxPathDepth(3);
					auto meanPel = [&]( const IScene& scene, const IRayCaster& caster,
						unsigned int N, unsigned int seed, RISEPel& mean, RISEPel& se ) {
						RandomNumberGenerator rng(seed);
						RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampler(rng);
						long double s1[3] = {0,0,0}, s2[3] = {0,0,0};
						for( unsigned int i = 0; i < N; ++i ) {
							const RISEPel v = pt->IntegrateRay(rc, rast, obliqueFrontRay, scene, caster, sampler, nullptr, nullptr);
							for( int c = 0; c < 3; ++c ) { s1[c] += v[c]; s2[c] += (long double)v[c]*v[c]; }
						}
						for( int c = 0; c < 3; ++c ) {
							const long double m = s1[c] / N;
							const long double var = (s2[c] - s1[c]*s1[c]/N) / (N - 1.0);
							mean[c] = (Scalar)m;
							se[c] = std::sqrt((Scalar)(var > 0 ? var : 0) / N);
						}
					};
					RISEPel nmMean, nmSE, rfMean, rfSE;
					meanPel(*neeJob->GetScene(), *neeCaster, 12000u, 402601u, nmMean, nmSE);
					meanPel(*refJob->GetScene(), *refCaster, 36000u, 402602u, rfMean, rfSE);
					const Scalar cSE = std::sqrt(nmSE[0]*nmSE[0] + rfSE[0]*rfSE[0]);
					const Scalar z = cSE > 0 ? std::fabs(nmMean[0] - rfMean[0]) / cSE : 0;
					std::cout << "  [Pel Fog+Fire maxVolumeBounce=0] R: NEE=" << nmMean[0]
					          << " vs REF=" << rfMean[0] << " z=" << z << std::endl;
					Check(rfMean[0] > 0.0 && (z < 3.5 || std::fabs(nmMean[0] - rfMean[0]) <= 0.02 * rfMean[0]),
						"Pel fog+fire maxVolumeBounce=0 matches NEE-off (zero MIS partition violation)");

					// [P1 #2]: SetIndirectOnly(true) on depth-0 receiver -> direct fire must go ONLY to pDirectResult, indirect == 0!
					pt->SetMaxPathDepth(2);
					pt->SetIndirectOnly(true);
					RandomNumberGenerator rngInd(402603u);
					RuntimeContext rcInd(rngInd, RuntimeContext::PASS_NORMAL, false);
					IndependentSampler sampInd(rngInd);
					RISEPel indSum(0,0,0), dirSum(0,0,0);
					const unsigned int nInd = 4000u;
					for( unsigned int i = 0; i < nInd; ++i ) {
						RISEPel d(0,0,0);
						const RISEPel ind = pt->IntegrateRayDirectIndirect(rcInd, rast, obliqueFrontRay, *neeJob->GetScene(), *neeCaster, sampInd, nullptr, d, nullptr);
						indSum = indSum + ind;
						dirSum = dirSum + d;
					}
					const RISEPel indMean = indSum * (1.0 / nInd);
					const RISEPel dirMean = dirSum * (1.0 / nInd);
					std::cout << "  [Pel SetIndirectOnly(true)] direct.R=" << dirMean[0]
					          << " indirect.R=" << indMean[0] << std::endl;
					Check(dirMean[0] > 0.0 && ColorMath::MaxValue(indMean) < 1e-12,
						"Pel SetIndirectOnly(true) routes both depth-0 fire NEE and march partner to pDirectResult");

					// Round 2 regression check: with maxVolumeBounce=4, 2-bounce indirect
					// scatter-point NEE stays in indirect (`indMean > 0`) and direct + indirect == beauty!
					StabilityConfig scMulti;
					scMulti.maxVolumeBounce = 4;
					PathTracingIntegrator* ptMulti = new PathTracingIntegrator(ManifoldSolverConfig(), scMulti);
					ptMulti->SetMaxPathDepth(3);
					ptMulti->SetIndirectOnly(false);
					RISEPel beautySum(0,0,0), splitDirSum(0,0,0), splitIndSum(0,0,0);
					const unsigned int nSplit = 6000u;
					{
						RandomNumberGenerator rngB(402604u);
						RuntimeContext rcB(rngB, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampB(rngB);
						for( unsigned int i = 0; i < nSplit; ++i ) {
							beautySum = beautySum + ptMulti->IntegrateRay(rcB, rast, obliqueFrontRay, *neeJob->GetScene(), *neeCaster, sampB, nullptr, nullptr);
						}
					}
					ptMulti->SetIndirectOnly(true);
					{
						RandomNumberGenerator rngS(402604u);
						RuntimeContext rcS(rngS, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampS(rngS);
						for( unsigned int i = 0; i < nSplit; ++i ) {
							RISEPel d(0,0,0);
							const RISEPel ind = ptMulti->IntegrateRayDirectIndirect(rcS, rast, obliqueFrontRay, *neeJob->GetScene(), *neeCaster, sampS, nullptr, d, nullptr);
							splitDirSum = splitDirSum + d;
							splitIndSum = splitIndSum + ind;
						}
					}
					const RISEPel beautyMean = beautySum * (1.0 / nSplit);
					const RISEPel splitTotal = (splitDirSum + splitIndSum) * (1.0 / nSplit);
					const RISEPel splitIndMean = splitIndSum * (1.0 / nSplit);
					std::cout << "  [Pel SetIndirectOnly 2-bounce] beauty.R=" << beautyMean[0]
					          << " direct+indirect.R=" << splitTotal[0]
					          << " indirect.R=" << splitIndMean[0] << std::endl;
					Check(splitIndMean[0] > 0.0,
						"Pel SetIndirectOnly(true) preserves 2-bounce indirect volume-scatter NEE");
					CheckRelative(splitTotal[0], beautyMean[0], 1e-12,
						"Pel direct + indirect == beauty identically on identical RNG stream");
					safe_release(ptMulti);
					safe_release(pt);
				}
				safe_release(refCaster); safe_release(neeCaster);
			}
			safe_release(refJob); safe_release(neeJob);
		}
	}

	std::string Phase4ChemFireScene(
		const Scalar carbonValue,
		const Scalar temperatureValue,
		const bool withPassthroughCurtain,
		const Scalar curtainZ = 0.5,
		const Scalar sceneScale = 1.0 )
	{
		const Scalar halfXY = 0.35 * sceneScale;
		const Scalar z0 = 1.0 * sceneScale;
		const Scalar z1 = 1.7 * sceneScale;
		const Scalar boxSize = 0.7 * sceneScale;
		const Scalar boxCenterZ = 1.35 * sceneScale;
		const Scalar recvSize = 2.0 * sceneScale;
		const Scalar recvDepth = 0.1 * sceneScale;
		std::ostringstream s;
		s << "RISE ASCII SCENE 7\n"
		  << "standard_shader\n{\nname global\n}\n"
		  << "null_boundary_material\n{\nname medium_boundary\n}\n"
		  << "uniformcolor_painter\n{\nname p_white\ncolor 0.8 0.8 0.8\n}\n"
		  << "lambertian_material\n{\nname m_placeholder\nreflectance p_white\n}\n"
		  << "scalar_painter\n{\nname carbon\nvalue " << carbonValue << "\n}\n"
		  << "scalar_painter\n{\nname temperature\nvalue " << temperatureValue << "\n}\n"
		  // Spatially localized blue premixed flame sheet inside the box so
		  // non-uniform CDF sampling + 3x3x3 boundary stencil are exercised.
		  << "scalar_painter\n{\nname chem_ch\nvalue 2500.0\n}\n"
		  << "scalar_painter\n{\nname chem_c2\nvalue 900.0\n}\n"
		  << "scalar_painter\n{\nname chem_co2\nvalue 400.0\n}\n"
		  << "piecewise_linear_function\n{\nname spd_ch\n"
		  << "cp 415 0.0\ncp 425 0.3\ncp 431 1.0\ncp 438 0.25\ncp 450 0.0\n}\n"
		  << "piecewise_linear_function\n{\nname spd_c2\n"
		  << "cp 465 0.0\ncp 500 0.2\ncp 516 1.0\ncp 530 0.2\ncp 565 0.0\n}\n"
		  << "piecewise_linear_function\n{\nname spd_co2\n"
		  << "cp 380 0.2\ncp 440 1.0\ncp 510 0.6\ncp 580 0.1\n}\n"
		  << "multichannel_heterogeneous_medium\n{\n"
		  << "name fire\n"
		  << "channel_carbon painter carbon\n"
		  << "channel_temperature painter temperature\n"
		  << "channel_chem_ch painter chem_ch\n"
		  << "channel_chem_c2 painter chem_c2\n"
		  << "channel_chem_co2 painter chem_co2\n"
		  << "chem_spd_ch spd_ch\n"
		  << "chem_spd_c2 spd_c2\n"
		  << "chem_spd_co2 spd_co2\n"
		  << "chem_interval_ch 415 450\n"
		  << "chem_interval_c2 465 565\n"
		  << "chem_interval_co2 380 580\n"
		  << "bake_resolution 6 6 6\n"
		  << "bbox_min " << -halfXY << " " << -halfXY << " " << z0 << "\n"
		  << "bbox_max " << halfXY << " " << halfXY << " " << z1 << "\n"
		  << "optical_record synthetic_regression_v1\n}\n"
		  << "box_geometry\n{\nname fire_geom\nwidth " << boxSize << "\nheight " << boxSize << "\ndepth " << boxSize << "\n}\n"
		  << "standard_object\n{\nname fire_box\ngeometry fire_geom\nmaterial medium_boundary\n"
		  << "position 0 0 " << boxCenterZ << "\ninterior_medium fire\ncasts_shadows FALSE\n}\n"
		  << "box_geometry\n{\nname receiver_geom\nwidth " << recvSize << "\nheight " << recvSize << "\ndepth " << recvDepth << "\n}\n"
		  << "standard_object\n{\nname receiver_obj\ngeometry receiver_geom\nmaterial m_placeholder\n"
		  << "position 0 0 " << (-0.5 * recvDepth) << "\n}\n";
		if( withPassthroughCurtain ) {
			const Scalar cz = curtainZ * sceneScale;
			const Scalar cw = ( curtainZ > 1.0 && curtainZ < 1.7 ) ? (0.6 * sceneScale) : (2.0 * sceneScale);
			s << "box_geometry\n{\nname curtain_geom\nwidth " << cw << "\nheight " << cw << "\ndepth " << (0.01 * sceneScale) << "\n}\n"
			  << "standard_object\n{\nname curtain_obj\ngeometry curtain_geom\nmaterial m_placeholder\n"
			  << "position 0 0 " << cz << "\n}\n";
		}
		return s.str();
	}

	void TestPhase4ChemEmissionNEEUnbiasednessNM()
	{
		std::cout << "TestPhase4ChemEmissionNEEUnbiasednessNM" << std::endl;

		// 1. Pure-chem CDF normalization, PDF consistency, scene-unit invariance,
		//    and LightSampler family-split checks.
		{
			IJobPriv* job1 = LoadScene( Phase4ChemFireScene(0.0, 1600.0, false, 0.5, 1.0) );
			IJobPriv* jobS = LoadScene( Phase4ChemFireScene(0.0, 1600.0, false, 0.5, 10.0) );
			Check(job1 && jobS, "Phase 4.1 pure-chem scenes load");
			if( job1 && jobS ) {
				IRayCaster* c1 = nullptr;
				IRayCaster* cS = nullptr;
				const LightSampler* ls1 = PrepareLightSampler(job1, c1);
				const LightSampler* lsS = PrepareLightSampler(jobS, cS);
				Check(ls1 && lsS, "Phase 4.1 LightSamplers prepare");
				if( ls1 && lsS ) {
					Check(ls1->GetVolumeEmissionMediumCount() == 0, "pure-chem has 0 thermal media");
					Check(ls1->GetChemEmissionMediumCount() == 1, "pure-chem has 1 chem medium");
					Check(ls1->IsChemEmissionDistributionValid(), "pure-chem distribution valid");
					Check(ls1->HasVolumeEmission(true) && !ls1->HasVolumeEmission(false),
						"HasVolumeEmission true for spectral, false for Pel on pure-chem");
					CheckRelative(ls1->GetSpectralThermalFamilyProb(), 0.0, 1e-12, "pure-chem q_thermal == 0");
					CheckRelative(ls1->GetSpectralChemFamilyProb(), 1.0, 1e-12, "pure-chem q_chem == 1");

					const IMedium* m1 = job1->GetScene()->GetObjects()->GetItem("fire_box")->GetInteriorMedium();
					const IMedium* mS = jobS->GetScene()->GetObjects()->GetItem("fire_box")->GetInteriorMedium();
					Check(m1 && mS, "pure-chem media accessible");
					if( m1 && mS ) {
						Check(m1->GetChemEmissionImportance() > 0.0, "chem importance positive");
						Check(m1->GetChemEmissionPowerProxy() > 0.0, "chem power proxy positive");
						// Scene-unit scaling: W_chem and PowerProxy scale as s^3, pdf as s^-3, chord as s.
						CheckRelative(mS->GetChemEmissionImportance() / m1->GetChemEmissionImportance(),
							1000.0, 1e-9, "chem importance scales as s^3");
						CheckRelative(mS->GetChemEmissionPowerProxy() / m1->GetChemEmissionPowerProxy(),
							1000.0, 1e-9, "chem power proxy scales as s^3");
						const Point3 p1(0.0, 0.0, 1.35);
						const Point3 pS(0.0, 0.0, 13.5);
						CheckRelative(mS->ChemEmissionPdf(pS) / m1->ChemEmissionPdf(p1),
							1e-3, 1e-9, "chem pdf scales as s^-3");
						const Vector3 d = Vector3Ops::Normalize(Vector3(0.3, -0.2, 0.9));
						const Scalar L1 = LightSampler::ComputeChemMediumLineChordLength(*m1, p1, d);
						const Scalar LS = LightSampler::ComputeChemMediumLineChordLength(*mS, pS, d);
						CheckRelative(LS / L1, 10.0, 1e-12, "infinite-line AABB chord scales as s");
						// Offset invariance along the ray line
						const Point3 p1Shifted = Point3Ops::mkPoint3(p1, d * Scalar(1e-8));
						const Scalar L1Shifted = LightSampler::ComputeChemMediumLineChordLength(*m1, p1Shifted, d);
						CheckRelative(L1Shifted, L1, 1e-12, "infinite-line AABB chord invariant to 1e-8 offset");

						// Verify SampleChemEmission pdf matches ChemEmissionPdf and boundary points stay > 0
						RandomNumberGenerator rng(44101u);
						IndependentSampler sampler(rng);
						Scalar maxPdfRelErr = 0.0;
						bool allPositive = true;
						for( unsigned int i = 0; i < 200; ++i ) {
							VolumeEmissionSample vs;
							if( !ls1->SampleChemEmission(sampler, vs) ) {
								allPositive = false;
								break;
							}
							const Scalar evalPdf = ls1->SpectralChemVolumeEmissionPdf(*vs.pMedium, vs.point);
							if( !(evalPdf > 0.0) ) allPositive = false;
							const Scalar rel = std::fabs(evalPdf - vs.pdf) / fmax(evalPdf, 1e-30);
							if( rel > maxPdfRelErr ) maxPdfRelErr = rel;
						}
						Check(allPositive && maxPdfRelErr < 1e-12, "SampleChemEmission matches SpectralChemVolumeEmissionPdf");
						// Outer boundary corner check (exercises 3x3x3 stencil)
						const Point3 corner(-0.349, -0.349, 1.001);
						Check(m1->GetChemEmissionNM(corner, 431.0) > 0.0 && m1->ChemEmissionPdf(corner) > 0.0,
							"3x3x3 stencil keeps positive chem pdf at boundary corner");
					}
				}
				safe_release(cS); safe_release(c1);
			}
			safe_release(jobS); safe_release(job1);
		}

		// 2. Pure-chem (zero-soot) and Mixed (thermal+chem) unbiasedness & variance reduction
		UniformColorPainter* diff = new UniformColorPainter(RISEPel(0.45, 0.45, 0.50)); diff->addref();
		UniformColorPainter* spec = new UniformColorPainter(RISEPel(0.85, 0.85, 0.88)); spec->addref();
		UniformColorPainter* tint = new UniformColorPainter(RISEPel(0.95, 0.95, 0.95)); tint->addref();
		UniformScalarPainter* axBrushed = new UniformScalarPainter(0.08); axBrushed->addref();
		UniformScalarPainter* ayBrushed = new UniformScalarPainter(0.35); ayBrushed->addref();
		UniformScalarPainter* axIso = new UniformScalarPainter(0.28); axIso->addref();
		UniformScalarPainter* ior15 = new UniformScalarPainter(1.5); ior15->addref();
		UniformScalarPainter* ext0 = new UniformScalarPainter(0.0); ext0->addref();
		UniformScalarPainter* w08 = new UniformScalarPainter(0.8); w08->addref();
		UniformScalarPainter* r018 = new UniformScalarPainter(0.18); r018->addref();
		UniformScalarPainter* r045 = new UniformScalarPainter(0.45); r045->addref();
		UniformScalarPainter* th01 = new UniformScalarPainter(0.1); th01->addref();
		UniformScalarPainter* ab02 = new UniformScalarPainter(0.2); ab02->addref();
		UniformScalarPainter* alpha2 = new UniformScalarPainter(2.0); alpha2->addref();
		UniformScalarPainter* medRatio = new UniformScalarPainter(0.4); medRatio->addref();
		UniformScalarPainter* medScat = new UniformScalarPainter(3.0); medScat->addref();
		UniformScalarPainter* medG = new UniformScalarPainter(0.25); medG->addref();
		UniformScalarPainter* tau95 = new UniformScalarPainter(0.95); tau95->addref();
		UniformScalarPainter* scatSharp = new UniformScalarPainter(1000000.0); scatSharp->addref();
		UniformScalarPainter* w028 = new UniformScalarPainter(0.28); w028->addref();
		UniformScalarPainter* w072 = new UniformScalarPainter(0.72); w072->addref();

		GGXMaterial* brushedSteel = new GGXMaterial(*diff, *spec, *axBrushed, *ayBrushed, *ior15, *ext0, eFresnelSchlickF0); brushedSteel->addref();
		OrenNayarMaterial* oren = new OrenNayarMaterial(*diff, *r045); oren->addref();
		CoatedMaterial* coatedGGX = new CoatedMaterial(*brushedSteel, *w08, *ior15, *r018, *th01, *ab02, *tint); coatedGGX->addref();
		HairPainters hp = {};
		hp.color = diff; hp.beta_m = axIso; hp.beta_n = r045; hp.alpha = alpha2; hp.ior = ior15;
		hp.medulla_ratio = medRatio; hp.medulla_scatter = medScat; hp.medulla_g = medG;
		HairMaterial* hairMed = new HairMaterial(hp); hairMed->addref();
		RoughDielectricMaterial* rdiel = new RoughDielectricMaterial(*ior15, *axIso, *axIso); rdiel->addref();
		DielectricMaterial* diel = new DielectricMaterial(*tau95, *ior15, *scatSharp, false); diel->addref();
		const IMaterial* rainChildren[1] = { brushedSteel };
		const IScalarPainter* rainWeights[1] = { w028 };
		const IRayIntersectionModifier* rainMods[1] = { nullptr };
		MixMaterial* mixCurtain = new MixMaterial(rainChildren, rainWeights, rainMods, 1, w072); mixCurtain->addref();

		struct ChemCase {
			const char* name;
			Scalar carbon;
			Scalar temp;
			Scalar nm;
			IMaterial* receiverMat;
			IMaterial* curtainMat;
			Scalar curtainZ;
			Ray cameraRay;
			unsigned int maxDepth;
			unsigned int maxDiffuseBounce;
			bool expectVarReduction;
		};

		const Ray frontViewRay(Point3(0.0, 0.0, 0.5), Vector3(0.0, 0.0, -1.0));
		const Ray obliqueFrontRay(Point3(0.25, 0.1, 0.5), Vector3Ops::Normalize(Vector3(-0.25, -0.1, -0.5)));
		const Ray throughSlabRay(Point3(0.0, 0.0, -0.5), Vector3(0.0, 0.0, 1.0));

		const ChemCase cases[] = {
			{ "PureChem[431nm] AnisoGGX", 0.0, 1600.0, 431.0, brushedSteel, nullptr, 0.5, obliqueFrontRay, 3, 4, true },
			{ "PureChem[516nm] CoatedGGX", 0.0, 1600.0, 516.0, coatedGGX, nullptr, 0.5, obliqueFrontRay, 3, 4, true },
			{ "PureChem[431nm] Hair", 0.0, 1600.0, 431.0, hairMed, nullptr, 0.5, obliqueFrontRay, 3, 4, true },
			{ "PureChem[431nm] RoughDielectric(transmissive)", 0.0, 1600.0, 431.0, rdiel, nullptr, 0.5, throughSlabRay, 4, 4, false },
			{ "PureChem[431nm] Dielectric(pure-delta)", 0.0, 1600.0, 431.0, diel, nullptr, 0.5, throughSlabRay, 4, 4, false },
			{ "PureChem[431nm] Mix+passthrough bisecting", 0.0, 1600.0, 431.0, oren, mixCurtain, 1.35, frontViewRay, 3, 4, false },
			{ "PureChem[431nm] AnisoGGX(maxDiffuse=0)", 0.0, 1600.0, 431.0, brushedSteel, nullptr, 0.5, obliqueFrontRay, 3, 0, true },
			{ "PureChem[431nm] OrenNayar(maxDepth=1)", 0.0, 1600.0, 431.0, oren, nullptr, 0.5, obliqueFrontRay, 1, 4, true },
			{ "MixedThermal+Chem[431nm] AnisoGGX", 0.05, 1800.0, 431.0, brushedSteel, nullptr, 0.5, obliqueFrontRay, 3, 4, true },
			{ "MixedThermal+Chem[620nm] AnisoGGX", 0.05, 1800.0, 620.0, brushedSteel, nullptr, 0.5, obliqueFrontRay, 3, 4, true }
		};

		const RasterizerState rast = {0, 0};
		unsigned int caseIndex = 0;
		for( const ChemCase& tc : cases ) {
			++caseIndex;
			const bool hasCurtain = (tc.curtainMat != nullptr);
			IJobPriv* neeJob = LoadScene( Phase4ChemFireScene(tc.carbon, tc.temp, hasCurtain, tc.curtainZ, 1.0) );
			IJobPriv* refJob = LoadScene( Phase4ChemFireScene(tc.carbon, tc.temp, hasCurtain, tc.curtainZ, 1.0) );
			Check(neeJob && refJob, (std::string(tc.name) + " scenes load").c_str());
			if( !neeJob || !refJob ) {
				safe_release(neeJob); safe_release(refJob);
				continue;
			}
			IObjectPriv* neeRecv = neeJob->GetScene()->GetObjects()->GetItem("receiver_obj");
			IObjectPriv* refRecv = refJob->GetScene()->GetObjects()->GetItem("receiver_obj");
			if( neeRecv ) neeRecv->AssignMaterial(*tc.receiverMat);
			if( refRecv ) refRecv->AssignMaterial(*tc.receiverMat);
			if( hasCurtain ) {
				IObjectPriv* neeCurt = neeJob->GetScene()->GetObjects()->GetItem("curtain_obj");
				IObjectPriv* refCurt = refJob->GetScene()->GetObjects()->GetItem("curtain_obj");
				if( neeCurt ) neeCurt->AssignMaterial(*tc.curtainMat);
				if( refCurt ) refCurt->AssignMaterial(*tc.curtainMat);
			}
			IObjectPriv* refFireBox = refJob->GetScene()->GetObjects()->GetItem("fire_box");
			if( refFireBox && refFireBox->GetInteriorMedium() ) {
				MarchOnlyMediumProxy* proxy = new MarchOnlyMediumProxy(*refFireBox->GetInteriorMedium());
				refFireBox->AssignInteriorMedium(*proxy);
				safe_release(proxy);
			}
			IRayCaster* neeCaster = nullptr;
			IRayCaster* refCaster = nullptr;
			const LightSampler* neeLights = PrepareLightSampler(neeJob, neeCaster);
			const LightSampler* refLights = PrepareLightSampler(refJob, refCaster);
			Check(neeLights && neeLights->GetChemEmissionMediumCount() == 1 &&
				refLights && refLights->GetChemEmissionMediumCount() == 0,
				(std::string(tc.name) + " chem NEE vs march-only prepared").c_str());
			if( tc.carbon > 0.0 && neeLights ) {
				const Scalar qTh = neeLights->GetSpectralThermalFamilyProb();
				const Scalar qCh = neeLights->GetSpectralChemFamilyProb();
				Check(qTh >= 0.05 && qTh <= 0.95 && qCh >= 0.05 && qCh <= 0.95 &&
					std::fabs((qTh + qCh) - 1.0) < 1e-12,
					(std::string(tc.name) + " mixed family split in [0.05, 0.95]").c_str());
			}
			if( neeCaster && refCaster ) {
				StabilityConfig sc;
				sc.maxDiffuseBounce = tc.maxDiffuseBounce;
				sc.maxGlossyBounce = 4;
				sc.maxTransmissionBounce = 4;
				sc.maxTranslucentBounce = 4;
				PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
				pt->SetMaxPathDepth(tc.maxDepth);

				auto runStats = [&]( const IScene& scene, const IRayCaster& caster,
					const unsigned int N, const unsigned int seed, Scalar& mean, Scalar& se, Scalar& var ) {
					RandomNumberGenerator rng(seed);
					RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
					IndependentSampler sampler(rng);
					long double s1 = 0.0, s2 = 0.0;
					for( unsigned int i = 0; i < N; ++i ) {
						const Scalar v = pt->IntegrateRayNM(rc, rast, tc.cameraRay, tc.nm, scene, caster, sampler, nullptr, nullptr);
						s1 += v;
						s2 += static_cast<long double>(v) * v;
					}
					const long double n = static_cast<long double>(N);
					const long double m = s1 / n;
					const long double v = (s2 - s1 * s1 / n) / (n - 1.0);
					mean = static_cast<Scalar>(m);
					var = static_cast<Scalar>(v > 0.0 ? v : 0.0);
					se = std::sqrt(var / static_cast<Scalar>(N));
				};

				Scalar neeMean = 0, neeSE = 0, neeVar = 0;
				Scalar refMean = 0, refSE = 0, refVar = 0;
				runStats(*neeJob->GetScene(), *neeCaster, 24000u, 441001u + caseIndex * 17u, neeMean, neeSE, neeVar);
				runStats(*refJob->GetScene(), *refCaster, 120000u, 441002u + caseIndex * 31u, refMean, refSE, refVar);

				const Scalar combinedSE = std::sqrt(neeSE * neeSE + refSE * refSE);
				const Scalar zScore = combinedSE > 0.0 ? std::fabs(neeMean - refMean) / combinedSE : 0.0;
				std::cout << "  [" << tc.name << "] NEE=" << neeMean << " (SE=" << neeSE << ") vs REF="
				          << refMean << " (SE=" << refSE << ") z=" << zScore
				          << " varRatio=" << (refVar > 0 ? neeVar / refVar : 0) << std::endl;

				Check(refMean > 0.0 && neeMean > 0.0, (std::string(tc.name) + " positive chem radiance").c_str());
				Check(zScore < 3.5 || std::fabs(neeMean - refMean) <= 0.02 * refMean,
					(std::string(tc.name) + " chem NEE-on matches march-only REF (unbiased)").c_str());
				if( tc.expectVarReduction ) {
					Check(neeVar < refVar, (std::string(tc.name) + " chem NEE reduces variance").c_str());
				}
				safe_release(pt);
			}
			safe_release(refCaster); safe_release(neeCaster);
			safe_release(refJob); safe_release(neeJob);
		}

		// 3. SetIndirectOnly(true) direct/indirect split for pure-chem flame:
		//    both depth-0 chem NEE and depth-1 competing chem march must land
		//    in pDirectResult so indirect == 0 on single-bounce matte receiver
		//    and direct + indirect == beauty identically.
		{
			IJobPriv* neeJob = LoadScene( Phase4ChemFireScene(0.0, 1600.0, false, 0.5, 1.0) );
			if( neeJob ) {
				IObjectPriv* neeRecv = neeJob->GetScene()->GetObjects()->GetItem("receiver_obj");
				if( neeRecv ) neeRecv->AssignMaterial(*oren);
				IRayCaster* neeCaster = nullptr;
				PrepareLightSampler(neeJob, neeCaster);
				if( neeCaster ) {
					StabilityConfig sc;
					PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
					pt->SetMaxPathDepth(3);
					const unsigned int nSplit = 2000u;
					Scalar beautySum = 0.0, splitDirSum = 0.0, splitIndSum = 0.0;
					{
						RandomNumberGenerator rngB(441999u);
						RuntimeContext rcB(rngB, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampB(rngB);
						for( unsigned int i = 0; i < nSplit; ++i ) {
							beautySum += pt->IntegrateRayNM(rcB, rast, obliqueFrontRay, 431.0, *neeJob->GetScene(), *neeCaster, sampB, nullptr, nullptr);
						}
					}
					pt->SetIndirectOnly(true);
					{
						RandomNumberGenerator rngS(441999u);
						RuntimeContext rcS(rngS, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampS(rngS);
						for( unsigned int i = 0; i < nSplit; ++i ) {
							Scalar d = 0.0;
							const Scalar ind = pt->IntegrateRayDirectIndirectNM(rcS, rast, obliqueFrontRay, 431.0, *neeJob->GetScene(), *neeCaster, sampS, nullptr, d, nullptr);
							splitDirSum += d;
							splitIndSum += ind;
						}
					}
					const Scalar beautyMean = beautySum / nSplit;
					const Scalar splitTotal = (splitDirSum + splitIndSum) / nSplit;
					const Scalar splitIndMean = splitIndSum / nSplit;
					std::cout << "  [PureChem SetIndirectOnly] beauty=" << beautyMean
					          << " direct+indirect=" << splitTotal
					          << " indirect=" << splitIndMean << std::endl;
					Check(beautyMean > 0.0, "PureChem SetIndirectOnly positive beauty");
					CheckRelative(splitTotal, beautyMean, 1e-12, "PureChem direct+indirect == beauty");
					Check(std::fabs(splitIndMean) < 1e-12, "PureChem SetIndirectOnly routes both NEE and competing chem march to direct");
					safe_release(pt);
				}
				safe_release(neeCaster);
				safe_release(neeJob);
			}
		}

		// 4. Phase 4.1 adversarial coverage ([A-P1-2]):
		//    (a) m_exactChemQuadrature == true (schema v2) weighted path: pure-chem,
		//        bisecting Mix+passthrough (competingSplitDist), and sooty mixed (!zeroExtinction)
		//    (b) spatially localized chem field proving 3x3x3 boundary stencil keeps pdf > 0
		//    (c) outer non-emissive fog box + inner pure-chem box at maxVolumeBounce=4 & 0
		//        plus camera-in-fog phase-closure chem NEE
		//    (d) scene_unit_meters scaling invariance (PowerProxy invariant in Watts)
		{
			// (a) Exact chem quadrature (schema v2) unbiasedness
			struct ExactCase {
				const char* name;
				Scalar carbon;
				IMaterial* recvMat;
				IMaterial* curtMat;
				Ray camRay;
			};
			const ExactCase exactCases[] = {
				{ "ExactQuad PureChem[431nm] AnisoGGX", 0.0, brushedSteel, nullptr, obliqueFrontRay },
				{ "ExactQuad PureChem[431nm] Mix+passthrough bisecting", 0.0, oren, mixCurtain, frontViewRay },
				{ "ExactQuad Mixed[431nm] AnisoGGX (!zeroExtinction)", 0.05, brushedSteel, nullptr, obliqueFrontRay }
			};
			unsigned int ecIdx = 0;
			for( const ExactCase& ec : exactCases ) {
				++ecIdx;
				const bool hasCurt = ( ec.curtMat != nullptr );
				IJobPriv* neeJob = LoadScene( Phase4ChemFireScene(ec.carbon, 1800.0, hasCurt, 1.35, 1.0) );
				IJobPriv* refJob = LoadScene( Phase4ChemFireScene(ec.carbon, 1800.0, hasCurt, 1.35, 1.0) );
				Check(neeJob && refJob, (std::string(ec.name) + " scenes load").c_str());
				if( !neeJob || !refJob ) { safe_release(neeJob); safe_release(refJob); continue; }
				if( IObjectPriv* o = neeJob->GetScene()->GetObjects()->GetItem("receiver_obj") ) o->AssignMaterial(*ec.recvMat);
				if( IObjectPriv* o = refJob->GetScene()->GetObjects()->GetItem("receiver_obj") ) o->AssignMaterial(*ec.recvMat);
				if( hasCurt ) {
					if( IObjectPriv* o = neeJob->GetScene()->GetObjects()->GetItem("curtain_obj") ) o->AssignMaterial(*ec.curtMat);
					if( IObjectPriv* o = refJob->GetScene()->GetObjects()->GetItem("curtain_obj") ) o->AssignMaterial(*ec.curtMat);
				}
				IObjectPriv* neeFB = neeJob->GetScene()->GetObjects()->GetItem("fire_box");
				IObjectPriv* refFB = refJob->GetScene()->GetObjects()->GetItem("fire_box");
				if( neeFB && neeFB->GetInteriorMedium() ) {
					if( auto* mc = dynamic_cast<MultichannelHeterogeneousMedium*>(
						const_cast<IMedium*>(neeFB->GetInteriorMedium())) ) {
						mc->SetExactChemQuadrature( true );
					}
				}
				if( refFB && refFB->GetInteriorMedium() ) {
					if( auto* mc = dynamic_cast<MultichannelHeterogeneousMedium*>(
						const_cast<IMedium*>(refFB->GetInteriorMedium())) ) {
						mc->SetExactChemQuadrature( true );
					}
					MarchOnlyMediumProxy* proxy = new MarchOnlyMediumProxy(*refFB->GetInteriorMedium());
					refFB->AssignInteriorMedium(*proxy);
					safe_release(proxy);
				}
				IRayCaster* neeCaster = nullptr;
				IRayCaster* refCaster = nullptr;
				PrepareLightSampler(neeJob, neeCaster);
				PrepareLightSampler(refJob, refCaster);
				if( neeCaster && refCaster ) {
					StabilityConfig sc;
					PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
					pt->SetMaxPathDepth(3);
					auto runStats = [&]( const IScene& scene, const IRayCaster& caster,
						const unsigned int N, const unsigned int seed, Scalar& mean, Scalar& se ) {
						RandomNumberGenerator rng(seed);
						RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampler(rng);
						long double s1 = 0.0, s2 = 0.0;
						for( unsigned int i = 0; i < N; ++i ) {
							const Scalar v = pt->IntegrateRayNM(rc, rast, ec.camRay, 431.0, scene, caster, sampler, nullptr, nullptr);
							s1 += v; s2 += static_cast<long double>(v) * v;
						}
						const long double n = static_cast<long double>(N);
						const long double m = s1 / n;
						const long double var = (s2 - s1 * s1 / n) / (n - 1.0);
						mean = static_cast<Scalar>(m);
						se = std::sqrt(static_cast<Scalar>(var > 0.0 ? var : 0.0) / static_cast<Scalar>(N));
					};
					Scalar neeMean = 0, neeSE = 0, refMean = 0, refSE = 0;
					runStats(*neeJob->GetScene(), *neeCaster, 16000u, 442100u + ecIdx * 19u, neeMean, neeSE);
					runStats(*refJob->GetScene(), *refCaster, 64000u, 442200u + ecIdx * 23u, refMean, refSE);
					const Scalar cSE = std::sqrt(neeSE * neeSE + refSE * refSE);
					const Scalar z = cSE > 0.0 ? std::fabs(neeMean - refMean) / cSE : 0.0;
					std::cout << "  [" << ec.name << "] NEE=" << neeMean << " vs REF=" << refMean << " z=" << z << std::endl;
					Check(neeMean > 0.0 && refMean > 0.0 && (z < 3.5 || std::fabs(neeMean - refMean) <= 0.02 * refMean),
						(std::string(ec.name) + " exact-quad weighted march unbiased").c_str());
					safe_release(pt);
				}
				safe_release(refCaster); safe_release(neeCaster);
				safe_release(refJob); safe_release(neeJob);
			}

			// (b) Spatially localized chem painter (single interior sub-region) -> verify
			//     3x3x3 boundary stencil gives ChemEmissionPdf(pt) > 0 in adjacent zero-voxel bin
			{
				std::string locScene = Phase4ChemFireScene(0.0, 1600.0, false, 0.5, 1.0);
				// Replace constant chem_ch with expression_scalar_painter nonzero only near center
				const std::string needle = "scalar_painter\n{\nname chem_ch\nvalue 2500.0\n}\n";
				const std::string repl =
					"scalar_painter\n{\nname chem_ch\n"
					"expression clamp(1.0 - max(abs(P.x), max(abs(P.y), abs(P.z - 1.35))) / 0.12, 0.0, 1.0) * 5000.0\n}\n";
				const size_t pos = locScene.find(needle);
				if( pos != std::string::npos ) {
					locScene.replace(pos, needle.size(), repl);
				}
				const std::string needleC2 = "scalar_painter\n{\nname chem_c2\nvalue 900.0\n}\n";
				const std::string replC2 = "scalar_painter\n{\nname chem_c2\nvalue 0.0\n}\n";
				if( size_t p2 = locScene.find(needleC2); p2 != std::string::npos ) locScene.replace(p2, needleC2.size(), replC2);
				const std::string needleCO2 = "scalar_painter\n{\nname chem_co2\nvalue 400.0\n}\n";
				const std::string replCO2 = "scalar_painter\n{\nname chem_co2\nvalue 0.0\n}\n";
				if( size_t p3 = locScene.find(needleCO2); p3 != std::string::npos ) locScene.replace(p3, needleCO2.size(), replCO2);

				IJobPriv* locJob = LoadScene( locScene );
				Check(locJob != nullptr, "localized chem scene loads");
				if( locJob ) {
					const IMedium* lm = locJob->GetScene()->GetObjects()->GetItem("fire_box")->GetInteriorMedium();
					Check(lm && lm->GetChemEmissionImportance() > 0.0, "localized chem medium builds CDF");
					if( lm ) {
						// Sample 1000 points across bbox and verify every point with positive
						// trilinear GetChemEmissionNM(pt, 431) has strictly positive ChemEmissionPdf(pt)
						RandomNumberGenerator rng(442333u);
						unsigned int positivePoints = 0;
						unsigned int missingPdf = 0;
						for( unsigned int i = 0; i < 1000u; ++i ) {
							const Scalar ux = rng.CanonicalRandom();
							const Scalar uy = rng.CanonicalRandom();
							const Scalar uz = rng.CanonicalRandom();
							const Point3 pt(
								-0.35 + ux * 0.70,
								-0.35 + uy * 0.70,
								1.0 + uz * 0.70 );
							if( lm->GetChemEmissionNM(pt, 431.0) > 0.0 ) {
								++positivePoints;
								if( !(lm->ChemEmissionPdf(pt) > 0.0) ) ++missingPdf;
							}
						}
						Check(positivePoints > 0 && missingPdf == 0,
							"localized chem 3x3x3 stencil covers 100% of trilinear support");
					}
					safe_release(locJob);
				}
			}

			// (c) Multi-medium null-boundary chain: outer non-emissive fog + inner pure-chem box
			//     at maxVolumeBounce = 4 (sampled) and maxVolumeBounce = 0 (deterministic),
			//     plus camera-in-fog scatter exercising phase-closure pure-chem NEE.
			{
				const std::string fogAndChem =
					Phase4ChemFireScene(0.0, 1600.0, false, 0.5, 1.0) +
					"homogeneous_medium\n{\nname outer_fog\nabsorption 0.05 0.05 0.05\n"
					"scattering 0.35 0.35 0.35\nphase isotropic\n}\n"
					"box_geometry\n{\nname fog_geom\nwidth 3.0\nheight 3.0\ndepth 3.0\n}\n"
					"standard_object\n{\nname fog_box\ngeometry fog_geom\nmaterial medium_boundary\n"
					"position 0 0 1.2\ninterior_medium outer_fog\ncasts_shadows FALSE\n}\n";
				for( unsigned int maxVB : { 4u, 0u } ) {
					IJobPriv* neeJob = LoadScene( fogAndChem );
					IJobPriv* refJob = LoadScene( fogAndChem );
					Check(neeJob && refJob, "outer-fog + pure-chem scenes load");
					if( !neeJob || !refJob ) { safe_release(neeJob); safe_release(refJob); continue; }
					if( IObjectPriv* o = neeJob->GetScene()->GetObjects()->GetItem("receiver_obj") ) o->AssignMaterial(*oren);
					if( IObjectPriv* o = refJob->GetScene()->GetObjects()->GetItem("receiver_obj") ) o->AssignMaterial(*oren);
					if( IObjectPriv* fb = refJob->GetScene()->GetObjects()->GetItem("fire_box") ) {
						if( fb->GetInteriorMedium() ) {
							MarchOnlyMediumProxy* proxy = new MarchOnlyMediumProxy(*fb->GetInteriorMedium());
							fb->AssignInteriorMedium(*proxy);
							safe_release(proxy);
						}
					}
					IRayCaster* neeCaster = nullptr;
					IRayCaster* refCaster = nullptr;
					PrepareLightSampler(neeJob, neeCaster);
					PrepareLightSampler(refJob, refCaster);
					if( neeCaster && refCaster ) {
						StabilityConfig sc;
						sc.maxVolumeBounce = maxVB;
						PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
						pt->SetMaxPathDepth(3);
						const Ray testRay = ( maxVB == 4u )
							? Ray(Point3(0.0, 0.0, 0.35), Vector3Ops::Normalize(Vector3(0.15, -0.1, -0.35)))
							: obliqueFrontRay;
						auto runS = [&]( const IScene& scene, const IRayCaster& caster,
							const unsigned int N, const unsigned int seed, Scalar& mean, Scalar& se ) {
							RandomNumberGenerator rng(seed);
							RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
							IndependentSampler sampler(rng);
							long double s1 = 0.0, s2 = 0.0;
							for( unsigned int i = 0; i < N; ++i ) {
								const Scalar v = pt->IntegrateRayNM(rc, rast, testRay, 431.0, scene, caster, sampler, nullptr, nullptr);
								s1 += v; s2 += static_cast<long double>(v) * v;
							}
							const long double n = static_cast<long double>(N);
							mean = static_cast<Scalar>(s1 / n);
							const long double var = (s2 - s1 * s1 / n) / (n - 1.0);
							se = std::sqrt(static_cast<Scalar>(var > 0.0 ? var : 0.0) / static_cast<Scalar>(N));
						};
						Scalar nM = 0, nSE = 0, rM = 0, rSE = 0;
						runS(*neeJob->GetScene(), *neeCaster, 16000u, 442400u + maxVB, nM, nSE);
						runS(*refJob->GetScene(), *refCaster, 64000u, 442500u + maxVB, rM, rSE);
						const Scalar cSE = std::sqrt(nSE * nSE + rSE * rSE);
						const Scalar z = cSE > 0.0 ? std::fabs(nM - rM) / cSE : 0.0;
						std::cout << "  [OuterFog+PureChem maxVB=" << maxVB << "] NEE=" << nM << " vs REF=" << rM << " z=" << z << std::endl;
						Check(nM > 0.0 && rM > 0.0 && (z < 3.5 || std::fabs(nM - rM) <= 0.025 * rM),
							"outer non-emissive fog + inner pure-chem unbiased");
						safe_release(pt);
					}
					safe_release(refCaster); safe_release(neeCaster);
					safe_release(refJob); safe_release(neeJob);
				}
			}

			// (d) scene_unit_meters invariance: physical box size fixed (scene_unit=0.1, coords*10)
			//     => PowerProxy invariant in Watts, Importance scales as s^-2 (100x), Pdf scales as s^3 (1e-3).
			{
				const std::string s1 = Phase4ChemFireScene(0.0, 1600.0, false, 0.5, 1.0);
				std::string s01 = Phase4ChemFireScene(0.0, 1600.0, false, 0.5, 10.0);
				const std::string hdr = "RISE ASCII SCENE 7\n";
				s01.replace(0, hdr.size(), "RISE ASCII SCENE 7\nscene_options\n{\nscene_unit 0.1\n}\n");
				IJobPriv* j1 = LoadScene( s1 );
				IJobPriv* j01 = LoadScene( s01 );
				Check(j1 && j01, "scene_unit_meters chem scenes load");
				if( j1 && j01 ) {
					const IMedium* m1 = j1->GetScene()->GetObjects()->GetItem("fire_box")->GetInteriorMedium();
					const IMedium* m01 = j01->GetScene()->GetObjects()->GetItem("fire_box")->GetInteriorMedium();
					if( m1 && m01 ) {
						CheckRelative(m01->GetChemEmissionPowerProxy(), m1->GetChemEmissionPowerProxy(), 1e-9,
							"chem PowerProxy invariant in Watts across scene_unit_meters");
						CheckRelative(m01->GetChemEmissionImportance() / m1->GetChemEmissionImportance(), 100.0, 1e-9,
							"chem Importance scales as scene_unit_meters^-2");
						CheckRelative(m01->ChemEmissionPdf(Point3(0,0,13.5)) / m1->ChemEmissionPdf(Point3(0,0,1.35)), 1e-3, 1e-9,
							"chem Pdf scales as scene_unit_meters^3");
					}
				}
				safe_release(j01); safe_release(j1);
			}
		}

		safe_release(mixCurtain); safe_release(diel); safe_release(rdiel);
		safe_release(hairMed); safe_release(coatedGGX); safe_release(oren); safe_release(brushedSteel);
		safe_release(w072); safe_release(w028); safe_release(scatSharp); safe_release(tau95);
		safe_release(medG); safe_release(medScat); safe_release(medRatio); safe_release(alpha2);
		safe_release(ab02); safe_release(th01); safe_release(r045); safe_release(r018);
		safe_release(w08); safe_release(ext0); safe_release(ior15); safe_release(axIso);
		safe_release(ayBrushed); safe_release(axBrushed);
		safe_release(tint); safe_release(spec); safe_release(diff);
	}

	void TestPhase4NativeFireHWSSUnbiasedness()
	{
		std::cout << "TestPhase4NativeFireHWSSUnbiasedness" << std::endl;

		UniformColorPainter* diff = new UniformColorPainter(RISEPel(0.45, 0.40, 0.35)); diff->addref();
		// Narrowband red surface (zero blue/green reflectance -> exercises zero-albedo-hero Wilkie compensation)
		UniformColorPainter* pureRed = new UniformColorPainter(RISEPel(0.85, 0.0, 0.0)); pureRed->addref();
		UniformColorPainter* spec = new UniformColorPainter(RISEPel(0.85, 0.80, 0.75)); spec->addref();
		UniformColorPainter* tint = new UniformColorPainter(RISEPel(0.95, 0.92, 0.88)); tint->addref();
		UniformScalarPainter* axBrushed = new UniformScalarPainter(0.10); axBrushed->addref();
		UniformScalarPainter* ayBrushed = new UniformScalarPainter(0.35); ayBrushed->addref();
		UniformScalarPainter* axIso = new UniformScalarPainter(0.28); axIso->addref();
		UniformScalarPainter* ior15 = new UniformScalarPainter(1.5); ior15->addref();
		UniformScalarPainter* ext0 = new UniformScalarPainter(0.0); ext0->addref();
		UniformScalarPainter* w08 = new UniformScalarPainter(0.8); w08->addref();
		UniformScalarPainter* r018 = new UniformScalarPainter(0.18); r018->addref();
		UniformScalarPainter* r045 = new UniformScalarPainter(0.45); r045->addref();
		UniformScalarPainter* th01 = new UniformScalarPainter(0.1); th01->addref();
		UniformScalarPainter* ab02 = new UniformScalarPainter(0.2); ab02->addref();
		UniformScalarPainter* alpha2 = new UniformScalarPainter(2.0); alpha2->addref();
		UniformScalarPainter* medRatio = new UniformScalarPainter(0.4); medRatio->addref();
		UniformScalarPainter* medScat = new UniformScalarPainter(3.0); medScat->addref();
		UniformScalarPainter* medG = new UniformScalarPainter(0.25); medG->addref();
		UniformScalarPainter* tau95 = new UniformScalarPainter(0.95); tau95->addref();
		UniformScalarPainter* scatSharp = new UniformScalarPainter(1000000.0); scatSharp->addref();
		UniformScalarPainter* w028 = new UniformScalarPainter(0.28); w028->addref();
		UniformScalarPainter* w072 = new UniformScalarPainter(0.72); w072->addref();

		LambertianMaterial* redLamb = new LambertianMaterial(*pureRed); redLamb->addref();
		GGXMaterial* brushedSteel = new GGXMaterial(*diff, *spec, *axBrushed, *ayBrushed, *ior15, *ext0, eFresnelSchlickF0); brushedSteel->addref();
		OrenNayarMaterial* oren = new OrenNayarMaterial(*diff, *r045); oren->addref();
		CoatedMaterial* coatedGGX = new CoatedMaterial(*brushedSteel, *w08, *ior15, *r018, *th01, *ab02, *tint); coatedGGX->addref();
		HairPainters hp = {};
		hp.color = diff; hp.beta_m = axIso; hp.beta_n = r045; hp.alpha = alpha2; hp.ior = ior15;
		hp.medulla_ratio = medRatio; hp.medulla_scatter = medScat; hp.medulla_g = medG;
		HairMaterial* hairMed = new HairMaterial(hp); hairMed->addref();
		RoughDielectricMaterial* rdiel = new RoughDielectricMaterial(*ior15, *axIso, *axIso); rdiel->addref();
		DielectricMaterial* diel = new DielectricMaterial(*tau95, *ior15, *scatSharp, false); diel->addref();
		const IMaterial* rainChildren[1] = { brushedSteel };
		const IScalarPainter* rainWeights[1] = { w028 };
		const IRayIntersectionModifier* rainMods[1] = { nullptr };
		MixMaterial* mixCurtain = new MixMaterial(rainChildren, rainWeights, rainMods, 1, w072); mixCurtain->addref();

		// Fixed equidistant comb {431, 531, 631, 731} spanning CH* blue to deep red:
		// baseU = (431 - 380) / 400 = 0.1275
		const Scalar baseU = (431.0 - 380.0) / 400.0;
		const SampledWavelengths baseComb = SampledWavelengths::SampleEquidistant(baseU, 380.0, 780.0);

		const Ray obliqueFrontRay(Point3(0.25, 0.1, 0.5), Vector3Ops::Normalize(Vector3(-0.25, -0.1, -0.5)));
		const Ray directFireRay(Point3(0.0, 0.0, 0.0), Vector3(0.0, 0.0, 1.0));
		const Ray throughSlabRay(Point3(0.0, 0.0, -0.5), Vector3(0.0, 0.0, 1.0));
		const Ray frontViewRay(Point3(0.0, 0.0, 0.5), Vector3(0.0, 0.0, -1.0));

		struct HWSSCase {
			const char* name;
			Scalar carbon;
			Scalar temp;
			bool hasChem;
			bool withAreaLight;
			IMaterial* receiverMat;
			IMaterial* curtainMat;
			Scalar curtainZ;
			Ray cameraRay;
			unsigned int maxDepth;
		};

		const HWSSCase cases[] = {
			{ "HWSS HighTau Chromatic Soot Direct", 0.30, 1850.0, false, false, oren, nullptr, 0.5, directFireRay, 3 },
			{ "HWSS Narrowband Red Surface (Zero-Hero)", 0.08, 1800.0, true, false, redLamb, nullptr, 0.5, obliqueFrontRay, 3 },
			{ "HWSS PureChem AnisoGGX", 0.0, 1600.0, true, false, brushedSteel, nullptr, 0.5, obliqueFrontRay, 3 },
			{ "HWSS Mixed+AreaLight CoatedGGX", 0.06, 1800.0, true, true, coatedGGX, nullptr, 0.5, obliqueFrontRay, 3 },
			{ "HWSS Mixed Hair", 0.06, 1800.0, true, false, hairMed, nullptr, 0.5, obliqueFrontRay, 3 },
			{ "HWSS Mixed RoughDielectric", 0.06, 1800.0, true, false, rdiel, nullptr, 0.5, throughSlabRay, 4 },
			{ "HWSS Mixed Dielectric(pure-delta)", 0.06, 1800.0, true, false, diel, nullptr, 0.5, throughSlabRay, 4 },
			{ "HWSS Mixed Mix+passthrough bisecting", 0.06, 1800.0, true, false, oren, mixCurtain, 1.35, frontViewRay, 3 }
		};

		const RasterizerState rast = {0, 0};
		unsigned int caseIdx = 0;
		for( const HWSSCase& tc : cases ) {
			++caseIdx;
			const bool hasCurtain = (tc.curtainMat != nullptr);
			std::string sceneText = tc.hasChem
				? Phase4ChemFireScene(tc.carbon, tc.temp, hasCurtain, tc.curtainZ, 1.0)
				: Phase1ReceiverFireScene(hasCurtain, tc.curtainZ, tc.withAreaLight);
			if( tc.hasChem && tc.withAreaLight ) {
				sceneText +=
					"uniformcolor_painter\n{\nname p_emit\ncolor 1.0 1.0 1.0\n}\n"
					"lambertian_luminaire_material\n{\nname m_light\nexitance p_emit\nscale 0.25\nmaterial none\n}\n"
					"box_geometry\n{\nname light_geom\nwidth 1.2\nheight 1.2\ndepth 0.02\n}\n"
					"standard_object\n{\nname light_obj\ngeometry light_geom\nmaterial m_light\nposition 0 0 2.4\n}\n";
			}
			IJobPriv* job = LoadScene( sceneText );
			Check(job != nullptr, (std::string(tc.name) + " scene loads").c_str());
			if( !job ) continue;

			IObjectPriv* recv = job->GetScene()->GetObjects()->GetItem("receiver_obj");
			if( recv ) recv->AssignMaterial(*tc.receiverMat);
			if( hasCurtain ) {
				IObjectPriv* curt = job->GetScene()->GetObjects()->GetItem("curtain_obj");
				if( curt ) curt->AssignMaterial(*tc.curtainMat);
			}
			IRayCaster* caster = nullptr;
			PrepareLightSampler(job, caster);
			if( caster ) {
				StabilityConfig sc;
				PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
				pt->SetMaxPathDepth(tc.maxDepth);

				// Run Native Fire HWSS with cyclic hero shifts (N_per_shift = 4000 -> 16000 total)
				const unsigned int NShift = 4000u;
				long double hwssS1[4] = {0, 0, 0, 0};
				long double hwssS2[4] = {0, 0, 0, 0};
				bool swlUntouched = true;
				for( unsigned int shift = 0; shift < SampledWavelengths::N; ++shift ) {
					Scalar uShift = baseU + static_cast<Scalar>(shift) / static_cast<Scalar>(SampledWavelengths::N);
					if( uShift >= 1.0 ) uShift -= 1.0;
					RandomNumberGenerator rng(542000u + caseIdx * 131u + shift * 17u);
					RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
					IndependentSampler sampler(rng);
					for( unsigned int i = 0; i < NShift; ++i ) {
						SampledWavelengths swl = SampledWavelengths::SampleEquidistant(uShift, 380.0, 780.0);
						Scalar out[SampledWavelengths::N];
						pt->IntegrateRayHWSS(rc, rast, tc.cameraRay, swl, *job->GetScene(), *caster, sampler, nullptr, out, nullptr);
						for( unsigned int w = 0; w < SampledWavelengths::N; ++w ) {
							if( swl.terminated[w] ) swlUntouched = false;
							const unsigned int physIdx = (shift + w) % SampledWavelengths::N;
							hwssS1[physIdx] += out[w];
							hwssS2[physIdx] += static_cast<long double>(out[w]) * out[w];
						}
					}
				}
				Check(swlUntouched, (std::string(tc.name) + " never mutates caller swl.terminated").c_str());

				// Compare each of the 4 physical wavelengths against exact IntegrateRayNM reference
				const unsigned int NRef = 16000u;
				Scalar maxZ = 0.0;
				bool allValid = true;
				for( unsigned int j = 0; j < SampledWavelengths::N; ++j ) {
					const Scalar nm = baseComb.lambda[j];
					const long double nH = static_cast<long double>(NShift * SampledWavelengths::N);
					const Scalar hwssMean = static_cast<Scalar>(hwssS1[j] / nH);
					const long double hwssVar = (hwssS2[j] - hwssS1[j] * hwssS1[j] / nH) / (nH - 1.0);
					const Scalar hwssSE = std::sqrt(static_cast<Scalar>(hwssVar > 0.0 ? hwssVar : 0.0) / static_cast<Scalar>(nH));

					RandomNumberGenerator rngR(642000u + caseIdx * 211u + j * 29u);
					RuntimeContext rcR(rngR, RuntimeContext::PASS_NORMAL, false);
					IndependentSampler sampR(rngR);
					long double r1 = 0.0, r2 = 0.0;
					for( unsigned int i = 0; i < NRef; ++i ) {
						const Scalar v = pt->IntegrateRayNM(rcR, rast, tc.cameraRay, nm, *job->GetScene(), *caster, sampR, nullptr, nullptr);
						r1 += v;
						r2 += static_cast<long double>(v) * v;
					}
					const long double nR = static_cast<long double>(NRef);
					const Scalar refMean = static_cast<Scalar>(r1 / nR);
					const long double refVar = (r2 - r1 * r1 / nR) / (nR - 1.0);
					const Scalar refSE = std::sqrt(static_cast<Scalar>(refVar > 0.0 ? refVar : 0.0) / static_cast<Scalar>(nR));

					const Scalar combSE = std::sqrt(hwssSE * hwssSE + refSE * refSE);
					const Scalar diffAbs = std::fabs(hwssMean - refMean);
					const Scalar z = combSE > 1e-18 ? diffAbs / combSE : 0.0;
					if( z > maxZ ) maxZ = z;
					if( !RISE::IsFiniteDouble(hwssMean) ||
						!( z < 3.8 || diffAbs <= 0.025 * fmax(refMean, 1e-12) ) ) {
						allValid = false;
						std::cout << "    MISMATCH [" << tc.name << " @ " << nm << "nm] HWSS="
						          << hwssMean << " (SE=" << hwssSE << ") vs NM="
						          << refMean << " (SE=" << refSE << ") z=" << z << std::endl;
					}
				}
				std::cout << "  [" << tc.name << "] maxZ=" << maxZ << " (4 wavelengths vs NM)" << std::endl;
				Check(allValid, (std::string(tc.name) + " native Fire HWSS matches exact NM across all 4 wavelengths").c_str());
				safe_release(pt);
			}
			safe_release(caster);
			safe_release(job);
		}

		// Phase 4.2 adversarial cases ([B-P0-1], [B-P0-3]):
		// (a) Dispersive DielectricMaterial (Cauchy IOR) & chromatic-absorbing DielectricMaterial
		//     (tau=0.95 for red, 0.0 for blue) verify unconditional pre-xiLobe delegation is unbiased.
		{
			class DispersiveIorPainter final : public virtual IScalarPainter, public virtual Implementation::Reference
			{
			public:
				ScalarTriple GetValuesAt( const RayIntersectionGeometric& ) const override { return ScalarTriple(1.5, 1.5, 1.5); }
				Scalar GetValueAtNM( const RayIntersectionGeometric&, const Scalar nm ) const override
				{
					return Scalar(1.45) + Scalar(0.18) * (Scalar(780.0) - nm) / Scalar(400.0);
				}
			};
			class ChromaticTauPainter final : public virtual IScalarPainter, public virtual Implementation::Reference
			{
			public:
				ScalarTriple GetValuesAt( const RayIntersectionGeometric& ) const override { return ScalarTriple(0.5, 0.5, 0.5); }
				Scalar GetValueAtNM( const RayIntersectionGeometric&, const Scalar nm ) const override
				{
					return (nm >= Scalar(580.0)) ? Scalar(0.95) : Scalar(0.0);
				}
			};
			DispersiveIorPainter* dispIor = new DispersiveIorPainter(); dispIor->addref();
			ChromaticTauPainter* chromTau = new ChromaticTauPainter(); chromTau->addref();
			DielectricMaterial* dispDiel = new DielectricMaterial(*tau95, *dispIor, *scatSharp, false); dispDiel->addref();
			DielectricMaterial* chromDiel = new DielectricMaterial(*chromTau, *ior15, *scatSharp, false); chromDiel->addref();

			const Ray obliqueSlabRay(Point3(0.08, 0.04, -0.5), Vector3Ops::Normalize(Vector3(-0.08, -0.04, 0.5)));
			struct DispSpec { const char* name; IMaterial* mat; };
			const DispSpec dispSpecs[] = {
				{ "HWSS Dispersive Dielectric (Cauchy IOR)", dispDiel },
				{ "HWSS Chromatic-Absorbing Dielectric (red-only tau)", chromDiel }
			};
			unsigned int dsIdx = 0;
			for( const DispSpec& ds : dispSpecs ) {
				++dsIdx;
				IJobPriv* job = LoadScene( Phase4ChemFireScene(0.06, 1800.0, false, 0.5, 1.0) );
				if( job ) {
					if( IObjectPriv* o = job->GetScene()->GetObjects()->GetItem("receiver_obj") ) o->AssignMaterial(*ds.mat);
					IRayCaster* caster = nullptr;
					PrepareLightSampler(job, caster);
					if( caster ) {
						StabilityConfig sc;
						PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
						pt->SetMaxPathDepth(4);
						const unsigned int NShift = 3000u;
						long double hwS1[4] = {0,0,0,0}, hwS2[4] = {0,0,0,0};
						for( unsigned int shift = 0; shift < 4u; ++shift ) {
							Scalar uShift = baseU + static_cast<Scalar>(shift) * 0.25;
							if( uShift >= 1.0 ) uShift -= 1.0;
							RandomNumberGenerator rng(552000u + dsIdx * 97u + shift * 13u);
							RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
							IndependentSampler sampler(rng);
							for( unsigned int i = 0; i < NShift; ++i ) {
								SampledWavelengths swl = SampledWavelengths::SampleEquidistant(uShift, 380.0, 780.0);
								Scalar out[4];
								pt->IntegrateRayHWSS(rc, rast, obliqueSlabRay, swl, *job->GetScene(), *caster, sampler, nullptr, out, nullptr);
								for( unsigned int w = 0; w < 4u; ++w ) {
									const unsigned int phys = (shift + w) % 4u;
									hwS1[phys] += out[w];
									hwS2[phys] += static_cast<long double>(out[w]) * out[w];
								}
							}
						}
						Scalar maxZ = 0.0;
						bool ok = true;
						unsigned int positiveWavelengths = 0u;
						for( unsigned int j = 0; j < 4u; ++j ) {
							const long double nH = static_cast<long double>(NShift * 4u);
							const Scalar hm = static_cast<Scalar>(hwS1[j] / nH);
							const long double hv = (hwS2[j] - hwS1[j] * hwS1[j] / nH) / (nH - 1.0);
							const Scalar hse = std::sqrt(static_cast<Scalar>(hv > 0.0 ? hv : 0.0) / static_cast<Scalar>(nH));
							RandomNumberGenerator rngR(652000u + dsIdx * 101u + j * 19u);
							RuntimeContext rcR(rngR, RuntimeContext::PASS_NORMAL, false);
							IndependentSampler sampR(rngR);
							long double r1 = 0.0, r2 = 0.0;
							const unsigned int NR = 12000u;
							for( unsigned int i = 0; i < NR; ++i ) {
								const Scalar v = pt->IntegrateRayNM(rcR, rast, obliqueSlabRay, baseComb.lambda[j], *job->GetScene(), *caster, sampR, nullptr, nullptr);
								r1 += v; r2 += static_cast<long double>(v) * v;
							}
							const Scalar rm = static_cast<Scalar>(r1 / NR);
							if( rm > 1e-6 ) ++positiveWavelengths;
							const long double rv = (r2 - r1 * r1 / NR) / (NR - 1.0);
							const Scalar rse = std::sqrt(static_cast<Scalar>(rv > 0.0 ? rv : 0.0) / static_cast<Scalar>(NR));
							const Scalar cse = std::sqrt(hse * hse + rse * rse);
							const Scalar z = cse > 1e-18 ? std::fabs(hm - rm) / cse : 0.0;
							if( z > maxZ ) maxZ = z;
							if( !(z < 3.8 || std::fabs(hm - rm) <= 0.025 * fmax(rm, 1e-12)) ) ok = false;
						}
						std::cout << "  [" << ds.name << "] maxZ=" << maxZ << " posWL=" << positiveWavelengths << std::endl;
						Check(ok && positiveWavelengths >= 2u, (std::string(ds.name) + " unbiased vs NM").c_str());
						safe_release(pt);
					}
					safe_release(caster);
					safe_release(job);
				}
			}
			safe_release(chromDiel); safe_release(dispDiel);
			safe_release(chromTau); safe_release(dispIor);
		}

		// (b) Direct IntegrateFromHitHWSS entry at startDepth == maxDepth (must not shade
		//     extra vertex) and on a null-boundary firstHit (must cross boundary into fire).
		{
			IJobPriv* job = LoadScene( Phase4ChemFireScene(0.06, 1800.0, false, 0.5, 1.0) );
			if( job ) {
				if( IObjectPriv* o = job->GetScene()->GetObjects()->GetItem("receiver_obj") ) o->AssignMaterial(*oren);
				IRayCaster* caster = nullptr;
				PrepareLightSampler(job, caster);
				if( caster ) {
					StabilityConfig sc;
					PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
					pt->SetMaxPathDepth(2);
					RandomNumberGenerator rng(552999u);
					RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
					IndependentSampler sampler(rng);
					IORStack ior(1.0);
					// Entry at startDepth == maxDepth on opaque receiver -> must return 0
					RayIntersection hitRecv(obliqueFrontRay, rast);
					job->GetScene()->GetObjects()->IntersectRaySampled(hitRecv, sampler);
					Check(hitRecv.geometric.bHit, "direct-entry receiver hit valid");
					SampledWavelengths swl = baseComb;
					Scalar outMax[4] = {1,1,1,1};
					pt->IntegrateFromHitHWSS(rc, rast, hitRecv, swl, *job->GetScene(), *caster, sampler,
						nullptr, /*startDepth=*/2u, ior, 0.0, true, 1.0, IRayCaster::RAY_STATE::eRayDiffuse,
						0,0,0,0,0, 0.0, outMax, nullptr);
					Check(outMax[0] == 0.0 && outMax[1] == 0.0 && outMax[2] == 0.0 && outMax[3] == 0.0,
						"IntegrateFromHitHWSS at startDepth == maxDepth does not shade extra surface vertex");
					// Entry on null-boundary fire_box front face -> must cross and score positive fire
					RayIntersection hitNull(directFireRay, rast);
					job->GetScene()->GetObjects()->IntersectRaySampled(hitNull, sampler);
					Check(hitNull.geometric.bHit && IsExactNullBoundaryMaterial(hitNull.pMaterial),
						"direct-entry null-boundary hit valid");
					Scalar sumNull = 0.0;
					for( unsigned int i = 0; i < 200u; ++i ) {
						SampledWavelengths swl2 = baseComb;
						Scalar outN[4] = {0,0,0,0};
						pt->IntegrateFromHitHWSS(rc, rast, hitNull, swl2, *job->GetScene(), *caster, sampler,
							nullptr, /*startDepth=*/0u, ior, 0.0, true, 1.0, IRayCaster::RAY_STATE::eRayDiffuse,
							0,0,0,0,0, 0.0, outN, nullptr);
						sumNull += outN[0] + outN[1] + outN[2] + outN[3];
					}
					Check(sumNull > 0.0, "IntegrateFromHitHWSS on null-boundary firstHit crosses into fire");
					safe_release(pt);
				}
				safe_release(caster);
				safe_release(job);
			}
		}

		// (c) [R2-P0-1]: Extreme chromatic attenuation (tau=750 blue, tau=0.1 red) in front
		//     of receiver lit by area light + fire, with maxVolumeBounce=0.  Verifies alive
		//     log-space lanes whose linear W_surf underflows to 0 still build closures
		//     symmetrically across all hero shifts (both rrMinDepth=5 and rrMinDepth=0).
		{
			class ExtremeChromaticAbsorber final : public virtual IMedium, public virtual Implementation::Reference
			{
			public:
				MediumCoefficients GetCoefficients( const Point3& ) const override
				{
					MediumCoefficients c;
					c.sigma_t = RISEPel(0.5, 3750.0, 3750.0);
					c.sigma_s = RISEPel(0, 0, 0);
					c.emission = RISEPel(0, 0, 0);
					return c;
				}
				MediumCoefficientsNM GetCoefficientsNM( const Point3&, const Scalar nm ) const override
				{
					const Scalar sa = ( nm >= Scalar(580.0) ) ? Scalar(0.5) : Scalar(3750.0);
					MediumCoefficientsNM c;
					c.sigma_t = sa;
					c.sigma_s = Scalar(0.0);
					c.emission = Scalar(0.0);
					return c;
				}
				RISEPel EvalTransmittance( const Ray&, const Scalar dist ) const override
				{
					return RISEPel( std::exp(-0.5*dist), std::exp(-3750.0*dist), std::exp(-3750.0*dist) );
				}
				Scalar EvalTransmittanceNM( const Ray&, const Scalar dist, const Scalar nm ) const override
				{
					const Scalar sa = ( nm >= Scalar(580.0) ) ? Scalar(0.5) : Scalar(3750.0);
					return std::exp( -sa * dist );
				}
				Scalar SampleDistance( const Ray&, const Scalar maxDist, ISampler&, bool& scattered ) const override
				{
					scattered = false; return maxDist;
				}
				Scalar SampleDistanceNM( const Ray&, const Scalar maxDist, const Scalar, ISampler&, bool& scattered ) const override
				{
					scattered = false; return maxDist;
				}
				Scalar EvalDistancePdf( const Ray&, const Scalar, const bool scattered, const Scalar ) const override
				{
					return scattered ? Scalar(0.0) : Scalar(1.0);
				}
				Scalar EvalDistancePdfNM( const Ray&, const Scalar, const bool scattered, const Scalar, const Scalar ) const override
				{
					return scattered ? Scalar(0.0) : Scalar(1.0);
				}
				Scalar EvalLogDistancePdf( const Ray&, const Scalar dist, const bool scattered, const Scalar ) const override
				{
					return scattered ? -RISE_INFINITY : (-0.5 * dist);
				}
				Scalar EvalLogDistancePdfNM( const Ray&, const Scalar dist, const bool scattered, const Scalar, const Scalar nm ) const override
				{
					const Scalar sa = ( nm >= Scalar(580.0) ) ? Scalar(0.5) : Scalar(3750.0);
					return scattered ? -RISE_INFINITY : (-sa * dist);
				}
				const IPhaseFunction* GetPhaseFunction() const override { return nullptr; }
				bool IsHomogeneous() const override { return true; }
				bool GetBoundingBox( Point3& mn, Point3& mx ) const override
				{
					mn = Point3(-1,-1,0.1); mx = Point3(1,1,0.3); return true;
				}
			};
			ExtremeChromaticAbsorber* absMed = new ExtremeChromaticAbsorber(); absMed->addref();
			const std::string extScene =
				Phase4ChemFireScene(0.06, 1800.0, false, 0.5, 1.0) +
				"uniformcolor_painter\n{\nname area_col\ncolor 1.0 1.0 1.0\n}\n"
				"lambertian_luminaire_material\n{\nname area_mat\nexitance area_col\nscale 80000.0\n}\n"
				"box_geometry\n{\nname area_geom\nwidth 0.35\nheight 0.35\ndepth 0.02\n}\n"
				"standard_object\n{\nname area_light_obj\ngeometry area_geom\nmaterial area_mat\nposition 0.35 0.15 0.85\n}\n"
				"box_geometry\n{\nname abs_geom\nwidth 2.0\nheight 2.0\ndepth 0.2\n}\n"
				"standard_object\n{\nname abs_box\ngeometry abs_geom\nmaterial medium_boundary\n"
				"position 0 0 0.2\ncasts_shadows FALSE\n}\n";
			for( unsigned int rrMin : { 5u, 0u } ) {
				IJobPriv* job = LoadScene( extScene );
				Check(job != nullptr, "extreme chromatic absorber HWSS scene loads");
				if( job ) {
					if( IObjectPriv* o = job->GetScene()->GetObjects()->GetItem("receiver_obj") ) o->AssignMaterial(*oren);
					if( IObjectPriv* a = job->GetScene()->GetObjects()->GetItem("abs_box") ) a->AssignInteriorMedium(*absMed);
					IRayCaster* caster = nullptr;
					PrepareLightSampler(job, caster);
					if( caster ) {
						StabilityConfig sc;
						sc.maxVolumeBounce = 0u;
						sc.rrMinDepth = rrMin;
						sc.rrThreshold = Scalar(0.5);
						PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
						pt->SetMaxPathDepth(3);
						const unsigned int NShift = 2000u;
						long double hwS1[4] = {0,0,0,0}, hwS2[4] = {0,0,0,0};
						for( unsigned int shift = 0; shift < 4u; ++shift ) {
							Scalar uShift = baseU + static_cast<Scalar>(shift) * 0.25;
							if( uShift >= 1.0 ) uShift -= 1.0;
							RandomNumberGenerator rng(553000u + rrMin * 37u + shift * 13u);
							RuntimeContext rc(rng, RuntimeContext::PASS_NORMAL, false);
							IndependentSampler sampler(rng);
							for( unsigned int i = 0; i < NShift; ++i ) {
								SampledWavelengths swl = SampledWavelengths::SampleEquidistant(uShift, 380.0, 780.0);
								Scalar out[4];
								pt->IntegrateRayHWSS(rc, rast, frontViewRay, swl, *job->GetScene(), *caster, sampler, nullptr, out, nullptr);
								for( unsigned int w = 0; w < 4u; ++w ) {
									const unsigned int phys = (shift + w) % 4u;
									hwS1[phys] += out[w];
									hwS2[phys] += static_cast<long double>(out[w]) * out[w];
								}
							}
						}
						Scalar maxZ = 0.0;
						bool ok = true;
						unsigned int posWL = 0u;
						for( unsigned int j = 0; j < 4u; ++j ) {
							const long double nH = static_cast<long double>(NShift * 4u);
							const Scalar hm = static_cast<Scalar>(hwS1[j] / nH);
							const long double hv = (hwS2[j] - hwS1[j] * hwS1[j] / nH) / (nH - 1.0);
							const Scalar hse = std::sqrt(static_cast<Scalar>(hv > 0.0 ? hv : 0.0) / static_cast<Scalar>(nH));
							RandomNumberGenerator rngR(653000u + rrMin * 41u + j * 19u);
							RuntimeContext rcR(rngR, RuntimeContext::PASS_NORMAL, false);
							IndependentSampler sampR(rngR);
							long double r1 = 0.0, r2 = 0.0;
							const unsigned int NR = 8000u;
							for( unsigned int i = 0; i < NR; ++i ) {
								const Scalar v = pt->IntegrateRayNM(rcR, rast, frontViewRay, baseComb.lambda[j], *job->GetScene(), *caster, sampR, nullptr, nullptr);
								r1 += v; r2 += static_cast<long double>(v) * v;
							}
							const Scalar rm = static_cast<Scalar>(r1 / NR);
							if( rm > 1e-6 ) ++posWL;
							const long double rv = (r2 - r1 * r1 / NR) / (NR - 1.0);
							const Scalar rse = std::sqrt(static_cast<Scalar>(rv > 0.0 ? rv : 0.0) / static_cast<Scalar>(NR));
							const Scalar cse = std::sqrt(hse * hse + rse * rse);
							const Scalar z = cse > 1e-18 ? std::fabs(hm - rm) / cse : 0.0;
							if( z > maxZ ) maxZ = z;
							if( !(z < 3.8 || std::fabs(hm - rm) <= 0.025 * fmax(rm, 1e-12)) ) ok = false;
						}
						std::cout << "  [HWSS ExtremeTau=750/0.1 rrMin=" << rrMin << "] maxZ=" << maxZ << " posWL=" << posWL << std::endl;
						Check(ok && posWL == 2u, "extreme chromatic attenuation HWSS unbiased vs NM");
						safe_release(pt);
					}
					safe_release(caster);
					safe_release(job);
				}
			}
			safe_release(absMed);
		}

		// SetIndirectOnly(true) split identity in Native Fire HWSS
		{
			IJobPriv* job = LoadScene( Phase4ChemFireScene(0.06, 1800.0, false, 0.5, 1.0) );
			if( job ) {
				IObjectPriv* recv = job->GetScene()->GetObjects()->GetItem("receiver_obj");
				if( recv ) recv->AssignMaterial(*oren);
				IRayCaster* caster = nullptr;
				PrepareLightSampler(job, caster);
				if( caster ) {
					StabilityConfig sc;
					PathTracingIntegrator* pt = new PathTracingIntegrator(ManifoldSolverConfig(), sc);
					pt->SetMaxPathDepth(3);
					const unsigned int nSplit = 1000u;
					Scalar beautySum[4] = {0,0,0,0};
					Scalar splitDirSum[4] = {0,0,0,0};
					Scalar splitIndSum[4] = {0,0,0,0};
					{
						RandomNumberGenerator rngB(542999u);
						RuntimeContext rcB(rngB, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampB(rngB);
						for( unsigned int i = 0; i < nSplit; ++i ) {
							SampledWavelengths swl = baseComb;
							Scalar out[4];
							pt->IntegrateRayHWSS(rcB, rast, obliqueFrontRay, swl, *job->GetScene(), *caster, sampB, nullptr, out, nullptr);
							for( int w = 0; w < 4; ++w ) beautySum[w] += out[w];
						}
					}
					pt->SetIndirectOnly(true);
					{
						RandomNumberGenerator rngS(542999u);
						RuntimeContext rcS(rngS, RuntimeContext::PASS_NORMAL, false);
						IndependentSampler sampS(rngS);
						for( unsigned int i = 0; i < nSplit; ++i ) {
							SampledWavelengths swl = baseComb;
							Scalar ind[4], dir[4] = {0,0,0,0};
							pt->IntegrateRayHWSS(rcS, rast, obliqueFrontRay, swl, *job->GetScene(), *caster, sampS, nullptr, ind, nullptr, nullptr, dir);
							for( int w = 0; w < 4; ++w ) {
								splitDirSum[w] += dir[w];
								splitIndSum[w] += ind[w];
							}
						}
					}
					for( int w = 0; w < 4; ++w ) {
						Check(beautySum[w] > 0.0, "Native Fire HWSS SetIndirectOnly positive beauty");
						CheckRelative(splitDirSum[w] + splitIndSum[w], beautySum[w], 1e-12,
							"Native Fire HWSS direct + indirect == beauty identically");
					}
					safe_release(pt);
				}
				safe_release(caster);
				safe_release(job);
			}
		}

		safe_release(mixCurtain); safe_release(diel); safe_release(rdiel);
		safe_release(hairMed); safe_release(coatedGGX); safe_release(oren);
		safe_release(brushedSteel); safe_release(redLamb);
		safe_release(w072); safe_release(w028); safe_release(scatSharp); safe_release(tau95);
		safe_release(medG); safe_release(medScat); safe_release(medRatio); safe_release(alpha2);
		safe_release(ab02); safe_release(th01); safe_release(r045); safe_release(r018);
		safe_release(w08); safe_release(ext0); safe_release(ior15); safe_release(axIso);
		safe_release(ayBrushed); safe_release(axBrushed);
		safe_release(tint); safe_release(spec); safe_release(pureRed); safe_release(diff);
	}
}

int main()
{
	std::cout << "Volume Emission NEE Phase-B Gate 2" << std::endl;
	TestSharedQuadratureStructure();
	TestSharedVisibleBandRule();
	TestCDFNormalizationSamplingAndOwnership();
	TestNonuniformTwoLevelDistribution();
	TestSampledBoundaryOwnership();
	TestSceneUnitInvariantImportance();
	TestTinyFiniteBBoxDensityFormulation();
	TestRepresentedBinVolumeNormalization();
	TestAnisotropicBinVolumeFormulation();
	TestPositiveSupportUnderflowRejection();
	TestSupportInflationAtBoundary();
	TestScaleSafeCrossMediumNormalization();
	TestLabeledMultiMediumDensity();
	TestInactiveNestedLabelReturnsZero();
	TestIndependentPivotVectorAndPowerMixture();
	TestForcedPointPivotMarchUsesLabeledEndpointDensity();
	TestCombinedPivotSceneUnitInvariance();
	TestOpaqueGeometricVisibility();
	TestConnectionMarchDensityThroughNullBoundaries();
	TestSurfaceClosureMISPartition();
	TestMediumPhaseClosureMISPartition();
	TestStandaloneEstimatorFormula();
	TestPhase1MaterialVolumeNEEUnbiasednessNM();
	TestPhase2MaterialVolumeNEEUnbiasednessPel();
	TestPhase4ChemEmissionNEEUnbiasednessNM();
	TestPhase4NativeFireHWSSUnbiasedness();
	std::cout << "Passed: " << passed << " Failed: " << failed << std::endl;
	return failed == 0 ? 0 : 1;
}
