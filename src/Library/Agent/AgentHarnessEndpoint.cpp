//////////////////////////////////////////////////////////////////////
//
//  AgentHarnessEndpoint.cpp - see AgentHarnessEndpoint.h.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentHarnessEndpoint.h"

#include "AgentDiscoveryRecord.h"
#include "AgentMcpAdapter.h"
#include "AgentSession.h"
#include "RenderJobManager.h"
#include "../SceneEditor/SceneEditController.h"
#include "../Simulation/SimulationBakeManager.h"
#include "../Simulation/SimulationProcess.h"

#include <chrono>
#include <filesystem>
#include <system_error>

namespace RISE
{
	namespace Agent
	{
		const char* const AgentHarnessEndpoint::kNoSceneMessage =
			"no scene is open in RISE: open a scene in the RISE window, then call read_document";

		//! Doc 94 Q2: one scene request, from the serve thread's post to the host's decision.
		struct AgentHarnessEndpoint::SceneRequestState_
		{
			enum State { Pending, Deciding, Accepted, Refused, Abandoned };
			std::uint64_t    id = 0;
			SceneRequestKind kind = SceneRequestKind::Open;
			std::string      rel, absPath, label;
			JailRootPin      rootPin;
			State            state = Pending;
			SceneAnswer_     answer;
		};

		namespace
		{
			const char* VerbOf_( AgentHarnessEndpoint::SceneRequestKind k )
			{
				return k == AgentHarnessEndpoint::SceneRequestKind::Open ? "open_scene"
				     : k == AgentHarnessEndpoint::SceneRequestKind::New  ? "new_scene" : "close_scene";
			}

			//! The same file by identity when both exist, else by canonical spelling.
			bool SameScenePath_( const std::string& a, const std::string& b )
			{
				if( a.empty() || b.empty() ) return false;
				std::error_code ea, eb;
				if( std::filesystem::equivalent( a, b, ea ) && !ea ) return true;
				const std::filesystem::path ca = std::filesystem::weakly_canonical( a, ea );
				const std::filesystem::path cb = std::filesystem::weakly_canonical( b, eb );
				return !ea && !eb && ca == cb;
			}
		}

		AgentHarnessEndpoint::AgentHarnessEndpoint()
			: mRevocation( std::make_shared<HarnessRevocationLatch>() )
			, mFullControl( false )
			, mDetaching( false )
			, mDispatchInFlight( false )
			, mGeneration( 0 )
			, mRunning( false )
			, mAccess( HarnessAccess::Off )
			, mStickyPort( 0 )
		{
		}

		void AgentHarnessEndpoint::LatchRevocation_()
		{
			std::lock_guard<std::mutex> lk( mSceneMutex );
			if( mRevocation ) mRevocation->Revoke();
		}

		void AgentHarnessEndpoint::MintRevocation_()
		{
			std::lock_guard<std::mutex> lk( mSceneMutex );
			mRevocation = std::make_shared<HarnessRevocationLatch>();
		}

		bool AgentHarnessEndpoint::ForTest_IsRevoking() const
		{
			std::lock_guard<std::mutex> lk( mSceneMutex );
			return mRevocation && mRevocation->Revoked();
		}

		std::uint64_t AgentHarnessEndpoint::ForTest_Generation() const
		{
			std::lock_guard<std::mutex> lk( mSceneMutex );
			return mGeneration;
		}

		AgentHarnessEndpoint::~AgentHarnessEndpoint()
		{
			// Before any member dies: the server calls back into this host.
			Stop();
		}

		bool AgentHarnessEndpoint::Start( HarnessAccess access, const StartOptions& options, std::string& error )
		{
			mLastError.clear();
			if( mRunning ) { error = "the harness endpoint is already running"; mLastError = error; return false; }
			if( access == HarnessAccess::Off ) { error = "harness access is Off"; mLastError = error; return false; }

			mRecordDir = options.recordDir.empty() ? DefaultHarnessRecordDirectory() : options.recordDir;
			mAppVersion = options.appVersion;

			std::unique_ptr<AgentLoopbackHttpServer> server( new AgentLoopbackHttpServer( this, "/mcp" ) );
			bool bound = false;
			if( options.port != 0 ) bound = server->Bind( options.port );
			else {
				// Sticky per launch: a client that cached the port keeps working
				// across Off -> Review (it still re-reads the token).
				if( mStickyPort != 0 ) bound = server->Bind( mStickyPort );
				if( !bound ) bound = server->Bind( 0 );
			}
			if( !bound ) {
				error = "could not bind a loopback port for the harness endpoint";
				mLastError = error;
				return false;
			}
			mStickyPort = server->BoundPort();
			mServer = std::move( server );
			mAccess = access;
			mFullControl.store( access == HarnessAccess::Full );
			MintRevocation_();   // a fresh latch for this Start's sessions
			mRunning = true;

			AgentLoopbackHttpServer* raw = mServer.get();
			raw->SetNextClientOrdinal( mNextClientOrdinal );
			if( mSessionClockFn ) raw->ForTest_SetSessionClockFn( mSessionClockFn );
			mServeThread = std::thread( [raw]() { raw->Serve(); } );
			mExpiryStop = false;
			mExpiryThread = std::thread( [this, raw]() {
				std::unique_lock<std::mutex> lk( mExpiryMutex );
				while( !mExpiryCV.wait_for( lk, std::chrono::milliseconds( mExpiryTickMs ), [this]() { return mExpiryStop; } ) ) {
					lk.unlock();
					raw->ExpireIdle();
					lk.lock();
				}
			} );

			if( !WriteRecord_( error ) ) {
				mLastError = error;
				Stop();
				mLastError = error;
				return false;
			}
			return true;
		}

		void AgentHarnessEndpoint::Stop()
		{
			if( !mRunning ) return;
			// Doc 94 Q2: a scene request still waiting for this thread is refused now, so the serve thread
			// (which holds the session lock while it waits) is not joined behind it.
			AbandonSceneRequest_( "harness access was turned off in the RISE window; nothing was done" );
			// Doc 92 S9: THE REVOKE.  Latch first: from here no commit by any harness session can land,
			// not even one already inside a dispatch (it is refused at its Job commit point).
			LatchRevocation_();
			// Record next, so no new `rise mcp` attaches to a dying endpoint.
			RemoveDiscoveryRecord( mRecordDir, RISE::Simulation::CurrentProcessId() );

			SceneEditController* controller = nullptr;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				controller = mScene.controller;
			}
			mDetaching.store( true );
			// Bounds the in-flight call -- but only when a harness call IS in
			// flight: the agent-render slot is shared with the in-app chat,
			// whose render must survive the user turning harness access Off.
			if( controller && mDispatchInFlight.load() ) controller->CancelAgentRender_();
			if( controller ) controller->SuspendHarnessPlayback( true );   // a sim_live_start in flight is abandoned
			if( mServer ) mServer->Stop();                        // no new connections
			if( mServeThread.joinable() ) mServeThread.join();     // the in-flight call finishes
			{
				std::lock_guard<std::mutex> lk( mExpiryMutex );
				mExpiryStop = true;
			}
			mExpiryCV.notify_all();
			if( mExpiryThread.joinable() ) mExpiryThread.join();
			if( mServer ) mNextClientOrdinal = mServer->NextClientOrdinal();
			if( mServer ) mServer->DropAllSessions();              // adapters die here, scene still alive (and live playback: OnSessionClosed)
			if( controller ) controller->SuspendHarnessPlayback( false );
			mServer.reset();
			{
				// Doc 94 Q2: a revoke ends the harness's hold on the window.  A scene change it asked for and
				// the window accepted is not undone (the window keeps what it shows; the old scene is never
				// reopened), but it is no longer the harness's: the next attach is the user's and roots
				// sessions at that scene's own directory.
				std::lock_guard<std::mutex> lk( mSceneMutex );
				mSceneChange = SceneChange_();
				mGrantedRoot = JailRootPin();
			}
			mDetaching.store( false, std::memory_order_release );
			mRunning = false;
			mAccess = HarnessAccess::Off;
			mFullControl.store( false );
			MintRevocation_();
			// Harness-started work that outlives a session (S11 render jobs; harness bakes).
			StopHarnessWork_();
			if( mRevokeHook ) mRevokeHook();
		}

		bool AgentHarnessEndpoint::SetAccess( HarnessAccess access )
		{
			if( access == HarnessAccess::Off ) { Stop(); return true; }
			if( !mRunning || !mServer ) return false;
			if( access == mAccess ) return true;
			const bool leavingFull = ( mAccess == HarnessAccess::Full );
			AbandonSceneRequest_( "harness access changed in the RISE window; nothing was done" );   // doc 94 Q2
			{
				// Doc 94 Q2: leaving Full also ends an accepted change's hold (Review cannot change scenes).
				std::lock_guard<std::mutex> lk( mSceneMutex );
				mSceneChange = SceneChange_();
			}

			// The same order as Stop and a scene swap: latch, refuse new requests, bound the one in flight,
			// drop every session (waiting for that call), swap the class while still locked.
			LatchRevocation_();
			SceneEditController* controller = nullptr;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				controller = mScene.controller;
			}
			mDetaching.store( true );
			if( controller && mDispatchInFlight.load() ) controller->CancelAgentRender_();
			if( controller ) controller->SuspendHarnessPlayback( true );
			mServer->DropAllSessions( [this, access, controller]() {
				if( controller ) controller->SuspendHarnessPlayback( false );
				mFullControl.store( access == HarnessAccess::Full );
				{
					std::lock_guard<std::mutex> lk( mSceneMutex );
					mRevocation = std::make_shared<HarnessRevocationLatch>();
					++mGeneration;   // `rise mcp` sees a new identity: re-attach, list_changed, reset rule
				}
				mDetaching.store( false );
			} );
			mAccess = access;
			std::string error;
			if( !WriteRecord_( error ) ) mLastError = error;
			if( leavingFull ) StopHarnessWork_();
			if( leavingFull && mRevokeHook ) mRevokeHook();
			return true;
		}

		void AgentHarnessEndpoint::StopHarnessWork_()
		{
			// Doc 92 S11 + S9: every session this endpoint serves is labelled `harness:<name>#k`
			// (AgentLoopbackHttpServer), and a render job's or bake's requester is its session's label, so
			// the prefix names exactly the harness-started jobs (in-app and headless jobs are not touched).
			// Non-blocking: queued jobs end at once; a running render worker is interrupted and then killed,
			// a running bake checkpoints and stops (resumable).
			RenderJobManager::Instance().CancelByRequesterPrefix( kHarnessRequesterPrefix );
			RISE::Simulation::SimulationBakeManager::Instance().CancelByRequesterPrefix( kHarnessRequesterPrefix );
		}

		unsigned short AgentHarnessEndpoint::Port() const
		{
			return ( mRunning && mServer ) ? mServer->BoundPort() : 0;
		}

		std::string AgentHarnessEndpoint::Token() const
		{
			return ( mRunning && mServer ) ? mServer->Token() : std::string();
		}

		std::string AgentHarnessEndpoint::RecordPath() const
		{
			return mRunning ? HarnessRecordPath( mRecordDir, RISE::Simulation::CurrentProcessId() ) : std::string();
		}

		std::size_t AgentHarnessEndpoint::SessionCount() const
		{
			return mServer ? mServer->SessionCount() : 0;
		}

		void AgentHarnessEndpoint::AttachScene( const SceneSnapshot& scene )
		{
			SwapScene_( scene );
		}

		void AgentHarnessEndpoint::DetachScene()
		{
			SwapScene_( SceneSnapshot() );
		}

		void AgentHarnessEndpoint::DetachSceneIfController( SceneEditController* controller )
		{
			bool match = false;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				match = controller != nullptr && mScene.controller == controller;
			}
			if( match ) DetachScene();
		}

		void AgentHarnessEndpoint::SwapScene_( const SceneSnapshot& next )
		{
			// Doc 94 Q2: a scene request the host has not decided is refused first: the serve thread holds the
			// session lock while it waits, and this thread is about to take it.
			AbandonSceneRequest_( "the RISE window changed its scene while this request waited; nothing was done for it" );
			// The root a USER attach grants: its scene's directory, by identity (taken here, outside every lock).
			JailRootPin userRoot;
			if( next.job && !next.scenePath.empty() ) {
				std::string pinError;
				userRoot = ProjectRootJail::PinRoot( std::filesystem::path( next.scenePath ).parent_path().string(), pinError );
			}
			// Is this the accepted harness change arriving (doc 94 Q2)?
			std::string keep;               // the requesting session's label, kept across the swap
			std::string keptMessage;        // what it answers while there is no scene
			SceneChange_ arrived;           // set when this attach completes an open / new
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				if( mSceneChange.active && mRunning ) {
					if( !next.job ) {
						keep = mSceneChange.label;
						if( mSceneChange.kind == SceneRequestKind::Close ) {
							keptMessage = "close_scene closed the RISE window's scene; no scene is open until the user opens one";
							mSceneChange = SceneChange_();   // the detach was the whole change
						} else {
							keptMessage = "RISE is opening `" + mSceneChange.rel + "` (" + VerbOf_( mSceneChange.kind ) +
							              "); call read_document again in a moment";
						}
					} else if( mSceneChange.kind != SceneRequestKind::Close && SameScenePath_( next.scenePath, mSceneChange.path ) ) {
						keep    = mSceneChange.label;
						arrived = mSceneChange;
						mSceneChange = SceneChange_();
					} else {
						mSceneChange = SceneChange_();   // something else opened: the user's
					}
				} else {
					mSceneChange = SceneChange_();
				}
				// A scene the user opened (or saved under a new name) grants its directory; a scene the harness
				// opened under the granted root keeps the granted one -- a harness never moves its own jail.
				if( next.job && !arrived.active ) mGrantedRoot = userRoot;
			}
			if( !mRunning || !mServer ) {
				std::lock_guard<std::mutex> lk( mSceneMutex );
				mScene = next;
				return;
			}
			SceneEditController* oldController = nullptr;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				oldController = mScene.controller;
			}
			// seq_cst pairs with AcceptDispatch: either this sees the in-flight
			// flag, or the dispatch sees `detaching` and is refused.
			mDetaching.store( true );
			if( oldController && mDispatchInFlight.load() ) oldController->CancelAgentRender_();
			if( oldController ) oldController->SuspendHarnessPlayback( true );
			const auto swap = [this, &next, oldController]() {
				if( oldController ) oldController->SuspendHarnessPlayback( false );
				{
					std::lock_guard<std::mutex> lk( mSceneMutex );
					mScene = next;
					++mGeneration;
				}
				// Still under the session lock: the first request after the
				// swap already sees the new scene, never a spurious 503.
				mDetaching.store( false );
			};
			if( keep.empty() ) mServer->DropAllSessions( swap );
			else {
				// Doc 94 Q2: the session that asked goes on, with a fresh AgentSession on the new scene.
				mServer->DropAllSessionsKeeping( keep, swap, [this, &keptMessage]() {
					std::unique_ptr<AgentMcpAdapter> a = CreateAdapter( std::string() );
					if( a && !a->Session() && !keptMessage.empty() ) a->SetNoSessionMessage( keptMessage );
					return a;
				} );
			}
			if( arrived.active && next.controller ) {
				SceneEditController::AgentActivityEntry entry;
				entry.label   = arrived.label;
				entry.verb    = VerbOf_( arrived.kind );
				entry.summary = SceneEditController::SanitizeAgentLabelText( arrived.rel, 96 );
				entry.timeMs  = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::system_clock::now().time_since_epoch() ).count();
				next.controller->RecordAgentActivity( entry );
			}

			std::string error;
			if( !WriteRecord_( error ) ) mLastError = error;
		}

		//==================================================================
		// Doc 94 Q2: the window's scene, asked for by a Full-control harness
		//==================================================================

		void AgentHarnessEndpoint::SetSceneRequestHook( SceneRequestHook hook )
		{
			std::lock_guard<std::mutex> lk( mSceneRequestMutex );
			mSceneRequestHook = std::move( hook );
		}

		void AgentHarnessEndpoint::AbandonSceneRequest_( const std::string& why )
		{
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				if( !mSceneRequest ) return;
				if( mSceneRequest->state != SceneRequestState_::Pending && mSceneRequest->state != SceneRequestState_::Deciding )
					return;
				mSceneRequest->state = SceneRequestState_::Abandoned;
				mSceneRequest->answer = SceneAnswer_();
				mSceneRequest->answer.retriable = true;
				mSceneRequest->answer.message = why;
			}
			mSceneRequestCv.notify_all();
		}

		AgentHarnessEndpoint::SceneAnswer_ AgentHarnessEndpoint::SubmitSceneRequest_( SceneRequestKind kind,
			const std::string& rel, const std::string& absPath, const std::string& label, const JailRootPin& rootPin )
		{
			// Serve thread, the server's session lock held (by the dispatch): never blocks on the host thread
			// for longer than mSceneRequestWaitMs, and the host abandons it before taking that lock.
			SceneAnswer_ r;
			SceneRequestHook hook;
			std::shared_ptr<SceneRequestState_> st = std::make_shared<SceneRequestState_>();
			st->kind = kind; st->rel = rel; st->absPath = absPath; st->label = label; st->rootPin = rootPin;
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				hook = mSceneRequestHook;
				if( !hook ) {
					r.message = std::string( VerbOf_( kind ) ) + " is not available: this RISE window takes no scene requests";
					return r;
				}
				st->id = ++mNextSceneRequestId;
				mSceneRequest = st;
			}
			hook( st->id );
			std::unique_lock<std::mutex> lk( mSceneRequestMutex );
			const bool decided = mSceneRequestCv.wait_for( lk, std::chrono::milliseconds( mSceneRequestWaitMs ), [&st]() {
				return st->state == SceneRequestState_::Accepted || st->state == SceneRequestState_::Refused ||
				       st->state == SceneRequestState_::Abandoned;
			} );
			if( !decided ) {
				// Pending or still deciding: abandoned, so the host's decision (if it ever comes) does nothing.
				st->state = SceneRequestState_::Abandoned;
				st->answer = SceneAnswer_();
				st->answer.retriable = true;
				st->answer.message = "the RISE window did not take the request within " +
					std::to_string( mSceneRequestWaitMs / 1000.0 ).substr( 0, 3 ) +
					" s (it may be busy, or showing the user a dialog); nothing changed -- retry";
			}
			if( mSceneRequest == st ) mSceneRequest.reset();
			return st->answer;
		}

		bool AgentHarnessEndpoint::DecideSceneRequest( std::uint64_t requestId, const std::string& hostRefusal,
		                                               bool hostRetriable, SceneRequestInfo& out )
		{
			std::shared_ptr<SceneRequestState_> st;
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				if( !mSceneRequest || mSceneRequest->id != requestId || mSceneRequest->state != SceneRequestState_::Pending )
					return false;   // abandoned (timed out, revoked, scene changed) or unknown
				st = mSceneRequest;
				st->state = SceneRequestState_::Deciding;
			}
			const std::string verb = VerbOf_( st->kind );
			SceneAnswer_ a;
			SceneEditController* controller = nullptr;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				controller = mScene.controller;
			}
			// The gates, outside the request lock (the controller's own locks are taken here).
			if( !hostRefusal.empty() ) {
				a.retriable = hostRetriable;
				a.message = verb + " refused: " + hostRefusal;
			} else if( !controller ) {
				a.message = verb + " refused: the RISE window has no scene open";
			} else if( controller->HasUnsavedChanges() ) {
				a.message = verb + " refused: the scene in the RISE window has unsaved changes, and RISE never discards them "
				            "for a harness. Call save_scene first, or ask the user to save or discard them";
			} else {
				const std::string why = controller->HarnessSceneSwapRefusal( st->label );
				if( !why.empty() ) { a.retriable = true; a.message = verb + " refused for now: " + why + "; retry"; }
			}
			bool accepted = false;
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				if( st->state != SceneRequestState_::Deciding ) return false;   // the serve thread gave up meanwhile
				if( a.message.empty() ) {
					// The last steps under the request lock, so the waiter cannot give up between them and the answer.
					std::string error;
					if( st->kind == SceneRequestKind::Open ) {
						std::string abs;
						error = AgentSession::WhyNotOpenableScene( st->rootPin, st->rel, abs );
						if( error.empty() ) st->absPath = abs;
					} else if( st->kind == SceneRequestKind::New ) {
						std::string abs;
						if( AgentSession::WriteStarterSceneFile( st->rootPin, st->rel, abs, error ) ) st->absPath = abs;
					}
					if( !error.empty() ) a.message = verb + " refused: " + error;
				}
				accepted = a.message.empty();
				if( accepted ) {
					a.ok = true;
					a.path = st->absPath;
					if( st->kind == SceneRequestKind::Close ) {
						a.status = "closed";
						a.message = "the RISE window's scene was cleared; no scene is open now (the user opens the next one)";
					} else {
						a.status = st->kind == SceneRequestKind::Open ? "opening" : "created";
						a.message = std::string( st->kind == SceneRequestKind::New ? "created " + st->absPath + "; " : std::string() ) +
						            "the RISE window is opening it, and this session moves to it (same session; nothing of the "
						            "old scene carries over: tickets, plan, revisions, headVersion). Call read_document next";
					}
					std::lock_guard<std::mutex> sk( mSceneMutex );   // order: request lock -> scene lock (both leaves)
					mSceneChange.active = true;
					mSceneChange.kind   = st->kind;
					mSceneChange.label  = st->label;
					mSceneChange.path   = st->absPath;
					mSceneChange.rel    = st->rel;
				}
				st->state  = accepted ? SceneRequestState_::Accepted : SceneRequestState_::Refused;
				st->answer = a;
			}
			mSceneRequestCv.notify_all();
			if( !accepted ) return false;
			if( st->kind == SceneRequestKind::Close && controller ) {
				// The old scene's feed is the one the window shows when the scene goes; the host reads it before
				// tearing the scene down.
				SceneEditController::AgentActivityEntry entry;
				entry.label   = st->label;
				entry.verb    = verb;
				entry.summary = "cleared the scene";
				entry.timeMs  = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::system_clock::now().time_since_epoch() ).count();
				controller->RecordAgentActivity( entry );
			}
			out.kind  = st->kind;
			out.path  = st->absPath;
			out.label = st->label;
			return true;
		}

		void AgentHarnessEndpoint::SceneLoadFailed()
		{
			AbandonSceneRequest_( "the RISE window failed to load a scene; nothing was done for this request" );
			SceneChange_ failed;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				if( mSceneChange.active && mSceneChange.kind != SceneRequestKind::Close ) failed = mSceneChange;
				mSceneChange = SceneChange_();
			}
			if( !failed.active || !mRunning || !mServer ) return;
			// Nothing is open now (the old scene was closed first, as File > Open does).  The kept session,
			// which was told "opening", answers why.
			const std::string message = "RISE could not load `" + failed.rel + "` (the window shows the error); no "
			                            "scene is open now until the user opens one";
			mServer->DropAllSessionsKeeping( failed.label, std::function<void()>(), [this, &message]() {
				std::unique_ptr<AgentMcpAdapter> a = CreateAdapter( std::string() );
				if( a && !a->Session() ) a->SetNoSessionMessage( message );
				return a;
			} );
		}

		bool AgentHarnessEndpoint::WriteRecord_( std::string& error )
		{
			if( !mRunning || !mServer ) return true;
			AgentDiscoveryRecord r;
			r.pid = RISE::Simulation::CurrentProcessId();
			r.startStamp = RISE::Simulation::ProcessStartStamp( r.pid );
			r.port = mServer->BoundPort();
			r.token = mServer->Token();
			r.mode = ( mAccess == HarnessAccess::Full ) ? "full" : "review";
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				r.scene = mScene.job ? mScene.scenePath : std::string();
			}
			r.appVersion = mAppVersion;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				r.generation = mGeneration;
			}
			if( r.startStamp == 0 ) {
				error = "cannot read this process's start stamp; the discovery record would be untrustworthy";
				return false;
			}
			return WriteDiscoveryRecord( mRecordDir, r, error );
		}

		std::unique_ptr<AgentMcpAdapter> AgentHarnessEndpoint::CreateAdapter( const std::string& /*clientName*/ )
		{
			// Serve thread (or DropAllSessions' caller), session lock held.
			SceneSnapshot s;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				s = mScene;
			}
			std::shared_ptr<HarnessRevocationLatch> latch;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				latch = mRevocation;
			}
			const bool full = mFullControl.load();
			std::unique_ptr<AgentSession> session;
			if( s.job ) {
				// Review: External authority + Propose autonomy -- mutating verbs stage proposals the user
				// approves.  Full (doc 92 S9): Owner authority + Commit autonomy -- edits commit through the
				// controller, each one a labelled step on the window's shared undo stack (the server labels
				// the session `harness:<name>#k` right after this returns).  Both Refining (doc 92 S2).  No
				// shared image cache: a harness must never read in-app pixels.
				session = AgentSession::WrapJobWithSessionMode(
					s.job, AgentSession::AgentSessionMode::Refining,
					full ? AgentAuthority::Owner : AgentAuthority::External,
					std::shared_ptr<AgentImageCache>(),
					s.controller );   // from construction on: this is the serve thread (doc 93 P4)
				// Doc 92 S9: the revocation latch, beside output-path containment, around every commit.
				if( session ) session->SetHostCommitVeto( latch );
				// Doc 92 S7 round 3 (P2-b): the host's DECLARED scene path roots output-path containment
				// (the adapter arms below) -- never the Job's load identity, which for an untitled GUI scene
				// names the app bundle's starter.  "" (untitled) = no root: every new output value refused.
				if( session ) session->SetDeclaredScenePath( s.scenePath );
				// Doc 94 Q2: the root is the directory of the scene the USER opened, by identity, also while the
				// window shows a scene a harness opened under it.  (A scene outside it -- never one a harness
				// opened -- falls back to its own directory.)
				JailRootPin granted;
				{
					std::lock_guard<std::mutex> lk( mSceneMutex );
					granted = mGrantedRoot;
				}
				if( session && granted.IsSet() && !s.scenePath.empty() ) {
					std::error_code ec;
					const std::filesystem::path dir = std::filesystem::weakly_canonical(
						std::filesystem::path( s.scenePath ).parent_path(), ec );
					if( !ec && PathIsWithin( dir.string(), granted.path ) ) session->SetDeclaredProjectRoot( granted );
				}
				// Doc 94 Q2: Full control may open, create and close the window's scene through this endpoint.
				if( session && full ) {
					session->SetWindowSceneHost( [this]( const AgentSession::WindowSceneRequest& q ) {
						const SceneRequestKind kind =
							q.kind == AgentSession::WindowSceneRequest::Kind::Open ? SceneRequestKind::Open :
							q.kind == AgentSession::WindowSceneRequest::Kind::New  ? SceneRequestKind::New  : SceneRequestKind::Close;
						const SceneAnswer_ a = SubmitSceneRequest_( kind, q.rel, q.absPath, q.label, q.rootPin );
						AgentSession::WindowSceneOutcome o;
						o.ok = a.ok; o.retriable = a.retriable; o.status = a.status; o.message = a.message; o.path = a.path;
						return o;
					} );
				}
				if( session && mSessionHook ) mSessionHook( *session );
			}
			const bool haveScene = session != nullptr;
			std::unique_ptr<AgentMcpAdapter> adapter( new AgentMcpAdapter(
				std::move( session ),
				full ? AgentAutonomy::Commit : AgentAutonomy::Propose,
				full ? McpSessionClass::GuiFull : McpSessionClass::GuiReview ) );
			if( !haveScene ) adapter->SetNoSessionMessage( kNoSceneMessage );
			return adapter;
		}

		void AgentHarnessEndpoint::OnSessionClosed( const std::string& /*sessionId*/, const std::string& label )
		{
			// Doc 93 P5: live playback does not outlive the session that started it.  Every way a session ends
			// passes here -- a revoke, an access change and a scene swap included (DropAllSessions, with the
			// old scene still current) -- so this is the one place that stops it.  What the user started, or
			// took over, is not the label's and stays.  Never waits for a solver or a render.
			SceneEditController* controller = nullptr;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				controller = mScene.controller;
			}
			if( controller ) {
				controller->EndHarnessPlayback( label );
				controller->TakeHarnessNotice( label );   // nobody is left to tell
			}
		}

		bool AgentHarnessEndpoint::AcceptDispatch()
		{
			mDispatchInFlight.store( true );            // first: see SwapScene_
			if( mDetaching.load() ) {
				mDispatchInFlight.store( false );
				return false;
			}
			if( mDispatchHook ) mDispatchHook();
			return true;
		}

		void AgentHarnessEndpoint::EndDispatch()
		{
			mDispatchInFlight.store( false );
		}
	}
}
