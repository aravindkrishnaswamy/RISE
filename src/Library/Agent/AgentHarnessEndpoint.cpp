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
#include "Json.h"
#include "RenderJobManager.h"
#include "../SceneEditor/FileIdentity.h"
#include "../SceneEditor/SceneEditController.h"
#include "../Simulation/SimulationBakeManager.h"
#include "../Simulation/SimulationProcess.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#ifndef _WIN32
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/mount.h>
#include <sys/param.h>
#endif
#endif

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
			std::shared_ptr<SceneLoadWait_> load;   //!< set at acceptance (open / new)
			std::uint64_t    dev = 0, ino = 0;      //!< review P1-1: the checked leaf (open / new)
		};

		//! Doc 94 Q5: one view request, from the serve thread's post to the host's run.
		struct AgentHarnessEndpoint::ViewRequestState_
		{
			enum State { Pending, Running, Done, Abandoned };
			std::uint64_t                           id = 0;
			SceneEditController::HarnessViewRequest request;
			std::string                             label;
			SceneEditController*                    controller = nullptr;   //!< the scene it was asked of
			State                                   state = Pending;
			std::string                             abandonWhy;
			SceneEditController::HarnessViewResult  result;
		};

		//! Doc 94 Q2 follow-up: see the header.
		struct AgentHarnessEndpoint::SceneLoadWait_
		{
			enum State { Waiting = 0, Loaded = 1, Failed = 2, Cancelled = 3 };
			SceneRequestKind          kind = SceneRequestKind::Open;
			std::string               path;
			int                       state = Waiting;
			std::string               message;
			RISE::Cst::CstHeadVersion head;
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
			// Doc 94 Q2: a scene request still waiting for this thread is refused now, so the serve thread
			// (which holds the session lock while it waits) is not joined behind it.
			SceneRequestBlock_ block( *this, "harness access was turned off in the RISE window; nothing was done" );
			// ... and a call waiting for an accepted scene to load is answered now (the serve thread is joined below).
			FinishSceneLoadWait_( SceneLoadWait_::Cancelled, "harness access was turned off in the RISE window while "
			                      "the scene loaded", RISE::Cst::CstHeadVersion() );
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
				mRootRequest = RootRequest_();   // doc 94 root approval: a Revoke (or quit) answers nothing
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
			SceneRequestBlock_ block( *this, "harness access changed in the RISE window; nothing was done" );   // doc 94 Q2
			FinishSceneLoadWait_( SceneLoadWait_::Cancelled, "harness access changed in the RISE window while the scene "
			                      "loaded", RISE::Cst::CstHeadVersion() );
			{
				// Doc 94 Q2: leaving Full also ends an accepted change's hold (Review cannot change scenes).
				std::lock_guard<std::mutex> lk( mSceneMutex );
				mSceneChange = SceneChange_();
				mRootRequest = RootRequest_();   // doc 94 root approval: and its folder request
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
					// Doc 94 root approval (review follow-up 1): a call in flight when the switch began may have
					// recorded a request after the clear above; no dispatch runs now (the session lock is held).
					mRootRequest = RootRequest_();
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

		bool AgentHarnessEndpoint::VerifyHarnessLoad_( const HarnessLoad_& load, const SceneSnapshot& next, std::string& why )
		{
			// What the Job actually read (its load identity is a stat of the path it loaded) must be the inode the
			// jail checked when the window accepted...
			const FileIdentity& id = next.job->GetCstLoadFileIdentity();
			if( !id.captured || static_cast<std::uint64_t>( id.deviceId ) != load.dev ||
			    static_cast<std::uint64_t>( id.fileId ) != load.ino ) {
				why = "the file the RISE window loaded for `" + load.rel + "` is not the file that was checked inside the "
				      "project root (a folder or the file was replaced while it loaded)";
				return false;
			}
			// ... and `rel` must still reach that inode through the jail, with no symbolic link on the way.
			std::string abs;
			std::uint64_t dev = 0, ino = 0;
			const std::string w = AgentSession::WhyNotOpenableScene( load.pin, load.rel, abs, &dev, &ino );
			if( !w.empty() || dev != load.dev || ino != load.ino || abs != load.path ) {
				why = "`" + load.rel + "` no longer names, inside the project root, the file the RISE window loaded (a folder "
				      "or the file was replaced while it loaded)";
				return false;
			}
			return true;
		}

		void AgentHarnessEndpoint::SwapScene_( const SceneSnapshot& next )
		{
			// Doc 94 Q2: a scene request the host has not decided is refused first, and none can start until this
			// returns: the serve thread holds the session lock while it waits, and this thread is about to take it.
			SceneRequestBlock_ block( *this, "the RISE window changed its scene while this request waited; nothing was done for it" );
			// Review P1-1: is this the window attaching a file a harness asked for (accepted, cancelled since or
			// not)?  Then it is verified against what the jail checked, and it never grants or moves a root.
			HarnessLoad_ load;
			if( next.job ) {
				std::lock_guard<std::mutex> lk( mSceneMutex );
				if( mHarnessLoad.active && ( next.scenePath == mHarnessLoad.path || SameScenePath_( next.scenePath, mHarnessLoad.path ) ) ) {
					load = mHarnessLoad;
					mHarnessLoad = HarnessLoad_();
				}
			}
			std::string whyNot;
			const bool verified = load.active && VerifyHarnessLoad_( load, next, whyNot );
			// The root a USER attach grants: its scene's directory, by identity (taken here, outside every lock).
			JailRootPin userRoot;
			if( next.job && !load.active && !next.scenePath.empty() ) {
				std::string pinError;
				userRoot = ProjectRootJail::PinRoot( std::filesystem::path( next.scenePath ).parent_path().string(), pinError );
			}
			// Is this the accepted harness change arriving (doc 94 Q2)?
			std::string keep;               // the requesting session's label, kept across the swap
			std::string keptMessage;        // what it answers while there is no scene
			SceneChange_ arrived;           // set when this attach completes an open / new
			bool otherScene = false;        // an accepted open / new was overtaken by another scene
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
					} else if( load.active && mSceneChange.kind != SceneRequestKind::Close && load.label == mSceneChange.label &&
					           load.path == mSceneChange.path ) {
						keep    = mSceneChange.label;
						arrived = mSceneChange;
						mSceneChange = SceneChange_();
					} else {
						mSceneChange = SceneChange_();   // something else opened (the user's, or an older request's)
						otherScene = true;
					}
				} else {
					mSceneChange = SceneChange_();
				}
				if( next.job ) {
					if( load.active ) {
						// A harness-caused scene: rooted only at the user's granted root (CreateAdapter), and if it is not
						// the checked file, no session at all.  mGrantedRoot is NOT touched.
						mSceneRooting = verified ? SceneRooting_::HarnessVerified : SceneRooting_::HarnessUnverified;
						mSceneTaint   = verified ? std::string() : whyNot;
					} else {
						// A scene the user opened (or saved under a new name) grants its directory.  An untitled scene pins
						// nothing and keeps the last pin (follow-up ruling 2); a titled scene whose folder cannot be pinned
						// clears it (fail closed).
						mSceneRooting = SceneRooting_::User;
						mSceneTaint.clear();
						if( !next.scenePath.empty() ) mGrantedRoot = userRoot;
					}
				}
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
				{ std::lock_guard<std::mutex> lk( mSceneMutex ); mKeepingLabel = keep; }
				mServer->DropAllSessionsKeeping( keep, swap, [this, &keptMessage]() {
					std::unique_ptr<AgentMcpAdapter> a = CreateAdapter( std::string() );
					if( a && !a->Session() && !keptMessage.empty() ) a->SetNoSessionMessage( keptMessage );
					return a;
				} );
				{ std::lock_guard<std::mutex> lk( mSceneMutex ); mKeepingLabel.clear(); }
			}
			if( arrived.active && next.controller ) {
				SceneEditController::AgentActivityEntry entry;
				entry.label   = arrived.label;
				entry.verb    = VerbOf_( arrived.kind );
				entry.summary = SceneEditController::SanitizeAgentLabelText(
					verified ? arrived.rel : arrived.rel + " (not the checked file: no harness session on it)", 96 );
				entry.timeMs  = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::system_clock::now().time_since_epoch() ).count();
				next.controller->RecordAgentActivity( entry );
				// Doc 94 Q2 follow-up: the call that asked is waiting for exactly this.
				if( verified ) FinishSceneLoadWait_( SceneLoadWait_::Loaded, std::string(), next.controller->ReadAgentHeadVersion() );
				else FinishSceneLoadWait_( SceneLoadWait_::Failed, whyNot + "; no harness session works on it (open_scene a "
				                           "file under the project root, or ask the user)", RISE::Cst::CstHeadVersion() );
			}
			if( otherScene )
				FinishSceneLoadWait_( SceneLoadWait_::Cancelled, "the RISE window opened another scene before this one "
				                      "loaded", RISE::Cst::CstHeadVersion() );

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

		void AgentHarnessEndpoint::BlockSceneRequests_( const std::string& why )
		{
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				++mSceneRequestBlocks;
				mSceneRequestBlockWhy = why;
			}
			AbandonSceneRequest_( why );
			AbandonViewRequest_( why );   // doc 94 Q5: a view request not yet taken goes the same way
		}

		void AgentHarnessEndpoint::UnblockSceneRequests_()
		{
			std::lock_guard<std::mutex> lk( mSceneRequestMutex );
			if( mSceneRequestBlocks > 0 ) --mSceneRequestBlocks;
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
				// Review P3: a host-thread entry that takes the session lock is running (Stop, SetAccess, a scene
				// swap): refuse now rather than wait, so that entry never waits behind this request.
				if( mSceneRequestBlocks > 0 ) {
					r.retriable = true;
					r.message = std::string( VerbOf_( kind ) ) + " refused for now: " + mSceneRequestBlockWhy;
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
			if( st->state == SceneRequestState_::Accepted ) mDispatchLoadWait = st->load;   // serve thread: AfterDispatch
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
				// Doc 94 Q2 follow-up: an empty window takes open_scene and new_scene; there is nothing to close.
				if( st->kind == SceneRequestKind::Close ) a.message = verb + " refused: the RISE window has no scene open";
			} else if( !controller->UnsavedReasons().empty() ) {
				// The ONE definition app_state reports as scene.unsavedChanges / unsavedReasons: the scene's edits and
				// the scene editor's unapplied text (SceneEditController::UnsavedReasons).
				const std::vector<std::string> reasons = controller->UnsavedReasons();
				const bool edits = std::find( reasons.begin(), reasons.end(), "edits" ) != reasons.end();
				const bool text  = std::find( reasons.begin(), reasons.end(), "editorText" ) != reasons.end();
				a.message = verb + " refused: the scene in the RISE window has unsaved changes (" +
				            std::string( edits && text ? "edits, and unapplied text in the scene editor"
				                                       : edits ? "edits" : "unapplied text in the scene editor" ) +
				            "; app_state's scene.unsavedReasons), and RISE never discards them for a harness. " +
				            ( edits && !text ? "Call save_scene first, or ask the user to save or discard them"
				                             : "Ask the user to apply or discard the editor's text (save_scene does not save it)" );
			} else if( [&]() { bool known = false; controller->UnsavedReasons( &known ); return !known; }() ) {
				a.retriable = true;
				a.message = verb + " refused for now: the RISE window has not reported its scene editor yet, so RISE cannot "
				            "tell whether it holds unsaved text; retry";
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
					std::uint64_t dev = 0, ino = 0;   // review P1-1: the identity the arrival is checked against
					if( st->kind == SceneRequestKind::Open ) {
						std::string abs;
						error = AgentSession::WhyNotOpenableScene( st->rootPin, st->rel, abs, &dev, &ino );
						if( error.empty() ) st->absPath = abs;
					} else if( st->kind == SceneRequestKind::New ) {
						std::string abs;
						if( AgentSession::WriteStarterSceneFile( st->rootPin, st->rel, abs, error ) ) {
							st->absPath = abs;
							error = AgentSession::WhyNotOpenableScene( st->rootPin, st->rel, abs, &dev, &ino );
						}
					}
					st->dev = dev;
					st->ino = ino;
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
					if( st->kind != SceneRequestKind::Close ) {
						mHarnessLoad.active = true;
						mHarnessLoad.kind   = st->kind;
						mHarnessLoad.rel    = st->rel;
						mHarnessLoad.path   = st->absPath;
						mHarnessLoad.label  = st->label;
						mHarnessLoad.pin    = st->rootPin;
						mHarnessLoad.dev    = st->dev;
						mHarnessLoad.ino    = st->ino;
					}
					mSceneChange.rel    = st->rel;
					if( st->kind != SceneRequestKind::Close ) {
						// The asking call waits for the attach (AfterDispatch).  Made here, before the window can
						// attach anything, so no outcome is missed.
						st->load = std::make_shared<SceneLoadWait_>();
						st->load->kind = st->kind;
						st->load->path = st->absPath;
						mSceneLoadWait = st->load;
					}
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

		//==================================================================
		// Doc 94 Q5: the window's view, changed by a Full-control harness
		//==================================================================

		void AgentHarnessEndpoint::SetViewRequestHook( ViewRequestHook hook )
		{
			std::lock_guard<std::mutex> lk( mSceneRequestMutex );
			mViewRequestHook = std::move( hook );
		}

		void AgentHarnessEndpoint::AbandonViewRequest_( const std::string& why )
		{
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				if( !mViewRequest || mViewRequest->state != ViewRequestState_::Pending ) return;
				mViewRequest->state = ViewRequestState_::Abandoned;
				mViewRequest->abandonWhy = why;
			}
			mSceneRequestCv.notify_all();
		}

		void AgentHarnessEndpoint::SubmitViewRequest_( WindowViewCall& call )
		{
			// Serve thread, the server's session lock held (by the dispatch): it never waits for the host thread
			// longer than mViewRequestWaitMs for the request to be TAKEN, and the host abandons it before taking
			// that lock (the scene-request block).
			SceneEditController::HarnessViewResult& r = call.result;
			r = SceneEditController::HarnessViewResult();
			const auto refuse = [&]( bool retriable, const char* reason, const std::string& message ) {
				r.ok = false;
				r.retriable = retriable;
				r.reason = reason;
				r.message = message;
			};
			ViewRequestHook hook;
			std::shared_ptr<ViewRequestState_> st = std::make_shared<ViewRequestState_>();
			st->request = call.request;
			st->label = call.label;
			{
				std::lock_guard<std::mutex> sk( mSceneMutex );
				st->controller = mScene.controller;
			}
			if( !st->controller ) { refuse( false, "refused", "no scene is open in the RISE window" ); return; }
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				hook = mViewRequestHook;
				if( !hook ) { refuse( false, "refused", "this RISE window takes no view requests" ); return; }
				if( mSceneRequestBlocks > 0 ) {
					refuse( true, "window_busy", "refused for now: " + mSceneRequestBlockWhy + "; nothing changed -- retry" );
					return;
				}
				st->id = ++mNextViewRequestId;
				mViewRequest = st;
			}
			hook( st->id );
			std::unique_lock<std::mutex> lk( mSceneRequestMutex );
			const bool taken = mSceneRequestCv.wait_for( lk, std::chrono::milliseconds( mViewRequestWaitMs ), [&st]() {
				return st->state != ViewRequestState_::Pending;
			} );
			if( !taken ) {
				st->state = ViewRequestState_::Abandoned;   // the host's run, if it ever comes, does nothing
				st->abandonWhy = "the RISE window did not take the request within " +
					std::to_string( mViewRequestWaitMs / 1000.0 ).substr( 0, 3 ) +
					" s (it may be busy, or showing the user a dialog)";
			}
			if( st->state == ViewRequestState_::Running ) {
				// Taken: the user's own setters run now (a pass cancel each).  Wait for them, bounded.
				mSceneRequestCv.wait_for( lk, std::chrono::milliseconds( kViewRunWaitMs ), [&st]() {
					return st->state == ViewRequestState_::Done;
				} );
			}
			if( mViewRequest == st ) mViewRequest.reset();
			if( st->state == ViewRequestState_::Done ) { r = st->result; return; }
			if( st->state == ViewRequestState_::Running ) {
				refuse( false, "unknown_outcome", "the RISE window took the request but has not finished it within " +
					std::to_string( kViewRunWaitMs / 1000 ) + " s; read app_state to see the view" );
				return;
			}
			refuse( true, "window_busy", st->abandonWhy + "; nothing changed -- retry" );
		}

		bool AgentHarnessEndpoint::RunViewRequest( std::uint64_t requestId, const std::string& hostRefusal, bool hostRetriable )
		{
			std::shared_ptr<ViewRequestState_> st;
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				if( !mViewRequest || mViewRequest->id != requestId || mViewRequest->state != ViewRequestState_::Pending )
					return false;   // abandoned (timed out, revoked, scene changed) or unknown
				st = mViewRequest;
				st->state = ViewRequestState_::Running;
			}
			mSceneRequestCv.notify_all();
			SceneEditController* controller = nullptr;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				controller = mScene.controller;
			}
			SceneEditController::HarnessViewResult result;
			bool ran = false;
			if( !hostRefusal.empty() ) {
				result.retriable = hostRetriable;
				result.reason = "window_busy";
				result.message = "the RISE window refused: " + hostRefusal;
			}
			else if( !controller || controller != st->controller ) {
				result.reason = "refused";
				result.message = "the RISE window's scene changed before the request ran; nothing changed";
			}
			else {
				// The window's main thread: the same thread as every user view action.
				result = controller->HarnessApplyView( st->request,
					SceneEditController::AgentEditAttribution( String( st->label.c_str() ), String( "view" ) ) );
				ran = true;
			}
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				st->result = result;
				st->state = ViewRequestState_::Done;
			}
			mSceneRequestCv.notify_all();
			return ran && result.ok;
		}

		void AgentHarnessEndpoint::FinishSceneLoadWait_( int state, const std::string& message,
		                                                const RISE::Cst::CstHeadVersion& head )
		{
			{
				std::lock_guard<std::mutex> lk( mSceneRequestMutex );
				if( !mSceneLoadWait ) return;
				if( mSceneLoadWait->state == SceneLoadWait_::Waiting ) {
					mSceneLoadWait->state   = state;
					mSceneLoadWait->message = message;
					mSceneLoadWait->head    = head;
				}
				mSceneLoadWait.reset();
			}
			mSceneRequestCv.notify_all();
		}

		std::string AgentHarnessEndpoint::AfterDispatch( const std::string& response )
		{
			// Serve thread, NO lock held (the session lock is released): the window's detach and attach, which
			// take that lock, run while this waits, and every host-thread entry that ends the wait (Stop,
			// SetAccess, a scene change, a failed load) needs no lock this thread holds.
			std::shared_ptr<SceneLoadWait_> w;
			w.swap( mDispatchLoadWait );
			if( !w ) return response;
			int state = SceneLoadWait_::Waiting;
			std::string message;
			RISE::Cst::CstHeadVersion head;
			{
				std::unique_lock<std::mutex> lk( mSceneRequestMutex );
				mSceneRequestCv.wait_for( lk, std::chrono::milliseconds( mSceneLoadWaitMs ),
				                          [&w]() { return w->state != SceneLoadWait_::Waiting; } );
				state = w->state; message = w->message; head = w->head;
			}
			// The verb's answer, rewritten with the outcome.
			JsonValue env, inner;
			std::string e;
			if( !JsonParse( response, env, e ) || !env.isObject() ) return response;
			JsonValue result = env.get( "result" );
			JsonValue content = result.get( "content" );
			if( !content.isArray() || content.size() == 0 ) return response;
			if( !JsonParse( content.at( 0 ).get( "text" ).asString(), inner, e ) || !inner.isObject() ) return response;
			const char* verb = w->kind == SceneRequestKind::New ? "new_scene" : "open_scene";
			if( state == SceneLoadWait_::Loaded ) {
				JsonValue hv = JsonValue::MakeObject();
				hv.set( "uuid",     JsonValue::MakeNumber( static_cast<double>( head.uuid ) ) );
				hv.set( "revision", JsonValue::MakeNumber( static_cast<double>( head.revision ) ) );
				inner.set( "status", JsonValue::MakeString( w->kind == SceneRequestKind::New ? "created" : "opened" ) );
				inner.set( "headVersion", hv );
				inner.set( "message", JsonValue::MakeString( "the RISE window shows " + w->path + " now, and this session "
					"works on it (nothing of the old scene carries over: tickets, plan, revisions, headVersion)" ) );
			} else if( state == SceneLoadWait_::Failed ) {
				inner.set( "ok", JsonValue::MakeBool( false ) );
				inner.set( "status", JsonValue::MakeString( "load_failed" ) );
				inner.set( "message", JsonValue::MakeString( std::string( verb ) + ": " + message ) );
			} else {
				inner.set( "status", JsonValue::MakeString( "opening" ) );
				inner.set( "message", JsonValue::MakeString( state == SceneLoadWait_::Cancelled
					? std::string( verb ) + ": the window accepted it, but " + message + "; call read_document to see what is open"
					: std::string( verb ) + ": the RISE window is still loading " + w->path + " after " +
					  std::to_string( mSceneLoadWaitMs / 1000 ) + " s; poll app_state until its scene.path is this file (scene.open false and window.reason say if it failed)" ) );
			}
			JsonValue block = content.at( 0 );
			block.set( "text", JsonValue::MakeString( JsonSerialize( inner ) ) );
			JsonValue newContent = JsonValue::MakeArray();
			newContent.push_back( block );
			for( std::size_t i = 1; i < content.size(); ++i ) newContent.push_back( content.at( i ) );
			result.set( "content", newContent );
			env.set( "result", result );
			return JsonSerialize( env );
		}

		void AgentHarnessEndpoint::SceneLoadFailed()
		{
			SceneRequestBlock_ block( *this, "the RISE window failed to load a scene; nothing was done for this request" );
			FinishSceneLoadWait_( SceneLoadWait_::Failed, "the RISE window could not load the scene (it shows the error); "
			                      "no scene is open now", RISE::Cst::CstHeadVersion() );
			SceneChange_ failed;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				if( mSceneChange.active && mSceneChange.kind != SceneRequestKind::Close ) failed = mSceneChange;
				mSceneChange = SceneChange_();
				mHarnessLoad = HarnessLoad_();   // review P1-1: nothing of it will arrive
			}
			if( !failed.active || !mRunning || !mServer ) return;
			// Nothing is open now (the old scene was closed first, as File > Open does).  The kept session,
			// which was told "opening", answers why.
			const std::string message = "RISE could not load `" + failed.rel + "` (the window shows the error); no "
			                            "scene is open now until the user opens one";
			{ std::lock_guard<std::mutex> lk( mSceneMutex ); mKeepingLabel = failed.label; }
			mServer->DropAllSessionsKeeping( failed.label, std::function<void()>(), [this, &message]() {
				std::unique_ptr<AgentMcpAdapter> a = CreateAdapter( std::string() );
				if( a && !a->Session() ) a->SetNoSessionMessage( message );
				return a;
			} );
			{ std::lock_guard<std::mutex> lk( mSceneMutex ); mKeepingLabel.clear(); }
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
			// Doc 94 Q2: how a Full-control session asks the window for a scene change.
			const AgentSession::WindowSceneHost windowHost = [this]( const AgentSession::WindowSceneRequest& q ) {
				const SceneRequestKind kind =
					q.kind == AgentSession::WindowSceneRequest::Kind::Open ? SceneRequestKind::Open :
					q.kind == AgentSession::WindowSceneRequest::Kind::New  ? SceneRequestKind::New  : SceneRequestKind::Close;
				const SceneAnswer_ a = SubmitSceneRequest_( kind, q.rel, q.absPath, q.label, q.rootPin );
				AgentSession::WindowSceneOutcome o;
				o.ok = a.ok; o.retriable = a.retriable; o.status = a.status; o.message = a.message; o.path = a.path;
				return o;
			};
			// Doc 94 root approval: an absolute path no granted root contains asks the user (GateRoot_).
			const AgentSession::WindowRootHost rootHost = [this]( AgentSession::WindowSceneRequest::Kind k,
				const std::string& dir, const std::string& rootDir, const std::string& label ) {
				const SceneRequestKind kind = k == AgentSession::WindowSceneRequest::Kind::New ? SceneRequestKind::New
				                                                                               : SceneRequestKind::Open;
				const RootGate_ g = GateRoot_( kind, dir, rootDir, label );
				AgentSession::WindowRootGate o;
				o.proceed = g.proceed;
				o.pin     = g.pin;
				o.answer.ok = g.answer.ok; o.answer.retriable = g.answer.retriable; o.answer.status = g.answer.status;
				o.answer.message = g.answer.message; o.answer.path = g.answer.path;
				return o;
			};
			const AgentSession::WindowRootRequestReader rootReader = [this]( AgentSession::WindowRootRequestView& v ) {
				return ReadRootRequest_( v.folder, v.label, v.state );
			};
			// Review P1-1: how the shown scene came to be decides its root (see SwapScene_).
			SceneRooting_ rooting = SceneRooting_::User;
			std::string taint;
			JailRootPin granted;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				rooting = mSceneRooting;
				taint   = mSceneTaint;
				granted = mGrantedRoot;
			}
			std::unique_ptr<AgentSession> session;
			// A harness-caused scene that is not the file the jail checked gets no session at all: nothing reads it,
			// writes beside it or roots at it.  (Full control can still open a checked scene over it.)
			if( s.job && rooting != SceneRooting_::HarnessUnverified ) {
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
				// window shows a scene a harness opened under it.  A scene the USER opened outside it falls back to
				// its own directory (the user's act).  A harness-opened scene NEVER falls back (review P1-1): with no
				// granted root containing it (a Revoke cleared the root) its sessions have no root at all.
				bool rooted = false;
				if( session && granted.IsSet() && !s.scenePath.empty() ) {
					std::error_code ec;
					const std::filesystem::path dir = std::filesystem::weakly_canonical(
						std::filesystem::path( s.scenePath ).parent_path(), ec );
					std::string below;   // by the root's identity, whatever spelling (a firmlink) the scene path has
					if( !ec && RelativeToPinByIdentity( dir.string(), granted, below ) ) { session->SetDeclaredProjectRoot( granted ); rooted = true; }
				}
				if( session && !rooted && rooting == SceneRooting_::HarnessVerified ) {
					session->SetNoProjectRoot( "a harness opened the scene the RISE window shows, and the project root it was "
					                          "opened under is gone (access was revoked since), so there is no project root: ask "
					                          "the user to open or save a scene" );
				}
				// Doc 94 Q2: Full control may open, create and close the window's scene through this endpoint.
				if( session && full ) session->SetWindowSceneHost( windowHost );
				// Doc 94 root approval: ... and ask the user for a folder outside the root.
				if( session && full ) session->SetWindowRootHost( rootHost, rootReader );
				// Doc 94 Q5: ... and change the window's view and selection, on its main thread.
				if( session && full ) session->SetWindowViewHost( [this]( WindowViewCall& call ) { SubmitViewRequest_( call ); } );
				if( session && mSessionHook ) mSessionHook( *session );
			}
			const bool haveScene = session != nullptr;
			std::unique_ptr<AgentMcpAdapter> adapter( new AgentMcpAdapter(
				std::move( session ),
				full ? AgentAutonomy::Commit : AgentAutonomy::Propose,
				full ? McpSessionClass::GuiFull : McpSessionClass::GuiReview ) );
			if( !haveScene ) adapter->SetNoSessionMessage( s.job && rooting == SceneRooting_::HarnessUnverified
				? "no harness session works on the scene in the RISE window: " + taint + ". open_scene a file under the "
				  "project root, or ask the user"
				: std::string( kNoSceneMessage ) );
			// Doc 94 Q2 follow-up: an EMPTY Full-control window still takes open_scene and new_scene.  The root is
			// the last one pinned in this app run (the folder of the last scene the user opened or saved as, by
			// identity, kept across a close; Revoke clears it).  None: the user must open a scene first.
			if( !haveScene && full ) {
				// app_state in such a window (doc 94 Q1 + Q2): what is shown (nothing, or a scene no harness session
				// works on, and why), the root open_scene / new_scene would use, and whether they can.
				adapter->SetScenelessAppState( [this]() {
					SceneSnapshot sc;
					JailRootPin root;
					std::string taint;
					{
						std::lock_guard<std::mutex> lk( mSceneMutex );
						sc = mScene;
						root = mGrantedRoot;
						taint = mSceneTaint;
					}
					JsonValue r = JsonValue::MakeObject();
					r.set( "ok", JsonValue::MakeBool( true ) );
					r.set( "surface", JsonValue::MakeString( "window" ) );
					JsonValue scene = JsonValue::MakeObject();
					const bool shown = sc.job != nullptr;
					scene.set( "open", JsonValue::MakeBool( shown ) );
					scene.set( "path", JsonValue::MakeString( shown ? sc.scenePath : std::string() ) );
					scene.set( "untitled", JsonValue::MakeBool( shown && sc.scenePath.empty() ) );
					JsonValue reasons = JsonValue::MakeArray();
					if( shown && sc.controller )
						for( const std::string& u : sc.controller->UnsavedReasons() ) reasons.push_back( JsonValue::MakeString( u ) );
					scene.set( "unsavedChanges", JsonValue::MakeBool( reasons.size() > 0 ) );
					scene.set( "unsavedReasons", reasons );
					scene.set( "harnessSession", JsonValue::MakeBool( false ) );
					r.set( "scene", scene );
					r.set( "projectRoot", JsonValue::MakeString( root.IsSet() ? root.path : std::string() ) );
					r.set( "canOpen", JsonValue::MakeBool( root.IsSet() ) );
					// Doc 94 root approval: a folder request the user has not answered yet, or just declined.
					std::string rqFolder, rqLabel, rqState;
					if( ReadRootRequest_( rqFolder, rqLabel, rqState ) ) {
						JsonValue rq = JsonValue::MakeObject();
						rq.set( "folder", JsonValue::MakeString( rqFolder ) );
						rq.set( "label", JsonValue::MakeString( rqLabel ) );
						rq.set( "state", JsonValue::MakeString( rqState ) );
						r.set( "rootRequest", rq );
					}
					JsonValue window = JsonValue::MakeObject();
					window.set( "available", JsonValue::MakeBool( false ) );
					window.set( "reason", JsonValue::MakeString( shown
						? "no harness session works on the scene the RISE window shows: " + taint
						: std::string( root.IsSet()
							? "no scene is open in the RISE window: open_scene or new_scene under projectRoot, or ask the user"
							: "no scene is open in the RISE window, and none has been opened since RISE started (or since "
							  "access was revoked): open_scene or new_scene an ABSOLUTE path to ask the user to allow its "
							  "folder, or ask the user to open a scene" ) ) );
					r.set( "window", window );
					return r;
				} );
				adapter->SetScenelessWindowHost( [this, windowHost, rootHost]( int kind, const std::string& path,
				                                                             const std::string& rootArg, const std::string& label ) {
					JailRootPin root;
					{
						std::lock_guard<std::mutex> lk( mSceneMutex );
						root = mGrantedRoot;
					}
					const AgentSession::WindowSceneOutcome o = AgentSession::RequestWindowSceneFor( windowHost, rootHost, label, root,
						kind == 0 ? AgentSession::WindowSceneRequest::Kind::Open : AgentSession::WindowSceneRequest::Kind::New,
						path, rootArg, "no scene has been opened in RISE since it started (or since access was revoked), so "
						"there is no project root: give an ABSOLUTE path to ask the user to allow its folder, or ask the user "
						"to open a scene first" );
					AgentMcpAdapter::ScenelessSceneAnswer a;
					a.ok = o.ok; a.retriable = o.retriable; a.status = o.status; a.message = o.message; a.path = o.path;
					return a;
				} );
			}
			return adapter;
		}

		//==================================================================
		// Doc 94 root approval (follow-up, 2026-12-12): see the header.
		//==================================================================

		namespace
		{
			//! The user's home folder, resolved ("" when unknown).
			std::string HomeFolder_()
			{
				std::string home;
				if( const char* h = std::getenv( "HOME" ) ) home = h;
#ifndef _WIN32
				if( home.empty() ) {
					const struct passwd* pw = ::getpwuid( ::getuid() );
					if( pw && pw->pw_dir ) home = pw->pw_dir;
				}
#endif
				if( home.empty() ) return std::string();
				std::error_code ec;
				const std::filesystem::path c = std::filesystem::weakly_canonical( home, ec );
				return ec ? home : c.string();
			}
		}

		namespace
		{
			//! Why RISE never asks the user to allow `pin` ("" = it may ask), by IDENTITY (review follow-up 2: a
			//! spelling check missed /System/Volumes/Data, a mount point holding the home folder): the filesystem
			//! root, the home folder or any folder above it (device and inode, so a firmlink or symlink spelling of
			//! the same directory is the same), and any mount point (a whole volume).
			std::string WhyNeverAsk_( const JailRootPin& pin )
			{
				if( pin.path == "/" ) return "the whole disk";
#ifdef _WIN32
				return std::string();
#else
				const auto same = [&pin]( const struct stat& st ) {
					return static_cast<std::uint64_t>( st.st_dev ) == pin.dev && static_cast<std::uint64_t>( st.st_ino ) == pin.ino;
				};
				struct stat st;
				if( ::stat( "/", &st ) == 0 && same( st ) ) return "the whole disk";
				std::string p = HomeFolder_();
				while( !p.empty() ) {
					if( ::stat( p.c_str(), &st ) == 0 && same( st ) ) return "the home folder, or a folder above it";
					if( p == "/" ) break;
					const std::size_t slash = p.rfind( '/' );
					if( slash == std::string::npos ) break;
					p = slash == 0 ? std::string( "/" ) : p.substr( 0, slash );
				}
				const int fd = ::open( pin.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC );
				if( fd < 0 ) return "it cannot be opened to check it";
				std::string why;
				if( ::fstat( fd, &st ) != 0 || !same( st ) ) why = "it changed while it was checked";
#ifdef __APPLE__
				struct statfs fs;
				struct stat ms;
				if( why.empty() && ::fstatfs( fd, &fs ) == 0 && ::stat( fs.f_mntonname, &ms ) == 0 &&
				    ms.st_dev == st.st_dev && ms.st_ino == st.st_ino )
					why = "a whole volume (a mount point)";
#else
				struct stat ps;
				if( why.empty() && ::fstatat( fd, "..", &ps, 0 ) == 0 && ( ps.st_dev != st.st_dev || ps.st_ino == st.st_ino ) )
					why = "a whole volume (a mount point)";
#endif
				::close( fd );
				return why;
#endif
			}
		}

		void AgentHarnessEndpoint::ExpireRootRequest_()
		{
			if( mRootRequest.active &&
			    std::chrono::steady_clock::now() - mRootRequest.at >= std::chrono::milliseconds( mRootRequestExpiryMs ) )
				mRootRequest = RootRequest_();
		}

		AgentHarnessEndpoint::RootGate_ AgentHarnessEndpoint::GateRoot_( SceneRequestKind kind, const std::string& dir,
		                                                                 const std::string& rootDir, const std::string& label )
		{
			RootGate_ g;
			const std::string verb = VerbOf_( kind );
			// Review follow-up 1: never while access is changing (or is not Full): a request recorded now would
			// outlive the posture it was asked under.
			if( mDetaching.load() || !mFullControl.load() ) {
				g.answer.retriable = true;
				g.answer.message = verb + " refused: the RISE window is changing its scene or harness access; nothing "
					"was asked (try again)";
				return g;
			}
			// A root the user granted (the folder of the scene they opened, or one they allowed) that contains it,
			// by its identity (review follow-up 4: any spelling of the same folder).
			JailRootPin granted;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				granted = mGrantedRoot;
			}
			std::string below;
			if( granted.IsSet() && RelativeToPinByIdentity( dir, granted, below ) &&
			    ( rootDir.empty() || RelativeToPinByIdentity( rootDir, granted, below ) ) ) {
				g.proceed = true;
				g.pin = granted;
				return g;
			}
			// The folder to ask for, by identity now: what the user is shown is what Allow pins.
			const std::string want = rootDir.empty() ? dir : rootDir;
			std::string error;
			const JailRootPin pin = ProjectRootJail::PinRoot( want, error );
			if( !pin.IsSet() ) {
				g.answer.message = verb + " refused: the folder " + want + " cannot be asked for (" + error + ")" +
					( rootDir.empty() && kind == SceneRequestKind::New
						? "; to create the scene in a new folder, pass `root` naming an existing folder that contains it"
						: std::string() );
				return g;
			}
			const std::string never = WhyNeverAsk_( pin );
			if( !never.empty() ) {
				g.answer.message = verb + " refused: RISE never asks the user to allow " + pin.path + " (" + never +
					"); name the project's own folder (put the scene in one, or pass a narrower `root`)";
				return g;
			}
			bool notify = false;
			RootRequestHook hook;
			{
				std::lock_guard<std::mutex> lk( mSceneMutex );
				ExpireRootRequest_();
				const bool same = mRootRequest.active && mRootRequest.label == label &&
				                  mRootRequest.pin.dev == pin.dev && mRootRequest.pin.ino == pin.ino;
				if( mRootRequest.active && !mRootRequest.declined && !same ) {
					g.answer.retriable = true;
					g.answer.message = verb + " refused for now: another folder request is waiting for the user (" +
						mRootRequest.pin.path + "); call again after they answer it";
					return g;
				}
				if( same && mRootRequest.declined ) {
					mRootRequest = RootRequest_();   // told once
					g.answer.status = "declined";
					g.answer.message = verb + " refused: the user declined to let this harness open, create and write files "
						"in " + pin.path + ". Do not ask for it again unless the user tells you to.";
					return g;
				}
				if( !same ) {
					// A new request (a declined one of another session's, or another folder's, is replaced).
					mRootRequest = RootRequest_();
					mRootRequest.active = true;
					mRootRequest.id     = ++mNextRootRequestId;
					mRootRequest.kind   = kind;
					mRootRequest.pin    = pin;
					mRootRequest.label  = label;
					mRootRequest.at     = std::chrono::steady_clock::now();
					notify = true;
					hook = mRootRequestHook;
				}
			}
			if( notify && hook ) hook();
			g.answer.retriable = true;
			g.answer.status = "awaiting_approval";
			g.answer.message = verb + " is waiting for the user: the RISE window is asking them to allow " + pin.path +
				" as the project root, where connected harnesses may open, create and write files. Call " + verb + " again "
				"with the same arguments (or poll app_state's rootRequest) after they answer; the request expires after 5 "
				"minutes.";
			return g;
		}

		bool AgentHarnessEndpoint::ReadRootRequest_( std::string& folder, std::string& label, std::string& state )
		{
			std::lock_guard<std::mutex> lk( mSceneMutex );
			ExpireRootRequest_();
			if( !mRootRequest.active ) return false;
			folder = mRootRequest.pin.path;
			label  = mRootRequest.label;
			state  = mRootRequest.declined ? "declined" : "waiting";
			return true;
		}

		void AgentHarnessEndpoint::SetRootRequestHook( RootRequestHook hook )
		{
			std::lock_guard<std::mutex> lk( mSceneMutex );
			mRootRequestHook = std::move( hook );
		}

		bool AgentHarnessEndpoint::PendingRootRequest( RootRequestInfo& out )
		{
			out = RootRequestInfo();
			std::lock_guard<std::mutex> lk( mSceneMutex );
			ExpireRootRequest_();
			if( !mRootRequest.active || mRootRequest.declined ) return false;
			out.id     = mRootRequest.id;
			out.kind   = mRootRequest.kind;
			out.folder = mRootRequest.pin.path;
			out.label  = mRootRequest.label;
			return true;
		}

		bool AgentHarnessEndpoint::AnswerRootRequest( std::uint64_t requestId, bool allow )
		{
			// Review follow-up 1: only while Full control is on (host thread: mRunning and mAccess are its own).
			if( !mRunning || mAccess != HarnessAccess::Full ) return false;
			std::lock_guard<std::mutex> lk( mSceneMutex );
			ExpireRootRequest_();
			if( !mRootRequest.active || mRootRequest.declined || mRootRequest.id != requestId ) return false;
			if( allow ) {
				// The folder by the identity it had when the user was asked: one moved or replaced since is
				// refused by every jail Open on this pin.
				mGrantedRoot  = mRootRequest.pin;
				mRootRequest = RootRequest_();
			} else {
				mRootRequest.declined = true;
				mRootRequest.at       = std::chrono::steady_clock::now();
			}
			return true;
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
				// Doc 94 root approval (review follow-up 3): its folder request, waiting or declined, has nobody to
				// answer -- unless this is the session a scene switch keeps (same label, a fresh session).
				if( mRootRequest.active && mRootRequest.label == label && label != mKeepingLabel ) mRootRequest = RootRequest_();
			}
			if( controller ) {
				controller->EndHarnessSession( label );   // doc 94 Q4: its timeline playback and playhead too
				controller->TakeHarnessNotice( label );   // nobody is left to tell
				// Doc 94 Q5: the view it changed is given back (the window's next poll does it, on its thread).
				controller->ReleaseHarnessViewLease( label );
			}
		}

		bool AgentHarnessEndpoint::AcceptDispatch()
		{
			mDispatchLoadWait.reset();   // doc 94 Q2: serve thread; only this dispatch's own wait counts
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
