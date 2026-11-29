//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeViewportTest.cpp - ABI v27 contract test for the
//    interactive 3D Viewport session (`rise_blender_viewport_create`,
//    `rise_blender_viewport_render`, `rise_blender_viewport_destroy`).
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <atomic>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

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
	std::cout << "=== BlenderBridgeViewportTest (ABI v27) ===" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 27, "RISE_BLENDER_API_VERSION is 27" );
	Check( rise_blender_api_version() == 27, "rise_blender_api_version() == 27" );

	// Null-input guards
	char err[512] = { 0 };
	Check( rise_blender_viewport_create( 0, 0, err, sizeof( err ) ) == 0,
		"viewport_create rejects null inputs" );
	rise_blender_viewport_destroy( 0 );

	// Build a minimal scene with a bright red quad at y=0 and a point light
	rise_blender_camera cam;
	std::memset( &cam, 0, sizeof( cam ) );
	cam.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
	cam.location[0] = 0.0f; cam.location[1] = -4.0f; cam.location[2] = 0.0f;
	cam.forward[0] = 0.0f;  cam.forward[1] = 1.0f;   cam.forward[2] = 0.0f;
	cam.up[0] = 0.0f;       cam.up[1] = 0.0f;        cam.up[2] = 1.0f;
	cam.fov_y_radians = 0.9f;
	cam.width = 24;
	cam.height = 24;
	cam.pixel_aspect = 1.0f;

	rise_blender_painter red;
	std::memset( &red, 0, sizeof( red ) );
	red.name = "vp_red";
	red.kind = RISE_BLENDER_PAINTER_UNIFORM;
	red.color[0] = 0.85f; red.color[1] = 0.15f; red.color[2] = 0.1f;

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = "vp_mat";
	mat.model = RISE_BLENDER_MATERIAL_LAMBERT;
	mat.diffuse_painter_name = "vp_red";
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
	mesh.name = "vp_quad";
	mesh.vertices = verts; mesh.normals = norms; mesh.uvs = uvs;
	mesh.vertex_indices = idx; mesh.normal_indices = idx; mesh.uv_indices = idx;
	mesh.num_vertices = 4; mesh.num_normals = 4; mesh.num_uvs = 4; mesh.num_triangles = 2;
	mesh.double_sided = 1;

	rise_blender_object obj;
	std::memset( &obj, 0, sizeof( obj ) );
	obj.name = "vp_obj";
	obj.geometry_name = "vp_quad";
	obj.material_name = "vp_mat";
	obj.transform[0] = 1.0f; obj.transform[5] = 1.0f; obj.transform[10] = 1.0f; obj.transform[15] = 1.0f;
	obj.casts_shadows = 1; obj.receives_shadows = 1; obj.visible = 1;

	rise_blender_light light;
	std::memset( &light, 0, sizeof( light ) );
	light.name = "vp_light";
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
	settings.width = 24;
	settings.height = 24;
	settings.pixel_samples = 1;
	settings.light_samples = 1;
	settings.max_recursion = 2;

	rise_blender_viewport_session* session =
		rise_blender_viewport_create( &scene, &settings, err, sizeof( err ) );
	Check( session != 0, std::string( "viewport_create succeeded: " ) + err );

	if( session ) {
		// Frame 1: fast interactive drag pass looking at the quad
		rise_blender_render_result res1;
		std::memset( &res1, 0, sizeof( res1 ) );
		Check( rise_blender_viewport_render( session, &cam, 0, &res1, err, sizeof( err ) ) != 0,
			std::string( "viewport drag render succeeded: " ) + err );
		Check( res1.rgba != 0 && res1.width == 24 && res1.height == 24,
			"viewport drag produced 24x24 RGBA" );
		const size_t center = ( 12u * 24u + 12u ) * 4u;
		const float r1 = res1.rgba ? res1.rgba[center] : 0.0f;
		Check( r1 > 0.01f, "viewport drag center pixel sees lit red quad" );
		rise_blender_free_render_result( &res1 );

		// Frame 2: orbit camera away (looking -Y) with polish pass at different size
		rise_blender_camera cam2 = cam;
		cam2.forward[1] = -1.0f;
		cam2.width = 16;
		cam2.height = 16;
		rise_blender_render_result res2;
		std::memset( &res2, 0, sizeof( res2 ) );
		Check( rise_blender_viewport_render( session, &cam2, 1, &res2, err, sizeof( err ) ) != 0,
			std::string( "viewport polish render succeeded: " ) + err );
		Check( res2.rgba != 0 && res2.width == 16 && res2.height == 16,
			"viewport polish resized to 16x16 RGBA" );
		const size_t center2 = ( 8u * 16u + 8u ) * 4u;
		const float r2 = res2.rgba ? res2.rgba[center2] : 1.0f;
		Check( r2 < r1 * 0.5f, "orbiting camera away from quad changes center radiance" );
		rise_blender_free_render_result( &res2 );

		// Concurrency regression test: run viewport_render on one thread while
		// another thread runs rise_blender_render_scene with a named per-corner
		// mesh attribute (AddNamedCornerAttribute asserts g_renderParallelDepth == 0).
		const float attr_rgba[24] = {
			1.0f, 0.2f, 0.1f, 1.0f,  1.0f, 0.2f, 0.1f, 1.0f,  1.0f, 0.2f, 0.1f, 1.0f,
			1.0f, 0.2f, 0.1f, 1.0f,  1.0f, 0.2f, 0.1f, 1.0f,  1.0f, 0.2f, 0.1f, 1.0f
		};
		rise_blender_mesh_attribute attr;
		std::memset( &attr, 0, sizeof( attr ) );
		attr.name = "Col";
		attr.rgba = attr_rgba;
		attr.num_corners = 6;

		rise_blender_mesh mesh_with_attr = mesh;
		mesh_with_attr.named_attributes = &attr;
		mesh_with_attr.num_named_attributes = 1;

		rise_blender_scene final_scene = scene;
		final_scene.meshes = &mesh_with_attr;
		rise_blender_render_settings final_settings = settings;
		final_settings.width = 16;
		final_settings.height = 16;
		final_settings.pixel_samples = 2;
		final_settings.use_path_tracing = 1;

		std::atomic<bool> stop_vp( false );
		std::atomic<int> vp_unexpected_err( 0 );
		std::atomic<int> vp_frames( 0 );
		std::thread vp_thread( [&]() {
			char verr[256] = { 0 };
			while( !stop_vp.load( std::memory_order_relaxed ) ) {
				rise_blender_render_result vr;
				std::memset( &vr, 0, sizeof( vr ) );
				const int ok = rise_blender_viewport_render( session, &cam, 0, &vr, verr, sizeof( verr ) );
				if( ok ) {
					vp_frames.fetch_add( 1, std::memory_order_relaxed );
					rise_blender_free_render_result( &vr );
				} else if( std::strstr( verr, "engine busy" ) == 0 ) {
					vp_unexpected_err.fetch_add( 1, std::memory_order_relaxed );
				}
			}
		} );

		int final_ok_count = 0;
		for( int iter = 0; iter < 4; ++iter ) {
			char ferr[256] = { 0 };
			rise_blender_render_result fr;
			std::memset( &fr, 0, sizeof( fr ) );
			if( rise_blender_render_scene( &final_scene, &final_settings, 0, 0, 0, &fr, ferr, sizeof( ferr ) ) ) {
				++final_ok_count;
				rise_blender_free_render_result( &fr );
			}
		}
		stop_vp.store( true, std::memory_order_relaxed );
		vp_thread.join();

		Check( final_ok_count == 4, "all concurrent final renders with named attributes succeeded" );
		Check( vp_unexpected_err.load() == 0, "concurrent viewport renders had zero unexpected errors" );

		rise_blender_viewport_destroy( session );
	}

	std::cout << "Checks: " << g_checks << ", Failures: " << g_failures << std::endl;
	return g_failures == 0 ? 0 : 1;
}
