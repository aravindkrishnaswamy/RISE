//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeAOVTest.cpp - ABI v26 contract test for first-hit
//    AOV render passes (Depth, Normal, Albedo) via `settings.aov_mask`.
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstring>
#include <iostream>
#include <string>

#include "../src/Blender/native/rise_blender_bridge.cpp"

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

int main()
{
	std::cout << "=== BlenderBridgeAOVTest (ABI v26) ===" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 26, "RISE_BLENDER_API_VERSION is 26" );
	Check( rise_blender_api_version() == 26, "rise_blender_api_version() == 26" );

	// Build a minimal scene: a 2x2 red Lambert quad at y = 0 facing -Y,
	// viewed from (0, -4, 0) looking +Y, plus a white point light.
	rise_blender_camera cam;
	std::memset( &cam, 0, sizeof( cam ) );
	cam.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
	cam.location[0] = 0.0f; cam.location[1] = -4.0f; cam.location[2] = 0.0f;
	cam.forward[0] = 0.0f;  cam.forward[1] = 1.0f;   cam.forward[2] = 0.0f;
	cam.up[0] = 0.0f;       cam.up[1] = 0.0f;        cam.up[2] = 1.0f;
	cam.fov_y_radians = 0.9f;
	cam.width = 16;
	cam.height = 16;
	cam.pixel_aspect = 1.0f;

	rise_blender_painter red;
	std::memset( &red, 0, sizeof( red ) );
	red.name = "red_pnt";
	red.kind = RISE_BLENDER_PAINTER_UNIFORM;
	red.color[0] = 0.8f; red.color[1] = 0.2f; red.color[2] = 0.1f;

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = "red_mat";
	mat.model = RISE_BLENDER_MATERIAL_LAMBERT;
	mat.diffuse_painter_name = "red_pnt";
	mat.double_sided = 1;

	const float verts[12] = {
		-1.0f, 0.0f, -1.0f,
		 1.0f, 0.0f, -1.0f,
		 1.0f, 0.0f,  1.0f,
		-1.0f, 0.0f,  1.0f
	};
	const float norms[12] = {
		0.0f, -1.0f, 0.0f,
		0.0f, -1.0f, 0.0f,
		0.0f, -1.0f, 0.0f,
		0.0f, -1.0f, 0.0f
	};
	const float uvs[8] = { 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
	const uint32_t idx[6] = { 0, 1, 2, 0, 2, 3 };

	rise_blender_mesh mesh;
	std::memset( &mesh, 0, sizeof( mesh ) );
	mesh.name = "quad_mesh";
	mesh.vertices = verts; mesh.normals = norms; mesh.uvs = uvs;
	mesh.vertex_indices = idx; mesh.normal_indices = idx; mesh.uv_indices = idx;
	mesh.num_vertices = 4; mesh.num_normals = 4; mesh.num_uvs = 4; mesh.num_triangles = 2;
	mesh.double_sided = 1;

	rise_blender_object obj;
	std::memset( &obj, 0, sizeof( obj ) );
	obj.name = "quad_obj";
	obj.geometry_name = "quad_mesh";
	obj.material_name = "red_mat";
	obj.transform[0] = 1.0f; obj.transform[5] = 1.0f; obj.transform[10] = 1.0f; obj.transform[15] = 1.0f;
	obj.casts_shadows = 1; obj.receives_shadows = 1; obj.visible = 1;

	rise_blender_light light;
	std::memset( &light, 0, sizeof( light ) );
	light.name = "pt_light";
	light.type = RISE_BLENDER_LIGHT_POINT;
	light.color[0] = 1.0f; light.color[1] = 1.0f; light.color[2] = 1.0f;
	light.intensity = 100.0f;
	light.position[0] = 0.0f; light.position[1] = -3.0f; light.position[2] = 2.0f;

	rise_blender_scene scene;
	std::memset( &scene, 0, sizeof( scene ) );
	scene.camera = &cam;
	scene.painters = &red;   scene.num_painters = 1;
	scene.materials = &mat;  scene.num_materials = 1;
	scene.meshes = &mesh;    scene.num_meshes = 1;
	scene.objects = &obj;    scene.num_objects = 1;
	scene.lights = &light;   scene.num_lights = 1;

	rise_blender_render_settings settings;
	std::memset( &settings, 0, sizeof( settings ) );
	settings.width = 16;
	settings.height = 16;
	settings.pixel_samples = 2;
	settings.light_samples = 1;
	settings.max_recursion = 2;
	settings.rasterizer_kind = RISE_BLENDER_RASTERIZER_PT_PEL;
	settings.use_path_tracing = 1;
	settings.show_lights = 1;
	settings.aov_mask = RISE_BLENDER_AOV_DEPTH | RISE_BLENDER_AOV_NORMAL | RISE_BLENDER_AOV_ALBEDO;

	rise_blender_render_result res;
	std::memset( &res, 0, sizeof( res ) );
	char err[512] = { 0 };
	const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof( err ) );
	Check( ok != 0, std::string( "render with AOVs succeeded: " ) + err );
	Check( res.aov_depth != 0, "aov_depth populated" );
	Check( res.aov_normal != 0, "aov_normal populated" );
	Check( res.aov_albedo != 0, "aov_albedo populated" );

	if( res.aov_depth && res.aov_normal && res.aov_albedo ) {
		// Center pixel (8, 8) hits the quad at distance ~4.0, normal ~(0, -1, 0), albedo ~(0.8, 0.2, 0.1)
		const size_t center = 8u * 16u + 8u;
		Check( std::fabs( res.aov_depth[center] - 4.0f ) < 0.25f, "center depth ~ 4.0" );
		Check( res.aov_normal[center * 3 + 1] < -0.9f, "center normal faces -Y" );
		Check( res.aov_albedo[center * 3 + 0] > 0.6f && res.aov_albedo[center * 3 + 2] < 0.25f,
			"center albedo matches red quad" );

		// Corner pixel (0, 0) misses the quad -> depth == 1e10
		Check( res.aov_depth[0] >= 1.0e9f, "corner miss depth == 1e10" );
	}

	rise_blender_free_render_result( &res );
	Check( res.aov_depth == 0 && res.aov_normal == 0 && res.aov_albedo == 0,
		"free_render_result zeroes all AOV pointers" );

	// Verify aov_mask == 0 leaves all AOV pointers NULL
	settings.aov_mask = 0;
	std::memset( &res, 0, sizeof( res ) );
	const int ok2 = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof( err ) );
	Check( ok2 != 0, "render without AOVs succeeded" );
	Check( res.aov_depth == 0 && res.aov_normal == 0 && res.aov_albedo == 0,
		"aov_mask == 0 allocates no AOV buffers" );
	rise_blender_free_render_result( &res );

	std::cout << "Checks: " << g_checks << ", Failures: " << g_failures << std::endl;
	return g_failures == 0 ? 0 : 1;
}
