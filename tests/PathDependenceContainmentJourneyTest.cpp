//////////////////////////////////////////////////////////////////////
//
//  PathDependenceContainmentJourneyTest.cpp (Cross-Journey J3)
//
//  End-to-end journey verifying Part 0 path-dependence containment
//  across wrapper materials/modifiers (coated_material,
//  composite_material, mix_material, blended_modifier,
//  modifier_stack), ObjectManager::PrepareForRendering(),
//  AutoRasterizer PT fallback, PT (with and without OpenPGL path
//  guiding), and BDPT / VCM / MLT refusal — contrasted with
//  physically-based `osl_ao` (kNone).
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Interfaces/IRayIntersectionModifier.h"
#include "../src/Library/Interfaces/IModifierManager.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Rendering/AutoRasterizer.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Log/Log.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;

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

	IJobPriv* LoadInline( const std::string& text, const char* tag )
	{
		const std::string path = RISE::TestSupport::ScratchPath( std::string( "j3_" ) + tag + ".RISEscene" );
		{
			std::ofstream ofs( path.c_str(), std::ios::binary );
			if( !ofs ) return nullptr;
			ofs << text;
		}
		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) {
			std::remove( path.c_str() );
			return nullptr;
		}
		const bool ok = pJob->LoadAsciiSceneViaCst( path.c_str() );
		std::remove( path.c_str() );
		if( !ok ) {
			safe_release( pJob );
			return nullptr;
		}
		return pJob;
	}

	bool RenderJobFinitePositive( IJobPriv* pJob, double* outMean = nullptr )
	{
		if( !pJob || !pJob->GetRasterizer() ) return false;
		pJob->RemoveRasterizerOutputs();
		CaptureOutput* cap = new CaptureOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J3 capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( cap );
		const bool ok = pJob->Rasterize() && !cap->pixels.empty();
		double sum = 0.0;
		bool allFinite = ok;
		for( const RISEColor& c : cap->pixels ) {
			if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
				allFinite = false;
				break;
			}
			sum += ( c.base.r + c.base.g + c.base.b ) / 3.0;
		}
		const double mean = cap->pixels.empty() ? 0.0 : sum / static_cast<double>( cap->pixels.size() );
		if( outMean ) *outMean = mean;
		safe_release( cap );
		return allFinite && mean > 1e-4;
	}

	std::string BaseScenePrefix()
	{
		return
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth 8\n\theight 8\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 0 3.0\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_white\n\tcolor 0.8 0.8 0.8\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_blue\n\tcolor 0.2 0.4 0.8\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_env\n\tcolor 1 1 1\n}\n\n"
			"sphere_geometry\n{\n\tname geo_sph\n\tradius 0.9\n}\n\n"
			"omni_light\n{\n\tname lgt_key\n\tposition 2 3 4\n\tpower 40\n\tcolor 1 1 1\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
	}

	// -----------------------------------------------------------------
	// 1. Flag forwarding through coated, composite, mix, and modifiers
	// -----------------------------------------------------------------
	void JourneyFlagPropagationThroughWrappers()
	{
		std::cout << "--- Journey 1: GetPathDependence() forwarding through composite/coated/mix/modifiers ---\n";
		const std::string scene = BaseScenePrefix() +
			"expression_painter\n{\n\tname p_lw\n\texpr vec3(osl_layer_weight(0.5, vec3(0,0,0), 0), 0.2, 0.2)\n}\n\n"
			"expression_painter\n{\n\tname p_fres\n\texpr vec3(osl_fresnel(1.5, vec3(0,0,0), 0), 0.3, 0.3)\n}\n\n"
			"expression_painter\n{\n\tname p_cam\n\texpr vec3(osl_is_camera_ray(), 0.2, 0.2)\n}\n\n"
			"expression_painter\n{\n\tname p_back\n\texpr vec3(osl_backfacing(), 0.2, 0.2)\n}\n\n"
			"expression_painter\n{\n\tname p_ao\n\texpr vec3(osl_ao(0.4, 4, vec3(0,0,0), 0), 0.5, 0.5)\n}\n\n"
			"expression_painter\n{\n\tname p_spat\n\texpr vec3(0.5 + 0.3 * sin(u * 6.28), 0.5, 0.5)\n}\n\n"
			"scalar_painter\n{\n\tname sp_spat\n\tpainter p_spat\n}\n\n"
			"scalar_painter\n{\n\tname sp_lw\n\tpainter p_lw\n}\n\n"
			"lambertian_material\n{\n\tname m_base_lw\n\treflectance p_lw\n}\n\n"
			"lambertian_material\n{\n\tname m_base_fres\n\treflectance p_fres\n}\n\n"
			"lambertian_material\n{\n\tname m_base_cam\n\treflectance p_cam\n}\n\n"
			"lambertian_material\n{\n\tname m_base_back\n\treflectance p_back\n}\n\n"
			"lambertian_material\n{\n\tname m_base_ao\n\treflectance p_ao\n}\n\n"
			"lambertian_material\n{\n\tname m_clean\n\treflectance p_white\n}\n\n"
			"coated_material\n{\n\tname m_coated_lw\n\tbase m_base_lw\n\tcoat_ior 1.5\n\tcoat_roughness 0.1\n\tcoat_weight 1.0\n}\n\n"
			"composite_material\n{\n\tname m_comp_cam\n\ttop m_clean\n\tbottom m_base_cam\n\tmax_recursion 4\n\tmax_reflection_recursion 4\n\tmax_refraction_recursion 4\n\tmax_diffuse_recursion 4\n\tmax_translucent_recursion 4\n\tthickness 0.0\n\textinction 0.0\n}\n\n"
			"mix_material\n{\n\tname m_mix_back\n\tchild m_clean 0.5\n\tchild m_base_back 0.5\n}\n\n"
			"randomwalk_sss_material\n{\n\tname m_sss\n\tior 1.3\n\tabsorption 0.1 0.1 0.1\n\tscattering 5 5 5\n\tg 0\n\troughness 0.2\n}\n\n"
			"mix_material\n{\n\tname m_mix_sss_var\n\tchild m_sss sp_spat\n\tchild m_clean 0.5\n}\n\n"
			"relief_modifier\n{\n\tname mod_clean\n\theight sp_spat\n\tscale 0.05\n}\n\n"
			"blended_modifier\n{\n\tname mod_blend_lw\n\tmodifier_a mod_clean\n\tweight sp_lw\n}\n\n"
			"modifier_stack\n{\n\tname mod_stack_lw\n\tmodifier mod_clean\n\tmodifier mod_blend_lw\n}\n\n"
			"standard_object\n{\n\tname obj_sph\n\tgeometry geo_sph\n\tmaterial m_coated_lw\n\tmodifier mod_stack_lw\n}\n\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples 4\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n";

		IJobPriv* pJob = LoadInline( scene, "wrappers" );
		Check( pJob != nullptr, "wrappers scene loads via CST" );
		if( !pJob ) return;

		IMaterialManager* mm = pJob->GetMaterials();
		IModifierManager* modm = pJob->GetModifiers();

		auto flagOf = [&]( const char* name ) -> unsigned int {
			IMaterial* m = mm ? mm->GetItem( name ) : nullptr;
			return m ? m->GetPathDependence() : 0xFFFFu;
		};

		Check( ( flagOf( "m_base_lw" )   & PathDependence::kViewDirection ) != 0u, "osl_layer_weight -> kViewDirection" );
		Check( ( flagOf( "m_base_fres" ) & PathDependence::kViewDirection ) != 0u, "osl_fresnel -> kViewDirection" );
		Check( ( flagOf( "m_base_cam" )  & PathDependence::kCameraRay )     != 0u, "osl_is_camera_ray -> kCameraRay" );
		Check( ( flagOf( "m_base_back" ) & PathDependence::kBackfacing )    != 0u, "osl_backfacing -> kBackfacing" );
		Check( flagOf( "m_base_ao" ) == PathDependence::kNone, "osl_ao control -> kNone (physically based)" );

		Check( ( flagOf( "m_coated_lw" ) & PathDependence::kViewDirection ) != 0u, "coated_material forwards child kViewDirection" );
		Check( ( flagOf( "m_comp_cam" )  & PathDependence::kCameraRay )     != 0u, "composite_material forwards bottom kCameraRay" );
		Check( ( flagOf( "m_mix_back" )  & PathDependence::kBackfacing )    != 0u, "mix_material forwards leaf kBackfacing" );
		Check( ( flagOf( "m_mix_sss_var" ) & PathDependence::kVaryingSSSMix ) != 0u, "spatially varying SSS mix -> kVaryingSSSMix" );

		IRayIntersectionModifier* mb = modm ? modm->GetItem( "mod_blend_lw" ) : nullptr;
		IRayIntersectionModifier* ms = modm ? modm->GetItem( "mod_stack_lw" ) : nullptr;
		Check( mb && ( mb->GetPathDependence() & PathDependence::kViewDirection ) != 0u,
			"blended_modifier forwards weight painter kViewDirection" );
		Check( ms && ( ms->GetPathDependence() & PathDependence::kViewDirection ) != 0u,
			"modifier_stack forwards member kViewDirection" );

		safe_release( pJob );
	}

	// -----------------------------------------------------------------
	// 2. AutoRasterizer routing + PT (with guiding) vs BDPT / VCM / MLT refusal
	// -----------------------------------------------------------------
	void JourneyIntegratorContainment()
	{
		std::cout << "--- Journey 2: AutoRasterizer -> PT, PT/OpenPGL succeeds, BDPT/VCM/MLT refuse ---\n";
		const std::string flaggedGeo = BaseScenePrefix() +
			"expression_painter\n{\n\tname p_lw\n\texpr vec3(0.3 + 0.5 * osl_layer_weight(0.5, vec3(0,0,0), 0), 0.4, 0.5)\n}\n\n"
			"lambertian_material\n{\n\tname m_lw\n\treflectance p_lw\n}\n\n"
			"coated_material\n{\n\tname m_coated\n\tbase m_lw\n\tcoat_ior 1.5\n\tcoat_roughness 0.15\n\tcoat_weight 1.0\n}\n\n"
			"standard_object\n{\n\tname obj_sph\n\tgeometry geo_sph\n\tmaterial m_coated\n}\n\n";

		// 2a. AutoRasterizer resolves to PT and renders cleanly
		{
			const std::string s = flaggedGeo +
				"auto_rasterizer\n{\n\tintegrator auto\n\tsamples 8\n\tpixel_filter box\n\toidn_denoise FALSE\n"
				"\tradiance_map p_env\n\tradiance_scale 1\n\tradiance_background TRUE\n}\n\n";
			IJobPriv* pJob = LoadInline( s, "auto_flagged" );
			Check( pJob != nullptr, "AutoRasterizer flagged scene loads" );
			if( pJob ) {
				double mean = 0.0;
				Check( RenderJobFinitePositive( pJob, &mean ), "AutoRasterizer renders flagged scene cleanly" );
				const AutoRasterizer* autoR = dynamic_cast<const AutoRasterizer*>( pJob->GetRasterizer() );
				Check( autoR && autoR->ResolvedIntegratorName() &&
					std::string( autoR->ResolvedIntegratorName() ) == "pt",
					"AutoRasterizer routes view-dependent scene to PT" );
				safe_release( pJob );
			}
		}

		// 2b. PT with path guiding (if enabled) renders finite positive pixels
		{
			const std::string s = flaggedGeo +
				"pathtracing_pel_rasterizer\n{\n\tsamples 8\n\tpixel_filter box\n\toidn_denoise FALSE\n"
#ifdef RISE_ENABLE_OPENPGL
				"\tpathguiding TRUE\n\tpathguiding_iterations 2\n\tpathguiding_spp 2\n"
#endif
				"\tradiance_map p_env\n\tradiance_scale 1\n\tradiance_background TRUE\n}\n\n";
			IJobPriv* pJob = LoadInline( s, "pt_guiding_flagged" );
			Check( pJob != nullptr, "PT (+guiding) flagged scene loads" );
			if( pJob ) {
				Check( RenderJobFinitePositive( pJob ), "PT (+guiding) renders flagged coated scene finite & positive" );
				safe_release( pJob );
			}
		}

		// 2c. BDPT, VCM, MLT refuse flagged scene cleanly
		const char* const refusingRasters[3][2] = {
			{ "BDPT", "bdpt_pel_rasterizer\n{\n\tsamples 4\n\tmax_eye_depth 6\n\tmax_light_depth 6\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n" },
			{ "VCM",  "vcm_pel_rasterizer\n{\n\tsamples 4\n\tmax_eye_depth 6\n\tmax_light_depth 6\n\tpixel_filter box\n\toidn_denoise FALSE\n}\n\n" },
			{ "MLT",  "mlt_rasterizer\n{\n\tbootstrap_samples 64\n\tchains 8\n\tmutations_per_pixel 4\n\tmax_eye_depth 6\n\tmax_light_depth 6\n\toidn_denoise FALSE\n}\n\n" }
		};
		for( int i = 0; i < 3; ++i ) {
			IJobPriv* pJob = LoadInline( flaggedGeo + refusingRasters[i][1], refusingRasters[i][0] );
			Check( pJob != nullptr, std::string( refusingRasters[i][0] ) + " flagged scene loads before render check" );
			if( pJob ) {
				pJob->RemoveRasterizerOutputs();
				CaptureOutput* cap = new CaptureOutput();
				GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J3 refuse capture" );
				pJob->GetRasterizer()->AddRasterizerOutput( cap );
				const bool ok = pJob->Rasterize();
				// BDPT/VCM fail PreRenderSetup (ok==false); MLT logs refusal and returns early with no output image.
				const bool refused = ( i < 2 ) ? ( !ok && cap->pixels.empty() ) : cap->pixels.empty();
				Check( refused, std::string( refusingRasters[i][0] ) + " refuses view-dependent coated scene cleanly" );
				safe_release( cap );
				safe_release( pJob );
			}
		}

		// 2d. Physically-based osl_ao control IS accepted by BDPT and VCM
		const std::string aoGeo = BaseScenePrefix() +
			"expression_painter\n{\n\tname p_ao\n\texpr vec3(0.4 + 0.4 * osl_ao(0.5, 4, vec3(0,0,0), 0), 0.5, 0.5)\n}\n\n"
			"lambertian_material\n{\n\tname m_ao\n\treflectance p_ao\n}\n\n"
			"standard_object\n{\n\tname obj_sph\n\tgeometry geo_sph\n\tmaterial m_ao\n}\n\n";
		for( int i = 0; i < 2; ++i ) {
			IJobPriv* pJob = LoadInline( aoGeo + refusingRasters[i][1], ( std::string( "ao_" ) + refusingRasters[i][0] ).c_str() );
			Check( pJob != nullptr, std::string( refusingRasters[i][0] ) + " osl_ao control loads" );
			if( pJob ) {
				Check( RenderJobFinitePositive( pJob ),
					std::string( refusingRasters[i][0] ) + " accepts physically-based osl_ao control and renders finite" );
				safe_release( pJob );
			}
		}
	}
}

int main()
{
	std::cout << "=== PathDependenceContainmentJourneyTest (J3) ===\n";
	JourneyFlagPropagationThroughWrappers();
	JourneyIntegratorContainment();
	std::cout << "\n=== J3 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
