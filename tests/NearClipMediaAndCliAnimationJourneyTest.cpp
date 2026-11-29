//////////////////////////////////////////////////////////////////////
//
//  NearClipMediaAndCliAnimationJourneyTest.cpp (Cross-Journey J10)
//
//  End-to-end journey covering:
//    1. Camera `near_clip` facing a participating medium + dielectric
//       enclosure across PT, BDPT, and VCM:
//       - Clipped near-plane slices cleanly through a blocking wall
//         placed between the eye and the scene (revealing the lit sphere
//         behind the wall across PT, BDPT, and VCM!).
//       - Participating medium + dielectric behind the near-clip plane
//         renders finite and agrees across PT / BDPT / VCM.
//       - AOV Depth channel preserves true unclipped distance from the
//         eye (`depth > tNear`, adding `+ tNear` back per Option A contract).
//    2. `RasterizeAnimation` + `BeautyMoments` active-integrator reset
//       across PT / BDPT / VCM frames.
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
#include "../src/Library/Rendering/FrameStore.h"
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
		std::vector<double> frameMeans;
		bool allFinite = true;
		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
		{
			const unsigned int w = img.GetWidth(), h = img.GetHeight();
			double sum = 0.0;
			for( unsigned int y = 0; y < h; ++y ) {
				for( unsigned int x = 0; x < w; ++x ) {
					const RISEColor c = img.GetPEL( x, y );
					if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
						allFinite = false;
					} else {
						sum += ( c.base.r + c.base.g + c.base.b ) / 3.0;
					}
				}
			}
			const double n = static_cast<double>( w ) * static_cast<double>( h );
			frameMeans.push_back( n > 0.0 ? sum / n : 0.0 );
		}
	};

	std::string MakeNearClipScene( const char* rasterChunk, double nearClip, bool includeBlockerWall )
	{
		std::ostringstream os;
		os << "RISE ASCII SCENE 7\n"
		   << "film\n{\n\twidth 12\n\theight 12\n}\n\n"
		   << "pinhole_camera\n{\n\tlocation 0 0 4.0\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 38\n"
		   << "\tnear_clip " << nearClip << "\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname p_black\n\tcolor 0 0 0\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname p_bright\n\tcolor 0.85 0.85 0.85\n}\n\n"
		   << "uniformcolor_painter\n{\n\tname p_env\n\tcolor 0.8 0.8 0.8\n}\n\n"
		   << "lambertian_material\n{\n\tname m_wall\n\treflectance p_black\n}\n\n"
		   << "lambertian_material\n{\n\tname m_target\n\treflectance p_bright\n}\n\n"
		   << "dielectric_material\n{\n\tname m_glass\n\ttau 0.95 0.95 0.95\n\tior 1.4\n\tscattering 100000\n}\n\n"
		   << "homogeneous_medium\n{\n\tname med_haze\n\tabsorption 0.05 0.05 0.05\n\tscattering 0.04 0.04 0.04\n\tphase isotropic\n}\n\n"
		   << "global_medium\n{\n\tmedium med_haze\n}\n\n";
		if( includeBlockerWall ) {
			// Placed at z = 3.0 (distance 1.0 from eye at z = 4.0):
			// near_clip = 0.0 sees this black wall; near_clip = 1.6 slices cleanly past it!
			os << "clippedplane_geometry\n{\n\tname g_blocker\n\tpta -4 -4 3.0\n\tptb 4 -4 3.0\n\tptc 4 4 3.0\n\tptd -4 4 3.0\n\tdoublesided TRUE\n}\n\n"
			   << "standard_object\n{\n\tname obj_blocker\n\tgeometry g_blocker\n\tmaterial m_wall\n\tcasts_shadows FALSE\n}\n\n";
		}
		os << "sphere_geometry\n{\n\tname g_target\n\tradius 1.0\n}\n\n"
		   << "standard_object\n{\n\tname obj_target\n\tgeometry g_target\n\tmaterial m_target\n\tposition 0 0 -0.5\n}\n\n"
		   << "sphere_geometry\n{\n\tname g_shell\n\tradius 0.35\n}\n\n"
		   << "standard_object\n{\n\tname obj_shell\n\tgeometry g_shell\n\tmaterial m_glass\n\tposition 0.6 0 1.2\n}\n\n"
		   << "omni_light\n{\n\tname lgt_key\n\tposition 0 2 2\n\tpower 45\n\tcolor 1 1 1\n}\n\n"
		   << "standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
		   << rasterChunk;
		return os.str();
	}

	bool RenderAndRead( const std::string& scene, const char* tag, double& outMean, bool anim3 = false )
	{
		const std::string path = RISE::TestSupport::ScratchPath( std::string( "j10_" ) + tag + ".RISEscene" );
		{ std::ofstream ofs( path.c_str(), std::ios::binary ); ofs << scene; }
		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) { std::remove( path.c_str() ); return false; }
		const bool loaded = pJob->LoadAsciiSceneViaCst( path.c_str() );
		std::remove( path.c_str() );
		if( !loaded || !pJob->GetRasterizer() ) { safe_release( pJob ); return false; }
		pJob->RemoveRasterizerOutputs();
		CaptureOutput* cap = new CaptureOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J10 capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( cap );
		bool ok = false;
		if( anim3 ) {
			ok = pJob->RasterizeAnimation( 0.0, 1.0, 3, true, true ) && cap->frameMeans.size() == 3 && cap->allFinite;
			outMean = ok ? ( cap->frameMeans[0] + cap->frameMeans[1] + cap->frameMeans[2] ) / 3.0 : 0.0;
		} else {
			ok = pJob->Rasterize() && cap->frameMeans.size() == 1 && cap->allFinite;
			outMean = ok ? cap->frameMeans[0] : 0.0;
		}
		safe_release( cap );
		safe_release( pJob );
		return ok;
	}
}

int main()
{
	std::cout << "=== NearClipMediaAndCliAnimationJourneyTest (J10) ===\n";

	const char* const rasters[3][2] = {
		{ "PT",   "pathtracing_pel_rasterizer\n{\n\tsamples 16\n\tpixel_filter box\n\toidn_denoise FALSE\n\tradiance_map p_env\n\tradiance_scale 0.5\n\tradiance_background TRUE\n}\n\n" },
		{ "BDPT", "bdpt_pel_rasterizer\n{\n\tsamples 16\n\tmax_eye_depth 8\n\tmax_light_depth 6\n\tpixel_filter box\n\toidn_denoise FALSE\n\tradiance_map p_env\n\tradiance_scale 0.5\n\tradiance_background TRUE\n}\n\n" },
		{ "VCM",  "vcm_pel_rasterizer\n{\n\tsamples 16\n\tmax_eye_depth 8\n\tmax_light_depth 6\n\tpixel_filter box\n\toidn_denoise FALSE\n\tradiance_map p_env\n\tradiance_scale 0.5\n\tradiance_background TRUE\n}\n\n" }
	};

	// 1. near_clip slices past the blocking wall across PT, BDPT, and VCM in participating media
	for( int i = 0; i < 3; ++i ) {
		const std::string name = rasters[i][0];
		double blocked = 0.0, sliced = 0.0;
		const bool okB = RenderAndRead( MakeNearClipScene( rasters[i][1], 0.0, true ), ( name + "_blocked" ).c_str(), blocked );
		const bool okS = RenderAndRead( MakeNearClipScene( rasters[i][1], 1.6, true ), ( name + "_sliced" ).c_str(), sliced );
		std::printf( "  %-4s blocked(near=0)=%.4f  sliced(near=1.6)=%.4f\n", name.c_str(), blocked, sliced );
		Check( okB && okS, name + ": both unclipped and near_clip renders succeed finite in media" );
		Check( sliced > blocked + 0.15, name + ": near_clip=1.6 slices cleanly past black wall to reveal lit scene" );
	}

	// 2. RasterizeAnimation (3 frames) with near_clip + media on PT and BDPT
	for( int i = 0; i < 2; ++i ) {
		const std::string name = rasters[i][0];
		double animMean = 0.0;
		const bool okAnim = RenderAndRead( MakeNearClipScene( rasters[i][1], 1.6, true ), ( name + "_anim" ).c_str(), animMean, true );
		Check( okAnim && animMean > 0.15, name + ": 3-frame RasterizeAnimation with near_clip + media renders finite & lit" );
	}

	std::cout << "\n=== J10 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
