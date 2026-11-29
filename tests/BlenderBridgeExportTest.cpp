//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeExportTest.cpp - ABI v28 contract test for
//    `rise_blender_export_scene`: the .RISEscene a Blender scene
//    exports must be the render's own translation.
//
//    Each case builds one scene payload, exports it, loads the file
//    with the CLI's own loader (IJob::LoadAsciiSceneAuto, the CST
//    derive), and checks
//      * every entity the bridge registered exists in the loaded job
//        under the same name (painters, scalar painters, materials,
//        modifiers, geometries, objects, lights, shaders);
//      * the two jobs render the same image -- three bridge renders
//        (rise_blender_render_scene) against two renders of the loaded
//        job's own rasterizer, same film, same samples, OIDN off: the
//        mean cross-pair difference within 1.25x of the within-pair one;
//      * the export reports only warnings matching the case's expected
//        fragments, each fragment at least once (a
//        typo'd chunk parameter fails the export outright; on a lenient
//        rasterizer chunk it surfaces as an unexpected warning).
//
//    Covers painters (uniform sRGB, PNG with wrap/filter, expression,
//    blend, uv transform), scalar wrappers (relief height, rough-
//    dielectric clamped alpha, matscalar::sq, tau_rgb, Cauchy and
//    thin-film piecewise curves), modifiers (bump, relief, normal map),
//    materials (lambert, PBR with coat + sheen + emission, dielectric
//    with dispersion and an AR film, rough dielectric, Oren-Nayar EON,
//    mix, thin-film metal, alpha mask, GGX, random-walk SSS, diffuse
//    transmission, emissive Lambert), modifier stacks/blends, object
//    matrices + Object Info, interior and global media, lights, pinhole /
//    thin-lens / orthographic / fisheye cameras, every rasterizer kind the
//    bridge offers (PT, BDPT, VCM, MLT and Auto, each Pel and spectral, plus
//    the legacy pixelpel), EXR / HDR / TIFF / JPEG painters, hair
//    (all three tiers), the world-ambient light, and the
//    export's own guarantees (warnings
//    for what cannot be carried, sanitised and colliding names, asset
//    staging / markers / case folding / '%' folders, failed-write rollback).
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../src/Blender/native/rise_blender_bridge.cpp"
#include "../src/Library/Materials/NullBoundaryMaterial.h"

static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace
{
	//! A per-process root under the temp folder, so two runs (two worktrees,
	//! parallel sessions) never delete or overwrite each other's files.
	std::filesystem::path TestRoot()
	{
		static const std::filesystem::path root = [] {
			const std::filesystem::path r = std::filesystem::temp_directory_path() /
				( "rise_export_test_pid" + std::to_string( SceneTextRecorder::ProcessId() ) );
			std::error_code ec;
			std::filesystem::create_directories( r, ec );
			return r;
		}();
		return root;
	}

	struct NameCollector : public RISE::IEnumCallback<const char*>
	{
		std::set<std::string> names;
		bool operator()( const char* const& name ) override
		{
			names.insert( name ? name : "" );
			return true;
		}
	};

	template<class Manager>
	std::set<std::string> Names( Manager* manager )
	{
		NameCollector collect;
		if( manager ) {
			manager->EnumerateItemNames( collect );
		}
		return collect.names;
	}

	// A unit quad in the XZ plane facing -Y, UV-mapped.
	const float kQuadVerts[12] = { -1, 0, -1,   1, 0, -1,   1, 0, 1,   -1, 0, 1 };
	const float kQuadNorms[12] = { 0, -1, 0,   0, -1, 0,   0, -1, 0,   0, -1, 0 };
	const float kQuadUVs[12]   = { 0, 0, 0,   1, 0, 0,   1, 1, 0,   0, 1, 0 };
	const uint32_t kQuadIdx[6] = { 0, 1, 2, 0, 2, 3 };

	rise_blender_mesh Quad( const char* name )
	{
		rise_blender_mesh mesh;
		std::memset( &mesh, 0, sizeof( mesh ) );
		mesh.name = name;
		mesh.vertices = kQuadVerts; mesh.normals = kQuadNorms; mesh.uvs = kQuadUVs;
		mesh.vertex_indices = kQuadIdx; mesh.normal_indices = kQuadIdx; mesh.uv_indices = kQuadIdx;
		mesh.num_vertices = 4; mesh.num_normals = 4; mesh.num_uvs = 4; mesh.num_triangles = 2;
		mesh.double_sided = 1;
		return mesh;
	}

	// A closed unit cube (random-walk SSS refuses volume-free geometry),
	// one vertex per corner so each face carries its own normal and UVs.
	struct CubeData {
		std::vector<float> verts, norms, uvs;
		std::vector<uint32_t> idx;
		CubeData() {
			const float n[6][3] = { {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1} };
			for( int f = 0; f < 6; ++f ) {
				const float* N = n[f];
				// Two tangents perpendicular to N.
				const float a[3] = { N[1] != 0.0f ? 1.0f : 0.0f, N[1] != 0.0f ? 0.0f : 1.0f, 0.0f };
				const float b[3] = { N[1]*a[2] - N[2]*a[1], N[2]*a[0] - N[0]*a[2], N[0]*a[1] - N[1]*a[0] };
				const float corners[4][2] = { {-1,-1}, {1,-1}, {1,1}, {-1,1} };
				const uint32_t base = uint32_t( verts.size() / 3 );
				for( int c = 0; c < 4; ++c ) {
					for( int k = 0; k < 3; ++k ) {
						verts.push_back( N[k] + corners[c][0] * a[k] + corners[c][1] * b[k] );
						norms.push_back( N[k] );
					}
					uvs.push_back( 0.5f + 0.5f * corners[c][0] ); uvs.push_back( 0.5f + 0.5f * corners[c][1] ); uvs.push_back( 0.0f );
				}
				const uint32_t tri[6] = { 0, 1, 2, 0, 2, 3 };
				for( uint32_t t : tri ) idx.push_back( base + t );
			}
		}
	};

	rise_blender_mesh Cube( const char* name, const CubeData& d )
	{
		rise_blender_mesh mesh;
		std::memset( &mesh, 0, sizeof( mesh ) );
		mesh.name = name;
		mesh.vertices = d.verts.data(); mesh.normals = d.norms.data(); mesh.uvs = d.uvs.data();
		mesh.vertex_indices = d.idx.data(); mesh.normal_indices = d.idx.data(); mesh.uv_indices = d.idx.data();
		mesh.num_vertices = uint32_t( d.verts.size() / 3 ); mesh.num_normals = mesh.num_vertices; mesh.num_uvs = mesh.num_vertices;
		mesh.num_triangles = uint32_t( d.idx.size() / 3 );
		return mesh;
	}

	rise_blender_object Object( const char* name, const char* geometry, const char* material,
		const float x, const float z, const float rot = 0.0f )
	{
		rise_blender_object obj;
		std::memset( &obj, 0, sizeof( obj ) );
		obj.name = name;
		obj.geometry_name = geometry;
		obj.material_name = material;
		const float c = std::cos( rot ), s = std::sin( rot );
		// Row-major: rotate about Y, scale 0.45, translate (x, 0, z).
		const float m[16] = {
			0.45f * c, 0, 0.45f * s, x,
			0, 0.45f, 0, 0,
			-0.45f * s, 0, 0.45f * c, z,
			0, 0, 0, 1 };
		std::memcpy( obj.transform, m, sizeof( m ) );
		obj.casts_shadows = 1; obj.receives_shadows = 1; obj.visible = 1;
		obj.object_color[0] = 0.25f; obj.object_color[1] = 0.5f; obj.object_color[2] = 0.75f; obj.object_color[3] = 1.0f;
		obj.object_index = 3.0f; obj.object_random = 0.125f; obj.particle_random = 0.5f;
		return obj;
	}

	rise_blender_material Material( const char* name, const int model )
	{
		rise_blender_material mat;
		std::memset( &mat, 0, sizeof( mat ) );
		mat.name = name;
		mat.model = model;
		mat.double_sided = 1;
		return mat;
	}

	rise_blender_painter Painter( const char* name, const int kind )
	{
		rise_blender_painter p;
		std::memset( &p, 0, sizeof( p ) );
		p.name = name;
		p.kind = kind;
		p.scale[0] = p.scale[1] = p.scale[2] = 1.0f;
		p.filter_type = 1;
		return p;
	}

	rise_blender_render_settings Settings( const uint32_t kind )
	{
		rise_blender_render_settings settings;
		std::memset( &settings, 0, sizeof( settings ) );
		settings.width = 40;
		settings.height = 30;
		settings.pixel_samples = 64;
		if( const char* spp = std::getenv( "RISE_EXPORT_TEST_SPP" ) ) {	// diagnosis: separate bias from noise
			settings.pixel_samples = uint32_t( std::max( 1, std::atoi( spp ) ) );
		}
		settings.light_samples = 1;
		settings.max_recursion = 4;
		settings.rasterizer_kind = kind;
		settings.use_path_tracing = 1;
		settings.pixel_filter = RISE_BLENDER_PIXEL_FILTER_GAUSSIAN;
		settings.pixel_filter_width = 1.5f;
		settings.stability_rr_min_depth = 3;
		// Firefly clamps keep the run-to-run noise floor stable (the image
		// check compares against it), and exercise their export.
		settings.stability_direct_clamp = 4.0f;
		settings.stability_indirect_clamp = 1.5f;
		settings.stability_rr_threshold = 0.05f;
		settings.stability_use_light_bvh = 1;
		settings.progressive_samples_per_pass = 4;
		// The add-on's defaults (properties.py) for settings whose
		// zero would mean something else.
		settings.sms_max_photon_seeds = 16;
		settings.stability_optimal_mis_training_iterations = 4;
		settings.stability_optimal_mis_tile_size = 16;
		return settings;
	}

	//! Renders the exported scene with its own rasterizer into memory.
	bool RenderExported( const std::string& path, rise_blender_render_result& out, std::set<std::string> sets[8] )
	{
		RISE::IJobPriv* job = 0;
		if( !RISE::RISE_CreateJobPriv( &job ) || !job ) {
			return false;
		}
		struct Release { RISE::IJobPriv*& j; ~Release() { RISE::safe_release( j ); } } release{ job };
		if( !job->LoadAsciiSceneAuto( path.c_str() ) ) {
			std::cout << "  (LoadAsciiSceneAuto failed for " << path << ")" << std::endl;
			return false;
		}
		sets[0] = Names( job->GetPainters() );
		sets[1] = Names( job->GetScalarPainters() );
		sets[2] = Names( job->GetMaterials() );
		sets[3] = Names( job->GetModifiers() );
		sets[4] = Names( job->GetGeometries() );
		sets[5] = Names( job->GetObjects() );
		sets[6] = Names( job->GetLights() );
		sets[7] = Names( job->GetShaders() );
		job->RemoveRasterizerOutputs();
		MemoryRasterizerOutput raster_output( 0, 0 );
		if( !job->AddCallbackRasterizerOutput( &raster_output ) ) {
			return false;
		}
		if( !job->Rasterize() ) {
			return false;
		}
		return raster_output.CopyToResult( out );
	}

	//! The names the bridge itself registered, from the same build.
	bool BridgeInventory( const rise_blender_scene& scene, const rise_blender_render_settings& settings, std::set<std::string> sets[8] )
	{
		RISE::IJobPriv* job = 0;
		if( !RISE::RISE_CreateJobPriv( &job ) || !job ) {
			return false;
		}
		struct Release { RISE::IJobPriv*& j; ~Release() { RISE::safe_release( j ); } } release{ job };
		VolumeCacheGuard guard;
		std::vector<std::string> warnings;
		char err[1024] = { 0 };
		if( !build_render_job( *job, scene, settings, 0, guard, warnings, err, sizeof( err ) ) ) {
			std::cout << "  (bridge build failed: " << err << ")" << std::endl;
			return false;
		}
		sets[0] = Names( job->GetPainters() );
		sets[1] = Names( job->GetScalarPainters() );
		sets[2] = Names( job->GetMaterials() );
		sets[3] = Names( job->GetModifiers() );
		sets[4] = Names( job->GetGeometries() );
		sets[5] = Names( job->GetObjects() );
		sets[6] = Names( job->GetLights() );
		sets[7] = Names( job->GetShaders() );
		return true;
	}

	//! A 16x16 test image written with RISE's own writer for `ext`
	//! (exr / hdr / tif).  The readers are not under test here -- the
	//! export is -- so a RISE-written file is enough.
	bool WriteTestImage( const std::string& path, const std::string& ext )
	{
		RISE::IWriteBuffer* buffer = 0;
		if( !RISE::RISE_API_CreateDiskFileWriteBuffer( &buffer, path.c_str() ) || !buffer ) {
			return false;
		}
		RISE::IRasterImageWriter* writer = 0;
		bool made = false;
		if( ext == "exr" ) {
			made = RISE::RISE_API_CreateEXRWriter( &writer, *buffer, RISE::eColorSpace_Rec709RGB_Linear, RISE::eExrCompression_Zip, false, true );
		} else if( ext == "hdr" ) {
			made = RISE::RISE_API_CreateHDRWriter( &writer, *buffer, RISE::eColorSpace_Rec709RGB_Linear );
		} else if( ext == "tif" ) {
			made = RISE::RISE_API_CreateTIFFWriter( &writer, *buffer, RISE::eColorSpace_sRGB );
		}
		if( !made || !writer ) {
			RISE::safe_release( buffer );
			return false;
		}
		writer->BeginWrite( 16, 16 );
		for( unsigned int y = 0; y < 16; ++y ) {
			for( unsigned int x = 0; x < 16; ++x ) {
				const double check = ( ( x / 4 + y / 4 ) % 2 ) ? 0.6 : 0.1;
				writer->WriteColor( RISE::RISEColor( RISE::RISEPel( x / 15.0, y / 15.0, check ), 1.0 ), x, y );
			}
		}
		writer->EndWrite();
		RISE::safe_release( writer );
		RISE::safe_release( buffer );
		return true;
	}

	//! A 16x16 baseline JPEG (RISE has no JPEG writer): a UV gradient over
	//! a 4x4 checker, quality 70.
	const unsigned char kJpegBytes[] = {
		0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
		0xff, 0xdb, 0x00, 0x43, 0x00, 0x0a, 0x07, 0x07, 0x08, 0x07, 0x06, 0x0a, 0x08, 0x08, 0x08, 0x0b, 0x0a, 0x0a, 0x0b, 0x0e,
		0x18, 0x10, 0x0e, 0x0d, 0x0d, 0x0e, 0x1d, 0x15, 0x16, 0x11, 0x18, 0x23, 0x1f, 0x25, 0x24, 0x22, 0x1f, 0x22, 0x21, 0x26,
		0x2b, 0x37, 0x2f, 0x26, 0x29, 0x34, 0x29, 0x21, 0x22, 0x30, 0x41, 0x31, 0x34, 0x39, 0x3b, 0x3e, 0x3e, 0x3e, 0x25, 0x2e,
		0x44, 0x49, 0x43, 0x3c, 0x48, 0x37, 0x3d, 0x3e, 0x3b, 0xff, 0xdb, 0x00, 0x43, 0x01, 0x0a, 0x0b, 0x0b, 0x0e, 0x0d, 0x0e,
		0x1c, 0x10, 0x10, 0x1c, 0x3b, 0x28, 0x22, 0x28, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b,
		0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b,
		0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b, 0xff, 0xc0,
		0x00, 0x11, 0x08, 0x00, 0x10, 0x00, 0x10, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xff, 0xc4, 0x00,
		0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
		0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03,
		0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
		0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15,
		0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29,
		0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56,
		0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
		0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4,
		0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6,
		0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
		0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03,
		0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
		0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07,
		0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51,
		0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15,
		0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35,
		0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
		0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84,
		0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6,
		0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8,
		0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
		0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11,
		0x00, 0x3f, 0x00, 0xe2, 0x2c, 0xf4, 0x7f, 0x2b, 0x1f, 0x2e, 0x73, 0x5b, 0xd6, 0x7a, 0x3f, 0x95, 0x8f, 0x97, 0x39, 0xad,
		0xeb, 0x3d, 0x1f, 0xca, 0xc7, 0xcb, 0x9c, 0xd6, 0xf5, 0x9e, 0x8d, 0xe5, 0x63, 0xe5, 0xce, 0x6b, 0xcf, 0xc4, 0xe6, 0x5c,
		0xbd, 0x6d, 0x6f, 0x9f, 0x2d, 0xff, 0x00, 0x3b, 0xfe, 0x05, 0xe4, 0x99, 0xb6, 0xda, 0x9f, 0xff, 0xd9,
	};

	bool WriteBytes( const std::string& path, const unsigned char* bytes, const size_t size )
	{
		std::ofstream f( path.c_str(), std::ios::binary | std::ios::trunc );
		if( !f.is_open() ) {
			return false;
		}
		f.write( reinterpret_cast<const char*>( bytes ), static_cast<std::streamsize>( size ) );
		return bool( f );
	}

	void PutU32( std::vector<unsigned char>& b, const unsigned int v )
	{
		for( int i = 0; i < 4; ++i ) {
			b.push_back( static_cast<unsigned char>( ( v >> ( 8 * i ) ) & 0xffu ) );
		}
	}

	void PutF32( std::vector<unsigned char>& b, const float f )
	{
		unsigned int bits = 0;
		std::memcpy( &bits, &f, 4 );
		PutU32( b, bits );
	}

	//! A small groom in the Cem Yuksel `.hair` format (layout from
	//! HairFileLoader.h): `numStrands` 4-point strands along +Z.
	bool WriteHairFile( const std::string& path, const unsigned int numStrands )
	{
		const unsigned int points = 4, segments = points - 1;
		std::vector<unsigned char> b;
		b.push_back( 'H' ); b.push_back( 'A' ); b.push_back( 'I' ); b.push_back( 'R' );
		PutU32( b, numStrands );
		PutU32( b, numStrands * points );
		PutU32( b, ( 1u << 0 ) | ( 1u << 1 ) | ( 1u << 2 ) );	// segments + points + thickness
		PutU32( b, segments );
		PutF32( b, 0.02f );		// default thickness
		PutF32( b, 0.0f );		// default transparency
		PutF32( b, 1.0f ); PutF32( b, 1.0f ); PutF32( b, 1.0f );
		for( unsigned int i = 0; i < 88; ++i ) b.push_back( 0 );
		for( unsigned int s = 0; s < numStrands; ++s ) {
			b.push_back( static_cast<unsigned char>( segments ) ); b.push_back( 0 );
		}
		for( unsigned int s = 0; s < numStrands; ++s ) {
			for( unsigned int q = 0; q < points; ++q ) {
				PutF32( b, -1.0f + 2.0f * float( s ) / float( numStrands - 1 ) );
				PutF32( b, 0.0f );
				PutF32( b, -1.0f + 0.6f * float( q ) );
			}
		}
		for( unsigned int i = 0; i < numStrands * points; ++i ) {
			PutF32( b, 0.03f );
		}
		return WriteBytes( path, b.data(), b.size() );
	}

	std::vector<std::string> Split( const std::string& text )
	{
		std::vector<std::string> out;
		std::string line;
		for( const char c : text ) {
			if( c == '\n' ) {
				if( !line.empty() ) out.push_back( line );
				line.clear();
			} else {
				line.push_back( c );
			}
		}
		if( !line.empty() ) out.push_back( line );
		return out;
	}

	void RunCase(
		const char* label,
		const rise_blender_scene& scene,
		const rise_blender_render_settings& settings,
		const std::vector<std::string>& expected_warning_fragments,
		const double tolerance )
	{
		std::cout << "-- " << label << std::endl;
		const std::filesystem::path dir = TestRoot() /
			( std::string( "rise_export_test_" ) + label );
		std::error_code ec;
		std::filesystem::remove_all( dir, ec );
		std::filesystem::create_directories( dir, ec );
		const std::string path = ( dir / ( std::string( label ) + ".RISEscene" ) ).string();

		char err[4096] = { 0 };
		char warnings[65536] = { 0 };
		const int exported = rise_blender_export_scene( &scene, &settings, path.c_str(), warnings, sizeof( warnings ), err, sizeof( err ) );
		Check( exported != 0, std::string( label ) + ": export succeeded: " + err );
		if( !exported ) {
			return;
		}

		const std::vector<std::string> got = Split( warnings );
		for( const std::string& w : got ) {
			bool expected = false;
			for( const std::string& frag : expected_warning_fragments ) {
				expected = expected || w.find( frag ) != std::string::npos;
			}
			Check( expected, std::string( label ) + ": unexpected export warning: " + w );
		}
		for( const std::string& frag : expected_warning_fragments ) {
			bool seen = false;
			for( const std::string& w : got ) {
				seen = seen || w.find( frag ) != std::string::npos;
			}
			Check( seen, std::string( label ) + ": expected an export warning containing: " + frag );
		}

		// The file holds exactly one rasterizer and one camera, of the kinds
		// the settings and the camera ask for (an image comparison alone
		// would accept, say, a PT chunk where BDPT was asked for).
		{
			static const char* const kRasterizers[11] = {
				"pixelpel_rasterizer", "pathtracing_pel_rasterizer", "pathtracing_spectral_rasterizer",
				"bdpt_pel_rasterizer", "bdpt_spectral_rasterizer", "vcm_pel_rasterizer", "vcm_spectral_rasterizer",
				"mlt_rasterizer", "mlt_spectral_rasterizer", "auto_rasterizer", "auto_spectral_rasterizer" };
			const std::string wantRasterizer = settings.rasterizer_kind < 11 ? kRasterizers[settings.rasterizer_kind] : "";
			std::string wantCamera = "pinhole_camera";
			if( scene.camera && scene.camera->projection_type == RISE_BLENDER_CAMERA_ORTHOGRAPHIC ) wantCamera = "orthographic_camera";
			else if( scene.camera && scene.camera->projection_type == RISE_BLENDER_CAMERA_FISHEYE ) wantCamera = "fisheye_camera";
			else if( scene.camera && ( scene.camera->use_dof ||
				( ( std::fabs( scene.camera->shift_x ) > 1.0e-6f || std::fabs( scene.camera->shift_y ) > 1.0e-6f ) &&
				  scene.camera->focal_length_mm > 0.0f && scene.camera->sensor_width_mm > 0.0f && scene.camera->sensor_height_mm > 0.0f ) ) )
				wantCamera = "thinlens_camera";	// lens shift routes through the thin lens too
			std::ifstream in( path.c_str() );
			std::stringstream text;
			text << in.rdbuf();
			size_t rasterizers = 0, wanted = 0, cameras = 0, wantedCamera = 0;
			for( const std::string& line : Split( text.str() ) ) {
				const bool isRasterizer = line.size() > 11 && line.compare( line.size() - 11, 11, "_rasterizer" ) == 0;
				const bool isCamera = line.size() > 7 && line.compare( line.size() - 7, 7, "_camera" ) == 0 && line.find( '\t' ) == std::string::npos;
				rasterizers += isRasterizer ? 1 : 0;
				wanted += ( isRasterizer && line == wantRasterizer ) ? 1 : 0;
				cameras += isCamera ? 1 : 0;
				wantedCamera += ( isCamera && line == wantCamera ) ? 1 : 0;
			}
			Check( rasterizers == 1 && wanted == 1, std::string( label ) + ": the export has exactly one `" + wantRasterizer + "` chunk" );
			Check( cameras == 1 && wantedCamera == 1, std::string( label ) + ": the export has exactly one `" + wantCamera + "` chunk" );
		}

		std::set<std::string> bridgeSets[8], exportSets[8];
		Check( BridgeInventory( scene, settings, bridgeSets ), std::string( label ) + ": bridge inventory built" );

		rise_blender_render_result exportedImage;
		std::memset( &exportedImage, 0, sizeof( exportedImage ) );
		const bool loaded = RenderExported( path, exportedImage, exportSets );
		Check( loaded, std::string( label ) + ": exported scene loads and renders" );
		if( !loaded ) {
			return;
		}

		// The export sanitises names to what a .RISEscene token can hold
		// (SceneTextRecorder::Name): this case's names only need spaces
		// mapped.
		auto sanitised = []( std::string n ) {
			bool changed = n.find( ' ' ) != std::string::npos;
			for( char& c : n ) if( c == ' ' ) c = '_';
			char* end = 0;
			const double asNumber = std::strtod( n.c_str(), &end );
			( void )asNumber;
			if( !n.empty() && end && *end == '\0' ) {	// a numeric-looking name gets an n_ prefix
				n = "n_" + n;
				changed = true;
			}
			return changed ? n + "__rs" : n;	// SceneTextRecorder::Name marks a rewritten name
		};
		static const char* const kKinds[8] = { "painter", "scalar painter", "material", "modifier", "geometry", "object", "light", "shader" };
		for( int k = 0; k < 8; ++k ) {
			for( const std::string& name : bridgeSets[k] ) {
				Check( exportSets[k].count( sanitised( name ) ) == 1,
					std::string( label ) + ": exported job has the bridge's " + kKinds[k] + " `" + name + "`" );
			}
		}

		// RISE renders are not bit-reproducible run to run (two bridge
		// renders of one scene differ by sampling noise), so the image check
		// is statistical.  Three bridge renders B and two renders E of the
		// loaded export: the mean absolute difference over the six B x E
		// pairs must sit within `tolerance` of the mean over the four
		// within-group pairs (three B x B, one E x E).  Under the null the
		// two means estimate the same quantity; a wrong texture, roughness,
		// light or transform is a SYSTEMATIC difference that raises the
		// cross mean past it IN PROPORTION TO ITS EFFECT on the image (the
		// red controls in main() pin that power: a negated UV rotation
		// measures ~7x, a 25% brighter sun ~10x; a light that contributes
		// little can be wrong by tens of percent and pass).  Several pairs, not one, because in a
		// scene whose noise sits in a few pixels (a small fog box) a single
		// pair's difference is heavy-tailed.
		rise_blender_render_result bridge[3], exported2;
		std::memset( bridge, 0, sizeof( bridge ) );
		std::memset( &exported2, 0, sizeof( exported2 ) );
		char rerr[1024] = { 0 };
		bool rendered = true;
		for( rise_blender_render_result& b : bridge ) {
			rendered = rendered && rise_blender_render_scene( &scene, &settings, 0, 0, 0, &b, rerr, sizeof( rerr ) );
		}
		Check( rendered, std::string( label ) + ": bridge renders succeeded: " + rerr );
		std::set<std::string> unusedSets[8];
		const bool rerendered = RenderExported( path, exported2, unusedSets );
		Check( rerendered, std::string( label ) + ": the exported scene renders a second time" );
		const rise_blender_render_result* images[5] = { &bridge[0], &bridge[1], &bridge[2], &exportedImage, &exported2 };
		bool complete = rendered && rerendered;
		for( const rise_blender_render_result* im : images ) {
			complete = complete && im->rgba && im->width == exportedImage.width && im->height == exportedImage.height;
		}
		Check( complete, std::string( label ) + ": five images of the same size" );
		if( complete ) {
			const size_t n = size_t( exportedImage.width ) * exportedImage.height * 4;
			// Mean absolute difference of values clamped to [0, 2]: robust
			// to the odd firefly, which would dominate an RMS.
			auto clamp2 = []( const double x ) { return std::max( 0.0, std::min( 2.0, x ) ); };
			auto l1 = [&]( const rise_blender_render_result& x, const rise_blender_render_result& y ) {
				double sum = 0.0;
				for( size_t i = 0; i < n; ++i ) {
					sum += std::fabs( clamp2( x.rgba[i] ) - clamp2( y.rgba[i] ) );
				}
				return sum / double( n );
			};
			const double noise = ( l1( bridge[0], bridge[1] ) + l1( bridge[0], bridge[2] ) + l1( bridge[1], bridge[2] ) +
				l1( exportedImage, exported2 ) ) / 4.0;
			double diff = 0.0;
			for( const rise_blender_render_result& b : bridge ) {
				diff += ( l1( b, exportedImage ) + l1( b, exported2 ) ) / 6.0;
			}
			double sumBridge = 0.0, sumExport = 0.0;
			for( size_t i = 0; i < n; ++i ) {
				sumBridge += bridge[0].rgba[i];
				sumExport += exportedImage.rgba[i];
			}
			std::cout << "   L1 within " << noise << ", across " << diff
				<< ", means " << sumBridge / double( n ) << " / " << sumExport / double( n ) << std::endl;
			Check( sumBridge > 0.0, std::string( label ) + ": the bridge image is not black" );
			Check( diff <= tolerance * noise + 1e-6, std::string( label ) + ": the exported scene renders the bridge's image (difference within the noise floor)" );
		}
		for( rise_blender_render_result& b : bridge ) {
			rise_blender_free_render_result( &b );
		}
		rise_blender_free_render_result( &exported2 );
		rise_blender_free_render_result( &exportedImage );
	}

	//! Rewrites the value of the first `param` line after the first
	//! `keyword` chunk header in `text` through `edit`; false if absent.
	bool MutateParam( std::string& text, const std::string& keyword, const std::string& param,
		const std::function<std::string( const std::string& )>& edit )
	{
		const size_t chunk = text.find( "\n" + keyword + "\n{\n" );
		if( chunk == std::string::npos ) {
			return false;
		}
		const size_t line = text.find( "\n\t" + param + "\t", chunk );
		const size_t close = text.find( "\n}", chunk );
		if( line == std::string::npos || line > close ) {
			return false;
		}
		const size_t start = line + 2 + param.size() + 1;
		const size_t end = text.find( '\n', start );
		const std::string before = text.substr( start, end - start ), after = edit( before );
		std::cout << "   mutated " << keyword << " " << param << ": " << before << " -> " << after << std::endl;
		text.replace( start, end - start, after );
		return true;
	}

	//! The image check's power (its red control): export `scene`, apply
	//! `mutate` to the scene text -- a deliberately WRONG export -- and return
	//! the cross / within ratio RunCase gates at 1.25.  A ratio below the
	//! gate would mean the check cannot see that kind of error.
	double MutatedExportRatio( const char* label, const rise_blender_scene& scene, const rise_blender_render_settings& settings,
		const std::function<bool( std::string& )>& mutate )
	{
		const std::filesystem::path dir = TestRoot() / ( std::string( "rise_export_test_" ) + label );
		std::error_code ec;
		std::filesystem::remove_all( dir, ec );
		std::filesystem::create_directories( dir, ec );
		const std::string path = ( dir / ( std::string( label ) + ".RISEscene" ) ).string();
		char err[4096] = { 0 };
		char warnings[65536] = { 0 };
		if( !rise_blender_export_scene( &scene, &settings, path.c_str(), warnings, sizeof( warnings ), err, sizeof( err ) ) ) {
			Check( false, std::string( label ) + ": export succeeded: " + err );
			return 0.0;
		}
		std::string text;
		{
			std::ifstream in( path.c_str() );
			std::stringstream s;
			s << in.rdbuf();
			text = s.str();
		}
		if( !mutate( text ) ) {
			Check( false, std::string( label ) + ": the mutation applies to the exported text" );
			return 0.0;
		}
		{
			std::ofstream out( path.c_str(), std::ios::trunc );
			out << text;
		}
		rise_blender_render_result bridge[3], exported[2];
		std::memset( bridge, 0, sizeof( bridge ) );
		std::memset( exported, 0, sizeof( exported ) );
		bool ok = true;
		for( rise_blender_render_result& b : bridge ) {
			ok = ok && rise_blender_render_scene( &scene, &settings, 0, 0, 0, &b, err, sizeof( err ) );
		}
		std::set<std::string> sets[8];
		for( rise_blender_render_result& e : exported ) {
			ok = ok && RenderExported( path, e, sets );
		}
		double ratio = 0.0;
		if( ok ) {
			const size_t n = size_t( exported[0].width ) * exported[0].height * 4;
			auto clamp2 = []( const double x ) { return std::max( 0.0, std::min( 2.0, x ) ); };
			auto l1 = [&]( const rise_blender_render_result& x, const rise_blender_render_result& y ) {
				double sum = 0.0;
				for( size_t i = 0; i < n; ++i ) sum += std::fabs( clamp2( x.rgba[i] ) - clamp2( y.rgba[i] ) );
				return sum / double( n );
			};
			const double within = ( l1( bridge[0], bridge[1] ) + l1( bridge[0], bridge[2] ) + l1( bridge[1], bridge[2] ) +
				l1( exported[0], exported[1] ) ) / 4.0;
			double across = 0.0;
			for( const rise_blender_render_result& b : bridge ) across += ( l1( b, exported[0] ) + l1( b, exported[1] ) ) / 6.0;
			ratio = within > 0.0 ? across / within : 0.0;
			std::cout << "   red control " << label << ": across / within = " << ratio << std::endl;
		}
		Check( ok, std::string( label ) + ": red-control renders succeeded" );
		for( rise_blender_render_result& b : bridge ) rise_blender_free_render_result( &b );
		for( rise_blender_render_result& e : exported ) rise_blender_free_render_result( &e );
		return ratio;
	}
}

int main()
{
	std::cout << "=== BlenderBridgeExportTest (ABI v28) ===" << std::endl;
	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );

	// The repo's own texture: RISE_MEDIA_PATH if set, else found by walking
	// up from the working directory (the runner starts tests at the repo
	// root; a manual run may start anywhere inside it).
	std::string texture;
	{
		std::vector<std::filesystem::path> roots;
		if( const char* media = std::getenv( "RISE_MEDIA_PATH" ) ) {
			roots.push_back( media );
		}
		std::error_code ec;
		for( std::filesystem::path dir = std::filesystem::current_path( ec ); !dir.empty(); dir = dir.parent_path() ) {
			roots.push_back( dir );
			if( dir == dir.root_path() ) break;
		}
		for( const std::filesystem::path& root : roots ) {
			const std::filesystem::path candidate = root / "textures" / "cel.png";
			if( std::filesystem::exists( candidate, ec ) ) {
				texture = std::filesystem::absolute( candidate, ec ).lexically_normal().string();
				break;
			}
		}
	}
	if( texture.empty() ) {
		std::cout << "  FAIL: cannot find textures/cel.png (run from inside the repo or set RISE_MEDIA_PATH)" << std::endl;
		return 1;
	}

	char err[1024] = { 0 };
	Check( rise_blender_export_scene( 0, 0, 0, 0, 0, err, sizeof( err ) ) == 0, "export rejects null input" );

	// ------------------------------------------------------------------
	// Case 1: materials, painters, modifiers, lights, pinhole + PT pel
	// ------------------------------------------------------------------
	{
		rise_blender_camera cam;
		std::memset( &cam, 0, sizeof( cam ) );
		cam.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
		cam.location[1] = -6.0f;
		cam.forward[1] = 1.0f;
		cam.up[2] = 1.0f;
		cam.fov_y_radians = 0.7f;
		cam.width = 40; cam.height = 30; cam.pixel_aspect = 1.0f;
		cam.clip_start = 0.1f;

		std::vector<rise_blender_painter> painters;
		{
			rise_blender_painter p = Painter( "red", RISE_BLENDER_PAINTER_UNIFORM );
			p.color[0] = 0.8f; p.color[1] = 0.2f; p.color[2] = 0.1f; p.color_space = RISE_BLENDER_COLOR_SRGB;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "grey", RISE_BLENDER_PAINTER_UNIFORM );
			p.color[0] = p.color[1] = p.color[2] = 0.5f;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "glow", RISE_BLENDER_PAINTER_UNIFORM );
			p.color[0] = 2.0f; p.color[1] = 1.5f; p.color[2] = 0.5f;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "cel tex", RISE_BLENDER_PAINTER_TEXTURE_PNG );	// a space: sanitised
			p.path = texture.c_str();
			p.color_space = RISE_BLENDER_COLOR_SRGB;
			p.wrap_mode = 1;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "cel_lin", RISE_BLENDER_PAINTER_TEXTURE_PNG );
			p.path = texture.c_str();
			p.color_space = RISE_BLENDER_COLOR_LINEAR;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "cel_uv", RISE_BLENDER_PAINTER_UV_TRANSFORM );
			p.painter_a_name = "cel tex";
			p.uv_offset_u = 0.25f; p.uv_offset_v = -0.1f; p.uv_rotation = 0.3f; p.uv_scale_u = 2.0f; p.uv_scale_v = 1.5f;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "stripes", RISE_BLENDER_PAINTER_EXPRESSION );
			// Runs of spaces / a tab / a trailing space: insignificant to the
			// expression, so the export collapses them instead of refusing.
			p.expression = "def k  6.0\nvec3(0.5 +\t0.5 * sin(k * u), 0.3, 0.6) ";
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "mixed", RISE_BLENDER_PAINTER_BLEND );
			p.painter_a_name = "red"; p.painter_b_name = "grey"; p.mask_painter_name = "stripes";
			painters.push_back( p );
		}

		std::vector<rise_blender_modifier> modifiers;
		{
			rise_blender_modifier m; std::memset( &m, 0, sizeof( m ) );
			m.name = "bumpy"; m.kind = RISE_BLENDER_MODIFIER_BUMP; m.source_painter_name = "cel_lin";
			m.scale = 0.5f; m.window = 0.005f; m.normalize = 1;
			modifiers.push_back( m );
		}
		{
			rise_blender_modifier m; std::memset( &m, 0, sizeof( m ) );
			m.name = "relief"; m.kind = RISE_BLENDER_MODIFIER_RELIEF; m.source_painter_name = "stripes";
			m.scale = 0.02f; m.window = 0.0f;
			modifiers.push_back( m );
		}

		std::vector<rise_blender_material> materials;
		{
			rise_blender_material m = Material( "matte", RISE_BLENDER_MATERIAL_LAMBERT );
			m.diffuse_painter_name = "mixed";
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "paint", RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS );
			m.base_color_painter_name = "cel_uv"; m.metallic_painter_name = "0.1"; m.roughness_painter_name = "cel_lin";
			m.coat_weight = 0.8; m.coat_roughness = 0.2; m.coat_roughness_texture_painter_name = "cel_lin"; m.coat_ior = 1.5;
			m.sheen_color_painter_name = "grey"; m.sheen_roughness = 0.4;
			m.emission_painter_name = "glow"; m.emissive_scale = 0.2;
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "glass", RISE_BLENDER_MATERIAL_DIELECTRIC );
			m.tau_painter_name = "cel tex"; m.ior_painter_name = "1.5"; m.scatter_painter_name = "1000000";
			m.dispersion_abbe = 30.0; m.thin_film_thickness = 250.0; m.thin_film_ior = 1.38;
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "frosted", RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC );
			m.ior_painter_name = "1.45"; m.alpha_x_painter_name = "cel_lin"; m.alpha_y_painter_name = "0.2";
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "eon", RISE_BLENDER_MATERIAL_OREN_NAYAR_EON );
			m.diffuse_painter_name = "red"; m.roughness_painter_name = "cel_lin";
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "film metal", RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS );
			m.base_color_painter_name = "red"; m.metallic_painter_name = "1.0"; m.roughness_painter_name = "0.3";
			m.thin_film_thickness = 400.0; m.thin_film_ior = 1.4; m.thin_film_conductor = 1;
			m.thin_film_metal_f0[0] = 0.9; m.thin_film_metal_f0[1] = 0.6; m.thin_film_metal_f0[2] = 0.3;
			m.thin_film_metal_tint[0] = m.thin_film_metal_tint[1] = m.thin_film_metal_tint[2] = 1.0;
			m.alpha = 0.5; m.alpha_texture_painter_name = "cel tex"; m.alpha_mode = RISE_BLENDER_ALPHA_CLIP; m.alpha_threshold = 0.5;
			materials.push_back( m );
		}
		rise_blender_mix_child children[2];
		std::memset( children, 0, sizeof( children ) );
		children[0].material_name = "matte"; children[0].weight_painter_name = "stripes";
		children[1].material_name = "eon"; children[1].weight_painter_name = "0.5"; children[1].modifier_name = "relief";
		{
			rise_blender_material m = Material( "blend", RISE_BLENDER_MATERIAL_MIX );
			m.mix_children = children; m.num_mix_children = 2;
			materials.push_back( m );
		}

		rise_blender_mesh quad = Quad( "quad" );
		std::vector<rise_blender_object> objects;
		const char* mats[] = { "matte", "paint", "glass", "frosted", "eon", "film metal", "blend" };
		for( int i = 0; i < 7; ++i ) {
			static char names[7][16];
			std::snprintf( names[i], sizeof( names[i] ), "obj%d", i );
			const float x = -2.4f + 0.8f * float( i );
			rise_blender_object o = Object( names[i], "quad", mats[i], x, ( i % 2 ) ? 0.5f : -0.5f, 0.2f * float( i ) );
			if( i == 0 ) o.modifier_name = "bumpy";
			objects.push_back( o );
		}

		rise_blender_light lights[3];
		std::memset( lights, 0, sizeof( lights ) );
		lights[0].name = "key"; lights[0].type = RISE_BLENDER_LIGHT_POINT; lights[0].intensity = 60.0f;
		lights[0].color[0] = lights[0].color[1] = lights[0].color[2] = 1.0f;
		lights[0].position[0] = 1.0f; lights[0].position[1] = -4.0f; lights[0].position[2] = 2.0f;
		lights[1].name = "spot"; lights[1].type = RISE_BLENDER_LIGHT_SPOT; lights[1].intensity = 40.0f;
		lights[1].color[0] = 1.0f; lights[1].color[1] = 0.8f; lights[1].color[2] = 0.6f;
		lights[1].position[1] = -3.0f; lights[1].direction[1] = 1.0f; lights[1].spot_size = 0.9f; lights[1].spot_blend = 0.3f;
		lights[2].name = "sun"; lights[2].type = RISE_BLENDER_LIGHT_SUN; lights[2].intensity = 2.0f;
		lights[2].color[0] = lights[2].color[1] = lights[2].color[2] = 1.0f;
		lights[2].direction[0] = 0.3f; lights[2].direction[1] = 0.6f; lights[2].direction[2] = -0.7f;

		rise_blender_scene scene;
		std::memset( &scene, 0, sizeof( scene ) );
		scene.camera = &cam;
		scene.painters = painters.data(); scene.num_painters = uint32_t( painters.size() );
		scene.modifiers = modifiers.data(); scene.num_modifiers = uint32_t( modifiers.size() );
		scene.materials = materials.data(); scene.num_materials = uint32_t( materials.size() );
		scene.meshes = &quad; scene.num_meshes = 1;
		scene.objects = objects.data(); scene.num_objects = uint32_t( objects.size() );
		scene.lights = lights; scene.num_lights = 3;
		scene.world_radiance_painter_name = "grey";
		scene.world_radiance_scale = 0.3f;
		scene.world_radiance_orientation[2] = 0.5f;
		scene.world_radiance_is_background = 1;

		rise_blender_render_settings pt = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
		RunCase( "pt_materials", scene, pt, { "is exported as" }, 1.25 );
		{
			// Object Info reaches the file (nothing in this scene samples it,
			// so the image comparison cannot see it).
			std::ifstream in( ( TestRoot() / "rise_export_test_pt_materials" / "pt_materials.RISEscene" ).string().c_str() );
			std::stringstream text;
			text << in.rdbuf();
			const std::string t = text.str();
			Check( t.find( "\tobject_color\t0.25 0.5 0.75 1\n" ) != std::string::npos, "pt_materials: object_color is exported" );
			Check( t.find( "\tobject_index\t3\n" ) != std::string::npos, "pt_materials: object_index is exported" );
			Check( t.find( "\tobject_random\t0.125\n" ) != std::string::npos, "pt_materials: object_random is exported" );
			Check( t.find( "\tparticle_random\t0.5\n" ) != std::string::npos, "pt_materials: particle_random is exported" );
			// The camera's clip_start is an amend (no geometry sits inside
			// it here, so the image cannot show it).
			Check( t.find( "\tnear_clip\t0.10000000149011612\n" ) != std::string::npos, "pt_materials: the camera's near_clip is exported" );
			// The image goes to rendered/<stem>.png beside the scene.
			const std::filesystem::path ptDir = TestRoot() / "rise_export_test_pt_materials";
			Check( t.find( "\nfile_rasterizeroutput\n{\n\tpattern\t" + ( ptDir / "rendered" / "pt_materials" ).string() + "\n\ttype\tPNG\n\tbpp\t8\n\tcolor_space\tsRGB\n}" ) != std::string::npos,
				"pt_materials: the output is a PNG at rendered/<stem>" );
			std::error_code ec;
			Check( std::filesystem::is_directory( ptDir / "rendered", ec ), "pt_materials: the rendered/ folder is created" );
			// ...and a standalone render of the export writes its image
			// there -- with RISE_MEDIA_PATH and global.options' media-folder
			// output active (the absolute pattern must not be prefixed).
			{
				RISE::IJobPriv* job = 0;
				const bool loaded = RISE::RISE_CreateJobPriv( &job ) && job &&
					job->LoadAsciiSceneAuto( ( ptDir / "pt_materials.RISEscene" ).string().c_str() );
				Check( loaded && job->Rasterize(), "pt_materials: the export renders standalone, with its own outputs" );
				RISE::safe_release( job );
				Check( std::filesystem::exists( ptDir / "rendered" / "pt_materials.png", ec ),
					"pt_materials: the standalone render wrote rendered/pt_materials.png beside the scene" );
			}
		}

		// The rasterizer kinds the other cases do not use.
		{
			rise_blender_render_settings pixel = Settings( RISE_BLENDER_RASTERIZER_PIXELPEL );
			pixel.use_path_tracing = 0;	// kind 0 with use_path_tracing means "PT pel"
			RunCase( "pixelpel", scene, pixel, { "is exported as" }, 1.25 );
		}
		RunCase( "bdpt_spectral", scene, Settings( RISE_BLENDER_RASTERIZER_BDPT_SPECTRAL ), { "is exported as" }, 1.25 );
		RunCase( "vcm_spectral", scene, Settings( RISE_BLENDER_RASTERIZER_VCM_SPECTRAL ), { "is exported as" }, 1.25 );
		RunCase( "auto_spectral", scene, Settings( RISE_BLENDER_RASTERIZER_AUTO_SPECTRAL ), { "is exported as" }, 1.25 );
		{
			// MLT refuses a mix material, so its scene leaves obj6 out.  Its
			// chunk has no stability block: the render's clamps are reported.
			rise_blender_scene no_mix = scene;
			no_mix.num_objects = 6;
			const std::vector<std::string> mltWarnings = { "is exported as",
				"has no `direct_clamp`", "has no `indirect_clamp`", "has no `rr_threshold`",
				"has no `max_volume_bounce`" };	// MLT's own default cap is 64, the render's was unlimited
			RunCase( "mlt_pel", no_mix, Settings( RISE_BLENDER_RASTERIZER_MLT_PEL ), mltWarnings, 1.25 );
			RunCase( "mlt_spectral", no_mix, Settings( RISE_BLENDER_RASTERIZER_MLT_SPECTRAL ), mltWarnings, 1.25 );
		}

		// One object at a time (every definition still present), so a
		// divergence names the construct that causes it.
		for( size_t i = 0; i < objects.size(); ++i ) {
			rise_blender_scene single = scene;
			single.objects = &objects[i];
			single.num_objects = 1;
			const std::string label = std::string( "pt_only_" ) + objects[i].name;
			RunCase( label.c_str(), single, pt, { "is exported as" }, 1.25 );
		}

		// Red controls: the image check must REJECT a wrong export.  Each
		// mutates one value in the exported text of a one-object scene and
		// requires the cross / within ratio well past RunCase's 1.25 gate
		// (measured 2026-11-29: negated UV rotation 6.6-7.2, sun +25% 10.3-10.4; they vary run to run).
		{
			rise_blender_scene single = scene;
			single.objects = &objects[1];	// obj1: the PBR `paint`, base colour through the UV transform
			single.num_objects = 1;
			auto negate = []( const std::string& v ) { return v.size() && v[0] == '-' ? v.substr( 1 ) : "-" + v; };
			auto scale = []( const double k ) {
				return [k]( const std::string& v ) { char b[64]; std::snprintf( b, sizeof( b ), "%.17g", std::atof( v.c_str() ) * k ); return std::string( b ); };
			};
			const double rotation = MutatedExportRatio( "red_uv_rotation", single, pt, [&]( std::string& t ) {
				return MutateParam( t, "uv_transform_painter", "rotation", negate ); } );
			Check( rotation > 2.0, "red control: a negated UV rotation fails the image check (ratio " + std::to_string( rotation ) + ")" );
			// The sun is this scene's dominant light.  (The key point light
			// contributes so little that a 25% change sits inside the noise
			// (a dim 60 W at five units next to the sun; the `limit_key_power`
			// line below prints its ratio every run, measured ~0.95-1.05): the check
			// sees an error only in proportion to its effect on the image.)
			const double sun = MutatedExportRatio( "red_sun_power", single, pt, [&]( std::string& t ) {
				return MutateParam( t, "directional_light", "power", scale( 1.25 ) ); } );
			Check( sun > 2.0, "red control: a 25% brighter sun fails the image check (ratio " + std::to_string( sun ) + ")" );
			// The limit, measured on every run (printed, not gated: it is a
			// property of this scene, not a contract): the dim key light
			// 25% brighter -- an error the check is NOT expected to see.
			MutatedExportRatio( "limit_key_power", single, pt, [&]( std::string& t ) {
				return MutateParam( t, "omni_light", "power", scale( 1.25 ) ); } );
		}

		// The same scene through BDPT with a depth-of-field camera.
		rise_blender_camera dof = cam;
		dof.use_dof = 1;
		dof.fstop = 4.0f;
		dof.focus_distance = 6.0f;
		dof.focal_length_mm = 50.0f;
		dof.sensor_width_mm = 36.0f;
		dof.sensor_height_mm = 24.0f;
		dof.aperture_blades = 6;
		dof.aperture_rotation_radians = 0.2f;
		dof.aperture_ratio = 1.0f;
		dof.scene_unit_meters = 1.0f;
		rise_blender_scene dof_scene = scene;
		dof_scene.camera = &dof;
		RunCase( "bdpt_dof", dof_scene, Settings( RISE_BLENDER_RASTERIZER_BDPT_PEL ), { "is exported as" }, 1.25 );

		// A centimetre scene: the thin lens's physical units go through
		// `scene_options scene_unit` (the camera chunk has no unit param).
		rise_blender_camera dof_cm = dof;
		dof_cm.scene_unit_meters = 0.01f;
		dof_scene.camera = &dof_cm;
		RunCase( "thinlens_cm", dof_scene, Settings( RISE_BLENDER_RASTERIZER_PT_PEL ), { "is exported as" }, 1.25 );
		{
			std::ifstream in( ( TestRoot() / "rise_export_test_thinlens_cm" / "thinlens_cm.RISEscene" ).string().c_str() );
			std::stringstream text;
			text << in.rdbuf();
			const std::string t = text.str();
			const size_t options = t.find( "\nscene_options\n{\n\tscene_unit\t0.0099999997764825821\n" );
			Check( options != std::string::npos && options < t.find( "\nthinlens_camera\n" ),
				"thinlens_cm: scene_options scene_unit 0.01 is exported, before the camera" );
		}
	}

	// ------------------------------------------------------------------
	// Case 2: the other material models, modifier composition, a global
	// medium, an orthographic camera and VCM; then a fisheye camera with
	// the spectral PT and Auto rasterizers.
	// ------------------------------------------------------------------
	{
		rise_blender_camera cam;
		std::memset( &cam, 0, sizeof( cam ) );
		cam.projection_type = RISE_BLENDER_CAMERA_ORTHOGRAPHIC;
		cam.location[1] = -6.0f;
		cam.forward[1] = 1.0f;
		cam.up[2] = 1.0f;
		cam.ortho_scale = 6.0f;
		cam.width = 40; cam.height = 30; cam.pixel_aspect = 1.0f;

		std::vector<rise_blender_painter> painters;
		{
			rise_blender_painter p = Painter( "white", RISE_BLENDER_PAINTER_UNIFORM );
			p.color[0] = p.color[1] = p.color[2] = 0.9f;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "blue", RISE_BLENDER_PAINTER_UNIFORM );
			p.color[0] = 0.1f; p.color[1] = 0.2f; p.color[2] = 0.8f;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "lamp", RISE_BLENDER_PAINTER_UNIFORM );
			p.color[0] = 3.0f; p.color[1] = 3.0f; p.color[2] = 2.0f;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "nrm", RISE_BLENDER_PAINTER_TEXTURE_PNG );
			p.path = texture.c_str();
			p.color_space = RISE_BLENDER_COLOR_LINEAR;
			p.filter_type = 0;
			painters.push_back( p );
		}
		{
			rise_blender_painter p = Painter( "ripple", RISE_BLENDER_PAINTER_EXPRESSION );
			p.expression = "vec3(0.5 + 0.5 * sin(9.0 * v), 0.5, 0.5)";
			painters.push_back( p );
		}

		std::vector<rise_blender_modifier> modifiers;
		{
			rise_blender_modifier m; std::memset( &m, 0, sizeof( m ) );
			m.name = "nmap"; m.kind = RISE_BLENDER_MODIFIER_NORMAL_MAP; m.source_painter_name = "nrm"; m.scale = 0.7f;
			modifiers.push_back( m );
		}
		{
			rise_blender_modifier m; std::memset( &m, 0, sizeof( m ) );
			m.name = "waves"; m.kind = RISE_BLENDER_MODIFIER_RELIEF; m.source_painter_name = "ripple"; m.scale = 0.03f;
			modifiers.push_back( m );
		}
		static const char* const kStack[] = { "nmap", "waves" };
		{
			rise_blender_modifier m; std::memset( &m, 0, sizeof( m ) );
			m.name = "stacked"; m.kind = RISE_BLENDER_MODIFIER_STACK; m.stack_member_names = kStack; m.num_stack_members = 2;
			modifiers.push_back( m );
		}
		{
			rise_blender_modifier m; std::memset( &m, 0, sizeof( m ) );
			m.name = "blended"; m.kind = RISE_BLENDER_MODIFIER_BLEND; m.blend_a_name = "nmap"; m.blend_b_name = "waves";
			m.blend_weight_painter_name = "ripple";
			modifiers.push_back( m );
		}

		std::vector<rise_blender_material> materials;
		{
			rise_blender_material m = Material( "metal", RISE_BLENDER_MATERIAL_GGX );
			m.diffuse_painter_name = "blue"; m.specular_painter_name = "white";
			m.alpha_x_painter_name = "0.2"; m.alpha_y_painter_name = "0.1";
			m.ior_painter_name = "2.5"; m.extinction_painter_name = "3.0";
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "skin", RISE_BLENDER_MATERIAL_RANDOMWALK_SSS );
			m.subsurface_absorption = "0.5 1.0 2.0"; m.subsurface_scattering = "10 8 6";
			m.subsurface_ior = 1.4; m.subsurface_g = 0.1; m.subsurface_roughness = 0.3;
			m.emission_painter_name = "lamp"; m.emissive_scale = 0.1;
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "leaf", RISE_BLENDER_MATERIAL_DIFFUSE_TRANSMISSION );
			m.diffuse_painter_name = "white"; m.tau_painter_name = "blue";
			materials.push_back( m );
		}
		{
			rise_blender_material m = Material( "panel", RISE_BLENDER_MATERIAL_LAMBERT );
			m.diffuse_painter_name = "white"; m.emission_painter_name = "lamp";
			materials.push_back( m );
		}

		rise_blender_mesh meshes[2] = { Quad( "quad" ), Quad( "quad" ) };
		static const CubeData cubeData;
		meshes[1] = Cube( "cube", cubeData );
		rise_blender_mesh& quad = meshes[0];
		std::vector<rise_blender_object> objects;
		objects.push_back( Object( "o_metal", "quad", "metal", -1.8f, 0.0f, 0.3f ) );
		objects.back().modifier_name = "stacked";
		objects.push_back( Object( "o_skin", "cube", "skin", -0.6f, 0.4f, -0.2f ) );
		objects.push_back( Object( "o_leaf", "quad", "leaf", 0.6f, -0.4f, 0.5f ) );
		objects.back().modifier_name = "blended";
		objects.push_back( Object( "o_panel", "quad", "panel", 1.8f, 0.0f, 0.0f ) );

		rise_blender_light light;
		std::memset( &light, 0, sizeof( light ) );
		light.name = "key"; light.type = RISE_BLENDER_LIGHT_POINT; light.intensity = 50.0f;
		light.color[0] = light.color[1] = light.color[2] = 1.0f;
		light.position[1] = -4.0f; light.position[2] = 2.0f;

		rise_blender_medium fog;
		std::memset( &fog, 0, sizeof( fog ) );
		fog.name = "fog"; fog.kind = RISE_BLENDER_MEDIUM_HOMOGENEOUS;
		fog.sigma_a[0] = fog.sigma_a[1] = fog.sigma_a[2] = 0.01f;
		fog.sigma_s[0] = fog.sigma_s[1] = fog.sigma_s[2] = 0.02f;
		fog.phase_type = RISE_BLENDER_PHASE_HG; fog.phase_g = 0.3f;

		rise_blender_scene scene;
		std::memset( &scene, 0, sizeof( scene ) );
		scene.camera = &cam;
		scene.painters = painters.data(); scene.num_painters = uint32_t( painters.size() );
		scene.modifiers = modifiers.data(); scene.num_modifiers = uint32_t( modifiers.size() );
		scene.materials = materials.data(); scene.num_materials = uint32_t( materials.size() );
		scene.meshes = meshes; scene.num_meshes = 2;
		scene.objects = objects.data(); scene.num_objects = uint32_t( objects.size() );
		scene.lights = &light; scene.num_lights = 1;
		scene.mediums = &fog; scene.num_mediums = 1;
		scene.global_medium_name = "fog";

		RunCase( "vcm_ortho_media", scene, Settings( RISE_BLENDER_RASTERIZER_VCM_PEL ), {}, 1.25 );

		rise_blender_camera fish = cam;
		fish.projection_type = RISE_BLENDER_CAMERA_FISHEYE;
		fish.fov_y_radians = 2.6f;
		rise_blender_scene fish_scene = scene;
		fish_scene.camera = &fish;
		fish_scene.mediums = 0; fish_scene.num_mediums = 0; fish_scene.global_medium_name = 0;
		if( std::getenv( "RISE_EXPORT_TEST_ISOLATE" ) ) {
			rise_blender_scene ortho_nomedia = scene;
			ortho_nomedia.mediums = 0; ortho_nomedia.num_mediums = 0; ortho_nomedia.global_medium_name = 0;
			RunCase( "iso_ortho_pt", ortho_nomedia, Settings( RISE_BLENDER_RASTERIZER_PT_PEL ), {}, 1.25 );
			RunCase( "iso_fish_vcm", fish_scene, Settings( RISE_BLENDER_RASTERIZER_VCM_PEL ), {}, 1.25 );
			RunCase( "iso_fish_pt", fish_scene, Settings( RISE_BLENDER_RASTERIZER_PT_PEL ), {}, 1.25 );
		}
		RunCase( "spectral_fisheye", fish_scene, Settings( RISE_BLENDER_RASTERIZER_PT_SPECTRAL ), {}, 1.25 );
		RunCase( "auto_fisheye", fish_scene, Settings( RISE_BLENDER_RASTERIZER_AUTO_PEL ), {}, 1.25 );

		// ---- what the scene language cannot carry is reported ----------
		static const float attr[24] = { 1, 0, 0, 1,  1, 0, 0, 1,  1, 0, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1 };
		rise_blender_mesh_attribute named;
		std::memset( &named, 0, sizeof( named ) );
		named.name = "Col"; named.rgba = attr; named.num_corners = 6;
		rise_blender_mesh attributed[2] = { quad, meshes[1] };
		attributed[0].named_attributes = &named; attributed[0].num_named_attributes = 1;
		rise_blender_medium glow = fog;
		glow.emission[0] = 0.2f;
		rise_blender_scene lossy = scene;
		lossy.meshes = attributed;
		lossy.mediums = &glow;
		// One object hidden from rays (the scene language cannot hide one).
		std::vector<rise_blender_object> lossy_objects( scene.objects, scene.objects + scene.num_objects );
		lossy_objects.back().visible = 0;
		lossy.objects = lossy_objects.data();
		rise_blender_render_settings transparent = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
		transparent.use_region = 1;
		transparent.region_left = 2; transparent.region_top = 2;
		transparent.region_right = 20; transparent.region_bottom = 20;
		transparent.film_transparent = 1;
		transparent.sms_enabled = 1;
		transparent.sms_max_photon_seeds = 3;
		{
			const std::filesystem::path dir = TestRoot() / "rise_export_test_lossy";
			std::error_code ec;
			std::filesystem::remove_all( dir, ec );
			std::filesystem::create_directories( dir, ec );
			char warnings[65536] = { 0 };
			const std::string path = ( dir / "lossy.RISEscene" ).string();
			Check( rise_blender_export_scene( &lossy, &transparent, path.c_str(), warnings, sizeof( warnings ), err, sizeof( err ) ) != 0,
				std::string( "lossy: export succeeded: " ) + err );
			const std::string w( warnings );
			Check( w.find( "named per-corner attributes" ) != std::string::npos, "lossy: named attributes are reported" );
			Check( w.find( "has no emission" ) != std::string::npos, "lossy: emissive homogeneous medium is reported" );
			Check( w.find( "Transparent film" ) != std::string::npos, "lossy: transparent film is reported" );
			Check( w.find( "photon-seed" ) != std::string::npos, "lossy: non-default SMS photon seeds are reported" );
			Check( w.find( "Render region" ) != std::string::npos, "lossy: a render region is reported" );
			Check( w.find( std::string( "Object '" ) + lossy_objects.back().name + "' is hidden from rays" ) != std::string::npos,
				"lossy: a mesh object hidden from rays is reported" );
			// A warnings buffer too small for the list ends with the note
			// (the full list is in the RISE log).
			{
				char small[160] = { 0 };
				const std::string spath = ( dir / "lossy_small.RISEscene" ).string();
				Check( rise_blender_export_scene( &lossy, &transparent, spath.c_str(), small, sizeof( small ), err, sizeof( err ) ) != 0,
					std::string( "lossy: export with a small warnings buffer succeeded: " ) + err );
				Check( std::strstr( small, "further warnings omitted" ) != 0, std::string( "lossy: a truncated warning list says so: " ) + small );
			}
			RISE::IJobPriv* job = 0;
			Check( RISE::RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneAuto( path.c_str() ), "lossy: the export still loads" );
			RISE::safe_release( job );
		}

		// ---- two media with one name: refused by the render and the export
		{
			rise_blender_medium twins[2] = { fog, fog };
			rise_blender_scene dup = scene;
			dup.mediums = twins; dup.num_mediums = 2;
			const rise_blender_render_settings dpt = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
			char dw[1024] = { 0 };
			const std::string dpath = ( TestRoot() / "rise_export_test_dup_medium.RISEscene" ).string();
			Check( rise_blender_export_scene( &dup, &dpt, dpath.c_str(), dw, sizeof( dw ), err, sizeof( err ) ) == 0 &&
				std::strstr( err, "share the name" ) != 0, std::string( "two media named alike are refused by the export: " ) + err );
			rise_blender_render_result dr;
			std::memset( &dr, 0, sizeof( dr ) );
			char derr[1024] = { 0 };
			Check( rise_blender_render_scene( &dup, &dpt, 0, 0, 0, &dr, derr, sizeof( derr ) ) == 0 && std::strstr( derr, "share the name" ) != 0,
				std::string( "...and by a render: " ) + derr );
			rise_blender_free_render_result( &dr );
		}

		// ---- a volume's boundary box (the one an imported VDB medium lives
		// in -- this build has no OpenVDB, so the helper is driven with a
		// homogeneous medium) is a null_boundary_material that casts no
		// shadow: the camera sees the background through a thin fog.  With
		// no material (or the NullMaterial) the box rendered opaque black.
		{
			const std::filesystem::path vdir = TestRoot() / "rise_export_test_volume_box";
			std::error_code vec;
			std::filesystem::create_directories( vdir, vec );
			const std::string vpath = ( vdir / "volume_box.RISEscene" ).string();
			{
				std::ofstream f( vpath.c_str() );
				f << "RISE ASCII SCENE 7\n"
					"standard_shader\n{\n\tname\tglobal\n\tshaderop\tDefaultPathTracing\n}\n"
					"uniformcolor_painter\n{\n\tname\tenv\n\tcolor\t1 1 1\n}\n"
					"pathtracing_pel_rasterizer\n{\n\tsamples\t4\n\tradiance_map\tenv\n\tradiance_background\tTRUE\n}\n"
					"film\n{\n\twidth\t16\n\theight\t16\n}\n"
					"pinhole_camera\n{\n\tlocation\t0 0 5\n\tlookat\t0 0 0\n\tup\t0 1 0\n\tfov\t20\n}\n"
					"homogeneous_medium\n{\n\tname\tthin_fog\n\tabsorption\t0.05 0.05 0.05\n\tscattering\t0 0 0\n}\n";
			}
			RISE::IJobPriv* vjob = 0;
			const bool vloaded = RISE::RISE_CreateJobPriv( &vjob ) && vjob && vjob->LoadAsciiSceneAuto( vpath.c_str() );
			Check( vloaded, "volume box: the base scene loads" );
			const RISE::IMedium* vmedium = vloaded ? vjob->GetMedium( "thin_fog" ) : 0;
			rise_blender_medium vm;
			std::memset( &vm, 0, sizeof( vm ) );
			vm.name = "thin_fog";
			for( int i = 0; i < 3; ++i ) { vm.bbox_min[i] = -0.5f; vm.bbox_max[i] = 0.5f; }
			char verr[1024] = { 0 };
			const bool vadded = vmedium && add_volume_boundary_object( *vjob, vm, *vmedium, verr, sizeof( verr ) );
			Check( vadded, std::string( "volume box: the boundary object is added: " ) + verr );
			const RISE::IObjectPriv* vbox = vadded ? vjob->GetObjects()->GetItem( "thin_fog::boundary_obj" ) : 0;
			Check( vbox && RISE::Implementation::IsExactNullBoundaryMaterial( vbox->GetMaterial() ),
				"volume box: its material is a null_boundary_material" );
			Check( vbox && !vbox->DoesCastShadows(), "volume box: it casts no opaque shadow (the shadow walk attenuates)" );
			if( vadded ) {
				vjob->RemoveRasterizerOutputs();
				MemoryRasterizerOutput vout( 0, 0 );
				rise_blender_render_result vres;
				std::memset( &vres, 0, sizeof( vres ) );
				const bool vrendered = vjob->AddCallbackRasterizerOutput( &vout ) && vjob->Rasterize() && vout.CopyToResult( vres );
				Check( vrendered && vres.rgba, "volume box: the scene renders" );
				if( vrendered && vres.rgba ) {
					const size_t centre = ( size_t( vres.height / 2 ) * vres.width + vres.width / 2 ) * 4;
					const float corner = vres.rgba[0];
					Check( corner > 0.1f && vres.rgba[centre] > 0.75f * corner,
						"volume box: the background shows through the thin fog (centre " + std::to_string( vres.rgba[centre] ) +
						", corner " + std::to_string( corner ) + ")" );
				}
				rise_blender_free_render_result( &vres );
			}
			RISE::safe_release( vjob );
		}

		// ---- `material "none"` is NO material in the render, exactly as the
		// exported `material none` reloads (the job's registered NullMaterial
		// would seed IOR stacks differently -- MaterialMayRefract /
		// MaterialMayBeTrackable read a missing material as pass-through).
		{
			rise_blender_object bare = Object( "o_bare", "cube", "none", 0.0f, 0.0f, 0.0f );
			rise_blender_scene nm = scene;
			nm.objects = &bare; nm.num_objects = 1;
			nm.global_medium_name = 0;
			const rise_blender_render_settings npt = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
			RISE::IJobPriv* bjob = 0;
			VolumeCacheGuard guard;
			std::vector<std::string> bw;
			char berr[1024] = { 0 };
			const bool built = RISE::RISE_CreateJobPriv( &bjob ) && bjob &&
				build_render_job( *bjob, nm, npt, 0, guard, bw, berr, sizeof( berr ) );
			Check( built, std::string( "material none: the bridge builds the job: " ) + berr );
			const RISE::IObjectPriv* bo = built ? bjob->GetObjects()->GetItem( "o_bare" ) : 0;
			Check( bo && bo->GetMaterial() == 0, "material none: the bridge object has no material (not the NullMaterial)" );
			RISE::safe_release( bjob );
			char nw[1024] = { 0 };
			const std::string npath = ( TestRoot() / "rise_export_test_material_none.RISEscene" ).string();
			Check( rise_blender_export_scene( &nm, &npt, npath.c_str(), nw, sizeof( nw ), err, sizeof( err ) ) != 0,
				std::string( "material none: the export succeeds: " ) + err );
			Check( std::strstr( nw, "null material" ) == 0, std::string( "material none: exported exactly, no warning: " ) + nw );
			RISE::IJobPriv* ljob = 0;
			const bool loaded = RISE::RISE_CreateJobPriv( &ljob ) && ljob && ljob->LoadAsciiSceneAuto( npath.c_str() );
			Check( loaded, "material none: the export loads" );
			const RISE::IObjectPriv* lo = loaded ? ljob->GetObjects()->GetItem( "o_bare" ) : 0;
			Check( lo && lo->GetMaterial() == 0, "material none: the reloaded object has no material either" );
			RISE::safe_release( ljob );
		}

		// ---- an interior medium amends its object (moved after the medium)
		{
			rise_blender_object inside = Object( "o_glassbox", "cube", "metal", 0.0f, 0.0f, 0.4f );
			inside.interior_medium_name = "fog";
			rise_blender_scene boxed = scene;
			boxed.objects = &inside; boxed.num_objects = 1;
			boxed.global_medium_name = 0;
			RunCase( "interior_medium", boxed, Settings( RISE_BLENDER_RASTERIZER_PT_PEL ), {}, 1.25 );

			// A mix material cannot host an interior medium (the containment
			// rule a render and a scene load both apply): refused with the
			// reason, by the export and by a render alike.
			rise_blender_mix_child kids[1];
			std::memset( kids, 0, sizeof( kids ) );
			kids[0].material_name = "metal"; kids[0].weight_painter_name = "1.0";
			std::vector<rise_blender_material> with_mix = materials;
			rise_blender_material mix = Material( "mixed_mat", RISE_BLENDER_MATERIAL_MIX );
			mix.mix_children = kids; mix.num_mix_children = 1;
			with_mix.push_back( mix );
			rise_blender_object mixed = inside;
			mixed.material_name = "mixed_mat";
			rise_blender_scene mixed_scene = boxed;
			mixed_scene.materials = with_mix.data(); mixed_scene.num_materials = uint32_t( with_mix.size() );
			mixed_scene.objects = &mixed;
			const std::string path = ( TestRoot() / "rise_export_test_mix_medium.RISEscene" ).string();
			char warnings[1024] = { 0 };
			const rise_blender_render_settings pt = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
			Check( rise_blender_export_scene( &mixed_scene, &pt, path.c_str(), warnings, sizeof( warnings ), err, sizeof( err ) ) == 0 &&
				std::strstr( err, "cannot host an interior medium" ) != 0,
				std::string( "mix material + interior medium is refused with a reason: " ) + err );
			{
				rise_blender_render_result mixed_render;
				std::memset( &mixed_render, 0, sizeof( mixed_render ) );
				char rerr[1024] = { 0 };
				Check( rise_blender_render_scene( &mixed_scene, &pt, 0, 0, 0, &mixed_render, rerr, sizeof( rerr ) ) == 0 &&
					std::strstr( rerr, "cannot host an interior medium" ) != 0,
					std::string( "a render refuses it with the same reason: " ) + rerr );
				rise_blender_free_render_result( &mixed_render );
			}
		}

		// ---- assets: case-colliding names, a '%' folder, numeric names ---
		{
			const std::filesystem::path dir = TestRoot() / "rise_export_test_50% assets";
			std::error_code ec;
			std::filesystem::remove_all( dir, ec );
			std::filesystem::create_directories( dir / "a", ec );
			std::filesystem::create_directories( dir / "b", ec );
			const std::string upper = ( dir / "a" / "Wood.png" ).string();
			const std::string lower = ( dir / "b" / "wood.png" ).string();
			std::filesystem::copy_file( texture, upper, std::filesystem::copy_options::overwrite_existing, ec );
			std::filesystem::copy_file( texture, lower, std::filesystem::copy_options::overwrite_existing, ec );
			rise_blender_painter tex[3] = { Painter( "1", RISE_BLENDER_PAINTER_UNIFORM ),
				Painter( "wood_upper", RISE_BLENDER_PAINTER_TEXTURE_PNG ), Painter( "wood_lower", RISE_BLENDER_PAINTER_TEXTURE_PNG ) };
			tex[0].color[0] = 0.7f;
			tex[1].path = upper.c_str(); tex[2].path = lower.c_str();
			rise_blender_material mats[2] = { Material( "m_upper", RISE_BLENDER_MATERIAL_LAMBERT ), Material( "m_lower", RISE_BLENDER_MATERIAL_LAMBERT ) };
			mats[0].diffuse_painter_name = "wood_upper"; mats[1].diffuse_painter_name = "1";
			rise_blender_object objs[2] = { Object( "x", "quad", "m_upper", -1.0f, 0.0f ), Object( "y", "quad", "m_lower", 1.0f, 0.0f ) };
			rise_blender_scene asset_scene;
			std::memset( &asset_scene, 0, sizeof( asset_scene ) );
			asset_scene.camera = &cam;
			asset_scene.painters = tex; asset_scene.num_painters = 3;
			asset_scene.materials = mats; asset_scene.num_materials = 2;
			asset_scene.meshes = &quad; asset_scene.num_meshes = 1;
			asset_scene.objects = objs; asset_scene.num_objects = 2;
			asset_scene.lights = &light; asset_scene.num_lights = 1;
			const std::string path = ( dir / "assets.RISEscene" ).string();
			char warnings[4096] = { 0 };
			const rise_blender_render_settings pt = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
			Check( rise_blender_export_scene( &asset_scene, &pt, path.c_str(), warnings, sizeof( warnings ), err, sizeof( err ) ) != 0,
				std::string( "assets: export into a '%' folder succeeded: " ) + err );
			size_t pngs = 0;
			for( const auto& entry : std::filesystem::directory_iterator( dir / "assets_assets", ec ) ) {
				if( entry.path().extension() == ".png" ) ++pngs;
			}
			Check( pngs == 2, "assets: Wood.png and wood.png are two files even on a case-insensitive filesystem" );
			bool staging_left = false;
			for( const auto& entry : std::filesystem::directory_iterator( dir, ec ) ) {
				staging_left = staging_left || entry.path().filename().string().find( ".partial" ) != std::string::npos;
			}
			Check( !staging_left, "assets: no staging folder or partial scene is left after a successful export" );
			Check( std::filesystem::exists( dir / "assets_assets" / ".rise_blender_export", ec ), "assets: the assets folder carries the export marker" );

			// A failed write must leave the previous export intact: make the
			// scene path a directory so the final rename fails.
			{
				const std::filesystem::path blocked = dir / "blocked.RISEscene";
				std::filesystem::create_directories( blocked / "inside", ec );
				const rise_blender_render_settings pt2 = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
				char w2[1024] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt2, blocked.string().c_str(), w2, sizeof( w2 ), err, sizeof( err ) ) == 0,
					"assets: an export whose scene file cannot be written fails" );
				Check( !std::filesystem::exists( dir / "blocked_assets", ec ), "assets: ...and publishes no assets" );
			}
			// Re-exporting over a previous export replaces it cleanly.
			Check( rise_blender_export_scene( &asset_scene, &pt, path.c_str(), warnings, sizeof( warnings ), err, sizeof( err ) ) != 0,
				std::string( "assets: re-export over the previous one succeeded: " ) + err );
			// Rollback: a re-export whose final scene rename fails (the scene
			// path is now a directory) puts the previous assets folder back.
			{
				std::filesystem::remove( path, ec );
				std::filesystem::create_directories( std::filesystem::path( path ) / "inside", ec );
				char w7[4096] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt, path.c_str(), w7, sizeof( w7 ), err, sizeof( err ) ) == 0,
					"assets: a re-export whose scene file cannot be written fails" );
				size_t restored = 0;
				for( const auto& entry : std::filesystem::directory_iterator( dir / "assets_assets", ec ) ) {
					restored += entry.path().extension() == ".png" ? 1 : 0;
				}
				Check( std::filesystem::exists( dir / "assets_assets" / ".rise_blender_export", ec ) && restored == 2,
					"assets: ...and the previous export's assets folder is put back intact" );
				bool leftovers = false;
				for( const auto& entry : std::filesystem::directory_iterator( dir, ec ) ) {
					const std::string n = entry.path().filename().string();
					leftovers = leftovers || n.find( "assets_assets.old" ) != std::string::npos || n.find( "assets_assets.partial" ) != std::string::npos;
				}
				Check( !leftovers, "assets: ...with no moved-aside or staging folder left behind" );
				std::filesystem::remove_all( path, ec );
				Check( rise_blender_export_scene( &asset_scene, &pt, path.c_str(), w7, sizeof( w7 ), err, sizeof( err ) ) != 0,
					std::string( "assets: the export succeeds again once the path is free: " ) + err );
			}
			// A FILE where the rendered/ folder goes: the export still stands,
			// and says the scene's render has nowhere to write.
			{
				const std::filesystem::path rdir = dir / "blocked_output";
				std::filesystem::create_directories( rdir, ec );
				{
					std::ofstream f( ( rdir / "rendered" ).string().c_str() );
					f << "not a folder";
				}
				char w10[8192] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt, ( rdir / "b.RISEscene" ).string().c_str(), w10, sizeof( w10 ), err, sizeof( err ) ) != 0 &&
					std::strstr( w10, "renders into" ) != 0,
					std::string( "assets: a file in place of rendered/ is reported: " ) + w10 );
			}
			// A destination folder whose path the scene language cannot hold
			// (it would collapse the double space) is refused.
			{
				const std::filesystem::path spaced = dir / "two  spaces";
				std::filesystem::create_directories( spaced, ec );
				char w8[4096] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt, ( spaced / "s.RISEscene" ).string().c_str(), w8, sizeof( w8 ), err, sizeof( err ) ) == 0 &&
					std::strstr( err, "two spaces in a row" ) != 0,
					std::string( "assets: a destination folder with two spaces in a row is refused: " ) + err );
#ifdef _WIN32
				// RISE's readers open narrow paths through the ANSI code page on
				// Windows, so a non-ASCII destination is refused there.
				{
					const std::filesystem::path accented = dir / std::filesystem::u8path( u8"Zo\u00EB" );
					std::filesystem::create_directories( accented, ec );
					char wa[4096] = { 0 };
					const std::string target = ( accented / "s.RISEscene" ).u8string();
					Check( rise_blender_export_scene( &asset_scene, &pt, target.c_str(), wa, sizeof( wa ), err, sizeof( err ) ) == 0 &&
						std::strstr( err, "must be ASCII" ) != 0,
						std::string( "assets: on Windows a non-ASCII destination is refused: " ) + err );
				}
#endif
				// A "/*" (a comment opener to the lexer) cannot reach a path on
				// Windows (separators are '\\', and '*' is not a filename
				// character): there the string check stands in for it.
				Check( !SceneTextRecorder::ValueIsWritable( "C:/a/*b" ) && !SceneTextRecorder::ValueIsWritable( "a\tb" ) &&
					!SceneTextRecorder::ValueIsWritable( "a  b" ) && SceneTextRecorder::ValueIsWritable( "a b" ),
					"assets: ValueIsWritable refuses /*, a tab and a double space" );
#ifdef _WIN32
				for( const char* bad : { "hash#", "brace{", "brace}", "tab\there" } ) {
#else
				for( const char* bad : { "hash#", "brace{", "brace}", "slash/*star", "tab\there" } ) {
#endif
					std::filesystem::path folder = dir;
					if( std::strstr( bad, "/*" ) ) {
						folder = dir / "slash" / "*star";	// a "/*" in the path: folder `slash`, then `*star`
					} else {
						folder = dir / bad;
					}
					std::filesystem::create_directories( folder, ec );
					char wb[4096] = { 0 };
					Check( rise_blender_export_scene( &asset_scene, &pt, ( folder / "s.RISEscene" ).string().c_str(), wb, sizeof( wb ), err, sizeof( err ) ) == 0 &&
						std::strstr( err, "cannot hold" ) != 0,
						std::string( "assets: a destination folder path with `" ) + bad + "` is refused: " + err );
				}
			}
			// A re-export that has no assets of its own (no meshes) takes the
			// previous export's assets folder with it, then the full scene
			// brings it back.
			{
				rise_blender_scene bare = asset_scene;
				bare.meshes = 0; bare.num_meshes = 0; bare.objects = 0; bare.num_objects = 0;
				bare.painters = 0; bare.num_painters = 0; bare.materials = 0; bare.num_materials = 0;
				char w4[4096] = { 0 };
				Check( rise_blender_export_scene( &bare, &pt, path.c_str(), w4, sizeof( w4 ), err, sizeof( err ) ) != 0,
					std::string( "assets: an asset-free re-export succeeded: " ) + err );
				Check( !std::filesystem::exists( dir / "assets_assets", ec ), "assets: ...and leaves no stale assets folder behind" );
				Check( rise_blender_export_scene( &asset_scene, &pt, path.c_str(), w4, sizeof( w4 ), err, sizeof( err ) ) != 0 &&
					std::filesystem::exists( dir / "assets_assets" / ".rise_blender_export", ec ),
					std::string( "assets: the full scene re-exports its assets: " ) + err );
			}
			// Another scene file with the same stem does not take this
			// export's assets folder.
			{
				const std::string sibling = ( dir / "assets.rise" ).string();
				char w5[4096] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt, sibling.c_str(), w5, sizeof( w5 ), err, sizeof( err ) ) == 0 &&
					std::strstr( err, "belongs to another export" ) != 0,
					std::string( "assets: a same-stem scene file is refused the folder: " ) + err );
				Check( std::filesystem::exists( dir / "assets_assets" / ".rise_blender_export", ec ), "assets: ...which is left intact" );
			}
			// Names that differ only in the EXTENSION's case share a stem, so
			// an assets folder, on every filesystem.  On a case-folding one
			// they are the same file and the re-export replaces its own folder;
			// on a case-sensitive one they are two scene files, and the second
			// is refused the first's folder.
			{
				const std::string lower = ( dir / "casey.RISEscene" ).string();
				const std::string upper = ( dir / "casey.risescene" ).string();
				char w9[4096] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt, lower.c_str(), w9, sizeof( w9 ), err, sizeof( err ) ) != 0,
					std::string( "assets: casey.RISEscene exports: " ) + err );
				const bool folds = std::filesystem::exists( upper, ec );
				const int again = rise_blender_export_scene( &asset_scene, &pt, upper.c_str(), w9, sizeof( w9 ), err, sizeof( err ) );
				if( folds ) {
					Check( again != 0, std::string( "assets: on a case-folding filesystem casey.risescene re-exports its own folder: " ) + err );
				} else {
					Check( again == 0 && std::strstr( err, "belongs to another export" ) != 0,
						std::string( "assets: on a case-sensitive filesystem casey.risescene is refused casey.RISEscene's folder: " ) + err );
				}
			}
			// A folder at the staging path that this export did not make is
			// never written into or deleted.
			{
				const std::filesystem::path foreign = dir / ( "foreign_assets.partial-" + std::to_string( SceneTextRecorder::ProcessId() ) );
				std::filesystem::create_directories( foreign, ec );
				{
					std::ofstream keep( ( foreign / "keep.txt" ).string().c_str() );
					keep << "user data";
				}
				char w6[4096] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt, ( dir / "foreign.RISEscene" ).string().c_str(), w6, sizeof( w6 ), err, sizeof( err ) ) == 0 &&
					std::strstr( err, "was not made by a RISE export" ) != 0,
					std::string( "assets: a foreign folder at the staging path refuses the export: " ) + err );
				Check( std::filesystem::exists( foreign / "keep.txt", ec ), "assets: ...and its contents are untouched" );
			}
			// A Windows device name is never used as an asset file name.
			Check( SceneTextRecorder::SanitizeFileStem( "CON" ) == "_CON" && SceneTextRecorder::SanitizeFileStem( "lpt1.x" ) == "_lpt1.x" &&
				SceneTextRecorder::SanitizeFileStem( "console" ) == "console", "assets: reserved Windows device names are prefixed" );
			// Two stems that sanitise alike get different folders.
			{
				const std::string spaced = ( dir / "two words.RISEscene" ).string();
				const std::string joined = ( dir / "two_words.RISEscene" ).string();
				char w3[4096] = { 0 };
				Check( rise_blender_export_scene( &asset_scene, &pt, spaced.c_str(), w3, sizeof( w3 ), err, sizeof( err ) ) != 0 &&
					rise_blender_export_scene( &asset_scene, &pt, joined.c_str(), w3, sizeof( w3 ), err, sizeof( err ) ) != 0,
					std::string( "assets: two sanitise-alike scenes export: " ) + err );
				size_t folders = 0;
				for( const auto& entry : std::filesystem::directory_iterator( dir, ec ) ) {
					const std::string n = entry.path().filename().string();
					folders += ( n.rfind( "two_words", 0 ) == 0 && n.size() > 7 && n.compare( n.size() - 7, 7, "_assets" ) == 0 ) ? 1 : 0;
				}
				Check( folders == 2, "assets: \"two words\" and \"two_words\" do not share an assets folder" );
			}
			RISE::IJobPriv* job = 0;
			const bool loaded = RISE::RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneAuto( path.c_str() );
			Check( loaded, "assets: the export loads" );
			if( loaded ) {
				const std::set<std::string> painterNames = Names( job->GetPainters() );
				Check( painterNames.count( "n_1__rs" ) == 1, "assets: a numeric-looking painter name is exported as a name, not a literal" );
				RISE::IMaterial* m = job->GetMaterials()->GetItem( "m_lower" );
				Check( m != 0, "assets: the material that references the numeric-named painter loads" );
			}
			RISE::safe_release( job );
		}

		// ---- names a .RISEscene token cannot hold are sanitised --------
		{
			rise_blender_painter clash[2] = { Painter( "a b", RISE_BLENDER_PAINTER_UNIFORM ), Painter( "a_b", RISE_BLENDER_PAINTER_UNIFORM ) };
			clash[0].color[0] = 1.0f; clash[1].color[1] = 1.0f;
			rise_blender_material mats[2] = { Material( "m1", RISE_BLENDER_MATERIAL_LAMBERT ), Material( "m2", RISE_BLENDER_MATERIAL_LAMBERT ) };
			mats[0].diffuse_painter_name = "a b"; mats[1].diffuse_painter_name = "a_b";
			rise_blender_object objs[2] = { Object( "x", "quad", "m1", -1.0f, 0.0f ), Object( "y", "quad", "m2", 1.0f, 0.0f ) };
			rise_blender_scene named_scene;
			std::memset( &named_scene, 0, sizeof( named_scene ) );
			named_scene.camera = &cam;
			named_scene.painters = clash; named_scene.num_painters = 2;
			named_scene.materials = mats; named_scene.num_materials = 2;
			named_scene.meshes = &quad; named_scene.num_meshes = 1;
			named_scene.objects = objs; named_scene.num_objects = 2;
			named_scene.lights = &light; named_scene.num_lights = 1;
			const std::filesystem::path dir = TestRoot() / "rise_export_test_names";
			std::error_code ec;
			std::filesystem::remove_all( dir, ec );
			std::filesystem::create_directories( dir, ec );
			const std::string path = ( dir / "names.RISEscene" ).string();
			char warnings[4096] = { 0 };
			const rise_blender_render_settings pt = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
			Check( rise_blender_export_scene( &named_scene, &pt, path.c_str(), warnings, sizeof( warnings ), err, sizeof( err ) ) != 0,
				std::string( "names: export succeeded: " ) + err );
			RISE::IJobPriv* job = 0;
			const bool loaded = RISE::RISE_CreateJobPriv( &job ) && job && job->LoadAsciiSceneAuto( path.c_str() );
			Check( loaded, "names: two names that sanitise alike both load (no duplicate-name refusal)" );
			if( loaded ) {
				const std::set<std::string> painterNames = Names( job->GetPainters() );
				Check( painterNames.count( "a_b" ) == 1 && painterNames.count( "a_b__rs" ) == 1,
					"names: a valid name keeps itself and the rewritten one is marked, so they cannot collide" );
			}
			RISE::safe_release( job );
		}

		Check( rec::ExpressionText( "a  +\tb \"x  y\" " ) == "a + b \"x  y\"", "recorder: expression whitespace collapses outside string literals only" );

		// ---- destination safety, on the recorder directly: a folder of the
		// user's own at <stem>_assets (no marker) is refused, and one that
		// appears between the export's first check and its commit is too.
		{
			const std::filesystem::path dir = TestRoot() / "rise_export_test_recheck";
			std::error_code ec;
			std::filesystem::remove_all( dir, ec );
			std::filesystem::create_directories( dir / "own_assets", ec );
			{
				std::ofstream keep( ( dir / "own_assets" / "keep.txt" ).string().c_str() );
				keep << "user data";
			}
			SceneTextRecorder own( dir / "own.RISEscene" );
			Check( !own.CheckDestination() && own.error().find( "was not written by a RISE export" ) != std::string::npos,
				"recorder: a marker-less folder at the assets path is refused: " + own.error() );

			SceneTextRecorder late( dir / "late.RISEscene" );
			Check( late.CheckDestination(), "recorder: (setup) the late export's destination is free at first" );
			std::filesystem::create_directories( dir / "late_assets", ec );
			{
				std::ofstream keep( ( dir / "late_assets" / "keep.txt" ).string().c_str() );
				keep << "made during the build";
			}
			Check( !late.Commit( "RISE ASCII SCENE 7\n" ), "recorder: a folder made during the build makes the commit refuse" );
			Check( std::filesystem::exists( dir / "late_assets" / "keep.txt", ec ) && !std::filesystem::exists( dir / "late.RISEscene", ec ),
				"recorder: ...leaving that folder intact and writing no scene file" );
			Check( std::filesystem::exists( dir / "own_assets" / "keep.txt", ec ), "recorder: ...and the user's own folder intact" );
		}

		// ---- the recorder's slot-category rule, directly: a COLOUR painter
		// named "0.25" is what a colour slot's "0.25" means, but a SCALAR
		// slot (Job resolves it among scalar painters only) keeps the literal.
		{
			SceneTextRecorder probe( TestRoot() / "rise_export_test_probe" / "probe.RISEscene" );
			probe.Name( "0.25", int( RISE::ChunkCategory::Painter ) );
			Check( probe.RefOf( "0.25", RISE::ChunkCategory::Painter ) == "n_0.25__rs", "recorder: a colour slot names the colour painter \"0.25\"" );
			Check( probe.RefOfScalar( "0.25" ) == "0.25", "recorder: a scalar slot keeps the literal 0.25" );
			Check( probe.RefOf( "0.25", RISE::ChunkCategory::Material ) == "0.25", "recorder: so does a slot of an unrelated category" );
		}

		// ---- a numeric name in one category leaves another slot's literal alone
		{
			// A COLOUR painter named "0.25": the PBR material's roughness is a
			// COLOUR-pipe slot, so Job binds that painter and the export names
			// it (n_0.25__rs); the rough dielectric's alpha finds it too (the
			// bridge wraps it as the scalar `0.25::rd_alpha`).  The
			// scalar-slot rule itself is pinned on the recorder below.
			rise_blender_painter painters2[2] = { Painter( "grey", RISE_BLENDER_PAINTER_UNIFORM ), Painter( "0.25", RISE_BLENDER_PAINTER_UNIFORM ) };
			painters2[0].color[0] = painters2[0].color[1] = painters2[0].color[2] = 0.3f;
			painters2[1].color[0] = 0.9f;
			rise_blender_material mats[2] = { Material( "0.5", RISE_BLENDER_MATERIAL_LAMBERT ), Material( "m_literal", RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS ) };
			mats[0].diffuse_painter_name = "grey";
			mats[1].base_color_painter_name = "grey";
			mats[1].metallic_painter_name = "0.5";	// literals: Job looks "0.5" up among PAINTERS only
			mats[1].roughness_painter_name = "0.25";	// a colour-pipe slot: the painter "0.25"
			rise_blender_material mats3[3] = { mats[0], mats[1], Material( "m_rough", RISE_BLENDER_MATERIAL_ROUGH_DIELECTRIC ) };
			mats3[2].ior_painter_name = "1.5"; mats3[2].alpha_x_painter_name = "0.25"; mats3[2].alpha_y_painter_name = "0.25";
			rise_blender_object objs[3] = { Object( "x", "quad", "0.5", -1.0f, 0.0f ), Object( "y", "quad", "m_literal", 1.0f, 0.0f ),
				Object( "z", "quad", "m_rough", 0.0f, 0.6f ) };
			rise_blender_scene numeric;
			std::memset( &numeric, 0, sizeof( numeric ) );
			numeric.camera = &cam;
			numeric.painters = painters2; numeric.num_painters = 2;
			numeric.materials = mats3; numeric.num_materials = 3;
			numeric.meshes = &quad; numeric.num_meshes = 1;
			numeric.objects = objs; numeric.num_objects = 3;
			numeric.lights = &light; numeric.num_lights = 1;
			RunCase( "numeric_names", numeric, Settings( RISE_BLENDER_RASTERIZER_PT_PEL ), { "is exported as" }, 1.25 );
			{
				std::ifstream in( ( TestRoot() / "rise_export_test_numeric_names" / "numeric_names.RISEscene" ).string().c_str() );
				std::stringstream text;
				text << in.rdbuf();
				const std::string t = text.str();
				Check( t.find( "\troughness\tn_0.25__rs\n" ) != std::string::npos, "numeric_names: a colour slot names the painter \"0.25\"" );
				Check( t.find( "\talphay\t0.25::rd_alpha\n" ) != std::string::npos, "numeric_names: the rough dielectric's alpha is the wrapped painter" );
			}
		}
	}

	// ------------------------------------------------------------------
	// Case 3: the other image kinds (EXR / HDR / TIFF / JPEG), hair
	// (colour, melanin and absorption tiers, the groom copied as an asset) and the
	// world-ambient light.
	// ------------------------------------------------------------------
	{
		const std::filesystem::path fixtures = TestRoot() / "rise_export_test_fixtures";
		std::error_code ec;
		std::filesystem::remove_all( fixtures, ec );
		std::filesystem::create_directories( fixtures, ec );
		const std::string exr = ( fixtures / "grad.exr" ).string();
		const std::string hdr = ( fixtures / "grad.hdr" ).string();
		const std::string tif = ( fixtures / "grad.tif" ).string();
		const std::string jpg = ( fixtures / "grad.jpg" ).string();
		const std::string groom = ( fixtures / "groom.hair" ).string();
#ifndef NO_EXR_SUPPORT
		Check( WriteTestImage( exr, "exr" ), "fixtures: wrote the EXR" );
#endif
		Check( WriteTestImage( hdr, "hdr" ), "fixtures: wrote the HDR" );
#ifndef NO_TIFF_SUPPORT
		Check( WriteTestImage( tif, "tif" ), "fixtures: wrote the TIFF" );
#endif
		Check( WriteBytes( jpg, kJpegBytes, sizeof( kJpegBytes ) ), "fixtures: wrote the JPEG" );
		Check( WriteHairFile( groom, 24 ), "fixtures: wrote the .hair groom" );

		rise_blender_camera cam;
		std::memset( &cam, 0, sizeof( cam ) );
		cam.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
		cam.location[1] = -6.0f;
		cam.forward[1] = 1.0f;
		cam.up[2] = 1.0f;
		cam.fov_y_radians = 0.7f;
		cam.width = 40; cam.height = 30; cam.pixel_aspect = 1.0f;

		rise_blender_painter painters[5] = {
			Painter( "t_exr", RISE_BLENDER_PAINTER_TEXTURE_EXR ), Painter( "t_hdr", RISE_BLENDER_PAINTER_TEXTURE_HDR ),
			Painter( "t_tif", RISE_BLENDER_PAINTER_TEXTURE_TIFF ), Painter( "t_jpg", RISE_BLENDER_PAINTER_TEXTURE_JPEG ),
			Painter( "auburn", RISE_BLENDER_PAINTER_UNIFORM ) };
		painters[0].path = exr.c_str(); painters[0].color_space = RISE_BLENDER_COLOR_LINEAR;
		painters[1].path = hdr.c_str();
		painters[2].path = tif.c_str(); painters[2].color_space = RISE_BLENDER_COLOR_SRGB; painters[2].wrap_mode = 1;
		painters[3].path = jpg.c_str(); painters[3].color_space = RISE_BLENDER_COLOR_SRGB; painters[3].filter_type = 0;
		painters[4].color[0] = 0.6f; painters[4].color[1] = 0.25f; painters[4].color[2] = 0.1f;
		// A build without a format's reader (the Windows test build has no
		// TIFF; a Linux/macOS build without libtiff / OpenEXR) gets the
		// repo's PNG in that painter's place, and the expectations follow.
		std::vector<std::string> wantChunks = { "hdr_painter", "jpg_painter", "hair_geometry", "hair_material", "ambient_light" };
		size_t wantCopied = 3;	// .hdr, .jpg, .hair
		bool pngStandIn = false;
#ifdef NO_EXR_SUPPORT
		painters[0].kind = RISE_BLENDER_PAINTER_TEXTURE_PNG; painters[0].path = texture.c_str(); pngStandIn = true;
#else
		wantChunks.push_back( "exr_painter" ); ++wantCopied;
#endif
#ifdef NO_TIFF_SUPPORT
		painters[2].kind = RISE_BLENDER_PAINTER_TEXTURE_PNG; painters[2].path = texture.c_str(); pngStandIn = true;
#else
		wantChunks.push_back( "tiff_painter" ); ++wantCopied;
#endif
		if( pngStandIn ) {
			wantChunks.push_back( "png_painter" ); ++wantCopied;	// one copy of the shared PNG
		}

		rise_blender_material mats[4] = { Material( "m_exr", RISE_BLENDER_MATERIAL_LAMBERT ), Material( "m_hdr", RISE_BLENDER_MATERIAL_LAMBERT ),
			Material( "m_tif", RISE_BLENDER_MATERIAL_LAMBERT ), Material( "m_jpg", RISE_BLENDER_MATERIAL_LAMBERT ) };
		mats[0].diffuse_painter_name = "t_exr"; mats[1].diffuse_painter_name = "t_hdr";
		mats[2].diffuse_painter_name = "t_tif"; mats[3].diffuse_painter_name = "t_jpg";

		rise_blender_hair_material hair_mats[3];
		std::memset( hair_mats, 0, sizeof( hair_mats ) );
		hair_mats[0].name = "hair_colour"; hair_mats[0].tier = RISE_BLENDER_HAIR_TIER_COLOR; hair_mats[0].color_painter_name = "auburn";
		hair_mats[1].name = "hair_melanin"; hair_mats[1].tier = RISE_BLENDER_HAIR_TIER_MELANIN;
		hair_mats[1].eumelanin = 0.8f; hair_mats[1].pheomelanin = 0.2f; hair_mats[1].apply_melanin_parity_rescale = 1;
		hair_mats[2].name = "hair_absorb"; hair_mats[2].tier = RISE_BLENDER_HAIR_TIER_SIGMA_A;
		hair_mats[2].sigma_a[0] = 0.2f; hair_mats[2].sigma_a[1] = 0.6f; hair_mats[2].sigma_a[2] = 1.4f;
		for( rise_blender_hair_material& h : hair_mats ) {
			h.beta_m = 0.3f; h.beta_n = 0.3f; h.alpha_degrees = 2.0f; h.ior = 1.55f;
		}

		rise_blender_hair_object grooms[3];
		std::memset( grooms, 0, sizeof( grooms ) );
		static const char* const kGroomNames[3] = { "groom_a", "groom_b", "groom_c" };
		for( int i = 0; i < 3; ++i ) {
			grooms[i].name = kGroomNames[i];
			grooms[i].file_path = groom.c_str();
			grooms[i].material_name = hair_mats[i].name;
			const float x = -1.4f + 1.4f * float( i );
			const float m[16] = { 0.8f, 0, 0, x,   0, 0.8f, 0, -1.0f,   0, 0, 0.8f, 0,   0, 0, 0, 1 };
			std::memcpy( grooms[i].transform, m, sizeof( m ) );
			grooms[i].width_root_scale = 1.0f; grooms[i].width_tip_scale = 0.5f;
			grooms[i].casts_shadows = 1; grooms[i].receives_shadows = 1; grooms[i].visible = 1;
		}

		rise_blender_mesh quad = Quad( "quad" );
		rise_blender_object objs[4] = { Object( "q_exr", "quad", "m_exr", -1.8f, 0.6f ), Object( "q_hdr", "quad", "m_hdr", -0.6f, -0.6f ),
			Object( "q_tif", "quad", "m_tif", 0.6f, 0.6f ), Object( "q_jpg", "quad", "m_jpg", 1.8f, -0.6f ) };

		rise_blender_light light;
		std::memset( &light, 0, sizeof( light ) );
		light.name = "key"; light.type = RISE_BLENDER_LIGHT_POINT; light.intensity = 60.0f;
		light.color[0] = light.color[1] = light.color[2] = 1.0f;
		light.position[0] = 1.0f; light.position[1] = -4.0f; light.position[2] = 2.0f;

		rise_blender_scene scene;
		std::memset( &scene, 0, sizeof( scene ) );
		scene.camera = &cam;
		scene.painters = painters; scene.num_painters = 5;
		scene.materials = mats; scene.num_materials = 4;
		scene.meshes = &quad; scene.num_meshes = 1;
		scene.objects = objs; scene.num_objects = 4;
		scene.lights = &light; scene.num_lights = 1;
		scene.hair_materials = hair_mats; scene.num_hair_materials = 3;
		scene.hair_objects = grooms; scene.num_hair_objects = 3;
		scene.use_world_ambient = 1;
		scene.world_color[0] = 0.2f; scene.world_color[1] = 0.25f; scene.world_color[2] = 0.3f;
		scene.world_strength = 0.5f;

		RunCase( "images_hair_ambient", scene, Settings( RISE_BLENDER_RASTERIZER_PT_PEL ), {}, 1.25 );

		// Every construct is its own chunk, and the groom and the images
		// travel as assets.
		const std::filesystem::path dir = TestRoot() / "rise_export_test_images_hair_ambient";
		std::ifstream in( ( dir / "images_hair_ambient.RISEscene" ).string().c_str() );
		std::stringstream text;
		text << in.rdbuf();
		const std::vector<std::string> lines = Split( text.str() );
		for( const std::string& chunk : wantChunks ) {
			bool found = false;
			for( const std::string& line : lines ) {
				found = found || line == chunk;
			}
			Check( found, std::string( "images_hair_ambient: the export has a `" ) + chunk + "` chunk" );
		}
		size_t copied = 0;
		for( const auto& entry : std::filesystem::directory_iterator( dir / "images_hair_ambient_assets", ec ) ) {
			const std::string e = entry.path().extension().string();
			copied += ( e == ".exr" || e == ".hdr" || e == ".tif" || e == ".jpg" || e == ".hair" || e == ".png" ) ? 1 : 0;
		}
		Check( copied == wantCopied, "images_hair_ambient: the images and the groom are copied into the assets folder (" +
			std::to_string( copied ) + " of " + std::to_string( wantCopied ) + ")" );

		// A hidden groom is left out with its object: no orphan
		// hair_geometry chunk, no extra copy of the .hair file.
		{
			rise_blender_hair_object hidden[3] = { grooms[0], grooms[1], grooms[2] };
			hidden[1].visible = 0;
			hidden[1].file_path = groom.c_str();
			rise_blender_scene one = scene;
			one.hair_objects = hidden;
			const std::filesystem::path hdir = TestRoot() / "rise_export_test_hidden_groom";
			std::filesystem::remove_all( hdir, ec );
			std::filesystem::create_directories( hdir, ec );
			const std::string hpath = ( hdir / "hidden.RISEscene" ).string();
			char hw[8192] = { 0 };
			const rise_blender_render_settings pt = Settings( RISE_BLENDER_RASTERIZER_PT_PEL );
			Check( rise_blender_export_scene( &one, &pt, hpath.c_str(), hw, sizeof( hw ), err, sizeof( err ) ) != 0,
				std::string( "hidden groom: export succeeded: " ) + err );
			std::ifstream hin( hpath.c_str() );
			std::stringstream htext;
			htext << hin.rdbuf();
			size_t chunks = 0;
			for( const std::string& line : Split( htext.str() ) ) {
				chunks += line == "hair_geometry" ? 1 : 0;
			}
			Check( chunks == 2, "hidden groom: only the visible grooms' hair_geometry is exported" );
			Check( std::string( hw ).find( "hidden from rays" ) != std::string::npos, "hidden groom: its omission is reported" );
		}
	}

	{
		std::error_code ec;
		std::filesystem::remove_all( TestRoot(), ec );
	}
	std::cout << "Checks: " << g_checks << ", Failures: " << g_failures << std::endl;
	return g_failures == 0 ? 0 : 1;
}
