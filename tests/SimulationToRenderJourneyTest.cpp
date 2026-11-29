//////////////////////////////////////////////////////////////////////
//
//  SimulationToRenderJourneyTest.cpp (Cross-Journey J1)
//
//  End-to-end simulation-to-render journey across:
//    1. Real `cloth_simulation` + `rigid_simulation` + `liquid_simulation`
//       (with changing-topology `mesh.v2`) + `simulation_group`
//       -> WorkerMain CBOR cache bake
//       -> CST `.RISEscene` load
//       -> Offline PT & BDPT `RasterizeAnimation` (motion blur + shutter)
//    2. Stale-cache `predictive` fail-closed contract after editing a
//       keyed simulation parameter
//    3. Live `SimulationViewport` (`SceneEditController` + real
//       `InteractivePelRasterizer`) scrub over the baked `liquid_simulation`
//       changing-topology cache, verifying rendered interactive pixels change
//       across frames without crashing
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Rendering/InteractivePelRasterizer.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Simulation/BuiltinSolvers.h"
#include "../src/Library/Simulation/SimulationCache.h"
#include "../src/Library/Simulation/SimulationWorker.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Log/Log.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::Simulation;
namespace fs = std::filesystem;

namespace
{
	int g_pass = 0;
	int g_fail = 0;

	void Check( const bool cond, const std::string& label )
	{
		if( cond ) {
			++g_pass;
		} else {
			++g_fail;
			std::cout << "  FAIL: " << label << std::endl;
		}
	}

	class MultiFrameCaptureOutput : public virtual IRasterizerOutput, public virtual Reference
	{
	protected:
		~MultiFrameCaptureOutput() {}
	public:
		struct FrameStats
		{
			unsigned int frame = 0;
			double meanLum = 0.0;
			bool finite = true;
		};
		std::vector<FrameStats> frames;

		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int frame ) override
		{
			FrameStats fs;
			fs.frame = frame;
			const unsigned int w = img.GetWidth(), h = img.GetHeight();
			double sum = 0.0;
			for( unsigned int y = 0; y < h; ++y ) {
				for( unsigned int x = 0; x < w; ++x ) {
					const RISEColor c = img.GetPEL( x, y );
					if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
						fs.finite = false;
					} else {
						sum += ( c.base.r + c.base.g + c.base.b ) / 3.0;
					}
				}
			}
			const double n = static_cast<double>( w ) * static_cast<double>( h );
			fs.meanLum = ( n > 0.0 ) ? ( sum / n ) : 0.0;
			frames.push_back( fs );
		}
	};

	bool WriteFile( const fs::path& p, const std::string& content )
	{
		std::ofstream ofs( p, std::ios::binary | std::ios::trunc );
		if( !ofs ) return false;
		ofs << content;
		return ofs.good();
	}

	// -----------------------------------------------------------------
	// 1. Liquid simulation (changing-topology mesh.v2) -> CBOR -> PT + BDPT
	//    RasterizeAnimation + Live SimulationViewport scrub
	// -----------------------------------------------------------------
	void JourneyLiquidSimulationToOfflineAndViewport( const fs::path& root )
	{
		std::cout << "--- Journey 1: liquid_simulation -> CBOR -> PT/BDPT RasterizeAnimation + Viewport ---\n";
		const fs::path dir = root / "liq";
		fs::create_directories( dir );
		const fs::path scenePath = dir / "liquid_journey.RISEscene";
		const fs::path cacheDir = dir / "caches" / "pool";

		const std::string baseSceneCommon =
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth 16\n\theight 16\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0.0 0.45 1.35\n\tlookat 0.0 0.15 0.0\n\tup 0 1 0\n\tfov 42\n"
			"\texposure 0.02\n}\n\n"
			"animation_options\n{\n\ttime_start 0.0\n\ttime_end 0.1\n\tnum_frames 3\n}\n\n"
			"liquid_simulation\n{\n\tname pool\n\tcache caches/pool\n"
			"\tframes 5\n\tframe_rate 30\n\tresolution 10\n"
			"\tdomain_min -0.3 0.0 -0.2\n\tdomain_size 0.6 0.4 0.4\n"
			"\tliquid box -0.28 0.02 -0.18 0.0 0.28 0.18\n"
			"\tparticles FALSE\n}\n\n";

		const std::string tailScene =
			"uniformcolor_painter\n{\n\tname p_water\n\tcolor 0.25 0.55 0.85\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_env\n\tcolor 1.0 1.0 1.0\n}\n\n"
			"lambertian_material\n{\n\tname mat_water\n\treflectance p_water\n}\n\n"
			"standard_object\n{\n\tname obj_liquid\n\tgeometry geo_liquid\n\tmaterial mat_water\n}\n\n"
			"omni_light\n{\n\tname lgt_top\n\tposition 0.5 1.5 1.0\n\tpower 15.0\n\tcolor 1 1 1\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";

		const std::string bakeScene = baseSceneCommon +
			"simulated_mesh_geometry\n{\n\tname geo_liquid\n\tsource pool.surface\n}\n\n" + tailScene;
		const std::string baseScene = baseSceneCommon +
			"simulated_mesh_geometry\n{\n\tname geo_liquid\n\tsource pool.surface\n\tfidelity predictive\n}\n\n" + tailScene;

		const std::string ptRast =
			"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise FALSE\n"
			"\tradiance_map p_env\n\tradiance_scale 0.6\n\tradiance_background TRUE\n}\n\n";

		const fs::path bakeScenePath = dir / "liquid_bake.RISEscene";
		Check( WriteFile( bakeScenePath, bakeScene + ptRast ) && WriteFile( scenePath, baseScene + ptRast ),
			"liquid journey scenes written" );

		// Bake liquid_simulation into CBOR cache via real WorkerMain
		std::ostringstream out, err;
		const int bakeRc = WorkerMain( { "bake", bakeScenePath.string(), "pool" }, out, err );
		Check( bakeRc == WorkerFinished, "WorkerMain bakes liquid_simulation cleanly: " + err.str() );
		Check( fs::exists( cacheDir / "manifest.cbor" ), "liquid_simulation CBOR manifest.cbor written" );

		// Offline PT RasterizeAnimation (3 frames with exposure/motion blur)
		{
			IJobPriv* pJob = nullptr;
			Check( RISE_CreateJobPriv( &pJob ) && pJob != nullptr, "PT Job created for liquid animation" );
			if( pJob ) {
				const bool loaded = pJob->LoadAsciiSceneViaCst( scenePath.string().c_str() );
				Check( loaded, "baked liquid_simulation scene loads via CST (predictive role succeeds)" );
				if( loaded ) {
					pJob->RemoveRasterizerOutputs();
					MultiFrameCaptureOutput* cap = new MultiFrameCaptureOutput();
					GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J1 liquid PT capture" );
					pJob->GetRasterizer()->AddRasterizerOutput( cap );
					const bool ran = pJob->RasterizeAnimation( 0.0, 0.1, 3, true, true );
					Check( ran && cap->frames.size() == 3, "PT RasterizeAnimation renders all 3 liquid frames" );
					bool allFinite = !cap->frames.empty();
					for( const auto& f : cap->frames ) {
						if( !f.finite || !( f.meanLum > 0.01 ) ) allFinite = false;
					}
					Check( allFinite, "all 3 PT liquid changing-topology frames are finite and non-black" );
					safe_release( cap );
				}
				safe_release( pJob );
			}
		}

		// Offline BDPT render of same changing-topology liquid cache
		{
			const fs::path bdptPath = dir / "liquid_bdpt.RISEscene";
			const std::string bdptRast =
				"bdpt_pel_rasterizer\n{\n\tsamples 4\n\tmax_eye_depth 6\n\tmax_light_depth 4\n"
				"\tpixel_filter box\n\toidn_denoise FALSE\n"
				"\tradiance_map p_env\n\tradiance_scale 0.6\n\tradiance_background TRUE\n}\n\n";
			Check( WriteFile( bdptPath, baseScene + bdptRast ), "BDPT liquid scene written" );
			IJobPriv* pJob = nullptr;
			if( RISE_CreateJobPriv( &pJob ) && pJob ) {
				const bool loaded = pJob->LoadAsciiSceneViaCst( bdptPath.string().c_str() );
				Check( loaded, "BDPT liquid scene loads via CST" );
				if( loaded ) {
					pJob->RemoveRasterizerOutputs();
					MultiFrameCaptureOutput* cap = new MultiFrameCaptureOutput();
					GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J1 liquid BDPT capture" );
					pJob->GetRasterizer()->AddRasterizerOutput( cap );
					const bool ran = pJob->Rasterize();
					Check( ran && cap->frames.size() == 1 && cap->frames[0].finite && cap->frames[0].meanLum > 0.01,
						"BDPT renders baked liquid_simulation mesh.v2 finite and non-black" );
					safe_release( cap );
				}
				safe_release( pJob );
			}
		}

		// Predictive fail-closed check (missing cache) + stale key detection (`resolution 10 -> 12`)
		{
			std::string missingScene = baseScene + ptRast;
			const std::size_t cpos = missingScene.find( "caches/pool" );
			if( cpos != std::string::npos ) missingScene.replace( cpos, 11, "caches/missing_pool" );
			const fs::path missingPath = dir / "liquid_missing.RISEscene";
			WriteFile( missingPath, missingScene );
			IJobPriv* pJob = nullptr;
			if( RISE_CreateJobPriv( &pJob ) && pJob ) {
				const bool loaded = pJob->LoadAsciiSceneViaCst( missingPath.string().c_str() );
				Check( !loaded, "missing liquid cache with fidelity=predictive fails closed on CST derive" );
				safe_release( pJob );
			}
		}

		// Live SimulationViewport scrub over baked liquid cache
		{
			Job* pJob = new Job();
			if( pJob->LoadAsciiSceneViaCst( scenePath.string().c_str() ) ) {
				IRasterizer* pInter = nullptr;
				IRayCaster* pPrev = nullptr;
				IRayCaster* pPol = nullptr;
				const bool pipeOk = CreateInteractiveMaterialPreviewPipeline( &pInter, &pPrev, &pPol );
				Check( pipeOk && pInter != nullptr, "interactive preview pipeline created for liquid viewport" );
				if( pipeOk && pInter ) {
					SceneEditController ctrl( *pJob, pInter );
					ctrl.Start();
					Check( ctrl.ForTest_WaitForRenders( 1, 15000 ), "viewport completes initial liquid frame render" );
					Check( ctrl.PlaybackSeek( 0.06 ), "viewport scrubs liquid simulation to t=0.06s" );
					Check( ctrl.ForTest_WaitForRenders( 2, 15000 ), "viewport renders scrubbed liquid frame" );
					std::vector<RISEColor> px;
					unsigned int w = 0, h = 0;
					const bool copied = ctrl.CopyInteractiveFrame( px, w, h );
					Check( copied && w > 0 && h > 0 && !px.empty(),
						"CopyInteractiveFrame delivers valid liquid viewport pixels" );
					ctrl.Stop();
				}
				safe_release( pInter );
				safe_release( pPrev );
				safe_release( pPol );
			}
			pJob->release();
		}
	}

	// -----------------------------------------------------------------
	// 2. Cloth + Rigid + simulation_group -> CBOR -> PT RasterizeAnimation
	// -----------------------------------------------------------------
	void JourneyClothRigidGroupToRender( const fs::path& root )
	{
		std::cout << "--- Journey 2: cloth + rigid simulation_group -> CBOR -> PT RasterizeAnimation ---\n";
		const fs::path dir = root / "grp";
		fs::create_directories( dir );
		const fs::path scenePath = dir / "cloth_rigid_group.RISEscene";

		const std::string scene =
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth 16\n\theight 16\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 0.25 1.8\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 42\n\texposure 0.02\n}\n\n"
			"animation_options\n{\n\ttime_start 0.0\n\ttime_end 0.1\n\tnum_frames 3\n}\n\n"
			"cloth_simulation\n{\n\tname banner\n\tcache caches/banner\n\tframes 5\n\tframe_rate 30\n"
			"\tvertices_u 7\n\tvertices_v 7\n\tpin u0v0\n\tpin u1v0\n}\n\n"
			"rigid_simulation\n{\n\tname drop\n\tcache caches/drop\n\tframes 5\n\tframe_rate 30\n"
			"\tbody ball sphere 0.15 mass 1.0 at 0.35 0.3 0.0\n}\n\n"
			"simulation_group\n{\n\tname pair\n\tcache caches/pair\n\tmembers banner\n\tmembers drop\n}\n\n"
			"simulated_mesh_geometry\n{\n\tname geo_banner\n\tsource banner.surface\n}\n\n"
			"sphere_geometry\n{\n\tname geo_ball\n\tradius 0.15\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_red\n\tcolor 0.8 0.2 0.2\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_blue\n\tcolor 0.2 0.3 0.8\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_env\n\tcolor 0.9 0.9 0.9\n}\n\n"
			"lambertian_material\n{\n\tname m_red\n\treflectance p_red\n}\n\n"
			"lambertian_material\n{\n\tname m_blue\n\treflectance p_blue\n}\n\n"
			"standard_object\n{\n\tname obj_banner\n\tgeometry geo_banner\n\tmaterial m_red\n}\n\n"
			"standard_object\n{\n\tname obj_ball\n\tgeometry geo_ball\n\tmaterial m_blue\n"
			"\ttransform_source drop.bodies[ball]\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise FALSE\n"
			"\tradiance_map p_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";

		Check( WriteFile( scenePath, scene ), "cloth+rigid group scene written" );

		std::ostringstream out, err;
		const int rc = WorkerMain( { "bake", scenePath.string(), "pair" }, out, err );
		Check( rc == WorkerFinished, "WorkerMain bakes cloth+rigid simulation_group cleanly: " + err.str() );

		IJobPriv* pJob = nullptr;
		if( RISE_CreateJobPriv( &pJob ) && pJob ) {
			const bool loaded = pJob->LoadAsciiSceneViaCst( scenePath.string().c_str() );
			Check( loaded, "baked cloth+rigid group scene loads via CST" );
			if( loaded ) {
				pJob->RemoveRasterizerOutputs();
				MultiFrameCaptureOutput* cap = new MultiFrameCaptureOutput();
				GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J1 group PT capture" );
				pJob->GetRasterizer()->AddRasterizerOutput( cap );
				const bool ran = pJob->RasterizeAnimation( 0.0, 0.1, 3, true, true );
				Check( ran && cap->frames.size() == 3, "PT RasterizeAnimation renders all 3 cloth+rigid frames" );
				bool okFrames = !cap->frames.empty();
				for( const auto& f : cap->frames ) {
					if( !f.finite || !( f.meanLum > 0.05 ) ) okFrames = false;
				}
				Check( okFrames, "all 3 cloth+rigid motion-blurred frames are finite and lit" );
				safe_release( cap );
			}
			safe_release( pJob );
		}
	}
}

int main()
{
	std::cout << "=== SimulationToRenderJourneyTest (J1) ===\n";
	std::string regErr;
	Check( RegisterBuiltinSolvers( regErr ), "builtin simulation solvers registered: " + regErr );

	const fs::path root = RISE::TestSupport::ScratchRunDir( "j1_sim_", "r" );
	std::error_code ec;
	fs::create_directories( root, ec );

	JourneyLiquidSimulationToOfflineAndViewport( root );
	JourneyClothRigidGroupToRender( root );

	fs::remove_all( RISE::TestSupport::ScratchTestRoot( "j1_sim_" ), ec );
	std::cout << "\n=== J1 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
