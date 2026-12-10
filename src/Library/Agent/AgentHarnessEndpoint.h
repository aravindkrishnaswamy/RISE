//////////////////////////////////////////////////////////////////////
//
//  AgentHarnessEndpoint.h - doc 92 S8: the APP-LEVEL MCP endpoint a
//    local harness (Claude Code, Codex CLI, ...) reaches through
//    `rise mcp`.  One per process; it outlives scene switches.
//
//    What it owns
//      * A sessioned AgentLoopbackHttpServer (one adapter and one
//        AgentSession per client, doc 92 S6) and the thread that runs its
//        Serve() loop.  It is the server's IMcpSessionHost.
//      * The discovery record (AgentDiscoveryRecord.h) naming its port and
//        token, written on Start and on every scene change, removed on
//        Stop.  The port and token live for the endpoint's lifetime; a
//        restart after Stop prefers the same port (sticky per launch).
//
//    The scene is PUSHED, never pulled
//      The host (the GUI's main thread) pushes a snapshot {job,
//      controller, scenePath} with AttachScene when a scene opens and calls
//      DetachScene before it tears the scene down.  The endpoint never
//      calls back into the host or onto the main thread: a callback the
//      main thread had to service while it waited in DetachScene was the
//      deadlock the doc 92 review found.  Sessions are built on the serve
//      thread from whatever snapshot is current.
//
//    Session lifetime across a scene change (AttachScene / DetachScene)
//      1. `detaching` is set: the server refuses (503) every request that
//         has not yet started, so the wait below covers ONE call at most.
//      2. If a harness call is in flight, the old controller's agent render
//         is cancelled (SceneEditController::CancelAgentRender_,
//         non-blocking), which bounds that one call together with the 5 s
//         HTTP wait clamp and the 256 px / 16 spp preview caps.  With no
//         harness call in flight nothing is cancelled: the slot is shared
//         with the in-app chat.
//      3. AgentLoopbackHttpServer::DropAllSessions takes the server's
//         session lock -- waiting for the call in flight, if any -- then
//         destroys every per-client adapter (and its AgentSession) on the
//         CALLING thread, and swaps in the new snapshot before releasing
//         the lock, so no session can be created against the old scene in
//         between.  Clients holding an old Mcp-Session-Id get 404 and
//         re-initialize (`rise mcp` turns that into its reset rule).
//      4. `detaching` is cleared (still under the lock), the generation is
//         bumped, and the record is rewritten.
//      With no scene, a client still gets a session, whose every tool call
//      answers "no scene is open in RISE".
//
//    Teardown ordering (why this cannot deadlock or dangle)
//      * Lock order is server session lock -> endpoint scene lock (a
//        leaf).  The host thread takes the session lock only inside
//        DropAllSessions and never while holding the scene lock.
//      * Nothing a dispatch does waits on the host thread (the push model
//        above), so the host's wait in DropAllSessions always ends.
//      * The job and controller are BORROWED.  The host keeps both alive
//        until DetachScene (or Stop) returns; after that no session refers
//        to them (all were destroyed under the session lock).
//      * The endpoint is the server's host, and the server's header
//        requires the host to outlive the server: the endpoint owns the
//        server, and Stop() -- also run by the destructor before any member
//        is destroyed -- stops the listener, joins the serve thread, drops
//        every session and only then destroys the server.
//
//    Threading: Start, Stop, AttachScene, DetachScene and the accessors are
//    for ONE host thread (the GUI's main thread).  The IMcpSessionHost
//    callbacks run on the serve thread or inside DropAllSessions.
//
//    Scope (doc 92 S8): Review posture only (External authority, Propose
//    autonomy, McpSessionClass::GuiReview).  Full control is S9.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_AGENTHARNESSENDPOINT_
#define RISE_AGENT_AGENTHARNESSENDPOINT_

#include "AgentLoopbackHttpServer.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace RISE
{
	class IJobPriv;
	class SceneEditController;

	namespace Agent
	{
		class AgentSession;

		//! The user's persisted "Harness access" setting.  S9 adds Full.
		enum class HarnessAccess
		{
			Off,
			Review
		};

		class AgentHarnessEndpoint : public IMcpSessionHost
		{
		public:
			//! What the host pushes.  `job` null = no scene open.
			struct SceneSnapshot
			{
				IJobPriv*            job = nullptr;
				SceneEditController* controller = nullptr;
				std::string          scenePath;
			};

			struct StartOptions
			{
				std::string    recordDir;    //!< "" = DefaultHarnessRecordDirectory()
				unsigned short port = 0;     //!< 0 = automatic (sticky per launch)
				std::string    appVersion;
			};

			//! What every tool call answers while no scene is open.
			static const char* const kNoSceneMessage;

			AgentHarnessEndpoint();
			~AgentHarnessEndpoint() override;

			AgentHarnessEndpoint( const AgentHarnessEndpoint& ) = delete;
			AgentHarnessEndpoint& operator=( const AgentHarnessEndpoint& ) = delete;

			//! Binds 127.0.0.1, starts serving and publishes the record.  False
			//! with `error` when already running, `access` is Off, the bind
			//! fails, or the record cannot be written (nothing is left running).
			bool Start( HarnessAccess access, const StartOptions& options, std::string& error );

			//! Removes the record, stops the listener, joins the serve thread
			//! and drops every session.  Idempotent.
			void Stop();

			bool IsRunning() const { return mRunning; }
			HarnessAccess Access() const { return mRunning ? mAccess : HarnessAccess::Off; }
			unsigned short Port() const;
			//! The bearer token ("" when stopped).  Never log it.
			std::string Token() const;
			//! The record file this endpoint publishes ("" when stopped).
			std::string RecordPath() const;
			//! The last Start/record failure ("" when none).
			const std::string& LastError() const { return mLastError; }

			//! Push the open scene (see the file header).  Replaces any previous
			//! one, dropping every session.  Works whether or not running.
			void AttachScene( const SceneSnapshot& scene );
			void DetachScene();
			//! DetachScene, but only when `controller` is the attached one (a
			//! defensive call from a scene's own teardown).
			void DetachSceneIfController( SceneEditController* controller );

			std::size_t SessionCount() const;

			// IMcpSessionHost
			std::unique_ptr<AgentMcpAdapter> CreateAdapter( const std::string& clientName ) override;
			void OnSessionClosed( const std::string& sessionId ) override;
			McpSessionClass SessionClass() const override { return McpSessionClass::GuiReview; }
			bool AcceptDispatch() override;
			void EndDispatch() override;

			//! Test seams.  Set before Start.  The dispatch hook runs on the
			//! serve thread under the server's session lock as the first step
			//! of every accepted dispatch; the session hook sees every session
			//! this endpoint creates.
			void ForTest_SetDispatchHook( std::function<void()> hook ) { mDispatchHook = std::move( hook ); }
			void ForTest_SetSessionHook( std::function<void( AgentSession& )> hook ) { mSessionHook = std::move( hook ); }
			bool ForTest_IsDetaching() const { return mDetaching.load( std::memory_order_acquire ); }

		private:
			void SwapScene_( const SceneSnapshot& next );
			bool WriteRecord_( std::string& error );

			mutable std::mutex   mSceneMutex;   //!< leaf; guards mScene
			SceneSnapshot        mScene;

			std::atomic<bool>    mDetaching;
			//! A harness request is being served (AcceptDispatch .. EndDispatch).
			//! Only then do Stop/SwapScene_ cancel the shared agent render.
			std::atomic<bool>    mDispatchInFlight;
			std::uint64_t        mGeneration;     //!< bumped on every scene swap; guarded by mSceneMutex

			// Host-thread state.
			std::unique_ptr<AgentLoopbackHttpServer> mServer;
			std::thread          mServeThread;
			bool                 mRunning;
			HarnessAccess        mAccess;
			std::string          mRecordDir;
			std::string          mAppVersion;
			unsigned short       mStickyPort;   //!< last bound port this launch
			std::string          mLastError;

			std::function<void()>                 mDispatchHook;
			std::function<void( AgentSession& )>  mSessionHook;
		};
	}
}

#endif
