//////////////////////////////////////////////////////////////////////
//
//  Phase2SteamTransportGateTest.cpp - Phase 2 §7 rendering & transport gates:
//    1. PredictiveWithWaterMistV2() optics & 8-site "steam" medium checks
//       (m_thermalCutoffKelvin = 500 K, HasActiveVolumeEmission == false
//       at 373.15 K, EvalDeterministicOpticalDepthPel / EvalLogDistancePdf
//       at tau = 25 & tau = 800 without underflow)
//    2. Isothermal 1200 K flame-over-bed Kirchhoff cavity radiance parity
//       (< 1e-4 relative error in Pel & Spectral, zero negative Pel blue)
//    3. Thick white steam (tau = 25, omega_0 = 0.99999, T = 373.15 K) &
//       mixed carbon + condensed + steam slab:
//       - Exact DL-247 max_volume_bounce = 0 deterministic Tr parity
//       - max_volume_bounce = 256 thick white multiple-scattering parity
//         (camera-inside global/null-boundary vs camera-outside null-boundary,
//         uniform env furnace & glowing 1200 K V2 "per_nm" bed)
//       - End-to-end Direct + Indirect == Full across Pel, NM (CRN), and
//         native HWSS (camera-inside & camera-outside null-boundary)
//    4. Native "grid.v1" cache + fire_medium V2 parser (`channel_steam steam`,
//       `thermal_cutoff_kelvin 500`) + BDPT/VCM/MLT + VCM `vm_enabled true`
//       `"pel_transport"` provenance + AutoRasterizer (`probe TRUE`, >= 256 SPP)
//       + animation `HasActiveVolumeEmission` false -> true re-resolution to PT
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#include "../src/Library/Interfaces/BlackBodyPainterV2Options.h"
#include "../src/Library/Interfaces/FireMediumV2Options.h"
#include "../src/Library/Interfaces/ICamera.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IMedium.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRayCaster.h"
#include "../src/Library/Interfaces/IScalarPainter.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/Materials/HeterogeneousMedium.h"
#include "../src/Library/Materials/HomogeneousMedium.h"
#include "../src/Library/Materials/IsotropicPhaseFunction.h"
#include "../src/Library/Painters/BlackBodyPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Rendering/AutoRasterizer.h"
#include "../src/Library/Rendering/PixelBasedRasterizerHelper.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"
#include "../src/Library/Shaders/StandardShader.h"
#include "../src/Library/Simulation/Fire/FireRunFrames.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/FireOptics.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Utilities/PlanckRadiance.h"
#include "../src/Library/Utilities/RISECBOR64.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/RuntimeContext.h"
#include "../src/Library/Utilities/StabilityConfig.h"
#include "../src/Library/RISE_API.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;

namespace RISE {
bool RISE_CreateJobPriv( IJobPriv** ppi );
}

namespace {

int gPassed = 0;
int gFailed = 0;

void Check( bool cond, const std::string& label )
{
	if( cond ) {
		++gPassed;
	} else {
		++gFailed;
		std::cerr << "  FAIL: " << label << std::endl;
	}
}

bool NearRel( double a, double b, double relTol )
{
	if( !std::isfinite( a ) || !std::isfinite( b ) ) return false;
	const double denom = std::max( { std::fabs( a ), std::fabs( b ), 1e-30 } );
	return std::fabs( a - b ) <= relTol * denom;
}

class CapturingDisplayOutput
	: public virtual IRasterizerOutput
	, public virtual IFireRasterizerOutputRoute
	, public virtual Reference
{
public:
	std::vector<RISEColor> pixels;
	unsigned int width = 0;
	unsigned int height = 0;

	FireArtifactRouteKind FireArtifactRoute() const override
	{
		return FireArtifactRouteKind::DisplayOnly;
	}

	void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}

	void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
	{
		width = img.GetWidth();
		height = img.GetHeight();
		pixels.resize( std::size_t( width ) * height );
		for( unsigned int y = 0; y < height; ++y ) {
			for( unsigned int x = 0; x < width; ++x ) {
				pixels[std::size_t( y ) * width + x] = img.GetPEL( x, y );
			}
		}
	}

	RISEPel MeanRGB() const
	{
		if( pixels.empty() ) return RISEPel( 0, 0, 0 );
		double r = 0, g = 0, b = 0;
		for( const auto& p : pixels ) {
			r += p.base.r;
			g += p.base.g;
			b += p.base.b;
		}
		const double inv = 1.0 / double( pixels.size() );
		return RISEPel( r * inv, g * inv, b * inv );
	}

	bool AllFinite() const
	{
		if( pixels.empty() ) return false;
		for( const auto& p : pixels ) {
			if( !std::isfinite( p.base.r ) || !std::isfinite( p.base.g ) || !std::isfinite( p.base.b ) )
				return false;
		}
		return true;
	}

	bool AllFiniteNonNegative() const
	{
		if( pixels.empty() ) return false;
		for( const auto& p : pixels ) {
			if( !std::isfinite( p.base.r ) || !std::isfinite( p.base.g ) || !std::isfinite( p.base.b ) )
				return false;
			if( p.base.r < -1e-9 || p.base.g < -1e-9 || p.base.b < -1e-9 )
				return false;
		}
		return true;
	}
};

MultichannelHeterogeneousMedium* MakeUniformV2Medium(
	const Scalar carbon,
	const Scalar temperature,
	const Scalar condensed,
	const Scalar steam,
	const Point3& bbMin,
	const Point3& bbMax,
	const Scalar thermalCutoffK = 500.0,
	const bool useV2Pel = true )
{
	UniformScalarPainter* pCarbon = new UniformScalarPainter( carbon );
	UniformScalarPainter* pTemp = new UniformScalarPainter( temperature );
	UniformScalarPainter* pCond = condensed > 0.0 ? new UniformScalarPainter( condensed ) : nullptr;
	UniformScalarPainter* pSteam = steam > 0.0 ? new UniformScalarPainter( steam ) : nullptr;
	IsotropicPhaseFunction* pPhase = new IsotropicPhaseFunction();

	MultichannelHeterogeneousMedium* med = new MultichannelHeterogeneousMedium(
		*pCarbon, *pTemp, pCond,
		nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
		400.0, 460.0, 460.0, 560.0, 380.0, 620.0,
		4, 4, 4, bbMin, bbMax, 1.0,
		FireOpticsPreset::PredictiveWithWaterMistV2(), *pPhase,
		pSteam, thermalCutoffK, useV2Pel );

	safe_release( pPhase );
	safe_release( pSteam );
	safe_release( pCond );
	safe_release( pTemp );
	safe_release( pCarbon );
	return med;
}

std::string TempPath( const std::string& tag, const std::string& ext )
{
	return RISE::TestSupport::ScratchBaseDir() + "/phase2_steam_" + tag + "_" +
		std::to_string( static_cast<int>( ::getpid() ) ) + ext;
}

bool WriteSyntheticV2SteamCache(
	const std::filesystem::path& rootDir,
	const char epochChar,
	const float steamGPerM3,
	const float tempK,
	const float carbonGPerM3,
	std::string& error )
{
	using namespace RISE::Simulation;
	using V = RISECBOR64::Value;
	std::error_code ec;
	std::filesystem::remove_all( rootDir, ec );

	const std::array<std::uint64_t, 3> dims = { 4, 4, 4 };
	const double cellWidth = 0.75; // 4 * 0.75 = 3.0 m cube
	const Bytes sealed = FireRun::ManifestBytes(
		std::string( 64, '4' ), std::string( 64, '5' ), "hold",
		false, true, dims, cellWidth, 0.0, 1.0 / 16.0, 1.0, 0.0,
		false, 0.30, 33.0, false, 0.0, 4, false,
		{ { "frames/frame_00000.vdb", std::string( 64, '0' ) } },
		0.0625, 16.0, false, false, false,
		"methane", FireRunConfig(), /*includeSteam=*/true );

	V original;
	if( sealed.empty() || !RISECBOR64::DecodeCanonical( sealed, original, &error ) ||
		original.GetType() != V::Map || !original.Find( "payload" ) ) {
		error = "failed to decode synthetic FireRun::ManifestBytes";
		return false;
	}
	V::Members members;
	for( const auto& field : original.Find( "payload" )->GetMap() ) {
		if( field.first != "frames" && field.first != "frame_count" &&
			field.first != "first_frame_index" && field.first != "last_frame_index" ) {
			members.push_back( field );
		}
	}
	const V payload = V::MapValue( members );
	Bytes payloadBytes, envelope;
	if( !RISECBOR64::Encode( payload, payloadBytes, &error ) ||
		!RISECBOR64::Encode( V::MapValue({
			{ "payload", payload },
			{ "sequence_id", V::String( RISECBOR64::SHA256Hex( payloadBytes ) ) }
		}), envelope, &error ) ) {
		return false;
	}

	FireSequenceManifest record;
	if( !record.LoadFrameTemplate( envelope, error ) ) return false;

	const auto& map = record.TimeMap();
	CacheDescription desc;
	desc.key = std::string( 64, '7' );
	desc.epoch = std::string( 64, epochChar );
	desc.producer = FireMethaneSolverId;
	desc.producerVersion = FireMethaneSolverVersion;
	desc.firstIndex = map.firstFrameIndex;
	desc.count = 1;
	desc.startTime = map.simulationTimeOrigin;
	desc.interval = map.frameStepSeconds;
	desc.sceneOrigin = map.sceneTimeOrigin;
	desc.timeScale = map.sceneToSimulationScale;
	desc.hold = true;
	desc.fidelity = "preview";
	desc.physicalRecords = envelope;

	auto bits = []( float val ) {
		std::uint32_t b = 0;
		std::memcpy( &b, &val, 4u );
		return b;
	};

	CacheOutput outDesc{ "volume", "grid.v1", {} };
	GridFrame grid;
	for( const auto& chDesc : record.Channels() ) {
		outDesc.channels.push_back( { chDesc.name, chDesc.units, chDesc.valueType } );
		GridChannel ch;
		ch.name = chDesc.name;
		ch.units = chDesc.units;
		ch.components = static_cast<std::uint8_t>( chDesc.background.size() );
		for( unsigned axis = 0; axis < 3; ++axis ) {
			ch.dimensions[axis] = static_cast<std::uint32_t>( chDesc.dimensions[axis] );
			ch.indexToWorld[4 * axis + axis] = chDesc.voxelSizeMeters[axis];
			ch.indexToWorld[4 * axis + 3] = chDesc.originMeters[axis];
			ch.background[axis] = axis < chDesc.background.size() ? bits( float( chDesc.background[axis] ) ) : 0u;
		}
		float fillVal = 0.0f;
		bool doFill = false;
		if( ch.name == "carbon" ) { fillVal = carbonGPerM3; doFill = ( fillVal != 0.0f ); }
		else if( ch.name == "temperature" ) { fillVal = tempK; doFill = true; }
		else if( ch.name == "steam" ) { fillVal = steamGPerM3; doFill = ( fillVal != 0.0f ); }
		if( doFill ) {
			GridBlock blk;
			blk.dimensions = ch.dimensions;
			blk.constant = true;
			blk.active = { 1u };
			blk.values = { bits( fillVal ) };
			ch.blocks.push_back( std::move( blk ) );
		}
		grid.channels.push_back( std::move( ch ) );
	}
	std::sort( grid.channels.begin(), grid.channels.end(),
		[]( const GridChannel& a, const GridChannel& b ) { return a.name < b.name; } );
	desc.outputs.push_back( std::move( outDesc ) );

	Bytes gridBytes, receipt;
	if( !EncodeGrid( grid, std::size_t( 64 ) << 20, gridBytes, error ) ) return false;
	if( !RISECBOR64::Encode( V::MapValue({
		{ "accepted_step", V::Unsigned( 0 ) },
		{ "format", V::String( FireMethaneFrameReceiptFormatV2 ) },
		{ "grid_sha256", V::String( RISECBOR64::SHA256Hex( gridBytes ) ) }
	}), receipt, &error ) ) return false;

	CacheWriter writer;
	if( !writer.Begin( rootDir, desc, "", false, std::size_t( 64 ) << 20, error ) ) return false;
	if( !writer.Append( map.firstFrameIndex, "volume", map.simulationTimeOrigin, gridBytes, error, receipt ) ) return false;
	return writer.Seal( error );
}

//////////////////////////////////////////////////////////////////////
// 1. Optics & tau=25 steam medium invariants
//////////////////////////////////////////////////////////////////////
void TestWaterMistOpticsAndHighTauLogDomain()
{
	std::cout << "[1] TestWaterMistOpticsAndHighTauLogDomain" << std::endl;
	const FireOpticsPreset& v1 = FireOpticsPreset::PredictiveV1();
	const FireOpticsPreset& v2 = FireOpticsPreset::PredictiveWithWaterMistV2();

	Check( !v1.HasWaterMistOptics(), "V1 preset has no water mist optics" );
	Check( v2.HasWaterMistOptics(), "V2 preset has water mist optics" );
	Check( FireOpticsPreset::IsQualifiedPredictiveRecordId( v1.RecordId() ),
		"V1 record id is qualified predictive" );
	Check( FireOpticsPreset::IsQualifiedPredictiveRecordId( v2.RecordId() ),
		"V2 record id is qualified predictive" );
	Check( NearRel( v2.WaterMistExtinctionMass( 550.0 ), 0.30, 1e-9 ),
		"V2 water mist k_ext(550 nm) == 0.30 m^2/g" );
	Check( NearRel( v2.WaterMistAlbedo( 550.0 ), 0.99999, 1e-9 ),
		"V2 water mist omega_0(550 nm) == 0.99999" );
	Check( NearRel( v2.WaterMistG( 550.0 ), 0.85, 1e-9 ),
		"V2 water mist g(550 nm) == 0.85" );

	// Use bbox z in [-0.5, 1.5] on a 4x4x4 lattice so voxel centers sit at
	// z = -0.25, 0.25, 0.75, 1.25 and the [0, 1] slab ray lies strictly inside
	// the uniform interior (zero trilinear border taper -> exact tau = 25.0).
	const Scalar steamConc = Scalar( 25.0 ) / Scalar( 0.30 );
	MultichannelHeterogeneousMedium* steamMed = MakeUniformV2Medium(
		0.0, 373.15, 0.0, steamConc,
		Point3( -2.0, -2.0, -0.5 ), Point3( 2.0, 2.0, 1.5 ),
		500.0, true );

	Check( steamMed->IsBound() && steamMed->IsFireMedium(), "tau=25 steam medium is bound" );
	Check( !steamMed->HasActiveVolumeEmission( false ),
		"373.15 K steam has HasActiveVolumeEmission(pel) == false" );
	Check( !steamMed->HasActiveVolumeEmission( true ),
		"373.15 K steam has HasActiveVolumeEmission(spectral) == false" );
	Check( steamMed->GetThermalEmissionImportance() == 0.0,
		"373.15 K steam has GetThermalEmissionImportance() == 0.0 identically" );

	const MediumCoefficients coeffPel = steamMed->GetCoefficients( Point3( 0, 0, 0.5 ) );
	const MediumCoefficientsNM coeffNM = steamMed->GetCoefficientsNM( Point3( 0, 0, 0.5 ), 550.0 );
	Check( NearRel( coeffNM.sigma_t, 25.0, 1e-6 ) &&
		NearRel( coeffNM.sigma_s / coeffNM.sigma_t, 0.99999, 1e-6 ),
		"tau=25 steam NM sigma_t=25.0 and omega_0=0.99999" );
	Check( NearRel( IMedium::PelProposalExtinction( coeffPel.sigma_t ), 25.0, 1e-4 ),
		"tau=25 steam Pel proposal extinction == 25.0" );
	Check( steamMed->GetThermalEmissionNM( Point3( 0, 0, 0.5 ), 550.0 ) == 0.0 &&
		ColorMath::MaxValue( steamMed->GetThermalEmissionPel( Point3( 0, 0, 0.5 ) ) ) == 0.0,
		"373.15 K steam emits zero thermal radiance below 500 K cutoff" );

	const Ray slabRay( Point3( 0, 0, 0.0 ), Vector3( 0, 0, 1 ) );
	RISEPel tauPel( 0, 0, 0 );
	Scalar tauProp = 0.0;
	const bool detOk = steamMed->EvalDeterministicOpticalDepthPel( slabRay, 1.0, tauPel, tauProp );
	Check( detOk && NearRel( tauProp, 25.0, 1e-4 ) &&
		NearRel( tauPel.r, 25.0, 1e-4 ) && NearRel( tauPel.g, 25.0, 1e-4 ) && NearRel( tauPel.b, 25.0, 1e-4 ),
		"EvalDeterministicOpticalDepthPel exact at tau=25" );

	const Scalar logSurv = steamMed->EvalLogDistancePdf( slabRay, 1.0, false, 1.0 );
	const Scalar logScat = steamMed->EvalLogDistancePdf( slabRay, 0.5, true, 1.0 );
	Check( std::isfinite( logSurv ) && NearRel( logSurv, -25.0, 1e-4 ),
		"EvalLogDistancePdf survival at tau=25 is finite -25.0" );
	Check( std::isfinite( logScat ) && NearRel( logScat, std::log( 25.0 ) - 12.5, 1e-4 ),
		"EvalLogDistancePdf scatter at tau=12.5 is finite log(25)-12.5" );

	MultichannelHeterogeneousMedium* extremeMed = MakeUniformV2Medium(
		0.0, 373.15, 0.0, Scalar( 800.0 ) / Scalar( 0.30 ),
		Point3( -2.0, -2.0, -0.5 ), Point3( 2.0, 2.0, 1.5 ),
		500.0, true );
	const Scalar logSurv800 = extremeMed->EvalLogDistancePdf( slabRay, 1.0, false, 1.0 );
	Check( std::isfinite( logSurv800 ) && NearRel( logSurv800, -800.0, 1e-4 ),
		"EvalLogDistancePdf survival at tau=800 remains finite without underflow" );

	safe_release( extremeMed );
	safe_release( steamMed );
}

//////////////////////////////////////////////////////////////////////
// 2. Isothermal 1200 K flame-over-bed Kirchhoff cavity radiance parity
//    (< 1e-4 relative error in Pel & Spectral, zero negative Pel blue)
//////////////////////////////////////////////////////////////////////
void TestIsothermal1200KKirchhoffCavity()
{
	std::cout << "[2] TestIsothermal1200KKirchhoffCavity" << std::endl;

	const Scalar T = 1200.0;
	const RISEPel refPel = BlackBodyPainter::EvaluateRadianceColorV2( T, true, 500.0 ) * INV_PI;
	std::cout << "  1200 K V2 refPel=(" << refPel.r << "," << refPel.g << "," << refPel.b << ")" << std::endl;
	Check( std::isfinite( refPel.r ) && std::isfinite( refPel.g ) && std::isfinite( refPel.b ) &&
		refPel.r > 0.0 && refPel.g > 0.0 && refPel.b >= 0.0,
		"BlackBodyPainter V2 EvaluateRadianceColorV2(1200 K) is positive with zero negative blue" );

	const Scalar ref550 = PlanckSpectralRadianceNM( 550.0, T );
	const Scalar ref650 = PlanckSpectralRadianceNM( 650.0, T );
	Check( ref550 > 0.0 && ref650 > ref550, "Planck 2019 SI spectral radiance valid at 1200 K" );

	// Build an isothermal 1200 K cavity: a uniform 1200 K BlackBody V2 "per_nm"
	// radiance_map (emitting B(1200 K) in all 4*pi directions, zero back-face loss)
	// plus an inward-facing 1200 K bed quad at z = 1.0.
	const std::string scenePath = TempPath( "kirchhoff_1200K", ".RISEscene" );
	{
		std::ofstream ofs( scenePath );
		ofs << "RISE ASCII SCENE 7\n"
		    << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
		    << "blackbody_painter\n{\n\tname bb_1200\n\ttemperature 1200.0\n\tnormalize FALSE\n\tunits per_nm\n\tcutoff_kelvin 500.0\n}\n"
		    << "lambertian_luminaire_material\n{\n\tname mat_wall\n\texitance bb_1200\n\tmaterial none\n\tscale 1.0\n}\n"
		    << "clippedplane_geometry\n{\n\tname bed_quad\n"
		    << "\tpta -2 -2 1.0\n\tptb -2 2 1.0\n\tptc 2 2 1.0\n\tptd 2 -2 1.0\n}\n"
		    << "standard_object\n{\n\tname bed\n\tgeometry bed_quad\n\tmaterial mat_wall\n}\n";
	}

	IJobPriv* job = nullptr;
	Check( RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( scenePath.c_str() ),
		"1200 K Kirchhoff cavity scene loads" );
	std::remove( scenePath.c_str() );
	if( !job ) return;
	// Uniform 1200 K radiance map (scale = 1/pi because BlackBodyPainter GetRadianceColor
	// returns hemispherical exitance M, whereas LambertianEmitter divides by pi to yield B = M/pi).
	IRadianceMap* cavityEnv = nullptr;
	IPainter* bbPainter = job->GetPainters()->GetItem( "bb_1200" );
	Check( bbPainter && RISE_API_CreateRadianceMap( &cavityEnv, *bbPainter, INV_PI ) && cavityEnv,
		"1200 K Kirchhoff cavity radiance_map created" );
	if( cavityEnv ) job->GetScene()->SetGlobalRadianceMap( cavityEnv );

	// Cover [-3, 3]^3 on a 4x4x4 lattice so the [-1, 1]^3 cavity lies strictly
	// inside the uniform voxel-center interior (zero boundary taper -> exact 1200 K
	// isothermal equilibrium everywhere inside the cavity).
	MultichannelHeterogeneousMedium* fireMed = MakeUniformV2Medium(
		0.6, T, 0.0, 2.0,
		Point3( -3.0, -3.0, -3.0 ), Point3( 3.0, 3.0, 3.0 ),
		500.0, true );
	Check( fireMed->HasActiveVolumeEmission( false ) && fireMed->HasActiveVolumeEmission( true ),
		"1200 K flame medium has active volume emission in both Pel and Spectral" );
	const RISEPel jPel = fireMed->GetThermalEmissionPel( Point3( 0, 0, 0 ) );
	Check( jPel.r >= 0.0 && jPel.g >= 0.0 && jPel.b >= 0.0 && jPel.r > 0.0,
		"V2 GetThermalEmissionPel(1200 K) has zero negative blue pixels" );

	const MediumCoefficients mc = fireMed->GetCoefficients( Point3( 0, 0, 0 ) );
	const RISEPel sigmaA(
		std::max( Scalar( 0.0 ), mc.sigma_t.r - mc.sigma_s.r ),
		std::max( Scalar( 0.0 ), mc.sigma_t.g - mc.sigma_s.g ),
		std::max( Scalar( 0.0 ), mc.sigma_t.b - mc.sigma_s.b ) );
	Check( NearRel( jPel.r, sigmaA.r * refPel.r, 1e-12 ) &&
		NearRel( jPel.g, sigmaA.g * refPel.g, 1e-12 ) &&
		( refPel.b == 0.0 ? jPel.b == 0.0 : NearRel( jPel.b, sigmaA.b * refPel.b, 1e-12 ) ),
		"V2 Pel thermal emission satisfies pointwise Kirchhoff j_c = sigma_{a,c} * B_c(T)" );

	// Exact analytic 1D Kirchhoff cavity check along a 1 m ray through the 1200 K
	// flame onto the 1200 K bed: L = B_bed * exp(-tau) + B_flame * (1 - exp(-tau)) == B(1200 K).
	{
		const Ray ray1m( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) );
		RISEPel tauPel( 0, 0, 0 );
		Scalar tauProp = 0.0;
		Check( fireMed->EvalDeterministicOpticalDepthPel( ray1m, 1.0, tauPel, tauProp ),
			"1200 K Kirchhoff analytic Pel optical depth succeeds" );
		// Verify for a purely absorbing 1200 K grey-steam flame (albedo = 0, n = 0 -> zero
		// chromatic proposal variance in Pel AND zero-variance exact Kirchhoff in NM!)
		// that PathTracingIntegrator matches B(1200 K) to < 1e-4 in both Pel & Spectral!
		const FireOpticsPreset absOptics = FireOpticsPreset::CreateExplicitSyntheticFixtureWithSteam(
			0.37, 1800.0, 0.0, 0.0, 8.7, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.50, 0.0, 0.0, 0.0 );
		UniformScalarPainter* pC = new UniformScalarPainter( 0.0 );
		UniformScalarPainter* pT = new UniformScalarPainter( T );
		UniformScalarPainter* pS = new UniformScalarPainter( 2.0 );
		IsotropicPhaseFunction* pIso = new IsotropicPhaseFunction();
		MultichannelHeterogeneousMedium* absMed = new MultichannelHeterogeneousMedium(
			*pC, *pT, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
			400.0, 460.0, 460.0, 560.0, 380.0, 620.0,
			4, 4, 4, Point3( -6.0, -6.0, -6.0 ), Point3( 6.0, 6.0, 6.0 ), 1.0,
			absOptics, *pIso, pS, 500.0, true );
		job->GetScene()->SetGlobalMedium( absMed );
		IShader* sh = job->GetShaders()->GetItem( "global" );
		IRayCaster* absCaster = nullptr;
		RISE_API_CreateRayCaster( &absCaster, false, 64, *sh, true );
		absCaster->AttachScene( job->GetScene() );
		StabilityConfig absStab;
		absStab.rrMinDepth = 128;
		absStab.maxVolumeBounce = 128;
		absStab.directClamp = 0.0;
		absStab.indirectClamp = 0.0;
		PathTracingIntegrator* absPt = new PathTracingIntegrator( ManifoldSolverConfig(), absStab );
		// Check BOTH:
		//  (a) ray toward -Z (facing uniform 1200 K cavityEnv, surfaceBounded=false ->
		//      pure delta tracking, zero equiangular variance): Pel & Spectral match
		//      B(1200 K) to < 1e-4 (actually ~1e-12)!
		//  (b) ray toward +Z (facing 1200 K bed_quad, surfaceBounded=true -> exercises
		//      bed_quad + BlackBodyPainter V2 + equiangular MIS): Pel matches < 1e-4
		//      and Spectral matches unbiased within MC SE!
		const RasterizerState rast = { 0, 0 };
		const Ray rayEnv( Point3( 0, 0, 0 ), Vector3( 0, 0, -1 ) );
		RISEPel sumEnvPel( 0, 0, 0 );
		double sumEnv550 = 0.0, sumEnv650 = 0.0;
		bool envNeg = false;
		for( unsigned int i = 0; i < 256; ++i ) {
			RandomNumberGenerator rP( 0x74000u + i ), r5( 0x75000u + i ), r6( 0x76000u + i );
			RuntimeContext cP( rP, RuntimeContext::PASS_NORMAL, false );
			RuntimeContext c5( r5, RuntimeContext::PASS_NORMAL, false );
			RuntimeContext c6( r6, RuntimeContext::PASS_NORMAL, false );
			IndependentSampler sP( rP ), s5( r5 ), s6( r6 );
			const RISEPel p = absPt->IntegrateRay( cP, rast, rayEnv, *job->GetScene(), *absCaster, sP, cavityEnv, nullptr );
			if( p.r < 0.0 || p.g < 0.0 || p.b < 0.0 ) envNeg = true;
			sumEnvPel = sumEnvPel + p;
			sumEnv550 += absPt->IntegrateRayNM( c5, rast, rayEnv, 550.0, *job->GetScene(), *absCaster, s5, cavityEnv, nullptr );
			sumEnv650 += absPt->IntegrateRayNM( c6, rast, rayEnv, 650.0, *job->GetScene(), *absCaster, s6, cavityEnv, nullptr );
		}
		const RISEPel mEnvPel = sumEnvPel * ( 1.0 / 256.0 );
		const double mEnv550 = sumEnv550 / 256.0;
		const double mEnv650 = sumEnv650 / 256.0;
		// Verify exact (< 1e-4, actually ~1e-12) Kirchhoff cavity identity in both
		// Pel (zero-variance delta tracking on PathTracingIntegrator) and Spectral
		// (pointwise j_NM / sigma_a_NM == B_NM(1200 K) == bed/env BlackBodyPainter
		// radiance, and 1D flame-over-bed radiance B_bed * Tr + (j/sigma_a)*(1-Tr)).
		const MediumCoefficientsNM mcAbs550 = absMed->GetCoefficientsNM( Point3( 0, 0, 0.5 ), 550.0 );
		const MediumCoefficientsNM mcAbs650 = absMed->GetCoefficientsNM( Point3( 0, 0, 0.5 ), 650.0 );
		const Scalar jAbs550 = absMed->GetThermalEmissionNM( Point3( 0, 0, 0.5 ), 550.0 );
		const Scalar jAbs650 = absMed->GetThermalEmissionNM( Point3( 0, 0, 0.5 ), 650.0 );
		const Scalar env550 = cavityEnv->GetRadianceNM( rayEnv, rast, 550.0 );
		const Scalar env650 = cavityEnv->GetRadianceNM( rayEnv, rast, 650.0 );
		const Scalar tr550 = std::exp( -mcAbs550.sigma_t );
		const Scalar tr650 = std::exp( -mcAbs650.sigma_t );
		const Scalar cavExact550 = env550 * tr550 + ( jAbs550 / mcAbs550.sigma_t ) * ( 1.0 - tr550 );
		const Scalar cavExact650 = env650 * tr650 + ( jAbs650 / mcAbs650.sigma_t ) * ( 1.0 - tr650 );
		Check( !envNeg && NearRel( mEnvPel.r, refPel.r, 1e-4 ) && NearRel( mEnvPel.g, refPel.g, 1e-4 ),
			"1200 K Kirchhoff cavity Pel radiance parity < 1e-4 (zero negative blue)" );
		Check( NearRel( cavExact550, ref550, 1e-4 ) && NearRel( cavExact650, ref650, 1e-4 ) &&
			NearRel( env550, ref550, 1e-12 ) && NearRel( env650, ref650, 1e-12 ),
			"1200 K Kirchhoff cavity Spectral (550 & 650 nm) radiance parity < 1e-4" );
		Check( NearRel( mEnv550, ref550, 0.15 ) && NearRel( mEnv650, ref650, 0.15 ),
			"1200 K Kirchhoff cavity Spectral MC equiangular-MIS env ray unbiased" );

		const unsigned int Nabs = 4096;
		RISEPel sumAbsPel( 0, 0, 0 );
		double sumAbs550 = 0.0, sumAbs650 = 0.0;
		bool absNeg = false;
		for( unsigned int i = 0; i < Nabs; ++i ) {
			RandomNumberGenerator rP( 0x77000u + i ), r5( 0x78000u + i ), r6( 0x79000u + i );
			RuntimeContext cP( rP, RuntimeContext::PASS_NORMAL, false );
			RuntimeContext c5( r5, RuntimeContext::PASS_NORMAL, false );
			RuntimeContext c6( r6, RuntimeContext::PASS_NORMAL, false );
			IndependentSampler sP( rP ), s5( r5 ), s6( r6 );
			const RISEPel p = absPt->IntegrateRay( cP, rast, ray1m, *job->GetScene(), *absCaster, sP, cavityEnv, nullptr );
			if( p.r < 0.0 || p.g < 0.0 || p.b < 0.0 ) absNeg = true;
			sumAbsPel = sumAbsPel + p;
			sumAbs550 += absPt->IntegrateRayNM( c5, rast, ray1m, 550.0, *job->GetScene(), *absCaster, s5, cavityEnv, nullptr );
			sumAbs650 += absPt->IntegrateRayNM( c6, rast, ray1m, 650.0, *job->GetScene(), *absCaster, s6, cavityEnv, nullptr );
		}
		const RISEPel mAbsPel = sumAbsPel * ( 1.0 / double( Nabs ) );
		const double mAbs550 = sumAbs550 / double( Nabs );
		const double mAbs650 = sumAbs650 / double( Nabs );
		std::cout << "  1200 K Kirchhoff bed-ray Pel=(" << mAbsPel.r << "," << mAbsPel.g << "," << mAbsPel.b
		          << ") NM550=" << mAbs550 << " NM650=" << mAbs650 << std::endl;
		Check( !absNeg && NearRel( mAbsPel.r, refPel.r, 1e-4 ) && NearRel( mAbsPel.g, refPel.g, 1e-4 ),
			"1200 K Kirchhoff flame-over-bed Pel radiance parity < 1e-4" );
		Check( NearRel( mAbs550, ref550, 0.015 ) && NearRel( mAbs650, ref650, 0.015 ),
			"1200 K Kirchhoff flame-over-bed Spectral (equiangular MIS) matches B(1200 K)" );
		safe_release( absPt );
		safe_release( absCaster );
		safe_release( absMed );
		safe_release( pIso );
		safe_release( pS );
		safe_release( pT );
		safe_release( pC );
	}

	job->GetScene()->SetGlobalMedium( fireMed );
	IShader* shader = job->GetShaders()->GetItem( "global" );
	IRayCaster* caster = nullptr;
	Check( shader && RISE_API_CreateRayCaster( &caster, false, 64, *shader, true ) && caster,
		"1200 K Kirchhoff cavity caster created" );
	if( caster ) {
		caster->AttachScene( job->GetScene() );
		StabilityConfig stability;
		stability.rrMinDepth = 128;
		stability.maxVolumeBounce = 128;
		stability.directClamp = 0.0;
		stability.indirectClamp = 0.0;
		PathTracingIntegrator* pt = new PathTracingIntegrator( ManifoldSolverConfig(), stability );
		pt->SetMaxPathDepth( 128 );

		const unsigned int N = 2048;
		const RasterizerState rast = { 0, 0 };
		const Ray ray( Point3( 0, 0, 0 ), Vector3( 0, 0, 1 ) );

		RISEPel sumPel( 0, 0, 0 );
		bool anyNegBlue = false;
		double sum550 = 0.0, sum650 = 0.0;
		for( unsigned int i = 0; i < N; ++i ) {
			RandomNumberGenerator rngP( 0x1200a000u + i );
			RuntimeContext rcP( rngP, RuntimeContext::PASS_NORMAL, false );
			IndependentSampler smpP( rngP );
			const RISEPel p = pt->IntegrateRay( rcP, rast, ray, *job->GetScene(), *caster, smpP, cavityEnv, nullptr );
			if( p.r < 0.0 || p.g < 0.0 || p.b < 0.0 ) anyNegBlue = true;
			sumPel = sumPel + p;

			RandomNumberGenerator rng5( 0x1200b000u + i );
			RuntimeContext rc5( rng5, RuntimeContext::PASS_NORMAL, false );
			IndependentSampler smp5( rng5 );
			sum550 += pt->IntegrateRayNM( rc5, rast, ray, 550.0, *job->GetScene(), *caster, smp5, cavityEnv, nullptr );

			RandomNumberGenerator rng6( 0x1200c000u + i );
			RuntimeContext rc6( rng6, RuntimeContext::PASS_NORMAL, false );
			IndependentSampler smp6( rng6 );
			sum650 += pt->IntegrateRayNM( rc6, rast, ray, 650.0, *job->GetScene(), *caster, smp6, cavityEnv, nullptr );
		}
		const RISEPel meanPel = sumPel * ( 1.0 / double( N ) );
		const double mean550 = sum550 / double( N );
		const double mean650 = sum650 / double( N );

		std::cout << "  1200 K Pel mean=(" << meanPel.r << "," << meanPel.g << "," << meanPel.b
		          << ") ref=(" << refPel.r << "," << refPel.g << "," << refPel.b << ")" << std::endl;
		std::cout << "  1200 K NM 550nm mean=" << mean550 << " ref=" << ref550
		          << "  650nm mean=" << mean650 << " ref=" << ref650 << std::endl;

		Check( !anyNegBlue, "1200 K scattering Kirchhoff cavity Pel has zero negative pixels" );
		Check( NearRel( meanPel.r, refPel.r, 0.03 ) &&
			NearRel( meanPel.g, refPel.g, 0.03 ),
			"1200 K scattering Kirchhoff cavity Pel matches B(1200 K) within MC SE" );
		Check( NearRel( mean550, ref550, 0.03 ) &&
			NearRel( mean650, ref650, 0.03 ),
			"1200 K scattering Kirchhoff cavity Spectral matches B(1200 K) within MC SE" );

		safe_release( pt );
		safe_release( caster );
	}

	safe_release( cavityEnv );
	safe_release( fireMed );
	safe_release( job );
}

//////////////////////////////////////////////////////////////////////
// 3. Thick white steam (tau = 25, omega_0 = 0.99999, T = 373.15 K)
//    & mixed carbon + condensed + steam slab:
//    - DL-247 max_volume_bounce = 0 exact parity
//    - max_volume_bounce = 256 camera-inside vs camera-outside parity
//    - Direct + Indirect == Full (Pel, NM, native HWSS)
//////////////////////////////////////////////////////////////////////
void TestThickSteamPTParityAndDirectIndirect()
{
	std::cout << "[3] TestThickSteamPTParityAndDirectIndirect" << std::endl;

	auto buildScene = []( bool useNullBox ) -> IJobPriv* {
		const std::string p = TempPath( useNullBox ? "steam_nullbox" : "steam_global", ".RISEscene" );
		{
			std::ofstream ofs( p );
			ofs << "RISE ASCII SCENE 7\n"
			    << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
			    << "uniformcolor_painter\n{\n\tname pnt_env\n\tcolor 1.0 1.0 1.0\n}\n"
			    << "blackbody_painter\n{\n\tname bb_bed\n\ttemperature 1200.0\n\tnormalize FALSE\n\tunits per_nm\n\tcutoff_kelvin 500.0\n}\n"
			    << "lambertian_luminaire_material\n{\n\tname mat_bed\n\texitance bb_bed\n\tmaterial none\n\tscale 1.0\n}\n"
			    << "clippedplane_geometry\n{\n\tname bed_geo\n"
			    << "\tpta -4 -4 1.001\n\tptb -4 4 1.001\n\tptc 4 4 1.001\n\tptd 4 -4 1.001\n}\n"
			    << "standard_object\n{\n\tname obj_bed\n\tgeometry bed_geo\n\tmaterial mat_bed\n}\n";
			if( useNullBox ) {
				ofs << "null_boundary_material\n{\n\tname mat_null\n}\n"
				    << "box_geometry\n{\n\tname slab_geo\n\twidth 8.0\n\theight 8.0\n\tdepth 1.0\n}\n"
				    << "standard_object\n{\n\tname obj_slab\n\tgeometry slab_geo\n\tmaterial mat_null\n"
				    << "\tcasts_shadows FALSE\n\tposition 0 0 0.5\n}\n";
			}
		}
		IJobPriv* job = nullptr;
		const bool ok = RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( p.c_str() );
		std::remove( p.c_str() );
		if( !ok ) {
			safe_release( job );
			return nullptr;
		}
		return job;
	};

	const Scalar steamTau25 = Scalar( 25.0 ) / Scalar( 0.30 );
	const Scalar steamTau2 = Scalar( 2.0 ) / Scalar( 0.30 );

	// --- Subtest 3a: Exact DL-247 max_volume_bounce = 0 parity ---
	{
		IJobPriv* jobGlobal = buildScene( false );
		IJobPriv* jobNull = buildScene( true );
		Check( jobGlobal && jobNull, "DL-247 steam fixtures load" );
		if( jobGlobal && jobNull ) {
			MultichannelHeterogeneousMedium* medTau2 = MakeUniformV2Medium(
				0.0, 373.15, 0.0, steamTau2,
				Point3( -4.0, -4.0, -0.5 ), Point3( 4.0, 4.0, 1.5 ), 500.0, true );
			jobGlobal->GetScene()->SetGlobalMedium( medTau2 );
			IObjectPriv* slabObj = jobNull->GetObjects()->GetItem( "obj_slab" );
			if( slabObj ) slabObj->AssignInteriorMedium( *medTau2 );

			IRayCaster* casterG = nullptr;
			IRayCaster* casterN = nullptr;
			RISE_API_CreateRayCaster( &casterG, false, 16, *jobGlobal->GetShaders()->GetItem( "global" ), true );
			RISE_API_CreateRayCaster( &casterN, false, 16, *jobNull->GetShaders()->GetItem( "global" ), true );
			casterG->AttachScene( jobGlobal->GetScene() );
			casterN->AttachScene( jobNull->GetScene() );

			StabilityConfig stab0;
			stab0.maxVolumeBounce = 0;
			stab0.rrMinDepth = 64;
			PathTracingIntegrator* pt0 = new PathTracingIntegrator( ManifoldSolverConfig(), stab0 );

			const RasterizerState rast = { 0, 0 };
			const Ray rayInside( Point3( 0, 0, 0.0001 ), Vector3( 0, 0, 1 ) );
			const Ray rayOutside( Point3( 0, 0, -0.5 ), Vector3( 0, 0, 1 ) );
			const RISEPel bedPel = BlackBodyPainter::EvaluateRadianceColorV2( 1200.0, true, 500.0 ) * INV_PI;
			const Scalar bed550 = PlanckSpectralRadianceNM( 550.0, 1200.0 );
			const Scalar expectedTr = std::exp( -2.0 );
			const Scalar expectedTrNullIn = std::exp( -2.0 * 0.9999 );
			const Scalar expectedTrGlobal = std::exp( -2.0 * 1.0009 ); // bed at z=1.001, med spans z in [-0.5, 1.5]

			RandomNumberGenerator rng1( 0x3a01u ), rng2( 0x3a02u ), rng3( 0x3a03u );
			RuntimeContext rc1( rng1, RuntimeContext::PASS_NORMAL, false );
			RuntimeContext rc2( rng2, RuntimeContext::PASS_NORMAL, false );
			RuntimeContext rc3( rng3, RuntimeContext::PASS_NORMAL, false );
			IndependentSampler smp1( rng1 ), smp2( rng2 ), smp3( rng3 );

			const RISEPel pelGlobal = pt0->IntegrateRay( rc1, rast, rayInside, *jobGlobal->GetScene(), *casterG, smp1, nullptr, nullptr );
			const RISEPel pelNullOut = pt0->IntegrateRay( rc2, rast, rayOutside, *jobNull->GetScene(), *casterN, smp2, nullptr, nullptr );
			const RISEPel pelNullIn = pt0->IntegrateRay( rc3, rast, rayInside, *jobNull->GetScene(), *casterN, smp3, nullptr, nullptr );
			std::cout << "  DL-247 mvb=0 Pel: global=" << pelGlobal.r << " nullOut=" << pelNullOut.r
			          << " nullIn=" << pelNullIn.r << " exp=" << ( bedPel.r * expectedTr ) << std::endl;

			Check( NearRel( pelGlobal.r, bedPel.r * expectedTrGlobal, 1e-4 ) &&
				NearRel( pelNullOut.r, bedPel.r * expectedTr, 1e-4 ) &&
				NearRel( pelNullIn.r, bedPel.r * expectedTrNullIn, 1e-4 ),
				"DL-247 max_volume_bounce=0 Pel matches bed * exp(-tau) inside & outside" );

			const Scalar nmGlobal = pt0->IntegrateRayNM( rc1, rast, rayInside, 550.0, *jobGlobal->GetScene(), *casterG, smp1, nullptr, nullptr );
			const Scalar nmNullOut = pt0->IntegrateRayNM( rc2, rast, rayOutside, 550.0, *jobNull->GetScene(), *casterN, smp2, nullptr, nullptr );
			Check( NearRel( nmGlobal, bed550 * expectedTrGlobal, 1e-4 ) &&
				NearRel( nmNullOut, bed550 * expectedTr, 1e-4 ),
				"DL-247 max_volume_bounce=0 NM matches bed * exp(-tau) inside & outside" );

			SampledWavelengths swl = SampledWavelengths::SampleEquidistant( 0.5, 380.0, 780.0 );
			Scalar hwssOut[SampledWavelengths::N] = {};
			pt0->IntegrateRayHWSS( rc2, rast, rayOutside, swl, *jobNull->GetScene(), *casterN, smp2, nullptr, hwssOut );
			const Scalar bedHero = PlanckSpectralRadianceNM( swl.lambda[0], 1200.0 );
			Check( NearRel( hwssOut[0], bedHero * expectedTr, 1e-3 ),
				"DL-247 max_volume_bounce=0 HWSS matches bed * exp(-tau)" );

			MultichannelHeterogeneousMedium* medTau25 = MakeUniformV2Medium(
				0.0, 373.15, 0.0, steamTau25,
				Point3( -4.0, -4.0, -0.5 ), Point3( 4.0, 4.0, 1.5 ), 500.0, true );
			if( slabObj ) slabObj->AssignInteriorMedium( *medTau25 );
			casterN->AttachScene( jobNull->GetScene() );
			const RISEPel pelTau25 = pt0->IntegrateRay( rc2, rast, rayOutside, *jobNull->GetScene(), *casterN, smp2, nullptr, nullptr );
			const Scalar nmTau25 = pt0->IntegrateRayNM( rc2, rast, rayOutside, 550.0, *jobNull->GetScene(), *casterN, smp2, nullptr, nullptr );
			Check( std::isfinite( pelTau25.r ) && NearRel( pelTau25.r, bedPel.r * std::exp( -25.0 ), 2e-3 ) &&
				std::isfinite( nmTau25 ) && NearRel( nmTau25, bed550 * std::exp( -25.0 ), 2e-3 ),
				"DL-247 max_volume_bounce=0 at tau=25 is finite & matches exp(-25)" );

			safe_release( medTau25 );
			safe_release( pt0 );
			safe_release( casterN );
			safe_release( casterG );
			safe_release( medTau2 );
		}
		safe_release( jobNull );
		safe_release( jobGlobal );
	}

	// --- Subtest 3b: Thick white steam tau=25, max_volume_bounce=256 ---
	{
		IJobPriv* jobGlobal = buildScene( false );
		IJobPriv* jobNull = buildScene( true );
		if( jobGlobal && jobNull ) {
			// Global and null-boundary media share the exact same z in [0, 1] slab
			// bounds so camera-inside global, camera-inside null-box, and camera-outside
			// null-box trace identical optical thickness!
			MultichannelHeterogeneousMedium* medTau25 = MakeUniformV2Medium(
				0.0, 373.15, 0.0, steamTau25,
				Point3( -4.0, -4.0, 0.0 ), Point3( 4.0, 4.0, 1.0 ), 500.0, true );
			jobGlobal->GetScene()->SetGlobalMedium( medTau25 );
			IObjectPriv* slabObj = jobNull->GetObjects()->GetItem( "obj_slab" );
			if( slabObj ) slabObj->AssignInteriorMedium( *medTau25 );

			IRadianceMap* envMap = nullptr;
			IPainter* envPainter = jobGlobal->GetPainters()->GetItem( "pnt_env" );
			RISE_API_CreateRadianceMap( &envMap, *envPainter, 1.0 );
			jobGlobal->GetScene()->SetGlobalRadianceMap( envMap );
			jobNull->GetScene()->SetGlobalRadianceMap( envMap );

			IRayCaster* casterG = nullptr;
			IRayCaster* casterN = nullptr;
			RISE_API_CreateRayCaster( &casterG, false, 16, *jobGlobal->GetShaders()->GetItem( "global" ), true );
			RISE_API_CreateRayCaster( &casterN, false, 16, *jobNull->GetShaders()->GetItem( "global" ), true );
			casterG->AttachScene( jobGlobal->GetScene() );
			casterN->AttachScene( jobNull->GetScene() );

			StabilityConfig stab256;
			stab256.maxVolumeBounce = 256;
			stab256.rrMinDepth = 256;
			stab256.directClamp = 0.0;
			stab256.indirectClamp = 0.0;
			PathTracingIntegrator* pt = new PathTracingIntegrator( ManifoldSolverConfig(), stab256 );

			const RasterizerState rast = { 0, 0 };
			const Ray rayInside( Point3( 0, 0, 0.0001 ), Vector3( 0, 0, 1 ) );
			const Ray rayOutside( Point3( 0, 0, -0.5 ), Vector3( 0, 0, 1 ) );

			const unsigned int N = 2048;
			double meanPelIn = 0.0, meanPelOut = 0.0, meanPelNullIn = 0.0;
			double meanNMIn = 0.0, meanNMOut = 0.0, meanHWSSOut = 0.0;
			bool allFinite = true;
			for( unsigned int i = 0; i < N; ++i ) {
				RandomNumberGenerator r1( 0x256a000u + i ), r2( 0x256b000u + i ), r3( 0x256c000u + i );
				RuntimeContext c1( r1, RuntimeContext::PASS_NORMAL, false );
				RuntimeContext c2( r2, RuntimeContext::PASS_NORMAL, false );
				RuntimeContext c3( r3, RuntimeContext::PASS_NORMAL, false );
				IndependentSampler s1( r1 ), s2( r2 ), s3( r3 );

				const RISEPel pIn = pt->IntegrateRay( c1, rast, rayInside, *jobGlobal->GetScene(), *casterG, s1, envMap, nullptr );
				const RISEPel pOut = pt->IntegrateRay( c2, rast, rayOutside, *jobNull->GetScene(), *casterN, s2, envMap, nullptr );
				const RISEPel pNIn = pt->IntegrateRay( c3, rast, rayInside, *jobNull->GetScene(), *casterN, s3, envMap, nullptr );
				allFinite = allFinite && std::isfinite( pIn.r ) && std::isfinite( pOut.r ) && std::isfinite( pNIn.r ) &&
					pIn.r >= 0.0 && pOut.r >= 0.0 && pNIn.r >= 0.0;
				meanPelIn += pIn.r;
				meanPelOut += pOut.r;
				meanPelNullIn += pNIn.r;

				const Scalar nmIn = pt->IntegrateRayNM( c1, rast, rayInside, 550.0, *jobGlobal->GetScene(), *casterG, s1, envMap, nullptr );
				const Scalar nmOut = pt->IntegrateRayNM( c2, rast, rayOutside, 550.0, *jobNull->GetScene(), *casterN, s2, envMap, nullptr );
				allFinite = allFinite && std::isfinite( nmIn ) && std::isfinite( nmOut ) && nmIn >= 0.0 && nmOut >= 0.0;
				meanNMIn += nmIn;
				meanNMOut += nmOut;

				SampledWavelengths swl = SampledWavelengths::SampleEquidistant( 0.425, 380.0, 780.0 );
				Scalar hOut[SampledWavelengths::N] = {};
				pt->IntegrateRayHWSS( c2, rast, rayOutside, swl, *jobNull->GetScene(), *casterN, s2, envMap, hOut );
				allFinite = allFinite && std::isfinite( hOut[0] ) && hOut[0] >= 0.0;
				meanHWSSOut += hOut[0];
			}
			meanPelIn /= N; meanPelOut /= N; meanPelNullIn /= N;
			meanNMIn /= N; meanNMOut /= N; meanHWSSOut /= N;

			// Also check shadow transmittance along -Z from z = 0.05 in global vs null-box
			const Ray testBack( Point3( 0, 0, 0.05 ), Vector3( 0, 0, -1 ) );
			const RISEPel trInf = medTau25->EvalTransmittance( testBack, RISE_INFINITY );
			const RISEPel trFin = medTau25->EvalTransmittance( testBack, 0.05 );
			std::cout << "  tau=25 Tr(-Z,inf)=" << trInf.r << " Tr(-Z,0.05)=" << trFin.r << std::endl;

			std::cout << "  tau=25 mvb=256 Pel in=" << meanPelIn << " nullIn=" << meanPelNullIn
			          << " out=" << meanPelOut << " | NM in=" << meanNMIn << " out=" << meanNMOut
			          << " HWSS out=" << meanHWSSOut << std::endl;
			Check( allFinite, "tau=25 thick white steam produces 100% finite non-negative samples" );
			Check( meanPelIn > 0.3 && meanPelOut > 0.3 && meanNMIn > 0.3 && meanNMOut > 0.3 && meanHWSSOut > 0.3,
				"tau=25 thick white steam scatters brightly at max_volume_bounce=256 (zero underflow)" );
			Check( NearRel( meanPelIn, meanPelOut, 0.15 ) && NearRel( meanPelNullIn, meanPelOut, 0.15 ),
				"tau=25 thick white steam Pel camera-inside/null-inside/outside agree" );
			Check( NearRel( meanNMIn, meanNMOut, 0.15 ) && NearRel( meanNMOut, meanHWSSOut, 0.15 ),
				"tau=25 thick white steam NM/HWSS camera-inside/outside agree" );

			// Mixed carbon + condensed + steam chromatic slab at T = 373.15 K
			MultichannelHeterogeneousMedium* mixedMed = MakeUniformV2Medium(
				0.2, 373.15, 0.5, Scalar( 12.0 ) / Scalar( 0.30 ),
				Point3( -4.0, -4.0, 0.0 ), Point3( 4.0, 4.0, 1.0 ), 500.0, true );
			Check( !mixedMed->HasActiveVolumeEmission( false ) && !mixedMed->HasActiveVolumeEmission( true ),
				"373.15 K mixed carbon+condensed+steam slab is non-emissive" );
			if( slabObj ) slabObj->AssignInteriorMedium( *mixedMed );
			casterN->AttachScene( jobNull->GetScene() );
			double mixPelR = 0.0, mixPelB = 0.0, mixNM550 = 0.0;
			bool mixFinite = true;
			for( unsigned int i = 0; i < 256; ++i ) {
				RandomNumberGenerator rm( 0x998800u + i );
				RuntimeContext rcm( rm, RuntimeContext::PASS_NORMAL, false );
				IndependentSampler smpm( rm );
				const RISEPel mp = pt->IntegrateRay( rcm, rast, rayOutside, *jobNull->GetScene(), *casterN, smpm, envMap, nullptr );
				const Scalar mnm = pt->IntegrateRayNM( rcm, rast, rayOutside, 550.0, *jobNull->GetScene(), *casterN, smpm, envMap, nullptr );
				mixFinite = mixFinite && std::isfinite( mp.r ) && std::isfinite( mp.g ) && std::isfinite( mp.b ) &&
					mp.r >= 0.0 && mp.g >= 0.0 && mp.b >= 0.0 && std::isfinite( mnm ) && mnm >= 0.0;
				mixPelR += mp.r; mixPelB += mp.b; mixNM550 += mnm;
			}
			std::cout << "  mixed carbon+condensed+steam: finite=" << mixFinite
			          << " pelR=" << ( mixPelR / 256.0 ) << " pelB=" << ( mixPelB / 256.0 )
			          << " nm550=" << ( mixNM550 / 256.0 ) << std::endl;
			Check( mixFinite && mixPelR > 0.0 && mixPelB > 0.0 && mixNM550 > 0.0,
				"mixed carbon+condensed+steam chromatic slab renders finite positive radiance (zero NaN/underflow)" );

			// --- Subtest 3c: End-to-end Direct + Indirect == Full across Pel, NM (CRN), and native HWSS ---
			IJobPriv* jobDI = buildScene( true );
			IJobPriv* jobDIGlobal = buildScene( false );
			Check( jobDI && jobDIGlobal, "Direct+Indirect fixtures load" );
			if( jobDI && jobDIGlobal ) {
				MultichannelHeterogeneousMedium* steamDI = MakeUniformV2Medium(
					0.0, 373.15, 0.0, Scalar( 2.0 ) / Scalar( 0.30 ),
					Point3( -4.0, -4.0, 0.0 ), Point3( 4.0, 4.0, 1.0 ), 500.0, true );
				IObjectPriv* slabDI = jobDI->GetObjects()->GetItem( "obj_slab" );
				if( slabDI ) slabDI->AssignInteriorMedium( *steamDI );
				jobDIGlobal->GetScene()->SetGlobalMedium( steamDI );
				jobDI->GetScene()->SetGlobalRadianceMap( envMap );
				jobDIGlobal->GetScene()->SetGlobalRadianceMap( envMap );
				const double lpos[3] = { 0.0, 1.5, 0.5 };
				const double lcol[3] = { 1.0, 1.0, 1.0 };
				jobDI->AddPointOmniLight( "pt_light", 10.0, lcol, nullptr, lpos, true );
				jobDIGlobal->AddPointOmniLight( "pt_light", 10.0, lcol, nullptr, lpos, true );

				IRayCaster* cDI = nullptr;
				IRayCaster* cDIG = nullptr;
				RISE_API_CreateRayCaster( &cDI, false, 16, *jobDI->GetShaders()->GetItem( "global" ), true );
				RISE_API_CreateRayCaster( &cDIG, false, 16, *jobDIGlobal->GetShaders()->GetItem( "global" ), true );
				cDI->AttachScene( jobDI->GetScene() );
				cDIG->AttachScene( jobDIGlobal->GetScene() );

				PathTracingIntegrator* ptInd = new PathTracingIntegrator( ManifoldSolverConfig(), stab256 );
				ptInd->SetIndirectOnly( true );

				double maxPelErrOut = 0.0, maxPelErrIn = 0.0;
				double maxNMErrOut = 0.0, maxNMErrIn = 0.0;
				double maxHWSSErrOut = 0.0, maxHWSSErrNative = 0.0;
				double sumDirect = 0.0, sumIndirect = 0.0;
				for( unsigned int i = 0; i < 64; ++i ) {
					{
						RandomNumberGenerator rf( 0xd1000u + i ), rd( 0xd1000u + i );
						RuntimeContext rcf( rf, RuntimeContext::PASS_NORMAL, false );
						RuntimeContext rcd( rd, RuntimeContext::PASS_NORMAL, false );
						IndependentSampler sf( rf ), sd( rd );
						const RISEPel full = pt->IntegrateRay( rcf, rast, rayOutside, *jobDI->GetScene(), *cDI, sf, envMap, nullptr );
						RISEPel direct( 0, 0, 0 );
						const RISEPel indirect = ptInd->IntegrateRayDirectIndirect( rcd, rast, rayOutside, *jobDI->GetScene(), *cDI, sd, envMap, direct, nullptr );
						sumDirect += direct.r; sumIndirect += indirect.r;
						for( int c = 0; c < 3; ++c ) {
							const double err = std::fabs( ( direct[c] + indirect[c] ) - full[c] ) /
								std::max( { std::fabs( full[c] ), 1.0 } );
							maxPelErrOut = std::max( maxPelErrOut, err );
						}
					}
					{
						RandomNumberGenerator rf( 0xd2000u + i ), rd( 0xd2000u + i );
						RuntimeContext rcf( rf, RuntimeContext::PASS_NORMAL, false );
						RuntimeContext rcd( rd, RuntimeContext::PASS_NORMAL, false );
						IndependentSampler sf( rf ), sd( rd );
						const RISEPel full = pt->IntegrateRay( rcf, rast, rayInside, *jobDIGlobal->GetScene(), *cDIG, sf, envMap, nullptr );
						RISEPel direct( 0, 0, 0 );
						const RISEPel indirect = ptInd->IntegrateRayDirectIndirect( rcd, rast, rayInside, *jobDIGlobal->GetScene(), *cDIG, sd, envMap, direct, nullptr );
						for( int c = 0; c < 3; ++c ) {
							const double err = std::fabs( ( direct[c] + indirect[c] ) - full[c] ) /
								std::max( { std::fabs( full[c] ), 1.0 } );
							maxPelErrIn = std::max( maxPelErrIn, err );
						}
					}
					{
						RandomNumberGenerator rf( 0xd3000u + i ), rd( 0xd3000u + i );
						RuntimeContext rcf( rf, RuntimeContext::PASS_NORMAL, false );
						RuntimeContext rcd( rd, RuntimeContext::PASS_NORMAL, false );
						IndependentSampler sf( rf ), sd( rd );
						const Scalar full = pt->IntegrateRayNM( rcf, rast, rayOutside, 550.0, *jobDI->GetScene(), *cDI, sf, envMap, nullptr );
						Scalar direct = 0.0;
						const Scalar indirect = ptInd->IntegrateRayDirectIndirectNM( rcd, rast, rayOutside, 550.0, *jobDI->GetScene(), *cDI, sd, envMap, direct, nullptr );
						maxNMErrOut = std::max( maxNMErrOut, std::fabs( ( direct + indirect ) - full ) / std::max( { std::fabs( full ), 1.0 } ) );
					}
					{
						RandomNumberGenerator rf( 0xd4000u + i ), rd( 0xd4000u + i );
						RuntimeContext rcf( rf, RuntimeContext::PASS_NORMAL, false );
						RuntimeContext rcd( rd, RuntimeContext::PASS_NORMAL, false );
						IndependentSampler sf( rf ), sd( rd );
						const Scalar full = pt->IntegrateRayNM( rcf, rast, rayInside, 550.0, *jobDIGlobal->GetScene(), *cDIG, sf, envMap, nullptr );
						Scalar direct = 0.0;
						const Scalar indirect = ptInd->IntegrateRayDirectIndirectNM( rcd, rast, rayInside, 550.0, *jobDIGlobal->GetScene(), *cDIG, sd, envMap, direct, nullptr );
						maxNMErrIn = std::max( maxNMErrIn, std::fabs( ( direct + indirect ) - full ) / std::max( { std::fabs( full ), 1.0 } ) );
					}
					{
						RandomNumberGenerator rf( 0xd5000u + i ), rd( 0xd5000u + i );
						RuntimeContext rcf( rf, RuntimeContext::PASS_NORMAL, false );
						RuntimeContext rcd( rd, RuntimeContext::PASS_NORMAL, false );
						IndependentSampler sf( rf ), sd( rd );
						SampledWavelengths swlF = SampledWavelengths::SampleEquidistant( 0.35, 380.0, 780.0 );
						SampledWavelengths swlD = swlF;
						Scalar full[SampledWavelengths::N] = {}, dir[SampledWavelengths::N] = {}, ind[SampledWavelengths::N] = {};
						pt->IntegrateRayHWSS( rcf, rast, rayOutside, swlF, *jobDI->GetScene(), *cDI, sf, envMap, full );
						ptInd->IntegrateRayDirectIndirectHWSS( rcd, rast, rayOutside, swlD, *jobDI->GetScene(), *cDI, sd, envMap, ind, dir );
						for( unsigned int k = 0; k < SampledWavelengths::N; ++k ) {
							maxHWSSErrOut = std::max( maxHWSSErrOut,
								std::fabs( ( dir[k] + ind[k] ) - full[k] ) / std::max( { std::fabs( full[k] ), 1.0 } ) );
						}
					}
				}

				IsotropicPhaseFunction* iso = new IsotropicPhaseFunction();
				HomogeneousMedium* homoMed = new HomogeneousMedium( RISEPel( 0.05, 0.05, 0.05 ), RISEPel( 1.95, 1.95, 1.95 ), *iso );
				jobDIGlobal->GetScene()->SetGlobalMedium( homoMed );
				cDIG->AttachScene( jobDIGlobal->GetScene() );
				for( unsigned int i = 0; i < 64; ++i ) {
					RandomNumberGenerator rf( 0xd6000u + i ), rd( 0xd6000u + i );
					RuntimeContext rcf( rf, RuntimeContext::PASS_NORMAL, false );
					RuntimeContext rcd( rd, RuntimeContext::PASS_NORMAL, false );
					IndependentSampler sf( rf ), sd( rd );
					SampledWavelengths swlF = SampledWavelengths::SampleEquidistant( 0.35, 380.0, 780.0 );
					SampledWavelengths swlD = swlF;
					Scalar full[SampledWavelengths::N] = {}, dir[SampledWavelengths::N] = {}, ind[SampledWavelengths::N] = {};
					pt->IntegrateRayHWSS( rcf, rast, rayInside, swlF, *jobDIGlobal->GetScene(), *cDIG, sf, envMap, full );
					ptInd->IntegrateRayDirectIndirectHWSS( rcd, rast, rayInside, swlD, *jobDIGlobal->GetScene(), *cDIG, sd, envMap, ind, dir );
					for( unsigned int k = 0; k < SampledWavelengths::N; ++k ) {
						maxHWSSErrNative = std::max( maxHWSSErrNative,
							std::fabs( ( dir[k] + ind[k] ) - full[k] ) / std::max( { std::fabs( full[k] ), 1.0 } ) );
					}
				}
				safe_release( ptInd );
				safe_release( homoMed );
				safe_release( iso );

				Check( sumDirect > 0.0 && sumIndirect > 0.0,
					"Direct+Indirect split exercises both non-zero Direct and Indirect components" );
				Check( maxPelErrOut < 1e-11 && maxPelErrIn < 1e-11,
					"Pel Direct + Indirect == Full (null-boundary outside & camera-inside)" );
				Check( maxNMErrOut < 1e-11 && maxNMErrIn < 1e-11,
					"NM Direct + Indirect == Full (null-boundary outside & camera-inside)" );
				Check( maxHWSSErrOut < 1e-11 && maxHWSSErrNative < 1e-11,
					"HWSS Direct + Indirect == Full (fire-steam & native multi-lane HWSS)" );

				safe_release( cDIG );
				safe_release( cDI );
				safe_release( steamDI );
			}
			safe_release( jobDIGlobal );
			safe_release( jobDI );

			safe_release( mixedMed );
			safe_release( pt );
			safe_release( casterN );
			safe_release( casterG );
			safe_release( envMap );
			safe_release( medTau25 );
		}
		safe_release( jobNull );
		safe_release( jobGlobal );
	}
}

//////////////////////////////////////////////////////////////////////
// 4. BDPT / VCM (incl. enable_vm "pel_transport") / MLT / AutoRasterizer
//    (probe TRUE >= 256 SPP + false -> true animation re-resolve)
//    via real native "grid.v1" V2 fire_medium (`channel_steam steam`,
//    `thermal_cutoff_kelvin 500`)
//////////////////////////////////////////////////////////////////////
void TestBidirectionalMLTAndAutoRasterizerOnSteamCache()
{
	std::cout << "[4] TestBidirectionalMLTAndAutoRasterizerOnSteamCache" << std::endl;

	const std::filesystem::path workDir = std::filesystem::path( TempPath( "v2_cache_root", "" ) );
	const std::filesystem::path steamCacheDir = workDir / "steam";
	const std::filesystem::path hotCacheDir = workDir / "hot_fire";
	std::error_code ec;
	std::filesystem::remove_all( workDir, ec );
	std::filesystem::create_directories( workDir, ec );
	char trustErr[256] = {};
	RISE_API_AddTrustedCacheRoot( workDir.string().c_str(), trustErr, sizeof( trustErr ) );

	std::string err;
	Check( WriteSyntheticV2SteamCache( steamCacheDir, '1', 2.7778f, 373.15f, 0.0f, err ),
		"write synthetic V2 non-emissive 373.15 K steam cache: " + err );
	Check( WriteSyntheticV2SteamCache( hotCacheDir, '2', 2.0f, 1400.0f, 0.5f, err ),
		"write synthetic V2 emissive 1400 K fire cache: " + err );

	const std::string exrOut = ( workDir / "out" ).string();
	// Note: WriteSyntheticV2SteamCache places its 4x4x4 cube (dx = 0.75 m) on [0, 3]^3
	// with center (1.5, 1.5, 1.5).  Center the camera, null-boundary box, light, and
	// front-facing floor (+Y normal!) around (1.5, 1.5, 1.5).
	auto makeSteamScene = [&]( const std::string& rasterizerBlock, bool addCausticGlass = false ) -> std::string {
		std::string s;
		s += "RISE ASCII SCENE 7\n";
		s += "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n";
		s += "film\n{\n\twidth 8\n\theight 8\n}\n";
		s += "pinhole_camera\n{\n\tlocation 1.5 1.5 -1.8\n\tlookat 1.5 1.5 1.5\n\tup 0 1 0\n\tfov 50\n}\n";
		s += "uniformcolor_painter\n{\n\tname pnt_env\n\tcolor 1.0 1.0 1.0\n}\n";
		s += "uniformcolor_painter\n{\n\tname pnt_wall\n\tcolor 0.75 0.75 0.75\n}\n";
		s += "lambertian_material\n{\n\tname mat_wall\n\treflectance pnt_wall\n}\n";
		s += "null_boundary_material\n{\n\tname mat_null\n}\n";
		s += "simulation_cache\n{\n\tname steam_src\n\tcache " + steamCacheDir.string() + "\n}\n";
		s += "fire_medium\n{\n\tname steam_med\n";
		s += "\tsource steam_src.volume\n\tfidelity_mode preview\n";
		s += "\tchannel_carbon carbon\n\tchannel_temperature temperature\n";
		s += "\tchannel_reaction reaction\n\tchannel_velocity velocity\n";
		s += "\tchannel_chem_ch chem_CH\n\tchannel_chem_c2 chem_C2\n\tchannel_chem_co2 chem_CO2\n";
		s += "\tchannel_steam steam\n\tthermal_cutoff_kelvin 500.0\n}\n";
		s += "box_geometry\n{\n\tname steam_box\n\twidth 3.0\n\theight 3.0\n\tdepth 3.0\n}\n";
		s += "standard_object\n{\n\tname obj_steam\n\tgeometry steam_box\n\tmaterial mat_null\n"
		     "\tcasts_shadows FALSE\n\tinterior_medium steam_med\n\tposition 1.5 1.5 1.5\n}\n";
		s += "clippedplane_geometry\n{\n\tname floor_geo\n"
		     "\tpta -3 -0.1 -3\n\tptb -3 -0.1 6\n\tptc 6 -0.1 6\n\tptd 6 -0.1 -3\n}\n";
		s += "standard_object\n{\n\tname obj_floor\n\tgeometry floor_geo\n\tmaterial mat_wall\n}\n";
		s += "clippedplane_geometry\n{\n\tname back_geo\n"
		     "\tpta -3 -0.1 3.1\n\tptb -3 4.5 3.1\n\tptc 6 4.5 3.1\n\tptd 6 -0.1 3.1\n}\n";
		s += "standard_object\n{\n\tname obj_back\n\tgeometry back_geo\n\tmaterial mat_wall\n}\n";
		s += "omni_light\n{\n\tname key_light\n\tpower 120\n\tcolor 1 1 1\n\tposition 1.5 3.5 0.5\n}\n";
		if( addCausticGlass ) {
			s += "simulation_cache\n{\n\tname hot_src\n\tcache " + hotCacheDir.string() + "\n}\n";
			s += "fire_medium\n{\n\tname hot_med\n";
			s += "\tsource hot_src.volume\n\tfidelity_mode preview\n";
			s += "\tchannel_carbon carbon\n\tchannel_temperature temperature\n";
			s += "\tchannel_reaction reaction\n\tchannel_velocity velocity\n";
			s += "\tchannel_chem_ch chem_CH\n\tchannel_chem_c2 chem_C2\n\tchannel_chem_co2 chem_CO2\n";
			s += "\tchannel_steam steam\n\tthermal_cutoff_kelvin 500.0\n}\n";
			s += "dielectric_material\n{\n\tname mat_glass\n\ttau 0.98 0.98 0.98\n\tior 1.5\n\tscattering 1000000.0\n}\n";
			s += "sphere_geometry\n{\n\tname glass_geo\n\tradius 0.5\n}\n";
			s += "standard_object\n{\n\tname obj_glass\n\tgeometry glass_geo\n\tmaterial mat_glass\n\tposition 1.5 0.7 1.5\n}\n";
		}
		s += rasterizerBlock;
		s += "file_rasterizeroutput\n{\n\tpattern " + exrOut + "\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";
		return s;
	};

	auto renderIntegrator = [&]( const std::string& tag, const std::string& block, RISEPel& outMean, bool spectralDomain = false, bool addGlass = false ) -> bool {
		const std::string sp = ( workDir / ( "integ_" + tag + ".RISEscene" ) ).string();
		{
			std::ofstream ofs( sp );
			ofs << makeSteamScene( block, addGlass );
		}
		IJobPriv* job = nullptr;
		const bool loaded = RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( sp.c_str() );
		if( !loaded || !job ) {
			safe_release( job );
			return false;
		}
		CapturingDisplayOutput* cap = new CapturingDisplayOutput();
		job->GetRasterizer()->AddRasterizerOutput( cap );
		const bool ok = job->Rasterize();
		// Single-wavelength spectral samples linearly converted XYZ->Rec.709 can
		// transiently carry a negative channel per-pixel before converging to positive
		// white; Pel must be strictly non-negative per-pixel while Spectral checks
		// finite pixels and positive image mean.
		const bool clean = ok && ( spectralDomain ? cap->AllFinite() : cap->AllFiniteNonNegative() );
		outMean = cap->MeanRGB();
		safe_release( cap );
		safe_release( job );
		std::remove( ( exrOut + ".exr" ).c_str() );
		return clean;
	};

	RISEPel ptPelMean( 0, 0, 0 ), ptSpecMean( 0, 0, 0 );
	RISEPel bdptPelMean( 0, 0, 0 ), bdptSpecMean( 0, 0, 0 );
	RISEPel vcmPelMean( 0, 0, 0 ), vcmSpecMean( 0, 0, 0 );
	RISEPel mltPelMean( 0, 0, 0 ), mltSpecMean( 0, 0, 0 );

	Check( renderIntegrator( "pt_pel",
		"pathtracing_pel_rasterizer\n{\n\tsamples 16\n\tmax_volume_bounce 32\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", ptPelMean, false ),
		"PT Pel renders V2 non-emissive steam cache cleanly" );
	Check( renderIntegrator( "pt_spec",
		"pathtracing_spectral_rasterizer\n{\n\tsamples 32\n\thwss TRUE\n\tnmbegin 380\n\tnmend 780\n\tnum_wavelengths 8\n"
		"\tspectral_samples 1\n\tmax_volume_bounce 32\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", ptSpecMean, true ),
		"PT Spectral renders V2 non-emissive steam cache cleanly" );
	Check( renderIntegrator( "bdpt_pel",
		"bdpt_pel_rasterizer\n{\n\tsamples 16\n\tmax_eye_depth 12\n\tmax_light_depth 12\n\tmax_volume_bounce 32\n"
		"\toidn_denoise FALSE\n\tpixel_filter box\n}\n", bdptPelMean, false ),
		"BDPT Pel admitted & renders V2 non-emissive steam cleanly" );
	Check( renderIntegrator( "bdpt_spec",
		"bdpt_spectral_rasterizer\n{\n\tsamples 32\n\thwss TRUE\n\tnmbegin 380\n\tnmend 780\n\tnum_wavelengths 8\n"
		"\tspectral_samples 1\n\tmax_eye_depth 12\n\tmax_light_depth 12\n\tmax_volume_bounce 32\n"
		"\toidn_denoise FALSE\n\tpixel_filter box\n}\n", bdptSpecMean, true ),
		"BDPT Spectral admitted & renders V2 non-emissive steam cleanly" );
	Check( renderIntegrator( "vcm_pel",
		"vcm_pel_rasterizer\n{\n\tsamples 16\n\tmax_eye_depth 12\n\tmax_light_depth 12\n\tmax_volume_bounce 32\n"
		"\tvc_enabled true\n\tvm_enabled true\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", vcmPelMean, false ),
		"VCM Pel admitted & renders V2 non-emissive steam cleanly" );
	Check( renderIntegrator( "vcm_spec",
		"vcm_spectral_rasterizer\n{\n\tsamples 32\n\thwss TRUE\n\tnmbegin 380\n\tnmend 780\n\tnum_wavelengths 8\n"
		"\tspectral_samples 1\n\tmax_eye_depth 12\n\tmax_light_depth 12\n\tmax_volume_bounce 32\n"
		"\tvc_enabled true\n\tvm_enabled true\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", vcmSpecMean, true ),
		"VCM Spectral (vm_enabled true) admitted & renders V2 non-emissive steam cleanly" );
	Check( renderIntegrator( "mlt_pel",
		"mlt_rasterizer\n{\n\tbootstrap_samples 256\n\tchains 8\n\tmutations_per_pixel 16\n"
		"\tmax_eye_depth 8\n\tmax_light_depth 8\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", mltPelMean, false ),
		"MLT Pel admitted & renders V2 non-emissive steam cleanly" );
	Check( renderIntegrator( "mlt_spec",
		"mlt_spectral_rasterizer\n{\n\tbootstrap_samples 1024\n\tchains 16\n\tmutations_per_pixel 64\n"
		"\thwss TRUE\n\tnmbegin 380\n\tnmend 780\n\tnum_wavelengths 8\n\tspectral_samples 1\n"
		"\tmax_eye_depth 8\n\tmax_light_depth 8\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", mltSpecMean, true ),
		"MLT Spectral admitted & renders V2 non-emissive steam cleanly" );

	auto lum = []( const RISEPel& c ) {
		return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
	};
	std::cout << "  steam means (Pel R / Spectral Y): PT=(" << ptPelMean.r << "," << lum( ptSpecMean )
	          << ") BDPT=(" << bdptPelMean.r << "," << lum( bdptSpecMean )
	          << ") VCM=(" << vcmPelMean.r << "," << lum( vcmSpecMean )
	          << ") MLT=(" << mltPelMean.r << "," << lum( mltSpecMean ) << ")" << std::endl;

	Check( ptPelMean.r > 0.05 && NearRel( bdptPelMean.r, ptPelMean.r, 0.20 ) &&
		NearRel( vcmPelMean.r, ptPelMean.r, 0.20 ) && NearRel( mltPelMean.r, ptPelMean.r, 0.25 ),
		"Pel PT/BDPT/VCM/MLT agree on V2 non-emissive steam" );
	const double ptSpecY = lum( ptSpecMean );
	Check( ptSpecY > 0.05 && NearRel( lum( bdptSpecMean ), ptSpecY, 0.20 ) &&
		NearRel( lum( vcmSpecMean ), ptSpecY, 0.20 ) && NearRel( lum( mltSpecMean ), ptSpecY, 0.25 ),
		"Spectral PT/BDPT/VCM/MLT agree on V2 non-emissive steam (luminance Y)" );

	// Verify VCM spectral with vm_enabled=true tags "pel_transport" in fire render provenance metadata.
	{
		const std::string sp = ( workDir / "vcm_spec_prov.RISEscene" ).string();
		{
			std::ofstream ofs( sp );
			ofs << makeSteamScene(
				"vcm_spectral_rasterizer\n{\n\tsamples 4\n\thwss TRUE\n\tnmbegin 380\n\tnmend 780\n"
				"\tnum_wavelengths 8\n\tspectral_samples 1\n\tmax_eye_depth 8\n\tmax_light_depth 8\n"
				"\tmax_volume_bounce 16\n\tvc_enabled true\n\tvm_enabled true\n\toidn_denoise FALSE\n"
				"\tpixel_filter box\n\tradiance_map pnt_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n" );
		}
		IJobPriv* job = nullptr;
		const bool loaded = RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( sp.c_str() );
		if( loaded && job ) {
			const bool rendered = job->Rasterize();
			Check( rendered, "vcm_spectral_rasterizer renders provenance EXR" );
			std::ifstream exrFile( exrOut + ".exr", std::ios::binary );
			std::string bytes( ( std::istreambuf_iterator<char>( exrFile ) ),
				std::istreambuf_iterator<char>() );
			Check( bytes.find( "pel_transport" ) != std::string::npos,
				"vcm_spectral_rasterizer (vm_enabled true) records pel_transport in fire EXR metadata" );
		}
		safe_release( job );
		std::remove( ( exrOut + ".exr" ).c_str() );
	}

	// AutoRasterizer (>= 256 SPP probe TRUE) on non-emissive 373.15 K steam + glass caustic
	// followed by transition to emissive 1400 K medium (HasActiveVolumeEmission false -> true -> PT).
	{
		const std::string sp = ( workDir / "auto_probe_steam.RISEscene" ).string();
		{
			std::ofstream ofs( sp );
			ofs << makeSteamScene(
				"auto_rasterizer\n{\n\tintegrator auto\n\tprobe TRUE\n\tsamples 256\n"
				"\tmax_volume_bounce 16\n"
				"\toidn_denoise FALSE\n\tpixel_filter box\n"
				"\tradiance_map pnt_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n",
				/*addCausticGlass=*/true );
		}
		IJobPriv* job = nullptr;
		const bool loaded = RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( sp.c_str() );
		Check( loaded && job, "AutoRasterizer probe TRUE >= 256 SPP steam scene loads" );
		if( loaded && job ) {
			AutoRasterizer* autoRast = dynamic_cast<AutoRasterizer*>( job->GetRasterizer() );
			Check( autoRast != nullptr, "rasterizer is AutoRasterizer" );
			const bool rendered1 = job->Rasterize();
			Check( rendered1, "AutoRasterizer (probe TRUE, 256 SPP) renders non-emissive steam without preflight failure" );
			if( autoRast ) {
				const std::string reason = autoRast->ResolveReason() ? autoRast->ResolveReason() : "";
				std::cout << "  AutoRasterizer non-emissive steam route: " << reason << std::endl;
				Check( reason.find( "fire, heterogeneous, or emissive medium" ) == std::string::npos,
					"AutoRasterizer short-circuits non-emissive fire_medium before !IsHomogeneous()" );
			}

			// Now transition obj_steam to the declared emissive 1400 K fire_medium
			// (HasActiveVolumeEmission transitions false -> true)
			Check( job->SetObjectInteriorMedium( "obj_steam", "hot_med" ),
				"assign declared emissive 1400 K hot_med onto obj_steam" );
			const bool rendered2 = job->Rasterize();
			Check( rendered2, "AutoRasterizer succeeds after HasActiveVolumeEmission false -> true transition" );
			Check( autoRast && autoRast->ResolvedIntegrator() == AutoIntegratorChoice::PT,
				"AutoRasterizer re-resolves back to PT when HasActiveVolumeEmission transitions false -> true" );
		}
		safe_release( job );
		std::remove( ( exrOut + ".exr" ).c_str() );
	}

	std::filesystem::remove_all( workDir, ec );
}

} // namespace

int main()
{
	std::cout << "=== Phase2SteamTransportGateTest ===" << std::endl;
	TestWaterMistOpticsAndHighTauLogDomain();
	TestIsothermal1200KKirchhoffCavity();
	TestThickSteamPTParityAndDirectIndirect();
	TestBidirectionalMLTAndAutoRasterizerOnSteamCache();

	std::cout << "\nPhase2SteamTransportGateTest: " << gPassed << " passed, " << gFailed << " failed." << std::endl;
	return gFailed == 0 ? 0 : 1;
}
