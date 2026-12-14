//////////////////////////////////////////////////////////////////////
//
//  Phase2CampfireShowcaseGateTest.cpp - Phase 2 §7 showcase & coupling gates:
//    1. Rain on a 480 K char bed beside a 50 kW wood burner (`fuel wood`,
//       `pool_diameter_m 0.40`, `heat_release_rate_kw 50`, `wet_companion TRUE`,
//       `char_bed TRUE`), run for 0.0625 s after ignition: the flame is NOT
//       established in that window, so this gates rain quenching of a hot bed
//       (an independent deposited-water enthalpy/latent-heat ledger against the
//       bed's enthalpy change, steam bounded by the evaporated water, zero steam
//       in the dry control), not a burning campfire:
//       - Unbaked preview load -> coupled bake -> live SceneEditController
//         rebind (`RefreshSimulationFrames`, pointer identity preserved) ->
//         timeline scrub -> scrubbed production still render & CLI animation
//         render with linear 32-bit EXR output
//    2. Non-uniformly scaled motion-blurred embers + 0 K-background char-bed
//       Pel/Spectral/BDPT/VCM/SMS NEE + MIS parity.  SimulatedPointsGeometry has
//       no multiplicity attribute, so super-parcel K_i > 1 rendering is NOT
//       covered here (each ember is one sphere of its physical radius).
//    3. `heptane` & `propane` spray flare-up coupled to `FireSolver` via
//       `species_source_router` (extended tier only, RISE_TEST_EXTENDED=1): the
//       reaction energy gained over an identical WATER spray must be at least 5% of
//       the sprayed fuel's heating value and 5x the water control's own deviation
//       (measured ~10-14% in 0.3125 s), with a >= 50 K per-cell rise over the water
//       control.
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
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IMedium.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Job.h"
#include "../src/Library/Materials/HeterogeneousMedium.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/Fire/FireSolver.h"
#include "../src/Library/Simulation/Fire/FireWetCompanion.h"
#include "../src/Library/Simulation/Bed/CharBedColumn.h"
#include "../src/Library/Simulation/Parcels/SubstanceRecord.h"
#include "../src/Library/Simulation/Parcels/ParcelSolver.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationGrid.h"
#include "../src/Library/Simulation/SimulationGroup.h"
#include "../src/Library/Simulation/SimulationHost.h"
#include "../src/Library/Simulation/SimulationPoints.h"
#include "../src/Library/Simulation/SimulationPortAdapters.h"
#include "../src/Library/Utilities/Color/Color_Template.h"
#include "../src/Library/Utilities/FireSequence.h"
#include "../src/Library/Utilities/RISECBOR64.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/RISE_API.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::FireSim;
using namespace RISE::Simulation;
using namespace RISE::Implementation;
using V = RISECBOR64::Value;

namespace RISE {
bool RISE_CreateJobPriv( IJobPriv** ppi );
}

namespace {

int gPassed = 0;
int gFailed = 0;

void Check( bool ok, const std::string& label )
{
	if( ok ) {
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

std::uint32_t PackF32( float v )
{
	std::uint32_t w = 0;
	std::memcpy( &w, &v, 4u );
	return w;
}

float UnpackF32( std::uint32_t w )
{
	float v = 0.0f;
	std::memcpy( &v, &w, 4u );
	return v;
}

std::string TempPath( const std::string& tag, const std::string& ext )
{
	return RISE::TestSupport::ScratchBaseDir() + "/phase2_campfire_" + tag + "_" +
		std::to_string( static_cast<int>( ::getpid() ) ) + ext;
}

bool ChannelValues( const GridFrame& frame, const std::string& name, std::vector<float>& vals,
	double* cellWidth = nullptr )
{
	for( const auto& ch : frame.channels ) {
		if( ch.name != name ) continue;
		const std::size_t cells =
			std::size_t( ch.dimensions[0] ) * ch.dimensions[1] * ch.dimensions[2];
		const float bg = UnpackF32( ch.background[0] );
		vals.assign( cells, bg );
		for( const auto& b : ch.blocks ) {
			for( std::uint32_t z = 0; z < b.dimensions[2]; ++z )
				for( std::uint32_t y = 0; y < b.dimensions[1]; ++y )
					for( std::uint32_t x = 0; x < b.dimensions[0]; ++x ) {
						const std::size_t loc = x + std::size_t( b.dimensions[0] ) *
							( y + std::size_t( b.dimensions[1] ) * z );
						const bool act = b.constant
							? ( b.active[0] != 0 )
							: ( ( b.active[loc / 8] & ( 1u << ( loc % 8 ) ) ) != 0 );
						const float v = act ? UnpackF32( b.values[b.constant ? 0u : loc] ) : bg;
						const std::size_t gx = static_cast<std::size_t>( std::int64_t( b.origin[0] ) - ch.origin[0] ) + x;
						const std::size_t gy = static_cast<std::size_t>( std::int64_t( b.origin[1] ) - ch.origin[1] ) + y;
						const std::size_t gz = static_cast<std::size_t>( std::int64_t( b.origin[2] ) - ch.origin[2] ) + z;
						vals[( gz * ch.dimensions[1] + gy ) * ch.dimensions[0] + gx] = v;
					}
		}
		if( cellWidth ) *cellWidth = ch.indexToWorld[0];
		return true;
	}
	return false;
}

bool ChannelStats(
	const GridFrame& frame,
	const std::string& name,
	double& outMin,
	double& outMax,
	double& outSum )
{
	for( const auto& ch : frame.channels ) {
		if( ch.name != name ) continue;
		const std::size_t cells =
			std::size_t( ch.dimensions[0] ) * ch.dimensions[1] * ch.dimensions[2];
		const float bg = UnpackF32( ch.background[0] );
		std::vector<float> vals( cells, bg );
		for( const auto& b : ch.blocks ) {
			for( std::uint32_t z = 0; z < b.dimensions[2]; ++z ) {
				for( std::uint32_t y = 0; y < b.dimensions[1]; ++y ) {
					for( std::uint32_t x = 0; x < b.dimensions[0]; ++x ) {
						const std::size_t loc = x + std::size_t( b.dimensions[0] ) *
							( y + std::size_t( b.dimensions[1] ) * z );
						const bool act = b.constant
							? ( b.active[0] != 0 )
							: ( ( b.active[loc / 8] & ( 1u << ( loc % 8 ) ) ) != 0 );
						const float v = act ? UnpackF32( b.values[b.constant ? 0u : loc] ) : bg;
						const std::size_t gx = static_cast<std::size_t>(
							std::int64_t( b.origin[0] ) - ch.origin[0] ) + x;
						const std::size_t gy = static_cast<std::size_t>(
							std::int64_t( b.origin[1] ) - ch.origin[1] ) + y;
						const std::size_t gz = static_cast<std::size_t>(
							std::int64_t( b.origin[2] ) - ch.origin[2] ) + z;
						vals[( gz * ch.dimensions[1] + gy ) * ch.dimensions[0] + gx] = v;
					}
				}
			}
		}
		outMin = std::numeric_limits<double>::infinity();
		outMax = -std::numeric_limits<double>::infinity();
		outSum = 0.0;
		for( float v : vals ) {
			outMin = std::min<double>( outMin, v );
			outMax = std::max<double>( outMax, v );
			outSum += double( v );
		}
		return true;
	}
	return false;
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
	unsigned int frameCount = 0;

	FireArtifactRouteKind FireArtifactRoute() const override
	{
		return FireArtifactRouteKind::DisplayOnly;
	}

	void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}

	void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
	{
		++frameCount;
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

	bool AllFiniteNonNegativeLuminance() const
	{
		if( pixels.empty() ) return false;
		for( const auto& p : pixels ) {
			if( !std::isfinite( p.base.r ) || !std::isfinite( p.base.g ) || !std::isfinite( p.base.b ) )
				return false;
			const double Y = 0.2126 * p.base.r + 0.7152 * p.base.g + 0.0722 * p.base.b;
			if( Y < -1e-9 ) return false;
		}
		return true;
	}
};

bool MaterializeSnapshotToDisk(
	const IReadOnlyCacheSnapshot& snap,
	const std::filesystem::path& outDir,
	std::string& error )
{
	std::error_code ec;
	std::filesystem::remove_all( outDir, ec );
	CacheDescription d = snap.Description();
	if( d.key.size() != 64 ) d.key = std::string( 64, 'a' );
	if( d.epoch.size() != 64 ) d.epoch = std::string( 64, 'b' );
	CacheWriter w;
	if( !w.Begin( outDir, d, "", false, SimulationGridCodecBudget(), error ) ) return false;
	for( const auto& e : snap.Entries() ) {
		std::shared_ptr<const Bytes> bytes;
		if( snap.Read( e.index, e.output, SimulationGridCodecBudget(), bytes, error ) != FrameStatus::Ready || !bytes ) {
			return false;
		}
		if( !w.Append( e.index, e.output, e.time, *bytes, error, e.receipt ) ) return false;
	}
	return w.Seal( error );
}

//////////////////////////////////////////////////////////////////////
// 1. Rainstorm dousing 50 kW wood campfire into white steam & cooling
//    quenched char bed + unbaked preview -> bake -> live viewport
//    rebind -> timeline scrub -> scrubbed still & animation render
//////////////////////////////////////////////////////////////////////
void TestCampfireRainDousingAndLifecycle()
{
	std::cout << "[1] TestCampfireRainDousingAndLifecycle" << std::endl;

#if defined(__APPLE__)
	const char* kBackend = "metal";
#else
	const char* kBackend = "cpu";
#endif

	const std::filesystem::path workDir = std::filesystem::path( TempPath( "lifecycle", "" ) );
	const std::filesystem::path fireCacheDir = workDir / "campfire_cache";
	const std::string scenePath = ( workDir / "campfire.RISEscene" ).string();
	const std::string exrOut = ( workDir / "campfire_out" ).string();

	std::error_code ec;
	std::filesystem::remove_all( workDir, ec );
	std::filesystem::create_directories( workDir, ec );
	char trustErr[256] = {};
	RISE_API_AddTrustedCacheRoot( workDir.string().c_str(), trustErr, sizeof( trustErr ) );

	// Write a scene referencing caches that do NOT exist yet (unbaked preview!).
	{
		std::ofstream ofs( scenePath );
		ofs << "RISE ASCII SCENE 7\n"
		    << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
		    << "film\n{\n\twidth 8\n\theight 8\n}\n"
		    << "pinhole_camera\n{\n\tlocation 0.45 0.45 -1.4\n\tlookat 0.45 0.45 0.45\n\tup 0 0 1\n\tfov 55\n}\n"
		    << "uniformcolor_painter\n{\n\tname pnt_env\n\tcolor 0.25 0.25 0.25\n}\n"
		    << "simulation_cache\n{\n\tname campfire\n\tcache " << fireCacheDir.string() << "\n}\n"
		    << "fire_medium\n{\n\tname campfire_med\n"
		    << "\tsource campfire.volume\n\tfidelity_mode preview\n"
		    << "\tchannel_carbon carbon\n\tchannel_temperature temperature\n"
		    << "\tchannel_reaction reaction\n\tchannel_velocity velocity\n"
		    << "\tchannel_chem_ch chem_CH\n\tchannel_chem_c2 chem_C2\n\tchannel_chem_co2 chem_CO2\n"
		    << "\tchannel_steam steam\n\tthermal_cutoff_kelvin 500.0\n}\n"
		    << "simulated_grid_scalar_painter\n{\n\tname bed_temp_painter\n"
		    << "\tsource campfire.bed\n\tchannel temperature\n}\n"
		    << "blackbody_painter\n{\n\tname bed_bb\n\ttemperature_painter bed_temp_painter\n"
		    << "\tnormalize FALSE\n\tunits per_nm\n\tcutoff_kelvin 500.0\n}\n"
		    << "lambertian_luminaire_material\n{\n\tname mat_bed\n\texitance bed_bb\n\tmaterial none\n\tscale 1.0\n}\n"
		    << "clippedplane_geometry\n{\n\tname bed_geo\n"
		    << "\tpta 0.0 0.0 0.01\n\tptb 0.9 0.0 0.01\n\tptc 0.9 0.9 0.01\n\tptd 0.0 0.9 0.01\n}\n"
		    << "standard_object\n{\n\tname obj_bed\n\tgeometry bed_geo\n\tmaterial mat_bed\n}\n"
		    << "null_boundary_material\n{\n\tname mat_null\n}\n"
		    << "box_geometry\n{\n\tname vol_geo\n\twidth 0.9\n\theight 0.9\n\tdepth 0.9\n}\n"
		    << "standard_object\n{\n\tname obj_vol\n\tgeometry vol_geo\n\tmaterial mat_null\n"
		    << "\tcasts_shadows FALSE\n\tinterior_medium campfire_med\n\tposition 0.45 0.45 0.45\n}\n"
		    << "pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tmax_volume_bounce 16\n"
		    << "\toidn_denoise FALSE\n\tpixel_filter box\n"
		    << "\tradiance_map pnt_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n"
		    << "file_rasterizeroutput\n{\n\tpattern " << exrOut << "\n"
		    << "\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";
	}

	// Step A: Unbaked preview load & render
	IJobPriv* jobApi = nullptr;
	const bool loaded = RISE_CreateJobPriv( &jobApi ) && jobApi && jobApi->LoadAsciiSceneViaCst( scenePath.c_str() );
	Check( loaded,
		"unbaked campfire scene loads cleanly before cache exists" );
	if( !loaded || !jobApi || !jobApi->GetRasterizer() ) {
		safe_release( jobApi );
		std::filesystem::remove_all( workDir, ec );
		return;
	}
	Job* concreteJob = dynamic_cast<Job*>( jobApi );
	const IMedium* rawMedBefore = concreteJob ? concreteJob->GetMedium( "campfire_med" ) : nullptr;
	const MultichannelHeterogeneousMedium* fireMed =
		dynamic_cast<const MultichannelHeterogeneousMedium*>( rawMedBefore );
	Check( fireMed != nullptr && !fireMed->IsBound() && !fireMed->IsFireMedium(),
		"unbaked fire_medium starts unbound with IsFireMedium() == false" );

	CapturingDisplayOutput* cap = new CapturingDisplayOutput();
	jobApi->GetRasterizer()->AddRasterizerOutput( cap );
	{
		const bool previewRendered = jobApi->Rasterize();
		Check( previewRendered && cap->AllFiniteNonNegative(),
			"unbaked campfire preview renders cleanly without preflight rejection" );
	}

	// Construct SceneEditController BEFORE baking (just like the live viewport)
	// so its baseline disk revision captures the unbaked state.
	SceneEditController controller( *jobApi, nullptr );
	{
		bool refreshedBefore = true;
		std::string beforeErr;
		Check( controller.RefreshSimulationFrames( refreshedBefore, beforeErr ) && !refreshedBefore,
			"unchanged unbaked source polling does not needlessly rebind" );
	}

	// Step B: coupled bake of rain on a 480 K char bed beside a 50 kW wood burner,
	// 0.0625 s after ignition (the flame is not established in this window), plus
	// the same run without rain as the control.
	struct BedRun {
		std::vector<float> t0, t1, char1, water1;
		double cellWidth = 0.0, steamMax = 0.0, steamSumGPerM3 = 0.0, minBedT = 480.0;
	};
	// All 64 rain parcels are born at t = 0 (emission_rate 0) 0.03 m above the bed
	// plane at -2.5 m/s, so they land within ~0.012 s; 300 K droplets of 0.2 mm in
	// 300 K air lose < 0.1% of their mass in that flight (d(r^2)/dt ~ 2 D rho_sat /
	// rho_l), so the deposited mass is the released mass.
	const double rainMultiplicity = 2000.0, rainRadius = 2e-4;
	auto runWoodCampfire = [&]( bool withRain, bool writeToCache, BedRun& out ) -> bool
	{
		std::string err;
		SimulationGroup group;
		auto fire = CreateSolver( FireMethaneSolverId, err );
		if( !fire ) return false;

		const V fireParams = V::MapValue({
			{ "fuel", V::String( "wood" ) },
			{ "pool_diameter_m", V::Float( 0.40 ) },
			{ "heat_release_rate_kw", V::Float( 50.0 ) },
			{ "tier", V::Unsigned( 4 ) },
			{ "backend", V::String( kBackend ) },
			{ "workers", V::Unsigned( 8 ) },
			{ "wet_companion", V::Bool( true ) },
			{ "char_bed", V::Bool( true ) },
			{ "char_bed_temperature_k", V::String( "480" ) },
			{ "char_bed_char_kg_m2", V::String( "2.0" ) },
			{ "char_bed_water_kg_m2", V::String( "0" ) },
			{ "frame_origin_s", V::Float( 0.0 ) },
			{ "end_time_s", V::Float( 0.0625 ) }
		});
		if( !group.AddMember( "campfire", std::move( fire ), fireParams, err ) ) {
			std::cerr << "  campfire AddMember failed: " << err << std::endl;
			return false;
		}
		if( withRain ) {
			auto rain = CreateSolver( ParcelSolverId, err );
			if( !rain ) return false;
			const V rainParams = V::MapValue({
				{ "substance", V::String( "water" ) },
				{ "fire_coupled", V::Bool( true ) },
				{ "bed_plane_z", V::String( "0.02" ) },
				{ "frames", V::Unsigned( 3 ) },
				{ "frame_rate", V::Float( 32.0 ) },
				{ "parcel_count", V::Unsigned( 64 ) },
				{ "multiplicity", V::Float( rainMultiplicity ) },
				{ "radius", V::Float( rainRadius ) },
				{ "temperature", V::Float( 300.0 ) },
				{ "position", V::ArrayValue({ V::Float( 0.80 ), V::Float( 1.40 ), V::Float( 0.05 ) }) },
				{ "velocity", V::ArrayValue({ V::Float( 0.0 ), V::Float( 0.0 ), V::Float( -2.5 ) }) },
				{ "substeps", V::Unsigned( 4 ) },
				{ "workers", V::Unsigned( 8 ) }
			});
			if( !group.AddMember( "rain", std::move( rain ), rainParams, err ) ) {
				std::cerr << "  rain AddMember failed: " << err << std::endl;
				return false;
			}
			if( !group.Connect( { "campfire", "medium_state", "rain", "medium_state", "", V::MapValue({}), {} }, err ) ||
				!group.Connect( { "rain", "continuum_sources", "campfire", "continuum_sources", "", V::MapValue({}), {} }, err ) ||
				!group.Connect( { "rain", "bed_deposition", "campfire", "bed_deposition", "", V::MapValue({}), {} }, err ) ) {
				std::cerr << "  campfire Connect failed: " << err << std::endl;
				return false;
			}
		}

		GroupPolicy policy;
		policy.order = ExchangeOrder::GaussSeidel;
		policy.subIterations = 1;
		policy.macroStep = 0.03125;
		policy.memberOrder = withRain
			? std::vector<std::string>{ "rain", "campfire" }
			: std::vector<std::string>{ "campfire" };

		if( !group.Configure( policy, EmptySceneInputs(), err ) ||
			!group.Start( err ) ||
			!group.StepMacro( err ) ||
			!group.StepMacro( err ) ) {
			std::cerr << "  campfire run failed: " << err << std::endl;
			return false;
		}

		auto snap = group.Snapshot( "campfire" );
		if( !snap ) return false;

		if( writeToCache ) {
			if( !MaterializeSnapshotToDisk( *snap, fireCacheDir, err ) ) {
				std::cerr << "  MaterializeSnapshotToDisk failed: " << err << std::endl;
				return false;
			}
		}

		std::shared_ptr<const Bytes> vol1, bed0, bed1;
		if( snap->Read( 1, "volume", SimulationGridCodecBudget(), vol1, err ) != FrameStatus::Ready ||
			snap->Read( 0, "bed", SimulationGridCodecBudget(), bed0, err ) != FrameStatus::Ready ||
			snap->Read( 1, "bed", SimulationGridCodecBudget(), bed1, err ) != FrameStatus::Ready ||
			!vol1 || !bed0 || !bed1 ) {
			return false;
		}
		GridFrame gVol, gBed0, gBed1;
		if( !DecodeGrid( *vol1, SimulationGridCodecBudget(), gVol, err ) ||
			!DecodeGrid( *bed0, SimulationGridCodecBudget(), gBed0, err ) ||
			!DecodeGrid( *bed1, SimulationGridCodecBudget(), gBed1, err ) ) return false;
		double sMin = 0;
		if( !ChannelValues( gBed0, "temperature", out.t0 ) ||
			!ChannelValues( gBed1, "temperature", out.t1, &out.cellWidth ) ||
			!ChannelValues( gBed1, "char_mass", out.char1 ) ||
			!ChannelValues( gBed1, "water_mass", out.water1 ) ||
			!ChannelStats( gVol, "steam", sMin, out.steamMax, out.steamSumGPerM3 ) ) return false;
		out.minBedT = *std::min_element( out.t1.begin(), out.t1.end() );
		return true;
	};

	BedRun dry, rain;
	Check( runWoodCampfire( false, false, dry ),
		"rain-on-bed dry control (50 kW wood burner, 0.0625 s) solve succeeds" );
	Check( runWoodCampfire( true, true, rain ),
		"rain-on-bed coupled bake (50 kW wood burner, 0.0625 s) succeeds" );
	std::cout << "  rain-on-bed: dryMinBedT=" << dry.minBedT << " K, rainMinBedT=" << rain.minBedT
	          << " K, rainMaxSteam=" << rain.steamMax << " g/m^3, dryMaxSteam=" << dry.steamMax << std::endl;
	Check( dry.steamMax == 0.0 && dry.steamSumGPerM3 == 0.0,
		"dry control (no water anywhere) produces exactly zero steam" );
	Check( rain.minBedT < dry.minBedT - 1.0,
		"rain cools the char bed below the dry control" );

	// Independent energy/latent-heat ledger on the bed (SubstanceRecord enthalpies; the
	// bed solver is not consulted).  Rain minus dry control on the same faces removes
	// the common radiation/convection/burner exchange.  Released water M_dep arrives at
	// 300 K with h_l(300); the retained water M_ret is read from the bed; the rest,
	// M_evap = M_dep - M_ret, left as vapor at the bed temperature (373.15 K on the
	// boiling plateau, up to 480 K while the bed was still above boiling), so
	//   dH_bed(rain) - dH_bed(dry) = M_dep h_l(300) - M_evap h_v(T_evap),
	// T_evap in [373.15, 480].  Tolerance: 3% of M_evap h_v for the differential
	// radiation/convection of the cooler rained-on faces (< 5 kW/m2 over 0.0625 s,
	// ~0.3 kJ/m2, against ~MJ/kg latent burdens) and the < 0.1% in-flight loss.
	if( rain.t1.size() == dry.t1.size() && !rain.t1.empty() && rain.cellWidth > 0.0 ) {
		Simulation::CharBed::Materials mats;
		std::string merr;
		Check( Simulation::CharBed::DefaultMaterials( mats, merr ), "bed materials" );
		const double area = rain.cellWidth * rain.cellWidth;
		double dH = 0.0, mRet = 0.0;
		for( std::size_t f = 0; f < rain.t1.size(); ++f ) {
			Simulation::CharBed::CellState wet, dryCell;
			wet.charMassKGPerM2 = rain.char1[f]; wet.waterMassKGPerM2 = rain.water1[f]; wet.temperatureK = rain.t1[f];
			dryCell.charMassKGPerM2 = dry.char1[f]; dryCell.waterMassKGPerM2 = dry.water1[f]; dryCell.temperatureK = dry.t1[f];
			dH += area * ( Simulation::CharBed::Enthalpy( mats, wet ) - Simulation::CharBed::Enthalpy( mats, dryCell ) );
			mRet += area * rain.water1[f];
		}
		const double mDep = 64.0 * rainMultiplicity * mats.water.density * 4.0 / 3.0 * 3.14159265358979323846 *
			rainRadius * rainRadius * rainRadius;
		const double mEvap = mDep - mRet;
		const double hl300 = mats.water.LiquidEnthalpy( 300.0 );
		const double lo = mDep * hl300 - mEvap * mats.water.VaporEnthalpy( 480.0 );
		const double hi = mDep * hl300 - mEvap * mats.water.VaporEnthalpy( 373.15 );
		const double slack = 0.03 * mEvap * mats.water.VaporEnthalpy( 373.15 );
		std::cout << "  rain-on-bed ledger: M_dep=" << mDep << " kg, M_ret=" << mRet << " kg, M_evap=" << mEvap
		          << " kg, dH_bed(rain-dry)=" << dH << " J, expected [" << lo << ", " << hi << "] J" << std::endl;
		Check( mEvap > 0.0 && mRet > 0.0 && mRet < mDep,
			"rain-on-bed: part of the deposited water boils off and part is retained" );
		Check( dH >= lo - slack && dH <= hi + slack,
			"rain-on-bed: the bed's enthalpy change matches the deposited water's (c_p dT + L_v) burden" );
		// Steam (re-condensed mist) can only come from the water the bed boiled off.
		const double steamKG = rain.steamSumGPerM3 * 1e-3 * area * rain.cellWidth;
		Check( rain.steamMax > 0.0 && steamKG <= mEvap,
			"rain-on-bed: visible steam appears and never exceeds the evaporated water (" +
			std::to_string( steamKG ) + " kg <= " + std::to_string( mEvap ) + " kg)" );
	} else {
		Check( false, "rain-on-bed: bed frames of both runs are comparable" );
	}

	// Step C: Live viewport rebind via SceneEditController::RefreshSimulationFrames
	bool refreshed = false;
	std::string refreshErr;
	Check( controller.RefreshSimulationFrames( refreshed, refreshErr ) && refreshed,
		"live viewport RefreshSimulationFrames rebinds newly baked fire & bed caches: " + refreshErr );
	Check( concreteJob && concreteJob->GetMedium( "campfire_med" ) == rawMedBefore,
		"live rebind preserves IMedium* pointer identity in place" );
	Check( fireMed->IsBound() && fireMed->IsFireMedium(),
		"fire_medium transitions to bound after live rebind" );

	// Step D: Timeline scrub + scrubbed production still render & CLI-style animation render
	{
		cap->frameCount = 0;
		const bool still0 = jobApi->RasterizeAnimation( 0.0, 0.0, 1, false, false );
		const bool still1 = jobApi->RasterizeAnimation( 0.03125, 0.03125, 1, false, false );
		Check( still0 && still1 && cap->AllFiniteNonNegative() && cap->frameCount >= 2,
			"timeline scrub + scrubbed production still renders succeed across baked frames" );

		cap->frameCount = 0;
		const bool animOk = jobApi->RasterizeAnimation( 0.0, 0.03125, 2, false, false );
		Check( animOk && cap->AllFiniteNonNegative() && cap->frameCount == 2,
			"CLI-style animation render completes all frames with finite non-negative output" );
	}
	safe_release( cap );

	safe_release( jobApi );
	std::filesystem::remove_all( workDir, ec );
}

//////////////////////////////////////////////////////////////////////
// 2. Non-uniformly scaled motion-blurred embers (K_i > 1 not covered:
//    SimulatedPointsGeometry has no multiplicity attribute)
//    + 0 K-background char-bed Pel/Spectral/BDPT/VCM/SMS NEE + MIS parity
//////////////////////////////////////////////////////////////////////
void TestEmbersAndZeroKBedIntegratorParity()
{
	std::cout << "[2] TestEmbersAndZeroKBedIntegratorParity" << std::endl;

	const std::filesystem::path workDir = std::filesystem::path( TempPath( "ember_parity", "" ) );
	const std::filesystem::path emberCache = workDir / "embers";
	const std::filesystem::path bedCache = workDir / "bed";
	std::error_code ec;
	std::filesystem::remove_all( workDir, ec );
	std::filesystem::create_directories( workDir, ec );
	char trustErr[256] = {};
	RISE_API_AddTrustedCacheRoot( workDir.string().c_str(), trustErr, sizeof( trustErr ) );

	std::string err;

	// Write a 2-frame points.v1 cache of single embers at 1400 K (radius 0.06 m,
	// moving upward at +0.2 m/s for motion blur).  The points codec and
	// SimulatedPointsGeometry carry no multiplicity, so a K_i > 1 super-parcel cannot
	// be rendered as such; this case does not claim super-parcel coverage.
	// plus quenched 300 K particles below the 500 K area-light cutoff.
	{
		CacheDescription pd;
		pd.key = std::string( 64, 'e' );
		pd.epoch = std::string( 64, '1' );
		pd.producer = ParcelSolverId;
		pd.producerVersion = "1";
		pd.firstIndex = 0;
		pd.count = 2;
		pd.startTime = 0.0;
		pd.interval = 1.0 / 24.0;
		pd.fidelity = "preview";
		pd.outputs.push_back( { "particles", PointsCodec, {
			{ "position", "m", "f32x3" },
			{ "radius", "m", "f32" }
		} } );
		CacheWriter pw;
		Check( pw.Begin( emberCache, pd, "", false, std::size_t( 32 ) << 20, err ),
			"open ember points.v1 cache: " + err );
		const float emberRadius = 0.06f;
		for( int f = 0; f < 2; ++f ) {
			const float dy = float( f ) * ( 1.0f / 24.0f ) * 0.2f;
			PointsFrame pf;
			pf.lengthUnits = "m";
			pf.velocityUnits = "m/s";
			const float coords[4][3] = {
				{ -0.25f, 0.35f + dy, 0.0f },
				{  0.25f, 0.38f + dy, 0.0f },
				{  0.00f, 0.45f + dy, 0.1f },
				{  0.00f, 0.25f + dy, -0.1f }
			};
			const float temps[4] = { 1400.0f, 1400.0f, 1400.0f, 300.0f };
			PointAttribute tAttr;
			tAttr.name = "temperature";
			tAttr.units = "K";
			tAttr.components = 1;
			for( int i = 0; i < 4; ++i ) {
				pf.ids.push_back( static_cast<std::uint64_t>( i + 1 ) );
				pf.positions.push_back( PackF32( coords[i][0] ) );
				pf.positions.push_back( PackF32( coords[i][1] ) );
				pf.positions.push_back( PackF32( coords[i][2] ) );
				pf.velocities.push_back( PackF32( 0.0f ) );
				pf.velocities.push_back( PackF32( 0.2f ) );
				pf.velocities.push_back( PackF32( 0.0f ) );
				pf.radii.push_back( PackF32( emberRadius ) );
				tAttr.values.push_back( PackF32( temps[i] ) );
			}
			pf.attributes.push_back( std::move( tAttr ) );
			Bytes bytes;
			Check( EncodePoints( pf, std::size_t( 16 ) << 20, bytes, err ), "encode ember points frame" );
			Check( pw.Append( f, "particles", double( f ) / 24.0, bytes, err ), "write ember frame" );
		}
		Check( pw.Seal( err ), "seal ember cache" );
	}

	// Write a 2D/3D grid.v1 char-bed cache with 0 K background and a 1200 K glowing core.
	{
		CacheDescription bd;
		bd.key = std::string( 64, 'b' );
		bd.epoch = std::string( 64, '1' );
		bd.producer = FireMethaneSolverId;
		bd.producerVersion = "6";
		bd.firstIndex = 0;
		bd.count = 2;
		bd.startTime = 0.0;
		bd.interval = 1.0 / 24.0;
		bd.fidelity = "preview";
		bd.outputs.push_back( { "bed", "grid.v1", { { "temperature", "K", "f32" } } } );
		CacheWriter bw;
		Check( bw.Begin( bedCache, bd, "", false, std::size_t( 32 ) << 20, err ),
			"open 0K-bg bed cache: " + err );
		for( int f = 0; f < 2; ++f ) {
			GridFrame gf;
			GridChannel ch;
			ch.name = "temperature";
			ch.units = "K";
			ch.components = 1;
			ch.dimensions = { 4, 4, 4 };
			ch.indexToWorld[0] = 0.25; ch.indexToWorld[3] = -0.5;
			ch.indexToWorld[5] = 0.25; ch.indexToWorld[7] = -0.5;
			ch.indexToWorld[10] = 0.25; ch.indexToWorld[11] = -0.5;
			ch.background = { PackF32( 0.0f ), 0u, 0u };
			GridBlock blk;
			blk.origin = { 1, 1, 1 };
			blk.dimensions = { 2, 2, 2 };
			blk.constant = true;
			blk.active = { 1u };
			blk.values = { PackF32( 1200.0f ) };
			ch.blocks.push_back( std::move( blk ) );
			gf.channels.push_back( std::move( ch ) );
			Bytes bytes;
			Check( EncodeGrid( gf, std::size_t( 16 ) << 20, bytes, err ), "encode bed frame" );
			Check( bw.Append( f, "bed", double( f ) / 24.0, bytes, err ), "write bed frame" );
		}
		Check( bw.Seal( err ), "seal bed cache" );
	}

	auto renderParity = [&]( const std::string& tag, const std::string& rastBlock, bool isSpectral, RISEPel& outMean ) -> bool {
		const std::string sp = ( workDir / ( "parity_" + tag + ".RISEscene" ) ).string();
		const std::string exrOut = ( workDir / ( "parity_" + tag ) ).string();
		{
			std::ofstream ofs( sp );
			ofs << "RISE ASCII SCENE 7\n"
			    << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
			    << "film\n{\n\twidth 12\n\theight 12\n}\n"
			    << "pinhole_camera\n{\n\tlocation 0 0.35 -1.4\n\tlookat 0 0.15 0\n\tup 0 1 0\n\tfov 50\n"
			    << "\texposure 0.04\n}\n"
			    << "uniformcolor_painter\n{\n\tname pnt_wall\n\tcolor 0.75 0.75 0.75\n}\n"
			    << "lambertian_material\n{\n\tname mat_wall\n\treflectance pnt_wall\n}\n"
			    << "dielectric_material\n{\n\tname mat_glass\n\ttau 0.98\n\tior 1.5\n\tscattering 1000000.0\n}\n"
			    << "simulation_cache\n{\n\tname ember_src\n\tcache " << emberCache.string() << "\n}\n"
			    << "simulation_cache\n{\n\tname bed_src\n\tcache " << bedCache.string() << "\n}\n"
			    << "simulated_points_geometry\n{\n\tname ember_geo\n"
			    << "\tsource ember_src.particles\n"
			    << "\tcolor_attribute temperature\n"
			    << "\tallow_area_light TRUE\n\tarea_light_min_temperature_k 500.0\n"
			    << "\tmotion_blur TRUE\n}\n"
			    << "vertex_color_painter\n{\n\tname ember_vc\n\tfallback 0 0 0\n}\n"
			    << "scalar_painter\n{\n\tname ember_temp\n\tpainter ember_vc\n\tchannel R\n}\n"
			    << "blackbody_painter\n{\n\tname ember_bb\n\ttemperature_painter ember_temp\n"
			    << "\tnormalize FALSE\n\tunits per_nm\n\tcutoff_kelvin 500.0\n}\n"
			    << "lambertian_luminaire_material\n{\n\tname mat_ember\n\texitance ember_bb\n\tmaterial none\n\tscale 1.0\n}\n"
			    << "standard_object\n{\n\tname obj_embers\n\tgeometry ember_geo\n\tmaterial mat_ember\n"
			    << "\tscale 1.6 0.7 1.2\n}\n"
			    << "simulated_grid_scalar_painter\n{\n\tname bed_temp\n"
			    << "\tsource bed_src.bed\n\tchannel temperature\n}\n"
			    << "blackbody_painter\n{\n\tname bed_bb\n\ttemperature_painter bed_temp\n"
			    << "\tnormalize FALSE\n\tunits per_nm\n\tcutoff_kelvin 500.0\n}\n"
			    << "lambertian_luminaire_material\n{\n\tname mat_bed\n\texitance bed_bb\n\tmaterial none\n\tscale 1.0\n}\n"
			    << "clippedplane_geometry\n{\n\tname bed_quad\n"
			    << "\tpta -0.5 -0.15 -0.5\n\tptb -0.5 -0.15 0.5\n\tptc 0.5 -0.15 0.5\n\tptd 0.5 -0.15 -0.5\n}\n"
			    << "standard_object\n{\n\tname obj_bed\n\tgeometry bed_quad\n\tmaterial mat_bed\n}\n"
			    << "clippedplane_geometry\n{\n\tname back_wall\n"
			    << "\tpta -1.2 -0.2 0.65\n\tptb -1.2 1.2 0.65\n\tptc 1.2 1.2 0.65\n\tptd 1.2 -0.2 0.65\n}\n"
			    << "standard_object\n{\n\tname obj_wall\n\tgeometry back_wall\n\tmaterial mat_wall\n}\n"
			    << "sphere_geometry\n{\n\tname glass_geo\n\tradius 0.12\n}\n"
			    << "standard_object\n{\n\tname obj_glass\n\tgeometry glass_geo\n\tmaterial mat_glass\n\tposition 0.45 0.1 0.1\n}\n"
			    << rastBlock
			    << "file_rasterizeroutput\n{\n\tpattern " << exrOut << "\n\ttype EXR\n\tbpp 32\n\tcolor_space Rec709RGB_Linear\n}\n";
		}
		IJobPriv* job = nullptr;
		const bool loaded = RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneViaCst( sp.c_str() );
		if( !loaded || !job || !job->GetRasterizer() ) {
			safe_release( job );
			return false;
		}
		CapturingDisplayOutput* cap = new CapturingDisplayOutput();
		job->GetRasterizer()->AddRasterizerOutput( cap );
		const bool ok = job->RasterizeAnimation( 0.02, 0.02, 1, false, false );
		const bool clean = ok && ( isSpectral ? cap->AllFiniteNonNegativeLuminance() : cap->AllFiniteNonNegative() );
		outMean = cap->MeanRGB();
		safe_release( cap );
		safe_release( job );
		return clean;
	};

	RISEPel ptPel( 0, 0, 0 ), ptSpec( 0, 0, 0 ), bdptPel( 0, 0, 0 ),
		bdptSpec( 0, 0, 0 ), vcmPel( 0, 0, 0 ), ptSms( 0, 0, 0 );

	Check( renderParity( "pt_pel",
		"pathtracing_pel_rasterizer\n{\n\tsamples 32\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", false, ptPel ),
		"PT Pel renders non-uniformly scaled motion-blurred embers + 0K-bg bed" );
	Check( renderParity( "pt_spec",
		"pathtracing_spectral_rasterizer\n{\n\tsamples 32\n\thwss TRUE\n\tnmbegin 380\n\tnmend 780\n"
		"\tnum_wavelengths 8\n\tspectral_samples 1\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", true, ptSpec ),
		"PT Spectral renders non-uniformly scaled motion-blurred embers + 0K-bg bed" );
	Check( renderParity( "bdpt_pel",
		"bdpt_pel_rasterizer\n{\n\tsamples 32\n\tmax_eye_depth 8\n\tmax_light_depth 8\n"
		"\toidn_denoise FALSE\n\tpixel_filter box\n}\n", false, bdptPel ),
		"BDPT Pel renders non-uniformly scaled motion-blurred embers + 0K-bg bed" );
	Check( renderParity( "bdpt_spec",
		"bdpt_spectral_rasterizer\n{\n\tsamples 32\n\thwss TRUE\n\tnmbegin 380\n\tnmend 780\n"
		"\tnum_wavelengths 8\n\tspectral_samples 1\n\tmax_eye_depth 8\n\tmax_light_depth 8\n"
		"\toidn_denoise FALSE\n\tpixel_filter box\n}\n", true, bdptSpec ),
		"BDPT Spectral renders non-uniformly scaled motion-blurred embers + 0K-bg bed" );
	Check( renderParity( "vcm_pel",
		"vcm_pel_rasterizer\n{\n\tsamples 32\n\tmax_eye_depth 8\n\tmax_light_depth 8\n"
		"\tvc_enabled true\n\tvm_enabled true\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", false, vcmPel ),
		"VCM Pel renders non-uniformly scaled motion-blurred embers + 0K-bg bed" );
	Check( renderParity( "pt_sms",
		"pathtracing_pel_rasterizer\n{\n\tsamples 32\n\tsms_enabled TRUE\n\toidn_denoise FALSE\n\tpixel_filter box\n}\n", false, ptSms ),
		"PT Pel + SMS renders non-uniformly scaled motion-blurred embers + 0K-bg bed" );

	std::cout << "  ember+bed parity means (R): PT_pel=" << ptPel.r << " PT_spec=" << ptSpec.r
	          << " BDPT_pel=" << bdptPel.r << " BDPT_spec=" << bdptSpec.r
	          << " VCM_pel=" << vcmPel.r << " PT_SMS=" << ptSms.r << std::endl;

	Check( ptPel.r > 0.0 && ptSpec.r > 0.0,
		"non-uniformly scaled embers + 0K-bg bed produce positive radiance" );
	Check( NearRel( bdptPel.r, ptPel.r, 0.20 ) &&
		NearRel( vcmPel.r, ptPel.r, 0.20 ) &&
		NearRel( ptSms.r, ptPel.r, 0.20 ),
		"Pel PT / BDPT / VCM / SMS NEE + MIS parity on scaled motion-blurred embers + 0K-bg bed" );
	Check( NearRel( bdptSpec.r, ptSpec.r, 0.20 ) &&
		NearRel( ptSpec.r, ptPel.r, 0.15 ),
		"Spectral PT / BDPT and Pel-vs-Spectral parity on scaled motion-blurred embers + 0K-bg bed" );

	std::filesystem::remove_all( workDir, ec );
}

//////////////////////////////////////////////////////////////////////
// 3. `heptane` & `propane` spray flare-up coupled to `FireSolver` via
//    `species_source_router`
//////////////////////////////////////////////////////////////////////
void TestFuelSprayFlareUps()
{
	std::cout << "[3] TestFuelSprayFlareUps (heptane & propane -> CH4)" << std::endl;

#if defined(__APPLE__)
	const char* kBackend = "metal";
#else
	const char* kBackend = "cpu";
#endif

	struct FlareRun { double maxT = 0.0, reactionJ = 0.0; std::vector<float> finalT; std::string fidelity; };
	// withRouter: the fuel vapor reaches the fire through species_source_router as CH4;
	// without it the spray is water and its vapor joins the wet companion.
	auto runCase = [&]( const std::string& substance, const std::string& sourceSpecies,
		bool withSpray, bool withRouter, FlareRun& out ) -> bool
	{
		std::string err;
		SimulationGroup group;
		auto fire = CreateSolver( FireMethaneSolverId, err );
		if( !fire ) return false;

		const V fireParams = V::MapValue({
			{ "fuel", V::String( "methane" ) },
			{ "pool_diameter_m", V::Float( 0.30 ) },
			{ "heat_release_rate_kw", V::Float( 33.0 ) },
			{ "tier", V::Unsigned( 4 ) },
			{ "backend", V::String( kBackend ) },
			{ "workers", V::Unsigned( 8 ) },
			{ "wet_companion", V::Bool( true ) },
			{ "frame_origin_s", V::Float( 0.0 ) },
			{ "end_time_s", V::Float( 0.3125 ) }
		});
		if( !group.AddMember( "fire", std::move( fire ), fireParams, err ) ) {
			std::cerr << "  flareup fire AddMember failed: " << err << std::endl;
			return false;
		}
		if( withSpray ) {
			auto spray = CreateSolver( ParcelSolverId, err );
			if( !spray ) return false;
			const float initT = ( substance == "propane" ) ? 225.0f : 310.0f;
			// Place the spray directly in the plume above the tier-4 0.30 m methane
			// burner center (35*0.0612/2 ~= 1.07 m, z = 0.06 m).
			V::Members sp = {
				{ "substance", V::String( substance ) },
				{ "fire_coupled", V::Bool( true ) },
				{ "frames", V::Unsigned( 6 ) },
				{ "frame_rate", V::Float( 16.0 ) },
				{ "parcel_count", V::Unsigned( 32 ) },
				{ "multiplicity", V::Float( 400.0 ) },
				{ "radius", V::Float( 8e-5 ) },
				{ "temperature", V::Float( initT ) },
				{ "position", V::ArrayValue({ V::Float( 1.07 ), V::Float( 1.07 ), V::Float( 0.06 ) }) },
				{ "velocity", V::ArrayValue({ V::Float( 0.0 ), V::Float( 0.0 ), V::Float( 0.2 ) }) },
				{ "substeps", V::Unsigned( 4 ) },
				{ "workers", V::Unsigned( 8 ) } };
			if( withRouter ) sp.emplace_back( "target_species", V::String( "CH4" ) );
			if( !group.AddMember( "spray", std::move( spray ), V::MapValue( sp ), err ) ) {
				std::cerr << "  flareup spray AddMember failed: " << err << std::endl;
				return false;
			}
			bool connected = group.Connect( { "fire", "medium_state", "spray", "medium_state", "", V::MapValue({}), {} }, err );
			if( withRouter ) {
				const V routerParams = V::MapValue({
					{ "source_species", V::String( sourceSpecies ) },
					{ "target_species", V::String( "CH4" ) }
				});
				connected = connected && group.Connect( { "spray", "continuum_sources", "fire", "continuum_sources",
					"species_source_router", routerParams, {} }, err );
			} else {
				connected = connected && group.Connect( { "spray", "continuum_sources", "fire", "continuum_sources",
					"", V::MapValue({}), {} }, err );
			}
			if( !connected ) {
				std::cerr << "  flareup Connect failed: " << err << std::endl;
				return false;
			}
		}

		GroupPolicy policy;
		policy.order = ExchangeOrder::GaussSeidel;
		policy.subIterations = 1;
		policy.macroStep = 0.0625;
		// Advance fire first so the burner ignites and establishes hot H2O/CO2/soot
		// opacity before spray vapor feeds into the burning plume.
		policy.memberOrder = withSpray
			? std::vector<std::string>{ "fire", "spray" }
			: std::vector<std::string>{ "fire" };

		if( !group.Configure( policy, EmptySceneInputs(), err ) ||
			!group.Start( err ) ) {
			std::cerr << "  flareup Configure/Start failed: " << err << std::endl;
			return false;
		}
		for( int step = 0; step < 5; ++step ) {
			if( !group.StepMacro( err ) ) {
				std::cerr << "  flareup StepMacro failed: " << err << std::endl;
				return false;
			}
		}
		auto snap = group.Snapshot( "fire" );
		if( !snap ) return false;
		out.fidelity = snap->Description().fidelity;
		// Reaction energy: frames 1..5 sample the heat-release field every 1/16 s;
		// rectangle rule E = sum_frames sum_cells qdot V dt_frame.
		for( std::int64_t idx = 0; idx < 6; ++idx ) {
			std::shared_ptr<const Bytes> vol;
			if( snap->Read( idx, "volume", SimulationGridCodecBudget(), vol, err ) != FrameStatus::Ready || !vol )
				return false;
			GridFrame gf;
			if( !DecodeGrid( *vol, SimulationGridCodecBudget(), gf, err ) ) return false;
			std::vector<float> t, q;
			double dx = 0.0;
			if( !ChannelValues( gf, "temperature", t, &dx ) || !ChannelValues( gf, "reaction", q ) ) return false;
			for( float v : t ) out.maxT = std::max( out.maxT, double( v ) );
			if( idx > 0 ) for( float v : q ) out.reactionJ += double( v ) * dx * dx * dx * 0.0625;
			if( idx == 5 ) out.finalT = std::move( t );
		}
		return out.maxT > 300.0;
	};

	FlareRun base;
	Check( runCase( "", "", false, false, base ), "no-spray methane fire baseline succeeds" );
	FlareRun water;
	Check( runCase( "water", "", true, false, water ), "water-spray control (same parcels, no fuel) succeeds" );

	const auto& methane = FireSimulationMethaneRecord::PhysicalV1();
	const std::pair<std::string, std::string> fuels[2] = {
		{ "heptane", "C7H16,n-heptane" },
		{ "propane", "C3H8" }
	};
	for( const auto& f : fuels ) {
		FlareRun spray;
		Check( runCase( f.first, f.second, true, true, spray ),
			f.first + ": coupled spray via species_source_router succeeds" );
		Parcels::SubstanceRecord rec;
		std::string rerr;
		Check( Parcels::FindSubstance( f.first, rec, rerr ), f.first + ": substance record" );
		// The router delivers the vapor as CH4, so it burns with methane's heating value.
		const double fuelKG = 32.0 * 400.0 * rec.density * 4.0 / 3.0 * 3.14159265358979323846 * 8e-5 * 8e-5 * 8e-5;
		const double fuelJ = fuelKG * methane.LowerHeatingValueJPerKG();
		double maxCellRise = 0.0;
		for( std::size_t c = 0; c < spray.finalT.size() && c < water.finalT.size(); ++c )
			maxCellRise = std::max( maxCellRise, double( spray.finalT[c] ) - double( water.finalT[c] ) );
		std::cout << "  " << f.first << " flare-up: fuel=" << fuelKG << " kg (" << fuelJ << " J), reaction E: base="
		          << base.reactionJ << " water=" << water.reactionJ << " spray=" << spray.reactionJ
		          << " J, max per-cell T(spray)-T(water)=" << maxCellRise << " K" << std::endl;
		// FireSolver declares preview evidence for every configuration; this is a
		// provenance check, not a property of the router.
		Check( spray.fidelity == "preview", f.first + ": fire evidence stays preview" );
		// Measured 2026-12-13 (tier 4, 5 frame samples of the heat-release field): the
		// spray adds ~10% (heptane) / ~14% (propane) of its heating value over the water
		// control inside 0.3125 s, while the water control moves the integral by ~0.2% of
		// the baseline.  The gate asks for a twentieth of the heating value AND five times
		// the water control's own deviation, so a spray whose fuel never burns fails it.
		const double controlNoise = std::fabs( water.reactionJ - base.reactionJ );
		Check( spray.reactionJ - water.reactionJ >= std::max( 0.05 * fuelJ, 5.0 * controlNoise ),
			f.first + ": spray adds >= 5% of its heating value (and 5x the water control's deviation) in reaction energy" );
		Check( maxCellRise >= 50.0,
			f.first + ": some cell burns at least 50 K hotter than under the identical water spray" );
	}
	Check( water.reactionJ <= base.reactionJ + 0.05 * std::max( 1.0, base.reactionJ ),
		"water-spray control adds no reaction energy over the no-spray baseline (the flare-up gate can fail)" );
}

} // namespace

int main()
{
	std::cout << "=== Phase2CampfireShowcaseGateTest ===" << std::endl;
	std::string err;
	Check( RegisterBuiltinSolvers( err ), "register builtin solvers" );
	TestCampfireRainDousingAndLifecycle();
	TestEmbersAndZeroKBedIntegratorParity();
	// Same gate as FireSolverTest / ClothSuiteTest: the extended sweep runs only when
	// RISE_TEST_EXTENDED is exactly "1" (run_all_tests.sh/.ps1 set it per tier).
	const char* extEnv = std::getenv( "RISE_TEST_EXTENDED" );
	const bool runExtended = ( extEnv != nullptr && std::string( extEnv ) == "1" );
	if( runExtended ) {
		TestFuelSprayFlareUps();
	} else {
		std::cout << "[3] Skipping 0.3125 s post-ignition heptane/propane flare-up sweep (RISE_TEST_EXTENDED != 1)" << std::endl;
	}

	std::cout << "\nPhase2CampfireShowcaseGateTest: " << gPassed << " passed, " << gFailed << " failed." << std::endl;
	return gFailed == 0 ? 0 : 1;
}
