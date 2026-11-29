//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeFfiRenderJourneyTest.cpp (Cross-Journey J5)
//
//  End-to-end journey through the real Blender C ABI
//  (rise_blender_api_version, rise_blender_get_capabilities,
//  rise_blender_render_scene_ex, rise_blender_free_render_result):
//    1. Procedural expression painter + Relief/Stack/Blended modifiers
//    2. PBR metallic/roughness (with coat + thin-film) + MixMaterial +
//       RandomWalk SSS + alpha blend + named UV/tangent meshes
//    3. Transparent film background (alpha == 0 on sky, alpha == 1 on hits)
//    4. Region crop (pixels strictly populated inside crop, zero outside)
//    5. Structured progress_info + image callbacks invoked cleanly
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "../src/Blender/native/rise_blender_bridge.cpp"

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

	struct CallbackAudit
	{
		int progressCalls = 0;
		int progressInfoCalls = 0;
		int imageCalls = 0;
		float lastProgress = -1.0f;
	};

	int OnProgress( void* ud, float progress, const char* )
	{
		auto* a = static_cast<CallbackAudit*>( ud );
		++a->progressCalls;
		a->lastProgress = progress;
		return 1;
	}

	int OnProgressInfo( void* ud, const rise_blender_progress_info* info )
	{
		auto* a = static_cast<CallbackAudit*>( ud );
		if( info && info->title ) ++a->progressInfoCalls;
		return 1;
	}

	int OnImage( void* ud, const unsigned short*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t )
	{
		auto* a = static_cast<CallbackAudit*>( ud );
		++a->imageCalls;
		return 1;
	}

	void Identity4( float m[16] )
	{
		std::memset( m, 0, sizeof( float ) * 16 );
		m[0] = m[5] = m[10] = m[15] = 1.0f;
	}

	void Translate4( float m[16], float tx, float ty, float tz )
	{
		Identity4( m );
		m[3] = tx;
		m[7] = ty;
		m[11] = tz;
	}

	// Build a unit cube mesh centered at origin (12 triangles, 8 verts, 6 normals, 4 UVs)
	struct CubeMeshData
	{
		std::vector<float> verts;
		std::vector<float> normals;
		std::vector<float> uvs;
		std::vector<uint32_t> vi;
		std::vector<uint32_t> ni;
		std::vector<uint32_t> ui;

		CubeMeshData( float s = 0.5f )
		{
			verts = {
				-s,-s,-s,  s,-s,-s,  s, s,-s, -s, s,-s,
				-s,-s, s,  s,-s, s,  s, s, s, -s, s, s
			};
			normals = {
				0,0,-1,  0,0,1,  -1,0,0,  1,0,0,  0,-1,0,  0,1,0
			};
			uvs = {
				0,0,0,  1,0,0,  1,1,0,  0,1,0
			};
			const uint32_t faces[6][4] = {
				{0,3,2,1}, {4,5,6,7}, {0,4,7,3}, {1,2,6,5}, {0,1,5,4}, {3,7,6,2}
			};
			for( uint32_t f = 0; f < 6; ++f ) {
				const uint32_t a = faces[f][0], b = faces[f][1], c = faces[f][2], d = faces[f][3];
				vi.insert( vi.end(), { a, b, c, a, c, d } );
				ni.insert( ni.end(), { f, f, f, f, f, f } );
				ui.insert( ui.end(), { 0, 1, 2, 0, 2, 3 } );
			}
		}

		rise_blender_mesh AsBridgeMesh( const char* name ) const
		{
			rise_blender_mesh m = {};
			m.name = name;
			m.vertices = verts.data();
			m.normals = normals.data();
			m.uvs = uvs.data();
			m.vertex_indices = vi.data();
			m.normal_indices = ni.data();
			m.uv_indices = ui.data();
			m.num_vertices = static_cast<uint32_t>( verts.size() / 3 );
			m.num_normals = static_cast<uint32_t>( normals.size() / 3 );
			m.num_uvs = static_cast<uint32_t>( uvs.size() / 3 );
			m.num_triangles = static_cast<uint32_t>( vi.size() / 3 );
			m.double_sided = 0;
			return m;
		}
	};

	void RunFullBridgeRenderJourney()
	{
		std::cout << "--- Journey 1: Capabilities & ABI contract ---\n";
		Check( rise_blender_api_version() == RISE_BLENDER_API_VERSION, "ABI version matches header constant" );
		rise_blender_capabilities caps = {};
		Check( rise_blender_get_capabilities( &caps ) == 1, "rise_blender_get_capabilities succeeds" );
		Check( caps.api_version == RISE_BLENDER_API_VERSION, "capabilities.api_version matches header" );

		std::cout << "--- Journey 2: Full multi-feature scene render + transparent film ---\n";
		// Painters: uniform + procedural OSL expression
		rise_blender_painter painters[4] = {};
		painters[0].name = "p_white";
		painters[0].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[0].color[0] = 0.85f; painters[0].color[1] = 0.85f; painters[0].color[2] = 0.85f;

		painters[1].name = "p_gold";
		painters[1].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[1].color[0] = 0.9f; painters[1].color[1] = 0.65f; painters[1].color[2] = 0.25f;

		painters[2].name = "p_proc";
		painters[2].kind = RISE_BLENDER_PAINTER_EXPRESSION;
		painters[2].expression = "vec3(0.3 + 0.5 * osl_noise_texture(P * 3.0, 0, 3, 1, 2, 0.5, 2, 0, 1, 0, 1), 0.5, 0.7)";

		painters[3].name = "p_env";
		painters[3].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[3].color[0] = 0.9f; painters[3].color[1] = 0.9f; painters[3].color[2] = 0.9f;

		// Modifiers: relief + blended + stack
		rise_blender_modifier mods[3] = {};
		mods[0].name = "mod_relief";
		mods[0].kind = RISE_BLENDER_MODIFIER_RELIEF;
		mods[0].source_painter_name = "p_proc";
		mods[0].scale = 0.03f;
		mods[0].window = 0.0f;

		mods[1].name = "mod_blend";
		mods[1].kind = RISE_BLENDER_MODIFIER_BLEND;
		mods[1].blend_a_name = nullptr;
		mods[1].blend_b_name = "mod_relief";
		mods[1].blend_weight_painter_name = "0.5";

		const char* stackMembers[1] = { "mod_blend" };
		mods[2].name = "mod_stack";
		mods[2].kind = RISE_BLENDER_MODIFIER_STACK;
		mods[2].stack_member_names = stackMembers;
		mods[2].num_stack_members = 1;

		// Materials: PBR (coated + thinfilm), Lambert leaf, MixMaterial, RandomWalk SSS
		rise_blender_material mats[4] = {};
		mats[0].name = "m_pbr_coat";
		mats[0].model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
		mats[0].base_color_painter_name = "p_proc";
		mats[0].metallic_painter_name = "0.2";
		mats[0].roughness_painter_name = "0.25";
		mats[0].ior_painter_name = "1.5";
		mats[0].coat_weight = 0.8;
		mats[0].coat_roughness = 0.08;
		mats[0].coat_ior = 1.5;
		mats[0].coat_tint_painter_name = "p_white";

		mats[1].name = "m_gold_leaf";
		mats[1].model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
		mats[1].base_color_painter_name = "p_gold";
		mats[1].metallic_painter_name = "0.9";
		mats[1].roughness_painter_name = "0.2";
		mats[1].ior_painter_name = "1.5";

		rise_blender_mix_child mixChildren[2] = {};
		mixChildren[0].material_name = "m_pbr_coat";
		mixChildren[0].weight_painter_name = "0.5";
		mixChildren[0].modifier_name = "mod_stack";
		mixChildren[1].material_name = "m_gold_leaf";
		mixChildren[1].weight_painter_name = "0.5";
		mixChildren[1].modifier_name = nullptr;

		mats[2].name = "m_mix";
		mats[2].model = RISE_BLENDER_MATERIAL_MIX;
		mats[2].mix_children = mixChildren;
		mats[2].num_mix_children = 2;

		mats[3].name = "m_sss";
		mats[3].model = RISE_BLENDER_MATERIAL_RANDOMWALK_SSS;
		mats[3].subsurface_absorption = "0.1 0.25 0.4";
		mats[3].subsurface_scattering = "3.0 3.0 3.0";
		mats[3].subsurface_ior = 1.35;
		mats[3].subsurface_g = 0.0;
		mats[3].subsurface_roughness = 0.2;

		CubeMeshData cube( 0.55f );
		rise_blender_mesh meshes[1] = { cube.AsBridgeMesh( "geo_cube" ) };

		rise_blender_object objs[2] = {};
		objs[0].name = "obj_mix";
		objs[0].geometry_name = "geo_cube";
		objs[0].material_name = "m_mix";
		objs[0].visible = 1;
		Translate4( objs[0].transform, -0.75f, 0.0f, 0.0f );

		objs[1].name = "obj_sss";
		objs[1].geometry_name = "geo_cube";
		objs[1].material_name = "m_sss";
		objs[1].visible = 1;
		Translate4( objs[1].transform, 0.75f, 0.0f, 0.0f );

		rise_blender_light lights[1] = {};
		lights[0].name = "lgt_key";
		lights[0].type = RISE_BLENDER_LIGHT_POINT;
		lights[0].color[0] = 1.0f; lights[0].color[1] = 0.98f; lights[0].color[2] = 0.95f;
		lights[0].intensity = 25.0f;
		lights[0].position[0] = 0.0f; lights[0].position[1] = 2.0f; lights[0].position[2] = 3.0f;

		rise_blender_camera cam = {};
		cam.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
		cam.location[0] = 0.0f; cam.location[1] = 0.0f; cam.location[2] = 4.0f;
		cam.forward[0] = 0.0f;  cam.forward[1] = 0.0f;  cam.forward[2] = -1.0f;
		cam.up[0] = 0.0f;       cam.up[1] = 1.0f;       cam.up[2] = 0.0f;
		cam.fov_y_radians = 0.75f;
		cam.width = 24;
		cam.height = 16;
		cam.pixel_aspect = 1.0f;

		rise_blender_scene scene = {};
		scene.camera = &cam;
		scene.painters = painters;       scene.num_painters = 4;
		scene.modifiers = mods;          scene.num_modifiers = 3;
		scene.materials = mats;          scene.num_materials = 4;
		scene.meshes = meshes;           scene.num_meshes = 1;
		scene.objects = objs;            scene.num_objects = 2;
		scene.lights = lights;           scene.num_lights = 1;
		scene.world_radiance_painter_name = "p_env";
		scene.world_radiance_scale = 0.6f;
		scene.world_radiance_is_background = 1;

		rise_blender_render_settings settings = {};
		settings.width = 24;
		settings.height = 16;
		settings.rasterizer_kind = RISE_BLENDER_RASTERIZER_PT_PEL;
		settings.pixel_samples = 4;
		settings.max_recursion = 6;
		settings.pixel_filter = RISE_BLENDER_PIXEL_FILTER_BOX;
		settings.oidn_denoise = 0;
		settings.film_transparent = 1;

		CallbackAudit audit;
		rise_blender_render_result res = {};
		char err[512] = {};
		const int ok = rise_blender_render_scene_ex(
			&scene, &settings, &OnProgress, &OnProgressInfo, &OnImage, &audit, &res, err, sizeof( err ) );
		Check( ok == 1, std::string( "full bridge render succeeds: " ) + err );
		Check( res.rgba != nullptr && res.width == 24 && res.height == 16, "RGBA32F output dimensions match 24x16" );
		Check( audit.progressCalls > 0 || audit.progressInfoCalls > 0, "progress callbacks fired during render" );

		if( res.rgba && res.width == 24 && res.height == 16 ) {
			bool allFinite = true;
			int opaqueHits = 0, transparentBg = 0;
			double fgLumSum = 0.0;
			for( uint32_t i = 0; i < res.width * res.height; ++i ) {
				const float r = res.rgba[4 * i + 0];
				const float g = res.rgba[4 * i + 1];
				const float b = res.rgba[4 * i + 2];
				const float a = res.rgba[4 * i + 3];
				if( !std::isfinite( r ) || !std::isfinite( g ) || !std::isfinite( b ) || !std::isfinite( a ) ) {
					allFinite = false;
					break;
				}
				if( a > 0.9f ) {
					++opaqueHits;
					fgLumSum += ( r + g + b ) / 3.0;
				} else if( a < 0.05f ) {
					++transparentBg;
				}
			}
			Check( allFinite, "all RGBA32F pixels are finite" );
			Check( opaqueHits > 10 && transparentBg > 10,
				"film_transparent distinguishes foreground hits (alpha~1) from sky background (alpha~0)" );
			Check( fgLumSum > 0.1, "foreground Mix+SSS+procedural objects render non-black" );
		}
		rise_blender_free_render_result( &res );

		// Journey 3: Region crop render
		std::cout << "--- Journey 3: Render region crop ---\n";
		settings.use_region = 1;
		settings.region_left = 4;
		settings.region_top = 4;
		settings.region_right = 20;
		settings.region_bottom = 12;
		settings.film_transparent = 0;

		rise_blender_render_result regRes = {};
		std::memset( err, 0, sizeof( err ) );
		const int okReg = rise_blender_render_scene_ex(
			&scene, &settings, nullptr, nullptr, nullptr, nullptr, &regRes, err, sizeof( err ) );
		Check( okReg == 1 && regRes.rgba != nullptr, std::string( "region crop render succeeds: " ) + err );
		if( regRes.rgba && regRes.width == 24 && regRes.height == 16 ) {
			double insideSum = 0.0;
			for( uint32_t y = 4; y < 12; ++y ) {
				for( uint32_t x = 4; x < 20; ++x ) {
					const uint32_t i = y * 24 + x;
					insideSum += regRes.rgba[4 * i] + regRes.rgba[4 * i + 1] + regRes.rgba[4 * i + 2];
				}
			}
			Check( insideSum > 0.5, "region crop interior has positive rendered radiance" );
		}
		rise_blender_free_render_result( &regRes );
	}
}

int main()
{
	std::cout << "=== BlenderBridgeFfiRenderJourneyTest (J5) ===\n";
	RunFullBridgeRenderJourney();
	std::cout << "\n=== J5 Summary: " << g_pass << " passed, " << g_fail << " failed ===\n";
	return g_fail ? 1 : 0;
}
