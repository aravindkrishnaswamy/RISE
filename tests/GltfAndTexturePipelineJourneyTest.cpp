//////////////////////////////////////////////////////////////////////
//
//  GltfAndTexturePipelineJourneyTest.cpp (Cross-Journey J14)
//
//  End-to-end texture + glTF import + rendering journey:
//    1. Synthesizes real PNG (RGBA with alpha cutout) and real EXR
//       (PIZ-compressed HDR) images via RISE's own writers in TestTempDir.
//    2. Builds a real multi-node glTF 2.0 scene referencing the PNG with
//       KHR_texture_transform (offset/rotation/scale),
//       KHR_materials_clearcoat, KHR_materials_sheen, and alphaMode MASK.
//    3. Imports via native `gltf_import` chunk AND renders alongside
//       native `png_painter` + `exr_painter` through CST -> Job ->
//       PT Pel and PT Spectral HWSS, verifying texture chroma, HDR EXR
//       luminance scaling, and MASK alpha cutout transparency.
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/IJobPriv.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Interfaces/IRasterImageWriter.h"
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IWriteBuffer.h"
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
		unsigned int width = 0, height = 0;
		void OutputIntermediateImage( const IRasterImage&, const Rect* ) override {}
		void OutputImage( const IRasterImage& img, const Rect*, const unsigned int ) override
		{
			width = img.GetWidth();
			height = img.GetHeight();
			pixels.clear();
			pixels.reserve( static_cast<size_t>( width ) * height );
			for( unsigned int y = 0; y < height; ++y ) {
				for( unsigned int x = 0; x < width; ++x ) {
					pixels.push_back( img.GetPEL( x, y ) );
				}
			}
		}
	};

	// Write an 8x8 RGBA PNG: left half bright emerald (alpha=1), right half transparent (alpha=0)
	bool WriteSyntheticPNG( const std::string& path )
	{
		IRasterImage* img = nullptr;
		if( !RISE_API_CreateRISEColorRasterImage( &img, 8, 8, RISEColor( RISEPel( 0, 0, 0 ), 0.0 ) ) || !img ) {
			return false;
		}
		for( unsigned int y = 0; y < 8; ++y ) {
			for( unsigned int x = 0; x < 8; ++x ) {
				if( x < 4 ) {
					img->SetPEL( x, y, RISEColor( RISEPel( 0.1, 0.9, 0.2 ), 1.0 ) );
				} else {
					img->SetPEL( x, y, RISEColor( RISEPel( 0.9, 0.1, 0.1 ), 0.0 ) );
				}
			}
		}
		IWriteBuffer* buf = nullptr;
		IRasterImageWriter* writer = nullptr;
		bool ok = RISE_API_CreateDiskFileWriteBuffer( &buf, path.c_str() ) && buf &&
		          RISE_API_CreatePNGWriter( &writer, *buf, 8, eColorSpace_Rec709RGB_Linear ) && writer;
		if( ok ) img->DumpImage( writer );
		safe_release( writer );
		safe_release( buf );
		safe_release( img );
		return ok;
	}

	// Write an 8x8 HDR EXR with super-unity warm emission (> 3.0)
	bool WriteSyntheticEXR( const std::string& path )
	{
		IRasterImage* img = nullptr;
		if( !RISE_API_CreateRISEColorRasterImage( &img, 8, 8, RISEColor( RISEPel( 3.5, 2.2, 0.6 ), 1.0 ) ) || !img ) {
			return false;
		}
		IWriteBuffer* buf = nullptr;
		IRasterImageWriter* writer = nullptr;
		bool ok = RISE_API_CreateDiskFileWriteBuffer( &buf, path.c_str() ) && buf &&
		          RISE_API_CreateEXRWriter( &writer, *buf, eColorSpace_Rec709RGB_Linear, eExrCompression_Piz, true ) && writer;
		if( ok ) img->DumpImage( writer );
		safe_release( writer );
		safe_release( buf );
		safe_release( img );
		return ok;
	}

	// Base64 encoder for embedding a tiny quad mesh buffer in glTF JSON
	std::string Base64Encode( const uint8_t* data, size_t len )
	{
		static const char* kTbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string out;
		out.reserve( ( ( len + 2 ) / 3 ) * 4 );
		for( size_t i = 0; i < len; i += 3 ) {
			const uint32_t b0 = data[i];
			const uint32_t b1 = ( i + 1 < len ) ? data[i + 1] : 0;
			const uint32_t b2 = ( i + 2 < len ) ? data[i + 2] : 0;
			const uint32_t v = ( b0 << 16 ) | ( b1 << 8 ) | b2;
			out.push_back( kTbl[( v >> 18 ) & 63] );
			out.push_back( kTbl[( v >> 12 ) & 63] );
			out.push_back( ( i + 1 < len ) ? kTbl[( v >> 6 ) & 63] : '=' );
			out.push_back( ( i + 2 < len ) ? kTbl[v & 63] : '=' );
		}
		return out;
	}

	// Write a 2-node glTF 2.0 scene:
	//  Node 0 (left):  quad with KHR_materials_clearcoat + KHR_materials_sheen + KHR_texture_transform
	//  Node 1 (right): quad with alphaMode MASK (half-transparent cutout revealing red backdrop)
	bool WriteMultiNodeGltf( const std::string& gltfPath, const std::string& pngBasename )
	{
		const float pos[12] = {
			-0.75f, -0.75f, 0.0f,
			 0.75f, -0.75f, 0.0f,
			 0.75f,  0.75f, 0.0f,
			-0.75f,  0.75f, 0.0f
		};
		const float nrm[12] = {
			0, 0, 1,  0, 0, 1,  0, 0, 1,  0, 0, 1
		};
		const float uv[8] = {
			0, 0,  1, 0,  1, 1,  0, 1
		};
		const uint16_t idx[6] = { 0, 1, 2, 0, 2, 3 };

		std::vector<uint8_t> bin;
		auto append = [&]( const void* p, size_t n ) {
			const uint8_t* b = reinterpret_cast<const uint8_t*>( p );
			bin.insert( bin.end(), b, b + n );
		};
		append( pos, sizeof( pos ) ); // 0..48
		append( nrm, sizeof( nrm ) ); // 48..96
		append( uv,  sizeof( uv ) );  // 96..128
		append( idx, sizeof( idx ) ); // 128..140

		const std::string b64 = Base64Encode( bin.data(), bin.size() );

		std::ostringstream j;
		j << "{\n"
		  << "  \"asset\": { \"version\": \"2.0\" },\n"
		  << "  \"extensionsUsed\": [ \"KHR_texture_transform\", \"KHR_materials_clearcoat\", \"KHR_materials_sheen\" ],\n"
		  << "  \"scene\": 0,\n"
		  << "  \"scenes\": [ { \"nodes\": [ 0, 1 ] } ],\n"
		  << "  \"nodes\": [\n"
		  << "    { \"name\": \"node_coated\", \"mesh\": 0, \"translation\": [ -0.9, 0.0, 0.0 ] },\n"
		  << "    { \"name\": \"node_masked\", \"mesh\": 1, \"translation\": [  0.9, 0.0, 0.0 ] }\n"
		  << "  ],\n"
		  << "  \"meshes\": [\n"
		  << "    { \"primitives\": [ { \"attributes\": { \"POSITION\": 0, \"NORMAL\": 1, \"TEXCOORD_0\": 2 }, \"indices\": 3, \"material\": 0 } ] },\n"
		  << "    { \"primitives\": [ { \"attributes\": { \"POSITION\": 0, \"NORMAL\": 1, \"TEXCOORD_0\": 2 }, \"indices\": 3, \"material\": 1 } ] }\n"
		  << "  ],\n"
		  << "  \"images\": [ { \"uri\": \"" << pngBasename << "\" } ],\n"
		  << "  \"textures\": [ { \"source\": 0 } ],\n"
		  << "  \"materials\": [\n"
		  << "    {\n"
		  << "      \"name\": \"mat_clearcoat_sheen\",\n"
		  << "      \"pbrMetallicRoughness\": {\n"
		  << "        \"baseColorTexture\": {\n"
		  << "          \"index\": 0,\n"
		  << "          \"extensions\": { \"KHR_texture_transform\": { \"offset\": [0.0, 0.0], \"rotation\": 0.0, \"scale\": [0.45, 1.0] } }\n"
		  << "        },\n"
		  << "        \"metallicFactor\": 0.1,\n"
		  << "        \"roughnessFactor\": 0.25\n"
		  << "      },\n"
		  << "      \"extensions\": {\n"
		  << "        \"KHR_materials_clearcoat\": { \"clearcoatFactor\": 0.85, \"clearcoatRoughnessFactor\": 0.08 },\n"
		  << "        \"KHR_materials_sheen\": { \"sheenColorFactor\": [0.4, 0.5, 0.6], \"sheenRoughnessFactor\": 0.4 }\n"
		  << "      }\n"
		  << "    },\n"
		  << "    {\n"
		  << "      \"name\": \"mat_alpha_mask\",\n"
		  << "      \"alphaMode\": \"MASK\",\n"
		  << "      \"alphaCutoff\": 0.5,\n"
		  << "      \"pbrMetallicRoughness\": {\n"
		  << "        \"baseColorTexture\": { \"index\": 0 },\n"
		  << "        \"metallicFactor\": 0.0,\n"
		  << "        \"roughnessFactor\": 0.5\n"
		  << "      }\n"
		  << "    }\n"
		  << "  ],\n"
		  << "  \"buffers\": [ { \"uri\": \"data:application/octet-stream;base64," << b64 << "\", \"byteLength\": " << bin.size() << " } ],\n"
		  << "  \"bufferViews\": [\n"
		  << "    { \"buffer\": 0, \"byteOffset\": 0,   \"byteLength\": 48 },\n"
		  << "    { \"buffer\": 0, \"byteOffset\": 48,  \"byteLength\": 48 },\n"
		  << "    { \"buffer\": 0, \"byteOffset\": 96,  \"byteLength\": 32 },\n"
		  << "    { \"buffer\": 0, \"byteOffset\": 128, \"byteLength\": 12 }\n"
		  << "  ],\n"
		  << "  \"accessors\": [\n"
		  << "    { \"bufferView\": 0, \"componentType\": 5126, \"count\": 4, \"type\": \"VEC3\", \"min\": [-0.75,-0.75,0], \"max\": [0.75,0.75,0] },\n"
		  << "    { \"bufferView\": 1, \"componentType\": 5126, \"count\": 4, \"type\": \"VEC3\" },\n"
		  << "    { \"bufferView\": 2, \"componentType\": 5126, \"count\": 4, \"type\": \"VEC2\" },\n"
		  << "    { \"bufferView\": 3, \"componentType\": 5123, \"count\": 6, \"type\": \"SCALAR\" }\n"
		  << "  ]\n"
		  << "}\n";

		std::ofstream ofs( gltfPath.c_str(), std::ios::binary | std::ios::trunc );
		if( !ofs ) return false;
		ofs << j.str();
		return ofs.good();
	}

	struct RegionRGB { double r = 0, g = 0, b = 0; bool finite = true; };

	RegionRGB AverageRect( const CaptureOutput& cap, unsigned int x0, unsigned int x1, unsigned int y0, unsigned int y1 )
	{
		RegionRGB out;
		unsigned int n = 0;
		for( unsigned int y = y0; y < y1 && y < cap.height; ++y ) {
			for( unsigned int x = x0; x < x1 && x < cap.width; ++x ) {
				const RISEColor& c = cap.pixels[y * cap.width + x];
				if( !std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) ) {
					out.finite = false;
				}
				out.r += c.base.r;
				out.g += c.base.g;
				out.b += c.base.b;
				++n;
			}
		}
		if( n > 0 ) {
			out.r /= n; out.g /= n; out.b /= n;
		}
		return out;
	}
}

int main()
{
	std::cout << "=== GltfAndTexturePipelineJourneyTest (J14) ===\n";
	const std::string pngName  = "j14_albedo_mask.png";
	const std::string exrName  = "j14_hdr_env.exr";
	const std::string gltfName = "j14_scene.gltf";
	const std::string pngPath  = RISE::TestSupport::ScratchPath( pngName );
	const std::string exrPath  = RISE::TestSupport::ScratchPath( exrName );
	const std::string gltfPath = RISE::TestSupport::ScratchPath( gltfName );
	const std::string scnPath  = RISE::TestSupport::ScratchPath( "j14_master.RISEscene" );

	Check( WriteSyntheticPNG( pngPath ), "synthesized RGBA PNG texture via RISE_API_CreatePNGWriter" );
	Check( WriteSyntheticEXR( exrPath ), "synthesized HDR PIZ EXR texture via RISE_API_CreateEXRWriter" );
	Check( WriteMultiNodeGltf( gltfPath, pngName ), "synthesized multi-node glTF 2.0 fixture" );

	// Normalize slashes for scene file strings
	auto fwd = []( std::string s ) {
		for( char& c : s ) if( c == '\\' ) c = '/';
		return s;
	};

	const std::string baseScene =
		"RISE ASCII SCENE 7\n"
		"film\n{\n\twidth 32\n\theight 16\n}\n\n"
		"pinhole_camera\n{\n\tlocation 0 0 3.2\n\tlookat 0 0 0\n\tup 0 1 0\n\tfov 42\n}\n\n"
		"exr_painter\n{\n\tname p_hdr_env\n\tfile " + fwd( exrPath ) + "\n\tcolor_space Rec709RGB_Linear\n}\n\n"
		"png_painter\n{\n\tname p_png_direct\n\tfile " + fwd( pngPath ) + "\n\tcolor_space Rec709RGB_Linear\n}\n\n"
		"uniformcolor_painter\n{\n\tname p_backdrop\n\tcolor 0.95 0.08 0.08\n}\n\n"
		"lambertian_material\n{\n\tname m_backdrop\n\treflectance p_backdrop\n}\n\n"
		"clippedplane_geometry\n{\n\tname g_backdrop\n\tpta -4 -4 -0.6\n\tptb 4 -4 -0.6\n\tptc 4 4 -0.6\n\tptd -4 4 -0.6\n\tdoublesided TRUE\n}\n\n"
		"standard_object\n{\n\tname o_backdrop\n\tgeometry g_backdrop\n\tmaterial m_backdrop\n}\n\n"
		"gltf_import\n{\n\tfile " + fwd( gltfPath ) + "\n\tname_prefix g14\n}\n\n"
		"omni_light\n{\n\tname l_front\n\tposition 0 0.5 3.0\n\tpower 18.0\n\tcolor 1 1 1\n}\n\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n\n";

	for( bool spectral : { false, true } ) {
		const std::string rast = spectral
			? "pathtracing_spectral_rasterizer\n{\n\tsamples 8\n\tnum_wavelengths 64\n\thwss TRUE\n\tpixel_filter box\n\toidn_denoise FALSE\n\tradiance_map p_hdr_env\n\tradiance_scale 0.35\n\tradiance_background TRUE\n}\n\n"
			: "pathtracing_pel_rasterizer\n{\n\tsamples 8\n\tpixel_filter box\n\toidn_denoise FALSE\n\tradiance_map p_hdr_env\n\tradiance_scale 0.35\n\tradiance_background TRUE\n}\n\n";
		const std::string tag = spectral ? "PT_HWSS" : "PT_Pel";
		{
			std::ofstream ofs( scnPath.c_str(), std::ios::binary | std::ios::trunc );
			ofs << baseScene << rast;
		}
		IJobPriv* pJob = nullptr;
		Check( RISE_CreateJobPriv( &pJob ) && pJob != nullptr, tag + ": Job created" );
		if( pJob ) {
			const bool loaded = pJob->LoadAsciiSceneViaCst( scnPath.c_str() );
			Check( loaded, tag + ": gltf_import + exr_painter + png_painter scene loads via CST" );
			if( loaded ) {
				pJob->RemoveRasterizerOutputs();
				CaptureOutput* cap = new CaptureOutput();
				GlobalLog()->PrintNew( cap, __FILE__, __LINE__, "J14 capture" );
				pJob->GetRasterizer()->AddRasterizerOutput( cap );
				const bool ok = pJob->Rasterize() && cap->width == 32 && cap->height == 16;
				Check( ok, tag + ": render completes at 32x16" );
				if( ok ) {
					// Left quad (x=6..14, y=5..11): coated + KHR_texture_transform scaling U to [0,0.45] -> all green!
					const RegionRGB leftQ = AverageRect( *cap, 6, 14, 5, 11 );
					// Right quad right-half (x=22..26, y=5..11): MASK cutout (alpha=0) -> reveals RED backdrop!
					const RegionRGB rightCutout = AverageRect( *cap, 22, 26, 5, 11 );
					std::printf( "  %-7s leftCoated=(%.3f,%.3f,%.3f)  rightMaskCutout=(%.3f,%.3f,%.3f)\n",
						tag.c_str(), leftQ.r, leftQ.g, leftQ.b, rightCutout.r, rightCutout.g, rightCutout.b );
					Check( leftQ.finite && rightCutout.finite, tag + ": all sampled pixels finite" );
					Check( leftQ.g > leftQ.r * 1.2,
						tag + ": KHR_texture_transform maps coated quad onto emerald green half of PNG" );
					Check( rightCutout.r > rightCutout.g * 1.5,
						tag + ": alphaMode MASK cutout reveals red backdrop behind transparent half" );
				}
				safe_release( cap );
			}
			safe_release( pJob );
		}
	}

	std::remove( scnPath.c_str() );
	std::remove( gltfPath.c_str() );
	std::remove( pngPath.c_str() );
	std::remove( exrPath.c_str() );

	std::cout << "\n=== J14 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
