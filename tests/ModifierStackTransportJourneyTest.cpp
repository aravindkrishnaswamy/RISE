//////////////////////////////////////////////////////////////////////
//
//  ModifierStackTransportJourneyTest.cpp (Cross-Journey J9)
//
//  End-to-end modifier composition + subsurface mix + denoising journey:
//    1. modifier_stack (relief_modifier + glint_modifier) and
//       blended_modifier (relief_modifier <-> glint_modifier) perturbing
//       surface normals on GGX + constant-weight mix_material (SSS + diffuse).
//    2. Transport parity across PT Pel, PT Spectral HWSS, and BDPT Pel.
//    3. Measurable shading difference against unmodified control geometry.
//    4. Live OIDN albedo/normal guide denoising pass on the stacked scene.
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
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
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

	// OIDN-DENOISED-OK: J9 explicitly exercises OIDN albedo/normal guide denoising on stacked and blended modifiers
	class CaptureOutput : public virtual IRasterizerOutput, public virtual Reference
	{
	protected:
		~CaptureOutput() {}
	public:
		std::vector<RISEColor> pixels;
		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
		{
			const unsigned int w = img.GetWidth();
			const unsigned int h = img.GetHeight();
			pixels.clear();
			pixels.reserve( static_cast<size_t>( w ) * h );
			for( unsigned int y = 0; y < h; ++y ) {
				for( unsigned int x = 0; x < w; ++x ) {
					pixels.push_back( img.GetPEL( x, y ) );
				}
			}
		}
	};

	struct RenderResult
	{
		bool ok = false;
		double lum = 0.0;
		std::vector<RISEColor> pixels;
	};

	RenderResult RenderInline( const std::string& sceneText, const char* tag )
	{
		RenderResult out;
		const std::string path = RISE::TestSupport::ScratchPath( std::string( "j9_" ) + tag + ".RISEscene" );
		{
			std::ofstream ofs( path.c_str(), std::ios::binary );
			if( !ofs ) return out;
			ofs << sceneText;
		}

		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) {
			std::remove( path.c_str() );
			return out;
		}

		const bool loaded = pJob->LoadAsciiSceneViaCst( path.c_str() );
		std::remove( path.c_str() );
		if( !loaded || !pJob->GetRasterizer() ) {
			safe_release( pJob );
			return out;
		}

		pJob->RemoveRasterizerOutputs();
		CaptureOutput* cap = new CaptureOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J9 capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( cap );

		if( pJob->Rasterize() && !cap->pixels.empty() ) {
			bool finite = true;
			double sum = 0.0;
			for( const RISEColor& c : cap->pixels ) {
				if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
					finite = false;
					break;
				}
				sum += ( c.base.r + c.base.g + c.base.b ) / 3.0;
			}
			out.ok = finite;
			out.lum = sum / static_cast<double>( cap->pixels.size() );
			out.pixels = cap->pixels;
		}

		safe_release( cap );
		safe_release( pJob );
		return out;
	}

	double MeanAbsDiff( const std::vector<RISEColor>& a, const std::vector<RISEColor>& b )
	{
		if( a.size() != b.size() || a.empty() ) return 0.0;
		double s = 0.0;
		for( size_t i = 0; i < a.size(); ++i ) {
			s += std::fabs( a[i].base.r - b[i].base.r )
			   + std::fabs( a[i].base.g - b[i].base.g )
			   + std::fabs( a[i].base.b - b[i].base.b );
		}
		return s / static_cast<double>( a.size() * 3 );
	}

	std::string BuildSceneBody( bool withModifiers )
	{
		std::ostringstream os;
		os << "RISE ASCII SCENE 7\n"
		   << "film\n{\n\twidth 16\n\theight 16\n}\n\n"
		   << "pinhole_camera\n{\n\tlocation 0 0.5 3.2\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 38\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname p_env\n\tcolor 0.25 0.25 0.28\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname p_diff\n\tcolor 0.65 0.35 0.25\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname p_spec\n\tcolor 0.90 0.90 0.90\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname p_black\n\tcolor 0.05 0.05 0.05\n}\n\n"
		   << "expression_painter\n{\n\tname p_height\n\texpr vec3(0.5 + 0.5 * sin(P.x * 18.0) * cos(P.y * 18.0), 0.5, 0.5)\n}\n\n"
		   << "scalar_painter\n{\n\tname sp_height\n\tpainter p_height\n}\n\n"
		   << "ggx_material\n{\n\tname m_ggx\n\trd p_black\n\trs p_spec\n\talphax 0.08\n\talphay 0.08\n\tior 1.5\n\textinction 0.0\n}\n\n"
		   << "lambertian_material\n{\n\tname m_diff\n\treflectance p_diff\n}\n\n"
		   << "randomwalk_sss_material\n{\n\tname m_sss\n\tior 1.35\n\tabsorption 0.2 0.5 0.8\n\tscattering 4.0 4.0 4.0\n\tg 0.0\n\troughness 0.2\n}\n\n"
		   << "mix_material\n{\n\tname m_mix_sss\n\tchild m_sss 0.5\n\tchild m_diff 0.5\n}\n\n"
		   << "relief_modifier\n{\n\tname mod_relief\n\theight sp_height\n\tscale 0.12\n}\n\n"
		   << "glint_modifier\n{\n\tname mod_glint\n\tdensity 6000\n\tcoverage 0.35\n\tfill 0.65\n\tspread 0.12\n\tscale 1.0 1.0 1.0\n\tseed 17\n}\n\n"
		   << "modifier_stack\n{\n\tname mod_stack\n\tmodifier mod_relief\n\tmodifier mod_glint\n}\n\n"
		   << "blended_modifier\n{\n\tname mod_blend\n\tmodifier_a mod_relief\n\tmodifier_b mod_glint\n\tweight 0.5\n}\n\n"
		   << "sphere_geometry\n{\n\tname g_sph\n\tradius 0.62\n}\n\n"
		   << "standard_object\n{\n\tname o_left\n\tgeometry g_sph\n\tmaterial m_ggx\n\tposition -0.72 0.0 0.0\n";
		if( withModifiers ) os << "\tmodifier mod_stack\n";
		os << "}\n\n"
		   << "standard_object\n{\n\tname o_right\n\tgeometry g_sph\n\tmaterial m_mix_sss\n\tposition 0.72 0.0 0.0\n";
		if( withModifiers ) os << "\tmodifier mod_blend\n";
		os << "}\n\n"
		   << "omni_light\n{\n\tname l_key\n\tposition 1.8 2.4 2.8\n\tpower 45.0\n\tcolor 1.0 0.96 0.90\n}\n\n"
		   << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
		return os.str();
	}
}

int main()
{
	std::cout << "=== ModifierStackTransportJourneyTest (J9) ===\n";
	const std::string modBody  = BuildSceneBody( true );
	const std::string flatBody = BuildSceneBody( false );

	const std::string ptPelRast =
		"pathtracing_pel_rasterizer\n{\n\tsamples 16\n\tpixel_filter box\n\toidn_denoise FALSE\n"
		"\tradiance_map p_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
	const std::string ptHwssRast =
		"pathtracing_spectral_rasterizer\n{\n\tsamples 16\n\tnum_wavelengths 64\n\thwss TRUE\n\tpixel_filter box\n\toidn_denoise FALSE\n"
		"\tradiance_map p_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
	const std::string bdptPelRast =
		"bdpt_pel_rasterizer\n{\n\tsamples 16\n\tmax_eye_depth 6\n\tmax_light_depth 4\n\tpixel_filter box\n\toidn_denoise FALSE\n"
		"\tradiance_map p_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";

	const RenderResult ptMod  = RenderInline( modBody + ptPelRast, "pt_mod" );
	const RenderResult ptFlat = RenderInline( flatBody + ptPelRast, "pt_flat" );
	const RenderResult ptHwss = RenderInline( modBody + ptHwssRast, "pt_hwss" );
	const RenderResult bdpt   = RenderInline( modBody + bdptPelRast, "bdpt_mod" );

	const double diffModVsFlat = MeanAbsDiff( ptMod.pixels, ptFlat.pixels );
	std::printf( "  PT_Pel  mod=%.4f  flat=%.4f  MAD=%.5f\n", ptMod.lum, ptFlat.lum, diffModVsFlat );
	std::printf( "  PT_HWSS mod=%.4f\n", ptHwss.lum );
	std::printf( "  BDPT    mod=%.4f\n", bdpt.lum );

	Check( ptMod.ok && ptMod.lum > 0.10, "PT Pel with modifier_stack + blended_modifier renders finite & lit" );
	Check( ptFlat.ok && ptFlat.lum > 0.10, "PT Pel unmodified control renders finite & lit" );
	Check( diffModVsFlat > 0.002, "stacked/blended relief+glint modifiers measurably perturb surface shading" );
	Check( ptHwss.ok && ptHwss.lum > 0.10, "PT Spectral HWSS renders stacked/blended modifiers + SSS mix finite & lit" );
	Check( bdpt.ok && bdpt.lum > 0.10, "BDPT Pel renders stacked/blended modifiers + constant-weight SSS mix finite & lit" );

	if( ptMod.lum > 0.0 ) {
		const double rHwss = ptHwss.lum / ptMod.lum;
		const double rBdpt = bdpt.lum / ptMod.lum;
		Check( rHwss > 0.75 && rHwss < 1.33, "PT HWSS agrees with PT Pel on modified + SSS mix scene" );
		Check( rBdpt > 0.72 && rBdpt < 1.38, "BDPT Pel agrees with PT Pel on modified + SSS mix scene" );
	}

	// OIDN denoising pass with albedo + normal guides populated through modifier_stack/blended_modifier
	const std::string oidnRast =
		"pathtracing_pel_rasterizer\n{\n\tsamples 8\n\tpixel_filter box\n\toidn_denoise TRUE\n"
		"\tradiance_map p_env\n\tradiance_scale 1.0\n\tradiance_background TRUE\n}\n\n";
	const RenderResult ptOidn = RenderInline( modBody + oidnRast, "pt_oidn" );
	std::printf( "  PT_OIDN mod=%.4f\n", ptOidn.lum );
	Check( ptOidn.ok && ptOidn.lum > 0.10, "OIDN guide-assisted denoising succeeds cleanly on stacked/blended modifiers" );

	std::cout << "\n=== J9 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
