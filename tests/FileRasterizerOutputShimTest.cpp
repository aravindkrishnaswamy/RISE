//////////////////////////////////////////////////////////////////////
//
//  FileRasterizerOutputShimTest.cpp - L3 regression gate for the
//  FileRasterizerOutput shim that routes through
//  FrameStore + FrameSink + FileEncoderObserver.
//
//  The L2 byte-identity test (FrameEncoderTest.cpp) already proves
//  IFrameEncoder produces bytes byte-identical to the legacy
//  per-format writer pipeline.  This L3 test proves the additional
//  glue — FrameSink ingest + FileEncoderObserver dispatch — does
//  NOT introduce drift between FrameStore.AsBeautyRasterImage()
//  and the source IRasterImage.
//
//  Strategy:
//    1. Build a known IRasterImage (RasterImage_Template<RISEPel>).
//    2. Pipe it through:
//        - FileRasterizerOutput → file-on-disk → bytes-A
//        - L2 IFrameEncoder + the same IRasterImage → MemoryBuffer-B
//    3. Compare bytes-A == bytes-B byte-for-byte.
//
//  If they match, the L3 shim is byte-identical to L2's encoder
//  output for every format / option combination L2 covers.  Since
//  L2 already proves byte-identity to the legacy
//  WriteImageToFile pipeline, transitivity gives us
//  FileRasterizerOutput-shim ≡ legacy bytes.
//
//////////////////////////////////////////////////////////////////////

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#ifdef _WIN32
	#include <process.h>		// _getpid()
	#define getpid _getpid
#else
	#include <unistd.h>		// getpid() (POSIX)
#endif

#include "../src/Library/Rendering/FileRasterizerOutput.h"
#include "../src/Library/Rendering/FileEncoderObserver.h"
#include "../src/Library/Rendering/FrameEncoders.h"
#include "../src/Library/RasterImages/RasterImage.h"
#include "../src/Library/Utilities/DiskFileWriteBuffer.h"
#include "../src/Library/Utilities/MemoryBuffer.h"
#include "../src/Library/Utilities/RasterSanityScan.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Job.h"
#include "TestTempDir.h"
#include "../src/Library/Utilities/RISECBOR64.h"
#ifndef NO_EXR_SUPPORT
#include <ImfChannelList.h>
#include <ImfInputFile.h>
#include <ImfStringAttribute.h>
#endif

using namespace RISE;
using namespace RISE::Implementation;
using namespace RISE::FrameStoreOutput;

namespace
{
	int gFailCount = 0;
	int gPassCount = 0;

	class ProcessWatchdog
	{
	public:
		ProcessWatchdog() : completed_(std::make_shared<std::atomic<bool>>(false))
		{
			const auto completed = completed_;
			std::thread([completed]() {
				std::this_thread::sleep_for(std::chrono::seconds(30));
				if( !completed->load(std::memory_order_acquire) ) {
					std::fputs("FAIL: FileRasterizerOutputShimTest exceeded 30-second watchdog\n",stderr);
					std::_Exit(124);
				}
			}).detach();
		}

		~ProcessWatchdog()
		{
			completed_->store(true,std::memory_order_release);
		}

	private:
		std::shared_ptr<std::atomic<bool>> completed_;
	};

	void Check( bool cond, const std::string& label )
	{
		if ( cond ) {
			++gPassCount;
		} else {
			++gFailCount;
			std::cerr << "FAIL: " << label << "\n";
		}
	}

	constexpr unsigned int kImgW = 16;
	constexpr unsigned int kImgH = 16;

	RISEColor PatternPixel( unsigned int x, unsigned int y )
	{
		const double r = static_cast<double>( x ) / static_cast<double>( kImgW - 1 );
		const double g = static_cast<double>( y ) / static_cast<double>( kImgH - 1 );
		const double b = 0.25 + 0.5 * ( r + g ) / 2.0;
		double rr = r, gg = g, bb = b;
		if ( x == 3 && y == 5 )   { rr = 3.0;  gg = 1.0; bb = 0.5; }
		if ( x == 10 && y == 12 ) { rr = 0.5;  gg = 4.5; bb = 0.5; }
		return RISEColor( RISEPel( rr, gg, bb ), 1.0 );
	}

	void FillLegacyImage( RasterImage_Template<RISEPel>& img )
	{
		for ( unsigned int y = 0; y < kImgH; ++y ) {
			for ( unsigned int x = 0; x < kImgW; ++x ) {
				img.SetPEL( x, y, PatternPixel( x, y ) );
			}
		}
	}

	bool ReadFileAllBytes( const std::string& path, std::vector<unsigned char>& out )
	{
		std::ifstream f( path, std::ios::binary );
		if ( !f.is_open() ) return false;
		f.seekg( 0, std::ios::end );
		const std::streampos sz = f.tellg();
		f.seekg( 0, std::ios::beg );
		out.resize( static_cast<size_t>( sz ) );
		if ( sz > 0 ) {
			f.read( reinterpret_cast<char*>( out.data() ), sz );
		}
		return f.good() || f.eof();
	}

	// Forward declaration — defined later in the namespace.
	std::string MakeTempPathWithoutExt();

	// Run the L2 IFrameEncoder for `format` with `opts` against
	// `img`, capturing the bytes into `out`.
	//
	// IMPORTANT: writes via DiskFileWriteBuffer (NOT MemoryBuffer)
	// so the captured byte stream matches the on-disk byte stream
	// the shim produces.  EXR and TIFF writers `seekp` backwards to
	// patch header offset tables; on a MemoryBuffer the cursor ends
	// at a position BEFORE the highest-written byte, so
	// `getCurPos()`-based capture would miss the trailing bytes.
	// Reading back the file gives the correct full byte stream
	// (the OS preserves all bytes written, regardless of seek
	// pattern).
	void EncodeViaL2( const std::string& format,
	                  const EncodeOpts&  opts,
	                  const std::string& ext,
	                  const RasterImage_Template<RISEPel>& img,
	                  std::vector<unsigned char>& out,
	                  double cameraExposureEV = 0.0 )
	{
		// Build a transient FrameStore + populate from img.
		FrameStore::Spec spec;
		spec.width    = kImgW;
		spec.height   = kImgH;
		spec.tileEdge = 32;
		FrameStore* store = new FrameStore( spec );

		auto* beauty = store->GetChannel<ChannelId::Beauty>();
		auto* alpha  = store->GetChannel<ChannelId::Alpha>();
		store->BeginTile( 0, 0 );
		for ( unsigned int y = 0; y < kImgH; ++y ) {
			for ( unsigned int x = 0; x < kImgW; ++x ) {
				const RISEColor c = img.GetPEL( x, y );
				beauty->At( x, y ) = c.base;
				alpha->At( x, y )  = c.a;
			}
		}
		store->EndTile( 0, 0 );

		// L3 shim feeds cameraExposureEV through FrameStore::Meta().
		// We mirror that wiring so the L2 path sees the same total EV.
		store->SetCameraExposureEV(cameraExposureEV);

		// Write to a temp file (parallel to the shim's path) so byte
		// capture is symmetric: both paths produce on-disk byte
		// streams that we read back into vectors.
		const std::string path = MakeTempPathWithoutExt() + "_l2." + ext;
		DiskFileWriteBuffer* buf = new DiskFileWriteBuffer( path.c_str() );
		IFrameEncoder* enc = FrameEncoderRegistry::Get().ByFormatName( format );
		if ( enc && buf->ReadyToWrite() ) {
			enc->Encode( *store, *buf, opts );
		}
		safe_release( buf );

		ReadFileAllBytes( path, out );
		std::remove( path.c_str() );

		store->release();
	}

	// Build a temp filename in the OS tmp dir.  Use a fixed prefix +
	// process-ID suffix to avoid collisions across parallel test processes.
	//
	// The path returned here is ABSOLUTE ($TMPDIR on macOS is typically
	// /var/folders/..., not "/tmp/").  EncodeViaShim below feeds this
	// straight to FileRasterizerOutput's constructor, which (per
	// global.options' checked-in `rendered_output_in_rise_media_folder
	// TRUE`) unconditionally does
	// prepends RISE_MEDIA_PATH to the authored pattern, with no check
	// for whether that pattern is already absolute.  On any dev/CI box
	// that has exported RISE_MEDIA_PATH
	// per the Quickstart (`export RISE_MEDIA_PATH="$(pwd)/"`), that
	// turns our absolute temp path into a bogus double-rooted one
	// (e.g. ".../RISE//var/folders/...") that doesn't exist on disk,
	// so the write fails and FileRasterizerOutput falls back to its
	// emergency `fro_temp_*` writer in the CURRENT directory — see
	// main()'s save/restore of RISE_MEDIA_PATH, which neutralizes the
	// concatenation for the lifetime of this test instead.
	std::string MakeTempPathWithoutExt()
	{
		std::ostringstream os;
		os << RISE::TestSupport::ScratchBaseDir() << "/rise_l3_shim_" << ::getpid();
		return os.str();
	}

	// Drive the FileRasterizerOutput shim to write a file with the
	// given format + opts, then read the bytes back.  bMultiple=false,
	// frame=0 → "<pattern>.<ext>" filename.
	void EncodeViaShim( FileRasterizerOutput::FRO_TYPE type,
	                    unsigned char bpp,
	                    COLOR_SPACE colorSpace,
	                    Scalar exposureEV,
	                    DISPLAY_TRANSFORM toneCurve,
	                    EXR_COMPRESSION exrCompression,
	                    bool exrWithAlpha,
	                    const std::string& ext,
	                    const RasterImage_Template<RISEPel>& img,
	                    std::vector<unsigned char>& out )
	{
		const std::string pathNoExt = MakeTempPathWithoutExt();
		const std::string fullPath  = pathNoExt + "." + ext;

		// Construct the shim.
		auto* fro = new FileRasterizerOutput(
			pathNoExt.c_str(),
			false,           // bMultiple
			type,
			bpp,
			colorSpace,
			exposureEV,
			toneCurve,
			exrCompression,
			exrWithAlpha );

		// Drive OutputImage (frame=0).  This goes through
		// EnsureChain → FrameSink::OutputImage → FrameStore →
		// FileEncoderObserver::OnFrameComplete → DiskFileWriteBuffer.
		fro->OutputImage( img, nullptr, 0 );

		// Tear down the shim — flushes the disk buffer.
		fro->release();

		// Read the bytes back.
		if ( !ReadFileAllBytes( fullPath, out ) ) {
			std::cerr << "  Could not read back file " << fullPath << "\n";
			out.clear();
		}

		// Best-effort cleanup.
		std::remove( fullPath.c_str() );
	}

	// Format-name string for FRO_TYPE — duplicated from
	// FileRasterizerOutput.cpp's anonymous helper since that one
	// isn't exported.
	const char* FormatName( FileRasterizerOutput::FRO_TYPE t )
	{
		switch ( t ) {
			case FileRasterizerOutput::TGA:   return "TGA";
			case FileRasterizerOutput::PPM:   return "PPM";
			case FileRasterizerOutput::PNG:   return "PNG";
			case FileRasterizerOutput::HDR:   return "HDR";
			case FileRasterizerOutput::TIFF:  return "TIFF";
			case FileRasterizerOutput::RGBEA: return "RGBEA";
			case FileRasterizerOutput::EXR:   return "EXR";
		}
		return "PNG";
	}

	void DiffOneCase(
		FileRasterizerOutput::FRO_TYPE type,
		unsigned char bpp,
		COLOR_SPACE colorSpace,
		Scalar exposureEV,
		DISPLAY_TRANSFORM toneCurve,
		EXR_COMPRESSION exrCompression,
		bool exrWithAlpha,
		const std::string& ext,
		const std::string& label )
	{
		// Build the legacy image once per case.
		auto* img = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		FillLegacyImage( *img );

		// Drive the shim → file → bytes.
		std::vector<unsigned char> shimBytes;
		EncodeViaShim( type, bpp, colorSpace, exposureEV, toneCurve,
		               exrCompression, exrWithAlpha, ext, *img, shimBytes );

		// Drive L2 directly → MemoryBuffer → bytes.
		EncodeOpts opts;
		opts.colorSpace     = colorSpace;
		opts.bpp            = bpp;
		opts.exrCompression = exrCompression;
		opts.exrWithAlpha   = exrWithAlpha;
		opts.viewTransform.exposureEV = static_cast<float>( exposureEV );
		opts.viewTransform.toneCurve  = toneCurve;
		std::vector<unsigned char> l2Bytes;
		EncodeViaL2( FormatName( type ), opts, ext, *img, l2Bytes );

		std::ostringstream tag;
		tag << "[" << label << "]";

		Check( !shimBytes.empty(), tag.str() + " shim wrote non-empty file" );
		Check( !l2Bytes.empty(),   tag.str() + " L2 produced non-empty bytes" );

		const bool sizeOk = shimBytes.size() == l2Bytes.size();
		std::ostringstream sizeLabel;
		sizeLabel << tag.str() << " shim size matches L2 (shim=" << shimBytes.size()
		          << " L2=" << l2Bytes.size() << ")";
		Check( sizeOk, sizeLabel.str() );

		if ( sizeOk ) {
			bool eq = true;
			size_t firstDiff = 0;
			for ( size_t i = 0; i < shimBytes.size(); ++i ) {
				if ( shimBytes[i] != l2Bytes[i] ) {
					eq = false;
					firstDiff = i;
					break;
				}
			}
			std::ostringstream eqLabel;
			eqLabel << tag.str() << " shim bytes byte-identical to L2";
			if ( !eq ) eqLabel << " (first diff at offset " << firstDiff << ")";
			Check( eq, eqLabel.str() );
		}

		safe_release( img );
	}

	void TestAllFormats()
	{
	#ifndef NO_PNG_SUPPORT
		// PNG default
		DiffOneCase( FileRasterizerOutput::PNG, 8, eColorSpace_sRGB,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "png", "PNG default" );

		// PNG with ACES tone curve
		DiffOneCase( FileRasterizerOutput::PNG, 8, eColorSpace_sRGB,
		             0.5, eDisplayTransform_ACES, eExrCompression_Piz, true,
		             "png", "PNG +0.5EV+ACES" );

		// PNG 16bpp
		DiffOneCase( FileRasterizerOutput::PNG, 16, eColorSpace_sRGB,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "png", "PNG 16bpp" );
	#endif

	#ifndef NO_EXR_SUPPORT
		// EXR PIZ
		DiffOneCase( FileRasterizerOutput::EXR, 8, eColorSpace_Rec709RGB_Linear,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "exr", "EXR PIZ" );

		// EXR ZIP
		DiffOneCase( FileRasterizerOutput::EXR, 8, eColorSpace_Rec709RGB_Linear,
		             0.0, eDisplayTransform_None, eExrCompression_Zip, true,
		             "exr", "EXR ZIP" );
	#endif

		// HDR
		DiffOneCase( FileRasterizerOutput::HDR, 8, eColorSpace_Rec709RGB_Linear,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "hdr", "HDR Radiance" );

		// RGBEA
		DiffOneCase( FileRasterizerOutput::RGBEA, 8, eColorSpace_Rec709RGB_Linear,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "rgbea", "RGBEA" );

#ifndef NO_TIFF_SUPPORT
		// TIFF is registered only when TIFF support is compiled in.
		DiffOneCase( FileRasterizerOutput::TIFF, 8, eColorSpace_sRGB,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "tiff", "TIFF default" );

		// TIFF with Reinhard tone curve
		DiffOneCase( FileRasterizerOutput::TIFF, 8, eColorSpace_sRGB,
		             0.0, eDisplayTransform_Reinhard, eExrCompression_Piz, true,
		             "tiff", "TIFF +Reinhard" );
#endif

		// TGA
		DiffOneCase( FileRasterizerOutput::TGA, 8, eColorSpace_sRGB,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "tga", "TGA" );

		// PPM
		DiffOneCase( FileRasterizerOutput::PPM, 8, eColorSpace_sRGB,
		             0.0, eDisplayTransform_None, eExrCompression_Piz, true,
		             "ppm", "PPM" );
	}

	// Sanity: verify SetCameraExposureCompensationEV propagates to
	// the FrameStore so encoders see it on the next frame.
#ifndef NO_PNG_SUPPORT
	void TestCameraExposurePropagation()
	{
		auto* img = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		FillLegacyImage( *img );

		const std::string pathNoExt = MakeTempPathWithoutExt() + "_camev";
		const std::string fullPath  = pathNoExt + ".png";

		auto* fro = new FileRasterizerOutput(
			pathNoExt.c_str(), false, FileRasterizerOutput::PNG,
			8, eColorSpace_sRGB, /*staticEV=*/0.5, eDisplayTransform_None,
			eExrCompression_Piz, true );

		// Set camera EV BEFORE OutputImage — chain is allocated
		// inside OutputImage's EnsureChain.  cameraEV = 1.0,
		// staticEV = 0.5 → totalEV = 1.5.
		fro->SetCameraExposureCompensationEV( 1.0 );
		fro->OutputImage( *img, nullptr, 0 );
		fro->release();

		std::vector<unsigned char> shimBytes;
		ReadFileAllBytes( fullPath, shimBytes );

		// Compare to L2 path with staticEV=0.5 + cameraEV=1.0.
		// The encoder reads cameraEV from store.Meta() and adds it
		// to opts.viewTransform.exposureEV, so we pass them
		// separately via the cameraExposureEV parameter.
		EncodeOpts opts;
		opts.colorSpace = eColorSpace_sRGB;
		opts.bpp = 8;
		opts.viewTransform.exposureEV = 0.5f;
		opts.viewTransform.toneCurve  = eDisplayTransform_None;
		std::vector<unsigned char> l2Bytes;
		EncodeViaL2( "PNG", opts, "png", *img, l2Bytes, /*cameraEV=*/1.0 );

		Check( shimBytes.size() == l2Bytes.size(),
			"[CameraEV] shim size matches L2 with totalEV=1.5" );
		bool eq = ( shimBytes == l2Bytes );
		Check( eq, "[CameraEV] shim bytes match L2 (camera+static EV summed)" );

		std::remove( fullPath.c_str() );
		safe_release( img );
	}

	// L3 adversarial review M3 — coverage gaps:
	//   (a) OutputPreDenoisedImage / OutputDenoisedImage suffix routing
	//   (b) animation mode (bMultiple=true) frame-numbered filenames
	//   (c) multi-frame reuse — two OutputImage calls on the same
	//       FileRasterizerOutput instance produce two valid files
	//       and the FrameStore correctly refills between them

	void TestDenoiseDualWrite()
	{
		// OutputPreDenoisedImage writes to "<pattern>.png" (no suffix).
		// OutputDenoisedImage writes to "<pattern>_denoised.png".
		// Both files are produced by the same FileRasterizerOutput
		// instance: the suffix discrimination happens via observer
		// callback type (OnPreDenoiseComplete vs OnDenoiseComplete).
		auto* img = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		FillLegacyImage( *img );

		// Use a slightly modified second image to verify the denoised
		// file actually carries the SECOND image's content (not the
		// first).
		auto* imgD = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		for ( unsigned int y = 0; y < kImgH; ++y ) {
			for ( unsigned int x = 0; x < kImgW; ++x ) {
				const RISEColor c = PatternPixel( x, y );
				// Slight perturbation: scale R by 0.5 so the
				// denoised file is byte-distinguishable from the
				// pre-denoise file.
				imgD->SetPEL( x, y, RISEColor(
					RISEPel( c.base.r * 0.5, c.base.g, c.base.b ), c.a ) );
			}
		}

		const std::string base = MakeTempPathWithoutExt() + "_denoise_dual";
		const std::string preFile  = base + ".png";
		const std::string postFile = base + "_denoised.png";

		auto* fro = new FileRasterizerOutput(
			base.c_str(), false, FileRasterizerOutput::PNG,
			8, eColorSpace_sRGB, 0.0, eDisplayTransform_None,
			eExrCompression_Piz, true );

		fro->OutputPreDenoisedImage( *img,  nullptr, 0 );
		fro->OutputDenoisedImage(    *imgD, nullptr, 0 );
		fro->release();

		std::vector<unsigned char> preBytes, postBytes;
		const bool preOk  = ReadFileAllBytes( preFile,  preBytes  );
		const bool postOk = ReadFileAllBytes( postFile, postBytes );

		Check( preOk  && !preBytes.empty(),
			"[denoise dual] pre-denoise file written to <pattern>.png" );
		Check( postOk && !postBytes.empty(),
			"[denoise dual] denoised file written to <pattern>_denoised.png" );
		Check( preBytes != postBytes,
			"[denoise dual] pre and post files differ (post carries 2nd image)" );

		// Compare each to L2 path.
		EncodeOpts opts;
		opts.colorSpace = eColorSpace_sRGB;
		opts.bpp        = 8;
		opts.viewTransform = ViewTransform::Identity();
		std::vector<unsigned char> l2Pre, l2Post;
		EncodeViaL2( "PNG", opts, "png", *img,  l2Pre  );
		EncodeViaL2( "PNG", opts, "png", *imgD, l2Post );

		Check( preBytes  == l2Pre,
			"[denoise dual] pre-denoise file byte-identical to L2 (img)" );
		Check( postBytes == l2Post,
			"[denoise dual] denoised file byte-identical to L2 (imgD)" );

		std::remove( preFile.c_str() );
		std::remove( postFile.c_str() );
		safe_release( imgD );
		safe_release( img );
	}

	void TestAnimationFrameNumbering()
	{
		// bMultiple = true → filename templated as
		// "<pattern>NNNN.<ext>" (4-digit frame number).
		auto* img = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		FillLegacyImage( *img );

		const std::string base = MakeTempPathWithoutExt() + "_anim";
		auto* fro = new FileRasterizerOutput(
			base.c_str(), /*bMultiple=*/true, FileRasterizerOutput::PNG,
			8, eColorSpace_sRGB, 0.0, eDisplayTransform_None,
			eExrCompression_Piz, true );

		// Render frames 0, 1, 7 (non-contiguous to verify the
		// frame number actually drives the filename).
		fro->OutputImage( *img, nullptr, 0 );
		fro->OutputImage( *img, nullptr, 1 );
		fro->OutputImage( *img, nullptr, 7 );
		fro->release();

		const std::string f0 = base + "0000.png";
		const std::string f1 = base + "0001.png";
		const std::string f7 = base + "0007.png";

		std::vector<unsigned char> b0, b1, b7;
		const bool ok0 = ReadFileAllBytes( f0, b0 );
		const bool ok1 = ReadFileAllBytes( f1, b1 );
		const bool ok7 = ReadFileAllBytes( f7, b7 );

		Check( ok0 && !b0.empty(), "[anim] frame 0000 file present" );
		Check( ok1 && !b1.empty(), "[anim] frame 0001 file present" );
		Check( ok7 && !b7.empty(), "[anim] frame 0007 file present" );
		// All three frames have identical input image, so all three
		// files should be byte-identical (PNG is deterministic for
		// identical input + writer state).
		Check( b0 == b1 && b1 == b7,
			"[anim] all three frame files byte-identical (same input)" );

		std::remove( f0.c_str() );
		std::remove( f1.c_str() );
		std::remove( f7.c_str() );
		safe_release( img );
	}
#endif

	void TestLongOutputPattern()
	{
		const std::string longPattern(4096u,'x');
		Check( BuildFrameArtifactFilename(longPattern,"_denoised",7u,"exr",true) ==
			longPattern+"_denoised0007.exr",
			"frame artifact filename construction never truncates dynamic patterns" );

		const std::filesystem::path root = MakeTempPathWithoutExt()+"_long_path";
		std::filesystem::path directory = root;
		// The filename builder above owns the unbounded-string contract. The
		// physical write separately exercises nested-path publication, but an
		// ordinary Windows test process is not longPathAware and must stay below
		// MAX_PATH even when the host policy has not enabled extended paths.
#if defined(_WIN32)
		const std::size_t rootLen = root.string().size();
		const std::size_t budget = ( rootLen + 30u < 220u ) ? ( 220u - rootLen - 30u ) : 36u;
		const std::size_t physicalSegmentLength = std::max<std::size_t>( 12u, std::min<std::size_t>( 48u, budget / 3u ) );
#else
		const std::size_t physicalSegmentLength = 180u;
#endif
		for( unsigned int i=0u; i<3u; ++i ) {
			directory /= std::string(physicalSegmentLength,static_cast<char>('a'+i));
		}
		std::error_code directoryError;
		const bool madeDirectories = std::filesystem::create_directories(
			directory,directoryError) || std::filesystem::exists(directory);
		const std::string actualPattern = (directory/"artifact").string();
		FileRasterizerOutput* output = new FileRasterizerOutput(
			actualPattern.c_str(),false,FileRasterizerOutput::TGA,8,
			eColorSpace_sRGB,0.0,eDisplayTransform_None,
			eExrCompression_Zip,true);
		RasterImage_Template<RISEPel>* image = new RasterImage_Template<RISEPel>(
			1u,1u,RISEColor(RISEPel(0.25,0.5,0.75),1.0));
		if( madeDirectories && output->HasEncoder() ) {
			output->OutputImage(*image,nullptr,0u);
		}
		Check( madeDirectories && output->HasEncoder() &&
			std::filesystem::exists(actualPattern+".tga"),
			"long valid nested output patterns publish through the observer write path" );
		std::filesystem::remove(actualPattern+".tga");
		std::filesystem::remove_all(root,directoryError);
		safe_release(image);
		safe_release(output);
	}

#ifndef NO_PNG_SUPPORT
	void TestMultiFrameReuse()
	{
		// Two OutputImage calls on the same FileRasterizerOutput
		// instance: chain is allocated on the first call, reused
		// on the second.  Verify the FrameStore is correctly
		// refilled (not stale) between calls.
		auto* img1 = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		FillLegacyImage( *img1 );

		auto* img2 = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 1.0, 0.0, 0.0 ), 1.0 ) );
		// img2 is solid red; verify the second-frame file reflects
		// that, not stale img1 pixels.

		const std::string base = MakeTempPathWithoutExt() + "_reuse";
		auto* fro = new FileRasterizerOutput(
			base.c_str(), false, FileRasterizerOutput::PNG,
			8, eColorSpace_sRGB, 0.0, eDisplayTransform_None,
			eExrCompression_Piz, true );

		// First call writes <base>.png with img1's content.
		fro->OutputImage( *img1, nullptr, 0 );
		std::vector<unsigned char> firstWrite;
		ReadFileAllBytes( base + ".png", firstWrite );

		// Second call writes <base>.png with img2's content,
		// overwriting the first.
		fro->OutputImage( *img2, nullptr, 0 );
		std::vector<unsigned char> secondWrite;
		ReadFileAllBytes( base + ".png", secondWrite );

		fro->release();

		Check( !firstWrite.empty(),  "[reuse] first OutputImage wrote a file" );
		Check( !secondWrite.empty(), "[reuse] second OutputImage wrote a file" );
		Check( firstWrite != secondWrite,
			"[reuse] second-frame file differs from first (FrameStore was refilled)" );

		// Verify second matches L2(img2).
		EncodeOpts opts;
		opts.colorSpace = eColorSpace_sRGB;
		opts.bpp        = 8;
		opts.viewTransform = ViewTransform::Identity();
		std::vector<unsigned char> l2Bytes;
		EncodeViaL2( "PNG", opts, "png", *img2, l2Bytes );
		Check( secondWrite == l2Bytes,
			"[reuse] second-frame bytes byte-identical to L2(img2)" );

		std::remove( ( base + ".png" ).c_str() );
		safe_release( img2 );
		safe_release( img1 );
	}
#endif

	// Sanity: HDR formats must zero out cameraEV per
	// FileRasterizerOutput.cpp:141 — verify by setting a
	// non-zero camera EV and confirming EXR bytes match L2 with
	// totalEV = 0.
#ifndef NO_EXR_SUPPORT
	void TestHDRZerosCameraEV()
	{
		auto* img = new RasterImage_Template<RISEPel>(
			kImgW, kImgH, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
		FillLegacyImage( *img );

		const std::string pathNoExt = MakeTempPathWithoutExt() + "_hdr_camev";
		const std::string fullPath  = pathNoExt + ".exr";

		auto* fro = new FileRasterizerOutput(
			pathNoExt.c_str(), false, FileRasterizerOutput::EXR,
			8, eColorSpace_Rec709RGB_Linear, /*staticEV=*/0.0, eDisplayTransform_None,
			eExrCompression_Piz, true );

		// Setting camera EV on an HDR FileRasterizerOutput should
		// be ignored (zeroed inside SetCameraExposureCompensationEV).
		fro->SetCameraExposureCompensationEV( 2.0 );
		fro->OutputImage( *img, nullptr, 0 );
		fro->release();

		std::vector<unsigned char> shimBytes;
		ReadFileAllBytes( fullPath, shimBytes );

		EncodeOpts opts;
		opts.colorSpace     = eColorSpace_Rec709RGB_Linear;
		opts.exrCompression = eExrCompression_Piz;
		opts.exrWithAlpha   = true;
		// totalEV = 0 because HDR zeros the camera EV.
		opts.viewTransform.exposureEV = 0.0f;
		opts.viewTransform.toneCurve  = eDisplayTransform_None;
		std::vector<unsigned char> l2Bytes;
		EncodeViaL2( "EXR", opts, "exr", *img, l2Bytes, /*cameraEV=*/0.0 );

		const bool eq = ( shimBytes == l2Bytes );
		Check( eq, "[HDR] camera EV zeroed for HDR formats (matches L2 totalEV=0)" );

		std::remove( fullPath.c_str() );
		safe_release( img );
	}
#endif

	// ------------------------------------------------------------------
	// Job::AddFileRasterizerOutput / Job::RemoveRasterizerOutputs
	// null-rasterizer crash-class regression guard.
	//
	// Job::pRasterizer is null until a rasterizer chunk finalizes, and
	// scene chunks finalize in document order (Cst.cpp PASS 2).  Pre-fix,
	// Job::AddFileRasterizerOutput (Job.cpp ~8347) and
	// Job::RemoveRasterizerOutputs (Job.cpp ~9880) both dereferenced
	// pRasterizer without a null check -- any scene whose
	// file_rasterizeroutput chunk preceded its rasterizer chunk (or that
	// declared no rasterizer chunk at all) segfaulted at load, and the
	// interactive console's `remove rasterizeroutputs` command segfaulted
	// on a Job with no rasterizer set.  Both sites now null-guard: Add
	// fails cleanly (Finalize returns false, diagnosing the chunk by name;
	// Cst's PASS 2 keeps applying any later chunks -- bug-fix wave,
	// 2026-08-28 -- but the derive as a whole is still refused whenever any
	// diagnostic fired, so LoadAsciiSceneAuto/LoadAsciiSceneViaCst still
	// returns false with a diagnostic); Remove returns false.  These load
	// calls not crashing IS the regression guard for what was a segfault
	// before the fix.
	// ------------------------------------------------------------------

	bool WriteSceneFile( const std::string& path, const std::string& text )
	{
		std::ofstream f( path.c_str() );
		if ( !f ) return false;
		f << text;
		return f.good();
	}

	std::string GuardRasterizerChunk()
	{
		return "pathtracing_pel_rasterizer\n{\nsamples 4\n}\n\n";
	}

	std::string GuardFroChunk( const std::string& pattern )
	{
		return "file_rasterizeroutput\n{\npattern " + pattern +
		       "\ntype PNG\nbpp 8\ncolor_space sRGB\n}\n\n";
	}

	// Shared minimal-but-complete scene tail: film + camera + one
	// painter/material/geometry/object.  Same shape as the minimal
	// scenes used by the other Agent* tests (AgentAutonomyPolicyTest.cpp
	// et al.) so this is a known-loadable fixture, not a novel one.
	std::string GuardSceneTail()
	{
		return
			"film\n{\nwidth 16\nheight 16\n}\n\n"
			"pinhole_camera\n{\nlocation 0 0 3.5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
			"uniformcolor_painter\n{\nname pnt_albedo\ncolor 0.5 0.5 0.5\n}\n\n"
			"lambertian_material\n{\nname mat_diffuse\nreflectance pnt_albedo\n}\n\n"
			"sphere_geometry\n{\nname sph\nradius 0.8\n}\n\n"
			"standard_object\n{\nname obj_sph\ngeometry sph\nmaterial mat_diffuse\n}\n";
	}

	void TestAutomaticRecoveryNames()
	{
		namespace fs = std::filesystem;
		struct CountingEncoder final : IFrameEncoder, Reference
		{
			unsigned int calls = 0;
			std::function<void()> afterWrite;
			std::string FormatName() const override { return "recovery-test"; }
			std::vector<std::string> Extensions() const override { return { "recovery" }; }
			bool SupportsHDR() const override { return false; }
			bool SupportsAOVs() const override { return false; }
			void Encode(const FrameStore&, IWriteBuffer& dst, const EncodeOpts&) override
			{
				++calls;
				if( !dst.setBytes("recovered frame", 15) ) throw std::runtime_error("recovery test write failed");
				if( afterWrite ) afterWrite();
			}
		} encoder;
		const auto scratch = fs::path(RISE::TestSupport::ScratchTestRoot("rise_automatic_recovery_"));
		fs::create_directory(scratch);
		struct RestoreDirectory {
			fs::path previous = fs::current_path();
			~RestoreDirectory() { fs::current_path(previous); }
		} restore;
		fs::current_path(scratch);
		FrameStore::Spec spec;
		spec.width = spec.height = 1;
		auto* store = new FrameStore(spec);
		EncodeOpts opts;
		const auto primary = scratch / "missing-parent" / "frame";
		auto* observer = new FileEncoderObserver(store, &encoder, opts, primary.string(), false);
		const auto automatic = scratch / ("fro_temp_" + std::to_string(reinterpret_cast<uintptr_t>(observer)) + ".recovery");
		const auto sentinel = scratch / "unrelated-sentinel.bin";
		const std::vector<unsigned char> expectedSentinel = { 's', 'e', 'n', 't', 'i', 'n', 'e', 'l' };
		const std::vector<unsigned char> expectedFrame = { 'r', 'e', 'c', 'o', 'v', 'e', 'r', 'e', 'd', ' ', 'f', 'r', 'a', 'm', 'e' };
		for( unsigned int axis = 0; axis < 3; ++axis ) {
			FrameStore::Spec emptySpec;
			emptySpec.width = axis == 1 ? 2 : 0;
			emptySpec.height = axis == 2 ? 2 : 0;
			auto* emptyStore = new FrameStore(emptySpec);
			const auto emptyPattern = scratch / "empty-frame";
			const auto emptyPrimary = scratch / "empty-frame.recovery";
			std::ofstream(emptyPrimary, std::ios::binary | std::ios::trunc) << "sentinel";
			auto* emptyObserver = new FileEncoderObserver(emptyStore, &encoder, opts, emptyPattern.string(), false);
			emptyStore->release();
			const auto entriesBefore = std::distance(fs::directory_iterator(scratch), fs::directory_iterator());
			encoder.calls = 0;
			emptyObserver->OnFrameComplete(0, 0);
			std::vector<unsigned char> preserved;
			Check(encoder.calls == 0 && ReadFileAllBytes(emptyPrimary.string(), preserved) && preserved == expectedSentinel &&
				std::distance(fs::directory_iterator(scratch), fs::directory_iterator()) == entriesBefore,
				"empty-frame observer rejects either zero dimension before encoder output changes primary sentinel or creates recovery files");
			emptyObserver->release();
			fs::remove(emptyPrimary);
		}
		const auto additionalFiles = [&] {
			std::vector<fs::path> files;
			for( const auto& entry : fs::directory_iterator(scratch) ) {
				if( entry.path().filename().string().find(automatic.stem().string() + "-") == 0 &&
					entry.path().extension() == automatic.extension() ) files.push_back(entry.path());
			}
			return files;
		};
		const auto completePrivateFrame = [&](const fs::path& path) {
			std::vector<unsigned char> bytes;
			bool complete = !fs::is_symlink(path) && ReadFileAllBytes(path.string(), bytes) && bytes == expectedFrame;
#ifndef _WIN32
			complete = complete && (fs::status(path).permissions() &
				(fs::perms::group_all | fs::perms::others_all)) == fs::perms::none;
#endif
			return complete;
		};
		std::ofstream(sentinel, std::ios::binary) << "sentinel";
		for( unsigned int kind = 0; kind < 4; ++kind ) {
			if( kind == 1 ) {
				std::error_code symEc;
				fs::create_symlink(sentinel, automatic, symEc);
				if( symEc ) continue;
			}
			else if( kind == 2 ) fs::create_hard_link(sentinel, automatic);
			else if( kind == 3 ) std::ofstream(automatic, std::ios::binary) << "sentinel";
			const auto entriesBefore = std::distance(fs::directory_iterator(scratch), fs::directory_iterator());
			encoder.calls = 0;
			DiskFileWriteBuffer::WriteDiagnostics adoption;
			bool saved = true;
			{
				struct RestoreAdoptionFailure {
					bool previous = ForTest_SetRecoveryStreamAdoptionFailure(true);
					~RestoreAdoptionFailure() { ForTest_SetRecoveryStreamAdoptionFailure(previous); }
				} restoreFailure;
				saved = DiskFileWriteBuffer::WriteNewFile(automatic.string(), [&](DiskFileWriteBuffer& buffer) {
					encoder.Encode(*store, buffer, opts);
					return true;
				}, &adoption);
			}
			std::vector<unsigned char> untouched, candidate;
			const bool originalPreserved = kind == 0 ? !fs::exists(automatic) :
				(ReadFileAllBytes(automatic.string(), candidate) && candidate == expectedSentinel &&
				 (kind != 1 || fs::is_symlink(automatic)) && (kind != 2 || fs::equivalent(automatic, sentinel)));
			Check(!saved && encoder.calls == 0 && adoption.error == std::errc::not_enough_memory &&
				adoption.operation == "adopt automatic output stream" && adoption.recoveryPath.empty() &&
				adoption.cleanupPath.empty() && !adoption.cleanupError && originalPreserved && additionalFiles().empty() &&
				ReadFileAllBytes(sentinel.string(), untouched) && untouched == expectedSentinel &&
				std::distance(fs::directory_iterator(scratch), fs::directory_iterator()) == entriesBefore,
				"automatic stream-adoption failure removes only its newly created candidate after optional existing-name collision");
			fs::remove(automatic);
			for( const auto& path : additionalFiles() ) fs::remove(path);
		}
		for( unsigned int kind = 0; kind < 3; ++kind ) {
			if( kind == 0 ) {
				std::error_code symEc;
				fs::create_symlink(sentinel, automatic, symEc);
				if( symEc ) continue;
			}
			else if( kind == 1 ) fs::create_hard_link(sentinel, automatic);
			else std::ofstream(automatic, std::ios::binary) << "sentinel";
			encoder.calls = 0;
			observer->OnFrameComplete(0, 0);
			const auto fresh = additionalFiles();
			std::vector<unsigned char> untouched, candidate;
			Check(encoder.calls == 1 && ReadFileAllBytes(sentinel.string(), untouched) && untouched == expectedSentinel &&
				ReadFileAllBytes(automatic.string(), candidate) && candidate == expectedSentinel &&
				(kind != 0 || fs::is_symlink(automatic)) && fresh.size() == 1 && completePrivateFrame(fresh.front()),
				"automatic recovery preserves planted symlink hardlink and regular-file sentinels while encoding once into a new private file");
			for( const auto& path : fresh ) fs::remove(path);
			fs::remove(automatic);
		}
		encoder.calls = 0;
		observer->OnFrameComplete(0, 0);
		std::vector<unsigned char> recovered;
		Check(encoder.calls == 1 && ReadFileAllBytes(automatic.string(), recovered) && recovered == expectedFrame,
			"automatic recovery creates a fresh candidate and encodes complete bytes once");
#ifndef _WIN32
		const auto permissions = fs::status(automatic).permissions();
		Check((permissions & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none,
			"automatic recovery creates owner-only output permissions");
#endif
		encoder.calls = 0;
		observer->OnFrameComplete(0, 0);
		const auto repeated = additionalFiles();
		Check(encoder.calls == 1 && completePrivateFrame(automatic) && repeated.size() == 1 && completePrivateFrame(repeated.front()),
			"automatic recovery repeated render preserves its earlier file and creates a fresh complete candidate");
		for( const auto& path : repeated ) fs::remove(path);
		fs::remove(automatic);
		observer->release();

		// A complete staged image is already a usable recovery artifact. Make
		// ordinary publication fail after encoding and ensure it is reused.
		const auto failedTarget = scratch / "publication.recovery";
		std::ofstream(failedTarget, std::ios::binary) << "previous image";
		encoder.calls = 0;
		encoder.afterWrite = [&] {
			fs::remove(failedTarget);
			fs::create_directory(failedTarget);
		};
		auto* retainedObserver = new FileEncoderObserver(store, &encoder, opts, (scratch / "publication").string(), false);
		const auto redundantAutomatic = scratch / ("fro_temp_" + std::to_string(reinterpret_cast<uintptr_t>(retainedObserver)) + ".recovery");
		retainedObserver->OnFrameComplete(0, 0);
		unsigned int completeArtifacts = 0;
		for( const auto& entry : fs::directory_iterator(scratch) ) {
			if( !entry.is_directory() || entry.path().filename().string().find(".rise-write-") != 0 ) continue;
			std::vector<unsigned char> retained;
			if( ReadFileAllBytes((entry.path() / "output").string(), retained) && retained == expectedFrame ) ++completeArtifacts;
		}
		Check(encoder.calls == 1 && completeArtifacts == 1 && !fs::exists(redundantAutomatic),
			"automatic recovery reuses complete failed-publication stage without encoder replay or a second automatic file");
		retainedObserver->release();
		store->release();
		fs::current_path(restore.previous);
		fs::remove_all(scratch);
	}

	void TestNullRasterizerGuard()
	{
		const std::string shader =
			"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n";
		const std::string froPattern = MakeTempPathWithoutExt() + "_fro_guard_test";

		// Case 1: file_rasterizeroutput chunk PRECEDES the rasterizer
		// chunk.  Pre-fix this segfaulted inside
		// Job::AddFileRasterizerOutput's unguarded
		// `pRasterizer->AddRasterizerOutput(...)`.  Post-fix: the load
		// must fail cleanly (not crash).
		{
			const std::string scene = "RISE ASCII SCENE 7\n" + shader +
				GuardFroChunk( froPattern + "_1" ) + GuardRasterizerChunk() + GuardSceneTail();
			const std::string path = MakeTempPathWithoutExt() + "_fro_before_rast.RISEscene";
			Check( WriteSceneFile( path, scene ),
				"[null-guard] FRO-before-rasterizer: temp scene written" );

			Job* j = new Job();
			const bool ok = j->LoadAsciiSceneAuto( path.c_str() );
			Check( !ok,
				"[null-guard] FRO-before-rasterizer: LoadAsciiSceneAuto fails cleanly "
				"(process survives -- pre-fix this segfaulted)" );
			j->release();
			std::remove( path.c_str() );
		}

		// Case 2: file_rasterizeroutput chunk with NO rasterizer chunk
		// anywhere in the scene.  Same unguarded deref, reached via the
		// "no rasterizer ever declared" path instead of "declared later".
		{
			const std::string scene = "RISE ASCII SCENE 7\n" + shader +
				GuardFroChunk( froPattern + "_2" ) + GuardSceneTail();
			const std::string path = MakeTempPathWithoutExt() + "_fro_no_rast.RISEscene";
			Check( WriteSceneFile( path, scene ),
				"[null-guard] FRO-no-rasterizer: temp scene written" );

			Job* j = new Job();
			const bool ok = j->LoadAsciiSceneAuto( path.c_str() );
			Check( !ok,
				"[null-guard] FRO-no-rasterizer: LoadAsciiSceneAuto fails cleanly "
				"(process survives -- pre-fix this segfaulted)" );
			j->release();
			std::remove( path.c_str() );
		}

		// Case 3 (control): rasterizer chunk precedes the FRO chunk --
		// the correctly-ordered scene.  The null-guard must not
		// false-reject this; the load must SUCCEED.
		{
			const std::string scene = "RISE ASCII SCENE 7\n" + shader +
				GuardRasterizerChunk() + GuardFroChunk( froPattern + "_3" ) + GuardSceneTail();
			const std::string path = MakeTempPathWithoutExt() + "_rast_before_fro.RISEscene";
			Check( WriteSceneFile( path, scene ),
				"[null-guard] control (rasterizer-before-FRO): temp scene written" );

			Job* j = new Job();
			const bool ok = j->LoadAsciiSceneAuto( path.c_str() );
			Check( ok,
				"[null-guard] control (rasterizer-before-FRO): LoadAsciiSceneAuto SUCCEEDS" );
			j->release();
			std::remove( path.c_str() );
		}

		// Case 4: Job::RemoveRasterizerOutputs on a fresh Job that has
		// never had a rasterizer chunk finalize.  Pre-fix this was the
		// same unguarded `pRasterizer->FreeRasterizerOutputs()` deref,
		// reachable from the interactive console's
		// `remove rasterizeroutputs` command before any rasterizer is set.
		{
			Job* j = new Job();
			const bool ok = j->RemoveRasterizerOutputs();
			Check( !ok,
				"[null-guard] RemoveRasterizerOutputs on a rasterizer-less Job returns "
				"false (process survives -- pre-fix this segfaulted)" );
			j->release();
		}
	}

	void TestRasterSanityScan()
	{
		auto isClose = []( double a, double b, double eps = 1e-9 ) {
			return std::fabs( a - b ) < eps;
		};

		// 1. Clean image yields zero negatives.
		{
			auto* img = new RasterImage_Template<RISEPel>( 4, 4, RISEColor( RISEPel( 0.5, 0.5, 0.5 ), 1.0 ) );
			const RasterSanityReport r = ScanRasterImageForPathologicalPixels( *img );
			Check( r.negativeCount == 0 && r.maxNegativeMagnitude == 0.0,
				"[sanity-scan] clean image reports zero negatives" );
			img->release();
		}

		// 2. Single negative channel pixel counted once with exact magnitude.
		{
			auto* img = new RasterImage_Template<RISEPel>( 4, 4, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
			img->SetPEL( 1, 2, RISEColor( RISEPel( 0.3, -0.25, 0.1 ), 1.0 ) );
			const RasterSanityReport r = ScanRasterImageForPathologicalPixels( *img );
			Check( r.negativeCount == 1 && isClose( r.maxNegativeMagnitude, 0.25 ),
				"[sanity-scan] single negative pixel counted once with magnitude 0.25" );
			img->release();
		}

		// 3. Multiple negative channels on one pixel still count as one pixel.
		{
			auto* img = new RasterImage_Template<RISEPel>( 4, 4, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
			img->SetPEL( 0, 0, RISEColor( RISEPel( -0.1, -0.5, 0.2 ), 1.0 ) );
			const RasterSanityReport r = ScanRasterImageForPathologicalPixels( *img );
			Check( r.negativeCount == 1 && isClose( r.maxNegativeMagnitude, 0.5 ),
				"[sanity-scan] multi-channel negative pixel counted once with max magnitude 0.5" );
			img->release();
		}

		// 4. Multiple distinct negative pixels counted separately with global max magnitude.
		{
			auto* img = new RasterImage_Template<RISEPel>( 4, 4, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
			img->SetPEL( 0, 0, RISEColor( RISEPel( -0.05, 0.2, 0.2 ), 1.0 ) );
			img->SetPEL( 2, 3, RISEColor( RISEPel( 0.1, -0.3, 0.1 ), 1.0 ) );
			img->SetPEL( 3, 0, RISEColor( RISEPel( 0.0, 0.0, -0.01 ), 1.0 ) );
			const RasterSanityReport r = ScanRasterImageForPathologicalPixels( *img );
			Check( r.negativeCount == 3 && isClose( r.maxNegativeMagnitude, 0.3 ),
				"[sanity-scan] multiple negative pixels counted per-pixel with max magnitude 0.3" );
			img->release();
		}

		// 5. Alpha channel negatives are ignored.
		{
			auto* img = new RasterImage_Template<RISEPel>( 4, 4, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
			img->SetPEL( 1, 1, RISEColor( RISEPel( 0.1, 0.1, 0.1 ), -0.5 ) );
			const RasterSanityReport r = ScanRasterImageForPathologicalPixels( *img );
			Check( r.negativeCount == 0,
				"[sanity-scan] negative alpha channel is ignored" );
			img->release();
		}

		// 6. Tiny negative value is still counted truthfully.
		{
			auto* img = new RasterImage_Template<RISEPel>( 4, 4, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
			img->SetPEL( 0, 0, RISEColor( RISEPel( -1e-15, 0.1, 0.1 ), 1.0 ) );
			const RasterSanityReport r = ScanRasterImageForPathologicalPixels( *img );
			Check( r.negativeCount == 1 && r.maxNegativeMagnitude > 0.0,
				"[sanity-scan] tiny negative -1e-15 is counted" );
			img->release();
		}

		// 7. Large magnitude negative is reported accurately.
		{
			auto* img = new RasterImage_Template<RISEPel>( 4, 4, RISEColor( RISEPel( 0, 0, 0 ), 1.0 ) );
			img->SetPEL( 2, 2, RISEColor( RISEPel( -42.0, 0.0, 0.0 ), 1.0 ) );
			const RasterSanityReport r = ScanRasterImageForPathologicalPixels( *img );
			Check( r.negativeCount == 1 && isClose( r.maxNegativeMagnitude, 42.0 ),
				"[sanity-scan] large negative magnitude -42.0 reported accurately" );
			img->release();
		}
	}
}

int main()
{
	ProcessWatchdog watchdog;
	// This test hands FileRasterizerOutput ABSOLUTE temp paths (see
	// MakeTempPathWithoutExt's comment).  FileRasterizerOutput's
	// constructor unconditionally prepends RISE_MEDIA_PATH onto its
	// pattern when `rendered_output_in_rise_media_folder` is TRUE (the
	// checked-in global.options default) — a real, intentional piece
	// of library behaviour for the SCENE-AUTHORED relative patterns
	// every production caller actually passes it.  No production
	// caller ever hands it an absolute path, so that concatenation
	// never needs to special-case one.  This test is the exception:
	// it exists to exercise the shim in isolation, so it must
	// neutralize the concatenation for its own lifetime rather than
	// asking the library to change that contract.  Save/restore
	// RISE_MEDIA_PATH around the whole run so a dev shell that has it
	// exported (per the Quickstart) doesn't turn our absolute temp
	// paths into a bogus double-rooted path that fails to open and
	// falls back to littering fro_temp_* files in the cwd.
	const char* savedMediaPath = std::getenv( "RISE_MEDIA_PATH" );
	const bool hadMediaPath = ( savedMediaPath != nullptr );
	const std::string savedMediaPathValue = hadMediaPath ? savedMediaPath : std::string();
#ifdef _WIN32
	_putenv_s( "RISE_MEDIA_PATH", "" );
#else
	setenv( "RISE_MEDIA_PATH", "", 1 );
#endif

	std::cout << "FileRasterizerOutputShimTest L3 — shim → file ≡ L2 IFrameEncoder bytes\n";
	std::cout << "----------------------------------------------------------------------\n";

	TestAllFormats();
	#ifndef NO_PNG_SUPPORT
	TestCameraExposurePropagation();
	#endif
	#ifndef NO_EXR_SUPPORT
	TestHDRZerosCameraEV();
	#endif
	#ifndef NO_PNG_SUPPORT
	TestDenoiseDualWrite();
	TestAnimationFrameNumbering();
	#endif
	TestLongOutputPattern();
	#ifndef NO_PNG_SUPPORT
	TestMultiFrameReuse();
	TestNullRasterizerGuard();
	#endif
	TestAutomaticRecoveryNames();
	TestRasterSanityScan();

	std::cout << "----------------------------------------------------------------------\n";
	std::cout << "passed " << gPassCount << ", failed " << gFailCount << "\n";

	if ( hadMediaPath ) {
#ifdef _WIN32
		_putenv_s( "RISE_MEDIA_PATH", savedMediaPathValue.c_str() );
#else
		setenv( "RISE_MEDIA_PATH", savedMediaPathValue.c_str(), 1 );
#endif
	} else {
#ifdef _WIN32
		_putenv_s( "RISE_MEDIA_PATH", "" );
#else
		unsetenv( "RISE_MEDIA_PATH" );
#endif
	}

	return gFailCount == 0 ? 0 : 1;
}
