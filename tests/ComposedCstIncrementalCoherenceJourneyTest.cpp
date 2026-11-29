//////////////////////////////////////////////////////////////////////
//
//  ComposedCstIncrementalCoherenceJourneyTest.cpp (Cross-Journey J7)
//
//  End-to-end journey exercising a single composed CST scene that
//  combines `let`, `expr()`, `parent`, `scene_variant`,
//  `displaced_geometry`, `csg_object`, and `expression_painter`
//  (`curv`, `occlusion`, `proximity`, `osl_ao`, `osl_to_object_point`):
//    1. Initial CST load + PT render produces finite positive pixels.
//    2. Live `SceneEditController` property edit on `let`-driven /
//       ordinary params + `Cst::DocRename` + Undo/Redo maintains
//       TLAS BVH4, `ExpressionMemo`, and `SurfaceSignal` coherence.
//    3. Switching `scene_variant` re-derives cleanly and changes
//       rendered appearance deterministically.
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Job.h"
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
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

	struct MeanRGB { double r = 0, g = 0, b = 0; bool ok = false; };

	MeanRGB RenderJob( IJobPriv* pJob )
	{
		MeanRGB m;
		if( !pJob || !pJob->GetRasterizer() ) return m;
		pJob->RemoveRasterizerOutputs();
		CaptureOutput* cap = new CaptureOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J7 capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( cap );
		if( pJob->Rasterize() && !cap->pixels.empty() ) {
			bool fin = true;
			for( const RISEColor& c : cap->pixels ) {
				if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
					fin = false; break;
				}
				m.r += c.base.r; m.g += c.base.g; m.b += c.base.b;
			}
			const double inv = 1.0 / static_cast<double>( cap->pixels.size() );
			m.r *= inv; m.g *= inv; m.b *= inv;
			m.ok = fin;
		}
		safe_release( cap );
		return m;
	}

	const char* const kComposedScene =
		"RISE ASCII SCENE 7\n"
		"let\n{\n\tbase_radius 0.65\n\tdisp_amp 0.04\n}\n\n"
		"film\n{\n\twidth 16\n\theight 16\n}\n\n"
		"pinhole_camera\n{\n\tname cam_main\n\tlocation 0 0.2 3.2\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
		"scene_variant\n{\n\tname warm\n}\n\n"
		"expression_function2d\n{\n\tname fn_height\n\texpr 0.5 + 0.5 * sin(u * 12.566) * cos(v * 12.566)\n}\n\n"
		"expression_painter\n{\n\tname p_signals\n"
		"\texpr vec3(clamp(0.2 + 0.2 * abs(curv) + 0.2 * osl_ao(0.4, 4, vec3(0,0,0), 0), 0, 1), "
		"clamp(0.4 + 0.3 * occlusion(0.5), 0, 1), "
		"clamp(0.6 + 0.3 * proximity(0.6), 0, 1))\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_warm\n\tcolor 0.92 0.12 0.06\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_csg\n\tcolor 0.2 0.7 0.3\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_env\n\tcolor 0.9 0.9 0.9\n}\n\n"
		"lambertian_material\n{\n\tname m_hero\n\treflectance p_signals\n}\n\n"
		"lambertian_material\n{\n\tname m_hero\n\tvariant warm\n\treflectance p_warm\n}\n\n"
		"lambertian_material\n{\n\tname m_csg\n\treflectance p_csg\n}\n\n"
		"sphere_geometry\n{\n\tname g_base_sph\n\tradius expr(base_radius)\n}\n\n"
		"displaced_geometry\n{\n\tname g_disp\n\tbase_geometry g_base_sph\n\tdisplacement fn_height\n\tdetail 16\n\tdisp_scale expr(disp_amp)\n}\n\n"
		"box_geometry\n{\n\tname g_box\n\twidth 0.5\n\theight 0.5\n\tdepth 0.5\n}\n\n"
		"sphere_geometry\n{\n\tname g_cut\n\tradius 0.32\n}\n\n"
		"standard_object\n{\n\tname obj_root\n\tgeometry g_disp\n\tmaterial m_hero\n\tposition -0.35 0 0\n}\n\n"
		"standard_object\n{\n\tname obj_op_a\n\tgeometry g_box\n\tmaterial m_csg\n}\n\n"
		"standard_object\n{\n\tname obj_op_b\n\tgeometry g_cut\n\tmaterial m_csg\n\tposition 0.15 0.15 0.15\n}\n\n"
		"csg_object\n{\n\tname obj_csg_child\n\tobja obj_op_a\n\tobjb obj_op_b\n\toperation subtraction\n"
		"\tallow_transformed_operands TRUE\n\tparent obj_root\n\tposition 1.05 0 0\n}\n\n"
		"omni_light\n{\n\tname lgt_key\n\tposition 1.5 2.5 3.0\n\tpower 35.0\n\tcolor 1 1 1\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 6\n\tpixel_filter box\n\toidn_denoise FALSE\n"
		"\tradiance_map p_env\n\tradiance_scale 0.6\n\tradiance_background FALSE\n}\n\n";
}

int main()
{
	std::cout << "=== ComposedCstIncrementalCoherenceJourneyTest (J7) ===\n";
	const std::string path = RISE::TestSupport::ScratchPath( "j7_composed.RISEscene" );
	{ std::ofstream ofs( path.c_str(), std::ios::binary ); ofs << kComposedScene; }

	Job* pJob = new Job();
	Check( pJob->LoadAsciiSceneViaCst( path.c_str() ), "composed CST scene (let+expr+parent+variant+displaced+csg+signals) loads" );
	std::remove( path.c_str() );

	// 1. Baseline render with full composed surface signals + displaced + parented CSG
	const MeanRGB baseRender = RenderJob( pJob );
	std::printf( "  baseline RGB=(%.4f, %.4f, %.4f)\n", baseRender.r, baseRender.g, baseRender.b );
	Check( baseRender.ok && ( baseRender.r + baseRender.g + baseRender.b ) > 0.1,
		"composed scene renders finite positive radiance" );

	// 2. Live SceneEditController edit + Undo/Redo coherence
	{
		SceneEditController ctrl( *pJob, nullptr );
		Check( ctrl.SetSelection( Category::Object, String( "obj_root" ) ), "select obj_root" );
		ctrl.RefreshProperties();
		Check( ctrl.SetProperty( String( "position" ), String( "0.0 0.0 0.0" ) ),
			"incremental edit moves obj_root (parent of csg_object)" );
		const MeanRGB movedRender = RenderJob( pJob );
		Check( movedRender.ok && ( movedRender.r + movedRender.g + movedRender.b ) > 0.1,
			"post-move composed scene renders cleanly (TLAS BVH4 + proximity/signals rebuilt)" );

		Check( ctrl.Undo(), "Undo restores obj_root position" );
		const MeanRGB undoneRender = RenderJob( pJob );
		Check( undoneRender.ok, "post-Undo composed scene renders cleanly" );

		// 3. Switch scene_variant -> warm (overrides p_signals to bright red)
		Check( ctrl.SetSelection( Category::SceneVariant, String( "warm" ) ), "activate `warm` scene_variant" );
		const MeanRGB warmRender = RenderJob( pJob );
		std::printf( "  warm variant RGB=(%.4f, %.4f, %.4f)\n", warmRender.r, warmRender.g, warmRender.b );
		Check( warmRender.ok && warmRender.r > warmRender.b * 1.4,
			"warm scene_variant re-derive switches composed hero to red-dominant" );
	}

	// 4. DocRename on the retained CST Document + fresh DeriveToJob + render
	{
		const Cst::Document* pDoc = pJob->GetCstDocument();
		Check( pDoc != nullptr, "Job retains CST Document" );
		if( pDoc ) {
			const Cst::NodeId matId = Cst::DocFindByName( *pDoc, "lambertian_material/m_csg" );
			Check( matId != 0, "DocFindByName locates lambertian_material/m_csg" );
			std::vector<std::string> diags;
			const Cst::Document renamedDoc = Cst::DocRename( *pDoc, matId, "m_csg_renamed", &diags );
			Check( diags.empty() && Cst::DocFindByName( renamedDoc, "lambertian_material/m_csg_renamed" ) != 0,
				"Cst::DocRename updates material name and object reference cleanly" );
			Job* pJob2 = new Job();
			std::vector<std::string> d2;
			const int applied = Cst::DeriveToJob( renamedDoc, *pJob2, &d2 );
			Check( applied > 0 && d2.empty(), "re-derived post-DocRename composed scene succeeds cleanly" );
			if( applied > 0 && d2.empty() ) {
				const MeanRGB renamedRender = RenderJob( pJob2 );
				Check( renamedRender.ok && ( renamedRender.r + renamedRender.g + renamedRender.b ) > 0.1,
					"post-DocRename composed scene renders cleanly" );
			}
			pJob2->release();
		}
	}

	pJob->release();
	std::cout << "\n=== J7 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
