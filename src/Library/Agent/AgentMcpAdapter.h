//////////////////////////////////////////////////////////////////////
//
//  AgentMcpAdapter.h - a PURE MCP (Model Context Protocol) envelope
//    adapter over AgentRpcDispatcher (Secure-MCP slice 1).
//
//    RISE already speaks its OWN JSON-RPC 2.0 dispatch for the 14 agent
//    verbs (AgentRpc.h's AgentRpcDispatcher::HandleLine).  This adapter
//    wraps that dispatcher and re-frames the SAME verb surface as MCP tools,
//    so an MCP client (Claude Code, or any other MCP host) can drive
//    RISE over `rise --agent-stdio --mcp <scene>`.  ZERO changes to
//    AgentRpcDispatcher / AgentSession / verb semantics -- this is
//    strictly an envelope translator:
//
//      MCP `initialize`             -> capability handshake (no dispatch)
//      MCP `notifications/initialized` -> NO response line (a true MCP
//                                         notification -- see HandleLine's
//                                         doc for why this differs from
//                                         AgentRpcDispatcher's respond-to-
//                                         everything convention)
//      MCP `ping`                    -> liveness check; MCP spec mandates
//                                        the server respond with an empty
//                                        object result ({}), handled here
//                                        directly (no dispatch).
//      MCP `tools/list`              -> every dispatcher verb, each as an MCP Tool
//                                        {name, description, inputSchema}
//      MCP `tools/call {name,args}`  -> builds an internal JSON-RPC
//                                        request line for the named verb,
//                                        runs it through the WRAPPED
//                                        AgentRpcDispatcher, and re-wraps
//                                        the result as an MCP
//                                        CallToolResult ({content:[...],
//                                        isError}).  A PROTOCOL failure
//                                        (unknown tool name, malformed
//                                        arguments shape) is a JSON-RPC
//                                        error response; a TOOL-EXECUTION
//                                        failure (the wrapped verb itself
//                                        returned a JSON-RPC error, e.g.
//                                        propose_patch on an unknown
//                                        entity) is a SUCCESS envelope
//                                        whose result carries
//                                        isError:true -- MCP's documented
//                                        split between the two failure
//                                        classes.
//
//    `read_image`'s PNG is additionally surfaced as a proper MCP `image`
//    content block ({type:"image", data:<base64>, mimeType:"image/png"})
//    alongside a `text` block carrying the metadata fields (byteLength/
//    width/height) -- so an MCP vision-capable client sees the rendered
//    frame inline, not just a base64 string it has to know to decode.
//
//    Protocol version: `initialize` echoes the client's requested
//    protocolVersion when it is one of {2025-06-18, 2025-03-26,
//    2024-11-05}; any other value is answered with 2025-06-18.  JSON-RPC
//    batching (ADDED by 2025-03-26, REMOVED by 2025-06-18) is rejected
//    under every version: a top-level array would bypass the HTTP
//    transport's mutating-call rate limit (IsMutatingMcpToolCall reads
//    object bodies only), and no target harness batches.
//
//    Session class: the constructor's McpSessionClass (REQUIRED since doc
//    92 S7; InProcess is today's behaviour) selects the `instructions` text returned by
//    `initialize` (<= kMaxInstructionsBytes).  Nothing on the wire can
//    change it.  Every tool in tools/list carries MCP `annotations`
//    (readOnlyHint == AgentRpcVerbIsReadSafe except session-state
//    mutators such as set_render_anchor / file_build_plan, destructiveHint on the
//    removal / revert verbs, idempotentHint on read verbs, openWorldHint
//    false).  RISE_MCP_TRACE=1 logs each initialize's
//    protocolVersion/clientInfo/capabilities to stderr (never headers).
//    Doc 92 S7: every class except InProcess ARMS the session's
//    output-path containment (AgentSession::ArmOutputPathContainment,
//    rooted at the loaded scene's directory) in this constructor, before
//    the dispatcher ever sees the session -- see ProjectRootJail.h.
//
//    Ownership: constructed FROM a unique_ptr<AgentSession> (mirroring
//    AgentRpcDispatcher's own ownership style) and OWNS an internal
//    AgentRpcDispatcher built over that session -- so this adapter is a
//    drop-in alternative entry point next to AgentRpcDispatcher, not a
//    wrapper needing one constructed externally.
//
//    Secure-MCP slice 2 (headless autonomy policy): the OPTIONAL
//    `autonomy` constructor argument flows straight through to the
//    wrapped AgentRpcDispatcher -- this adapter performs NO independent
//    policy check.  A `tools/call` on one of the 6 mutating verbs
//    (propose_patch/propose_patches/insert_chunk/insert_chunks/
//    remove_chunk/remove_chunks) under AgentAutonomy::Read surfaces the
//    wrapped dispatcher's kAutonomyRefused JSON-RPC error through the
//    SAME "tool-execution error" path every other wrapped-verb error
//    already takes: a SUCCESS envelope whose CallToolResult carries
//    isError:true and a text block with the refusal's structured error
//    JSON -- NOT a top-level JSON-RPC protocol error.  This matches MCP's
//    documented split (see the class doc above): the tool NAME and
//    argument SHAPE were valid, so this is not a protocol failure, but
//    invoking it was refused, so it is not a clean result either.
//    `tools/list` additionally ANNOTATES (never hides) the 6 mutating
//    tools' descriptions under Read with a leading
//    "[REFUSED under --agent-autonomy=read: ...]" note -- the tool stays
//    fully visible (with its real inputSchema) so a client can still
//    explain to its user what the tool WOULD do and why it is currently
//    unavailable, rather than silently disappearing from the list.
//
//    Single-threaded, matching AgentRpcDispatcher / AgentSession: one
//    call to HandleLine at a time, no concurrent use.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_AGENTMCPADAPTER_
#define RISE_AGENT_AGENTMCPADAPTER_

#include "AgentRpc.h"   // AgentAutonomy (small header; the enum + dispatcher decl only)
#include "ChatTrajectory.h"   // McpTrajectoryRecorder (doc 92 S14)
#include "Json.h"             // doc 94 Q2: ScenelessAppState

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace RISE
{
	namespace Agent
	{
		class AgentSession;

		//! Which kind of host an adapter serves.  One predicate for the
		//! `instructions` text now and (later slices) tool visibility and
		//! limits.  InProcess = tests and in-app (today's behaviour).
		enum class McpSessionClass
		{
			InProcess,
			Headless,    //!< `--agent-stdio --mcp`, `--agent-http`
			GuiReview,   //!< GUI-hosted endpoint, External/Propose
			GuiFull      //!< GUI-hosted endpoint, trusted commit posture
		};

		//! Upper bound (bytes) on the `instructions` string, test-gated.
		const std::size_t kMcpMaxInstructionsBytes = 1200;

		//! An MCP-over-stdio envelope adapter wrapping an AgentRpcDispatcher.
		//! See the file header above for the full method mapping.
		class AgentMcpAdapter
		{
		public:
			//! Take ownership of `session` (may be null -- exactly like
			//! AgentRpcDispatcher, a malformed launch still speaks valid
			//! MCP/JSON-RPC; every session-backed tool call reports a
			//! tool-execution error until a head exists).  Doc 92 S7: BOTH
			//! `autonomy` and `sessionClass` are REQUIRED -- there is no
			//! default, so a new host has to say what it is.  A default of
			//! InProcess would silently skip output-path containment for a
			//! host that forgot to name its class; with no default, it fails
			//! to compile instead (fail closed).
			AgentMcpAdapter( std::unique_ptr<AgentSession> session,
			                 AgentAutonomy autonomy,
			                 McpSessionClass sessionClass );
			~AgentMcpAdapter();

			//! Handle ONE line of MCP JSON-RPC input.  Returns the response
			//! line to write to stdout (no trailing newline), OR an EMPTY
			//! string when the input was a JSON-RPC NOTIFICATION (no `id`
			//! field at all -- e.g. `notifications/initialized`) per the
			//! MCP/JSON-RPC 2.0 notification contract: notifications get NO
			//! response.  The caller (the `--mcp` stdio loop) must skip
			//! writing a line when this returns empty.
			//!
			//! NEVER throws: malformed JSON -> -32700; a non-object / batch-array
			//! envelope -> a clean rejection (batching is never accepted); an unknown method -> -32601; a bad
			//! `tools/call` shape -> -32602; an internal failure / escaped
			//! exception -> -32603.
			std::string HandleLine( const std::string& mcpRequestLine );

			//! The `instructions` text `initialize` returns for `cls`
			//! (<= kMcpMaxInstructionsBytes).  Exposed for tests.
			static std::string InstructionsFor( McpSessionClass cls );

			//! Doc 92 S8: the `instructions` the `rise mcp` proxy answers while
			//! no RISE window is reachable -- posture-neutral, because the
			//! window it later attaches to decides (Review in S8).
			static std::string WaitingProxyInstructions();

			//! Doc 92 S6: true iff `v` is an MCP protocol version this server
			//! speaks (the HTTP transport 400s an unsupported MCP-Protocol-Version).
			static bool SupportsProtocolVersion( const std::string& v );

			//! Doc 92 S6: borrowed wrapped session (may be null) and the fixed class,
			//! for the HTTP transport's per-client label and rate-limit sizing.
			AgentSession* Session() { return mDispatcher->Session(); }
			McpSessionClass SessionClass() const { return mSessionClass; }

			//! Doc 92 S6: cap (ms) on blocking waits (render_wait, sim_wait).  The
			//! constructor picks it from the class; the HTTP transport lowers it.
			void SetWaitCapMs( unsigned int ms ) { mDispatcher->SetWaitCapMs( ms ); }
			unsigned int WaitCapMs() const { return mDispatcher->WaitCapMs(); }

			//! Doc 92 S8: with no wrapped session, every `tools/call` answers
			//! this text as an isError result instead of dispatching (the GUI
			//! endpoint with no scene open; `rise mcp --scene` when the scene
			//! failed to load).  Empty (the default) keeps the dispatcher's own
			//! "no session loaded" errors and the stateless verbs.
			void SetReadOnlyFlagWording( bool on ) { mDispatcher->SetReadOnlyFlagWording( on ); }
			void SetNoSessionMessage( const std::string& text ) { mNoSessionMessage = text; }

			//! Doc 94 Q2: a Full-control window with NO scene open still takes open_scene and new_scene
			//! (and read_skill, which needs no scene).  The host answers them; every other tool keeps
			//! answering the no-scene message.  `kind` is 0 for open_scene, 1 for new_scene.
			struct ScenelessSceneAnswer
			{
				bool        ok = false;
				bool        retriable = false;
				std::string status;
				std::string message;
				std::string path;
			};
			//! `path` relative to the root or absolute, `rootArg` the optional `root` argument (doc 94 root approval).
			typedef std::function<ScenelessSceneAnswer( int kind, const std::string& path, const std::string& rootArg,
			                                            const std::string& label )> ScenelessWindowHost;
			void SetScenelessWindowHost( ScenelessWindowHost host ) { mScenelessWindow = std::move( host ); }
			//! Doc 94 Q2 + Q1: what app_state answers in such a window (the host knows the root and why there is
			//! no scene); read_log needs no scene and goes through the dispatcher.
			typedef std::function<JsonValue()> ScenelessAppState;
			void SetScenelessAppState( ScenelessAppState fn ) { mScenelessAppState = std::move( fn ); }
			//! The transport's label for this client session (`harness:<name>#k`), kept for a sessionless adapter.
			void SetHostLabel( const std::string& label ) { mHostLabel = label; }

			//! Doc 92 S14: share a server-side trajectory recorder with this
			//! adapter.  HandleLine then reports every exchange to it (initialize
			//! and tools/call produce records).  Null (the default) records
			//! nothing and costs nothing.  The caller owns lifetime/Finish.
			void SetTrajectory( std::shared_ptr<McpTrajectoryRecorder> rec ) { mTrajectory = std::move( rec ); }

		private:

			//! The un-recorded envelope translation HandleLine wraps.
			std::string HandleLineImpl( const std::string& mcpRequestLine );

			AgentMcpAdapter( const AgentMcpAdapter& );             // deleted
			AgentMcpAdapter& operator=( const AgentMcpAdapter& );  // deleted

			std::unique_ptr<AgentRpcDispatcher> mDispatcher;
			// Secure-MCP slice 2 hardening: const -- same rationale as
			// AgentRpcDispatcher::mAutonomy (see AgentRpc.h): copy-assign
			// is already deleted below, so this adds no new restriction,
			// only forecloses a future setter reintroducing mutability.
			const AgentAutonomy                 mAutonomy;
			const McpSessionClass               mSessionClass;
			std::string                         mNoSessionMessage;   //!< doc 92 S8; see SetNoSessionMessage
			ScenelessWindowHost                 mScenelessWindow;    //!< doc 94 Q2; see SetScenelessWindowHost
			ScenelessAppState                   mScenelessAppState;  //!< doc 94 Q2 + Q1; see SetScenelessAppState
			std::string                         mHostLabel;
			std::shared_ptr<McpTrajectoryRecorder> mTrajectory;      //!< doc 92 S14; null = not recording
		};
	}
}

#endif
