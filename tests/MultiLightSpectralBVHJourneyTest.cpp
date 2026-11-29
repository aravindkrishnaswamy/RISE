//////////////////////////////////////////////////////////////////////
//
//  MultiLightSpectralBVHJourneyTest.cpp (Cross-Journey J8)
//
//  End-to-end multi-light + LightBVH + spectral dispersion journey:
//  >8 heterogeneous lights (omni_light, spot_light, rect_light,
//  hosek_wilkie_skylight) illuminating diffuse, GGX, and Sellmeier
//  dispersive glass across PT (Pel, NM, HWSS) with light_bvh TRUE vs
//  FALSE parity, plus BDPT and VCM energy agreement.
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

	struct Stats
	{
		bool ok = false;
		double r = 0.0, g = 0.0, b = 0.0, lum = 0.0;
	};

	Stats RenderInline( const std::string& sceneText, const char* tag )
	{
		Stats out;
		const std::string path = RISE::TestSupport::ScratchPath( std::string( "j8_" ) + tag + ".RISEscene" );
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
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J8 capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( cap );

		if( pJob->Rasterize() && !cap->pixels.empty() ) {
			bool finite = true;
			double sr = 0.0, sg = 0.0, sb = 0.0;
			for( const RISEColor& c : cap->pixels ) {
				if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
					finite = false;
					break;
				}
				sr += c.base.r;
				sg += c.base.g;
				sb += c.base.b;
			}
			const double inv = 1.0 / static_cast<double>( cap->pixels.size() );
			out.r = sr * inv;
			out.g = sg * inv;
			out.b = sb * inv;
			out.lum = ( out.r + out.g + out.b ) / 3.0;
			out.ok = finite;
		}

		safe_release( cap );
		safe_release( pJob );
		return out;
	}

	// 11 heterogeneous lights (4 omni, 3 spot, 3 rect_light, 1 hosek_wilkie_skylight)
	// so LightBVH constructs a genuine multi-level hierarchy across analytic + area + sky emitters.
	std::string MultiLightSceneBody()
	{
		return
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth 12\n\theight 12\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 1.4 4.2\n\tlookat 0 0.2 0\n\tup 0 1 0\n\tfov 42\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_floor\n\tcolor 0.62 0.60 0.58\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_ggx_d\n\tcolor 0.20 0.28 0.45\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_ggx_s\n\tcolor 0.85 0.82 0.78\n}\n\n"
			"scalar_painter\n{\n\tname ior_bk7\n\tsellmeier 1.03961212 0.231792344 1.01046945 0.00600069867 0.0200179144 103.560653\n}\n\n"
			"lambertian_material\n{\n\tname m_floor\n\treflectance p_floor\n}\n\n"
			"ggx_material\n{\n\tname m_ggx\n\trd p_ggx_d\n\trs p_ggx_s\n\talphax 0.16\n\talphay 0.22\n\tior 1.5\n\textinction 0.0\n}\n\n"
			"dielectric_material\n{\n\tname m_glass\n\ttau 0.96\n\tior ior_bk7\n\tscattering 100000\n}\n\n"
			"clippedplane_geometry\n{\n\tname g_floor\n\tpta -4 -0.6 -4\n\tptb 4 -0.6 -4\n\tptc 4 -0.6 4\n\tptd -4 -0.6 4\n\tdoublesided TRUE\n}\n\n"
			"sphere_geometry\n{\n\tname g_sph\n\tradius 0.55\n}\n\n"
			"standard_object\n{\n\tname o_floor\n\tgeometry g_floor\n\tmaterial m_floor\n}\n\n"
			"standard_object\n{\n\tname o_ggx\n\tgeometry g_sph\n\tmaterial m_ggx\n\tposition -0.8 0.0 0.0\n}\n\n"
			"standard_object\n{\n\tname o_glass\n\tgeometry g_sph\n\tmaterial m_glass\n\tposition 0.8 0.0 0.0\n}\n\n"
			// 4 omni lights
			"omni_light\n{\n\tname l_omni_1\n\tposition -2.2 2.4 1.5\n\tpower 8.0\n\tcolor 1.0 0.85 0.70\n}\n\n"
			"omni_light\n{\n\tname l_omni_2\n\tposition 2.2 2.4 1.5\n\tpower 8.0\n\tcolor 0.75 0.88 1.0\n}\n\n"
			"omni_light\n{\n\tname l_omni_3\n\tposition -1.5 2.0 -1.8\n\tpower 6.0\n\tcolor 0.95 0.95 0.90\n}\n\n"
			"omni_light\n{\n\tname l_omni_4\n\tposition 1.5 2.0 -1.8\n\tpower 6.0\n\tcolor 0.90 0.95 1.0\n}\n\n"
			// 3 spot lights
			"spot_light\n{\n\tname l_spot_1\n\tposition -2.0 3.0 0.5\n\ttarget -0.8 0.0 0.0\n\tpower 14.0\n\tinner 18\n\touter 35\n\tcolor 1.0 0.92 0.80\n}\n\n"
			"spot_light\n{\n\tname l_spot_2\n\tposition 2.0 3.0 0.5\n\ttarget 0.8 0.0 0.0\n\tpower 14.0\n\tinner 18\n\touter 35\n\tcolor 0.82 0.92 1.0\n}\n\n"
			"spot_light\n{\n\tname l_spot_3\n\tposition 0.0 3.2 2.2\n\ttarget 0.0 -0.2 0.0\n\tpower 10.0\n\tinner 20\n\touter 40\n\tcolor 1.0 1.0 1.0\n}\n\n"
			// 3 rect area lights
			"rect_light\n{\n\tname l_rect_1\n\tcenter -1.8 2.6 0.0\n\tsize 0.8 0.8\n\tfacing 0 -1 0\n\texitance 6.0\n\tcolor 1.0 0.95 0.90\n}\n\n"
			"rect_light\n{\n\tname l_rect_2\n\tcenter 0.0 2.8 -0.8\n\tsize 0.9 0.7\n\tfacing 0 -1 0.3\n\texitance 6.0\n\tcolor 0.92 0.96 1.0\n}\n\n"
			"rect_light\n{\n\tname l_rect_3\n\tcenter 1.8 2.6 0.0\n\tsize 0.8 0.8\n\tfacing 0 -1 0\n\texitance 6.0\n\tcolor 0.98 0.94 0.88\n}\n\n"
			// Physical sky + sun
			"hosek_wilkie_skylight\n{\n\tsolar_elevation 35\n\tsolar_azimuth 40\n\tturbidity 2.5\n\tground_albedo 0.2 0.2 0.2\n"
			"\tsky_intensity_scale 0.05\n\tsun_intensity_scale 0.02\n\tcreate_sun TRUE\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";
	}
}

int main()
{
	std::cout << "=== MultiLightSpectralBVHJourneyTest (J8) ===\n";
	const std::string body = MultiLightSceneBody();

	// 1. PT Pel: LightBVH ON vs OFF unbiased parity
	const Stats ptPelBvhOn = RenderInline( body +
		"pathtracing_pel_rasterizer\n{\n\tsamples 32\n\tpixel_filter box\n\toidn_denoise FALSE\n\tlight_bvh TRUE\n}\n\n",
		"pt_pel_bvh_on" );
	const Stats ptPelBvhOff = RenderInline( body +
		"pathtracing_pel_rasterizer\n{\n\tsamples 32\n\tpixel_filter box\n\toidn_denoise FALSE\n\tlight_bvh FALSE\n}\n\n",
		"pt_pel_bvh_off" );
	std::printf( "  PT_Pel  BVH=ON  lum=%.4f (%.4f, %.4f, %.4f)\n", ptPelBvhOn.lum, ptPelBvhOn.r, ptPelBvhOn.g, ptPelBvhOn.b );
	std::printf( "  PT_Pel  BVH=OFF lum=%.4f (%.4f, %.4f, %.4f)\n", ptPelBvhOff.lum, ptPelBvhOff.r, ptPelBvhOff.g, ptPelBvhOff.b );
	Check( ptPelBvhOn.ok && ptPelBvhOn.lum > 0.05, "PT Pel (LightBVH ON) renders finite & lit" );
	Check( ptPelBvhOff.ok && ptPelBvhOff.lum > 0.05, "PT Pel (LightBVH OFF) renders finite & lit" );
	if( ptPelBvhOff.lum > 0.0 ) {
		const double ratio = ptPelBvhOn.lum / ptPelBvhOff.lum;
		Check( ratio > 0.78 && ratio < 1.28, "PT Pel LightBVH ON vs OFF energy parity within MC tolerance" );
	}

	// 2. PT Spectral NM & HWSS (with Sellmeier BK7 dispersion + 11 lights): BVH ON vs OFF
	const Stats ptNmBvhOn = RenderInline( body +
		"pathtracing_spectral_rasterizer\n{\n\tsamples 16\n\tnum_wavelengths 64\n\thwss FALSE\n\tpixel_filter box\n\toidn_denoise FALSE\n\tlight_bvh TRUE\n}\n\n",
		"pt_nm_bvh_on" );
	const Stats ptHwssBvhOn = RenderInline( body +
		"pathtracing_spectral_rasterizer\n{\n\tsamples 16\n\tnum_wavelengths 64\n\thwss TRUE\n\tpixel_filter box\n\toidn_denoise FALSE\n\tlight_bvh TRUE\n}\n\n",
		"pt_hwss_bvh_on" );
	const Stats ptHwssBvhOff = RenderInline( body +
		"pathtracing_spectral_rasterizer\n{\n\tsamples 16\n\tnum_wavelengths 64\n\thwss TRUE\n\tpixel_filter box\n\toidn_denoise FALSE\n\tlight_bvh FALSE\n}\n\n",
		"pt_hwss_bvh_off" );
	std::printf( "  PT_NM   BVH=ON  lum=%.4f\n", ptNmBvhOn.lum );
	std::printf( "  PT_HWSS BVH=ON  lum=%.4f\n", ptHwssBvhOn.lum );
	std::printf( "  PT_HWSS BVH=OFF lum=%.4f\n", ptHwssBvhOff.lum );
	Check( ptNmBvhOn.ok && ptNmBvhOn.lum > 0.05, "PT Spectral NM (LightBVH ON) renders finite & lit" );
	Check( ptHwssBvhOn.ok && ptHwssBvhOn.lum > 0.05, "PT Spectral HWSS (LightBVH ON) renders finite & lit" );
	Check( ptHwssBvhOff.ok && ptHwssBvhOff.lum > 0.05, "PT Spectral HWSS (LightBVH OFF) renders finite & lit" );
	if( ptHwssBvhOff.lum > 0.0 ) {
		const double ratio = ptHwssBvhOn.lum / ptHwssBvhOff.lum;
		Check( ratio > 0.72 && ratio < 1.38, "PT HWSS LightBVH ON vs OFF energy parity within MC tolerance" );
	}
	if( ptNmBvhOn.lum > 0.0 ) {
		const double ratio = ptHwssBvhOn.lum / ptNmBvhOn.lum;
		Check( ratio > 0.72 && ratio < 1.38, "PT HWSS vs NM spectral parity on dispersive multi-light scene" );
	}

	// 3. BDPT Pel & VCM Pel on same 11-light scene
	const Stats bdptPel = RenderInline( body +
		"bdpt_pel_rasterizer\n{\n\tsamples 16\n\tmax_eye_depth 6\n\tmax_light_depth 4\n\tpixel_filter box\n\toidn_denoise FALSE\n\tlight_bvh TRUE\n}\n\n",
		"bdpt_pel" );
	const Stats vcmPel = RenderInline( body +
		"vcm_pel_rasterizer\n{\n\tsamples 16\n\tmax_eye_depth 6\n\tmax_light_depth 4\n\tpixel_filter box\n\toidn_denoise FALSE\n\tlight_bvh TRUE\n}\n\n",
		"vcm_pel" );
	std::printf( "  BDPT_Pel BVH=ON lum=%.4f\n", bdptPel.lum );
	std::printf( "  VCM_Pel  BVH=ON lum=%.4f\n", vcmPel.lum );
	Check( bdptPel.ok && bdptPel.lum > 0.05, "BDPT Pel renders 11-light scene finite & lit" );
	Check( vcmPel.ok && vcmPel.lum > 0.05, "VCM Pel renders 11-light scene finite & lit" );
	if( ptPelBvhOn.lum > 0.0 ) {
		const double rBdpt = bdptPel.lum / ptPelBvhOn.lum;
		const double rVcm  = vcmPel.lum  / ptPelBvhOn.lum;
		Check( rBdpt > 0.65 && rBdpt < 1.50, "BDPT Pel agrees with PT Pel on 11-light scene" );
		Check( rVcm  > 0.65 && rVcm  < 1.50, "VCM Pel agrees with PT Pel on 11-light scene" );
	}

	std::cout << "\n=== J8 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
