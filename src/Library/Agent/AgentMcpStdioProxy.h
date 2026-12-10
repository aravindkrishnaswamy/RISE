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
//      Safe recovery.  The proxy tracks (pid, startStamp, scene, session
//      id).  When a forwarded call fails before it ran (connection refused,
//      401, 404, 503), or a mutating call finds that the record's
//      (pid, startStamp, scene) changed, the proxy re-reads the records and
//      replays ONLY `initialize` (+ notifications/initialized).  Then:
//        * a read-safe call (AgentRpcVerbIsReadSafe, or any non-tools/call
//          request) is retried once;
//        * a mutating call is NEVER replayed -- it returns isError "the
//          RISE session was reset (scene <name>); call read_document
//          before editing";
//        * a mutating call that was sent but whose response was lost
//          returns isError "outcome unknown; call read_document" (it may
//          or may not have applied).  A lost read-safe response is retried.
//
//      Tool-set changes.  The proxy advertises `tools.listChanged` and,
//      after any (re)attach, compares the upstream tools/list with the one
//      the client last received; when they differ it emits
//      `notifications/tools/list_changed` before the response.
//
//    HEADLESS (`rise mcp --scene <file> [--read-only]`)
//      An in-process AgentMcpAdapter (McpSessionClass::Headless, session
//      pinned to Refining, Owner/Commit; --read-only gives Read).
//      `initialize` and `tools/list` answer at once; the scene loads on the
//      first `tools/call` (harness startup timeouts are ~10 s).  A scene
//      that fails to load leaves every tool call answering why.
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
			std::string   scenePath;      //!< non-empty = headless
			bool          readOnly = false;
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
			~AgentMcpStdioProxy();

			std::vector<std::string> HandleLine( const std::string& line );

			//! stderr-bound notes (target choice, ignored records).  Drained by
			//! the caller after each HandleLine.
			std::string TakeNotes();

			bool IsAttached() const { return mAttached; }
			const AgentDiscoveryRecord& Target() const { return mTarget; }
			const std::string& SessionId() const { return mSessionId; }

			//! Socket receive timeout for one forwarded call (default 120 s).
			void SetCallTimeoutMs( int ms ) { mCallTimeoutMs = ms; }

			//! Message texts (tests match on these).
			static const char* const kNoWindowMessage;

		private:
			enum class SendOutcome { Ok, NotDelivered, Lost };
			struct HttpResult
			{
				SendOutcome outcome = SendOutcome::NotDelivered;
				int         status = 0;
				std::string sessionIdHeader;
				std::string body;
			};

			bool ResolveTarget_( AgentDiscoveryRecord& out );
			bool Attach_( const AgentDiscoveryRecord& rec, JsonValue* initResultOut );
			void Detach_();
			HttpResult Post_( const std::string& body, bool withSession );
			bool TargetIdentityChanged_();
			std::string FetchUpstreamToolsDigest_();
			void MaybeNotifyListChanged_( std::vector<std::string>& out );
			std::string SceneLabel_() const;

			McpSubcommandOptions                mOptions;
			std::unique_ptr<AgentMcpAdapter>    mWaitingAdapter;   //!< null-session GuiFull
			std::string                         mClientInitParams; //!< serialized; "" until the client initializes
			bool                                mClientInitialized;
			bool                                mSawInitializedNote;

			bool                                mAttached;
			AgentDiscoveryRecord                mTarget;
			std::string                         mSessionId;
			std::string                         mProtocolVersion;

			bool                                mClientHasToolsList;
			std::string                         mToolsDigest;      //!< tools array the client last received

			int                                 mCallTimeoutMs;
			std::string                         mNotes;
			std::string                         mLastNote;
		};

		//! Headless mode: lazy scene load behind one adapter.
		class AgentMcpHeadlessHost
		{
		public:
			AgentMcpHeadlessHost( const std::string& scenePath, bool readOnly );
			~AgentMcpHeadlessHost();

			//! "" for a notification.
			std::string HandleLine( const std::string& line );

			bool SceneLoaded() const { return mLoaded; }
			std::string TakeNotes();

		private:
			std::string                       mScenePath;
			AgentAutonomy                     mAutonomy;
			std::unique_ptr<AgentMcpAdapter>  mAdapter;   //!< null-session until the first tools/call
			bool                              mLoaded;
			bool                              mLoadAttempted;
			std::string                       mNotes;
		};

		//! `rise mcp ...`: parses `args` (after `mcp`), then serves `in` -> `out`
		//! until EOF.  Returns the process exit code (2 on bad arguments).
		int RunMcpSubcommand( const std::vector<std::string>& args, std::istream& in, std::ostream& out, std::ostream& err );
	}
}

#endif
