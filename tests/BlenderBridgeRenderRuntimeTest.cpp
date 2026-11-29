//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeRenderRuntimeTest.cpp
//  Consolidated Blender bridge runtime, alpha, mix/attr/AO, tangent, shader-direction, and lobe tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cmath>
#include <thread>
#include <stdexcept>
#include <memory>
#include <chrono>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
#include "../src/Blender/native/rise_blender_bridge.cpp"
#include "../src/Library/Interfaces/IRasterizerOutput.h"
#include "../src/Library/Interfaces/IRasterImage.h"
#include "../src/Library/Rendering/FilteredFilm.h"
#include "../src/Library/Rendering/SplatFilm.h"
#include "../src/Library/Sampling/BoxPixelFilter.h"
#include "../src/Library/Sampling/MitchellNetravaliPixelFilter.h"
#include "../src/Library/Utilities/Reference.h"
#include "../src/Library/Utilities/Color/Color.h"
#include <limits>
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Interfaces/IGeometryManager.h"
#include "../src/Library/Interfaces/ITriangleMeshGeometry.h"
#include "../src/Library/Materials/MixMaterial.h"
#include <filesystem>
#include <fstream>
#ifdef _WIN32
#include <process.h>
inline int RiseTestPid() { return _getpid(); }
#else
#include <unistd.h>
inline int RiseTestPid() { return static_cast<int>( ::getpid() ); }
#endif
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IObjectPriv.h"
#include "../src/Library/Intersection/RayIntersection.h"
#include "../src/Library/Materials/CoatedBRDF.h"
#include "../src/Library/Interfaces/IModifierManager.h"
#include "../src/Library/Modifiers/ModifierFrame.h"
#include "../src/Library/Utilities/MicrofacetUtils.h"
#include "../src/Library/Geometry/SphereGeometry.h"
#include "../src/Library/Objects/CSGObject.h"
#include <cfloat>
#include <sstream>
#include "../src/Library/Utilities/Math3D/Math3D.h"
#include "../src/Library/Utilities/math_utils.h"
#include "../src/Library/Utilities/Ray.h"
#include "../src/Library/Utilities/OrthonormalBasis3D.h"
#include "../src/Library/Utilities/Color/ColorMath.h"
#include "../src/Library/Utilities/RandomNumbers.h"
#include "../src/Library/Utilities/IndependentSampler.h"
#include "../src/Library/Intersection/RayIntersectionGeometric.h"
#include "../src/Library/Interfaces/IBSDF.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Painters/UniformScalarPainter.h"
#include "../src/Library/Painters/RGBScalarPainter.h"
#include "../src/Library/Utilities/MicrofacetEnergyLUT.h"
#include "../src/Library/Materials/OrenNayarBRDF.h"
#include "../src/Library/Materials/OrenNayarSPF.h"
#include "../src/Library/Materials/OrenNayarMaterial.h"
#include "../src/Library/Materials/GGXBRDF.h"
#include "../src/Library/Materials/GGXSPF.h"
#include "../src/Library/Materials/GGXMaterial.h"
#include "../src/Library/Objects/SnapshotLeafClone.h"
#include "../src/Library/Job.h"
#include "TestStubObject.h"
#include "TestTempDir.h"

// ============================================================================
//  Sub-suite: BlenderBridgeAlphaTest (from BlenderBridgeAlphaTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeAlphaTest {
// DL-214: bridge alpha material coverage works under legacy and modern integrators.
// The real bridge producer functions are included below; no warning replicas.


// The unit under test.  See the banner for why this is a .cpp include.


static int g_checks   = 0;
static int g_failures = 0;

static void Check( const bool ok, const std::string& what )
{
	++g_checks;
	if( ok && std::getenv("RISE_RED_PROVE_MARKER") ) std::cout << "PASS: " << what << std::endl;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << std::endl;
	}
}

namespace {

void TestOutputBufferSizing()
{
	// Arithmetic-only large cases: never allocate these images.
	if( sizeof(size_t) > sizeof(uint32_t) ) {
		const auto boundary = checked_rgba_storage<float>( 32768, 32768 );
		Check( boundary.values == (std::uint64_t{1} << 32) &&
			boundary.bytes == (std::uint64_t{1} << 34),
			"BlenderBufferSize: 32768 squared RGBA storage does not wrap its channel count" );
		const auto larger = checked_rgba_storage<float>( 65535, 65535 );
		const auto preview = checked_rgba_storage<unsigned short>( 65535, 65535 );
		constexpr std::uint64_t values = 65535ULL * 65535ULL * 4ULL;
		const size_t last = rgba_value_offset( 65534, 65534, 65535 );
		Check( larger.values == values && preview.values == values &&
			last == values - 4 && last > std::numeric_limits<uint32_t>::max(),
			"BlenderBufferSize: final and preview indices preserve offsets above UINT_MAX" );
	} else {
		bool rejected = false;
		try { checked_rgba_storage<float>( 32768, 32768 ); }
		catch( const std::length_error& ) { rejected = true; }
		Check( rejected, "BlenderBufferSize: 32-bit hosts reject unrepresentable storage" );
	}
	bool rejected = false;
	try { checked_rgba_storage<float>( UINT32_MAX, UINT32_MAX ); }
	catch( const std::length_error& ) { rejected = true; }
	Check( rejected, "BlenderBufferSize: native byte/container overflow is rejected before allocation" );
	Check( !valid_image_region(2, 2, 1, 0, 0, 1) && !valid_image_region(2, 2, 0, 1, 1, 0) &&
		!valid_image_region(2, 2, 0, 0, 2, 1) && !valid_image_region(2, 2, 0, 0, 1, 2),
		"BlenderBufferSize: inverted and out-of-bounds rectangles are rejected" );

	struct Preview
	{
		std::vector<unsigned short> pixels;
		unsigned int calls = 0;
		bool dimensions = false;
	} preview;
	const auto capture = []( void* user, const unsigned short* pixels,
		uint32_t width, uint32_t height, uint32_t fullWidth, uint32_t fullHeight,
		uint32_t top, uint32_t left ) -> int {
		auto& observed = *static_cast<Preview*>( user );
		++observed.calls;
		observed.dimensions = width == 1 && height == 2 && fullWidth == 2 && fullHeight == 2 &&
			top == 0 && left == 1;
		const auto layout = checked_rgba_storage<unsigned short>( width, height );
		observed.pixels.assign( pixels, pixels + layout.values );
		return 1;
	};
	MemoryRasterizerOutput output( capture, &preview );
	const unsigned short image16[16] = {
		0, 0, 0, 65535, 100, 200, 300, 400,
		0, 0, 0, 65535, 500, 600, 700, 800
	};
	output.OutputImageRGBA16( image16, 2, 2, 0, 1, 1, 1 );
	rise_blender_render_result result{};
	const bool copied16 = output.CopyToResult( result );
	Check( copied16 && result.width == 2 && result.height == 2 &&
		result.rgba[4] == float(100) / 65535.0f && result.rgba[15] == float(800) / 65535.0f &&
		preview.calls == 1 && preview.dimensions && preview.pixels ==
			std::vector<unsigned short>({100, 200, 300, 400, 500, 600, 700, 800}),
		"BlenderBufferSize: legacy receiver and packed preview preserve rectangle channels" );
	rise_blender_free_render_result( &result );
	const float image32[16] = {
		0, 0, 0, 1, -1, 0.25f, 2, 1,
		0, 0, 0, 1, 0.5f, 0.75f, 0.125f, 0.5f
	};
	output.OutputImageRGBA32F( image32, 2, 2, 0, 1, 1, 1 );
	const bool copied32 = output.CopyToResult( result );
	Check( copied32 && result.rgba[4] == -1 && result.rgba[6] == 2 && result.rgba[15] == 0.5f &&
		preview.calls == 2 && preview.dimensions && preview.pixels ==
			std::vector<unsigned short>({0, 16384, 65535, 65535, 32768, 49151, 8192, 32768}),
		"BlenderBufferSize: float receiver retains HDR while preview clamps and packs its region" );
	rise_blender_free_render_result( &result );
	float nonfinite[16];
	std::memcpy( nonfinite, image32, sizeof(nonfinite) );
	const std::uint32_t nonfiniteBits[] = { 0x7fc00001U, 0x7f800000U, 0xff800000U };
	std::memcpy( nonfinite + 4, nonfiniteBits, sizeof(nonfiniteBits) );
	output.OutputImageRGBA32F( nonfinite, 2, 2, 0, 1, 1, 1 );
	const bool copiedNonfinite = output.CopyToResult( result );
	Check( copiedNonfinite && std::memcmp(result.rgba + 4, nonfiniteBits, sizeof(nonfiniteBits)) == 0 &&
		preview.calls == 3 && preview.pixels ==
			std::vector<unsigned short>({0, 65535, 0, 65535, 32768, 49151, 8192, 32768}),
		"BlenderBufferSize: preview bounds NaN and infinities while final float samples retain their bits" );
	rise_blender_free_render_result( &result );
	output.OutputImageRGBA32F( image32, 2, 2, 0, 0, UINT32_MAX, UINT32_MAX );
	output.OutputImageRGBA16( image16, 2, 2, 1, 1, 0, 0 );
	Check( preview.calls == 3 && output.CopyToResult(result) &&
		std::memcmp(result.rgba + 4, nonfiniteBits, sizeof(nonfiniteBits)) == 0,
		"BlenderBufferSize: invalid receiver rectangles neither invoke preview nor corrupt the image" );
	rise_blender_free_render_result( &result );
}

void TestExportCallbackFailure()
{
	struct State
	{
		rise_blender_camera camera{};
		rise_blender_painter painter{};
		rise_blender_material material{};
		rise_blender_mesh mesh{};
		rise_blender_object object{};
		rise_blender_scene scene{};
		rise_blender_render_settings settings{};
		rise_blender_render_result result{};
		float vertices[9] = {-10,-10,0, 10,-10,0, 0,10,0};
		uint32_t indices[3] = {0,1,2};
		char error[1024]{};
		std::atomic<bool> failCallback{true};
		std::atomic<unsigned int> failureCalls{0};
		std::atomic<unsigned int> healthyCalls{0};
		std::atomic<bool> sawCompleteRegion{false};
		std::atomic<bool> done{false};
		bool escaped = false;
		bool failedReturn = false;
		bool originalCause = false;
		bool clearedResult = false;
		bool healthyRetry = false;
		State()
		{
			camera.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
			camera.location[2] = 3;
			camera.forward[2] = -1;
			camera.up[1] = 1;
			camera.fov_y_radians = 0.7f;
			camera.width = camera.height = 2;
			camera.pixel_aspect = 1;
			painter.name = "bridge_callback_fixture_color";
			painter.kind = RISE_BLENDER_PAINTER_UNIFORM;
			painter.color_space = RISE_BLENDER_COLOR_LINEAR;
			painter.color[0] = 0.2f; painter.color[1] = 0.4f; painter.color[2] = 0.6f;
			material.name = "bridge_callback_fixture_material";
			material.model = RISE_BLENDER_MATERIAL_LAMBERT;
			material.diffuse_painter_name = painter.name;
			material.emission_painter_name = painter.name;
			mesh.name = "bridge_callback_fixture_mesh";
			mesh.vertices = vertices;
			mesh.vertex_indices = indices;
			mesh.num_vertices = 3; mesh.num_triangles = 1;
			mesh.use_face_normals = 1;
			mesh.double_sided = 1;
			object.name = "bridge_callback_fixture_object";
			object.geometry_name = mesh.name;
			object.material_name = material.name;
			object.visible = 1;
			for( unsigned int i = 0; i < 16; ++i ) object.transform[i] = i % 5 == 0 ? 1.0f : 0.0f;
			scene.camera = &camera;
			scene.painters = &painter; scene.num_painters = 1;
			scene.materials = &material; scene.num_materials = 1;
			scene.meshes = &mesh; scene.num_meshes = 1;
			scene.objects = &object; scene.num_objects = 1;
			settings.width = settings.height = 2;
			settings.pixel_samples = settings.light_samples = settings.max_recursion = 1;
			settings.show_lights = 1;
			settings.rasterizer_kind = RISE_BLENDER_RASTERIZER_PT_PEL;
			settings.pixel_filter = RISE_BLENDER_PIXEL_FILTER_NONE;
		}
		~State() { rise_blender_free_render_result( &result ); }
	};
	auto state = std::make_shared<State>();
	// The worker and C callback own/use only heap state. A broken exception
	// cleanup can time out normally without a dangling stack pointer.
	std::thread worker( [state] {
		const auto callback = []( void* user, const unsigned short* pixels,
			uint32_t width, uint32_t height, uint32_t fullWidth, uint32_t fullHeight,
			uint32_t top, uint32_t left ) -> int {
			auto& current = *static_cast<State*>( user );
			if( current.failCallback.load() ) {
				++current.failureCalls;
				throw std::runtime_error( "bridge callback fixture failure" );
			}
			++current.healthyCalls;
			if( pixels && width == 2 && height == 2 && fullWidth == 2 && fullHeight == 2 && top == 0 && left == 0 )
				current.sawCompleteRegion.store( true );
			return 1;
		};
		try {
			int returned = -1;
			try {
				returned = rise_blender_render_scene( &state->scene, &state->settings, nullptr,
					callback, state.get(), &state->result, state->error, sizeof(state->error) );
			} catch( ... ) {
				state->escaped = true;
			}
			state->failedReturn = returned == 0;
			state->originalCause = std::strstr( state->error, "bridge callback fixture failure" ) != nullptr;
			state->clearedResult = state->result.rgba == nullptr && state->result.width == 0 &&
				state->result.height == 0 && state->result.warnings[0] == 0;
			rise_blender_free_render_result( &state->result );
			state->failCallback.store( false );
			returned = rise_blender_render_scene( &state->scene, &state->settings, nullptr,
				callback, state.get(), &state->result, state->error, sizeof(state->error) );
			bool complete = returned == 1 && state->result.rgba && state->result.width == 2 &&
				state->result.height == 2 && state->error[0] == 0 && state->result.warnings[0] == 0;
			for( unsigned int i = 0; i < 4 && complete; ++i ) {
				const float* pixel = state->result.rgba + i * 4;
				complete &= pixel[0] > 0 && pixel[1] > pixel[0] && pixel[2] > pixel[1] &&
					std::isfinite(pixel[0]) && std::isfinite(pixel[1]) && std::isfinite(pixel[2]) &&
					std::isfinite(pixel[3]);
			}
			state->healthyRetry = complete && state->healthyCalls.load() > 0 && state->sawCompleteRegion.load();
			rise_blender_free_render_result( &state->result );
		} catch( ... ) {
			state->escaped = true;
		}
		state->done.store( true, std::memory_order_release );
	} );
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while( !state->done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline )
		std::this_thread::sleep_for( std::chrono::milliseconds(1) );
	const bool completed = state->done.load( std::memory_order_acquire );
	if( completed ) worker.join();
	else worker.detach(); // RED only; its capture owns every input/output object.
	Check( completed, "BlenderExportFailure: failing and healthy four-pixel renders complete within deadline" );
	Check( completed && !state->escaped && state->failureCalls.load() > 0 && state->failedReturn && state->originalCause,
		"BlenderExportFailure: C export contains callback exception and reports its original cause" );
	Check( completed && state->clearedResult,
		"BlenderExportFailure: failed C export clears its result buffer, dimensions and warnings" );
	Check( completed && state->healthyRetry,
		"BlenderExportFailure: healthy C export retry delivers all four emissive pixels and complete preview" );
	// A stuck render can own global pool workers. Do not let static pool
	// destruction turn the deadline's normal assertion failure into a hang.
	// All Check failures above use std::endl, so diagnostics are flushed.
	if( !completed ) std::_Exit(1); // RED only; GREEN joins and cleans up normally.
}

//! Row-major (Blender mathutils convention) identity + translation,
//! matching `blender_matrix_to_rise_matrix`'s own documented layout.
void IdentityTranslate( float out[16], const float tx, const float ty, const float tz )
{
	const float m[16] = {
		1,0,0,tx,
		0,1,0,ty,
		0,0,1,tz,
		0,0,0,1
	};
	std::memcpy( out, m, sizeof(m) );
}

class CapturingRasterizerOutput
	: public virtual RISE::IRasterizerOutput
	, public virtual RISE::Implementation::Reference
{
public:
	std::vector<RISE::RISEColor> pixels;
	unsigned int width;
	unsigned int height;

	CapturingRasterizerOutput() : width(0), height(0) {}

protected:
	virtual ~CapturingRasterizerOutput() {}

public:
	virtual void OutputIntermediateImage( const RISE::IRasterImage&, const RISE::Rect* ) {}

	virtual void OutputImage( const RISE::IRasterImage& image, const RISE::Rect*, const unsigned int )
	{
		width = image.GetWidth();
		height = image.GetHeight();
		pixels.resize( width * height );
		for( unsigned int y = 0; y < height; y++ ) {
			for( unsigned int x = 0; x < width; x++ ) {
				pixels[y * width + x] = image.GetPEL( x, y );
			}
		}
	}
};

//! Mean RGB over the given column range [xLo, xHi) across all rows.
void ColumnMean( const CapturingRasterizerOutput& cap, unsigned int xLo, unsigned int xHi, double outRGB[3] )
{
	double sum[3] = { 0, 0, 0 };
	unsigned int n = 0;
	for( unsigned int y = 0; y < cap.height; y++ ) {
		for( unsigned int x = xLo; x < xHi && x < cap.width; x++ ) {
			const RISE::RISEColor& c = cap.pixels[y * cap.width + x];
			sum[0] += c.base.r; sum[1] += c.base.g; sum[2] += c.base.b;
			++n;
		}
	}
	outRGB[0] = n ? sum[0] / n : -1.0;
	outRGB[1] = n ? sum[1] / n : -1.0;
	outRGB[2] = n ? sum[2] / n : -1.0;
}

//! Builds the two-card-over-a-backdrop scene and renders it under
//! `rasterizerKind`.  Returns false (via `ok`) on any setup/render
//! failure; `warnings` receives the render's non-fatal diagnostics
//! (DL-193's integrator-compatibility warning lands here).  `*outCap`
//! receives a NEW, addref'd `CapturingRasterizerOutput*` on success
//! (ref-counted -- protected dtor -- so the caller must `safe_release`
//! it); left at 0 on failure.
bool RenderTwoCardScene(
	const uint32_t rasterizerKind,
	CapturingRasterizerOutput** outCap,
	std::vector<std::string>& warningsOut,
	std::string& errorOut
	)
{
	char err[512];
	warningsOut.clear();

	RISE::IJobPriv* job = 0;
	if( !RISE::RISE_CreateJobPriv( &job ) || !job ) {
		errorOut = "job creation failed";
		return false;
	}
	job->SetPrimaryAcceleration( true, false, 4, 32 );

	rise_blender_camera camera;
	std::memset( &camera, 0, sizeof(camera) );
	camera.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
	camera.location[0] = 0; camera.location[1] = 0; camera.location[2] = 5;
	camera.forward[0] = 0; camera.forward[1] = 0; camera.forward[2] = -1;
	camera.up[0] = 0; camera.up[1] = 1; camera.up[2] = 0;
	camera.fov_y_radians = 50.0f * 3.14159265f / 180.0f;
	camera.width = 64;
	camera.height = 32;
	camera.pixel_aspect = 1.0f;

	if( !configure_camera( *job, camera, err, sizeof(err) ) ) {
		errorOut = std::string( "configure_camera: " ) + err;
		RISE::safe_release( job );
		return false;
	}

	// Backdrop: a wide, thin, bright-green EMISSIVE box far behind
	// both cards.
	double green[3]  = { 0.05, 0.9, 0.05 };
	double blue[3]   = { 0.05, 0.05, 0.9 };
	double dark[3]   = { 0.02, 0.02, 0.02 };
	job->AddUniformColorPainter( "pnt_backdrop_emit", green, "Rec709RGB_Linear" );
	job->AddUniformColorPainter( "pnt_card_emit",     blue,  "Rec709RGB_Linear" );
	job->AddUniformColorPainter( "pnt_dark",          dark,  "Rec709RGB_Linear" );

	if( !job->AddBoxGeometry( "geom_backdrop", 20.0, 10.0, 0.2 ) ||
	    !job->AddBoxGeometry( "geom_card", 2.0, 4.0, 0.2 ) )
	{
		errorOut = "geometry creation failed";
		RISE::safe_release( job );
		return false;
	}

	rise_blender_material backdropMat;
	std::memset( &backdropMat, 0, sizeof(backdropMat) );
	backdropMat.name = "mat_backdrop";
	backdropMat.model = RISE_BLENDER_MATERIAL_LAMBERT;
	backdropMat.double_sided = 1;
	backdropMat.diffuse_painter_name = "pnt_dark";
	backdropMat.emission_painter_name = "pnt_backdrop_emit";
	backdropMat.emissive_scale = 1.0;
	if( !add_material( *job, backdropMat, err, sizeof(err) ) ) {
		errorOut = std::string( "backdrop material: " ) + err;
		RISE::safe_release( job );
		return false;
	}

	// Two identical card materials, differing only in alpha.
	rise_blender_material cardLeft;
	std::memset( &cardLeft, 0, sizeof(cardLeft) );
	cardLeft.name = "mat_card_left";
	cardLeft.model = RISE_BLENDER_MATERIAL_LAMBERT;
	cardLeft.double_sided = 1;
	cardLeft.diffuse_painter_name = "pnt_dark";
	cardLeft.emission_painter_name = "pnt_card_emit";
	cardLeft.emissive_scale = 1.0;
	cardLeft.alpha_mode = RISE_BLENDER_ALPHA_CLIP;
	cardLeft.alpha = 0.0;             // below threshold -> CUT (backdrop shows through)
	cardLeft.alpha_threshold = 0.5;
	if( !add_material( *job, cardLeft, err, sizeof(err) ) ) {
		errorOut = std::string( "left card material: " ) + err;
		RISE::safe_release( job );
		return false;
	}

	rise_blender_material cardRight = cardLeft;
	cardRight.name = "mat_card_right";
	cardRight.alpha = 1.0;            // at/above threshold -> KEPT (opaque)
	if( !add_material( *job, cardRight, err, sizeof(err) ) ) {
		errorOut = std::string( "right card material: " ) + err;
		RISE::safe_release( job );
		return false;
	}

	rise_blender_object backdropObj;
	std::memset( &backdropObj, 0, sizeof(backdropObj) );
	backdropObj.name = "obj_backdrop";
	backdropObj.geometry_name = "geom_backdrop";
	backdropObj.material_name = "mat_backdrop";
	IdentityTranslate( backdropObj.transform, 0, 0, -3 );
	backdropObj.casts_shadows = 1;
	backdropObj.receives_shadows = 1;
	backdropObj.visible = 1;
	if( !add_object( *job, backdropObj, err, sizeof(err) ) ) {
		errorOut = std::string( "backdrop object: " ) + err;
		RISE::safe_release( job );
		return false;
	}

	rise_blender_object cardLeftObj;
	std::memset( &cardLeftObj, 0, sizeof(cardLeftObj) );
	cardLeftObj.name = "obj_card_left";
	cardLeftObj.geometry_name = "geom_card";
	cardLeftObj.material_name = "mat_card_left";
	// ABI v14 / DL-193: the exporter would compute this from the bound
	// material's alpha_mode; this test does so directly, matching
	// `wire_alpha_shader_for_material`'s own deterministic naming.
	cardLeftObj.shader_name = "mat_card_left.shader";
	IdentityTranslate( cardLeftObj.transform, -1.3f, 0, 0 );
	cardLeftObj.casts_shadows = 1;
	cardLeftObj.receives_shadows = 1;
	cardLeftObj.visible = 1;
	if( !add_object( *job, cardLeftObj, err, sizeof(err) ) ) {
		errorOut = std::string( "left card object: " ) + err;
		RISE::safe_release( job );
		return false;
	}

	rise_blender_object cardRightObj = cardLeftObj;
	cardRightObj.name = "obj_card_right";
	cardRightObj.material_name = "mat_card_right";
	cardRightObj.shader_name = "mat_card_right.shader";
	IdentityTranslate( cardRightObj.transform, 1.3f, 0, 0 );
	if( !add_object( *job, cardRightObj, err, sizeof(err) ) ) {
		errorOut = std::string( "right card object: " ) + err;
		RISE::safe_release( job );
		return false;
	}


	// Reuse the REAL bridge rasterizer-configuration function (the same
	// one `rise_blender_render_scene` calls) rather than hand-building
	// an IRayCaster/ISampling2D/IPixelFilter trio ourselves -- this is
	// exactly the setup path a real Blender export goes through.
	rise_blender_render_settings settings;
	std::memset( &settings, 0, sizeof(settings) );
	settings.width = camera.width;
	settings.height = camera.height;
	settings.pixel_samples = 4;
	settings.max_recursion = 4;
	// Both the backdrop and the cards are self-emissive (this file's
	// own banner); a camera ray hitting a luminaire DIRECTLY needs
	// `show_lights` under `pixelpel_rasterizer` specifically -- PT/BDPT
	// show direct luminaire hits regardless of this flag (their own
	// NEE/BSDF-hit MIS architecture), but pixelpel's shader-op-driven
	// `DefaultEmission` op gates on it.  Without this the whole scene
	// (backdrop AND cards) renders as flat black under PIXELPEL only.
	settings.show_lights = 1;
	settings.rasterizer_kind = rasterizerKind;

	rise_blender_scene sceneForRasterizer;
	std::memset( &sceneForRasterizer, 0, sizeof(sceneForRasterizer) );

	if( !configure_shader( *job, settings, err, sizeof(err) ) ) {
		errorOut = std::string( "configure_shader: " ) + err;
		RISE::safe_release( job );
		return false;
	}
	if( !configure_rasterizer( *job, settings, sceneForRasterizer, err, sizeof(err) ) ) {
		errorOut = std::string( "configure_rasterizer: " ) + err;
		RISE::safe_release( job );
		return false;
	}

	job->RemoveRasterizerOutputs();
	CapturingRasterizerOutput* pCap = new CapturingRasterizerOutput();
	RISE::GlobalLog()->PrintNew( pCap, __FILE__, __LINE__, "test capture output" );
	job->GetRasterizer()->AddRasterizerOutput( pCap );

	std::srand( 12345 );
	const bool rendered = job->Rasterize();
	if( !rendered || pCap->pixels.empty() ) {
		errorOut = "render failed or produced no pixels";
		RISE::safe_release( pCap );
		RISE::safe_release( job );
		return false;
	}

	*outCap = pCap;	// caller owns; must safe_release
	RISE::safe_release( job );
	return true;
}

}	// namespace

void TestAbiVersionAndAlphaFields()
{
	std::cout << "Test: ABI version 20 and preserved append-only v14/v20 fields" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );

	Check( offsetof( rise_blender_material, alpha ) >
	       offsetof( rise_blender_material, coat_normal_scale ),
		"material.alpha is appended after the coat-normal fields" );
	Check( offsetof( rise_blender_material, alpha_texture_painter_name ) >
	       offsetof( rise_blender_material, alpha ),
		"material.alpha_texture_painter_name follows alpha" );
	Check( offsetof( rise_blender_material, alpha_mode ) >
	       offsetof( rise_blender_material, alpha_texture_painter_name ),
		"material.alpha_mode follows alpha_texture_painter_name" );
	Check( offsetof( rise_blender_material, alpha_threshold ) >
	       offsetof( rise_blender_material, alpha_mode ),
		"material.alpha_threshold follows alpha_mode" );
	Check( RISE_BLENDER_ALPHA_OPAQUE == 0 && RISE_BLENDER_ALPHA_CLIP == 1 && RISE_BLENDER_ALPHA_BLEND == 2,
		"rise_blender_alpha_mode enumerators are 0/1/2" );

	// rise_blender_object gained shader_name (v14) and object_color/index/random (v20).
	rise_blender_object obj;
	std::memset( &obj, 0, sizeof(obj) );
	obj.shader_name = "probe";
	Check( std::string( obj.shader_name ) == "probe", "rise_blender_object.shader_name exists and is settable" );
	Check( offsetof( rise_blender_object, object_color ) > offsetof( rise_blender_object, shader_name ),
		"object.object_color is appended after shader_name" );
	Check( offsetof( rise_blender_object, object_index ) > offsetof( rise_blender_object, object_color ),
		"object.object_index follows object_color" );
	Check( offsetof( rise_blender_object, object_random ) > offsetof( rise_blender_object, object_index ),
		"object.object_random follows object_index" );
	Check( RISE_BLENDER_MODIFIER_RELIEF == 2, "RISE_BLENDER_MODIFIER_RELIEF is 2" );
}

void TestOpaqueMaterialUnaffected()
{
	std::cout << "Test: alpha_mode OPAQUE (default) builds no shader chain, unaffected by the new fields" << std::endl;

	RISE::IJobPriv* job = 0;
	RISE::RISE_CreateJobPriv( &job );
	char err[256];

	double red[3] = { 0.8, 0.1, 0.1 };
	job->AddUniformColorPainter( "pnt_opaque", red, "Rec709RGB_Linear" );

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof(mat) );
	mat.name = "mat_opaque";
	mat.model = RISE_BLENDER_MATERIAL_LAMBERT;
	mat.double_sided = 1;
	mat.diffuse_painter_name = "pnt_opaque";
	// alpha_mode left at its memset-zero default: RISE_BLENDER_ALPHA_OPAQUE.

	Check( add_material( *job, mat, err, sizeof(err) ), std::string( "opaque material registered: " ) + err );
	Check( job->GetShaders() && job->GetShaders()->GetItem( "mat_opaque.shader" ) == 0,
		"no advanced_shader named <material>.shader is registered when alpha_mode is OPAQUE" );

	RISE::safe_release( job );
}

// ============================================================
//  THE MONEY TEST -- `pixelpel_rasterizer` honours the alpha
//  shader-op chain; PT and BDPT alike document the caveat (opaque,
//  WARNED) -- see this file's own banner for how PT ended up in the
//  caveat group alongside BDPT, contradicting AlphaTestShaderOp.h's
//  own PRIOR (WRONG) claim.
// ============================================================

void TestAlphaCutoutUnderPixelPel()
{
	std::cout << "Test: under pixelpel_rasterizer, the alpha=0 (CLIP) card is cut through to the backdrop; the alpha=1 card stays opaque" << std::endl;

	CapturingRasterizerOutput* cap = 0;
	std::vector<std::string> warnings;
	std::string errorOut;
	const bool ok = RenderTwoCardScene( RISE_BLENDER_RASTERIZER_PIXELPEL, &cap, warnings, errorOut );
	Check( ok, std::string( "pixelpel render succeeded: " ) + errorOut );
	if( !ok ) return;

	Check( cap->width > 0 && cap->height > 0, "pixelpel render produced pixels" );

	double leftMean[3], rightMean[3];
	// Empirically located (not the naive half-split): each card is a
	// NARROW object within its half of frame (box width 2 at distance 5
	// under a 50-degree vertical FOV, 2:1 aspect), so averaging over the
	// WHOLE half dilutes its colour with a lot of surrounding backdrop.
	// These fractions (of the full image width) bracket the card's own
	// footprint, located via a standalone debug render of this exact
	// camera/geometry configuration.
	ColumnMean( *cap, (unsigned int)( cap->width * 0.21875 ), (unsigned int)( cap->width * 0.4375 ), leftMean );
	ColumnMean( *cap, (unsigned int)( cap->width * 0.5625 ), (unsigned int)( cap->width * 0.78125 ), rightMean );

	std::cout << "  left (cut, alpha=0) mean:   " << leftMean[0] << " " << leftMean[1] << " " << leftMean[2] << std::endl;
	std::cout << "  right (opaque, alpha=1) mean: " << rightMean[0] << " " << rightMean[1] << " " << rightMean[2] << std::endl;

	// LEFT half: the cut card reveals the GREEN backdrop -> green
	// channel dominates over blue.
	Check( leftMean[1] > leftMean[2] * 2.0,
		"pixelpel: the alpha=0 (CLIP) card is cut through -- the green backdrop dominates the left half" );
	// RIGHT half: the opaque card's own BLUE emission wins -> blue
	// channel dominates over green.
	Check( rightMean[2] > rightMean[1] * 2.0,
		"pixelpel: the alpha=1 (CLIP) card stays opaque -- its blue emission dominates the right half" );

	Check( warnings.empty(), "pixelpel is alpha-compatible: no integrator-compatibility warning" );

	RISE::safe_release( cap );
}

//! Shared coverage expectations across modern integrators.
void CheckAlphaUnderModernIntegrator( const uint32_t rasterizerKind, const char* label )
{
	std::cout << "Test: under " << label << ", alpha-zero reveals the backdrop and alpha-one remains opaque" << std::endl;

	CapturingRasterizerOutput* cap = 0;
	std::vector<std::string> warnings;
	std::string errorOut;
	const bool ok = RenderTwoCardScene( rasterizerKind, &cap, warnings, errorOut );
	Check( ok, std::string( label ) + " render succeeded: " + errorOut );
	if( !ok ) return;

	double leftMean[3], rightMean[3];
	// Empirically located (not the naive half-split): each card is a
	// NARROW object within its half of frame (box width 2 at distance 5
	// under a 50-degree vertical FOV, 2:1 aspect), so averaging over the
	// WHOLE half dilutes its colour with a lot of surrounding backdrop.
	// These fractions (of the full image width) bracket the card's own
	// footprint, located via a standalone debug render of this exact
	// camera/geometry configuration.
	ColumnMean( *cap, (unsigned int)( cap->width * 0.21875 ), (unsigned int)( cap->width * 0.4375 ), leftMean );
	ColumnMean( *cap, (unsigned int)( cap->width * 0.5625 ), (unsigned int)( cap->width * 0.78125 ), rightMean );

	std::cout << "  left (alpha=0 cutout) mean:  " << leftMean[0] << " " << leftMean[1] << " " << leftMean[2] << std::endl;
	std::cout << "  right (alpha=1) mean: " << rightMean[0] << " " << rightMean[1] << " " << rightMean[2] << std::endl;

	Check( leftMean[1] > leftMean[2] * 2.0,
        std::string(label) + ": alpha-zero reveals green backdrop" );
    Check( rightMean[2] > rightMean[1] * 2.0,
        std::string(label) + ": alpha-one retains blue surface" );
    Check( warnings.empty(), std::string(label) + ": material alpha needs no incompatibility warning" );

	RISE::safe_release( cap );
}

void TestAlphaCutoutUnderPT()
{
	CheckAlphaUnderModernIntegrator( RISE_BLENDER_RASTERIZER_PT_PEL, "PT" );
}

void TestAlphaCutoutUnderBDPT()
{
	CheckAlphaUnderModernIntegrator( RISE_BLENDER_RASTERIZER_BDPT_PEL, "BDPT" );
}

void TestConstantAlphaPrecision() {
    RISE::IJobPriv* job=nullptr;Check(RISE::RISE_CreateJobPriv(&job),"precision job created");if(!job)return;
    double white[3]={1,1,1};job->AddUniformColorPainter("white",white,"Rec709RGB_Linear");
    const double factors[]={1e-7,.4999996,.5000004};const double cutoffs[]={5e-8,.4999998,.5000002};const double expected[]={1,0,1};
    for(int i=0;i<3;++i) {
        const std::string name="precision"+std::to_string(i);job->AddLambertianMaterial(name.c_str(),"white");
        rise_blender_material payload={};payload.name=name.c_str();payload.alpha=factors[i];payload.alpha_threshold=cutoffs[i];payload.alpha_mode=RISE_BLENDER_ALPHA_CLIP;
        char error[512]={};Check(wire_alpha_shader_for_material(*job,payload,error,sizeof(error)),"production bridge binds precise alpha");
        const RISE::IMaterial* m=job->GetMaterials()->GetItem(name.c_str());
        RISE::RayIntersectionGeometric ri(RISE::Ray(RISE::Point3(0,0,1),RISE::Vector3(0,0,-1)),RISE::nullRasterizerState);
        Check(m && m->AlphaCoverage(ri)==expected[i],"bridge constant MASK preserves double precision");
    }
    job->release();
}

void TestFilteredAndSplatFilmTransparentAlpha()
{
	std::cout << "Test: FilteredFilm & SplatFilm transparent background alpha" << std::endl;

	// 1. BoxPixelFilter: opaque fast-path, miss=(0,0,0,0), partial coverage straight RGB + Unresolve round-trip.
	RISE::Implementation::BoxPixelFilter* pBox = new RISE::Implementation::BoxPixelFilter( 1.0, 1.0 );
	RISE::Implementation::FilteredFilm* pFilm = new RISE::Implementation::FilteredFilm( 4, 1 );
	RISE::IRasterImage* pImg = 0;
	Check( RISE::RISE_API_CreateRISEColorRasterImage( &pImg, 4, 1, RISE::RISEColor( 0, 0, 0, 0 ) ) && pImg,
		"FilteredFilmAlpha: image created" );
	if( pImg ) {
		// Pixel 0: opaque hit
		const RISE::RISEPel cOpaque( 0.4, 0.2, 0.8 );
		pFilm->Splat( 0.5, 0.5, RISE::XYZPel( cOpaque ), *pBox, 1.0 );
		// Pixel 1: transparent miss
		pFilm->Splat( 1.5, 0.5, RISE::XYZPel( 0, 0, 0 ), *pBox, 0.0 );
		// Pixel 2: 50% hit + 50% miss -> straight RGB = cEdge, alpha = 0.5
		const RISE::RISEPel cEdge( 0.6, 0.2, 0.1 );
		pFilm->Splat( 2.5, 0.5, RISE::XYZPel( cEdge ), *pBox, 1.0 );
		pFilm->Splat( 2.5, 0.5, RISE::XYZPel( 0, 0, 0 ), *pBox, 0.0 );

		pFilm->Resolve( *pImg );
		const RISE::RISEColor p0 = pImg->GetPEL( 0, 0 );
		const RISE::RISEColor p1 = pImg->GetPEL( 1, 0 );
		const RISE::RISEColor p2 = pImg->GetPEL( 2, 0 );
		Check( std::fabs( p0.a - 1.0 ) < 1e-9 && std::fabs( p0.base.r - 0.4 ) < 1e-6 &&
			std::fabs( p0.base.g - 0.2 ) < 1e-6 && std::fabs( p0.base.b - 0.8 ) < 1e-6,
			"FilteredFilmAlpha: opaque fast-path preserves exact color and alpha=1" );
		Check( p1.a == 0.0 && p1.base.r == 0.0 && p1.base.g == 0.0 && p1.base.b == 0.0,
			"FilteredFilmAlpha: all-miss pixel resolves to (0,0,0,0)" );
		Check( std::fabs( p2.a - 0.5 ) < 1e-9 && std::fabs( p2.base.r - 0.6 ) < 1e-5 &&
			std::fabs( p2.base.g - 0.2 ) < 1e-5 && std::fabs( p2.base.b - 0.1 ) < 1e-5,
			"FilteredFilmAlpha: 50% coverage resolves to straight RGB with alpha=0.5" );

		// SplatFilm on partial-coverage edge unpremultiplies splat so premultiplied output preserves energy.
		RISE::Implementation::SplatFilm* pSplat = new RISE::Implementation::SplatFilm( 4, 1 );
		pSplat->Splat( 2, 0, RISE::RISEPel( 0.1, 0.0, 0.0 ) );
		pSplat->FlushCallingThreadBuffer();
		pSplat->Resolve( *pImg, 1.0 );
		const RISE::RISEColor p2Splat = pImg->GetPEL( 2, 0 );
		Check( std::fabs( p2Splat.a - 0.5 ) < 1e-9 && std::fabs( p2Splat.base.r - 0.8 ) < 1e-5,
			"SplatFilmAlpha: partial-coverage splat unpremultiplies by alpha (0.6 + 0.1/0.5 = 0.8)" );
		pSplat->Unresolve( *pImg, 1.0 );
		const RISE::RISEColor p2Unsplat = pImg->GetPEL( 2, 0 );
		Check( std::fabs( p2Unsplat.base.r - 0.6 ) < 1e-5,
			"SplatFilmAlpha: Unresolve restores straight edge color" );
		RISE::safe_release( pSplat );

		// Unresolve cancels partial-coverage pixel back to zero.
		pFilm->Unresolve( *pImg );
		const RISE::RISEColor p2Zero = pImg->GetPEL( 2, 0 );
		Check( std::fabs( p2Zero.base.r ) < 1e-6 && std::fabs( p2Zero.base.g ) < 1e-6 &&
			std::fabs( p2Zero.base.b ) < 1e-6,
			"FilteredFilmAlpha: Unresolve cancels partial-coverage straight RGB" );

		RISE::safe_release( pImg );
	}
	RISE::safe_release( pFilm );
	RISE::safe_release( pBox );

	// 2. Mitchell-Netravali negative-lobe filter across a hit/miss edge clamps alpha to [0,1] cleanly.
	RISE::Implementation::MitchellNetravaliPixelFilter* pMitch = new RISE::Implementation::MitchellNetravaliPixelFilter( 1.0 / 3.0, 1.0 / 3.0 );
	RISE::Implementation::FilteredFilm* pMFilm = new RISE::Implementation::FilteredFilm( 6, 6 );
	RISE::IRasterImage* pMImg = 0;
	Check( RISE::RISE_API_CreateRISEColorRasterImage( &pMImg, 6, 6, RISE::RISEColor( 0, 0, 0, 0 ) ) && pMImg,
		"FilteredFilmAlpha: Mitchell image created" );
	if( pMImg ) {
		for( int y = 0; y < 6; ++y ) {
			for( int x = 0; x < 6; ++x ) {
				const bool hit = ( x < 3 );
				pMFilm->Splat( x + 0.5, y + 0.5,
					hit ? RISE::XYZPel( RISE::RISEPel( 0.9, 0.3, 0.2 ) ) : RISE::XYZPel( 0, 0, 0 ),
					*pMitch, hit ? 1.0 : 0.0 );
			}
		}
		pMFilm->Resolve( *pMImg );
		bool allFiniteAndClamped = true;
		for( unsigned int y = 0; y < 6; ++y ) {
			for( unsigned int x = 0; x < 6; ++x ) {
				const RISE::RISEColor c = pMImg->GetPEL( x, y );
				if( !std::isfinite( c.a ) || c.a < 0.0 || c.a > 1.0 ||
					!std::isfinite( c.base.r ) || !std::isfinite( c.base.g ) || !std::isfinite( c.base.b ) )
				{
					allFiniteAndClamped = false;
				}
			}
		}
		Check( allFiniteAndClamped,
			"FilteredFilmAlpha: Mitchell-Netravali negative lobes clamp alpha to [0,1] and remain finite" );
		RISE::safe_release( pMImg );
	}
	RISE::safe_release( pMFilm );
	RISE::safe_release( pMitch );
}

void TestBridgeTransparentFilmRegionAndExpression()
{
	std::cout << "Test: bridge ABI v19 transparent film, render region, and expression painter" << std::endl;

	const uint32_t W = 32;
	const uint32_t H = 24;

	rise_blender_camera cam{};
	cam.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
	cam.location[0] = 0.0f; cam.location[1] = 0.0f; cam.location[2] = 4.0f;
	cam.forward[0] = 0.0f; cam.forward[1] = 0.0f; cam.forward[2] = -1.0f;
	cam.up[0] = 0.0f; cam.up[1] = 1.0f; cam.up[2] = 0.0f;
	cam.fov_y_radians = 50.0f * 3.14159265f / 180.0f;
	cam.width = W;
	cam.height = H;
	cam.pixel_aspect = 1.0f;

	// Centered 2x2 quad in [-1,1]x[-1,1] at z=0: center hits quad, corners miss to world.
	const float positions[12] = {
		-1.0f, -1.0f, 0.0f,
		 1.0f, -1.0f, 0.0f,
		 1.0f,  1.0f, 0.0f,
		-1.0f,  1.0f, 0.0f,
	};
	const float normals[12] = {
		0.0f, 0.0f, 1.0f,
		0.0f, 0.0f, 1.0f,
		0.0f, 0.0f, 1.0f,
		0.0f, 0.0f, 1.0f,
	};
	const float uvs[8] = { 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
	const uint32_t indices[6] = { 0, 1, 2, 0, 2, 3 };

	rise_blender_mesh mesh{};
	mesh.name = "voronoi_quad_mesh";
	mesh.vertices = positions;
	mesh.normals = normals;
	mesh.uvs = uvs;
	mesh.vertex_indices = indices;
	mesh.normal_indices = indices;
	mesh.uv_indices = indices;
	mesh.num_vertices = 4;
	mesh.num_normals = 4;
	mesh.num_uvs = 4;
	mesh.num_triangles = 2;
	mesh.double_sided = 1;
	mesh.use_face_normals = 0;

	rise_blender_painter exprPainter{};
	exprPainter.name = "voronoi_expr_painter";
	exprPainter.kind = RISE_BLENDER_PAINTER_EXPRESSION;
	exprPainter.expression =
		"def _p ((Po - vec3(-1, -1, 0)) * vec3(0.5, 0.5, 0))\n"
		"osl_voronoi_color(_p, 0, 3, 0, 0, 4, 0, 0.5, 2, 1, 0.5, 1, 0)";

	rise_blender_painter roughPainter{};
	roughPainter.name = "rough_const";
	roughPainter.kind = RISE_BLENDER_PAINTER_UNIFORM;
	roughPainter.color[0] = 0.8f; roughPainter.color[1] = 0.8f; roughPainter.color[2] = 0.8f;

	rise_blender_painter metalPainter{};
	metalPainter.name = "metal_const";
	metalPainter.kind = RISE_BLENDER_PAINTER_UNIFORM;
	metalPainter.color[0] = 0.0f; metalPainter.color[1] = 0.0f; metalPainter.color[2] = 0.0f;

	rise_blender_painter worldPainter{};
	worldPainter.name = "world_sky";
	worldPainter.kind = RISE_BLENDER_PAINTER_UNIFORM;
	worldPainter.color[0] = 0.25f; worldPainter.color[1] = 0.45f; worldPainter.color[2] = 0.90f;

	rise_blender_painter painters[4] = { exprPainter, roughPainter, metalPainter, worldPainter };

	rise_blender_material mat{};
	mat.name = "voronoi_mat";
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.base_color_painter_name = "voronoi_expr_painter";
	mat.roughness_painter_name = "rough_const";
	mat.metallic_painter_name = "metal_const";
	mat.double_sided = 1;
	mat.alpha = 1.0f;
	mat.alpha_mode = RISE_BLENDER_ALPHA_OPAQUE;

	rise_blender_object obj{};
	obj.name = "voronoi_quad";
	obj.geometry_name = "voronoi_quad_mesh";
	obj.material_name = "voronoi_mat";
	IdentityTranslate( obj.transform, 0.0f, 0.0f, 0.0f );
	obj.casts_shadows = 1;
	obj.receives_shadows = 1;
	obj.visible = 1;

	rise_blender_scene scene{};
	scene.camera = &cam;
	scene.painters = painters;
	scene.num_painters = 4;
	scene.materials = &mat;
	scene.num_materials = 1;
	scene.meshes = &mesh;
	scene.num_meshes = 1;
	scene.objects = &obj;
	scene.num_objects = 1;
	scene.world_color[0] = 0.25f;
	scene.world_color[1] = 0.45f;
	scene.world_color[2] = 0.90f;
	scene.world_strength = 1.5f;
	scene.world_radiance_painter_name = "world_sky";
	scene.world_radiance_scale = 1.5f;
	scene.world_radiance_is_background = 1;

	auto makeSettings = [&]( uint32_t rastKind, int transparent, int useRegion ) {
		rise_blender_render_settings s{};
		s.width = W;
		s.height = H;
		s.pixel_samples = 4;
		s.light_samples = 1;
		s.max_recursion = 3;
		s.rasterizer_kind = rastKind;
		s.use_path_tracing = 1;
		s.film_transparent = transparent;
		s.use_region = useRegion;
		return s;
	};

	char err[512] = {};

	// A. Control: film_transparent=0 -> corner has opaque blue world background.
	{
		rise_blender_render_settings s = makeSettings( RISE_BLENDER_RASTERIZER_PT_PEL, 0, 0 );
		rise_blender_render_result res{};
		const int ok = rise_blender_render_scene( &scene, &s, nullptr, nullptr, nullptr, &res, err, sizeof(err) );
		Check( ok == 1 && res.rgba && res.width == W && res.height == H,
			std::string( "ABI19 opaque control rendered: " ) + err );
		if( ok == 1 && res.rgba ) {
			const float* corner = res.rgba; // (0,0)
			Check( std::fabs( corner[3] - 1.0f ) < 1e-4f && corner[2] > 0.2f,
				"ABI19 opaque control: corner pixel has alpha=1 and visible blue world background" );
		}
		rise_blender_free_render_result( &res );
	}

	// B. Transparent film across PT, BDPT, VCM (Pel & Spectral), Auto Pel, and PixelPel + Voronoi variation.
	const struct { uint32_t kind; const char* name; } rastCases[] = {
		{ RISE_BLENDER_RASTERIZER_PT_PEL, "PT_Pel" },
		{ RISE_BLENDER_RASTERIZER_PT_SPECTRAL, "PT_Spectral" },
		{ RISE_BLENDER_RASTERIZER_BDPT_PEL, "BDPT_Pel" },
		{ RISE_BLENDER_RASTERIZER_BDPT_SPECTRAL, "BDPT_Spectral" },
		{ RISE_BLENDER_RASTERIZER_VCM_PEL, "VCM_Pel" },
		{ RISE_BLENDER_RASTERIZER_VCM_SPECTRAL, "VCM_Spectral" },
		{ RISE_BLENDER_RASTERIZER_AUTO_PEL, "Auto_Pel" },
		{ RISE_BLENDER_RASTERIZER_PIXELPEL, "PixelPel" },
	};
	for( const auto& rc : rastCases ) {
		rise_blender_render_settings s = makeSettings( rc.kind, 1, 0 );
		rise_blender_render_result res{};
		err[0] = '\0';
		const int ok = rise_blender_render_scene( &scene, &s, nullptr, nullptr, nullptr, &res, err, sizeof(err) );
		Check( ok == 1 && res.rgba && res.width == W && res.height == H,
			std::string( "ABI19 transparent film (" ) + rc.name + ") rendered: " + err );
		if( ok == 1 && res.rgba ) {
			const float* c0 = res.rgba; // corner (0,0)
			const float* c1 = res.rgba + ( (H - 1) * W + (W - 1) ) * 4; // corner (W-1, H-1)
			Check( c0[0] == 0.0f && c0[1] == 0.0f && c0[2] == 0.0f && c0[3] == 0.0f &&
				c1[0] == 0.0f && c1[1] == 0.0f && c1[2] == 0.0f && c1[3] == 0.0f,
				std::string( "ABI19 transparent film (" ) + rc.name + "): corners are (0,0,0,0)" );

			// Center region inside quad: opaque, lit by IBL, and spatially varying Voronoi colors.
			float minR = 1e9f, maxR = -1e9f, minG = 1e9f, maxG = -1e9f;
			int opaqueCount = 0;
			for( uint32_t y = 8; y < 16; ++y ) {
				for( uint32_t x = 12; x < 20; ++x ) {
					const float* px = res.rgba + ( y * W + x ) * 4;
					if( std::fabs( px[3] - 1.0f ) < 1e-4f ) ++opaqueCount;
					if( px[0] < minR ) minR = px[0];
					if( px[0] > maxR ) maxR = px[0];
					if( px[1] < minG ) minG = px[1];
					if( px[1] > maxG ) maxG = px[1];
				}
			}
			Check( opaqueCount == 64 && maxR > 0.02f,
				std::string( "ABI19 transparent film (" ) + rc.name + "): center quad is opaque and world-IBL lit" );
			if( rc.kind == RISE_BLENDER_RASTERIZER_PT_PEL ) {
				Check( (maxR - minR) > 0.05f && (maxG - minG) > 0.05f,
					"ABI19 expression painter: Voronoi Color produces spatially varying RGB cells across quad" );
			}
		}
		rise_blender_free_render_result( &res );
	}

	// C. Render region (use_region=1): rasterizes only [8..23] x [6..17], leaves outside untouched.
	{
		rise_blender_render_settings s = makeSettings( RISE_BLENDER_RASTERIZER_PT_PEL, 0, 1 );
		s.region_left = 8;
		s.region_top = 6;
		s.region_right = 23;
		s.region_bottom = 17;
		rise_blender_render_result res{};
		err[0] = '\0';
		const int ok = rise_blender_render_scene( &scene, &s, nullptr, nullptr, nullptr, &res, err, sizeof(err) );
		Check( ok == 1 && res.rgba && res.width == W && res.height == H,
			std::string( "ABI19 render region rendered: " ) + err );
		if( ok == 1 && res.rgba ) {
			const float* outside = res.rgba; // (0,0) outside region
			const float* inside = res.rgba + ( 12 * W + 16 ) * 4; // center inside region
			Check( outside[0] == 0.0f && outside[1] == 0.0f && outside[2] == 0.0f && outside[3] == 0.0f,
				"ABI19 render region: pixels outside region remain unwritten (0,0,0,0)" );
			Check( std::fabs( inside[3] - 1.0f ) < 1e-4f && (inside[0] + inside[1] + inside[2]) > 0.05f,
				"ABI19 render region: pixels inside region are rasterized" );
		}
		rise_blender_free_render_result( &res );
	}

	// D. Expression painter validation: multiple root lines rejected; compiler diagnostic propagated.
	{
		RISE::IJobPriv* job = nullptr;
		Check( RISE::RISE_CreateJobPriv( &job ) && job, "ABI19 expr validation job created" );
		if( job ) {
			rise_blender_painter badMulti{};
			badMulti.name = "bad_multi";
			badMulti.kind = RISE_BLENDER_PAINTER_EXPRESSION;
			badMulti.expression = "vec3(1, 0, 0)\nvec3(0, 1, 0)";
			err[0] = '\0';
			Check( !add_painter( *job, badMulti, err, sizeof(err) ) &&
				std::strstr( err, "multiple root" ) != nullptr,
				"ABI19 expression painter rejects multiple non-def root lines" );

			rise_blender_painter badSyntax{};
			badSyntax.name = "bad_syntax";
			badSyntax.kind = RISE_BLENDER_PAINTER_EXPRESSION;
			badSyntax.expression = "unknown_nonexistent_fn(Po)";
			err[0] = '\0';
			Check( !add_painter( *job, badSyntax, err, sizeof(err) ) &&
				std::strstr( err, "unknown_nonexistent_fn" ) != nullptr,
				"ABI19 expression painter propagates RISE compiler diagnostic into error_message" );

			job->release();
		}
	}

	// E. Regression test (Round 2 P1-1): direct SetTransparentBackground(true)
	//    with a bright (100.0) isBackground=true radiance map behind a pure-black
	//    quad must NOT leak sky radiance into partial-coverage silhouette edges.
	{
		const struct { uint32_t kind; int filter; float filterW; const char* name; } haloCases[] = {
			{ RISE_BLENDER_RASTERIZER_PT_PEL, RISE_BLENDER_PIXEL_FILTER_BOX, 1.0f, "PT_Pel_Box" },
			{ RISE_BLENDER_RASTERIZER_PT_PEL, RISE_BLENDER_PIXEL_FILTER_GAUSSIAN, 1.5f, "PT_Pel_Gaussian" },
			{ RISE_BLENDER_RASTERIZER_PT_SPECTRAL, RISE_BLENDER_PIXEL_FILTER_GAUSSIAN, 1.5f, "PT_Spectral" },
			{ RISE_BLENDER_RASTERIZER_BDPT_PEL, RISE_BLENDER_PIXEL_FILTER_GAUSSIAN, 1.5f, "BDPT_Pel" },
			{ RISE_BLENDER_RASTERIZER_BDPT_SPECTRAL, RISE_BLENDER_PIXEL_FILTER_GAUSSIAN, 1.5f, "BDPT_Spectral" },
			{ RISE_BLENDER_RASTERIZER_VCM_PEL, RISE_BLENDER_PIXEL_FILTER_GAUSSIAN, 1.5f, "VCM_Pel" },
			{ RISE_BLENDER_RASTERIZER_VCM_SPECTRAL, RISE_BLENDER_PIXEL_FILTER_GAUSSIAN, 1.5f, "VCM_Spectral" },
		};
		for( const auto& hc : haloCases ) {
			RISE::IJobPriv* job = nullptr;
			if( !RISE::RISE_CreateJobPriv( &job ) || !job ) {
				Check( false, std::string( "HaloRegression (" ) + hc.name + "): job creation failed" );
				continue;
			}
			job->SetPrimaryAcceleration( true, false, 4, 32 );
			// Slight subpixel offset on quad X edge guarantees fractional-alpha silhouette pixels.
			const float edgePos[12] = {
				-0.73f, -0.73f, 0.0f,
				 0.73f, -0.73f, 0.0f,
				 0.73f,  0.73f, 0.0f,
				-0.73f,  0.73f, 0.0f,
			};
			rise_blender_mesh edgeMesh = mesh;
			edgeMesh.name = "black_edge_quad_mesh";
			edgeMesh.vertices = edgePos;

			rise_blender_painter blackP{};
			blackP.name = "pure_black";
			blackP.kind = RISE_BLENDER_PAINTER_UNIFORM;
			blackP.color[0] = 0.0f; blackP.color[1] = 0.0f; blackP.color[2] = 0.0f;

			rise_blender_painter skyP{};
			skyP.name = "bright_sky";
			skyP.kind = RISE_BLENDER_PAINTER_UNIFORM;
			skyP.color[0] = 100.0f; skyP.color[1] = 100.0f; skyP.color[2] = 100.0f;

			rise_blender_painter hPainters[2] = { blackP, skyP };
			rise_blender_material hMat{};
			hMat.name = "pure_black_mat";
			hMat.model = RISE_BLENDER_MATERIAL_LAMBERT;
			hMat.diffuse_painter_name = "pure_black";
			hMat.double_sided = 1;
			hMat.alpha = 1.0f;
			hMat.alpha_mode = RISE_BLENDER_ALPHA_OPAQUE;

			rise_blender_object hObj = obj;
			hObj.name = "black_edge_quad";
			hObj.geometry_name = "black_edge_quad_mesh";
			hObj.material_name = "pure_black_mat";

			rise_blender_scene hScene{};
			hScene.camera = &cam;
			hScene.painters = hPainters;
			hScene.num_painters = 2;
			hScene.materials = &hMat;
			hScene.num_materials = 1;
			hScene.meshes = &edgeMesh;
			hScene.num_meshes = 1;
			hScene.objects = &hObj;
			hScene.num_objects = 1;
			hScene.world_radiance_painter_name = "bright_sky";
			hScene.world_radiance_scale = 1.0f;
			hScene.world_radiance_is_background = 1;

			// Configure rasterizer with film_transparent=0 so isBackground stays true,
			// then enable SetTransparentBackground(true) directly on IRasterizer.
			rise_blender_render_settings hs = makeSettings( hc.kind, 0, 0 );
			hs.pixel_samples = 16;
			hs.max_recursion = 2;
			hs.pixel_filter = hc.filter;
			hs.pixel_filter_width = hc.filterW;

			bool setupOk =
				configure_camera( *job, cam, err, sizeof(err) ) &&
				add_painter( *job, hPainters[0], err, sizeof(err) ) &&
				add_painter( *job, hPainters[1], err, sizeof(err) ) &&
				add_material( *job, hMat, err, sizeof(err) ) &&
				add_mesh( *job, edgeMesh, err, sizeof(err) ) &&
				add_object( *job, hObj, err, sizeof(err) ) &&
				configure_shader( *job, hs, err, sizeof(err) ) &&
				configure_rasterizer( *job, hs, hScene, err, sizeof(err) );
			Check( setupOk, std::string( "HaloRegression (" ) + hc.name + ") setup: " + err );
			if( setupOk ) {
				job->GetRasterizer()->SetTransparentBackground( true );
				CapturingRasterizerOutput* cap = new CapturingRasterizerOutput();
				job->GetRasterizer()->AddRasterizerOutput( cap );
				job->Rasterize();
				int partialEdges = 0;
				double maxEdgeRGB = 0.0;
				double maxInteriorRGB = 0.0;
				for( const RISE::RISEColor& c : cap->pixels ) {
					const double m = std::max( { std::fabs( c.base.r ), std::fabs( c.base.g ), std::fabs( c.base.b ) } );
					if( c.a > 0.05 && c.a < 0.95 ) {
						++partialEdges;
						if( m > maxEdgeRGB ) maxEdgeRGB = m;
					} else if( c.a >= 0.99 ) {
						if( m > maxInteriorRGB ) maxInteriorRGB = m;
					}
				}
				// Against a 100.0 sky, any missed-ray sky leakage blows up silhouette
				// edges to >> 10.0; spectral Jakob-Hanika uplift of (0,0,0) reflects
				// ~5e-5 of the 100.0 sky uniformly across both interior and edges (~0.005).
				const double edgeLimit = maxInteriorRGB * 2.0 + 0.01;
				Check( partialEdges > 0 && maxEdgeRGB <= edgeLimit && maxEdgeRGB < 0.05,
					std::string( "HaloRegression (" ) + hc.name + "): silhouette edges (" +
					std::to_string( partialEdges ) + ") have zero sky-halo leakage (maxEdge=" +
					std::to_string( maxEdgeRGB ) + ", maxInterior=" + std::to_string( maxInteriorRGB ) + ")" );
				RISE::safe_release( cap );
			}
			job->release();
		}
	}
}

void TestBridgeObjectInfoAndReliefModifier()
{
	std::cout << "Test: ABI v20 ObjectInfo per-object attributes + RISE_BLENDER_MODIFIER_RELIEF" << std::endl;

	const uint32_t W = 32;
	const uint32_t H = 16;

	// Build two flat quads side by side (left x in [-1.8, -0.2], right x in [0.2, 1.8])
	// in the XZ plane facing -Y, viewed by an orthographic camera at (0, -5, 0) looking +Y
	// with up +Z (so -X is left, +X is right, +Z is up; blender_matrix_to_rise_matrix
	// transposes row-major to RISE column-major without swapping axes).
	rise_blender_camera cam;
	std::memset( &cam, 0, sizeof(cam) );
	cam.projection_type = RISE_BLENDER_CAMERA_ORTHOGRAPHIC;
	cam.location[0] = 0.0f; cam.location[1] = -5.0f; cam.location[2] = 0.0f;
	cam.forward[0]  = 0.0f; cam.forward[1]  =  1.0f; cam.forward[2]  = 0.0f;
	cam.up[0]       = 0.0f; cam.up[1]       =  0.0f; cam.up[2]       = 1.0f;
	cam.ortho_scale = 4.0f;
	cam.width = W;
	cam.height = H;
	cam.pixel_aspect = 1.0f;

	// Unit quad centered at origin in Blender XZ plane (facing -Y toward camera).
	const float verts[12] = {
		-0.8f, 0.0f, -0.8f,
		 0.8f, 0.0f, -0.8f,
		 0.8f, 0.0f,  0.8f,
		-0.8f, 0.0f,  0.8f
	};
	const float norms[12] = {
		0.0f, -1.0f, 0.0f,
		0.0f, -1.0f, 0.0f,
		0.0f, -1.0f, 0.0f,
		0.0f, -1.0f, 0.0f
	};
	const float uvs[8] = { 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
	const uint32_t idx[6] = { 0, 1, 2, 0, 2, 3 };

	rise_blender_mesh quadMesh;
	std::memset( &quadMesh, 0, sizeof(quadMesh) );
	quadMesh.name = "quad";
	quadMesh.vertices = verts;
	quadMesh.normals = norms;
	quadMesh.uvs = uvs;
	quadMesh.vertex_indices = idx;
	quadMesh.normal_indices = idx;
	quadMesh.uv_indices = idx;
	quadMesh.num_vertices = 4;
	quadMesh.num_normals = 4;
	quadMesh.num_uvs = 4;
	quadMesh.num_triangles = 2;
	quadMesh.double_sided = 1;

	// Part 1: Two objects sharing ONE emissive expression material reading ALL
	// 6 ObjectInfo fields (color.xyz, alpha, index, random), rendered under BOTH
	// PT and BDPT (also testing BDPTVertex::pObjectInfo + LightSampler::FillEmitterRecord!).
	for( int rk = 0; rk < 2; ++rk ) {
		const uint32_t kind = (rk == 0) ? RISE_BLENDER_RASTERIZER_PT_PEL : RISE_BLENDER_RASTERIZER_BDPT_PEL;
		const char* tag = (rk == 0) ? "PT" : "BDPT";

		rise_blender_painter exprP;
		std::memset( &exprP, 0, sizeof(exprP) );
		exprP.name = "p_objinfo";
		exprP.kind = RISE_BLENDER_PAINTER_EXPRESSION;
		exprP.expression = "vec3(osl_object_color().x + osl_object_color().y * 0.25, osl_object_random() + osl_object_color().z * 0.1, osl_object_index() * 0.1 + osl_object_alpha() * 0.5)";

		rise_blender_painter blackP;
		std::memset( &blackP, 0, sizeof(blackP) );
		blackP.name = "p_black";
		blackP.kind = RISE_BLENDER_PAINTER_UNIFORM;

		rise_blender_material mat;
		std::memset( &mat, 0, sizeof(mat) );
		mat.name = "m_objinfo";
		mat.model = RISE_BLENDER_MATERIAL_LAMBERT;
		mat.diffuse_painter_name = "p_black";
		mat.emission_painter_name = "p_objinfo";
		mat.double_sided = 1;

		rise_blender_object objs[2];
		std::memset( objs, 0, sizeof(objs) );
		// Left quad at x = -1.0: R=0.4+0.8*0.25=0.60, G=0.15+0.5*0.1=0.20, B=0.2+0.2=0.40
		objs[0].name = "quad_left";
		objs[0].geometry_name = "quad";
		objs[0].material_name = "m_objinfo";
		objs[0].transform[0] = 1.0f; objs[0].transform[5] = 1.0f;
		objs[0].transform[10] = 1.0f; objs[0].transform[15] = 1.0f;
		objs[0].transform[3] = -1.0f;
		objs[0].casts_shadows = 1; objs[0].receives_shadows = 1; objs[0].visible = 1;
		objs[0].object_color[0] = 0.4f; objs[0].object_color[1] = 0.8f;
		objs[0].object_color[2] = 0.5f; objs[0].object_color[3] = 0.4f;
		objs[0].object_index = 2.0f;
		objs[0].object_random = 0.15f;

		// Right quad at x = +1.0: R=0.1+0.4*0.25=0.20, G=0.80+1.0*0.1=0.90, B=0.5+0.5=1.00
		objs[1] = objs[0];
		objs[1].name = "quad_right";
		objs[1].transform[3] = 1.0f;
		objs[1].object_color[0] = 0.1f; objs[1].object_color[1] = 0.4f;
		objs[1].object_color[2] = 1.0f; objs[1].object_color[3] = 1.0f;
		objs[1].object_index = 5.0f;
		objs[1].object_random = 0.80f;

		rise_blender_painter painters[2] = { exprP, blackP };
		rise_blender_scene scene;
		std::memset( &scene, 0, sizeof(scene) );
		scene.camera = &cam;
		scene.painters = painters; scene.num_painters = 2;
		scene.materials = &mat; scene.num_materials = 1;
		scene.meshes = &quadMesh; scene.num_meshes = 1;
		scene.objects = objs; scene.num_objects = 2;

		rise_blender_render_settings settings;
		std::memset( &settings, 0, sizeof(settings) );
		settings.width = W; settings.height = H;
		settings.pixel_samples = 4; settings.max_recursion = 2;
		settings.show_lights = 1;
		settings.rasterizer_kind = kind;

		rise_blender_render_result res;
		std::memset( &res, 0, sizeof(res) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof(err) );
		Check( ok != 0 && res.rgba != 0, std::string( "ABI v20 ObjectInfo render (" ) + tag + ") ok: " + err );
		if( ok && res.rgba ) {
			const uint32_t cy = H / 2;
			const uint32_t lx = W / 4;
			const uint32_t rx = (3 * W) / 4;
			const float* pL = &res.rgba[(cy * W + lx) * 4];
			const float* pR = &res.rgba[(cy * W + rx) * 4];
			const float pi = 3.14159265358979323846f;
			const float lR = pL[0] * pi, lG = pL[1] * pi, lB = pL[2] * pi;
			const float rR = pR[0] * pi, rG = pR[1] * pi, rB = pR[2] * pi;
			Check( std::fabs( lR - 0.60f ) < 0.05f && std::fabs( lG - 0.20f ) < 0.05f && std::fabs( lB - 0.40f ) < 0.05f,
				std::string( "Left quad (" ) + tag + ") rendered all 6 ObjectInfo fields (got " +
				std::to_string( lR ) + "," + std::to_string( lG ) + "," + std::to_string( lB ) + ")" );
			Check( std::fabs( rR - 0.20f ) < 0.05f && std::fabs( rG - 0.90f ) < 0.05f && std::fabs( rB - 1.00f ) < 0.05f,
				std::string( "Right quad (" ) + tag + ") rendered all 6 ObjectInfo fields (got " +
				std::to_string( rR ) + "," + std::to_string( rG ) + "," + std::to_string( rB ) + ")" );
			rise_blender_free_render_result( &res );
		}
	}

	// Part 1b: Missing source painter for RISE_BLENDER_MODIFIER_RELIEF fails cleanly.
	{
		RISE::IJobPriv* errJob = 0;
		RISE::RISE_CreateJobPriv( &errJob );
		rise_blender_modifier badMod;
		std::memset( &badMod, 0, sizeof(badMod) );
		badMod.name = "mod_missing";
		badMod.kind = RISE_BLENDER_MODIFIER_RELIEF;
		badMod.source_painter_name = "does_not_exist";
		badMod.scale = 1.0f;
		char errBuf[256] = {0};
		const bool added = add_modifier( *errJob, badMod, errBuf, sizeof(errBuf) );
		Check( !added && std::string( errBuf ).find( "not found" ) != std::string::npos,
			"RISE_BLENDER_MODIFIER_RELIEF rejects missing source painter cleanly" );
		RISE::safe_release( errJob );
	}

	// Part 2: RISE_BLENDER_MODIFIER_RELIEF with procedural expression_painter height.
	// Height h(Po) = Po.x (rises along +X, so grad(h) = (+1, 0, 0)).
	// Point light on the -X side (-6, -2, 0):
	//   - positive scale (+1.0, Invert OFF): Blinn N' = N - scale * grad(h)
	//     tilts normal toward -X (TOWARD the light) -> BRIGHTER!
	//   - negative scale (-1.0, Invert ON): tilts normal toward +X (AWAY) -> DARKER!
	// Placing quad_pos farther (+1) and quad_neg closer (-1) to the -X light ensures
	// quad_pos only wins because the relief normal tilt really faces the light.
	{
		rise_blender_painter greyP;
		std::memset( &greyP, 0, sizeof(greyP) );
		greyP.name = "p_grey";
		greyP.kind = RISE_BLENDER_PAINTER_UNIFORM;
		greyP.color[0] = 0.8f; greyP.color[1] = 0.8f; greyP.color[2] = 0.8f;

		rise_blender_painter heightP;
		std::memset( &heightP, 0, sizeof(heightP) );
		heightP.name = "p_height_expr";
		heightP.kind = RISE_BLENDER_PAINTER_EXPRESSION;
		heightP.expression = "Po.x";

		rise_blender_modifier mods[2];
		std::memset( mods, 0, sizeof(mods) );
		mods[0].name = "mod_relief_pos";
		mods[0].kind = RISE_BLENDER_MODIFIER_RELIEF;
		mods[0].source_painter_name = "p_height_expr";
		mods[0].scale = 1.0f;
		mods[0].window = 0.0f;

		mods[1] = mods[0];
		mods[1].name = "mod_relief_neg";
		mods[1].scale = -1.0f;

		rise_blender_material mat;
		std::memset( &mat, 0, sizeof(mat) );
		mat.name = "m_grey";
		mat.model = RISE_BLENDER_MATERIAL_LAMBERT;
		mat.diffuse_painter_name = "p_grey";
		mat.double_sided = 1;

		rise_blender_light light;
		std::memset( &light, 0, sizeof(light) );
		light.name = "side_light";
		light.type = RISE_BLENDER_LIGHT_POINT;
		light.color[0] = 1.0f; light.color[1] = 1.0f; light.color[2] = 1.0f;
		light.intensity = 250.0f;
		light.position[0] = -6.0f; light.position[1] = -2.0f; light.position[2] = 0.0f;

		rise_blender_object objs[2];
		std::memset( objs, 0, sizeof(objs) );
		// quad_neg on left (-1, closer to -X light)
		objs[0].name = "quad_neg";
		objs[0].geometry_name = "quad";
		objs[0].material_name = "m_grey";
		objs[0].modifier_name = "mod_relief_neg";
		objs[0].transform[0] = 1.0f; objs[0].transform[5] = 1.0f;
		objs[0].transform[10] = 1.0f; objs[0].transform[15] = 1.0f;
		objs[0].transform[3] = -1.0f;
		objs[0].casts_shadows = 1; objs[0].receives_shadows = 1; objs[0].visible = 1;

		// quad_pos on right (+1, farther from -X light)
		objs[1] = objs[0];
		objs[1].name = "quad_pos";
		objs[1].modifier_name = "mod_relief_pos";
		objs[1].transform[3] = 1.0f;

		rise_blender_painter painters[2] = { greyP, heightP };
		rise_blender_scene scene;
		std::memset( &scene, 0, sizeof(scene) );
		scene.camera = &cam;
		scene.painters = painters; scene.num_painters = 2;
		scene.modifiers = mods; scene.num_modifiers = 2;
		scene.materials = &mat; scene.num_materials = 1;
		scene.meshes = &quadMesh; scene.num_meshes = 1;
		scene.objects = objs; scene.num_objects = 2;
		scene.lights = &light; scene.num_lights = 1;

		rise_blender_render_settings settings;
		std::memset( &settings, 0, sizeof(settings) );
		settings.width = W; settings.height = H;
		settings.pixel_samples = 4; settings.max_recursion = 2;
		settings.rasterizer_kind = RISE_BLENDER_RASTERIZER_PT_PEL;

		rise_blender_render_result res;
		std::memset( &res, 0, sizeof(res) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof(err) );
		Check( ok != 0 && res.rgba != 0, std::string( "ABI v20 ReliefModifier render ok: " ) + err );
		if( ok && res.rgba ) {
			const uint32_t cy = H / 2;
			const uint32_t lx = W / 4;
			const uint32_t rx = (3 * W) / 4;
			const float lumNeg = res.rgba[(cy * W + lx) * 4];
			const float lumPos = res.rgba[(cy * W + rx) * 4];
			Check( lumPos > lumNeg * 1.5f && lumPos > 0.05f,
				"RISE_BLENDER_MODIFIER_RELIEF tilts normal in Blinn elevation direction (pos=" +
				std::to_string( lumPos ) + " > neg=" + std::to_string( lumNeg ) + ")" );
			rise_blender_free_render_result( &res );
		}
	}
}

int Run(int argc, char** argv)
{
	std::cout << "=== Blender bridge Alpha test (DL-193) ===" << std::endl;

	const bool bufferOnly = argc == 2 && std::strcmp(argv[1], "--buffer-only") == 0;
	const bool exportOnly = argc == 2 && std::strcmp(argv[1], "--export-failure-only") == 0;
	if( !exportOnly ) TestOutputBufferSizing();
	if( !bufferOnly ) TestExportCallbackFailure();
	if( !bufferOnly && !exportOnly ) {
		TestConstantAlphaPrecision();
		TestAbiVersionAndAlphaFields();
		TestOpaqueMaterialUnaffected();
		TestAlphaCutoutUnderPixelPel();
		TestAlphaCutoutUnderPT();
		TestAlphaCutoutUnderBDPT();
		TestFilteredAndSplatFilmTransparentAlpha();
		TestBridgeTransparentFilmRegionAndExpression();
		TestBridgeObjectInfoAndReliefModifier();
	}

	std::cout << "----------------------------------------" << std::endl;
	std::cout << "checks: " << g_checks << "   failures: " << g_failures << std::endl;
	if( g_failures > 0 ) {
		std::cout << "BlenderBridgeAlphaTest: FAILED" << std::endl;
		return 1;
	}
	std::cout << "BlenderBridgeAlphaTest: PASSED" << std::endl;
	return 0;
}

} // namespace Suite_BlenderBridgeAlphaTest

// ============================================================================
//  Sub-suite: BlenderBridgeMixAttrAOTest (from BlenderBridgeMixAttrAOTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeMixAttrAOTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeMixAttrAOTest.cpp - End-to-end ABI v21 contract test
//    for the Blender native bridge (`rise_blender_bridge.h/.cpp`):
//      1. ABI v21 version & append-only struct layout offsets
//      2. Named per-corner mesh attributes (`rise_blender_mesh_attribute`)
//         validation, attachment, and live `mesh_attr3`/`mesh_attr_alpha`
//      3. `RISE_BLENDER_MATERIAL_DIELECTRIC` spatially-varying `tau` via
//         registered IPainter (`PainterRGBScalarPainter` wrapper)
//      4. `RISE_BLENDER_MATERIAL_MIX` (`mix_children`, per-leaf modifier,
//         `mix_passthrough_painter_name`, `osl_ao` weight expression,
//         and error refusals on outer emission / empty / invalid weights /
//         containment-tracking child).
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////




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

static void CheckClose( const double a, const double b, const double tol, const std::string& what )
{
	const bool ok = std::isfinite( a ) && std::fabs( a - b ) <= tol;
	++g_checks;
	if( !ok ) {
		++g_failures;
		std::cout << "  FAIL: " << what << " (got " << a << ", expected " << b << " +/- " << tol << ")" << std::endl;
	}
}

namespace {

class JobHolder
{
public:
	JobHolder() : p( 0 ) { RISE::RISE_CreateJobPriv( &p ); }
	~JobHolder() { RISE::safe_release( p ); }
	RISE::IJobPriv& operator*() const { return *p; }
	bool Valid() const { return p != 0; }
private:
	JobHolder( const JobHolder& );
	JobHolder& operator=( const JobHolder& );
	RISE::IJobPriv* p;
};

struct QuadFixture
{
	float verts[12];
	float norms[12];
	float uvs[12];
	uint32_t vidx[6];
	uint32_t nidx[6];
	uint32_t uidx[6];

	explicit QuadFixture( const float z )
	{
		const float v[12] = {
			-2.0f, -2.0f, z,
			 2.0f, -2.0f, z,
			 2.0f,  2.0f, z,
			-2.0f,  2.0f, z
		};
		const float n[12] = {
			0,0,1, 0,0,1, 0,0,1, 0,0,1
		};
		const float u[12] = {
			0,0,0, 1,0,0, 1,1,0, 0,1,0
		};
		const uint32_t idx[6] = { 0,1,2, 0,2,3 };
		std::memcpy( verts, v, sizeof( v ) );
		std::memcpy( norms, n, sizeof( n ) );
		std::memcpy( uvs, u, sizeof( u ) );
		std::memcpy( vidx, idx, sizeof( idx ) );
		std::memcpy( nidx, idx, sizeof( idx ) );
		std::memcpy( uidx, idx, sizeof( idx ) );
	}

	rise_blender_mesh MakeMesh( const char* name ) const
	{
		rise_blender_mesh m;
		std::memset( &m, 0, sizeof( m ) );
		m.name = name;
		m.vertices = verts;
		m.normals = norms;
		m.uvs = uvs;
		m.vertex_indices = vidx;
		m.normal_indices = nidx;
		m.uv_indices = uidx;
		m.num_vertices = 4;
		m.num_normals = 4;
		m.num_uvs = 4;
		m.num_triangles = 2;
		m.double_sided = 1;
		m.use_face_normals = 0;
		return m;
	}
};

rise_blender_camera MakeCamera( const uint32_t w, const uint32_t h )
{
	rise_blender_camera cam;
	std::memset( &cam, 0, sizeof( cam ) );
	cam.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
	cam.location[0] = 0.0f; cam.location[1] = 0.0f; cam.location[2] = 3.0f;
	cam.forward[0]  = 0.0f; cam.forward[1]  = 0.0f; cam.forward[2]  = -1.0f;
	cam.up[0]       = 0.0f; cam.up[1]       = 1.0f; cam.up[2]       = 0.0f;
	cam.fov_y_radians = 0.9f;
	cam.width = w;
	cam.height = h;
	cam.pixel_aspect = 1.0f;
	cam.focal_length_mm = 50.0f;
	cam.sensor_width_mm = 36.0f;
	cam.sensor_height_mm = 24.0f;
	cam.aperture_ratio = 1.0f;
	cam.scene_unit_meters = 1.0f;
	return cam;
}

rise_blender_render_settings MakeSettings( const uint32_t w, const uint32_t h, const uint32_t spp )
{
	rise_blender_render_settings s;
	std::memset( &s, 0, sizeof( s ) );
	s.width = w;
	s.height = h;
	s.pixel_samples = spp;
	s.light_samples = 1;
	s.max_recursion = 4;
	s.use_path_tracing = 1;
	s.choose_one_light = 1;
	s.rasterizer_kind = RISE_BLENDER_RASTERIZER_PT_PEL;
	s.oidn_denoise = 0;
	s.use_zsobol = 1;
	s.pixel_filter = RISE_BLENDER_PIXEL_FILTER_BOX;
	s.pixel_filter_width = 1.0f;
	return s;
}

rise_blender_object MakeIdentityObject( const char* name, const char* geom, const char* mat )
{
	rise_blender_object o;
	std::memset( &o, 0, sizeof( o ) );
	o.name = name;
	o.geometry_name = geom;
	o.material_name = mat;
	o.transform[0] = 1.0f; o.transform[5] = 1.0f; o.transform[10] = 1.0f; o.transform[15] = 1.0f;
	o.casts_shadows = 1;
	o.receives_shadows = 1;
	o.visible = 1;
	o.object_color[0] = 1.0f; o.object_color[1] = 1.0f; o.object_color[2] = 1.0f; o.object_color[3] = 1.0f;
	return o;
}

void TestAbiVersionAndLayout()
{
	Check( RISE_BLENDER_API_VERSION == 28, "RISE_BLENDER_API_VERSION is 28" );
	Check( rise_blender_api_version() == 28, "rise_blender_api_version() == 28" );
	rise_blender_capabilities caps;
	std::memset( &caps, 0, sizeof( caps ) );
	Check( rise_blender_get_capabilities( &caps ) != 0 && caps.api_version == 28u,
		"rise_blender_get_capabilities reports api_version == 28" );
	Check( RISE_BLENDER_MATERIAL_MIX == 5, "RISE_BLENDER_MATERIAL_MIX == 5" );
	Check( offsetof( rise_blender_material, mix_children ) > offsetof( rise_blender_material, dispersion_abbe ),
		"mix_children is tail-appended after dispersion_abbe" );
	Check( offsetof( rise_blender_material, num_mix_children ) > offsetof( rise_blender_material, mix_children ),
		"num_mix_children follows mix_children" );
	Check( offsetof( rise_blender_material, mix_passthrough_painter_name ) > offsetof( rise_blender_material, num_mix_children ),
		"mix_passthrough_painter_name follows num_mix_children" );
	Check( offsetof( rise_blender_mesh, named_attributes ) > offsetof( rise_blender_mesh, tangent_is_shader_direction ),
		"named_attributes is tail-appended after tangent_is_shader_direction" );
	Check( offsetof( rise_blender_mesh, num_named_attributes ) > offsetof( rise_blender_mesh, named_attributes ),
		"num_named_attributes follows named_attributes" );
}

void TestNamedMeshAttributesAndValidation()
{
	JobHolder holder;
	Check( holder.Valid(), "create job" );
	if( !holder.Valid() ) return;

	QuadFixture q( 0.0f );
	char err[256] = {0};

	// Valid attribute attachment (2 triangles = 6 corners = 24 floats)
	const float cornerRGBA[24] = {
		1,0,0,0.25f,  0,1,0,0.50f,  0,0,1,0.75f,
		1,0,0,0.25f,  0,0,1,0.75f,  1,1,0,1.00f
	};
	rise_blender_mesh_attribute attr;
	attr.name = "distance";
	attr.rgba = cornerRGBA;
	attr.num_corners = 6;

	rise_blender_mesh m = q.MakeMesh( "m_attr_ok" );
	m.named_attributes = &attr;
	m.num_named_attributes = 1;
	Check( add_mesh( *holder, m, err, sizeof( err ) ), "add_mesh accepts valid named_attributes" );

	RISE::IGeometry* pGeom = (*holder).GetGeometries()->GetItem( "m_attr_ok" );
	RISE::ITriangleMeshGeometryIndexed5* pMesh5 = dynamic_cast<RISE::ITriangleMeshGeometryIndexed5*>( pGeom );
	Check( pMesh5 != 0, "geometry implements ITriangleMeshGeometryIndexed5" );
	if( pMesh5 ) {
		Check( pMesh5->numNamedCornerAttributes() == 1u, "named attribute 'distance' attached (count == 1)" );
	}

	// Invalid payloads must fail cleanly
	rise_blender_mesh badNull = q.MakeMesh( "m_bad_null" );
	badNull.named_attributes = 0;
	badNull.num_named_attributes = 1;
	Check( !add_mesh( *holder, badNull, err, sizeof( err ) ), "rejects null named_attributes array" );

	rise_blender_mesh_attribute badCount = attr;
	badCount.num_corners = 5;
	rise_blender_mesh mBadCount = q.MakeMesh( "m_bad_count" );
	mBadCount.named_attributes = &badCount;
	mBadCount.num_named_attributes = 1;
	Check( !add_mesh( *holder, mBadCount, err, sizeof( err ) ), "rejects mismatched num_corners" );

	rise_blender_mesh_attribute badEmpty = attr;
	badEmpty.name = "";
	rise_blender_mesh mBadEmpty = q.MakeMesh( "m_bad_empty" );
	mBadEmpty.named_attributes = &badEmpty;
	mBadEmpty.num_named_attributes = 1;
	Check( !add_mesh( *holder, mBadEmpty, err, sizeof( err ) ), "rejects empty attribute name" );

	// R1 A-P2-1: duplicate attribute names rejected
	rise_blender_mesh_attribute dupAttrs[2] = { attr, attr };
	rise_blender_mesh mDup = q.MakeMesh( "m_dup_attr" );
	mDup.named_attributes = dupAttrs;
	mDup.num_named_attributes = 2;
	Check( !add_mesh( *holder, mDup, err, sizeof( err ) ), "R1 A-P2-1: rejects duplicate attribute names" );
	Check( (*holder).GetGeometries()->GetItem( "m_dup_attr" ) == 0, "R1 A-P1-5: failed mesh not orphaned in manager" );

	// R1 A-P1-5 / R2 P2-1: num_triangles * 3 overflow rejected cleanly
	rise_blender_mesh mOverflow = q.MakeMesh( "m_tri_overflow" );
	mOverflow.num_triangles = std::numeric_limits<uint32_t>::max() / 3u + 1u;
	Check( !add_mesh( *holder, mOverflow, err, sizeof( err ) ), "R1 A-P1-5: rejects num_triangles * 3 overflow" );
}

void TestMixMaterialValidationAndRefusals()
{
	JobHolder holder;
	Check( holder.Valid(), "create job" );
	if( !holder.Valid() ) return;
	char err[256] = {0};

	// Register painters, a modifier, Lambert leaf, Dielectric leaf
	rise_blender_painter pWhite;
	std::memset( &pWhite, 0, sizeof( pWhite ) );
	pWhite.name = "p_white";
	pWhite.kind = RISE_BLENDER_PAINTER_UNIFORM;
	pWhite.color[0] = 0.8f; pWhite.color[1] = 0.8f; pWhite.color[2] = 0.8f;
	pWhite.color_space = RISE_BLENDER_COLOR_LINEAR;
	Check( add_painter( *holder, pWhite, err, sizeof( err ) ), "add uniform painter" );

	rise_blender_painter pAO;
	std::memset( &pAO, 0, sizeof( pAO ) );
	pAO.name = "p_ao_w";
	pAO.kind = RISE_BLENDER_PAINTER_EXPRESSION;
	pAO.expression = "osl_ao(0.2, 4, vec3(0, 0, 0), 1)";
	Check( add_painter( *holder, pAO, err, sizeof( err ) ), "add osl_ao expression painter" );

	rise_blender_modifier modRelief;
	std::memset( &modRelief, 0, sizeof( modRelief ) );
	modRelief.name = "mod_r";
	modRelief.kind = RISE_BLENDER_MODIFIER_RELIEF;
	modRelief.source_painter_name = "p_ao_w";
	modRelief.scale = 0.1f;
	modRelief.window = 0.0f;
	Check( add_modifier( *holder, modRelief, err, sizeof( err ) ), "add relief modifier" );

	rise_blender_material mLamb;
	std::memset( &mLamb, 0, sizeof( mLamb ) );
	mLamb.name = "m_lamb";
	mLamb.model = RISE_BLENDER_MATERIAL_LAMBERT;
	mLamb.diffuse_painter_name = "p_white";
	Check( add_material( *holder, mLamb, err, sizeof( err ) ), "add lambert leaf" );

	rise_blender_material mDiel;
	std::memset( &mDiel, 0, sizeof( mDiel ) );
	mDiel.name = "m_diel";
	mDiel.model = RISE_BLENDER_MATERIAL_DIELECTRIC;
	mDiel.tau_painter_name = "0.9 0.9 0.9";
	mDiel.ior_painter_name = "1.33";
	mDiel.scatter_painter_name = "100000";
	Check( add_material( *holder, mDiel, err, sizeof( err ) ), "add dielectric material" );

	// Valid mix with expression weight + absorber + per-leaf modifier + passthrough
	rise_blender_mix_child goodChildren[2];
	goodChildren[0].material_name = "m_lamb";
	goodChildren[0].weight_painter_name = "p_ao_w";
	goodChildren[0].modifier_name = "mod_r";
	goodChildren[1].material_name = 0; // absorber
	goodChildren[1].weight_painter_name = "0.25";
	goodChildren[1].modifier_name = 0;

	rise_blender_material mMix;
	std::memset( &mMix, 0, sizeof( mMix ) );
	mMix.name = "m_mix_ok";
	mMix.model = RISE_BLENDER_MATERIAL_MIX;
	mMix.mix_children = goodChildren;
	mMix.num_mix_children = 2;
	mMix.mix_passthrough_painter_name = "0.1";
	Check( add_material( *holder, mMix, err, sizeof( err ) ), "add_material accepts valid RISE_BLENDER_MATERIAL_MIX" );
	RISE::IMaterial* pReg = (*holder).GetMaterials()->GetItem( "m_mix_ok" );
	Check( pReg != 0 && pReg->IsUnresolvedMix(), "registered material is MixMaterial" );

	// Refusals: outer emission, empty children, unknown weight, dielectric child
	rise_blender_material badEmit = mMix;
	badEmit.name = "m_mix_bad_emit";
	badEmit.emission_painter_name = "p_white";
	Check( !add_material( *holder, badEmit, err, sizeof( err ) ), "refuses outer emission on MIX" );

	rise_blender_material badEmpty = mMix;
	badEmpty.name = "m_mix_bad_empty";
	badEmpty.num_mix_children = 0;
	badEmpty.mix_children = 0;
	Check( !add_material( *holder, badEmpty, err, sizeof( err ) ), "refuses empty MIX" );

	rise_blender_mix_child badWeightChild = goodChildren[0];
	badWeightChild.weight_painter_name = "not_a_painter_or_number";
	rise_blender_material badW = mMix;
	badW.name = "m_mix_bad_weight";
	badW.mix_children = &badWeightChild;
	badW.num_mix_children = 1;
	Check( !add_material( *holder, badW, err, sizeof( err ) ), "refuses unknown mix weight name" );

	rise_blender_mix_child badDielChild = { "m_diel", "1.0", 0 };
	rise_blender_material badDiel = mMix;
	badDiel.name = "m_mix_bad_diel";
	badDiel.mix_children = &badDielChild;
	badDiel.num_mix_children = 1;
	badDiel.mix_passthrough_painter_name = 0;
	Check( !add_material( *holder, badDiel, err, sizeof( err ) ), "refuses containment-tracking dielectric inside MIX" );
	Check( std::string( err ).find( ":" ) != std::string::npos, "R1 A-P2-2: propagates MixMaterial finalize diagnostic" );

	// R1 A-P1-1: "none" sentinel must NEVER resolve to Job's black IPainter in tau or mix weight!
	rise_blender_material badDielNone = mDiel;
	badDielNone.name = "m_diel_none_tau";
	badDielNone.tau_painter_name = "none";
	Check( !add_material( *holder, badDielNone, err, sizeof( err ) ), "R1 A-P1-1: dielectric refuses tau='none'" );

	rise_blender_mix_child badNoneWeight = { "m_lamb", "none", 0 };
	rise_blender_material badMixNone = mMix;
	badMixNone.name = "m_mix_none_w";
	badMixNone.mix_children = &badNoneWeight;
	badMixNone.num_mix_children = 1;
	badMixNone.mix_passthrough_painter_name = 0;
	Check( !add_material( *holder, badMixNone, err, sizeof( err ) ), "R1 A-P1-1: mix refuses weight='none'" );
}

void TestEndToEndDielectricNamedAttrRender()
{
	// Render a closed dielectric slab of thickness 1.0 (front face z=0, back face z=-1;
	// IOR = 1.0001 so rays pass straight through with ~0 Fresnel).  DielectricSPF applies
	// Beer's-law `pow(tau, distance)` on EXIT (`bFromInside == true`, distance = 1.0),
	// so `tau_painter_name = p_tint_expr` (`mesh_attr3("tint")`) transmits RED on the
	// bottom-right half (x > y) and BLUE on the top-left half (x < y) against white env!
	const uint32_t W = 24, H = 24;
	rise_blender_camera cam = MakeCamera( W, H );
	rise_blender_render_settings settings = MakeSettings( W, H, 8 );

	rise_blender_painter painters[2];
	std::memset( painters, 0, sizeof( painters ) );
	painters[0].name = "p_env";
	painters[0].kind = RISE_BLENDER_PAINTER_UNIFORM;
	painters[0].color[0] = 1.0f; painters[0].color[1] = 1.0f; painters[0].color[2] = 1.0f;
	painters[0].color_space = RISE_BLENDER_COLOR_LINEAR;

	painters[1].name = "p_tint_expr";
	painters[1].kind = RISE_BLENDER_PAINTER_EXPRESSION;
	painters[1].expression = "mesh_attr3(\"tint\")";

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = "m_water_attr";
	mat.model = RISE_BLENDER_MATERIAL_DIELECTRIC;
	mat.tau_painter_name = "p_tint_expr";
	mat.ior_painter_name = "1.0001";
	mat.scatter_painter_name = "1000000";
	mat.double_sided = 1;

	// Closed axis-aligned box [-2, 2] x [-2, 2] x [-1, 0] (12 triangles, 36 corners).
	// Outward normals; front (+Z at z=0) and back (-Z at z=-1) split along diagonal x=y
	// so bottom-right (+x, -y) carries RED (0.9, 0.1, 0.1) and top-left (-x, +y) carries BLUE (0.1, 0.1, 0.9).
	const float verts[24] = {
		-2.0f, -2.0f,  0.0f,   2.0f, -2.0f,  0.0f,   2.0f,  2.0f,  0.0f,  -2.0f,  2.0f,  0.0f, // 0..3 front z=0
		-2.0f, -2.0f, -1.0f,   2.0f, -2.0f, -1.0f,   2.0f,  2.0f, -1.0f,  -2.0f,  2.0f, -1.0f  // 4..7 back  z=-1
	};
	const float norms[18] = {
		 0, 0, 1,   0, 0,-1,   1, 0, 0,  -1, 0, 0,   0, 1, 0,   0,-1, 0
	};
	const float uvs[12] = { 0,0,0, 1,0,0, 1,1,0, 0,1,0 };
	const uint32_t vidx[36] = {
		// Front (+Z): tri0 BR (0,1,2), tri1 TL (0,2,3)
		0,1,2,  0,2,3,
		// Back (-Z): tri2 BR (4,6,5), tri3 TL (4,7,6)
		4,6,5,  4,7,6,
		// +X, -X, +Y, -Y sides to close the volume cleanly
		1,5,6,  1,6,2,
		4,0,3,  4,3,7,
		3,2,6,  3,6,7,
		4,5,1,  4,1,0
	};
	const uint32_t nidx[36] = {
		0,0,0, 0,0,0,
		1,1,1, 1,1,1,
		2,2,2, 2,2,2,
		3,3,3, 3,3,3,
		4,4,4, 4,4,4,
		5,5,5, 5,5,5
	};
	const uint32_t uidx[36] = {
		0,1,2, 0,2,3,  0,2,1, 0,3,2,
		0,1,2, 0,2,3,  0,1,2, 0,2,3,
		0,1,2, 0,2,3,  0,1,2, 0,2,3
	};
	float tintRGBA[36 * 4];
	for( int t = 0; t < 12; ++t ) {
		const bool isBlue = ( t == 1 || t == 3 );
		for( int k = 0; k < 3; ++k ) {
			const int base = ( t * 3 + k ) * 4;
			tintRGBA[base + 0] = isBlue ? 0.1f : 0.9f;
			tintRGBA[base + 1] = 0.1f;
			tintRGBA[base + 2] = isBlue ? 0.9f : 0.1f;
			tintRGBA[base + 3] = 1.0f;
		}
	}
	rise_blender_mesh_attribute attr = { "tint", tintRGBA, 36 };
	rise_blender_mesh mesh;
	std::memset( &mesh, 0, sizeof( mesh ) );
	mesh.name = "mesh_water";
	mesh.vertices = verts;
	mesh.normals = norms;
	mesh.uvs = uvs;
	mesh.vertex_indices = vidx;
	mesh.normal_indices = nidx;
	mesh.uv_indices = uidx;
	mesh.num_vertices = 8;
	mesh.num_normals = 6;
	mesh.num_uvs = 4;
	mesh.num_triangles = 12;
	mesh.double_sided = 1;
	mesh.use_face_normals = 0;
	mesh.named_attributes = &attr;
	mesh.num_named_attributes = 1;

	rise_blender_object obj = MakeIdentityObject( "obj_water", "mesh_water", "m_water_attr" );

	rise_blender_scene scene;
	std::memset( &scene, 0, sizeof( scene ) );
	scene.camera = &cam;
	scene.painters = painters;
	scene.num_painters = 2;
	scene.materials = &mat;
	scene.num_materials = 1;
	scene.meshes = &mesh;
	scene.num_meshes = 1;
	scene.objects = &obj;
	scene.num_objects = 1;
	scene.world_radiance_painter_name = "p_env";
	scene.world_radiance_scale = 1.0f;
	scene.world_radiance_is_background = 1;

	rise_blender_render_result res;
	std::memset( &res, 0, sizeof( res ) );
	char err[512] = {0};
	const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof( err ) );
	Check( ok != 0, std::string( "dielectric named-attr render succeeded: " ) + err );
	if( ok && res.rgba ) {
		// RISE output image is top-down: (x=18, y=18) is bottom-right (+x, -y -> Tri 0 -> RED);
		// (x=5, y=5) is top-left (-x, +y -> Tri 1 -> BLUE).
		const size_t idxBR = ( size_t( 18 ) * W + 18 ) * 4;
		const size_t idxTL = ( size_t( 5 ) * W + 5 ) * 4;
		const float brR = res.rgba[idxBR + 0], brB = res.rgba[idxBR + 2];
		const float tlR = res.rgba[idxTL + 0], tlB = res.rgba[idxTL + 2];
		Check( brR > 0.6f && brR > brB * 3.0f, "bottom-right triangle transmits spatially-varying RED tau" );
		Check( tlB > 0.6f && tlB > tlR * 3.0f, "top-left triangle transmits spatially-varying BLUE tau" );
	}
	rise_blender_free_render_result( &res );
}

void TestEndToEndMixPassthroughRender()
{
	// Front quad: 0.5 Red(0.8,0,0) + 0.5 passthrough; Back quad: emissive Green (0, 0.8, 0) * pi -> radiance 0.8 G.
	// Uniform white env -> front reflects 0.5 * 0.8 = 0.40 R, back seen 50% -> 0.40 G!
	const uint32_t W = 24, H = 24;
	rise_blender_camera cam = MakeCamera( W, H );
	rise_blender_render_settings settings = MakeSettings( W, H, 64 );

	rise_blender_painter painters[5];
	std::memset( painters, 0, sizeof( painters ) );
	painters[0].name = "p_env";
	painters[0].kind = RISE_BLENDER_PAINTER_UNIFORM;
	painters[0].color[0] = 1.0f; painters[0].color[1] = 1.0f; painters[0].color[2] = 1.0f;
	painters[0].color_space = RISE_BLENDER_COLOR_LINEAR;

	painters[1].name = "p_red";
	painters[1].kind = RISE_BLENDER_PAINTER_UNIFORM;
	painters[1].color[0] = 0.8f; painters[1].color[1] = 0.0f; painters[1].color[2] = 0.0f;
	painters[1].color_space = RISE_BLENDER_COLOR_LINEAR;

	painters[2].name = "p_black";
	painters[2].kind = RISE_BLENDER_PAINTER_UNIFORM;
	painters[2].color_space = RISE_BLENDER_COLOR_LINEAR;

	painters[3].name = "p_emit_green";
	painters[3].kind = RISE_BLENDER_PAINTER_UNIFORM;
	painters[3].color[0] = 0.0f; painters[3].color[1] = 0.8f * 3.14159265f; painters[3].color[2] = 0.0f;
	painters[3].color_space = RISE_BLENDER_COLOR_LINEAR;

	painters[4].name = "p_half_expr";
	painters[4].kind = RISE_BLENDER_PAINTER_EXPRESSION;
	painters[4].expression = "0.5";

	rise_blender_mix_child child = { "m_red", "p_half_expr", 0 };

	rise_blender_material mats[3];
	std::memset( mats, 0, sizeof( mats ) );
	mats[0].name = "m_red";
	mats[0].model = RISE_BLENDER_MATERIAL_LAMBERT;
	mats[0].diffuse_painter_name = "p_red";
	mats[0].double_sided = 1;

	mats[1].name = "m_mix_front";
	mats[1].model = RISE_BLENDER_MATERIAL_MIX;
	mats[1].mix_children = &child;
	mats[1].num_mix_children = 1;
	mats[1].mix_passthrough_painter_name = "p_half_expr";
	mats[1].double_sided = 1;

	mats[2].name = "m_back_green";
	mats[2].model = RISE_BLENDER_MATERIAL_LAMBERT;
	mats[2].diffuse_painter_name = "p_black";
	mats[2].emission_painter_name = "p_emit_green";
	mats[2].double_sided = 1;

	QuadFixture qFront( 0.0f );
	QuadFixture qBack( -0.5f );
	rise_blender_mesh meshes[2] = { qFront.MakeMesh( "g_front" ), qBack.MakeMesh( "g_back" ) };
	rise_blender_object objs[2] = {
		MakeIdentityObject( "o_front", "g_front", "m_mix_front" ),
		MakeIdentityObject( "o_back", "g_back", "m_back_green" )
	};

	rise_blender_scene scene;
	std::memset( &scene, 0, sizeof( scene ) );
	scene.camera = &cam;
	scene.painters = painters;
	scene.num_painters = 5;
	scene.materials = mats;
	scene.num_materials = 3;
	scene.meshes = meshes;
	scene.num_meshes = 2;
	scene.objects = objs;
	scene.num_objects = 2;
	scene.world_radiance_painter_name = "p_env";
	scene.world_radiance_scale = 1.0f;
	scene.world_radiance_is_background = 1;

	rise_blender_render_result res;
	std::memset( &res, 0, sizeof( res ) );
	char err[512] = {0};
	const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof( err ) );
	Check( ok != 0, std::string( "mix passthrough render succeeded: " ) + err );
	if( ok && res.rgba ) {
		double sumR = 0, sumG = 0;
		int count = 0;
		for( uint32_t y = 8; y < 16; ++y ) {
			for( uint32_t x = 8; x < 16; ++x ) {
				const size_t idx = ( size_t( y ) * W + x ) * 4;
				sumR += res.rgba[idx + 0];
				sumG += res.rgba[idx + 1];
				++count;
			}
		}
		CheckClose( sumR / count, 0.40, 0.05, "MIX front 0.5 Red reflects 0.40" );
		CheckClose( sumG / count, 0.40, 0.05, "MIX 0.5 passthrough reveals 0.40 Green background" );
	}
	rise_blender_free_render_result( &res );
}

// -----------------------------------------------------------------------------
// 6. ABI v22 progress_info_callback (RenderETAEstimator + stage titles + cancel)
// -----------------------------------------------------------------------------
void TestProgressInfoAndETA()
{
	struct ProgressRecord {
		float progress;
		double elapsed;
		double remaining;
		int has_remaining;
		std::string title;
	};
	struct Collector {
		std::vector<ProgressRecord> records;
		bool cancel_on_building = false;
		bool cancel_on_first_raster = false;
		bool cancel_on_mlt_progress = false;
		int delay_ms_per_raster_tick = 0;
		int delayed_ticks = 0;
	};

	auto on_progress_info = []( void* ud, const rise_blender_progress_info* info ) -> int {
		if( !ud || !info ) return 1;
		Collector* col = static_cast<Collector*>( ud );
		ProgressRecord rec;
		rec.progress = info->progress;
		rec.elapsed = info->elapsed_seconds;
		rec.remaining = info->remaining_seconds;
		rec.has_remaining = info->has_remaining;
		rec.title = info->title ? info->title : "";
		col->records.push_back( rec );
		if( col->cancel_on_building && rec.title == "Building scene" ) {
			return 0;
		}
		if( col->cancel_on_first_raster && rec.title == "Rasterizing Scene" && rec.progress >= 0.0f ) {
			return 0;
		}
		if( col->cancel_on_mlt_progress && rec.title.find( "MLT" ) != std::string::npos && rec.progress >= 0.0f ) {
			return 0;
		}
		if( col->delay_ms_per_raster_tick > 0 && rec.title == "Rasterizing Scene" &&
			rec.progress >= 0.0f && rec.progress < 0.9f && col->delayed_ticks < 10 ) {
			++col->delayed_ticks;
			std::this_thread::sleep_for( std::chrono::milliseconds( col->delay_ms_per_raster_tick ) );
		}
		return 1;
	};

	// (a) Direct ProgressBridge edge-input contract (NaN / Inf / total <= 0 / out-of-order / post-cancel SetTitle).
	{
		Collector col;
		ProgressBridge pb( 0, on_progress_info, &col );
		pb.SetTitle( "  Rasterizing Scene:  " );
		Check( !col.records.empty() && col.records.back().title == "Rasterizing Scene",
			"ProgressBridge trims leading/trailing whitespace and colon" );
		Check( pb.Progress( 5.0, 10.0 ), "Progress(5, 10) continues" );
		CheckClose( col.records.back().progress, 0.5, 1e-5, "Progress(5, 10) -> 0.5" );
		// total <= 0 and NaN / Inf must not reset pMax or emit 0%
		const size_t before_bad = col.records.size();
		Check( pb.Progress( 0.0, 0.0 ), "Progress(0, 0) ignored safely" );
		Check( pb.Progress( 1.0, -5.0 ), "Progress(1, -5) ignored safely" );
		Check( pb.Progress( std::numeric_limits<double>::quiet_NaN(), 10.0 ), "NaN progress ignored safely" );
		Check( pb.Progress( std::numeric_limits<double>::infinity(), 10.0 ), "Inf progress ignored safely" );
		Check( col.records.size() == before_bad, "degenerate progress inputs do not emit bogus callbacks" );
		// Small backward tile reordering keeps pMax at 0.5
		Check( pb.Progress( 4.5, 10.0 ), "out-of-order backward tile continues" );
		CheckClose( col.records.back().progress, 0.5, 1e-5, "out-of-order tile preserves pMax == 0.5" );
		// Repeated identical title does not reset progress/ETA
		const size_t before_dup_title = col.records.size();
		pb.SetTitle( "Rasterizing Scene: " );
		Check( col.records.size() == before_dup_title, "duplicate SetTitle is a no-op" );
		// Cancel then verify post-cancel SetTitle is suppressed (P2-1)
		col.cancel_on_first_raster = true;
		Check( !pb.Progress( 6.0, 10.0 ), "Progress returns false when callback cancels" );
		Check( pb.IsCancelled() && pb.Aborted(), "ProgressBridge marks cancelled" );
		const size_t after_cancel = col.records.size();
		pb.SetTitle( "Denoising: " );
		Check( col.records.size() == after_cancel, "post-cancel SetTitle does not emit Denoising" );
	}

	auto make_uniform = []( const char* name, float r, float g, float b ) {
		rise_blender_painter p;
		std::memset( &p, 0, sizeof( p ) );
		p.name = name;
		p.kind = RISE_BLENDER_PAINTER_UNIFORM;
		p.color[0] = r; p.color[1] = g; p.color[2] = b;
		return p;
	};

	const uint32_t W = 32, H = 32;
	rise_blender_camera cam = MakeCamera( W, H );
	rise_blender_render_settings settings = MakeSettings( W, H, 4 );
	settings.progressive_enabled = 1;
	settings.progressive_samples_per_pass = 1;
	rise_blender_capabilities caps;
	std::memset( &caps, 0, sizeof( caps ) );
	rise_blender_get_capabilities( &caps );
	settings.oidn_denoise = caps.supports_oidn ? 1 : 0;

	rise_blender_painter painters[2] = {
		make_uniform( "p_env", 1.0f, 1.0f, 1.0f ),
		make_uniform( "p_gray", 0.5f, 0.5f, 0.5f )
	};

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = "m_gray";
	mat.model = RISE_BLENDER_MATERIAL_LAMBERT;
	mat.diffuse_painter_name = "p_gray";

	QuadFixture quad( 0.0f );
	rise_blender_mesh mesh = quad.MakeMesh( "g_quad" );
	rise_blender_object obj = MakeIdentityObject( "o_quad", "g_quad", "m_gray" );

	rise_blender_scene scene;
	std::memset( &scene, 0, sizeof( scene ) );
	scene.camera = &cam;
	scene.painters = painters;
	scene.num_painters = 2;
	scene.materials = &mat;
	scene.num_materials = 1;
	scene.meshes = &mesh;
	scene.num_meshes = 1;
	scene.objects = &obj;
	scene.num_objects = 1;
	scene.world_radiance_painter_name = "p_env";
	scene.world_radiance_scale = 1.0f;
	scene.world_radiance_is_background = 1;

	// (b) Progressive multi-pass render with simulated tile latency crossing RenderETAEstimator's
	//     2.0 s warmup so we exercise has_remaining == 1 end-to-end, plus Denoising stage.
	{
		Collector col;
		col.delay_ms_per_raster_tick = 260;
		rise_blender_render_settings s_eta = settings;
		s_eta.pixel_samples = 16;
		s_eta.progressive_samples_per_pass = 1;
		rise_blender_render_result res;
		std::memset( &res, 0, sizeof( res ) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene_ex(
			&scene, &s_eta, 0, on_progress_info, 0, &col, &res, err, sizeof( err ) );
		Check( ok != 0, std::string( "ABI v22 render_scene_ex succeeded: " ) + err );
		Check( !col.records.empty(), "ABI v22 emitted progress_info events" );
		if( !col.records.empty() ) {
			Check( col.records.front().title == "Building scene",
				"first progress_info stage is 'Building scene'" );
			Check( col.records.front().progress < 0.0f && col.records.front().has_remaining == 0,
				"Building scene stage is indeterminate with has_remaining == 0" );
		}

		int raster_title_resets = 0;
		int raster_progress_ticks = 0;
		int valid_eta_ticks = 0;
		float prev_raster_prog = -1.0f;
		bool raster_monotonic = true;
		bool all_finite_nonneg_elapsed = true;
		bool any_trailing_colon = false;
		bool saw_denoising = false;

		for( size_t i = 0; i < col.records.size(); ++i ) {
			const ProgressRecord& r = col.records[i];
			if( !r.title.empty() && ( r.title.back() == ':' || r.title.back() == ' ' ) ) {
				any_trailing_colon = true;
			}
			if( !std::isfinite( r.elapsed ) || r.elapsed < 0.0 ) {
				all_finite_nonneg_elapsed = false;
			}
			if( r.has_remaining ) {
				if( !std::isfinite( r.remaining ) || r.remaining < 0.0 ) {
					all_finite_nonneg_elapsed = false;
				}
				if( r.title == "Rasterizing Scene" && r.progress < 1.0f && r.remaining > 0.0 ) {
					++valid_eta_ticks;
				}
			}
			if( r.title == "Rasterizing Scene" ) {
				if( r.progress < 0.0f ) {
					++raster_title_resets;
				} else {
					++raster_progress_ticks;
					if( r.progress < prev_raster_prog - 1e-6f || r.progress > 1.0f + 1e-6f ) {
						raster_monotonic = false;
					}
					prev_raster_prog = r.progress;
				}
			} else if( r.title == "Denoising" ) {
				saw_denoising = true;
				Check( r.progress < 0.0f && r.has_remaining == 0,
					"Denoising stage clears ETA (indeterminate)" );
			}
		}

		Check( !any_trailing_colon, "progress_info titles strip trailing colon/whitespace" );
		Check( all_finite_nonneg_elapsed, "elapsed and remaining seconds are finite and non-negative" );
		Check( raster_title_resets == 1,
			"progressive multi-pass emits Rasterizing Scene title reset exactly once" );
		Check( raster_progress_ticks > 0, "Rasterizing Scene emitted progress ticks" );
		Check( valid_eta_ticks > 0, "RenderETAEstimator warmed up and reported positive remaining_seconds" );
		Check( raster_monotonic, "Rasterizing Scene progress is monotonic in [0, 1]" );
		if( caps.supports_oidn ) {
			Check( saw_denoising, "OIDN-enabled render emitted Denoising stage title" );
		}
		rise_blender_free_render_result( &res );
	}

	// (c) Cancel during Building scene aborts before rasterization starts.
	{
		Collector col;
		col.cancel_on_building = true;
		rise_blender_render_result res;
		std::memset( &res, 0, sizeof( res ) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene_ex(
			&scene, &settings, 0, on_progress_info, 0, &col, &res, err, sizeof( err ) );
		Check( ok == 0, "cancelling on Building scene aborts cleanly" );
		Check( std::string( err ).find( "canceled" ) != std::string::npos,
			"Building scene cancel reports 'canceled'" );
		Check( col.records.size() == 1 && col.records[0].title == "Building scene",
			"Building scene cancel does not proceed to Rasterizing Scene" );
		rise_blender_free_render_result( &res );
	}

	// (d) Cancel during OIDN-enabled rasterization suppresses post-cancel Denoising title (P2-1).
	{
		Collector col;
		col.cancel_on_first_raster = true;
		rise_blender_render_result res;
		std::memset( &res, 0, sizeof( res ) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene_ex(
			&scene, &settings, 0, on_progress_info, 0, &col, &res, err, sizeof( err ) );
		Check( ok == 0, "cancelling OIDN-enabled render returns 0" );
		Check( std::string( err ).find( "canceled" ) != std::string::npos,
			"canceled OIDN-enabled render reports 'canceled'" );
		bool saw_denoise_after_cancel = false;
		for( size_t i = 0; i < col.records.size(); ++i ) {
			if( col.records[i].title == "Denoising" ) saw_denoise_after_cancel = true;
		}
		Check( !saw_denoise_after_cancel, "canceled OIDN render does not emit Denoising stage title" );
		rise_blender_free_render_result( &res );
	}

	// (e) Cancel during MLT returns canceled (red-proves P1-2: MLT LastRenderCompleted() == true).
	{
		Collector col;
		col.cancel_on_mlt_progress = true;
		rise_blender_render_settings s_mlt = MakeSettings( W, H, 4 );
		s_mlt.rasterizer_kind = RISE_BLENDER_RASTERIZER_MLT_PEL;
		s_mlt.mlt_bootstrap = 500;
		s_mlt.mlt_chains = 2;
		s_mlt.mlt_mutations_per_pixel = 4;
		s_mlt.oidn_denoise = 0;
		rise_blender_render_result res;
		std::memset( &res, 0, sizeof( res ) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene_ex(
			&scene, &s_mlt, 0, on_progress_info, 0, &col, &res, err, sizeof( err ) );
		Check( ok == 0, "cancelling MLT render returns 0 (P1-2)" );
		Check( std::string( err ).find( "canceled" ) != std::string::npos,
			"canceled MLT render reports 'canceled' rather than success or missing buffer (P1-2)" );
		rise_blender_free_render_result( &res );
	}

	// (f) Legacy rise_blender_render_scene with legacy progress_callback continues to work.
	{
		struct LegacyCol {
			int title_calls = 0;
			int prog_calls = 0;
		} lcol;
		auto legacy_cb = []( void* ud, float prog, const char* title ) -> int {
			LegacyCol* lc = static_cast<LegacyCol*>( ud );
			if( title && title[0] ) ++lc->title_calls;
			if( prog >= 0.0f ) ++lc->prog_calls;
			return 1;
		};
		rise_blender_render_settings s_legacy = MakeSettings( W, H, 4 );
		s_legacy.progressive_enabled = 1;
		s_legacy.progressive_samples_per_pass = 1;
		rise_blender_render_result res;
		std::memset( &res, 0, sizeof( res ) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene(
			&scene, &s_legacy, legacy_cb, 0, &lcol, &res, err, sizeof( err ) );
		Check( ok != 0, std::string( "legacy rise_blender_render_scene succeeded: " ) + err );
		Check( lcol.title_calls > 0 && lcol.prog_calls > 0,
			"legacy progress_callback receives both title and progress events" );
		rise_blender_free_render_result( &res );
	}

	// (g) Non-progressive PT transitions from "Building scene" to "Rasterizing Scene"
	//     before emitting progress ticks (Round 2 P2-1).
	{
		Collector col;
		rise_blender_render_settings s_nonprog = MakeSettings( W, H, 2 );
		s_nonprog.progressive_enabled = 0;
		s_nonprog.oidn_denoise = 0;
		rise_blender_render_result res;
		std::memset( &res, 0, sizeof( res ) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene_ex(
			&scene, &s_nonprog, 0, on_progress_info, 0, &col, &res, err, sizeof( err ) );
		Check( ok != 0, std::string( "non-progressive render_scene_ex succeeded: " ) + err );
		bool saw_raster_title = false;
		bool any_building_progress = false;
		for( size_t i = 0; i < col.records.size(); ++i ) {
			if( col.records[i].title == "Rasterizing Scene" ) {
				saw_raster_title = true;
			}
			if( col.records[i].title == "Building scene" && col.records[i].progress >= 0.0f ) {
				any_building_progress = true;
			}
		}
		Check( saw_raster_title, "non-progressive PT transitions to 'Rasterizing Scene'" );
		Check( !any_building_progress, "non-progressive PT never reports raster progress under 'Building scene'" );
		rise_blender_free_render_result( &res );
	}
}

void TestWrapModeAndExpressionAlpha()
{
	// Verify ABI v23 wrap_mode validation (0=Clamp, 1=Repeat, 2=Mirror, invalid clamps to 0)
	// and scalar ExpressionPainter alpha coverage (reads channel 0 instead of CHAN_A=1.0).
	const uint32_t W = 24, H = 24;
	rise_blender_camera cam = MakeCamera( W, H );
	rise_blender_render_settings settings = MakeSettings( W, H, 4 );
	settings.progressive_enabled = 0;
	settings.oidn_denoise = 0;

	rise_blender_painter painters[3];
	std::memset( painters, 0, sizeof( painters ) );
	painters[0].name = "p_env";
	painters[0].kind = RISE_BLENDER_PAINTER_UNIFORM;
	painters[0].color[0] = 0.0f; painters[0].color[1] = 0.0f; painters[0].color[2] = 1.0f; // blue sky
	painters[0].color_space = RISE_BLENDER_COLOR_LINEAR;

	painters[1].name = "p_red";
	painters[1].kind = RISE_BLENDER_PAINTER_UNIFORM;
	painters[1].color[0] = 3.14159f; painters[1].color[1] = 0.0f; painters[1].color[2] = 0.0f;
	painters[1].color_space = RISE_BLENDER_COLOR_LINEAR;

	// Scalar expression alpha: left half (u < 0.5) opaque (1.0), right half transparent (0.0)
	painters[2].name = "p_alpha_expr";
	painters[2].kind = RISE_BLENDER_PAINTER_EXPRESSION;
	painters[2].expression = "select(u < 0.5, 1, 0)";
	painters[2].wrap_mode = 99; // out-of-range wrap_mode must not crash or fail

	rise_blender_material mat;
	std::memset( &mat, 0, sizeof( mat ) );
	mat.name = "m_expr_alpha";
	mat.model = RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;
	mat.base_color_painter_name = "p_red";
	mat.metallic_painter_name = "0.0";
	mat.roughness_painter_name = "1.0";
	mat.emission_painter_name = "p_red";
	mat.double_sided = 1;
	mat.alpha_mode = RISE_BLENDER_ALPHA_CLIP;
	mat.alpha = 1.0f;
	mat.alpha_threshold = 0.5f;
	mat.alpha_texture_painter_name = "p_alpha_expr";

	const float verts[12] = { -2.0f,-2.0f,0.0f, 2.0f,-2.0f,0.0f, 2.0f,2.0f,0.0f, -2.0f,2.0f,0.0f };
	const float norms[3]  = { 0.0f, 0.0f, 1.0f };
	const float uvs[12]   = { 0.0f,0.0f,0.0f, 1.0f,0.0f,0.0f, 1.0f,1.0f,0.0f, 0.0f,1.0f,0.0f };
	const uint32_t vidx[6] = { 0,1,2, 0,2,3 };
	const uint32_t nidx[6] = { 0,0,0, 0,0,0 };
	const uint32_t uidx[6] = { 0,1,2, 0,2,3 };

	rise_blender_mesh mesh;
	std::memset( &mesh, 0, sizeof( mesh ) );
	mesh.name = "quad_alpha";
	mesh.vertices = verts; mesh.num_vertices = 4;
	mesh.normals = norms; mesh.num_normals = 1;
	mesh.uvs = uvs; mesh.num_uvs = 4;
	mesh.vertex_indices = vidx; mesh.normal_indices = nidx; mesh.uv_indices = uidx;
	mesh.num_triangles = 2;
	mesh.double_sided = 1;

	rise_blender_object obj = MakeIdentityObject( "obj_alpha", "quad_alpha", "m_expr_alpha" );

	rise_blender_scene scene;
	std::memset( &scene, 0, sizeof( scene ) );
	scene.camera = &cam;
	scene.painters = painters; scene.num_painters = 3;
	scene.materials = &mat; scene.num_materials = 1;
	scene.meshes = &mesh; scene.num_meshes = 1;
	scene.objects = &obj; scene.num_objects = 1;
	scene.world_radiance_painter_name = "p_env";
	scene.world_radiance_scale = 1.0f;
	scene.world_radiance_is_background = 1;

	rise_blender_render_result res;
	std::memset( &res, 0, sizeof( res ) );
	char err[512] = {0};
	const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof( err ) );
	Check( ok != 0, std::string( "expression alpha render succeeded: " ) + err );
	if( ok && res.rgba ) {
		const size_t leftIdx  = ( ( H / 2 ) * W + ( W / 4 ) ) * 4;
		const size_t rightIdx = ( ( H / 2 ) * W + ( 3 * W / 4 ) ) * 4;
		Check( res.rgba[leftIdx + 0] > 0.5f && res.rgba[leftIdx + 2] < 0.2f,
			"expression alpha left half (u<0.5) renders opaque red" );
		Check( res.rgba[rightIdx + 2] > 0.5f && res.rgba[rightIdx + 0] < 0.2f,
			"expression alpha right half (u>0.5) clips to blue sky" );
	}
	rise_blender_free_render_result( &res );
}

void TestPhase3BlendedModifierAndCameraRayGlass()
{
	// 1. Verify RISE_BLENDER_MODIFIER_STACK and RISE_BLENDER_MODIFIER_BLEND registration
	{
		JobHolder holder;
		char err[512] = {0};
		rise_blender_painter h1, h2, wExpr;
		std::memset( &h1, 0, sizeof( h1 ) );
		std::memset( &h2, 0, sizeof( h2 ) );
		std::memset( &wExpr, 0, sizeof( wExpr ) );
		h1.name = "p_h1"; h1.kind = RISE_BLENDER_PAINTER_EXPRESSION; h1.expression = "P.x";
		h2.name = "p_h2"; h2.kind = RISE_BLENDER_PAINTER_EXPRESSION; h2.expression = "P.y";
		wExpr.name = "p_bw"; wExpr.kind = RISE_BLENDER_PAINTER_EXPRESSION; wExpr.expression = "0.5";
		Check( add_painter( *holder, h1, err, sizeof( err ) ), "add relief height painter 1" );
		Check( add_painter( *holder, h2, err, sizeof( err ) ), "add relief height painter 2" );
		Check( add_painter( *holder, wExpr, err, sizeof( err ) ), "add blend weight painter" );

		rise_blender_modifier r1, r2, mStack, mBlend, mBlendExpr;
		std::memset( &r1, 0, sizeof( r1 ) );
		std::memset( &r2, 0, sizeof( r2 ) );
		std::memset( &mStack, 0, sizeof( mStack ) );
		std::memset( &mBlend, 0, sizeof( mBlend ) );
		std::memset( &mBlendExpr, 0, sizeof( mBlendExpr ) );
		r1.name = "mod_r1"; r1.kind = RISE_BLENDER_MODIFIER_RELIEF; r1.source_painter_name = "p_h1"; r1.scale = 0.1f;
		r2.name = "mod_r2"; r2.kind = RISE_BLENDER_MODIFIER_RELIEF; r2.source_painter_name = "p_h2"; r2.scale = 0.1f;
		Check( add_modifier( *holder, r1, err, sizeof( err ) ), "add relief modifier 1" );
		Check( add_modifier( *holder, r2, err, sizeof( err ) ), "add relief modifier 2" );

		const char* stackMembers[2] = { "mod_r1", "mod_r2" };
		mStack.name = "mod_stack";
		mStack.kind = RISE_BLENDER_MODIFIER_STACK;
		mStack.stack_member_names = stackMembers;
		mStack.num_stack_members = 2;
		Check( add_modifier( *holder, mStack, err, sizeof( err ) ), "add RISE_BLENDER_MODIFIER_STACK" );

		mBlend.name = "mod_blend_lit";
		mBlend.kind = RISE_BLENDER_MODIFIER_BLEND;
		mBlend.blend_a_name = "mod_r1";
		mBlend.blend_b_name = "mod_r2";
		mBlend.blend_weight_painter_name = "0.5";
		Check( add_modifier( *holder, mBlend, err, sizeof( err ) ), "add RISE_BLENDER_MODIFIER_BLEND (literal)" );

		mBlendExpr.name = "mod_blend_expr";
		mBlendExpr.kind = RISE_BLENDER_MODIFIER_BLEND;
		mBlendExpr.blend_a_name = "mod_r1";
		mBlendExpr.blend_b_name = 0; // null = unperturbed normal
		mBlendExpr.blend_weight_painter_name = "p_bw";
		Check( add_modifier( *holder, mBlendExpr, err, sizeof( err ) ), "add RISE_BLENDER_MODIFIER_BLEND (expression)" );
	}

	// 2. End-to-end architectural glass render:
	//    A window pane covering x in [-2, 0.2] at z = 0 uses
	//    Mix(Transparent, EmissiveGreen, Factor = osl_is_camera_ray()), in front
	//    of a full white diffuse backdrop at z = -1 under a black environment.
	//    A point light at (-1.5, 0, +1.0) illuminates the right half of the
	//    backdrop (x > 0.2, z = -1) along shadow rays that cross z = 0 inside
	//    quad_glass (x ~ -0.35):
	//    - Camera hitting left half (x < 0) sees GREEN glass (osl_is_camera_ray() == 1).
	//    - Camera hitting right half (x > 0.2) sees white diffuse backdrop lit
	//      through the glass pane (shadow ray sees osl_is_camera_ray() == 0 ->
	//      transparent passthrough == 1 -> unoccluded!).
	{
		const uint32_t W = 24, H = 24;
		rise_blender_camera cam = MakeCamera( W, H );
		rise_blender_render_settings settings = MakeSettings( W, H, 8 );
		settings.progressive_enabled = 0;
		settings.oidn_denoise = 0;

		rise_blender_painter painters[5];
		std::memset( painters, 0, sizeof( painters ) );
		painters[0].name = "p_env";
		painters[0].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[0].color[0] = 0.0f; painters[0].color[1] = 0.0f; painters[0].color[2] = 0.0f;
		painters[1].name = "p_green";
		painters[1].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[1].color[0] = 0.0f; painters[1].color[1] = 3.14159f; painters[1].color[2] = 0.0f;
		painters[2].name = "p_w_cam";
		painters[2].kind = RISE_BLENDER_PAINTER_EXPRESSION;
		painters[2].expression = "osl_is_camera_ray()";
		painters[3].name = "p_w_pass";
		painters[3].kind = RISE_BLENDER_PAINTER_EXPRESSION;
		painters[3].expression = "1 - osl_is_camera_ray()";
		painters[4].name = "p_white";
		painters[4].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[4].color[0] = 1.0f; painters[4].color[1] = 1.0f; painters[4].color[2] = 1.0f;

		rise_blender_material mats[3];
		std::memset( mats, 0, sizeof( mats ) );
		mats[0].name = "m_glass_leaf";
		mats[0].model = RISE_BLENDER_MATERIAL_LAMBERT;
		mats[0].diffuse_painter_name = "p_env";
		mats[0].emission_painter_name = "p_green";
		mats[0].double_sided = 1;

		rise_blender_mix_child child = { "m_glass_leaf", "p_w_cam", 0 };
		mats[1].name = "m_arch_glass";
		mats[1].model = RISE_BLENDER_MATERIAL_MIX;
		mats[1].mix_children = &child;
		mats[1].num_mix_children = 1;
		mats[1].mix_passthrough_painter_name = "p_w_pass";
		mats[1].double_sided = 1;

		mats[2].name = "m_backdrop";
		mats[2].model = RISE_BLENDER_MATERIAL_LAMBERT;
		mats[2].diffuse_painter_name = "p_white";
		mats[2].double_sided = 1;

		// Left glass quad: x in [-2, 0.2], y in [-2, 2], z = 0
		const float glassVerts[12] = { -2.0f,-2.0f,0.0f, 0.2f,-2.0f,0.0f, 0.2f,2.0f,0.0f, -2.0f,2.0f,0.0f };
		// Full backdrop quad: x in [-2, 2], y in [-2, 2], z = -1
		const float backVerts[12]  = { -2.0f,-2.0f,-1.0f, 2.0f,-2.0f,-1.0f, 2.0f,2.0f,-1.0f, -2.0f,2.0f,-1.0f };
		const float norms[3]  = { 0.0f, 0.0f, 1.0f };
		const float uvs[12]   = { 0.0f,0.0f,0.0f, 1.0f,0.0f,0.0f, 1.0f,1.0f,0.0f, 0.0f,1.0f,0.0f };
		const uint32_t vidx[6] = { 0,1,2, 0,2,3 };
		const uint32_t nidx[6] = { 0,0,0, 0,0,0 };
		const uint32_t uidx[6] = { 0,1,2, 0,2,3 };

		rise_blender_mesh meshes[2];
		std::memset( meshes, 0, sizeof( meshes ) );
		meshes[0].name = "quad_glass";
		meshes[0].vertices = glassVerts; meshes[0].num_vertices = 4;
		meshes[0].normals = norms; meshes[0].num_normals = 1;
		meshes[0].uvs = uvs; meshes[0].num_uvs = 4;
		meshes[0].vertex_indices = vidx; meshes[0].normal_indices = nidx; meshes[0].uv_indices = uidx;
		meshes[0].num_triangles = 2;
		meshes[0].double_sided = 1;

		meshes[1].name = "quad_back";
		meshes[1].vertices = backVerts; meshes[1].num_vertices = 4;
		meshes[1].normals = norms; meshes[1].num_normals = 1;
		meshes[1].uvs = uvs; meshes[1].num_uvs = 4;
		meshes[1].vertex_indices = vidx; meshes[1].normal_indices = nidx; meshes[1].uv_indices = uidx;
		meshes[1].num_triangles = 2;
		meshes[1].double_sided = 1;

		rise_blender_object objs[2];
		objs[0] = MakeIdentityObject( "obj_glass", "quad_glass", "m_arch_glass" );
		objs[1] = MakeIdentityObject( "obj_back", "quad_back", "m_backdrop" );

		// Point light at (-1.5, 0, +1.0): shadow ray from right-side backdrop (+0.8, 0, -1.0)
		// to light crosses z=0 at x = -1.5 + 0.5*(0.8 - (-1.5)) = -0.35 (right through quad_glass!).
		rise_blender_light light;
		std::memset( &light, 0, sizeof( light ) );
		light.name = "pt_light";
		light.type = RISE_BLENDER_LIGHT_POINT;
		light.position[0] = -1.5f; light.position[1] = 0.0f; light.position[2] = 1.0f;
		light.color[0] = 1.0f; light.color[1] = 1.0f; light.color[2] = 1.0f;
		light.intensity = 150.0f;

		rise_blender_scene scene;
		std::memset( &scene, 0, sizeof( scene ) );
		scene.camera = &cam;
		scene.painters = painters; scene.num_painters = 5;
		scene.materials = mats; scene.num_materials = 3;
		scene.meshes = meshes; scene.num_meshes = 2;
		scene.objects = objs; scene.num_objects = 2;
		scene.lights = &light; scene.num_lights = 1;
		scene.world_radiance_painter_name = "p_env";
		scene.world_radiance_scale = 1.0f;
		scene.world_radiance_is_background = 1;

		rise_blender_render_result res;
		std::memset( &res, 0, sizeof( res ) );
		char err[512] = {0};
		const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof( err ) );
		Check( ok != 0, std::string( "architectural glass IsCameraRay render succeeded: " ) + err );
		if( ok && res.rgba ) {
			const size_t leftIdx  = ( ( H / 2 ) * W + ( W / 4 ) ) * 4;
			const size_t rightIdx = ( ( H / 2 ) * W + ( 3 * W / 4 ) ) * 4;
			Check( res.rgba[leftIdx + 1] > 0.5f && res.rgba[leftIdx + 0] < 0.2f,
				"camera ray sees green m_arch_glass leaf (osl_is_camera_ray() == 1)" );
			Check( res.rgba[rightIdx + 0] > 0.2f && res.rgba[rightIdx + 2] > 0.2f,
				"shadow ray passes through m_arch_glass unoccluded (osl_is_camera_ray() == 0)" );
		}
		rise_blender_free_render_result( &res );
	}

	// 3. Camera near-clip (`clip_start`):
	//    Camera at (0, 0, 3) looking along -Z.  A red blocker wall sits at z = 2.5
	//    (distance 0.5) in front of a blue target quad at z = 0 (distance 3.0).
	//    - With clip_start = 0.0, primary rays hit the red blocker wall.
	//    - With clip_start = 0.8, primary rays start past the blocker wall and hit
	//      the blue target quad cleanly (matching Blender / Cycles camera.clip_start).
	{
		const uint32_t W = 16, H = 16;
		rise_blender_render_settings settings = MakeSettings( W, H, 4 );
		settings.progressive_enabled = 0;
		settings.oidn_denoise = 0;

		rise_blender_painter painters[3];
		std::memset( painters, 0, sizeof( painters ) );
		painters[0].name = "p_black";
		painters[0].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[1].name = "p_red";
		painters[1].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[1].color[0] = 3.14159f;
		painters[2].name = "p_blue";
		painters[2].kind = RISE_BLENDER_PAINTER_UNIFORM;
		painters[2].color[2] = 3.14159f;

		rise_blender_material mats[2];
		std::memset( mats, 0, sizeof( mats ) );
		mats[0].name = "m_red";
		mats[0].model = RISE_BLENDER_MATERIAL_LAMBERT;
		mats[0].diffuse_painter_name = "p_black";
		mats[0].emission_painter_name = "p_red";
		mats[0].double_sided = 1;
		mats[1].name = "m_blue";
		mats[1].model = RISE_BLENDER_MATERIAL_LAMBERT;
		mats[1].diffuse_painter_name = "p_black";
		mats[1].emission_painter_name = "p_blue";
		mats[1].double_sided = 1;

		const float wallVerts[12]   = { -2.0f,-2.0f,2.5f, 2.0f,-2.0f,2.5f, 2.0f,2.0f,2.5f, -2.0f,2.0f,2.5f };
		const float targetVerts[12] = { -2.0f,-2.0f,0.0f, 2.0f,-2.0f,0.0f, 2.0f,2.0f,0.0f, -2.0f,2.0f,0.0f };
		const float norms[3]        = { 0.0f, 0.0f, 1.0f };
		const float uvs[12]         = { 0.0f,0.0f,0.0f, 1.0f,0.0f,0.0f, 1.0f,1.0f,0.0f, 0.0f,1.0f,0.0f };
		const uint32_t vidx[6]      = { 0,1,2, 0,2,3 };
		const uint32_t nidx[6]      = { 0,0,0, 0,0,0 };
		const uint32_t uidx[6]      = { 0,1,2, 0,2,3 };

		rise_blender_mesh meshes[2];
		std::memset( meshes, 0, sizeof( meshes ) );
		meshes[0].name = "q_wall";
		meshes[0].vertices = wallVerts; meshes[0].num_vertices = 4;
		meshes[0].normals = norms; meshes[0].num_normals = 1;
		meshes[0].uvs = uvs; meshes[0].num_uvs = 4;
		meshes[0].vertex_indices = vidx; meshes[0].normal_indices = nidx; meshes[0].uv_indices = uidx;
		meshes[0].num_triangles = 2; meshes[0].double_sided = 1;

		meshes[1].name = "q_target";
		meshes[1].vertices = targetVerts; meshes[1].num_vertices = 4;
		meshes[1].normals = norms; meshes[1].num_normals = 1;
		meshes[1].uvs = uvs; meshes[1].num_uvs = 4;
		meshes[1].vertex_indices = vidx; meshes[1].normal_indices = nidx; meshes[1].uv_indices = uidx;
		meshes[1].num_triangles = 2; meshes[1].double_sided = 1;

		rise_blender_object objs[2];
		objs[0] = MakeIdentityObject( "o_wall", "q_wall", "m_red" );
		objs[1] = MakeIdentityObject( "o_target", "q_target", "m_blue" );

		auto renderWithClip = [&]( float clipStart, float& outR, float& outB ) -> bool {
			rise_blender_camera cam = MakeCamera( W, H );
			cam.clip_start = clipStart;
			rise_blender_scene scene;
			std::memset( &scene, 0, sizeof( scene ) );
			scene.camera = &cam;
			scene.painters = painters; scene.num_painters = 3;
			scene.materials = mats; scene.num_materials = 2;
			scene.meshes = meshes; scene.num_meshes = 2;
			scene.objects = objs; scene.num_objects = 2;
			scene.world_radiance_painter_name = "p_black";
			scene.world_radiance_scale = 1.0f;
			scene.world_radiance_is_background = 1;

			rise_blender_render_result res;
			std::memset( &res, 0, sizeof( res ) );
			char err[512] = {0};
			const int ok = rise_blender_render_scene( &scene, &settings, 0, 0, 0, &res, err, sizeof( err ) );
			if( ok && res.rgba ) {
				const size_t cIdx = ( ( H / 2 ) * W + ( W / 2 ) ) * 4;
				outR = res.rgba[cIdx + 0];
				outB = res.rgba[cIdx + 2];
			}
			rise_blender_free_render_result( &res );
			return ok != 0;
		};

		float r0 = 0, b0 = 0, r1 = 0, b1 = 0;
		Check( renderWithClip( 0.0f, r0, b0 ) && r0 > 0.5f && b0 < 0.1f,
			"clip_start = 0.0 hits the near red blocker wall" );
		Check( renderWithClip( 0.8f, r1, b1 ) && b1 > 0.5f && r1 < 0.1f,
			"clip_start = 0.8 clips past the near wall and sees the blue target" );
	}
}

} // namespace

int Run()
{
	TestAbiVersionAndLayout();
	TestNamedMeshAttributesAndValidation();
	TestMixMaterialValidationAndRefusals();
	TestEndToEndDielectricNamedAttrRender();
	TestEndToEndMixPassthroughRender();
	TestProgressInfoAndETA();
	TestWrapModeAndExpressionAlpha();
	TestPhase3BlendedModifierAndCameraRayGlass();

	std::cout << "BlenderBridgeMixAttrAOTest: " << g_checks << " checks, " << g_failures << " failures" << std::endl;
	return g_failures == 0 ? 0 : 1;
}

} // namespace Suite_BlenderBridgeMixAttrAOTest

// ============================================================================
//  Sub-suite: BlenderBridgeTangentTest (from BlenderBridgeTangentTest.cpp)
// ============================================================================
namespace Suite_BlenderBridgeTangentTest {
// DL213 missing Blender mesh tangent transport: actual image-space highlight axis.
static std::string TempPrefix( const char* stem )
{
	std::error_code ec;
	std::filesystem::path dir = std::filesystem::temp_directory_path( ec );
	if( ec || dir.empty() ) dir = ".";
	return ( dir / stem ).generic_string();
}
class CapturingRasterizerOutput
	: public virtual RISE::IRasterizerOutput
	, public virtual RISE::Implementation::Reference
{
public:
	std::vector<RISE::RISEColor> pixels;
	unsigned int width;
	unsigned int height;

	CapturingRasterizerOutput() : width(0), height(0) {}

protected:
	virtual ~CapturingRasterizerOutput() {}

public:
	virtual void OutputIntermediateImage( const RISE::IRasterImage&, const RISE::Rect* ) {}

	virtual void OutputImage( const RISE::IRasterImage& image, const RISE::Rect*, const unsigned int )
	{
		width = image.GetWidth();
		height = image.GetHeight();
		pixels.resize( width * height );
		for( unsigned int y = 0; y < height; y++ ) {
			for( unsigned int x = 0; x < width; x++ ) {
				pixels[y * width + x] = image.GetPEL( x, y );
			}
		}
	}
};


bool Render(int producer, std::vector<RISE::RISEColor>& pixels) {
 RISE::IJobPriv* j=0; RISE::RISE_CreateJobPriv(&j); if(!j) return false;
 char err[512]={0};
 float verts[]={-3,-3,0, 3,-3,0, 3,3,0, -3,3,0};
 float uv[]={0,0,0, 1,0,0, 1,1,0, 0,1,0};
 float rotatedUV[]={0,1,0, 0,0,0, 1,0,0, 1,1,0};
 unsigned int idx[]={0,1,2,0,2,3}; float norms[]={0,0,1}; unsigned int ni[]={0,0,0,0,0,0};
 bool ok=true;
 if(producer==1) {
  RISE::ITriangleMeshGeometryIndexed* mesh=0; RISE::RISE_API_CreateTriangleMeshGeometryIndexed(&mesh,true,false);
  auto* m=dynamic_cast<RISE::ITriangleMeshGeometryIndexed3*>(mesh); ok=m!=0;
  if(m) { m->BeginIndexedTriangles();
   for(int i=0;i<4;++i) { m->AddVertex(RISE::Vertex(verts[i*3],verts[i*3+1],0)); m->AddNormal(RISE::Normal(0,0,1)); m->AddTexCoord(RISE::TexCoord(uv[i*3],uv[i*3+1]));
    RISE::Tangent4 t; t.dir=RISE::Vector3(0,1,0); t.bitangentSign=1; m->AddTangent(t); }
   for(int i=0;i<2;++i) { RISE::IndexedTriangle t; for(int k=0;k<3;++k) t.iVertices[k]=t.iNormals[k]=t.iCoords[k]=idx[i*3+k]; m->AddIndexedTriangle(t); }
   m->DoneIndexedTriangles(); ok=j->AddPrebuiltTriangleMeshGeometry("quad",m); }
  RISE::safe_release(mesh);
 } else if(producer==3 || producer==4) {
  const std::string stem=TempPrefix("rise-dl213-gltf-")+std::to_string(RiseTestPid())+"-"+std::to_string(producer);
  float ns[]={0,0,1,0,0,1,0,0,1,0,0,1},ts[]={0,1,0,1,0,1,0,1,0,1,0,1,0,1,0,1};
  const float* selectedUV=producer==3?uv:rotatedUV;float uv2[8];for(int k=0;k<4;++k){uv2[k*2]=selectedUV[k*3];uv2[k*2+1]=selectedUV[k*3+1];}
  {std::ofstream file(stem+".bin",std::ios::binary);file.write(reinterpret_cast<const char*>(verts),48);file.write(reinterpret_cast<const char*>(ns),48);file.write(reinterpret_cast<const char*>(uv2),32);file.write(reinterpret_cast<const char*>(ts),64);file.write(reinterpret_cast<const char*>(idx),24);}
  {std::ofstream file(stem+".gltf");file<<"{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"uri\":\""<<stem.substr(stem.find_last_of('/')+1)<<".bin\",\"byteLength\":216}],\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":48},{\"buffer\":0,\"byteOffset\":48,\"byteLength\":48},{\"buffer\":0,\"byteOffset\":96,\"byteLength\":32},{\"buffer\":0,\"byteOffset\":128,\"byteLength\":64},{\"buffer\":0,\"byteOffset\":192,\"byteLength\":24}],\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\",\"min\":[-3,-3,0],\"max\":[3,3,0]},{\"bufferView\":1,\"componentType\":5126,\"count\":4,\"type\":\"VEC3\"},{\"bufferView\":2,\"componentType\":5126,\"count\":4,\"type\":\"VEC2\"},{\"bufferView\":3,\"componentType\":5126,\"count\":4,\"type\":\"VEC4\"},{\"bufferView\":4,\"componentType\":5125,\"count\":6,\"type\":\"SCALAR\"}],\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0,\"NORMAL\":1,\"TEXCOORD_0\":2"<<(producer==3?",\"TANGENT\":3":"")<<"},\"indices\":4}]}]}";}
  ok=j->AddGLTFTriangleMeshGeometry("quad",(stem+".gltf").c_str(),0,0,true,false,false);
  std::remove((stem+".gltf").c_str());std::remove((stem+".bin").c_str());
 } else {
  rise_blender_mesh m={}; m.name="quad"; m.vertices=verts; m.normals=norms; m.uvs=producer==2?rotatedUV:uv; m.vertex_indices=idx; m.normal_indices=ni; m.uv_indices=idx; m.num_vertices=4; m.num_normals=1; m.num_uvs=4; m.num_triangles=2; m.double_sided=1;
#if RISE_BLENDER_API_VERSION >= 15
  float tangent[]={0,1,0,1, 0,1,0,1, 0,1,0,1, 0,1,0,1, 0,1,0,1, 0,1,0,1};
  if(producer==0) {m.tangent_attribute=tangent; m.num_tangents=6;}
#endif
  ok=add_mesh(*j,m,err,sizeof(err));
 }
 double white[]={1,1,1}; j->AddUniformColorPainter("white",white,"Rec709RGB_Linear");
 double black[]={0,0,0},ax[]={.04,.04,.04},ay[]={.35,.35,.35}; j->AddUniformColorPainter("black",black,"Rec709RGB_Linear");j->AddUniformColorPainter("ax",ax,"Rec709RGB_Linear");j->AddUniformColorPainter("ay",ay,"Rec709RGB_Linear");
 ok=ok&&j->AddGGXMaterial("brushed","black","white",".04",".35","1.5","0","schlick_f0","none");
 rise_blender_object o={}; o.name="surface";o.geometry_name="quad";o.material_name="brushed";o.visible=o.casts_shadows=o.receives_shadows=1;
 for(int k=0;k<4;++k)o.transform[k*4+k]=1;
 ok=ok&&add_object(*j,o,err,sizeof(err));
 double dir[]={0,0,1};ok=ok&&j->AddDirectionalLight("light",1,white,"Rec709RGB_Linear",dir);
 rise_blender_camera c={};c.projection_type=RISE_BLENDER_CAMERA_PERSPECTIVE;c.location[2]=5;c.forward[2]=-1;c.up[1]=1;c.fov_y_radians=.7f;c.width=c.height=65;c.pixel_aspect=1;
 ok=ok&&configure_camera(*j,c,err,sizeof(err));
 rise_blender_render_settings settings={};settings.width=settings.height=65;settings.pixel_samples=1;settings.max_recursion=1;settings.light_samples=1;settings.rasterizer_kind=RISE_BLENDER_RASTERIZER_PIXELPEL;
 rise_blender_scene sc={};ok=ok&&configure_shader(*j,settings,err,sizeof(err))&&configure_rasterizer(*j,settings,sc,err,sizeof(err));
 if(!ok||!j->GetRasterizer()){std::cout<<"setup error "<<err<<"\n";RISE::safe_release(j);return false;}
 auto* cap=new CapturingRasterizerOutput();j->GetRasterizer()->AddRasterizerOutput(cap);
 std::srand(12345);ok=ok&&j->Rasterize();pixels=cap->pixels;
 if(!ok)std::cout<<"setup/render error: "<<err<<"\n";
 RISE::safe_release(cap);RISE::safe_release(j);return ok&&!pixels.empty();
}
double Axis(const std::vector<RISE::RISEColor>& p) {double x=0,y=0;for(int j=0;j<65;++j)for(int i=0;i<65;++i){double w=p[j*65+i].base.r;x+=w*(i-32)*(i-32);y+=w*(j-32)*(j-32);}return x/y;}

#if RISE_BLENDER_API_VERSION >= 15
bool WiringChecks() {
 int checks=0, failed=0;
 auto check=[&](bool ok,const char* label){++checks;if(!ok){++failed;std::cout<<"FAIL "<<label<<"\n";}};
 RISE::IJobPriv* job=0;RISE::RISE_CreateJobPriv(&job);
 float vertices[]={0,0,0, 1,0,0, 0,1,0}; float normals[]={0,0,1};
 float uv[]={0,0,0, 1,0,0, 0,1,0};unsigned int index[]={0,1,2},ni[]={0,0,0};
 float tangents[]={1,0,0,-1, 0,1,0,-1, 1,1,0,-1};
 check(job->AddIndexedTriangleMeshGeometryWithTangents("interpolation",vertices,normals,uv,index,index,ni,3,1,3,1,true,false,tangents,3),"IJob tangent producer registers");
 auto* geometry=job->GetGeometries()->GetItem("interpolation"); check(geometry!=nullptr,"geometry exists");
 for(int back=0;back<2&&geometry;++back){RISE::RasterizerState rs={0,0};RISE::Ray ray(RISE::Point3(.25,.25,back?-1:1),RISE::Vector3(0,0,back?1:-1));RISE::RayIntersectionGeometric hit(ray,rs);geometry->IntersectRay(hit,true,true,false);
  check(hit.bHit&&hit.bHasTangent,"front/back authored tangent hit");
  check(std::abs(hit.vTangent.x-.75)<1e-9&&std::abs(hit.vTangent.y-.5)<1e-9,"front/back barycentric tangent interpolation");
  check(hit.bitangentSign==-1,"front/back authored handedness preserved");
 }
 check(!job->AddIndexedTriangleMeshGeometryWithTangents("badcount",vertices,normals,uv,index,index,ni,3,1,3,1,true,false,tangents,2),"partial tangent payload rejected");
 float bad[]={0,0,0,1,0,1,0,1,0,1,0,1};
 check(!job->AddIndexedTriangleMeshGeometryWithTangents("zero",vertices,normals,uv,index,index,ni,3,1,3,1,true,false,bad,3),"zero authored direction rejected");
 const std::string path=TempPrefix("rise-dl213-native-")+std::to_string(RiseTestPid())+".RISEscene";
 {std::ofstream file(path);file<<"RISE ASCII SCENE 7\nindexedmesh_geometry\n{\nname native_tangent\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\nnormal 0 0 1\nnormal 0 0 1\nnormal 0 0 1\nuv 0 0\nuv 1 0\nuv 0 1\ntangent 0 1 0 -1\ntangent 0 1 0 -1\ntangent 0 1 0 -1\ntriangle 0 1 2\n}\n";}
 check(job->LoadAsciiSceneViaCst(path.c_str()),"native CST chunk tangent producer derives");std::remove(path.c_str());
 auto* native=job->GetGeometries()->GetItem("native_tangent");check(native!=nullptr,"native geometry registered");
 if(native){RISE::RasterizerState rs={0,0};RISE::RayIntersectionGeometric hit(RISE::Ray(RISE::Point3(.25,.25,1),RISE::Vector3(0,0,-1)),rs);native->IntersectRay(hit,true,true,false);check(hit.bHit&&hit.bHasTangent&&hit.vTangent.y==1&&hit.bitangentSign==-1,"native tangent/sign reaches intersection");}
 // World transform: independent forward tangent and inverse-transpose normal.
 for(int mirror=0;mirror<2;++mirror){
  rise_blender_object o={};o.name=mirror?"mirror":"stretch";o.geometry_name="interpolation";o.material_name="none";o.visible=1;
  o.transform[0]=mirror?-2:2;o.transform[5]=3;o.transform[10]=1;o.transform[15]=1;char err[512]={0};check(add_object(*job,o,err,sizeof(err)),"transformed object producer registers");
  auto* object=job->GetObjects()->GetItem(o.name);
  for(int back=0;back<2&&object;++back){RISE::RasterizerState rs={0,0};RISE::RayIntersection hit(RISE::Ray(RISE::Point3(mirror?-.5:.5,.75,back?-1:1),RISE::Vector3(0,0,back?1:-1)),rs);object->IntersectRay(hit,RISE::RISE_INFINITY,true,true,false);
   check(hit.geometric.bHit,"front/back transformed hit");
   const double x=mirror?-1.5:1.5,y=1.5,len=std::hypot(x,y);const auto& onb=hit.geometric.onb;
   check(std::abs(onb.u().x-x/len)<1e-9&&std::abs(onb.u().y-y/len)<1e-9,"normal-projected forward transformed tangent");
   const double parity=mirror?1:-1;const auto& n=onb.w();
   check(std::abs(onb.v().x-parity*(-n.z*y/len))<1e-9&&std::abs(onb.v().y-parity*(n.z*x/len))<1e-9,"front/back/mirror independent bitangent sign");
  }
 }
 RISE::safe_release(job);std::cout<<"wiring "<<checks<<" checks, "<<failed<<" failures\n";return failed==0;
}
#else
bool WiringChecks(){return true;}
#endif
int Run(){bool wiring=WiringChecks();std::vector<RISE::RISEColor> bridge,core,uv,gltf,gltfUV; if(!Render(0,bridge)||!Render(1,core)||!Render(2,uv)||!Render(3,gltf)||!Render(4,gltfUV))return 2;
 if(const char* path=std::getenv("RISE_TANGENT_FALLBACK_IMAGE")){std::ofstream out(path,std::ios::binary);for(const auto& p:uv){double rgb[]={p.base.r,p.base.g,p.base.b};out.write(reinterpret_cast<const char*>(rgb),sizeof(rgb));}}
 double a=Axis(bridge),b=Axis(core),c=Axis(uv),err=0;for(size_t i=0;i<core.size();++i)err=std::max(err,std::abs(core[i].base.r-uv[i].base.r));
 std::cout<<"axis bridge="<<a<<" authored="<<b<<" rotatedUV="<<c<<" core/UV maxdiff="<<err<<"\n";
 double gltfDiff=0;for(size_t i=0;i<gltf.size();++i)gltfDiff=std::max(gltfDiff,std::abs(gltf[i].base.r-gltfUV[i].base.r));
 std::cout<<"glTF TANGENT/rotatedUV maxdiff="<<gltfDiff<<" axis="<<Axis(gltf)<<"\n";
 bool positive=gltfDiff<1e-9&&Axis(gltf)>1.5&&b>1.5&&c>1.5&&err<1e-9; bool transported=a>1.5&&std::abs(a-b)<1e-9;
 std::cout<<"authored positive control "<<(positive?"PASS":"FAIL")<<"; missing bridge transport "<<(transported?"PASS":"FAIL")<<"\n";
 return positive&&transported&&wiring?0:1;
}

} // namespace Suite_BlenderBridgeTangentTest

// ============================================================================
//  Sub-suite: BlenderShaderDirectionTest (from BlenderShaderDirectionTest.cpp)
// ============================================================================
namespace Suite_BlenderShaderDirectionTest {
// Independent Blender shader direction vs UV normal-map basis and world rotation.

namespace {
int checks=0,failures=0;
void Verify(bool ok,const char* message){++checks;if(!ok){++failures;std::cerr<<"FAIL "<<message<<'\n';}}
bool Near(double a,double b){return std::abs(a-b)<=1e-5*std::max(1.0,std::abs(b));}
bool NearV(const RISE::Vector3& a,const RISE::Vector3& b){return Near(a.x,b.x)&&Near(a.y,b.y)&&Near(a.z,b.z);}
class FixedSampler: public RISE::ISampler {
 unsigned i=0; double u,v;
public:
 FixedSampler(double x,double y):u(x),v(y) {}
 RISE::Scalar Get1D() override {const double draws[]={0,u,v};return draws[(i++)%3];}
 RISE::Point2 Get2D() override {const double x=Get1D(),y=Get1D();return RISE::Point2(x,y);}
 void StartStream(int) override {}
};
void Consumers(const RISE::IMaterial& ggx,const RISE::RayIntersectionGeometric& actual,const RISE::Vector3& tangent){
 using namespace RISE;
 auto oracle=actual; const Vector3 n=actual.vNormal;
 oracle.onb=OrthonormalBasis3D(tangent,Vector3Ops::Cross(n,tangent),n);
 const Vector3 light(.6,0,n.z*.8); IORStack stack(1.0);
 Verify(Near(ggx.GetBSDF()->value(light,actual).r,ggx.GetBSDF()->value(light,oracle).r),"GGX RGB value independent canonical oracle");
 Verify(Near(ggx.GetBSDF()->valueNM(light,actual,550),ggx.GetBSDF()->valueNM(light,oracle,550)),"GGX NM value independent canonical oracle");
 Verify(Near(ggx.GetSPF()->Pdf(actual,light,stack),ggx.GetSPF()->Pdf(oracle,light,stack)),"GGX RGB Pdf independent canonical oracle");
 Verify(Near(ggx.GetSPF()->PdfNM(actual,light,550,stack),ggx.GetSPF()->PdfNM(oracle,light,550,stack)),"GGX NM Pdf independent canonical oracle");
 for(bool spectral:{false,true}) {
  unsigned emitted=0;
  for(unsigned sample=0;sample<16;++sample) {
  FixedSampler a((sample+.5)/16,.13),b((sample+.5)/16,.13);ScatteredRayContainer ca,cb;
  if(spectral){ggx.GetSPF()->ScatterNM(actual,a,550,ca,stack);ggx.GetSPF()->ScatterNM(oracle,b,550,cb,stack);}
  else{ggx.GetSPF()->Scatter(actual,a,ca,stack);ggx.GetSPF()->Scatter(oracle,b,cb,stack);}
  Verify(ca.Count()==cb.Count(),"GGX Scatter count canonical oracle");emitted+=ca.Count();
  for(unsigned k=0;k<ca.Count()&&k<cb.Count();++k){Verify(NearV(ca[k].ray.Dir(),cb[k].ray.Dir()),"GGX Scatter direction canonical oracle");Verify(Near(ca[k].pdf,cb[k].pdf),"GGX Scatter PDF canonical oracle");Verify(Near(spectral?ca[k].krayNM:ca[k].kray.r,spectral?cb[k].krayNM:cb[k].kray.r),"GGX Scatter weight canonical oracle");}
  }
  Verify(emitted>0,"GGX Scatter nonvacuous fixed sample grid");
 }
}
void Case(const float* directions,const float* matrix,const RISE::Vector3& expectedT,double rotation,bool nested,const RISE::Vector3* rawDirection=nullptr){
 using namespace RISE;
 IJobPriv* job=0;RISE_CreateJobPriv(&job);char err[512]={0};
 float vertices[]={0,0,0,1,0,0,0,1,0},normals[]={0,0,1},uv[]={0,0,0,1,0,0,0,1,0};unsigned indices[]={0,1,2},normalIndices[]={0,0,0};
 double white[]={1,1,1},black[]={0,0,0},normal[]={.8,.5,.9};job->AddUniformColorPainter("white",white,"Rec709RGB_Linear");job->AddUniformColorPainter("black",black,"Rec709RGB_Linear");job->AddUniformColorPainter("normal",normal,"Rec709RGB_Linear");
 const std::string angle=std::to_string(rotation);
 Verify(job->AddGGXMaterial("ggx","black","white",".04",".35","1.5","0","schlick_f0",angle.c_str()),"GGX setup");
 rise_blender_material material={};material.name="coat";material.model=RISE_BLENDER_MATERIAL_PBR_METALLIC_ROUGHNESS;material.base_color_painter_name="white";material.metallic_painter_name="0";material.roughness_painter_name=".3";material.coat_weight=1;material.coat_roughness=.1;material.coat_ior=1.5;material.coat_tint_painter_name="white";material.coat_normal_painter_name="normal";material.coat_normal_scale=1;
 Verify(add_material(*job,material,err,sizeof(err)),"coat setup");
 const auto* coat=dynamic_cast<const Implementation::CoatedBRDF*>(job->GetMaterials()->GetItem("coat")->GetBSDF());Verify(coat!=0,"coat shipping consumer");
 auto* ggx=job->GetMaterials()->GetItem("ggx");
 Verify(job->AddNormalMapModifier("nm","normal",1),"normal modifier setup");
 for(unsigned mode=0;mode<2;++mode){
  rise_blender_mesh mesh={};mesh.name=mode?"shader":"control";mesh.vertices=vertices;mesh.normals=normals;mesh.uvs=uv;mesh.vertex_indices=indices;mesh.normal_indices=normalIndices;mesh.uv_indices=indices;mesh.num_vertices=3;mesh.num_normals=1;mesh.num_uvs=3;mesh.num_triangles=1;mesh.double_sided=1;
  if(mode){mesh.tangent_attribute=directions;mesh.num_tangents=3;mesh.tangent_is_shader_direction=1;}
  Verify(add_mesh(*job,mesh,err,sizeof(err)),"bridge semantic payload setup");
  rise_blender_object object={};object.name=mesh.name;object.geometry_name=mesh.name;object.material_name="coat";object.visible=1;for(unsigned k=0;k<16;++k)object.transform[k]=nested?(k%5==0?(k==0?2:1):0):matrix[k];
  Verify(add_object(*job,object,err,sizeof(err)),"object setup");
 }
 const Point3 point(matrix[0]*.25+matrix[1]*.25+matrix[3],matrix[4]*.25+matrix[5]*.25+matrix[7],matrix[11]);
 IObjectPriv* shader=job->GetObjects()->GetItem("shader");IObjectPriv* control=job->GetObjects()->GetItem("control");IObjectPriv* csgShader=0;IObjectPriv* csgControl=0;
 if(nested){
  Implementation::SphereGeometry* sphere=new Implementation::SphereGeometry(1);Implementation::Object* far=new Implementation::Object(sphere);safe_release(sphere);far->SetPosition(Point3(1000,1000,1000));far->FinalizeTransformations();
  Verify(RISE_API_CreateCSGObject(&csgShader,shader,far,0),"CSG shader setup");Verify(RISE_API_CreateCSGObject(&csgControl,control,far,0),"CSG control setup");
  csgShader->SetStretch(Vector3(.5,1,1));csgShader->FinalizeTransformations();csgControl->SetStretch(Vector3(.5,1,1));csgControl->FinalizeTransformations();
  IObjectPriv* outerShader=0;IObjectPriv* outerControl=0;
  Verify(RISE_API_CreateCSGObject(&outerShader,csgShader,far,0),"nested CSG shader setup");Verify(RISE_API_CreateCSGObject(&outerControl,csgControl,far,0),"nested CSG control setup");safe_release(far);safe_release(csgShader);safe_release(csgControl);csgShader=outerShader;csgControl=outerControl;
  csgShader->SetStretch(Vector3(matrix[0],matrix[5],matrix[10]));csgShader->FinalizeTransformations();csgControl->SetStretch(Vector3(matrix[0],matrix[5],matrix[10]));csgControl->FinalizeTransformations();shader=csgShader;control=csgControl;
 }
 for(double side:{1.0,-1.0}){
  RasterizerState rs={0,0};RayIntersection hit(Ray(Point3(point.x,point.y,point.z+side),Vector3(0,0,-side)),rs),baseline(hit);
  shader->IntersectRay(hit,RISE_INFINITY,true,true,false);control->IntersectRay(baseline,RISE_INFINITY,true,true,false);
  Verify(hit.geometric.bHit&&baseline.geometric.bHit,"front/back real bridge hit");if(!hit.geometric.bHit||!baseline.geometric.bHit)continue;
  Verify(hit.geometric.bHasShaderDirection&&hit.geometric.bHasNormalMapFrame,"separate hit payload flags");Verify(!hit.geometric.bHasTangent,"shader payload never becomes global normal-map tangent");
  Verify(NearV(hit.geometric.onb.u(),expectedT),"independent world shader tangent");
  Verify(NearV(hit.geometric.onb.v(),Vector3Ops::Cross(hit.geometric.vNormal,expectedT)),"canonical world V independent of mirror parity");
  Verify(NearV(hit.geometric.normalMapOnb.u(),baseline.geometric.onb.u())&&NearV(hit.geometric.normalMapOnb.v(),baseline.geometric.onb.v()),"UV normal frame unaffected");
  if(coat){const auto observed=coat->ResolveCoatFrame(hit.geometric,hit.geometric.onb).w(),truth=coat->ResolveCoatFrame(baseline.geometric,baseline.geometric.onb).w();Verify(NearV(observed,truth),"coat normal independent of anisotropy");if(!nested&&matrix[0]==1&&matrix[5]==1)Verify(NearV(observed,Vector3(.6,0,.8*side)),"coat analytic active UV normal oracle");}
  Consumers(*ggx,hit.geometric,expectedT);
  const auto copied=hit.geometric;RayIntersectionGeometric assigned(hit.geometric.ray,rs);assigned=hit.geometric;
  Verify(copied.bHasShaderDirection&&assigned.bHasNormalMapFrame&&NearV(assigned.normalMapOnb.u(),hit.geometric.normalMapOnb.u()),"hit copy and assignment payload");
  auto modified=hit.geometric;job->GetModifiers()->GetItem("nm")->Modify(modified);
  const auto oldModified=baseline.geometric;auto controlModified=oldModified;job->GetModifiers()->GetItem("nm")->Modify(controlModified);
  Verify(NearV(modified.vNormal,controlModified.vNormal),"base normal decode independent");
  if(coat&&!nested&&matrix[0]==1&&matrix[5]==1) {
   Verify(NearV(coat->ResolveCoatFrame(modified,modified.onb).w(),Vector3(.6,0,.8*side)),"independently authored coat normal unaffected by base normal modifier");
   Verify(NearV(coat->ResolveCoatFrame(controlModified,controlModified.onb).w(),Vector3(.6,0,.8*side)),"legacy noattribute coat normal independent of base normal modifier (DL-302; was composed (.96,0,.28*side))");
  }
  const Vector3 raw=rawDirection?*rawDirection:expectedT; const Vector3 projected=Vector3Ops::Normalize(raw-modified.vNormal*Vector3Ops::Dot(raw,modified.vNormal));Verify(NearV(modified.onb.u(),projected),"normal perturbation preserves shader direction");
  Consumers(*ggx,modified,projected);
  auto twice=modified;job->GetModifiers()->GetItem("nm")->Modify(twice);Verify(NearV(twice.vNormal,modified.vNormal),"separately evaluated normal map uses original UV normal after earlier modifier");
  hit.geometric.ray=Ray(Point3(999,999,999),Vector3(0,0,1));shader->IntersectRay(hit,RISE_INFINITY,true,true,false);Verify(!hit.geometric.bHasShaderDirection&&!hit.geometric.bHasNormalMapFrame,"failed hit clears direction frame flags");
 }
 safe_release(csgShader);safe_release(csgControl);safe_release(job);
}
// Closed analytic fixture supplies the new direction independently of sphere UVs;
// actual Object/CSG intersection and exit-face probing own all transport/adoption.
class ShaderSphere : public RISE::Implementation::SphereGeometry {
public:
 ShaderSphere(double radius):SphereGeometry(radius) {}
 void IntersectRay(RISE::RayIntersectionGeometric& ri,bool front,bool back,bool exit) const override {
  SphereGeometry::IntersectRay(ri,front,back,exit);
  if(ri.bHit){ri.vShaderDirection=RISE::Vector3(0,1,1);ri.bHasShaderDirection=true;ri.bHasNormalMapFrame=false;}
 }
};
void ComplementAndFrameTransport(){
 using namespace RISE;using namespace RISE::Implementation;
 SphereGeometry* aGeometry=new SphereGeometry(2);ShaderSphere* bGeometry=new ShaderSphere(.5);
 Object* a=new Object(aGeometry);Object* b=new Object(bGeometry);safe_release(aGeometry);safe_release(bGeometry);a->FinalizeTransformations();b->FinalizeTransformations();
 CSGObject* difference=new CSGObject(CSG_SUBTRACTION);Verify(difference->AssignObjects(a,b),"difference operands assigned");safe_release(a);safe_release(b);
 difference->SetStretch(Vector3(-2,1,3));difference->FinalizeTransformations();RasterizerState rs={0,0};
 for(double side:{-1.0,1.0}){
  RayIntersection hit(Ray(Point3(0,0,0),Vector3(side,0,0)),rs);difference->IntersectRay(hit,RISE_INFINITY,true,true,true);
  Verify(hit.geometric.bHit&&hit.geometric.bHasShaderDirection&&hit.geometric.bHasNormalMapFrame,"CSG cavity adopts new payload");
  Verify(NearV(hit.geometric.vNormal,Vector3(-side,0,0)),"difference cavity complement normal");
  Verify(NearV(hit.geometric.normalMapOnb.w(),hit.geometric.vNormal),"complement UV normal independently promoted");
  Verify(NearV(hit.geometric.vShaderDirection,Vector3Ops::Normalize(Vector3(0,1,3))),"difference raw direction transport");
  Verify(NearV(hit.geometric.onb.v(),Vector3Ops::Cross(hit.geometric.vNormal,hit.geometric.onb.u())),"complement canonical world handedness");
 }
 safe_release(difference);
 RayIntersectionGeometric synthetic(Ray(Point3(0,0,1),Vector3(0,0,-1)),rs);
 synthetic.vNormal=Vector3(0,0,1);synthetic.onb=OrthonormalBasis3D(Vector3(1,0,0),Vector3(0,1,0),Vector3(0,0,1));synthetic.vShaderDirection=Vector3(1,1,1);synthetic.bHasShaderDirection=true;
 const Matrix4 identity=Matrix4Ops::Identity();ModifierFrame::PromoteShaderDirection(synthetic,identity,identity,1);
 const auto originalUV=synthetic.normalMapOnb;ModifierFrame::RebuildPreservingTangent(synthetic,Vector3(.6,0,.8));
 Verify(NearV(synthetic.normalMapOnb.w(),originalUV.w()),"normal modifier freezes original UV normal");
 Matrix4 stretch=identity;stretch._00=-2;stretch._11=1;stretch._22=3;Matrix4 inverse=identity;inverse._00=-.5;inverse._22=1.0/3;
 synthetic.vNormal=Vector3Ops::Normalize(Vector3(-.3,0,.8/3));ModifierFrame::PromoteShaderDirection(synthetic,stretch,inverse,-1);
 Verify(NearV(synthetic.normalMapOnb.w(),Vector3(0,0,1))&&NearV(synthetic.normalMapOnb.u(),Vector3(-1,0,0))&&NearV(synthetic.normalMapOnb.v(),Vector3(0,1,0)),"nested transport promotes UV own N/U/chart handedness independently");
 synthetic.vGeomNormal=Vector3(0,0,-1);synthetic.vNormal=Vector3(0,1,0);ModifierFrame::PromoteShaderDirection(synthetic,identity,identity,1);
 Verify(NearV(synthetic.normalMapOnb.w(),Vector3(0,0,-1)),"complement orientation follows geometric normal even when perturbed normal is perpendicular");
}
void Validation(){
 using namespace RISE;
 IJobPriv* job=0;RISE_CreateJobPriv(&job);char error[256]={0};
 float vertices[]={0,0,0,1,0,0,0,1,0},normals[]={0,0,1},uv[]={0,0,0,1,0,0,0,1,0},directions[]={0,1,0,1,0,1,0,1,0,1,0,1};unsigned indices[]={0,1,2},ni[]={0,0,0};
 rise_blender_mesh mesh={};mesh.name="validation";mesh.vertices=vertices;mesh.normals=normals;mesh.uvs=uv;mesh.vertex_indices=indices;mesh.normal_indices=ni;mesh.uv_indices=indices;mesh.num_vertices=3;mesh.num_normals=1;mesh.num_uvs=3;mesh.num_triangles=1;mesh.tangent_attribute=directions;mesh.num_tangents=3;mesh.tangent_is_shader_direction=2;
 Verify(!add_mesh(*job,mesh,error,sizeof(error)),"invalid semantic rejected");mesh.tangent_is_shader_direction=1;
 mesh.num_tangents=2;Verify(!add_mesh(*job,mesh,error,sizeof(error)),"corner count rejected");mesh.num_tangents=3;
 indices[2]=3;Verify(!add_mesh(*job,mesh,error,sizeof(error)),"position index rejected");indices[2]=2;
 ni[1]=1;Verify(!add_mesh(*job,mesh,error,sizeof(error)),"normal index rejected");ni[1]=0;
 mesh.num_uvs=2;Verify(!add_mesh(*job,mesh,error,sizeof(error)),"UV index rejected");mesh.num_uvs=3;
 directions[1]=0;Verify(!add_mesh(*job,mesh,error,sizeof(error)),"zero shader direction rejected");directions[1]=1;
 directions[3]=0;Verify(!add_mesh(*job,mesh,error,sizeof(error)),"invalid source sign rejected");directions[3]=-1;
 Verify(add_mesh(*job,mesh,error,sizeof(error)),"Mikk metadata sign does not invalidate independent direction");safe_release(job);
}

}
int Run(){
 Validation();ComplementAndFrameTransport();
 float identity[]={1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1},mirror[]={-1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
 float y[]={0,1,0,1,0,1,0,1,0,1,0,1};Case(y,identity,RISE::Vector3(0,1,0),.7853981633974483,false);
 const float q=std::sqrt(.5f);float diagonal[]={-q,q,0,1,-q,q,0,1,-q,q,0,1};Case(diagonal,mirror,RISE::Vector3(std::sqrt(.5),std::sqrt(.5),0),.7853981633974483,false);Case(diagonal,mirror,RISE::Vector3(std::sqrt(.5),std::sqrt(.5),0),.7853981633974483,true);
 float rawPayload[]={1,1,1,1,1,1,1,1,1,1,1,1};const RISE::Vector3 raw(1,1,1);Case(rawPayload,identity,RISE::Vector3(std::sqrt(.5),std::sqrt(.5),0),.7853981633974483,false,&raw);
 float parallelPayload[]={0,0,1,1,0,0,1,1,0,0,1,1};const RISE::Vector3 parallel(0,0,1);Case(parallelPayload,identity,RISE::Vector3(1,0,0),.7853981633974483,false,&parallel);
 float varying[]={1,0,1,-1,0,2,0,-1,2,2,0,-1};const RISE::Vector3 interpolated(1,1,.5);Case(varying,identity,RISE::Vector3(std::sqrt(.5),std::sqrt(.5),0),.7853981633974483,false,&interpolated);
 if(const char* path=std::getenv("RISE_TANGENT_SHADER_CASES")){
  std::ifstream in(path);unsigned count=0;in>>count;Verify(bool(in)&&count>0,"actual exporter cases provided");
  for(unsigned k=0;k<count;++k){float matrix[16],payload[12];double t[3],raw[3],rotation;for(float& v:matrix)in>>v;for(float& v:payload)in>>v;for(double& v:t)in>>v;in>>rotation;for(double& v:raw)in>>v;Verify(bool(in),"actual exporter case parse");if(!in)break;const RISE::Vector3 rawVector(raw[0],raw[1],raw[2]);Case(payload,matrix,RISE::Vector3(t[0],t[1],t[2]),rotation,false,&rawVector);}
 }
 std::cout<<"BlenderShaderDirectionTest "<<checks<<" checks, "<<failures<<" failures\n";return failures?1:0;
}

} // namespace Suite_BlenderShaderDirectionTest

// ============================================================================
//  Sub-suite: BlenderLobeAdditionsTest (from BlenderLobeAdditionsTest.cpp)
// ============================================================================
namespace Suite_BlenderLobeAdditionsTest {
//////////////////////////////////////////////////////////////////////
//
//  BlenderLobeAdditionsTest.cpp - the two lobe additions the Blender
//    shader-graph translation needs (docs/BLENDER_PROCEDURAL_TRANSLATION_DESIGN.md
//    section 5.6): `orennayar_material model energy_preserving` (EON, Cycles'
//    Diffuse BSDF) and `ggx_material fresnel_mode constant` (Cycles' Glossy
//    BSDF, colour times microfacet with no Fresnel term).
//
//  EON
//    A. White furnace: at rho = 1 the directional albedo is 1 (quadrature
//       of the real BRDF at 6 roughnesses x 5 angles up to 88 degrees).  The
//       classic model at sigma 0.5 radians, 60 degrees, is the control that
//       loses energy.
//    B. The closed forms the BRDF is built on: E(mu) (Fujii's G) and Eavg
//       against independent quadratures of the single-scatter term.
//    C. Cycles parity: f cos equals a transcription of Blender 5.3's
//       bsdf_oren_nayar.h times the closure weight (its roughness-0 early
//       return omitted; roughness 0.1 and up), colours 0.2 .. 1.3.
//    D. Reciprocity; RGB/NM agreement at one direction pair; roughness 0 is
//       exactly Lambertian; per-channel colour and roughness are honoured.
//    E. Sampler: every sampled ray's weight is f cos / pdf (RGB and NM),
//       front- and back-face records.
//    F. hemisphericalAlbedo against a double quadrature.
//
//  GGX constant
//    G. At colour 1 the mode is the same function as schlick_f0 with F0 = 1
//       (BRDF value and bihemispherical albedo).
//    H. The single-scatter lobe is colour times the colour-1 lobe at every
//       angle; schlick_f0 at the same colour is the control that rises at
//       grazing.
//    I. White furnace through the sampler, sampler/evaluator agreement for
//       a tinted lobe over a diffuse base, and the tinted multiscatter
//       albedo rs Ess + F_ms(rs) (1 - Ess).
//    I2. The diffuse lobe's flat (1 - rs)^2; the sampler drawing exactly what
//       schlick_f0 F0 = 1 draws; a colour authored far above 1 in one
//       channel never making that channel negative (ComputeFms per channel).
//    J. RGB/NM agreement.
//    L. coated_material over a constant-mode base: through a coat of index
//       1 its white-sky albedo is the base's own; through a coat of index
//       1.5 a constant base with rs 0 matches a coated Lambertian (the
//       recycling model's flat constant-mode diffuse shape).
//    M. Live CST edits of `model` / `fresnel_mode` / roughness and the
//       snapshot clone keep the new options.
//
//  Scene language
//    K. `fresnel_mode constant` and `model energy_preserving` parse to the
//       new modes; the defaults are unchanged; an unknown model is refused.
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	const double kPi = 3.14159265358979323846;

	int g_pass = 0;
	int g_fail = 0;

	//! The IOR stack's current object (none of these lobes refracts).
	StubObject* g_stubObject = 0;

	void Check( bool ok, const std::string& what )
	{
		if( ok ) { ++g_pass; }
		else     { ++g_fail; std::printf( "  FAIL: %s\n", what.c_str() ); }
	}

	void CheckClose( double got, double want, double tol, const std::string& what )
	{
		const bool ok = std::fabs( got - want ) <= tol;
		if( ok ) { ++g_pass; }
		else {
			++g_fail;
			std::printf( "  FAIL: %s  (got %.9g, want %.9g, |diff| %.3g > %.3g)\n",
				what.c_str(), got, want, std::fabs( got - want ), tol );
		}
	}

	template< typename T >
	class Owned
	{
	public:
		//! Adopts the reference a fresh `new` already holds.
		explicit Owned( T* ptr ) : p( ptr ) {}
		~Owned() { safe_release( p ); }
		Owned( const Owned& ) = delete;
		Owned& operator=( const Owned& ) = delete;
		T& operator*() const { return *p; }
		T* operator->() const { return p; }
	private:
		T* p;
	};

	//! Shading normal +Z; the view direction (r = -ray dir) is `wo`.
	RayIntersectionGeometric MakeRIForView( const Vector3& woIn )
	{
		const Vector3 wo = Vector3Ops::Normalize( woIn );
		const Vector3 inDir = wo * -1.0;
		Ray inRay( Point3( wo.x, wo.y, wo.z ), inDir );
		RasterizerState rs = { 0, 0 };
		RayIntersectionGeometric ri( inRay, rs );
		ri.bHit = true;
		ri.range = 1.0;
		ri.ptIntersection = Point3( 0, 0, 0 );
		ri.vNormal = Vector3( 0, 0, 1 );
		ri.vGeomNormal = Vector3( 0, 0, 1 );
		ri.onb.CreateFromW( Vector3( 0, 0, 1 ) );
		ri.ptCoord = Point2( 0.5, 0.5 );
		return ri;
	}

	Vector3 Dir( double thetaDeg, double phiDeg )
	{
		const double t = thetaDeg * kPi / 180.0, p = phiDeg * kPi / 180.0;
		return Vector3( std::sin(t) * std::cos(p), std::sin(t) * std::sin(p), std::cos(t) );
	}

	//! integral of f(wi; view wo) cos(wi) over the hemisphere of wi: the
	//! directional albedo seen from wo (equal to the one lit from wo by
	//! reciprocity).  Midpoint in mu and phi.
	double DirectionalAlbedo( const IBSDF& brdf, const Vector3& wo, int channel, int nMu, int nPhi )
	{
		const RayIntersectionGeometric ri = MakeRIForView( wo );
		double sum = 0;
		for( int i = 0; i < nMu; i++ ) {
			const double mu = ( i + 0.5 ) / nMu;
			const double s = std::sqrt( 1.0 - mu * mu );
			for( int j = 0; j < nPhi; j++ ) {
				const double phi = 2.0 * kPi * ( j + 0.5 ) / nPhi;
				const Vector3 wi( s * std::cos(phi), s * std::sin(phi), mu );
				sum += brdf.value( wi, ri )[channel] * mu;
			}
		}
		return sum * ( 1.0 / nMu ) * ( 2.0 * kPi / nPhi );
	}

	//////////////////////////////////////////////////////////////////
	// EON
	//////////////////////////////////////////////////////////////////

	//! Fujii's G(mu), Cycles' own form (with its grazing Taylor fallback).
	double CyclesG( double cosTheta )
	{
		if( cosTheta < 1e-6 ) {
			return ( kPi / 2 - 2.0 / 3.0 ) - cosTheta;
		}
		const double sinTheta = std::sqrt( std::max( 0.0, 1.0 - cosTheta * cosTheta ) );
		const double theta = std::acos( std::min( 1.0, cosTheta ) );
		return sinTheta * ( theta - 2.0 / 3.0 - sinTheta * cosTheta ) +
			2.0 / 3.0 * ( sinTheta / cosTheta ) * ( 1.0 - sinTheta * sinTheta * sinTheta );
	}

	//! Blender 5.3's bsdf_oren_nayar_eval(), transcribed: the closure weight
	//! (the colour, for the Diffuse BSDF node) times get_intensity, which
	//! already carries the n.l factor.  `wi` is Cycles' view direction,
	//! `wo` the light.
	double CyclesOrenNayarEval( double color, double roughness, const Vector3& view, const Vector3& light )
	{
		const Vector3 n( 0, 0, 1 );
		const double sigma = std::min( 1.0, std::max( 0.0, roughness ) );
		const double a = 1.0 / ( kPi + sigma * ( kPi / 2 - 2.0 / 3.0 ) );
		const double b = sigma * a;
		const double albedo = std::min( 1.0, std::max( 0.0, color ) );	// saturate(color)
		const double Eavg = a * kPi + ( ( 2.0 * kPi - 5.6 ) / 3.0 ) * b;
		const double Ems = ( 1.0 / kPi ) * albedo * ( Eavg / ( 1.0 - Eavg ) ) / ( 1.0 - albedo * ( 1.0 - Eavg ) );
		const double nv = std::max( Vector3Ops::Dot( n, view ), 0.0 );
		const double Ev = a * kPi + b * CyclesG( nv );
		const double multiscatterTerm = Ems * ( 1.0 - Ev );

		const double nl = std::max( Vector3Ops::Dot( n, light ), 0.0 );
		double t = Vector3Ops::Dot( light, view ) - nl * nv;
		if( t > 0 ) {
			t /= std::max( nl, nv ) + FLT_MIN;
		}
		const double single = a + b * t;
		const double El = a * kPi + b * CyclesG( nl );
		const double intensity = nl * ( single + multiscatterTerm * ( 1.0 - El ) );
		return color * intensity;
	}

	//! Single-scatter FON term alone, written independently of the
	//! library: (A + B s/t)/pi per unit albedo.
	double FONSingle( double sigma, const Vector3& wi, const Vector3& wo )
	{
		const double A = 1.0 / ( 1.0 + ( 0.5 - 2.0 / ( 3.0 * kPi ) ) * sigma );
		const double B = sigma * A;
		const double s = Vector3Ops::Dot( wi, wo ) - wi.z * wo.z;
		const double st = s > 0 ? s / std::max( wi.z, wo.z ) : s;
		return ( A + B * st ) / kPi;
	}

	void TestEONFurnace()
	{
		std::printf( "-- A. EON white furnace --\n" );
		Owned<UniformColorPainter> white( new UniformColorPainter( RISEPel( 1, 1, 1 ) ) );
		double worst = 0;
		for( double sigma : { 0.0, 0.1, 0.3, 0.5, 0.8, 1.0 } ) {
			Owned<UniformScalarPainter> r( new UniformScalarPainter( sigma ) );
			Owned<OrenNayarBRDF> eon( new OrenNayarBRDF( *white, *r, true ) );
			for( double deg : { 0.0, 30.0, 60.0, 80.0, 88.0 } ) {
				const double E = DirectionalAlbedo( *eon, Dir( deg, 0 ), 0, 512, 256 );
				worst = std::max( worst, std::fabs( E - 1.0 ) );
				char buf[128];
				std::snprintf( buf, sizeof buf, "EON rho=1 sigma=%.1f theta=%.0f: albedo 1", sigma, deg );
				// The closed form is exactly 1; 2e-5 is the quadrature's own
				// error (measured worst 5.8e-6).
				CheckClose( E, 1.0, 2e-5, buf );
			}
		}
		std::printf( "  worst |albedo - 1| = %.2e\n", worst );

		// Control: the classic model at radians-roughness 0.5 loses energy,
		// so the furnace above can tell the two models apart.
		Owned<UniformScalarPainter> r( new UniformScalarPainter( 0.5 ) );
		Owned<OrenNayarBRDF> classic( new OrenNayarBRDF( *white, *r ) );
		const double Ec = DirectionalAlbedo( *classic, Dir( 60, 0 ), 0, 512, 256 );
		std::printf( "  control: classic sigma=0.5 theta=60 albedo %.4f\n", Ec );
		Check( Ec < 0.95, "control: classic Oren-Nayar at sigma 0.5 loses energy" );
	}

	void TestEONClosedForms()
	{
		std::printf( "-- B. EON closed forms (E(mu), Eavg) --\n" );
		for( double sigma : { 0.25, 0.6, 1.0 } ) {
			// E(mu): quadrature of the independent FON term over wi.
			double eavgQuad = 0;
			const int nMuOuter = 200;
			for( int k = 0; k < nMuOuter; k++ ) {
				const double muO = ( k + 0.5 ) / nMuOuter;
				const Vector3 wo( std::sqrt( 1 - muO * muO ), 0, muO );
				double e = 0;
				const int nMu = 400, nPhi = 256;
				for( int i = 0; i < nMu; i++ ) {
					const double mu = ( i + 0.5 ) / nMu, s = std::sqrt( 1 - mu * mu );
					for( int j = 0; j < nPhi; j++ ) {
						const double phi = 2 * kPi * ( j + 0.5 ) / nPhi;
						e += FONSingle( sigma, Vector3( s * std::cos(phi), s * std::sin(phi), mu ), wo ) * mu;
					}
				}
				e *= ( 1.0 / nMu ) * ( 2 * kPi / nPhi );
				eavgQuad += 2.0 * e * muO / nMuOuter;
				if( k % 50 == 25 ) {
					char buf[128];
					std::snprintf( buf, sizeof buf, "E(mu=%.3f) sigma=%.2f matches quadrature", muO, sigma );
					CheckClose( OrenNayarBRDF::EONSingleScatterAlbedo( sigma, muO ), e, 5e-4, buf );
				}
			}
			// Eavg from the bihemispherical albedo at rho -> 0, where the
			// multiple-scattering term (rho^2) is negligible: R/rho = Eavg.
			const double rho = 1e-6;
			const double eavg = OrenNayarBRDF::EONBihemisphericalAlbedo( rho, sigma ) / rho;
			char buf[128];
			std::snprintf( buf, sizeof buf, "Eavg sigma=%.2f matches 2 int E(mu) mu dmu", sigma );
			CheckClose( eavg, eavgQuad, 5e-4, buf );
			std::printf( "  sigma=%.2f  Eavg closed form %.6f  quadrature %.6f\n", sigma, eavg, eavgQuad );
		}
		CheckClose( OrenNayarBRDF::EONSingleScatterAlbedo( 0.7, 0.0 ), 1.0, 1e-12, "E(mu=0) is 1 (grazing)" );
		{
			// 1 - E(mu) -> (B/pi) mu as mu -> 0.  The unrewritten Fujii form
			// (sin/cos)(1 - sin^3) reads this ratio as about 2 at mu = 1e-9.
			const double s = 0.7, A = 1.0 / ( 1.0 + ( 0.5 - 2.0 / ( 3.0 * kPi ) ) * s ), B = s * A;
			const double mu = 1e-9;
			CheckClose( ( 1.0 - OrenNayarBRDF::EONSingleScatterAlbedo( s, mu ) ) / ( B / kPi * mu ), 1.0, 1e-3,
				"1 - E(mu) has the right slope at grazing (no cancellation)" );
		}
	}

	void TestEONCyclesParity()
	{
		std::printf( "-- C. EON matches Blender 5.3's bsdf_oren_nayar.h --\n" );
		double worst = 0;
		for( double color : { 0.2, 0.5, 0.8, 1.0, 1.3 } ) {
			for( double sigma : { 0.1, 0.5, 1.0 } ) {
				Owned<UniformColorPainter> c( new UniformColorPainter( RISEPel( color, color, color ) ) );
				Owned<UniformScalarPainter> r( new UniformScalarPainter( sigma ) );
				Owned<OrenNayarBRDF> eon( new OrenNayarBRDF( *c, *r, true ) );
				for( double tv : { 0.0, 35.0, 70.0, 85.0 } ) {
					for( double tl : { 10.0, 45.0, 80.0 } ) {
						for( double dphi : { 0.0, 90.0, 180.0 } ) {
							const Vector3 view = Dir( tv, 0 ), light = Dir( tl, dphi );
							const double ours = eon->value( light, MakeRIForView( view ) )[0] * light.z;
							const double cycles = CyclesOrenNayarEval( color, sigma, view, light );
							const double rel = std::fabs( ours - cycles ) / std::max( 1e-12, cycles );
							worst = std::max( worst, rel );
						}
					}
				}
			}
		}
		std::printf( "  worst relative difference %.2e\n", worst );
		Check( worst < 1e-9, "EON f cos equals Cycles 5.3 (weight times intensity)" );
	}

	void TestEONSymmetryAndTwins()
	{
		std::printf( "-- D. EON reciprocity, RGB/NM, roughness 0 --\n" );
		Owned<UniformColorPainter> c( new UniformColorPainter( RISEPel( 0.7, 0.4, 0.9 ) ) );
		Owned<UniformScalarPainter> r( new UniformScalarPainter( 0.65 ) );
		Owned<OrenNayarBRDF> eon( new OrenNayarBRDF( *c, *r, true ) );
		double worstRecip = 0;
		for( double ta : { 5.0, 40.0, 75.0 } ) for( double tb : { 20.0, 60.0, 85.0 } ) for( double dp : { 0.0, 70.0, 180.0 } ) {
			const Vector3 a = Dir( ta, 0 ), b = Dir( tb, dp );
			const RISEPel ab = eon->value( a, MakeRIForView( b ) );
			const RISEPel ba = eon->value( b, MakeRIForView( a ) );
			for( int k = 0; k < 3; k++ ) worstRecip = std::max( worstRecip, std::fabs( ab[k] - ba[k] ) / std::max( 1e-12, ab[k] ) );
		}
		Check( worstRecip < 1e-12, "EON is reciprocal" );

		// NM: a white painter uplifts to exactly 1 at every wavelength.
		Owned<UniformColorPainter> white( new UniformColorPainter( RISEPel( 1, 1, 1 ) ) );
		Owned<OrenNayarBRDF> eonW( new OrenNayarBRDF( *white, *r, true ) );
		const Vector3 v = Dir( 50, 0 ), l = Dir( 30, 120 );
		const RayIntersectionGeometric ri = MakeRIForView( v );
		CheckClose( eonW->valueNM( l, ri, 550.0 ), eonW->value( l, ri )[0], 1e-12, "EON valueNM equals value" );

		Owned<UniformScalarPainter> zero( new UniformScalarPainter( 0.0 ) );
		Owned<OrenNayarBRDF> flat( new OrenNayarBRDF( *c, *zero, true ) );
		const RISEPel f = flat->value( l, ri );
		CheckClose( f[1], 0.4 / kPi, 1e-15, "EON at roughness 0 is Lambertian" );

		// Per-channel colour and roughness: channel k of an RGB material
		// equals a grey material built from channel k's own values.
		const double rho[3] = { 0.7, 0.4, 0.9 }, sig[3] = { 0.1, 0.55, 1.0 };
		Owned<RGBScalarPainter> rr( new RGBScalarPainter( sig[0], sig[1], sig[2] ) );
		Owned<OrenNayarBRDF> mixed( new OrenNayarBRDF( *c, *rr, true ) );
		const RISEPel fm = mixed->value( l, ri );
		RISEPel hm;
		mixed->hemisphericalAlbedo( ri, hm );
		for( int k = 0; k < 3; k++ ) {
			Owned<UniformColorPainter> ck( new UniformColorPainter( RISEPel( rho[k], rho[k], rho[k] ) ) );
			Owned<UniformScalarPainter> sk( new UniformScalarPainter( sig[k] ) );
			Owned<OrenNayarBRDF> grey( new OrenNayarBRDF( *ck, *sk, true ) );
			RISEPel hg;
			grey->hemisphericalAlbedo( ri, hg );
			char buf[96];
			std::snprintf( buf, sizeof buf, "EON channel %d uses its own colour and roughness", k );
			CheckClose( fm[k], grey->value( l, ri )[0], 1e-15, buf );
			std::snprintf( buf, sizeof buf, "EON hemisphericalAlbedo channel %d", k );
			CheckClose( hm[k], hg[0], 1e-15, buf );
		}
	}

	void TestEONSampler()
	{
		std::printf( "-- E. EON sampler weight is f cos / pdf --\n" );
		Owned<UniformColorPainter> c( new UniformColorPainter( RISEPel( 0.9, 0.5, 0.2 ) ) );
		Owned<UniformScalarPainter> r( new UniformScalarPainter( 0.8 ) );
		Owned<OrenNayarBRDF> brdf( new OrenNayarBRDF( *c, *r, true ) );
		Owned<OrenNayarSPF> spf( new OrenNayarSPF( *c, *r, true ) );
		RandomNumberGenerator rng;
		IndependentSampler sampler( rng );
		const IORStack stack = MakeTestIORStack( g_stubObject );
		double worst = 0, worstNM = 0;
		int n = 0, backRays = 0, weightless = 0;
		for( double deg : { 0.0, 45.0, 80.0, 180.0 - 30.0, 180.0 - 75.0 } ) {
			// Angles past 90 view the surface from behind: the BRDF, the
			// sampler and the density must all flip to the same side.
			const RayIntersectionGeometric ri = MakeRIForView( Dir( deg, 30 ) );
			for( int i = 0; i < 2000; i++ ) {
				ScatteredRayContainer sc;
				spf->Scatter( ri, sampler, sc, stack );
				for( unsigned int k = 0; k < sc.Count(); k++ ) {
					const ScatteredRay& s = sc[k];
					const Vector3 d = s.ray.Dir();
					const RISEPel want = brdf->value( d, ri ) * ( std::fabs( d.z ) / s.pdf );
					for( int ch = 0; ch < 3; ch++ ) worst = std::max( worst, std::fabs( s.kray[ch] - want[ch] ) );
					CheckClose( spf->Pdf( ri, d, stack ), s.pdf, 1e-12, "stored pdf equals Pdf()" );
					if( !( std::fabs( s.kray[0] ) > 0 ) ) ++weightless;
					++n;
					if( deg > 90 ) ++backRays;
				}
				ScatteredRayContainer scNM;
				spf->ScatterNM( ri, sampler, 600.0, scNM, stack );
				for( unsigned int k = 0; k < scNM.Count(); k++ ) {
					const ScatteredRay& s = scNM[k];
					const Vector3 d = s.ray.Dir();
					worstNM = std::max( worstNM, std::fabs( s.krayNM - brdf->valueNM( d, ri, 600.0 ) * std::fabs( d.z ) / s.pdf ) );
				}
			}
		}
		std::printf( "  %d rays, worst |kray - f cos/pdf| RGB %.2e NM %.2e\n", n, worst, worstNM );
		Check( n > 1000, "sampler emitted rays" );
		Check( backRays > 500, "sampler emitted rays from back-face records" );
		Check( weightless == 0, "every sampled ray carries weight" );
		Check( worst < 1e-12, "EON RGB weight is f cos / pdf" );
		Check( worstNM < 1e-12, "EON NM weight is f cos / pdf" );
	}

	void TestEONHemispherical()
	{
		std::printf( "-- F. EON hemisphericalAlbedo --\n" );
		for( double rho : { 0.3, 0.8, 1.0 } ) for( double sigma : { 0.2, 0.7, 1.0 } ) {
			Owned<UniformColorPainter> c( new UniformColorPainter( RISEPel( rho, rho, rho ) ) );
			Owned<UniformScalarPainter> r( new UniformScalarPainter( sigma ) );
			Owned<OrenNayarBRDF> eon( new OrenNayarBRDF( *c, *r, true ) );
			double quad = 0;
			const int nMu = 64;
			for( int k = 0; k < nMu; k++ ) {
				const double muO = ( k + 0.5 ) / nMu;
				quad += 2.0 * DirectionalAlbedo( *eon, Vector3( std::sqrt( 1 - muO * muO ), 0, muO ), 0, 200, 128 ) * muO / nMu;
			}
			RISEPel h;
			eon->hemisphericalAlbedo( MakeRIForView( Vector3( 0, 0, 1 ) ), h );
			char buf[128];
			std::snprintf( buf, sizeof buf, "hemisphericalAlbedo rho=%.1f sigma=%.1f", rho, sigma );
			CheckClose( h[0], quad, 1.5e-3, buf );
		}
	}

	//////////////////////////////////////////////////////////////////
	// GGX constant
	//////////////////////////////////////////////////////////////////

	struct GGXSet
	{
		Owned<UniformColorPainter> rd, rs;
		Owned<UniformScalarPainter> alpha, ior, ext;
		Owned<GGXBRDF> brdf;
		Owned<GGXSPF> spf;
		GGXSet( double diffuse, double spec, double a, FresnelMode mode ) :
			rd( new UniformColorPainter( RISEPel( diffuse, diffuse, diffuse ) ) ),
			rs( new UniformColorPainter( RISEPel( spec, spec, spec ) ) ),
			alpha( new UniformScalarPainter( a ) ),
			ior( new UniformScalarPainter( 2.5 ) ),
			ext( new UniformScalarPainter( 3.0 ) ),
			brdf( new GGXBRDF( *rd, *rs, *alpha, *alpha, *ior, *ext, mode ) ),
			spf( new GGXSPF( *rd, *rs, *alpha, *alpha, *ior, *ext, mode ) ) {}
	};

	void TestGGXConstantEqualsSchlickOne()
	{
		std::printf( "-- G. GGX constant at colour 1 equals schlick_f0 F0 = 1 --\n" );
		double worst = 0, worstH = 0;
		for( double a : { 0.05, 0.3, 0.8 } ) {
			GGXSet c( 0.3, 1.0, a, eFresnelConstant ), s( 0.3, 1.0, a, eFresnelSchlickF0 );
			for( double tv : { 0.0, 40.0, 75.0, 88.0 } ) for( double tl : { 10.0, 50.0, 85.0 } ) for( double dp : { 0.0, 90.0, 180.0 } ) {
				const RayIntersectionGeometric ri = MakeRIForView( Dir( tv, 0 ) );
				const Vector3 l = Dir( tl, dp );
				const RISEPel fc = c.brdf->value( l, ri ), fs = s.brdf->value( l, ri );
				worst = std::max( worst, std::fabs( fc[0] - fs[0] ) / std::max( 1e-12, fs[0] ) );
			}
			RISEPel hc, hs;
			c.brdf->hemisphericalAlbedo( MakeRIForView( Vector3( 0, 0, 1 ) ), hc );
			s.brdf->hemisphericalAlbedo( MakeRIForView( Vector3( 0, 0, 1 ) ), hs );
			worstH = std::max( worstH, std::fabs( hc[0] - hs[0] ) );
		}
		Check( worst < 1e-12, "value: constant(1) == schlick_f0(1)" );
		Check( worstH < 1e-12, "hemisphericalAlbedo: constant(1) == schlick_f0(1)" );
	}

	void TestGGXConstantAngleIndependence()
	{
		std::printf( "-- H. GGX constant single scatter is colour times the white lobe --\n" );
		const double tint = 0.4;
		GGXSet c( 0.0, tint, 0.3, eFresnelConstant ), w( 0.0, 1.0, 0.3, eFresnelConstant ), s( 0.0, tint, 0.3, eFresnelSchlickF0 );
		const IORStack stack = MakeTestIORStack( g_stubObject );
		double worst = 0, schlickGrazing = 0;
		for( double tv : { 0.0, 45.0, 80.0, 87.0 } ) for( double tl : { 0.0, 45.0, 80.0, 87.0 } ) {
			const RayIntersectionGeometric ri = MakeRIForView( Dir( tv, 0 ) );
			const Vector3 l = Dir( tl, 180 );
			RISEPel oc[5], ow[5], os[5];
			c.brdf->valueByScatterType( l, ri, &stack, oc );
			w.brdf->valueByScatterType( l, ri, &stack, ow );
			s.brdf->valueByScatterType( l, ri, &stack, os );
			const double ref = ow[ScatteredRay::eRayReflection][0];
			if( ref <= 1e-12 ) continue;
			worst = std::max( worst, std::fabs( oc[ScatteredRay::eRayReflection][0] / ref - tint ) );
			if( tv >= 80 && tl >= 80 ) schlickGrazing = std::max( schlickGrazing, os[ScatteredRay::eRayReflection][0] / ref );
		}
		std::printf( "  constant ratio worst |r - %.2f| = %.2e;  schlick_f0 grazing ratio %.3f\n", tint, worst, schlickGrazing );
		Check( worst < 1e-12, "constant: reflection lobe is colour x white lobe at every angle" );
		Check( schlickGrazing > tint * 1.2, "control: schlick_f0 at the same colour rises at grazing" );
	}

	void TestGGXConstantFurnaceAndSampler()
	{
		std::printf( "-- I. GGX constant furnace and sampler/evaluator agreement --\n" );
		const IORStack stack = MakeTestIORStack( g_stubObject );
		const int N = 200000;
		for( double a : { 0.1, 0.3, 0.6, 1.0 } ) for( double deg : { 0.0, 45.0, 75.0 } ) {
			for( int variant = 0; variant < 3; variant++ ) {
				// variant 0: white spec, black diffuse (furnace = 1).
				// variant 1: tint 0.5 over a 0.3 diffuse (sampler == evaluator).
				// variant 2: tint 0.5, black diffuse: rs Ess + F_ms(rs) (1 - Ess).
				const double rd = ( variant == 1 ) ? 0.3 : 0.0;
				const double rs = ( variant == 0 ) ? 1.0 : 0.5;
				GGXSet g( rd, rs, a, eFresnelConstant );
				const RayIntersectionGeometric ri = MakeRIForView( Dir( deg, 0 ) );
				RandomNumberGenerator rng;
				IndependentSampler sampler( rng );
				double sumK = 0, sumK2 = 0, sumF = 0;
				for( int i = 0; i < N; i++ ) {
					ScatteredRayContainer sc;
					g.spf->Scatter( ri, sampler, sc, stack );
					double k = 0, f = 0;
					for( unsigned int j = 0; j < sc.Count(); j++ ) {
						const ScatteredRay& s = sc[j];
						const Vector3 d = s.ray.Dir();
						k += s.kray[0];
						const double p = g.spf->Pdf( ri, d, stack );
						if( p > 0 ) f += g.brdf->value( d, ri )[0] * d.z / p;
					}
					sumK += k; sumK2 += k * k; sumF += f;
				}
				const double mean = sumK / N;
				const double se = std::sqrt( std::max( 0.0, sumK2 / N - mean * mean ) / N );
				const double meanF = sumF / N;
				char buf[160];
				if( variant == 0 ) {
					std::printf( "  alpha=%.1f theta=%2.0f  furnace %.4f (se %.1e)\n", a, deg, mean, se );
					std::snprintf( buf, sizeof buf, "furnace alpha=%.1f theta=%.0f: albedo %.4f", a, deg, mean );
					// Monte Carlo noise plus the multiscatter LUT's own residual
					// (the schlick_f0 F0 = 1 lobe is the same function, G above).
					// Measured 0.9944 .. 1.0018.
					CheckClose( mean, 1.0, std::max( 6.0 * se, 4e-3 ), buf );
				}
				if( variant == 2 ) {
					const double mu = std::cos( deg * kPi / 180.0 );
					const double ess = MicrofacetEnergyLUT::LookupEssG2( mu, a );
					const double eavg = MicrofacetEnergyLUT::LookupEavgG2( a );
					const double want = rs * ess + MicrofacetEnergyLUT::ComputeFms<Scalar>( rs, eavg ) * ( 1.0 - ess );
					std::snprintf( buf, sizeof buf, "tinted albedo alpha=%.1f theta=%.0f: %.4f vs rs Ess + Fms (1-Ess) %.4f",
						a, deg, mean, want );
					CheckClose( mean, want, std::max( 6.0 * se, 4e-3 ), buf );
				}
				std::snprintf( buf, sizeof buf, "sampler == evaluator alpha=%.1f theta=%.0f variant %d (%.4f vs %.4f, se %.1e)",
					a, deg, variant, mean, meanF, se );
				CheckClose( mean, meanF, std::max( 6.0 * se, 2e-3 ), buf );
			}
		}
	}

	void TestGGXConstantDiffuseAndSampler()
	{
		std::printf( "-- I2. GGX constant diffuse (1 - rs)^2 and sampler identity --\n" );
		// The diffuse lobe's interface transmission is flat: value with a
		// white diffuse minus value without it is (1 - rs)^2 / pi everywhere.
		const double rs = 0.5;
		GGXSet withD( 1.0, rs, 0.3, eFresnelConstant ), noD( 0.0, rs, 0.3, eFresnelConstant );
		double worst = 0;
		for( double tv : { 0.0, 45.0, 80.0, 88.0 } ) for( double tl : { 5.0, 50.0, 85.0 } ) {
			const RayIntersectionGeometric ri = MakeRIForView( Dir( tv, 0 ) );
			const Vector3 l = Dir( tl, 120 );
			const double d = withD.brdf->value( l, ri )[0] - noD.brdf->value( l, ri )[0];
			worst = std::max( worst, std::fabs( d - ( 1 - rs ) * ( 1 - rs ) / kPi ) );
		}
		Check( worst < 1e-12, "constant: the diffuse lobe is rd (1 - rs)^2 / pi at every angle" );

		// At colour 1 the sampler draws exactly what schlick_f0 F0 = 1 draws.
		GGXSet c( 0.3, 1.0, 0.4, eFresnelConstant ), s( 0.3, 1.0, 0.4, eFresnelSchlickF0 );
		const IORStack stack = MakeTestIORStack( g_stubObject );
		const RayIntersectionGeometric ri = MakeRIForView( Dir( 55, 0 ) );
		RandomNumberGenerator rngC( 12345u ), rngS( 12345u );
		IndependentSampler sc( rngC ), ss( rngS );
		int mismatch = 0;
		for( int i = 0; i < 20000; i++ ) {
			ScatteredRayContainer a, b;
			c.spf->Scatter( ri, sc, a, stack );
			s.spf->Scatter( ri, ss, b, stack );
			if( a.Count() != b.Count() ) { ++mismatch; continue; }
			for( unsigned int k = 0; k < a.Count(); k++ ) {
				if( !( a[k].kray[0] == b[k].kray[0] ) || !( a[k].pdf == b[k].pdf ) ||
					!( a[k].ray.Dir().x == b[k].ray.Dir().x ) ) ++mismatch;
			}
		}
		Check( mismatch == 0, "constant(1) samples bit-for-bit what schlick_f0(1) samples" );

		// A colour authored far above 1 in one channel: its multiscatter
		// denominator 1 - rs (1 - Eavg) is negative, and before ComputeFms
		// guarded each channel the other channels' positive denominators let
		// that channel's F_ms through negative.
		Owned<UniformColorPainter> rd0( new UniformColorPainter( RISEPel( 0, 0, 0 ) ) );
		Owned<UniformColorPainter> hot( new UniformColorPainter( RISEPel( 6.0, 0.2, 0.2 ) ) );
		Owned<UniformScalarPainter> a1( new UniformScalarPainter( 1.0 ) );
		Owned<UniformScalarPainter> ior( new UniformScalarPainter( 1.5 ) ), ext( new UniformScalarPainter( 0.0 ) );
		Owned<GGXBRDF> hotBrdf( new GGXBRDF( *rd0, *hot, *a1, *a1, *ior, *ext, eFresnelConstant ) );
		double minChannel = 1e30;
		for( double tv : { 0.0, 60.0, 85.0 } ) for( double tl : { 10.0, 60.0, 85.0 } ) {
			const RISEPel f = hotBrdf->value( Dir( tl, 150 ), MakeRIForView( Dir( tv, 0 ) ) );
			for( int k = 0; k < 3; k++ ) minChannel = std::min( minChannel, (double)f[k] );
		}
		std::printf( "  over-bright colour: smallest channel value %.4g\n", minChannel );
		Check( minChannel >= 0, "an over-bright colour never makes a channel negative" );
	}

	void TestGGXConstantNM()
	{
		std::printf( "-- J. GGX constant RGB/NM --\n" );
		GGXSet g( 0.0, 1.0, 0.35, eFresnelConstant );
		double worst = 0;
		for( double tv : { 0.0, 50.0, 80.0 } ) for( double tl : { 20.0, 60.0 } ) {
			const RayIntersectionGeometric ri = MakeRIForView( Dir( tv, 0 ) );
			const Vector3 l = Dir( tl, 160 );
			worst = std::max( worst, std::fabs( g.brdf->valueNM( l, ri, 500.0 ) - g.brdf->value( l, ri )[0] ) );
		}
		Check( worst < 1e-9, "GGX constant valueNM equals value for a white colour" );
	}

	//////////////////////////////////////////////////////////////////
	// Scene language
	//////////////////////////////////////////////////////////////////

	Job* LoadScene( const std::string& body, const char* tag )
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir[dir.size()-1] != '/' ) dir += '/';
		const std::string path = dir + "rise_bladd_" + tag + ".RISEscene";
		{ std::ofstream o( path.c_str(), std::ios::binary | std::ios::trunc ); o << body; }
		Job* job = new Job();
		const bool ok = job->LoadAsciiSceneViaCst( path.c_str() );
		std::remove( path.c_str() );
		if( !ok ) { job->release(); return nullptr; }
		return job;
	}

	void TestCoatedOverConstant()
	{
		std::printf( "-- L. coated_material over a constant-mode GGX base --\n" );
		const std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\n\tname\twhite\n\tcolor\t1 1 1\n}\n"
			"uniformcolor_painter\n{\n\tname\thalf\n\tcolor\t0.5 0.5 0.5\n}\n"
			"ggx_material\n{\n\tname\tbase\n\trd\twhite\n\trs\thalf\n\talphax\t0.3\n\talphay\t0.3\n\tfresnel_mode\tconstant\n}\n"
			"coated_material\n{\n\tname\tcoated\n\tbase\tbase\n\tcoat_ior\t1.0\n\tcoat_roughness\t0.02\n}\n";
		Job* job = LoadScene( s, "coated" );
		Check( job != nullptr, "coated scene loads" );
		if( !job ) return;
		const IMaterial* base = job->GetMaterials()->GetItem( "base" );
		const IMaterial* coated = job->GetMaterials()->GetItem( "coated" );
		Check( base && coated && base->GetBSDF() && coated->GetBSDF(), "materials have BSDFs" );
		if( base && coated && base->GetBSDF() && coated->GetBSDF() ) {
			const RayIntersectionGeometric ri = MakeRIForView( Vector3( 0, 0, 1 ) );
			RISEPel hb, hc;
			base->GetBSDF()->hemisphericalAlbedo( ri, hb );
			coated->GetBSDF()->hemisphericalAlbedo( ri, hc );
			std::printf( "  base white-sky albedo %.5f, through an index-1 coat %.5f\n", hb[0], hc[0] );
			// The lobe reservoir (0.70853) and the base's bihemispherical table
			// (0.70856) agree to 3e-5 here.  Without the flat constant-mode
			// shape (Schlick rise plus Schlick-shaped diffuse) the reservoir
			// reads 0.69312, a measured 0.0154 gap, so 1e-3 separates the two.
			CheckClose( hc[0], hb[0], 1e-3, "coated (coat index 1) white-sky albedo equals the constant base's" );
		}
		job->release();
	}

	//! Coat index 1.5: a constant-mode base with rs = 0 is a Lambertian
	//! (rd/pi, no specular, (1 - 0)^2 interface), so its coated white-sky
	//! albedo through the GGX lobe reservoir (the flat J1 integrals) must
	//! match the coated Lambertian, which coated_material evaluates by its
	//! own interior-diffuse model.  The Schlick-shaped diffuse (sA) does not:
	//! without the flat shape the reservoir reads 0.50044 against 0.53229.
	void TestCoatedOverConstantRefracting()
	{
		std::printf( "-- L2. coated constant base vs coated Lambertian, coat index 1.5 --\n" );
		const std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\n\tname\tgrey\n\tcolor\t0.7 0.7 0.7\n}\n"
			"uniformcolor_painter\n{\n\tname\tblack\n\tcolor\t0 0 0\n}\n"
			"ggx_material\n{\n\tname\tbase\n\trd\tgrey\n\trs\tblack\n\talphax\t0.3\n\talphay\t0.3\n\tfresnel_mode\tconstant\n}\n"
			"lambertian_material\n{\n\tname\tlamb\n\treflectance\tgrey\n}\n"
			"coated_material\n{\n\tname\tcg\n\tbase\tbase\n\tcoat_ior\t1.5\n\tcoat_roughness\t0.02\n}\n"
			"coated_material\n{\n\tname\tcl\n\tbase\tlamb\n\tcoat_ior\t1.5\n\tcoat_roughness\t0.02\n}\n"
			"coated_material\n{\n\tname\tcga\n\tbase\tbase\n\tcoat_ior\t1.5\n\tcoat_roughness\t0.02\n\tcoat_thickness\t0.5\n\tcoat_absorption\t0.3\n}\n"
			"coated_material\n{\n\tname\tcla\n\tbase\tlamb\n\tcoat_ior\t1.5\n\tcoat_roughness\t0.02\n\tcoat_thickness\t0.5\n\tcoat_absorption\t0.3\n}\n";
		Job* job = LoadScene( s, "coated15" );
		Check( job != nullptr, "coated index-1.5 scene loads" );
		if( !job ) return;
		const IMaterial* cg = job->GetMaterials()->GetItem( "cg" );
		const IMaterial* cl = job->GetMaterials()->GetItem( "cl" );
		if( cg && cl && cg->GetBSDF() && cl->GetBSDF() ) {
			const RayIntersectionGeometric ri = MakeRIForView( Vector3( 0, 0, 1 ) );
			RISEPel hg, hl;
			cg->GetBSDF()->hemisphericalAlbedo( ri, hg );
			cl->GetBSDF()->hemisphericalAlbedo( ri, hl );
			std::printf( "  coated constant(rs 0) %.5f vs coated Lambertian %.5f\n", hg[0], hl[0] );
			CheckClose( hg[0], hl[0], 2e-3, "coated constant base with rs 0 matches the coated Lambertian" );
		} else {
			Check( false, "coated index-1.5 materials have BSDFs" );
		}
		// Directional: value, valueNM and the albedo guide through an
		// absorbing coat (LobeReturn / LobeEscape's flat branches, the NM
		// reader and the absorbing-coat basis blend that carries J1).
		const IMaterial* cga = job->GetMaterials()->GetItem( "cga" );
		const IMaterial* cla = job->GetMaterials()->GetItem( "cla" );
		if( cga && cla && cga->GetBSDF() && cla->GetBSDF() ) {
			double worst = 0;
			for( double tv : { 0.0, 30.0, 60.0, 80.0 } ) {
				const RayIntersectionGeometric ri = MakeRIForView( Dir( tv, 0 ) );
				for( double tl : { 5.0, 25.0, 45.0, 65.0 } ) for( double dp : { 0.0, 180.0 } ) {
					const Vector3 l = Dir( tl, dp );
					const double a = cga->GetBSDF()->value( l, ri )[0], b = cla->GetBSDF()->value( l, ri )[0];
					const double an = cga->GetBSDF()->valueNM( l, ri, 550.0 ), bn = cla->GetBSDF()->valueNM( l, ri, 550.0 );
					worst = std::max( worst, std::fabs( a - b ) / std::max( 1e-12, b ) );
					worst = std::max( worst, std::fabs( an - bn ) / std::max( 1e-12, bn ) );
				}
				const double ag = cga->GetBSDF()->albedo( ri )[0], al = cla->GetBSDF()->albedo( ri )[0];
				worst = std::max( worst, std::fabs( ag - al ) / std::max( 1e-12, al ) );
			}
			std::printf( "  absorbing coat: worst relative |constant(rs 0) - Lambertian| %.2e\n", worst );
			// Measured 4.3e-5: the lobe reservoir's quadratures against the
			// Lambertian model's closed-form interior diffuse.
			Check( worst < 2e-4, "coated constant(rs 0) equals coated Lambertian in value, valueNM and albedo (absorbing coat)" );
		} else {
			Check( false, "absorbing-coat materials have BSDFs" );
		}
		job->release();
	}

	//! The editor's live paths: a CST edit of `model` / `fresnel_mode`
	//! re-creates the material with the new option, a roughness edit keeps
	//! EON, and the snapshot clone carries both.
	void TestLiveEditsAndClone()
	{
		std::printf( "-- M. live edits and snapshot clones --\n" );
		const std::string s =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\n\tname\tgrey\n\tcolor\t0.6 0.6 0.6\n}\n"
			"orennayar_material\n{\n\tname\ton\n\treflectance\tgrey\n\troughness\t0.5\n}\n"
			"ggx_material\n{\n\tname\tgg\n\trd\tnone\n\trs\tgrey\n}\n";
		Job* job = LoadScene( s, "edit" );
		Check( job != nullptr, "edit scene loads" );
		if( !job ) return;
		auto eon = [&]() {
			const OrenNayarMaterial* o = dynamic_cast<const OrenNayarMaterial*>( job->GetMaterials()->GetItem( "on" ) );
			return o && o->IsEnergyPreserving();
		};
		auto mode = [&]() {
			const GGXMaterial* g = dynamic_cast<const GGXMaterial*>( job->GetMaterials()->GetItem( "gg" ) );
			return g ? (int)g->GetFresnelMode() : -1;
		};
		Check( !eon(), "edit scene starts classic" );
		job->ApplyCstParamEditChecked( "on", "material", "model", 0, "energy_preserving" );
		Check( eon(), "editing model to energy_preserving re-creates the material as EON" );
		job->ApplyCstParamEditChecked( "on", "material", "roughness", 0, "0.8" );
		Check( eon(), "editing roughness keeps EON" );
		job->ApplyCstParamEditChecked( "gg", "material", "fresnel_mode", 0, "constant" );
		Check( mode() == (int)eFresnelConstant, "editing fresnel_mode to constant takes effect" );

		const IMaterial* oc = CloneMaterialForSnapshot( job->GetMaterials()->GetItem( "on" ) );
		const OrenNayarMaterial* ocn = dynamic_cast<const OrenNayarMaterial*>( oc );
		Check( ocn && ocn->IsEnergyPreserving(), "snapshot clone keeps EON" );
		const IMaterial* gc = CloneMaterialForSnapshot( job->GetMaterials()->GetItem( "gg" ) );
		const GGXMaterial* gcn = dynamic_cast<const GGXMaterial*>( gc );
		Check( gcn && gcn->GetFresnelMode() == eFresnelConstant, "snapshot clone keeps constant mode" );
		safe_release( oc );
		safe_release( gc );
		job->release();
	}

	void TestSceneLanguage()
	{
		std::printf( "-- K. scene language --\n" );
		const std::string pre =
			"RISE ASCII SCENE 7\n"
			"uniformcolor_painter\n{\n\tname\tgrey\n\tcolor\t0.6 0.6 0.6\n}\n";
		{
			const std::string s = pre +
				"ggx_material\n{\n\tname\tglossy\n\trd\tnone\n\trs\tgrey\n\talphax\t0.2\n\talphay\t0.2\n\tfresnel_mode\tconstant\n}\n"
				"ggx_material\n{\n\tname\tdefault_ggx\n\trd\tnone\n\trs\tgrey\n}\n"
				"orennayar_material\n{\n\tname\teon\n\treflectance\tgrey\n\troughness\t0.5\n\tmodel\tenergy_preserving\n}\n"
				"orennayar_material\n{\n\tname\tclassic\n\treflectance\tgrey\n\troughness\t0.5\n}\n";
			Job* job = LoadScene( s, "ok" );
			Check( job != nullptr, "scene with the new options loads" );
			if( job ) {
				const GGXMaterial* g = dynamic_cast<const GGXMaterial*>( job->GetMaterials()->GetItem( "glossy" ) );
				Check( g && g->GetFresnelMode() == eFresnelConstant, "fresnel_mode constant parses to eFresnelConstant" );
				const GGXMaterial* d = dynamic_cast<const GGXMaterial*>( job->GetMaterials()->GetItem( "default_ggx" ) );
				Check( d && d->GetFresnelMode() == eFresnelConductor, "ggx default stays conductor" );
				const OrenNayarMaterial* e = dynamic_cast<const OrenNayarMaterial*>( job->GetMaterials()->GetItem( "eon" ) );
				Check( e && e->IsEnergyPreserving(), "model energy_preserving parses to EON" );
				const OrenNayarMaterial* c = dynamic_cast<const OrenNayarMaterial*>( job->GetMaterials()->GetItem( "classic" ) );
				Check( c && !c->IsEnergyPreserving(), "orennayar default stays classic" );
				job->release();
			}
		}
		{
			const std::string s = pre +
				"orennayar_material\n{\n\tname\tbad\n\treflectance\tgrey\n\troughness\t0.5\n\tmodel\tfujii\n}\n";
			Job* job = LoadScene( s, "bad" );
			Check( job == nullptr, "an unknown Oren-Nayar model is refused" );
			if( job ) job->release();
		}
	}
}

int Run()
{
	g_stubObject = new StubObject();

	TestEONFurnace();
	TestEONClosedForms();
	TestEONCyclesParity();
	TestEONSymmetryAndTwins();
	TestEONSampler();
	TestEONHemispherical();
	TestGGXConstantEqualsSchlickOne();
	TestGGXConstantAngleIndependence();
	TestGGXConstantFurnaceAndSampler();
	TestGGXConstantDiffuseAndSampler();
	TestGGXConstantNM();
	TestCoatedOverConstant();
	TestCoatedOverConstantRefracting();
	TestLiveEditsAndClone();
	TestSceneLanguage();

	safe_release( g_stubObject );

	std::printf( "\nBlenderLobeAdditionsTest: %d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_BlenderLobeAdditionsTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "BlenderBridgeAlphaTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeAlphaTest] ---\n");
		const int rc = Suite_BlenderBridgeAlphaTest::Run(argc, argv);
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeAlphaTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderBridgeMixAttrAOTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeMixAttrAOTest] ---\n");
		const int rc = Suite_BlenderBridgeMixAttrAOTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeMixAttrAOTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderBridgeTangentTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderBridgeTangentTest] ---\n");
		const int rc = Suite_BlenderBridgeTangentTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderBridgeTangentTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderShaderDirectionTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderShaderDirectionTest] ---\n");
		const int rc = Suite_BlenderShaderDirectionTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderShaderDirectionTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "BlenderLobeAdditionsTest") == 0) {
		++ran;
		std::printf("\n--- [BlenderLobeAdditionsTest] ---\n");
		const int rc = Suite_BlenderLobeAdditionsTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite BlenderLobeAdditionsTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== BlenderBridgeRenderRuntimeTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
