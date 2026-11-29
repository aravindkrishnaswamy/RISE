//////////////////////////////////////////////////////////////////////
//
//  SceneEditorBasicsSuiteTest.cpp
//  Consolidated SceneEditor basics, add-camera, animation-frames, and camera-angles tests.
//
//////////////////////////////////////////////////////////////////////

#include <cstdio>
#include <cstring>
#include <iostream>
#include <cassert>
#include <string>
#include "../src/Library/SceneEditor/SceneEdit.h"
#include "../src/Library/SceneEditor/EditHistory.h"
#include "../src/Library/SceneEditor/CancellableProgressCallback.h"
#include <cmath>
#include "../src/Library/Job.h"
#include "../src/Library/RISE_API.h"
#include "../src/Library/Cameras/CameraCommon.h"
#include "../src/Library/Cameras/PinholeCamera.h"
#include "../src/Library/Cameras/ThinLensCamera.h"
#include "../src/Library/Cameras/FisheyeCamera.h"
#include "../src/Library/Cameras/OrthographicCamera.h"
#include "../src/Library/Interfaces/ICamera.h"
#include "../src/Library/Interfaces/ICameraManager.h"
#include "../src/Library/Interfaces/IScenePriv.h"
#include "../src/Library/SceneEditor/CameraIntrospection.h"
#include "../src/Library/SceneEditor/SceneEditor.h"
#include <filesystem>
#include <fstream>
#include <atomic>
#include <thread>
#include "../src/Library/SceneEditor/SceneEditController.h"
#include "../src/Library/Parsers/ChunkDescriptor.h"

// ============================================================================
//  Sub-suite: SceneEditorBasicsTest (from SceneEditorBasicsTest.cpp)
// ============================================================================
namespace Suite_SceneEditorBasicsTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorBasicsTest.cpp - Phase 1 unit tests for the interactive
//    scene editor's data structures.
//
//  Covers the value-typed core (SceneEdit, EditHistory, Cancellable-
//  ProgressCallback) without requiring full scene construction.  The
//  end-to-end invariant-chain integration test (load a scene, apply
//  edits, render, undo, compare matrices) ships in Phase 2 alongside
//  the SceneEditController.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition )
	{
		passCount++;
	}
	else
	{
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

//////////////////////////////////////////////////////////////////////
// 1. SceneEdit value-type behaviour
//////////////////////////////////////////////////////////////////////

static void TestSceneEditOpClassification()
{
	std::cout << "Testing SceneEdit op classification..." << std::endl;

	// Object ops
	Check( SceneEdit::IsObjectOp( SceneEdit::TranslateObject ),    "TranslateObject is object op" );
	Check( SceneEdit::IsObjectOp( SceneEdit::RotateObjectArb ),    "RotateObjectArb is object op" );
	Check( SceneEdit::IsObjectOp( SceneEdit::SetObjectPosition ),  "SetObjectPosition is object op" );
	Check( SceneEdit::IsObjectOp( SceneEdit::SetObjectScale ),     "SetObjectScale is object op" );

	// Camera ops are NOT object ops
	Check( !SceneEdit::IsObjectOp( SceneEdit::OrbitCamera ),       "OrbitCamera is NOT object op" );
	Check( !SceneEdit::IsObjectOp( SceneEdit::PanCamera ),         "PanCamera is NOT object op" );

	// Camera ops
	Check( SceneEdit::IsCameraOp( SceneEdit::OrbitCamera ),        "OrbitCamera is camera op" );
	Check( SceneEdit::IsCameraOp( SceneEdit::SetCameraTransform ), "SetCameraTransform is camera op" );

	// Object ops are NOT camera ops
	Check( !SceneEdit::IsCameraOp( SceneEdit::TranslateObject ),   "TranslateObject is NOT camera op" );

	// Time op is neither
	Check( !SceneEdit::IsObjectOp( SceneEdit::SetSceneTime ),      "SetSceneTime is NOT object op" );
	Check( !SceneEdit::IsCameraOp( SceneEdit::SetSceneTime ),      "SetSceneTime is NOT camera op" );

	// Composite markers
	Check( SceneEdit::IsCompositeMarker( SceneEdit::CompositeBegin ), "CompositeBegin is composite marker" );
	Check( SceneEdit::IsCompositeMarker( SceneEdit::CompositeEnd ),   "CompositeEnd is composite marker" );
	Check( !SceneEdit::IsCompositeMarker( SceneEdit::TranslateObject ), "TranslateObject is NOT composite marker" );
}

static void TestSceneEditDefaultCtor()
{
	std::cout << "Testing SceneEdit default ctor..." << std::endl;

	SceneEdit e;
	Check( e.s == 0,         "default scalar is zero" );
	Check( e.prevTime == 0,  "default prevTime is zero" );

	// Default prevTransform is identity — verify diagonal.
	Check( e.prevTransform._00 == 1.0 && e.prevTransform._11 == 1.0
	    && e.prevTransform._22 == 1.0 && e.prevTransform._33 == 1.0,
	    "default prevTransform is identity (diagonal)" );
	Check( e.prevTransform._01 == 0.0 && e.prevTransform._10 == 0.0
	    && e.prevTransform._12 == 0.0 && e.prevTransform._21 == 0.0,
	    "default prevTransform is identity (off-diagonal sample)" );
}

//////////////////////////////////////////////////////////////////////
// 2. EditHistory behaviour
//////////////////////////////////////////////////////////////////////

static SceneEdit MakeTranslate( const char* name, Scalar dx )
{
	SceneEdit e;
	e.op = SceneEdit::TranslateObject;
	e.objectName = name;
	e.v3a = Vector3( dx, 0, 0 );
	return e;
}

static void TestEditHistoryPushPop()
{
	std::cout << "Testing EditHistory push/pop..." << std::endl;

	EditHistory h;
	Check( h.UndoDepth() == 0, "fresh history undo depth 0" );
	Check( h.RedoDepth() == 0, "fresh history redo depth 0" );

	h.Push( MakeTranslate( "sphere1", 1.0 ) );
	h.Push( MakeTranslate( "sphere1", 2.0 ) );
	h.Push( MakeTranslate( "sphere2", 3.0 ) );
	Check( h.UndoDepth() == 3, "after 3 pushes undo depth = 3" );

	SceneEdit popped;
	Check( h.PopForUndo( popped ), "first PopForUndo succeeds" );
	Check( popped.op == SceneEdit::TranslateObject,    "popped op is TranslateObject" );
	Check( std::strcmp( popped.objectName.c_str(), "sphere2" ) == 0,
	       "popped name is sphere2 (LIFO order)" );
	Check( h.UndoDepth() == 2, "after one undo, undo depth = 2" );
	Check( h.RedoDepth() == 1, "after one undo, redo depth = 1" );

	// Redo
	Check( h.PopForRedo( popped ), "PopForRedo succeeds" );
	Check( std::strcmp( popped.objectName.c_str(), "sphere2" ) == 0,
	       "redo restores sphere2" );
	Check( h.UndoDepth() == 3, "after redo, undo depth = 3" );
	Check( h.RedoDepth() == 0, "after redo, redo depth = 0" );

	// New push clears redo stack
	h.Push( MakeTranslate( "sphere3", 4.0 ) );
	SceneEdit dummy;
	h.PopForUndo( dummy );
	Check( h.RedoDepth() == 1, "redo non-empty after undo" );
	h.Push( MakeTranslate( "sphere4", 5.0 ) );
	Check( h.RedoDepth() == 0, "Push clears redo stack" );

	// Empty pop fails
	EditHistory empty;
	Check( !empty.PopForUndo( dummy ), "PopForUndo on empty fails" );
	Check( !empty.PopForRedo( dummy ), "PopForRedo on empty fails" );
}

static void TestEditHistoryDirtyTracking()
{
	std::cout << "Testing EditHistory dirty-object tracking..." << std::endl;

	EditHistory h;

	String sphere1( "sphere1" );
	String sphere2( "sphere2" );
	String sphere3( "sphere3" );

	Check( !h.IsObjectDirty( sphere1 ), "fresh history: sphere1 not dirty" );

	h.Push( MakeTranslate( "sphere1", 1.0 ) );
	Check( h.IsObjectDirty( sphere1 ),  "after push: sphere1 dirty" );
	Check( !h.IsObjectDirty( sphere2 ), "after push: sphere2 not dirty" );

	h.Push( MakeTranslate( "sphere2", 1.0 ) );
	Check( h.IsObjectDirty( sphere1 ),  "after both pushes: sphere1 still dirty" );
	Check( h.IsObjectDirty( sphere2 ),  "after both pushes: sphere2 dirty" );
	Check( !h.IsObjectDirty( sphere3 ), "sphere3 still not dirty" );

	// Camera op should NOT mark any object dirty.
	SceneEdit cam;
	cam.op = SceneEdit::OrbitCamera;
	cam.v3a = Vector3( 0.1, 0.05, 0 );
	h.Push( cam );
	Check( !h.IsObjectDirty( sphere3 ), "camera op doesn't dirty sphere3" );

	// Composite markers shouldn't dirty.
	SceneEdit cb;
	cb.op = SceneEdit::CompositeBegin;
	cb.objectName = "drag";
	h.Push( cb );
	Check( !h.IsObjectDirty( String("drag") ), "composite-begin label is not an object name" );

	h.Clear();
	Check( !h.IsObjectDirty( sphere1 ), "after Clear: sphere1 not dirty" );
	Check( h.UndoDepth() == 0,           "after Clear: undo empty" );
	Check( h.RedoDepth() == 0,           "after Clear: redo empty" );
}

static void TestEditHistoryCapacity()
{
	std::cout << "Testing EditHistory capacity bound..." << std::endl;

	const unsigned int CAP = 8;
	EditHistory h( CAP );
	for( unsigned int i = 0; i < CAP * 3; ++i )
	{
		char name[32];
		std::snprintf( name, sizeof(name), "obj%u", i );
		h.Push( MakeTranslate( name, static_cast<Scalar>(i) ) );
	}
	Check( h.UndoDepth() == CAP, "history bounded at maxEntries" );
}

//! S20 review round 1 P2-4: `TrimToMax` was entry-capped ONLY -- a
//! whole-document-payload op (`AgentDuplicateNode` / `AgentReplaceGeometry`
//! carry the pre- AND post-mutation Document text; `AgentRemoveChunks`
//! carries the pre-batch text) pushed up to the 1024-entry cap on a large
//! document is gigabytes of live memory the entry cap alone never notices.
//! `EditHistory::HeavyPayloadBytes_` + the byte-budget half of `TrimToMax`
//! close that gap; this pins the eviction with SYNTHETIC large payloads
//! (no real Document needed -- `EditHistory` is a pure value-typed stack)
//! against a tiny budget that isolates the byte path from the entry-cap path.
static SceneEdit MakeHeavyDuplicate( const char* tag, std::size_t payloadBytes )
{
	SceneEdit e;
	e.op                = SceneEdit::AgentDuplicateNode;
	e.objectName        = String( tag );
	e.propertyValue     = String( std::string( payloadBytes, 'A' ).c_str() );
	e.prevPropertyValue = String( std::string( payloadBytes, 'B' ).c_str() );
	return e;
}

static void TestEditHistoryByteBudget()
{
	std::cout << "Testing EditHistory byte budget (S20 review round 1 P2-4)..." << std::endl;

	// A generous entry cap (100) and a TINY byte budget (2000 bytes) --
	// isolates the byte-budget trim path from the entry-cap path: with only
	// 6 entries ever pushed, entry-cap trimming could never fire on its own
	// (6 << 100), so any eviction observed below is provably BYTE-driven.
	// Each entry below carries 1000 heavyweight bytes (500 'A's in
	// `propertyValue` + 500 'B's in `prevPropertyValue` -- AgentDuplicateNode
	// counts BOTH, the "2x" from the survey), so budget 2000 admits at most 2.
	{
		const unsigned int        kCap        = 100;
		const unsigned long long  kByteBudget = 2000;
		EditHistory h( kCap, kByteBudget );
		for( int i = 0; i < 6; ++i )
		{
			char tag[16];
			std::snprintf( tag, sizeof( tag ), "copy%d", i );
			h.Push( MakeHeavyDuplicate( tag, 500 ) );
		}
		Check( h.UndoDepth() < 6,
			"byte budget evicted at least one entry well before the entry cap (6 << 100) ever could" );
		Check( h.CurrentByteUsage() <= h.ByteBudget(),
			"post-trim byte usage is within budget" );
		Check( h.DidTrim(), "DidTrim() reports the byte-driven eviction" );
		Check( h.UndoDepth() >= 1, "at least the most recent entry survives" );
	}

	// Byte budget 0 disables the check entirely (entry-cap-only, the
	// pre-P2-4 contract) -- the same 6 heavy pushes against a generous entry
	// cap now keep every one of them.
	{
		EditHistory h2( 100, 0 );
		for( int i = 0; i < 6; ++i )
		{
			char tag[16];
			std::snprintf( tag, sizeof( tag ), "copy%d", i );
			h2.Push( MakeHeavyDuplicate( tag, 500 ) );
		}
		Check( h2.UndoDepth() == 6,
			"byte budget 0 disables byte-driven eviction -- entry-cap-only behaviour is unchanged" );
	}

	// A SINGLE entry whose payload alone exceeds the whole budget is still
	// RETAINED, never evicted to zero undoability -- the byte-budget trigger
	// shares the entry-cap composite branch's "never trim the last/only undo
	// unit" floor (TrimToMax's `mUndoStack.size() > 1` guard).
	{
		EditHistory h3( 100, 100 );
		h3.Push( MakeHeavyDuplicate( "huge", 5000 ) );
		Check( h3.UndoDepth() == 1, "a single over-budget entry is retained, not evicted to empty" );
		h3.Push( MakeHeavyDuplicate( "second", 5000 ) );
		Check( h3.UndoDepth() == 1,
			"pushing a second over-budget entry evicts the first -- still only the single newest survives" );
	}
}

//////////////////////////////////////////////////////////////////////
// 3. CancellableProgressCallback behaviour
//////////////////////////////////////////////////////////////////////

namespace {

class CountingProgress : public IProgressCallback
{
public:
	CountingProgress() : nCalls( 0 ), shouldContinue( true ) {}
	bool Progress( const double, const double ) override
	{
		++nCalls;
		return shouldContinue;
	}
	void SetTitle( const char* ) override {}

	int  nCalls;
	bool shouldContinue;
};

}  // namespace

static void TestPreparedRenderProgress()
{
	CountingProgress external;
	CancellableProgressCallback coordinator(&external);
	auto& prepared = coordinator.Prepared();
	Check(prepared.Progress(3, 8) && prepared.Fraction() == 0.375 && external.nCalls == 0,
		"prepared render publishes progress without calling external code");
	prepared.SetPaused(true);
	coordinator.RequestCancel();
	Check(prepared.IsCancelled() && !prepared.Progress(4, 8) && coordinator.WasCancellationObserved(),
		"coordinator cancellation releases a paused prepared render");
	const auto oldGeneration = prepared.Generation();
	coordinator.Reset();
	prepared.CancelGeneration(oldGeneration);
	Check(!prepared.IsCancelled() && prepared.Fraction() == 0 && prepared.Progress(1, 2),
		"a new render starts with fresh progress and controls");
	prepared.RequestCancel();
	Check(coordinator.WasCancellationObserved() && external.nCalls == 0,
		"UI cancellation reaches the coordinator without running the external callback");
}

static void TestCancellableProgressBasic()
{
	std::cout << "Testing CancellableProgressCallback..." << std::endl;

	CountingProgress inner;
	CancellableProgressCallback cancel( &inner );

	Check( !cancel.IsCancelRequested(), "fresh cancel callback not cancelled" );
	Check( cancel.Progress( 0.5, 1.0 ), "Progress returns true when not cancelled" );
	Check( inner.nCalls == 1, "inner callback was invoked" );

	cancel.RequestCancel();
	Check( cancel.IsCancelRequested(), "after RequestCancel, IsCancelRequested true" );
	Check( !cancel.Progress( 0.6, 1.0 ), "Progress returns false when cancelled" );
	// When cancelled, the inner callback should NOT be consulted (avoid
	// cost of the inner sink during shutdown).
	Check( inner.nCalls == 1, "inner callback NOT invoked when cancelled" );

	cancel.Reset();
	Check( !cancel.IsCancelRequested(), "after Reset, not cancelled" );
	Check( cancel.Progress( 0.7, 1.0 ), "Progress returns true after Reset" );
	Check( inner.nCalls == 2, "inner callback invoked after Reset" );
}

static void TestCancellableProgressInnerVeto()
{
	std::cout << "Testing CancellableProgressCallback inner-callback veto..." << std::endl;

	CountingProgress inner;
	inner.shouldContinue = false;  // Inner says "abort"

	CancellableProgressCallback cancel( &inner );

	Check( !cancel.Progress( 0.5, 1.0 ),
	       "when inner says abort, Progress returns false" );
	// External cancel atomic remains clean — inner's "abort" doesn't
	// retroactively trip our flag.
	Check( !cancel.IsCancelRequested(),
	       "inner abort does NOT trip external cancel flag" );
}

static void TestCancellableProgressNullInner()
{
	std::cout << "Testing CancellableProgressCallback with null inner..." << std::endl;

	CancellableProgressCallback cancel( 0 );
	Check( cancel.Progress( 0.5, 1.0 ),
	       "with null inner, Progress returns true (no veto)" );
	cancel.RequestCancel();
	Check( !cancel.Progress( 0.6, 1.0 ),
	       "with null inner, Progress respects cancel flag" );

	// SetTitle should be a no-op on null inner — just check it doesn't crash.
	cancel.SetTitle( "hello" );
}

//////////////////////////////////////////////////////////////////////
// main
//////////////////////////////////////////////////////////////////////

int Run()
{
	std::cout << "=== SceneEditor Basics Test (Phase 1) ===" << std::endl;

	TestSceneEditOpClassification();
	TestSceneEditDefaultCtor();
	TestEditHistoryPushPop();
	TestEditHistoryDirtyTracking();
	TestEditHistoryCapacity();
	TestEditHistoryByteBudget();
	TestPreparedRenderProgress();
	TestCancellableProgressBasic();
	TestCancellableProgressInnerVeto();
	TestCancellableProgressNullInner();

	std::cout << "\n=== Results: " << passCount << " passed, "
	          << failCount << " failed ===" << std::endl;

	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SceneEditorBasicsTest

// ============================================================================
//  Sub-suite: SceneEditorAddCameraTest (from SceneEditorAddCameraTest.cpp)
// ============================================================================
namespace Suite_SceneEditorAddCameraTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorAddCameraTest.cpp — End-to-end coverage for the
//  multi-camera "Add Camera" flow added in Phase 3 of the
//  interactive editor:
//
//    - CameraIntrospection::CaptureCameraSnapshot reads every field
//      from each of the four built-in camera types into a value-typed
//      snapshot.
//    - CameraIntrospection::AddCameraFromSnapshot rebuilds the camera
//      under a new name and the result is field-by-field identical
//      to the source.
//    - SceneEditor::Apply for SceneEdit::AddCamera promotes the new
//      camera to active and pushes an undo entry.
//    - Undo removes the new camera and restores the prior active.
//    - Redo re-creates the camera from the captured snapshot.
//    - Editing the source camera AFTER Apply does NOT change the
//      Redo'd camera — snapshot is captured at Apply time, not
//      re-read at Redo time.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

static bool ApproxEq( Scalar a, Scalar b, Scalar eps = 1e-9 )
{
	return std::fabs( a - b ) <= eps;
}

static bool ApproxEq( const Point3& a, const Point3& b, Scalar eps = 1e-9 )
{
	return ApproxEq( a.x, b.x, eps ) && ApproxEq( a.y, b.y, eps ) && ApproxEq( a.z, b.z, eps );
}

static bool ApproxEq( const Vector3& a, const Vector3& b, Scalar eps = 1e-9 )
{
	return ApproxEq( a.x, b.x, eps ) && ApproxEq( a.y, b.y, eps ) && ApproxEq( a.z, b.z, eps );
}

static bool ApproxEq( const Vector2& a, const Vector2& b, Scalar eps = 1e-9 )
{
	return ApproxEq( a.x, b.x, eps ) && ApproxEq( a.y, b.y, eps );
}

//////////////////////////////////////////////////////////////////////

// Attach a Film so the Add*Camera path can read default dims.
static void AttachFilm( Job& job )
{
	job.SetFilm( 64, 64, 1.0 );
}

static void AddPinhole( Job& job, const char* name,
                        const Point3& loc, const Point3& lookAt )
{
	double l[3]  = { loc.x, loc.y, loc.z };
	double la[3] = { lookAt.x, lookAt.y, lookAt.z };
	double up[3] = { 0, 1, 0 };
	double orient[3] = { 0, 0, 0 };
	double target[2] = { 0, 0 };
	job.AddPinholeCamera( name, l, la, up,
		Scalar( 0.785398 ),    // fov
		Scalar( 0.5 ),         // exposure
		Scalar( 0 ),           // scanningRate
		Scalar( 0 ),           // pixelRate
		orient, target,
		Scalar( 0 ),           // iso (off)
		Scalar( 0 ) );         // fstop
}

//////////////////////////////////////////////////////////////////////

static void TestPinholeSnapshotRoundTrip()
{
	std::cout << "Testing pinhole CaptureCameraSnapshot → AddCameraFromSnapshot field-for-field..." << std::endl;

	Job* pJob = new Job();
	AttachFilm( *pJob );
	AddPinhole( *pJob, "src", Point3( 1, 2, 3 ), Point3( 4, 5, 6 ) );

	ICamera* src = pJob->GetScene()->GetCameras()->GetItem( "src" );
	Check( src != 0, "source camera registered" );

	CameraSnapshot snap;
	Check( CameraIntrospection::CaptureCameraSnapshot( *src, snap ), "capture pinhole snapshot" );
	Check( snap.type == CameraSnapshot::Pinhole, "snapshot type = Pinhole" );
	Check( ApproxEq( Point3(snap.location[0], snap.location[1], snap.location[2]), Point3( 1, 2, 3 ) ),
	       "location captured" );
	Check( ApproxEq( Point3(snap.lookat[0], snap.lookat[1], snap.lookat[2]), Point3( 4, 5, 6 ) ),
	       "lookat captured" );
	Check( ApproxEq( snap.fov, 0.785398 ), "fov captured" );
	Check( ApproxEq( snap.exposure, 0.5 ), "exposure captured" );

	Check( CameraIntrospection::AddCameraFromSnapshot( *pJob, String( "clone" ), snap ),
	       "add clone from snapshot" );

	ICamera* cln = pJob->GetScene()->GetCameras()->GetItem( "clone" );
	Check( cln != 0, "clone registered" );
	const CameraCommon* srcC = dynamic_cast<const CameraCommon*>( src );
	const CameraCommon* clnC = dynamic_cast<const CameraCommon*>( cln );
	const PinholeCamera* srcP = dynamic_cast<const PinholeCamera*>( src );
	const PinholeCamera* clnP = dynamic_cast<const PinholeCamera*>( cln );
	Check( srcC && clnC && srcP && clnP, "both clones are PinholeCamera" );
	if( srcC && clnC ) {
		Check( ApproxEq( srcC->GetRestLocation(), clnC->GetRestLocation() ), "rest location identical" );
		Check( ApproxEq( srcC->GetStoredLookAt(), clnC->GetStoredLookAt() ), "stored lookat identical" );
		Check( ApproxEq( srcC->GetStoredUp(),     clnC->GetStoredUp() ),     "stored up identical" );
		Check( ApproxEq( srcC->GetExposureTimeStored(), clnC->GetExposureTimeStored() ),
		       "exposure identical" );
	}
	if( srcP && clnP ) {
		Check( ApproxEq( srcP->GetFovStored(), clnP->GetFovStored() ), "fov identical" );
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////

static void TestThinLensSnapshotRoundTrip()
{
	std::cout << "Testing thinlens CaptureCameraSnapshot field round-trip..." << std::endl;

	Job* pJob = new Job();
	AttachFilm( *pJob );

	double loc[3] = { 0, 0, 5 };
	double la[3]  = { 0, 0, 0 };
	double up[3]  = { 0, 1, 0 };
	double orient[3] = { 0, 0, 0 };
	double target[2] = { 0, 0 };
	pJob->AddThinlensCamera( "src", loc, la, up,
		36.0,      // sensorSize (mm)
		50.0,      // focalLength (mm)
		2.8,       // fstop
		5.0,       // focusDistance
		1.0,       // sceneUnitMeters
		0.5, 0, 0, // exposure / scanningRate / pixelRate
		orient, target,
		6,         // apertureBlades
		0.1,       // apertureRotation (rad)
		1.0,       // anamorphicSqueeze
		0, 0,      // tiltX, tiltY
		0, 0,      // shiftX, shiftY
		100.0 );   // iso

	ICamera* src = pJob->GetScene()->GetCameras()->GetItem( "src" );
	Check( src != 0, "thinlens source registered" );

	CameraSnapshot snap;
	Check( CameraIntrospection::CaptureCameraSnapshot( *src, snap ), "capture thinlens snapshot" );
	Check( snap.type == CameraSnapshot::ThinLens, "snapshot type = ThinLens" );
	Check( ApproxEq( snap.sensorSize, 36.0 ), "sensorSize captured" );
	Check( ApproxEq( snap.focalLength, 50.0 ), "focalLength captured" );
	Check( ApproxEq( snap.fstop, 2.8 ), "fstop captured" );
	Check( ApproxEq( snap.focusDistance, 5.0 ), "focusDistance captured" );
	Check( snap.apertureBlades == 6u, "apertureBlades captured" );
	Check( ApproxEq( snap.iso, 100.0 ), "iso captured" );

	Check( CameraIntrospection::AddCameraFromSnapshot( *pJob, String( "clone" ), snap ),
	       "add thinlens clone from snapshot" );
	const ThinLensCamera* clnT = dynamic_cast<const ThinLensCamera*>(
		pJob->GetScene()->GetCameras()->GetItem( "clone" ) );
	Check( clnT != 0, "clone is ThinLensCamera" );
	if( clnT ) {
		Check( ApproxEq( clnT->GetSensorSize(), 36.0 ), "clone sensorSize identical" );
		Check( ApproxEq( clnT->GetFstop(), 2.8 ), "clone fstop identical" );
		Check( clnT->GetApertureBlades() == 6u, "clone apertureBlades identical" );
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////

static void TestFisheyeSnapshotRoundTrip()
{
	std::cout << "Testing fisheye CaptureCameraSnapshot field round-trip..." << std::endl;

	Job* pJob = new Job();
	AttachFilm( *pJob );

	double loc[3] = { 0, 0, 0 };
	double la[3]  = { 1, 0, 0 };
	double up[3]  = { 0, 1, 0 };
	double orient[3] = { 0, 0, 0 };
	double target[2] = { 0, 0 };
	pJob->AddFisheyeCamera( "src", loc, la, up,
		1.0, 0, 0,    // exposure / scanningRate / pixelRate
		orient, target,
		2.5 );        // fisheye scale

	CameraSnapshot snap;
	Check( CameraIntrospection::CaptureCameraSnapshot(
		*pJob->GetScene()->GetCameras()->GetItem( "src" ), snap ), "capture fisheye" );
	Check( snap.type == CameraSnapshot::Fisheye, "snapshot type = Fisheye" );
	Check( ApproxEq( snap.fisheyeScale, 2.5 ), "fisheyeScale captured" );

	Check( CameraIntrospection::AddCameraFromSnapshot( *pJob, String( "clone" ), snap ),
	       "add fisheye clone" );
	const FisheyeCamera* clnF = dynamic_cast<const FisheyeCamera*>(
		pJob->GetScene()->GetCameras()->GetItem( "clone" ) );
	Check( clnF != 0, "clone is FisheyeCamera" );
	if( clnF ) {
		Check( ApproxEq( clnF->GetScaleStored(), 2.5 ), "clone scale identical" );
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////

static void TestOrthographicSnapshotRoundTrip()
{
	std::cout << "Testing orthographic CaptureCameraSnapshot field round-trip..." << std::endl;

	Job* pJob = new Job();
	AttachFilm( *pJob );

	double loc[3] = { 0, 0, 10 };
	double la[3]  = { 0, 0, 0 };
	double up[3]  = { 0, 1, 0 };
	double orient[3] = { 0, 0, 0 };
	double target[2] = { 0, 0 };
	double vp[2] = { 2.0, 3.0 };
	pJob->AddOrthographicCamera( "src", loc, la, up,
		vp, 0.25, 0, 0, orient, target );

	CameraSnapshot snap;
	Check( CameraIntrospection::CaptureCameraSnapshot(
		*pJob->GetScene()->GetCameras()->GetItem( "src" ), snap ), "capture ortho" );
	Check( snap.type == CameraSnapshot::Orthographic, "snapshot type = Orthographic" );
	Check( ApproxEq( snap.viewportScale[0], 2.0 ) && ApproxEq( snap.viewportScale[1], 3.0 ),
	       "viewportScale captured" );

	Check( CameraIntrospection::AddCameraFromSnapshot( *pJob, String( "clone" ), snap ),
	       "add ortho clone" );
	const OrthographicCamera* clnO = dynamic_cast<const OrthographicCamera*>(
		pJob->GetScene()->GetCameras()->GetItem( "clone" ) );
	Check( clnO != 0, "clone is OrthographicCamera" );
	if( clnO ) {
		const Vector2 vs = clnO->GetViewportScaleStored();
		Check( ApproxEq( vs, Vector2( 2.0, 3.0 ) ), "clone viewportScale identical" );
	}

	pJob->release();
}

//////////////////////////////////////////////////////////////////////

static void TestAddCameraUndoRedo()
{
	std::cout << "Testing SceneEdit::AddCamera Apply / Undo / Redo round-trip..." << std::endl;

	Job* pJob = new Job();
	AttachFilm( *pJob );
	AddPinhole( *pJob, "main", Point3( 0, 0, 5 ), Point3( 0, 0, 0 ) );
	pJob->SetActiveCamera( "main" );

	SceneEditor editor( *pJob->GetScene() );
	editor.SetJob( pJob );

	// Build the snapshot from the active camera.
	CameraSnapshot snap;
	Check( CameraIntrospection::CaptureCameraSnapshot(
		*pJob->GetScene()->GetCamera(), snap ), "capture active for clone" );

	SceneEdit edit;
	edit.op = SceneEdit::AddCamera;
	edit.objectName = String( "main_copy" );
	edit.cameraSnapshot = snap;
	Check( editor.Apply( edit ), "Apply AddCamera succeeds" );

	// New camera is registered and active.
	Check( pJob->GetScene()->GetCameras()->GetItem( "main_copy" ) != 0,
	       "post-Apply clone is registered" );
	Check( pJob->GetActiveCameraName() == std::string( "main_copy" ),
	       "post-Apply active camera = new clone" );

	// Undo removes the clone and restores prior active.
	Check( editor.Undo(), "Undo AddCamera succeeds" );
	Check( pJob->GetScene()->GetCameras()->GetItem( "main_copy" ) == 0,
	       "post-Undo clone is removed" );
	Check( pJob->GetActiveCameraName() == std::string( "main" ),
	       "post-Undo active restored to prior" );

	// Redo recreates the clone with the captured field set.
	Check( editor.Redo(), "Redo AddCamera succeeds" );
	Check( pJob->GetScene()->GetCameras()->GetItem( "main_copy" ) != 0,
	       "post-Redo clone is back" );
	Check( pJob->GetActiveCameraName() == std::string( "main_copy" ),
	       "post-Redo active = clone" );

	pJob->release();
}

//////////////////////////////////////////////////////////////////////

// Regression: snapshot is captured at Apply time, so editing the
// source camera AFTER Apply must NOT change the clone's Redo'd state.
// This is the property that justifies the embedded snapshot vs
// re-reading from a source-name reference at Redo time.
static void TestRedoUsesCapturedSnapshot()
{
	std::cout << "Testing Redo uses captured snapshot, not re-read source state..." << std::endl;

	Job* pJob = new Job();
	AttachFilm( *pJob );
	AddPinhole( *pJob, "main", Point3( 1, 2, 3 ), Point3( 0, 0, 0 ) );
	pJob->SetActiveCamera( "main" );

	SceneEditor editor( *pJob->GetScene() );
	editor.SetJob( pJob );

	CameraSnapshot snap;
	CameraIntrospection::CaptureCameraSnapshot( *pJob->GetScene()->GetCamera(), snap );

	SceneEdit edit;
	edit.op = SceneEdit::AddCamera;
	edit.objectName = String( "main_copy" );
	edit.cameraSnapshot = snap;
	editor.Apply( edit );

	// Source camera was cloned with location (1,2,3).
	const PinholeCamera* clone =
		dynamic_cast<const PinholeCamera*>( pJob->GetScene()->GetCameras()->GetItem( "main_copy" ) );
	Check( clone && ApproxEq( clone->GetRestLocation(), Point3( 1, 2, 3 ) ),
	       "fresh clone matches source (1,2,3)" );

	// Undo, then mutate the source camera to a different location.
	editor.Undo();
	if( PinholeCamera* src =
		dynamic_cast<PinholeCamera*>( pJob->GetScene()->GetCameras()->GetItem( "main" ) ) )
	{
		src->SetLocation( Point3( 99, 99, 99 ) );
		src->RegenerateData();
	}

	// Redo — clone should STILL be at (1,2,3), NOT (99,99,99).
	editor.Redo();
	clone = dynamic_cast<const PinholeCamera*>( pJob->GetScene()->GetCameras()->GetItem( "main_copy" ) );
	Check( clone && ApproxEq( clone->GetRestLocation(), Point3( 1, 2, 3 ) ),
	       "Redo'd clone retains Apply-time snapshot, ignores post-Apply edits to source" );

	pJob->release();
}

//////////////////////////////////////////////////////////////////////

int Run()
{
	TestPinholeSnapshotRoundTrip();
	TestThinLensSnapshotRoundTrip();
	TestFisheyeSnapshotRoundTrip();
	TestOrthographicSnapshotRoundTrip();
	TestAddCameraUndoRedo();
	TestRedoUsesCapturedSnapshot();

	std::cout << std::endl;
	std::cout << "Results: " << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SceneEditorAddCameraTest

// ============================================================================
//  Sub-suite: SceneEditorAnimationFramesTest (from SceneEditorAnimationFramesTest.cpp)
// ============================================================================
namespace Suite_SceneEditorAnimationFramesTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorAnimationFramesTest.cpp - Coverage for the interactive
//    editor's "Animation" accordion Category: enumerating the scene's
//    named animations, and the single editable property (frame count
//    of the active animation) that lets the user make the rendered /
//    previewed clip longer or shorter.
//
//    Exercises the GUI-only path (SceneEditController per-category
//    property build + SetPropertyForCategory) that the CLI can't reach:
//      - Category::Animation lists every named animation.
//      - The "frames" property reports the ACTIVE animation's
//        num_frames as an editable UInt.
//      - Editing it updates num_frames (verified via GetAnimationOptions)
//        while preserving the time range; garbage / zero is rejected.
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

static Job* MakeCstJob( std::string& outPath )
{
	const std::filesystem::path source =
		std::filesystem::path( "scenes/Tests/Animation/named_animations.RISEscene" );
	const std::filesystem::path target =
		std::filesystem::temp_directory_path() /
		"rise_scene_editor_animation_frames.RISEscene";
	std::ifstream in( source, std::ios::binary );
	std::ofstream out( target, std::ios::binary | std::ios::trunc );
	out << in.rdbuf();
	out.close();
	outPath = target.string();

	Job* job = new Job();
	Check( in.good() || in.eof(), "opened named-animation fixture" );
	Check( job->LoadAsciiSceneViaCst( outPath.c_str() ),
		"loaded named-animation fixture through retained CST path" );
	return job;
}

static Job* MakeNoAnimationCstJob( std::string& outPath )
{
	const std::filesystem::path target =
		std::filesystem::temp_directory_path() /
		"rise_scene_editor_dynamic_timeline.RISEscene";
	std::ofstream out( target, std::ios::binary | std::ios::trunc );
	out <<
		"RISE ASCII SCENE 7\n"
		"standard_shader\n{\n\tname global\n\tshaderop DefaultPathTracing\n}\n"
		"pathtracing_pel_rasterizer\n{\n\tsamples 1\n\tmax_diffuse_bounce 0\n}\n"
		"film\n{\n\twidth 16\n\theight 16\n}\n"
		"pinhole_camera\n{\n\tname cam\n\tlocation 0 0 5\n\tlookat 0 0 0\n"
		"\tup 0 1 0\n\tfov 45\n}\n";
	out.close();
	outPath = target.string();

	Job* job = new Job();
	Check( job->LoadAsciiSceneViaCst( outPath.c_str() ),
		"loaded no-animation fixture through retained CST path" );
	return job;
}

static int FindFramesRow( SceneEditController& c )
{
	using Cat = SceneEditController::Category;
	const unsigned int n = c.PropertyCountFor( Cat::Animation );
	for( unsigned int i = 0; i < n; ++i ) {
		if( c.PropertyNameFor( Cat::Animation, i ) == String( "frames" ) ) {
			return static_cast<int>( i );
		}
	}
	return -1;
}

static unsigned int ActiveNumFrames( Job& job )
{
	double ts = 0, te = 1; unsigned int nf = 0; bool df = false, invf = false;
	job.GetAnimationOptions( ts, te, nf, df, invf );
	return nf;
}

int Run()
{
	using Cat = SceneEditController::Category;
	std::cout << "SceneEditorAnimationFramesTest" << std::endl;

	std::string scenePath;
	Job* pJob = MakeCstJob( scenePath );

	{
	SceneEditController c( *pJob, /*interactiveRasterizer*/ 0 );

	// --- The Animation category lists both named animations ---
	Check( c.CategoryEntityCount( Cat::Animation ) == 2, "Animation category lists 2 animations" );

	// --- Selecting the section surfaces an editable "frames" row ---
	c.ForTest_SetSelection( Cat::Animation, String( "Slide" ) );
	c.RefreshProperties();

	const int row = FindFramesRow( c );
	Check( row >= 0, "Animation section exposes a 'frames' property" );
	if( row >= 0 ) {
		Check( c.PropertyValueFor( Cat::Animation, row ) == String( "24" ),
		       "frames row reports the active animation's num_frames (24)" );
		Check( c.PropertyEditableFor( Cat::Animation, row ) == true,
		       "frames row is editable" );
		Check( c.PropertyKindFor( Cat::Animation, row ) == static_cast<int>( ValueKind::UInt ),
		       "frames row kind is UInt" );
	}

	// --- Editing the frame count updates num_frames, preserving the range ---
	Check( c.SetPropertyForCategory( Cat::Animation, String( "frames" ), String( "60" ) ),
	       "SetPropertyForCategory(frames=60) succeeds" );
	Check( ActiveNumFrames( *pJob ) == 60, "active animation num_frames is now 60" );
	Check( c.HasUnsavedChanges(), "animation frame edit marks the retained Document dirty" );
	Check( std::string( c.SerializedSceneText().c_str() ).find( "num_frames\t\t60" ) != std::string::npos,
		"animation frame edit persists as animation.num_frames in the CST" );
	{
		double ts = 0, te = 1; unsigned int nf = 0; bool df = false, invf = false;
		pJob->GetAnimationOptions( ts, te, nf, df, invf );
		Check( ts == 0.0 && te == 1.0, "editing frames preserved the time range (0..1)" );
	}

	c.Undo();
	Check( ActiveNumFrames( *pJob ) == 24, "Undo restores the live animation frame count" );
	c.Redo();
	Check( ActiveNumFrames( *pJob ) == 60, "Redo restores the edited live animation frame count" );

	const SaveResult save = c.RequestSave( scenePath );
	Check( Succeeded( save.status ), "saving the animation frame edit succeeds" );
	Check( !c.HasUnsavedChanges(), "successful save clears animation dirty state" );
	Job* reloaded = new Job();
	Check( reloaded->LoadAsciiSceneViaCst( scenePath.c_str() ),
		"saved animation scene reloads through CST" );
	Check( ActiveNumFrames( *reloaded ) == 60,
		"saved/reloaded animation preserves the edited frame count" );
	reloaded->release();

	// The refreshed row reflects the new value.
	c.RefreshProperties();
	{
		const int row2 = FindFramesRow( c );
		Check( row2 >= 0 && c.PropertyValueFor( Cat::Animation, row2 ) == String( "60" ),
		       "frames row re-reads as 60 after the edit" );
	}

	// --- Garbage / zero is rejected; num_frames is left unchanged ---
	Check( !c.SetPropertyForCategory( Cat::Animation, String( "frames" ), String( "0" ) ),
	       "frames=0 is rejected" );
	Check( !c.SetPropertyForCategory( Cat::Animation, String( "frames" ), String( "abc" ) ),
	       "frames=abc is rejected" );
	Check( ActiveNumFrames( *pJob ) == 60, "num_frames unchanged after rejected edits" );

	// --- Any-thread D2 edits vs UI metadata/history polling ---
	// The animation getter and Undo/Redo labels are polled by both shells.
	// Repeated D2 frame edits replace the Job graph and push EditHistory;
	// concurrent reads must either return one coherent generation or the
	// documented transient empty/false fallback, never touch freed graph or
	// deque storage.
	std::atomic<bool> stopReader{ false };
	std::atomic<bool> sawBadFrames{ false };
	std::atomic<unsigned int> successfulReads{ 0 };
	std::thread reader( [&] {
		while( !stopReader.load( std::memory_order_acquire ) ) {
			double ts = 0, te = 1;
			unsigned int nf = 0;
			if( c.GetAnimationOptions( ts, te, nf ) ) {
				if( nf != 60u && nf != 61u ) {
					sawBadFrames.store( true, std::memory_order_release );
				}
				successfulReads.fetch_add( 1, std::memory_order_relaxed );
			}
			c.UndoLabel();
			c.RedoLabel();
			std::this_thread::yield();
		}
	} );
	for( unsigned int i = 0; i < 20; ++i ) {
		const String value( ( i & 1u ) ? "60" : "61" );
		Check( c.SetPropertyForCategory( Cat::Animation, String( "frames" ), value ),
		       "concurrent D2 animation edit applies" );
		std::this_thread::yield();
	}
	stopReader.store( true, std::memory_order_release );
	reader.join();
	Check( successfulReads.load( std::memory_order_acquire ) > 0,
	       "concurrent UI poll observed animation snapshots" );
	Check( !sawBadFrames.load( std::memory_order_acquire ),
	       "concurrent animation getter returned only coherent frame counts" );
	Check( ActiveNumFrames( *pJob ) == 60,
	       "concurrency stress leaves the active animation at the final value" );
	}

	pJob->release();
	std::remove( scenePath.c_str() );

	// --- Live timeline presence follows an agent insert after load ---
	// Both platform shells poll this controller snapshot.  This is the
	// regression topology for a scene whose timeline UI was absent at load,
	// then whose first timeline was inserted by the live agent.
	std::string dynamicScenePath;
	Job* dynamicJob = MakeNoAnimationCstJob( dynamicScenePath );
	{
		SceneEditController c( *dynamicJob, /*interactiveRasterizer*/ 0 );
		bool hasAnimation = true;
		Check( c.GetHasAnimation( hasAnimation ) && !hasAnimation,
		       "live animation snapshot starts false before any timeline" );

		bool apiHasAnimation = true;
		Check( RISE_API_SceneEditController_GetHasAnimation( &c, &apiHasAnimation )
		       && !apiHasAnimation,
		       "C API live animation snapshot starts false" );

		const char* timeline =
			"timeline\n"
			"{\n"
			"\telement_type camera\n"
			"\telement cam\n"
			"\tparam orientation\n"
			"\ttime 0\n"
			"\tvalue 0 0 0\n"
			"\ttime 1\n"
			"\tvalue 0 90 0\n"
			"}\n";
		const SceneEditController::AgentCommitResult inserted =
			c.ApplyAgentInsertChunk( String( timeline ), nullptr );
		Check( inserted.applied, "agent inserts the first live timeline" );

		hasAnimation = false;
		Check( c.GetHasAnimation( hasAnimation ) && hasAnimation,
		       "live animation snapshot turns true after agent timeline insert" );
		apiHasAnimation = false;
		Check( RISE_API_SceneEditController_GetHasAnimation( &c, &apiHasAnimation )
		       && apiHasAnimation,
		       "C API live animation snapshot turns true after agent timeline insert" );
	}
	dynamicJob->release();
	std::remove( dynamicScenePath.c_str() );

	std::cout << "\n" << passCount << " passed, " << failCount << " failed" << std::endl;
	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SceneEditorAnimationFramesTest

// ============================================================================
//  Sub-suite: SceneEditorCameraAnglesTest (from SceneEditorCameraAnglesTest.cpp)
// ============================================================================
namespace Suite_SceneEditorCameraAnglesTest {
//////////////////////////////////////////////////////////////////////
//
//  SceneEditorCameraAnglesTest.cpp — End-to-end tests for the
//  angle-driven camera ops (OrbitCamera mutates target_orientation,
//  RollCamera mutates orientation.z) and their undo round-trip.
//
//  These ops are the source of truth for orbit and roll: the
//  parameters they mutate (target_orientation and orientation) are
//  declared in the .RISEscene parser descriptor, are keyframable
//  through CameraCommon's existing TARGET_ORIENTATION_ID and
//  ORIENTATION_ID animator IDs, and round-trip through the parser.
//  The key correctness property tested here is that:
//
//    - OrbitCamera changes only target_orientation and not vPosition.
//    - RollCamera changes only orientation.z and not the rest.
//    - Undo restores the previous angular state byte-for-byte.
//
//////////////////////////////////////////////////////////////////////



using namespace RISE;
using namespace RISE::Implementation;

static int passCount = 0;
static int failCount = 0;

static void Check( bool condition, const char* testName )
{
	if( condition ) {
		passCount++;
	} else {
		failCount++;
		std::cout << "  FAIL: " << testName << std::endl;
	}
}

static bool ApproxEq( Scalar a, Scalar b, Scalar eps = 1e-9 )
{
	return std::fabs( a - b ) <= eps;
}

static bool ApproxEq( const Vector2& a, const Vector2& b, Scalar eps = 1e-9 )
{
	return ApproxEq( a.x, b.x, eps ) && ApproxEq( a.y, b.y, eps );
}

static bool ApproxEq( const Vector3& a, const Vector3& b, Scalar eps = 1e-9 )
{
	return ApproxEq( a.x, b.x, eps )
	    && ApproxEq( a.y, b.y, eps )
	    && ApproxEq( a.z, b.z, eps );
}

static bool ApproxEq( const Point3& a, const Point3& b, Scalar eps = 1e-9 )
{
	return ApproxEq( a.x, b.x, eps )
	    && ApproxEq( a.y, b.y, eps )
	    && ApproxEq( a.z, b.z, eps );
}

static void AttachDefaultCamera( Job& job )
{
	ICamera* pCam = nullptr;
	if( !RISE_API_CreatePinholeCamera(
		&pCam,
		Point3( 0, 0, 5 ),
		Point3( 0, 0, 0 ),
		Vector3( 0, 1, 0 ),
		Scalar( 0.785398 ),
		64, 64,
		Scalar( 1 ),
		Scalar( 0 ),
		Scalar( 0 ),
		Scalar( 0 ),
		Vector3( 0, 0, 0 ),   // orientation (pitch, yaw, roll)
		Vector2( 0, 0 ) ) )   // target_orientation (theta, phi)
	{
		return;
	}
	if( IScenePriv* scene = job.GetScene() ) {
		scene->AddCamera( "default", pCam );
	}
	pCam->release();
}

//////////////////////////////////////////////////////////////////////

static void TestOrbitMutatesTargetOrientation()
{
	std::cout << "Testing OrbitCamera mutates target_orientation, not the rest position..." << std::endl;

	Job* pJob = new Job();
	AttachDefaultCamera( *pJob );
	SceneEditor editor( *pJob->GetScene() );

	auto* cam = dynamic_cast<CameraCommon*>( pJob->GetScene()->GetCameraMutable() );
	Check( cam != nullptr, "camera is CameraCommon" );

	// Two positions are exposed by CameraCommon and must be
	// distinguished here:
	//   - GetLocation()      = frame.GetOrigin()  (POST-orbit, what
	//                          the rasterizer renders from).  WILL
	//                          change under OrbitCamera because the
	//                          orbit rotates the eye around lookat.
	//   - GetRestLocation()  = vPosition          (PRE-orbit rest).
	//                          Must NOT change under OrbitCamera —
	//                          orbit is parametrised as angles, NOT
	//                          baked into vPosition.  This is the
	//                          field shown in the editor properties
	//                          panel as "location".
	const Point3  rest0 = cam->GetRestLocation();
	const Point3  loc0  = cam->GetLocation();
	const Vector2 t0    = cam->GetTargetOrientation();
	const Vector3 o0    = cam->GetEulerOrientation();

	SceneEdit edit;
	edit.op  = SceneEdit::OrbitCamera;
	edit.v3a = Vector3( 100, 50, 0 );   // 100px phi delta, 50px theta delta
	Check( editor.Apply( edit ), "Apply OrbitCamera succeeds" );

	const Vector2 t1 = cam->GetTargetOrientation();
	const Vector3 o1 = cam->GetEulerOrientation();

	Check( ApproxEq( o0, o1 ),  "OrbitCamera does NOT mutate orientation (pitch/yaw/roll)" );
	Check( !ApproxEq( t0, t1 ), "OrbitCamera DOES mutate target_orientation" );
	// 100 px × 0.0087 rad/px = 0.87 rad delta on phi (.y).
	// X axis is NEGATED for grab-the-scene feel — drag-right
	// (positive v3a.x) yields a NEGATIVE phi delta so the scene
	// appears to rotate toward the pointer.
	Check( ApproxEq( t1.y - t0.y, -100 * 0.0087, 1e-6 ), "phi delta matches -v3a.x × 0.0087 (grab-world X)" );
	Check( ApproxEq( t1.x - t0.x,  50 * 0.0087, 1e-6 ), "theta delta matches v3a.y × 0.0087" );

	// The rest position (vPosition, what the panel shows as "location")
	// must NOT change.  This is the regression test for the user's
	// bug report: "orbit appears to change camera location".
	Check( ApproxEq( cam->GetRestLocation(), rest0 ),
	       "OrbitCamera does NOT mutate vPosition (panel 'location' field)" );

	// Roundtrip: zero out target_orientation manually and verify
	// GetLocation returns to its original value.  If OrbitCamera had
	// baked the orbit into vPosition, this would NOT happen — the
	// camera would still be at the orbited location.
	cam->SetTargetOrientation( Vector2( 0, 0 ) );
	cam->RegenerateData();
	Check( ApproxEq( cam->GetLocation(), loc0, 1e-6 ),
	       "zeroing target_orientation restores GetLocation — orbit is angle-stored, not position-baked" );

	// Restore the orbited state and verify Undo brings the angles
	// back to the original.
	cam->SetTargetOrientation( t1 );
	cam->RegenerateData();
	Check( editor.Undo(), "Undo OrbitCamera succeeds" );
	Check( ApproxEq( cam->GetTargetOrientation(), t0 ), "Undo restores target_orientation" );
	Check( ApproxEq( cam->GetLocation(), loc0, 1e-6 ), "post-Undo GetLocation equals pre-Apply location" );
	Check( ApproxEq( cam->GetRestLocation(), rest0 ), "post-Undo rest position unchanged" );

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
//
//  Regression for the orbit↔pan/zoom interaction.  Before the fix,
//  Pan/Zoom mutated `vPosition` based on the POST-orbit eye position;
//  Recompute then re-applied the orbit on top of the new vPosition,
//  double-applying the rotation.  Symptoms: any non-zero
//  target_orientation made pan/zoom drift unpredictably and broke
//  Undo (which captured POST-orbit GetLocation as the "previous"
//  vPosition).
//
//  The post-fix invariant is: with non-zero target_orientation, the
//  identity Apply(Pan delta) / Undo() round-trips both rest position
//  and post-orbit eye position to within FP epsilon.
//
static void TestPanComposesWithOrbit()
{
	std::cout << "Testing PanCamera composes correctly with non-zero orbit..." << std::endl;

	Job* pJob = new Job();
	AttachDefaultCamera( *pJob );
	SceneEditor editor( *pJob->GetScene() );

	auto* cam = dynamic_cast<CameraCommon*>( pJob->GetScene()->GetCameraMutable() );

	// Pre-orbit the camera so target_orientation is non-zero.
	cam->SetTargetOrientation( Vector2( 0.3, 0.7 ) );
	cam->RegenerateData();

	const Point3  rest0  = cam->GetRestLocation();
	const Point3  eye0   = cam->GetLocation();
	const Vector2 t0     = cam->GetTargetOrientation();

	SceneEdit pan;
	pan.op  = SceneEdit::PanCamera;
	pan.v3a = Vector3( 25, -10, 0 );
	Check( editor.Apply( pan ), "Apply PanCamera succeeds" );

	// target_orientation must NOT change under pan.
	Check( ApproxEq( cam->GetTargetOrientation(), t0 ),
	       "Pan does not mutate target_orientation" );
	// Rest position must move (the pan delta in screen space).
	Check( !ApproxEq( cam->GetRestLocation(), rest0 ),
	       "Pan moves vPosition" );

	// Undo: rest position AND post-orbit eye must round-trip exactly.
	// Before the fix, Undo would write the POST-orbit eye back into
	// vPosition, then Recompute would re-rotate it — the pre-edit
	// eye position would NOT be recoverable.
	Check( editor.Undo(), "Undo PanCamera succeeds" );
	Check( ApproxEq( cam->GetRestLocation(), rest0, 1e-9 ),
	       "Undo restores vPosition (rest) exactly" );
	Check( ApproxEq( cam->GetLocation(), eye0, 1e-6 ),
	       "Undo restores post-orbit eye exactly under non-zero target_orientation" );

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
//
//  Regression for zoom-after-orbit.  Pre-fix, ZoomCamera computed
//  the dolly direction from the POST-orbit eye → look-at vector and
//  applied it to vPosition.  Recompute then re-rotated that delta
//  by target_orientation, so the post-orbit eye moved in a direction
//  that was the orbit applied TWICE — for a 90° orbit that's
//  perpendicular to "toward look-at", i.e. the camera dollies
//  sideways.
//
//  Post-fix invariant: zoom under non-zero target_orientation moves
//  the post-orbit eye toward (or away from) look-at.  The signed
//  distance |post_eye - lookAt| should DECREASE by approximately
//  dollyD when the dolly is positive (drag down → move closer).
//
static void TestZoomComposesWithOrbit()
{
	std::cout << "Testing ZoomCamera composes correctly with non-zero orbit..." << std::endl;

	Job* pJob = new Job();
	AttachDefaultCamera( *pJob );
	SceneEditor editor( *pJob->GetScene() );

	auto* cam = dynamic_cast<CameraCommon*>( pJob->GetScene()->GetCameraMutable() );

	// Non-trivial orbit so the post-orbit eye is rotated relative to
	// vPosition.  At t=(0.5, 0.7) rad the orbit is well off-axis,
	// large enough to expose any direction-rotation bug.
	cam->SetTargetOrientation( Vector2( 0.5, 0.7 ) );
	cam->RegenerateData();

	const Point3 eye0   = cam->GetLocation();
	const Point3 lookAt = cam->GetStoredLookAt();

	Vector3 toLA0;
	toLA0.x = lookAt.x - eye0.x;
	toLA0.y = lookAt.y - eye0.y;
	toLA0.z = lookAt.z - eye0.z;
	const Scalar dist0 = Vector3Ops::Magnitude( toLA0 );

	SceneEdit zoom;
	zoom.op  = SceneEdit::ZoomCamera;
	// Positive dy (top-left-origin → "drag down") = move closer.
	zoom.v3a = Vector3( 0, 5, 0 );
	Check( editor.Apply( zoom ), "Apply ZoomCamera succeeds" );

	const Point3 eye1 = cam->GetLocation();
	Vector3 toLA1;
	toLA1.x = lookAt.x - eye1.x;
	toLA1.y = lookAt.y - eye1.y;
	toLA1.z = lookAt.z - eye1.z;
	const Scalar dist1 = Vector3Ops::Magnitude( toLA1 );

	// Distance decreased — zoom moved the post-orbit eye CLOSER
	// to look-at.  Pre-fix on a strong orbit, the eye would have
	// moved sideways and dist1 would be approximately dist0 (zoom
	// moved perpendicular instead of toward).
	Check( dist1 < dist0,
	       "Zoom under non-zero orbit decreases post-orbit eye→lookAt distance" );

	// Direction check: the eye moved along the OLD (post-orbit)
	// forward direction.  Compute the unit displacement and dot
	// against unit forward; should be > 0.99 (cosine of small angle).
	Vector3 disp;
	disp.x = eye1.x - eye0.x;
	disp.y = eye1.y - eye0.y;
	disp.z = eye1.z - eye0.z;
	Vector3 dispUnit = Vector3Ops::Normalize( disp );
	Vector3 fwdUnit  = Vector3Ops::Normalize( toLA0 );
	const Scalar cosAngle =
		dispUnit.x * fwdUnit.x +
		dispUnit.y * fwdUnit.y +
		dispUnit.z * fwdUnit.z;
	Check( cosAngle > 0.999,
	       "Zoom moves post-orbit eye along post-orbit forward (cos > 0.999)" );

	// Lookat must NOT move under zoom — only the rest position
	// translates along the dolly axis.
	Check( ApproxEq( cam->GetStoredLookAt(), lookAt, 1e-9 ),
	       "Zoom does not mutate vLookAt" );

	pJob->release();
}

static void TestRollMutatesOrientationZ()
{
	std::cout << "Testing RollCamera mutates orientation.z, not other fields..." << std::endl;

	Job* pJob = new Job();
	AttachDefaultCamera( *pJob );
	SceneEditor editor( *pJob->GetScene() );

	auto* cam = dynamic_cast<CameraCommon*>( pJob->GetScene()->GetCameraMutable() );

	const Point3  pos0  = cam->GetLocation();
	const Point3  rest0 = cam->GetRestLocation();
	const Point3  la0   = cam->GetStoredLookAt();
	const Vector2 t0    = cam->GetTargetOrientation();
	const Vector3 o0    = cam->GetEulerOrientation();

	SceneEdit edit;
	edit.op = SceneEdit::RollCamera;
	edit.s  = 200;   // 200 px → 200 × 0.0087 ≈ 1.74 rad roll
	Check( editor.Apply( edit ), "Apply RollCamera succeeds" );

	const Point3  pos1  = cam->GetLocation();
	const Point3  rest1 = cam->GetRestLocation();
	const Point3  la1   = cam->GetStoredLookAt();
	const Vector2 t1    = cam->GetTargetOrientation();
	const Vector3 o1    = cam->GetEulerOrientation();

	Check( ApproxEq( pos0, pos1 ),   "RollCamera does NOT mutate post-orbit eye (GetLocation)" );
	Check( ApproxEq( rest0, rest1 ), "RollCamera does NOT mutate vPosition (GetRestLocation)" );
	Check( ApproxEq( la0, la1 ),     "RollCamera does NOT mutate vLookAt" );
	Check( ApproxEq( t0, t1 ),       "RollCamera does NOT mutate target_orientation" );
	Check( ApproxEq( o0.x, o1.x ),   "RollCamera leaves orientation.x (pitch) alone" );
	Check( ApproxEq( o0.y, o1.y ),   "RollCamera leaves orientation.y (yaw) alone" );
	Check( ApproxEq( o1.z - o0.z, 200 * 0.0087, 1e-6 ), "roll delta matches s × 0.0087" );

	Check( editor.Undo(), "Undo RollCamera succeeds" );
	const Vector3 o2 = cam->GetEulerOrientation();
	Check( ApproxEq( o2, o0 ), "Undo restores orientation" );

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
//
//  Roll under a non-trivial camera setup (orbit + offset position).
//  This is the closest match to a real .RISEscene-loaded camera with
//  the user mid-drag: vPosition and vLookAt are non-axis-aligned,
//  target_orientation is non-zero, and orientation already has a
//  pitch component.  The roll should ONLY add to orientation.z and
//  leave both rest and post-orbit positions untouched.
//
static void TestRollPositionInvariance()
{
	std::cout << "Testing RollCamera leaves position invariant in a non-trivial camera setup..." << std::endl;

	Job* pJob = new Job();

	ICamera* pCam = nullptr;
	if( !RISE_API_CreatePinholeCamera(
		&pCam,
		Point3( 0, 2.5, 4 ),       // tidepool-like setup
		Point3( 0, -0.1, 0 ),
		Vector3( 0, 1, 0 ),
		Scalar( 40.0 * 3.14159265358979323846 / 180.0 ),
		800, 600,
		Scalar( 1 ),
		Scalar( 0 ),
		Scalar( 0 ),
		Scalar( 0 ),
		Vector3( 0.1, 0.0, 0.0 ),  // small pitch baseline
		Vector2( 0.2, 0.3 ) ) )    // non-zero theta+phi orbit baseline
	{
		std::cout << "  FAIL: failed to construct pinhole camera" << std::endl;
		failCount++;
		pJob->release();
		return;
	}
	if( IScenePriv* scene = pJob->GetScene() ) {
		scene->AddCamera( "default", pCam );
	}
	pCam->release();

	SceneEditor editor( *pJob->GetScene() );
	auto* cam = dynamic_cast<CameraCommon*>( pJob->GetScene()->GetCameraMutable() );

	const Point3  pos0  = cam->GetLocation();
	const Point3  rest0 = cam->GetRestLocation();
	const Point3  la0   = cam->GetStoredLookAt();
	const Vector3 up0   = cam->GetStoredUp();

	// Roll a meaningful amount — corresponds to ~50 px of mouse drag
	// in the controller, well past the edge of "tiny" but well below
	// a full revolution.  ~26 deg.
	SceneEdit edit;
	edit.op = SceneEdit::RollCamera;
	edit.s  = 50;
	Check( editor.Apply( edit ), "Apply RollCamera (non-trivial) succeeds" );

	// Position invariants — the user's complaint was that Roll
	// "moves the camera location".  Under the post-fix wiring it
	// must NOT.  Both the rest position vPosition (panel "location"
	// field) AND the post-orbit eye GetLocation() (rasterizer eye)
	// must round-trip exactly.  vLookAt and vUp also untouched.
	Check( ApproxEq( cam->GetRestLocation(), rest0, 1e-9 ),
	       "Roll leaves vPosition unchanged under non-trivial camera" );
	Check( ApproxEq( cam->GetLocation(), pos0, 1e-9 ),
	       "Roll leaves post-orbit eye unchanged under non-trivial camera" );
	Check( ApproxEq( cam->GetStoredLookAt(), la0 ),
	       "Roll leaves vLookAt unchanged" );
	Check( ApproxEq( cam->GetStoredUp(), up0 ),
	       "Roll leaves vUp unchanged" );

	// And the orientation vector: only .z should be different from
	// the baseline; .x (pitch) and .y (whatever the parser called
	// it — math interprets as yaw) must be untouched.
	Vector3 o1 = cam->GetEulerOrientation();
	Check( ApproxEq( o1.x, 0.1 ),
	       "Roll leaves orientation.x (pitch baseline) untouched" );
	Check( ApproxEq( o1.y, 0.0 ),
	       "Roll leaves orientation.y untouched" );
	Check( ApproxEq( o1.z, 50 * 0.0087, 1e-6 ),
	       "Roll added to orientation.z (~26 deg)" );

	pJob->release();
}

static void TestPanZoomDoNotMutateAngles()
{
	std::cout << "Testing PanCamera/ZoomCamera leave target_orientation and orientation alone..." << std::endl;

	Job* pJob = new Job();
	AttachDefaultCamera( *pJob );
	SceneEditor editor( *pJob->GetScene() );

	auto* cam = dynamic_cast<CameraCommon*>( pJob->GetScene()->GetCameraMutable() );

	// Pre-set non-zero angles to make sure pan/zoom don't clobber them.
	cam->SetTargetOrientation( Vector2( 0.3, 0.7 ) );
	cam->SetEulerOrientation(  Vector3( 0.1, 0.2, 0.4 ) );
	const Vector2 t0 = cam->GetTargetOrientation();
	const Vector3 o0 = cam->GetEulerOrientation();

	{
		SceneEdit pan;
		pan.op  = SceneEdit::PanCamera;
		pan.v3a = Vector3( 50, -30, 0 );
		Check( editor.Apply( pan ), "Apply PanCamera succeeds" );
	}
	Check( ApproxEq( cam->GetTargetOrientation(), t0 ), "Pan leaves target_orientation alone" );
	Check( ApproxEq( cam->GetEulerOrientation(),  o0 ), "Pan leaves orientation alone" );

	{
		SceneEdit zoom;
		zoom.op  = SceneEdit::ZoomCamera;
		zoom.v3a = Vector3( 0, 25, 0 );
		Check( editor.Apply( zoom ), "Apply ZoomCamera succeeds" );
	}
	Check( ApproxEq( cam->GetTargetOrientation(), t0 ), "Zoom leaves target_orientation alone" );
	Check( ApproxEq( cam->GetEulerOrientation(),  o0 ), "Zoom leaves orientation alone" );

	pJob->release();
}

//////////////////////////////////////////////////////////////////////
//
//  Regression for "orbit eventually produces NaN camera location".
//  The user reported that holding orbit and dragging the camera
//  past the pole eventually made the panel's location field read
//  "nan nan nan".  Root cause: target_orientation.x (theta)
//  accumulated past ±π/2, where the post-orbit forward becomes
//  parallel to vUp, the basis becomes degenerate, and subsequent
//  pan/zoom edits propagated NaN through vPosition.
//
//  Post-fix, OrbitCamera clamps theta to [-kThetaLimit, kThetaLimit]
//  ≈ ±88°, keeping the basis well-conditioned.  This test fires
//  many orbit edits in one direction and asserts theta stays in
//  the band AND no field of the camera goes NaN.
//
static void TestOrbitClampedToAvoidGimbalLock()
{
	std::cout << "Testing OrbitCamera clamps theta to avoid gimbal-lock NaN..." << std::endl;

	Job* pJob = new Job();
	AttachDefaultCamera( *pJob );
	SceneEditor editor( *pJob->GetScene() );

	auto* cam = dynamic_cast<CameraCommon*>( pJob->GetScene()->GetCameraMutable() );

	// Drive orbit hard in the +theta direction — many large pixel
	// deltas that without clamping would push theta past π/2 and
	// further (each edit adds 200 × 0.0087 ≈ 1.74 rad to theta;
	// after 10 edits we'd be at ~17 rad ≈ 5.5 full revolutions).
	for( int i = 0; i < 10; ++i ) {
		SceneEdit e;
		e.op  = SceneEdit::OrbitCamera;
		e.v3a = Vector3( 0, 200, 0 );
		Check( editor.Apply( e ), "Orbit edit applies" );
	}

	const Vector2 t = cam->GetTargetOrientation();
	Check( t.x <  1.6 && t.x > 1.4,
	       "theta clamped near +89°, not unbounded" );

	// Same in the negative direction — pre-fix the negative side
	// was unclamped even by AdjustCameraForThetaPhi, so this is
	// the more important regression.
	for( int i = 0; i < 20; ++i ) {
		SceneEdit e;
		e.op  = SceneEdit::OrbitCamera;
		e.v3a = Vector3( 0, -200, 0 );
		Check( editor.Apply( e ), "Negative orbit edit applies" );
	}
	const Vector2 t2 = cam->GetTargetOrientation();
	Check( t2.x > -1.6 && t2.x < -1.4,
	       "theta clamped near -89°, not unbounded" );

	// Camera position must be finite throughout.  Note we use
	// `GetLocation` (post-orbit) — this is what most NaN propagation
	// would touch first.  vPosition (rest) must also be finite.
	Point3 pos = cam->GetLocation();
	Check( !std::isnan( pos.x ) && !std::isnan( pos.y ) && !std::isnan( pos.z ),
	       "post-orbit eye is finite (no NaN)" );
	Point3 rest = cam->GetRestLocation();
	Check( !std::isnan( rest.x ) && !std::isnan( rest.y ) && !std::isnan( rest.z ),
	       "rest position is finite (no NaN)" );

	// Now do a pan after the heavy orbit — pre-fix this could
	// propagate NaN into vPosition because the post-orbit basis
	// might have been degenerate.  Post-fix, the basis is
	// well-conditioned (theta clamped to ~89°) AND we have the
	// HasNaN guard before SetLocation.
	SceneEdit pan;
	pan.op  = SceneEdit::PanCamera;
	pan.v3a = Vector3( 30, -20, 0 );
	Check( editor.Apply( pan ), "Pan after heavy orbit succeeds" );
	rest = cam->GetRestLocation();
	Check( !std::isnan( rest.x ) && !std::isnan( rest.y ) && !std::isnan( rest.z ),
	       "Pan after heavy orbit leaves vPosition finite" );

	pJob->release();
}

static void TestRollOpClassifiedAsCameraOp()
{
	std::cout << "Testing RollCamera classifies as a camera op..." << std::endl;
	Check(  SceneEdit::IsCameraOp( SceneEdit::RollCamera ),   "RollCamera is a camera op" );
	Check( !SceneEdit::IsObjectOp( SceneEdit::RollCamera ),   "RollCamera is NOT an object op" );
	Check( !SceneEdit::IsCompositeMarker( SceneEdit::RollCamera ),
	       "RollCamera is NOT a composite marker" );
}

//////////////////////////////////////////////////////////////////////

int Run()
{
	std::cout << "=== SceneEditor Camera-Angle Op Test ===" << std::endl;

	TestRollOpClassifiedAsCameraOp();
	TestOrbitMutatesTargetOrientation();
	TestPanComposesWithOrbit();
	TestZoomComposesWithOrbit();
	TestRollMutatesOrientationZ();
	TestRollPositionInvariance();
	TestPanZoomDoNotMutateAngles();
	TestOrbitClampedToAvoidGimbalLock();

	std::cout << "\n=== Results: " << passCount << " passed, "
	          << failCount << " failed ===" << std::endl;

	return failCount == 0 ? 0 : 1;
}

} // namespace Suite_SceneEditorCameraAnglesTest

int main(int argc, char** argv)
{
	const char* filter = nullptr;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--suite") == 0) filter = argv[i + 1];
	}
	int failures = 0;
	int ran = 0;
	if (!filter || std::strcmp(filter, "SceneEditorBasicsTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorBasicsTest] ---\n");
		const int rc = Suite_SceneEditorBasicsTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorBasicsTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SceneEditorAddCameraTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorAddCameraTest] ---\n");
		const int rc = Suite_SceneEditorAddCameraTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorAddCameraTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SceneEditorAnimationFramesTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorAnimationFramesTest] ---\n");
		const int rc = Suite_SceneEditorAnimationFramesTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorAnimationFramesTest (rc=%d)\n", rc); }
	}
	if (!filter || std::strcmp(filter, "SceneEditorCameraAnglesTest") == 0) {
		++ran;
		std::printf("\n--- [SceneEditorCameraAnglesTest] ---\n");
		const int rc = Suite_SceneEditorCameraAnglesTest::Run();
		if (rc != 0) { ++failures; std::printf("FAIL sub-suite SceneEditorCameraAnglesTest (rc=%d)\n", rc); }
	}
	if (ran == 0) {
		std::fprintf(stderr, "No sub-suite matched --suite filter\n");
		return 1;
	}
	std::printf("\n=== SceneEditorBasicsSuiteTest: %d sub-suites ran, %d failed ===\n", ran, failures);
	return failures ? 1 : 0;
}
