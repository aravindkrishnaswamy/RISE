//////////////////////////////////////////////////////////////////////
//
//  AgentHarnessEndpoint.cpp - see AgentHarnessEndpoint.h.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentHarnessEndpoint.h"

#include "AgentAppState.h"   // doc 94 Q1: the log ring read_log reads
#include "AgentDiscoveryRecord.h"
#include "AgentMcpAdapter.h"
#include "AgentSession.h"
#include "RenderJobManager.h"
#include "../SceneEditor/SceneEditController.h"
#include "../Simulation/SimulationBakeManager.h"
#include "../Simulation/SimulationProcess.h"

namespace RISE
{
	namespace Agent
	{
		const char* const AgentHarnessEndpoint::kNoSceneMessage =
			"no scene is open in RISE: open a scene in the RISE window, then call read_document";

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
			// Doc 94 Q1: from the app's start, keep the lines its log drawer shows, for read_log.
			AgentLogRing::Install();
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
			mServer->DropAllSessions( [this, &next, oldController]() {
				if( oldController ) oldController->SuspendHarnessPlayback( false );
				{
					std::lock_guard<std::mutex> lk( mSceneMutex );
					mScene = next;
					++mGeneration;
				}
				// Still under the session lock: the first request after the
				// swap already sees the new scene, never a spurious 503.
				mDetaching.store( false );
			} );

			std::string error;
			if( !WriteRecord_( error ) ) mLastError = error;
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
				controller->EndHarnessSession( label );   // doc 94 Q4: its timeline playback and playhead too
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
