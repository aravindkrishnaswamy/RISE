//////////////////////////////////////////////////////////////////////
//
//  AgentAppState.h - doc 94 Q1, Q3 and Q4: a harness sees what the user at
//    the window sees, steps the shared history as their Cmd-Z does, and
//    drives the timeline as their transport does.  AgentRpc dispatches the
//    five verbs here.
//
//      app_state {}                read-safe.  The scene (path, unsaved changes,
//                                  head), the selection, the Edit menu's undo and
//                                  redo, the timeline and who plays it, the
//                                  viewport, the window's own render, recent
//                                  files and the notices on screen.  Headless:
//                                  the scene part, `window:{available:false}`.
//      read_log {since?, limit?}   read-safe.  The log drawer's lines, with a
//                                  cursor (`next`) to tail it.
//      undo {} / redo {}           Owner, Commit, a window only.  The user's
//                                  Cmd-Z / Shift-Cmd-Z on the SHARED history
//                                  (owner ruling 3): any step, the user's or a
//                                  harness's, keeps its label; each accepted call
//                                  is an entry in the Harness activity list.
//      view {action, ...}          doc 94 Q5, Owner, Commit, a window only: a
//                                  pane's camera (free-fly pose, scene camera,
//                                  home, axis), named views, render mode and
//                                  x-ray, as the user's own controls; carried
//                                  out on the window's main thread.
//      select {category?, name?}   doc 94 Q5: what the inspector shows (a camera
//                                  pick makes it the active camera, as the
//                                  outliner's does); {} clears it.
//      timeline {action, time?, fps?, loop?}
//                                  Owner, Commit, a window only.  play, pause,
//                                  seek, stop for any animation; the answer is
//                                  the timeline after it.  Playback it starts is
//                                  the session's until the user touches the
//                                  transport; the user's is never touched.  No
//                                  undo step.  `stop` and the session's end put
//                                  the playhead back where the user had it
//                                  (SceneEditController::HarnessTimeline).
//
//    Where each field comes from, and what is refused when, is in
//    docs/agentic-redesign/94-driving-the-app.md ("Q1 as built", "Q3 as built",
//    "Q4 as built").
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_AGENTAPPSTATE_
#define RISE_AGENT_AGENTAPPSTATE_

#include "Json.h"
#include "../SceneEditor/SceneEditController.h"   // doc 94 Q5: HarnessViewRequest / HarnessViewResult

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace RISE
{
	namespace Agent
	{
		class AgentSession;

		//! The lines the window's log drawer shows (events, warnings, errors, fatal errors; not info), kept
		//! for read_log.  One per process: a printer on the global log, installed once and never removed (the
		//! log cannot remove one printer).  Its own lock is a LEAF: a line is logged from any thread, often
		//! with library locks held, and nothing is called while it is held.
		class AgentLogRing
		{
		public:
			struct Line
			{
				std::uint64_t seq = 0;      //!< monotonic, never 0
				int           level = 0;    //!< LOG_ENUM
				std::string   text;
				std::int64_t  timeMs = 0;   //!< wall clock
			};
			static const std::size_t kCapacity  = 2000;    //!< lines kept
			static const std::size_t kLineBytes = 2000;    //!< a longer line is cut (on a character boundary when read)

			//! The ring, installed on the global log on first use.
			static AgentLogRing& Instance();
			//! Install the printer now (idempotent): lines logged before it are not seen.
			static void Install();

			void Append( int level, const char* text );
			//! The window cleared its drawer: a read without `since` starts after this.
			void MarkCleared();

			struct ReadResult
			{
				std::vector<Line> lines;          //!< oldest first
				std::uint64_t     newest = 0;     //!< the newest seq logged (0 = none yet)
				std::uint64_t     oldest = 0;     //!< the oldest seq still held (0 = none)
				std::uint64_t     clearedThrough = 0;
				std::uint64_t     missed = 0;     //!< lines after `since` no longer held
				bool              more = false;   //!< lines after the last one returned are waiting
			};
			//! `hasSince`: the lines after `since`, oldest first, at most `limit`.  Otherwise the drawer's
			//! last `limit` lines (after the last clear).
			ReadResult Read( bool hasSince, std::uint64_t since, std::size_t limit ) const;

		private:
			AgentLogRing() {}
			mutable std::mutex mMutex;
			std::vector<Line>  mLines;          //!< a ring of kCapacity, oldest at mHead once full
			std::size_t        mHead = 0;
			std::uint64_t      mNextSeq = 1;
			std::uint64_t      mClearedThrough = 0;
		};

		//! Doc 94 Q5: one view or select call on its way to the window's main thread (AgentSession::
		//! WindowViewHost; AgentHarnessEndpoint carries it out).  `result` is the answer: the window's, or why
		//! the window never carried it out (refused before it was asked, abandoned, not taken in time).
		struct WindowViewCall
		{
			SceneEditController::HarnessViewRequest request;
			std::string                             label;     //!< the asking session
			SceneEditController::HarnessViewResult  result;
		};

		//! Doc 94 Q5: the camera `pane` shows, as read_viewport's viewportCamera says it (AgentRpc.cpp).
		JsonValue AgentRpcPaneCameraJson( const AgentSession& session, unsigned int pane );

		//! app_state, read_log, undo, redo, timeline, view, select.
		bool IsAgentAppStateVerb( const std::string& method );

		//! Doc 94 Q2: read_log in a window with no scene open (the log ring is the process's).
		bool HandleAgentReadLogWithoutScene( const JsonValue& params, JsonValue& result, int& errorCode,
		                                     std::string& errorMessage );

		//! Run one of them for `session`.  False with a JSON-RPC `errorCode` / `errorMessage` for a malformed
		//! call; a refusal is a result ({ok:false, ...}).
		bool HandleAgentAppStateVerb( const std::string& method, const JsonValue& params, AgentSession& session,
			JsonValue& result, int& errorCode, std::string& errorMessage );
	}
}

#endif
