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
//         HTTP wait clamp, the 256 px / 16 spp preview caps and, for the
//         two verbs that load an image file (a decode cannot be
//         cancelled), ImageFileCheck.h's work bound: about a second for
//         the worst file it accepts.  With no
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
//    Threading: Start, Stop, SetAccess, AttachScene, DetachScene and the
//    accessors are for ONE host thread (the GUI's main thread).  The
//    IMcpSessionHost callbacks run on the serve thread or inside
//    DropAllSessions.
//
//    Postures (doc 92 S8 Review, S9 Full)
//      * Review: External authority, Propose autonomy, GuiReview.  Edits
//        stage proposals the user approves.
//      * Full: Owner authority, Commit autonomy, GuiFull.  Edits commit
//        through the controller (SceneEditController::ApplyAgent*), each one
//        a step on the window's shared undo stack labelled with the client's
//        name and recorded in the controller's activity feed.  600 mutating
//        calls a minute.  resolve_proposal / list_proposals stay hidden: a
//        harness never approves another harness's proposals.
//
//    Revocation (doc 92 S9)
//      Every session this endpoint builds carries the endpoint's CURRENT
//      revocation latch as an extra commit veto (AgentSession::
//      SetHostCommitVeto).  Stop (Off) and SetAccess (Full <-> Review) first
//      LATCH it, then drain and drop the sessions exactly like a scene swap,
//      and only then mint a fresh latch for the next generation.  The
//      guarantee is: NOTHING LANDS AFTER Stop / SetAccess RETURNS.  A request
//      not yet dispatched is refused (503, `detaching`); a dispatch that
//      reaches its Job commit point after the latch fired is refused there;
//      and the drain waits for the one dispatch in flight, so a commit that
//      passed its latch check an instant before the click finishes BEFORE the
//      revoke returns, never after.  (Latching under the controller's mMutex
//      would close even that instant, but the main thread would then wait
//      behind any render holding mMutex -- a production render's whole
//      duration -- so the click stays non-blocking.)  The revoke hook
//      (SetRevokeHook) then runs on the host thread to stop harness-started
//      work that outlives a session.  The only such work a GuiFull session
//      can start is an S11 render job or a simulation bake (sim_bake), and
//      the endpoint stops those itself (StopHarnessWork_: every job whose
//      requester label starts `harness:`) before the hook runs; a stopped
//      bake keeps its checkpoint and can be resumed, and one that has not
//      stopped after 30 s is killed.  The app quitting (Stop, from the host's
//      shutdown) asks them to stop too, but the process that would kill a
//      stubborn one is gone by then; the user's own bakes keep running.
//
//    Live simulation (doc 93 P5: sim_live_start / sim_live_stop / sim_seek)
//      A live run belongs to the SESSION that started it and ends with it:
//      every way a session closes (DELETE, eviction, expiry, revoke, access
//      change, scene swap) reaches OnSessionClosed, which calls
//      SceneEditController::EndHarnessSession( label ) (its run, its timeline
//      playback, and the playhead back where the user had it: doc 94 Q4).  Playback the user
//      started, or took over, is not touched.
//        * The verbs run on the serve thread, on the controller's own
//          locks; nothing is sent to the main thread.  (The in-app agent
//          calls the same controller from the main thread.)
//        * A revoke, access change or scene swap first suspends harness
//          playback, so a sim_live_start in flight is abandoned within
//          milliseconds: its solver is configured on a thread of its own.
//        * Ending a run never waits for its solver (it finishes its step
//          detached from the scene), and not for a render either: while one
//          owns the scene the run is ended in the background when it stops.
//        * An edit never sets a harness's run up again: one that changes its
//          setup ends it, and the edit's response says so.  A harness's edit
//          under the USER's run restarts that run on another thread.
//        * A client that dies sends no request, so a thread of the endpoint
//          looks for expired sessions every few seconds.
//
//    Endpoint-thread read audit (doc 92 S9 gate item)
//      Read-safe verbs run on the serve thread while the main thread may
//      re-derive the scene (ClearAll replaces every manager).  Verdicts:
//        * scene_inventory -- WAS UNSAFE: its identity pass parked, but the
//          walk after it (object manager parents/provenance/bounds, camera,
//          film) read the live managers unparked.  FIXED: with a controller
//          the whole inventory now runs inside one park
//          (AgentSession::RunInventoryParked_), which also covers the
//          inventory every `render` payload attaches.
//        * query_object_at -- SAFE: an objectmap Render (parked by the
//          controller's render routing), then a PNG decode of its result and
//          its legend; the render's inventory census skips objectmap mode.
//        * validate (head form) -- SAFE: the head is read through
//          ReadDocumentSnapshot (coherent, under the controller mutex) and
//          judged as TEXT by a staging derive of its own.
//      The five clean-room verbs (doc 93 P2) also measure and report on this
//      thread.  Their reads of the live managers go through
//      AgentSession::ReadLiveScene_ (parked), their walks of the retained
//      Document through a copy taken under the commit lock
//      (ReadHeadDocumentCopy_), and their renders through the controller.  The
//      per-read list is in docs/agentic-redesign/93-external-harness-parity.md.
//      The audit is a test (doc 93 P4): AgentLiveReadTest calls every verb
//      routable for GuiFull and GuiReview over a session CreateAdapter built, with
//      a hook on every Job accessor that hands out live state
//      (Job::LiveReadProbe), and fails the verb that reaches one while nobody
//      holds the controller's lock -- and any routable verb it does not call.
//
//    Re-arm on identity change (doc 92 S7/S9)
//      Output-path containment is armed per session on the scene path the
//      host DECLARED, so every identity change must reach AttachScene: a
//      scene switch or reload (the GUI's sceneClosed/sceneOpened pair), and a
//      Save-As (RenderViewModel.reattachHarnessScene).  Each one drops and
//      rebuilds the sessions, re-arming root, scene directory and baseline.
//      Between a Save-As and that re-attach, the identity pin on every armed
//      veto (OutputPathCommitVeto::PinnedIdentityDirectory) refuses the old
//      sessions' commits and the approval of proposals staged before it.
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
#include "ProjectRootJail.h"          // doc 94 Q2: JailRootPin (the granted root)
#include "../Interfaces/IJobPriv.h"   // doc 92 S9: ICstCommitVeto (the revocation latch)

#include <atomic>
#include <chrono>
#include <condition_variable>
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
		struct WindowViewCall;   // doc 94 Q5: AgentAppState.h

		//! The user's persisted "Harness access" setting (doc 92 S8/S9).
		enum class HarnessAccess
		{
			Off,
			Review,
			Full
		};

		//! Doc 92 S9: the revocation latch every harness session carries as an extra commit veto.  Once
		//! Revoke() is called it refuses every commit of every session that holds it.  Thread-safe.
		class HarnessRevocationLatch : public ICstCommitVeto
		{
		public:
			HarnessRevocationLatch() : mRevoked( false ) {}
			void Revoke() { mRevoked.store( true ); }
			bool Revoked() const { return mRevoked.load(); }
			bool CommitsEnded() const override { return mRevoked.load(); }
			std::string VetoCstCommit( const RISE::Cst::Document&, const RISE::Cst::Document& ) const override
			{
				return mRevoked.load()
					? std::string( "harness access was revoked (or changed) in the RISE window; this edit did not land" )
					: std::string();
			}
		private:
			std::atomic<bool> mRevoked;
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

			//! THE REVOKE (Off).  Latches the revocation veto, removes the
			//! record, stops the listener, joins the serve thread, drops every
			//! session and runs the revoke hook.  Idempotent.
			void Stop();

			//! Doc 92 S9: switch posture.  Off = Stop().  When stopped, Review /
			//! Full is a no-op returning false (the host calls Start).  When
			//! running and the posture changes (Review <-> Full): latch the
			//! revocation veto, drain and drop every session, swap the class
			//! under the session lock, bump the generation and rewrite the
			//! record (so `rise mcp` re-attaches, emits tools/list_changed and
			//! applies its reset rule); the port and token are kept.  Leaving Full
			//! also runs the revoke hook.  True when the posture is now `access`.
			bool SetAccess( HarnessAccess access );

			//! Doc 92 S9: run on the host thread after a revoke (Stop, or Full ->
			//! Review) to stop harness-started work that outlives a session.  S11
			//! render jobs and simulation bakes need no hook: the endpoint itself
			//! stops every one a harness session started (CancelByRequesterPrefix(
			//! "harness:" ) on RenderJobManager and SimulationBakeManager) just
			//! before the hook runs.
			void SetRevokeHook( std::function<void()> hook ) { mRevokeHook = std::move( hook ); }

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
			void OnSessionClosed( const std::string& sessionId, const std::string& label ) override;
			//! Read on the serve thread (the rate limit); the host swaps it under the session lock.
			McpSessionClass SessionClass() const override
			{
				return mFullControl.load() ? McpSessionClass::GuiFull : McpSessionClass::GuiReview;
			}
			bool AcceptDispatch() override;
			void EndDispatch() override;
			std::string AfterDispatch( const std::string& response ) override;

			//==============================================================
			// Doc 94 Q2: the window's scene, opened / created / closed by a
			// Full-control harness (open_scene, new_scene, close_scene).
			//
			// The ask.  A GuiFull session's request (AgentSession::
			// RequestWindowScene, serve thread) is posted to the host through
			// the scene-request hook, which must NOT block (the GUI posts to
			// its main queue).  The serve thread then waits at most
			// kSceneRequestWaitMs for the host's DecideSceneRequest.  It holds
			// the server's session lock while it waits, and no other lock; every
			// host-thread entry that takes that lock (Stop, SetAccess,
			// AttachScene, DetachScene) first ABANDONS a waiting request, so
			// the host never waits behind it.  A request the host has not
			// decided in time is abandoned too: nothing happens for it later.
			//
			// The decision (host thread).  Refused when the host says so (its
			// own unsaved editor text, a production render, a dialog, the in-app
			// agent at work, ...), or when the controller has unsaved changes,
			// a save in progress, a render owning the scene, the user's
			// playback, scrub, live run, gesture or transaction, or another
			// harness session's live run (SceneEditController::
			// HarnessSceneSwapRefusal).  RISE never discards unsaved work for a
			// harness, and never shows the user a prompt on its behalf.
			// new_scene's file is written here, after every gate passed.
			//
			// The change.  An accepted request is carried out by the host
			// exactly as its own File > Open / Clear Scene: DetachScene, then
			// (open / new) AttachScene of the new file.  Those two keep the
			// REQUESTING session (DropAllSessionsKeeping): same Mcp-Session-Id
			// and label, a fresh AgentSession on the new scene (no ticket,
			// plan, revert ring or head of the old one).  Every other session is
			// dropped as on any scene switch (404; `rise mcp` re-attaches with
			// its reset rule).  The root stays the directory of the scene the
			// USER opened, by identity: a harness can move between scenes
			// under it, never widen it.  A Revoke clears the change in flight
			// (the window keeps whatever it shows) and the granted root.
			//==============================================================
			enum class SceneRequestKind { Open, New, Close };
			struct SceneRequestInfo
			{
				SceneRequestKind kind = SceneRequestKind::Open;
				std::string      path;    //!< absolute (Open / New)
				std::string      label;   //!< the requesting session
			};
			//! Called on the SERVE thread with the server's session lock held: must not block.
			typedef std::function<void( std::uint64_t requestId )> SceneRequestHook;
			void SetSceneRequestHook( SceneRequestHook hook );
			//! Host thread.  `hostRefusal` non-empty: the window refuses (`hostRetriable`).  True when the
			//! request is accepted and the host must now carry it out (`out` says what); false when it was
			//! refused, abandoned or is unknown (do nothing).
			bool DecideSceneRequest( std::uint64_t requestId, const std::string& hostRefusal, bool hostRetriable,
			                         SceneRequestInfo& out );
			//! Host thread: the accepted open's load failed.  The kept session is told so.
			void SceneLoadFailed();
			static constexpr int kSceneRequestWaitMs = 5000;
			void ForTest_SetSceneRequestWaitMs( int ms ) { mSceneRequestWaitMs = ms; }
			//! Doc 94 Q2 follow-up: after an accepted open_scene / new_scene the call waits, holding no lock
			//! (AfterDispatch), until the window attached the new scene or its load failed, at most this
			//! long; then it answers the new headVersion, the load error, or status "opening".  Stop,
			//! SetAccess and any other scene change end the wait at once.
			static constexpr int kSceneLoadWaitMs = 60000;
			void ForTest_SetSceneLoadWaitMs( int ms ) { mSceneLoadWaitMs = ms; }
			//==============================================================
			// Doc 94 root approval (follow-up, 2026-12-12; owner ruling
			// "Harness asks, I approve").  A harness never picks its own root:
			// RISE runs outside the harness's sandbox, so a root it chose would
			// make RISE a write-anywhere deputy.  When open_scene / new_scene
			// names an ABSOLUTE path that no granted root contains, ONE root
			// request is recorded (the scene's folder, or the harness's broader
			// `root`, which must contain it) and the call answers at once
			// ok:false, retriable, status "awaiting_approval".  The window shows
			// the request (the hook below) and the USER answers it there; no
			// MCP verb can.  Allow pins the folder (by identity, as every root)
			// as the ENDPOINT's granted root -- every Full-control session's,
			// until Revoke, quit or the user's own Open -- so the harness's
			// next identical call goes
			// through the Q2 flow; Deny makes that next call answer "declined"
			// once.  One request at a time; it expires after
			// kRootRequestExpiryMs; Stop (Revoke, quit) and leaving Full clear
			// it.  The filesystem root, the home folder and any folder above
			// the home folder are refused without asking.
			//==============================================================
			struct RootRequestInfo
			{
				std::uint64_t    id = 0;
				SceneRequestKind kind = SceneRequestKind::Open;
				std::string      folder;   //!< resolved, absolute: what the user allows
				std::string      label;    //!< the asking session's label (harness-supplied text)
			};
			//! Called on the SERVE thread when a new request is recorded: must not block (the GUI posts to its
			//! main queue, then reads PendingRootRequest).
			typedef std::function<void()> RootRequestHook;
			void SetRootRequestHook( RootRequestHook hook );
			//! Host thread: the request waiting for the user's answer (false = none, or it expired).
			bool PendingRootRequest( RootRequestInfo& out );
			//! Host thread, the USER's answer to request `requestId`.  False when it is no longer waiting
			//! (answered, expired, revoked): nothing changes.
			bool AnswerRootRequest( std::uint64_t requestId, bool allow );
			static constexpr int kRootRequestExpiryMs = 5 * 60 * 1000;
			void ForTest_SetRootRequestExpiryMs( int ms ) { mRootRequestExpiryMs = ms; }
			//==============================================================
			// Doc 94 Q5: the window's VIEW, changed by a Full-control harness
			// (view, select).  Main-thread state, so the change is carried out
			// on the host thread, as Q2's scene requests are decided there.
			//
			// The ask.  A GuiFull session's call is posted to the host through
			// the view-request hook (must NOT block: the GUI posts to its main
			// queue), and the serve thread waits at most kViewRequestWaitMs for
			// the host to take it (RunViewRequest).  It holds the server's session
			// lock while it waits, and no other lock.  Every host-thread entry that
			// takes that lock (Stop, SetAccess, AttachScene, DetachScene,
			// SceneLoadFailed) holds the scene-request block, which abandons a
			// request not yet taken and refuses new ones at once, so the host never
			// waits behind one.  A request not taken in time is abandoned: nothing
			// happens for it later.  One the host has started is waited for (its
			// steps are the user's own view setters: a pass cancel at most), bounded
			// by kViewRunWaitMs; past that the answer says the outcome is unknown.
			//
			// The change.  RunViewRequest calls SceneEditController::HarnessApplyView
			// on the host thread, against the controller attached when the request
			// was made (a scene change since abandons it).  The window then re-reads
			// what it shows of the view.  The session's end releases its view lease
			// (OnSessionClosed): the window's next poll puts the user's view back.
			//==============================================================
			typedef std::function<void( std::uint64_t requestId )> ViewRequestHook;
			//! Called on the SERVE thread with the server's session lock held: must not block.
			void SetViewRequestHook( ViewRequestHook hook );
			//! Host thread.  Carry out request `requestId` now if it still waits (`hostRefusal` non-empty: the
			//! window refuses, `hostRetriable`).  True when the view may have changed: the window re-reads it.
			bool RunViewRequest( std::uint64_t requestId, const std::string& hostRefusal, bool hostRetriable );
			static constexpr int kViewRequestWaitMs = 5000;
			static constexpr int kViewRunWaitMs = 10000;
			void ForTest_SetViewRequestWaitMs( int ms ) { mViewRequestWaitMs = ms; }

			//! Test seam (review P3): hold the scene-request block a host-thread entry holds while it runs.
			void ForTest_BlockSceneRequests( bool on ) { if( on ) BlockSceneRequests_( "a test holds the block" ); else UnblockSceneRequests_(); }

			//! Test seams.  Set before Start.  The dispatch hook runs on the
			//! serve thread under the server's session lock as the first step
			//! of every accepted dispatch; the session hook sees every session
			//! this endpoint creates.
			void ForTest_SetDispatchHook( std::function<void()> hook ) { mDispatchHook = std::move( hook ); }
			void ForTest_SetSessionHook( std::function<void( AgentSession& )> hook ) { mSessionHook = std::move( hook ); }
			//! Before Start: the session clock, and how often idle sessions are looked for.
			void ForTest_SetSessionExpiry( std::int64_t (*clock)(), int tickMs ) { mSessionClockFn = clock; mExpiryTickMs = tickMs; }
			bool ForTest_IsDetaching() const { return mDetaching.load( std::memory_order_acquire ); }
			//! True once the CURRENT generation's revocation latch has fired (between a revoke's first step
			//! and the fresh latch it mints at the end).
			bool ForTest_IsRevoking() const;
			std::uint64_t ForTest_Generation() const;

		private:
			//! Doc 94 Q2 (serve thread): post, wait, answer.  See the block above.
			struct SceneAnswer_
			{
				bool        ok = false;
				bool        retriable = false;
				std::string status;
				std::string message;
				std::string path;
			};
			SceneAnswer_ SubmitSceneRequest_( SceneRequestKind kind, const std::string& rel, const std::string& absPath,
			                                  const std::string& label, const JailRootPin& rootPin );
			//! Host thread, before taking the session lock: refuse a request not yet decided.
			void AbandonSceneRequest_( const std::string& why );
			struct SceneRequestState_;
			//! Doc 94 Q2 follow-up: one accepted open / new, from the window's acceptance to its attach (or
			//! failure, or a cancel).  Guarded by mSceneRequestMutex; signalled on mSceneRequestCv.
			struct SceneLoadWait_;
			std::shared_ptr<SceneLoadWait_> mSceneLoadWait;      //!< the outstanding one (host side)
			std::shared_ptr<SceneLoadWait_> mDispatchLoadWait;   //!< SERVE thread only: what AfterDispatch waits for
			int                  mSceneLoadWaitMs = kSceneLoadWaitMs;
			//! Ends the outstanding load wait (any thread; takes mSceneRequestMutex).  `state`: see SceneLoadWait_.
			void FinishSceneLoadWait_( int state, const std::string& message, const RISE::Cst::CstHeadVersion& head );
			std::mutex           mSceneRequestMutex;   //!< leaf (never held with mSceneMutex taken first)
			std::condition_variable mSceneRequestCv;
			std::shared_ptr<SceneRequestState_> mSceneRequest;   //!< the one waiting (or just decided)
			SceneRequestHook     mSceneRequestHook;    //!< guarded by mSceneRequestMutex
			std::uint64_t        mNextSceneRequestId = 0;
			int                  mSceneRequestWaitMs = kSceneRequestWaitMs;
			//! The accepted change the next DetachScene / AttachScene carry out; guarded by mSceneMutex.
			struct SceneChange_
			{
				bool             active = false;
				SceneRequestKind kind = SceneRequestKind::Open;
				std::string      label;
				std::string      path;   //!< absolute
				std::string      rel;
			};
			SceneChange_         mSceneChange;
			//! The directory of the scene the user opened, by identity: every session's root (guarded by mSceneMutex).
			//! Set ONLY by a user attach (review P1-1): a harness-caused attach never sets or widens it.
			JailRootPin          mGrantedRoot;
			//! Review P1-1: the file a harness asked the window to load (accepted open / new), with the identity
			//! the jail checked, until the window attaches it or fails to.  It outlives a cancel of the request
			//! (Stop, SetAccess, another scene first), so a late arrival is still treated as the harness's.
			//! Guarded by mSceneMutex.
			struct HarnessLoad_
			{
				bool             active = false;
				SceneRequestKind kind = SceneRequestKind::Open;
				std::string      rel, path, label;
				JailRootPin      pin;
				std::uint64_t    dev = 0, ino = 0;
			};
			HarnessLoad_         mHarnessLoad;
			//! How the shown scene came to be (guarded by mSceneMutex): the user's (rooted as before), a
			//! harness's that was verified on arrival (rooted ONLY at mGrantedRoot), or a harness's that was not
			//! (no session at all; mSceneTaint says why).
			enum class SceneRooting_ { User, HarnessVerified, HarnessUnverified };
			SceneRooting_        mSceneRooting = SceneRooting_::User;
			std::string          mSceneTaint;
			//! The window loaded exactly the file the jail checked, and `rel` still names it inside the root.
			static bool VerifyHarnessLoad_( const HarnessLoad_& load, const SceneSnapshot& next, std::string& why );
			//! Review P3: while a host-thread entry that takes the session lock runs, new scene requests are
			//! refused at once (checked under mSceneRequestMutex), so none can start waiting behind it.
			int                  mSceneRequestBlocks = 0;
			std::string          mSceneRequestBlockWhy;
			//! Doc 94 Q5: the one view request waiting or running (guarded by mSceneRequestMutex, signalled on
			//! mSceneRequestCv; abandoned with the scene request by the same block).
			struct ViewRequestState_;
			std::shared_ptr<ViewRequestState_> mViewRequest;
			ViewRequestHook      mViewRequestHook;     //!< guarded by mSceneRequestMutex
			std::uint64_t        mNextViewRequestId = 0;
			int                  mViewRequestWaitMs = kViewRequestWaitMs;
			//! Serve thread: post, wait, answer (`call.result`).
			void SubmitViewRequest_( WindowViewCall& call );
			void AbandonViewRequest_( const std::string& why );   //!< takes mSceneRequestMutex
			void BlockSceneRequests_( const std::string& why );
			void UnblockSceneRequests_();
			struct SceneRequestBlock_
			{
				SceneRequestBlock_( AgentHarnessEndpoint& e, const std::string& why ) : ep( e ) { ep.BlockSceneRequests_( why ); }
				~SceneRequestBlock_() { ep.UnblockSceneRequests_(); }
				AgentHarnessEndpoint& ep;
			};

			//! Doc 94 root approval (serve thread): the root an absolute open_scene / new_scene path goes on under
			//! (`proceed`), or the answer now.  `dir` is the scene's canonical directory, `rootDir` the canonical
			//! `root` argument ("" = none; it contains `dir`).
			struct RootGate_
			{
				bool         proceed = false;
				JailRootPin  pin;
				SceneAnswer_ answer;
			};
			RootGate_ GateRoot_( SceneRequestKind kind, const std::string& dir, const std::string& rootDir,
			                     const std::string& label );
			//! app_state's rootRequest: the recorded request (waiting or declined), false = none.
			bool ReadRootRequest_( std::string& folder, std::string& label, std::string& state );
			//! The one root request (guarded by mSceneMutex).  `declined`: the user said no; the asking
			//! session's next call for the same folder is told so once.
			struct RootRequest_
			{
				bool             active = false;
				bool             declined = false;
				std::uint64_t    id = 0;
				SceneRequestKind kind = SceneRequestKind::Open;
				JailRootPin      pin;
				std::string      label;
				std::chrono::steady_clock::time_point at;   //!< recorded (waiting) or answered (declined)
			};
			RootRequest_         mRootRequest;
			//! The label a scene switch keeps (DropAllSessionsKeeping), so OnSessionClosed leaves its request
			//! alone; guarded by mSceneMutex.
			std::string          mKeepingLabel;
			RootRequestHook      mRootRequestHook;     //!< guarded by mSceneMutex
			std::uint64_t        mNextRootRequestId = 0;
			int                  mRootRequestExpiryMs = kRootRequestExpiryMs;
			//! Drops an expired request (mSceneMutex held).
			void ExpireRootRequest_();

			void SwapScene_( const SceneSnapshot& next );
			bool WriteRecord_( std::string& error );
			//! Latch the current revocation veto; returns it (the caller mints a fresh one when done).
			void LatchRevocation_();
			//! Doc 92 S11/S7: stop the render jobs and simulation bakes harness sessions started (on Stop and
			//! on leaving Full).
			void StopHarnessWork_();
			//! The label prefix every session this endpoint serves carries (AgentLoopbackHttpServer).
			static constexpr const char* kHarnessRequesterPrefix = "harness:";
			void MintRevocation_();

			//! Doc 92 S9: the latch the NEXT session gets; guarded by mSceneMutex.
			std::shared_ptr<HarnessRevocationLatch> mRevocation;
			//! Doc 92 S9: the posture sessions are built at (serve thread reads it in CreateAdapter /
			//! SessionClass; the host writes it under the server's session lock).
			std::atomic<bool>    mFullControl;
			std::function<void()> mRevokeHook;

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
			//! Closes idle sessions when no request arrives to do it (a client that died).
			std::thread          mExpiryThread;
			std::mutex           mExpiryMutex;
			std::condition_variable mExpiryCV;
			bool                 mExpiryStop = false;
			int                  mExpiryTickMs = 5000;
			std::int64_t       (*mSessionClockFn)() = nullptr;
			unsigned int         mNextClientOrdinal = 1;   //!< carried over a restart: a label names one session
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
