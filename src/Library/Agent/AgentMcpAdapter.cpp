//////////////////////////////////////////////////////////////////////
//
//  AgentMcpAdapter.cpp - the MCP envelope adapter (see AgentMcpAdapter.h).
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentMcpAdapter.h"

#include "AgentAppState.h"   // doc 94 Q1: AgentLogRing
#include "AgentChatCodecs.h"
#include "AgentRpc.h"
#include "AgentSession.h"
#include "Json.h"

#include "../RISE_API.h"

#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace RISE
{
	namespace Agent
	{
		namespace
		{
			// Standard JSON-RPC 2.0 error codes (the same set AgentRpc.cpp
			// honours -- this adapter's OWN envelope-handling layer, on top
			// of / around the wrapped dispatcher, uses the identical codes
			// for the identical reasons).
			const int kParseError     = -32700;
			const int kInvalidRequest = -32600;
			const int kMethodNotFound = -32601;
			const int kInvalidParams  = -32602;
			const int kInternalError  = -32603;

			// MCP protocol revisions this adapter speaks ({2025-06-18,
			// 2025-03-26, 2024-11-05}).  The client's requested version is
			// echoed when it is one of these; anything else is answered with
			// kLatestProtocolVersion.  Batching is rejected under all of them.
			// 2025-11-25 is deliberately not echoed: it needs a written
			// checklist pass against that revision's server MUSTs first.
			const char* const kLatestProtocolVersion = "2025-06-18";
			bool IsSupportedProtocolVersion( const std::string& v )
			{
				return v == kLatestProtocolVersion || v == "2025-03-26" || v == "2024-11-05";
			}

			//! Build a JSON-RPC success envelope {jsonrpc,id,result}.
			std::string MakeSuccess( const JsonValue& id, const JsonValue& result )
			{
				JsonValue env = JsonValue::MakeObject();
				env.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
				env.set( "id", id );
				env.set( "result", result );
				return JsonSerialize( env );
			}

			//! Build a JSON-RPC error envelope {jsonrpc,id,error:{code,message}}.
			std::string MakeError( const JsonValue& id, int code, const std::string& message )
			{
				JsonValue err = JsonValue::MakeObject();
				err.set( "code", JsonValue::MakeNumber( static_cast<double>( code ) ) );
				err.set( "message", JsonValue::MakeString( message ) );

				JsonValue env = JsonValue::MakeObject();
				env.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
				env.set( "id", id );
				env.set( "error", err );
				return JsonSerialize( env );
			}

			//! A JSON Schema `{type:"string"}` leaf, optionally with a
			//! `description`.  Small helpers below build the per-tool
			//! inputSchema objects hand-authored to match AgentRpc.cpp's
			//! ACTUAL param parsing (types, ranges, required-ness) -- not a
			//! re-derivation via SchemaGen, which describes the SCENE-FILE
			//! chunk grammar, a different schema entirely from the RPC
			//! verbs' parameter shapes.
			JsonValue StringProp( const std::string& description )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "type", JsonValue::MakeString( "string" ) );
				if( !description.empty() ) o.set( "description", JsonValue::MakeString( description ) );
				return o;
			}

			JsonValue NumberProp( const std::string& description )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "type", JsonValue::MakeString( "number" ) );
				if( !description.empty() ) o.set( "description", JsonValue::MakeString( description ) );
				return o;
			}

			JsonValue BoolProp( const std::string& description )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "type", JsonValue::MakeString( "boolean" ) );
				if( !description.empty() ) o.set( "description", JsonValue::MakeString( description ) );
				return o;
			}

			//! A JSON Schema `{type:"array", items:{type:"string"}}` leaf,
			//! optionally with a `description` -- for params AgentRpc.cpp
			//! parses as an array-of-strings (element-type-checked, non-array
			//! or non-string elements rejected with -32602).
			JsonValue StringArrayProp( const std::string& description )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "type", JsonValue::MakeString( "array" ) );
				o.set( "items", StringProp( "" ) );
				if( !description.empty() ) o.set( "description", JsonValue::MakeString( description ) );
				return o;
			}

			JsonValue ObjectProp( const std::string& description, const JsonValue& properties,
			                      const std::vector<std::string>& required )
			{
				JsonValue o = JsonValue::MakeObject();
				o.set( "type", JsonValue::MakeString( "object" ) );
				if( !description.empty() ) o.set( "description", JsonValue::MakeString( description ) );
				o.set( "properties", properties );
				if( !required.empty() ) {
					JsonValue req = JsonValue::MakeArray();
					for( const std::string& r : required ) req.push_back( JsonValue::MakeString( r ) );
					o.set( "required", req );
				}
				return o;
			}

			//! The `baseHeadVersion` object shared by all 6 mutating tools
			//! (propose_patch/propose_patches/insert_chunk/insert_chunks/
			//! remove_chunk/remove_chunks) -- optional optimistic-concurrency precondition,
			//! {uuid,revision} both numeric.  The BATCH forms take it too:
			//! the precondition is on the HEAD the batch starts from, not on
			//! any one element.
			JsonValue BaseHeadVersionSchema()
			{
				JsonValue props = JsonValue::MakeObject();
				props.set( "uuid",     NumberProp( "The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion." ) );
				props.set( "revision", NumberProp( "The head's revision, as read from a prior call's headVersion." ) );
				return ObjectProp(
					"OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, "
					"the edit is REJECTED with status=\"conflict\" (head left untouched) if the "
					"current head does not match -- re-read read_document and retry with the new "
					"headVersion. Omit for an unconditional edit (back-compat).",
					props, std::vector<std::string>() );
			}

			//! GUI render modes P1+P2a (docs/gui/RENDER_MODES.md §8): build
			//! the `mode` = "normals"|"depth"|"facets"|"wireframe"|
			//! "deep_reflect"|"direct" portion of the render tool's `mode`
			//! description FROM Implementation::GetViewportRenderModes --
			//! filtered to `casterFactory` OR BeautyVariant entries, each
			//! rendered as `"name" (question)` -- so the wording can never
			//! drift from the registry the C-ABI, both GUI dropdowns, and
			//! AgentRpc.cpp's mode parser all share (single source of truth,
			//! docs/gui/RENDER_MODES.md §4).
			std::string DescribeViewModes()
			{
				unsigned int modeCount = 0;
				const Implementation::ViewportRenderModeInfo* modes =
					Implementation::GetViewportRenderModes( modeCount );
				std::string out;
				bool first = true;
				for( unsigned int i = 0; i < modeCount; ++i ) {
					const bool agentVisible = modes[i].casterFactory
						|| Implementation::IsBeautyVariantMode( modes[i].mode );
					if( !agentVisible ) continue;
					if( !first ) out += ", ";
					first = false;
					out += "\"";
					out += modes[i].name;
					out += "\" (";
					out += modes[i].question;
					out += ")";
				}
				return out;
			}

			//! The `camera` override object shared by `render` -- an
			//! EPHEMERAL one-render-only pose override, captured and
			//! restored around the render so the active camera's properties
			//! are byte-for-byte identical before and after every call.
			JsonValue CameraOverrideSchema()
			{
				JsonValue props = JsonValue::MakeObject();
				props.set( "location", StringProp( "Camera position \"x y z\" -- EXACTLY 3 whitespace-separated finite numbers (e.g. \"0 5 10\"). Required together with lookat." ) );
				props.set( "lookat",   StringProp( "Look-at target \"x y z\" -- EXACTLY 3 whitespace-separated finite numbers. Required together with location." ) );
				props.set( "up",       StringProp( "OPTIONAL up vector \"x y z\" -- EXACTLY 3 whitespace-separated finite numbers." ) );
				props.set( "fov",      NumberProp( "OPTIONAL field of view in DEGREES, strictly inside the open interval (0, 180)." ) );
				std::vector<std::string> required;
				required.push_back( "location" );
				required.push_back( "lookat" );
				return ObjectProp(
					"OPTIONAL ephemeral override of the ACTIVE camera's pose for THIS render only. "
					"The camera's properties are captured before the override and restored after, "
					"so they are byte-for-byte identical before and after the call whether or not "
					"an override was requested. location/lookat must be supplied together; each "
					"vector field must parse as EXACTLY 3 finite numbers (wrong token count or "
					"non-numeric components are rejected, not silently ignored).",
					props, required );
			}

			//! Build one MCP Tool descriptor {name,description,inputSchema}.
			JsonValue MakeTool( const std::string& name, const std::string& description,
			                    const JsonValue& inputSchema )
			{
				JsonValue tool = JsonValue::MakeObject();
				tool.set( "name", JsonValue::MakeString( name ) );
				tool.set( "description", JsonValue::MakeString( description ) );
				tool.set( "inputSchema", inputSchema );
				// MCP tool annotations (hints for the client's permission UX).
				// readOnlyHint is the dispatcher's own read-safe predicate (one
				// source of truth); destructiveHint marks verbs that remove
				// content or rewrite history, and the doc 92 S10 lifecycle verbs
				// (save_scene overwrites the scene file; new_scene can discard the
				// open scene's unsaved edits).
				// Read-safe by the dispatcher's predicate, EXCEPT verbs that
				// change per-session state (build plan / element phase, the
				// imagined target, the render anchor, job cancellation): a
				// client must not auto-approve those as pure reads.
				const bool changesSessionState =
					( name == "set_render_anchor" || name == "file_build_plan" ||
					  name == "finish_element"    || name == "reopen_element" ||
					  name == "imagine_scene"     || name == "render_cancel" ||
					  name == "set_reference_image" );
				const bool readSafe = ( AgentRpcVerbIsReadSafe( name ) && !changesSessionState );
				// destructiveHint: removes OR overwrites content/files -- the
				// rewrite verbs that edit existing chunks in place count too.
				static const char* const kDestructive[] = {
					"remove_chunk", "remove_chunks", "revert_to_revision", "save_scene",
					"propose_patch", "propose_patches", "place_element", "replace_geometry_scaffold",
					"collapse_to_instances", "vary_material", "fix_blend_scale", "add_wear",
					"add_wetness", "make_fabric", "frame_scene", "sim_param_set", "sim_bake",
					"resolve_proposal", "new_scene",
					"close_scene",   // doc 94 Q2 review P3: it ends what the window shows
					"graph",         // doc 94 Q7: delete and rewire edit what the canvas shows
					"undo", "redo"   // doc 94 Q3: they rewrite the shared history (a step's content goes or comes back)
				};
				bool destructive = false;
				for( const char* d : kDestructive ) if( name == d ) destructive = true;
				JsonValue ann = JsonValue::MakeObject();
				ann.set( "readOnlyHint", JsonValue::MakeBool( readSafe ) );
				ann.set( "destructiveHint", JsonValue::MakeBool( destructive ) );
				// Doc 92 S1/S10: idempotent only for reads -- NOT save_scene (a
				// repeated copyTo is refused: the file exists) nor new_scene.
				ann.set( "idempotentHint", JsonValue::MakeBool( readSafe ) );
				ann.set( "openWorldHint", JsonValue::MakeBool( false ) );
				tool.set( "annotations", ann );
				return tool;
			}

			//! Secure-MCP slice 2: the refusal note prepended to the
			//! mutating tools' (propose_patch/propose_patches/insert_chunk/
			//! insert_chunks/insert_material_scaffold/insert_geometry_scaffold/
			//! remove_chunk)
			//! descriptions under AgentAutonomy::Read (arc-75 S2.1 added
			//! insert_material_scaffold to this note's set, and arc-75 S3b
			//! added its geometry sibling insert_geometry_scaffold, but
			//! NEITHER is on IsProposeSafeVerb -- see
			//! kScaffoldProposeRefusedNote's doc for why each needs its OWN,
			//! distinct note under Propose instead of kAutonomyProposeNote).
			//! DECIDED: annotate, don't hide --
			//! the tool stays fully visible (real inputSchema, callable
			//! shape) so a client can still explain to its user what the
			//! tool would do and why it is currently refused, rather than
			//! the tool silently disappearing from tools/list.
			const std::string kAutonomyReadNote =
				"[REFUSED under --agent-autonomy=read: this session is read-only; "
				"calling this tool returns a policy-refusal error (relaunch with "
				"--agent-autonomy=commit to enable it)] ";

			//! Secure-MCP slice 5b fix round (P2-1): the sibling annotation for
			//! the same 6 mutating tools (propose_patch/propose_patches/
			//! insert_chunk/insert_chunks/remove_chunk/remove_chunks) under
			//! AgentAutonomy::Propose specifically.  Under Propose those
			//! tools REACH the session (unlike Read, where kAutonomyReadNote's
			//! tool is refused before dispatch) -- but for an External-
			//! authority session with a live controller attached, the call
			//! STAGES a proposal rather than committing it outright.  Without
			//! this note, an external MCP agent calling propose_patch under
			//! Propose sees a description byte-identical to Commit's and has
			//! no textual signal that its edit needs a human's approval before
			//! it takes effect -- the exact "teaching-text gap" this note
			//! closes.  Distinct wording from BOTH kAutonomyReadNote (that one
			//! says "refused"; this one says "staged, not committed") and
			//! kResolveProposalOwnerOnlyNote (that one is about who may
			//! resolve; this one is about what THIS call itself does).
			const std::string kAutonomyProposeNote =
				"[NOTE under --agent-autonomy=propose: this call STAGES a proposal for the "
				"document owner to approve/reject rather than committing directly -- the "
				"response's status will be \"staged\" (pending), not \"applied\"; poll "
				"list_proposals for the staged entry's status (pending -> applied/rejected/"
				"conflict), and expect the owner to approve it in their own GUI/session "
				"via resolve_proposal, which THIS session may never call] ";

			//! Secure-MCP slice 5b: the sibling annotation for resolve_proposal
			//! specifically, prepended under EITHER Read or Propose (it is
			//! refused under both -- see AgentRpc.h's file header for why it is
			//! deliberately excluded from Propose's extended allowlist).
			//! Distinct wording from kAutonomyReadNote: "relaunch with commit"
			//! is not this tool's real escape hatch for an external/proposing
			//! session (only the document owner can ever resolve a proposal,
			//! regardless of this transport's own posture).
			const std::string kResolveProposalOwnerOnlyNote =
				"[OWNER-ONLY: refused for any non-owner session, at every autonomy posture except "
				"Commit (the posture the document owner's own session runs at) -- an external/"
				"proposing session can list and poll proposals but never approve or reject one] ";

			//! Arc-75 slice S2.1: insert_material_scaffold's OWN annotation
			//! under AgentAutonomy::Propose SPECIFICALLY.  It is a mutating
			//! tool, but -- unlike the 6 tools kAutonomyProposeNote covers
			//! (R2 fix-round, 2026-08-10: recounted at the 6 actual use sites
			//! -- the count had drifted to "5" since remove_chunks landed)
			//! -- it is DELIBERATELY excluded from AgentRpc.cpp's
			//! IsProposeSafeVerb (the ripple across dozens of "N mutating
			//! verbs" prose restatements plus the two GUI client-side
			//! retry-verb sets SourceHygieneTest.cpp mechanically pins to
			//! IsProposeSafeVerb was judged out of scope for this slice;
			//! see the arc log).  So under Propose it is refused with the
			//! SAME kAutonomyRefused error Read gives it (it never reaches
			//! AgentSession, so it never gets a chance to STAGE a proposal
			//! the way propose_patch/insert_chunk do) -- kAutonomyReadNote
			//! is reused VERBATIM for the Read posture (accurate: "this
			//! session is read-only" IS true there), but that text would be
			//! misleading under Propose (the session is NOT read-only,
			//! only this one tool is unreachable), so Propose gets this
			//! dedicated note instead.  Deliberately contains NEITHER
			//! magic substring AgentAutonomyPolicyTest's per-note counters
			//! key on ("[REFUSED under --agent-autonomy=read" /
			//! "[NOTE under --agent-autonomy=propose") -- this tool is
			//! neither read-refused-with-that-wording nor propose-staged,
			//! so counting it in either bucket would corrupt those RED-
			//! PROVE counts.
			const std::string kScaffoldProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: insert_material_scaffold is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! Arc-75 slice S3b: insert_geometry_scaffold's OWN annotation
			//! under AgentAutonomy::Propose SPECIFICALLY -- the geometry
			//! sibling of kScaffoldProposeRefusedNote above, same
			//! rationale (deliberately excluded from IsProposeSafeVerb;
			//! refused under Propose exactly like Read; deliberately
			//! contains neither magic substring the per-note counters key
			//! on).
			const std::string kGeometryScaffoldProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: insert_geometry_scaffold is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! R2 (2026-08-10): replace_geometry_scaffold's OWN annotation
			//! under AgentAutonomy::Propose SPECIFICALLY -- the third sibling
			//! of the two notes above, same rationale (deliberately excluded
			//! from IsProposeSafeVerb; refused under Propose exactly like
			//! Read; deliberately contains neither magic substring the
			//! per-note counters key on).
			const std::string kReplaceGeometryScaffoldProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: replace_geometry_scaffold is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! S2 (2026-08-11): the two CLEAN-ROOM verbs' own annotations under
			//! AgentAutonomy::Propose SPECIFICALLY -- the fourth and fifth
			//! siblings of the three scaffold notes above, same rationale
			//! (both mutate; both deliberately excluded from
			//! AgentRpc.cpp's IsProposeSafeVerb rather than pay the "N mutating
			//! verbs" prose ripple SourceHygieneTest's verb-parity scan pins;
			//! refused under Propose exactly like Read; deliberately contains
			//! neither magic substring the per-note counters key on).
			//! 88 step 2 (2026-08-19): collapse_to_instances' own annotation
			//! under AgentAutonomy::Propose SPECIFICALLY -- the same rationale
			//! as kReplaceGeometryScaffoldProposeRefusedNote above (it mutates;
			//! deliberately excluded from AgentRpc.cpp's IsProposeSafeVerb
			//! rather than pay the "N mutating verbs" prose ripple
			//! SourceHygieneTest's verb-parity scan pins; refused under Propose
			//! exactly like Read; deliberately contains neither magic substring
			//! the per-note counters key on).
			const std::string kCollapseToInstancesProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: collapse_to_instances is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! 88 S5 (2026-08-20): vary_material's own annotation under
			//! AgentAutonomy::Propose SPECIFICALLY -- same rationale as
			//! kCollapseToInstancesProposeRefusedNote above (it mutates through one
			//! composite whole-document swap; deliberately excluded from
			//! AgentRpc.cpp's IsProposeSafeVerb rather than pay the "N mutating
			//! verbs" prose ripple SourceHygieneTest's verb-parity scan pins;
			//! refused under Propose exactly like Read; deliberately contains
			//! neither magic substring the per-note counters key on).
			const std::string kVaryMaterialProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: vary_material is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! Doc 90 slice R2 (2026-08-23): revert_to_revision's own annotation
			//! under AgentAutonomy::Propose SPECIFICALLY -- same rationale as
			//! kCollapseToInstancesProposeRefusedNote / kVaryMaterialProposeRefusedNote
			//! above (it mutates through one composite whole-document swap;
			//! deliberately excluded from AgentRpc.cpp's IsProposeSafeVerb
			//! rather than pay the "N mutating verbs" prose ripple
			//! SourceHygieneTest's verb-parity scan pins; refused under Propose
			//! exactly like Read; deliberately contains neither magic substring
			//! the per-note counters key on).
			const std::string kRevertToRevisionProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: revert_to_revision is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! Cat plan item 1 (2026-08-25): fix_blend_scale's own annotation
			//! under AgentAutonomy::Propose SPECIFICALLY -- same rationale as
			//! kVaryMaterialProposeRefusedNote above (it mutates through one
			//! composite whole-document swap, potentially across multiple
			//! sdf_geometry chunks; deliberately excluded from AgentRpc.cpp's
			//! IsProposeSafeVerb rather than pay the "N mutating verbs" prose
			//! ripple SourceHygieneTest's verb-parity scan pins; refused
			//! under Propose exactly like Read; deliberately contains
			//! neither magic substring the per-note counters key on).
			const std::string kFixBlendScaleProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: fix_blend_scale is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! GEOMETRY_SHADING_SIGNALS sec 11 (2026-08-30): add_wear's own
			//! annotation under AgentAutonomy::Propose SPECIFICALLY -- same
			//! rationale as kVaryMaterialProposeRefusedNote above (it mutates
			//! through one composite whole-document swap, splicing one or two
			//! painters and repointing the material's slots; deliberately
			//! excluded from AgentRpc.cpp's IsProposeSafeVerb rather than pay
			//! the "N mutating verbs" prose ripple SourceHygieneTest's
			//! verb-parity scan pins; refused under Propose exactly like Read;
			//! deliberately contains neither magic substring the per-note
			//! counters key on).
			const std::string kAddWearProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: add_wear is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! WETNESS_COAT_DESIGN sec 6/13 (2026-08-31, item 8 2026-09-01):
			//! add_wetness's own annotation under AgentAutonomy::Propose
			//! SPECIFICALLY -- the SAME rationale as kAddWearProposeRefusedNote
			//! above (it mutates through one composite whole-document swap: a
			//! Lambertian base is WRAPPED in a new `coated_material` chunk and
			//! every bound object rebound to it, a GGX/PBR base gets one or
			//! more field chunks spliced plus its slots repointed; deliberately
			//! excluded from AgentRpc.cpp's IsProposeSafeVerb rather than pay
			//! the "N mutating verbs" prose ripple SourceHygieneTest's
			//! verb-parity scan pins; refused under Propose exactly like Read;
			//! deliberately contains neither magic substring the per-note
			//! counters key on).
			const std::string kAddWetnessProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: add_wetness is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! CLOTH_FABRIC_DESIGN 9.7 (2026-09-02): make_fabric's own
			//! annotation under AgentAutonomy::Propose SPECIFICALLY -- the
			//! SAME rationale as kAddWetnessProposeRefusedNote above (it
			//! mutates through one composite whole-document swap: up to four
			//! minted chunks -- a dielectric-F0 painter, a substrate of the
			//! preset's class, a weave painter and the `fabric_material`
			//! itself -- plus every bound object's `material` reference moved
			//! onto the wrapper; deliberately excluded from AgentRpc.cpp's
			//! IsProposeSafeVerb rather than pay the counted-verb prose ripple
			//! SourceHygieneTest's verb-parity scan pins; refused under
			//! Propose exactly like Read; deliberately contains neither magic
			//! substring the per-note counters key on).
			const std::string kMakeFabricProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: make_fabric is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! CLOTH_FABRIC_DESIGN Phase 3 (2026-09-03): add_fuzz's own
			//! annotation under AgentAutonomy::Propose SPECIFICALLY -- the
			//! SAME rationale as kMakeFabricProposeRefusedNote above (it
			//! mutates through one composite whole-document swap: a
			//! hair_geometry/hair_material/standard_object triad per bound
			//! object; deliberately excluded from AgentRpc.cpp's
			//! IsProposeSafeVerb rather than pay the counted-verb prose
			//! ripple SourceHygieneTest's verb-parity scan pins; refused
			//! under Propose exactly like Read; deliberately contains
			//! neither magic substring the per-note counters key on).
			const std::string kAddFuzzProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: add_fuzz is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			const std::string kBuildElementProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: build_element is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";
			const std::string kPlaceElementProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: place_element is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! Arc 81 (2026-08-12): the clean-room LIGHTING verb's own
			//! annotation under AgentAutonomy::Propose SPECIFICALLY -- the
			//! sixth sibling of the notes above, same rationale (it mutates;
			//! deliberately excluded from AgentRpc.cpp's IsProposeSafeVerb
			//! rather than pay the "N mutating verbs" prose ripple
			//! SourceHygieneTest's verb-parity scan pins; refused under
			//! Propose exactly like Read; deliberately contains neither magic
			//! substring the per-note counters key on).
			const std::string kLightSceneProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: light_scene is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! Arc 82 (2026-08-12): the SEVENTH sibling, same rationale and
			//! same shape -- populate_scene mutates (it inserts the
			//! standard_object chunks its pass returned) and is deliberately
			//! excluded from AgentRpc.cpp's IsProposeSafeVerb.
			const std::string kPopulateSceneProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: populate_scene is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! Arc 83 slices 5 and 6 (2026-08-13): the EIGHTH and NINTH
			//! siblings, same rationale and same shape.  environment_scene
			//! mutates (it inserts painter / function / medium chunks and
			//! appends the rasterizer chunk that carries its dome binding);
			//! frame_scene mutates (it patches or replaces the camera chunk).
			//! Both are deliberately excluded from AgentRpc.cpp's
			//! IsProposeSafeVerb.
			const std::string kEnvironmentSceneProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: environment_scene is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";
			const std::string kFrameSceneProposeRefusedNote =
				"[UNAVAILABLE at --agent-autonomy=propose: frame_scene is not on the "
				"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
				"--agent-autonomy=commit to use it)] ";

			//! Doc 92 S3: the COMPACT external-class text.  The long prose lives in
			//! skills/tools/<verb>.md (read_skill{name:"tool:<verb>"}); tools/list
			//! for Headless / GuiReview / GuiFull serves these instead.  InProcess
			//! (tests, in-app) keeps the long descriptions byte-for-byte.
			//! Description cap 400 chars INCLUDING the "More:" pointer; property cap
			//! 120 (render's `mode` is the one named exception -- DescribeViewModes
			//! generates it and AgentViewModeRenderTest pins every mode name).
			struct CompactToolDoc { const char* tool; const char* text; };
			const CompactToolDoc kCompactToolDocs[] = {
				{ "read_document", "Read the current scene as canonical .RISEscene text plus headVersion {uuid,revision}. Works with no scene loaded (hasDocument:false). Pass headVersion back as baseHeadVersion on edits to guard against a stale head. Over 36 KB: outline page 1 (truncated:true); page text via offset+next (text includes leading comments), or kinds/chunks." },
				{ "read_schema", "Read chunk JSON Schemas. 'keywords' (array, max 24) fetches several in one call, positionally aligned; 'keyword' fetches one; 'category' lists kinds cheaply; no arguments returns the whole grammar (large). Stateless; the schema is exactly what the parser accepts." },
				{ "read_skill", "List or fetch scene-authoring skills (markdown). Omit 'name' for the index; pass a name for that skill ('section' = one ## heading slug; a skill over 36 KB returns its section index). Skills are not preloaded: read the relevant one before building. 'tool:<verb>' fetches that tool's full guide." },
				{ "validate", "Validate a scene with no side effects; returns diagnostics {severity,code,message,offset,length}. No arguments checks the CURRENT scene (the normal post-edit check; do not re-send it). 'text' checks a candidate statelessly. Empty diagnostics is not a load guarantee (the header is not checked). A staged edit is not yet in the head." },
				{ "propose_patch", "Set one parameter on one named entity. status: applied, rejected, diagnosed (document changed but re-derive complained: treat as failure), conflict (stale baseHeadVersion: re-read) or staged (queued for approval). Unnamed singletons (camera, film): empty target, pass `kind`. Repeatable params need `occurrence`." },
				{ "propose_patches", "Apply many parameter edits in one call, in order, best-effort: a rejected element does not stop the rest. Each results[i] has propose_patch's shape. baseHeadVersion is checked against the first element only; a stale one conflicts the whole batch. A diagnosed element IS in the document: do not resubmit it." },
				{ "insert_chunk", "Add one complete `keyword { ... }` chunk (dry-run guarded; failure changes nothing). Result gating as propose_patch, plus name/kind; `issues` explains rejections. Forward references are fine if the target comes next. Rasterizers are allowlisted: pathtracing_{pel,spectral}, vcm_{pel,spectral}, hyperspectral_radiometric; bdpt/mlt/auto are refused." },
				{ "insert_chunks", "Add several chunks in one call, in array order: a referenced chunk must come BEFORE its referrer. Best-effort: a rejected element does not stop the rest. Returns {applied,total,results[]} in insert_chunk's shape; check every element's status. Same rasterizer allowlist as insert_chunk." },
				{ "insert_material_scaffold", "Expand a material template (weathered_wood, rough_stone, brushed_metal, aged_bronze, glazed_ceramic) into 2-4 wired painters plus one material, named tmpl_<name>_<role>. family, name, tone, wear and scale are ALL required. The same name reproduces identical chunks. A bad param or a name collision refuses the whole call." },
				{ "set_render_anchor", "Pin your most recent full-frame production render as the anchor that later renders are shown beside (anchor above, new render below, labelled by head revision). No arguments; changes nothing in the document. There is no score: judging better or worse is yours. ok:false means no full-frame production render has completed yet." },
				{ "save_scene", "Write the scene to disk. No arguments: save the open scene in place (the first harness save of a session backs it up to <scene>.harness-bak[.N]). copyTo: a NEW .RISEscene path relative to the project root; never overwrites; the open scene keeps its path and dirty state. status: saved, unchanged or conflict (stale baseHeadVersion); ok:false = refused." },
				{ "new_scene", "Create a NEW .RISEscene from the empty starter at `path` (relative to the project root; must not exist) and switch to it; a RISE window opens it. Refused while the scene has unsaved changes. Re-read before editing; ok:false is a refusal." },
				// Doc 94 Q2: the window's scene (GuiFull).
				{ "open_scene", "Open an existing .RISEscene (`path`, relative to the project root) in the RISE window. Refused while it has unsaved changes (save_scene first, or ask the user); retriable while busy. Waits for the load; answers its headVersion." },
				{ "close_scene", "Clear the RISE window's scene (open_scene/new_scene still work after). Refused while it has unsaved changes (save_scene first, or ask the user); retriable while busy." },
				// Doc 93 P2: the five clean-room verbs, completion handed off (skills/tools/<verb>.md).
				{ "build_element", "Build ONE element at the origin in a fresh context. Describe it and get {ticket,prompt}; answer the prompt in a subagent and call again with {ticket,completion}. RISE checks the chunks and inserts them under one root object. Nothing changes before your answer; rejected chunks offer one optional repair step." },
				// Doc 93 P4: the staged build, offered (skills/tools/<verb>.md).
				{ "file_build_plan", "OPTIONAL: declare the scene's elements and RISE keeps them apart. The first becomes active: chunks you create are recorded against it and parented to its root object, and build_element builds it. Returns the outlines as one image. Nothing is refused because of a plan. Filing again replaces it; elements:[] ends it." },
				{ "finish_element", "Close the plan's active element and open the next. Returns what was recorded against it and one image of it alone, close up (left: its shape, right: its materials under studio light). Nothing in the document changes. ok:false: no plan, or every element is finished." },
				{ "reopen_element", "Make a planned element the active one again, at any time: chunks you create next are recorded against it, and build_element may build it. Nothing in the document changes." },
				{ "place_element", "Move a planned element into the scene: writes position, orientation and scale to its root object, which carries all its objects. ABSOLUTE (the same call twice changes nothing), one undo step. Branch on `status`. Without a plan, propose_patch the rootObject build_element returned." },
				{ "light_scene", "Light the whole scene in two hand-offs: `sources` (list what emits light), then `build` (write the chunks). Each gives {ticket,prompt}: answer it in a subagent and call again with {ticket,completion}. Reports each light's contribution; rejected chunks offer one optional repair step." },
				{ "populate_scene", "Place more copies of geometry the scene already has. Gives {ticket,prompt}: answer it in a subagent and call again with {ticket,completion}. Only standard_object chunks using existing geometry and material (or `source` clones) land. One optional repair step." },
				{ "environment_scene", "Author the surround: the dome behind the objects, and the medium. Gives {ticket,prompt}: answer it in a subagent and call again with {ticket,completion}. Takes painter, function and medium chunks; the last painter is bound as the dome. One optional repair step." },
				{ "frame_scene", "Re-frame the camera from the full object inventory. Gives {ticket,prompt}: answer it in a subagent and call again with {ticket,completion}. Takes exactly one camera chunk; object coverage is measured before and after." },
				{ "revert_to_revision", "Restore the whole document to an earlier head revision as ONE new edit (history is kept; the revert can itself be reverted). Use revision numbers reported by renders and edit results. Refuses the current head, a future revision, or one no longer retained (the refusal names the oldest). Branch on `applied`." },
				{ "insert_geometry_scaffold", "Expand a geometry template into a chunk graph: displaced_slab, sweep_rail, blended_vessel, sdf_column, blended_chain (needs points, taper), volume_bank (needs tone; emits its own object), quadruped/creature (skeleton_geometry; start here for animals). family, name, size required; aspect required except blended_chain and quadruped." },
				{ "replace_geometry_scaffold", "Replace an existing object's form: expands a geometry family (as insert_geometry_scaffold; no volume_bank) and rebinds `target`, a standard_object (not a geometry chunk). Placement and material are preserved. Atomic: one undo step; any refusal changes nothing. Old geometry goes unless still referenced; orphans are reported." },
				{ "collapse_to_instances", "Rewrite hand-placed copies of one geometry (a row or grid of identical objects) as an instancing chunk with the same positions; the render is unchanged. No arguments collapses the largest run; `target` names any one copy. count_u is one LESS than the copy count. Refuses, changing nothing, unless the rewrite is provably exact." },
				{ "vary_material", "Make a material's constant roughness vary across the surface: adds an fbm scalar_painter banded around the current value and rebinds the slot. No arguments takes the most prominent qualifying material; `material` names one; all:true fixes every flagged material (max 24 per call; `remaining` says more). Refuses when no constant microsurface is readable." },
				{ "fix_blend_scale", "Clamp over-wide sdf_geometry smin blend radii (k) that dissolve small parts into their neighbours. No arguments fixes every offending joint; `target` scopes to one sdf_geometry. Refuses (nothing to fix) when no joint offends. A part too small for its neighbour needs enlarging; k alone will not fix it. Branch on `applied`." },
				{ "add_wear", "Wear a material along its own form (edges rubbed, crevices grimed) with curvature masks, not world-axis bands: adds an expression_painter on the colour slot, plus a roughness chunk if constant. No arguments takes the most prominent flat-colour material. contact_radius > 0 also grimes contact seams. Branch on `applied` for a pre-commit refusal." },
				{ "add_wetness", "Make a material wet or damp: darkened reflectance plus a pooling-keyed gloss coat. A Lambertian base is wrapped in a new coated_material and bound objects rebound; the original chunk is untouched. A metal gets the coat only. Pooling assumes +Y up (a Z-up scene needs the gravity lines hand-edited). No arguments takes the most prominent non-metal." },
				{ "make_fabric", "Convert a material into cloth: a fabric_material (sheen over a weave-following substrate) is minted around the colour you already have. `fabric` picks the preset (cotton, linen, wool, denim, silk, satin, velvet); omitted, it is inferred from the object name, else cotton. No arguments takes the most prominent convertible material." },
				{ "add_fuzz", "Grow a hair_geometry fuzz shell over a fabric's silhouette: adds <obj>_fuzz, _fuzz_material and _fuzz_object per bound object; never edits the target. `amount` is light, medium or heavy. No arguments takes the most prominent fabric_material or weave_material; name a plain diffuse material to fuzz it too." },
				{ "remove_chunk", "Remove one chunk by name (+ optional kind). Result gating as propose_patch. Refused while still referenced: issues reason 'still_referenced' names the referrers (edit or remove them first). Ambiguous names are rejected with a hint." },
				{ "remove_chunks", "Remove several chunks atomically in one call (one undo step): if ANY target fails, nothing is removed. Chunks referenced only within the batch go together, in any order; 'still_referenced' names referrers outside it. Bare names only (use remove_chunk with kind for ambiguous ones). Duplicates are deduped." },
				{ "render", "Render the head synchronously: {width,height,meanR/G/B (linear means),integrator,effectiveSamples,renderMode} plus `legend` and `inventory` (per-object frame coverage) blocks. Capped at 256 px / 16 spp; larger values are clamped. No image unless imageMaxEdge is set (about 192). quality:\"draft\" is a fixed-light preview: judge composition only." },
				{ "sim_list", "List the scene's simulations against their caches: {simulations:[{name,solver,state,keyStatus,cacheDir,framesAvailable,framesTotal,job?}]}. state: missing|baking|partial|complete|stale|failed|unchecked (too large to check here; sim_bake does). keyStatus: current|stale|missing|unknown. Read-only; adopts bakes still running from an earlier session." },
				{ "sim_status", "Bake job state: with jobId {found,job}, without {jobs:[...]}. job.state: queued, waiting-gpu, running, stopping, stopped, finished, failed, cancelled; also progress, etaSeconds (null when unknown), resumable (a partial cache continues on the next sim_bake). Read-only." },
				{ "sim_wait", "Block up to timeoutMs for a bake job to end. Returns {completed,found,job}; completed is true iff it ended within the timeout. A long bake needs several calls: check job.progress and etaSeconds between them. Read-only." },
				{ "sim_bake", "Bake a simulation from the SAVED scene file into its cache, in the background: save_scene first (unsaved edits are refused). Upstreams bake first; a partial cache resumes. Its cache must lie inside <root>/caches/. Returns {ok,jobId,jobIds,jobs}; then sim_wait." },
				{ "sim_cancel", "Stop a bake: a queued job is cancelled; a running one stops at a safe point with a checkpoint (resumable:true). Only bakes this session started. Returns {cancelled,found,job}." },
				{ "sim_live_start", "Run an interactive simulation live in the user's viewport and play it once; no undo step, no cache unless record. Refused while the user plays, scrubs or has a live run; one live run at a time. Ends with your session or a revoke. Returns {ok,time,playing,message?}; supported:false headless." },
				{ "sim_live_stop", "Stop the live run you started; the baked cache shows again. Refused once the user took it over (play, pause, stop, scrub). supported:false headless." },
				{ "sim_cache", "Where simulation caches live and whether the cache writer accepts each location: {cacheBase,trustedRoots,simulations:[{name,cacheDir,exists,accepted,reason?}]}. Creates nothing. Read-only." },
				{ "sim_param_get", "Read a simulation's solver parameter schema (type, default, range, enum, units, keyed) with the chunk's current values, plus chunk-only fields (pins, colliders). set:false means the default applies. ok:false for a group or cache chunk. Read-only." },
				{ "sim_param_set", "Set one simulation parameter, validated against the solver schema and applied as one undoable propose_patch edit. Marks the cache stale and starts NO bake. A schema refusal returns {applied:false,validated:false,message}. Needs commit autonomy." },
				{ "sim_seek", "Move the playhead the user sees to a scene time, clamped to the timeline and your live run's latest frame. Refused while the user plays, scrubs or has a live run. No undo step. supported:false headless." },
				// Doc 94 Q1/Q3 (skills/tools/<verb>.md).
				{ "app_state", "What the user sees in the window, in one read: scene (path, unsavedChanges, headVersion), selection, the Edit menu's undo/redo, timeline and who plays it, viewport (mode, x-ray, tool, panes, named views), the window's render progress, recent files, notices. `unavailable` names parts not read. Headless: the scene only. Read-only." },
				{ "read_log", "The log drawer's lines (events, warnings, errors), oldest first: {lines:[{seq,level,text,timeMs}],next,more}. Without since: the drawer's last lines. Pass next back as since to tail it. Read-only." },
				{ "undo", "Undo the newest step of the window's SHARED history, as the user's Cmd-Z: yours or theirs; it keeps its label and redo brings it back. {ok,undone,undo,redo,headVersion}. ok:false (reason: nothing_to_undo, user_gesture, playing, render_owns_scene...; see retriable) changes nothing." },
				{ "redo", "Redo the step an undo (yours or the user's Cmd-Z) took back, as Shift-Cmd-Z. {ok,redone,undo,redo,headVersion}. ok:false (reason, retriable) changes nothing. A new edit clears the redo." },
				// Doc 94 Q5 (skills/tools/<verb>.md).
				{ "view", "Set what a viewport pane shows, as the user's controls do: free_fly (at a pose), scene_camera, named_restore, home, set_home, axis, mode (render mode, x-ray), named_capture/update/delete/promote. Only promote edits the document (an undo step). Returns viewportCamera and app_state's viewport. ok:false changes nothing. Your session's end gives the view back." },
				{ "select", "Select an entity, as an outliner pick: what the inspector shows; a camera pick makes it the active camera. {} clears. {ok,selection}. ok:false (reason, retriable) changes nothing." },
				// Doc 94 Q7 (skills/tools/graph.md).
				{ "graph", "Edit the Material / Object Graph as its canvas does: same legality, cycle and ownership checks, one labelled undo step. check|connect {target,slot,source}: is / make target.slot = source; duplicate {target}; delete {target,cascade?}. ok:false (reason: illegal, cycle, shared, still_referenced...) changes nothing; see its message." },
				// Doc 94 Q4 (skills/tools/timeline.md).
				{ "timeline", "The window's transport for any animation: play, pause, seek, stop (back to the user's playhead). Returns the timeline after it {start,end,frames,time,playing,owner,restoreTime?}. Never touches playback the user started (user_playing: ask them). No undo step; ends with your session." },
				{ "read_image", "Read the last render as an MCP image plus metadata; render first. After an objectmap render read at NATIVE size (omit maxEdge). representation:\"perception\" returns one 2x2 atlas [beauty, albedo; normal, log depth] after a production beauty render." },
				{ "read_viewport", "Read the user's LIVE GUI viewport frame (not your render; it never triggers one): an image plus {available,reason,width,height,paneSet}. Check sourcePane before reasoning about a pane. available:false means no image; some reasons are transient, so retry once. Headless: no_controller." },
				{ "query_object_at", "Name the single object at pixel (x,y): {hit,name,kind,...}. hit:false (empty background) is a normal result; out-of-range x/y is an error. width/height/camera compose like render's overrides. `name` matches the objectmap legend; for an instance (grid[i,j]) edit the GENERATOR chunk." },
				{ "scene_inventory", "Where is everything: one line per object with frame coverage and position, or, if it covered no pixels, where it lies (behind the camera, off-frame, occluded, crossing the plane). No arguments; uses the ACTIVE camera at one ray per pixel. Beauty renders already return this as `inventory`, so you rarely need it." },
				{ "set_reference_image", "Register, or replace, a named reference picture for compare_to_reference from a PNG or JPEG under the project root. Kept for this session only, at most 8, long edge reduced to 256 px. remove:true drops one. No document change, no undo step. ok:false is a refusal (see reason, message) and changes nothing." },
				{ "imagine_scene", "Hold a picture YOU made as this session's scene target: describe the finished scene, make one image of it with your own image tool, save it under the project root, pass imagePath. Every later full-frame production render that returns an image shows the target above it. No score, nothing is gated. No image tool? Skip it." },
				{ "compare_to_reference", "RMSE of the current render against a set_reference_image reference: {rmse,channelDelta,grid (3x3 row-major),worstCell,summary}. Lower is better; channelDelta>0 means your render is brighter on that channel. Default is a draft render (composition only); pass `samples` for the real reading. `split` adds object-vs-background RMSE." },
				{ "list_proposals", "List every proposal staged on the live scene's queue, pending and resolved: {proposals:[{id,kind,target,param,value,status}]}. status: pending|applied|rejected|conflict. Read-only. Needs a live GUI controller (headless returns an empty list)." },
			};

			struct CompactPropDoc { const char* key; const char* text; };
			//! Keys are "<tool>.<property path>" ("patches[].target" for nested);
			//! "*.<path>" is the cross-tool fallback.
			const CompactPropDoc kCompactPropDocs[] = {
				{ "*.baseHeadVersion", "OPTIONAL {uuid,revision} precondition; a stale one returns status=conflict (re-read, retry)." },
				{ "read_log.since", "OPTIONAL: the `next` of an earlier read_log; returns the lines after it." },
				{ "read_log.limit", "OPTIONAL lines, 1-200 (default 50)." },
				{ "view.camera", "free_fly: the pose, in render{camera}'s form (a viewportCamera.cameraArgument fits); parts left out keep the view." },
				{ "timeline.action", "play, pause, seek or stop (stop: your playback ends and the playhead goes back where the user had it)." },
				{ "timeline.time", "seek only: scene time in seconds, clamped to the timeline (and your live run's latest frame)." },
				{ "timeline.fps", "play only, OPTIONAL: frames per scene second, at most 1000. Omitted: the Play button's rate." },
				{ "timeline.loop", "play only, OPTIONAL (default false): wrap at the end. Not with your live run." },
				{ "*.camera", "OPTIONAL one-call camera pose override: location+lookat required together; up, fov optional." },
				{ "*.notes", "OPTIONAL free text for the prompt (max 8 KB; the first 2000 bytes are used)." },
				{ "*.ticket", "From the previous response; each works once. Alone: re-read its prompt." },
				{ "*.completion", "Your answer to the ticket's prompt, verbatim (max 256 KB)." },
				{ "*.promptOffset", "OPTIONAL with `ticket`: next page of a long prompt (next.promptOffset)." },
				{ "build_element.element", "Element name, also its chunk-name prefix. Required to start." },
				{ "build_element.height", "Target height in world units, > 0. Required to start." },
				{ "build_element.pieces", "OPTIONAL parts it breaks into, in your words (max 32)." },
				{ "build_element.construction", "OPTIONAL, max 2: primitive, csg, sweep, lathe, chain, displaced, mesh. Each adds its grammar." },
				{ "file_build_plan.elements", "Elements in build order (max 64). [] ends the plan." },
				{ "file_build_plan.elements[].element", "Name; also makes its chunk-name prefix. Max 128 bytes." },
				{ "file_build_plan.elements[].pieces", "Parts it breaks into, in your words (1 to 32)." },
				{ "file_build_plan.elements[].construction", "1 or 2 build methods; each adds its grammar to the prompt." },
				{ "file_build_plan.elements[].outline", "Closed silhouette, 3+ \"x y\" points, y up: \"0 0; 1 0; 1 2; 0 2\". Rough is fine." },
				{ "file_build_plan.elements[].view", "OPTIONAL side the outline shows (default front)." },
				{ "file_build_plan.elements[].note", "OPTIONAL note; stored with the plan." },
				{ "reopen_element.element", "Its name, as filed." },
				{ "place_element.element", "Its name, as filed." },
				{ "place_element.position", "World \"x y z\" for its base centre." },
				{ "place_element.orientation", "OPTIONAL Euler degrees \"x y z\" (default 0 0 0)." },
				{ "place_element.scale", "OPTIONAL: one factor or \"sx sy sz\", each > 0 (default 1)." },
				{ "render.target", "OPTIONAL planned element to compare `isolate`'s silhouette with (needs a filed plan and isolate)." },
				{ "read_schema.keywords", "Chunk keywords (max 24) fetched in ONE call; 'schema' is positionally aligned, bad keywords give {keyword,error}." },
				{ "read_schema.category", "OPTIONAL category (material, geometry, painter, light, rasterizer): lists its keywords. Ignored if keyword(s) given." },
				{ "read_skill.name", "OPTIONAL bare skill name, or tool:<verb> for a tool guide. Omit for the index." },
				{ "read_skill.section", "OPTIONAL ## heading slug: fetch just that section (see the section index of a large skill)." },
				{ "read_document.outline", "OPTIONAL: list pieces as {index,keyword,name,bytes} instead of text. Takes kinds/chunks/offset too." },
				{ "read_document.chunks", "OPTIONAL chunk names (or keyword/name): their text, with any leading comments (strip before insert_chunk)." },
				{ "read_document.ifHeadVersion", "OPTIONAL {uuid,revision} from next.ifHeadVersion: conflict if the document was edited since page 1." },
				{ "read_document.kinds", "OPTIONAL chunk keywords (e.g. film): every chunk of those kinds, with any leading comments." },
				{ "read_document.offset", "OPTIONAL first piece to return, counted within the selection (not the outline's index); pass back next.offset." },
				{ "read_document.limit", "OPTIONAL maximum pieces per page (default: as many as fit)." },
				{ "read_document.byteOffset", "OPTIONAL byte position in the piece at offset (continue a sliced piece): next.byteOffset." },
				{ "validate.text", "OPTIONAL candidate scene text to validate INSTEAD of the current scene. Omit to check the current one." },
				{ "propose_patch.target", "Entity NAME to edit. Empty for an unnamed singleton (camera, film, rasterizer): pass `kind`. Not a chunk keyword." },
				{ "propose_patch.occurrence", "OPTIONAL 0-based index of the line to edit when `param` repeats (joint, part), in document order." },
				{ "insert_chunk.chunkText", "Exactly ONE `keyword { ... }` chunk, braces on their own lines. No headers, directives or multiple chunks." },
				{ "insert_chunks.chunks", "Array of complete chunks, one per element, same grammar as chunkText. Referenced chunks go BEFORE their referrers." },
				{ "insert_material_scaffold.name", "Fresh unique prefix (letters, digits, _ -); generated chunks are named tmpl_<name>_<role>." },
				{ "revert_to_revision.revision", "REQUIRED head revision to restore (an anchorRevision or an earlier headVersion.revision). Not the current head." },
				{ "insert_geometry_scaffold.name", "Fresh unique prefix (letters, digits, _ -); chunks are named tmpl_<name>_<role>." },
				{ "insert_geometry_scaffold.detail", "0..1: displacement, profile complexity, blend tightness or density per family. Omit for quadruped." },
				{ "insert_geometry_scaffold.aspect", "Elongation > 0 (1 is proportionate). Required except blended_chain and quadruped." },
				{ "insert_geometry_scaffold.points", "blended_chain ONLY, required: 2-6 'x y z' triplets joined by ';' -- the spine path." },
				{ "insert_geometry_scaffold.build", "quadruped ONLY, optional: lean, average (default) or stocky." },
				{ "replace_geometry_scaffold.family", "displaced_slab, sweep_rail, blended_vessel, sdf_column, blended_chain, quadruped (alias creature)." },
				{ "replace_geometry_scaffold.name", "Fresh unique prefix (letters, digits, _ -); chunks are named tmpl_<name>_<role>." },
				{ "replace_geometry_scaffold.detail", "0..1: displacement, profile complexity, blend tightness or density per family. Omit for quadruped." },
				{ "replace_geometry_scaffold.aspect", "Elongation > 0 (1 is proportionate). Required except blended_chain and quadruped." },
				{ "replace_geometry_scaffold.points", "blended_chain ONLY, required: 2-6 'x y z' triplets joined by ';' -- the spine path." },
				{ "replace_geometry_scaffold.build", "quadruped ONLY, optional: lean, average (default) or stocky." },
				{ "collapse_to_instances.target", "OPTIONAL: name of any ONE object in the run of copies. Omit to take the largest run." },
				{ "collapse_to_instances.name", "OPTIONAL name for the instancing chunk (default <source>_array)." },
				{ "vary_material.material", "OPTIONAL material name. Omit for the most prominent one with a bare-number microsurface. Exclusive with `all`." },
				{ "vary_material.all", "OPTIONAL, default false: fix every flagged material (max 24 per call; see `remaining`). Exclusive with `material`." },
				{ "fix_blend_scale.target", "OPTIONAL sdf_geometry chunk name to scope the fix. Omit to fix every offending joint." },
				{ "add_wear.material", "OPTIONAL material name. Omit for the most prominent flat-colour material on curved geometry." },
				{ "add_wear.contact_radius", "OPTIONAL world length, default 0 (off). >0 also grimes seams within that distance of other objects; pick per scene." },
				{ "add_wear.contact_grime", "OPTIONAL 0..1, default 0.5: contact-seam strength; only read when contact_radius > 0." },
				{ "add_wetness.material", "OPTIONAL material name. Omit for the most prominent non-metallic flat-colour one; a named metal gets coat/gloss only." },
				{ "make_fabric.material", "OPTIONAL material name. Omit for the most prominent convertible material bound to an object." },
				{ "make_fabric.fabric", "OPTIONAL preset: cotton, linen, wool, denim, silk, satin or velvet. Omit to infer from the object name (else cotton)." },
				{ "make_fabric.weft_color", "OPTIONAL, weave presets only (denim, silk, satin): \"match\" for one uniform dye, or an existing painter name." },
				{ "add_fuzz.material", "OPTIONAL fabric_material/weave_material name. Omit for the most prominent; a plain diffuse material works if named." },
				{ "add_fuzz.amount", "OPTIONAL: light (half density), medium (default) or heavy (double). Scales with object bounding box." },
				{ "remove_chunk.kind", "OPTIONAL chunk KIND keyword to disambiguate a cross-category name clash." },
				{ "remove_chunks.targets", "Bare NAMES of the chunks to remove (1 or more); order does not matter." },
				{ "render.samples", "OPTIONAL samples per pixel, clamped to [1,16]. Honoured by pixel-based rasterizers only; see result samplesOverridden." },
				{ "render.width", "OPTIONAL film width in px, clamped to [16,256]; pair with `height` (one alone is ignored)." },
				{ "render.height", "OPTIONAL film height in px, clamped to [16,256]; pair with `width`." },
				{ "render.pinned", "OPTIONAL, default false. Keeps this render from being superseded; only meaningful with a live GUI controller." },
				{ "render.quality", "OPTIONAL \"draft\" (fixed studio rig, no scene lights/shadows/GI: composition only) or \"production\" (default)." },
				{ "render.xray", "OPTIONAL, default false. With normals/depth/facets/wireframe, see through glass (straight line, no refraction)." },
				{ "render.view", "OPTIONAL scene camera name (or saved view) to render from this call only. Pinhole cameras only; overrides `camera`." },
				{ "render.zoom", "OPTIONAL standard_object name: close-up from the scene camera's position. Exclusive with isolate, view, camera." },
				{ "render.isolate", "OPTIONAL standard_object name: render it ALONE, auto-framed. Other objects are hidden for this render only." },
				{ "render.light", "OPTIONAL light name: render with ONLY that light active. Ignored for draft, objectmap and false-colour modes." },
				{ "render.perception", "OPTIONAL, default true: capture albedo/normal/depth for read_image representation:\"perception\"." },
				{ "render.imageMaxEdge", "OPTIONAL long edge in px, clamped to [16,1024]: return the PNG inline. Refused with mode:\"objectmap\"." },
				{ "sim_bake.simulation", "Name of the simulation to bake; or give `all`." },
				{ "sim_bake.all", "OPTIONAL: bake every simulation with a solver." },
				{ "sim_bake.staleOnly", "OPTIONAL, with all: only the out-of-date ones." },
				{ "sim_bake.force", "OPTIONAL: rebake even when complete (not upstreams)." },
				{ "sim_cancel.kill", "OPTIONAL, default false: end the worker at once with NO checkpoint. Use only if a normal stop fails." },
				// Doc 92 S11: render jobs (long form in skills/tools/render_job_*.md).
				{ "render_job_start", "Render a SNAPSHOT of the head out of process at full size/spp (no preview caps). Returns {ok,jobId} at once; then render_job_wait. Writes <root>/rendered/<scene>-<jobId>.png (or `output`). Refused over budget or while a simulation is unbaked." },
				{ "render_job_status", "A render job: {found,job} (finished: plus a preview image) or {jobs}. state: queued, running, cancelling, finished, failed, cancelled." },
				{ "render_job_wait", "Wait up to timeoutMs (session cap) for a render job: {completed,found,job}; finished adds job.outputs and a <=512 px preview image." },
				{ "render_job_cancel", "Cancel a queued or running render job; nothing is delivered." },
				{ "render_job_start.width", "OPTIONAL px, [16,8192]; pair with height. Omit both for the scene's film." },
				{ "render_job_start.height", "OPTIONAL px, [16,8192]; pair with width." },
				{ "render_job_start.samples", "OPTIONAL spp, [1,16384]. Omit for the scene's." },
				{ "render_job_start.format", "OPTIONAL png (default), exr, hdr, tif." },
				{ "render_job_start.output", "OPTIONAL new file under rendered/, e.g. final.exr. Never overwrites." },
				{ "render_job_start.pixelSampleBudget", "OPTIONAL w*h*spp cap; default 2^30, max 2^34." },
				{ "render_job_start.timeLimitSeconds", "OPTIONAL; default 7200, max 86400." },
				{ "render_job_status.jobId", "OPTIONAL; omit to list jobs." },
				{ "render_job_wait.jobId", "From render_job_start." },
				{ "render_job_wait.timeoutMs", "OPTIONAL ms (default 5000), clamped to the session cap." },
				{ "render_job_cancel.jobId", "The job to cancel." },
				{ "sim_wait.timeoutMs", "OPTIONAL wait in ms (default 5000), clamped to the session cap (5 s HTTP, 25 s stdio); poll again for longer." },
				{ "sim_param_set.value", "New value in scene syntax (a number or boolean is accepted); checked against the schema first." },
				{ "read_image.maxEdge", "OPTIONAL long edge in px, clamped to [16,1024] (never upscales). Omit for native; omit for objectmap." },
				{ "read_image.representation", "OPTIONAL \"beauty\" (default) or \"perception\" (2x2 atlas; needs a production beauty render with perception on)." },
				{ "read_viewport.maxEdge", "OPTIONAL long edge in px, clamped to [16,1024] (never upscales). Omit for native." },
				{ "query_object_at.x", "REQUIRED integer pixel X within the effective dims (the width/height override, else the scene's)." },
				{ "query_object_at.width", "OPTIONAL film width override, clamped to [16,512]; pair with `height`." },
				{ "imagine_scene.description", "REQUIRED. Your own words for what the finished scene should look like." },
				{ "compare_to_reference.reference", "REQUIRED name given to set_reference_image; an unknown name lists the registered ones." },
				{ "compare_to_reference.visual", "OPTIONAL, default true: also return a [render | reference | diff] composite image." },
				{ "compare_to_reference.samples", "OPTIONAL samples, clamped to [1,16]. Omit for a draft render (composition only); set for a production reading." },
				{ "compare_to_reference.split", "OPTIONAL, default false: add objectRmse/backgroundRmse from an extra objectmap render (-1 means not measured)." },
				{ "compare_to_reference.splitObjects", "OPTIONAL object names scoping `split`'s OBJECT bucket to the hero object(s); other pixels count as background." },
			};

			//! String properties only the EXTERNAL classes advertise: the in-app
			//! form of the same verb does not take them (its schema and text are
			//! frozen, doc 92 S13).  All optional.
			//! `kind`: "" a string, "b" a boolean, or "{a,b,...}" an object of those integer members.
			struct ExternalPropDoc { const char* tool; const char* prop; const char* text; const char* kind; };
			const ExternalPropDoc kExternalOnlyProps[] = {
				// Doc 93 P3: the in-app path asks the provider for the picture.
				{ "imagine_scene", "imagePath", "PNG or JPEG you generated, relative to the project root. Omit it to be told how to supply one.", "" },
				// Doc 94 Q6: the window's Render Animation, Render Region, Resume, Reset and Record.
				{ "render_job_start", "frames", "OPTIONAL: animation frames start..end (default: the last) every step, a file each (<name>NNNN.<ext>). Not with region.", "{start,end,step}" },
				{ "render_job_start", "region", "OPTIONAL film pixels {x,y,w,h} of one frame, the rest left empty, as Render Region.", "{x,y,w,h}" },
				{ "sim_bake", "resume", "OPTIONAL, with simulation: only continue its partial cache of the current key (never rebake); else refused.", "b" },
				{ "sim_live_start", "reset", "OPTIONAL: restart your own run of it from its first frame.", "b" },
				{ "sim_live_start", "record", "OPTIONAL: also write its frames to its cache (inside <root>/caches/), replacing it; restarts your run if attached.", "b" },
			};

			JsonValue ExternalOnlyProp( const ExternalPropDoc& x )
			{
				const std::string kind = x.kind;
				if( kind == "b" ) return BoolProp( x.text );
				if( kind.empty() || kind[0] != '{' ) return StringProp( x.text );
				JsonValue members = JsonValue::MakeObject();
				std::string name;
				for( char c : kind.substr( 1 ) ) {
					if( c != ',' && c != '}' ) { name += c; continue; }
					JsonValue n = JsonValue::MakeObject();
					n.set( "type", JsonValue::MakeString( "integer" ) );
					members.set( name, n );
					name.clear();
				}
				return ObjectProp( x.text, members, std::vector<std::string>() );
			}

			//! Doc 93 P4: the staged build -- offered to the classes that commit, and
			//! listed under Headless/Read as the other mutators are (the in-app agent
			//! under Read may file a plan too; only place_element changes the scene).  No
			//! Propose posture has it: a plan there would lead to verbs it refuses.
			bool HasStagedBuild( McpSessionClass cls, AgentAutonomy autonomy )
			{
				return autonomy != AgentAutonomy::Propose && cls != McpSessionClass::GuiReview;
			}

			//! Doc 94 root approval (2026-12-12): open_scene / new_scene's `root`, in a window only.
			const char* const kWindowRootArgNote =
				"OPTIONAL absolute folder holding an absolute `path`. Outside the root the user must allow it first (awaiting_approval).";

			//! Properties the external classes do not advertise because they only
			//! make sense behind a hidden tool.
			bool IsHiddenExternalProp( McpSessionClass cls, AgentAutonomy autonomy, const std::string& tool, const std::string& path )
			{
				if( tool == "render" && path == "target" ) return !HasStagedBuild( cls, autonomy );
				// `pinned` is meaningful only against a live GUI controller; headless has none.
				if( tool == "render" && path == "pinned" && cls == McpSessionClass::Headless ) return true;
				// Doc 94 Q2 (owner ruling 2): a window never discards the user's unsaved work for a harness.
				// (`template` too: "empty" is the only one, and the window's budget is tight.)
				if( tool == "new_scene" && ( path == "discardUnsaved" || path == "template" ) && cls == McpSessionClass::GuiFull ) return true;
				// Doc 94 root approval: only a window asks its user for a folder; headless roots are fixed.
				if( tool == "new_scene" && path == "root" && cls != McpSessionClass::GuiFull ) return true;
				// Doc 94 Q6: a live run's Reset and Record need the window (headless answers supported:false).
				if( tool == "sim_live_start" && ( path == "reset" || path == "record" ) && cls == McpSessionClass::Headless ) return true;
				return false;
			}

			bool IsKnownToolName( const std::string& name );
			bool IsRoutableTool( const std::string& name, McpSessionClass cls, AgentAutonomy autonomy, const AgentSession* session );

			//! Build the `tools/list` result: the 41 existing AgentRpc verbs,
			//! each carrying an inputSchema faithful to AgentRpc.cpp's ACTUAL
			//! parsing, and a description mined from AgentRpc.h's verb-doc
			//! comments for the gotchas an external MCP client needs (paired
			//! width/height, camera vector shapes, the async-refused-headless
			//! note, pinned semantics, samples clamp, the ODD/EVEN id-space
			//! split, the baseHeadVersion conflict protocol, retriable).
			//! Secure-MCP slice 2: under AgentAutonomy::Read, the 6
			//! mutating tools' descriptions are ANNOTATED (prefixed with
			//! kAutonomyReadNote) rather than hidden -- see the note's doc.
			//! Secure-MCP slice 5b: resolve_proposal is annotated (with the
			//! DISTINCT kResolveProposalOwnerOnlyNote) under BOTH Read and
			//! Propose -- it is refused at the dispatcher under either posture
			//! (see AgentRpc.h); the 6 mutating tools' kAutonomyReadNote
			//! annotation, by contrast, applies ONLY under Read (Propose lets
			//! them reach the session, which stages rather than refuses).
			//! Secure-MCP slice 5b fix round (P2-1): under AgentAutonomy::
			//! Propose, the SAME 6 mutating tools instead get the DISTINCT
			//! kAutonomyProposeNote -- they are not refused (readOnly is
			//! false), but they no longer commit directly either, so leaving
			//! their description bare (Commit-identical) would hide that from
			//! an external caller.  Read/Propose/Commit are mutually
			//! exclusive, so exactly one of {kAutonomyReadNote,
			//! kAutonomyProposeNote, no note} applies per tool per posture.
			JsonValue BuildToolsListFull( AgentAutonomy autonomy )
			{
				JsonValue tools = JsonValue::MakeArray();
				const bool readOnly = ( autonomy == AgentAutonomy::Read );
				const bool proposeOnly = ( autonomy == AgentAutonomy::Propose );
				// Secure-MCP slice 5b: resolve_proposal is refused (at the
				// dispatcher) under Read AND Propose -- only Commit lets it
				// through to AgentSession (whose OWN Owner-only gate is the
				// second, session-layer refusal for a non-Owner session that
				// somehow reaches it -- see AgentRpc.h's file header).
				const bool resolveProposalRefused =
					( autonomy == AgentAutonomy::Read || autonomy == AgentAutonomy::Propose );

				// read_document
				JsonValue rdProps = JsonValue::MakeObject();
				rdProps.set( "outline", BoolProp( "OPTIONAL, default false: list the pieces as {index,keyword,name,bytes} instead of returning text. Takes kinds/chunks/offset/limit too." ) );
				rdProps.set( "chunks", StringArrayProp( "OPTIONAL chunk NAMES (or \"keyword/name\"): return those chunks' text, each preceded by its leading comments/blank lines (strip before insert_chunk). Unmatched names come back in 'unmatched'." ) );
				rdProps.set( "offset", NumberProp( "OPTIONAL position of the first piece to return WITHIN THE SELECTION (an outline entry's `index` is its position in the whole document); pass back next.offset." ) );
				{
					JsonValue iv = JsonValue::MakeObject();
					iv.set( "uuid", NumberProp( "" ) );
					iv.set( "revision", NumberProp( "" ) );
					rdProps.set( "ifHeadVersion", ObjectProp( "OPTIONAL {uuid,revision} from next.ifHeadVersion: a continuation fails with status=conflict if the document was edited since page 1.", iv, std::vector<std::string>() ) );
				}
				rdProps.set( "limit", NumberProp( "OPTIONAL maximum number of pieces in this page (default: as many as fit)." ) );
				rdProps.set( "byteOffset", NumberProp( "OPTIONAL byte position inside the piece at `offset`, to continue a sliced piece; pass back next.byteOffset." ) );
				rdProps.set( "kinds", StringArrayProp( "OPTIONAL chunk keywords (e.g. \"standard_object\", \"film\"): return every chunk of those kinds. With 'chunks', only named ones of those kinds." ) );
				tools.push_back( MakeTool( "read_document",
					"Read the current scene head as canonical .RISEscene text, plus its "
					"optimistic-concurrency headVersion {uuid,revision}. Works with NO scene "
					"loaded (hasDocument:false, headVersion {0,0}) -- an agent starting from "
					"scratch calls this first. Pass the returned headVersion back as "
					"baseHeadVersion on any of the 6 mutating tools "
					"(propose_patch/propose_patches/insert_chunk/insert_chunks/remove_chunk/remove_chunks) "
					"to guard against editing a stale head. A large scene does not have to come back "
					"whole: the document is a list of pieces (a chunk plus the comments/blank lines before it; the header "
					"rides on the first). A piece's text INCLUDES that leading text: strip it before insert_chunk. "
					"'outline' lists them as {index,keyword,name,bytes}; 'chunks' (names), 'kinds' (chunk keywords) "
					"and 'offset' return text, in pages that end with next:{offset,byteOffset,ifHeadVersion} until the "
					"whole document has been read (a piece bigger than a page comes in slices). Pass next back, "
					"ifHeadVersion included: if the document was edited meanwhile you get status:\"conflict\" instead "
					"of a page spliced from two versions. On external MCP sessions a bare read whose MCP response "
					"would exceed 36 KB returns outline page 1 with truncated:true.",
					ObjectProp( "", rdProps, std::vector<std::string>() ) ) );

				// read_schema
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "keywords", StringArrayProp( "PREFERRED when you need more than one: an array of chunk keywords (at most 24, counting 'keyword' if you also send it) fetched in ONE call. 'schema' is then an ARRAY POSITIONALLY ALIGNED with this one -- schema[i] is keywords[i], never reordered, never collapsed -- and each entry also names its own 'keyword'. An unrecognized keyword occupies its own slot as {keyword, error}. Batch the chunk kinds you have DECIDED to use (typically 4-8); a full 24-entry batch runs roughly 30-45 KB depending on which kinds." ) );
					props.set( "keyword", StringProp( "OPTIONAL single chunk keyword (e.g. \"sphere_geometry\"). Use 'keywords' instead when you want two or more." ) );
					props.set( "category", StringProp( "OPTIONAL chunk category (e.g. \"material\", \"geometry\", \"painter\" -- the texture system -- \"light\", \"rasterizer\") to CHEAPLY list that category's keywords + one-line descriptions -- discovery only, no parameters. Follow it with ONE 'keywords' batch. Ignored when 'keyword' or 'keywords' is supplied." ) );
					tools.push_back( MakeTool( "read_schema",
						"Read the JSON Schema for scene-file chunks. Pass 'keywords' (an array) to "
						"fetch SEVERAL chunk schemas in one call -- the default way to prepare for "
						"authoring, instead of a round-trip per chunk kind; 'keyword' for exactly "
						"one; 'category' to cheaply discover which chunk kinds exist; all three "
						"omitted for the WHOLE grammar (large). STATELESS -- works with no scene "
						"loaded. The descriptor registry IS the accepted-parameter set, so this "
						"schema can never drift from what the parser actually accepts.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// read_skill
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "name", StringProp( "OPTIONAL bare skill name (no '/', '\\\\', or \"..\"). Omit for the INDEX of all available skills ({name,title,hook} each); a name fetches that skill's full markdown." ) );
					props.set( "section", StringProp( "OPTIONAL `##` heading slug (lowercase, dash-joined, e.g. \"three-point-lighting\"): fetch only that section of the named skill. On external MCP sessions a whole-skill read over 36 KB returns its section index instead (truncated:true)." ) );
					tools.push_back( MakeTool( "read_skill",
						"Progressive-disclosure scene-authoring skills. STATELESS, like read_schema "
						"-- works with no scene loaded. Omit 'name' to list the index; pass a listed "
						"name to fetch its markdown. An unrecognized or unsafe (path-traversal) name "
						"is rejected. (The listing form is genuinely useful HERE: an external MCP "
						"client has no RISE system prompt and so has no index until it asks. The "
						"in-app chat transport is the opposite case -- it injects the index into its "
						"prompt, and its own tool description says to skip the listing call.)",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// validate
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "text", StringProp( "OPTIONAL candidate scene text (a full .RISEscene document) to validate INSTEAD of the current scene. Omit it to validate the current scene -- do NOT re-send the document you just edited." ) );
					tools.push_back( MakeTool( "validate",
						"Validate a scene with NO side effects, returning structured diagnostics "
						"{severity,code,message,offset,length}. Call it with NO ARGUMENTS to check "
						"the CURRENT scene -- that is the normal way to verify your own edit, and "
						"it also returns the headVersion it validated. Do NOT re-send the document "
						"you just edited: the engine already has it, and echoing a whole scene back "
						"costs thousands of output tokens for nothing. Pass 'text' only to check a "
						"CANDIDATE document you have not applied (e.g. a from-scratch scene you are "
						"composing); that form is STATELESS and works with no scene loaded, while "
						"the no-argument form needs a loaded scene. An empty diagnostics array "
						"means no SEMANTIC errors were found -- it does not check for the "
						"'RISE ASCII SCENE 7' header a candidate still needs in order to load. "
						"The result's 'validated' field ('head' or 'text') says which document "
						"was actually checked. NOTE under a propose-only posture: an edit that "
						"came back status='staged' is NOT in the head yet, so the no-argument "
						"form will not see it.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// propose_patch
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "target", StringProp( "The entity NAME to edit (a chunk's `name` param). For a chunk with NO name -- the sole camera, the film, the rasterizer -- leave this EMPTY and pass `kind` instead (the kind-addressed singleton form). Passing the chunk KEYWORD here as if it were a name (e.g. \"pinhole_camera\") does not resolve and is rejected." ) );
					props.set( "kind",   StringProp( "OPTIONAL entity KIND keyword (e.g. \"material\", \"sphere_geometry\", \"camera\") to disambiguate a cross-category name clash." ) );
					props.set( "param",  StringProp( "The parameter role to set (e.g. \"radius\", \"reflectance\", \"location\")." ) );
					props.set( "value",  StringProp( "The new value, as a string (parsed per the parameter's declared kind by the derive layer)." ) );
					props.set( "occurrence", NumberProp( "OPTIONAL 0-based index of WHICH occurrence to edit when `param` is a REPEATABLE line on the target chunk (e.g. skeleton_geometry's `joint`, sdf_geometry's `part` -- read_document lists them in document order, so \"the 5th joint line\" is occurrence 4). Omit for a param that occurs at most once. Out-of-range is refused, not clamped." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;
					required.push_back( "target" ); required.push_back( "param" ); required.push_back( "value" );
					const std::string desc = ( readOnly ? kAutonomyReadNote : proposeOnly ? kAutonomyProposeNote : std::string() ) + std::string(
						"Set one parameter on one named entity in the retained scene document. "
						"To edit ONE line of a REPEATABLE param (skeleton_geometry's `joint`, "
						"sdf_geometry's `part`), pass `occurrence` (0-based, document order) "
						"naming which one -- without it every patch targets occurrence 0 "
						"regardless of intent. "
						"REQUIRES a scene to be loaded. Returns {applied,rawCode,status,retriable,"
						"headVersion,message}: applied is true ONLY for a clean apply (except batch siblings -- see "
						"propose_patches: a landed sibling of a diagnosed batch element is applied with rawCode 3); status is "
						"the authoritative gate, one of \"applied\" (clean success), \"rejected\" "
						"(refused, head byte-identical), \"diagnosed\" (the document WAS mutated but "
						"the full re-derive emitted diagnostics -- treat as FAILURE, not success; in a "
						"propose_patches batch see that tool for how a shared re-derive's diagnostics are attributed), "
						"\"conflict\" (a stale baseHeadVersion precondition -- head untouched; "
						"re-read read_document and retry against the new headVersion), or \"staged\" "
						"(this session's authority does not commit directly -- the edit was queued "
						"for a human owner to approve/reject via resolve_proposal; poll "
						"list_proposals to see it move from pending to applied/rejected/conflict). "
						"retriable is meaningful only for status=\"rejected\": true means the refusal "
						"is TRANSIENT (e.g. an open editor transaction in a live GUI session) and "
						"resubmitting the identical patch later can succeed; false means retrying "
						"verbatim can never succeed. headVersion is always the head AFTER this call. "
						"A REJECTED patch may carry `issues`: [{param,value,reason,suggestions:[...]}] "
						"-- the SAME shape insert_chunk/remove_chunk return. `reason` is one of "
						"\"unknown_target\" (the `target` name does not resolve to any chunk -- "
						"`suggestions` lists near-miss candidate names, restricted to `kind` when "
						"given), \"unknown_param\" (`param` is not declared on the target's chunk "
						"type -- `message` also lists every valid parameter name), "
						"\"numeric_in_reference_slot\" (this slot needs the NAME of another chunk, "
						"not a literal number), \"unresolved_reference\" (`value` names a chunk not "
						"defined anywhere in the document -- `suggestions` lists near-miss candidate "
						"names already defined), or \"invalid_value\" (`value` is ill-typed for the "
						"parameter's kind -- a non-numeric token in a Double/vector slot, or a string "
						"outside an Enum's declared set; `message` then lists the allowed values). An "
						"EMPTY or ABSENT `issues` on a rejection does not mean the patch was fine; it "
						"means this pass could not statically pin the cause, and `message` still "
						"carries the engine's own diagnostic. "
						"A rasterizer chunk's own parameters are freely editable through this verb -- "
						"including on a bdpt/mlt/auto rasterizer the USER authored -- with exactly one "
						"exception: pinning an `auto_rasterizer`'s or `auto_spectral_rasterizer`'s "
						"`integrator` to `bdpt` is refused, because that IS selecting BDPT (`pt`, "
						"`vcm` and `auto` are all fine). See insert_chunk for the rasterizer "
						"allowlist this belongs to." );
					tools.push_back( MakeTool( "propose_patch", desc, ObjectProp( "", props, required ) ) );
				}

				// propose_patches -- BATCH form of propose_patch
				{
					JsonValue itemProps = JsonValue::MakeObject();
					itemProps.set( "target", StringProp( "The entity NAME to edit." ) );
					itemProps.set( "kind",   StringProp( "OPTIONAL entity KIND keyword to disambiguate a name clash." ) );
					itemProps.set( "param",  StringProp( "The parameter role to set." ) );
					itemProps.set( "value",  StringProp( "The new value string." ) );
					itemProps.set( "occurrence", NumberProp( "OPTIONAL 0-based occurrence index for a REPEATABLE param -- same meaning as propose_patch's own `occurrence`." ) );
					std::vector<std::string> itemRequired;
					itemRequired.push_back( "target" ); itemRequired.push_back( "param" ); itemRequired.push_back( "value" );

					JsonValue props = JsonValue::MakeObject();
					JsonValue itemSchema = ObjectProp( "A single patch edit ({target,param,value,kind?,occurrence?}).", itemProps, itemRequired );
					JsonValue patchesArrSchema = JsonValue::MakeObject();
					patchesArrSchema.set( "type", JsonValue::MakeString( "array" ) );
					patchesArrSchema.set( "items", itemSchema );
					patchesArrSchema.set( "description", JsonValue::MakeString( "Array of patch objects ({target,param,value,kind?}), applied in order." ) );
					props.set( "patches", patchesArrSchema );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );

					std::vector<std::string> required;
					required.push_back( "patches" );
					const std::string desc = ( readOnly ? kAutonomyReadNote : proposeOnly ? kAutonomyProposeNote : std::string() ) + std::string(
						"Set MULTIPLE parameters across one or several named entities in the scene document IN ONE CALL, applied in "
						"array order. USE THIS instead of many separate propose_patch calls when adjusting multiple parameters or "
						"entities together -- it is ONE round-trip instead of N. SEQUENTIAL and BEST-EFFORT: a rejected patch element "
						"does NOT stop the batch -- every remaining element is still attempted in order. `baseHeadVersion`, when given, "
						"is checked against the FIRST element only; if it is STALE the whole batch stops with every element "
						"status=\"conflict\" and nothing applied (re-read the document and resubmit). Returns {applied,total,results:[...]}: `total` is patches.size(), "
						"`applied` is how many results have applied=true, and each `results[i]` is the EXACT same shape propose_patch returns. "
						"The whole batch is realized by ONE re-derive, so every result carries the same headVersion; if that re-derive "
						"emits diagnostics, the element a diagnostic names is status=\"diagnosed\" and the other landed elements are "
						"applied=true with rawCode 3 and the diagnostics in `message` (every landed element is \"diagnosed\" when no "
						"diagnostic names one) -- a diagnosed element IS in the document, so do not resubmit it." );
					tools.push_back( MakeTool( "propose_patches", desc, ObjectProp( "", props, required ) ) );
				}

				// insert_chunk
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "chunkText", StringProp( "Exactly ONE complete chunk -- a `keyword { ... }` block with braces on their own lines -- to add to the scene. Headers, directives, and multi-chunk text are rejected." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required; required.push_back( "chunkText" );
					const std::string desc = ( readOnly ? kAutonomyReadNote : proposeOnly ? kAutonomyProposeNote : std::string() ) + std::string(
						"Add one complete chunk to the scene document and realize it via a "
						"dry-run-guarded full re-derive (a failed dry-run leaves the document AND "
						"the live scene byte-identical -- no half-applied state). REQUIRES a scene "
						"to be loaded. Same result gating as propose_patch ({applied,rawCode,"
						"status,retriable,headVersion,message}, including the \"staged\" status -- "
						"see propose_patch's description) plus the parsed chunk's `name`/`kind` "
						"echo. A duplicate (kind,name) against an existing chunk is rejected "
						"with a clean message. EITHER a successful OR a rejected insert may "
						"carry `issues`: [{param,value,reason,suggestions:[...]}] -- `reason` is "
						"one of \"unresolved_reference\" (the value names a chunk not defined "
						"ANYWHERE in the document -- fine if you are about to insert that missing "
						"chunk next, a legitimate forward reference; otherwise insert the missing "
						"chunk or correct the misspelled name), \"unknown_param\" (the param name "
						"is not declared on this chunk type -- `message` also lists every valid "
						"parameter name), \"numeric_in_reference_slot\" (this slot needs the NAME "
						"of another chunk, not a literal number -- define the referenced chunk and "
						"pass its name instead), or \"unknown_chunk_type\" (the keyword itself is "
						"not a registered chunk type). On a SUCCESSFUL insert (applied=true) "
						"`issues` is always \"unresolved_reference\" warnings and does NOT change "
						"applied/status. On a REJECTED insert `issues` explains the cause "
						"in detail (`suggestions` lists near-miss candidate names, best match "
						"first) -- but an EMPTY `issues` on a rejection does not mean the chunk was "
						"fine; it means this pass could not statically pin the cause, and `message` "
						"still carries the engine's own diagnostic. "
						"A rasterizer chunk inserted this way becomes the ACTIVE integrator, and "
						"RASTERIZER SELECTION IS ALLOWLISTED on this surface: you may insert "
						"`pathtracing_pel_rasterizer`, `pathtracing_spectral_rasterizer`, "
						"`vcm_pel_rasterizer`, `vcm_spectral_rasterizer` or "
						"`hyperspectral_radiometric_rasterizer` -- PT for general scenes, "
						"VCM for caustic/refractive/dispersive transport, and the radiometric "
						"rasterizer ONLY for a quantitative fixed-wavelength (HyLIoS-style) radiometric "
						"measurement the user asked for: it is a specialised tool, not a general "
						"integrator, and its strict preflight checks refuse unsuitable scenes -- if it "
						"refuses, tell the user what it said instead of working around it or swapping "
						"in another rasterizer unasked. `bdpt_pel_rasterizer`, "
						"`bdpt_spectral_rasterizer`, `mlt_rasterizer`, `mlt_spectral_rasterizer`, "
						"`auto_rasterizer` and `auto_spectral_rasterizer` are SPECIALIZED and are "
						"refused, with no override parameter -- only the USER selects those (in the "
						"GUI, or by authoring the chunk into the scene file). The frozen legacy rasterizers "
						"`pixelpel_rasterizer` and `pixelintegratingspectral_rasterizer` are refused "
						"too (material alpha works under PT and VCM). A scene that ALREADY contains a blocked rasterizer stays fully "
						"editable, including that chunk's own parameters." );
					tools.push_back( MakeTool( "insert_chunk", desc, ObjectProp( "", props, required ) ) );
				}

				// insert_chunks -- BATCH form of insert_chunk
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "chunks", StringArrayProp( "An array of complete chunks, each a `keyword { ... }` block with braces on their own lines -- SAME grammar as insert_chunk's `chunkText`, one chunk per array element (not multiple chunks concatenated into one element). Order matters: a chunk that is REFERENCED by a later chunk must appear BEFORE it in this array, exactly like the ordering rule across separate insert_chunk calls." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required; required.push_back( "chunks" );
					const std::string desc = ( readOnly ? kAutonomyReadNote : proposeOnly ? kAutonomyProposeNote : std::string() ) + std::string(
						"Add SEVERAL complete chunks to the scene document IN ONE CALL, applied in "
						"the given array order. USE THIS instead of many separate insert_chunk calls "
						"when adding a coherent group of chunks -- e.g. a painter plus the material "
						"that references it, a geometry, and the object that binds them together, or "
						"a whole lighting rig -- it is ONE round-trip instead of N. The whole batch is "
						"realized by ONE dry-run-guarded full re-derive (an element that would not derive "
						"is refused on its own and the rest still land -- no half-applied state for it). "
						"Order matters: "
						"a chunk that is referenced by a later one in this array must appear BEFORE "
						"it, same rule as across separate insert_chunk calls -- e.g. a painter chunk "
						"at index 0 followed by a material chunk at index 1 that names it resolves "
						"cleanly, because index 0 has already landed by the time index 1 is applied. "
						"SEQUENTIAL and BEST-EFFORT: a REJECTED chunk does NOT stop the batch -- every "
						"remaining element is still attempted in order (a later chunk that depended on "
						"a rejected earlier one will simply also fail, with its own actionable "
						"`issues`, rather than being silently skipped). `baseHeadVersion`, when given, "
						"is the optimistic-concurrency precondition for the BATCH AS A WHOLE, checked "
						"against the FIRST element only -- later elements apply against the head as "
						"this batch has evolved it so far. Returns {applied,total,results:[...]}: "
						"`total` is chunks.size(), `applied` is how many of `results` have "
						"applied=true (a status=\"diagnosed\" element is ALSO in the document -- the "
						"batch is realized by ONE re-derive, whose diagnostics mark the element they "
						"name, or every landed element when they name none; do not resubmit it), and each `results[i]` is the shape insert_chunk "
						"returns for `chunks[i]` -- {applied,rawCode,status,retriable,headVersion,"
						"message,name,kind,issues?}, except that a CLEAN success (status applied, no "
						"issues, nothing to report beyond the standard insert) carries only "
						"{applied,status,headVersion,name,kind,element?}; any element with something to report "
						"keeps every field -- including insert_chunk's `issues` reasons "
						"(\"unresolved_reference\", \"unknown_param\", \"numeric_in_reference_slot\", "
						"\"unknown_chunk_type\") and its forward-reference-warning-on-success "
						"behaviour. Check every element's own status; do not assume the whole batch "
						"succeeded just because the call itself returned. REQUIRES a scene to be "
						"loaded; `chunks` must be a non-empty array of strings. "
						"The rasterizer allowlist insert_chunk documents applies here too, and it is "
						"the ONE refusal that is NOT best-effort: a blocked rasterizer anywhere in "
						"the array refuses the WHOLE batch atomically -- nothing is inserted and the "
						"head version does not move." );
					tools.push_back( MakeTool( "insert_chunks", desc, ObjectProp( "", props, required ) ) );
				}

				// insert_material_scaffold (Arc-75 slice S2.1)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "family", StringProp(
						"One of: weathered_wood, rough_stone, brushed_metal, aged_bronze, glazed_ceramic." ) );
					props.set( "name", StringProp(
						"A fresh, unique prefix for this expansion (letters/digits/underscore/hyphen). Every generated "
						"chunk is named tmpl_<name>_<role>, e.g. tmpl_desk1_mat, tmpl_desk1_grain." ) );
					props.set( "tone", StringProp(
						"Base colour as \"r g b\", each 0..1, e.g. \"0.55 0.42 0.30\"." ) );
					props.set( "wear", NumberProp( "Variation intensity, 0..1." ) );
					props.set( "scale", NumberProp( "Spatial frequency of the variation, > 0 (larger = tighter/finer features)." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;
					required.push_back( "family" ); required.push_back( "name" ); required.push_back( "tone" );
					required.push_back( "wear" );   required.push_back( "scale" );
					// insert_material_scaffold is Commit-only (see
					// kScaffoldProposeRefusedNote's doc) -- readOnly and
					// proposeOnly BOTH refuse it, but with different text
					// (kAutonomyReadNote is accurate under Read; the
					// dedicated propose note is accurate under Propose).
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kScaffoldProposeRefusedNote
					                          : std::string() ) + std::string(
						"Expand ONE of five material-family templates into a small wired painter graph "
						"(2-4 painters + 1 material) added to the scene in one call. Families: "
						"\"weathered_wood\" (pbr_metallic_roughness, base_color AND roughness both bound to a "
						"domainwarp3d wood-grain painter), \"rough_stone\" (ggx with fresnel_mode schlick_f0 and a 0.04 dielectric F0 tint, rd bound to a worley3d "
						"pebble field, alphax/alphay both bound to a spatially-varying scalar field), \"brushed_metal\" "
						"(ggx with fresnel_mode schlick_f0, alphax/alphay both bound to a spatially-varying scalar field at "
						"different scale for the anisotropic groove), \"aged_bronze\" (ggx conductor, rd bound to "
						"a reactiondiffusion3d oxidation-patina field, alphax/alphay both bound to a spatially-varying "
						"scalar field), \"glazed_ceramic\" (ggx with fresnel_mode schlick_f0, alphax/alphay both "
						"bound to a LOW-amplitude spatially-varying scalar field). Every family binds AT LEAST "
						"ONE microsurface parameter to a real painter chunk. ALL FIVE params are REQUIRED, no "
						"defaults -- a missing one is a blocking error naming it. Internal graph constants are "
						"jittered deterministically from `name`: the SAME name reproduces byte-identical chunks, "
						"a DIFFERENT name visibly differs. Every generated chunk is an ORDINARY, EDITABLE "
						"document chunk named tmpl_<name>_<role> -- read_document shows them, and propose_patch/"
						"remove_chunk work on them exactly like any hand-authored chunk. Applied IN ORDER "
						"through the SAME batch machinery insert_chunks uses (SEQUENTIAL, BEST-EFFORT). Returns "
						"{applied,total,results:[...]} -- the EXACT insert_chunk per-element shape -- plus "
						"`material` ({name,kind} of the one material chunk) and `boundSlots` "
						"([{param,painter},...], purely factual). Check every element's own status. A missing/"
						"invalid param, an unrecognized family, or a NAME COLLISION refuses the WHOLE call "
						"before any chunk is generated (document unchanged) -- reported as a tool error, not a "
						"partial result. Always pass the headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "insert_material_scaffold", desc, ObjectProp( "", props, required ) ) );
				}

				// file_build_plan (G2, 2026-08-10; S1 schema v3, 2026-08-11) --
				// READ-SAFE (no autonomy note of any kind: it is on
				// IsReadSafeVerb, so it dispatches under Read and Propose
				// exactly as under Commit).
				{
					JsonValue entryProps = JsonValue::MakeObject();
					entryProps.set( "element", StringProp(
						"Required. The name of this element, in your own words (e.g. \"wizard\", \"terrain\")." ) );
					// S1 (2026-08-11): the REQUIRED piece list.  Declarative --
					// nothing validates, gates or scores the names; finish_element
					// reports which of them appear in a created chunk's NAME.
					{
						JsonValue piecesProp = JsonValue::MakeObject();
						piecesProp.set( "type", JsonValue::MakeString( "array" ) );
						piecesProp.set( "minItems", JsonValue::MakeNumber( 1.0 ) );
						piecesProp.set( "maxItems", JsonValue::MakeNumber(
							static_cast<double>( AgentSession::kBuildPlanMaxPiecesPerElement ) ) );
						piecesProp.set( "items", StringProp( "" ) );
						piecesProp.set( "description", JsonValue::MakeString(
							"Required, at least one -- the pieces this element breaks down into, in your own "
							"words (e.g. [\"robe\",\"hat\",\"beard\",\"staff\"]). Any names are accepted and "
							"nothing checks what they say. They are a declaration, not a commitment: nothing "
							"requires a chunk per piece and no piece is separately gated." ) );
						entryProps.set( "pieces", piecesProp );
					}
					// C4 (2026-08-19): an ARRAY of one or two methods.  The
					// enum, the count and the cap are all DERIVED from
					// AgentSession's constants, so this surface cannot drift
					// from what the dispatcher enforces -- the chat codec's
					// hand-authored twin can only state them verbatim, which
					// is what SourceHygieneTest's parity scan pins.
					JsonValue construction = JsonValue::MakeObject();
					construction.set( "type", JsonValue::MakeString( "array" ) );
					construction.set( "minItems", JsonValue::MakeNumber( 1.0 ) );
					construction.set( "maxItems", JsonValue::MakeNumber(
						static_cast<double>( AgentSession::kBuildPlanMaxConstructionMethods ) ) );
					{
						JsonValue items = StringProp( "" );
						JsonValue enumArr = JsonValue::MakeArray();
						for( std::size_t i = 0; i < AgentSession::kBuildPlanConstructionCount; ++i )
							enumArr.push_back( JsonValue::MakeString( AgentSession::kBuildPlanConstructionValues[i] ) );
						items.set( "enum", enumArr );
						construction.set( "items", items );
					}
					construction.set( "description", JsonValue::MakeString(
						"Required. An array of 1 to " +
						std::to_string( AgentSession::kBuildPlanMaxConstructionMethods ) + " of: " +
						AgentSession::BuildPlanConstructionList() + " -- no repeats. Name two when the "
						"element really is built two ways (e.g. [\"lathe\",\"sweep\"] for a turned "
						"vessel with a coiled pipe); you then get the grammar for both. A single "
						"method may also be sent as a plain string instead of a one-item array." ) );
					entryProps.set( "construction", construction );
					// G3a (2026-08-10): the REQUIRED outline and the OPTIONAL
					// view.  Kept semantically identical to the chat codec's
					// hand-authored copy of the same contract
					// (AgentChatCodecs.cpp kToolDefs) -- SourceHygieneTest's
					// G2/G3a parity scan is what pins the two together.
					entryProps.set( "outline", StringProp(
						"Required. A closed 2D outline of this element as semicolon-separated \"x y\" points, "
						"at least 3 of them -- e.g. \"0 0; 3 0.4; 4 1.6; 1.2 2.1; -0.3 1.1\". The last point "
						"joins back to the first automatically. Units and origin are yours; the shape is "
						"scaled to fit its own bounding box. Self-intersecting outlines are allowed (filled "
						"by the even-odd rule). Rejected only if it has fewer than 3 points, a point that is "
						"not two finite numbers, or all points on one horizontal or vertical line." ) );
					JsonValue view = StringProp(
						"Optional, default \"front\". Which axis-aligned direction this outline is drawn from." );
					{
						JsonValue viewEnum = JsonValue::MakeArray();
						for( std::size_t i = 0; i < AgentSession::kBuildPlanViewCount; ++i )
							viewEnum.push_back( JsonValue::MakeString( AgentSession::kBuildPlanViewValues[i] ) );
						view.set( "enum", viewEnum );
					}
					entryProps.set( "view", view );
					entryProps.set( "note", StringProp( "Optional free text about this element." ) );
					std::vector<std::string> entryRequired;
					entryRequired.push_back( "element" ); entryRequired.push_back( "pieces" );
					entryRequired.push_back( "construction" ); entryRequired.push_back( "outline" );

					JsonValue elementsProp = JsonValue::MakeObject();
					elementsProp.set( "type", JsonValue::MakeString( "array" ) );
					elementsProp.set( "minItems", JsonValue::MakeNumber( 1.0 ) );
					// G3a: the resource bound, machine-readable rather than
					// only enforced at the dispatcher.
					elementsProp.set( "maxItems", JsonValue::MakeNumber(
						static_cast<double>( AgentSession::kBuildPlanMaxElements ) ) );
					elementsProp.set( "items", ObjectProp( "", entryProps, entryRequired ) );
					elementsProp.set( "description", JsonValue::MakeString(
						"Required, at least one entry -- the elements of the scene you are about to build." ) );

					JsonValue props = JsonValue::MakeObject();
					props.set( "elements", elementsProp );
					std::vector<std::string> required;
					required.push_back( "elements" );

					const std::string desc =
						"File the build plan for the scene you are building: one entry per ELEMENT, each broken "
						"into named PIECES, each naming how it will be constructed AND carrying a 2D outline "
						"sketch of it. On a session "
						"that has not filed one, EVERY call that "
						"creates geometry (insert_chunk/insert_chunks carrying a geometry chunk, "
						"insert_geometry_scaffold, replace_geometry_scaffold) is refused and names this "
						"tool -- up to 3 refusals; the 4th such call is let through and the gate stops "
						"intercepting for the rest of the session. `pieces` is REQUIRED per element: at least "
						"one name, in your own words; any names are accepted and nothing checks them. "
						"`construction` is REQUIRED per element: an ARRAY of one or two methods (a single "
						"method may also be written as a plain string, e.g. \"lathe\" instead of "
						"[\"lathe\"] -- both are accepted). Name TWO when the element genuinely needs "
						"two, e.g. [\"lathe\",\"sweep\"] for a copper still whose pot is a solid of "
						"revolution and whose condenser is a coiled tube: you are then given the grammar "
						"and a worked example for BOTH, and hand-approximating one of them is what "
						"naming only one leads to. At most 2 per element and no repeats -- each method "
						"you name adds its own grammar to what the builder reads, and an element needing "
						"three methods is two elements. Every entry "
						"must be one of exactly: \"primitive\" (a single built-in shape chunk -- balls, "
						"crates, poles, rings; the blockout default), \"csg\" (a csg_object or an "
						"sdf_geometry combining shapes with boolean ops -- union/subtract/intersect: drilled "
						"bores, clipped tapers, lenses), \"sweep\" (a sweep_geometry profile swept along a "
						"path -- tentacles, stems, handles; taper and closed loops), \"lathe\" (a "
						"lathe_geometry: an open `profile_point <r> <h>` silhouette spun about an axis -- "
						"vases, bottles, goblets, turned legs, finials, any solid of revolution), \"chain\" "
						"(a skeleton_geometry joint graph, or sdf_geometry parts blended with smin, into "
						"one continuous form -- creature bodies, limbs, spines, necks, vessel bodies; a "
						"chunk mixing smin AND booleans is \"chain\" -- the blend characterises the form, "
						"booleans are trim), \"displaced\" (a "
						"displaced_geometry driven by a painter -- terrain, bark, rock faces), \"mesh\" (a "
						"triangle-mesh chunk -- imported "
						"or authored assets). Only `sweep`, `chain` and `lathe` summon their chunk's schema "
						"and a worked example into the builder prompt; every other value (`primitive`, "
						"`csg`, `displaced`, `mesh`) adds nothing beyond the always-present basics and "
						"costs one of the two method slots -- declare those alone for a simple element, "
						"never beside a richer method; a creature is typically `chain` + `sweep`. "
						"`outline` is REQUIRED per element: a closed 2D polygon of at "
						"least 3 \"x y\" "
						"points separated by semicolons, in any units you like (it is scaled to fit its own "
						"bounding box). Any shape is accepted, a rough blob included. Each outline is drawn "
						"into a 256x256 silhouette and returned to you as one tiled image alongside its point "
						"count, filled-area fraction and aspect ratio, so you can see what you sketched. Any "
						"construction answer is accepted, including \"primitive\" for every element. The plan "
						"is NOT binding: declaring one construction and then authoring a different chunk "
						"kind is allowed and is never refused, and no piece has to become a chunk. "
						"FILING STARTS THE BUILD: the session enters the PIECES phase with the FIRST element "
						"active, every chunk created while an element is active is recorded against it, "
						"finish_element closes it and moves to the next, and after the last one the session "
						"enters the COMPOSE phase. An edit aimed at a chunk recorded against a DIFFERENT "
						"element is refused (up to 3 times, then the phase rules stop intercepting); chunks "
						"with no element recorded against them, and light, camera, film, rasterizer, "
						"rasterizer-output, material and painter chunks, are editable in every phase. "
						"Filing does not change the document -- no chunk, no head "
						"version, no undo step -- so there is no baseHeadVersion and no conflict outcome. "
						"Returns {filed,replacedPreviousPlan,elementCount,elements:[{element,pieces,"
						"construction,note,outline,view,pointCount,areaFraction,aspect}],phase,activeElement,"
						"png_base64,compositeWidth,compositeHeight,message} "
						"-- the composite sketch image also rides back as an MCP image content block. "
						"Calling it again replaces the previous plan, every sketch filed with it, and every "
						"chunk-to-element record, and makes the first element of the new plan active.";
					tools.push_back( MakeTool( "file_build_plan", desc, ObjectProp( "", props, required ) ) );
				}

				// finish_element / reopen_element (S1, 2026-08-11) -- READ-SAFE
				// (both on IsReadSafeVerb; no autonomy note).  THE CODEC TEXT IS
				// CANONICAL AND THIS MIRRORS IT, for the drift-class reason
				// recorded on file_build_plan above.
				{
					JsonValue props = JsonValue::MakeObject();
					std::vector<std::string> required;
					const std::string desc =
						"Close the element you are working on and move to the next one. Takes no arguments -- "
						"it closes whichever element is currently active. Returns the facts of that element: "
						"the chunks recorded against it, which of its declared pieces have a chunk whose NAME "
						"contains that piece name (a case-insensitive substring check on names only -- it says "
						"nothing about what was built or how well), the phase the session is now in, and the "
						"next active element. It also returns TWO ISOLATE RENDERS of the element side by side "
						"-- the object recorded against it, alone in the frame and auto-framed AT CLOSE RANGE; "
						"when several objects were recorded, the one with the most authored parts (an "
						"sdf_geometry's part lines, say), ties going to the larger bounding box and then the "
						"name; the message says which, and finishing again with no change to the shape shows "
						"the next one. LEFT is a DRAFT (studio-preview shading: the material's own BSDF "
						"shaded under a crude fixed rig, so form, proportion and coarse colour are visible but "
						"there is no true light response -- no shadows, reflection/refraction, or emission); "
						"RIGHT is the same object's MATERIALS under a fixed studio light rig that "
						"replaces the scene's own lighting for that render only. The message asks you to "
						"reopen_element if detail you authored is missing or melted, and to fix the material if "
						"a surface reads as one flat colour or something meant to be glass or membrane reads "
						"opaque. After the "
						"LAST element it enters the COMPOSE phase, where arrangement, lighting, camera, "
						"materials and edits to any element's chunks are allowed and creating new geometry is "
						"refused. Nothing is required of an element before you finish it, and nothing is "
						"scored. It changes nothing in the document -- no chunk, no head version, no undo "
						"step. ok:false means the call did nothing (no build plan filed, or every element is "
						"already finished) and message says which. Returns {ok,element,phase,nextElement,"
						"chunks,piecesNamed,piecesNotNamed,isolate,isolateCandidates,rendered,png_base64,"
						"message} -- the isolate render also rides back as an MCP image content block.";
					tools.push_back( MakeTool( "finish_element", desc, ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "element", StringProp(
						"Required. The name of an element in the filed build plan, exactly as you filed it." ) );
					std::vector<std::string> required;
					required.push_back( "element" );
					const std::string desc =
						"Go back to an element you already finished, or switch to a different one. The named "
						"element becomes active, the session returns to the PIECES phase, and chunks you "
						"create from then on are recorded against it. Legal from any phase, including "
						"compose; it is never refused and never counts against any refusal cap. It is the "
						"way out of the compose phase's refusal to create new geometry. It changes nothing in the "
						"document -- no chunk, no head version, no undo step. ok:false means the call did "
						"nothing (no build plan filed, or that name is not in it, in which case the message "
						"lists the names that are). Returns {ok,element,phase,previousPhase,chunks,"
						"unfinished,message}.";
					tools.push_back( MakeTool( "reopen_element", desc, ObjectProp( "", props, required ) ) );
				}

				// build_element / place_element (S2, 2026-08-11) -- the two
				// CLEAN-ROOM verbs.  Both MUTATE (build_element inserts what the
				// builder returned; place_element submits one patch batch), so
				// neither is read-safe; both are additionally excluded from
				// AgentRpc's Propose-autonomy allowlist, exactly like the three
				// scaffold verbs, and carry the same kScaffoldProposeRefusedNote
				// caveat on this surface.  THE CODEC TEXT IS CANONICAL AND THIS
				// MIRRORS IT, for the drift-class reason recorded on
				// file_build_plan above.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "element", StringProp(
						"Required. The name of the ACTIVE element, exactly as filed in file_build_plan. "
						"A name that is not the active element does nothing and says which element is "
						"active." ) );
					JsonValue heightProp = JsonValue::MakeObject();
					heightProp.set( "type", JsonValue::MakeString( "number" ) );
					heightProp.set( "description", JsonValue::MakeString(
						"Required. How tall the element should be in world units (its Y extent). Must "
						"be greater than 0. A request, not a limit -- the realised bounding box comes "
						"back in the result and nothing is refused for missing it." ) );
					props.set( "height", heightProp );
					props.set( "notes", StringProp(
						"Optional free text passed to the builder alongside the pieces and the outline "
						"-- anything about this element the plan does not already say. Nothing checks "
						"what it says." ) );
					std::vector<std::string> required;
					required.push_back( "element" );
					required.push_back( "height" );

					// readOnly and proposeOnly are BOTH refusals for this verb,
					// with different truthful wording (see
					// kBuildElementProposeRefusedNote's doc).
					const std::string desc =
						( readOnly ? kAutonomyReadNote
						            : proposeOnly ? kBuildElementProposeRefusedNote
						                          : std::string() ) +
						std::string(
						"Build the ACTIVE element in one go: this call asks the session's provider, in "
						"a FRESH context that contains nothing but the scene-language grammar for the "
						"chunk kinds involved, the pieces declared for this element, the outline "
						"sketched for it, the requested height and a fixed local-frame contract, to "
						"construct the whole element on its own. What comes back is split into chunks, "
						"checked, and inserted here. It is the way the FIRST geometry for an element "
						"gets made: while the active element has no chunk recorded against it, "
						"insert_chunk and insert_chunks carrying a geometry chunk are refused and name "
						"this tool -- up to 3 refusals shared with the other build-phase rules, after "
						"which they stop intercepting. Once the element has any chunk recorded against "
						"it, authoring geometry for it by hand is allowed and is never refused again. "
						"Only geometry chunks are ever refused this way; materials, painters and "
						"standard_objects never are. THE ELEMENT IS BUILT AT THE ORIGIN, NOT IN PLACE: "
						"the contract sent to the builder puts the element's base-centre at (0,0,0) "
						"with +Y up, facing +Z -- place_element is what moves it into the scene "
						"afterwards. `height` is a REQUEST, not a limit: the realised bounding box is "
						"measured and reported back, and nothing is refused for missing it. EVERY "
						"CHUNK NAME MUST BEGIN with the element's prefix (the element name lowercased, "
						"non-alphanumerics collapsed to underscores, plus a trailing underscore -- "
						"\"wizard\" gives \"wizard_\"); a chunk whose name does not begin with the "
						"required prefix is rejected and is NOT renamed, because renaming would break "
						"the references between the builder's own chunks. If anything is rejected, ONE "
						"repair retry runs automatically with the exact rejection text -- one, then it "
						"stops, and whatever landed stays landed. Nothing is ever dropped silently: a "
						"chunk that came back unclosed, unnamed, wrongly prefixed or rejected by "
						"insertion is reported with its reason. Everything that lands is recorded "
						"against the active element exactly as if it had been inserted directly. The "
						"element's FIRST object also mints its ROOT NODE -- a geometry-less "
						"`standard_object` container named \"<prefix>element_root\" that every object "
						"of this element is parented to, so the element is one subtree in the scene "
						"graph and place_element moves it with a single transform. You may parent "
						"objects to each other inside the element to build real internal hierarchy; "
						"a `parent` you write yourself is never overruled. On a "
						"provider that cannot run a separate completion this returns ok:false with a "
						"plain statement, nothing else changes, and authoring by hand is not blocked. "
						"Returns {ok,element,provider,model,chunksExtracted,landed,"
						"rejected:[{name,kind,reason}],chunkResults,retryRan,retrySucceeded,"
						"sdfPartCount,bbox:{min,max,height},message}; landed names every chunk that "
						"went in (landedKinds gives each one's kind, landedAttempts the attempt -- 1, or 2 for the "
						"repair retry -- that landed it; each rejected entry carries its attempt too), and "
						"chunkResults details only the "
						"chunks that did not insert cleanly or carry a notice." );
					tools.push_back( MakeTool( "build_element", desc, ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "element", StringProp(
						"Required. The name of an element in the filed build plan, exactly as you "
						"filed it." ) );
					// S2 fix-round (2026-08-11, P2): this SHORT line used to say only
					// "where the base-centre goes", which reads as an absolute world
					// coordinate; the OFFSET/compose semantics were stated only in the
					// fuller tool description below.  Now unmistakable here too --
					// mirrors AgentChatCodecs.cpp's identical fix verbatim.
					props.set( "position", StringProp(
						"Required. Where the element's base-centre goes in WORLD space, as \"x y z\". "
						"ABSOLUTE, not an offset: it is written to the element's root node, so calling "
						"again with the same value changes nothing. Each object's own position inside "
						"the element is scaled, rotated and then added to it, so the internal "
						"arrangement is unchanged." ) );
					JsonValue scaleProp = JsonValue::MakeObject();
					scaleProp.set( "type", JsonValue::MakeString( "string" ) );
					scaleProp.set( "description", JsonValue::MakeString(
						"Optional, default \"1\". ONE uniform factor (\"2\") or THREE per-axis factors "
						"(\"sx sy sz\"). Every component must be finite and greater than 0 -- a zero "
						"makes the element's composed transform singular for every object under it. "
						"Scaling is about the element's own origin." ) );
					props.set( "scale", scaleProp );
					props.set( "orientation", StringProp(
						"Optional, default \"0 0 0\". Euler degrees about the element's own origin, as "
						"\"ex ey ez\"." ) );
					std::vector<std::string> required;
					required.push_back( "element" );
					required.push_back( "position" );

					const std::string desc =
						( readOnly ? kAutonomyReadNote
						            : proposeOnly ? kPlaceElementProposeRefusedNote
						                          : std::string() ) +
						std::string(
						"Move an element into the scene: ONE local transform written to the "
						"element's ROOT NODE -- a container object every chunk the element created is "
						"parented to -- so an element built at the origin ends up where you want it "
						"without patching each object. `position` is where the element's base-centre "
						"goes; each object's own position inside the element is scaled, rotated and "
						"then added to it by the engine's `world = parent.world * local` composition, "
						"so the objects keep their arrangement relative to one another. `scale` is one "
						"uniform factor or three per-axis factors about that same origin. "
						"`orientation` is Euler degrees about it. Rotation and scale are EXACT for "
						"every object under the root, including objects that carry a rotation of "
						"their own and objects authored with `quaternion` or `matrix` -- a child's "
						"transform is its LOCAL one and composes as a matrix. The objects' own "
						"authored values are NEVER rewritten, and the placement is ABSOLUTE: calling "
						"again with the same arguments changes nothing, so you can re-place freely. "
						"Legal in the pieces phase and in the compose phase. The whole placement is "
						"ONE batch, so ONE head version bump and ONE undo step. `skipped` names any "
						"object recorded against the element that the root does not carry (it was "
						"authored with a `parent` of its own pointing outside the element, or it is a "
						"CSG operand, which cannot be parented). ok:false means nothing was submitted "
						"(no build plan, an element that is not in it, or an element with no root node "
						"-- the root is created with the element's FIRST object) and the document is "
						"unchanged. Returns {ok,element,root,objects,skipped:[{object,reason}],"
						"patchResults,patchesApplied,patchesRejected,bbox:{min,max},message}." );
					tools.push_back( MakeTool( "place_element", desc, ObjectProp( "", props, required ) ) );
				}

				// light_scene (Arc 81, 2026-08-12) -- the clean-room LIGHTING
				// verb.  It MUTATES (it inserts what its pass returned), so it
				// is not read-safe, and it is additionally excluded from
				// AgentRpc's Propose-autonomy allowlist exactly like the two
				// clean-room verbs above, carrying the matching note.  THE
				// CODEC TEXT IS CANONICAL AND THIS MIRRORS IT, for the
				// drift-class reason recorded on file_build_plan above.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "notes", StringProp(
						"Optional free text passed to the lighting pass alongside the inventory and "
						"the camera -- anything about the mood or the look this scene's own state does "
						"not already say. Nothing checks what it says." ) );
					const std::vector<std::string> required;   // no required params

					const std::string desc =
						( readOnly ? kAutonomyReadNote
						            : proposeOnly ? kLightSceneProposeRefusedNote
						                          : std::string() ) +
						std::string(
						"Design the whole scene's lighting: this call first answers WHAT IN THIS WORLD "
						"PHYSICALLY EMITS LIGHT for this scene in one request -- the sun or sky, an "
						"opening light arrives through, a fixture or lamp, or something that itself "
						"glows; things in the world, never a renderer light kind -- then authors the "
						"chunks for ALL of those sources together in one further request. Both requests "
						"run in their own separate FRESH context that contains nothing but this scene's "
						"object inventory (every object, its screen footprint and its world position), "
						"the camera, the scene's world bounds, the imagined description if the session has "
						"one, and the lights that already exist; the second request additionally gets "
						"the light palette with its grammar. At most 16 sources; a longer enumeration is "
						"cut to its first 16 and the result says so. For the model this is still ONE call "
						"and ONE result: both requests run here, so its turn count does not grow with "
						"the lighting. What comes "
						"back is split into chunks, checked, and inserted here. THE PALETTE LEADS "
						"WITH AREA LIGHTING and is the only entry carrying a complete worked "
						"example. A rectangular area light is ONE chunk, rect_light, taking center, "
						"size, facing, color and exitance. A glowing SOLID is also ONE chunk, "
						"shape_light, taking shape (sphere, ellipsoid, box or cylinder), center, "
						"size, orientation, color and exitance -- a closed solid emits outward in "
						"every direction, so it needs no facing. The parser expands either into the "
						"general form, which is what any other shape of emitter needs -- an "
						"ordinary object wearing an emissive lambertian_luminaire_material, which is "
						"a painter plus that material plus a geometry plus a standard_object -- and "
						"being an ordinary object, it is rendered like one: the camera sees its "
						"surface, so it is both a light and a thing the picture shows. Then "
						"hosek_wilkie_skylight (a physically based analytic sun-and-sky). Then "
						"omni_light, spot_light and directional_light with their parameters and no "
						"example -- they are zero-area idealizations whose shadows have no penumbra, "
						"for special cases. Each request to insert one is refused once with the facts "
						"and the alternatives, and the identical request after that refusal is applied. "
						"shape_light, rect_light, an emissive object and hosek_wilkie_skylight are "
						"never subject to this at all. ambient_light is NOT offered and is REFUSED on every "
						"path that could create one, in every phase and with the build protocol off: "
						"it contributes the same color * power at every shading point, has no "
						"position or direction, and casts no shadow ray, so it can produce neither a "
						"shadow nor any falloff. It is the way the FIRST lighting for a "
						"composed scene gets made: in the COMPOSE phase, while light_scene has not "
						"run, insert_chunk and insert_chunks carrying a light chunk are refused and "
						"name this tool -- up to 3 refusals shared with the other build-phase rules, "
						"after which they stop intercepting. Once light_scene has run, authoring "
						"lights by hand is allowed and is never refused again; editing a light that "
						"already exists is never refused at all, and lights created inside an element "
						"window in the pieces phase are not affected by any of this. THERE IS NO NAME "
						"PREFIX -- lights are scene-global and belong to no element -- but a name "
						"already used in the scene is rejected and NOT renamed, because renaming would "
						"break the references between the pass's own chunks. This call only ADDS: it "
						"never removes a light, and it will not accept a camera, a film, a rasterizer "
						"or a shader op, nor geometry unless the same answer defines an emissive "
						"material to put on it. If the build's answer rejects anything, ONE repair "
						"retry runs automatically with the exact rejection text over the WHOLE build, "
						"then it stops, and "
						"whatever landed stays landed. Nothing is ever dropped silently. The result "
						"then reports WHAT EACH LIGHT ACTUALLY DOES: every light, emissive object and "
						"environment in the scene is rendered ALONE at a small size and its frame's "
						"mean luma reported, against the same frame with all of them lit. That "
						"measurement is capped and the message says so when the cap applies; the "
						"figures do not sum to the all-lights frame, because light transport through "
						"this renderer is not additive. On a provider that cannot run a separate "
						"completion this returns ok:false with a plain statement, nothing else "
						"changes, and authoring lights by hand is not blocked. Returns "
						"{ok,provider,model,chunksExtracted,landed,rejected:[{name,kind,reason}],"
						"chunkResults,retryRan,retrySucceeded,soloableLights,soloed,"
						"allLightsMeanLuma,contributions:[{name,kind,soloed,meanLuma,share,reason}],"
						"sourcesPlanned,sourcesReturned,sourcesTruncated,completions,"
						"areaLights,zeroAreaLights,skyLights,otherLights,"
						"sources:[string],"
						"message}. chunkResults lists only the chunks that did not insert cleanly, carry a notice, or have no name (empty on an all-clean pass); every chunk that went in is named in landed, with its kind in landedKinds." );
					tools.push_back( MakeTool( "light_scene", desc, ObjectProp( "", props, required ) ) );
				}

				// populate_scene (Arc 82, 2026-08-12) -- the clean-room
				// POPULATION verb.  It MUTATES (it inserts the standard_object
				// chunks its pass returned), so it is not read-safe, and it is
				// additionally excluded from AgentRpc's Propose-autonomy
				// allowlist exactly like light_scene, carrying the matching
				// note.  THE CODEC TEXT IS CANONICAL AND THIS MIRRORS IT, for
				// the drift-class reason recorded on file_build_plan above.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "notes", StringProp(
						"Optional free text passed to the population pass alongside the inventory and "
						"the camera -- anything about what this scene is that its own state does not "
						"already say. Nothing checks what it says." ) );
					const std::vector<std::string> required;   // no required params

					const std::string desc =
						( readOnly ? kAutonomyReadNote
						            : proposeOnly ? kPopulateSceneProposeRefusedNote
						                          : std::string() ) +
						std::string(
						"Populate the scene: this call asks the session's provider, in a FRESH context "
						"that contains nothing but this scene's object inventory (every object, its "
						"screen footprint and its world position), the camera, the scene's world bounds, "
						"the imagined description if the session has one, and A LIST OF THE GEOMETRIES "
						"AND MATERIALS THIS SCENE ALREADY HAS with the objects currently using each, to "
						"place more objects. What comes back is split into chunks, checked, and inserted "
						"here. IT CREATES standard_object CHUNKS AND NOTHING ELSE: no geometry, no "
						"material, no painter, no light, no camera. "
						"Each chunk must do one of two things. "
						"Either it must name a geometry and a material THAT ALREADY EXIST. "
						"Or it clones an existing object with `source <object>`. "
						"A clone keeps its source's geometry and material, so omit `material` there. "
						"A clone may add count_u / count_v and expr(...) positions. "
						"Counts must be positive integer literals (no expr, let names or decimals), and count_v needs count_u. "
						"The source must already exist in the scene: not declared in the same call, "
						"not itself carrying counts, and not given new children in the same call. "
						"A chunk may not repeat a parameter such as count_u or parent. "
						"One chunk may make at most 256 objects, counting the source's whole subtree. "
						"One call may make at most 1024 objects in total. "
						"The reported object counts are upper bounds (exact for ordinary objects). "
						"A chunk naming an unknown geometry, material or source is rejected with that reason, "
						"and a chunk of any other kind is rejected too. "
						"Making new form is build_element's job, not this one's. The prompt carries ONE "
						"worked example, built from this scene's own geometry and material names so it "
						"is literally insertable here. It is the way the FIRST compose-phase render gets "
						"earned: in the COMPOSE phase, while populate_scene has not run, the first "
						"full-scene render is refused ONCE and names this tool -- one refusal, shared "
						"with the other build-phase rules and capped with them, after which every render "
						"proceeds whether or not this ran; renders in the pieces phase are never "
						"refused, and neither is a render with `isolate` or `zoom`. A name already used in the "
						"scene is rejected and NOT renamed. If anything is rejected, ONE repair retry "
						"runs automatically with the exact rejection text -- one, then it stops, and "
						"whatever landed stays landed. Nothing is ever dropped silently. The result "
						"reports which objects were created and what geometry and material each one "
						"repeats, what was rejected and why, and the scene's object count before and "
						"after. On a provider that cannot run a separate completion this returns "
						"ok:false with a plain statement, nothing else changes, and authoring "
						"standard_object chunks by hand is not blocked. A scene with no standard_object "
						"naming both a geometry and a material has nothing to repeat, and this returns "
						"ok:false saying so without calling the provider. Returns {ok,provider,model,"
						"chunksExtracted,created:[{name,geometry,material}],"
						"rejected:[{name,kind,reason}],chunkResults,retryRan,retrySucceeded,"
						"objectsBefore,objectsAfter,message}. chunkResults lists only the chunks that did not insert cleanly, carry a notice, or have no name (empty on an all-clean pass); every chunk that went in is named in created, with its kind." );
					tools.push_back( MakeTool( "populate_scene", desc, ObjectProp( "", props, required ) ) );
				}

				// environment_scene (Arc 83 slice 5, 2026-08-13) -- the
				// clean-room ENVIRONMENT verb.  It MUTATES (it inserts painter /
				// function / medium chunks and appends the rasterizer chunk
				// carrying its dome binding), so it is not read-safe, and it is
				// additionally excluded from AgentRpc's Propose-autonomy
				// allowlist exactly like light_scene, carrying the matching
				// note.  THE CODEC TEXT IS CANONICAL AND THIS MIRRORS IT, for
				// the drift-class reason recorded on file_build_plan above.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "notes", StringProp(
						"Optional free text passed to the environment pass alongside the inventory and "
						"the camera -- anything about the place or the weather this scene's own state "
						"does not already say. Nothing checks what it says." ) );
					const std::vector<std::string> required;   // no required params

					const std::string desc =
						( readOnly ? kAutonomyReadNote
						            : proposeOnly ? kEnvironmentSceneProposeRefusedNote
						                          : std::string() ) +
						std::string(
						"Author the scene's SURROUND: what fills the frame where no object is, and the "
						"medium light travels through. This call asks the session's provider, in a "
						"FRESH context that contains nothing but this scene's object inventory (every "
						"object, its screen footprint and its world position), the camera, the scene's "
						"world bounds, the lights that already exist, the imagined description if the "
						"session has one, and WHAT ENVIRONMENT THIS SCENE ALREADY HAS, to write the "
						"environment. It is ONE request, because there is one environment. What comes "
						"back is split into chunks, checked, and inserted here. THE PALETTE IS TWO "
						"FAMILIES. THE DOME is a PAINTER -- there is no environment chunk in this "
						"language -- evaluated at a u,v derived from the ray direction, and a graded "
						"one is two colours plus an expression_function2d ramp plus a blend_painter "
						"mixing them, while a noise painter gives cloud or foam structure and an "
						"hdr_painter or exr_painter names an image file. THE MEDIUM is a "
						"homogeneous_medium (absorption, scattering, and phase on one line as either "
						"`isotropic` or `hg <g>`) or a painter_heterogeneous_medium, plus a "
						"global_medium chunk naming it, which is how this renderer spells fog, haze, "
						"underwater depth falloff and shafts of light. THE BINDING IS MADE FOR THE "
						"MODEL: the LAST painter the answer lands is bound as the scene's radiance map "
						"with the camera background on, by a rasterizer chunk this call appends "
						"carrying every parameter the previous one had -- so any painter written "
						"before it is an input that one is built from, and the document ends with two "
						"rasterizer chunks of which the last is live. IT ACCEPTS painter, function and "
						"medium chunks and NOTHING ELSE: a geometry or a standard_object is rejected "
						"by name, because a backdrop plane or a sky dome built as a shape is FORM and "
						"making new form is build_element's job, not this one's; a camera, a film, a "
						"rasterizer and a shader op are rejected too; and hosek_wilkie_skylight is "
						"rejected because it is a light chunk that installs a dome itself and belongs "
						"to light_scene -- on a scene that already carries one, this pass authors no "
						"dome at all and writes only the medium. It is HALF of the way the FIRST "
						"compose-phase render gets earned: in the COMPOSE phase the first full-scene "
						"render is refused ONCE and names whichever of populate_scene and "
						"environment_scene have not yet run -- one refusal for the whole checklist, "
						"shared with the other build-phase rules and capped with them, after which "
						"every render proceeds whether or not either ran; renders in the pieces phase "
						"are never refused, and neither is a render with `isolate`. A name already "
						"used in the scene is rejected and NOT renamed. If anything is rejected, ONE "
						"repair retry runs automatically with the exact rejection text -- one, then it "
						"stops, and whatever landed stays landed. Nothing is ever dropped silently. "
						"The result reports what landed, what was bound, whether the scene has a dome "
						"and a global medium before and after, and the frame's TONAL DISTRIBUTION "
						"measured before and after -- a mean, a spread and two percentiles of the same "
						"small internal render, compared to nothing. On a provider that cannot run a "
						"separate completion this returns ok:false with a plain statement, nothing "
						"else changes, and authoring painter and medium chunks by hand is not blocked. "
						"Returns {ok,provider,model,chunksExtracted,landed,"
						"rejected:[{name,kind,reason}],chunkResults,patchResults,retryRan,"
						"retrySucceeded,"
						"completions,painters,media,boundPainter,bindingApplied,bindingReason,"
						"rasterizer,radianceMapBefore,radianceMapAfter,globalMediumBefore,"
						"globalMediumAfter,toneBefore:{lumaMean,lumaStdDev,lumaP1,lumaP99},"
						"toneAfter:{...},message}. chunkResults lists only the chunks that did not insert cleanly, carry a notice, or have no name (empty on an all-clean pass); every chunk that went in is named in landed, with its kind in landedKinds." );
					tools.push_back( MakeTool( "environment_scene", desc, ObjectProp( "", props, required ) ) );
				}

				// frame_scene (Arc 83 slice 6, 2026-08-13) -- the clean-room
				// FRAMING verb.  It MUTATES (it patches or replaces the camera
				// chunk), so it is not read-safe, and it is additionally
				// excluded from AgentRpc's Propose-autonomy allowlist exactly
				// like light_scene, carrying the matching note.  THE CODEC TEXT
				// IS CANONICAL AND THIS MIRRORS IT.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "notes", StringProp(
						"Optional free text passed to the framing pass alongside the inventory and the "
						"current camera -- anything about the shot that this scene's own state does "
						"not already say. Nothing checks what it says." ) );
					const std::vector<std::string> required;   // no required params

					const std::string desc =
						( readOnly ? kAutonomyReadNote
						            : proposeOnly ? kFrameSceneProposeRefusedNote
						                          : std::string() ) +
						std::string(
						"Frame the scene: decide where the camera goes and what it looks at. This call "
						"asks the session's provider, in a FRESH context that contains nothing but THE "
						"FULL INVENTORY OF THIS SCENE -- every object, its screen footprint, where it "
						"sits in the frame and, for the ones covering no pixels, WHY (its bounding box "
						"is behind the camera, or projects entirely off-frame in a named direction, or "
						"crosses the camera plane) -- plus the current camera chunk VERBATIM and its "
						"resolved pose, the scene's world bounds, the frame's measured tone, the "
						"imagined description if the session has one, and the camera palette with each "
						"kind's own parameters. It is ONE request, because there is one camera. IT "
						"RETURNS CAMERA PARAMETERS ONLY: exactly ONE camera chunk is accepted, a "
						"second is rejected with that reason, and a geometry, a light, a material or a "
						"`film` chunk is rejected by name -- film carries width, height and pixelAR, "
						"which is raster-size policy rather than framing, and this call never changes "
						"them. If the camera it writes is the SAME KIND the scene already has, each "
						"parameter it names is applied to that chunk as one patch batch -- one head "
						"bump, one undo step -- and any parameter it leaves out keeps the value it "
						"has; a DIFFERENT kind is inserted and the previous camera chunk then removed, "
						"in that order so a failed insert can never leave the scene with no camera. "
						"THE RESULT IS MEASURED, NOT ASSERTED: the same object-coverage pass runs "
						"through the camera before the edit and again through the camera after it, and "
						"the result states how many objects covered at least one pixel on each side, "
						"naming the ones brought into the picture and the ones no longer in it. If the "
						"new camera covers FEWER objects that is stated plainly and NOTHING is "
						"reverted -- a closer view of fewer things is a framing decision, not an "
						"error. It is the way the FIRST framing of a composed scene gets made: in the "
						"COMPOSE phase, while frame_scene has not run, the first camera-authoring edit "
						"-- an insert or a patch of a camera chunk -- is refused ONCE and names this "
						"tool; one refusal, shared with the other build-phase rules and capped with "
						"them, after which every camera edit proceeds whether or not this ran. Camera "
						"edits in the pieces phase are never refused. THIS CALL ITSELF IS ORDERED, too: "
						"frame_scene frames what the scene CONTAINS, and in the COMPOSE phase, while "
						"populate_scene has not yet reached the provider, frame_scene is refused ONCE "
						"and names populate_scene -- the same shared refusal, capped with the others, "
						"after which every frame_scene call proceeds whether or not populate_scene ran. "
						"If anything is rejected, ONE repair retry runs automatically with the exact "
						"rejection text -- one, then it "
						"stops. Nothing is ever dropped silently. On a provider that cannot run a "
						"separate completion this returns ok:false with a plain statement, nothing "
						"else changes, and editing the camera by hand is not blocked. Returns {ok,"
						"provider,model,chunksExtracted,action,cameraKindBefore,cameraNameBefore,"
						"cameraKindAfter,cameraNameAfter,paramsApplied,rejected:[{name,kind,reason}],"
						"patchResults,chunkResults,retryRan,retrySucceeded,completions,objectsBefore,"
						"coveredBefore,objectsAfter,coveredAfter,broughtIntoFrame,pushedOutOfFrame,"
						"message}." );
					tools.push_back( MakeTool( "frame_scene", desc, ObjectProp( "", props, required ) ) );
				}

				// imagine_scene (Arc 77 Phase 2, 2026-08-11) -- READ-SAFE (on
				// IsReadSafeVerb, so it dispatches under Read and Propose
				// exactly as under Commit; no autonomy note).
				//
				// THE CODEC TEXT IS CANONICAL AND THIS MIRRORS IT.  Every
				// contract sentence below is kept semantically identical to
				// AgentChatCodecs.cpp's kToolDefs entry for the same tool, for
				// the drift-class reason recorded on file_build_plan above: a
				// caveat that lives on only one of the two hand-authored
				// surfaces silently changes the mechanism for whichever
				// transport reads the other one.  SourceHygieneTest's
				// build-plan/imagination parity scan pins the sentences.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "description", StringProp(
						"Required. Your own words for what the finished scene should look like -- what is in "
						"it, how it is arranged, how it is lit, what it feels like. Write it as you would "
						"describe a picture to someone who will draw it." ) );
					std::vector<std::string> required;
					required.push_back( "description" );

					const std::string desc =
						"Imagine the finished scene before you build it: write your own visual description of "
						"what it should look like -- subject, composition, lighting, mood, colour -- and this "
						"call asks your provider to generate one image from exactly that text, returns it to "
						"you, and holds it as this session's SCENE TARGET. `description` is REQUIRED and is "
						"free text; nothing checks what it says, and no wording is preferred. Writing the "
						"description IS the imagining -- the image is what lets you check yourself against it "
						"afterwards. Your words are the SUBJECT; the image is requested in a simple, "
						"flat-shaded 3D-render style so it is something this renderer can actually approach, "
						"rather than concept art it cannot. Once a target exists, every full-frame production "
						"render (not draft, not a mode: render, not an isolate or zoom render) also carries a "
						"`sceneTarget` block -- {imagined, targetWidth, targetHeight, composite, "
						"compositeWidth, compositeHeight} -- and any such render you ask an image of shows "
						"that target ABOVE your render in one picture, separated by a grey rule, in place of "
						"the rendered frame on its own. The render half is exactly the size the frame alone "
						"would have been, so looking at the target costs you no resolution. THERE IS NO SCORE "
						"and there is deliberately no similarity number: comparing the two pictures is your "
						"job, not a metric's, and nothing is gated on the target, no reproduction is expected, "
						"and the target is a reminder of what you set out to make rather than a "
						"specification. Calling it again replaces "
						"this session's scene target. On a provider that does not generate images this returns "
						"ok:false with a plain statement and nothing else changes -- no call is blocked by the "
						"absence of a target. It changes nothing in the document -- no chunk, no head version, "
						"no undo step -- so there is no baseHeadVersion and no conflict outcome. Returns "
						"{ok,imagined,replacedPreviousTarget,provider,model,width,height,png_base64,message} "
						"-- the generated image also rides back as an MCP image content block.";
					tools.push_back( MakeTool( "imagine_scene", desc, ObjectProp( "", props, required ) ) );
				}

				// set_reference_image (doc 93 P3) -- READ-SAFE session state (no
				// autonomy note).  External Headless/GuiFull only (IsRoutableTool),
				// so its text lives in the compact tables above.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "name", StringProp( "REQUIRED handle: 1-64 of letters, digits, . _ -, starting with a letter or digit." ) );
					props.set( "path", StringProp( "PNG or JPEG file, relative to the project root (no `..`, no symlinks). Required unless remove." ) );
					props.set( "remove", BoolProp( "OPTIONAL: true drops the reference `name` instead (omit path)." ) );
					std::vector<std::string> required;
					required.push_back( "name" );
					tools.push_back( MakeTool( "set_reference_image", "", ObjectProp( "", props, required ) ) );
				}

				// set_render_anchor (doc 90 slice R1, 2026-08-22) -- READ-SAFE
				// (on IsReadSafeVerb, so it dispatches under Read and Propose
				// exactly as under Commit; no autonomy note).
				//
				// THE CODEC TEXT IS CANONICAL AND THIS MIRRORS IT, for the
				// drift-class reason recorded on file_build_plan above.
				{
					JsonValue props = JsonValue::MakeObject();
					std::vector<std::string> required;

					const std::string desc =
						"Keep the render you are looking at as this session's ANCHOR -- the picture every "
						"later render is shown beside. Call it the moment a render is better than the one "
						"you have been comparing against; it takes NO arguments and pins your MOST RECENT "
						"full-frame production render. WHY IT EXISTS: without an anchor you only ever see "
						"the newest frame, so an edit that made the scene worse looks exactly like one that "
						"made it better, and a long refinement pass can walk a good scene downhill with "
						"nothing noticing. From the first full-frame production render after you finish your "
						"last element (or, in a session with no build plan, your first full-frame render), "
						"every such render you ask an image of comes back as ONE picture -- the anchor "
						"ABOVE, this render BELOW, each pane labelled with the head revision it was rendered "
						"at -- and the result carries an `anchor` block: {anchored, established, "
						"anchorRevision, currentRevision, composite, compositeWidth, compositeHeight}. THERE "
						"IS NO SCORE and there is deliberately no similarity number: which of the two "
						"pictures is better is your judgment, nothing is gated on it, and no particular "
						"answer is expected. The render that BECAME the anchor carries no composite -- there "
						"is nothing yet to set it beside. Draft renders, mode: renders, isolate renders and zoom renders "
						"are never anchored and never compared, because a difference against one of those "
						"would be a render setting rather than a change to the scene. It changes nothing in "
						"the document -- no chunk, no head version, no undo step -- so there is no "
						"baseHeadVersion and no conflict outcome. Returns "
						"{ok,pinned,anchorRevision,previousAnchorRevision,message}; ok:false means only that "
						"no full-frame production render has completed in this session yet.";
					tools.push_back( MakeTool( "set_render_anchor", desc, ObjectProp( "", props, required ) ) );
				}

				// revert_to_revision (doc 90 slice R2, 2026-08-23) -- the OTHER
				// half of the ratchet, and MUTATING: commit-only, for the SAME
				// reason collapse_to_instances is (one composite whole-document
				// swap is no AgentProposalKind an Owner could approve
				// card-by-card, so an External-authority session cannot stage
				// it either).
				//
				// THE CODEC TEXT IS CANONICAL AND THIS MIRRORS IT, for the
				// drift-class reason recorded on file_build_plan above.
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "revision", NumberProp(
						"REQUIRED. The head revision to restore the document to -- a number this session has "
						"already reported to you (a render's anchorRevision, or the headVersion.revision of an "
						"earlier edit result). NOT the current head: that is refused, because there would be "
						"nothing to restore." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;
					required.push_back( "revision" );

					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kRevertToRevisionProposeRefusedNote
					                          : std::string() ) + std::string(
						"PUT THE WHOLE DOCUMENT BACK to what it was at an earlier head revision of this "
						"session. Call it the moment you can see that the scene got worse -- most often "
						"straight after a render whose anchor pane looks better than the render below it, "
						"passing the anchor's revision. Every render and every edit result you have received "
						"carries the head revision it belongs to; those are the numbers this takes. WHAT IT "
						"DOES: the restore is ONE NEW EDIT producing a NEW head revision whose contents equal "
						"the old one's. Nothing is rewound and no history is rewritten -- the revision you are "
						"leaving stays available, so you can revert the revert if the older scene turns out to "
						"be worse after all, and one undo in the app undoes the restore like any other edit. It "
						"is a WHOLE-DOCUMENT restore: everything goes back together, including chunks you "
						"added since. It REFUSES, changing nothing, when the revision is the CURRENT head "
						"(there is nothing to restore), is higher than the head (it does not exist yet), or is "
						"one this session no longer holds -- it keeps the recent revisions its own edits and "
						"renders passed through, and a refusal names the oldest one still available. Returns "
						"{ok,applied,rawCode,status,retriable,headVersion,requestedRevision,previousRevision,"
						"oldestAvailableRevision,droppedAttributions?,restoredAttributions?,message}; "
						"`previousRevision` is the head you just left, which "
						"is the number to pass to undo this restore, and a PRE-COMMIT refusal is ok=false with "
						"an EMPTY status, so branch on `applied`. Always pass the headVersion you last read as "
						"baseHeadVersion." );
					tools.push_back( MakeTool( "revert_to_revision", desc, ObjectProp( "", props, required ) ) );
				}

				// insert_geometry_scaffold (Arc-75 slice S3b; extended by slice E3
				// with blended_chain, volume_bank)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "family", StringProp(
						"One of: displaced_slab, sweep_rail, blended_vessel, sdf_column, blended_chain, "
						"volume_bank, quadruped (alias: creature)." ) );
					props.set( "name", StringProp(
						"A fresh, unique prefix for this expansion (letters/digits/underscore/hyphen). Every generated "
						"chunk is named tmpl_<name>_<role>, e.g. tmpl_rail1_rail." ) );
					props.set( "size", NumberProp( "Overall scale, > 0 (for blended_chain: base radius at the FIRST point)." ) );
					props.set( "detail", NumberProp(
						"0..1: displacement amplitude / profile complexity / smin blend tightness / tessellation / "
						"node density / density-field swirl, per family.  NOT used by quadruped (omit it there)." ) );
					props.set( "aspect", NumberProp(
						"Elongation, > 0 (1.0 is roughly proportionate; larger stretches the form). Required for "
						"every family EXCEPT blended_chain and quadruped (omit it for those two)." ) );
					props.set( "points", StringProp(
						"blended_chain ONLY, REQUIRED: 2-6 semicolon-separated \"x y z\" triplets, e.g. "
						"\"0 0 0; 0.5 1.2 -0.3; 1 3 0\" -- the spine path; the first/last node lands exactly on "
						"the first/last triplet." ) );
					props.set( "taper", NumberProp(
						"blended_chain ONLY, REQUIRED: 0..1, end-to-end radius falloff from the first point to the last." ) );
					props.set( "tone", StringProp(
						"volume_bank ONLY, REQUIRED: \"r g b\", each 0..1 -- the medium's scatter tint." ) );
					props.set( "build", StringProp(
						"quadruped ONLY, optional (default \"average\"): \"lean\" / \"average\" / \"stocky\" -- a "
						"stance preset that rescales leg length/girth and body girth together." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;
					required.push_back( "family" ); required.push_back( "name" ); required.push_back( "size" );
					// `detail` is NOT in the unconditional required set --
					// like `aspect`/`points`/`taper`/`tone`, whether it is
					// actually needed DIFFERS BY FAMILY (see the
					// description's own per-family table); quadruped is
					// the first family that needs it not at all.
					// insert_geometry_scaffold is Commit-only, the SAME
					// posture as insert_material_scaffold (see
					// kGeometryScaffoldProposeRefusedNote's doc).
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kGeometryScaffoldProposeRefusedNote
					                          : std::string() ) + std::string(
						"Expand ONE of SEVEN geometry-family templates into a small chunk graph added to the scene "
						"in one call. Families: \"displaced_slab\" (a box tessellated + bumped by a perlin2d "
						"noise source via displaced_geometry), \"sweep_rail\" (a compact closed polygon profile "
						"swept along a short bowed path with a taper, via sweep_geometry), \"blended_vessel\" "
						"(a base/belly/rim roundcone chain smoothly blended into a vessel or bowl silhouette, via "
						"sdf_geometry), \"sdf_column\" (a base/shaft/capital roundcone chain into a turned-column "
						"silhouette, via sdf_geometry), \"blended_chain\" (a smin-blended chain of spheres swept "
						"along a path YOU author with `points` -- a continuous, tapered limb/branch/tendril), "
						"\"volume_bank\" (an elongated atmospheric volume -- container + near-invisible "
						"dielectric shell + a swirling painter-driven heterogeneous medium, fully wired), "
						"\"quadruped\" (alias \"creature\": a generic four-legged animal SKELETON via "
						"skeleton_geometry -- spine, neck, head, muzzle, two proportioned ears, a tapering tail, "
						"and four upper/lower/paw legs, ~18-24 joints, ready to rename/reposition/re-radius. THE "
						"START-FROM-RIGHT ANSWER for a creature body: skeleton_geometry's blend radius is "
						"per-bone and self-scaling, so it structurally cannot fall into the fixed-k trap the "
						"DESIGN_SDF_BLEND_SCALE advisory catches on hand-authored sdf_geometry -- reach for this "
						"family FIRST for any mammal-like body, and hand-author skeleton_geometry directly only "
						"when the generic topology is the wrong starting shape). The FIRST SIX families emit "
						"GEOMETRY ONLY -- YOU wire the standard_object (and any material) yourself, referencing "
						"the returned `geometry.name`. volume_bank is the SOLE exception -- it ALSO emits a "
						"null-boundary material, a medium, and a standard_object (a bare volume graph does nothing "
						"until an object binds it, and the medium's density-field bbox must match that object's "
						"placement -- the returned `message` on success carries the one wiring caveat this "
						"implies if you reposition it). Families cover common forms; anything else is "
						"hand-authored alongside using the ordinary geometry chunks -- this tool composes with "
						"hand authoring, it does not replace it. REQUIRED params DIFFER BY FAMILY, no defaults "
						"-- a missing one for the resolved family is a blocking error naming it: `family`/`name`/"
						"`size` always; displaced_slab/sweep_rail/blended_vessel/sdf_column ALSO need `detail`/"
						"`aspect`; blended_chain ALSO needs `points`/`taper`/`detail` (NO `aspect`); volume_bank "
						"ALSO needs `aspect`/`detail`/`tone` (NO `points`/`taper`); quadruped needs NEITHER "
						"`detail` NOR `aspect` -- only the optional `build` (default \"average\"). Internal graph "
						"constants are jittered deterministically from `name`: the SAME name (and other params) "
						"reproduces byte-identical chunks, a DIFFERENT name visibly differs. Every generated "
						"chunk is an ORDINARY, EDITABLE document chunk named tmpl_<name>_<role> -- read_document "
						"shows them, and propose_patch/remove_chunk work on them exactly like any hand-authored "
						"chunk. Applied IN ORDER through the SAME batch machinery insert_chunks uses (SEQUENTIAL, "
						"BEST-EFFORT). Returns {applied,total,results:[...]} -- the EXACT insert_chunk "
						"per-element shape -- plus `geometry` ({name,kind} of the one geometry chunk to bind "
						"into a standard_object.geometry slot) and, for volume_bank only, `material`/`medium`/"
						"`object` ({name,kind} each) plus a factual `message`. Check every element's own status. "
						"A missing/invalid param, an unrecognized family, or a NAME COLLISION refuses the WHOLE "
						"call before any chunk is generated (document unchanged) -- reported as a tool error, "
						"not a partial result. Always pass the headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "insert_geometry_scaffold", desc, ObjectProp( "", props, required ) ) );
				}

				// replace_geometry_scaffold (R2, 2026-08-10)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "target", StringProp(
						"The NAME of the standard_object whose geometry to replace -- the OBJECT, not the "
						"geometry chunk." ) );
					props.set( "family", StringProp(
						"One of: displaced_slab, sweep_rail, blended_vessel, sdf_column, blended_chain, "
						"quadruped (alias: creature). (volume_bank is NOT available here -- it emits its own "
						"standard_object.)" ) );
					props.set( "name", StringProp(
						"A fresh, unique prefix for this expansion (letters/digits/underscore/hyphen). Every generated "
						"chunk is named tmpl_<name>_<role>, e.g. tmpl_rail1_rail." ) );
					props.set( "size", NumberProp( "Overall scale, > 0 (for blended_chain: base radius at the FIRST point)." ) );
					props.set( "detail", NumberProp(
						"0..1: displacement amplitude / profile complexity / smin blend tightness / tessellation / "
						"node density, per family.  NOT used by quadruped (omit it there)." ) );
					props.set( "aspect", NumberProp(
						"Elongation, > 0 (1.0 is roughly proportionate; larger stretches the form). Required for "
						"every family EXCEPT blended_chain and quadruped (omit it for those two)." ) );
					props.set( "points", StringProp(
						"blended_chain ONLY, REQUIRED: 2-6 semicolon-separated \"x y z\" triplets, e.g. "
						"\"0 0 0; 0.5 1.2 -0.3; 1 3 0\" -- the spine path; the first/last node lands exactly on "
						"the first/last triplet." ) );
					props.set( "taper", NumberProp(
						"blended_chain ONLY, REQUIRED: 0..1, end-to-end radius falloff from the first point to the last." ) );
					props.set( "build", StringProp(
						"quadruped ONLY, optional (default \"average\"): \"lean\" / \"average\" / \"stocky\"." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;
					required.push_back( "target" ); required.push_back( "family" ); required.push_back( "name" );
					required.push_back( "size" );
					// `detail` is NOT unconditionally required -- see
					// insert_geometry_scaffold's own identical note; quadruped
					// needs neither `detail` nor `aspect`.
					// replace_geometry_scaffold is Commit-only, the SAME posture
					// as its two scaffold siblings (see
					// kReplaceGeometryScaffoldProposeRefusedNote's doc) -- and,
					// unlike them, an External-authority session cannot stage it
					// either (it is one composite document swap, not a chunk edit
					// an Owner approves card-by-card).
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kReplaceGeometryScaffoldProposeRefusedNote
					                          : std::string() ) + std::string(
						"REPLACE THE FORM of a part already in the scene: expand a geometry family template exactly "
						"as insert_geometry_scaffold does, and rebind an EXISTING object's geometry to it, in ONE "
						"call. Reach for this whenever a rendered shape reads as too plain or the wrong form -- it "
						"costs the same single call a colour tweak costs. `target` names the standard_object (NOT "
						"the geometry chunk -- passing a geometry name is refused with the names of the objects "
						"that use it). The object's position, orientation, scale, material and every other "
						"parameter are PRESERVED byte-for-byte; only `geometry` changes, so placement stays put "
						"across a form change. Families and their per-family required params are IDENTICAL to "
						"insert_geometry_scaffold's (including \"quadruped\"/\"creature\", the self-scaling "
						"skeleton_geometry family), with ONE exception: \"volume_bank\" is not available here "
						"(it emits its own standard_object -- use insert_geometry_scaffold for it). The old "
						"geometry chunk is REMOVED when nothing else references it; when something does, it is "
						"RETAINED and the referrers are named in the result. Chunks left unreferenced one hop "
						"deeper (e.g. the noise source that only fed the old displaced geometry) are REPORTED in "
						"`orphans` for removal with remove_chunks -- never deleted silently. ATOMIC: one head "
						"version bump, one undo step, and on ANY refusal (unknown or ambiguous target, name "
						"collision, a stale baseHeadVersion conflict, a candidate that would not derive, or a "
						"transient busy/in-progress reject) NOTHING changes -- check `status`: \"applied\" is "
						"the only outcome where anything landed. The ONE exception is \"diagnosed\": the "
						"Document WAS mutated (the new geometry landed and the object's slot was rebound) but "
						"the re-derive still emitted diagnostics, so `previousGeometry`/`orphans` describe "
						"something real, not a discarded plan -- look at the log before touching this part "
						"again. Returns {applied,total,results:[...],status,retriable,headVersion,target,"
						"geometry:{name,kind},previousGeometry:{name,kind,removed,referrers},orphans,message} "
						"-- every `results` element carries the SAME verdict, because the call is ONE mutation, "
						"not a batch. Always pass the headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "replace_geometry_scaffold", desc, ObjectProp( "", props, required ) ) );
				}

				// collapse_to_instances (88 step 2, 2026-08-19) -- the VERB half of design-note
				// condition C.  Hand-authored HERE and semantically identical to the chat-codec
				// definition in AgentChatCodecs.cpp's kToolDefs (two texts, one verb -- a semantic
				// change to either must land in both).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "target", StringProp(
						"OPTIONAL. The name of ANY ONE standard_object in the run of copies to collapse. Omit it "
						"to take the LARGEST run of hand-authored copies in the document -- which is what a "
						"DESIGN NOTE about repeated copies is pointing at, so the no-argument call is the usual "
						"one." ) );
					props.set( "name", StringProp(
						"OPTIONAL. The name for the instancing chunk. Omit for <source>_array. A grid also mints "
						"<name>_row0 for the remainder of the first row." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;   // NOTHING is required -- the no-argument call is the intended one
					// Commit-only, and for the SAME reason replace_geometry_scaffold is: this
					// verb commits ONE composite whole-document swap, which is no
					// AgentProposalKind an Owner could approve card-by-card, so an
					// External-authority session cannot stage it either.
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kCollapseToInstancesProposeRefusedNote
					                          : std::string() ) + std::string(
						"REWRITE a run of hand-authored copies as ONE instancing chunk. Call this the moment you "
						"notice (or are told) that several standard_objects share one geometry and differ only in "
						"where they sit -- five bottles along a shelf, a grid of books, a row of fence posts. It "
						"keeps the FIRST copy, replaces the others with a `source` + `count_u` chunk whose "
						"`position expr(...)` reproduces exactly the positions they already had, and does the "
						"whole thing in ONE call, ONE headVersion bump and ONE undo step. THE RENDERED SCENE IS "
						"UNCHANGED -- this is a re-expression, not a redesign: nothing moves and nothing "
						"disappears, because `source` COPIES rather than moves or hides (which is why `count_u` "
						"is one LESS than the number of copies -- the kept one is still there). Pass NO ARGUMENTS "
						"to collapse the largest such run. It REFUSES, changing nothing and costing only this "
						"call, whenever it cannot prove the rewrite is exact: copies that are not on a regular "
						"line or grid, copies that differ in orientation/quaternion/scale as well as position, "
						"any copy carrying a `matrix` (which overrides position), or any copy NAMED by another "
						"chunk (a `parent` link, an override_object, a CSG operand -- and a child of the kept "
						"copy would be cloned into every minted copy, since `source` copies a whole SUBTREE). A "
						"refusal is a real answer with the reason in `message`: read it and leave the objects "
						"alone rather than retrying with hand-written chunks. A GRID takes TWO instancing chunks "
						"rather than one, because the kept copy already occupies the first cell and there is no "
						"way to skip a cell. Returns {ok,applied,rawCode,status,retriable,headVersion,message,"
						"source,geometry,collapsed,countU,countV,instanceChunks,removedObjects}; a PRE-COMMIT "
						"refusal is ok=false with an EMPTY status, so branch on `applied`. Always pass the "
						"headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "collapse_to_instances", desc, ObjectProp( "", props, required ) ) );
				}

				// vary_material (88 S5, 2026-08-20) -- the VERB half of design-note
				// condition D.  Hand-authored HERE and semantically identical to the
				// chat-codec definition in AgentChatCodecs.cpp's kToolDefs (two texts,
				// one verb -- a semantic change to either must land in both).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "material", StringProp(
						"OPTIONAL. The name of the material to vary. Omit it to take the MOST PROMINENT "
						"material whose microsurface is still a bare number -- which is what a DESIGN NOTE "
						"about constant microsurface is pointing at, so the no-argument call is the usual "
						"one. Mutually exclusive with `all`." ) );
					props.set( "all", BoolProp(
						"OPTIONAL, default false. Materials-realism item 2: fix EVERY currently-flagged "
						"material in this ONE call instead of the most prominent one -- the coverage-per-"
						"call fix for a scene with many flagged materials (a DESIGN NOTE reporting \"N of M "
						"materials vary\" is exactly when this is the right call). Applies the SAME per-"
						"material idiom as the single-material form, most-referenced-first, capped at 24 "
						"per call; the response's `remaining` count says how many are left -- call again "
						"with `all:true` to continue. Mutually exclusive with `material`." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;   // NOTHING is required -- the no-argument call is the intended one
					// Commit-only, and for the SAME reason collapse_to_instances is:
					// this verb commits ONE composite whole-document swap, which is no
					// AgentProposalKind an Owner could approve card-by-card, so an
					// External-authority session cannot stage it either.
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kVaryMaterialProposeRefusedNote
					                          : std::string() ) + std::string(
						"MAKE ONE MATERIAL'S ROUGHNESS VARY ACROSS THE SURFACE, in one call. Call this the "
						"moment you notice (or are told) that a scene's materials all carry a bare number in "
						"their microsurface slot -- `roughness 0.3`, `alphax 0.1`, `facets 0.05`. Real "
						"surfaces are not uniformly polished, and a scene where every roughness is one "
						"constant reads as untextured geometry no matter how good the lighting is. It adds "
						"ONE `scalar_painter { expression ... }` chunk holding an fbm wear field BANDED "
						"AROUND THE NUMBER THAT IS ALREADY THERE (roughly 0.7x .. 1.4x of it, or 0.7x .. 1.15x "
						"once that number is already above 1, so the band always keeps headroom) and rebinds the "
						"material's roughness slot(s) to it -- ONE headVersion bump, ONE undo step. The "
						"material stays the material you authored: only the microsurface stops being flat. "
						"Pass NO ARGUMENTS to take the most prominent qualifying material. Pass `material` to "
						"name a different one, or `all:true` to fix EVERY currently-flagged material in ONE "
						"call (capped at 24; the response names how many remain -- call again to continue). "
						"Every knob it writes is a named `param` carrying min/max/step/"
						"label (rough_lo, rough_hi, field_scale, field_contrast) plus a `seed`, so retuning it "
						"afterwards is one propose_patch on a named line rather than an edit to expression "
						"text -- and that is the idiom to COPY when you author varying scalars by hand. It "
						"REFUSES, changing nothing and costing only this call, when no material's microsurface "
						"is a readable constant (already varying, absent, a per-channel triple, or a "
						"deliberate mirror-specular zero). Roughness only -- it never repaints colour. Returns "
						"{ok,applied,rawCode,status,retriable,headVersion,message,material,materialKind,"
						"painter,slots,previousRoughness,qualifying,objects} for the single-material form, or "
						"{ok,qualifying,applied,refused,remaining,message,perMaterial} for `all:true`. A "
						"PRE-COMMIT refusal is ok=false with an EMPTY status, so branch on `applied`. Always "
						"pass the headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "vary_material", desc, ObjectProp( "", props, required ) ) );
				}

				// fix_blend_scale (cat plan item 1, 2026-08-25) -- the VERB half of
				// design-note condition J (the blend-scale law).  Hand-authored HERE
				// and semantically identical to the chat-codec definition in
				// AgentChatCodecs.cpp's kToolDefs (two texts, one verb -- a semantic
				// change to either must land in both).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "target", StringProp(
						"OPTIONAL. The name of one sdf_geometry chunk to scope the fix to. Omit it to fix "
						"every offending joint in the whole document -- which is what a DESIGN NOTE about a "
						"blend-scale joint is pointing at, so the no-argument call is the usual one." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;   // NOTHING is required -- the no-argument call is the intended one
					// Commit-only, and for the SAME reason vary_material is: this
					// verb commits ONE composite whole-document swap, which is no
					// AgentProposalKind an Owner could approve card-by-card, so an
					// External-authority session cannot stage it either.
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kFixBlendScaleProposeRefusedNote
					                          : std::string() ) + std::string(
						"CLAMP AN SDF `smin` BLEND THAT IS TOO WIDE, in one call. Call this the moment you "
						"notice (or are told) that an sdf_geometry joint's blend radius (k) is comparable to "
						"the size of the part it joins -- a wide k dissolves a small feature (a limb, an ear, "
						"a fin) into its neighbour instead of blending it. It finds EVERY offending smin joint "
						"in scope (the SAME scan a DESIGN NOTE about a blend-scale joint reads) and rewrites "
						"just its `k` value down to the safe bound for that joint, leaving position/"
						"orientation/scale/shape untouched -- ONE headVersion bump, ONE undo step, no matter "
						"how many joints it fixes. Pass NO ARGUMENTS to fix every offending joint in the whole "
						"document. Pass `target` (the name of one sdf_geometry chunk) to scope the fix to just "
						"that chunk. It REFUSES, changing nothing and costing only this call, when no joint in "
						"scope is currently offending (a clean, honest \"nothing to fix\"). NOTE: if the "
						"response names a proportion problem on a joint (the part is much smaller than what it "
						"joins), narrowing k alone will not make that part readable -- the part itself needs "
						"enlarging toward proportion, or the body needs rebuilding with skeleton_geometry; this "
						"verb still clamps that joint's k (it is not wrong to do), it just cannot fix size on "
						"its own. Returns {ok,applied,rawCode,status,retriable,headVersion,message,"
						"offendersFound,fixed,remaining,perJoint}. A PRE-COMMIT refusal is ok=false with an "
						"EMPTY status, so branch on `applied`. Always pass the headVersion you last read as "
						"baseHeadVersion." );
					tools.push_back( MakeTool( "fix_blend_scale", desc, ObjectProp( "", props, required ) ) );
				}

				// add_wear (GEOMETRY_SHADING_SIGNALS sec 11 / sec 13 Phase 4,
				// 2026-08-30) -- the VERB half of design-note condition L.
				// Hand-authored HERE and semantically identical to the chat-codec
				// definition in AgentChatCodecs.cpp's kToolDefs (two texts, one
				// verb -- a semantic change to either must land in both).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "material", StringProp(
						"OPTIONAL. The name of the material to wear. Omit it to take the MOST PROMINENT "
						"material that is still one flat colour on curved geometry -- which is what a "
						"DESIGN NOTE about unworn materials is pointing at, so the no-argument call is the "
						"usual one." ) );
					props.set( "contact_radius", NumberProp(
						"OPTIONAL, a WORLD LENGTH; default 0 = off. Above 0 this ALSO grimes the CONTACT "
						"SEAM -- where this material's surface comes within that distance of ANOTHER "
						"object -- using proximity(), and it lets a FLAT receiver qualify at all: a plank "
						"lying on a plane, a flange bolted to a box. Those are refused without it, because "
						"curvature alone has nothing to key on there. YOU choose the number from the "
						"scene's own feature sizes and units: 0.002 is two millimetres in a metre-scale "
						"scene, which suits a nail resting on a board; a 2 cm radius (0.02) suits a bench "
						"foot on a floor. Too large and the seam becomes a wash." ) );
					props.set( "contact_grime", NumberProp(
						"OPTIONAL, 0..1, default 0.5. How strongly the contact seam grimes, relative to "
						"the curvature crevices. Only read when contact_radius > 0." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;   // NOTHING is required -- the no-argument call is the intended one
					// Commit-only, and for the SAME reason vary_material is: this
					// verb commits ONE composite whole-document swap, which is no
					// AgentProposalKind an Owner could approve card-by-card, so an
					// External-authority session cannot stage it either.
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kAddWearProposeRefusedNote
					                          : std::string() ) + std::string(
						"WEAR ONE MATERIAL ALONG ITS OWN FORM -- edges rubbed, crevices grimed -- in one "
						"call. Call this the moment a surface is meant to read as USED: weathered, "
						"tarnished, aged, dusty, chipped, mossy, salt-crusted, or simply not factory-new. "
						"The failure it exists to prevent is a mask built from a WORLD AXIS: a `P.z` "
						"threshold paints a band of dirt at a fixed altitude no matter what the object's "
						"shape is, and reads as a stripe. Real wear follows CURVATURE -- `curv` is positive "
						"on a convex edge, negative in a concave crease, 0 on a flat -- and that is what "
						"this writes. It adds ONE `expression_painter` whose edge mask is "
						"`clamp(curv*k + noise, 0, 1)` and whose crevice mask is "
						"`clamp(-curv*k + noise, 0, 1)` deepened by `occlusion()` (inert on legacy "
						"`rawmesh_geometry`, whose non-indexed loader publishes no occlusion signal -- the "
						"curv half still works there), mixes a lightened "
						"edge tint and a darkened patina tint BANDED AROUND THE COLOUR THAT IS ALREADY "
						"THERE (both tints derived from that colour, so this suits wood, stone and painted "
						"steel as much as bronze), and rebinds the material's colour slot to it. Where the "
						"material also carries a constant roughness it adds a SECOND chunk reading the SAME "
						"masks -- polished on the rubbed edges, rougher in the crevices -- so the two "
						"agree. ONE headVersion bump, ONE undo step. Pass NO ARGUMENTS to take the most "
						"prominent qualifying material. Pass `material` to name a different one. Every knob "
						"is a named `param` carrying min/max/step/label (edge_wear, crevice_grime, "
						"cavity_gain, breakup_amp, base_r/g/b and the tint knobs) plus a `seed`, so "
						"retuning it is one propose_patch on a named line -- and that is the idiom to COPY "
						"when you author wear by hand. It REFUSES, changing nothing and costing only this "
						"call, when no material is a readable flat colour, when the material is already "
						"worn (its slots already read curv/occlusion), when every object bound to it "
						"sits on planar geometry, where `curv` is 0 everywhere and the mask would "
						"render the flat colour it started from, or when it collides with `add_wetness`'s own "
						"composition (a WET material's colour slot is already bound to an expression_painter, "
						"never a plain uniformcolor_painter -- the two verbs cannot currently be combined on "
						"one material; whichever ran first locks the other out). THE FLAT-RECEIVER REFUSAL "
						"IS LIFTED BY `contact_radius`: with it set, a material whose every object sits on "
						"planar geometry becomes a candidate, and the body it gets is the CONTACT "
						"recipe -- proximity() alone, no curv and no occlusion, since neither would say "
						"anything on a flat face. Returns {ok,applied,rawCode,status,"
						"retriable,headVersion,message,material,materialKind,colorSlot,painter,roughPainter,"
						"roughSlots,previousRoughness,baseColor,geometry,qualifying,objects}. A PRE-COMMIT "
						"refusal is ok=false with an EMPTY status, so branch on `applied`. Always pass the "
						"headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "add_wear", desc, ObjectProp( "", props, required ) ) );
				}

				// add_wetness (WETNESS_COAT_DESIGN sec 6/13, 2026-08-31) -- the
				// VERB half of design-note condition P.  Hand-authored HERE and
				// semantically identical to the chat-codec definition in
				// AgentChatCodecs.cpp's kToolDefs (two texts, one verb -- a
				// semantic change to either must land in both).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "material", StringProp(
						"OPTIONAL. The name of the material to make wet. Omit it to take the MOST "
						"PROMINENT non-metallic material that is still a flat, readable colour on a bound "
						"object -- which is what a DESIGN NOTE about a dry rain scene is pointing at, so the "
						"no-argument call is the usual one. Name a METALLIC material explicitly to give it "
						"the coat/gloss only (no darkening -- a wet metal has no subsurface to darken)." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;   // NOTHING is required -- the no-argument call is the intended one
					// Commit-only, and for the SAME reason add_wear is: this
					// verb commits ONE composite whole-document swap, which is
					// no AgentProposalKind an Owner could approve card-by-card,
					// so an External-authority session cannot stage it either.
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kAddWetnessProposeRefusedNote
					                          : std::string() ) + std::string(
						"MAKE ONE MATERIAL WET -- darkened/saturated reflectance in the damp, a coat/gloss "
						"where it pools -- in one call. Call this the moment a surface is meant to read RAIN-"
						"SLICKED, DAMP, or STANDING IN WATER: a wet street, a rained-on wall, a damp cave "
						"floor. The physics: wetting a porous substrate darkens and saturates it (index-"
						"matching plus internal-reflection recycling at the water/air interface -- Lekner & "
						"Dorf 1988), and only WATER DEEP ENOUGH TO POOL lies flat and mirror-smooth -- a "
						"merely-damp film still shows the substrate's own relief, sharpened but not mirrored. "
						"This writes a shared `damp`/`wet` mask pair (`damp` drives darkening; `wet = "
						"clamp(damp*film_amount, 0, damp)` drives the coat, so `wet` can never exceed `damp` "
						"by construction) keyed on `curv` (dry ridges), `occlusion()` (pooling cavities, "
						"gated by an up-facing term so water never pools on ceilings) and `fbm` (breakup). A "
						"Lambertian base is WRAPPED, not rewritten: the original chunk is left byte-for-byte "
						"untouched, a new `coated_material` chunk is minted (`base` naming the original, "
						"`coat_weight` = coat coverage under `wet`, `coat_roughness` = a GGX gloss keyed on "
						"POOLING so damp-but-unpooled regions stay broad-lobed rather than instantly mirror-"
						"flat), and every bound object's `material` reference is moved to the new chunk. There "
						"is no separate darkening painter on this branch -- `coated_material`'s own layered "
						"transport performs the recycling-driven darkening, so a `pow(base,k)` painter on top "
						"would double-count it. A GGX/PBR base is left as its own kind and modulated IN PLACE (reflectance "
						"darkened the same way; roughness driven toward a wet floor under `wet` -- an "
						"approximation of a film, not a real second layer, so it sharpens the base's OWN "
						"tinted lobe and can flatten an authored anisotropy where it bites). An Oren-Nayar "
						"base gets DARKENING ONLY, no coat (its retroreflective lobe has no film analogue). The "
						"gravity gate (keeps pooling off ceilings/undersides) assumes +Y UP -- "
						"`dot(N, vec3(0,1,0))` in the emitted `up_facing`/`gravity` lines -- a Z-up scene "
						"needs that axis vector hand-edited. A "
						"single `dryness` param sweeps the whole thing back to bone-dry. ONE headVersion "
						"bump, ONE undo step. Pass NO ARGUMENTS to take the most prominent qualifying "
						"material. Pass `material` to name a different one, including a metallic material "
						"(coat/gloss only). Every knob is a named `param` carrying min/max/step/label "
						"(dryness, base_wetness, pool_gain, ridge_shed, gravity_bias, film_amount, "
						"film_gloss_lo, breakup_amp/scale, plus the darkening `k`/`base_r/g/b` where "
						"present) plus a `seed`, so retuning it is one propose_patch on a named line. It "
						"REFUSES, changing nothing and costing only this call, when nothing qualifies, when "
						"the material is already wet, when its colour is a painter this cannot classify as "
						"either a flat constant or a genuinely textured/procedural field (a blackbody/"
						"spectral painter, a non-default `colorspace`, or an unresolvable reference -- there "
						"is no base to darken from), or when it collides with `add_wear`'s own composition on a "
						"NON-Lambertian material (GGX/PBR/Oren-Nayar's in-place darkening needs the SAME colour "
						"slot `add_wear` already rewrote, so those kinds cannot currently be combined with "
						"`add_wear` -- each verb's refusal names the other). A `lambertian_material` `add_wear` "
						"already wore IS combinable: this verb's coat-WRAP branch never reads or rewrites the "
						"substrate's own colour slot at all, so calling `add_wetness` on an already-worn "
						"Lambertian wraps the worn result in a new `coated_material` -- wet grime settling over "
						"a worn surface. The reverse order (this verb first, then `add_wear` on the same "
						"material) still refuses; `add_wear` names the reason. "
						"A TEXTURED/PROCEDURAL albedo (a png_painter, a checker_painter, a plain "
						"expression_painter not already worn) now darkens PER-TEXEL via the expression VM's "
						"sample(name) builtin (DL-25) instead of being refused -- `reflectancePainter`'s "
						"expression reads `sample(<the substrate>)` in a `def` instead of copying out three "
						"literal `base_r/g/b` constants; `texturedAlbedo` in the result says which happened. "
						"Returns {ok,applied,rawCode,status,retriable,headVersion,message,material,"
						"materialKind,wrappedInCoat,coatedMaterial,coatWeightPainter,coatRoughnessPainter,"
						"rebindObjectCount,reflectanceSlot,reflectancePainter,texturedAlbedo,scatteringSlots,"
						"scatteringPainters,baseColor (OMITTED when texturedAlbedo is true, or on a "
						"metallic-named material: neither has a literal base triple, and the darkening "
						"samples the substrate instead),geometry,geometryUniform,"
						"isMetallic,isOrenNayar,qualifying,objects}. A PRE-COMMIT refusal is ok=false with "
						"an EMPTY status, so branch on `applied`. Always pass the headVersion you last read "
						"as baseHeadVersion." );
					tools.push_back( MakeTool( "add_wetness", desc, ObjectProp( "", props, required ) ) );
				}

				// make_fabric (CLOTH_FABRIC_DESIGN 9.7, 2026-09-02).
				// Hand-authored HERE and semantically identical to the
				// chat-codec definition in AgentChatCodecs.cpp's kToolDefs
				// (two texts, one verb -- a semantic change to either must
				// land in both).
				//
				// TWO DELIBERATE DEVIATIONS from the two verbs above, both
				// from 9.7: this is the FIRST verb carrying an ENUM-typed
				// argument (a closed value list surfaces in the schema and
				// constrains the model toward a preset that exists, where a
				// free string invites "crushed burgundy velour" and a
				// refusal), and it MINTS a substrate rather than performing
				// add_wetness's pure wrap (9.3: a preset cannot configure the
				// substrate, so wrapping a Lambertian in `fabric satin` is
				// chalk with a faint sheen).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "material", StringProp(
						"OPTIONAL. The name of the material to convert into cloth. Omit it to take the "
						"MOST PROMINENT convertible material bound to an object -- the no-argument call is "
						"the intended one." ) );
					{
						// The ENUM, read off AgentSession's published array
						// rather than restated here -- kBuildPlanConstructionValues'
						// anti-drift arrangement.  9.7's rule is that the
						// verb's list and the chunk's list must not diverge,
						// since the argument seeds the chunk's slot.
						JsonValue fab = StringProp( "" );
						JsonValue vals = JsonValue::MakeArray();
						for( std::size_t i = 0; i < AgentSession::kMakeFabricPresetCount; ++i )
							vals.push_back( JsonValue::MakeString( AgentSession::kMakeFabricPresetValues[i] ) );
						fab.set( "enum", vals );
						fab.set( "description", JsonValue::MakeString(
							"OPTIONAL. Which fabric. This picks BOTH the fabric_material's own slots AND "
							"the substrate class and parameters the verb mints -- it is the one place a "
							"preset gets to configure the substrate, because this verb, unlike the chunk, "
							"can create chunks. cotton/linen/wool mint an orennayar_material (sigma 0.4 / "
							"0.5 / 0.6); denim/silk/satin mint a `weave_material` -- the structured "
							"two-thread-family cloth BSDF -- carrying that fabric's own draft (denim a 3/1 "
							"twill wale, silk and satin a 5-harness satin float), because for those three "
							"the PATTERN is the fabric and a single anisotropic lobe cannot make one; "
							"velvet mints a lambertian_material and no direction at all (it is a pile, not "
							"a weave). Omit it to infer the fabric from the object's own name where that "
							"is unambiguous (`denim_jacket` -> denim; `cushion` names no fabric, so it "
							"falls back to cotton and the message SAYS so). `custom` is "
							"deliberately absent: it has no recommended substrate to mint." ) );
						props.set( "fabric", fab );
					}
					// Round 9 (reviewer P2.4): OPTIONAL, and it only has
					// somewhere to land on the MINT half of the weave
					// branch (denim/silk/satin, no reused weave base) --
					// see AgentSession::MakeFabric's own doc for the three
					// refusals that guard it.
					props.set( "weft_color", StringProp(
						"OPTIONAL, and only meaningful when this call MINTS a weave_material substrate "
						"(the denim/silk/satin presets, and only when the bound base is not already one). "
						"`\"match\"` binds the minted substrate's `weft_color` to the SAME painter "
						"`warp_color` just took, for a single uniform dye across both thread families "
						"instead of the preset's own two-tone weft. Otherwise, name an existing painter "
						"chunk in this document to bind THAT painter instead. Omit it entirely to leave "
						"`weft_color` unwritten, so the chunk seeds it from the preset's own weft dye -- "
						"the no-argument path, unchanged. Refused, changing nothing, when the preset does "
						"not mint a weave (cotton/linen/wool/velvet); when the bound base is already a "
						"weave_material and is therefore REUSED rather than minted (set `weft_color` on "
						"that existing chunk directly instead); or when the named value is neither "
						"`match` nor an existing painter chunk." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;   // NOTHING is required -- the no-argument call is the intended one
					// Commit-only, and for the SAME reason add_wetness is:
					// one composite whole-document swap is no
					// AgentProposalKind an Owner could approve card-by-card.
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kMakeFabricProposeRefusedNote
					                          : std::string() ) + std::string(
						"TURN ONE MATERIAL INTO CLOTH in one call. Call this the moment a surface is meant "
						"to read as FABRIC: a cushion, a curtain, a jacket, upholstery, a tablecloth, a "
						"banner, bedding. What makes cloth look like cloth is a SHEEN LOBE -- a bright "
						"grazing halo at the silhouette, from light scattering off the fuzz and the fibre "
						"ends -- sitting over a substrate whose own highlight follows the WEAVE. A plain "
						"lambertian_material with a cloth-coloured albedo has neither, and reads as "
						"painted cardboard no matter how good the colour is. This writes the whole "
						"composition: a `fabric_material` (an energy-compensated Charlie sheen over a "
						"restricted substrate -- it SUBTRACTS the sheen's energy from the base, so a white "
						"fabric never returns more light than it receives at grazing) wrapping a substrate "
						"of the class the preset was calibrated for. WHEN THE BOUND BASE IS NOT THAT "
						"CLASS IT MINTS ONE, re-homing the colour painter that is already there so your "
						"dye, texture or expression graph survives the conversion untouched. That mint is "
						"the point: a preset CANNOT configure a substrate it merely references, so "
						"wrapping a Lambertian in `fabric satin` gives chalk with a faint sheen -- the "
						"tight, directional, anisotropic highlight that IS satin lives in the substrate. A "
						"minted ggx substrate also gets `fresnel_mode schlick_f0` and an `rs` bound to a "
						"0.04 dielectric-F0 painter this call mints too, because `rs` resolves BY NAME and "
						"an unset one is the BLACK `none` painter under conductor Fresnel -- i.e. no "
						"highlight at all, the single most likely way to hand-author a silent black "
						"satin. For the anisotropic presets it also mints a `weave_rotation` "
						"scalar_painter at a constant 0: a no-op today, but the SLOT is then wired, so "
						"making the twill wale or the satin float direction follow the yarn (including "
						"across a seam) is one propose_patch. `sheen_color` and `sheen_roughness` are "
						"left unwritten on purpose so the chunk seeds them from the same preset table. "
						"THE ORIGINAL CHUNK IS NEVER EDITED -- but after a mint NOTHING REFERENCES IT ANY "
						"MORE (every bound object moved to the wrapper), which the result reports as "
						"`originalNowUnreferenced`; when the base already matches the preset's class it "
						"does the pure wrap instead and says so. ONE headVersion bump, ONE undo step. "
						"Pass NO ARGUMENTS to take the most prominent convertible material and infer the "
						"fabric from the object's own name. It REFUSES, changing nothing and costing only "
						"this call, when nothing qualifies; when the material is already a "
						"`fabric_material` (or already the substrate of one); when every bound object is "
						"PLANAR and the preset's look is a tight grazing halo that a constant normal "
						"field cannot show (velvet/satin/silk -- cotton, linen, denim and wool read fine "
						"on a flat); when the base cannot become an allowlisted substrate -- a "
						"dielectric, an emissive/luminaire, a hair material, a BSSRDF/subsurface "
						"material, an existing coated/composite stack, or a material carrying none of "
						"`reflectance`/`base_color`/`rd` to re-home; and when it collides with an "
						"`add_wetness` coat on the same material (wet fabric is a legitimate composition, "
						"but it needs coated_material to accept a fabric substrate, which is a separate "
						"slice); and, when `weft_color` was passed, when the preset does not mint a weave, "
						"when the weave base was REUSED rather than minted, or when the named value is "
						"neither `match` nor an existing painter chunk. Returns "
						"{ok,applied,rawCode,status,retriable,headVersion,message,"
						"material,materialKind,fabricPreset,fabricMaterial,baseMaterial,mintedSubstrate,"
						"mintedSubstrateKind,substrateWasReused,originalNowUnreferenced,weavePainter,"
						"rotationPainter,weftColorPainter,rebindObjectCount,geometry,geometryUniform,"
						"qualifying,objects}. "
						"A PRE-COMMIT refusal is ok=false with an EMPTY status, so branch on `applied`. "
						"Always pass the headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "make_fabric", desc, ObjectProp( "", props, required ) ) );
				}

				// add_fuzz (CLOTH_FABRIC_DESIGN Phase 3, 2026-09-03).
				// Hand-authored HERE and semantically identical to the
				// chat-codec definition in AgentChatCodecs.cpp's kToolDefs
				// (two texts, one verb -- a semantic change to either must
				// land in both).
				//
				// NEVER edits or rebinds the target material or its bound
				// objects -- unlike every verb above, it only ADDS new
				// sibling chunks (a hair_geometry/hair_material/
				// standard_object triad per bound object).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "material", StringProp(
						"OPTIONAL. The name of the fabric_material or weave_material to grow a fuzz shell "
						"over. Omit it to take the MOST PROMINENT fabric_material/weave_material bound to "
						"an object -- the no-argument call is the intended one. Name a plain diffuse "
						"material (orennayar_material / lambertian_material) explicitly to fuzz it too -- "
						"a bare call never reaches one on its own." ) );
					{
						JsonValue amt = StringProp( "" );
						JsonValue vals = JsonValue::MakeArray();
						for( std::size_t i = 0; i < AgentSession::kAddFuzzAmountCount; ++i )
							vals.push_back( JsonValue::MakeString( AgentSession::kAddFuzzAmountValues[i] ) );
						amt.set( "enum", vals );
						amt.set( "description", JsonValue::MakeString(
							"OPTIONAL. How dense/long the fuzz shell is. `medium` (the default) reproduces "
							"the Phase 3 evaluation's own tuned recipe unscaled; `light` is half the density "
							"and shorter/thinner strands; `heavy` is double the density and longer/thicker "
							"strands. All three scale with the target object's own bounding box, so the same "
							"`amount` looks the same fuzz on a small object and a large one." ) );
						props.set( "amount", amt );
					}
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required;   // NOTHING is required -- the no-argument call is the intended one
					// Commit-only, and for the SAME reason make_fabric is:
					// one composite whole-document swap is no
					// AgentProposalKind an Owner could approve card-by-card.
					const std::string desc = ( readOnly ? kAutonomyReadNote
					                          : proposeOnly ? kAddFuzzProposeRefusedNote
					                          : std::string() ) + std::string(
						"GROW A SILHOUETTE FUZZ SHELL over a fabric -- a sparse hair_geometry/hair_material "
						"pair added alongside a fabric_material/weave_material's own object(s), giving the "
						"silhouette a fibrous fringe no BSDF term can produce (the fringe extends PAST the "
						"analytic edge; measured 3.7 px extension and 14.6x more edge non-monotonicity than "
						"the bare material). Call this the moment a fabric's edge should read as fuzzy rather "
						"than a mathematically perfect curve: a wool throw, a felted cushion, a chenille "
						"blanket, anything whose fibre ends should be visible at the silhouette. This ADDS "
						"chunks; it NEVER edits or rebinds the target material or its bound objects. For "
						"EVERY object bound to the picked material it mints a hair_geometry (`<obj>_fuzz`) "
						"grown on that object's own geometry, a hair_material (`<obj>_fuzz_material`) whose "
						"`color` is the fabric's own dye copied VERBATIM (name or inline literal alike, "
						"never re-resolved), and a standard_object (`<obj>_fuzz_object`) binding the two "
						"with `parent <obj>` and no transform of its own, so it exactly tracks the target's "
						"placement including any LATER edit to it. Density/length/width scale with each "
						"object's own live bounding box off a tuned baseline recipe, so `amount` looks "
						"consistent across differently-sized objects. `segments`/`base_detail`/`frizz` stay "
						"at the tuned recipe's constants regardless of `amount`; no comb/clump/gravity/curl "
						"is written -- the cheapest groom that measurably produces the fringe. It REFUSES, "
						"changing nothing and costing only this call, when nothing qualifies (no fabric/"
						"weave material bound to an object, and no explicitly-named diffuse either); when a "
						"`<obj>_fuzz`/`<obj>_fuzz_material`/`<obj>_fuzz_object` name already exists for a "
						"bound object (an existing fuzz shell); when a bound object's own geometry cannot "
						"host a groom (an infiniteplane_geometry, another hair_geometry, or no resolvable "
						"geometry); or when the picked material resolves to the `silk` or `satin` fabric "
						"preset (their tight, glossy structural sheen reads wrong with a fibrous fringe). A "
						"scene with fewer than two non-ambient lights is NOT refused -- the message WARNS instead, "
						"because the shell mints correctly either way and only its LOOK needs a rim/back "
						"light to glow rather than read dark. Returns {ok,applied,rawCode,status,retriable,"
						"headVersion,message,material,materialKind,amount,fuzzGeometry,fuzzMaterial,"
						"fuzzObject,strandCount,mintedObjectCount,boundObjects,qualifying}. A PRE-COMMIT "
						"refusal is ok=false with an EMPTY status, so branch on `applied`. Always pass the "
						"headVersion you last read as baseHeadVersion." );
					tools.push_back( MakeTool( "add_fuzz", desc, ObjectProp( "", props, required ) ) );
				}

				// remove_chunk
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "target", StringProp( "The bare NAME of the chunk to remove." ) );
					props.set( "kind",   StringProp( "OPTIONAL chunk KIND keyword to disambiguate a cross-category name clash (same resolution rules as propose_patch's `kind`)." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required; required.push_back( "target" );
					const std::string desc = ( readOnly ? kAutonomyReadNote : proposeOnly ? kAutonomyProposeNote : std::string() ) + std::string(
						"Remove the chunk resolved by bare name (+ optional kind) from the scene "
						"document via a trivia-preserving erase. REQUIRES a scene to be loaded. "
						"Same result gating as propose_patch (including the \"staged\" status -- see "
						"propose_patch's description), plus the removed chunk's `name`/`kind` echo. "
						"An unknown target is rejected; an ambiguous name is rejected with a "
						"disambiguation hint; a target still REFERENCED by another chunk fails the "
						"dry-run and is rejected with the diagnostic (document left byte-identical). "
						"A REJECTED remove may carry `issues`: [{param,value,reason,suggestions:[...]}] "
						"-- the SAME shape propose_patch/insert_chunk return. The one reason remove_chunk "
						"produces is \"still_referenced\": `value` is the target's own name and "
						"`suggestions` NAMES every chunk the reference graph found still referencing it "
						"(edit or remove those first, then retry). An EMPTY or ABSENT `issues` on a "
						"rejection does NOT mean the target was unreferenced -- it means either the "
						"remaining document fails to derive for the OTHER reason (order, not "
						"reference), or a DYNAMIC reference (e.g. a timeline naming this entity) this "
						"static pass cannot see; `message` still carries the engine's own hedged "
						"diagnostic in that case." );
					tools.push_back( MakeTool( "remove_chunk", desc, ObjectProp( "", props, required ) ) );
				}

				// remove_chunks (R1a, 2026-08-09) -- the ATOMIC batch form.  This description is
				// hand-authored HERE and must stay semantically identical to the chat-codec tool
				// definition in AgentChatCodecs.cpp's kToolDefs (the two texts are separate by design --
				// this one is MCP-facing -- but they describe ONE verb, so a semantic change to either
				// must land in both).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "targets", StringArrayProp( "The bare NAMES of the chunks to remove, 1 or more. Order does not matter -- chunks that reference each other WITHIN the batch are removed together regardless of listed order." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required; required.push_back( "targets" );
					const std::string desc = ( readOnly ? kAutonomyReadNote : proposeOnly ? kAutonomyProposeNote : std::string() ) + std::string(
						"Remove SEVERAL chunks in ONE call, ATOMICALLY. Prefer ONE remove_chunks call over "
						"repeated remove_chunk calls whenever you delete more than one chunk: each separate "
						"remove_chunk costs a full round-trip and a separate undo step, while one "
						"remove_chunks call is one round-trip, ONE headVersion bump, and ONE undo step. "
						"REQUIRES a scene to be loaded. ALL-OR-NOTHING -- unlike insert_chunks, which applies "
						"what it can: if ANY target fails (unknown name, ambiguous name, or still referenced "
						"from outside the batch) then NOTHING is removed and the head is byte-identical, so "
						"you fix the one offender and resend. A chunk referenced ONLY by other chunks IN THE "
						"SAME BATCH is removable, in ANY order -- list a painter and the material that uses it "
						"together and both go; there is no need to order the list by dependency. "
						"\"still_referenced\" is therefore reported only for referrers OUTSIDE the batch, and "
						"`suggestions` NAMES them. Duplicate names are deduped, not refused: the chunk is "
						"removed once and `note` says which names were listed more than once. There is NO "
						"per-target `kind` -- targets are bare names only; for an ambiguous name, or the "
						"sole-unnamed-camera case, use the singular remove_chunk with `kind` for that one "
						"chunk. Same result gating as propose_patch (including the \"staged\" status -- an "
						"External-authority session stages the WHOLE batch as ONE proposal, never N). The "
						"result carries `applied` (a BOOL -- all or nothing), `removed`/`total`, an optional "
						"`note`, and `results`: one entry per UNIQUE target in first-occurrence order (match "
						"by `name`, not index), each with the same {param,value,reason,suggestions} `issues` "
						"shape remove_chunk returns, localizing exactly which target blocked the batch." );
					tools.push_back( MakeTool( "remove_chunks", desc, ObjectProp( "", props, required ) ) );
				}

				// render
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "samples", NumberProp( "OPTIONAL sample-count override, CLAMPED to [1,16] -- an agent-surface cap (out-of-range values are clamped, not rejected; see this tool's own description). Omit for the scene-authored sample count, UNLESS that count exceeds 16, in which case it is likewise capped to 16 (check the result's `agentRenderCap.samplesCapped` / `effectiveSamples`). Only honoured by rasterizers that support a sample-count override (the pixel-based family: PT, spectral PT, BDPT, VCM) -- see the result's `samplesOverridden`/`effectiveSamples` fields; on an unsupported rasterizer (MLT, photon-map-only, Auto's outer wrapper) the override -- or the implicit cap when none was requested -- is honestly reported as NOT applied, never silently ignored." ) );
					props.set( "width",  NumberProp( "OPTIONAL transient film-width override in pixels, CLAMPED to [16,256] -- an agent-surface cap (see this tool's own description). Must be paired with `height` -- supplying only one is ignored (ambiguous aspect ratio), not applied. Omitting BOTH renders at the scene's own aspect ratio scaled to fit the 256px cap, never the full authored resolution -- check `previewWidth`/`previewHeight` or `agentRenderCap.filmWidth`/`filmHeight` for the actual/uncapped dims. NEVER mutates the scene document; restored after the render." ) );
					props.set( "height", NumberProp( "OPTIONAL transient film-height override in pixels, CLAMPED to [16,256] -- an agent-surface cap (see this tool's own description). Must be paired with `width`." ) );
					props.set( "camera", CameraOverrideSchema() );
					props.set( "pinned", BoolProp( "OPTIONAL, default false. When true, this render cannot be silently superseded by a later render submission while it is in flight (it still responds to an explicit cancel or teardown) -- meaningful only against a live in-app GUI session's controller; has no effect in headless `rise --agent-stdio`." ) );
					props.set( "quality", StringProp( "OPTIONAL, \"draft\" or \"production\" (default \"production\" -- today's exact behaviour). \"draft\" renders through a wholly SEPARATE, cheap studio-preview pipeline (the SAME fixed preview shader the GUI's live interactive editor uses) that IGNORES the scene's authored LIGHTING entirely -- a fixed synthetic studio rig (three hardcoded key/fill/top lights) stands in for it, with no shadows and no GI, so lighting, exposure, and colour balance are NOT representative. It DOES shade each hit with the material's own BSDF -- full colour/roughness response evaluated under that fixed rig, times a geometry-only ambient-occlusion term, plus a fixed view-angle rim highlight (studio-lit BSDF x AO + rim) -- so an expression-driven painter -- including one that queries `proximity`/`occlusion` -- DOES run, and any relief/bump/normal modifier on the object DOES apply to the shading normal. It does NOT show emission (a directly-visible emitter is hidden to background), transmission/refraction, or subsurface scattering -- those material kinds are only used to shrink the AO weight, never traced. Composition and camera framing are representative. NEVER judge lighting/exposure/shadows/GI, or a material's emission/transmission/subsurface behaviour, from a draft image -- use quality:\"production\" (or read_viewport) for that; coarse colour/roughness/texture CAN be judged from it. A draft render CAPS samples at 4 regardless of the requested `samples` value. Check the result's `renderMode` field (\"production\"/\"draft\") to see which pipeline actually ran -- `integrator` always names the head's active PRODUCTION rasterizer regardless of `quality`, so it is NOT the field to check for this." ) );
					props.set( "mode", StringProp( std::string(
						"OPTIONAL, \"beauty\" (default), \"objectmap\", or one of the view-mode names below. "
						"\"objectmap\" renders a flat per-object IDENTITY segmentation -- each scene object painted a distinct high-contrast colour, no lighting/materials -- and adds a `legend` array of {name,colorHex,pixelCount} to the result. Use it to reason about WHICH object is at WHICH pixel and how much of the frame each covers (occlusion, placement, framing). IMPORTANT: read the objectmap image at NATIVE size -- do NOT pass read_image's maxEdge, since box-downscaling blends the identity colours and corrupts colorHex matching. "
						"The view-mode names (no `legend`, unlike objectmap): " ) + DescribeViewModes() + std::string(
						". Two KINDS of view mode: \"normals\"/\"depth\"/\"facets\"/\"wireframe\" are single-pass FALSE-COLOUR diagnostics (exactly 1 sample/pixel, no scene lighting); \"deep_reflect\"/\"direct\"/\"indirect\"/\"clay_lights\" are REAL production-class path-traced renders (BeautyVariant modes) at a FIXED reduced resolution and a FIXED higher sample count (deep_reflect: quarter-res, 16 spp, 24 bounces -- use it to see what reflections/refractions in glass/metal/water actually resolve to; direct: half-res, 8 spp, direct lighting only, no indirect bounces -- use it to check whether the LIGHTING alone looks right independent of indirect bounce; indirect: half-res, 12 spp, 16 bounces, INDIRECT light only -- the direct/emission contribution at the camera-visible vertex is suppressed, so use it to see what bounce light alone contributes; clay_lights: half-res, 12 spp, 12 bounces, every surface's reflectance substituted for a shared neutral clay material while real lights/GI stay untouched -- use it to check whether the LIGHTING is right independent of materials/texture). `quality` and `samples` are IGNORED under objectmap or ANY view mode (each has a FIXED fidelity, diagnostic or production) -- check the result's `effectiveSamples` field for the actual spp used. Check the result's `renderMode` field to confirm which one actually ran -- it echoes back the exact mode name (e.g. \"normals\", \"deep_reflect\"), distinguishing it from \"objectmap\"/\"draft\"/\"production\". Orthogonal to `quality`: these modes are about geometry/segmentation/transport, draft is about cheap studio shading. Known limitation (wireframe): triangle-mesh edges only -- analytic primitives (sphere/box/SDF) and unmeshed geometry render as dim facet shading with no lines, which is correct behaviour, not a bug. Known limitation (depth): brightness is normalized PER RENDER to the VISIBLE hit-distance range in that frame (auto-calibrated -- a wide shot and a close-up of the same scene use DIFFERENT brightness scales, so never compare depth renders across two different camera framings as if they shared a scale), self-calibrating within a single render call, falling back to the scene's bounding-box diagonal only for a degenerate/empty scene. INSTANCE NAMES (objectmap only): a synthesized legend name (e.g. \"grid[0,1]\" from a `source` chunk carrying count_u/count_v) identifies one repetition in the map but is NOT a CST chunk -- to EDIT it, target the INSTANCING chunk (strip the \"[i,j]\" suffix, e.g. \"grid\"), since propose_patch/remove_chunk on the instance name will fail." ) ) );
					props.set( "xray", BoolProp(
						"OPTIONAL, default FALSE. ONLY meaningful when `mode` is one of the FALSE-COLOUR diagnostics (normals/depth/facets/wireframe) -- when true, resolves the ray THROUGH transmissive (glass-like) surfaces to the first OPAQUE hit, following a STRAIGHT LINE with NO refraction bending (deliberately an x-ray, not an optics simulation), up to 16 surfaces skipped. By default the transmissive surface itself is shown. Pass xray:true to inspect opaque geometry underneath/inside it. If the ray never reaches an opaque surface after 16 skips, the LAST transmissive surface is shown instead of a black hole -- an honest partial answer. Silently IGNORED (honestly noted) under mode:\"beauty\"/\"objectmap\" or any production-transport BeautyVariant view mode (deep_reflect/direct/indirect/clay_lights -- skipping through glass would defeat their whole purpose)." ) );
					props.set( "view", StringProp(
						"OPTIONAL name of a saved viewport bookmark (a live in-app GUI session's Named Views) or, headless, a scene CAMERA name -- renders from that vantage for THIS call only, composing with EVERY `mode` above. Equivalent to transferring the full shared pose (location, lookat, up, Euler orientation, target orientation) plus a pinhole FOV, by name instead of raw numbers -- if both are supplied, `view` wins. PINHOLE-ONLY: the override cannot re-type the active camera, so a view naming a thin-lens/fisheye/orthographic camera FAILS the render (`ok:false`) naming the unsupported type rather than silently rendering with the active camera's optics. An ONB-style active camera that cannot round-trip this pose also fails loudly. An unresolvable name likewise FAILS with the available-name list in `message`. Use this to compare the SAME render mode from several saved angles without re-deriving camera math each time." ) );
					props.set( "zoom", StringProp(
						"Optional name of ONE standard_object to look at CLOSE UP from the SCENE camera's own position: the camera keeps its location, aims at that object and narrows its field of view until the object fills ~85% of the frame (never wider than the scene's own fov; if the object already fills the frame the fov is kept and the result says so). Unlike `isolate`, NOTHING is hidden -- every other object, every light and the environment stay exactly as they are, so you see what a viewer of THIS scene would see of that object, occlusion included, at a size where its material and fine detail (fur, weave, grain, small parts) can actually be judged. Use it when the full frame shows an object too small to judge (a ~20-pixel cat tells you nothing about its fur). Composes with quality and mode. Mutually exclusive with `isolate`, `view` and `camera` (a clean error). Needs a pinhole active camera. On success (ok:true) the result adds a `zoom` object {object, eye, fovDegrees, sceneFovDegrees, keptSceneFov, coverage?, fitBasis}; `coverage` is the fraction of the frame covered by the projected bounds of the object's surface points (an UPPER BOUND on its silhouette); `fitBasis` is surface when the fit used points on the object's real surface, bbox when it fell back to the bounding box. An unknown name, a generator name covering several instances, or a CSG operand FAILS the render (ok:false) with the available names in message. A zoom render carries no inventory, anchor, sceneTarget or tonal fact (its camera is not the scene camera's full frame). Zoom also FAILS (ok:false, no zoom block) when the object is NOT IN VIEW of the scene camera (behind it, or its surface centre more than ~10% past the frame edge -- use isolate or camera for those), when any part of its surface lies on or behind the plane through the camera (the camera is inside or beside it, e.g. a floor or room around the camera), or when its extent is degenerate or unbounded." ) );
					props.set( "isolate", StringProp(
						"OPTIONAL name of ONE standard_object to render BY ITSELF, with the camera AUTO-FRAMED on that object's surface (points on its real geometry; its bounding box only where it has none -- a fixed three-quarter vantage at the distance that fills ~85% of the frame). Every OTHER object is transiently hidden for this one render -- hit by no camera, secondary, or shadow ray -- and nothing is written to the document, the viewport, or the user's camera. Use it to actually LOOK AT a part you just built when it is small, dark, or occluded in the full frame: a 20-pixel wing in a wide night shot tells you nothing about its shape, and a form you never evaluated is a form you cannot fix. mode:\"normals\" and mode:\"facets\" read FORM best here (surface direction / raw tessellation, with no material or lighting confounding the read); mode:\"beauty\" composes too, but a hidden emissive OBJECT also stops acting as a light, so a scene lit ONLY by other objects' emissive materials isolates DARK -- explicit light chunks and the environment are unaffected. Composes with EVERY `mode` and with quality:\"draft\" (object visibility is Scene state, not rasterizer state), so unlike `light` it is never silently ignored. If `camera` or `view` is ALSO supplied, THAT camera wins and no auto-framing happens -- the result's `isolate.autoFramed` says which. A successful isolate render (ok:true) adds an `isolate` object to the result: {object, bboxMin[3]?, bboxMax[3]?, longestEdge?, autoFramed, bboxCoverage?} -- bboxMin/bboxMax/longestEdge are OMITTED if the object's bounding box turned out degenerate/unbounded (only reachable when you also supplied `camera`/`view`, since that case otherwise fails the render outright). `bboxCoverage` is the fraction of the frame covered by the projected screen bounds of points on the object's real surface (its bounding box only when it has none, e.g. a CSG composite -- isolate.fitBasis says which; an upper bound on its silhouette; a camera-and-geometry calculation, not a pixel count, so identical across modes -- it can OVERSTATE a thin or diagonal silhouette by a large factor, e.g. a wing seen edge-on; for an EXACT per-pixel count use mode:\"objectmap\" and read the legend's pixelCount). `bboxCoverage` is OMITTED (not an approximation) whenever the ACTIVE camera is not a pinhole -- the projected-bbox formula assumes a pinhole's tan(fov/2) projection, which does not apply to thin-lens/fisheye/orthographic; `message` says so when it happens. An unknown name, a GENERATOR name covering several instances (isolate one instance's full name instead), a CSG operand (isolate the composite the message names), or an object whose bounding box is degenerate/unbounded with NO caller-supplied camera FAILS the render (ok:false) with the available object names in `message`. The fit and bboxCoverage use points on the object's real surface (isolate.fitBasis = surface) or, where it has none (a CSG composite, an infinite plane), its bounding box (bbox)." ) );
					// G3b fix-round (2026-08-10) FIX 2: this text MIRRORS AgentChatCodecs.cpp's
					// `target` description, which is the CANONICAL one -- change that first, then
					// mirror here, keeping the sentences literally identical.  SourceHygieneTest
					// pins the load-bearing sentences on BOTH files, so a caveat added to only one
					// of them fails the build.
					props.set( "target", StringProp(
						"OPTIONAL name of an ELEMENT in the build plan filed with file_build_plan -- compares that element's SKETCH against the silhouette the isolated object actually renders as. REQUIRES `isolate` (the plan-element-to-object join is made HERE, by you, at comparison time); `target` without `isolate` is a clean -32602 stating the requirement. VANTAGE: with no `camera`/`view` of your own, the render uses the AXIS-ALIGNED vantage the sketch declared -- front = looking along -Z (world +X right, world +Y up), side = looking along -X (world -Z right, world +Y up), top = looking straight down (world +X right, world -Z up in frame) -- instead of the three-quarter one `isolate` uses alone. A caller-supplied `camera`/`view` still WINS, and `target.vantage` then reads \"caller-camera\" rather than a view name. The comparison costs ONE extra internal identity render at the same pose and dims, so the measured silhouette is exact and independent of `mode`, `quality`, lighting and materials. On success (ok:true) the result gains a `target` object: {element, view, vantage, iou, mirroredIou, sketchAreaFraction, silhouetteAreaFraction, sketchAspect, silhouetteAspect?, thinnestAxisRatio?, compositeWidth, compositeHeight}. `iou` is intersection-over-union in [0,1] of the two masks after BOTH are cropped to their own bounding box and fitted onto the same 256x256 canvas by the same transform -- so it measures SHAPE ONLY, not position and not size (it is invariant to where the element sits and how big it is); `mirroredIou` is the same measurement with the rendered silhouette flipped in X. `sketchAreaFraction`/`silhouetteAreaFraction` are each mask's filled fraction OF THAT SHARED CANVAS (not of the frame -- `isolate.bboxCoverage` is the frame measurement). `silhouetteAspect` is OMITTED when no pixel of the object landed in the frame; `thinnestAxisRatio` (the object's smallest 3D bounding-box extent over its largest -- 1.0 for a cube, near 0 for a flat plane) is OMITTED when the bounding box is unusable. These are MEASUREMENTS, not scores: nothing is gated on them and no particular value is required. IMAGE: the result carries a [sketch | silhouette | overlay] composite -- three 256x256 tiles: the filed sketch, the rendered silhouette, and both together with sketch-only RED, silhouette-only CYAN, overlap WHITE, neither BLACK (each tile carries its own black background, so the strip reads the same on a light or a dark page). That composite rides back as this call's image WITHOUT `imageMaxEdge`, and REPLACES the rendered frame when `imageMaxEdge` is also supplied -- re-render without `target`, or call read_image, to get the frame itself. An unknown element name, or no filed build plan at all, FAILS the render (ok:false) with the filed element names in `message`." ) );
					props.set( "light", StringProp(
						"OPTIONAL name of a light (or an emissive object) to render with as the ONLY active light -- every other light contributes exactly zero, an unbiased partition of the full lighting (not a dim/approximate preview of it). Valid with mode:\"beauty\" (the default) and the four production-transport BeautyVariant view modes (deep_reflect/direct/indirect/clay_lights); silently IGNORED (honestly noted in `message`) under objectmap, the false-colour diagnostics (normals/depth/facets/wireframe), or quality:\"draft\" -- none of those evaluate scene lighting at all. An unresolvable name FAILS the render (`ok:false`) with the available-name list in `message`, same contract as an unresolvable `view`. Use this to check one light's contribution in isolation (shadow shape, colour, falloff) without the others visually competing for attention." ) );
					props.set( "perception", BoolProp(
						"OPTIONAL, default true. For a production beauty render, captures albedo, world-space normal, and primary-camera-hit depth in the SAME render without changing beauty pixels. Then call read_image with representation:\"perception\" for one 2x2 atlas plus structured depth/memory metadata. Set false to avoid perception-specific allocation when beauty alone is sufficient; an OIDN-enabled render can still allocate its own denoising auxiliaries. Ignored for draft/objectmap/view modes." ) );
					props.set( "imageMaxEdge", NumberProp(
						"OPTIONAL long-edge bound in pixels, CLAMPED to [16,1024]. Supply it to get the rendered PNG back INLINE in this result (png_base64/byteLength/imageWidth/imageHeight), downscaled to that bound -- one call instead of render followed by read_image. The bytes are produced by the SAME downscale+encode read_image uses, so they are exactly what read_image with that maxEdge would have returned. ~192 is enough for a modeling/placement check; omit the whole parameter to get today's lean statistics-only result and no image. REFUSED with mode:\"objectmap\" (an objectmap must be read at NATIVE size -- render without this parameter, then read_image with no maxEdge). Use read_image separately when you want a SECOND bound on a render you already have, or representation:\"perception\"." ) );
					tools.push_back( MakeTool( "render",
						"Render the current scene head SYNCHRONOUSLY and return {ok,width,height,"
						"meanR,meanG,meanB,integrator,previewWidth,previewHeight,cameraOverridden,"
						"message,renderJobId,samplesOverridden,effectiveSamples,renderMode} (plus a "
						"per-object `legend` when mode:\"objectmap\", an `isolate` object when "
						"`isolate` was applied, a `zoom` object when `zoom` was applied, a `target` object with the measured sketch "
						"comparison when `target` was applied, an `inventory` object on every "
						"full-scene beauty render -- see below -- and an `agentRenderCap` object "
						"when the agent-surface cap described next actually reduced this render). "
						"AGENT RENDERS ARE CAPPED at 256px on the long edge and 16 samples/pixel -- "
						"omitted width/height/samples still render, just at or under those caps "
						"(never the scene's full authored resolution/sample count); an explicit value "
						"above the cap is silently clamped, never rejected. This is a fixed property "
						"of the agent surface -- the user's own full-frame, full-sample renders happen "
						"from the GUI, a separate path this cap does not touch. Returns NO image content "
						"block by default; pass `imageMaxEdge` (e.g. 192) to get the rendered PNG back "
						"as a real MCP image content block in this same result, which is the one-call "
						"form to prefer for an ordinary look. A separate read_image is still the way to "
						"re-read a render you already "
						"have at a different bound, to read an objectmap at native size, and to fetch "
						"representation:\"perception\". "
						"`integrator` is the active rasterizer's scene-file chunk keyword (e.g. "
						"\"pathtracing_pel_rasterizer\"), empty when none is active -- useful to "
						"confirm which integrator an insert_chunk activated; it does NOT change with "
						"`quality` (see `quality`'s own description for the field to use instead). "
						"`meanR/meanG/meanB` are "
						"linear per-channel means: a stable, order-independent signature for "
						"comparing two renders (RISE's sampler is not deterministic across runs, so "
						"raw pixels differ run-to-run by MC noise even on an unchanged scene). "
						"`renderJobId` is a monotonically increasing id from one of two DISJOINT-BY-"
						"PARITY id spaces (coordinator-tracked ids are always EVEN, session-local "
						"ids are always ODD) usable with render_status/render_wait/render_cancel. "
						"TOKEN/TIME ECONOMY: for a quick orientation check (is the geometry/camera "
						"roughly right?) prefer quality:\"draft\" over a small width/height -- it is "
						"the cheapest possible render (capped at 4 samples, fixed studio shading, no "
						"scene lighting to evaluate) but its pixels tell you NOTHING about materials, "
						"lighting, exposure, or colour; reserve quality:\"production\" (the default) "
						"for any check of those. "
						"NOTE: the async submission mode the underlying RPC surface supports "
						"(`{\"async\":true}`) is NOT exposed as an option here -- every render "
						"through this tool is fully synchronous and blocks until complete. "
						"Whether `pinned` and the single-slot/30s-fairness semantics "
						"are LIVE depends on the transport, not on this tool. Over the headless "
						"`rise --agent-stdio --mcp` process there is no in-app controller, so "
						"`pinned` is a no-op and there is no slot to queue on; over the "
						"GUI-HOSTED loopback endpoint the same `tools/list` payload is served by "
						"an adapter whose session IS controller-attached, so `pinned` is honoured "
						"and a render really can queue behind (or be refused by) another render "
						"-- see read_viewport's `render_in_progress` note below for what that "
						"means in practice. "
						"EVERY FULL-SCENE BEAUTY RENDER (production or draft, no `isolate`, no `zoom`, no "
						"`mode`) also carries an `inventory` object: {objects, covered, passWidth, "
						"passHeight, notAreaSampled, text}. `text` is one line per object saying how "
						"much of the frame it covers and where it is -- in the frame for the ones that "
						"appeared, and in the world plus which way it lies (behind the camera, "
						"off-frame left, overlapping the frame but covering nothing, ...) for the "
						"ones that did not. It is measured in a small one-ray-per-pixel identity "
						"pass through this render's camera, at the passWidth x passHeight it "
						"reports, so a footprint under one pass pixel reads as 0. Read it before "
						"concluding anything about an empty-looking frame: an object that covered "
						"no pixels is still there, and the block says where. `notAreaSampled` is an "
						"array of {name,reason} for emissive objects this render measured as not "
						"selected by light sampling (their emission still shows on direct view and "
						"BSDF hits); omitted when empty. The `scene_inventory` "
						"tool returns the same measurement on demand.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// render_status
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "renderJobId", NumberProp( "A renderJobId previously returned by `render`." ) );
					std::vector<std::string> required; required.push_back( "renderJobId" );
					tools.push_back( MakeTool( "render_status",
						"Poll the status of a renderJobId. Returns {found,active,pinned}: found is "
						"false for an unrecognized id -- including any id from a DIFFERENT session, "
						"or a session-local (ODD) id when this call has no coordinator to resolve it "
						"against (the common case in headless `rise --agent-stdio`, which has no "
						"live in-app controller). active/pinned are meaningful only when found is "
						"true. A false `found` is NOT an error -- it is an honest \"nothing to "
						"report\" signal.",
						ObjectProp( "", props, required ) ) );
				}

				// render_wait
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "renderJobId", NumberProp( "A renderJobId previously returned by `render`." ) );
					props.set( "timeoutMs", NumberProp( "OPTIONAL wait bound in milliseconds, CLAMPED to [0,60000]. Default 5000. 0 polls once without blocking." ) );
					std::vector<std::string> required; required.push_back( "renderJobId" );
					tools.push_back( MakeTool( "render_wait",
						"Block up to timeoutMs for a renderJobId to complete. Returns {completed,"
						"found,active,pinned,result?}: completed is true iff it was observed to "
						"finish (or was already finished) within the timeout. `result`, when "
						"present, carries the SAME shape the synchronous `render` tool returns -- "
						"but is only populated when this exact session cached that job's stats (a "
						"job submitted asynchronously on THIS session); in headless `rise "
						"--agent-stdio --mcp` every render through this adapter is already "
						"synchronous, so `render` itself already returned the result and this tool "
						"exists mainly for parity with the underlying RPC surface.",
						ObjectProp( "", props, required ) ) );
				}

				// render_cancel
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "renderJobId", NumberProp( "OPTIONAL, advisory only. The render worker this refers to is single-slot, so there is at most one outstanding async render to cancel regardless of which id is named." ) );
					tools.push_back( MakeTool( "render_cancel",
						"Trip the cancel signal for the outstanding async render, WITHOUT blocking "
						"for it to actually stop (poll render_status/render_wait afterward to "
						"observe completion). Returns {cancelled,found,active}: cancelled is true "
						"iff a live controller was attached to route the cancel through -- in "
						"headless `rise --agent-stdio --mcp` there is no live in-app controller, so "
						"this always reports cancelled:false as a harmless no-op rather than an "
						"error (calling it with nothing outstanding, or from a headless session, is "
						"NOT an error condition).",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// Simulation M5: the bake and live-simulation verbs
				// (AgentSimulation.h; docs/gui/MCP_TOOL_SURFACE.md sec. 4.4a).
				// sim_list/sim_status/sim_wait are read-safe (no note).  The five
				// control verbs start or stop processes or drive the viewport, so
				// the dispatcher refuses them under Read AND Propose (they are on
				// neither allowlist): kAutonomyReadNote under Read, and under
				// Propose a note of the scaffold-note form, which carries neither
				// magic substring AgentAutonomyPolicyTest's counters key on.
				auto simControlNote = [&]( const std::string& tool ) {
					return readOnly ? kAutonomyReadNote :
						proposeOnly ? "[UNAVAILABLE at --agent-autonomy=propose: " + tool + " is not on the "
							"Propose-autonomy allowlist and is refused here exactly as under Read (relaunch with "
							"--agent-autonomy=commit to use it)] " : std::string();
				};
				{
					tools.push_back( MakeTool( "sim_list",
						"List the scene's simulations (cloth_simulation, fire_simulation, simulation_cache "
						"chunks) with their state against their caches. Returns {ok,scene,unsavedChanges,"
						"liveSupported,simulations:[{name,keyword,solver,state,upstreamOutOfDate,keyStatus,"
						"expectedKey,cacheKey,fidelity,cacheDir,interactive,backend,framesAvailable,"
						"framesTotal,startTime,interval,endTime,upstream,inputs,error?,job?}]}. `state` is "
						"missing / baking / partial / complete / stale / failed / unchecked (there is a cache, and "
						"the simulation is too large for this process to tell whether it is current; `error` says "
						"so). `keyStatus` compares the key "
						"the scene asks for with the cache's: current, stale, missing (no cache) or unknown "
						"(not computable yet: an upstream simulation is not baked, or the solver's key is "
						"known only after a bake; or too large to work out here). sim_bake settles an unknown "
						"key in its own process: a current cache is kept as it is. `job` is the newest bake job of that simulation, same "
						"shape as sim_status's. READ-ONLY; also adopts bakes still running from an earlier "
						"session so they appear as jobs.",
						ObjectProp( "", JsonValue::MakeObject(), std::vector<std::string>() ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "simulation", StringProp( "The simulation to bake (its `name`). Exactly one of `simulation` and `all`." ) );
					props.set( "all", BoolProp( "OPTIONAL. true: bake every simulation that has a solver." ) );
					props.set( "staleOnly", BoolProp( "OPTIONAL, with all:true: only the simulations that are not complete with their current key (\"bake all stale\")." ) );
					props.set( "force", BoolProp( "OPTIONAL. Rebake the named simulation(s) even when complete (not their upstreams)." ) );
					tools.push_back( MakeTool( "sim_bake",
						simControlNote( "sim_bake" ) + "Bake a simulation into its cache in the BACKGROUND: a separate rise-sim process "
						"runs on the scene FILE, so the bake survives this session and never changes the "
						"loaded scene. Upstream simulations that are not complete are baked first. A partial "
						"cache of the current key is continued (this is also how a stopped bake resumes); a "
						"stale one is rebaked. Returns at once with {ok,jobId,jobIds,jobs}: poll sim_status "
						"or block on sim_wait with `jobId`. SAVE RULE: the bake reads the file on disk, so a "
						"document with unsaved changes that affect the simulation is refused (ok:false, "
						"\"save first\" -- at once, or as the job's error when the worker finds the file "
						"plans another key). One GPU bake runs at a time on this machine (a later one "
						"reports state waiting-gpu); CPU bakes run a few at a time. Needs commit autonomy; "
						"works headless.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "jobId", NumberProp( "OPTIONAL. A jobId from sim_bake. Omit to list every bake job of this scene." ) );
					tools.push_back( MakeTool( "sim_status",
						"A bake job's state. With jobId: {found,job}; without: {jobs:[...]} for this scene. "
						"job = {jobId,simulation,state,terminal,resumable,adopted,interrupted,resume,force,"
						"solver,backend,cacheDir,simulatedTime,endTime,framesWritten,framesTotal,progress,"
						"wallSeconds,etaSeconds,pid,dependsOn,waitingFor?,detail?,error?,log?}. `state`: "
						"queued (waitingFor says why), waiting-gpu, running, stopping, stopped, finished, "
						"failed, cancelled. `resumable`: stopped or failed with a partial cache -- sim_bake "
						"the same simulation to continue it. etaSeconds is null when unknown. READ-ONLY.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "jobId", NumberProp( "A jobId from sim_bake." ) );
					props.set( "timeoutMs", NumberProp( "OPTIONAL wait bound in milliseconds, CLAMPED to [0,60000]. Default 5000. 0 polls once without blocking." ) );
					std::vector<std::string> required; required.push_back( "jobId" );
					tools.push_back( MakeTool( "sim_wait",
						"Block up to timeoutMs for a bake job to end (finished, stopped, failed or "
						"cancelled). Returns {completed,found,job}: completed is true iff it ended within "
						"the timeout. A long bake needs several calls; read job.progress and "
						"job.etaSeconds between them. READ-ONLY.",
						ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "jobId", NumberProp( "The job to stop (or give `simulation`)." ) );
					props.set( "simulation", StringProp( "The simulation whose queued or running bake to stop." ) );
					props.set( "kill", BoolProp( "OPTIONAL, default false. true ends the worker at once with NO checkpoint (a resume then continues from the last periodic checkpoint). Use only when a normal stop does not end it." ) );
					tools.push_back( MakeTool( "sim_cancel",
						simControlNote( "sim_cancel" ) + "Stop a bake. A queued job is cancelled. A running one stops at its next safe point, "
						"writes a checkpoint and ends `stopped` with resumable:true -- sim_bake the same "
						"simulation later to continue exactly where it stopped. Returns {cancelled,found,"
						"job,message?}; cancelled is true when the request was accepted (the job then goes "
						"stopping -> stopped: sim_wait for it). Needs commit autonomy.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				// Doc 92 S11: production render jobs (RenderJobManager.h).
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "width",   NumberProp( "OPTIONAL film width in px, [16,8192]; pair with `height`. Omit both for the scene's film." ) );
					props.set( "height",  NumberProp( "OPTIONAL film height in px, [16,8192]; pair with `width`." ) );
					props.set( "samples", NumberProp( "OPTIONAL samples per pixel, [1,16384]. Omit for the scene's own." ) );
					props.set( "format",  StringProp( "OPTIONAL png (default), exr, hdr or tif. EXR/HDR are written linear." ) );
					props.set( "output",  StringProp( "OPTIONAL file under <root>/rendered/, e.g. \"final.exr\". Must not exist; never overwritten." ) );
					props.set( "pixelSampleBudget", NumberProp( "OPTIONAL cap on width*height*effective spp; default 2^30 (1,073,741,824), max 2^34. Over it is refused." ) );
					props.set( "timeLimitSeconds", NumberProp( "OPTIONAL wall-clock limit; default 7200, max 86400. On expiry the job ends timed_out." ) );
					tools.push_back( MakeTool( "render_job_start",
						simControlNote( "render_job_start" ) + "Start a full-quality render of a SNAPSHOT of the current head in a "
						"separate process (beyond render's 256 px / 16 spp preview caps). Returns {ok,jobId,job} at once; "
						"poll render_job_wait. The file lands under <root>/rendered/ (default <scene>-<jobId>.png). "
						"Refused while a simulation is not baked, or for an untitled scene.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "jobId", StringProp( "OPTIONAL jobId. Omit to list every render job." ) );
					tools.push_back( MakeTool( "render_job_status",
						"A render job's state: {found,job} (finished: plus a downscaled preview image), or {jobs:[...]}. "
						"job.state: queued, running, cancelling, finished, failed, cancelled; job.outputs are root-relative.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "jobId", StringProp( "A jobId from render_job_start." ) );
					props.set( "timeoutMs", NumberProp( "OPTIONAL wait in ms (default 5000), clamped to the session cap (5 s HTTP, 25 s stdio)." ) );
					std::vector<std::string> required; required.push_back( "jobId" );
					tools.push_back( MakeTool( "render_job_wait",
						"Block up to timeoutMs for a render job to end. Returns {completed,found,job}; when finished, "
						"job.outputs and a <=512 px preview image (never the full image). Call again until completed.",
						ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "jobId", StringProp( "The render job to cancel." ) );
					std::vector<std::string> required; required.push_back( "jobId" );
					tools.push_back( MakeTool( "render_job_cancel",
						simControlNote( "render_job_cancel" ) + "Cancel a render job: a queued one at once, a running one "
						"stops its worker (state cancelling -> cancelled). Nothing is delivered. Returns {cancelled,found,job}.",
						ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "simulation", StringProp( "The simulation to run live in the viewport." ) );
					props.set( "fps", NumberProp( "OPTIONAL playback rate; 0 or omitted: the timeline's frame spacing." ) );
					std::vector<std::string> required; required.push_back( "simulation" );
					tools.push_back( MakeTool( "sim_live_start",
						simControlNote( "sim_live_start" ) + "Run an interactive simulation (cloth in interactive mode) LIVE in the app's "
						"viewport and start playback: the solver steps in the app, no cache is written. "
						"Returns {ok,supported,message?}. Needs the in-app viewport: in headless rise "
						"--agent-stdio / --mcp it returns supported:false (bake with sim_bake instead). "
						"Needs commit autonomy.",
						ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "simulation", StringProp( "The simulation started with sim_live_start." ) );
					std::vector<std::string> required; required.push_back( "simulation" );
					tools.push_back( MakeTool( "sim_live_stop",
						simControlNote( "sim_live_stop" ) + "Pause playback and detach a live simulation; the viewport shows the baked cache "
						"again. Returns {ok,supported,message?}; supported:false when headless.",
						ObjectProp( "", props, required ) ) );
				}
				{
					tools.push_back( MakeTool( "sim_cache",
						"Where the simulation caches live, and whether the cache writer would accept each location. "
						"Returns {ok,scene,cacheBase,baseFromEnvironment,sceneCacheDir?,trustedRoots,simulations:"
						"[{name,keyword,cacheDir,defaultLocation,exists,accepted,reason?}],note}. The default "
						"location is <cacheBase>/<scene>-<hash>/<name> (macOS: ~/Library/Caches/RISE/scene-caches; "
						"RISE_SIMULATION_CACHE_DIR replaces the base). A location with accepted:false needs a "
						"trusted root (the user trusts one in the app; the environment lists others). Creates "
						"nothing. READ-ONLY.",
						ObjectProp( "", JsonValue::MakeObject(), std::vector<std::string>() ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "simulation", StringProp( "The simulation (its `name`)." ) );
					props.set( "param", StringProp( "OPTIONAL. One parameter or chunk field; omit for all." ) );
					std::vector<std::string> required; required.push_back( "simulation" );
					tools.push_back( MakeTool( "sim_param_get",
						"Read a simulation's parameters with their schema: the solver's declared parameters "
						"(type, default, range, enum values, units, whether it enters the cache key) and the "
						"chunk's current value of each, plus its chunk-only fields (pins, colliders, object "
						"references) with every occurrence. Returns {ok,simulation,keyword,solver,state,"
						"parameters:[{name,type,default?,minimum?,maximum?,values?,units,doc,keyed,set,value}],"
						"chunkFields:[{name,kind,repeatable,values?,doc,occurrences}]}. `set:false` means the "
						"chunk does not state it and the default applies. ok:false for a simulation_group or "
						"simulation_cache (no solver schema). READ-ONLY.",
						ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "simulation", StringProp( "The simulation (its `name`)." ) );
					props.set( "param", StringProp( "A parameter or chunk field of its solver (see sim_param_get)." ) );
					props.set( "value", StringProp( "The new value in scene syntax (a number or boolean is accepted too: TRUE / FALSE). Checked against the schema's type, range and enum before anything changes." ) );
					props.set( "occurrence", NumberProp( "OPTIONAL, 0-based. Which line of a REPEATABLE field (pin, collider_object, follow_object, ...) to edit; it must exist." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );   // {uuid,revision}: Gemini rejects an OBJECT with no properties
					std::vector<std::string> required; required.push_back( "simulation" ); required.push_back( "param" ); required.push_back( "value" );
					tools.push_back( MakeTool( "sim_param_set",
						simControlNote( "sim_param_set" ) + "Set one simulation parameter. The value is validated against the solver's "
						"parameter schema (type, range, enum), then applied through propose_patch: one undoable "
						"edit, the document marked dirty, the scene re-derived. It marks the cache stale "
						"(sim_list shows the reason) and STARTS NO BAKE -- sim_bake when you want one. Returns "
						"propose_patch's result {applied,status,retriable,headVersion,message,issues?} plus "
						"{simulation,validated}; a schema refusal is {applied:false,validated:false,message} "
						"naming what the parameter accepts. Needs commit autonomy.",
						ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "time", NumberProp( "Scene time in seconds." ) );
					std::vector<std::string> required; required.push_back( "time" );
					tools.push_back( MakeTool( "sim_seek",
						simControlNote( "sim_seek" ) + "Move the viewport's playhead to a scene time (clamped to the latest live frame "
						"when a live simulation runs). Returns {ok,supported,time,message?}: time is the "
						"time shown. supported:false when headless.",
						ObjectProp( "", props, required ) ) );
				}

				// Doc 94 Q1/Q3: what the window shows, and the shared history.  External
				// classes only (IsRoutableTool); the compact text is what they see.
				tools.push_back( MakeTool( "app_state",
					"What the user sees in the window: the scene (path, unsaved changes, head), the selection, the "
					"Edit menu's undo and redo, the timeline and who plays it, the viewport, the window's render, "
					"recent files and the notices on screen.",
					ObjectProp( "", JsonValue::MakeObject(), std::vector<std::string>() ) ) );
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "since", NumberProp( "OPTIONAL: the `next` of an earlier read_log." ) );
					props.set( "limit", NumberProp( "OPTIONAL lines, 1-200 (default 50)." ) );
					tools.push_back( MakeTool( "read_log", "The log drawer's lines, with a cursor to tail them.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				tools.push_back( MakeTool( "undo", "Undo the newest step of the window's shared history, as the user's Cmd-Z.",
					ObjectProp( "", JsonValue::MakeObject(), std::vector<std::string>() ) ) );
				tools.push_back( MakeTool( "redo", "Redo the step an undo took back, as the user's Shift-Cmd-Z.",
					ObjectProp( "", JsonValue::MakeObject(), std::vector<std::string>() ) ) );
				// Doc 94 Q5: the window's view and selection (GuiFull only; see IsRoutableTool).
				{
					JsonValue props = JsonValue::MakeObject();
					JsonValue action = StringProp( "REQUIRED. What to do; each action takes only the arguments named for it." );
					JsonValue actions = JsonValue::MakeArray();
					for( const char* a : { "free_fly", "scene_camera", "named_restore", "home", "set_home", "axis", "mode",
					                       "named_capture", "named_update", "named_delete", "named_promote" } )
						actions.push_back( JsonValue::MakeString( a ) );
					action.set( "enum", actions );
					props.set( "action", action );
					props.set( "pane", NumberProp( "Pane, 0-3 (default: primary; named_capture/update: 0). Not for named_delete/promote." ) );
					JsonValue cam = JsonValue::MakeObject();
					cam.set( "location", StringProp( "\"x y z\"" ) );
					cam.set( "lookat",   StringProp( "\"x y z\"" ) );
					cam.set( "up",       StringProp( "\"x y z\"" ) );
					cam.set( "fov",      NumberProp( "Degrees, pinhole only." ) );
					props.set( "camera", ObjectProp( "free_fly: the pose (render{camera}'s form; a viewportCamera.cameraArgument fits). Omitted parts keep the pane's view.",
						cam, std::vector<std::string>() ) );
					props.set( "name", StringProp( "named_*: the view. scene_camera: a scene camera for a pane other than 0." ) );
					JsonValue axis = StringProp( "axis: look down this world axis." );
					JsonValue axes = JsonValue::MakeArray();
					for( const char* a : { "+x", "-x", "+y", "-y", "+z", "-z" } ) axes.push_back( JsonValue::MakeString( a ) );
					axis.set( "enum", axes );
					props.set( "axis", axis );
					props.set( "mode", StringProp( "mode: preview, normals, depth, facets, wireframe." ) );
					props.set( "xray", BoolProp( "mode: x-ray on or off (every pane)." ) );
					props.set( "cameraName", StringProp( "named_promote: the new camera's name (default: the view's)." ) );
					std::vector<std::string> required;
					required.push_back( "action" );
					tools.push_back( MakeTool( "view", "Set what the window's viewport shows, as the user's own view controls do.",
						ObjectProp( "", props, required ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					JsonValue category = StringProp( "With name." );
					JsonValue cats = JsonValue::MakeArray();
					for( const char* c : { "camera", "object", "light", "material", "medium", "painter", "geometry", "simulation" } )
						cats.push_back( JsonValue::MakeString( c ) );
					category.set( "enum", cats );
					props.set( "category", category );
					props.set( "name", StringProp( "The entity, as app_state and the outliner name it." ) );
					tools.push_back( MakeTool( "select", "Select an entity in the window, as an outliner pick does.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				// Doc 94 Q7: the node-graph canvas's rewire, duplicate and delete.  GuiFull only (IsRoutableTool).
				{
					JsonValue props = JsonValue::MakeObject();
					JsonValue action = StringProp( "check, connect, duplicate or delete." );
					JsonValue actions = JsonValue::MakeArray();
					for( const char* a : { "check", "connect", "duplicate", "delete" } ) actions.push_back( JsonValue::MakeString( a ) );
					action.set( "enum", actions );
					props.set( "action", action );
					props.set( "target", StringProp( "The node: its name." ) );
					props.set( "slot", StringProp( "check, connect: the target's parameter to rewire." ) );
					props.set( "source", StringProp( "check, connect: the node it should point at." ) );
					JsonValue cats = JsonValue::MakeArray();
					for( const char* c : { "painter", "function", "material", "geometry", "modifier", "object", "medium", "light" } )
						cats.push_back( JsonValue::MakeString( c ) );
					JsonValue category = StringProp( "OPTIONAL: the target's kind, when its name is also another kind's." );
					category.set( "enum", cats );
					props.set( "category", category );
					JsonValue sourceCategory = StringProp( "check, connect, OPTIONAL: the source's kind." );
					sourceCategory.set( "enum", cats );
					props.set( "sourceCategory", sourceCategory );
					props.set( "occurrence", NumberProp( "check, connect, OPTIONAL: which line of a repeatable slot (default 0)." ) );
					props.set( "cascade", BoolProp( "delete, OPTIONAL: also the nodes only it uses." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					std::vector<std::string> required; required.push_back( "action" ); required.push_back( "target" );
					tools.push_back( MakeTool( "graph", "Rewire, duplicate or delete a Material / Object Graph node, as its canvas does.",
						ObjectProp( "", props, required ) ) );
				}
				// Doc 94 Q4: the window's transport.  GuiFull only (IsRoutableTool).
				{
					JsonValue props = JsonValue::MakeObject();
					JsonValue action = StringProp( "play, pause, seek or stop." );
					JsonValue vals = JsonValue::MakeArray();
					for( const char* v : { "play", "pause", "seek", "stop" } ) vals.push_back( JsonValue::MakeString( v ) );
					action.set( "enum", vals );
					props.set( "action", action );
					props.set( "time", NumberProp( "seek only: scene time in seconds." ) );
					props.set( "fps", NumberProp( "play only, OPTIONAL: frames per scene second." ) );
					props.set( "loop", BoolProp( "play only, OPTIONAL: wrap at the end." ) );
					std::vector<std::string> required; required.push_back( "action" );
					tools.push_back( MakeTool( "timeline", "Play, pause, seek or stop the window's timeline, as the user's transport does.",
						ObjectProp( "", props, required ) ) );
				}

				// read_image
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "maxEdge", NumberProp( "OPTIONAL long-edge bound in pixels, CLAMPED to [16,1024]. Downscales the cached image (box filter, aspect-preserving, NEVER upscales) before encoding -- no re-render. Omit for native beauty; an omitted perception atlas is safely bounded to 1024." ) );
					props.set( "representation", StringProp( "OPTIONAL, \"beauty\" (default) or \"perception\". perception returns a conventional 2x2 atlas ordered [beauty, albedo; world-space normal, log depth] from the SAME production beauty render, plus source dimensions, guidePrefilter (fast/accurate), depth range, valid-depth count, and managed auxiliary-memory accounting (exact persistent payload and a conservative session peak bound). It is unavailable after draft/objectmap/view renders, render{perception:false}, or in builds compiled without PNG support." ) );
					tools.push_back( MakeTool( "read_image",
						"Read the last successful render's image. Returns an MCP image content "
						"block (inline PNG, so an MCP vision-capable client sees the rendered frame "
						"directly) PLUS a text block with the metadata "
						"{png_base64,byteLength,width,height,representation} (the same fields the underlying RPC "
						"verb returns, for a client that wants the raw base64/dims rather than the "
						"image block). Call `render` at least once first -- before any render this "
						"returns an image for whatever is cached (empty/default if nothing has "
						"rendered yet). IF THE LAST RENDER WAS mode:\"objectmap\": read at NATIVE "
						"size -- OMIT maxEdge. Downscaling box-blends the flat identity colours, "
						"corrupting the exact-byte legend match (maxEdge is for beauty/draft only). "
						"For richer scene understanding after production beauty, use representation:\"perception\": "
						"the returned single image carries beauty, reflectance, orientation, and log-distance together. "
						"Omitting maxEdge keeps native beauty behavior but bounds this larger atlas to 1024.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// read_viewport (Toolkit slice 1)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "maxEdge", NumberProp( "OPTIONAL long-edge bound in pixels, CLAMPED to [16,1024]. Downscales the copied viewport frame (box filter, aspect-preserving, NEVER upscales) before encoding -- no re-render. Omit for the native viewport resolution." ) );
					tools.push_back( MakeTool( "read_viewport",
						"Read the user's LIVE interactive viewport -- the exact frame they are "
						"looking at RIGHT NOW in the GUI. This is DIFFERENT from read_image: "
						"read_image returns YOUR last headless render; read_viewport returns the "
						"USER's live viewport as it currently stands. It NEVER triggers a render "
						"(it just copies the most recent interactive frame), so it is the cheapest "
						"way to observe what the user sees. Returns an MCP image content block "
						"(inline PNG) PLUS a text block with {available,reason,png_base64,byteLength,"
						"width,height} plus, when a live viewport exists, `paneSet` -- the N-up "
						"multi-viewport introspection {layout(0 Single/1 TwoH/2 OnePlusTwo/3 Quad),"
						"primary,sourcePane,panes[4]{visible,contentSource(0 Interactive/1 LastRender),mode,vantageKind(0 SceneCamera/1 FreeFly/"
						"2 NamedView/3 SceneCameraNamed),namedView}}. `namedView` holds the referenced "
						"name for kinds 2 and 3. `sourcePane` is WHICH pane's pixels the PNG holds "
						"(the last-rendered pane -- in a multi-pane layout this is NOT necessarily the "
						"primary or pane 0), so always check it before reasoning about a specific "
						"pane's content. The pane set is READ-ONLY by design -- there is no agent "
						"control of layout or panes. When `available` is false there is no image. RETRIABLE "
						"reasons (they clear on their own -- one short retry is "
						"reasonable): \"editor_transaction_in_progress\" (the user is mid-gesture or "
						"saving), \"render_in_progress\" (another coordinated render holds the gate), "
						"\"editor_interaction_finalize_failed\" (an open editor interaction could not be "
						"finalized this time). RESOLVES ON ITS OWN, BUT NOT BECAUSE YOU RETRIED: "
						"\"no_frame_yet\" (the viewport exists but has not rendered a frame yet -- it WILL "
						"once the user's viewport draws, so a later read_viewport can succeed, but nothing "
						"YOU do makes that happen sooner; use `render` in the meantime). PERMANENT "
						"(retrying can never succeed): \"no_controller\" (this session has no live GUI "
						"viewport -- e.g. a headless run -- and never will), \"editor_shutting_down\" (the "
						"editor is tearing down and never comes back), \"editor_interaction_unrecoverable\" "
						"(an editor interaction failed to persist and the editor LATCHED that failure -- it "
						"does NOT clear on its own, so read_viewport AND render both stay refused until the "
						"scene is reopened; tell the user rather than retrying), \"output_provenance_unavailable\" "
						"(active fire media require a primary-plus-sidecar chain this viewport route cannot "
						"emit -- retrying or switching to the agent `render` route cannot fix it; use a "
						"provenance-capable file-output render or tell the user). available:false is a "
						"normal, structured result, not an error. FALLING BACK TO `render`: it is the right "
						"move for \"no_controller\" and \"no_frame_yet\" -- there is no live viewport to "
						"read, but rendering works. For \"editor_transaction_in_progress\", "
						"\"editor_interaction_finalize_failed\", \"editor_shutting_down\" and "
						"\"editor_interaction_unrecoverable\", `render` passes through the SAME "
						"editor/admission gate that just refused read_viewport and is refused too. "
						"\"render_in_progress\" is the ONE exception to the same-gate rule -- but `render` "
						"is still a POOR fallback there. A PLAIN `render {}` -- no `width`+`height` pair, "
						"no `camera`, no `view` -- does NOT take the parked path; it queues on the "
						"agent-render slot and WAITS up to 30 s. It SUCCEEDS if the occupant finishes "
						"inside that window, and is REFUSED if the occupant outlives it -- and the "
						"commonest occupant is the USER'S OWN production render, which shares that single "
						"slot and routinely runs longer than 30 s. It is also refused with NO wait at all "
						"when a direct parked render holds the gate (that render owns the admission gate "
						"without occupying the render slot, so the wait is satisfied instantly and the "
						"admission check refuses on the spot). A render carrying a film override "
						"(`width` AND `height`) or a camera/`view` override always takes the parked path "
						"and is refused immediately. (`quality:\"draft\"` and `mode:` alone are NOT "
						"overrides for this purpose -- only width+height or a camera/view change the "
						"routing.) WHAT TO DO on \"render_in_progress\": read_viewport is FREE and becomes "
						"available the instant the gate clears, so ONE short retry of read_viewport is the "
						"cheap poll, not `render`. If a second read still reports it, a long render (most "
						"likely the user's own) owns the gate -- tell the user and wait for it rather than "
						"blocking 30 s on a render that will probably be refused anyway. Call a plain "
						"`render {}` only when you genuinely need a NEW image rather than the viewport's, "
						"and budget for that block.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// query_object_at (Toolkit slice 3b)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "x", NumberProp( "REQUIRED integer pixel X coordinate, in the EFFECTIVE film dims (the width/height override below when both are given, else the scene's authored dims)." ) );
					props.set( "y", NumberProp( "REQUIRED integer pixel Y coordinate, same effective-dims rule as `x`." ) );
					props.set( "width",  NumberProp( "OPTIONAL transient film-width override in pixels, CLAMPED to [16,512]. Must be paired with `height`. Composes exactly like render's own width/height override -- NEVER mutates the scene document." ) );
					props.set( "height", NumberProp( "OPTIONAL transient film-height override in pixels, CLAMPED to [16,512]. Must be paired with `width`." ) );
					props.set( "camera", CameraOverrideSchema() );
					std::vector<std::string> required; required.push_back( "x" ); required.push_back( "y" );
					tools.push_back( MakeTool( "query_object_at",
						"Identify WHICH single object is at one pixel (x,y) -- the cheap, "
						"single-answer alternative to render mode:\"objectmap\" when you just "
						"need to name or locate ONE object (e.g. before moving/editing it) rather "
						"than see the whole segmentation. Returns "
						"{hit,name,kind,pixelX,pixelY,width,height,message}: hit is false (a "
						"NORMAL result, not an error) when the pixel is empty background -- name "
						"is \"\" in that case. `width`/`height`/`camera` compose EXACTLY like "
						"render's own overrides (ephemeral, captured and restored, never touch "
						"the document) -- use `camera` to aim at an object, then query its known "
						"screen position. An out-of-range x/y for the EFFECTIVE dims is a clean "
						"error, not a silent hit:false. `name` is the SAME legend name a "
						"mode:\"objectmap\" render would report for that pixel (the same "
						"instance-array `grid[i,j]`-is-not-a-CST-chunk caveat applies -- target "
						"the GENERATOR chunk to edit it, not the instance name). Works even on a "
						"scene with no active production rasterizer (it runs its own cheap "
						"identity render internally, costing about one small render, NOT a full "
						"beauty render).",
						ObjectProp( "", props, required ) ) );
				}

				// scene_inventory (Arc 80, 2026-08-12) -- the FORWARD
				// counterpart to query_object_at.  Its text MIRRORS
				// AgentChatCodecs.cpp's entry sentence for sentence, per this
				// file's canonical-codec convention.
				{
					JsonValue props = JsonValue::MakeObject();
					tools.push_back( MakeTool( "scene_inventory",
						"Ask WHERE EVERYTHING IS: one line per object in the scene, saying how much "
						"of the frame it covers and where it sits. Takes no arguments -- it "
						"inventories the ACTIVE camera's view. This is the FORWARD question; "
						"query_object_at is the inverse one (\"what is at this pixel\"), which can "
						"only answer about a spot you already guessed, and whose \"no object at this "
						"pixel\" tells you nothing about where anything actually is. An object that "
						"covered pixels is reported with its pixel count, its share of the frame, and "
						"its position in the frame as fractions from the left and from the top. An "
						"object that covered none is reported with its world bounding-box centre and "
						"where it lies relative to the view: entirely behind the camera, entirely "
						"off-frame (with the direction), overlapping the frame but covering no pixels "
						"(occluded, or smaller than one pass pixel -- this does not distinguish "
						"those), or crossing the camera plane. Positions are measured in a small "
						"one-ray-per-pixel identity pass, so a footprint under one pass pixel reads "
						"as 0, and the pass's dimensions are reported. An object that is part of an "
						"assembly also carries the name of its `parent` node, and a repetition of an "
						"instancing chunk (`grid[3,1]`) carries `instancedFrom` -- the chunk you can "
						"actually EDIT, since a repetition is not a chunk of its own. Both are "
						"omitted for an ordinary top-level object. Where an object lies relative "
						"to the view is NOT computed -- and says so -- when the active camera is not "
						"a pinhole, or the render was taken from a named view or an orientation-only "
						"camera override. YOU USUALLY DO NOT NEED TO CALL THIS: the same inventory "
						"comes back automatically, in the same words, on every full-scene "
						"beauty render's result under `inventory`. Returns "
						"{ok,objects,covered,passWidth,passHeight,framePositionComputed,"
						"framePositionNote,entries,notAreaSampled,text,message}. `notAreaSampled` is "
						"an array of {name,reason} for emissive objects this render measured as not "
						"selected by light sampling (their emission still shows on direct view and "
						"BSDF hits); omitted when empty. It renders internally (one cheap "
						"identity pass), changes nothing in the document, and does not replace the "
						"image read_image returns.",
						ObjectProp( "", props, std::vector<std::string>() ) ) );
				}

				// compare_to_reference (the reconstruction feedback instrument)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "reference", StringProp( "REQUIRED. The name of a HOST-registered reference image (e.g. the eval harness's \"view1\", \"view2\", ... prompt-attachment naming contract, in prompt-then-attachment order). An unknown name is an error listing every registered reference name -- there is no way to compare against an arbitrary path; only images the host explicitly registered are reachable." ) );
					props.set( "camera", CameraOverrideSchema() );
					props.set( "visual", BoolProp( "OPTIONAL, default true. When true, ALSO returns a composite [render | reference | abs-diff heatmap] side-by-side PNG (3x the reference's width) as a real image content block, using the SAME mechanism read_image uses. Set false once you only need the numeric feedback (rmse/channelDelta/grid) -- saves the encode cost and the response's token footprint." ) );
					props.set( "samples", NumberProp( "OPTIONAL sample-count override, CLAMPED to [1,16] -- an agent-surface cap, same as the render tool's own samples cap. IMPORTANT QUALITY TRADEOFF: omit this (the default) and the comparison renders at quality:\"draft\" -- cheap, but the draft pipeline IGNORES the scene's authored LIGHTING (a fixed synthetic studio rig stands in for it, no shadows/GI) and shades each hit with the material's own BSDF (colour/roughness, not just albedo) under that rig at 1 spp, so a low draft-mode RMSE only confirms geometry/composition/camera alignment and coarse material colour, NOT true lighting/exposure/colour match (a texture-driven expression, e.g. one that queries `proximity`/`occlusion`, DOES run and contributes to the draft image; emission/transmission/subsurface do NOT show). Supplying `samples` switches the comparison to quality:\"production\" at that sample count -- the real, grader-equivalent RMSE reading, and materially more expensive. Recommended workflow: iterate cheaply under the draft default while getting composition/placement right, then pass `samples` (e.g. 8-16) for the real measurement once composition looks plausible. A requested value above 16 is silently clamped -- the result's `agentRenderCap` object names the cap when it fires." ) );
					props.set( "split", BoolProp( "OPTIONAL, default false. When true, ALSO returns split:{objectRmse,backgroundRmse,objectPixelFraction,ok,note} -- an object-vs-background RMSE breakdown built from a SECOND, ephemeral mode:\"objectmap\" render of your OWN candidate (an extra render, so it costs more). Use it once your overall `rmse` plateaus across iterations: a high `backgroundRmse` means your staging (ground/environment/lighting) is still the biggest lever; a low `backgroundRmse` with a high `objectRmse` means staging is DONE -- stop tuning it and spend remaining iterations on the object's silhouette/proportions instead. HONESTY CAVEAT: the object mask comes from YOUR candidate only (the reference is a plain PNG with no objectmap of its own) -- it answers \"on the pixels where my object is, how wrong am I\" and \"on my background pixels, how wrong am I\", not \"how wrong is the reference's object region\". A badly misplaced object still shows up: high objectRmse on the candidate's (wrong) object pixels, AND the reference's actual object pixels raise backgroundRmse too, since your candidate has no object there. Both figures sentinel to -1 when their bucket is EMPTY -- objectRmse is -1 when no object pixels are visible (camera pointed away, object off-frame), backgroundRmse is -1 when registered objects cover the ENTIRE frame -- so ALWAYS check for >= 0 before trusting either; -1 means \"not measured\", NOT \"perfect match\". IMPORTANT CAVEAT ABOUT WHAT COUNTS AS \"OBJECT\": without `splitObjects` (below), EVERY registered object counts as OBJECT -- including a ground plane, backdrop, or any other staging geometry you built as a real scene object. That means an unscoped split measures \"geometry vs. environment\", not \"hero object vs. staging\": a scene with a modeled ground plane can show a huge OBJECT bucket (observed averaging 86% of the frame in practice) that is mostly stage, not your hero object. Pass `splitObjects` naming just your hero object to get a true hero-vs-staging reading." ) );
					props.set( "splitObjects", StringArrayProp( "OPTIONAL array of object names, only meaningful alongside `split:true`. When non-empty, SCOPES the OBJECT bucket to ONLY the named registered object(s) -- every other pixel, INCLUDING other registered geometry like a ground plane or backdrop, falls into BACKGROUND instead. Use this to get a true hero-object-vs-staging reading: without it, a ground plane/backdrop you modeled as a scene object counts as OBJECT too (see the `split` parameter's own caveat), which inflates the OBJECT bucket and starves BACKGROUND down to just the sky/environment. Names are matched against the candidate's own objectmap legend; a name not found there is dropped from the mask (never a hard failure) and is instead surfaced in split.note, along with every name that IS available, so a typo doesn't silently shrink your mask unnoticed. If NONE of the requested names match, objectRmse comes back -1 with a note explicitly saying the named object(s) don't exist in this scene -- distinct from the ordinary \"object off-frame\" -1 case." ) );
					std::vector<std::string> required; required.push_back( "reference" );
					tools.push_back( MakeTool( "compare_to_reference",
						"Measure how closely the current scene's render matches a reference photo -- "
						"the SAME RMSE objective function an image-reconstruction grader uses, handed "
						"to you directly instead of leaving you to render-then-eyeball. Renders the "
						"live scene at the NAMED reference's exact pixel dimensions (no width/height "
						"override -- the comparison needs pixel-for-pixel alignment) and returns "
						"{rmse, channelDelta:{r,g,b}, grid, worstCell, width, height, reference, "
						"summary}. `rmse` = sqrt(mean((render-reference)/255)^2) over all pixels -- "
						"lower is better, 0 is a perfect match; treat this as the primary objective "
						"to minimize, not a vague color the render \"looks close\". `channelDelta` is "
						"the mean SIGNED per-channel difference (render minus reference, [-1,1]) -- "
						"positive means your render runs brighter than the reference on that channel "
						"(e.g. channelDelta.b > 0 means your render is too blue). `grid` is a 3x3 "
						"ROW-MAJOR array (index 0 = top-left ... index 8 = bottom-right; row = "
						"index/3, col = index%3) of {rmse,dr,dg,db} giving the SAME two measures "
						"broken down spatially -- use this to find WHICH region of the frame is "
						"worst (background/environment staging is the most common weak spot) rather "
						"than guessing from the single overall number; `worstCell` names that "
						"region directly (e.g. \"top-right\"). `summary` is a one-line human-readable "
						"synthesis of all of the above. See the `samples` parameter's own description "
						"for the draft-vs-production quality tradeoff -- read it before relying on a "
						"reading for anything beyond composition/geometry. See the `split` and "
						"`splitObjects` parameters' own descriptions for the object-vs-background "
						"RMSE breakdown -- reach for it once your RMSE plateaus, to tell whether the "
						"residual is staging or the object, and scope it to your hero object's name "
						"for an accurate reading when your scene has a modeled ground plane/backdrop.",
						ObjectProp( "", props, required ) ) );
				}

				// list_proposals (Secure-MCP slice 5b)
				{
					tools.push_back( MakeTool( "list_proposals",
						"List every proposal staged on the live scene's proposal queue (pending AND "
						"resolved -- resolved entries stay for audit). Returns "
						"{proposals:[{id,kind,target,entityKind,param,value,chunkText,baseVersion,"
						"sessionLabel,status},...]}: `kind` is one of \"param_edit\"/\"insert_chunk\"/"
						"\"remove_chunk\"/\"remove_chunks\" (the batch remove stages as ONE entry); "
						"`status` is \"pending\"/\"applied\"/\"rejected\"/\"conflict\". "
						"READ-ONLY and available regardless of this session's autonomy posture -- "
						"listing the queue is not a mutation. Requires a scene to be loaded with a live "
						"controller attached (a headless CLI session with no in-app GUI owner returns "
						"an empty list, not an error -- there is no queue to list against).",
						ObjectProp( "", JsonValue::MakeObject(), std::vector<std::string>() ) ) );
				}

				// save_scene / new_scene (doc 92 S10; hidden for InProcess and GuiReview, see IsRoutableTool)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "copyTo", StringProp( "OPTIONAL new .RISEscene path RELATIVE to the project root (no `..`, no symlinks); must not exist." ) );
					props.set( "baseHeadVersion", BaseHeadVersionSchema() );
					const std::string desc = ( readOnly ? kAutonomyReadNote : std::string() ) + std::string(
						"Write the scene to disk. With no arguments the open scene is saved in place (the open scene's "
						"own file is the only file this verb overwrites; the first in-place save of a session first copies "
						"the previous file to a new <scene>.harness-bak[.N], and refuses if it cannot). With copyTo, the document is written as a NEW file at "
						"that path relative to the project root, created exclusively (an existing file is never "
						"overwritten) without changing the open scene's path or unsaved state. The document must carry "
						"only output locations this session vetted. Returns {ok,status,path,copy,headVersion,"
						"backupPath?,backupCreated?,retriable,message}; status is saved, unchanged or conflict." );
					tools.push_back( MakeTool( "save_scene", desc, ObjectProp( "", props, std::vector<std::string>() ) ) );
				}
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "path", StringProp( "REQUIRED new .RISEscene path RELATIVE to the project root; must not exist." ) );
					props.set( "template", StringProp( "OPTIONAL starter template; the only one is \"empty\" (the default)." ) );
					props.set( "discardUnsaved", BoolProp( "OPTIONAL, default false: switch even though the open scene has unsaved changes." ) );
					props.set( "root", StringProp( kWindowRootArgNote ) );   // doc 94 root approval (GuiFull only)
					std::vector<std::string> required;
					required.push_back( "path" );
					const std::string desc = ( readOnly ? kAutonomyReadNote : std::string() ) + std::string(
						"Create a new scene file from the empty starter (shader, rasterizer, film, camera; nothing "
						"else) at `path`, relative to the project root and not yet existing, and switch this session "
						"to it. The project root does not change. Refused while the open scene has unsaved changes "
						"unless discardUnsaved is true. Returns {ok,path,root,headVersion,message}." );
					tools.push_back( MakeTool( "new_scene", desc, ObjectProp( "", props, required ) ) );
				}
				// open_scene / close_scene (doc 94 Q2; GuiFull only, see IsRoutableTool)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "path", StringProp( "REQUIRED existing .RISEscene, relative to the project root (or absolute: see root)." ) );
					props.set( "root", StringProp( kWindowRootArgNote ) );   // doc 94 root approval
					std::vector<std::string> required;
					required.push_back( "path" );
					tools.push_back( MakeTool( "open_scene",
						"Open an existing scene file in the RISE window, as File > Open does. Refused while the window "
						"has unsaved changes. An absolute path outside the project root first asks the user to allow its "
						"folder (status awaiting_approval: call again after they answer). Returns {ok,status,path,retriable,message}.",
						ObjectProp( "", props, required ) ) );
					tools.push_back( MakeTool( "close_scene",
						"Clear the RISE window's scene, as Clear Scene does. Refused while the window has unsaved "
						"changes. Returns {ok,status,retriable,message}.",
						ObjectProp( "", JsonValue::MakeObject(), std::vector<std::string>() ) ) );
				}

				// resolve_proposal (Secure-MCP slice 5b)
				{
					JsonValue props = JsonValue::MakeObject();
					props.set( "proposalId", NumberProp( "The id of a proposal returned by list_proposals." ) );
					props.set( "approve", BoolProp( "true to approve (apply the staged edit now, re-checking its baseVersion against the current head); false to reject (no mutation)." ) );
					std::vector<std::string> required;
					required.push_back( "proposalId" ); required.push_back( "approve" );
					const std::string desc = ( resolveProposalRefused ? kResolveProposalOwnerOnlyNote : std::string() ) + std::string(
						"Approve or reject a staged proposal. OWNER-ONLY: this call is refused for any "
						"session that is not the document owner, including a session resolving a "
						"proposal it staged itself -- an external/proposing agent can list and poll "
						"proposals but never approve or reject one. Returns {resolved,retriable,status,"
						"headVersion,message}: resolved is true only when the resolve actually ran, "
						"i.e. the proposal left the pending state; retriable (meaningful only when "
						"resolved is false) is true when a TRANSIENT gate refused -- a render in "
						"progress, or an open editor transaction/gesture -- in which case nothing was "
						"applied and the proposal is STILL PENDING, so the same call works once that "
						"clears; status is \"applied\"/\"rejected\"/"
						"\"conflict\" on a real resolve (approve RE-CHECKS the proposal's staged "
						"baseVersion against the current head -- a proposal staged against a head that "
						"has since moved resolves to \"conflict\", not applied) and is empty when "
						"resolved is false." );
					tools.push_back( MakeTool( "resolve_proposal", desc, ObjectProp( "", props, required ) ) );
				}

				return tools;
			}

			const char* FindCompactToolDoc( const std::string& tool )
			{
				for( const CompactToolDoc& d : kCompactToolDocs ) if( tool == d.tool ) return d.text;
				return nullptr;
			}

			const char* FindCompactPropDoc( const std::string& tool, const std::string& path )
			{
				const std::string specific = tool + "." + path;
				for( const CompactPropDoc& d : kCompactPropDocs ) if( specific == d.key ) return d.text;
				const std::string wild = "*." + path;
				for( const CompactPropDoc& d : kCompactPropDocs ) if( wild == d.key ) return d.text;
				return nullptr;
			}

			//! Rebuild a schema node with compact property descriptions and
			//! without externally-hidden properties.  `path` is "" at the root.
			JsonValue CompactSchema( const JsonValue& node, McpSessionClass cls, AgentAutonomy autonomy, const std::string& tool, const std::string& path )
			{
				JsonValue out = JsonValue::MakeObject();
				for( const auto& m : node.members() ) {
					if( m.first == "properties" && m.second.isObject() ) {
						JsonValue props = JsonValue::MakeObject();
						for( const auto& p : m.second.members() ) {
							const std::string cp = path.empty() ? p.first : path + "." + p.first;
							if( IsHiddenExternalProp( cls, autonomy, tool, cp ) ) continue;
							props.set( p.first, CompactSchema( p.second, cls, autonomy, tool, cp ) );
						}
						if( path.empty() )
							for( const ExternalPropDoc& x : kExternalOnlyProps )
								if( tool == x.tool && !IsHiddenExternalProp( cls, autonomy, tool, x.prop ) )
									props.set( x.prop, ExternalOnlyProp( x ) );
						out.set( "properties", props );
					} else if( m.first == "items" && m.second.isObject() ) {
						out.set( "items", CompactSchema( m.second, cls, autonomy, tool, path + "[]" ) );
					} else if( m.first == "description" && m.second.isString() && !path.empty() ) {
						const char* c = FindCompactPropDoc( tool, path );
						out.set( "description", c ? JsonValue::MakeString( c ) : m.second );
					} else {
						out.set( m.first, m.second );
					}
				}
				return out;
			}

			//! Doc 93 P2: the five clean-room verbs an external class serves by
			//! handing the completion to the caller.
			bool IsCompletionHandoffTool( const std::string& name )
			{
				return name == "build_element" || name == "light_scene" || name == "populate_scene" ||
				       name == "environment_scene" || name == "frame_scene";
			}

			//! The hand-off parameters, which exist only in the external classes (the
			//! InProcess schema is the in-app one).  A call that carries a ticket does
			//! not repeat the description, so nothing is `required`.
			JsonValue WithHandoffParams( const JsonValue& schema, const std::string& name )
			{
				JsonValue props = schema.get( "properties" );
				const auto add = [&]( const char* key, JsonValue p ) {
					p.set( "description", JsonValue::MakeString( FindCompactPropDoc( name, key ) ) );
					props.set( key, p );
				};
				if( name == "build_element" ) {
					add( "pieces",       StringArrayProp( "" ) );
					add( "construction", StringArrayProp( "" ) );
				}
				add( "ticket",       StringProp( "" ) );
				add( "completion",   StringProp( "" ) );
				add( "promptOffset", NumberProp( "" ) );
				return ObjectProp( "", props, std::vector<std::string>() );
			}

			//! Doc 93 P4: what the external form of two staged-build verbs takes beyond
			//! the in-app one: an empty `elements` (ends the plan), and place_element's
			//! baseHeadVersion.
			JsonValue WithStagedBuildParams( const JsonValue& schema, const std::string& name )
			{
				JsonValue props = schema.get( "properties" );
				if( name == "file_build_plan" ) {
					JsonValue elements = JsonValue::MakeObject();
					for( const auto& m : props.get( "elements" ).members() )
						if( m.first != "minItems" ) elements.set( m.first, m.second );
					props.set( "elements", elements );
				} else {
					// {uuid,revision}, as every edit verb declares it: Gemini rejects an OBJECT with no properties.
					JsonValue base = BaseHeadVersionSchema();
					base.set( "description", JsonValue::MakeString( FindCompactPropDoc( name, "baseHeadVersion" ) ) );
					props.set( "baseHeadVersion", base );
				}
				JsonValue out = JsonValue::MakeObject();
				for( const auto& m : schema.members() ) out.set( m.first, m.first == "properties" ? props : m.second );
				return out;
			}

			//! The external-class form of one tool: compact description (the
			//! autonomy refusal note, if any, is kept as the prefix), compact
			//! schema, annotations untouched.
			JsonValue CompactTool( const JsonValue& tool, McpSessionClass cls, AgentAutonomy autonomy )
			{
				const std::string name = tool.get( "name" ).asString();
				const char* compact = FindCompactToolDoc( name );
				JsonValue out = JsonValue::MakeObject();
				// Doc 92 S11 (budget): the posture refusal notes shrink to a short
				// tag in the compact classes.  The refusal a call returns still
				// names the posture and how to relaunch (AgentRpc.cpp), and the
				// long InProcess text is unchanged.
				auto shortPrefix = []( const std::string& p ) -> std::string {
					if( p.rfind( "[REFUSED under --agent-autonomy=read", 0 ) == 0 ) return "[REFUSED: read-only session] ";
					if( p.rfind( "[UNAVAILABLE at --agent-autonomy=propose", 0 ) == 0 ) return "[REFUSED at propose autonomy] ";
					return p;
				};
				for( const auto& m : tool.members() ) {
					if( m.first == "description" && !compact ) {
						const std::string& orig = m.second.asString();
						const std::size_t e = ( !orig.empty() && orig[0] == '[' ) ? orig.find( "] " ) : std::string::npos;
						out.set( "description", JsonValue::MakeString( e == std::string::npos ? orig :
							shortPrefix( orig.substr( 0, e + 2 ) ) + orig.substr( e + 2 ) ) );
					} else if( m.first == "description" && compact ) {
						const std::string& orig = m.second.asString();
						std::string prefix;
						if( !orig.empty() && orig[0] == '[' ) {
							const std::size_t e = orig.find( "] " );
							if( e != std::string::npos ) prefix = shortPrefix( orig.substr( 0, e + 2 ) );
						}
						std::string d = prefix + compact;
						if( name != "read_skill" )
							d += " More: read_skill{name:\"tool:" + name + "\"}";
						out.set( "description", JsonValue::MakeString( d ) );
					} else if( m.first == "inputSchema" ) {
						const JsonValue schema = CompactSchema( m.second, cls, autonomy, name, std::string() );
						out.set( "inputSchema", IsCompletionHandoffTool( name ) ? WithHandoffParams( schema, name )
							: name == "file_build_plan" || name == "place_element" ? WithStagedBuildParams( schema, name ) : schema );
					} else {
						out.set( m.first, m.second );
					}
				}
				return out;
			}

			//! tools/list for `cls`: InProcess is the long, unfiltered list
			//! (long text, 54 tools; its annotations follow the S3 review: destructiveHint widened); every other class gets
			//! only the routable tools, with compact text.
			JsonValue BuildToolsList( AgentAutonomy autonomy, McpSessionClass cls, const AgentSession* session )
			{
				const JsonValue full = BuildToolsListFull( autonomy );
				if( cls == McpSessionClass::InProcess ) {
					// Long text, unfiltered -- except the doc 92 S10 lifecycle verbs, which an
					// InProcess (never armed) session cannot route (advertised <=> routable).
					JsonValue in = JsonValue::MakeArray();
					for( std::size_t i = 0; i < full.size(); ++i )
						if( IsRoutableTool( full.at( i ).get( "name" ).asString(), cls, autonomy, session ) ) in.push_back( full.at( i ) );
					return in;
				}
				JsonValue out = JsonValue::MakeArray();
				for( std::size_t i = 0; i < full.size(); ++i ) {
					const JsonValue& t = full.at( i );
					if( !IsRoutableTool( t.get( "name" ).asString(), cls, autonomy, session ) ) continue;
					out.push_back( CompactTool( t, cls, autonomy ) );
				}
				return out;
			}

			//------------------------------------------------------------------
			// Doc 93 P6: strict arguments for external sessions.
			//
			// A live test called validate{"document": ...} (the real name is
			// `text`); the dispatcher ignored the unknown argument and validated
			// the OPEN scene instead, a confident answer to a question nobody
			// asked.  An external class now refuses an unknown argument with
			// -32602 before anything runs.  The valid names are read from the
			// very schema tools/list serves for the same class and autonomy
			// (CompactTool), so the two cannot drift apart.
			//------------------------------------------------------------------

			std::size_t EditDistance( const std::string& a, const std::string& b )
			{
				std::vector<std::size_t> prev( b.size() + 1 ), cur( b.size() + 1 );
				for( std::size_t j = 0; j <= b.size(); ++j ) prev[j] = j;
				for( std::size_t i = 1; i <= a.size(); ++i ) {
					cur[0] = i;
					for( std::size_t j = 1; j <= b.size(); ++j ) {
						const std::size_t sub = prev[j - 1] + ( a[i - 1] == b[j - 1] ? 0 : 1 );
						cur[j] = std::min( std::min( prev[j] + 1, cur[j - 1] + 1 ), sub );
					}
					prev.swap( cur );
				}
				return prev[b.size()];
			}

			//! The inputSchema tools/list serves for `tool` in this class and
			//! autonomy (null JSON when the tool is not listed).  Built once per
			//! (class, autonomy, tool); the build is the same code tools/list runs.
			JsonValue ListedInputSchema( const std::string& tool, McpSessionClass cls, AgentAutonomy autonomy )
			{
				static std::mutex mu;
				static std::map<std::string, JsonValue> cache;
				static std::map<int, JsonValue> fullByAutonomy;
				const std::string key = std::to_string( static_cast<int>( cls ) ) + "/" +
				                        std::to_string( static_cast<int>( autonomy ) ) + "/" + tool;
				std::lock_guard<std::mutex> lock( mu );
				const auto hit = cache.find( key );
				if( hit != cache.end() ) return hit->second;
				auto fit = fullByAutonomy.find( static_cast<int>( autonomy ) );
				if( fit == fullByAutonomy.end() )
					fit = fullByAutonomy.insert( std::make_pair( static_cast<int>( autonomy ), BuildToolsListFull( autonomy ) ) ).first;
				JsonValue schema;   // null
				const JsonValue& full = fit->second;
				for( std::size_t i = 0; i < full.size(); ++i )
					if( full.at( i ).get( "name" ).asString() == tool ) {
						schema = CompactTool( full.at( i ), cls, autonomy ).get( "inputSchema" );
						break;
					}
				cache[key] = schema;
				return schema;
			}

			//! Walk `value` against `schema`; on the first object with a key the
			//! schema does not declare, fill the refusal text.  Nested objects are
			//! checked where the schema spells their members (an object schema with
			//! no `properties`, e.g. baseHeadVersion, is opaque and passes).
			//! Arguments a verb reads although its schema does not list them, because reading them is how it
			//! gives the real reason: replace_geometry_scaffold has no volume_bank, and `tone` is that
			//! family's argument, so a call that sends it is told volume_bank cannot replace a form, not
			//! that `tone` is unknown.  (The source audit in AgentMcpAdapterTest lists the same pair.)
			bool IsReadForItsRefusal( const std::string& tool, const std::string& key )
			{
				return tool == "replace_geometry_scaffold" && key == "tone";
			}

			bool FindUnknownArgument( const std::string& tool, const JsonValue& value, const JsonValue& schema, const std::string& path,
			                          bool topLevel, std::string& outWhat, std::string& outClosest,
			                          std::string& outValid )
			{
				if( value.isArray() ) {
					const JsonValue* items = schema.find( "items" );
					if( !items || !items->isObject() ) return false;
					for( std::size_t i = 0; i < value.size(); ++i )
						if( FindUnknownArgument( tool, value.at( i ), *items, path + "[" + std::to_string( i ) + "]",
						                         false, outWhat, outClosest, outValid ) ) return true;
					return false;
				}
				if( !value.isObject() ) return false;
				const JsonValue* props = schema.find( "properties" );
				const bool declared = props && props->isObject() && !props->members().empty();
				if( !declared && !topLevel ) return false;   // opaque nested object
				std::vector<std::string> names;
				if( declared ) for( const auto& p : props->members() ) names.push_back( p.first );
				for( const auto& m : value.members() ) {
					if( topLevel && m.first == "_meta" ) continue;   // MCP's own envelope key, never an argument of ours
					if( topLevel && IsReadForItsRefusal( tool, m.first ) ) continue;
					bool known = false;
					for( const std::string& n : names ) if( n == m.first ) { known = true; break; }
					if( !known ) {
						outWhat = path.empty() ? m.first : path + "." + m.first;
						outClosest.clear();
						std::size_t best = ~static_cast<std::size_t>( 0 );
						for( const std::string& n : names ) {
							const std::size_t d = EditDistance( m.first, n );
							if( d < best ) { best = d; outClosest = n; }
						}
						outValid.clear();
						for( const std::string& n : names ) outValid += ( outValid.empty() ? "" : ", " ) + n;
						return true;
					}
					const JsonValue* child = props ? props->find( m.first ) : nullptr;
					if( child && FindUnknownArgument( tool, m.second, *child,
					                                  path.empty() ? m.first : path + "." + m.first,
					                                  false, outWhat, outClosest, outValid ) ) return true;
				}
				return false;
			}

			//! Empty when `arguments` are all declared; otherwise the -32602 text.
			std::string UnknownArgumentMessage( const std::string& tool, const JsonValue& arguments,
			                                    McpSessionClass cls, AgentAutonomy autonomy )
			{
				const JsonValue schema = ListedInputSchema( tool, cls, autonomy );
				if( !schema.isObject() ) return std::string();
				std::string what, closest, valid;
				if( !FindUnknownArgument( tool, arguments, schema, std::string(), true, what, closest, valid ) ) return std::string();
				std::string msg = "Invalid params: unknown argument '" + what + "' for " + tool + ". ";
				if( valid.empty() ) msg += tool + " takes no arguments here.";
				else msg += "Closest valid name: '" + closest + "'. Valid names: " + valid + ".";
				msg += " Nothing was run.";
				return msg;
			}

			//! Build the internal AgentRpc JSON-RPC request line for a
			//! `tools/call {name,arguments}` -- reusing the wrapped
			//! dispatcher's OWN method names and param shapes verbatim (this
			//! adapter performs NO param translation: MCP tool `arguments`
			//! ARE the AgentRpc `params` object, unchanged).
			std::string BuildInternalRequest( const std::string& toolName, const JsonValue& arguments )
			{
				JsonValue req = JsonValue::MakeObject();
				req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
				req.set( "id", JsonValue::MakeNumber( 1.0 ) );   // internal id -- discarded, never surfaced to the MCP caller
				req.set( "method", JsonValue::MakeString( toolName ) );
				req.set( "params", arguments );
				return JsonSerialize( req );
			}

			//! MCP CallToolResult: {content:[...], isError}.
			JsonValue MakeCallToolResult( const JsonValue& content, bool isError )
			{
				JsonValue result = JsonValue::MakeObject();
				result.set( "content", content );
				result.set( "isError", JsonValue::MakeBool( isError ) );
				return result;
			}

			//! A {type:"text", text:...} MCP content block.
			JsonValue TextBlock( const std::string& text )
			{
				JsonValue b = JsonValue::MakeObject();
				b.set( "type", JsonValue::MakeString( "text" ) );
				b.set( "text", JsonValue::MakeString( text ) );
				return b;
			}

			//! A {type:"image", data:<base64>, mimeType:...} MCP content block.
			JsonValue ImageBlock( const std::string& base64Data, const std::string& mimeType )
			{
				JsonValue b = JsonValue::MakeObject();
				b.set( "type", JsonValue::MakeString( "image" ) );
				b.set( "data", JsonValue::MakeString( base64Data ) );
				b.set( "mimeType", JsonValue::MakeString( mimeType ) );
				return b;
			}

			//----------------------------------------------------------------
			// Doc 92 S5: resources and prompts.
			//----------------------------------------------------------------

			const std::size_t kMaxPromptDescriptionBytes = 2000;

			//! A parsed rise:// resource URI.  `kind` is "skills", "tools" or
			//! "scene"; `name` the skill / verb (empty for scene); `section` the
			//! #fragment.  No percent-decoding is done, so an encoded traversal
			//! is just an unsafe name that AgentSession::ReadSkill refuses.
			struct RiseUri
			{
				std::string kind, name, section;
				bool        hasQuery = false;   //!< scene only: ?offset=N&byteOffset=M
				std::size_t offset = 0, byteOffset = 0;
				bool        hasIf = false;      //!< ?uuid=U&rev=R: the ifHeadVersion of a continuation
				std::size_t ifUuid = 0, ifRev = 0;
			};

			bool ParseRiseUri( const std::string& uri, RiseUri& out, std::string& err )
			{
				static const std::string kScheme = "rise://";
				if( uri.compare( 0, kScheme.size(), kScheme ) != 0 ) {
					err = "unknown resource '" + uri + "': URIs are rise://skills/<name>[#section], rise://tools/<verb>, rise://scene/document";
					return false;
				}
				std::string rest = uri.substr( kScheme.size() );
				const std::size_t qmark = rest.find( '?' );
				if( qmark != std::string::npos ) {
					// rise://scene/document?offset=N&byteOffset=M -- the only URI with a query.
					const std::string q = rest.substr( qmark + 1 );
					rest.erase( qmark );
					out.hasQuery = true;
					std::size_t pos = 0;
					while( pos <= q.size() && !q.empty() ) {
						std::size_t amp = q.find( '&', pos );
						if( amp == std::string::npos ) amp = q.size();
						const std::string kv = q.substr( pos, amp - pos );
						const std::size_t eq = kv.find( '=' );
						const std::string key = kv.substr( 0, eq == std::string::npos ? kv.size() : eq );
						const std::string val = eq == std::string::npos ? std::string() : kv.substr( eq + 1 );
						bool digits = !val.empty() && val.size() <= 15;
						for( char c : val ) if( c < '0' || c > '9' ) digits = false;
						if( !digits || ( key != "offset" && key != "byteOffset" && key != "uuid" && key != "rev" ) ) {
							err = "unknown resource '" + uri + "': the query is ?offset=N&byteOffset=M[&uuid=U&rev=R] (non-negative integers)";
							return false;
						}
						const std::size_t num = static_cast<std::size_t>( std::stoull( val ) );
						if( key == "offset" ) out.offset = num;
						else if( key == "byteOffset" ) out.byteOffset = num;
						else if( key == "uuid" ) { out.ifUuid = num; out.hasIf = true; }
						else { out.ifRev = num; out.hasIf = true; }
						pos = amp + 1;
						if( amp == q.size() ) break;
					}
				}
				const std::size_t hash = rest.find( '#' );
				if( hash != std::string::npos ) {
					out.section = rest.substr( hash + 1 );
					rest.erase( hash );
				}
				const std::size_t slash = rest.find( '/' );
				if( slash == std::string::npos ) {
					err = "unknown resource '" + uri + "'";
					return false;
				}
				out.kind = rest.substr( 0, slash );
				out.name = rest.substr( slash + 1 );
				if( out.hasQuery && out.kind != "scene" ) { err = "unknown resource '" + uri + "'"; return false; }
				if( out.kind == "scene" ) {
					if( out.name != "document" || hash != std::string::npos ) { err = "unknown resource '" + uri + "'"; return false; }
					return true;
				}
				if( out.kind == "tools" ) {
					if( out.name.empty() || hash != std::string::npos ) { err = "unknown resource '" + uri + "'"; return false; }
					return true;
				}
				if( out.kind == "skills" ) {
					// Tool guides are rise://tools/<verb> only; no rise://skills/tool:<verb> alias.
					if( out.name.compare( 0, 5, "tool:" ) == 0 ) { err = "unknown resource '" + uri + "': tool guides are rise://tools/<verb>"; return false; }
					if( out.name.empty() ) { err = "unknown resource '" + uri + "': a skill resource needs a name"; return false; }
					if( hash != std::string::npos && out.section.empty() ) { err = "unknown resource '" + uri + "': empty #section"; return false; }
					return true;
				}
				err = "unknown resource '" + uri + "'";
				return false;
			}

			JsonValue MakeResourceEntry( const std::string& uri, const std::string& name, const std::string& title,
			                             const std::string& description, const char* mime )
			{
				JsonValue e = JsonValue::MakeObject();
				e.set( "uri", JsonValue::MakeString( uri ) );
				e.set( "name", JsonValue::MakeString( name ) );
				if( !title.empty() ) e.set( "title", JsonValue::MakeString( title ) );
				e.set( "description", JsonValue::MakeString( description ) );
				e.set( "mimeType", JsonValue::MakeString( mime ) );
				return e;
			}

			JsonValue MakePromptArg( const char* name, const char* description, bool required )
			{
				JsonValue a = JsonValue::MakeObject();
				a.set( "name", JsonValue::MakeString( name ) );
				a.set( "description", JsonValue::MakeString( description ) );
				a.set( "required", JsonValue::MakeBool( required ) );
				return a;
			}

			JsonValue BuildPromptsList()
			{
				JsonValue arr = JsonValue::MakeArray();
				{
					JsonValue p = JsonValue::MakeObject();
					p.set( "name", JsonValue::MakeString( "rise_build_scene" ) );
					p.set( "title", JsonValue::MakeString( "Build a RISE scene" ) );
					p.set( "description", JsonValue::MakeString(
						"The clean-room recipe for building a scene from a description: elements authored alone in a local frame, then composed." ) );
					JsonValue args = JsonValue::MakeArray();
					args.push_back( MakePromptArg( "description", "What to build, e.g. \"a lighthouse at dusk\".", true ) );
					p.set( "arguments", args );
					arr.push_back( p );
				}
				{
					JsonValue p = JsonValue::MakeObject();
					p.set( "name", JsonValue::MakeString( "rise_review_render" ) );
					p.set( "title", JsonValue::MakeString( "Review the current render" ) );
					p.set( "description", JsonValue::MakeString(
						"Render the current scene and critique it: composition, lighting, materials, and what to change next." ) );
					p.set( "arguments", JsonValue::MakeArray() );
					arr.push_back( p );
				}
				return arr;
			}

			//! What this session can do with an edit: Commit applies it, Stage queues a
			//! proposal the user approves in the window (GuiReview / InProcess at
			//! Propose), ReadOnly refuses (Read autonomy, or Headless at Propose,
			//! which has no review queue).
			enum class EditPosture { Commit, Stage, ReadOnly };

			EditPosture PostureFor( McpSessionClass cls, AgentAutonomy autonomy )
			{
				if( autonomy == AgentAutonomy::Commit ) return EditPosture::Commit;
				if( autonomy == AgentAutonomy::Propose && cls != McpSessionClass::Headless ) return EditPosture::Stage;
				return EditPosture::ReadOnly;
			}

			std::string BuildScenePromptText( const std::string& description, EditPosture posture, McpSessionClass cls, bool readOnlyFlag )
			{
				// Doc 93 P4: a session that commits is offered the plan and the five
				// clean-room passes; the other two postures have neither.
				// Doc 93 P6: the external working guide leads every reading list.
				const std::string guide = cls == McpSessionClass::InProcess ? std::string()
					: "read_skill{name:\"working-with-rise\"} first (how to work here), then ";
				if( posture == EditPosture::Commit ) {
					std::string c =
						"Build this RISE scene: " + description + "\n\n"
						"Recommended route. Nothing enforces it: ordinary edits work at any point.\n"
						"1. Read first: " + guide + "read_skill (index), then the skills that fit (scene-skeleton-and-conventions, "
						"modeling-workflow-and-geometry, lighting-recipes), then read_document.\n"
						"2. Plan: split the scene into a handful of ELEMENTS (a hero object, its props) and declare them with "
						"file_build_plan. RISE then records each chunk against the active element and gives every element one root object.\n"
						"3. Build the active element: build_element returns a focused prompt to answer in a subagent. Or author it yourself with "
						"insert_chunks (referenced chunks BEFORE their referrers), AS IF IT STOOD ALONE, in a local frame: base-centre at the origin, "
						"+Y up, facing +Z; every chunk name starts with `<element>_`; its own painters and materials; no cameras, lights or ground. "
						"Check every result's status, fix rejected chunks and resubmit them whole once; do not silently drop anything.\n"
						"4. finish_element shows the element alone, close up, and opens the next one; reopen_element goes back. "
						"place_element puts an element into the scene; propose_patch on an object's `position` moves one object.\n"
						"5. Then the whole scene: insert the ground and any backdrop yourself, then run light_scene, populate_scene, "
						"environment_scene and frame_scene, each answered the same way. "
						"scene_inventory shows where everything landed.\n"
						"6. Look: render{imageMaxEdge:256}, then fix the biggest problem first (framing, exposure, materials) and render again. "
						"revert_to_revision backs out a bad edit.\n";
					if( cls == McpSessionClass::GuiFull )
						c += "This is the user's open RISE window: every edit appears live and is one step on their undo stack, "
						     "labelled with your client name. Prefer one insert_chunks per element over many single inserts, "
						     "so each element is one undo step.\n";
					return c;
				}
				std::string t =
					"Build this RISE scene: " + description + "\n\n"
					"Method (clean-room construction):\n"
					"1. Read first: " + guide + "read_skill (index), then the skills that fit (scene-skeleton-and-conventions, "
					"modeling-workflow-and-geometry, lighting-recipes). read_document, then read_schema for the chunk kinds you will use.\n"
					"2. Split the scene into a handful of ELEMENTS (a hero object, its props). "
					"Author each element AS IF IT STOOD ALONE, in a local frame: origin at its base-centre (lowest point at y = 0, "
					"centred on x = 0, z = 0), +Y up, facing +Z, about the height you decide for it. Lift and placement come later, not in construction.\n"
					"3. Prefix EVERY chunk name of an element with `<element>_` (painters, materials, geometry, object). "
					"An element is self-contained: its own painters and materials, ending in at least one standard_object. "
					"Do NOT put cameras, lights, film, rasterizers, a ground plane or any world placement inside an element.\n";
				switch( posture ) {
					case EditPosture::Commit: break;   // returned above
					case EditPosture::Stage:
						t +=
							"4. This session is in REVIEW: edits are STAGED as proposals the user approves in the RISE window; nothing lands until then. "
							"Stage each element with insert_chunks (referenced chunks BEFORE their referrers), then ask the user to approve, "
							"re-read the document, and validate. Fix rejected chunks and resubmit them whole once.\n"
							"5. Compose the same way, in later proposals: place each element by setting its standard_object `position` (and `orientation`, `scale`) "
							"with propose_patch (target the object's name, param `position`, value \"x y z\"), then add ground, lights and the camera.\n"
							"6. After approval, look: render{imageMaxEdge:256}, and propose the fix for the biggest problem first.\n";
						break;
					case EditPosture::ReadOnly:
						t +=
							"4. NOTE: this session cannot edit the document (read-only posture: edits are refused, and there is no review queue). "
							"Do not call insert_chunks or propose_patch. Instead write the element plan and the chunk text you WOULD insert, "
							"validate{text} each candidate chunk set, and tell the user " +
							std::string( ( cls == McpSessionClass::GuiReview || cls == McpSessionClass::GuiFull )
								? "to allow edits in the RISE app's Harness access setting"
								: readOnlyFlag ? "to relaunch without --read-only"
								: "to relaunch with --agent-autonomy=commit" ) + " to apply it.\n"
							"5. Compose on paper: for each element give its standard_object `position` (x, 0, z), then the ground, key and fill area lights, and the camera.\n"
							"6. render shows the CURRENT scene only; use it to check the starting point.\n";
						break;
				}
				return t;
			}

			std::string ReviewRenderPromptText()
			{
				return
					"Review the current RISE scene visually.\n"
					"1. render{imageMaxEdge:256} from the scene camera, and look at the image. scene_inventory reports where every object sits "
					"in the frame (coverage, off-frame, occluded).\n"
					"2. Judge, in order: composition and framing; lighting (key direction, shadow softness, exposure: blown or crushed regions); "
					"materials (do surfaces read as what they are?); scale and placement (floating or intersecting objects).\n"
					"3. Report a short ranked list of the problems you see, each with the specific edit that would fix it (which chunk, which parameter). "
					"Do not edit unless asked: this is a review.\n";
			}

			//! The tool names this adapter recognizes (AgentMcpAdapterTest pins the count) --
			//! shared between tools/list and tools/call's unknown-name check.
			bool IsKnownToolName( const std::string& name )
			{
				static const char* const kNames[] = {
					"read_document", "read_schema", "read_skill", "validate",
					"file_build_plan",   // G2 (2026-08-10): read-safe, the build-plan gate's unblock
					"finish_element",   // S1 (2026-08-11): read-safe, closes the active element (renders)
					"reopen_element",   // S1 (2026-08-11): read-safe, re-enters an element's window
					// S2 (2026-08-11): the two CLEAN-ROOM construction verbs, the core
					// of the staged build protocol.  Both MUTATE.  They were advertised
					// by tools/list from the day they landed but were omitted HERE, so
					// every tools/call for them answered -32601 (fixed 2026-08-19; the
					// advertised-implies-routable invariant is now pinned by
					// AgentMcpAdapterTest so no future verb can land half-wired).
					"build_element", "place_element",
					"imagine_scene",    // Arc 77 Phase 2 (2026-08-11): read-safe, the gate's OTHER unblock
					// Doc 90 slice R1 (2026-08-22): read-safe -- it re-points a
					// per-session bookmark (which completed render the next
					// render is shown beside) and touches the Document not at
					// all.  Unlike the two above it unblocks no gate; it is
					// here on the read-safe test alone.
					"set_render_anchor",
					"propose_patch", "propose_patches", "insert_chunk", "insert_chunks",
					"insert_material_scaffold", "insert_geometry_scaffold",
					"replace_geometry_scaffold",   // R2 (2026-08-10): one-call form revision
					"remove_chunk",
					"remove_chunks",
					"collapse_to_instances",   // 88 step 2 (2026-08-19): MUTATING, the condition-C rewrite verb
					"vary_material",           // 88 S5 (2026-08-20): MUTATING, the condition-D rewrite verb
					"fix_blend_scale",         // cat plan item 1 (2026-08-25): MUTATING, the condition-J rewrite verb
					"add_wear",                // GEOMETRY_SHADING_SIGNALS sec 11 (2026-08-30): MUTATING, the condition-L rewrite verb
					"add_wetness",             // WETNESS_COAT_DESIGN sec 6/13 (2026-08-31): MUTATING, the condition-P rewrite verb
					"make_fabric",             // CLOTH_FABRIC_DESIGN 9.7 (2026-09-02): MUTATING, the fabric conversion verb
					"add_fuzz",                // CLOTH_FABRIC_DESIGN Phase 3 (2026-09-03): MUTATING, the fuzz-shell verb
					"revert_to_revision",      // doc 90 R2 (2026-08-23): MUTATING, the ratchet's way back
					"render", "render_status", "render_wait", "render_cancel",
					// Simulation M5 (2026-11-23): read-safe sim_list/sim_status/sim_wait;
					// sim_bake/sim_cancel/sim_live_start/sim_live_stop/sim_seek need commit.
					"sim_list", "sim_status", "sim_wait", "sim_bake", "sim_cancel",
					"render_job_start", "render_job_status", "render_job_wait", "render_job_cancel",   // doc 92 S11
					"sim_live_start", "sim_live_stop", "sim_seek",
					// GUI status pass (2026-11-26): read-safe sim_cache/sim_param_get;
					// sim_param_set is the validated, undoable parameter edit (commit).
					"sim_cache", "sim_param_get", "sim_param_set",
					"read_image", "read_viewport", "query_object_at",
					"scene_inventory",   // Arc 80 (2026-08-12): read-safe, the FORWARD "where is everything" inventory
					"light_scene",       // Arc 81 (2026-08-12): MUTATING, the clean-room lighting pass
					"populate_scene",    // Arc 82 (2026-08-12): MUTATING, the clean-room population pass
					"environment_scene", // Arc 83 slice 5 (2026-08-13): MUTATING, the clean-room environment pass
					"frame_scene",       // Arc 83 slice 6 (2026-08-13): MUTATING, the clean-room framing pass
					"compare_to_reference",
					"set_reference_image",   // doc 93 P3: read-safe session state (Headless/GuiFull only; see IsRoutableTool)
					"list_proposals", "resolve_proposal",
					"save_scene", "new_scene",  // doc 92 S10: scene lifecycle (external classes only; see IsRoutableTool)
					"open_scene", "close_scene", // doc 94 Q2: the window's scene (GuiFull only; see IsRoutableTool)
					"app_state", "read_log", "undo", "redo",   // doc 94 Q1/Q3 (external classes only; see IsRoutableTool)
					"view", "select",                          // doc 94 Q5 (GuiFull only; see IsRoutableTool)
					"graph",                                   // doc 94 Q7 (GuiFull only; see IsRoutableTool)
					"timeline"   // doc 94 Q4 (GuiFull only; see IsRoutableTool)
				};
				for( const char* n : kNames ) if( name == n ) return true;
				return false;
			}

			//! Doc 92 S3: "advertised <=> routable".  The ONE predicate behind
			//! both tools/list and the tools/call name check, per session class.
			//! InProcess (tests, in-app) is every known tool.  External classes
			//! hide what cannot work or must not be reachable there.
			bool IsRoutableTool( const std::string& name, McpSessionClass cls, AgentAutonomy autonomy, const AgentSession* session )
			{
				if( !IsKnownToolName( name ) ) return false;
				// Doc 92 S10: the lifecycle verbs write files through the project-root
				// jail, so only an ARMED external class can use them.  InProcess
				// (tests, in-app: never armed) and every Propose posture (the
				// dispatcher refuses them) do not see them.  GuiReview is covered by
				// both rules.
				//   Doc 94 Q2 (owner ruling 1): under Full control new_scene creates the
				// file and opens it IN THE WINDOW, and open_scene / close_scene open and
				// clear the window's scene.  Those two have no headless meaning: a
				// headless session is bound to the one file it was launched on, and
				// new_scene is its only re-target (a session on another file is another
				// `rise mcp --scene`).
				if( name == "open_scene" || name == "close_scene" )
					return cls == McpSessionClass::GuiFull && autonomy == AgentAutonomy::Commit;
				if( name == "save_scene" || name == "new_scene" ) {
					if( cls == McpSessionClass::InProcess || cls == McpSessionClass::GuiReview ) return false;
					if( autonomy == AgentAutonomy::Propose ) return false;
					return true;
				}
				// Doc 93 P3: the verbs whose pictures come from files under the
				// project root, plus the comparison they feed.  Headless and
				// GuiFull, statically (the list does not change when a reference is
				// registered; with none, compare_to_reference says what to call).
				//   InProcess is never armed, so it has no root to read from:
				// set_reference_image is absent there and the other two keep their
				// in-app meaning (provider picture, host references).
				//   GuiReview: the in-app agent under Propose may imagine and
				// compare, but with pictures that never come from a path it names;
				// nothing on the Propose surface reads a file it names, and the user
				// who granted Review was asked about edits, not files.  So the two
				// path verbs stay hidden there, and compare_to_reference still
				// follows a host-registered reference, as before.
				// Doc 94 Q1/Q3: what the window shows, and its shared history.  External
				// commit classes only: the in-app agent has its own window (kToolDefs is
				// frozen), and a Review grant was asked about edits, not the window's state
				// or log.  app_state and read_log also answer headless (the scene part; the
				// process's log); undo and redo need the window's history.
				if( name == "app_state" || name == "read_log" )
					return cls == McpSessionClass::Headless || cls == McpSessionClass::GuiFull;
				if( name == "undo" || name == "redo" )
					return cls == McpSessionClass::GuiFull && autonomy == AgentAutonomy::Commit;
				// Doc 94 Q5: the window's view and selection.  Main-thread window state: a headless session has
				// none, the in-app agent has the window itself, and a Review grant was asked about edits.
				// Doc 94 Q4: the window's transport.  Hidden headless (no playhead) and wherever undo is.
				// Doc 94 Q7: graph edits go through the window's controller and the canvas's gates; headless has neither.
				if( name == "view" || name == "select" || name == "timeline" || name == "graph" )
					return cls == McpSessionClass::GuiFull && autonomy == AgentAutonomy::Commit;
				if( name == "set_reference_image" || name == "imagine_scene" || name == "compare_to_reference" ) {
					if( cls == McpSessionClass::Headless || cls == McpSessionClass::GuiFull ) return true;
					if( cls == McpSessionClass::InProcess ) return name != "set_reference_image";
					return name == "compare_to_reference" && session && session->HasReferenceImages();
				}
				if( cls == McpSessionClass::InProcess ) return true;
				static const char* const kHiddenExternal[] = {
					// approving proposals is the human's call (S3 -> S9)
					"resolve_proposal",
					// the async preview family: stdio/HTTP renders are synchronous
					"render_status", "render_wait", "render_cancel"
				};
				for( const char* h : kHiddenExternal ) if( name == h ) return false;
				// Doc 93 P2: the clean-room verbs hand their completion to the harness,
				// so they need no provider.  They commit, so no Propose posture has them
				// (GuiReview included: composite passes have no staged form).
				if( IsCompletionHandoffTool( name ) ) return autonomy != AgentAutonomy::Propose && cls != McpSessionClass::GuiReview;
				// Doc 93 P4: the staged build is offered, never compelled (HasStagedBuild).
				if( name == "file_build_plan" || name == "finish_element" || name == "reopen_element" || name == "place_element" )
					return HasStagedBuild( cls, autonomy );
				if( name == "list_proposals" ) return cls == McpSessionClass::GuiReview;
				// The simulation control verbs are shown to both commit classes (GuiReview gets none: they are
				// neither read-safe nor propose-safe, below).  Doc 92 S7: a bake is confined to <root>/caches/,
				// carries the session's label, is stopped by Revoke, and an external sim_cancel reaches only that
				// session's own bakes.  Doc 93 P5: a live run belongs to the session that started it, ends with it
				// (Revoke included), is listed in the activity feed, and never replaces, stops or moves playback
				// the user started (SceneEditController, "Playback an external harness drives").  Headless the
				// three live verbs answer supported:false.
				// Doc 92 §3.2 / S11: render jobs write under the project root, so
				// the review class (which may only stage) never sees them; the
				// commit classes do (they are jailed, S7).
				if( name.compare( 0, 11, "render_job_" ) == 0 ) return cls != McpSessionClass::GuiReview;
				// Headless + Propose: External authority but no controller, so the six
				// propose-safe edit verbs refuse every call (no queue to stage into), and
				// their staging note points at the hidden list_proposals/resolve_proposal.
				if( cls == McpSessionClass::Headless && autonomy == AgentAutonomy::Propose &&
				    AgentRpcVerbIsProposeSafe( name ) ) return false;
				// Under Propose the dispatcher refuses everything outside these two
				// sets, so the review class advertises exactly them.
				if( cls == McpSessionClass::GuiReview )
					return AgentRpcVerbIsReadSafe( name ) || AgentRpcVerbIsProposeSafe( name );
				return true;
			}
		}

		namespace
		{
			//! Doc 92 S7: every non-InProcess class gets output-path
			//! containment, armed HERE -- before the session is handed to the
			//! dispatcher, so it is in force for the first request and no wire
			//! call can reach an unarmed session.  The root is the loaded
			//! scene's directory (§3.4).  InProcess (tests, in-app) is left
			//! exactly as it was.
			std::unique_ptr<AgentSession> ArmOutputPathsForClass_( std::unique_ptr<AgentSession> session,
			                                                      McpSessionClass sessionClass )
			{
				if( session && sessionClass != McpSessionClass::InProcess ) {
					session->SetExternalHarness();   // doc 93 P4: parked reads, and the staged build is an offer
					session->ArmOutputPathContainment();
				}
				return session;
			}
		}

		AgentMcpAdapter::AgentMcpAdapter( std::unique_ptr<AgentSession> session, AgentAutonomy autonomy,
		                                  McpSessionClass sessionClass )
			: mDispatcher( new AgentRpcDispatcher( ArmOutputPathsForClass_( std::move( session ), sessionClass ), autonomy ) )
			, mAutonomy( autonomy )
			, mSessionClass( sessionClass )
		{
			// Doc 92 S6: stdio (Headless) keeps a 25 s wait cap, the GUI-hosted
			// classes (served over the serial HTTP loop) 5 s, InProcess the
			// historic 60 s.  The HTTP transport additionally lowers any adapter
			// it fronts to its own cap.
			// Doc 92 S4: every external class guards the two unbounded reads
			// (a whole document or skill whose MCP response would exceed 36 KB).  InProcess
			// (tests, in-app chat) keeps both unguarded.
			if( sessionClass != McpSessionClass::InProcess )
			{
				mDispatcher->SetOutputGuards( AgentRpcDispatcher::kExternalDocumentGuardBytes,
				                              AgentRpcDispatcher::kExternalSkillGuardBytes );
				// Doc 93 P2: an external session never has the host's text completer,
				// so the clean-room verbs hand their completions to the harness.
				mDispatcher->SetCompletionHandoff( true );
				// Doc 93 P6: the external working guide (read_skill, first), the camera facts.
				mDispatcher->SetExternalSurface( true );
				// Doc 94 Q1: read_log reads the log ring; headless installs it with its first session.
				AgentLogRing::Install();
			}
			switch( sessionClass ) {
				case McpSessionClass::Headless:  mDispatcher->SetWaitCapMs( 25000 ); break;
				case McpSessionClass::GuiReview:
				case McpSessionClass::GuiFull:   mDispatcher->SetWaitCapMs( 5000 );  break;
				default: break;
			}
		}

		bool AgentMcpAdapter::SupportsProtocolVersion( const std::string& v )
		{
			return IsSupportedProtocolVersion( v );
		}

		namespace
		{
			//! Doc 93 P6: the one line of `initialize` instructions that points at the
			//! external working guide (skills/agent/working-with-rise.md).
			const char* const kWorkingGuideLine =
				"FIRST read_skill{name:\"working-with-rise\"} (co-editing, edit verbs, what to verify, "
				"build cadence).\n";
		}

		std::string AgentMcpAdapter::InstructionsFor( McpSessionClass cls )
		{
			std::string t =
				"RISE is a physically based renderer; this server edits a .RISEscene document "
				"through typed verbs and renders previews.\n"
				"Edit loop: read_document (note headVersion) -> insert_chunks or propose_patch with "
				"baseHeadVersion (stale = conflict; re-read, retry) -> render{imageMaxEdge:256}. "
				"read_schema lists chunk kinds. Skills (read_skill) are not preloaded; read the relevant one first.\n";
			if( cls != McpSessionClass::InProcess )   // doc 93 P6: the external working guide
				t.insert( t.find( '\n' ) + 1, kWorkingGuideLine );
			switch( cls ) {
				case McpSessionClass::GuiReview:
					t += "Posture: REVIEW. Edits are staged as proposals that the user approves in the "
					     "RISE window; they are not applied until then. Re-read the document after approval.\n";
					break;
				case McpSessionClass::GuiFull:
					t += "Posture: FULL CONTROL. Edits commit immediately and appear live in the user's "
					     "window. Each committed edit is one undo step in the window, labelled with "
					     "your client name, so the user can undo it. revert_to_revision backs out. save_scene "
					     "saves the window's scene; its copyTo writes a copy and leaves the window as it is. "
					     "The user can revoke access at any time.\n";
					break;
				case McpSessionClass::Headless:
					t += "Posture: headless, in-memory document; save_scene writes it (copyTo: a new file "
					     "under the project root), new_scene starts another. Autonomy read refuses edits; "
					     "propose refuses them headless (no review queue); commit applies them (`rise mcp "
					     "--scene` commits unless --read-only; --agent-stdio --mcp defaults to read). "
					     "revert_to_revision backs out.\n";
					break;
				case McpSessionClass::InProcess:
					t += "Mutating verbs follow the session's autonomy posture; refused ones say so.\n";
					break;
			}
			if( cls == McpSessionClass::Headless || cls == McpSessionClass::GuiFull )   // doc 93 P2
				t += "With commit access, build_element, light_scene, populate_scene, environment_scene and "
				     "frame_scene each return a prompt to answer in a subagent; prefer them for whole elements "
				     "and scene-wide passes. file_build_plan (optional) tracks several elements.\n";
			t += "Limits: render previews are capped at 256 px and 16 spp. Responses carry images as "
			     "image blocks (not text).";
			return t;
		}

		std::string AgentMcpAdapter::WaitingProxyInstructions()
		{
			// The InProcess text is posture-neutral; swap its posture line for
			// one that says who decides (the window, once it is reachable).
			std::string t = InstructionsFor( McpSessionClass::InProcess );
			// Doc 93 P6: the window will be an external session, but its guide cannot be read until one is attached.
			t.insert( t.find( '\n' ) + 1, "Once a RISE window is attached, read_skill{name:\"working-with-rise\"} first.\n" );
			const std::string neutral = "Mutating verbs follow the session's autonomy posture; refused ones say so.\n";
			const std::size_t at = t.find( neutral );
			if( at != std::string::npos ) {
				t.replace( at, neutral.size(),
					"Posture: not yet known. No RISE window is reachable; once one is (Settings -> Harness "
					"access), its posture decides whether edits are staged for approval or applied. "
					"Call read_document first.\n" );
			}
			return t;
		}

		AgentMcpAdapter::~AgentMcpAdapter()
		{
		}

		std::string AgentMcpAdapter::HandleLine( const std::string& mcpRequestLine )
		{
			// Doc 93 P2: a response is JSON, so it must be valid UTF-8, but scene text,
			// chunk names and file names are raw bytes and reach it from every verb.
			// Bytes >= 0x80 occur only inside its strings, so replacing the invalid ones
			// cannot change its structure.  The in-app surface is left as it was.
			const auto serve = [&]() {
				const std::string line = HandleLineImpl( mcpRequestLine );
				return mSessionClass == McpSessionClass::InProcess ? line : ReplaceInvalidUtf8( line );
			};
			if( !mTrajectory ) return serve();
			const int64_t startMs = mTrajectory->NowMs();
			const std::string response = serve();
			mTrajectory->Observe( mcpRequestLine, response, startMs );   // never throws
			return response;
		}

		std::string AgentMcpAdapter::HandleLineImpl( const std::string& mcpRequestLine )
		{
			// The id defaults to null: a request that fails to parse (or
			// whose envelope is invalid before we can read an id) responds
			// with id=null, matching AgentRpc's own convention.
			JsonValue idValue = JsonValue::MakeNull();

			try {
				// (1) Parse the line -> -32700 on malformation.
				JsonValue req;
				std::string parseErr;
				if( !JsonParse( mcpRequestLine, req, parseErr ) ) {
					return MakeError( idValue, kParseError, "Parse error: " + parseErr );
				}

				// (2) A top-level ARRAY (JSON-RPC batch) is rejected under EVERY
				// protocol version.  2025-03-26 added batching and 2025-06-18
				// removed it, but accepting batches would also let a body slip
				// past the HTTP transport's mutating-call rate limit
				// (IsMutatingMcpToolCall inspects object bodies only), and no
				// target harness sends them.  Rejected cleanly rather than
				// silently processing only the first element.
				if( req.isArray() ) {
					return MakeError( idValue, kInvalidRequest,
						"Invalid Request: batch (array) requests are not supported" );
				}

				// (3) Envelope must be an object -> else -32600.
				if( !req.isObject() ) {
					return MakeError( idValue, kInvalidRequest, "Invalid Request: not a JSON object" );
				}

				// (4) Echo the id if present (number / string / null are the
				// valid id types; anything else we treat as absent -> null).
				bool hasId = false;
				if( const JsonValue* id = req.find( "id" ) ) {
					if( id->isNumber() || id->isString() || id->isNull() ) { idValue = *id; hasId = true; }
				}

				// (5) `method` must be a string -> else -32600.
				const JsonValue* method = req.find( "method" );
				if( !method || !method->isString() ) {
					return MakeError( idValue, kInvalidRequest, "Invalid Request: missing or non-string 'method'" );
				}
				const std::string& m = method->asString();

				// (6) `params` is optional; when present it must be an object.
				JsonValue params = JsonValue::MakeObject();
				if( const JsonValue* p = req.find( "params" ) ) {
					if( p->isObject() ) params = *p;
					else if( !p->isNull() )
						return MakeError( idValue, kInvalidParams, "Invalid params: 'params' must be an object" );
				}

				//----------------------------------------------------------
				// notifications/initialized -- a TRUE MCP notification: no
				// `id` field at all means no response line, full stop.  This
				// is the one place this adapter's contract diverges from
				// AgentRpcDispatcher's "always respond" convention (that
				// dispatcher's own doc says a request with no id STILL gets
				// a response; MCP notifications never do).  We key strictly
				// on the ABSENCE of an `id` field (not merely id==null,
				// which IS a valid, response-expecting request id in
				// JSON-RPC) so this only fires for genuine notifications.
				//----------------------------------------------------------
				// Any notification (no `id` field at all -- including, but
				// not limited to, "notifications/initialized") is not
				// responded to: MCP callers may send other notifications
				// this adapter does not act on (e.g. future $/cancelled-
				// style additions); silently dropping rather than erroring
				// keeps a forward-compatible posture without inventing
				// behaviour for methods this slice does not implement. A
				// request that merely REUSES the "notifications/..." method
				// NAME but supplies a real `id` is NOT a notification by the
				// JSON-RPC/MCP contract -- it falls through to the ordinary
				// method dispatch below (and, since this adapter does not
				// register a handler for that name, ends up at the
				// method-not-found fallback -- which is the correct,
				// honest outcome for "you gave this an id, so it wasn't a
				// notification, and I don't have a request-shaped handler
				// for it").
				if( !hasId ) {
					return std::string();
				}

				//----------------------------------------------------------
				// initialize -> capability handshake (handled ENTIRELY here;
				// never reaches the wrapped dispatcher, which has no concept
				// of MCP capabilities).
				//----------------------------------------------------------
				if( m == "initialize" ) {
					std::string echoedVersion = kLatestProtocolVersion;
					if( const JsonValue* pv = params.find( "protocolVersion" ) ) {
						// Echo a recognized client version; an unrecognized
						// one is answered with our latest so the client can
						// decide whether to proceed.
						if( pv->isString() && IsSupportedProtocolVersion( pv->asString() ) ) {
							echoedVersion = pv->asString();
						}
					}

					// RISE_MCP_TRACE=1: ground truth for what each harness
					// actually sends.  stderr only; never headers or tokens.
					if( const char* trace = std::getenv( "RISE_MCP_TRACE" ) ) {
						if( trace[0] == '1' && trace[1] == '\0' ) {
							std::string cinfo = "null", caps = "null", reqv = "null";
							if( const JsonValue* ci = params.find( "clientInfo" ) ) cinfo = JsonSerialize( *ci );
							if( const JsonValue* cp = params.find( "capabilities" ) ) caps = JsonSerialize( *cp );
							if( const JsonValue* pv = params.find( "protocolVersion" ) ) reqv = JsonSerialize( *pv );
							std::fprintf( stderr,
								"[rise mcp trace] initialize protocolVersion=%s answered=%s clientInfo=%s capabilities=%s\n",
								reqv.c_str(), echoedVersion.c_str(), cinfo.c_str(), caps.c_str() );
						}
					}

					JsonValue capabilities = JsonValue::MakeObject();
					capabilities.set( "tools", JsonValue::MakeObject() );   // {} = tools capability present, no sub-options
					// Doc 92 S5: resources and prompts, with no subscribe / listChanged (the lists are static).
					capabilities.set( "resources", JsonValue::MakeObject() );
					capabilities.set( "prompts", JsonValue::MakeObject() );

					int major = 0, minor = 0, revision = 0, build = 0;
					bool isDebug = false;
					RISE_API_GetVersion( &major, &minor, &revision, &build, &isDebug );
					char versionBuf[64];
					std::snprintf( versionBuf, sizeof( versionBuf ), "%d.%d.%d", major, minor, revision );

					JsonValue serverInfo = JsonValue::MakeObject();
					serverInfo.set( "name", JsonValue::MakeString( "rise" ) );
					serverInfo.set( "version", JsonValue::MakeString( versionBuf ) );

					JsonValue result = JsonValue::MakeObject();
					result.set( "protocolVersion", JsonValue::MakeString( echoedVersion ) );
					result.set( "capabilities", capabilities );
					result.set( "serverInfo", serverInfo );
					result.set( "instructions", JsonValue::MakeString( InstructionsFor( mSessionClass ) ) );
					return MakeSuccess( idValue, result );
				}

				//----------------------------------------------------------
				// ping -> MCP spec: the server MUST respond with an empty
				// object result (no capability/session semantics attached;
				// a bare liveness check).
				//----------------------------------------------------------
				if( m == "ping" ) {
					return MakeSuccess( idValue, JsonValue::MakeObject() );
				}

				//----------------------------------------------------------
				// Doc 92 S5: resources.  Skills (rise://skills/<name>[#section]),
				// tool guides (rise://tools/<verb>) and the scene document
				// (rise://scene/document).  read_skill stays the guaranteed path
				// for a harness without resources support; every read here goes
				// THROUGH the dispatcher's read_skill / read_document, so the
				// path-safety checks (AgentSession::ReadSkill) and the S4 size
				// guards are the one implementation, not a copy.
				//----------------------------------------------------------
				if( m == "resources/list" ) {
					JsonValue arr = JsonValue::MakeArray();
					const AgentSkillResult idx = AgentSession::ReadSkill( std::string(), std::string(), mSessionClass != McpSessionClass::InProcess );
					for( const AgentSkillEntry& e : idx.index )
						arr.push_back( MakeResourceEntry( "rise://skills/" + e.name, e.name, e.title, e.hook, "text/markdown" ) );
					for( const std::string& v : AgentSession::ListToolGuides() ) {
						// Only guides for tools this session class can route (the tools/list predicate).
						if( !IsRoutableTool( v, mSessionClass, mAutonomy, mDispatcher->Session() ) ) continue;
						arr.push_back( MakeResourceEntry( "rise://tools/" + v, "tool:" + v, std::string(),
							"Full guide for the " + v + " tool.", "text/markdown" ) );
					}
					arr.push_back( MakeResourceEntry( "rise://scene/document", "scene", "Current scene document",
						"The scene as canonical .RISEscene text; one too large for a single result comes as JSON pages (nextUri).", "text/plain" ) );
					JsonValue result = JsonValue::MakeObject();
					result.set( "resources", arr );
					return MakeSuccess( idValue, result );
				}

				if( m == "resources/templates/list" ) {
					JsonValue t = JsonValue::MakeObject();
					t.set( "uriTemplate", JsonValue::MakeString( "rise://skills/{name}" ) );
					t.set( "name", JsonValue::MakeString( "skill" ) );
					t.set( "description", JsonValue::MakeString( "A skill by name; append #<section> (a ## heading slug) for one part." ) );
					t.set( "mimeType", JsonValue::MakeString( "text/markdown" ) );
					JsonValue arr = JsonValue::MakeArray();
					arr.push_back( t );
					JsonValue t2 = JsonValue::MakeObject();
					t2.set( "uriTemplate", JsonValue::MakeString( "rise://scene/document{?offset,byteOffset}" ) );
					t2.set( "name", JsonValue::MakeString( "scene-page" ) );
					t2.set( "description", JsonValue::MakeString( "A page of a large scene document: pass back the next piece offset and byteOffset." ) );
					t2.set( "mimeType", JsonValue::MakeString( "application/json" ) );
					arr.push_back( t2 );
					JsonValue result = JsonValue::MakeObject();
					result.set( "resourceTemplates", arr );
					return MakeSuccess( idValue, result );
				}

				if( m == "resources/read" ) {
					const JsonValue* uriVal = params.find( "uri" );
					if( !uriVal || !uriVal->isString() )
						return MakeError( idValue, kInvalidParams, "Invalid params: 'uri' (string) is required" );
					const std::string uri = uriVal->asString();
					RiseUri ru;
					std::string uerr;
					if( !ParseRiseUri( uri, ru, uerr ) )
						return MakeError( idValue, kInvalidParams, "Invalid params: " + uerr );

					JsonValue args = JsonValue::MakeObject();
					std::string verb;
					if( ru.kind == "scene" ) {
						verb = "read_document";
						if( ru.hasQuery ) {
							args.set( "offset", JsonValue::MakeNumber( static_cast<double>( ru.offset ) ) );
							if( ru.byteOffset != 0 ) args.set( "byteOffset", JsonValue::MakeNumber( static_cast<double>( ru.byteOffset ) ) );
							if( ru.hasIf ) {
								JsonValue iv = JsonValue::MakeObject();
								iv.set( "uuid", JsonValue::MakeNumber( static_cast<double>( ru.ifUuid ) ) );
								iv.set( "revision", JsonValue::MakeNumber( static_cast<double>( ru.ifRev ) ) );
								args.set( "ifHeadVersion", iv );
							}
						}
					} else {
						verb = "read_skill";
						args.set( "name", JsonValue::MakeString( ru.kind == "tools" ? "tool:" + ru.name : ru.name ) );
						if( !ru.section.empty() ) args.set( "section", JsonValue::MakeString( ru.section ) );
					}
					JsonValue innerEnv;
					std::string innerErr;
					if( !JsonParse( mDispatcher->HandleLine( BuildInternalRequest( verb, args ) ), innerEnv, innerErr ) )
						return MakeError( idValue, kInternalError, "internal error: wrapped dispatcher response failed to parse: " + innerErr );
					if( innerEnv.has( "error" ) ) {
						const JsonValue& ie = innerEnv.get( "error" );
						const std::string msg = ie.get( "message" ).isString() ? ie.get( "message" ).asString() : JsonSerialize( ie );
						return MakeError( idValue, kInvalidParams, msg );
					}
					// Name safety and existence were enforced by the read above; now hide
					// guides of tools this class does not route (the tools/list predicate).
					if( ru.kind == "tools" && !IsRoutableTool( ru.name, mSessionClass, mAutonomy, mDispatcher->Session() ) )
						return MakeError( idValue, kInvalidParams, "Invalid params: unknown resource '" + uri + "'" );
					JsonValue r = innerEnv.get( "result" );
					if( ru.kind == "scene" && !ru.hasQuery && r.get( "truncated" ).asBool( false ) ) {
						// Too large to send whole: the resource is the first TEXT page, not the outline.
						args.set( "offset", JsonValue::MakeNumber( 0 ) );
						JsonValue pageEnv;
						if( JsonParse( mDispatcher->HandleLine( BuildInternalRequest( verb, args ) ), pageEnv, innerErr ) && !pageEnv.has( "error" ) )
							r = pageEnv.get( "result" );
					}
					std::string text, mime = "text/markdown";
					if( ru.kind == "scene" && ( ru.hasQuery || r.has( "chunks" ) || r.get( "conflict" ).asBool( false ) ) ) {
						// A page of a large scene: JSON, with the URI of the next page.
						if( const JsonValue* nx = r.find( "next" ) ) {
							r.set( "nextUri", JsonValue::MakeString( "rise://scene/document?offset=" +
								std::to_string( static_cast<std::size_t>( nx->get( "offset" ).asNumber() ) ) + "&byteOffset=" +
								std::to_string( static_cast<std::size_t>( nx->get( "byteOffset" ).asNumber() ) ) + "&uuid=" +
								std::to_string( static_cast<std::size_t>( nx->get( "ifHeadVersion" ).get( "uuid" ).asNumber() ) ) + "&rev=" +
								std::to_string( static_cast<std::size_t>( nx->get( "ifHeadVersion" ).get( "revision" ).asNumber() ) ) ) );
						}
						text = JsonSerialize( r );
						mime = "application/json";
					} else if( r.get( "truncated" ).asBool( false ) ) {
						// Over the S4 guard: the outline / section index (with its
						// paging note) as JSON, never the oversized text.
						text = JsonSerialize( r );
						mime = "application/json";
					} else if( ru.kind == "scene" ) {
						text = r.get( "hasDocument" ).asBool( false ) ? r.get( "document" ).asString()
						                                              : std::string( "(no scene is loaded)" );
						mime = "text/plain";
					} else {
						text = r.get( "markdown" ).asString();
					}
					JsonValue content = JsonValue::MakeObject();
					content.set( "uri", JsonValue::MakeString( uri ) );
					content.set( "mimeType", JsonValue::MakeString( mime ) );
					content.set( "text", JsonValue::MakeString( text ) );
					JsonValue contents = JsonValue::MakeArray();
					contents.push_back( content );
					JsonValue result = JsonValue::MakeObject();
					result.set( "contents", contents );
					return MakeSuccess( idValue, result );
				}

				//----------------------------------------------------------
				// Doc 92 S5: prompts.  rise_build_scene{description} and
				// rise_review_render{}: static guidance text the user invokes
				// from the harness (e.g. Claude Code's /mcp__rise__<name>).
				//----------------------------------------------------------
				if( m == "prompts/list" ) {
					JsonValue result = JsonValue::MakeObject();
					result.set( "prompts", BuildPromptsList() );
					return MakeSuccess( idValue, result );
				}

				if( m == "prompts/get" ) {
					const JsonValue* nameVal = params.find( "name" );
					if( !nameVal || !nameVal->isString() )
						return MakeError( idValue, kInvalidParams, "Invalid params: 'name' (string) is required" );
					const std::string pname = nameVal->asString();
					JsonValue pargs = JsonValue::MakeObject();
					if( const JsonValue* a = params.find( "arguments" ) ) {
						if( a->isObject() ) pargs = *a;
						else if( !a->isNull() )
							return MakeError( idValue, kInvalidParams, "Invalid params: 'arguments' must be an object" );
					}
					std::string text, desc;
					if( pname == "rise_build_scene" ) {
						for( const auto& kv : pargs.members() )
							if( kv.first != "description" )
								return MakeError( idValue, kInvalidParams, "Invalid params: unknown argument '" + kv.first + "' for rise_build_scene" );
						const JsonValue* dv = pargs.find( "description" );
						if( !dv || !dv->isString() )
							return MakeError( idValue, kInvalidParams, "Invalid params: rise_build_scene requires a 'description' string argument" );
						std::string d = dv->asString();
						while( !d.empty() && ( d.back() == ' ' || d.back() == '\n' || d.back() == '\t' || d.back() == '\r' ) ) d.pop_back();
						std::size_t lead = 0;
						while( lead < d.size() && ( d[lead] == ' ' || d[lead] == '\n' || d[lead] == '\t' || d[lead] == '\r' ) ) ++lead;
						d.erase( 0, lead );
						if( d.empty() )
							return MakeError( idValue, kInvalidParams, "Invalid params: 'description' must not be empty" );
						if( d.size() > kMaxPromptDescriptionBytes )
							return MakeError( idValue, kInvalidParams, "Invalid params: 'description' is over " +
								std::to_string( kMaxPromptDescriptionBytes ) + " bytes" );
						text = BuildScenePromptText( d, PostureFor( mSessionClass, mAutonomy ), mSessionClass, mDispatcher->ReadOnlyFlagWording() );
						desc = "Clean-room recipe for building: " + d;
					} else if( pname == "rise_review_render" ) {
						if( !pargs.members().empty() )
							return MakeError( idValue, kInvalidParams, "Invalid params: rise_review_render takes no arguments (got '" + pargs.members()[0].first + "')" );
						text = ReviewRenderPromptText();
						desc = "Render and critique the current scene.";
					} else {
						return MakeError( idValue, kInvalidParams, "Invalid params: unknown prompt '" + pname + "'" );
					}
					JsonValue content = JsonValue::MakeObject();
					content.set( "type", JsonValue::MakeString( "text" ) );
					content.set( "text", JsonValue::MakeString( text ) );
					JsonValue msg = JsonValue::MakeObject();
					msg.set( "role", JsonValue::MakeString( "user" ) );
					msg.set( "content", content );
					JsonValue msgs = JsonValue::MakeArray();
					msgs.push_back( msg );
					JsonValue result = JsonValue::MakeObject();
					result.set( "description", JsonValue::MakeString( desc ) );
					result.set( "messages", msgs );
					return MakeSuccess( idValue, result );
				}

				//----------------------------------------------------------
				// tools/list -> all registered agent verbs as MCP tools.
				//----------------------------------------------------------
				if( m == "tools/list" ) {
					JsonValue result = JsonValue::MakeObject();
					result.set( "tools", BuildToolsList( mAutonomy, mSessionClass, mDispatcher->Session() ) );
					return MakeSuccess( idValue, result );
				}

				//----------------------------------------------------------
				// tools/call {name, arguments} -> dispatch through the
				// wrapped AgentRpcDispatcher and re-wrap as a CallToolResult.
				//----------------------------------------------------------
				if( m == "tools/call" ) {
					const JsonValue* nameVal = params.find( "name" );
					if( !nameVal || !nameVal->isString() ) {
						return MakeError( idValue, kInvalidParams, "Invalid params: 'name' (string) is required" );
					}
					const std::string toolName = nameVal->asString();

					// An unknown tool name is a PROTOCOL error (the caller
					// asked for a tool that does not exist) -- NOT a tool-
					// execution error, so this is a JSON-RPC error response,
					// not an isError:true CallToolResult.
					if( !IsRoutableTool( toolName, mSessionClass, mAutonomy, mDispatcher->Session() ) ) {
						return MakeError( idValue, kMethodNotFound, "Unknown tool: " + toolName );
					}

					// Doc 94 Q2: what a Full-control window with no scene still answers.
					const bool sceneless = !mDispatcher->Session() && static_cast<bool>( mScenelessWindow ) &&
						( toolName == "open_scene" || toolName == "new_scene" || toolName == "read_skill" ||
						  toolName == "read_log" || ( toolName == "app_state" && static_cast<bool>( mScenelessAppState ) ) );
					// Doc 92 S8: no scene behind this adapter, and the host says why.
					if( !mNoSessionMessage.empty() && !mDispatcher->Session() && !sceneless ) {
						JsonValue content = JsonValue::MakeArray();
						content.push_back( TextBlock( mNoSessionMessage ) );
						return MakeSuccess( idValue, MakeCallToolResult( content, /*isError=*/true ) );
					}

					JsonValue arguments = JsonValue::MakeObject();
					if( const JsonValue* a = params.find( "arguments" ) ) {
						if( a->isObject() ) arguments = *a;
						else if( !a->isNull() )
							return MakeError( idValue, kInvalidParams, "Invalid params: 'arguments' must be an object" );
					}

					// Doc 93 P6: an external session may not pass an argument the
					// tool's listed schema does not declare (it used to be ignored,
					// so a misspelt name ran the verb on other input).
					if( mSessionClass != McpSessionClass::InProcess ) {
						const std::string unknown = UnknownArgumentMessage( toolName, arguments, mSessionClass, mAutonomy );
						if( !unknown.empty() ) return MakeError( idValue, kInvalidParams, unknown );
					}

					// Doc 94 Q2: open_scene / new_scene in a window with no scene open (read_skill needs no
					// scene and goes through the dispatcher as usual).
					if( sceneless && toolName == "app_state" ) {
						JsonValue content = JsonValue::MakeArray();
						content.push_back( TextBlock( JsonSerialize( mScenelessAppState() ) ) );
						return MakeSuccess( idValue, MakeCallToolResult( content, /*isError=*/false ) );
					}
					if( sceneless && ( toolName == "open_scene" || toolName == "new_scene" ) ) {
						const JsonValue* pv = arguments.find( "path" );
						if( !pv || !pv->isString() || pv->asString().empty() )
							return MakeError( idValue, kInvalidParams, "Invalid params: 'path' (string, a .RISEscene path "
							                                           "relative to the project root) is required" );
						std::string rootArg;   // doc 94 root approval
						if( const JsonValue* rv = arguments.find( "root" ) ) {
							if( !rv->isNull() && !rv->isString() )
								return MakeError( idValue, kInvalidParams, "Invalid params: 'root' must be a string" );
							if( rv->isString() ) rootArg = rv->asString();
						}
						const ScenelessSceneAnswer a = mScenelessWindow( toolName == "open_scene" ? 0 : 1, pv->asString(), rootArg, mHostLabel );
						JsonValue o = JsonValue::MakeObject();
						o.set( "ok", JsonValue::MakeBool( a.ok ) );
						if( !a.status.empty() ) o.set( "status", JsonValue::MakeString( a.status ) );
						if( !a.path.empty() )   o.set( "path", JsonValue::MakeString( a.path ) );
						o.set( "retriable", JsonValue::MakeBool( a.retriable ) );
						o.set( "message", JsonValue::MakeString( a.message ) );
						JsonValue content = JsonValue::MakeArray();
						content.push_back( TextBlock( JsonSerialize( o ) ) );
						return MakeSuccess( idValue, MakeCallToolResult( content, /*isError=*/false ) );
					}

					// Dispatch through the WRAPPED AgentRpcDispatcher --
					// zero param translation, zero verb-semantic changes.
					const std::string internalReq = BuildInternalRequest( toolName, arguments );
					const std::string internalResp = mDispatcher->HandleLine( internalReq );

					JsonValue innerEnv;
					std::string innerErr;
					if( !JsonParse( internalResp, innerEnv, innerErr ) ) {
						// The wrapped dispatcher is documented to NEVER emit
						// malformed JSON; this is a defensive internal-error
						// fallback, not a reachable path in practice.
						return MakeError( idValue, kInternalError,
							"internal error: wrapped dispatcher response failed to parse: " + innerErr );
					}

					// MCP's documented split: a TOOL-EXECUTION error (the
					// wrapped verb itself returned a JSON-RPC error, e.g.
					// propose_patch on an unknown entity, or "no session
					// loaded") becomes a SUCCESS envelope whose result
					// carries isError:true -- NOT a JSON-RPC protocol error.
					// A PROTOCOL error (unknown tool, bad envelope) was
					// already handled above / returns a real JSON-RPC error.
					if( innerEnv.has( "error" ) ) {
						const JsonValue& innerError = innerEnv.get( "error" );
						const std::string errText = JsonSerialize( innerError );
						JsonValue content = JsonValue::MakeArray();
						content.push_back( TextBlock( errText ) );
						return MakeSuccess( idValue, MakeCallToolResult( content, /*isError=*/true ) );
					}

					const JsonValue& innerResult = innerEnv.get( "result" );

					// Whether this result carries an image is DELEGATED to
					// ChatToolResultCarriesImage (AgentChatCodecs.h) -- the
					// ONE predicate every transport shares, so the verb set
					// (read_image, read_viewport, compare_to_reference,
					// file_build_plan, render) and the "png_base64 must be
					// non-empty" field test live in exactly one place and
					// cannot drift back into a private list here.  Before
					// this unification the adapter kept its own hardcoded
					// verb list, and it HAD drifted: it omitted a plain
					// `render{imageMaxEdge}` (see the 2026-08-11 note below).
					//
					// A vision-capable MCP client seeing a real image content
					// block, instead of a base64 string it would have to know
					// to find inside the serialized JSON and decode itself,
					// is the whole reason this branch exists.  read_viewport's
					// available:false and compare_to_reference's visual:false
					// results simply have no (or an empty) png_base64 field,
					// so the predicate's field test naturally excludes them --
					// no special-casing needed.  G3a's file_build_plan result
					// carries the composite SKETCH PNG under the same field
					// name (the point of the echo is that the model SEES what
					// it sketched); G3b's render{target} result carries the
					// [sketch | silhouette | overlay] comparison composite the
					// same way.
					//
					// 2026-08-11: the follow-up spun off during the G3a review
					// landed -- a plain `render{imageMaxEdge}` PNG now rides
					// back as a real image content block too, closing the gap
					// where it reached MCP clients only as base64 text buried
					// inside the serialized JSON.
					//
					// `probe.name` is the only field ChatToolResultCarriesImage
					// reads off the call; the id/argsJson/idSynthesized fields
					// are chat-transport bookkeeping this adapter has no
					// analogue for, so they stay default.  `internalResp` is
					// the SAME raw JSON-RPC response line already parsed into
					// innerEnv above -- the predicate re-parses it, which is
					// fine here (this is not a hot loop).
					ChatToolCall probe;
					probe.name = toolName;
					if( ChatToolResultCarriesImage( probe, internalResp ) )
					{
						JsonValue content = JsonValue::MakeArray();
						// The predicate already proved png_base64 is
						// non-empty, so no `!b64.empty()` guard is needed
						// here (unlike the old hand-rolled condition).
						content.push_back( ImageBlock(
							innerResult.get( "png_base64" ).asString(), "image/png" ) );
						// Metadata as text (byteLength/width/height).  The base64
						// is NOT repeated here: the image block carries it, and a
						// second copy cost tens of thousands of tokens per call.
						// Rebuild WITHOUT any png_base64 member: a render result can
						// carry the key more than once (last wins on lookup), and a
						// plain set() would leave the earlier copy in the text.
						JsonValue textResult = JsonValue::MakeObject();
						for( const auto& kv : innerResult.members() ) {
							if( kv.first != "png_base64" ) textResult.set( kv.first, kv.second );
						}
						textResult.set( "png_base64", JsonValue::MakeString( "<omitted: see image block>" ) );
						content.push_back( TextBlock( JsonSerialize( textResult ) ) );
						return MakeSuccess( idValue, MakeCallToolResult( content, /*isError=*/false ) );
					}

					// Every other verb -- and every image-capable verb's
					// non-image result (a false from the predicate above) --
					// takes this same path: the result JSON, serialized, as a
					// single text block.  That's what makes the unification
					// behavior-preserving for a non-image result: this branch
					// and the one above build the IDENTICAL single TextBlock,
					// so a call the predicate excludes (or never covered) is
					// byte-for-byte what it always returned.
					JsonValue content = JsonValue::MakeArray();
					content.push_back( TextBlock( JsonSerialize( innerResult ) ) );
					return MakeSuccess( idValue, MakeCallToolResult( content, /*isError=*/false ) );
				}

				// (7) Anything else -> method not found.
				return MakeError( idValue, kMethodNotFound, "Method not found: " + m );
			}
			catch( const std::exception& e ) {
				return MakeError( idValue, kInternalError, std::string( "internal error: " ) + e.what() );
			}
			catch( ... ) {
				return MakeError( idValue, kInternalError, "internal error: unknown exception" );
			}
		}
	}
}
