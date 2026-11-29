//////////////////////////////////////////////////////////////////////
//
//  ViewportConfigAndPoseSuiteTest.cpp
//  Consolidated viewport pane config, pose, and render-mode tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <string>
#include "../src/Library/Job.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "TestTempDir.h"
#include <cmath>
#include "../src/Library/Cst/Cst.h"
#include "../src/Library/Interfaces/IScene.h"
#include "../src/Library/Interfaces/ICamera.h"
#include "../src/Library/Interfaces/ICameraManager.h"
#include "../src/Library/SceneEditor/CameraIntrospection.h"
#include <set>
#include <thread>
#include <vector>
#include "../src/Library/Interfaces/IRasterizer.h"
#include "../src/Library/Interfaces/IRayCaster.h"
#include "../src/Library/Interfaces/IShader.h"
#include "../src/Library/Interfaces/IShaderManager.h"
#include "../src/Library/Rendering/InteractivePelRasterizer.h"
#include "../src/Library/Rendering/RayCaster.h"
#include "../src/Library/Materials/LambertianBRDF.h"
#include "../src/Library/Materials/LambertianSPF.h"
#include "../src/Library/Painters/UniformColorPainter.h"
#include "../src/Library/Rendering/PathTracingPelRasterizer.h"
#include "../src/Library/Rendering/PathTracingSpectralRasterizer.h"
#include "../src/Library/Shaders/PathTracingIntegrator.h"

// ============================================================================
//  Sub-suite: ViewportPaneConfigTest (from ViewportPaneConfigTest.cpp)
// ============================================================================
namespace Suite_ViewportPaneConfigTest {
//////////////////////////////////////////////////////////////////////
//
//  ViewportPaneConfigTest.cpp - N-up multi-viewport pane model, P3a
//    slice 1 (docs/gui/RENDER_MODES.md §7.2 "Pane model" / §7.4 "C-ABI"):
//    the CONFIG LAYER ONLY for SceneEditController's four always-present
//    (Rendering itself is the scheduler's contract -- see
//    ViewportPaneSchedulerTest for the rotation evidence; THIS file is
//    the config-layer contract only.)
//    (that is a later slice, §7.3) -- so every test here runs in
//    SKELETON mode (SceneEditController ctrl(*pJob, nullptr)) and only
//    exercises the config CRUD: PaneCountForLayout, {Set,Get}ViewportLayout,
//    {Set,Get}PrimaryPane, {Set,Get}PaneRenderMode, SetPaneVantage{Scene
//    Camera,NamedView}/GetPaneVantage, plus the matching
//    RISE_API_SceneEditController_* C-ABI wrappers.
//
//    ALIAS CONTRACT (the load-bearing design fact this file guards):
//    pane 0 is NOT independent state -- it is an alias view of the
//    EXISTING single-viewport members.  SetPaneRenderMode(0, name)
//    forwards to SetViewportRenderMode(name) verbatim (same return value,
//    same refusal reasons, including "no interactive rasterizer" in
//    skeleton mode); GetPaneRenderMode(0) forwards to
//    GetViewportRenderMode(); SetPaneVantageSceneCamera(0) forwards to
//    ExitFreeFly() (with a no-op-true postcondition when free-fly isn't
//    active); SetPaneVantageNamedView(0, name) forwards to
//    SetViewportPose(); GetPaneVantage(0, ...) reports FreeFly/SceneCamera
//    from IsFreeFlyActive().  Panes 1-3 hold real, independently-stored
//    PaneConfig entries that persist across layout hide/reshow (§7.2:
//    "toggling 2x2 -> 1 -> 2x2 must not lose a setup") and refuse
//    mutation while hidden (§7.4: "unknown pane / hidden pane / render
//    owns scene => false, nothing mutated") but remain READABLE while
//    hidden (the header doc: "getters work on any valid index").
//
//    P1  Defaults: layout Single, primary 0, panes 1-3 default to
//        {mode: preview, vantage: SceneCamera, name: ""}, pane 0 also
//        reads SceneCamera (no free-fly entered yet), and
//        PaneCountForLayout's fixed table (1/2/3/4).
//    P2  Layout switching: Single -> Quad, no-op re-set, an out-of-range
//        int cast via the C-ABI (7, -1) refused with the layout left
//        unchanged.
//    P3  Primary-pane invariants: SetPrimaryPane succeeds on a visible
//        pane, a layout shrink that hides the current primary falls back
//        to pane 0 (§7.2's MONEY assertion), a hidden pane is refused,
//        and pane 4 is refused in EVERY layout (kViewportPaneCount == 4,
//        valid indices are 0-3).
//    P4  Pane mode CRUD on panes 1-3 (Quad): a valid registry name sets
//        and reads back; an unknown name and the non-viewport-selectable
//        "objectmap" are both refused without mutating the stored mode;
//        a hidden-pane SET is refused (§7.4) but the hidden-pane GET
//        still returns the last-stored value; and a set survives a full
//        hide (shrink to Single) / reshow (grow back to Quad) cycle.
//    P5  Pane 0 aliasing: GetPaneRenderMode(0) == GetViewportRenderMode();
//        SetPaneRenderMode(0, ...) forwards SetViewportRenderMode's
//        skeleton-mode refusal for both a registry-valid name and an
//        unknown one (skeleton mode refuses on "no interactive
//        rasterizer" BEFORE it even looks at the name).
//    P6  Vantage CRUD: SetPaneVantageNamedView refuses a nonexistent
//        view; CaptureNamedView works in skeleton mode (it only reads
//        the loaded scene's active camera, never the interactive
//        rasterizer) so the positive named-view path is exercised too;
//        SetPaneVantageNamedView(1, existing) -> NamedView kind + the
//        name; SetPaneVantageSceneCamera(1) reverts to SceneCamera with
//        the name cleared; pane 0's SetPaneVantageSceneCamera is a
//        no-op-true when free-fly was never entered.
//    P7  C-ABI: null-controller refusal on every setter plus the two
//        getters' fail-closed defaults ("preview" / false);
//        RISE_API_SceneEditController_GetPaneVantage's null-out and
//        cap==0 refusals on a LIVE controller; small-cap truncation
//        (cap=3 on an 8-character view name yields 2 chars + NUL, per
//        RISE_API.cpp's `n + 1 < cap` copy loop); and a full
//        layout/primary/mode round-trip through the C wrappers.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;

namespace
{
	int g_pass = 0, g_fail = 0;
	void Check( bool c, const std::string& what )
	{
		if( c ) { ++g_pass; std::printf( "  ok  : %s\n", what.c_str() ); }
		else    { ++g_fail; std::printf( "  FAIL: %s\n", what.c_str() ); }
	}

	std::string TempPath( const char* name )
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		return dir + name;
	}

	Job* LoadScene( const std::string& text, const std::string& path )
	{
		{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
		Job* pJob = new Job();
		if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) )
		{
			pJob->release();
			std::remove( path.c_str() );
			return nullptr;
		}
		return pJob;
	}

	// Minimal renderable scene (never actually rendered here -- slice 1 is
	// config-only) -- same shape as ViewportRenderModeTest.cpp's kPlainScene.
	const char* const kPlainScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 32\nheight 24\n}\n\n"
		"pinhole_camera\n{\nname cam\nlocation 0 0 5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\nname white\ncolor 0.8 0.8 0.8\n}\n\n"
		"lambertian_material\n{\nname m\nreflectance white\n}\n"
		"sphere_geometry\n{\nname s\nradius 1\n}\n"
		"standard_object\n{\nname obj\ngeometry s\nmaterial m\n}\n"
		"omni_light\n{\nname lgt\npower 3.0\ncolor 1 1 1\nposition 0 3 0\n}\n";

	//------------------------------------------------------------------
	// P1: defaults.
	//------------------------------------------------------------------
	void TestDefaults()
	{
		std::printf( "P1: defaults (layout/primary/pane config/PaneCountForLayout)...\n" );
		const std::string tmp = TempPath( "pane_defaults.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );   // skeleton: slice 1 never renders
		using Layout = SceneEditController::ViewportLayout;
		using Kind   = SceneEditController::PaneVantageKind;
		Check( static_cast<int>( Kind::SceneCamera ) == 0
		    && static_cast<int>( Kind::FreeFly ) == 1
		    && static_cast<int>( Kind::NamedView ) == 2
		    && static_cast<int>( Kind::SceneCameraNamed ) == 3,
			"MONEY ASSERTION: vantage wire kinds remain exactly 0/1/2/3" );

		Check( ctrl.GetViewportLayout() == Layout::Single, "default layout is Single" );
		Check( ctrl.GetPrimaryPane() == 0, "default primary pane is 0" );

		for( unsigned int pane = 1; pane <= 3; ++pane )
		{
			char label[96];
			std::snprintf( label, sizeof( label ), "GetPaneRenderMode(%u) defaults to \"preview\"", pane );
			Check( std::string( ctrl.GetPaneRenderMode( pane ) ) == "preview", label );

			Kind kind = Kind::FreeFly;      // dirty seed -- a no-op bug would be visible
			String namedView( "dirty" );
			std::snprintf( label, sizeof( label ), "GetPaneVantage(%u) succeeds on an unhidden default pane", pane );
			Check( ctrl.GetPaneVantage( pane, kind, namedView ), label );
			std::snprintf( label, sizeof( label ), "pane %u default vantage kind is SceneCamera", pane );
			Check( kind == Kind::SceneCamera, label );
			std::snprintf( label, sizeof( label ), "pane %u default named-view name is empty", pane );
			Check( namedView == "", label );
		}

		// Pane 0 (alias view): no free-fly entered yet, so it also reads
		// as SceneCamera -- same default as panes 1-3, via a different
		// code path (IsFreeFlyActive() rather than stored PaneConfig).
		Kind kind0 = Kind::FreeFly;
		String namedView0;
		Check( ctrl.GetPaneVantage( 0, kind0, namedView0 ), "GetPaneVantage(0) succeeds" );
		Check( kind0 == Kind::SceneCamera, "pane 0 default vantage kind is SceneCamera (no free-fly active yet)" );
		Check( namedView0 == "", "pane 0 default named-view name is empty" );

		Check( SceneEditController::PaneCountForLayout( Layout::Single )     == 1, "PaneCountForLayout(Single) == 1" );
		Check( SceneEditController::PaneCountForLayout( Layout::TwoH )       == 2, "PaneCountForLayout(TwoH) == 2" );
		Check( SceneEditController::PaneCountForLayout( Layout::OnePlusTwo ) == 3, "PaneCountForLayout(OnePlusTwo) == 3" );
		Check( SceneEditController::PaneCountForLayout( Layout::Quad )       == 4, "PaneCountForLayout(Quad) == 4" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// P2: layout switching.
	//------------------------------------------------------------------
	void TestLayoutSwitching()
	{
		std::printf( "P2: layout switching (Single->Quad, no-op re-set, invalid int via C-ABI)...\n" );
		const std::string tmp = TempPath( "pane_layout_switch.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		using Layout = SceneEditController::ViewportLayout;

		Check( ctrl.GetViewportLayout() == Layout::Single, "starts at Single" );
		Check( ctrl.SetViewportLayout( Layout::Quad ), "SetViewportLayout(Quad) succeeds from Single" );
		Check( ctrl.GetViewportLayout() == Layout::Quad, "GetViewportLayout reports Quad" );

		Check( ctrl.SetViewportLayout( Layout::Quad ), "re-setting the SAME layout (Quad) is a no-op success" );
		Check( ctrl.GetViewportLayout() == Layout::Quad, "still Quad after the no-op re-set" );

		// Out-of-range int cast via the C-ABI: SetViewportLayout's switch
		// has no matching case for 7 / -1, so it hits the fail-closed
		// default -- false, nothing mutated (the controller method itself
		// is unreachable with an invalid enumerator from C++, so this is
		// the ONLY way to exercise that default branch).
		Check( !RISE_API_SceneEditController_SetViewportLayout( &ctrl, 7 ), "C-ABI SetViewportLayout(7) refused (out-of-range int)" );
		Check( ctrl.GetViewportLayout() == Layout::Quad, "layout unchanged (still Quad) after the refused 7" );
		Check( !RISE_API_SceneEditController_SetViewportLayout( &ctrl, -1 ), "C-ABI SetViewportLayout(-1) refused (out-of-range int)" );
		Check( ctrl.GetViewportLayout() == Layout::Quad, "layout unchanged (still Quad) after the refused -1" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// P3: primary-pane invariants.
	//------------------------------------------------------------------
	void TestPrimaryInvariants()
	{
		std::printf( "P3: primary-pane invariants (shrink fallback, hidden refusal, pane 4 always invalid)...\n" );
		const std::string tmp = TempPath( "pane_primary.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		using Layout = SceneEditController::ViewportLayout;

		Check( ctrl.GetPrimaryPane() == 0, "primary starts at pane 0" );
		Check( ctrl.SetViewportLayout( Layout::Quad ), "switch to Quad" );
		Check( ctrl.SetPrimaryPane( 3 ), "SetPrimaryPane(3) succeeds in Quad (pane 3 visible)" );
		Check( ctrl.GetPrimaryPane() == 3, "GetPrimaryPane reports 3" );

		// Shrink Quad -> Single hides pane 3, the current primary; §7.2
		// says a shrink that hides the primary falls back to pane 0.
		Check( ctrl.SetViewportLayout( Layout::Single ), "shrink to Single (hides the current primary, pane 3)" );
		Check( ctrl.GetPrimaryPane() == 0, "MONEY ASSERTION (§7.2): primary falls back to pane 0 when the shrink hides it" );

		// Pane 1 is hidden in Single (only pane 0 is visible).
		Check( !ctrl.SetPrimaryPane( 1 ), "SetPrimaryPane(1) refused in Single (pane 1 hidden)" );
		Check( ctrl.GetPrimaryPane() == 0, "primary unchanged (still 0) after the refused set" );

		// Pane 4 is out of range for EVERY layout, including Quad (max
		// valid index is 3; kViewportPaneCount == 4).
		Check( !ctrl.SetPrimaryPane( 4 ), "SetPrimaryPane(4) refused in Single (out of range)" );
		Check( ctrl.SetViewportLayout( Layout::Quad ), "switch back to Quad (all 4 panes visible)" );
		Check( !ctrl.SetPrimaryPane( 4 ), "SetPrimaryPane(4) ALSO refused in Quad -- pane 4 doesn't exist in any layout" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// P4: pane mode CRUD on panes 1-3, hidden-pane refusal/readability,
	// and config survival across a hide/reshow cycle.
	//------------------------------------------------------------------
	void TestPaneModeCrud()
	{
		std::printf( "P4: pane mode CRUD (panes 1-3) + hidden-pane refusal + config survives hide/reshow...\n" );
		const std::string tmp = TempPath( "pane_mode_crud.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		using Layout = SceneEditController::ViewportLayout;

		Check( ctrl.SetViewportLayout( Layout::Quad ), "switch to Quad so panes 1-3 are visible" );

		Check( ctrl.SetPaneRenderMode( 1, "depth" ), "SetPaneRenderMode(1, \"depth\") succeeds in Quad" );
		Check( std::string( ctrl.GetPaneRenderMode( 1 ) ) == "depth", "GetPaneRenderMode(1) reports \"depth\"" );

		Check( ctrl.SetPaneRenderMode( 2, "wireframe" ), "SetPaneRenderMode(2, \"wireframe\") succeeds in Quad" );
		Check( std::string( ctrl.GetPaneRenderMode( 2 ) ) == "wireframe", "GetPaneRenderMode(2) reports \"wireframe\"" );

		Check( !ctrl.SetPaneRenderMode( 3, "not_a_real_mode" ), "SetPaneRenderMode(3, unknown-name) refused" );
		Check( std::string( ctrl.GetPaneRenderMode( 3 ) ) == "preview", "pane 3 stays at the default \"preview\" after the refused unknown-name set" );

		Check( !ctrl.SetPaneRenderMode( 3, "objectmap" ), "SetPaneRenderMode(3, \"objectmap\") refused (non-viewport-selectable)" );
		Check( std::string( ctrl.GetPaneRenderMode( 3 ) ) == "preview", "pane 3 still \"preview\" after the refused objectmap set" );

		// Config survives hide/reshow: set pane 3's mode while visible
		// (Quad), shrink to Single (hides panes 1-3), grow back to Quad,
		// confirm the stored mode is unchanged (§7.2: "toggling 2x2 -> 1
		// -> 2x2 must not lose a setup").
		Check( ctrl.SetPaneRenderMode( 3, "facets" ), "SetPaneRenderMode(3, \"facets\") succeeds in Quad" );
		Check( std::string( ctrl.GetPaneRenderMode( 3 ) ) == "facets", "GetPaneRenderMode(3) reports \"facets\" before the hide" );
		Check( ctrl.SetViewportLayout( Layout::Single ), "shrink to Single (hides panes 1-3)" );
		Check( std::string( ctrl.GetPaneRenderMode( 3 ) ) == "facets",
			"GetPaneRenderMode(3) STILL reports \"facets\" while pane 3 is hidden (getters work on any valid index)" );
		Check( ctrl.SetViewportLayout( Layout::Quad ), "grow back to Quad" );
		Check( std::string( ctrl.GetPaneRenderMode( 3 ) ) == "facets",
			"MONEY ASSERTION (§7.2): GetPaneRenderMode(3) reports \"facets\" again after the reshow -- config survived the hide/reshow cycle" );

		// Hidden-pane SET refusal (§7.4): TwoH makes only panes 0,1
		// visible, so pane 2 is hidden even though it holds a valid
		// stored mode ("wireframe" from above) -- the SETTER refuses but
		// the GETTER still returns the stored value.
		Check( ctrl.SetViewportLayout( Layout::TwoH ), "switch to TwoH (panes 0,1 visible; 2,3 hidden)" );
		Check( !ctrl.SetPaneRenderMode( 2, "depth" ), "SetPaneRenderMode(2, ...) refused while pane 2 is hidden in TwoH (§7.4)" );
		Check( std::string( ctrl.GetPaneRenderMode( 2 ) ) == "wireframe",
			"GetPaneRenderMode(2) still returns the STORED \"wireframe\" -- the refused set did not mutate it, and the getter works on hidden panes" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// P5: pane 0 aliasing -- SetPaneRenderMode/GetPaneRenderMode(0)
	// forward to the existing single-viewport calls verbatim.
	//------------------------------------------------------------------
	void TestPaneZeroAliasing()
	{
		std::printf( "P5: pane 0 aliasing (forwards to SetViewportRenderMode/GetViewportRenderMode)...\n" );
		const std::string tmp = TempPath( "pane_zero_alias.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );   // skeleton: no interactive rasterizer

		Check( std::string( ctrl.GetPaneRenderMode( 0 ) ) == std::string( ctrl.GetViewportRenderMode() ),
			"GetPaneRenderMode(0) == GetViewportRenderMode() (alias contract)" );
		Check( std::string( ctrl.GetPaneRenderMode( 0 ) ) == "preview", "both report \"preview\" by default" );

		// Skeleton mode: SetViewportRenderMode refuses on "no interactive
		// rasterizer" BEFORE it even looks at the name (SceneEditController.cpp:
		// the `if (!mInteractiveImpl) return false;` guard precedes the
		// registry lookup) -- SetPaneRenderMode(0, ...) must forward that
		// EXACT refusal for both a registry-valid name and an unknown one.
		Check( !ctrl.SetViewportRenderMode( "depth" ), "control: SetViewportRenderMode(\"depth\") is refused in skeleton mode" );
		Check( !ctrl.SetPaneRenderMode( 0, "depth" ), "SetPaneRenderMode(0, \"depth\") forwards the SAME skeleton-mode refusal" );
		Check( !ctrl.SetPaneRenderMode( 0, "not_a_real_mode" ), "SetPaneRenderMode(0, unknown-name) is ALSO refused (forwarded, same reason)" );
		Check( std::string( ctrl.GetPaneRenderMode( 0 ) ) == "preview", "pane 0 / viewport mode unchanged by the refused calls" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// P6: vantage CRUD (named-view + scene-camera) on pane 1, plus pane
	// 0's no-op-true SceneCamera contract.
	//------------------------------------------------------------------
	void TestVantageCrud()
	{
		std::printf( "P6: pane vantage CRUD (named-view + active/named scene-camera)...\n" );
		const std::string tmp = TempPath( "pane_vantage.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		using Kind = SceneEditController::PaneVantageKind;

		// Layout FIRST: the fixture defaults to Single, where pane 1 is
		// HIDDEN and every setter on it correctly refuses (the §7.4
		// contract P4 verifies on purpose).  This scenario is about the
		// vantage machinery, so make pane 1 visible before exercising it.
		Check( ctrl.SetViewportLayout( SceneEditController::ViewportLayout::Quad ),
			"P6 setup: layout Quad so pane 1 is visible" );

		// A named view that doesn't exist yet is refused regardless of
		// whether CaptureNamedView works in skeleton mode.
		Check( !ctrl.SetPaneVantageNamedView( 1, "no_such_view" ), "SetPaneVantageNamedView refuses a nonexistent view name" );
		Check( !ctrl.SetPaneVantageSceneCameraNamed( 1, "no_such_camera" ),
			"SetPaneVantageSceneCameraNamed refuses a nonexistent camera name" );
		Check( !ctrl.SetPaneVantageSceneCameraNamed( 0, "cam" ),
			"SetPaneVantageSceneCameraNamed refuses pane 0 (secondary-pane-only contract)" );

		Check( ctrl.SetPaneVantageSceneCameraNamed( 1, "cam" ),
			"SetPaneVantageSceneCameraNamed(1, \"cam\") succeeds" );
		Kind kind = Kind::FreeFly;             // dirty seed
		String namedView( "dirty" );
		Check( ctrl.GetPaneVantage( 1, kind, namedView ),
			"GetPaneVantage(1) succeeds after the named scene-camera set" );
		Check( kind == Kind::SceneCameraNamed,
			"MONEY ASSERTION: pane 1 reports the additive SceneCameraNamed kind" );
		Check( namedView == "cam",
			"MONEY ASSERTION: pane 1 reports the bound scene-camera name" );

		// CaptureNamedView (via CaptureCurrentView) only needs a loaded
		// scene + its active camera -- SceneEditController.cpp's
		// CaptureCurrentView reads mJob.GetScene()->GetCamera() directly
		// and never touches mInteractiveImpl, so it works in skeleton
		// mode with this fixture's pinhole camera. Verified by reading
		// the impl before writing this test (no non-skeleton fallback
		// needed).
		Check( ctrl.CaptureNamedView( "testview" ), "CaptureNamedView(\"testview\") succeeds in skeleton mode (scene-camera capture, no rasterizer needed)" );

		Check( ctrl.SetPaneVantageNamedView( 1, "testview" ), "SetPaneVantageNamedView(1, \"testview\") succeeds once the view exists" );
		kind = Kind::FreeFly;                  // dirty seed
		namedView = String( "dirty" );
		Check( ctrl.GetPaneVantage( 1, kind, namedView ), "GetPaneVantage(1) succeeds after the named-view set" );
		Check( kind == Kind::NamedView, "pane 1 vantage kind is NamedView after the set" );
		Check( namedView == "testview", "pane 1 named-view name is \"testview\"" );

		Check( ctrl.SetPaneVantageSceneCamera( 1 ), "SetPaneVantageSceneCamera(1) succeeds" );
		kind = Kind::NamedView;                // dirty seed, opposite direction this time
		namedView = String( "dirty" );
		Check( ctrl.GetPaneVantage( 1, kind, namedView ), "GetPaneVantage(1) succeeds after reverting to SceneCamera" );
		Check( kind == Kind::SceneCamera, "pane 1 vantage kind is back to SceneCamera" );
		Check( namedView == "", "pane 1 named-view name is cleared on reverting to SceneCamera" );

		// Pane 0's no-op-true contract: not in free-fly, so "track the
		// scene camera" is already satisfied -- ExitFreeFly() is not even
		// called (it would return false for "not active", but that's not
		// a failure of THIS surface).
		Check( !ctrl.IsFreeFlyActive(), "pane 0 / controller starts NOT in free-fly" );
		Check( ctrl.SetPaneVantageSceneCamera( 0 ), "SetPaneVantageSceneCamera(0) succeeds (no-op-true: already tracking the scene camera)" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// P7: C-ABI wrappers -- null-controller refusal, GetPaneVantage's
	// null-out/cap==0 refusals, small-cap truncation, and a full
	// layout/primary/mode round-trip.
	//------------------------------------------------------------------
	void TestCAbiWrappers()
	{
		std::printf( "P7: C-ABI null-controller refusals + GetPaneVantage null-out/cap-0 + truncation + round-trip...\n" );

		// Null controller: every setter refuses.
		Check( !RISE_API_SceneEditController_SetViewportLayout( nullptr, 0 ), "C-ABI SetViewportLayout refuses null controller" );
		Check( !RISE_API_SceneEditController_SetPrimaryPane( nullptr, 0 ), "C-ABI SetPrimaryPane refuses null controller" );
		Check( !RISE_API_SceneEditController_SetPaneRenderMode( nullptr, 1, "depth" ), "C-ABI SetPaneRenderMode refuses null controller" );
		Check( !RISE_API_SceneEditController_SetPaneVantageSceneCamera( nullptr, 1 ), "C-ABI SetPaneVantageSceneCamera refuses null controller" );
		Check( !RISE_API_SceneEditController_SetPaneVantageSceneCameraNamed( nullptr, 1, "cam" ),
			"C-ABI SetPaneVantageSceneCameraNamed refuses null controller" );
		Check( !RISE_API_SceneEditController_SetPaneVantageNamedView( nullptr, 1, "x" ), "C-ABI SetPaneVantageNamedView refuses null controller" );

		// Null controller: getters fail closed to their documented defaults.
		Check( std::string( RISE_API_SceneEditController_GetPaneRenderMode( nullptr, 1 ) ) == "preview",
			"C-ABI GetPaneRenderMode(null) reports \"preview\" (fail-closed default)" );
		int kindSentinel = -1;
		char nameSentinelBuf[64];
		Check( !RISE_API_SceneEditController_GetPaneVantage( nullptr, 1, &kindSentinel, nameSentinelBuf, sizeof( nameSentinelBuf ) ),
			"C-ABI GetPaneVantage refuses null controller" );

		// Live controller for the rest.
		const std::string tmp = TempPath( "pane_cabi.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		// Layout FIRST (same reason as P6): pane 1 must be visible for the
		// positive-path assertions below; the later round-trip re-set of
		// Quad is then a no-op-true, which its assertion still accepts.
		Check( RISE_API_SceneEditController_SetViewportLayout( &ctrl,
			static_cast<int>( SceneEditController::ViewportLayout::Quad ) ),
			"P7 setup: layout Quad so pane 1 is visible" );

		// GetPaneVantage null-outs / cap==0 refuse even with a live controller.
		int kindOut = -1;
		char buf[64];
		Check( !RISE_API_SceneEditController_GetPaneVantage( &ctrl, 1, nullptr, buf, sizeof( buf ) ), "C-ABI GetPaneVantage refuses a null outKind" );
		Check( !RISE_API_SceneEditController_GetPaneVantage( &ctrl, 1, &kindOut, nullptr, sizeof( buf ) ), "C-ABI GetPaneVantage refuses a null outNamedView" );
		Check( !RISE_API_SceneEditController_GetPaneVantage( &ctrl, 1, &kindOut, buf, 0 ), "C-ABI GetPaneVantage refuses cap==0" );
		Check( !RISE_API_SceneEditController_SetPaneVantageSceneCameraNamed( &ctrl, 0, "cam" ),
			"C-ABI named scene-camera setter refuses pane 0" );
		Check( !RISE_API_SceneEditController_SetPaneVantageSceneCameraNamed( &ctrl, 1, nullptr ),
			"C-ABI named scene-camera setter refuses null name" );

		Check( RISE_API_SceneEditController_SetPaneVantageSceneCameraNamed( &ctrl, 1, "cam" ),
			"C-ABI SetPaneVantageSceneCameraNamed(1, \"cam\") succeeds" );
		char cameraBuf[64] = {0};
		int cameraKind = -1;
		Check( RISE_API_SceneEditController_GetPaneVantage(
				&ctrl, 1, &cameraKind, cameraBuf, sizeof( cameraBuf ) ),
			"C-ABI GetPaneVantage succeeds for a named scene-camera binding" );
		Check( cameraKind == 3,
			"MONEY ASSERTION: C-ABI preserves stable additive wire kind 3" );
		Check( std::string( cameraBuf ) == "cam",
			"MONEY ASSERTION: C-ABI round-trips the named scene-camera reference" );

		// Small-cap truncation: capture + assign a named view whose name
		// is longer than the truncated capacity, then read it back
		// through a cap=3 buffer -- RISE_API.cpp's `n + 1 < cap` copy loop
		// yields exactly 2 chars + NUL for cap=3.
		Check( ctrl.CaptureNamedView( "testview" ), "CaptureNamedView(\"testview\") succeeds (skeleton mode, scene camera only)" );
		Check( RISE_API_SceneEditController_SetPaneVantageNamedView( &ctrl, 1, "testview" ), "C-ABI SetPaneVantageNamedView(1, \"testview\") succeeds" );
		char smallBuf[3] = { 'X', 'X', 'X' };
		int smallKind = -1;
		Check( RISE_API_SceneEditController_GetPaneVantage( &ctrl, 1, &smallKind, smallBuf, 3 ), "C-ABI GetPaneVantage succeeds with cap=3" );
		Check( smallKind == static_cast<int>( SceneEditController::PaneVantageKind::NamedView ),
			"C-ABI GetPaneVantage reports NamedView kind even when the name truncates" );
		Check( smallBuf[0] == 't' && smallBuf[1] == 'e' && smallBuf[2] == '\0',
			"MONEY ASSERTION: C-ABI GetPaneVantage truncates \"testview\" to 2 chars + NUL at cap=3" );

		// Round-trip layout/primary/mode through the C wrappers.
		Check( RISE_API_SceneEditController_SetViewportLayout( &ctrl, static_cast<int>( SceneEditController::ViewportLayout::Quad ) ),
			"C-ABI SetViewportLayout(Quad) succeeds" );
		int layoutOut = -1;
		Check( RISE_API_SceneEditController_GetViewportLayout( &ctrl, &layoutOut ), "C-ABI GetViewportLayout succeeds" );
		Check( layoutOut == static_cast<int>( SceneEditController::ViewportLayout::Quad ), "C-ABI GetViewportLayout round-trips Quad" );

		Check( RISE_API_SceneEditController_SetPrimaryPane( &ctrl, 2 ), "C-ABI SetPrimaryPane(2) succeeds in Quad" );
		unsigned int primaryOut = 99;
		Check( RISE_API_SceneEditController_GetPrimaryPane( &ctrl, &primaryOut ), "C-ABI GetPrimaryPane succeeds" );
		Check( primaryOut == 2, "C-ABI GetPrimaryPane round-trips 2" );

		Check( RISE_API_SceneEditController_SetPaneRenderMode( &ctrl, 1, "normals" ), "C-ABI SetPaneRenderMode(1, \"normals\") succeeds" );
		Check( std::string( RISE_API_SceneEditController_GetPaneRenderMode( &ctrl, 1 ) ) == "normals",
			"C-ABI GetPaneRenderMode(1) round-trips \"normals\"" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// P7b: camera names are not capped by the shell's old 128-byte
	// enumeration buffers.  Core + C ABI preserve the complete identity.
	//------------------------------------------------------------------
	void TestLongSceneCameraName()
	{
		std::printf( "P7b: long named scene-camera identity is preserved...\n" );
		const std::string longName = std::string( "cam_" ) + std::string( 280, 'x' );
		std::string scene( kPlainScene );
		const std::string oldName( "name cam\n" );
		const std::size_t pos = scene.find( oldName );
		Check( pos != std::string::npos, "long-name fixture finds camera name anchor" );
		if( pos == std::string::npos ) return;
		scene.replace( pos, oldName.size(), std::string( "name " ) + longName + "\n" );

		const std::string tmp = TempPath( "pane_long_camera_name.RISEscene" );
		Job* pJob = LoadScene( scene, tmp );
		Check( pJob != nullptr, "long-name fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		Check( ctrl.SetViewportLayout( SceneEditController::ViewportLayout::TwoH ),
			"long-name fixture reveals pane 1" );
		Check( RISE_API_SceneEditController_SetPaneVantageSceneCameraNamed(
				&ctrl, 1, longName.c_str() ),
			"C-ABI binds a camera name longer than 127 bytes" );
		char outName[512] = {0};
		int outKind = -1;
		Check( RISE_API_SceneEditController_GetPaneVantage(
				&ctrl, 1, &outKind, outName, sizeof( outName ) ),
			"C-ABI reads the long named-camera binding" );
		Check( outKind == 3 && std::string( outName ) == longName,
			"MONEY ASSERTION: long camera identity round-trips without truncation" );

		pJob->release();
		std::remove( tmp.c_str() );
	}
}   // anonymous namespace

//----------------------------------------------------------------------
// P8: slice-3 display plumbing config contracts (surface dims + sinks).
// The RENDER halves (film-swap base, per-quantum sink attach) live in
// the real DoOneRenderPass and need the GUI shells / E2E to exercise --
// this scenario covers the config-layer contract only, honestly.
//----------------------------------------------------------------------
static void TestSurfaceDimsAndSinkConfig()
{
	std::printf( "P8: slice-3 surface dims + pane sink config contracts...\n" );
	const std::string tmp = TempPath( "pane_slice3.RISEscene" );
	Job* pJob = LoadScene( kPlainScene, tmp );
	Check( pJob != nullptr, "fixture loads" );
	if( !pJob ) return;
	{
		SceneEditController ctrl( *pJob, nullptr );
		Check( ctrl.SetViewportLayout( SceneEditController::ViewportLayout::TwoH ), "layout TwoH" );

		Check( ctrl.SetPaneSurfaceDims( 1, 640, 360 ), "set pane 1 surface dims" );
		Check( ctrl.SetPaneSurfaceDims( 1, 640, 360 ), "same-dims re-set is a no-op true" );
		Check( !ctrl.SetPaneSurfaceDims( 1, 640, 0 ), "half-zero dims refused (both-or-neither contract)" );
		Check( !ctrl.SetPaneSurfaceDims( 2, 320, 200 ), "hidden pane refuses dims (§7.4)" );
		Check( !ctrl.SetPaneSurfaceDims( 7, 320, 200 ), "out-of-range pane refused" );
		Check( ctrl.SetPaneSurfaceDims( 1, 0, 0 ), "0/0 resets to film dims" );

		// Sinks: valid for ANY pane 0-3 (pre-wiring for hidden panes is
		// allowed -- the GUI builds all four sinks once at startup).
		Check( ctrl.SetPaneSink( 3, nullptr ), "null sink accepted for a hidden pane (clear = no-op)" );
		Check( !ctrl.SetPaneSink( 4, nullptr ), "out-of-range pane refused for sinks" );

		// C-ABI mirrors.
		Check( !RISE_API_SceneEditController_SetPaneSurfaceDims( nullptr, 1, 64, 64 ), "C-ABI dims refuses null controller" );
		Check( RISE_API_SceneEditController_SetPaneSurfaceDims( &ctrl, 1, 64, 64 ), "C-ABI dims round-trip" );
		Check( !RISE_API_SceneEditController_SetPaneSink( nullptr, 1, nullptr ), "C-ABI sink refuses null controller" );
		Check( RISE_API_SceneEditController_SetPaneSink( &ctrl, 1, nullptr ), "C-ABI sink null-clear accepted" );

		// review-s3 P2: the pointer-half wrappers get the same null-
		// controller smokes the display-half ones above always had.
		Check( !RISE_API_SceneEditController_OnPanePointerDown( nullptr, 0, 1.0, 1.0 ), "C-ABI PanePointerDown refuses null controller" );
		Check( !RISE_API_SceneEditController_OnPanePointerMove( nullptr, 0, 1.0, 1.0 ), "C-ABI PanePointerMove refuses null controller" );
		Check( !RISE_API_SceneEditController_OnPanePointerUp( nullptr, 0, 1.0, 1.0 ), "C-ABI PanePointerUp refuses null controller" );
		Check( !RISE_API_SceneEditController_PaneEnterFreeFly( nullptr, 1 ), "C-ABI PaneEnterFreeFly refuses null controller" );
		Check( !RISE_API_SceneEditController_PaneExitFreeFly( nullptr, 1 ), "C-ABI PaneExitFreeFly refuses null controller" );
		int phaseSm = -1; unsigned int divSm = 0;
		Check( !RISE_API_SceneEditController_GetPaneRefinementStatus( nullptr, 0, &phaseSm, &divSm ), "C-ABI PaneRefinementStatus refuses null controller" );
		Check( !RISE_API_SceneEditController_GetPaneRefinementStatus( &ctrl, 0, nullptr, &divSm ), "C-ABI PaneRefinementStatus refuses null outPhase" );
		Check( !RISE_API_SceneEditController_GetPaneRefinementStatus( &ctrl, 0, &phaseSm, nullptr ), "C-ABI PaneRefinementStatus refuses null outScaleDivisor" );
		Check( RISE_API_SceneEditController_GetPaneRefinementStatus( &ctrl, 0, &phaseSm, &divSm ), "C-ABI PaneRefinementStatus round-trips" );
	}
	pJob->release();
}

int Run()
{
	std::printf( "=== ViewportPaneConfigTest ===\n" );
	TestDefaults();
	TestLayoutSwitching();
	TestPrimaryInvariants();
	TestPaneModeCrud();
	TestPaneZeroAliasing();
	TestVantageCrud();
	TestCAbiWrappers();
	TestLongSceneCameraName();
	TestSurfaceDimsAndSinkConfig();

	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_ViewportPaneConfigTest

// ============================================================================
//  Sub-suite: ViewportPoseTest (from ViewportPoseTest.cpp)
// ============================================================================
namespace Suite_ViewportPoseTest {
//////////////////////////////////////////////////////////////////////
//
//  ViewportPoseTest.cpp - Tier 2 (Direction B) foundational slice: the
//    transient free-fly ViewportPose + render-camera override
//    (docs/gui/CAMERAS_AND_VIEWS.md §5.3-5.5).
//
//    V1  Enter free-fly from the active camera: EnterFreeFlyFromActiveCamera
//        succeeds on a scene with a realizable active camera, IsFreeFlyActive
//        flips true, and GetViewportPose round-trips the active camera's
//        pose+kind.
//    V2  NON-DESTRUCTIVE (the load-bearing invariant): entering / setting /
//        exiting free-fly leaves the scene byte-identical (SerializeCst of the
//        retained Document unchanged), the active scene camera's introspection
//        snapshot unchanged, and produces NO undo entry (UndoLabel empty).
//        Free-fly is UI/session state, not a scene mutation.
//    V3  Set an explicit pose of a DIFFERENT kind (Fisheye onto a Pinhole
//        scene): SetViewportPose succeeds (a standalone override camera of the
//        pose's kind is realized) and GetViewportPose reports the new kind —
//        with the scene camera still untouched (restore is projection-faithful
//        and active-camera-independent, §3.2).
//    V4  Exit reverts (IsFreeFlyActive false, GetViewportPose false); enter on
//        a camera-less scene is refused.
//
//  Self-contained: inline native-v7 scenes, OIDN off, nullptr interactive
//  rasterizer (no render pass is started — the override wiring in
//  DoOneRenderPass is exercised by the render path, not this unit test; here
//  we prove the CONTRACT the override rests on: it never touches the scene).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int g_pass = 0, g_fail = 0;
	void Check( bool c, const std::string& what )
	{
		if( c ) { ++g_pass; std::printf( "  ok  : %s\n", what.c_str() ); }
		else    { ++g_fail; std::printf( "  FAIL: %s\n", what.c_str() ); }
	}

	std::string TempPath( const char* name )
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		return dir + name;
	}

	Job* LoadScene( const std::string& text, const std::string& path )
	{
		{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
		Job* pJob = new Job();
		if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) )
		{
			pJob->release();
			std::remove( path.c_str() );
			return nullptr;
		}
		return pJob;
	}

	std::string SerializedScene( Job& job )
	{
		const RISE::Cst::Document* doc = job.GetCstDocument();
		return doc ? RISE::Cst::SerializeCst( *doc ) : std::string();
	}

	// Capture the scene's active camera into a snapshot (for byte-untouched checks).
	bool CaptureActive( Job& job, CameraSnapshot& out )
	{
		const IScene* scene = job.GetScene();
		if( !scene ) return false;
		const ICamera* cam = scene->GetCamera();
		if( !cam ) return false;
		return CameraIntrospection::CaptureCameraSnapshot( *cam, out );
	}

	bool SameCamera( const CameraSnapshot& a, const CameraSnapshot& b )
	{
		auto eq = []( double x, double y ) { return std::fabs( x - y ) < 1e-12; };
		if( a.type != b.type ) return false;
		for( int i = 0; i < 3; ++i )
			if( !eq( a.location[i], b.location[i] ) || !eq( a.lookat[i], b.lookat[i] ) || !eq( a.up[i], b.up[i] ) )
				return false;
		return eq( a.fov, b.fov ) && eq( a.exposure, b.exposure );
	}

	const char* const kPinholeScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 32\nheight 24\n}\n\n"
		"pinhole_camera\n{\nname cam\nlocation 0 0 5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"omni_light\n{\nname lgt\npower 3.0\ncolor 1 1 1\nposition 0 3 0\n}\n";

	// Camera-less scene (renders on the built-in default camera -> GetCamera may be null).
	const char* const kNoCameraScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 32\nheight 24\n}\n\n"
		"omni_light\n{\nname lgt\npower 3.0\ncolor 1 1 1\nposition 0 3 0\n}\n";

	//------------------------------------------------------------------
	// V1 + V2: enter free-fly, round-trip the pose, and prove the scene
	// is byte-untouched (non-destructive).
	//------------------------------------------------------------------
	void TestEnterAndNonDestructive()
	{
		std::printf( "V1/V2: enter free-fly, round-trip pose, scene byte-untouched...\n" );
		const std::string tmp = TempPath( "vpose_v1.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );

		const std::string serBefore = SerializedScene( *pJob );
		CameraSnapshot camBefore;
		Check( CaptureActive( *pJob, camBefore ), "active camera captured (pre)" );

		Check( !ctrl.IsFreeFlyActive(), "free-fly inactive initially" );
		Check( ctrl.EnterFreeFlyFromActiveCamera(), "EnterFreeFlyFromActiveCamera succeeds" );
		Check( ctrl.IsFreeFlyActive(), "IsFreeFlyActive true after enter" );

		CameraSnapshot pose;
		Check( ctrl.GetViewportPose( pose ), "GetViewportPose returns a pose while active" );
		Check( SameCamera( pose, camBefore ), "pose round-trips the active camera (pose+kind)" );

		// NON-DESTRUCTIVE: the scene text and the active scene camera are unchanged,
		// and no undo entry was produced.
		Check( SerializedScene( *pJob ) == serBefore, "CST byte-identical after enter (no scene mutation)" );
		CameraSnapshot camAfter;
		Check( CaptureActive( *pJob, camAfter ), "active camera captured (post)" );
		Check( SameCamera( camAfter, camBefore ), "active scene camera byte-untouched by free-fly" );
		Check( std::string( ctrl.UndoLabel().c_str() ).empty(), "no undo entry produced (UndoLabel empty)" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// V3: set a DIFFERENT-kind pose (Fisheye) onto a Pinhole scene.
	//------------------------------------------------------------------
	void TestDifferentKindPose()
	{
		std::printf( "V3: set a Fisheye pose onto a Pinhole scene (projection-faithful, active untouched)...\n" );
		const std::string tmp = TempPath( "vpose_v3.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		const std::string serBefore = SerializedScene( *pJob );

		// Build a fisheye pose by hand (not the active camera's kind).
		CameraSnapshot fish;
		fish.type = CameraSnapshot::Fisheye;
		fish.location[0] = 1; fish.location[1] = 2; fish.location[2] = 6;
		fish.lookat[0] = 0;   fish.lookat[1] = 0;   fish.lookat[2] = 0;
		fish.up[0] = 0;       fish.up[1] = 1;       fish.up[2] = 0;
		fish.fisheyeScale = 1.0;

		Check( ctrl.SetViewportPose( fish ), "SetViewportPose(Fisheye) succeeds (standalone override realized)" );
		Check( ctrl.IsFreeFlyActive(), "free-fly active after SetViewportPose" );
		CameraSnapshot got;
		Check( ctrl.GetViewportPose( got ), "GetViewportPose after SetViewportPose" );
		Check( got.type == CameraSnapshot::Fisheye, "pose kind is Fisheye (not the Pinhole scene camera's kind)" );

		// The scene's Pinhole active camera is untouched — restore is not a scene mutation.
		Check( SerializedScene( *pJob ) == serBefore, "CST byte-identical (Fisheye pose did not mutate the scene)" );
		CameraSnapshot camAfter;
		Check( CaptureActive( *pJob, camAfter ), "active camera captured (post)" );
		Check( camAfter.type == CameraSnapshot::Pinhole, "active scene camera still Pinhole (override is view-only)" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// V4: exit reverts; enter on a camera-less scene is refused.
	//------------------------------------------------------------------
	void TestExitAndRefusal()
	{
		std::printf( "V4: exit reverts; camera-less scene refuses enter...\n" );
		const std::string tmp = TempPath( "vpose_v4.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		Check( ctrl.EnterFreeFlyFromActiveCamera(), "enter succeeds" );
		Check( ctrl.ExitFreeFly(), "ExitFreeFly returns true when active" );
		Check( !ctrl.IsFreeFlyActive(), "free-fly inactive after exit" );
		CameraSnapshot none;
		Check( !ctrl.GetViewportPose( none ), "GetViewportPose false after exit" );
		Check( !ctrl.ExitFreeFly(), "ExitFreeFly returns false when not active (honest no-op)" );

		pJob->release();
		std::remove( tmp.c_str() );

		// Camera-less scene: enter is refused (no active camera to seed the pose).
		const std::string tmp2 = TempPath( "vpose_v4b.RISEscene" );
		Job* pJob2 = LoadScene( kNoCameraScene, tmp2 );
		Check( pJob2 != nullptr, "camera-less fixture loads" );
		if( pJob2 )
		{
			SceneEditController ctrl2( *pJob2, nullptr );
			const IScene* sc = pJob2->GetScene();
			if( sc && sc->GetCamera() == nullptr )
				Check( !ctrl2.EnterFreeFlyFromActiveCamera(), "enter refused on a camera-less scene" );
			else
				Check( true, "(scene supplied a default camera; refusal case not reached — skipped)" );
			pJob2->release();
			std::remove( tmp2.c_str() );
		}
	}

	//------------------------------------------------------------------
	// V5: axis snaps — auto-enter free-fly, re-pose to an axis, preserve
	// distance, and leave the scene camera untouched.
	//------------------------------------------------------------------
	void TestAxisSnaps()
	{
		std::printf( "V5: axis snaps (auto-enter, distance-preserving, non-destructive)...\n" );
		const std::string tmp = TempPath( "vpose_v5.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );   // active cam at (0,0,5) looking at origin, dist 5
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		const std::string serBefore = SerializedScene( *pJob );
		CameraSnapshot camBefore;
		Check( CaptureActive( *pJob, camBefore ), "active camera captured (pre)" );

		// Snap +X from a NON-free-fly state -> auto-enters free-fly.
		Check( !ctrl.IsFreeFlyActive(), "not in free-fly before snap" );
		Check( ctrl.SnapViewToAxis( /*axis X*/0, /*negative*/false ), "SnapViewToAxis(+X) succeeds" );
		Check( ctrl.IsFreeFlyActive(), "free-fly auto-entered by the snap" );
		CameraSnapshot px;
		Check( ctrl.GetViewportPose( px ), "pose after +X snap" );
		auto near = []( double a, double b ) { return std::fabs( a - b ) < 1e-9; };
		Check( near( px.location[0], 5.0 ) && near( px.location[1], 0.0 ) && near( px.location[2], 0.0 ),
			"+X snap positions the eye at pivot + (dist,0,0)" );
		Check( near( px.lookat[0], 0.0 ) && near( px.lookat[1], 0.0 ) && near( px.lookat[2], 0.0 ),
			"+X snap looks at the pivot" );
		Check( near( px.up[1], 1.0 ) && near( px.up[0], 0.0 ) && near( px.up[2], 0.0 ),
			"+X snap up is world-Y" );

		// Snap +Y (top) -> up must be -Z (not parallel to the view).
		Check( ctrl.SnapViewToAxis( /*axis Y*/1, /*negative*/false ), "SnapViewToAxis(+Y) succeeds" );
		CameraSnapshot py;
		Check( ctrl.GetViewportPose( py ), "pose after +Y snap" );
		Check( near( py.location[1], 5.0 ) && near( py.location[0], 0.0 ) && near( py.location[2], 0.0 ),
			"+Y snap positions the eye at pivot + (0,dist,0)" );
		Check( near( py.up[2], -1.0 ) && near( py.up[1], 0.0 ),
			"+Y (top) snap up is -Z (not parallel to the down-axis view)" );

		// −Y (bottom) up flips to +Z.
		Check( ctrl.SnapViewToAxis( 1, /*negative*/true ), "SnapViewToAxis(-Y) succeeds" );
		CameraSnapshot ny;
		Check( ctrl.GetViewportPose( ny ), "pose after -Y snap" );
		Check( near( ny.location[1], -5.0 ), "-Y snap positions the eye at pivot + (0,-dist,0)" );
		Check( near( ny.up[2], 1.0 ), "-Y (bottom) snap up is +Z" );

		// NON-DESTRUCTIVE throughout: the scene camera + CST are untouched.
		Check( SerializedScene( *pJob ) == serBefore, "CST byte-identical after snaps (no scene mutation)" );
		CameraSnapshot camAfter;
		Check( CaptureActive( *pJob, camAfter ), "active camera captured (post)" );
		Check( SameCamera( camAfter, camBefore ), "active scene camera untouched by snaps" );

		// Bad axis is refused.
		Check( !ctrl.SnapViewToAxis( 3, false ), "SnapViewToAxis(bad axis) refused" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// V6: Home — capture, navigate away, restore.
	//------------------------------------------------------------------
	void TestHomeView()
	{
		std::printf( "V6: Home view capture + restore...\n" );
		const std::string tmp = TempPath( "vpose_v6.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		auto near = []( double a, double b ) { return std::fabs( a - b ) < 1e-9; };

		Check( !ctrl.HasHomeView(), "no home view initially" );
		Check( !ctrl.GoToHomeView(), "GoToHomeView refused when no home set" );

		// Capture the active camera (at 0,0,5) as home.
		Check( ctrl.SetHomeView(), "SetHomeView captures the active camera" );
		Check( ctrl.HasHomeView(), "HasHomeView true after capture" );

		// Navigate away (snap +X -> eye at 5,0,0).
		Check( ctrl.SnapViewToAxis( 0, false ), "snap +X (navigate away)" );
		CameraSnapshot away;
		Check( ctrl.GetViewportPose( away ) && near( away.location[0], 5.0 ), "moved to +X" );

		// Home restores the captured pose (eye back at 0,0,5).
		Check( ctrl.GoToHomeView(), "GoToHomeView restores" );
		CameraSnapshot home;
		Check( ctrl.GetViewportPose( home ), "pose after GoToHomeView" );
		Check( near( home.location[0], 0.0 ) && near( home.location[1], 0.0 ) && near( home.location[2], 5.0 ),
			"home restored the captured eye position (0,0,5)" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// V7: nav axis-ball gizmo — layout, facing, hit-test, and the
	// view-aligned-axis degenerate (looking straight down an axis must
	// still emit six nubs, not make the gizmo vanish).
	//------------------------------------------------------------------
	void TestNavGizmo()
	{
		std::printf( "V7: nav axis-ball gizmo (layout + facing + hit-test)...\n" );
		const std::string tmp = TempPath( "vpose_v7.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );   // cam (0,0,5) -> origin, up +Y (down -Z)
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		auto near = []( double a, double b ) { return std::fabs( a - b ) < 1e-6; };

		// Guard: non-positive geometry is refused, nothing drawn.
		Check( !ctrl.RefreshNavGizmo( 100, 100, 0.0, 10.0 ), "RefreshNavGizmo refuses zero ball radius" );
		Check( ctrl.NavGizmoNubCount() == 0, "no nubs after a refused refresh" );

		const double cx = 100, cy = 100, R = 40, nub = 10;
		Check( ctrl.RefreshNavGizmo( cx, cy, R, nub ), "RefreshNavGizmo succeeds on a pinhole scene" );
		Check( ctrl.NavGizmoNubCount() == 6, "six nubs (even looking straight down -Z)" );

		struct N { int axis; bool neg; double x, y, r; bool facing; };
		std::vector<N> ns;
		for( unsigned i = 0; i < ctrl.NavGizmoNubCount(); ++i ) {
			N n;
			Check( ctrl.NavGizmoNubInfo( i, n.axis, n.neg, n.x, n.y, n.r, n.facing ), "NavGizmoNubInfo in range" );
			ns.push_back( n );
		}
		{
			int a; bool ng, f; double x, y, r;
			Check( !ctrl.NavGizmoNubInfo( 6, a, ng, x, y, r, f ), "NavGizmoNubInfo out of range is false" );
		}

		// Axis coverage: two nubs per axis, exactly one + per axis.
		int axisCount[3] = { 0, 0, 0 }, posCount[3] = { 0, 0, 0 };
		for( auto& n : ns ) if( n.axis >= 0 && n.axis < 3 ) { ++axisCount[n.axis]; if( !n.neg ) ++posCount[n.axis]; }
		Check( axisCount[0] == 2 && axisCount[1] == 2 && axisCount[2] == 2, "two nubs per axis" );
		Check( posCount[0] == 1 && posCount[1] == 1 && posCount[2] == 1, "one +axis nub per axis" );

		bool within = true, radiusOK = true;
		for( auto& n : ns ) {
			const double d = std::sqrt( ( n.x - cx ) * ( n.x - cx ) + ( n.y - cy ) * ( n.y - cy ) );
			if( d > R + 1e-6 ) within = false;
			if( !near( n.r, nub ) ) radiusOK = false;
		}
		Check( within, "every nub sits within the ball radius of center" );
		Check( radiusOK, "nub radius passes through to screenRadius" );

		auto find = [&]( int axis, bool neg ) -> const N* {
			for( auto& n : ns ) if( n.axis == axis && n.neg == neg ) return &n;
			return nullptr;
		};
		const N* xp = find( 0, false );
		const N* yp = find( 1, false );
		const N* zp = find( 2, false );
		const N* zn = find( 2, true );
		Check( xp && xp->x > cx + 1.0, "+X nub is to screen-right of center" );
		Check( yp && yp->y < cy - 1.0, "+Y nub is above center (widget-Y-down)" );

		// Camera looks down -Z from +Z, so +Z points toward the viewer.
		Check( zp && zp->facing, "+Z nub faces the viewer" );
		Check( zn && !zn->facing, "-Z nub faces away" );
		// View-aligned Z axis: both nubs collapse onto the ball center.
		Check( zp && near( zp->x, cx ) && near( zp->y, cy ), "+Z nub sits at the ball center (view-aligned)" );

		// Hit-test: on the +X nub returns it; far away misses.
		if( xp ) {
			const int hit = ctrl.NavGizmoNubAt( xp->x, xp->y );
			Check( hit >= 0 && ns[hit].axis == 0 && !ns[hit].neg, "NavGizmoNubAt on +X returns the +X nub" );
		}
		Check( ctrl.NavGizmoNubAt( 10000, 10000 ) == -1, "NavGizmoNubAt far away misses" );
		// At the center both Z nubs overlap; the FRONT-facing (+Z) one wins.
		const int cHit = ctrl.NavGizmoNubAt( cx, cy );
		Check( cHit >= 0 && ns[cHit].axis == 2 && !ns[cHit].neg, "center hit returns the front-facing +Z nub" );

		pJob->release();
		std::remove( tmp.c_str() );
	}
	//------------------------------------------------------------------
	// V8: B3 fly-then-stamp — stamping the free-fly pose adds a NEW named
	// scene camera with the pose's framing, mutates the scene by exactly
	// that add, leaves the active camera untouched, and is refused when
	// there's no transient pose to stamp.
	//------------------------------------------------------------------
	void TestStampView()
	{
		std::printf( "V8: B3 fly-then-stamp (adds a camera from the pose, non-destructive to active)...\n" );
		const std::string tmp = TempPath( "vpose_v8.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );   // active cam (0,0,5) -> origin, dist 5
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		auto near = []( double a, double b ) { return std::fabs( a - b ) < 1e-6; };

		// Refused before any free-fly (nothing transient to stamp).
		char buf0[64] = { 'x', 0 };
		Check( !ctrl.StampViewToNewCamera( "view_cam", buf0, sizeof(buf0) ), "stamp refused with no free-fly pose" );
		Check( buf0[0] == '\0', "outName cleared on refusal" );

		// Fly: snap +X -> pose eye at (5,0,0) looking at origin.
		Check( ctrl.SnapViewToAxis( 0, false ), "snap +X (fly)" );
		CameraSnapshot pose;
		Check( ctrl.GetViewportPose( pose ) && near( pose.location[0], 5.0 ), "pose eye at +X" );

		const std::string serBefore = SerializedScene( *pJob );
		CameraSnapshot activeBefore;
		Check( CaptureActive( *pJob, activeBefore ), "active camera captured (pre-stamp)" );

		// Stamp -> a new named camera.
		char name[64] = { 0 };
		Check( ctrl.StampViewToNewCamera( "view_cam", name, sizeof(name) ), "StampViewToNewCamera succeeds while free-flying" );
		Check( name[0] != '\0', "outName filled with the chosen camera name" );

		// The new camera exists and carries the pose's framing.
		const IScene* scene = pJob->GetScene();
		const ICameraManager* cams = scene ? scene->GetCameras() : nullptr;
		const ICamera* stamped = cams ? cams->GetItem( name ) : nullptr;
		Check( stamped != nullptr, "the stamped camera is registered under its name" );
		if( stamped ) {
			CameraSnapshot got;
			Check( CameraIntrospection::CaptureCameraSnapshot( *stamped, got ), "stamped camera introspects" );
			Check( near( got.location[0], 5.0 ) && near( got.location[1], 0.0 ) && near( got.location[2], 0.0 ),
				"stamped camera eye matches the free-fly pose (5,0,0)" );
			Check( near( got.lookat[0], 0.0 ) && near( got.lookat[1], 0.0 ) && near( got.lookat[2], 0.0 ),
				"stamped camera looks at the pose pivot (origin)" );
		}

		// The scene CHANGED (a camera chunk was added) and names the new camera.
		const std::string serAfter = SerializedScene( *pJob );
		Check( serAfter != serBefore, "stamp mutated the scene (a camera was added)" );
		Check( serAfter.find( name ) != std::string::npos, "the new camera name appears in the serialized scene" );

		// Stamp PROMOTES the flown view: the new camera becomes the active
		// scene camera (the AddCamera convention — SceneEditor.cpp:2453 — so a
		// subsequent production render uses the stamped view; undo restores the
		// prior active).  This is the point of fly-then-stamp: commit the cheap
		// exploration into the camera the final render will use.
		CameraSnapshot activeAfter;
		Check( CaptureActive( *pJob, activeAfter ), "active camera captured (post-stamp)" );
		Check( !SameCamera( activeAfter, activeBefore ), "stamp promoted a NEW active camera (differs from the original)" );
		Check( near( activeAfter.location[0], 5.0 ) && near( activeAfter.location[1], 0.0 ) && near( activeAfter.location[2], 0.0 ),
			"the stamped view is now the active camera (eye at 5,0,0)" );

		pJob->release();
		std::remove( tmp.c_str() );
	}
	//------------------------------------------------------------------
	// V9: B1 Named Views — capture / restore (non-destructive) / update /
	// delete / promote-to-camera, all session state until an explicit promote.
	//------------------------------------------------------------------
	void TestNamedViews()
	{
		std::printf( "V9: B1 Named Views (capture/restore/update/delete/promote)...\n" );
		const std::string tmp = TempPath( "vpose_v9.RISEscene" );
		Job* pJob = LoadScene( kPinholeScene, tmp );   // active cam (0,0,5) -> origin
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );
		auto near = []( double a, double b ) { return std::fabs( a - b ) < 1e-6; };

		Check( ctrl.NamedViewCount() == 0, "no named views initially" );
		Check( !ctrl.RestoreNamedView( 0 ), "restore bad index refused" );
		Check( !ctrl.DeleteNamedView( 0 ), "delete bad index refused" );
		Check( !ctrl.UpdateNamedView( 0 ), "update bad index refused" );

		// The bridge name ABI has a fixed 256-byte output buffer.  The core
		// must reject an overlong capture rather than leave an invisible slot
		// that shifts every later UI action to the wrong named view.
		const std::string maxViewName( 255, 'm' );
		Check( ctrl.CaptureNamedView( String( maxViewName.c_str() ) ), "capture accepts a 255-byte view name" );
		char maxNm[256] = { 0 };
		Check( ctrl.NamedViewName( 0, maxNm, sizeof(maxNm) ) && std::string( maxNm ) == maxViewName,
			"maximum-length view name round-trips through the bridge-sized buffer" );
		char maxPromotedA[256] = { 0 };
		char maxPromotedB[256] = { 0 };
		Check( ctrl.PromoteNamedViewToCamera( 0, maxViewName.c_str(), maxPromotedA, sizeof(maxPromotedA) ),
			"first promotion of a maximum-length view name succeeds" );
		Check( ctrl.PromoteNamedViewToCamera( 0, maxViewName.c_str(), maxPromotedB, sizeof(maxPromotedB) ),
			"second promotion of a maximum-length view name deduplicates" );
		Check( std::string( maxPromotedA ) != std::string( maxPromotedB ) &&
			std::string( maxPromotedA ).size() <= 255 && std::string( maxPromotedB ).size() <= 255,
			"maximum-length promotion names stay distinct and bridge-addressable" );
		const std::string tooLongViewName( 256, 'm' );
		Check( !ctrl.CaptureNamedView( String( tooLongViewName.c_str() ) ), "capture rejects a 256-byte view name" );
		Check( ctrl.NamedViewCount() == 1, "overlong capture created no hidden named-view slot" );
		Check( ctrl.DeleteNamedView( 0 ), "delete maximum-length test view" );
		Check( ctrl.NamedViewCount() == 0, "maximum-length test cleanup restored an empty store" );

		// Capture the active-camera view (not free-flying yet -> parks + captures active).
		Check( ctrl.CaptureNamedView( "front" ), "capture 'front' (from active camera)" );
		Check( ctrl.NamedViewCount() == 1, "one named view" );
		Check( !ctrl.IsFreeFlyActive(), "capturing a view did NOT enter free-fly" );

		char nm[64] = { 0 };
		Check( ctrl.NamedViewName( 0, nm, sizeof(nm) ) && std::string(nm) == "front", "view 0 name is 'front'" );
		char tiny[2] = { 0 };
		Check( !ctrl.NamedViewName( 0, tiny, sizeof(tiny) ), "NamedViewName refuses a too-small buffer" );
		Check( !ctrl.NamedViewName( 5, nm, sizeof(nm) ), "NamedViewName bad index refused" );

		// Fly to +X and capture a second view.
		Check( ctrl.SnapViewToAxis( 0, false ), "snap +X (fly)" );
		Check( ctrl.CaptureNamedView( "side" ), "capture 'side' (from the free-fly pose)" );
		Check( ctrl.NamedViewCount() == 2, "two named views" );

		// Restore is NON-DESTRUCTIVE: lands in the ViewportPose, no scene write.
		const std::string serBefore = SerializedScene( *pJob );
		Check( ctrl.RestoreNamedView( 0 ), "restore 'front'" );
		CameraSnapshot p0;
		Check( ctrl.GetViewportPose( p0 ), "pose after restoring 'front'" );
		Check( near( p0.location[0], 0.0 ) && near( p0.location[1], 0.0 ) && near( p0.location[2], 5.0 ),
			"'front' restored the active-camera framing (0,0,5)" );
		Check( ctrl.RestoreNamedView( 1 ), "restore 'side'" );
		CameraSnapshot p1;
		Check( ctrl.GetViewportPose( p1 ) && near( p1.location[0], 5.0 ), "'side' restored the +X framing (5,0,0)" );
		Check( SerializedScene( *pJob ) == serBefore, "restore mutated NO scene state (CST byte-identical)" );

		// Update 'front' while looking down +X -> its pose becomes +X.
		Check( ctrl.UpdateNamedView( 0 ), "update 'front' to the current (+X) view" );
		Check( ctrl.RestoreNamedView( 0 ), "restore updated 'front'" );
		CameraSnapshot p0b;
		Check( ctrl.GetViewportPose( p0b ) && near( p0b.location[0], 5.0 ), "'front' now restores +X after update" );

		// Promote 'side' (idx 1) to a NEW scene camera — the only scene write.
		CameraSnapshot activeBefore;
		Check( CaptureActive( *pJob, activeBefore ), "active captured (pre-promote)" );
		char camName[64] = { 0 };
		Check( ctrl.PromoteNamedViewToCamera( 1, "from } view", camName, sizeof(camName) ), "promote 'side' to a camera" );
		Check( camName[0] != '\0', "promote returns the new camera name" );
		Check( std::string( camName ).find_first_of( " \t\r\n#{}" ) == std::string::npos,
			"promote canonicalizes a UI label into a CST-safe camera identifier" );
		const IScene* scene = pJob->GetScene();
		const ICameraManager* cams = scene ? scene->GetCameras() : nullptr;
		const ICamera* promoted = cams ? cams->GetItem( camName ) : nullptr;
		Check( promoted != nullptr, "promoted camera is registered" );
		if( promoted ) {
			CameraSnapshot got;
			Check( CameraIntrospection::CaptureCameraSnapshot( *promoted, got ), "promoted camera introspects" );
			Check( near( got.location[0], 5.0 ), "promoted camera carries the view's +X framing" );
		}
		Check( SerializedScene( *pJob ) != serBefore, "promote mutated the scene (a camera was added)" );
		const std::string persisted = SerializedScene( *pJob );
		const std::string reloadPath = TempPath( "vpose_v9_promoted_name.RISEscene" );
		Job* reloaded = LoadScene( persisted, reloadPath );
		Check( reloaded != nullptr, "promoted camera scene reloads after a punctuation-bearing label" );
		if( reloaded ) {
			const IScene* reloadedScene = reloaded->GetScene();
			const ICameraManager* reloadedCams = reloadedScene ? reloadedScene->GetCameras() : nullptr;
			Check( reloadedCams && reloadedCams->GetItem( camName ),
				"promoted camera survives reload under its canonical identifier" );
			reloaded->release();
		}
		std::remove( reloadPath.c_str() );
		Check( !ctrl.PromoteNamedViewToCamera( 9, "bad", camName, sizeof(camName) ), "promote bad index refused" );

		// Delete 'front'.
		Check( ctrl.DeleteNamedView( 0 ), "delete 'front'" );
		Check( ctrl.NamedViewCount() == 1, "one named view after delete" );
		Check( ctrl.NamedViewName( 0, nm, sizeof(nm) ) && std::string(nm) == "side", "remaining view is 'side'" );

		pJob->release();
		std::remove( tmp.c_str() );
	}
}   // anonymous namespace

int Run()
{
	std::printf( "=== ViewportPoseTest ===\n" );
	TestEnterAndNonDestructive();
	TestDifferentKindPose();
	TestExitAndRefusal();
	TestAxisSnaps();
	TestHomeView();
	TestNavGizmo();
	TestStampView();
	TestNamedViews();

	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_ViewportPoseTest

// ============================================================================
//  Sub-suite: ViewportRenderModeTest (from ViewportRenderModeTest.cpp)
// ============================================================================
namespace Suite_ViewportRenderModeTest {
//////////////////////////////////////////////////////////////////////
//
//  ViewportRenderModeTest.cpp - GUI render modes P1+P2a (docs/gui/RENDER_MODES.md
//    §5, §6): the shared ViewportRenderMode registry, the ephemeral view-mode
//    caster factory, InteractivePelRasterizer::SetViewModeCaster's caster-
//    swap mechanics, SceneEditController::{Set,Get}ViewportRenderMode, and
//    the C-ABI surface (registry accessors + the two controller wrappers),
//    PLUS the P2a BeautyVariant pipeline (CreateBeautyVariantPipeline,
//    IsBeautyVariantMode, the registry's variant* fields + wantsDenoise
//    C-ABI, and the controller's mVariantRasterizer install/leave +
//    preview-scale pin lifecycle).
//
//    R1  Registry enumeration: count >= 6, names unique, index 0 is
//        "preview" and viewportSelectable, "objectmap" present but NOT
//        viewportSelectable.
//    R2  FindViewportRenderModeByName round-trips every registry name
//        (name -> mode -> FindViewportRenderModeInfo -> same name) and
//        rejects an unknown name / null.
//    R3  CreateInteractiveViewModeCaster succeeds for the four data modes
//        (Normals/Depth/Facets/Wireframe) and fails for Preview/ObjectMap
//        (own factories -- see the header doc).
//    R4  C-ABI registry enumeration (RISE_API_GetViewportRenderModeCount /
//        RISE_API_GetViewportRenderModeInfo) matches the core registry 1:1,
//        plus null-safety on the controller wrappers.
//    R5  InteractivePelRasterizer::SetViewModeCaster install / switch /
//        restore does not leak or over-release -- proven via refcount()
//        on every caster involved (the material-preview pipeline's own
//        preview caster, and two distinct view-mode casters).
//    R6  SceneEditController::SetViewportRenderMode in SKELETON mode (null
//        interactive rasterizer) refuses rather than crashing; the getter
//        still reports the "preview" default.
//    R7  SceneEditController end-to-end with a REAL interactive rasterizer:
//        unknown / non-selectable ("objectmap") refusals, a successful
//        switch, same-mode no-op, direct mode-to-mode switching, and
//        restoring "preview".
//    R8  A whole-scene re-derive (scene_variant switch, which calls
//        RebindEditorToJob) resets an active view mode back to "preview" --
//        the ratified "every scene load/reload opens in preview" rule.
//    R9  X-ray axis (docs/gui/RENDER_MODES.md "X-ray axis"), DEFAULT OFF:
//        SceneEditController::{Set,Get}ViewportXray in
//        skeleton mode (refuses; getter still reports the FALSE default),
//        live round-trip (applies immediately with NO caster rebuild --
//        including while "preview" is active, stamping the studio preview
//        caster itself -- survives a mode switch), the C-ABI wrappers, and
//        reset-to-FALSE (the default) alongside the mode reset on a
//        whole-scene re-derive.
//    R10 External review P2: SetViewportRenderMode / SetViewportXray
//        reset a QUEUED polish pass (PolishState::FinalRegularRunning,
//        reached synchronously via a camera-orbit gesture's OnPointerUp
//        -- no render thread ever started) rather than leaving it stale
//        for the next pass to run as a 4-SPP polish of the NEW mode/
//        x-ray state.  Observed via the public GetRefinementStatus()
//        (Polishing -> Idle across the switch).
//    R11 P2a registry rows: deep_reflect/direct carry consistent
//        variant* fields (nonzero, casterFactory=false, viewportSelectable=
//        true, wantsDenoise=true), IsBeautyVariantMode agrees, and every
//        P1 (non-variant) row's variant* fields are all zero.
//    R12 P2a CreateBeautyVariantPipeline succeeds for deep_reflect/direct
//        (rasterizer + caster both non-null, caster is a plain RayCaster
//        not InteractiveMaterialPreviewRayCaster/InteractiveViewModeRayCaster)
//        and refuses for every non-variant mode (Preview/ObjectMap/the four
//        P1 data modes), out-params zeroed on refusal.
//    R13 P2a RISE_API_GetViewportRenderModeWantsDenoise matches the core
//        registry 1:1, plus out-of-range/null-out refusal.
//    R14 P2a controller lifecycle: skeleton mode refuses a variant-mode
//        switch; live mode reaches deep_reflect/direct (GetViewportRenderMode
//        echoes the name) and the preview-scale divisor PINS to the mode's
//        variantScaleDivisor -- surviving a gesture (OnPointerDown/Up) that
//        would otherwise reset it -- then UNPINS (a gesture's reset takes
//        effect again) after switching to a non-variant mode.  ALSO (P2
//        review fix): the divisor is restored to kPreviewScaleMin
//        IMMEDIATELY on leaving a variant mode, with no gesture required --
//        both via SetViewportRenderMode's exit branch (R14) and via
//        RebindEditorToJob's whole-scene re-derive reset (R8).
//    R15 P3 review fix: RISE_API_GetViewportRenderModeIsVariant matches
//        IsBeautyVariantMode 1:1 per registry row, plus out-of-range/
//        null-out refusal -- the C-ABI the viewport x-ray toggle's
//        disable-under-a-variant-mode logic (both GUIs) reads.
//    R16 review-p2b P1-a fix: PathTracingIntegrator's clay-state
//        (pClayPainter/pClayBRDF/pClaySPF) refcount discipline -- a direct
//        refcount( ) proof of the LambertianBRDF/LambertianSPF addref
//        contract the fix relies on, plus a 64-cycle construct/destroy
//        stress loop over a real `pathtracing_pel_rasterizer` load.
//    R17 review-p2b P1-b fix: CreateBeautyVariantPipeline's new
//        `pDefaultShader` parameter is actually wired onto the caster
//        (RayCaster::SelectShader returns it by address for a no-per-
//        object-shader hit); omitting it falls back to a REAL owned
//        default (BeautyVariantDefaultShader -- a different object
//        identity, but genuine path-tracing transport, not a black
//        placeholder -- review-p3 P2-d doc fix).
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

namespace
{
	int g_pass = 0, g_fail = 0;
	void Check( bool c, const std::string& what )
	{
		if( c ) { ++g_pass; std::printf( "  ok  : %s\n", what.c_str() ); }
		else    { ++g_fail; std::printf( "  FAIL: %s\n", what.c_str() ); }
	}

	std::string TempPath( const char* name )
	{
		std::string dir = RISE::TestSupport::ScratchBaseDir();
		if( !dir.empty() && dir.back() != '/' ) dir += '/';
		return dir + name;
	}

	Job* LoadScene( const std::string& text, const std::string& path )
	{
		{ std::ofstream o( path.c_str(), std::ios::binary ); o << text; }
		Job* pJob = new Job();
		if( !pJob->LoadAsciiSceneViaCst( path.c_str() ) )
		{
			pJob->release();
			std::remove( path.c_str() );
			return nullptr;
		}
		return pJob;
	}

	const char* const kPlainScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 32\nheight 24\n}\n\n"
		"pinhole_camera\n{\nname cam\nlocation 0 0 5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\nname white\ncolor 0.8 0.8 0.8\n}\n\n"
		"lambertian_material\n{\nname m\nreflectance white\n}\n\n"
		"sphere_geometry\n{\nname s\nradius 1\n}\n"
		"standard_object\n{\nname obj\ngeometry s\nmaterial m\n}\n"
		"omni_light\n{\nname lgt\npower 3.0\ncolor 1 1 1\nposition 0 3 0\n}\n";

	// Same as above, plus a `night` scene_variant that overrides the
	// material's reflectance -- material chunks are the ones that carry
	// the `variant` tag (ChunkParserRegistry.cpp AddVariantTagParam), so
	// this mirrors SceneEditorSceneVariantTest.cpp's fixture shape (a
	// `night`-tagged override of `m`) rather than tagging the light.
	const char* const kVariantScene =
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\nname global\nshaderop DefaultPathTracing\n}\n\n"
		"pathtracing_pel_rasterizer\n{\nsamples 8\npixel_filter box\noidn_denoise false\n}\n\n"
		"film\n{\nwidth 32\nheight 24\n}\n\n"
		"pinhole_camera\n{\nname cam\nlocation 0 0 5\nlookat 0 0 0\nup 0 1 0\nfov 40.0\n}\n\n"
		"uniformcolor_painter\n{\nname white\ncolor 0.8 0.8 0.8\n}\n\n"
		"uniformcolor_painter\n{\nname black\ncolor 0.02 0.02 0.02\n}\n\n"
		"lambertian_material\n{\nname m\nreflectance white\n}\n"
		"lambertian_material\n{\nname m\nvariant night\nreflectance black\n}\n\n"
		"sphere_geometry\n{\nname s\nradius 1\n}\n"
		"standard_object\n{\nname obj\ngeometry s\nmaterial m\n}\n"
		"omni_light\n{\nname lgt\npower 3.0\ncolor 1 1 1\nposition 0 3 0\n}\n"
		"scene_variant\n{\nname night\n}\n";

	//------------------------------------------------------------------
	// R1: registry enumeration.
	//------------------------------------------------------------------
	void TestRegistryEnumeration()
	{
		std::printf( "R1: registry enumeration...\n" );
		unsigned int count = 0;
		const ViewportRenderModeInfo* modes = GetViewportRenderModes( count );
		Check( modes != nullptr, "registry pointer non-null" );
		Check( count >= 6, "at least the 6 P1 modes are registered" );

		Check( count > 0 && std::string( modes[0].name ) == "preview", "index 0 is \"preview\"" );
		Check( count > 0 && modes[0].viewportSelectable, "\"preview\" is viewport-selectable" );

		std::set<std::string> names;
		bool sawObjectMap = false, objectMapSelectable = true;
		for( unsigned int i = 0; i < count; ++i )
		{
			Check( modes[i].name != nullptr && modes[i].name[0] != '\0', "every entry has a non-empty name" );
			names.insert( modes[i].name );
			if( std::string( modes[i].name ) == "objectmap" )
			{
				sawObjectMap = true;
				objectMapSelectable = modes[i].viewportSelectable;
			}
		}
		Check( names.size() == count, "every registry name is unique" );
		Check( sawObjectMap, "\"objectmap\" is registered" );
		Check( !objectMapSelectable, "\"objectmap\" is NOT viewport-selectable (own palette-lifecycle pipeline)" );
	}

	//------------------------------------------------------------------
	// R2: FindViewportRenderModeByName round-trips every name; rejects junk.
	//------------------------------------------------------------------
	void TestFindByName()
	{
		std::printf( "R2: FindViewportRenderModeByName round-trip...\n" );
		unsigned int count = 0;
		const ViewportRenderModeInfo* modes = GetViewportRenderModes( count );
		for( unsigned int i = 0; i < count; ++i )
		{
			const ViewportRenderModeInfo* byName = FindViewportRenderModeByName( modes[i].name );
			Check( byName == &modes[i], "FindViewportRenderModeByName finds the SAME registry entry" );
			const ViewportRenderModeInfo* byMode = FindViewportRenderModeInfo( modes[i].mode );
			Check( byMode == &modes[i], "FindViewportRenderModeInfo round-trips the same entry via the enum" );
		}
		Check( FindViewportRenderModeByName( "nonsense" ) == nullptr, "unknown name rejected" );
		Check( FindViewportRenderModeByName( nullptr ) == nullptr, "null name rejected" );
		Check( FindViewportRenderModeByName( "" ) == nullptr, "empty name rejected" );
	}

	//------------------------------------------------------------------
	// R3: CreateInteractiveViewModeCaster succeeds for the 4 data modes,
	// fails for Preview / ObjectMap.
	//------------------------------------------------------------------
	void TestCasterFactory()
	{
		std::printf( "R3: CreateInteractiveViewModeCaster success/failure per mode...\n" );
		const ViewportRenderMode dataModes[4] = {
			ViewportRenderMode::Normals, ViewportRenderMode::Depth,
			ViewportRenderMode::Facets,  ViewportRenderMode::Wireframe
		};
		for( unsigned int i = 0; i < 4; ++i )
		{
			IRayCaster* caster = nullptr;
			Check( CreateInteractiveViewModeCaster( dataModes[i], &caster ), "data mode caster factory succeeds" );
			Check( caster != nullptr, "data mode caster is non-null" );
			if( caster ) caster->release();
		}

		IRayCaster* previewCaster = reinterpret_cast<IRayCaster*>( 1 );   // sentinel to prove it's zeroed
		Check( !CreateInteractiveViewModeCaster( ViewportRenderMode::Preview, &previewCaster ), "Preview refused (restore the platform casters instead)" );
		Check( previewCaster == nullptr, "out-param zeroed on refusal (Preview)" );

		IRayCaster* objectMapCaster = reinterpret_cast<IRayCaster*>( 1 );
		Check( !CreateInteractiveViewModeCaster( ViewportRenderMode::ObjectMap, &objectMapCaster ), "ObjectMap refused (own palette-lifecycle factory)" );
		Check( objectMapCaster == nullptr, "out-param zeroed on refusal (ObjectMap)" );
	}

	//------------------------------------------------------------------
	// R4: C-ABI registry enumeration matches the core registry 1:1, plus
	// null-safety on the controller wrappers.
	//------------------------------------------------------------------
	void TestCAbi()
	{
		std::printf( "R4: C-ABI registry + controller-wrapper null-safety...\n" );
		unsigned int coreCount = 0;
		const ViewportRenderModeInfo* modes = GetViewportRenderModes( coreCount );

		const unsigned int abiCount = RISE_API_GetViewportRenderModeCount();
		Check( abiCount == coreCount, "RISE_API_GetViewportRenderModeCount matches the core registry" );

		for( unsigned int i = 0; i < coreCount; ++i )
		{
			const char* name = nullptr; const char* title = nullptr;
			const char* question = nullptr; bool selectable = !modes[i].viewportSelectable;
			Check( RISE_API_GetViewportRenderModeInfo( i, &name, &title, &question, &selectable ),
				"RISE_API_GetViewportRenderModeInfo succeeds in range" );
			Check( name == modes[i].name, "name pointer matches the static registry string" );
			Check( title == modes[i].title, "title pointer matches the static registry string" );
			Check( question == modes[i].question, "question pointer matches the static registry string" );
			Check( selectable == modes[i].viewportSelectable, "viewportSelectable matches" );
		}

		// Bad index: refused, outputs untouched.
		const char* sentinelName = reinterpret_cast<const char*>( 1 );
		bool sentinelSel = true;
		Check( !RISE_API_GetViewportRenderModeInfo( coreCount, &sentinelName, nullptr, nullptr, &sentinelSel ),
			"out-of-range index refused" );
		Check( sentinelName == reinterpret_cast<const char*>( 1 ) && sentinelSel == true,
			"out-parameters untouched on refusal" );
		// Nullable out-parameters: passing all-null must not crash.
		Check( RISE_API_GetViewportRenderModeInfo( 0, nullptr, nullptr, nullptr, nullptr ),
			"all-null out-parameters accepted (nullable-tolerant)" );

		// Controller wrappers on a null controller.
		Check( !RISE_API_SceneEditController_SetViewportRenderMode( nullptr, "depth" ), "Set wrapper refuses null controller" );
		Check( std::string( RISE_API_SceneEditController_GetViewportRenderMode( nullptr ) ) == "preview",
			"Get wrapper reports \"preview\" on a null controller" );

		// X-ray axis C-ABI wrappers on a null controller.
		Check( !RISE_API_SceneEditController_SetViewportXray( nullptr, true ), "xray Set wrapper refuses null controller" );
		bool xraySentinel = true;
		Check( !RISE_API_SceneEditController_GetViewportXray( nullptr, &xraySentinel ), "xray Get wrapper refuses null controller" );
		Check( xraySentinel == true, "xray Get wrapper leaves *out untouched on refusal" );
		Check( !RISE_API_SceneEditController_GetViewportXray( nullptr, nullptr ), "xray Get wrapper refuses null out-param too" );
	}

	//------------------------------------------------------------------
	// R5: InteractivePelRasterizer::SetViewModeCaster install / switch /
	// restore leaks nothing and over-releases nothing (refcount-proven).
	//------------------------------------------------------------------
	void TestSetViewModeCasterRefcounting()
	{
		std::printf( "R5: InteractivePelRasterizer::SetViewModeCaster refcount discipline...\n" );

		IRasterizer* pRasterizer = nullptr;
		IRayCaster*  pPreview    = nullptr;
		IRayCaster*  pPolish     = nullptr;
		Check( CreateInteractiveMaterialPreviewPipeline( &pRasterizer, &pPreview, &pPolish ),
			"material preview pipeline builds" );
		if( !pRasterizer || !pPreview || !pPolish )
		{
			if( pRasterizer ) pRasterizer->release();
			if( pPreview )    pPreview->release();
			if( pPolish )     pPolish->release();
			return;
		}

		InteractivePelRasterizer* impl = dynamic_cast<InteractivePelRasterizer*>( pRasterizer );
		Check( impl != nullptr, "rasterizer downcasts to InteractivePelRasterizer" );
		Check( pPreview->refcount() == 2, "preview caster refcount == 2 right after the factory (factory ref + rasterizer ref)" );
		Check( !( impl && impl->HasViewModeCaster() ), "no view mode installed initially" );

		IRayCaster* viewA = nullptr;
		Check( CreateInteractiveViewModeCaster( ViewportRenderMode::Depth, &viewA ), "depth caster builds" );
		IRayCaster* viewB = nullptr;
		Check( CreateInteractiveViewModeCaster( ViewportRenderMode::Normals, &viewB ), "normals caster builds" );
		Check( viewA && viewA->refcount() == 1, "fresh viewA refcount == 1 (factory ref only)" );
		Check( viewB && viewB->refcount() == 1, "fresh viewB refcount == 1 (factory ref only)" );

		if( impl && viewA && viewB )
		{
			impl->SetViewModeCaster( viewA );
			Check( impl->HasViewModeCaster(), "HasViewModeCaster true after install" );
			Check( viewA->refcount() == 2, "viewA addref'd by install (factory ref + rasterizer ref)" );
			Check( pPreview->refcount() == 2, "preview caster's refcount untouched by install (transferred, not released)" );

			// Direct mode-to-mode switch (no explicit clear in between).
			impl->SetViewModeCaster( viewB );
			Check( impl->HasViewModeCaster(), "still installed after a direct switch" );
			Check( viewA->refcount() == 1, "viewA released back to factory-ref-only after the switch" );
			Check( viewB->refcount() == 2, "viewB addref'd by the switch" );

			// Restore.
			impl->SetViewModeCaster( nullptr );
			Check( !impl->HasViewModeCaster(), "HasViewModeCaster false after restore" );
			Check( viewB->refcount() == 1, "viewB released back to factory-ref-only after restore" );
			Check( pPreview->refcount() == 2, "preview caster refcount restored to 2 (factory ref + rasterizer ref)" );

			// Clearing again is a documented no-op.
			impl->SetViewModeCaster( nullptr );
			Check( !impl->HasViewModeCaster(), "double-clear stays a no-op" );
			Check( pPreview->refcount() == 2, "double-clear doesn't touch the preview caster's refcount" );
		}

		safe_release( viewA );
		safe_release( viewB );
		pRasterizer->release();
		Check( pPreview->refcount() == 1, "rasterizer teardown released its preview-caster ref (only our local ref remains)" );
		Check( pPolish->refcount() == 1, "rasterizer teardown released its polish-caster ref (only our local ref remains)" );
		pPreview->release();
		pPolish->release();
	}

	//------------------------------------------------------------------
	// R6: SceneEditController in SKELETON mode (no interactive rasterizer).
	//------------------------------------------------------------------
	void TestSkeletonMode()
	{
		std::printf( "R6: SceneEditController::SetViewportRenderMode in skeleton mode...\n" );
		const std::string tmp = TempPath( "vrm_r6.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) return;

		SceneEditController ctrl( *pJob, nullptr );   // skeleton: no interactive rasterizer
		Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "GetViewportRenderMode reports \"preview\" by default" );
		Check( !ctrl.SetViewportRenderMode( "depth" ), "SetViewportRenderMode refused in skeleton mode (a valid name)" );
		Check( !ctrl.SetViewportRenderMode( "nonsense" ), "SetViewportRenderMode also refused for an unknown name" );
		Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "mode stays \"preview\" after refused calls" );

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// R7: end-to-end with a REAL interactive rasterizer.
	//------------------------------------------------------------------
	void TestLiveModeSwitching()
	{
		std::printf( "R7: SceneEditController::SetViewportRenderMode end-to-end...\n" );
		const std::string tmp = TempPath( "vrm_r7.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "fixture loads" );
		if( !pJob ) { return; }

		IRasterizer* pRasterizer = nullptr;
		IRayCaster*  pPreview    = nullptr;
		IRayCaster*  pPolish     = nullptr;
		Check( CreateInteractiveMaterialPreviewPipeline( &pRasterizer, &pPreview, &pPolish ), "pipeline builds" );
		if( !pRasterizer ) { pJob->release(); std::remove( tmp.c_str() ); return; }

		{
			SceneEditController ctrl( *pJob, pRasterizer );

			Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "starts at \"preview\"" );
			Check( !ctrl.SetViewportRenderMode( "nonsense" ), "unknown name refused" );
			Check( !ctrl.SetViewportRenderMode( "objectmap" ), "non-viewport-selectable name refused" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "still \"preview\" after refused calls" );

			Check( ctrl.SetViewportRenderMode( "depth" ), "switch to \"depth\" succeeds" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "depth", "GetViewportRenderMode reports \"depth\"" );

			// Same-mode call is a no-op that still reports success.
			Check( ctrl.SetViewportRenderMode( "depth" ), "re-setting the SAME mode succeeds (no-op)" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "depth", "still \"depth\" after the no-op call" );

			// Direct mode-to-mode switch.
			Check( ctrl.SetViewportRenderMode( "normals" ), "direct switch to \"normals\" succeeds" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "normals", "GetViewportRenderMode reports \"normals\"" );

			Check( ctrl.SetViewportRenderMode( "wireframe" ), "direct switch to \"wireframe\" succeeds" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "wireframe", "GetViewportRenderMode reports \"wireframe\"" );

			Check( ctrl.SetViewportRenderMode( "facets" ), "direct switch to \"facets\" succeeds" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "facets", "GetViewportRenderMode reports \"facets\"" );

			// Restore preview.
			Check( ctrl.SetViewportRenderMode( "preview" ), "restore \"preview\" succeeds" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "GetViewportRenderMode reports \"preview\" again" );

			// Idempotent: restoring preview again is a no-op that still succeeds.
			Check( ctrl.SetViewportRenderMode( "preview" ), "re-restoring \"preview\" is a no-op success" );
		}

		pRasterizer->release();
		pPreview->release();
		pPolish->release();
		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// R8: a whole-scene re-derive (scene_variant switch) resets an active
	// view mode back to "preview" (RebindEditorToJob's every-load reset).
	//------------------------------------------------------------------
	void TestSceneReloadResetsToPreview()
	{
		std::printf( "R8: scene_variant switch resets the viewport render mode to \"preview\"...\n" );
		using Cat = SceneEditController::Category;

		const std::string tmp = TempPath( "vrm_r8.RISEscene" );
		Job* pJob = LoadScene( kVariantScene, tmp );
		Check( pJob != nullptr, "variant fixture loads" );
		if( !pJob ) return;

		IRasterizer* pRasterizer = nullptr;
		IRayCaster*  pPreview    = nullptr;
		IRayCaster*  pPolish     = nullptr;
		Check( CreateInteractiveMaterialPreviewPipeline( &pRasterizer, &pPreview, &pPolish ), "pipeline builds" );
		if( !pRasterizer ) { pJob->release(); std::remove( tmp.c_str() ); return; }

		{
			SceneEditController ctrl( *pJob, pRasterizer );

			Check( ctrl.SetViewportRenderMode( "depth" ), "switch to \"depth\" before the variant switch" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "depth", "mode is \"depth\" pre-switch" );

			// A scene_variant switch ClearAll's + rebuilds the Scene + managers
			// (RederiveCstWithVariant) and calls RebindEditorToJob -- exactly
			// the "whole-scene (re)bind" RebindEditorToJob's own doc says
			// resets the viewport to Preview.
			Check( ctrl.SetSelection( Cat::SceneVariant, String( "night" ) ), "SetSelection(night) re-derives clean" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "preview",
				"viewport render mode reset to \"preview\" by the whole-scene re-derive" );

			// A second switch (back to base) also re-derives; mode stays preview
			// (nothing to reset FROM this time) and the controller is still sane.
			Check( ctrl.SetSelection( Cat::SceneVariant, String( "(base)" ) ), "switch back to (base) re-derives clean" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "still \"preview\" after switching back" );

			// The reset didn't wedge the controller -- a fresh mode switch still works.
			Check( ctrl.SetViewportRenderMode( "facets" ), "mode switch still works after the re-derives" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "facets", "GetViewportRenderMode reports \"facets\"" );

			// P2 review fix regression test (RebindEditorToJob side): a
			// whole-scene re-derive while a BeautyVariant mode is pinned must
			// ALSO restore mPreviewScale itself, not just clear the pin --
			// otherwise the viewport stays at the (now-orphaned) variant
			// divisor after the reset-to-"preview".
			Check( ctrl.SetViewportRenderMode( "deep_reflect" ), "switch to \"deep_reflect\" before a second variant switch" );
			unsigned int divisorPinned = 0;
			ctrl.GetRefinementStatus( divisorPinned );
			Check( divisorPinned == 4, "deep_reflect pins the divisor to 4 before the re-derive" );
			Check( ctrl.SetSelection( Cat::SceneVariant, String( "night" ) ), "SetSelection(night) re-derives clean while a variant mode was pinned" );
			Check( std::string( ctrl.GetViewportRenderMode() ) == "preview",
				"viewport render mode reset to \"preview\" by the re-derive (variant case)" );
			unsigned int divisorAfterRederive = 0;
			ctrl.GetRefinementStatus( divisorAfterRederive );
			Check( divisorAfterRederive == 1,
			       "MONEY ASSERTION (P2 fix): RebindEditorToJob's re-derive restores the divisor to kPreviewScaleMin "
			       "IMMEDIATELY, not just the pin flag" );
			Check( ctrl.SetSelection( Cat::SceneVariant, String( "(base)" ) ), "switch back to (base) re-derives clean (cleanup)" );

			Check( ctrl.SetViewportRenderMode( "preview" ), "restore \"preview\" before teardown" );
		}

		pRasterizer->release();
		pPreview->release();
		pPolish->release();
		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// R9: X-ray axis (docs/gui/RENDER_MODES.md "X-ray axis"), DEFAULT OFF
	// -- skeleton refusal (getter still reports the FALSE
	// default), live round-trip with NO caster rebuild (applies to
	// "preview" too -- verified by reading the actual preview caster's
	// RayCaster::GetXrayViewResolve()), and reset-to-FALSE on rebind.
	//------------------------------------------------------------------
	void TestXrayAxis()
	{
		std::printf( "R9: X-ray axis set/get round-trip + reset-on-rebind...\n" );

		// Skeleton mode: refused, not crashing; getter still reports the
		// DEFAULT (false -- x-ray is default-OFF).
		{
			const std::string tmp = TempPath( "vrm_r9_skeleton.RISEscene" );
			Job* pJob = LoadScene( kPlainScene, tmp );
			Check( pJob != nullptr, "R9 skeleton fixture loads" );
			if( pJob )
			{
				SceneEditController ctrl( *pJob, nullptr );   // skeleton: no interactive rasterizer
				Check( !ctrl.GetViewportXray(), "GetViewportXray reports FALSE by default (skeleton) -- x-ray is default-OFF" );
				Check( !ctrl.SetViewportXray( true ), "SetViewportXray refused in skeleton mode" );
				Check( !ctrl.GetViewportXray(), "xray flag stays false after a refused skeleton-mode call" );
				pJob->release();
				std::remove( tmp.c_str() );
			}
		}

		// Live controller: round-trip + compose with the render-mode switch.
		{
			const std::string tmp = TempPath( "vrm_r9_live.RISEscene" );
			Job* pJob = LoadScene( kVariantScene, tmp );
			Check( pJob != nullptr, "R9 live fixture loads" );
			if( !pJob ) return;

			IRasterizer* pRasterizer = nullptr;
			IRayCaster*  pPreview    = nullptr;
			IRayCaster*  pPolish     = nullptr;
			Check( CreateInteractiveMaterialPreviewPipeline( &pRasterizer, &pPreview, &pPolish ), "R9 pipeline builds" );
			if( !pRasterizer ) { pJob->release(); std::remove( tmp.c_str() ); return; }

			RayCaster* pPreviewRC = dynamic_cast<RayCaster*>( pPreview );
			Check( pPreviewRC != nullptr, "R9 preview caster downcasts to RayCaster" );

			{
				SceneEditController ctrl( *pJob, pRasterizer );
				using Cat = SceneEditController::Category;

				Check( !ctrl.GetViewportXray(), "starts at xray=false (default-OFF)" );
				if( pPreviewRC ) {
					Check( !pPreviewRC->GetXrayViewResolve(), "constructing the controller stamps the DEFAULT false onto the preview caster (first-attach stamp)" );
				}

				// Set ON while "preview" is active: x-ray applies to
				// EVERY mode including preview (caster-layer resolution,
				// no per-mode caster rebuild) -- so this is a plain flag
				// stamp that still succeeds and is immediately visible on
				// the actual preview caster.
				Check( ctrl.SetViewportXray( true ), "SetViewportXray(true) succeeds while \"preview\" is active" );
				Check( ctrl.GetViewportXray(), "GetViewportXray reports true after the set" );
				if( pPreviewRC ) {
					Check( pPreviewRC->GetXrayViewResolve(), "the studio preview caster itself reflects the flip -- x-ray composes with \"preview\" now" );
				}

				// Same-value call is a documented no-op that still succeeds.
				Check( ctrl.SetViewportXray( true ), "re-setting the SAME xray value succeeds (no-op)" );
				Check( ctrl.GetViewportXray(), "still true after the no-op call" );

				// Switching to a data mode: the newly-built caster is
				// immediately re-stamped with the CURRENT flag by
				// InteractivePelRasterizer::SetViewModeCaster -- no
				// separate re-apply needed on the controller side.
				Check( ctrl.SetViewportRenderMode( "depth" ), "switch to \"depth\" with xray already true" );
				Check( std::string( ctrl.GetViewportRenderMode() ) == "depth", "mode is \"depth\"" );
				Check( ctrl.GetViewportXray(), "xray flag survives the mode switch" );

				// Flip xray OFF while a data mode is active: no caster
				// rebuild, just InteractivePelRasterizer::SetXrayView
				// stamping every caster the rasterizer holds.
				Check( ctrl.SetViewportXray( false ), "SetViewportXray(false) succeeds while \"depth\" is active" );
				Check( !ctrl.GetViewportXray(), "GetViewportXray reports false after the flip" );
				Check( std::string( ctrl.GetViewportRenderMode() ) == "depth", "mode stays \"depth\" across the xray flip" );

				// A whole-scene re-derive resets BOTH the mode AND the xray
				// flag to their DEFAULTS ("preview" / false).
				Check( ctrl.SetSelection( Cat::SceneVariant, String( "night" ) ), "R9 SetSelection(night) re-derives clean" );
				Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "mode reset to \"preview\" by the re-derive" );
				Check( !ctrl.GetViewportXray(),
					"MONEY ASSERTION: xray flag reset to FALSE (the default) by the SAME whole-scene re-derive" );
				if( pPreviewRC ) {
					Check( !pPreviewRC->GetXrayViewResolve(), "the re-derive's reset is stamped onto the preview caster too" );
				}

				// C-ABI round-trip through the live controller.
				Check( RISE_API_SceneEditController_SetViewportXray( &ctrl, true ), "C-ABI SetViewportXray succeeds" );
				bool abiOut = false;
				Check( RISE_API_SceneEditController_GetViewportXray( &ctrl, &abiOut ), "C-ABI GetViewportXray succeeds" );
				Check( abiOut == true, "C-ABI GetViewportXray reflects the C-ABI set" );
				Check( RISE_API_SceneEditController_SetViewportXray( &ctrl, false ), "C-ABI SetViewportXray(false) restores" );

				Check( ctrl.SetViewportRenderMode( "preview" ), "restore \"preview\" before teardown" );
			}

			pRasterizer->release();
			pPreview->release();
			pPolish->release();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	//------------------------------------------------------------------
	// R10: external-review P2 -- a mode/x-ray switch mid-polish must NOT
	// leave `mPolishState` stale.  Reachable ENTIRELY SYNCHRONOUSLY, with
	// no render thread ever started (ctrl.Start() is never called): a
	// camera-motion gesture's OnPointerUp stores PolishState::
	// FinalRegularRunning directly (SceneEditController.cpp, "wasMotion"
	// branch) -- reaching the LATER PolishState::PolishQueued value needs
	// the render loop thread to actually run a pass (RenderLoop's post-
	// roll transition), which is NOT reachable without starting that
	// thread and racing it, so THIS test is honestly scoped to the
	// FinalRegularRunning entry point. That is still full coverage of the
	// actual fix: SetViewportRenderMode / SetViewportXray's new reset
	// (`mPolishState.store( PolishState::None, ... )`) is UNCONDITIONAL --
	// the exact same store statement retires FinalRegularRunning and
	// PolishQueued alike, so there is no separate code path for the
	// PolishQueued case this test would miss.
	//
	// GetRefinementStatus() is the observation point: with `mRendering`
	// false (no thread) and the preview scale already at its minimum
	// (which OnPointerUp sets right before queuing the polish state),
	// `polish != PolishState::None` alone is enough for it to report
	// RefinementPhase::Polishing (SceneEditController.cpp ~line 858) --
	// so this is a real, documented, public-API-observable symptom of
	// the bug, not a peek at the private state machine.
	//------------------------------------------------------------------
	void TestPolishStateResetOnSwitch()
	{
		std::printf( "R10: mode/x-ray switch resets a queued polish pass (external review P2)...\n" );

		auto driveOrbitGesture = []( SceneEditController& ctrl )
		{
			// A plain camera orbit: no object selection needed, and
			// camera edits apply immediately (no cancel-and-park wait --
			// see OnPointerMove's own doc), so this is safe to drive with
			// no render thread running.
			ctrl.SetTool( SceneEditController::Tool::OrbitCamera );
			ctrl.OnPointerDown( Point2( 10, 10 ) );
			ctrl.OnPointerMove( Point2( 18, 14 ) );   // a real (dx,dy) != (0,0)
			ctrl.OnPointerUp( Point2( 18, 14 ) );
		};

		// Sub-test (a): SetViewportRenderMode.
		{
			const std::string tmp = TempPath( "vrm_r10_mode.RISEscene" );
			Job* pJob = LoadScene( kPlainScene, tmp );
			Check( pJob != nullptr, "R10a fixture loads" );
			if( pJob )
			{
				IRasterizer* pRasterizer = nullptr;
				IRayCaster*  pPreview    = nullptr;
				IRayCaster*  pPolish     = nullptr;
				Check( CreateInteractiveMaterialPreviewPipeline( &pRasterizer, &pPreview, &pPolish ),
				       "R10a pipeline builds" );
				if( pRasterizer )
				{
					{
						SceneEditController ctrl( *pJob, pRasterizer );
						driveOrbitGesture( ctrl );

						unsigned int divisor = 0;
						Check( ctrl.GetRefinementStatus( divisor ) == SceneEditController::RefinementPhase::Polishing,
						       "orbit gesture's OnPointerUp queues a polish pass (Polishing, no thread running)" );

						Check( ctrl.SetViewportRenderMode( "depth" ), "switch to \"depth\" while polish is queued" );

						unsigned int divisorAfter = 0;
						Check( ctrl.GetRefinementStatus( divisorAfter ) == SceneEditController::RefinementPhase::Idle,
						       "MONEY ASSERTION: the mode switch retires the queued polish -- Idle, not still Polishing "
						       "(external review P2: the FIRST post-switch pass must not run as a 4-SPP polish "
						       "pass of the NEW mode)" );
						Check( std::string( ctrl.GetViewportRenderMode() ) == "depth", "mode is \"depth\" after the switch" );
					}
					pRasterizer->release();
					pPreview->release();
					pPolish->release();
				}
				pJob->release();
				std::remove( tmp.c_str() );
			}
		}

		// Sub-test (b): SetViewportXray -- same fix, same assertion shape.
		{
			const std::string tmp = TempPath( "vrm_r10_xray.RISEscene" );
			Job* pJob = LoadScene( kPlainScene, tmp );
			Check( pJob != nullptr, "R10b fixture loads" );
			if( pJob )
			{
				IRasterizer* pRasterizer = nullptr;
				IRayCaster*  pPreview    = nullptr;
				IRayCaster*  pPolish     = nullptr;
				Check( CreateInteractiveMaterialPreviewPipeline( &pRasterizer, &pPreview, &pPolish ),
				       "R10b pipeline builds" );
				if( pRasterizer )
				{
					{
						SceneEditController ctrl( *pJob, pRasterizer );
						driveOrbitGesture( ctrl );

						unsigned int divisor = 0;
						Check( ctrl.GetRefinementStatus( divisor ) == SceneEditController::RefinementPhase::Polishing,
						       "orbit gesture's OnPointerUp queues a polish pass (Polishing, no thread running)" );

						// Toggle the CURRENT flag on (default is OFF) so this is a
						// real flip, not the same-value no-op short-circuit.
						Check( ctrl.SetViewportXray( !ctrl.GetViewportXray() ), "flip x-ray while polish is queued" );

						unsigned int divisorAfter = 0;
						Check( ctrl.GetRefinementStatus( divisorAfter ) == SceneEditController::RefinementPhase::Idle,
						       "MONEY ASSERTION: the x-ray flip retires the queued polish -- Idle, not still Polishing" );
					}
					pRasterizer->release();
					pPreview->release();
					pPolish->release();
				}
				pJob->release();
				std::remove( tmp.c_str() );
			}
		}
	}
	//------------------------------------------------------------------
	// R11: P2a registry rows -- variant* fields consistent, denoise flags.
	//------------------------------------------------------------------
	void TestVariantRegistryRows()
	{
		std::printf( "R11: P2a registry variant* fields + wantsDenoise consistency...\n" );
		unsigned int count = 0;
		const ViewportRenderModeInfo* modes = GetViewportRenderModes( count );

		bool sawDeepReflect = false, sawDirect = false, sawIndirect = false, sawClayLights = false;
		for( unsigned int i = 0; i < count; ++i )
		{
			const ViewportRenderModeInfo& info = modes[i];
			const bool isVariant = IsBeautyVariantMode( info.mode );
			// variant* fields are all-zero for non-variant, all-nonzero for variant.
			const bool allZero = ( info.variantScaleDivisor == 0
			                     && info.variantMaxBounces == 0
			                     && info.variantSamplesPerPass == 0 );
			const bool allNonZero = ( info.variantScaleDivisor > 0
			                        && info.variantMaxBounces > 0
			                        && info.variantSamplesPerPass > 0 );
			Check( isVariant ? allNonZero : allZero,
			       std::string( info.name ) + ": variant* fields are all-zero (non-variant) or all-nonzero (variant), never mixed" );
			// IsBeautyVariantMode is keyed on variantSamplesPerPass > 0 --
			// cross-check it agrees with the direct field read.
			Check( isVariant == ( info.variantSamplesPerPass > 0 ),
			       std::string( info.name ) + ": IsBeautyVariantMode agrees with variantSamplesPerPass > 0" );
			if( isVariant )
			{
				Check( info.wantsDenoise, std::string( info.name ) + ": a variant mode wants denoise" );
				Check( !info.casterFactory, std::string( info.name ) + ": a variant mode is NOT a casterFactory row (routes through CreateBeautyVariantPipeline)" );
				Check( info.viewportSelectable, std::string( info.name ) + ": a variant mode is viewport-selectable" );
			}
			else
			{
				// GUI render modes P2b: the two lighting-diagnostic flags are
				// meaningful ONLY on variant rows -- every non-variant row
				// (Preview/ObjectMap/the four T1 data modes) must carry both
				// false.
				Check( !info.variantIndirectOnly && !info.variantClayOverride,
				       std::string( info.name ) + ": non-variant row carries variantIndirectOnly/variantClayOverride both false" );
			}
			// GUI render modes P2b: the two lighting-diagnostic flags are
			// mutually exclusive across the WHOLE registry -- at most one of
			// them is true for any given row (no row is both "indirect" and
			// "clay_lights" at once).
			Check( !( info.variantIndirectOnly && info.variantClayOverride ),
			       std::string( info.name ) + ": variantIndirectOnly and variantClayOverride are never BOTH true on the same row" );
			if( std::string( info.name ) == "deep_reflect" )
			{
				sawDeepReflect = true;
				Check( info.variantScaleDivisor == 4, "deep_reflect: variantScaleDivisor == 4 (quarter-res)" );
				Check( info.variantMaxBounces == 24, "deep_reflect: variantMaxBounces == 24" );
				Check( info.variantSamplesPerPass == 16, "deep_reflect: variantSamplesPerPass == 16" );
				Check( !info.variantIndirectOnly && !info.variantClayOverride, "deep_reflect: neither lighting-diagnostic flag is set" );
			}
			else if( std::string( info.name ) == "direct" )
			{
				sawDirect = true;
				Check( info.variantScaleDivisor == 2, "direct: variantScaleDivisor == 2 (half-res)" );
				Check( info.variantMaxBounces == 1, "direct: variantMaxBounces == 1 (direct lighting only)" );
				Check( info.variantSamplesPerPass == 8, "direct: variantSamplesPerPass == 8" );
				Check( !info.variantIndirectOnly && !info.variantClayOverride, "direct: neither lighting-diagnostic flag is set" );
			}
			else if( std::string( info.name ) == "indirect" )
			{
				sawIndirect = true;
				Check( info.variantScaleDivisor == 2, "indirect: variantScaleDivisor == 2 (half-res)" );
				Check( info.variantMaxBounces == 16, "indirect: variantMaxBounces == 16" );
				Check( info.variantSamplesPerPass == 12, "indirect: variantSamplesPerPass == 12" );
				Check( info.variantIndirectOnly, "indirect: variantIndirectOnly is TRUE" );
				Check( !info.variantClayOverride, "indirect: variantClayOverride is false" );
			}
			else if( std::string( info.name ) == "clay_lights" )
			{
				sawClayLights = true;
				Check( info.variantScaleDivisor == 2, "clay_lights: variantScaleDivisor == 2 (half-res)" );
				Check( info.variantMaxBounces == 12, "clay_lights: variantMaxBounces == 12" );
				Check( info.variantSamplesPerPass == 12, "clay_lights: variantSamplesPerPass == 12" );
				Check( info.variantClayOverride, "clay_lights: variantClayOverride is TRUE" );
				Check( !info.variantIndirectOnly, "clay_lights: variantIndirectOnly is false" );
			}
		}
		Check( sawDeepReflect, "\"deep_reflect\" is registered" );
		Check( sawDirect, "\"direct\" is registered" );
		Check( sawIndirect, "\"indirect\" is registered" );
		Check( sawClayLights, "\"clay_lights\" is registered" );
		Check( count >= 10, "at least the 6 P1 + 2 P2a + 2 P2b modes are registered" );
	}

	//------------------------------------------------------------------
	// R12: CreateBeautyVariantPipeline succeeds for deep_reflect/direct,
	// refuses for every non-variant mode.
	//------------------------------------------------------------------
	void TestBeautyVariantPipelineFactory()
	{
		std::printf( "R12: CreateBeautyVariantPipeline success/failure per mode...\n" );
		const ViewportRenderMode variantModes[4] = {
			ViewportRenderMode::DeepReflect, ViewportRenderMode::Direct,
			ViewportRenderMode::Indirect,    ViewportRenderMode::ClayLights
		};
		for( unsigned int i = 0; i < 4; ++i )
		{
			IRasterizer* rast   = nullptr;
			IRayCaster*  caster = nullptr;
			Check( CreateBeautyVariantPipeline( variantModes[i], &rast, &caster ),
			       "variant mode pipeline factory succeeds" );
			Check( rast != nullptr, "variant mode rasterizer is non-null" );
			Check( caster != nullptr, "variant mode caster is non-null" );
			// The caster must be a PLAIN RayCaster (production-real shading),
			// not the studio-preview/view-mode subclasses.
			RayCaster* concreteRC = dynamic_cast<RayCaster*>( caster );
			Check( concreteRC != nullptr, "variant mode caster downcasts to the concrete RayCaster" );
			if( rast )   rast->release();
			if( caster ) caster->release();
		}

		const ViewportRenderMode nonVariantModes[6] = {
			ViewportRenderMode::Preview, ViewportRenderMode::ObjectMap,
			ViewportRenderMode::Normals, ViewportRenderMode::Depth,
			ViewportRenderMode::Facets,  ViewportRenderMode::Wireframe
		};
		for( unsigned int i = 0; i < 6; ++i )
		{
			IRasterizer* rast   = reinterpret_cast<IRasterizer*>( 1 );   // sentinel
			IRayCaster*  caster = reinterpret_cast<IRayCaster*>( 1 );
			Check( !CreateBeautyVariantPipeline( nonVariantModes[i], &rast, &caster ),
			       "non-variant mode refused by CreateBeautyVariantPipeline" );
			Check( rast == nullptr && caster == nullptr, "out-params zeroed on refusal" );
		}
	}

	void TestBeautyVariantLivePassPolicy()
	{
		std::printf( "R19: BeautyVariant live-pass quality policy...\n" );
		const ViewportRenderMode modes[4] = {
			ViewportRenderMode::DeepReflect, ViewportRenderMode::Direct,
			ViewportRenderMode::Indirect, ViewportRenderMode::ClayLights
		};
		const int fullSamples[4] = { 16, 8, 12, 12 };
		for( unsigned int i = 0; i < 4; ++i )
		{
			IRasterizer* rast = nullptr;
			IRayCaster* caster = nullptr;
			Check( CreateBeautyVariantPipeline( modes[i], &rast, &caster ),
			       "live-pass fixture builds" );
			if( rast )
			{
				Check( rast->GetSampleCountOverride() == fullSamples[i],
				       "factory starts at the registry-authored full sample count" );
				Check( ConfigureBeautyVariantPass( *rast, modes[i], true ),
				       "active-gesture policy applies" );
				Check( rast->GetSampleCountOverride() == 1,
				       "MONEY: active gesture uses exactly one sample per pixel" );
#ifdef RISE_ENABLE_OIDN
				Rasterizer* concrete = dynamic_cast<Rasterizer*>( rast );
				Check( concrete && !concrete->GetDenoisingEnabled(),
				       "MONEY: active gesture suppresses OIDN" );
#endif
				Check( ConfigureBeautyVariantPass( *rast, modes[i], false ),
				       "release policy applies" );
				Check( rast->GetSampleCountOverride() == fullSamples[i],
				       "MONEY: release restores the registry-authored sample count" );
#ifdef RISE_ENABLE_OIDN
				Check( concrete && concrete->GetDenoisingEnabled(),
				       "MONEY: release restores OIDN" );
#endif
			}
			safe_release( rast );
			safe_release( caster );
		}
	}

	void TestConcurrentAOVDataFlag()
	{
		std::printf( "R20: concurrent AOV accumulation data flag...\n" );
		const unsigned int width = 128, height = 64, threadCount = 8;
		AOVBuffers aov( width, height );
		std::vector<std::thread> workers;
		for( unsigned int t = 0; t < threadCount; ++t )
		{
			workers.emplace_back( [&, t] {
				for( unsigned int y = t; y < height; y += threadCount )
				{
					for( unsigned int x = 0; x < width; ++x )
					{
						aov.AccumulateAlbedo(
							x, y, RISEPel( 0.25, 0.5, 0.75 ), 1.0 );
						aov.AccumulateNormal(
							x, y, Vector3( 0, 1, 0 ), 1.0 );
					}
				}
			} );
		}
		for( std::thread& worker : workers ) worker.join();
		Check( aov.HasData(),
		       "MONEY: concurrent disjoint-pixel accumulation publishes HasData (TSAN-clean atomic flag)" );
		aov.Reset( width, height );
		Check( !aov.HasData(), "parked Reset clears the atomic data flag" );
	}

	//------------------------------------------------------------------
	// R13: RISE_API_GetViewportRenderModeWantsDenoise matches the core
	// registry 1:1, plus out-of-range/null-out refusal.
	//------------------------------------------------------------------
	void TestWantsDenoiseCAbi()
	{
		std::printf( "R13: RISE_API_GetViewportRenderModeWantsDenoise parity...\n" );
		unsigned int count = 0;
		const ViewportRenderModeInfo* modes = GetViewportRenderModes( count );

		for( unsigned int i = 0; i < count; ++i )
		{
			bool wantsDenoise = !modes[i].wantsDenoise;   // start inverted so a no-op is detectable
			Check( RISE_API_GetViewportRenderModeWantsDenoise( i, &wantsDenoise ),
			       "RISE_API_GetViewportRenderModeWantsDenoise succeeds in range" );
			Check( wantsDenoise == modes[i].wantsDenoise, "wantsDenoise matches the core registry" );
		}

		bool sentinel = true;
		Check( !RISE_API_GetViewportRenderModeWantsDenoise( count, &sentinel ), "out-of-range index refused" );
		Check( sentinel == true, "out-param untouched on refusal" );
		Check( !RISE_API_GetViewportRenderModeWantsDenoise( 0, nullptr ), "null out-param refused" );
	}

	//------------------------------------------------------------------
	// R15 (P3 review fix): RISE_API_GetViewportRenderModeIsVariant matches
	// IsBeautyVariantMode 1:1, plus out-of-range/null-out refusal -- the
	// registry-driven honesty check the viewport x-ray toggle's disable
	// logic (both GUIs) relies on.
	//------------------------------------------------------------------
	void TestIsVariantCAbi()
	{
		std::printf( "R15: RISE_API_GetViewportRenderModeIsVariant parity...\n" );
		unsigned int count = 0;
		const ViewportRenderModeInfo* modes = GetViewportRenderModes( count );

		bool sawVariantTrue = false, sawVariantFalse = false;
		for( unsigned int i = 0; i < count; ++i )
		{
			const bool expected = IsBeautyVariantMode( modes[i].mode );
			bool isVariant = !expected;   // start inverted so a no-op is detectable
			Check( RISE_API_GetViewportRenderModeIsVariant( i, &isVariant ),
			       "RISE_API_GetViewportRenderModeIsVariant succeeds in range" );
			Check( isVariant == expected,
			       std::string( modes[i].name ) + ": isVariant matches IsBeautyVariantMode" );
			if( expected ) sawVariantTrue = true; else sawVariantFalse = true;
		}
		Check( sawVariantTrue, "at least one registry row reports isVariant true (deep_reflect/direct)" );
		Check( sawVariantFalse, "at least one registry row reports isVariant false (e.g. preview)" );

		bool sentinel = true;
		Check( !RISE_API_GetViewportRenderModeIsVariant( count, &sentinel ), "out-of-range index refused" );
		Check( sentinel == true, "out-param untouched on refusal" );
		Check( !RISE_API_GetViewportRenderModeIsVariant( 0, nullptr ), "null out-param refused" );
	}

	//------------------------------------------------------------------
	// R14: controller variant-mode lifecycle -- skeleton refusal, live
	// reachability, and the preview-scale pin surviving a gesture.
	//------------------------------------------------------------------
	void TestControllerVariantModeLifecycle()
	{
		std::printf( "R14: SceneEditController BeautyVariant mode lifecycle...\n" );

		// Skeleton mode: refused like every other mode switch.
		{
			const std::string tmp = TempPath( "vrm_r14_skeleton.RISEscene" );
			Job* pJob = LoadScene( kPlainScene, tmp );
			Check( pJob != nullptr, "R14 skeleton fixture loads" );
			if( pJob )
			{
				SceneEditController ctrl( *pJob, nullptr );
				Check( !ctrl.SetViewportRenderMode( "deep_reflect" ), "SetViewportRenderMode(\"deep_reflect\") refused in skeleton mode" );
				Check( std::string( ctrl.GetViewportRenderMode() ) == "preview", "mode stays \"preview\" after the refused call" );
				pJob->release();
				std::remove( tmp.c_str() );
			}
		}

		// Live controller: reach both variant modes; the preview-scale
		// divisor pins to each mode's variantScaleDivisor and SURVIVES a
		// gesture that would otherwise reset it (OnPointerDown bumps to
		// kPreviewScaleMotionStart, OnPointerUp resets to kPreviewScaleMin
		// -- see SceneEditController.h's mPreviewScalePinned doc); leaving
		// the variant mode unpins, and the SAME gesture then DOES reset
		// the divisor, proving the pin is lifted, not just coincidentally
		// unaffected.
		{
			const std::string tmp = TempPath( "vrm_r14_live.RISEscene" );
			Job* pJob = LoadScene( kPlainScene, tmp );
			Check( pJob != nullptr, "R14 live fixture loads" );
			if( !pJob ) return;

			IRasterizer* pRasterizer = nullptr;
			IRayCaster*  pPreview    = nullptr;
			IRayCaster*  pPolish     = nullptr;
			Check( CreateInteractiveMaterialPreviewPipeline( &pRasterizer, &pPreview, &pPolish ), "R14 pipeline builds" );
			if( !pRasterizer ) { pJob->release(); std::remove( tmp.c_str() ); return; }

			auto driveOrbitGesture = []( SceneEditController& ctrl )
			{
				ctrl.SetTool( SceneEditController::Tool::OrbitCamera );
				ctrl.OnPointerDown( Point2( 10, 10 ) );
				ctrl.OnPointerMove( Point2( 18, 14 ) );
				ctrl.OnPointerUp( Point2( 18, 14 ) );
			};

			{
				SceneEditController ctrl( *pJob, pRasterizer );

				Check( ctrl.SetViewportRenderMode( "deep_reflect" ), "switch to \"deep_reflect\" succeeds" );
				Check( std::string( ctrl.GetViewportRenderMode() ) == "deep_reflect", "GetViewportRenderMode reports \"deep_reflect\"" );
				unsigned int divisor = 0;
				ctrl.GetRefinementStatus( divisor );
				Check( divisor == 4, "deep_reflect pins the preview-scale divisor to 4" );

				driveOrbitGesture( ctrl );
				unsigned int divisorAfterGesture = 0;
				ctrl.GetRefinementStatus( divisorAfterGesture );
				Check( divisorAfterGesture == 4,
				       "MONEY ASSERTION: the divisor SURVIVES a gesture (OnPointerUp would normally reset it to 1) -- the pin held" );

				Check( ctrl.SetViewportRenderMode( "direct" ), "direct switch deep_reflect -> \"direct\" succeeds" );
				Check( std::string( ctrl.GetViewportRenderMode() ) == "direct", "GetViewportRenderMode reports \"direct\"" );
				unsigned int divisorDirect = 0;
				ctrl.GetRefinementStatus( divisorDirect );
				Check( divisorDirect == 2, "direct pins the preview-scale divisor to 2" );

				driveOrbitGesture( ctrl );
				unsigned int divisorDirectAfterGesture = 0;
				ctrl.GetRefinementStatus( divisorDirectAfterGesture );
				Check( divisorDirectAfterGesture == 2,
				       "the divisor SURVIVES a gesture under \"direct\" too" );

				// Leaving the variant mode unpins -- the SAME gesture now
				// resets the divisor (proving the pin was actually lifted,
				// not that OnPointerUp coincidentally leaves it alone).
				Check( ctrl.SetViewportRenderMode( "normals" ), "switch \"direct\" -> \"normals\" (non-variant) succeeds" );

				// P2 review fix regression test: the divisor must already be
				// back at kPreviewScaleMin (1) RIGHT HERE, with NO gesture in
				// between.  Before the fix, SetViewportRenderMode's exit
				// branch cleared mPreviewScalePinned but never reset
				// mPreviewScale itself, so the viewport stayed at the
				// variant's pinned divisor (2, from "direct") until some
				// unrelated pointer gesture happened to overwrite it.
				unsigned int divisorImmediatelyAfterExit = 0;
				ctrl.GetRefinementStatus( divisorImmediatelyAfterExit );
				Check( divisorImmediatelyAfterExit == 1,
				       "MONEY ASSERTION (P2 fix): leaving a variant mode restores the divisor to kPreviewScaleMin "
				       "IMMEDIATELY -- no pointer gesture required" );

				driveOrbitGesture( ctrl );
				unsigned int divisorAfterUnpin = 0;
				ctrl.GetRefinementStatus( divisorAfterUnpin );
				// kPreviewScaleMin (1) is private -- OnPointerUp's own doc
				// says it resets the divisor to that literal value.
				Check( divisorAfterUnpin == 1,
				       "MONEY ASSERTION: after leaving the variant mode, a gesture's OnPointerUp reset TAKES EFFECT again -- the pin was lifted" );

				Check( ctrl.SetViewportRenderMode( "preview" ), "restore \"preview\" before teardown" );
			}

			pRasterizer->release();
			pPreview->release();
			pPolish->release();
			pJob->release();
			std::remove( tmp.c_str() );
		}
	}

	//------------------------------------------------------------------
	// R16: review-p2b P1-a fix -- PathTracingIntegrator's clay-state
	// (pClayPainter/pClayBRDF/pClaySPF) refcount discipline.  Pre-fix, the
	// ctor addref'd the painter twice (via the BRDF+SPF wrappers) then
	// released the ctor's OWN acquisition reference, leaving pClayPainter
	// as a member with NO reference of its own; the dtor's third release
	// (after the BRDF/SPF releases had already freed the painter) touched
	// freed memory.  See PathTracingIntegrator.cpp's ctor comment.
	//------------------------------------------------------------------
	void TestClayRefcountDiscipline()
	{
		std::printf( "R16: P1-a clay-state refcount discipline (no UAF on PathTracingIntegrator teardown)...\n" );

		// (a) Direct verification of the refcount contract the fix relies
		// on.  LambertianBRDF/LambertianSPF each addref their painter
		// argument in their own ctors (read directly: LambertianBRDF.cpp
		// line 21-25, LambertianSPF.cpp line 22-26) -- a fresh painter
		// starts at refcount 1; wrapping it in a LambertianBRDF then a
		// LambertianSPF (PathTracingIntegrator's ctor builds exactly this
		// trio, unconditionally, for the clay_lights reflectance state)
		// must bring it to refcount 3.  P1-a's bug was an EXTRA release()
		// right after these two addrefs, silently dropping the painter
		// back to 2 -- owned only by the BRDF+SPF, with pClayPainter left
		// holding no reference of its own.
		{
			IPainter* p = 0;
			Check( RISE_API_CreateUniformColorPainter( &p, RISEPel( 0.5, 0.5, 0.5 ) ) && p != nullptr,
			       "clay painter constructs" );
			if( p )
			{
				Check( p->refcount() == 1, "fresh painter refcount == 1" );
				IBSDF* brdf = new LambertianBRDF( *p );
				Check( p->refcount() == 2, "painter refcount == 2 after the BRDF wrapper addrefs it" );
				ISPF* spf = new LambertianSPF( *p );
				Check( p->refcount() == 3,
				       "MONEY ASSERTION: painter refcount == 3 after BOTH wrappers addref it -- this is "
				       "the invariant PathTracingIntegrator's ctor now preserves by NOT releasing its own "
				       "acquisition reference (P1-a fix); pre-fix the ctor dropped this back to 2, leaving "
				       "pClayPainter a dangling-after-teardown member" );

				// PRE-FIX REPRODUCTION (deterministic, without actually
				// executing the UAF -- see below): the buggy ctor's exact
				// sequence was addref, addref, then ONE extra release() of
				// its own acquisition.  Do that same extra release here and
				// show the resulting refcount is 2 -- i.e. the painter is
				// now owned ONLY by the BRDF+SPF wrappers, while a
				// `pClayPainter`-shaped alias pointing at the SAME object
				// (this local `p`) holds NO counted share of it whatsoever.
				// That is precisely the corrupted-ownership state: when the
				// dtor later releases the BRDF (refcount 2->1) then the SPF
				// (refcount 1->0, painter FREED), the pre-fix ctor's
				// uncounted `pClayPainter` alias is left dangling, and its
				// own release() call in the dtor is a genuine
				// use-after-free.  We deliberately do NOT go on to release
				// brdf/spf here and then touch `p` again -- actually
				// executing that final dereference-of-freed-memory step
				// would be undefined behavior in the test process itself
				// (exactly the crash class P1-a fixed), which is not a
				// safe or deterministic thing to do inside a regression
				// test; the refcount arithmetic up to this point already
				// fully proves the corruption, with no sanitizer required.
				p->release();
				Check( p->refcount() == 2,
				       "MONEY ASSERTION: reproducing the PRE-FIX ctor's extra release() leaves the painter "
				       "at refcount 2 -- owned only by the BRDF+SPF wrappers -- which is exactly the "
				       "corrupted state that made the pre-fix dtor's THIRD release() (on pClayPainter, "
				       "after the BRDF+SPF releases had already dropped this to 0 and freed it) a "
				       "use-after-free on every single PathTracingIntegrator teardown" );

				// Restore a safe, balanced state (undo the simulated bug)
				// before the normal teardown below -- this demonstration
				// must not itself leak or corrupt memory.
				p->addref();

				// Tear down in the SAME order PathTracingIntegrator's dtor
				// uses (BRDF, then SPF, then the remaining/painter's own
				// reference) -- exactly balances the three addrefs above.
				brdf->release();
				spf->release();
				p->release();
			}
		}

		// (b) Stress: construct+destroy many REAL PathTracingIntegrator
		// instances end-to-end via a `pathtracing_pel_rasterizer` scene
		// load (Job::SetPathTracingPelRasterizer -> RISE_API_CreatePathTracingPelRasterizer
		// -> `new PathTracingIntegrator(...)`), which builds the clay
		// BRDF/SPF/painter trio UNCONDITIONALLY in the ctor regardless of
		// whether clay_lights is ever enabled -- every load/release cycle
		// here exercises the exact ctor+dtor pair P1-a fixed, on EVERY PT
		// rasterizer construction, not just clay_lights-enabled ones.
		for( unsigned int i = 0; i < 64; ++i )
		{
			const std::string tmp = TempPath( "vrm_r16_stress.RISEscene" );
			Job* pJob = LoadScene( kPlainScene, tmp );
			Check( pJob != nullptr, "R16 stress-loop scene loads" );
			if( pJob ) pJob->release();
			std::remove( tmp.c_str() );
		}
		std::printf( "  (64 PathTracingIntegrator construct/destroy cycles completed)\n" );
	}

	//------------------------------------------------------------------
	// R17: review-p2b P1-b fix -- CreateBeautyVariantPipeline accepts (and
	// builds successfully with) an explicit `pDefaultShader`, still
	// builds with the argument omitted (source compatibility with the
	// not-yet-migrated callers -- see the header doc for what those two
	// callers must pass), and both shapes yield the same concrete caster
	// type.  The PIXEL-LEVEL discrimination proof (a no-per-object-shader
	// SSS object's own default shader IS the real BeautyVariantDefaultShader,
	// so a bbox-restricted mean-luminance comparison against a deliberately-
	// black test IShader) is in AgentViewModeRenderTest.cpp, which can drive a full
	// RasterizeScene pass -- RayCaster::SelectShader itself is protected,
	// so it isn't reachable from a structural test at this layer.
	//------------------------------------------------------------------
	void TestBeautyVariantDefaultShaderPlumbing()
	{
		std::printf( "R17: P1-b CreateBeautyVariantPipeline pDefaultShader API surface...\n" );

		const std::string tmp = TempPath( "vrm_r17.RISEscene" );
		Job* pJob = LoadScene( kPlainScene, tmp );
		Check( pJob != nullptr, "R17 fixture loads" );
		if( !pJob ) { std::remove( tmp.c_str() ); return; }

		// kPlainScene's own `standard_shader { name global ... }` chunk is
		// exactly the shader Job::SetPathTracingPelRasterizer resolves by
		// default (BaseRasterizerDefaults::defaultShader == "global") --
		// the production default this factory now needs to be handed.
		IShader* pGlobal = pJob->GetShaders() ? pJob->GetShaders()->GetItem( "global" ) : nullptr;
		Check( pGlobal != nullptr, "the fixture scene's \"global\" shader resolves via the job's shader manager" );

		// (a) Passing the real shader.
		{
			IRasterizer* rast = nullptr;
			IRayCaster*  caster = nullptr;
			Check( CreateBeautyVariantPipeline( ViewportRenderMode::DeepReflect, &rast, &caster, pGlobal ),
			       "pipeline builds with an explicit default shader" );
			Check( rast != nullptr && caster != nullptr, "rasterizer + caster both non-null (explicit shader)" );
			RayCaster* concreteRC = caster ? dynamic_cast<RayCaster*>( caster ) : nullptr;
			Check( concreteRC != nullptr, "caster downcasts to the concrete RayCaster (explicit shader)" );
			safe_release( rast );
			safe_release( caster );
		}

		// (b) Omitting the shader (the defaulted-parameter shape a caller
		// that hasn't recovered the production shader name still compiles
		// against) -- must still build, falling back to the REAL internal
		// default (BeautyVariantDefaultShader) documented in
		// InteractivePelRasterizer.cpp, NOT a black placeholder.
		{
			IRasterizer* rast = nullptr;
			IRayCaster*  caster = nullptr;
			Check( CreateBeautyVariantPipeline( ViewportRenderMode::DeepReflect, &rast, &caster ),
			       "pipeline builds with no default shader supplied (defaulted null, source-compat shape)" );
			Check( rast != nullptr && caster != nullptr, "rasterizer + caster both non-null (defaulted null)" );
			RayCaster* concreteRC = caster ? dynamic_cast<RayCaster*>( caster ) : nullptr;
			Check( concreteRC != nullptr, "caster downcasts to the concrete RayCaster (no-shader case)" );
			safe_release( rast );
			safe_release( caster );
		}

		pJob->release();
		std::remove( tmp.c_str() );
	}

	//------------------------------------------------------------------
	// R18: review-p2c P1-a fix -- every PathTracingPelRasterizer /
	// PathTracingSpectralRasterizer / PathTracingShaderOp leaked its
	// PathTracingIntegrator.  `new PathTracingIntegrator(...)` starts at
	// refcount 1 (Reference()'s ctor); the buggy ctors then called an
	// EXTRA `pIntegrator->addref()` -> refcount 2, but the dtor's single
	// `safe_release( pIntegrator )` only ever reaches refcount 1 -- the
	// integrator (and everything it owns: the clay BRDF/SPF/painter
	// quartet, the ManifoldSolver) was never destroyed.  Fixed by
	// removing the unbalanced addref (the `new` reference IS the
	// member's, matching every sibling ctor in this file: pSolver,
	// pClayPainter, etc. -- see PathTracingIntegrator's own ctor doc).
	//
	// This is a refcount/lifetime bug, hard to assert from outside the
	// class by inspecting the RASTERIZER (its own refcount is fine --
	// only the INTEGRATOR it owns leaked).  LOG_TRACK_MEMORY (Log.cpp)
	// would catch it but is a library-wide compile-time flag -- test
	// binaries link the same library sources as `bin/rise` (on macOS a
	// non-LTO copy, but with the same defines), so flipping it isn't
	// practical for an automated
	// regression test.  Instead this uses the ConstructionCount()/
	// DestructionCount() test hook added to PathTracingIntegrator
	// alongside the fix: two relaxed atomic increments per instance,
	// zero behavioral footprint on production.  A leaked integrator
	// shows up as DestructionCount() permanently lagging
	// ConstructionCount() by the leaked count, forever (nothing ever
	// catches up since the leaked references are never released).
	//------------------------------------------------------------------
	void TestRasterizerIntegratorLeakFix()
	{
		std::printf( "R18: P1-a PathTracingIntegrator leak fix (rasterizer-owned integrator refcount discipline)...\n" );

		const long long before = PathTracingIntegrator::ConstructionCount();
		Check( PathTracingIntegrator::DestructionCount() == before,
		       "R18 baseline: construction/destruction counts are balanced before the stress loop "
		       "(no leaks carried over from earlier tests in this binary)" );

		// (a) CreateBeautyVariantPipeline -> PathTracingPelRasterizer, the
		// exact site P1-a was found in.  Build+release N pipelines; each
		// one constructs exactly one PathTracingIntegrator (the
		// rasterizer's own -- CreateBeautyVariantPipeline's internal
		// BeautyVariantDefaultShader also builds a PathTracingShaderOp,
		// which owns a SECOND PathTracingIntegrator -- see P2-c's forwarding
		// setters -- so each cycle actually constructs TWO).
		constexpr int kCycles = 32;
		for( int i = 0; i < kCycles; ++i )
		{
			IRasterizer* rast = nullptr;
			IRayCaster*  caster = nullptr;
			Check( CreateBeautyVariantPipeline( ViewportRenderMode::DeepReflect, &rast, &caster ),
			       "R18 stress-loop pipeline builds" );
			safe_release( rast );
			safe_release( caster );
		}

		// (b) The spectral PT rasterizer owns the same integrator type but is
		// not constructed by a BeautyVariant pipeline.  A no-render lifecycle
		// cycle is enough to pin its ownership path; reuse a real factory
		// caster so this remains a fully valid rasterizer construction.
		{
			IRasterizer* owner = nullptr;
			IRayCaster* caster = nullptr;
			const bool built = CreateBeautyVariantPipeline( ViewportRenderMode::DeepReflect, &owner, &caster );
			Check( built,
				"R18 spectral PT fixture caster builds" );
			if( built ) {
				ManifoldSolverConfig smsConfig;
				AdaptiveSamplingConfig adaptiveConfig;
				StabilityConfig stabilityConfig;
				IRasterizer* spectral = new PathTracingSpectralRasterizer(
					caster, 380.0, 780.0, 16, 1, smsConfig, adaptiveConfig,
					stabilityConfig, false, false );
				Check( spectral != nullptr, "R18 spectral PT rasterizer constructs" );
				safe_release( spectral );
			}
			safe_release( owner );
			safe_release( caster );
		}

		const long long afterConstruct = PathTracingIntegrator::ConstructionCount();
		Check( afterConstruct > before,
		       "R18: the stress loop actually constructed new PathTracingIntegrator instances "
		       "(sanity -- the counter hook is wired up and firing)" );

		// MONEY ASSERTION: every constructed integrator was also destroyed.
		// Pre-fix, each cycle's rasterizer-owned integrator leaked (refcount
		// stuck at 1), so DestructionCount() would permanently lag
		// ConstructionCount() by kCycles (or 2*kCycles, counting the
		// default-shader's own integrator too) after this loop -- verified
		// by temporarily restoring the extra `pIntegrator->addref()` in
		// PathTracingPelRasterizer's ctor and re-running: this assertion
		// fails with exactly that gap.
		const long long afterDestruct = PathTracingIntegrator::DestructionCount();
		std::printf( "  constructed=%lld destroyed=%lld (delta from baseline: +%lld constructed, +%lld destroyed)\n",
		             afterConstruct, afterDestruct, afterConstruct - before, afterDestruct - before );
		Check( afterDestruct == afterConstruct,
		       "MONEY ASSERTION (R18): every PathTracingIntegrator constructed by the stress loop was also "
		       "destroyed -- DestructionCount() == ConstructionCount(), i.e. no leaked rasterizer-owned "
		       "integrator (P1-a fix)" );
	}

	void TestNearestNeighborSubview()
	{
		std::printf( "R21: shared-multiview nearest-neighbor extraction...\n" );
		IRasterImage* source = nullptr;
		Check( RISE_API_CreateRISEColorRasterImage(
			&source, 4, 4, RISEColor( RISEPel( 0, 0, 0 ), 0.0 ) ),
			"4x4 source image constructs" );
		if( !source ) return;
		for( unsigned int y = 0; y < 4; ++y ) {
			for( unsigned int x = 0; x < 4; ++x ) {
				source->SetPEL( x, y,
					RISEColor( RISEPel( Scalar( x ), Scalar( y ), Scalar( 10 * y + x ) ),
						Scalar( 100 + 10 * y + x ) ) );
			}
		}
		IRasterImage* subview = nullptr;
		Check( CreateNearestNeighborSubview( *source, 2, 2, &subview ),
		       "4x4 -> 2x2 NNB extraction succeeds" );
		if( subview ) {
			const unsigned int expected[2] = { 1, 3 };
			bool exact = true;
			for( unsigned int y = 0; y < 2; ++y ) {
				for( unsigned int x = 0; x < 2; ++x ) {
					const RISEColor got = subview->GetPEL( x, y );
					const RISEColor want = source->GetPEL( expected[x], expected[y] );
					exact = exact
						&& got.base[0] == want.base[0]
						&& got.base[1] == want.base[1]
						&& got.base[2] == want.base[2]
						&& got.a == want.a;
				}
			}
			Check( exact,
			       "MONEY: center-sampled NNB preserves exact source colors and alpha" );
		}
		safe_release( subview );
		Check( !CreateNearestNeighborSubview( *source, 0, 2, &subview )
		    && subview == nullptr,
		       "zero-width NNB request fails closed and clears out-param" );
		safe_release( source );
	}
}   // anonymous namespace

int Run()
{
	std::printf( "=== ViewportRenderModeTest ===\n" );
	TestRegistryEnumeration();
	TestFindByName();
	TestCasterFactory();
	TestCAbi();
	TestSetViewModeCasterRefcounting();
	TestSkeletonMode();
	TestLiveModeSwitching();
	TestSceneReloadResetsToPreview();
	TestXrayAxis();
	TestPolishStateResetOnSwitch();
	TestVariantRegistryRows();
	TestBeautyVariantPipelineFactory();
	TestBeautyVariantLivePassPolicy();
	TestConcurrentAOVDataFlag();
	TestWantsDenoiseCAbi();
	TestIsVariantCAbi();
	TestControllerVariantModeLifecycle();
	TestClayRefcountDiscipline();
	TestBeautyVariantDefaultShaderPlumbing();
	TestRasterizerIntegratorLeakFix();
	TestNearestNeighborSubview();

	std::printf( "\n%d passed, %d failed\n", g_pass, g_fail );
	return g_fail == 0 ? 0 : 1;
}

} // namespace Suite_ViewportRenderModeTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "ViewportPaneConfigTest") == 0) {
		++ran;
		std::printf("\n--- [ViewportPaneConfigTest] ---\n");
		const int rc = Suite_ViewportPaneConfigTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ViewportPaneConfigTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ViewportPoseTest") == 0) {
		++ran;
		std::printf("\n--- [ViewportPoseTest] ---\n");
		const int rc = Suite_ViewportPoseTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ViewportPoseTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "ViewportRenderModeTest") == 0) {
		++ran;
		std::printf("\n--- [ViewportRenderModeTest] ---\n");
		const int rc = Suite_ViewportRenderModeTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite ViewportRenderModeTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== ViewportConfigAndPoseSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
