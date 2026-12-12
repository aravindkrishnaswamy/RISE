//////////////////////////////////////////////////////////////////////
//
//  AgentRpc.h - JSON-RPC 2.0 dispatch layer over an AgentSession.
//
//    Single dispatch entry point (`HandleLine`: one JSON-RPC request line ->
//    one response line) shared by `rise --agent-stdio`, `AgentMcpAdapter`,
//    the in-app chat drivers, and in-process tests.  Single-threaded (not
//    thread-safe, matching AgentSession) and never throws: escaped exceptions
//    become -32603 responses.
//
//    Wire format (line-delimited JSON-RPC 2.0):
//      request : {"jsonrpc":"2.0","id":<id>,"method":<m>,"params":<obj>}
//      success : {"jsonrpc":"2.0","id":<id>,"result":<obj>}
//      error   : {"jsonrpc":"2.0","id":<id>,"error":{"code":<n>,"message":<s>,"data"?:<obj>}}
//
//    Error codes:
//      Standard  : -32700 parse error, -32600 invalid request,
//                  -32601 method not found, -32602 invalid params,
//                  -32603 internal error.
//      App-range : -32011 kAutonomyRefused (policy refusal with data:{verb,autonomy}),
//                  -32012 kProposalQueueFull (pending proposal cap reached),
//                  -32013 kMutatingRateLimitExceeded (HTTP transport only).
//
//    Method groups (mapped to AgentSession):
//      Read / inspection / validation:
//        read_document      {outline?, chunks?, kinds?, offset?, limit?, byteOffset?, ifHeadVersion?}
//                           -> {document, hasDocument, headVersion:{uuid,revision}}
//                           (doc 92 S4: the document is a list of pieces (a chunk plus the
//                           non-chunk text before it); outline -> {index,keyword,name,bytes} per
//                           piece, chunks/kinds/offset -> the selected pieces' verbatim text in
//                           pages with next:{offset,byteOffset}; external MCP classes answer a
//                           bare read whose result exceeds 32 KB with outline page 1 + truncated)
//        read_schema        {keyword?, keywords?, category?} -> {schema:...};
//                           batch `keywords` preserves order (unmatched slots carry
//                           {keyword, error}), allowing at most 24 chunk keywords
//                           across `keywords` + `keyword`.  Stateless.
//        read_skill         {name?, section?} -> index {skills:[...], note?} or {name, markdown};
//                           `section` = a `##` heading slug (doc 92 S4); external MCP classes
//                           answer a whole-skill read over 36 KB (wire) with its section index.
//                           bare skill names only (no path separators / "..").  Stateless.
//        validate           {text?} -> {diagnostics:[...], validated:"head"|"text", headVersion?};
//                           validates candidate text (stateless) or retained head.
//        scene_inventory    {} -> visible object footprints, frame/world placement,
//                           parent/instancedFrom tree metadata.
//
//      Build protocol & visual targets (read-safe; document untouched):
//        file_build_plan    {elements:[{element,pieces,construction,outline,view?,note?},...]}
//                           -> enters pieces phase, rasterizes 256x256 silhouettes + composite PNG.
//                                External sessions (doc 93 P4): `elements:[]` ends the plan; bounded inputs and
//                                responses; place_element also takes baseHeadVersion and returns status/headVersion.
//        finish_element     {} -> closes active element, advances phase, returns isolate render.
//        reopen_element     {element} -> re-enters an element from any phase (incl. compose).
//        imagine_scene      {description} -> generates/stores whole-scene target PNG (capability-
//                           conditional; provider failure disarms requirement anti-stranding).
//                           Armed external MCP sessions (doc 93 P3): {description, imagePath?};
//                           the target is the harness's own PNG/JPEG under the project root, no
//                           provider is called.
//        set_reference_image {name, path | remove:true} -> registers, replaces or drops one named
//                           reference for compare_to_reference, read through the project-root
//                           jail (armed external MCP sessions only; doc 93 P3).
//
//      Mutations (optimistic concurrency via optional `baseHeadVersion:{uuid,revision}`):
//        propose_patch      / propose_patches: single or sequential-batch param edits (stale base
//                           is batch-fatal on propose_patches).
//        insert_chunk       / insert_chunks: single or sequential best-effort chunk inserts
//                           (rasterizer-allowlist policy refusal aborts batch atomically).
//        remove_chunk       / remove_chunks: single or all-or-nothing atomic batch removal.
//        insert_material_scaffold / insert_geometry_scaffold / replace_geometry_scaffold:
//                           deterministic named template graphs; Commit-only (excluded from
//                           IsProposeSafeVerb in AgentRpc.cpp).
//        Note: GUI chat drivers (macOS/Windows) may attach `"guiDriverRetry":{attempts,note}`
//              to wholly-unapplied retriable mutation refusals after driver retries.
//
//      Clean-room scene passes (Commit-only; single-turn minimal provider completions):
//        light_scene, populate_scene, environment_scene, frame_scene ({notes?}).
//        build_element {element, height, notes?}: the active element of the build plan.
//        External MCP classes (doc 93 P2) have no provider, so there the same five HAND THE
//        COMPLETION OFF: a call answers {needsCompletion, ticket, step, prompt, promptBytes,
//        next?:{promptOffset}}; {ticket, promptOffset?} re-reads the prompt, {ticket, completion}
//        applies the answer (steps: sources -> build, then an optional repair).  build_element
//        also takes {pieces?, construction?} there when no plan is filed.  Refusals are
//        {ok:false, refusal, status, retriable, message} and change nothing.  Every response
//        stays within the document output guard (`<list>Omitted` counts what a list leaves out).
//
//      Rendering & visual observation:
//        render             {samples?, width?, height?, camera?, view?, quality?, mode?,
//                           xray?, light?, isolate?, target?, pinned?, imageMaxEdge?, async?}
//                           -> stats, optional legend/isolate/target/inline PNG, or async job handle.
//        render_status      / render_wait / render_cancel: async render lifecycle (live controller).
//        read_image         {maxEdge?, representation?} -> cached render PNG (beauty or perception
//                           atlas; omit maxEdge for native objectmap reads).
//        read_viewport      {maxEdge?} -> live GUI viewport frame (no re-render; structured
//                           available:false + reason: no_controller, no_frame_yet,
//                           editor_transaction_in_progress, render_in_progress,
//                           editor_interaction_finalize_failed, editor_shutting_down,
//                           editor_interaction_unrecoverable, or output_provenance_unavailable).
//        query_object_at    {x, y, camera?, width?, height?} -> single-pixel objectmap probe.
//        compare_to_reference {reference, camera?, visual?, samples?} -> RMSE, channel deltas,
//                           3x3 spatial grid, and optional [render|reference|diff] composite PNG.
//
//      Proposals & simulation:
//        list_proposals     {} -> staged/resolved proposals on attached controller (values/chunkText
//                           clipped to 16 KiB in listing only; empty when headless).
//        resolve_proposal   {proposalId, approve} -> approve/reject staged proposal (Owner + Commit).
//        sim_list / sim_status / sim_wait / sim_cache / sim_param_get -> read-safe sim queries.
//
//    Autonomy vs. Authority:
//      AgentAutonomy is a wire-level posture (never settable via RPC or scene text).
//      AgentRpc.cpp's IsReadSafeVerb / IsProposeSafeVerb are the single source of truth
//      for verb membership.  Read is deny-by-default; Propose allows read-safe + propose-safe
//      mutations through to AgentSession (pairing with AgentAuthority::External so mutations
//      stage); Commit dispatches unrestricted (pairing with AgentAuthority::Owner).
//      Class default is Commit for in-process back-compat; CLI binaries default to Read.
//
//  Author: Aravind Krishnaswamy
//  Tabs: 4
//
//  License Information: Please see the attached LICENSE.TXT file
//
//////////////////////////////////////////////////////////////////////

#ifndef RISE_AGENT_AGENTRPC_
#define RISE_AGENT_AGENTRPC_

#include <cstddef>
#include <memory>
#include <string>

namespace RISE
{
	namespace Agent
	{
		class AgentSession;
		struct AgentChunkResult;

		//! Test seams for clean-chunk-success classification and insert_chunks
		//! per-element serialization (production callers use AgentRpcDispatcher).
		bool        AgentRpcIsCleanChunkSuccess( const AgentChunkResult& cr );
		std::string AgentRpcBatchChunkResultJsonText( const AgentChunkResult& cr, const std::string& element );

		//! Exported view of AgentRpc.cpp's IsReadSafeVerb (the single source of
		//! truth for "changes neither document nor filesystem").  AgentMcpAdapter
		//! derives each tool's `readOnlyHint` annotation from it; tests use it
		//! as the parity oracle.
		bool        AgentRpcVerbIsReadSafe( const std::string& method );

		//! Exported view of AgentRpc.cpp's IsProposeSafeVerb (the six verbs that
		//! reach AgentSession under Propose autonomy).  AgentMcpAdapter's
		//! GuiReview visibility derives from IsReadSafe + this (doc 92 S3).
		bool        AgentRpcVerbIsProposeSafe( const std::string& method );

		//! Launch-time wire autonomy posture (class default: Commit; CLI default: Read).
		enum class AgentAutonomy
		{
			Read,     //!< Deny-by-default: allows only IsReadSafeVerb -- read_document/read_schema/read_skill/validate/render/render_status/render_wait/render_cancel/sim_list/sim_status/sim_wait/render_job_status/render_job_wait/sim_cache/sim_param_get/read_image/read_viewport/list_proposals/query_object_at/scene_inventory/compare_to_reference/file_build_plan/finish_element/reopen_element/imagine_scene/set_reference_image/set_render_anchor/app_state/read_log; all other methods return kAutonomyRefused (-32011).
			Propose,  //!< Allows IsReadSafeVerb plus IsProposeSafeVerb (see AgentRpc.cpp) through to AgentSession; pairs with AgentAuthority::External so mutations stage. Excludes scaffolds and resolve_proposal.
			Commit    //!< Unrestricted dispatch; C++ constructor default for back-compat.
		};

		//! Single-threaded JSON-RPC 2.0 dispatcher owning an AgentSession.
		class AgentRpcDispatcher
		{
		public:
			//! Takes ownership of `session` (null -> session-backed calls return -32603).
			//! Defaults to Commit for in-process callers; CLI passes autonomy explicitly.
			explicit AgentRpcDispatcher( std::unique_ptr<AgentSession> session,
			                             AgentAutonomy autonomy = AgentAutonomy::Commit );
			~AgentRpcDispatcher();

			//! Dispatches one JSON-RPC request line and returns the response line (no
			//! trailing newline). Never throws; notifications still return a response line.
			std::string HandleLine( const std::string& jsonRpcRequest );

			//! Borrowed access to the wrapped session (may be null).
			AgentSession* Session() { return mSession.get(); }

			//! Current wire autonomy posture (used by wrappers such as AgentMcpAdapter).
			AgentAutonomy Autonomy() const { return mAutonomy; }

			//! Trusted in-process embedder hook (e.g. GUI autonomy selector) to change
			//! wire posture on the owning thread. Never RPC-reachable; does NOT change
			//! the wrapped session's AgentAuthority (Owner vs. External).
			void SetAutonomy( AgentAutonomy autonomy ) { mAutonomy = autonomy; }

			//! Doc 92 S6: upper bound (ms) a blocking wait verb (render_wait,
			//! sim_wait) may be asked to block.  Default kDefaultWaitCapMs (60 s, the
			//! historic bound); the transport lowers it (HTTP 5 s: the loop is
			//! serial, so a long wait starves every other client).  Never
			//! RPC-reachable.
			static const unsigned int kDefaultWaitCapMs = 60000;
			void SetWaitCapMs( unsigned int ms ) { mWaitCapMs = ms; }
			unsigned int WaitCapMs() const { return mWaitCapMs; }

			//! Doc 92 S4: output-size guards for the external (non-InProcess) MCP
			//! classes; 0 (the default, and what the in-app chat gets) means OFF.
			//! `documentBytes`: a bare read_document over this answers the outline
			//! with truncated:true.  `skillBytes`: a whole-skill read_skill over
			//! this answers the section index with truncated:true.  Never
			//! RPC-reachable.
			static const std::size_t kExternalDocumentGuardBytes = 36 * 1024;
			static const std::size_t kExternalSkillGuardBytes    = 36 * 1024;
			void SetOutputGuards( std::size_t documentBytes, std::size_t skillBytes )
			{ mDocumentGuardBytes = documentBytes; mSkillGuardBytes = skillBytes; }
			std::size_t DocumentGuardBytes() const { return mDocumentGuardBytes; }
			std::size_t SkillGuardBytes() const { return mSkillGuardBytes; }

			//! Doc 93 P2: serve the five clean-room verbs by handing the completion to
			//! the caller instead of calling the session's AgentTextCompleter (which an
			//! external session never has).  Off by default: the in-app chat and tests
			//! keep the completer path.  Never RPC-reachable.
			void SetCompletionHandoff( bool on ) { mCompletionHandoff = on; }
			bool CompletionHandoff() const { return mCompletionHandoff; }

			//! Doc 93 P6: this dispatcher fronts an external (non-InProcess) MCP session.
			//! read_skill then serves the external working guide (first in the index);
			//! render and read_viewport add the camera facts.  Off for the in-app chat
			//! and tests, so their results are byte-for-byte what they were.  Never
			//! RPC-reachable.
			void SetExternalSurface( bool on ) { mExternalSurface = on; }
			bool ExternalSurface() const { return mExternalSurface; }

			//! `rise mcp --scene <f> --read-only` reaches Read posture through a
			//! flag that is not --agent-autonomy: when set, the Read refusal tells
			//! the user to relaunch without --read-only.  Wording only.
			void SetReadOnlyFlagWording( bool on ) { mReadOnlyFlagWording = on; }
			bool ReadOnlyFlagWording() const { return mReadOnlyFlagWording; }

		private:
			//! The dispatch itself.  HandleLine adds what happened to the session's live run meanwhile (doc 93
			//! P5): a harness's edit that changed it, or the user's since the last call.
			std::string HandleLineInner_( const std::string& jsonRpcRequest );

			AgentRpcDispatcher( const AgentRpcDispatcher& );             // deleted
			AgentRpcDispatcher& operator=( const AgentRpcDispatcher& );  // deleted

			std::unique_ptr<AgentSession> mSession;
			AgentAutonomy                  mAutonomy;
			bool                           mReadOnlyFlagWording = false;
			bool                           mCompletionHandoff = false;
			unsigned int                   mWaitCapMs = kDefaultWaitCapMs;
			std::size_t                    mDocumentGuardBytes = 0;
			std::size_t                    mSkillGuardBytes    = 0;
			bool                           mExternalSurface    = false;   //!< doc 93 P6
			//! Doc 92 S11 review P2-2: who this dispatcher's session is to the
			//! render-job and bake managers when the session has no label (unique per
			//! dispatcher; a labelled session uses its label).
			std::string                    mRequesterId;
		};
	}
}

#endif
