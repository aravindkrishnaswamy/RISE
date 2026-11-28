//////////////////////////////////////////////////////////////////////
//
//  BlenderBridgeCameraTest.cpp - ABI v25 contract test for:
//    1. RISE_BLENDER_CAMERA_FISHEYE (AddFisheyeCamera + clip_start)
//    2. Non-DOF perspective camera lens shift (shift_x / shift_y routed
//       via pinhole-aperture AddThinlensCamera)
//
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////

#include <cmath>
#include <cstring>
#include <iostream>
#include <string>

#include "../src/Blender/native/rise_blender_bridge.cpp"

#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/Interfaces/ICamera.h"
#include "../src/Library/Cameras/FisheyeCamera.h"
#include "../src/Library/Cameras/ThinLensCamera.h"
#include "../src/Library/Cameras/PinholeCamera.h"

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

rise_blender_camera MakeBaseCamera()
{
	rise_blender_camera c;
	std::memset( &c, 0, sizeof( c ) );
	c.projection_type = RISE_BLENDER_CAMERA_PERSPECTIVE;
	c.location[0] = 0.0f; c.location[1] = -5.0f; c.location[2] = 0.0f;
	c.forward[0] = 0.0f;  c.forward[1] = 1.0f;   c.forward[2] = 0.0f;
	c.up[0] = 0.0f;       c.up[1] = 0.0f;        c.up[2] = 1.0f;
	c.fov_y_radians = 0.78539816f;
	c.width = 200;
	c.height = 200;
	c.pixel_aspect = 1.0f;
	c.focal_length_mm = 50.0f;
	c.sensor_width_mm = 36.0f;
	c.sensor_height_mm = 24.0f;
	c.scene_unit_meters = 1.0f;
	return c;
}

} // namespace

int main()
{
	std::cout << "=== BlenderBridgeCameraTest (ABI v25) ===" << std::endl;

	Check( RISE_BLENDER_API_VERSION == 25, "RISE_BLENDER_API_VERSION is 25" );
	Check( rise_blender_api_version() == 25, "rise_blender_api_version() == 25" );

	// 1. Fisheye camera
	{
		JobHolder job;
		Check( job.Valid(), "Job created for fisheye test" );
		char err[256] = { 0 };
		rise_blender_camera cam = MakeBaseCamera();
		cam.projection_type = RISE_BLENDER_CAMERA_FISHEYE;
		cam.fov_y_radians = float( RISE::PI );
		cam.clip_start = 0.25f;

		Check( configure_camera( *job, cam, err, sizeof( err ) ),
			std::string( "configure_camera fisheye: " ) + err );
		const RISE::ICamera* icam = ( *job ).GetScene()->GetCamera();
		Check( icam != 0, "fisheye camera installed" );
		Check( dynamic_cast<const RISE::Implementation::FisheyeCamera*>( icam ) != 0,
			"installed camera is FisheyeCamera" );

		// Center pixel generates a valid ray; corner pixel outside unit circle returns false
		if( icam ) {
			RISE::RandomNumberGenerator rng( 1u );
			RISE::RuntimeContext rc( rng, RISE::RuntimeContext::PASS_NORMAL, false );
			RISE::Ray centerRay, cornerRay;
			const bool centerOk = icam->GenerateRay( rc, centerRay, RISE::Point2( 100.0, 100.0 ) );
			const bool cornerOk = icam->GenerateRay( rc, cornerRay, RISE::Point2( 0.0, 0.0 ) );
			Check( centerOk, "fisheye center pixel generates valid ray" );
			Check( !cornerOk, "fisheye corner outside unit disc returns false" );
		}
	}

	// 2. Non-DOF perspective without shift -> PinholeCamera
	{
		JobHolder job;
		char err[256] = { 0 };
		rise_blender_camera cam = MakeBaseCamera();
		Check( configure_camera( *job, cam, err, sizeof( err ) ), "configure_camera unshifted pinhole" );
		const RISE::ICamera* icam = ( *job ).GetScene()->GetCamera();
		Check( dynamic_cast<const RISE::Implementation::PinholeCamera*>( icam ) != 0,
			"unshifted non-DOF camera stays PinholeCamera" );
	}

	// 3. Non-DOF perspective WITH shift -> pinhole-aperture ThinLensCamera that shifts center ray
	{
		JobHolder jobUnshifted, jobShifted;
		char err[256] = { 0 };
		rise_blender_camera cam0 = MakeBaseCamera();
		rise_blender_camera cam1 = MakeBaseCamera();
		cam1.shift_x = 0.15f;
		cam1.shift_y = -0.10f;

		Check( configure_camera( *jobUnshifted, cam0, err, sizeof( err ) ), "configure unshifted" );
		Check( configure_camera( *jobShifted, cam1, err, sizeof( err ) ),
			std::string( "configure shifted non-DOF: " ) + err );

		const RISE::ICamera* ic0 = ( *jobUnshifted ).GetScene()->GetCamera();
		const RISE::ICamera* ic1 = ( *jobShifted ).GetScene()->GetCamera();
		Check( dynamic_cast<const RISE::Implementation::ThinLensCamera*>( ic1 ) != 0,
			"shifted non-DOF camera uses ThinLensCamera" );

		if( ic0 && ic1 ) {
			RISE::RandomNumberGenerator rng( 42u );
			RISE::RuntimeContext rc( rng, RISE::RuntimeContext::PASS_NORMAL, false );
			RISE::Ray r0, r1a, r1b;
			Check( ic0->GenerateRay( rc, r0, RISE::Point2( 100.0, 100.0 ) ), "unshifted center ray" );
			Check( ic1->GenerateRay( rc, r1a, RISE::Point2( 100.0, 100.0 ) ), "shifted center ray A" );
			Check( ic1->GenerateRay( rc, r1b, RISE::Point2( 100.0, 100.0 ) ), "shifted center ray B" );

			// Direction must differ significantly from unshifted center ray
			const double diffDir = RISE::Vector3Ops::Magnitude( r1a.Dir() - r0.Dir() );
			Check( diffDir > 0.05, "lens shift visibly offsets center ray direction" );

			// Pinhole-sized aperture: two different lens samples must agree to < 1e-5
			const double blurDiff = RISE::Vector3Ops::Magnitude( r1a.Dir() - r1b.Dir() );
			Check( blurDiff < 1.0e-5, "pinhole-shift aperture produces negligible DOF blur" );
		}
	}

	std::cout << "Checks: " << g_checks << ", Failures: " << g_failures << std::endl;
	return g_failures == 0 ? 0 : 1;
}
