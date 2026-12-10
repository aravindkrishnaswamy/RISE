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
#include "../SceneEditor/SceneEditController.h"
#include "../Simulation/SimulationProcess.h"

namespace RISE
{
	namespace Agent
	{
		const char* const AgentHarnessEndpoint::kNoSceneMessage =
			"no scene is open in RISE: open a scene in the RISE window, then call read_document";

		AgentHarnessEndpoint::AgentHarnessEndpoint()
			: mDetaching( false )
			, mDispatchInFlight( false )
			, mGeneration( 0 )
			, mRunning( false )
			, mAccess( HarnessAccess::Off )
			, mStickyPort( 0 )
		{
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
			mRunning = true;

			AgentLoopbackHttpServer* raw = mServer.get();
			mServeThread = std::thread( [raw]() { raw->Serve(); } );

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
			// Record first, so no new `rise mcp` attaches to a dying endpoint.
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
			if( mServer ) mServer->Stop();                        // no new connections
			if( mServeThread.joinable() ) mServeThread.join();     // the in-flight call finishes
			if( mServer ) mServer->DropAllSessions();              // adapters die here, scene still alive
			mServer.reset();
			mDetaching.store( false, std::memory_order_release );
			mRunning = false;
			mAccess = HarnessAccess::Off;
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
			mServer->DropAllSessions( [this, &next]() {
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
			r.mode = "review";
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
			std::unique_ptr<AgentSession> session;
			if( s.job ) {
				// External authority + Propose autonomy: mutating verbs stage
				// proposals the user approves.  Refining (doc 92 S2).  No shared
				// image cache: a harness must never read in-app pixels.
				session = AgentSession::WrapJobWithSessionMode(
					s.job, AgentSession::AgentSessionMode::Refining, AgentAuthority::External );
				if( session && s.controller ) session->AttachController( s.controller );
				// Doc 92 S7 round 3 (P2-b): the host's DECLARED scene path roots output-path containment
				// (the adapter arms below) -- never the Job's load identity, which for an untitled GUI scene
				// names the app bundle's starter.  "" (untitled) = no root: every new output value refused.
				if( session ) session->SetDeclaredScenePath( s.scenePath );
				if( session && mSessionHook ) mSessionHook( *session );
			}
			const bool haveScene = session != nullptr;
			std::unique_ptr<AgentMcpAdapter> adapter( new AgentMcpAdapter(
				std::move( session ), AgentAutonomy::Propose, McpSessionClass::GuiReview ) );
			if( !haveScene ) adapter->SetNoSessionMessage( kNoSceneMessage );
			return adapter;
		}

		void AgentHarnessEndpoint::OnSessionClosed( const std::string& /*sessionId*/ )
		{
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
