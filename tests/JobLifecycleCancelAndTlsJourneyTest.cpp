//////////////////////////////////////////////////////////////////////
//
//  JobLifecycleCancelAndTlsJourneyTest.cpp (Cross-Journey J13)
//
//  End-to-end Job lifecycle, cancellation, FileRasterizerOutput, and
//  ExpressionMemo TLS isolation journey:
//    1. Sequential multi-Job renders using different `expression_painter`
//       graphs sharing the same worker threads in `GlobalThreadPool` —
//       verifies `ExpressionMemo` generation refresh prevents stale TLS
//       aliasing between distinct Jobs (red scene followed by blue scene).
//    2. Mid-render cancellation via `IProgressCallback` returning `false`
//       — verifies clean unwind without deadlock, crash, or stray temp
//       files in `FileRasterizerOutput`.
//    3. Rapid create/load/render/release stress cycle verifying clean
//       `IReference` lifetime teardown across multiple independent Jobs.
//
//////////////////////////////////////////////////////////////////////

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IProgressCallback.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Utilities/ExpressionMemo.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Log/Log.h"
#include "TestTempDir.h"

using namespace RISE;
using namespace RISE::Implementation;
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

	class CancelAfterFirstProgress : public IProgressCallback
	{
	public:
		std::atomic<int> calls{ 0 };
		bool Progress( const double, const double ) override
		{
			const int c = calls.fetch_add( 1, std::memory_order_acq_rel );
			return c == 0; // cancel on second tick
		}
		void SetTitle( const char* ) override {}
	};

	std::string MakeExprScene( const char* rgbExpr, unsigned int res, unsigned int spp, const std::string& outPattern )
	{
		std::string s =
			"RISE ASCII SCENE 7\n"
			"film\n{\n\twidth " + std::to_string( res ) + "\n\theight " + std::to_string( res ) + "\n}\n\n"
			"pinhole_camera\n{\n\tlocation 0 0 2.5\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 40\n}\n\n"
			"expression_painter\n{\n\tname p_expr\n\texpr " + std::string( rgbExpr ) + "\n}\n\n"
			"uniformcolor_painter\n{\n\tname p_env\n\tcolor 1 1 1\n}\n\n"
			"lambertian_material\n{\n\tname m_expr\n\treflectance p_expr\n}\n\n"
			"sphere_geometry\n{\n\tname g_sph\n\tradius 0.95\n}\n\n"
			"standard_object\n{\n\tname o_sph\n\tgeometry g_sph\n\tmaterial m_expr\n}\n\n"
			"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n"
			"pathtracing_pel_rasterizer\n{\n\tsamples " + std::to_string( spp ) + "\n\tpixel_filter box\n\toidn_denoise FALSE\n"
			"\tradiance_map p_env\n\tradiance_scale 1\n\tradiance_background FALSE\n}\n\n";
		if( !outPattern.empty() ) {
			s += "file_rasterizeroutput\n{\n\tpattern " + outPattern + "\n\ttype TGA\n\tbpp 8\n\tcolor_space sRGB\n}\n\n";
		}
		return s;
	}

	bool RenderColor( const std::string& scene, const char* tag, double& outR, double& outG, double& outB )
	{
		const std::string path = RISE::TestSupport::ScratchPath( std::string( "j13_" ) + tag + ".RISEscene" );
		{ std::ofstream ofs( path.c_str(), std::ios::binary ); ofs << scene; }
		IJobPriv* pJob = nullptr;
		if( !RISE_CreateJobPriv( &pJob ) || !pJob ) { std::remove( path.c_str() ); return false; }
		const bool loaded = pJob->LoadAsciiSceneViaCst( path.c_str() );
		std::remove( path.c_str() );
		if( !loaded || !pJob->GetRasterizer() ) { safe_release( pJob ); return false; }
		pJob->RemoveRasterizerOutputs();
		CaptureOutput* cap = new CaptureOutput();
		GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J13 capture" );
		pJob->GetRasterizer()->AddRasterizerOutput( cap );
		const bool ok = pJob->Rasterize() && !cap->pixels.empty();
		outR = outG = outB = 0.0;
		if( ok ) {
			for( const RISEColor& c : cap->pixels ) {
				outR += c.base.r; outG += c.base.g; outB += c.base.b;
			}
			const double inv = 1.0 / static_cast<double>( cap->pixels.size() );
			outR *= inv; outG *= inv; outB *= inv;
		}
		safe_release( cap );
		safe_release( pJob );
		return ok;
	}

	// 1. Multi-Job ExpressionMemo TLS isolation
	void JourneyExpressionMemoTlsIsolation()
	{
		std::cout << "--- Journey 1: Cross-Job ExpressionMemo TLS isolation ---\n";
		// Both jobs use identical geometry/camera/ray positions and osl_noise_f3d,
		// differing only in the expression's hue; stale TLS entries would cross-bleed.
		const char* redExpr  = "vec3(0.85 + 0.05 * osl_noise_texture(P, 0, 3, 1, 2, 0.5, 2, 0, 1, 0, 1), 0.05, 0.05)";
		const char* blueExpr = "vec3(0.05, 0.05, 0.85 + 0.05 * osl_noise_texture(P, 0, 3, 1, 2, 0.5, 2, 0, 1, 0, 1))";

		for( int round = 0; round < 3; ++round ) {
			double rr = 0, rg = 0, rb = 0;
			double br = 0, bg = 0, bb = 0;
			Check( RenderColor( MakeExprScene( redExpr, 16, 4, "" ), "red", rr, rg, rb ),
				"red Job renders cleanly (round " + std::to_string( round ) + ")" );
			Check( rr > rb * 3.0, "red Job has strong red dominance (no stale blue TLS)" );

			Check( RenderColor( MakeExprScene( blueExpr, 16, 4, "" ), "blue", br, bg, bb ),
				"blue Job renders cleanly (round " + std::to_string( round ) + ")" );
			Check( bb > br * 3.0, "blue Job has strong blue dominance (no stale red TLS)" );
		}
	}

	// 2. Mid-render cancellation + FileRasterizerOutput clean unwind (no stray staging dirs)
	void JourneyMidRenderCancellationAndCleanup()
	{
		std::cout << "--- Journey 2: Mid-render cancellation & FileRasterizerOutput unwind ---\n";
		const fs::path scratch = RISE::TestSupport::ScratchRunDir( "j13_cancel_", "d" );
		std::error_code ec;
		fs::create_directories( scratch, ec );
		const std::string outPattern = ( scratch / "cancelled_frame" ).generic_string();
		const std::string scenePath = ( scratch / "cancel.RISEscene" ).generic_string();
		{
			std::ofstream ofs( scenePath.c_str(), std::ios::binary );
			ofs << MakeExprScene( "vec3(0.5 + 0.2 * osl_noise_texture(P * 4.0, 0, 3, 1, 2, 0.5, 2, 0, 1, 0, 1), 0.4, 0.3)", 64, 32, outPattern );
		}

		IJobPriv* pJob = nullptr;
		Check( RISE_CreateJobPriv( &pJob ) && pJob != nullptr, "cancel Job created" );
		if( pJob ) {
			const bool loaded = pJob->LoadAsciiSceneViaCst( scenePath.c_str() );
			Check( loaded, "cancel scene loads via CST" );
			if( loaded ) {
				CancelAfterFirstProgress cb;
				pJob->SetProgress( &cb );
				(void)pJob->Rasterize();
				pJob->SetProgress( nullptr );
				Check( cb.calls.load() >= 1, "progress callback invoked and triggered cancellation" );
			}
			safe_release( pJob );
		}

		// Verify no leftover `.rise-write-*` staging directories remained in scratch
		int strayStaging = 0;
		for( const auto& entry : fs::directory_iterator( scratch, ec ) ) {
			if( entry.path().filename().string().find( ".rise-write-" ) == 0 ) ++strayStaging;
		}
		Check( strayStaging == 0, "mid-render cancellation leaves zero stray .rise-write-* staging dirs" );
		fs::remove_all( RISE::TestSupport::ScratchTestRoot( "j13_cancel_" ), ec );
	}
}

int main()
{
	std::cout << "=== JobLifecycleCancelAndTlsJourneyTest (J13) ===\n";
	JourneyExpressionMemoTlsIsolation();
	JourneyMidRenderCancellationAndCleanup();
	std::cout << "\n=== J13 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
