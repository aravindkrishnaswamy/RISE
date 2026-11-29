//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeViewportTest.cpp - ABI v27/v28 contract test for the
//    interactive 3D Viewport session (`rise_blender_viewport_create`,
//    `rise_blender_viewport_render`, `rise_blender_viewport_destroy`, and
//    the v28 in-place `rise_blender_viewport_set_object_transforms`).
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <atomic>
#include <cmath>
#include <cstring>
#include <chrono>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <condition_variable>
#include <filesystem>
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
	std::cout << "=== BlenderBridgeViewportTest (ABI v28) ===" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == 28, "rise_blender_api_version() == 28" );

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

		// ABI v28: move the quad in place.  Translating it 5 units along +X
		// takes it out of the camera's view, so the centre pixel goes dark;
		// moving it back restores it -- with no re-create in between.
		{
			const char* names[1] = { "vp_obj" };
			float moved[16] = {
				1.0f, 0.0f, 0.0f, 5.0f,
				0.0f, 1.0f, 0.0f, 0.0f,
				0.0f, 0.0f, 1.0f, 0.0f,
				0.0f, 0.0f, 0.0f, 1.0f
			};
			Check( rise_blender_viewport_set_object_transforms( session, names, moved, 1, err, sizeof( err ) ) != 0,
				std::string( "set_object_transforms moves a known object: " ) + err );
			rise_blender_render_result res3;
			std::memset( &res3, 0, sizeof( res3 ) );
			Check( rise_blender_viewport_render( session, &cam, 0, &res3, err, sizeof( err ) ) != 0,
				std::string( "render after move succeeded: " ) + err );
			const float r3 = res3.rgba ? res3.rgba[center] : 1.0f;
			Check( r3 < r1 * 0.5f, "moved quad leaves the centre pixel (TLAS rebuilt from the new transform)" );
			rise_blender_free_render_result( &res3 );

			// All-or-nothing: an unknown name fails and moves nothing.
			const char* bad_names[2] = { "vp_obj", "no_such_object" };
			float back_and_bad[32] = {
				1.0f, 0.0f, 0.0f, 0.0f,  0.0f, 1.0f, 0.0f, 0.0f,  0.0f, 0.0f, 1.0f, 0.0f,  0.0f, 0.0f, 0.0f, 1.0f,
				1.0f, 0.0f, 0.0f, 0.0f,  0.0f, 1.0f, 0.0f, 0.0f,  0.0f, 0.0f, 1.0f, 0.0f,  0.0f, 0.0f, 0.0f, 1.0f
			};
			Check( rise_blender_viewport_set_object_transforms( session, bad_names, back_and_bad, 2, err, sizeof( err ) ) == 0,
				"set_object_transforms rejects an unknown object name" );
			Check( std::strstr( err, "no_such_object" ) != 0, "the error names the unknown object" );
			rise_blender_render_result res4;
			std::memset( &res4, 0, sizeof( res4 ) );
			(void)rise_blender_viewport_render( session, &cam, 0, &res4, err, sizeof( err ) );
			const float r4 = res4.rgba ? res4.rgba[center] : 1.0f;
			Check( r4 < r1 * 0.5f, "a rejected batch leaves the first object where it was" );
			rise_blender_free_render_result( &res4 );

			// Non-finite matrices are refused.
			float nan_matrix[16];
			std::memcpy( nan_matrix, back_and_bad, sizeof( nan_matrix ) );
			nan_matrix[3] = std::numeric_limits<float>::quiet_NaN();	// HYGIENE-OK: input-validation probe, the bridge must reject it
			Check( rise_blender_viewport_set_object_transforms( session, names, nan_matrix, 1, err, sizeof( err ) ) == 0,
				"set_object_transforms rejects a non-finite matrix" );

			Check( rise_blender_viewport_set_object_transforms( session, names, back_and_bad, 1, err, sizeof( err ) ) != 0,
				std::string( "moving the quad back succeeds: " ) + err );
			rise_blender_render_result res5;
			std::memset( &res5, 0, sizeof( res5 ) );
			(void)rise_blender_viewport_render( session, &cam, 0, &res5, err, sizeof( err ) );
			const float r5 = res5.rgba ? res5.rgba[center] : 0.0f;
			// The viewport frame is deterministic for a given scene and view
			// (measured: r5 == r1 bit for bit), so moving back must restore it.
			Check( r1 > 0.0f && std::fabs( r5 - r1 ) <= 1e-4f * r1, "moving back restores the centre pixel" );
			rise_blender_free_render_result( &res5 );

			Check( rise_blender_viewport_set_object_transforms( session, names, 0, 1, err, sizeof( err ) ) == 0,
				"set_object_transforms rejects null matrices" );
			Check( rise_blender_viewport_set_object_transforms( session, names, moved, 0, err, sizeof( err ) ) != 0,
				"an empty batch is a successful no-op" );
		}

		// ABI v28: moving an EMISSIVE object bumps the light topology
		// generation (its luminary area/position changed), so the next
		// attach rebuilds the light sampler; a non-emissive move does not.
		{
			rise_blender_painter glow;
			std::memset( &glow, 0, sizeof( glow ) );
			glow.name = "vp_glow"; glow.kind = RISE_BLENDER_PAINTER_UNIFORM;
			glow.color[0] = glow.color[1] = glow.color[2] = 2.0f;
			rise_blender_painter both[2] = { red, glow };
			rise_blender_material lamp = mat;
			lamp.name = "vp_lamp";
			lamp.emission_painter_name = "vp_glow";
			rise_blender_material mats[2] = { mat, lamp };
			rise_blender_object emitter = obj;
			emitter.name = "vp_emitter";
			emitter.material_name = "vp_lamp";
			rise_blender_object objs[2] = { obj, emitter };
			rise_blender_scene lit = scene;
			lit.painters = both; lit.num_painters = 2;
			lit.materials = mats; lit.num_materials = 2;
			lit.objects = objs; lit.num_objects = 2;
			rise_blender_viewport_session* lit_session = rise_blender_viewport_create( &lit, &settings, err, sizeof( err ) );
			Check( lit_session != 0, std::string( "emitter viewport_create succeeded: " ) + err );
			if( lit_session ) {
				RISE::Implementation::Scene* concrete = dynamic_cast<RISE::Implementation::Scene*>( lit_session->job->GetScene() );
				Check( concrete != 0, "the session scene is a concrete Scene" );
				const float shifted[16] = { 1, 0, 0, 0.5f,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
				const char* plain_name[1] = { "vp_obj" };
				const char* emitter_name[1] = { "vp_emitter" };
				const unsigned long long g0 = concrete ? concrete->GetLightTopologyGeneration() : 0;
				Check( rise_blender_viewport_set_object_transforms( lit_session, plain_name, shifted, 1, err, sizeof( err ) ) != 0, "move the plain quad" );
				const unsigned long long g1 = concrete ? concrete->GetLightTopologyGeneration() : 0;
				Check( g1 == g0, "a non-emissive move leaves the light generation alone" );
				Check( rise_blender_viewport_set_object_transforms( lit_session, emitter_name, shifted, 1, err, sizeof( err ) ) != 0, "move the emitter" );
				const unsigned long long g2 = concrete ? concrete->GetLightTopologyGeneration() : 0;
				Check( g2 > g1, "an emissive move bumps the light generation" );
				rise_blender_viewport_destroy( lit_session );
			}
		}

		// Deferred destroy while the engine is held: the session must be
		// deleted by the holder on its way out, not stranded until the next
		// bridge call.  Hold the engine on another thread with a final render,
		// destroy a second session from here mid-render, then check the
		// deferral queue is empty as soon as that render returns.
		{
			rise_blender_viewport_session* doomed =
				rise_blender_viewport_create( &scene, &settings, err, sizeof( err ) );
			Check( doomed != 0, std::string( "second viewport_create succeeded: " ) + err );
			rise_blender_render_settings slow = settings;
			slow.width = 96;
			slow.height = 96;
			slow.pixel_samples = 64;
			slow.use_path_tracing = 1;
			rise_blender_camera slow_cam = cam;
			slow_cam.width = 96;
			slow_cam.height = 96;
			rise_blender_scene slow_scene = scene;
			slow_scene.camera = &slow_cam;
			std::atomic<bool> started( false );
			std::thread holder( [&]() {
				char herr[256] = { 0 };
				rise_blender_render_result hr;
				std::memset( &hr, 0, sizeof( hr ) );
				started.store( true );
				if( rise_blender_render_scene( &slow_scene, &slow, 0, 0, 0, &hr, herr, sizeof( herr ) ) ) {
					rise_blender_free_render_result( &hr );
				}
			} );
			while( !started.load() ) {
				std::this_thread::yield();
			}
			// Wait until the holder really owns the engine lock.
			for( int spin = 0; spin < 20000; ++spin ) {
				std::unique_lock<std::mutex> probe( g_bridge_engine_mutex, std::try_to_lock );
				if( !probe.owns_lock() ) {
					break;
				}
				probe.unlock();
				std::this_thread::sleep_for( std::chrono::microseconds( 50 ) );
			}
			if( doomed ) {
				rise_blender_viewport_destroy( doomed );
			}
			holder.join();
			size_t still_queued = 0;
			{
				std::lock_guard<std::mutex> defer_lock( g_deferred_viewport_destroy_mutex );
				still_queued = g_deferred_viewport_destroys.size();
			}
			Check( still_queued == 0, "a destroy deferred by a running render is drained when that render ends" );
		}

		// The same, deterministically: hold the engine lock from a helper
		// thread the test controls, so the destroy MUST be deferred (the
		// render-based check above passes trivially if the destroy happens
		// to run while no render holds the lock).
		{
			rise_blender_viewport_session* doomed =
				rise_blender_viewport_create( &scene, &settings, err, sizeof( err ) );
			Check( doomed != 0, std::string( "third viewport_create succeeded: " ) + err );
			std::mutex gate_mutex;
			std::condition_variable gate;
			bool held = false, release = false;
			std::thread holder( [&]() {
				std::unique_lock<std::mutex> engine( g_bridge_engine_mutex );
				{
					std::lock_guard<std::mutex> g( gate_mutex );
					held = true;
				}
				gate.notify_all();
				{
					std::unique_lock<std::mutex> g( gate_mutex );
					gate.wait( g, [&] { return release; } );
				}
				release_engine_lock_draining( engine );
			} );
			{
				std::unique_lock<std::mutex> g( gate_mutex );
				gate.wait( g, [&] { return held; } );
			}
			if( doomed ) {
				rise_blender_viewport_destroy( doomed );
			}
			size_t queued = 0;
			{
				std::lock_guard<std::mutex> defer_lock( g_deferred_viewport_destroy_mutex );
				queued = g_deferred_viewport_destroys.size();
			}
			Check( queued == 1, "a destroy while another thread holds the engine is deferred (queued), not run" );
			{
				std::lock_guard<std::mutex> g( gate_mutex );
				release = true;
			}
			gate.notify_all();
			holder.join();
			{
				std::lock_guard<std::mutex> defer_lock( g_deferred_viewport_destroy_mutex );
				queued = g_deferred_viewport_destroys.size();
			}
			Check( queued == 0, "the holder's release drains the deferred destroy" );
		}

		// While anything else holds the engine, an in-place move reports
		// busy and changes nothing; a .RISEscene export WAITS for the holder
		// (it blocks, by design) and then succeeds.
		{
			std::mutex gate_mutex;
			std::condition_variable gate;
			bool held = false, release = false;
			std::thread holder( [&]() {
				std::unique_lock<std::mutex> engine( g_bridge_engine_mutex );
				{
					std::lock_guard<std::mutex> g( gate_mutex );
					held = true;
				}
				gate.notify_all();
				std::unique_lock<std::mutex> g( gate_mutex );
				gate.wait( g, [&] { return release; } );
				g.unlock();
				release_engine_lock_draining( engine );
			} );
			{
				std::unique_lock<std::mutex> g( gate_mutex );
				gate.wait( g, [&] { return held; } );
			}
			const char* names[1] = { "vp_obj" };
			const float identity[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
			char berr[512] = { 0 };
			Check( rise_blender_viewport_set_object_transforms( session, names, identity, 1, berr, sizeof( berr ) ) == 0 &&
				std::strstr( berr, "busy" ) != 0,
				std::string( "set_object_transforms reports busy while another call holds the engine: " ) + berr );

			std::atomic<bool> exported( false );
			std::atomic<int> export_ok( -1 );
			const std::filesystem::path export_dir = std::filesystem::temp_directory_path() /
				( "rise_viewport_test_wait_" + std::to_string( SceneTextRecorder::ProcessId() ) );
			std::error_code ec;
			std::filesystem::remove_all( export_dir, ec );
			std::filesystem::create_directories( export_dir, ec );
			const std::string export_path = ( export_dir / "wait.RISEscene" ).string();
			std::thread exporter( [&]() {
				char eerr[1024] = { 0 }, ew[8192] = { 0 };
				export_ok = rise_blender_export_scene( &scene, &settings, export_path.c_str(), ew, sizeof( ew ), eerr, sizeof( eerr ) );
				exported = true;
			} );
			std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
			Check( !exported.load(), "an export waits while another call holds the engine" );
			{
				std::lock_guard<std::mutex> g( gate_mutex );
				release = true;
			}
			gate.notify_all();
			holder.join();
			exporter.join();
			Check( export_ok.load() == 1, "...and succeeds once the engine is free" );
			std::filesystem::remove_all( export_dir, ec );
		}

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
