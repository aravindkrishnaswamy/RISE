//////////////////////////////////////////////////////////////////////
//
//  AgentMcpStdioProxy.h - doc 92 S8: `rise mcp`, the one-line connect.
//
//    `claude mcp add rise -- <path>/rise mcp` gives a harness a stdio MCP
//    server that works before or after RISE opens and across scene
//    switches.  Two modes:
//
//    PROXY (`rise mcp [--pid N] [--match SUBSTR]`)
//      Newline-delimited JSON-RPC on stdin/stdout, forwarded over loopback
//      HTTP to a running RISE window's AgentHarnessEndpoint, found through
//      its discovery record (AgentDiscoveryRecord.h), carrying the
//      endpoint's bearer token, `Mcp-Session-Id` and `MCP-Protocol-Version`.
//
//      Target.  One live record: attach.  Several: --pid / --match (a
//      substring of the scene path), else the newest process, with a note
//      on stderr.  None: WAITING mode -- `initialize` is answered locally,
//      `tools/list` comes from a null-session GuiFull adapter, and every
//      request re-resolves; a tool call that still finds nothing returns
//      isError "Open RISE, then Settings -> Harness access."
//
//      Target validation.  Before EVERY forwarded call the proxy re-reads
//      its record and requires the same (pid, startStamp, scene, generation,
//      port, token); a missing, stale or changed record means re-attaching
//      (preferring the same pid while it is live).  Requests authenticate
//      with `RISE-HMAC` (the token is never sent) and every response must
//      carry a valid X-RISE-Proof, so a process squatting the port after
//      RISE stopped gets neither the token nor the harness.
//
//      Safe recovery.  When a forwarded call fails before it ran (connection
//      refused, 401, 404), the proxy re-reads the records and replays ONLY
//      `initialize` (+ notifications/initialized).  A 503 ("switching
//      scenes") is retried with a short bounded backoff first.  Any
//      re-attach after an earlier attach -- whatever caused it, and whether
//      a read or a write noticed -- sets RESET PENDING:
//        * while it is set, every mutating call returns isError "the RISE
//          session was reset (scene <name>); call read_document before
//          editing" WITHOUT being sent; only a successful read_document
//          clears it;
//        * a read-safe call (AgentRpcVerbIsReadSafe, or any non-tools/call
//          request) that failed before it ran is retried once;
//        * a mutating call that was sent but whose response was lost
//          returns isError "outcome unknown; call read_document" (it may
//          or may not have applied).  A lost read-safe response is retried.
//      The upstream session is DELETEd on detach, on a repeated initialize
//      and on stdin EOF (Close), so it does not hold one of the endpoint's
//      four session slots.
//
//      Tool-set changes.  The proxy advertises `tools.listChanged` and,
//      after any (re)attach, compares the upstream tools/list with the one
//      the client last received; when they differ it emits
//      `notifications/tools/list_changed` before the response.
//
//    HEADLESS (`rise mcp --scene <file> [--read-only] [--root <dir>]`,
//              `rise mcp --new <file> [--root <dir>]`)
//      An in-process AgentMcpAdapter (McpSessionClass::Headless, session
//      pinned to Refining, Owner/Commit; --read-only gives Read).
//      `initialize` and `tools/list` answer at once; the scene loads on the
//      first `tools/call` (harness startup timeouts are ~10 s).  A scene
//      that fails to load leaves every tool call answering why.
//      Doc 92 S10: --new creates <file> (it must not exist) from the empty
//      starter at that first call, O_EXCL through ProjectRootJail.  The
//      project root is the scene's directory; --root <dir> overrides it
//      (the scene must lie inside it) and the session is re-armed on it.
//
//    Single-threaded: one HandleLine at a time.  POSIX for the proxy's
//    HTTP client; on Windows proxy mode reports itself unsupported.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_AGENTMCPSTDIOPROXY_
#define RISE_AGENT_AGENTMCPSTDIOPROXY_

#include "AgentDiscoveryRecord.h"
#include "AgentRpc.h"   // AgentAutonomy
#include "ChatTrajectory.h"   // McpTrajectoryRecorder (doc 92 S14)

#include <cstdint>
#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

namespace RISE
{
	namespace Agent
	{
		class AgentMcpAdapter;
		class JsonValue;

		struct McpSubcommandOptions
		{
			bool          help = false;
			// Headless
			std::string   scenePath;      //!< non-empty = headless (--scene, or --new's file)
			bool          createNew = false;   //!< doc 92 S10: --new <file> (create it from the empty starter)
			std::string   root;           //!< doc 92 S10: --root <dir> ("" = the scene's directory)
			bool          readOnly = false;
			//! Doc 92 S14: with --scene, record this session's server-side
			//! trajectory (+ a final-scene sidecar) under this directory.
			//! RISE_MCP_TRAJECTORY_DIR supplies it when the flag is absent.
			std::string   trajectoryDir;
			// Proxy target selection
			std::uint64_t pid = 0;        //!< 0 = any
			std::string   match;          //!< scene-path substring; "" = any
			std::string   recordDir;      //!< "" = DefaultHarnessRecordDirectory()
		};

		//! Parses the arguments AFTER `mcp`.  False with `error` on a bad one.
		bool ParseMcpSubcommandArgs( const std::vector<std::string>& args, McpSubcommandOptions& out, std::string& error );
		std::string McpSubcommandUsage();

		//! The stdio side of proxy mode.  Each HandleLine returns the lines to
		//! write to stdout, in order (a list_changed notification, then the
		//! response); empty for a client notification.
		class AgentMcpStdioProxy
		{
		public:
			explicit AgentMcpStdioProxy( const McpSubcommandOptions& options );
			//! Close()s.
			~AgentMcpStdioProxy();

			std::vector<std::string> HandleLine( const std::string& line );

			//! stdin EOF: DELETE the upstream session (best effort) and detach.
			void Close();

			//! stderr-bound notes (target choice, ignored records).  Drained by
			//! the caller after each HandleLine.
			std::string TakeNotes();

			bool IsAttached() const { return mAttached; }
			bool ResetPending() const { return mResetPending; }
			const AgentDiscoveryRecord& Target() const { return mTarget; }
			const std::string& SessionId() const { return mSessionId; }

			//! Socket receive timeout for one forwarded call (default 120 s).
			void SetCallTimeoutMs( int ms ) { mCallTimeoutMs = ms; }
			//! First 503 ("switching scenes") backoff step; doubles, 3 tries.
			void SetBusyBackoffMs( int ms ) { mBusyBackoffMs = ms; }

			//! Message texts (tests match on these).
			static const char* const kNoWindowMessage;
			static const char* const kBusyMessage;
			static const char* const kNotAuthenticMessage;

		private:
			enum class SendOutcome
			{
				Ok,             //!< a complete response that proved itself (or a 401)
				NotDelivered,   //!< never reached a server that could have run it
				Lost,           //!< sent in full; no complete response came back
				NotAuthentic    //!< a response without a valid X-RISE-Proof: not RISE
			};
			struct HttpResult
			{
				SendOutcome outcome = SendOutcome::NotDelivered;
				int         status = 0;
				std::string sessionIdHeader;
				std::string body;
			};

			//! Live records after --pid/--match; `preferPid` wins while it is live.
			bool ResolveTarget_( AgentDiscoveryRecord& out, std::uint64_t preferPid );
			//! Replays initialize (+ notifications/initialized) on `rec`.  A
			//! successful attach after an earlier one sets mResetPending.
			bool Attach_( const AgentDiscoveryRecord& rec, JsonValue* initResultOut );
			bool Reattach_( std::vector<std::string>& out );
			//! DELETEs the upstream session (best effort) and forgets it.
			void Detach_();
			//! True when mTarget's record file still names exactly this target
			//! (pid, startStamp, scene, generation, port, token).
			bool TargetStillCurrent_();
			HttpResult Post_( const std::string& body, bool withSession );
			HttpResult Request_( const std::string& method, const std::string& body, bool withSession,
			                     bool verifyProof, int timeoutMs );
			std::string FetchUpstreamToolsDigest_();
			void MaybeNotifyListChanged_( std::vector<std::string>& out );
			std::string SceneLabel_() const;

			McpSubcommandOptions                mOptions;
			std::unique_ptr<AgentMcpAdapter>    mWaitingAdapter;   //!< null-session GuiFull
			std::string                         mClientInitParams; //!< serialized; "" until the client initializes
			bool                                mClientInitialized;
			bool                                mSawInitializedNote;

			bool                                mAttached;
			bool                                mEverAttached;     //!< since the client's initialize
			//! A re-attach replaced the session (or the process, scene or
			//! generation changed) since the client last read the document:
			//! every mutating call returns the reset error until a successful
			//! read_document.
			bool                                mResetPending;
			//! Doc 94 Q2: this client's own open_scene / new_scene / close_scene was accepted, so the record's
			//! next scene and generation are its own doing: the same window (pid, stamp, port, token) is adopted
			//! WITHOUT re-attaching, and the endpoint kept this session for it.  Anything the endpoint did not
			//! keep answers 404, which re-attaches with the reset rule as before.
			bool                                mOwnSceneChange = false;
			AgentDiscoveryRecord                mTarget;
			std::string                         mSessionId;
			std::string                         mProtocolVersion;

			bool                                mClientHasToolsList;
			std::string                         mToolsDigest;      //!< tools array the client last received

			int                                 mCallTimeoutMs;
			int                                 mBusyBackoffMs;
			std::string                         mNotes;
			std::string                         mLastNote;
		};

		//! Headless mode: lazy scene load behind one adapter.
		class AgentMcpHeadlessHost
		{
		public:
			//! Doc 92 S10: `createNew` creates `scenePath` from the empty starter
			//! (refused if it exists); `root` ("" = the scene's directory) is the
			//! project root the session is armed on.
			AgentMcpHeadlessHost( const std::string& scenePath, bool readOnly, const std::string& trajectoryDir = std::string(),
			                      bool createNew = false, const std::string& root = std::string() );
			~AgentMcpHeadlessHost();

			//! "" for a notification.
			std::string HandleLine( const std::string& line );

			bool SceneLoaded() const { return mLoaded; }
			std::string TakeNotes();

			//! Doc 92 S14: write the session_end snapshot + summary (idempotent;
			//! also run by the destructor).  No-op without a trajectory dir.
			void FinishTrajectory();

			//! Paths of the recorded files ("" when not recording).
			const std::string& TrajectoryPath() const { return mTrajectoryPath; }
			const std::string& SceneSidecarPath() const { return mSceneSidecarPath; }

		private:
			void AfterLine();
			void WriteSidecar( const std::string& text );   //!< atomic: temp file + rename
			void AttachTrajectory();
			std::string                       mScenePath;
			bool                              mCreateNew;
			std::string                       mRoot;
			AgentAutonomy                     mAutonomy;
			std::unique_ptr<AgentMcpAdapter>  mAdapter;   //!< null-session until the first tools/call
			bool                              mLoaded;
			bool                              mLoadAttempted;
			std::string                       mNotes;
			std::shared_ptr<McpTrajectoryRecorder> mTrajectory;
			std::string                       mTrajectoryPath;
			std::string                       mSceneSidecarPath;
			std::uint64_t                     mSidecarRevision;
			std::uint64_t                     mSidecarUuid;
		};

		//! `rise mcp ...`: parses `args` (after `mcp`), then serves `in` -> `out`
		//! until EOF.  Returns the process exit code (2 on bad arguments).
		int RunMcpSubcommand( const std::vector<std::string>& args, std::istream& in, std::ostream& out, std::ostream& err );
	}
}

#endif
