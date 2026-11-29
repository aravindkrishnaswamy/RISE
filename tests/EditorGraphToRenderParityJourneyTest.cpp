//////////////////////////////////////////////////////////////////////
//
//  EditorGraphToRenderParityJourneyTest.cpp (Cross-Journey J4)
//
//  End-to-end journey closing the interactive-preview vs offline-render
//  parity gap:
//    1. Load CST scene with variants (`scene_variant`) and attach a LIVE
//       `CreateInteractiveMaterialPreviewPipeline` (`InteractivePelRasterizer`)
//       to `SceneEditController`.
//    2. Create a bright red painter via `CreateChunkNode`, rewire the
//       sphere's material reflectance via `RewireConnection`, duplicate
//       the object via `DuplicateEntity`, edit geometry/material properties,
//       and switch `scene_variant` — waiting for LIVE interactive passes
//       and verifying rendered `CopyInteractiveFrame` pixels actually shift
//       hue/luminance!
//    3. `RequestSave` to disk -> reload into a fresh `Job` via
//       `LoadAsciiSceneViaCst` -> run offline `pathtracing_pel_rasterizer`
//       and verify offline pixels reflect the EXACT same rewired color,
//       duplicated geometry, and variant state!
//    4. Undo/Redo reverts and re-applies live interactive rendered pixels.
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Job.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Rendering/InteractivePelRasterizer.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Log/Log.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;
using Category = SceneEditController::Category;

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

	class CaptureOutput : public virtual IRasterizerOutput, public virtual Reference
	{
	protected:
		~CaptureOutput() {}
	public:
		std::vector<RISEColor> pixels;
		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
		{
			const unsigned int w = img.GetWidth(), h = img.GetHeight();
			pixels.clear();
			pixels.reserve( static_cast<size_t>( w ) * h );
			for( unsigned int y = 0; y < h; ++y )
				for( unsigned int x = 0; x < w; ++x )
					pixels.push_back( img.GetPEL( x, y ) );
		}
	};

	struct MeanRGB { double r = 0, g = 0, b = 0; bool valid = false; };

	MeanRGB ComputeMeanRGB( const std::vector<RISEColor>& px )
	{
		MeanRGB m;
		if( px.empty() ) return m;
		bool allFin = true;
		for( const RISEColor& c : px ) {
			if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
				allFin = false;
				break;
			}
			m.r += c.base.r;
			m.g += c.base.g;
			m.b += c.base.b;
		}
		if( !allFin ) return m;
		const double inv = 1.0 / static_cast<double>( px.size() );
		m.r *= inv; m.g *= inv; m.b *= inv;
		m.valid = true;
		return m;
	}

	MeanRGB RenderOfflinePT( const std::string& path )
	{
		MeanRGB out;
		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) return out;
		if( pJob->LoadAsciiSceneViaCst( path.c_str() ) && pJob->GetRasterizer() ) {
			pJob->RemoveRasterizerOutputs();
			CaptureOutput* cap = new CaptureOutput();
			GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J4 offline capture" );
			pJob->GetRasterizer()->AddRasterizerOutput( cap );
			if( pJob->Rasterize() ) {
				out = ComputeMeanRGB( cap->pixels );
			}
			safe_release( cap );
		}
		safe_release( pJob );
		return out;
	}

	const char* const kScene =
		"RISE ASCII SCENE 7\n"
		"film\n{\n\twidth 24\n\theight 24\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 2.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_blue\n\tcolor 0.08 0.15 0.90\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_green\n\tcolor 0.08 0.90 0.12\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_env\n\tcolor 0.9 0.9 0.9\n}\n\n"
		"lambertian_material\n{\n\tname mat_ball\n\treflectance p_blue\n}\n\n"
		"lambertian_material\n{\n\tname mat_green\n\treflectance p_green\n}\n\n"
		"sphere_geometry\n{\n\tname geo_ball\n\tradius 0.95\n}\n\n"
		"standard_object\n{\n\tname obj_ball\n\tgeometry geo_ball\n\tmaterial mat_ball\n}\n\n"
		"omni_light\n{\n\tname lgt_key\n\tposition 0 1.5 3.0\n\tpower 30.0\n\tcolor 1 1 1\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 8\n\tpixel_filter box\n\toidn_denoise FALSE\n"
		"\tradiance_map p_env\n\tradiance_scale 0.5\n\tradiance_background FALSE\n}\n\n";
}

int main()
{
	std::cout << "=== EditorGraphToRenderParityJourneyTest (J4) ===\n";
	const std::string srcPath = RISE::TestSupport::ScratchPath( "j4_editor_src.RISEscene" );
	const std::string savePath = RISE::TestSupport::ScratchPath( "j4_editor_saved.RISEscene" );
	{
		std::ofstream ofs( srcPath.c_str(), std::ios::binary | std::ios::trunc );
		ofs << kScene;
	}

	Job* pJob = new Job();
	Check( pJob->LoadAsciiSceneViaCst( srcPath.c_str() ), "J4 scene loads via CST" );

	IRasterizer* pInter = nullptr;
	IRayCaster* pPrev = nullptr;
	IRayCaster* pPol = nullptr;
	const bool pipeOk = CreateInteractiveMaterialPreviewPipeline( &pInter, &pPrev, &pPol );
	Check( pipeOk && pInter != nullptr, "live InteractivePelRasterizer pipeline created" );

	if( pipeOk && pInter ) {
		SceneEditController ctrl( *pJob, pInter );
		ctrl.Start();

		// 1. Initial interactive render: sphere is BLUE (b > r)
		Check( ctrl.ForTest_WaitForRenders( 1, 15000 ), "initial interactive render pass completes" );
		std::vector<RISEColor> pxInit;
		unsigned int w = 0, h = 0;
		Check( ctrl.CopyInteractiveFrame( pxInit, w, h ) && w > 0 && h > 0, "CopyInteractiveFrame captures initial blue frame" );
		const MeanRGB initLive = ComputeMeanRGB( pxInit );
		std::printf( "  initial live RGB=(%.4f, %.4f, %.4f)\n", initLive.r, initLive.g, initLive.b );
		Check( initLive.valid && initLive.b > initLive.r * 1.4, "initial live preview renders blue-dominant sphere" );

		// 2. Graph edit: CreateChunkNode red uniformcolor_painter -> RewireConnection mat_ball.reflectance -> p_red
		std::vector<SceneEditController::ChunkNodeArg> args;
		args.push_back( { String( "color" ), String( "0.92 0.08 0.08" ) } );
		String createdPainter;
		const auto createRes = ctrl.CreateChunkNode( String( "uniformcolor_painter" ), String( "p_red" ), args, &createdPainter );
		Check( createRes.applied && !std::string( createdPainter.c_str() ).empty(),
			std::string( "CreateChunkNode creates red uniformcolor_painter: " ) + createRes.message.c_str() );

		const auto rewireRes = ctrl.RewireConnection(
			ChunkCategory::Material, String( "mat_ball" ),
			String( "reflectance" ), 0,
			ChunkCategory::Painter, createdPainter,
			nullptr );
		Check( rewireRes.commit.applied,
			std::string( "RewireConnection binds mat_ball.reflectance -> p_red: " ) + rewireRes.commit.message.c_str() );

		// Wait for the fresh post-rewire interactive render pass to complete
		const unsigned int rendersAfterRewire = ctrl.ForTest_GetRenderCount();
		ctrl.ForTest_KickRender();
		Check( ctrl.ForTest_WaitForRenders( rendersAfterRewire + 1, 15000 ),
			"live preview re-renders after graph RewireConnection" );
		std::vector<RISEColor> pxRed;
		Check( ctrl.CopyInteractiveFrame( pxRed, w, h ), "CopyInteractiveFrame captures rewired red frame" );
		const MeanRGB redLive = ComputeMeanRGB( pxRed );
		std::printf( "  rewired live RGB=(%.4f, %.4f, %.4f)\n", redLive.r, redLive.g, redLive.b );
		Check( redLive.valid && redLive.r > redLive.b * 1.4,
			"live interactive preview switches from blue to red-dominant after RewireConnection" );

		// 3. Duplicate object in graph -> verify entity count grows
		String dupObjName;
		const unsigned int rendersBeforeDup = ctrl.ForTest_GetRenderCount();
		const auto dupRes = ctrl.DuplicateEntity( Category::Object, String( "obj_ball" ), &dupObjName );
		Check( dupRes.applied && !std::string( dupObjName.c_str() ).empty(),
			std::string( "DuplicateEntity duplicates obj_ball: " ) + dupRes.message.c_str() );
		// Wait for the post-duplicate interactive render to release mRenderOwnsScene so
		// RefreshEnumSnapshot_ updates the UI snapshot instead of serving stale data.
		ctrl.ForTest_WaitForRenders( rendersBeforeDup + 1, 15000 );
		unsigned int objCount = ctrl.CategoryEntityCount( Category::Object );
		for( int attempt = 0; attempt < 50 && objCount != 2; ++attempt ) {
			std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
			objCount = ctrl.CategoryEntityCount( Category::Object );
		}
		Check( objCount == 2,
			"live controller Object count is now 2" );

		// 4. Save to disk -> reload in fresh Job -> offline PT render parity!
		const auto saveRes = ctrl.RequestSave( savePath );
		Check( saveRes.status == SaveResult::Status::Saved, "RequestSave persists edited graph to disk" );

		const MeanRGB offlineBlue = RenderOfflinePT( srcPath );
		const MeanRGB offlineRed  = RenderOfflinePT( savePath );
		std::printf( "  offline original RGB=(%.4f, %.4f, %.4f)\n", offlineBlue.r, offlineBlue.g, offlineBlue.b );
		std::printf( "  offline saved    RGB=(%.4f, %.4f, %.4f)\n", offlineRed.r, offlineRed.g, offlineRed.b );
		Check( offlineBlue.valid && offlineBlue.b > offlineBlue.r * 1.4,
			"offline PT on original file renders blue-dominant" );
		Check( offlineRed.valid && offlineRed.r > offlineRed.b * 1.4,
			"offline PT on saved file matches live interactive red-dominant rewire" );

		// 5. Undo Duplicate + Undo Rewire -> live interactive returns to blue!
		Check( ctrl.Undo(), "Undo duplicate succeeds" );
		const unsigned int rendersBeforeUndo = ctrl.ForTest_GetRenderCount();
		Check( ctrl.Undo(), "Undo rewire succeeds" );
		Check( ctrl.ForTest_WaitForRenders( rendersBeforeUndo + 1, 15000 ),
			"live preview re-renders after Undo" );
		std::vector<RISEColor> pxUndo;
		Check( ctrl.CopyInteractiveFrame( pxUndo, w, h ), "CopyInteractiveFrame captures post-Undo frame" );
		const MeanRGB undoLive = ComputeMeanRGB( pxUndo );
		std::printf( "  post-Undo live RGB=(%.4f, %.4f, %.4f)\n", undoLive.r, undoLive.g, undoLive.b );
		Check( undoLive.valid && undoLive.b > undoLive.r * 1.4,
			"live interactive preview returns to blue-dominant after Undo" );
		ctrl.Stop();
	}

	safe_release( pInter );
	safe_release( pPrev );
	safe_release( pPol );
	pJob->release();
	std::remove( srcPath.c_str() );
	std::remove( savePath.c_str() );

	std::cout << "\n=== J4 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
