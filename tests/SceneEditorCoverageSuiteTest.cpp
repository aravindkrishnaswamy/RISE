//////////////////////////////////////////////////////////////////////
//
//  SceneEditorCoverageSuiteTest.cpp
//  Consolidated SceneEditor media coverage, descriptor-driven editing, and variant tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <cmath>
#include "../src/Library/Job.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Interfaces/ICamera.h"
#include "../src/Library/Interfaces/IMedium.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/SceneEditor/MediaIntrospection.h"
#include "../src/Library/Materials/HomogeneousMedium.h"
#include "../src/Library/Interfaces/IObject.h"
#include "../src/Library/Interfaces/IObjectManager.h"
#include "../src/Library/Interfaces/IMaterial.h"
#include "../src/Library/Interfaces/IMaterialManager.h"
#include "../src/Library/Interfaces/ILight.h"
#include "../src/Library/Interfaces/ILightPriv.h"
#include "../src/Library/Interfaces/ILightManager.h"
#include <fstream>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif
#include "../src/Library/Interfaces/IObjectPriv.h"
#include "../src/Library/SceneEditor/LightIntrospection.h"
#include "../src/Library/SceneEditor/ObjectIntrospection.h"
#include "../src/Library/SceneEditor/RasterizerIntrospection.h"
#include "../src/Library/SceneEditor/ChunkDescriptorRegistry.h"
#include "../src/Library/Parsers/ChunkDescriptor.h"
#include "../src/Library/Utilities/FiniteMath.h"
#include "CstRenderEquivalence.h"          // Job + the material/emitter accessors

// ============================================================================
//  Sub-suite: SceneEditorMediaFullCoverageTest (from SceneEditorMediaFullCoverageTest.cpp)
// ============================================================================
namespace Suite_SceneEditorMediaFullCoverageTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorMediaFullCoverageTest.cpp - End-to-end coverage for
//    the interactive editor's media-editing surface.
//
//    Mirrors SceneEditorLightFullCoverageTest's matrix:
//      HomogeneousMedium × (absorption, scattering, emission) ×
//      (apply, undo, redo, invalid-vec3-rejection,
//       NaN/Inf-component-rejection, trailing-junk-rejection).
//
//    Also covers:
//      - The SceneEditController dispatch wiring (Category::Medium +
//        SetPropertyForCategory).
//      - HomogeneousMedium's cached `sigma_t` / `sigma_t_max` are
//        updated in lockstep with SetAbsorption / SetScattering — a
//        ratio-tracker stale cache would silently produce wrong
//        free-flight distances even though the per-channel values
//        round-trip.
//      - HeterogeneousMedium rejects the edit (its majorant grid is
//        baked at construction; MediaIntrospection::SetSlotValue
//        refuses).
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) passCount++;
	else { failCount++; std::cout << "  FAIL: " << testName << std::endl; }
}

static Job* MakeMinimalJob()
{
	Job* job = new Job();

	ICamera* pCam = nullptr;
	if( RISE_API_CreatePinholeCamera(
		&pCam,
		Point3( 0, 0, 5 ), Point3( 0, 0, 0 ), Vector3( 0, 1, 0 ),
		Scalar( 0.785398 ), 64, 64,
		Scalar( 1 ), Scalar( 0 ), Scalar( 0 ), Scalar( 0 ),
		Vector3( 0, 0, 0 ), Vector2( 0, 0 ) ) )
	{
		job->GetScene()->AddCamera( "default", pCam );
		pCam->release();
	}
	const char* shaderOps[] = { "DefaultDirectLighting" };
	job->AddStandardShader( "global", 1, shaderOps );
	return job;
}

//////////////////////////////////////////////////////////////////////
// Test 1: HomogeneousMedium absorption / scattering / emission
//         round-trip + undo + redo via SceneEditController.
//////////////////////////////////////////////////////////////////////

static void TestHomogeneousFullMatrix()
{
	std::cout << "Test: HomogeneousMedium full edit matrix" << std::endl;

	Job* pJob = MakeMinimalJob();
	double sa[3] = { 0.1, 0.2, 0.3 };
	double ss[3] = { 0.5, 0.5, 0.5 };
	pJob->AddHomogeneousMedium( "fog", sa, ss, "isotropic", 0.0 );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Medium, String( "fog" ) );

	const HomogeneousMedium* hom = dynamic_cast<const HomogeneousMedium*>(
		pJob->GetMedium( "fog" ) );
	Check( hom != nullptr, "fog registered as HomogeneousMedium" );

	// -- absorption round-trip + undo + redo --
	const RISEPel a0 = hom->GetAbsorption();
	Check( c.SetProperty( String( "absorption" ), String( "0.7 0.8 0.9" ) ),
	       "hom SetProperty(absorption)" );
	Check( std::abs( static_cast<double>( hom->GetAbsorption().r ) - 0.7 ) < 1e-9,
	       "hom absorption.r applied" );
	Check( std::abs( static_cast<double>( hom->GetAbsorption().g ) - 0.8 ) < 1e-9,
	       "hom absorption.g applied" );
	Check( std::abs( static_cast<double>( hom->GetAbsorption().b ) - 0.9 ) < 1e-9,
	       "hom absorption.b applied" );
	Check( c.Editor().Undo(), "hom absorption undo" );
	Check( std::abs( static_cast<double>( hom->GetAbsorption().r - a0.r ) ) < 1e-9,
	       "hom absorption.r restored" );
	Check( c.Editor().Redo(), "hom absorption redo" );
	Check( std::abs( static_cast<double>( hom->GetAbsorption().r ) - 0.7 ) < 1e-9,
	       "hom absorption.r reapplied after redo" );
	Check( c.Editor().Undo(), "hom absorption undo (cleanup)" );

	// -- scattering round-trip + undo + redo --
	const RISEPel s0 = hom->GetScattering();
	Check( c.SetProperty( String( "scattering" ), String( "0.4 0.3 0.2" ) ),
	       "hom SetProperty(scattering)" );
	Check( std::abs( static_cast<double>( hom->GetScattering().r ) - 0.4 ) < 1e-9,
	       "hom scattering.r applied" );
	Check( c.Editor().Undo(), "hom scattering undo" );
	Check( std::abs( static_cast<double>( hom->GetScattering().r - s0.r ) ) < 1e-9,
	       "hom scattering.r restored" );
	Check( c.Editor().Redo(), "hom scattering redo" );
	Check( std::abs( static_cast<double>( hom->GetScattering().r ) - 0.4 ) < 1e-9,
	       "hom scattering.r reapplied after redo" );
	Check( c.Editor().Undo(), "hom scattering undo (cleanup)" );

	// -- emission round-trip + undo + redo --
	const RISEPel e0 = hom->GetEmission();
	Check( c.SetProperty( String( "emission" ), String( "0.05 0.0 0.0" ) ),
	       "hom SetProperty(emission)" );
	Check( std::abs( static_cast<double>( hom->GetEmission().r ) - 0.05 ) < 1e-9,
	       "hom emission.r applied" );
	Check( c.Editor().Undo(), "hom emission undo" );
	Check( std::abs( static_cast<double>( hom->GetEmission().r - e0.r ) ) < 1e-9,
	       "hom emission.r restored" );
	Check( c.Editor().Redo(), "hom emission redo" );

	// -- emission is NOT panel-editable: the `homogeneous_medium`
	//    chunk has no `emission` parameter, so a panel edit could not
	//    be saved back to the .RISEscene file (the save engine would
	//    insert an `emission` line the descriptor-driven parser then
	//    rejects on reload).  absorption / scattering stay editable —
	//    the chunk authors both. --
	{
		const std::vector<CameraProperty> rows =
			MediaIntrospection::Inspect( String( "fog" ), *hom );
		bool sawEmission = false, sawAbsorption = false;
		for( const CameraProperty& r : rows ) {
			const std::string n( r.name.c_str() );
			if( n == "emission" ) {
				sawEmission = true;
				Check( !r.editable,
				       "hom emission row is read-only (not chunk-authorable)" );
			}
			if( n == "absorption" ) {
				sawAbsorption = true;
				Check( r.editable, "hom absorption row stays editable" );
			}
		}
		Check( sawEmission && sawAbsorption,
		       "hom introspection surfaces emission + absorption rows" );
	}

	// -- invalid vec3 rejected for each editable slot --
	Check( !c.SetProperty( String( "absorption" ), String( "garbage" ) ),
	       "hom invalid absorption rejected" );
	Check( !c.SetProperty( String( "scattering" ), String( "1 2" ) ),
	       "hom 2-token scattering rejected (need exactly 3 components)" );
	Check( !c.SetProperty( String( "emission" ), String( "1 2 3 4" ) ),
	       "hom 4-token emission rejected" );
	Check( !c.SetProperty( String( "absorption" ), String( "nan nan nan" ) ),
	       "hom NaN-component absorption rejected" );
	Check( !c.SetProperty( String( "scattering" ), String( "1 inf 1" ) ),
	       "hom Inf-component scattering rejected" );
	Check( !c.SetProperty( String( "emission" ), String( "" ) ),
	       "hom empty emission rejected" );

	// -- unknown slot rejected --
	Check( !c.SetProperty( String( "phase" ), String( "0 0 0" ) ),
	       "hom phase rejected (read-only / not vec3)" );
	Check( !c.SetProperty( String( "no_such_slot" ), String( "0 0 0" ) ),
	       "hom unknown slot rejected" );
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 2: HomogeneousMedium's cached `sigma_t` / `sigma_t_max` track
//         absorption + scattering edits.  A stale cache would
//         silently produce wrong free-flight distances.
//
// We verify the contract via GetCoefficients() (which reads
// `m_sigma_t`) — if SetAbsorption forgot to refresh `m_sigma_t`,
// the new `sigma_t` would still be the OLD (sigma_a + sigma_s).
//////////////////////////////////////////////////////////////////////

static void TestSigmaCacheLockstep()
{
	std::cout << "Test: sigma_t cache refresh after Set*" << std::endl;

	Job* pJob = MakeMinimalJob();
	double sa[3] = { 0.1, 0.1, 0.1 };
	double ss[3] = { 0.2, 0.2, 0.2 };
	pJob->AddHomogeneousMedium( "fog", sa, ss, "isotropic", 0.0 );

	const HomogeneousMedium* hom = dynamic_cast<const HomogeneousMedium*>(
		pJob->GetMedium( "fog" ) );
	Check( hom != nullptr, "fog registered" );

	// Initial: sigma_t = sigma_a + sigma_s = (0.3, 0.3, 0.3)
	{
		const MediumCoefficients co = hom->GetCoefficients( Point3( 0, 0, 0 ) );
		Check( std::abs( static_cast<double>( co.sigma_t.r ) - 0.3 ) < 1e-9,
		       "initial sigma_t.r = sigma_a + sigma_s = 0.3" );
	}

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Medium, String( "fog" ) );

	// After SetAbsorption(0.5, 0.5, 0.5): sigma_t = 0.5 + 0.2 = 0.7
	Check( c.SetProperty( String( "absorption" ), String( "0.5 0.5 0.5" ) ),
	       "SetProperty(absorption=0.5)" );
	{
		const MediumCoefficients co = hom->GetCoefficients( Point3( 0, 0, 0 ) );
		Check( std::abs( static_cast<double>( co.sigma_t.r ) - 0.7 ) < 1e-9,
		       "after SetAbsorption: sigma_t.r = 0.5 + 0.2 = 0.7 (cache refreshed)" );
	}

	// After SetScattering(0.4, 0.4, 0.4): sigma_t = 0.5 + 0.4 = 0.9
	Check( c.SetProperty( String( "scattering" ), String( "0.4 0.4 0.4" ) ),
	       "SetProperty(scattering=0.4)" );
	{
		const MediumCoefficients co = hom->GetCoefficients( Point3( 0, 0, 0 ) );
		Check( std::abs( static_cast<double>( co.sigma_t.r ) - 0.9 ) < 1e-9,
		       "after SetScattering: sigma_t.r = 0.5 + 0.4 = 0.9 (cache refreshed)" );
	}

	// Emission should NOT touch sigma_t — verify the no-op refresh.
	Check( c.SetProperty( String( "emission" ), String( "0.99 0.99 0.99" ) ),
	       "SetProperty(emission=0.99)" );
	{
		const MediumCoefficients co = hom->GetCoefficients( Point3( 0, 0, 0 ) );
		Check( std::abs( static_cast<double>( co.sigma_t.r ) - 0.9 ) < 1e-9,
		       "after SetEmission: sigma_t.r unchanged at 0.9 (emission doesn't feed sigma_t)" );
		Check( std::abs( static_cast<double>( co.emission.r ) - 0.99 ) < 1e-9,
		       "emission.r = 0.99" );
	}
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 3: Category::Medium discoverable via the controller's category
//         APIs (entity count + names).  This is what the GUI panel's
//         section list reads to populate the Medium row dropdown.
//////////////////////////////////////////////////////////////////////

static void TestCategoryEnumeration()
{
	std::cout << "Test: Category::Medium discoverable via controller APIs" << std::endl;

	Job* pJob = MakeMinimalJob();
	double s[3] = { 0.1, 0.1, 0.1 };
	pJob->AddHomogeneousMedium( "fog",  s, s, "isotropic", 0.0 );
	pJob->AddHomogeneousMedium( "haze", s, s, "isotropic", 0.0 );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	const SceneEditController::Category cat = SceneEditController::Category::Medium;

	const unsigned int n = c.CategoryEntityCount( cat );
	Check( n == 2, "two media registered" );

	// Names enumerated.  Order is unspecified (map iteration), so
	// we accept any permutation.
	const String n0 = c.CategoryEntityName( cat, 0 );
	const String n1 = c.CategoryEntityName( cat, 1 );
	const bool gotFog  = ( n0 == String( "fog" )  || n1 == String( "fog" ) );
	const bool gotHaze = ( n0 == String( "haze" ) || n1 == String( "haze" ) );
	Check( gotFog,  "Medium category enumerates 'fog'" );
	Check( gotHaze, "Medium category enumerates 'haze'" );

	// Out-of-range index returns empty.
	Check( c.CategoryEntityName( cat, 5 ).size() <= 1,
	       "out-of-range index returns empty" );
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 4: Undo/Redo of an `interior_medium` edit must resync the
//         per-category Media section selection.  Forward path pins
//         the new medium name; undo restores the object's prior
//         binding inside SceneEditor::Undo but doesn't touch the
//         controller's per-cat panel selection.  Without the resync,
//         the Media section would keep showing the post-edit binding's
//         NAME while the object actually has the pre-edit binding's
//         content — the section's editable rows would read from a
//         medium the object no longer references.
//
//         Regression for the [P2] gap caught in the 43ed7f3f review.
//////////////////////////////////////////////////////////////////////

static void TestInteriorMediumUndoResync()
{
	std::cout << "Test: Undo/Redo of interior_medium resyncs Media section" << std::endl;

	Job* pJob = MakeMinimalJob();

	// Two named media to swap between.
	double s[3] = { 0.1, 0.1, 0.1 };
	pJob->AddHomogeneousMedium( "fog",  s, s, "isotropic", 0.0 );
	pJob->AddHomogeneousMedium( "haze", s, s, "isotropic", 0.0 );

	// A sphere with no initial interior medium.
	pJob->AddSphereGeometry( "sphere_geom", 1.0 );
	double white[3] = { 1, 1, 1 };
	pJob->AddUniformColorPainter( "white", white, "sRGB" );
	pJob->AddLambertianMaterial( "lambert_white", "white" );
	const double zero3[3] = { 0, 0, 0 };
	const double one3[3]  = { 1, 1, 1 };
	RadianceMapConfig nilRMap;
	pJob->AddObject(
		"sphere", "sphere_geom",
		"lambert_white",
		nullptr, nullptr,
		nilRMap, zero3, zero3, one3, true, true );

	// Bind the initial interior medium to "fog" via the Job API.
	pJob->SetObjectInteriorMedium( "sphere", "fog" );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	const auto MEDIUM = SceneEditController::Category::Medium;

	// Use SetSelection (real UI path) so the Object→Medium auto-sync
	// fires.  ForTest_SetSelection deliberately bypasses auto-sync.
	c.SetSelection( SceneEditController::Category::Object, String( "sphere" ) );
	Check( c.GetSelectionNameForCategory( MEDIUM ) == String( "fog" ),
	       "Object pick auto-fills Media section with 'fog' (fresh controller)" );

	Check( c.SetProperty( String( "interior_medium" ), String( "haze" ) ),
	       "SetProperty(interior_medium=haze)" );
	Check( c.GetSelectionNameForCategory( MEDIUM ) == String( "haze" ),
	       "Media section pinned to 'haze' after forward edit" );

	// Controller-level Undo invokes ResyncObjectBoundSections_.
	c.Undo();
	Check( c.GetSelectionNameForCategory( MEDIUM ) == String( "fog" ),
	       "Media section resynced to 'fog' after Undo (regression for 43ed7f3f gap)" );

	// Redo flips back to "haze".
	c.Redo();
	Check( c.GetSelectionNameForCategory( MEDIUM ) == String( "haze" ),
	       "Media section resynced to 'haze' after Redo" );
	}
	pJob->release();
}

int Run()
{
	std::cout << "SceneEditorMediaFullCoverageTest" << std::endl;

	TestHomogeneousFullMatrix();
	TestSigmaCacheLockstep();
	TestCategoryEnumeration();
	TestInteriorMediumUndoResync();

	std::cout << "\n" << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SceneEditorMediaFullCoverageTest

// ============================================================================
//  Sub-suite: SceneEditorPhase3EditingTest (from SceneEditorPhase3EditingTest.cpp)
// ============================================================================
namespace Suite_SceneEditorPhase3EditingTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorPhase3EditingTest.cpp - Phase 3 editing surfaces.
//
//  Covers:
//   - Rasterizer parameter edit + re-instantiation (samples,
//     max_eye_depth, etc.) preserving non-edited params.
//   - Object orientation / stretch / material / shader / shadow-flag
//     edits routed through SceneEditor::Apply with undo/redo.
//   - Light SetLightProperty edits (energy / color / position) with
//     undo restoring the prior value.
//   - Per-light-type virtuals: LightType / emissionTarget /
//     emissionInnerAngle / emissionOuterAngle return correct values
//     for spot vs. point vs. directional vs. ambient.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) passCount++;
	else { failCount++; std::cout << "  FAIL: " << testName << std::endl; }
}

static Job* MakeJobAndSeed()
{
	Job* job = new Job();

	ICamera* pCam = nullptr;
	if( RISE_API_CreatePinholeCamera(
		&pCam,
		Point3( 0, 0, 5 ), Point3( 0, 0, 0 ), Vector3( 0, 1, 0 ),
		Scalar( 0.785398 ), 64, 64,
		Scalar( 1 ), Scalar( 0 ), Scalar( 0 ), Scalar( 0 ),
		Vector3( 0, 0, 0 ), Vector2( 0, 0 ) ) )
	{
		job->GetScene()->AddCamera( "default", pCam );
		pCam->release();
	}
	const char* shaderOps[] = { "DefaultDirectLighting" };
	job->AddStandardShader( "global", 1, shaderOps );

	// Seed a sphere object with a Lambertian material so we have an
	// actual material to swap.
	job->AddSphereGeometry( "sphere_geom", 1.0 );
	double white[3] = { 1, 1, 1 };
	job->AddUniformColorPainter( "white", white, "sRGB" );
	job->AddLambertianMaterial( "lambert_white", "white" );

	const double zero3[3] = { 0, 0, 0 };
	const double one3[3]  = { 1, 1, 1 };
	RadianceMapConfig nilRMap;
	job->AddObject(
		"sphere", "sphere_geom",
		"lambert_white",
		nullptr, nullptr,
		nilRMap, zero3, zero3, one3, true, true );

	return job;
}

//////////////////////////////////////////////////////////////////////
// Test 1: rasterizer parameter edit re-instantiates with new value
//////////////////////////////////////////////////////////////////////

static void TestRasterizerParamEdit()
{
	std::cout << "Test 1: rasterizer parameter edit" << std::endl;

	Job* pJob = MakeJobAndSeed();

	// Lazy-build a BDPT-pel rasterizer.
	const bool ok = pJob->SetActiveRasterizer( "bdpt_pel_rasterizer" );
	Check( ok, "Lazy-build BDPT-pel" );
	IRasterizer* before = pJob->GetRasterizer();
	Check( before != nullptr, "Active rasterizer is non-null" );

	// Verify the snapshot was recorded.  Defaults come from
	// `BDPTPelDefaults` in `Utilities/RasterizerDefaults.h` (single
	// source of truth).  Update these literals if the canonical
	// defaults change there — the consistency check in
	// `RasterizerDefaultsConsistencyTest.cpp` enforces that the
	// parser, descriptor hints, and Job lazy-build path all agree.
	const Job::RasterizerParams* params = pJob->GetRasterizerParams( "bdpt_pel_rasterizer" );
	Check( params != nullptr, "Snapshot exists" );
	Check( params && params->numPixelSamples == 32, "Default numPixelSamples = 32 (BDPTPelDefaults)" );
	Check( params && params->maxEyeDepth     == 8,  "Default maxEyeDepth = 8" );

	// Edit numPixelSamples → 4.  This re-instantiates the rasterizer.
	const bool okEdit = pJob->SetRasterizerParameter( "bdpt_pel_rasterizer", "samples", "4" );
	Check( okEdit, "SetRasterizerParameter(samples=4) returns true" );

	// Snapshot reflects new value.
	const Job::RasterizerParams* updated = pJob->GetRasterizerParams( "bdpt_pel_rasterizer" );
	Check( updated && updated->numPixelSamples == 4, "Snapshot numPixelSamples updated to 4" );
	Check( updated && updated->maxEyeDepth     == 8, "Other params (maxEyeDepth) preserved" );

	// Get-back as string round-trips.
	const std::string val = pJob->GetRasterizerParameter( "bdpt_pel_rasterizer", "samples" );
	Check( val == "4", "GetRasterizerParameter round-trips" );

	// Edit max_eye_depth → 12.
	const bool okDepth = pJob->SetRasterizerParameter( "bdpt_pel_rasterizer", "max_eye_depth", "12" );
	Check( okDepth, "SetRasterizerParameter(max_eye_depth=12)" );
	const Job::RasterizerParams* depthUpdated = pJob->GetRasterizerParams( "bdpt_pel_rasterizer" );
	Check( depthUpdated && depthUpdated->maxEyeDepth == 12, "maxEyeDepth = 12" );
	Check( depthUpdated && depthUpdated->numPixelSamples == 4, "numPixelSamples (4) preserved" );

	// Unknown param fails.
	Check( !pJob->SetRasterizerParameter( "bdpt_pel_rasterizer", "unknown_param", "9" ),
	       "Unknown param rejected" );

	// Unknown rasterizer fails.
	Check( !pJob->SetRasterizerParameter( "no_such_rasterizer", "samples", "1" ),
	       "Unknown rasterizer rejected" );

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 2: object orientation / stretch edit + undo
//////////////////////////////////////////////////////////////////////

static void TestObjectOrientationStretch()
{
	std::cout << "Test 2: object orientation / stretch edit + undo" << std::endl;

	Job* pJob = MakeJobAndSeed();
	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Object, String( "sphere" ) );

	// Stretch: per-axis (1.5, 2, 0.5).
	const bool okStretch = c.SetProperty( String( "stretch" ), String( "1.5 2 0.5" ) );
	Check( okStretch, "SetProperty(stretch)" );

	IObjectManager* objs = pJob->GetObjects();
	const IObject* obj = objs->GetItem( "sphere" );
	Check( obj != nullptr, "object still registered" );
	if( obj ) {
		const Matrix4 m = obj->GetFinalTransformMatrix();
		const double lx = std::sqrt( static_cast<double>( m._00*m._00 + m._01*m._01 + m._02*m._02 ) );
		Check( std::abs( lx - 1.5 ) < 1e-5, "x-stretch ≈ 1.5" );
	}

	// Undo the stretch.
	Check( c.Editor().Undo(), "Undo stretch returns true" );
	if( obj ) {
		const Matrix4 m = obj->GetFinalTransformMatrix();
		const double lx = std::sqrt( static_cast<double>( m._00*m._00 + m._01*m._01 + m._02*m._02 ) );
		Check( std::abs( lx - 1.0 ) < 1e-5, "x-stretch restored to 1 after undo" );
	}

	// Redo.
	Check( c.Editor().Redo(), "Redo stretch returns true" );
	if( obj ) {
		const Matrix4 m = obj->GetFinalTransformMatrix();
		const double lx = std::sqrt( static_cast<double>( m._00*m._00 + m._01*m._01 + m._02*m._02 ) );
		Check( std::abs( lx - 1.5 ) < 1e-5, "x-stretch back to 1.5 after redo" );
	}
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 3: object material / shader edit + undo
//////////////////////////////////////////////////////////////////////

static void TestObjectMaterialShaderEdit()
{
	std::cout << "Test 3: object material / shader edit + undo" << std::endl;

	Job* pJob = MakeJobAndSeed();

	// Add a second material for switching.
	double red[3] = { 1, 0, 0 };
	pJob->AddUniformColorPainter( "red", red, "sRGB" );
	pJob->AddLambertianMaterial( "lambert_red", "red" );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Object, String( "sphere" ) );

	IObjectManager* objs = pJob->GetObjects();
	const IObject* obj = objs->GetItem( "sphere" );
	Check( obj != nullptr, "sphere registered" );
	const IMaterial* before = obj ? obj->GetMaterial() : nullptr;
	Check( before != nullptr, "sphere has a material before edit" );

	// Switch material to lambert_red.
	const bool okMat = c.SetProperty( String( "material" ), String( "lambert_red" ) );
	Check( okMat, "SetProperty(material)" );

	const IMaterial* after = obj ? obj->GetMaterial() : nullptr;
	IMaterialManager* mats = pJob->GetMaterials();
	Check( after == mats->GetItem( "lambert_red" ),
	       "object's material now points at lambert_red" );

	// Undo: material reverts to lambert_white.
	Check( c.Editor().Undo(), "Undo material edit" );
	const IMaterial* afterUndo = obj ? obj->GetMaterial() : nullptr;
	Check( afterUndo == mats->GetItem( "lambert_white" ),
	       "material restored to lambert_white" );
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 4: object shadow flags + undo
//////////////////////////////////////////////////////////////////////

static void TestObjectShadowFlags()
{
	std::cout << "Test 4: object shadow-flags edit + undo" << std::endl;

	Job* pJob = MakeJobAndSeed();
	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Object, String( "sphere" ) );

	IObjectManager* objs = pJob->GetObjects();
	const IObject* obj = objs->GetItem( "sphere" );
	Check( obj && obj->DoesCastShadows(),    "sphere casts shadows by default" );
	Check( obj && obj->DoesReceiveShadows(), "sphere receives shadows by default" );

	// Disable shadow casting.
	Check( c.SetProperty( String( "casts_shadows" ), String( "false" ) ),
	       "SetProperty(casts_shadows=false)" );
	Check( !obj->DoesCastShadows(),    "casts now false" );
	Check( obj->DoesReceiveShadows(),  "receives still true (unaffected)" );

	// Undo restores.
	Check( c.Editor().Undo(), "Undo shadow edit" );
	Check( obj->DoesCastShadows(), "casts restored to true" );
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 5: light edit with undo/redo via SetLightProperty
//////////////////////////////////////////////////////////////////////

static void TestLightEditUndoRedo()
{
	std::cout << "Test 5: light SetLightProperty + undo/redo" << std::endl;

	Job* pJob = MakeJobAndSeed();
	double pos[3] = { 0, 0, 0 };
	double col[3] = { 1, 1, 1 };
	pJob->AddPointOmniLight( "key", 1.0, col, "Rec709RGB_Linear", pos, true );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Light, String( "key" ) );

	ILightManager* lights = pJob->GetLights();
	const ILightPriv* light = lights->GetItem( "key" );
	Check( light != nullptr, "light registered" );

	const Scalar before = light->emissionEnergy();
	Check( std::abs( static_cast<double>( before ) - 1.0 ) < 1e-9, "energy starts at 1" );

	// Edit energy → 5.5.
	Check( c.SetProperty( String( "energy" ), String( "5.5" ) ),
	       "SetProperty(energy=5.5)" );
	Check( std::abs( static_cast<double>( light->emissionEnergy() ) - 5.5 ) < 1e-6,
	       "energy = 5.5 after forward" );

	// Undo: energy returns to 1.
	Check( c.Editor().Undo(), "Undo light edit" );
	Check( std::abs( static_cast<double>( light->emissionEnergy() ) - 1.0 ) < 1e-6,
	       "energy restored to 1 after undo" );

	// Redo: energy goes back to 5.5.
	Check( c.Editor().Redo(), "Redo light edit" );
	Check( std::abs( static_cast<double>( light->emissionEnergy() ) - 5.5 ) < 1e-6,
	       "energy = 5.5 after redo" );

	// Edit color, undo, verify roundtrip.  Capture the *initial* color
	// (which is the ROMM-RGB conversion of sRGB white — not necessarily
	// 1,1,1 in ROMM space) so the undo-roundtrip assertion compares
	// against the actual stored value rather than the user-typed value.
	const RISEPel colorBefore = light->emissionColor();
	Check( c.SetProperty( String( "color" ), String( "0.2 0.5 0.8" ) ),
	       "SetProperty(color)" );
	Check( std::abs( static_cast<double>( light->emissionColor().r ) - 0.2 ) < 1e-6,
	       "color.r = 0.2 after edit (KeyframeFromParameters takes ROMM doubles directly)" );
	Check( c.Editor().Undo(), "Undo color edit" );
	const RISEPel colorAfter = light->emissionColor();
	Check( std::abs( static_cast<double>( colorAfter.r - colorBefore.r ) ) < 1e-4,
	       "color.r restored after undo" );
	Check( std::abs( static_cast<double>( colorAfter.g - colorBefore.g ) ) < 1e-4,
	       "color.g restored after undo" );
	Check( std::abs( static_cast<double>( colorAfter.b - colorBefore.b ) ) < 1e-4,
	       "color.b restored after undo" );
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 6: per-light-type virtuals
//////////////////////////////////////////////////////////////////////

static void TestPerLightTypeVirtuals()
{
	std::cout << "Test 6: per-light-type LightType + accessors" << std::endl;

	Job* pJob = MakeJobAndSeed();
	double pos[3]    = { 1, 2, 3 };
	double tgt[3]    = { 4, 5, 6 };
	double col[3]    = { 1, 1, 1 };
	double dir[3]    = { 0, -1, 0 };

	const double DEG = static_cast<double>( PI ) / 180.0;
	pJob->AddPointOmniLight(  "omni",  1.0, col, "Rec709RGB_Linear", pos, true );
	pJob->AddPointSpotLight(  "spot",  1.0, col, "Rec709RGB_Linear", tgt, 30.0 * DEG, 60.0 * DEG, pos, true );
	pJob->AddDirectionalLight("dir",   1.0, col, "Rec709RGB_Linear", dir );
	pJob->AddAmbientLight(    "amb",   1.0, col, "Rec709RGB_Linear" );

	ILightManager* lights = pJob->GetLights();

	const ILight* omni  = lights->GetItem( "omni" );
	const ILight* spot  = lights->GetItem( "spot" );
	const ILight* dirL  = lights->GetItem( "dir" );
	const ILight* amb   = lights->GetItem( "amb" );

	Check( omni && omni->lightType() == ILight::LightType::Point,       "omni → Point" );
	Check( spot && spot->lightType() == ILight::LightType::Spot,        "spot → Spot" );
	Check( dirL && dirL->lightType() == ILight::LightType::Directional, "dir → Directional" );
	Check( amb  && amb->lightType()  == ILight::LightType::Ambient,     "amb → Ambient" );

	// Spot extras: target, inner / outer angle.  AddPointSpotLight
	// takes inner/outer in degrees and converts to radians internally;
	// ILight::emissionInnerAngle returns the FULL cone angle in radians
	// (which the SpotLight stored).  Check via degree round-trip:
	if( spot ) {
		const Point3 t = spot->emissionTarget();
		Check( std::abs( static_cast<double>( t.x ) - 4.0 ) < 1e-9, "spot.target.x = 4" );

		const double innerDeg = static_cast<double>( spot->emissionInnerAngle() ) * 180.0 / static_cast<double>( PI );
		Check( std::abs( innerDeg - 30.0 ) < 1e-3, "spot inner = 30°" );

		const double outerDeg = static_cast<double>( spot->emissionOuterAngle() ) * 180.0 / static_cast<double>( PI );
		Check( std::abs( outerDeg - 60.0 ) < 1e-3, "spot outer = 60°" );
	}

	// Defaults for non-spot types.
	Check( omni && omni->emissionTarget().x == 0,      "non-spot target → origin" );

	pJob->release();
}

// Test 7: spot-light per-type properties (target/inner/outer)
// round-trip through SetLightProperty with undo restoring the
// captured prev value.  Regression for the bug where
// `ReadLightProperty` only handled position/energy/color/target
// and missed inner_angle/outer_angle/direction — undo would
// silently drop the edit from history.
static void TestSpotLightFullEditUndo()
{
	std::cout << "Test 7: spot-light inner/outer/target edit undo" << std::endl;

	Job* pJob = MakeJobAndSeed();
	const double DEG = static_cast<double>( PI ) / 180.0;
	double pos[3] = { 1, 2, 3 };
	double tgt[3] = { 4, 5, 6 };
	double col[3] = { 1, 1, 1 };
	pJob->AddPointSpotLight( "spot", 1.0, col, "Rec709RGB_Linear", tgt, 30.0 * DEG, 60.0 * DEG, pos, true );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Light, String( "spot" ) );

	ILightManager* lights = pJob->GetLights();
	const ILight* light = lights->GetItem( "spot" );

	// Edit inner_angle to 45°.
	const double initialInner = static_cast<double>( light->emissionInnerAngle() ) * 180.0 / static_cast<double>( PI );
	Check( c.SetProperty( String( "inner_angle" ), String( "45" ) ),
	       "SetProperty(inner_angle=45)" );
	const double afterEdit = static_cast<double>( light->emissionInnerAngle() ) * 180.0 / static_cast<double>( PI );
	Check( std::abs( afterEdit - 45.0 ) < 1e-3, "inner_angle = 45° after edit" );

	// Undo restores 30°.  This used to silently fail because
	// ReadLightProperty didn't cover "inner_angle"; the edit was
	// captured with empty prev, the keyframe parse on undo
	// returned null, undo returned false and dropped the entry.
	Check( c.Editor().Undo(), "Undo inner_angle returns true (regression: was false)" );
	const double afterUndo = static_cast<double>( light->emissionInnerAngle() ) * 180.0 / static_cast<double>( PI );
	Check( std::abs( afterUndo - initialInner ) < 1e-3,
	       "inner_angle restored to initial after undo" );

	// Same regression for outer_angle.
	Check( c.SetProperty( String( "outer_angle" ), String( "75" ) ), "SetProperty(outer_angle=75)" );
	Check( c.Editor().Undo(), "Undo outer_angle" );
	const double outerAfter = static_cast<double>( light->emissionOuterAngle() ) * 180.0 / static_cast<double>( PI );
	Check( std::abs( outerAfter - 60.0 ) < 1e-3, "outer_angle restored to 60°" );

	// Same for target.
	Check( c.SetProperty( String( "target" ), String( "10 20 30" ) ), "SetProperty(target)" );
	Check( c.Editor().Undo(), "Undo target" );
	const Point3 tgtAfter = light->emissionTarget();
	Check( std::abs( static_cast<double>( tgtAfter.x ) - 4.0 ) < 1e-3, "target.x restored to 4" );
	Check( std::abs( static_cast<double>( tgtAfter.y ) - 5.0 ) < 1e-3, "target.y restored to 5" );
	Check( std::abs( static_cast<double>( tgtAfter.z ) - 6.0 ) < 1e-3, "target.z restored to 6" );
	}
	pJob->release();
}

// Test 7b: ambient-light power/color edit actually mutates the light.
// Regression for the bug where AmbientLight::KeyframeFromParameters
// allocated IDs 1000/1001 while SetIntermediateValue's switch handled
// 100/101 — every ambient edit silently no-op'd while reporting
// success and entering undo history as a phantom edit.
static void TestAmbientLightEditApplies()
{
	std::cout << "Test 7b: ambient light power/color edit applies (ID-mismatch regression)" << std::endl;

	Job* pJob = MakeJobAndSeed();
	double col[3] = { 1, 1, 1 };
	pJob->AddAmbientLight( "amb", 1.0, col, "Rec709RGB_Linear" );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Light, String( "amb" ) );

	ILightManager* lights = pJob->GetLights();
	const ILight* light = lights->GetItem( "amb" );

	const Scalar initialEnergy = light->emissionEnergy();

	Check( c.SetProperty( String( "energy" ), String( "4.25" ) ),
	       "SetProperty(energy=4.25) returns true" );
	const double afterEdit = static_cast<double>( light->emissionEnergy() );
	Check( std::abs( afterEdit - 4.25 ) < 1e-6,
	       "ambient energy actually updated to 4.25 (would no-op pre-fix)" );

	Check( c.Editor().Undo(), "Undo ambient energy edit" );
	const double afterUndo = static_cast<double>( light->emissionEnergy() );
	Check( std::abs( afterUndo - static_cast<double>( initialEnergy ) ) < 1e-6,
	       "ambient energy restored on undo" );
	}
	pJob->release();
}

// Test 7c: invalid material/shader edit returns false and DOES NOT
// pollute the undo history.  Regression for the bug where
// ApplyObjectOpForward silently skipped the assign on an unknown
// material name, but Apply still pushed the edit + returned true.
static void TestInvalidMaterialShaderRejected()
{
	std::cout << "Test 7c: invalid material/shader name is rejected" << std::endl;

	Job* pJob = MakeJobAndSeed();
	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Object, String( "sphere" ) );

	const unsigned int undoBefore = c.Editor().History().UndoDepth();

	// Unknown material name — must be rejected.
	Check( !c.SetProperty( String( "material" ), String( "no_such_material" ) ),
	       "Unknown material name rejected" );
	Check( c.Editor().History().UndoDepth() == undoBefore,
	       "Undo history NOT polluted by rejected material edit" );

	// Unknown shader name — must be rejected.
	Check( !c.SetProperty( String( "shader" ), String( "no_such_shader" ) ),
	       "Unknown shader name rejected" );
	Check( c.Editor().History().UndoDepth() == undoBefore,
	       "Undo history NOT polluted by rejected shader edit" );
	}
	pJob->release();
}

// Test 8: directional light "direction" round-trip
static void TestDirectionalLightUndo()
{
	std::cout << "Test 8: directional light direction edit undo" << std::endl;

	Job* pJob = MakeJobAndSeed();
	double col[3] = { 1, 1, 1 };
	double dir[3] = { 0, -1, 0 };
	pJob->AddDirectionalLight( "sun", 1.0, col, "Rec709RGB_Linear", dir );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Light, String( "sun" ) );

	ILightManager* lights = pJob->GetLights();
	const ILight* light = lights->GetItem( "sun" );

	const Vector3 dirBefore = light->emissionDirection();
	Check( c.SetProperty( String( "direction" ), String( "1 0 0" ) ),
	       "SetProperty(direction=1 0 0)" );
	Check( c.Editor().Undo(), "Undo direction (regression: undo was silently a no-op)" );
	const Vector3 dirAfter = light->emissionDirection();
	Check( std::abs( static_cast<double>( dirAfter.x - dirBefore.x ) ) < 1e-3, "direction.x restored" );
	Check( std::abs( static_cast<double>( dirAfter.y - dirBefore.y ) ) < 1e-3, "direction.y restored" );
	Check( std::abs( static_cast<double>( dirAfter.z - dirBefore.z ) ) < 1e-3, "direction.z restored" );
	}
	pJob->release();
}

int Run()
{
	std::cout << "SceneEditorPhase3EditingTest" << std::endl;
	std::cout << "============================" << std::endl;

	TestRasterizerParamEdit();
	TestObjectOrientationStretch();
	TestObjectMaterialShaderEdit();
	TestObjectShadowFlags();
	TestLightEditUndoRedo();
	TestPerLightTypeVirtuals();
	TestSpotLightFullEditUndo();
	TestAmbientLightEditApplies();
	TestInvalidMaterialShaderRejected();
	TestDirectionalLightUndo();

	std::cout << std::endl;
	std::cout << "Results: " << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount > 0 ? 1 : 0;
}

} // namespace Suite_SceneEditorPhase3EditingTest

// ============================================================================
//  Sub-suite: SceneEditorPhase4DescriptorDrivenTest (from SceneEditorPhase4DescriptorDrivenTest.cpp)
// ============================================================================
namespace Suite_SceneEditorPhase4DescriptorDrivenTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorPhase4DescriptorDrivenTest.cpp - Phase 4 tests for
//    descriptor-driven introspection across all four entity
//    categories.
//
//  Phase 4 made every introspection class source its row list from
//  the chunk descriptor that the parser uses to LOAD the entity:
//   - CameraIntrospection (already descriptor-driven since Phase 1)
//   - LightIntrospection  (Phase 4 refactor): omni_light / spot_light
//                          / directional_light / ambient_light
//   - RasterizerIntrospection (Phase 4 refactor): pulls from each
//                          rasterizer chunk's descriptor
//   - ObjectIntrospection (Phase 4 refactor): standard_object
//
//  Tests verify:
//   - Each introspection emits rows matching descriptor parameters
//     (modulo per-type filters: name skipped, etc.).
//   - Editable-vs-read-only flags follow the runtime-writability of
//     each descriptor parameter.
//   - Descriptor descriptions / unit labels propagate to panel rows.
//   - The chunk-name → keyframe-name translation in SetLightProperty
//     handles the `power` ↔ `energy` and `inner` ↔ `inner_angle`
//     name divergences correctly.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static Scalar QuietNaNForTest()
{
	const std::uint64_t bits = 0x7FF8000000000000ULL;
	Scalar value = 0;
	std::memcpy( &value, &bits, sizeof( value ) );
	return value;
}

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static bool FiniteForMatrixCompare( const double value )
{
	return RISE::IsFiniteDouble( value );
}

static void Check( bool cond, const char* name )
{
	if( cond ) passCount++;
	else { failCount++; std::cout << "  FAIL: " << name << std::endl; }
}

static bool MatrixClose( const Matrix4& a, const Matrix4& b, double epsilon = 1e-6 )
{
	const Scalar* av = &a._00;
	const Scalar* bv = &b._00;
	for( int i = 0; i < 16; ++i ) {
		const double actual = static_cast<double>( av[i] );
		const double expected = static_cast<double>( bv[i] );
		const double difference = actual - expected;
		if( !FiniteForMatrixCompare( actual ) || !FiniteForMatrixCompare( expected )
		 || !FiniteForMatrixCompare( difference ) || std::fabs( difference ) > epsilon ) return false;
	}
	return true;
}

static double LinearDeterminant( const Matrix4& m )
{
	return static_cast<double>(
		m._00 * ( m._11 * m._22 - m._21 * m._12 )
	  - m._10 * ( m._01 * m._22 - m._21 * m._02 )
	  + m._20 * ( m._01 * m._12 - m._11 * m._02 ) );
}

static Matrix4 NormalizeLinearColumns( const Matrix4& input )
{
	Matrix4 result = input;
	Scalar* columns[3] = { &result._00, &result._10, &result._20 };
	for( int column = 0; column < 3; ++column ) {
		const double length = std::sqrt( static_cast<double>(
			columns[column][0] * columns[column][0]
		  + columns[column][1] * columns[column][1]
		  + columns[column][2] * columns[column][2] ) );
		if( length > 0 ) {
			columns[column][0] /= length;
			columns[column][1] /= length;
			columns[column][2] /= length;
		}
	}
	return result;
}

static Job* MakeJobAndSeed()
{
	Job* job = new Job();
	ICamera* pCam = nullptr;
	if( RISE_API_CreatePinholeCamera(
		&pCam, Point3( 0, 0, 5 ), Point3( 0, 0, 0 ), Vector3( 0, 1, 0 ),
		Scalar( 0.785398 ), 64, 64,
		Scalar( 1 ), Scalar( 0 ), Scalar( 0 ), Scalar( 0 ),
		Vector3( 0, 0, 0 ), Vector2( 0, 0 ) ) )
	{
		job->GetScene()->AddCamera( "default", pCam );
		pCam->release();
	}
	const char* shaderOps[] = { "DefaultDirectLighting" };
	job->AddStandardShader( "global", 1, shaderOps );

	job->AddSphereGeometry( "sphere_geom", 1.0 );
	double white[3] = { 1, 1, 1 };
	job->AddUniformColorPainter( "white", white, "sRGB" );
	job->AddLambertianMaterial( "lambert_white", "white" );
	const double zero3[3] = { 0, 0, 0 };
	const double one3[3]  = { 1, 1, 1 };
	RadianceMapConfig nilRMap;
	job->AddObject(
		"sphere", "sphere_geom",
		"lambert_white", nullptr, nullptr,
		nilRMap, zero3, zero3, one3, true, true );

	return job;
}

static Job* LoadOverrideObjectFixture( const std::string& overrides, const char* tag )
{
	char path[512];
	std::snprintf( path, sizeof( path ),
		"scene_editor_phase4_override_%s_%d.RISEscene", tag, static_cast<int>( ::getpid() ) );
	std::ofstream scene( path );
	if( !scene.is_open() ) return 0;
	scene <<
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname white\ncolor 1 1 1\n}\n"
		"lambertian_material\n{\nname matte\nreflectance white\n}\n"
		"sphere_geometry\n{\nname sphere_geom\nradius 1\n}\n"
		"standard_object\n{\nname matrix_first\ngeometry sphere_geom\nmaterial matte\n}\n"
		"standard_object\n{\nname matrix_once\ngeometry sphere_geom\nmaterial matte\n}\n"
		"standard_object\n{\nname matrix_twice\ngeometry sphere_geom\nmaterial matte\n}\n"
		"standard_object\n{\nname quaternion_object\ngeometry sphere_geom\nmaterial matte\n}\n"
		<< overrides;
	scene.close();

	Job* job = new Job();
	const bool loaded = job->LoadAsciiSceneViaCst( path );
	std::remove( path );
	if( !loaded ) {
		job->release();
		return 0;
	}
	return job;
}

static double LinearColumnLength( const Matrix4& matrix, const int column )
{
	const Scalar* values = &matrix._00 + column * 4;
	return std::sqrt( static_cast<double>(
		values[0] * values[0] + values[1] * values[1] + values[2] * values[2] ) );
}

// Build the set of parameter names a descriptor declares (skipping
// "name" because it's surfaced as the panel header, not a row).
static std::set<std::string> DescriptorParamNames( const ChunkDescriptor* desc )
{
	std::set<std::string> out;
	if( !desc ) return out;
	for( const ParameterDescriptor& p : desc->parameters ) {
		if( p.name == "name" ) continue;
		out.insert( p.name );
	}
	return out;
}

//////////////////////////////////////////////////////////////////////
// Test 1: Light introspection sources rows from the chunk descriptor
//////////////////////////////////////////////////////////////////////

static void TestLightDescriptorDriven()
{
	std::cout << "Test 1: light introspection is descriptor-driven" << std::endl;

	Job* pJob = MakeJobAndSeed();
	double pos[3] = { 1, 2, 3 };
	double col[3] = { 1, 1, 1 };
	pJob->AddPointOmniLight( "omni", 1.0, col, "Rec709RGB_Linear", pos, true );

	ILightManager* lights = pJob->GetLights();
	const ILight* light = lights->GetItem( "omni" );

	std::vector<CameraProperty> rows = LightIntrospection::Inspect( String( "omni" ), *light );

	// Must include every descriptor param (skipping name) of the light's
	// FORM.  omni_light has two mutually exclusive forms: an RGB source
	// (`color` + `colorspace`) and a physical source (`spectral_samples` +
	// `spectral_outside`, which Finalize refuses together with `color`).
	// The panel shows the rows of the form the light was built with, so an
	// RGB light surfaces every descriptor row except the two physical ones.
	const ChunkDescriptor* desc = DescriptorForKeyword( String( "omni_light" ) );
	const std::set<std::string> expected = DescriptorParamNames( desc );
	const std::set<std::string> physicalOnly = { "spectral_samples", "spectral_outside" };
	const std::set<std::string> rgbOnly      = { "color", "colorspace" };
	for( const std::string& name : physicalOnly )
		Check( expected.count( name ) == 1, ( "omni_light descriptor declares '" + name + "'" ).c_str() );

	std::set<std::string> seen;
	for( const CameraProperty& r : rows ) {
		seen.insert( r.name.c_str() );
	}
	for( const std::string& name : expected ) {
		if( physicalOnly.count( name ) ) {
			Check( seen.count( name ) == 0,
			       ( "RGB omni_light hides the physical-only row '" + name + "'" ).c_str() );
			continue;
		}
		Check( seen.count( name ) == 1,
		       ( "omni_light row '" + name + "' surfaced" ).c_str() );
	}

	// The physical form: every descriptor row except the RGB-only pair, and
	// the spectrum read back from the light itself.
	{
		const double nm[3]     = { 450.0, 550.0, 650.0 };
		const double values[3] = { 0.5, 1.0, 0.25 };
		Check( pJob->AddPhysicalPointOmniLight( "omni_phys", 3, nm, values, "zero", 2.0, pos, true ),
		       "physical omni_light is created" );
		const ILight* phys = lights->GetItem( "omni_phys" );
		Check( phys != 0, "physical omni_light is registered" );
		if( phys ) {
			std::map<std::string, std::string> physRows;
			for( const CameraProperty& r : LightIntrospection::Inspect( String( "omni_phys" ), *phys ) )
				physRows[ r.name.c_str() ] = r.value.c_str();
			for( const std::string& name : expected ) {
				if( rgbOnly.count( name ) ) {
					Check( physRows.count( name ) == 0,
					       ( "physical omni_light hides the RGB-only row '" + name + "'" ).c_str() );
					continue;
				}
				Check( physRows.count( name ) == 1,
				       ( "physical omni_light row '" + name + "' surfaced" ).c_str() );
			}
			Check( physRows["spectral_outside"] == "zero", "physical omni_light reports spectral_outside zero" );
			Check( physRows["spectral_samples"].find( "550 1" ) != std::string::npos,
			       "physical omni_light reports its spectral_samples from the light" );
		}
	}

	// Power/color rows pick up descriptor description text.  Just
	// verify they're non-empty (we override `power`'s description so
	// equality with descriptor would fail; checking non-empty is the
	// invariant that matters).
	for( const CameraProperty& r : rows ) {
		if( r.name == String( "color" ) ) {
			Check( r.description.size() > 1, "color row has description" );
			Check( r.kind == ValueKind::DoubleVec3, "color row kind is DoubleVec3" );
		}
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 2: Spot light surfaces every spot-only param
//////////////////////////////////////////////////////////////////////

static void TestSpotLightDescriptorDriven()
{
	std::cout << "Test 2: spot light surfaces inner/outer/target from descriptor" << std::endl;

	Job* pJob = MakeJobAndSeed();
	const double DEG = static_cast<double>( PI ) / 180.0;
	double pos[3] = { 1, 2, 3 };
	double tgt[3] = { 4, 5, 6 };
	double col[3] = { 1, 1, 1 };
	pJob->AddPointSpotLight( "spot", 1.0, col, "Rec709RGB_Linear", tgt, 30.0 * DEG, 60.0 * DEG, pos, true );

	ILightManager* lights = pJob->GetLights();
	const ILight* light = lights->GetItem( "spot" );
	std::vector<CameraProperty> rows = LightIntrospection::Inspect( String( "spot" ), *light );

	std::set<std::string> seen;
	for( const CameraProperty& r : rows ) seen.insert( r.name.c_str() );

	Check( seen.count( "inner" )  == 1, "spot row 'inner' surfaced (chunk name)" );
	Check( seen.count( "outer" )  == 1, "spot row 'outer' surfaced (chunk name)" );
	Check( seen.count( "target" ) == 1, "spot row 'target' surfaced" );
	Check( seen.count( "power" )  == 1, "spot row 'power' surfaced (chunk name; not 'energy')" );

	// Inner / outer rows should have degree unit hint.
	for( const CameraProperty& r : rows ) {
		if( r.name == String( "inner" ) || r.name == String( "outer" ) ) {
			Check( r.unitLabel == String( "°" ),
			       ( "spot " + std::string( r.name.c_str() ) + " has degree unit hint" ).c_str() );
		}
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 3: SetProperty accepts both chunk and keyframe vocabularies
//////////////////////////////////////////////////////////////////////

static void TestLightSetPropertyAcceptsBothVocabularies()
{
	std::cout << "Test 3: light SetProperty accepts chunk + keyframe vocab" << std::endl;

	Job* pJob = MakeJobAndSeed();
	double pos[3] = { 0, 0, 0 };
	double col[3] = { 1, 1, 1 };
	pJob->AddPointOmniLight( "key", 1.0, col, "Rec709RGB_Linear", pos, true );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Light, String( "key" ) );

	ILightManager* lights = pJob->GetLights();
	const ILight* light = lights->GetItem( "key" );

	// "power" is the chunk-name; the controller should translate to
	// "energy" for KeyframeFromParameters internally.
	Check( c.SetProperty( String( "power" ), String( "3.5" ) ),
	       "SetProperty(power) accepted (chunk vocab)" );
	Check( std::abs( static_cast<double>( light->emissionEnergy() ) - 3.5 ) < 1e-6,
	       "energy = 3.5 after chunk-vocab edit" );

	// "energy" is the keyframe-name; should also work for backward compat.
	Check( c.SetProperty( String( "energy" ), String( "7.0" ) ),
	       "SetProperty(energy) accepted (keyframe vocab)" );
	Check( std::abs( static_cast<double>( light->emissionEnergy() ) - 7.0 ) < 1e-6,
	       "energy = 7.0 after keyframe-vocab edit" );

	// Undo replays through the chunk-name path.
	Check( c.Editor().Undo(), "Undo last edit" );
	Check( std::abs( static_cast<double>( light->emissionEnergy() ) - 3.5 ) < 1e-6,
	       "energy restored to 3.5 after undo" );
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 4: Rasterizer introspection lists every descriptor param
//////////////////////////////////////////////////////////////////////

static void TestRasterizerDescriptorDriven()
{
	std::cout << "Test 4: rasterizer introspection surfaces descriptor params" << std::endl;

	Job* pJob = MakeJobAndSeed();
	pJob->SetActiveRasterizer( "bdpt_pel_rasterizer" );

	std::vector<CameraProperty> rows = RasterizerIntrospection::Inspect(
		*pJob, String( "bdpt_pel_rasterizer" ) );

	const ChunkDescriptor* desc = DescriptorForKeyword( String( "bdpt_pel_rasterizer" ) );
	std::set<std::string> expected = DescriptorParamNames( desc );
	// `defaultshader` is filtered (surfaced as a separate read-only
	// footer "Default Shader" below the descriptor loop — Reference
	// params need a presets dropdown + rebuild plumbing).  Skip it
	// from the descriptor-coverage assertion.
	expected.erase( "defaultshader" );

	std::set<std::string> seen;
	for( const CameraProperty& r : rows ) seen.insert( r.name.c_str() );

	// Every other BDPT-pel descriptor param (except `name`) is in the panel.
	for( const std::string& n : expected ) {
		Check( seen.count( n ) == 1,
		       ( "bdpt_pel row '" + n + "' surfaced" ).c_str() );
	}

	// Default-shader footer is present.
	Check( seen.count( "Default Shader" ) == 1,
	       "rasterizer 'Default Shader' read-only footer present" );

	// Editable params we have a reader for (samples, max_eye_depth,
	// max_light_depth, show_luminaires, oidn_denoise) are editable.
	for( const CameraProperty& r : rows ) {
		const std::string n( r.name.c_str() );
		if( n == "samples" || n == "max_eye_depth" || n == "max_light_depth"
		 || n == "show_luminaires" || n == "oidn_denoise" )
		{
			Check( r.editable, ( "bdpt row '" + n + "' is editable" ).c_str() );
		}
	}

	// Round-trip: edit samples, verify the snapshot updated and the
	// row reflects the new value.
	const bool ok = pJob->SetRasterizerParameter( "bdpt_pel_rasterizer", "samples", "16" );
	Check( ok, "SetRasterizerParameter(samples=16) descriptor-name path" );
	std::vector<CameraProperty> rows2 = RasterizerIntrospection::Inspect(
		*pJob, String( "bdpt_pel_rasterizer" ) );
	for( const CameraProperty& r : rows2 ) {
		if( r.name == String( "samples" ) ) {
			Check( r.value == String( "16" ), "samples row reflects updated value" );
		}
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 5: Object introspection sourced from standard_object
//////////////////////////////////////////////////////////////////////

static void TestObjectDescriptorDriven()
{
	std::cout << "Test 5: object introspection sourced from standard_object" << std::endl;

	Job* pJob = MakeJobAndSeed();

	IObjectManager* objs = pJob->GetObjects();
	const IObject* obj = objs->GetItem( "sphere" );

	std::vector<CameraProperty> rows = ObjectIntrospection::Inspect(
		String( "sphere" ), *obj, pJob->GetMaterials(), pJob->GetShaders() );

	const ChunkDescriptor* desc = DescriptorForKeyword( String( "standard_object" ) );
	const std::set<std::string> expected = DescriptorParamNames( desc );

	std::set<std::string> seen;
	for( const CameraProperty& r : rows ) seen.insert( r.name.c_str() );

	for( const std::string& n : expected ) {
		Check( seen.count( n ) == 1,
		       ( "standard_object row '" + n + "' surfaced" ).c_str() );
	}

	// Position / orientation / scale / material / shader /
	// casts_shadows / receives_shadows are editable (have writers).
	// geometry / modifier / quaternion / matrix / interior_medium /
	// radiance_* are read-only (construction-time-only).
	for( const CameraProperty& r : rows ) {
		const std::string n( r.name.c_str() );
		if( n == "position" || n == "orientation" || n == "scale"
		 || n == "material" || n == "shader"
		 || n == "casts_shadows" || n == "receives_shadows" )
		{
			Check( r.editable, ( "object row '" + n + "' is editable" ).c_str() );
		}
		if( n == "geometry" || n == "modifier" || n == "quaternion"
		 || n == "matrix"   || n == "interior_medium" )
		{
			Check( !r.editable, ( "object row '" + n + "' is read-only (construction-time)" ).c_str() );
		}
	}

	// `scale` row is DoubleVec3 (per-axis), matching descriptor.
	for( const CameraProperty& r : rows ) {
		if( r.name == String( "scale" ) ) {
			Check( r.kind == ValueKind::DoubleVec3, "scale row kind is DoubleVec3 (descriptor)" );
		}
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 6: Object scale edit dispatches per-axis SetObjectStretch
//////////////////////////////////////////////////////////////////////

static void TestObjectScaleVec3Dispatch()
{
	std::cout << "Test 6: object 'scale' edit routes to SetObjectStretch (per-axis)" << std::endl;

	Job* pJob = MakeJobAndSeed();
	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/0 );
	c.ForTest_SetSelection( SceneEditController::Category::Object, String( "sphere" ) );

	// Matrix-authored objects use one authoritative final affine matrix. Public
	// absolute setters (including animation's SetIntermediateValue path) must
	// replace fields of that matrix rather than composing hidden P/O/S state
	// beneath it.
	const Matrix4 authoredMatrix = Matrix4Ops::Translation( Vector3( 5, -2, 3 ) )
		* Matrix4Ops::YRotation( 0.4 )
		* Matrix4Ops::Stretch( Vector3( 2, 3, 4 ) );
	double authoredValues[16];
	const Scalar* authoredSource = &authoredMatrix._00;
	for( int i = 0; i < 16; ++i ) authoredValues[i] = authoredSource[i];
	RadianceMapConfig authoredRMap;
	Check( pJob->AddObjectMatrix(
		"matrix_sphere", "sphere_geom", "lambert_white", nullptr, nullptr,
		authoredRMap, authoredValues, true, true ),
		"matrix-authored setter fixture created" );
	IObjectPriv* matrixObject = pJob->GetObjects()
		? pJob->GetObjects()->GetItem( "matrix_sphere" ) : 0;
	Check( matrixObject != 0, "matrix-authored setter fixture resolves" );
	if( matrixObject ) {
		const Matrix4 beforeMalformedRestore = matrixObject->GetFinalTransformMatrix();
		TransformStateV2 malformedState;
		malformedState.finalMatrixOnStack = true;
		malformedState.finalScaleBaseValid = true;
		Check( !RISE_API_RestoreTransformStateV2( matrixObject, &malformedState ),
		       "public V2 restore rejects an active state with no authoritative entry" );
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), beforeMalformedRestore ),
		       "rejected malformed V2 restore leaves the target unchanged" );
		TransformStateV2 nonFiniteState;
		Check( RISE_API_CaptureTransformStateV2( matrixObject, &nonFiniteState ),
		       "public V2 state captured for non-finite rejection check" );
		nonFiniteState.stackEntries[nonFiniteState.authoritativeStackIndex]._00 = QuietNaNForTest();
		Check( !RISE_API_RestoreTransformStateV2( matrixObject, &nonFiniteState ),
		       "public V2 restore rejects a bit-injected NaN stack entry under fast-math" );
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), beforeMalformedRestore ),
		       "rejected non-finite V2 restore leaves the target unchanged" );

		const Matrix4 localPush = Matrix4Ops::Translation( Vector3( 1, 0, 0 ) );
		matrixObject->PushTopTransStack( localPush );
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), authoredMatrix * localPush ),
		       "matrix-authored PushTop preserves legacy stack order" );
		matrixObject->PopTopTransStack();
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), authoredMatrix ),
		       "matrix-authored PopTop restores the prior matrix" );
		const Matrix4 worldPush = Matrix4Ops::ZRotation( 0.2 );
		matrixObject->PushBottomTransStack( worldPush );
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), worldPush * authoredMatrix ),
		       "matrix-authored PushBottom preserves legacy stack order" );
		matrixObject->PopBottomTransStack();
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), authoredMatrix ),
		       "matrix-authored PopBottom restores the prior matrix" );

		// V2 is representation-exact, not merely final-matrix exact. Preserve
		// non-commuting entries so later endpoint pops keep their public meaning.
		const Matrix4 savedLocal = Matrix4Ops::XRotation( 0.31 );
		const Matrix4 savedWorld = Matrix4Ops::Translation( Vector3( -4, 2, 1 ) );
		matrixObject->PushTopTransStack( savedLocal );
		matrixObject->PushBottomTransStack( savedWorld );
		matrixObject->FinalizeTransformations();
		TransformStateV2 exactStackState;
		Check( RISE_API_CaptureTransformStateV2( matrixObject, &exactStackState ),
		       "V2 captures a multi-entry non-commuting transform stack" );
		matrixObject->PopTopTransStack();
		matrixObject->PopBottomTransStack();
		Check( RISE_API_RestoreTransformStateV2( matrixObject, &exactStackState ),
		       "V2 restores the exact multi-entry stack" );
		matrixObject->PopTopTransStack();
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), savedWorld * authoredMatrix ),
		       "V2 restore preserves PopTop endpoint semantics" );
		Check( RISE_API_RestoreTransformStateV2( matrixObject, &exactStackState ),
		       "V2 stack can be restored repeatedly" );
		matrixObject->PopBottomTransStack();
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), authoredMatrix * savedLocal ),
		       "V2 restore preserves PopBottom endpoint semantics" );

		Check( RISE_API_RestoreTransformStateV2( matrixObject, &exactStackState ),
		       "V2 stack restored before absolute-setter endpoint checks" );
		matrixObject->SetPosition( Point3( 9, 8, 7 ) );
		matrixObject->FinalizeTransformations();
		TransformStateV2 positionedStackState;
		Check( RISE_API_CaptureTransformStateV2( matrixObject, &positionedStackState ),
		       "V2 captures a positioned multi-entry stack" );
		Check( positionedStackState.stackEntries.size() == 3
		    && positionedStackState.authoritativeStackIndex == 1,
		       "SetPosition preserves caller-owned stack entries and authoritative index" );
		Matrix4 positionedAuthoritative = authoredMatrix;
		positionedAuthoritative._30 = 9;
		positionedAuthoritative._31 = 8;
		positionedAuthoritative._32 = 7;
		matrixObject->PopTopTransStack();
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(),
			savedWorld * positionedAuthoritative ),
		       "PopTop after SetPosition removes the caller's local entry" );

		Check( RISE_API_RestoreTransformStateV2( matrixObject, &exactStackState ),
		       "V2 stack restored before orientation endpoint check" );
		matrixObject->SetOrientation( Vector3( 0, 0, 0 ) );
		matrixObject->FinalizeTransformations();
		TransformStateV2 orientedStackState;
		Check( RISE_API_CaptureTransformStateV2( matrixObject, &orientedStackState ),
		       "V2 captures an oriented multi-entry stack" );
		Check( orientedStackState.stackEntries.size() == 3
		    && orientedStackState.authoritativeStackIndex == 1,
		       "SetOrientation preserves caller-owned stack entries and authoritative index" );
		const Matrix4 unrotatedAuthoritative =
			Matrix4Ops::Translation( Vector3( 5, -2, 3 ) )
			* Matrix4Ops::Stretch( Vector3( 2, 3, 4 ) );
		matrixObject->PopBottomTransStack();
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(),
			unrotatedAuthoritative * savedLocal ),
		       "PopBottom after SetOrientation removes the caller's world entry" );
		Check( RISE_API_RestoreTransformStateV2( matrixObject, &exactStackState ),
		       "V2 stack restored for cleanup" );
		matrixObject->PopTopTransStack();
		matrixObject->PopBottomTransStack();
		matrixObject->FinalizeTransformations();

		// A collapsed scale axis must not discard its recoverable base when a
		// no-op stack entry is pushed and popped.
		matrixObject->SetStretch( Vector3( 0, 3, 4 ) );
		matrixObject->PushTopTransStack( Matrix4Ops::Identity() );
		matrixObject->PopTopTransStack();
		matrixObject->SetStretch( Vector3( 2, 3, 4 ) );
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), authoredMatrix ),
		       "zero-scale base survives an identity PushTop/PopTop round-trip" );

		matrixObject->SetPosition( Point3( 9, 8, 7 ) );
		matrixObject->FinalizeTransformations();
		Matrix4 repositioned = authoredMatrix;
		repositioned._30 = 9; repositioned._31 = 8; repositioned._32 = 7;
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), repositioned ),
		       "public SetPosition replaces matrix translation without composing" );

		IKeyframeParameter* positionSample = matrixObject->KeyframeFromParameters(
			String( "position" ), String( "9 8 7" ) );
		Check( positionSample != 0, "position keyframe parses" );
		if( positionSample ) {
			matrixObject->SetIntermediateValue( *positionSample );
			matrixObject->RegenerateData();
			matrixObject->SetIntermediateValue( *positionSample );
			matrixObject->RegenerateData();
			TransformStateV2 repeatedPositionState;
			Check( RISE_API_CaptureTransformStateV2( matrixObject, &repeatedPositionState ),
			       "repeated position-keyframe state can be captured" );
			Check( repeatedPositionState.stackEntries.size() == 1,
			       "repeated absolute position samples do not grow the transform stack" );
			matrixObject->PopBottomTransStack();
			matrixObject->FinalizeTransformations();
			Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), Matrix4Ops::Identity() ),
			       "PopBottom after absolute SetPosition sees no hidden correction entry" );
			Check( RISE_API_RestoreTransformStateV2( matrixObject, &repeatedPositionState ),
			       "position state restores after endpoint-pop regression" );
			safe_release( positionSample );
		}

		Matrix4 authoredRotation, authoredResidual;
		ObjectIntrospection::DecomposeFinalAffine(
			matrixObject->GetFinalTransformMatrix(), authoredRotation, authoredResidual );
		matrixObject->SetOrientation( Vector3( 0, 0, 0 ) );
		matrixObject->FinalizeTransformations();
		const Matrix4 expectedUnrotated = Matrix4Ops::Translation( Vector3( 9, 8, 7 ) )
			* authoredResidual;
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), expectedUnrotated ),
		       "public SetOrientation replaces rotation and preserves affine residual" );

		const Matrix4 scaleBase = NormalizeLinearColumns( expectedUnrotated );
		matrixObject->SetStretch( Vector3( 5, 6, 7 ) );
		matrixObject->FinalizeTransformations();
		Check( MatrixClose( matrixObject->GetFinalTransformMatrix(),
			scaleBase * Matrix4Ops::Stretch( Vector3( 5, 6, 7 ) ) ),
		       "public SetStretch replaces matrix column magnitudes without composing" );

		IKeyframeParameter* signedScale = matrixObject->KeyframeFromParameters(
			String( "scale" ), String( "-5 6 7" ) );
		Check( signedScale != 0, "signed scale keyframe parses" );
		if( signedScale ) {
			matrixObject->SetIntermediateValue( *signedScale );
			matrixObject->RegenerateData();
			const Matrix4 firstSignedSample = matrixObject->GetFinalTransformMatrix();
			matrixObject->SetIntermediateValue( *signedScale );
			matrixObject->RegenerateData();
			Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), firstSignedSample ),
			       "repeated signed scale keyframe samples are absolute and idempotent" );

			matrixObject->SetPosition( Point3(
				firstSignedSample._30, firstSignedSample._31, firstSignedSample._32 ) );
			matrixObject->SetIntermediateValue( *signedScale );
			matrixObject->RegenerateData();
			Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), firstSignedSample ),
			       "signed scale remains idempotent after an absolute position sample" );
			matrixObject->SetOrientation( Vector3( 0, 0, 0 ) );
			matrixObject->RegenerateData();
			const Matrix4 signedAfterOrientation = matrixObject->GetFinalTransformMatrix();
			matrixObject->SetIntermediateValue( *signedScale );
			matrixObject->RegenerateData();
			Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), signedAfterOrientation ),
			       "signed scale remains idempotent after an absolute orientation sample" );

			matrixObject->TranslateObject( Vector3( 1, 2, 3 ) );
			matrixObject->FinalizeTransformations();
			const Matrix4 translatedSignedSample = matrixObject->GetFinalTransformMatrix();
			matrixObject->SetIntermediateValue( *signedScale );
			matrixObject->RegenerateData();
			Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), translatedSignedSample ),
			       "signed scale remains idempotent after a world-stack translation" );

			TransformStateV2 signedState;
			const bool captured = RISE_API_CaptureTransformStateV2( matrixObject, &signedState );
			Check( captured, "public API captures complete V2 transform snapshot" );
			if( captured ) {
				matrixObject->SetStretch( Vector3( 1, 1, 1 ) );
				matrixObject->FinalizeTransformations();
				Check( RISE_API_RestoreTransformStateV2( matrixObject, &signedState ),
				       "public API restores complete V2 transform snapshot" );
				Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), translatedSignedSample ),
				       "V2 undo snapshot restores signed authoritative metadata exactly" );
				matrixObject->SetIntermediateValue( *signedScale );
				matrixObject->RegenerateData();
				Check( MatrixClose( matrixObject->GetFinalTransformMatrix(), translatedSignedSample ),
				       "signed keyframe remains idempotent after V2 restore" );
			}
			safe_release( signedScale );
		}
	}

	const Matrix4 zeroScaleMatrix = Matrix4Ops::Translation( Vector3( -3, 4, 2 ) )
		* Matrix4Ops::Stretch( Vector3( 0, 0, 0 ) );
	double zeroScaleValues[16];
	const Scalar* zeroScaleSource = &zeroScaleMatrix._00;
	for( int i = 0; i < 16; ++i ) zeroScaleValues[i] = zeroScaleSource[i];
	RadianceMapConfig zeroScaleRMap;
	Check( pJob->AddObjectMatrix(
		"zero_matrix_sphere", "sphere_geom", "lambert_white", nullptr, nullptr,
		zeroScaleRMap, zeroScaleValues, true, true ),
		"rank-zero matrix setter fixture created" );
	IObjectPriv* zeroScaleObject = pJob->GetObjects()
		? pJob->GetObjects()->GetItem( "zero_matrix_sphere" ) : 0;
	Check( zeroScaleObject != 0, "rank-zero matrix setter fixture resolves" );
	if( zeroScaleObject ) {
		zeroScaleObject->SetOrientation( Vector3( 0, 0.5, 0 ) );
		zeroScaleObject->SetStretch( Vector3( 1, 1, 1 ) );
		zeroScaleObject->FinalizeTransformations();
		const Matrix4 expectedRevived = Matrix4Ops::Translation( Vector3( -3, 4, 2 ) )
			* Matrix4Ops::YRotation( 0.5 );
		Check( MatrixClose( zeroScaleObject->GetFinalTransformMatrix(), expectedRevived ),
		       "orientation set at rank zero survives a later non-zero stretch" );
	}
	IObjectPriv* emptyPopObject = pJob->GetObjects()
		? pJob->GetObjects()->GetItem( "sphere" ) : 0;
	if( emptyPopObject ) {
		emptyPopObject->ClearTransformStack();
		emptyPopObject->PopTopTransStack();
		emptyPopObject->PopBottomTransStack();
		emptyPopObject->FinalizeTransformations();
		Check( MatrixClose( emptyPopObject->GetFinalTransformMatrix(), Matrix4Ops::Identity() ),
		       "popping either end of an empty transform stack is a safe no-op" );
	}
	IObjectPriv* editable = pJob->GetObjects() ? pJob->GetObjects()->GetItem( "sphere" ) : 0;
	Check( editable != 0, "editable imported-transform object resolves" );
	Matrix4 imported = Matrix4Ops::Identity();
	if( editable ) {
		Matrix4 shear = Matrix4Ops::Identity();
		shear._10 = 0.25;
		imported = Matrix4Ops::Translation( Vector3( 2, 1, -3 ) )
			* Matrix4Ops::YRotation( 0.6 )
			* shear
			* Matrix4Ops::Stretch( Vector3( -10, 6, 4 ) );
		editable->ClearAllTransforms();
		editable->PushTopTransStack( imported );
		editable->FinalizeTransformations();
		const std::vector<CameraProperty> importedRows = ObjectIntrospection::Inspect(
			String( "sphere" ), *editable );
		for( const CameraProperty& row : importedRows ) {
			if( row.name == String( "orientation" ) ) {
				Check( row.value != String( "0 0 0" ),
				       "orientation inspector reflects imported final rotation" );
			}
		}
	}

	Check( c.SetProperty( String( "scale" ), String( "2 3 4" ) ),
	       "SetProperty(scale=2 3 4)" );

	IObjectManager* objs = pJob->GetObjects();
	const IObject* obj = objs->GetItem( "sphere" );
	const Matrix4 m = obj->GetFinalTransformMatrix();
	const Matrix4 expectedScaled = NormalizeLinearColumns( imported )
		* Matrix4Ops::Stretch( Vector3( 2, 3, 4 ) );
	Check( MatrixClose( m, expectedScaled ),
	       "absolute scale produces the complete expected imported affine matrix" );
	const double lx = std::sqrt( static_cast<double>( m._00*m._00 + m._01*m._01 + m._02*m._02 ) );
	const double ly = std::sqrt( static_cast<double>( m._10*m._10 + m._11*m._11 + m._12*m._12 ) );
	const double lz = std::sqrt( static_cast<double>( m._20*m._20 + m._21*m._21 + m._22*m._22 ) );
	Check( std::abs( lx - 2.0 ) < 1e-5, "x-stretch = 2" );
	Check( std::abs( ly - 3.0 ) < 1e-5, "y-stretch = 3" );
	Check( std::abs( lz - 4.0 ) < 1e-5, "z-stretch = 4" );
	Check( std::abs( static_cast<double>( m._30 ) - 2.0 ) < 1e-6
	    && std::abs( static_cast<double>( m._31 ) - 1.0 ) < 1e-6
	    && std::abs( static_cast<double>( m._32 ) + 3.0 ) < 1e-6,
	       "absolute scale preserves imported world position" );
	Check( c.Editor().Undo(), "absolute scale undo succeeds" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), imported ),
	       "absolute scale undo restores the exact imported matrix" );
	Check( c.Editor().Redo(), "absolute scale redo succeeds" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), expectedScaled ),
	       "absolute scale redo restores the complete expected matrix" );

	Check( c.SetProperty( String( "orientation" ), String( "0 0 0" ) ),
	       "SetProperty(orientation=0 0 0) clears imported world rotation" );
	const Matrix4 oriented = obj->GetFinalTransformMatrix();
	Matrix4 priorRotation, priorResidual;
	ObjectIntrospection::DecomposeFinalAffine( m, priorRotation, priorResidual );
	const Matrix4 expectedOriented = Matrix4Ops::Translation( Vector3( 2, 1, -3 ) )
		* priorResidual;
	Check( MatrixClose( oriented, expectedOriented ),
	       "absolute orientation replaces rotation but preserves affine residual" );
	Check( LinearDeterminant( oriented ) < 0,
	       "absolute orientation preserves reflection handedness" );
	Check( c.Editor().Undo(), "absolute orientation undo succeeds" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), m ),
	       "absolute orientation undo restores the exact sheared/reflected input" );
	Check( c.Editor().Redo(), "absolute orientation redo succeeds" );
	const Matrix4 redone = obj->GetFinalTransformMatrix();
	Check( MatrixClose( redone, expectedOriented ),
	       "absolute orientation redo restores the exact affine result" );

	// A zero column must be revived along the inferred rotated frame, not a
	// possibly parallel world axis.
	if( editable ) {
		const Matrix4 collapsed = Matrix4Ops::ZRotation( PI / 2.0 )
			* Matrix4Ops::Stretch( Vector3( 0, 2, 3 ) );
		editable->ClearAllTransforms();
		editable->PushTopTransStack( collapsed );
		editable->FinalizeTransformations();
	}
	Check( c.SetProperty( String( "scale" ), String( "1 2 3" ) ),
	       "collapsed rotated X scale can be restored" );
	const Matrix4 revived = obj->GetFinalTransformMatrix();
	const Matrix4 expectedRevived = Matrix4Ops::ZRotation( PI / 2.0 )
		* Matrix4Ops::Stretch( Vector3( 1, 2, 3 ) );
	Check( MatrixClose( revived, expectedRevived ),
	       "revived rotated transform preserves the complete expected frame" );
	Check( c.Editor().Undo(), "collapsed-axis revival undo succeeds" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(),
		Matrix4Ops::ZRotation( PI / 2.0 )
			* Matrix4Ops::Stretch( Vector3( 0, 2, 3 ) ) ),
	       "collapsed-axis revival undo restores the exact singular matrix" );
	Check( c.Editor().Redo(), "collapsed-axis revival redo succeeds" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), expectedRevived ),
	       "collapsed-axis revival redo restores the complete expected frame" );

	// Interactive absolute scale is a persistable magnitude. A zero destroys
	// the affine frame, while a negative sign is ambiguous once a CST scene
	// serializes the net matrix and re-derives it. Reject both before mutation;
	// scene-authored matrices remain free to contain either.
	const Matrix4 beforeRejectedScale = obj->GetFinalTransformMatrix();
	Check( !c.SetProperty( String( "scale" ), String( "0 2 3" ) ),
	       "zero per-axis absolute scale is rejected" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), beforeRejectedScale ),
	       "rejected zero scale leaves the full transform unchanged" );
	Check( !c.SetProperty( String( "scale" ), String( "1 -2 3" ) ),
	       "negative per-axis absolute scale is rejected" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), beforeRejectedScale ),
	       "rejected negative scale leaves the full transform unchanged" );
	Check( !c.SetProperty( String( "scale_uniform" ), String( "0" ) ),
	       "zero uniform absolute scale is rejected" );
	Check( !c.SetProperty( String( "stretch" ), String( "1 2 -3" ) ),
	       "legacy stretch alias also rejects negative scale" );
	Check( !c.SetProperty( String( "scale" ), String( "nan 2 3" ) ),
	       "non-finite per-axis scale is rejected" );
	Check( !c.SetProperty( String( "scale_uniform" ), String( "inf" ) ),
	       "non-finite uniform scale is rejected" );
	Check( !c.SetProperty( String( "position" ), String( "1 2 nan" ) ),
	       "non-finite position is rejected" );
	Check( !c.SetProperty( String( "orientation" ), String( "0 inf 0" ) ),
	       "non-finite orientation is rejected" );
	Check( !c.SetProperty( String( "scale" ), String( "1 2 3 trailing" ) ),
	       "scale parser rejects trailing junk" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), beforeRejectedScale ),
	       "all rejected scale/pose text leaves the full transform unchanged" );

	// Exact gimbal lock must inspect to an equivalent Euler representative.
	const Matrix4 gimbal = Matrix4Ops::XRotation( 0.3 )
		* Matrix4Ops::YRotation( PI / 2.0 )
		* Matrix4Ops::ZRotation( 0.4 )
		* Matrix4Ops::Stretch( Vector3( 2, 3, 4 ) );
	if( editable ) {
		editable->ClearAllTransforms();
		editable->PushTopTransStack( gimbal );
		editable->FinalizeTransformations();
	}
	String inspectedOrientation;
	const std::vector<CameraProperty> gimbalRows = ObjectIntrospection::Inspect(
		String( "sphere" ), *obj );
	for( const CameraProperty& row : gimbalRows )
		if( row.name == String( "orientation" ) ) inspectedOrientation = row.value;
	Check( inspectedOrientation.size() > 1, "gimbal orientation is inspectable" );
	Check( c.SetProperty( String( "orientation" ), inspectedOrientation ),
	       "inspected gimbal orientation reapplies" );
	Check( MatrixClose( obj->GetFinalTransformMatrix(), gimbal, 1e-5 ),
	       "gimbal inspect/edit round-trip preserves the matrix" );
	}
	pJob->release();
}

//////////////////////////////////////////////////////////////////////
// Test 7: override_object parser preserves authoritative matrix state
//////////////////////////////////////////////////////////////////////

static void TestOverrideObjectTransformParsing()
{
	std::cout << "Test 7: override_object matrix/quaternion and partial overrides" << std::endl;
	const std::string matrixSetup =
		"override_object\n{\nname matrix_first\nmatrix -2 0 0 0 0 3 0 0 0 0 4 0 1 2 3 1\n}\n"
		"override_object\n{\nname matrix_first\nposition 8 9 10\n}\n"
		"override_object\n{\nname matrix_first\norientation 0 0 0\n}\n"
		"override_object\n{\nname matrix_first\nscale -5 6 7\n}\n"
		"override_object\n{\nname matrix_once\nmatrix -2 0 0 0 0 3 0 0 0 0 4 0 1 2 3 1\n}\n"
		"override_object\n{\nname matrix_once\nposition 8 9 10\n}\n"
		"override_object\n{\nname matrix_once\norientation 0 0 0\n}\n"
		"override_object\n{\nname matrix_once\nscale -5 6 7\n}\n"
		"override_object\n{\nname matrix_once\nscale -8 9 10\n}\n"
		"override_object\n{\nname matrix_twice\nmatrix -2 0 0 0 0 3 0 0 0 0 4 0 1 2 3 1\n}\n"
		"override_object\n{\nname matrix_twice\nposition 8 9 10\n}\n"
		"override_object\n{\nname matrix_twice\norientation 0 0 0\n}\n"
		"override_object\n{\nname matrix_twice\nscale -5 6 7\n}\n"
		"override_object\n{\nname matrix_twice\nscale -8 9 10\n}\n"
		"override_object\n{\nname matrix_twice\nscale -8 9 10\n}\n"
		"override_object\n{\nname quaternion_object\nposition 4 5 6\nquaternion 0 0 0.7071067811865476 0.7071067811865476\nscale 2 3 4\n}\n"
		"override_object\n{\nname quaternion_object\nposition 7 8 9\n}\n";
	Job* job = LoadOverrideObjectFixture( matrixSetup, "valid" );
	Check( job != 0, "override_object matrix/quaternion fixture loads" );
	if( job ) {
		IObjectManager* objects = job->GetObjects();
		IObjectPriv* first = objects ? objects->GetItem( "matrix_first" ) : 0;
		IObjectPriv* once = objects ? objects->GetItem( "matrix_once" ) : 0;
		IObjectPriv* twice = objects ? objects->GetItem( "matrix_twice" ) : 0;
		IObjectPriv* quaternion = objects ? objects->GetItem( "quaternion_object" ) : 0;
		Check( first && once && twice && quaternion, "all override targets resolve" );
		if( first && once && twice ) {
			const Matrix4 firstMatrix = first->GetFinalTransformMatrix();
			const Matrix4 onceMatrix = once->GetFinalTransformMatrix();
			const Matrix4 twiceMatrix = twice->GetFinalTransformMatrix();
			Check( std::fabs( LinearColumnLength( firstMatrix, 0 ) - 5.0 ) < 1e-6
			    && std::fabs( LinearColumnLength( firstMatrix, 1 ) - 6.0 ) < 1e-6
			    && std::fabs( LinearColumnLength( firstMatrix, 2 ) - 7.0 ) < 1e-6,
			       "first signed scale override is absolute" );
			Check( std::fabs( LinearColumnLength( onceMatrix, 0 ) - 8.0 ) < 1e-6
			    && std::fabs( LinearColumnLength( onceMatrix, 1 ) - 9.0 ) < 1e-6
			    && std::fabs( LinearColumnLength( onceMatrix, 2 ) - 10.0 ) < 1e-6,
			       "second signed scale override wins without accumulation" );
			Check( MatrixClose( NormalizeLinearColumns( firstMatrix ),
			                   NormalizeLinearColumns( onceMatrix ) ),
			       "sequential signed scale overrides preserve the affine base" );
			Check( MatrixClose( onceMatrix, twiceMatrix ),
			       "repeating the final signed override is idempotent" );
			Check( std::fabs( static_cast<double>( onceMatrix._30 ) - 8.0 ) < 1e-6
			    && std::fabs( static_cast<double>( onceMatrix._31 ) - 9.0 ) < 1e-6
			    && std::fabs( static_cast<double>( onceMatrix._32 ) - 10.0 ) < 1e-6,
			       "partial position override replaces matrix translation" );
		}
		if( quaternion ) {
			const Matrix4 matrix = quaternion->GetFinalTransformMatrix();
			Check( std::fabs( LinearColumnLength( matrix, 0 ) - 2.0 ) < 1e-6
			    && std::fabs( LinearColumnLength( matrix, 1 ) - 3.0 ) < 1e-6
			    && std::fabs( LinearColumnLength( matrix, 2 ) - 4.0 ) < 1e-6,
			       "quaternion override preserves authored per-axis scale" );
			Check( std::fabs( static_cast<double>( matrix._30 ) - 7.0 ) < 1e-6
			    && std::fabs( static_cast<double>( matrix._31 ) - 8.0 ) < 1e-6
			    && std::fabs( static_cast<double>( matrix._32 ) - 9.0 ) < 1e-6,
			       "partial position override follows quaternion override" );
		}
		job->release();
	}

	Job* nonFinite = LoadOverrideObjectFixture(
		"override_object\n{\nname matrix_first\nscale 1 nan 3\n}\n", "nonfinite" );
	Check( nonFinite == 0, "override_object rejects non-finite descriptor values" );
	if( nonFinite ) nonFinite->release();
	Job* malformed = LoadOverrideObjectFixture(
		"override_object\n{\nname matrix_first\nmatrix 1 0 0\n}\n", "arity" );
	Check( malformed == 0, "override_object rejects malformed matrix arity" );
	if( malformed ) malformed->release();
}

int Run()
{
	std::cout << "SceneEditorPhase4DescriptorDrivenTest" << std::endl;
	std::cout << "=====================================" << std::endl;
	Matrix4 nonFinite = Matrix4Ops::Identity();
	nonFinite._00 = QuietNaNForTest();
	Check( !MatrixClose( nonFinite, nonFinite ), "matrix comparisons reject NaN entries" );

	TestLightDescriptorDriven();
	TestSpotLightDescriptorDriven();
	TestLightSetPropertyAcceptsBothVocabularies();
	TestRasterizerDescriptorDriven();
	TestObjectDescriptorDriven();
	TestObjectScaleVec3Dispatch();
	TestOverrideObjectTransformParsing();

	std::cout << std::endl;
	std::cout << "Results: " << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount > 0 ? 1 : 0;
}

} // namespace Suite_SceneEditorPhase4DescriptorDrivenTest

// ============================================================================
//  Sub-suite: SceneEditorSceneVariantTest (from SceneEditorSceneVariantTest.cpp)
// ============================================================================
namespace Suite_SceneEditorSceneVariantTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorSceneVariantTest.cpp - the interactive editor's "Variants"
//    accordion Category (SceneEditController::Category::SceneVariant): it
//    lists the scene's scene_variants plus a synthetic "(base)" entry,
//    reports which is active, and -- unlike the Animation category's
//    render-time SetActiveAnimation -- SWITCHES by RE-DERIVING the retained
//    CST Document with that variant forced active (re-baking the materials).
//
//    Verifies the GUI-only path the CLI can't reach: list / active / the
//    re-derive switch round-trip (base -> night -> base), checking the baked
//    material each step.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0, failCount = 0;
static void Check( bool c, const char* n ) { if( c ) ++passCount; else { ++failCount; std::cout << "  FAIL: " << n << std::endl; } }

// red(=r) channel of a luminaire material's average radiant exitance; -1 if missing / non-emissive.
static double LumR( Job& j, const char* m )
{
	IMaterial* x = j.GetMaterials() ? j.GetMaterials()->GetItem( m ) : 0;
	if( !x || !x->GetEmitter() ) return -1.0;
	return (double)x->GetEmitter()->averageRadiantExitance().r;
}

int Run()
{
	using Cat = SceneEditController::Category;
	std::cout << "SceneEditorSceneVariantTest" << std::endl;

	// Base scene: `lum` (scale 5) + a `night` override of `lum` (scale 0), an object bound to `lum`, and the
	// `night` scene_variant declared (no active_scene_variant => base is the default).
	const char* scene =
		"RISE ASCII SCENE 7\n"
		"uniformcolor_painter\n{\nname white\ncolor 1 1 1\n}\n"
		"lambertian_luminaire_material\n{\nname lum\nexitance white\nscale 5.0\nmaterial none\n}\n"
		"lambertian_luminaire_material\n{\nname lum\nvariant night\nexitance white\nscale 0.0\nmaterial none\n}\n"
		"sphere_geometry\n{\nname s\nradius 1\n}\n"
		"standard_object\n{\nname obj\ngeometry s\nmaterial lum\n}\n"
		"scene_variant\n{\nname night\n}\n";
	const char* tmp = "sv_editor_tmp.RISEscene";
	{ std::ofstream o( tmp ); o << scene; }

	Job* pJob = new Job();
	Check( pJob->LoadAsciiSceneViaCst( tmp ), "scene loads via the CST path (Document retained for re-derive)" );
	{
		SceneEditController c( *pJob, /*interactiveRasterizer*/ 0 );

		// List: a synthetic "(base)" at index 0, then the declared variants.
		Check( c.CategoryEntityCount( Cat::SceneVariant ) == 2, "Variants list = (base) + night" );
		Check( c.CategoryEntityName( Cat::SceneVariant, 0 ) == String( "(base)" ), "index 0 is the synthetic (base)" );
		Check( c.CategoryEntityName( Cat::SceneVariant, 1 ) == String( "night" ),  "index 1 is the night variant" );

		// Active starts at base (the scene has no active_scene_variant).
		Check( c.CategoryActiveName( Cat::SceneVariant ) == String( "(base)" ), "active starts at (base)" );
		Check( LumR( *pJob, "lum" ) > 1.0, "base material active (lum scale 5)" );

		// Switch to night: re-derives the CST with night forced active -> the override is baked + active updates.
		Check( c.SetSelection( Cat::SceneVariant, String( "night" ) ), "SetSelection(night) re-derives clean" );
		Check( LumR( *pJob, "lum" ) >= 0.0 && LumR( *pJob, "lum" ) < 0.01, "after switch: night override active (lum scale 0)" );
		Check( c.CategoryActiveName( Cat::SceneVariant ) == String( "night" ), "active is now night" );

		// Switch back to base via the synthetic "(base)" entry.
		Check( c.SetSelection( Cat::SceneVariant, String( "(base)" ) ), "SetSelection((base)) re-derives clean" );
		Check( LumR( *pJob, "lum" ) > 1.0, "after switch back: base material active (lum scale 5)" );
		Check( c.CategoryActiveName( Cat::SceneVariant ) == String( "(base)" ), "active is back to (base)" );

		// UAF regression (reviewer-found P1): a variant switch ClearAll's + rebuilds the Scene + managers, so an
		// edit routed through mEditor must NOT dereference the freed old scene -- RebindEditorToJob re-points
		// mEditor after the re-derive.  Pre-fix this segfaulted; reaching the final Check means no use-after-free.
		Check( c.SetSelection( Cat::SceneVariant, String( "night" ) ), "switch to night (for the post-switch edit)" );
		c.SetSelection( Cat::Material, String( "lum" ) );
		c.RefreshProperties();   // builds mPropertiesByCategory[Material] (via mJob, safe post-switch) so the edit has a real property
		const unsigned int np = c.PropertyCountFor( Cat::Material );
		Check( np > 0, "the material exposes editable properties (so the edit actually exercises mEditor)" );
		if( np > 0 ) {
			const String pn = c.PropertyNameFor( Cat::Material, 0 );
			const String pv = c.PropertyValueFor( Cat::Material, 0 );
			c.SetPropertyForCategory( Cat::Material, pn, pv );   // self-valued edit through mEditor -> the (rebound) new scene
		}
		Check( true, "edit through mEditor AFTER a variant switch did not crash (mEditor rebound to the new scene)" );
	}
	pJob->release();
	std::remove( tmp );

	// [retired -- Slice 6c-3b] The legacy-load gate case (legacy reader declares variants record-only but,
	// lacking a retained CST Document, the controller shows 0 pickable variant rows) was removed with the
	// legacy reader.  Post-cutover every load retains a CST Document, so the no-Document state is unreachable.

	std::cout << passCount << " passed, " << failCount << " failed." << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SceneEditorSceneVariantTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SceneEditorMediaFullCoverageTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorMediaFullCoverageTest] ---\n");
		const int rc = Suite_SceneEditorMediaFullCoverageTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorMediaFullCoverageTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SceneEditorPhase3EditingTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorPhase3EditingTest] ---\n");
		const int rc = Suite_SceneEditorPhase3EditingTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorPhase3EditingTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SceneEditorPhase4DescriptorDrivenTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorPhase4DescriptorDrivenTest] ---\n");
		const int rc = Suite_SceneEditorPhase4DescriptorDrivenTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorPhase4DescriptorDrivenTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SceneEditorSceneVariantTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorSceneVariantTest] ---\n");
		const int rc = Suite_SceneEditorSceneVariantTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorSceneVariantTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SceneEditorCoverageSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
