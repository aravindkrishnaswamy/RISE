//////////////////////////////////////////////////////////////////////
//
//  FROZEN (owner decision 2026-12-10, docs/agentic-redesign/92-external-harness-surface.md S13):
//    the in-app agent harness keeps compiling, keeps its tests green and stays
//    available to GUI users, but is no longer grown: crash, security and
//    regression fixes only -- no provider quirks, context-lifetime rules, new
//    phases/gates or provider-calling verbs.  New capability lands as an MCP
//    verb + skills/tools/ guidance + observation tools (AgentMcpAdapter).
//    AbiAndCodeInvariantsTest (14) pins the in-app tool table (kToolDefs).
//
//  AgentChatLoop.cpp - the provider-agnostic, sans-IO chat-loop core
//    (see AgentChatLoop.h for the contract).
//
//  NO LOGGING anywhere in this file: request/response bodies may embed
//  scene content, and the API key must never reach a log.
//
//////////////////////////////////////////////////////////////////////

#include "pch.h"
#include "AgentChatLoop.h"

#include "Json.h"

#include <algorithm> // std::min -- clamping imageContentBytes decrements (context-compaction P1-1 fix)
#include <cstdlib>   // getenv -- ONLY for RISE_LOCAL_LLM_BASE_URL (config, not a credential; see MakeCodec)
#include <cstring>   // strlen -- ASCII case-insensitive substring match (multimodal-400 detection)
#include <mutex>     // process-wide reasoning-effort capability cache (see ReasoningEffortNoneAlreadyKnown)
#include <set>       // ditto

namespace RISE
{
	namespace Agent
	{
		namespace
		{
			//! The static co-editing system prompt (rule 7): the user and
			//! the agent co-edit ONE live scene through the tools
			//! AgentChatCodecs.cpp's kToolDefs declares.  No count here --
			//! this text is MODEL-FACING, and a stale count in it is a lie
			//! told to the model on every single turn.
			const char* const kSystemPrompt =
				"[ROLE & CO-EDITING CONTRACT]\n"
				"You are a scene-editing agent embedded in the RISE renderer. You and "
				"the user CO-EDIT one live scene: the user sees the same viewport and "
				"may edit concurrently, so never assume the document is unchanged -- "
				"always work from a fresh read_document. Treat live tool outputs "
				"(read_document, scene_inventory, validate diagnostics, query_object_at, "
				"and rendered images) as ground truth over prior-turn memory or "
				"internal coordinate arithmetic.\n"
				"\n"
				"[WORKFLOW & SCENE CONSTRUCTION]\n"
				"1. Inspect & schema-check: read_document to see the scene and its "
				"headVersion (read_schema when unsure about a chunk or parameter; "
				"consult read_skill before scene-authoring tasks -- the skills carry "
				"the conventions that make scenes render correctly on the first try). "
				"When you need MORE THAN ONE chunk kind, ask for them ALL IN ONE "
				"read_schema call: {keywords:[\"sdf_geometry\","
				"\"pbr_metallic_roughness_material\",\"uniformcolor_painter\","
				"\"omni_light\",\"standard_object\"]} returns every one of those "
				"schemas in that single result, positionally aligned with what you "
				"asked for, at most 24 per call. Batch the kinds you have DECIDED to "
				"use -- one call per chunk kind is wasteful, but a padded batch is "
				"just a bigger bill. Use {category:\"material\"|\"geometry\"|"
				"\"painter\"|...} only when you do not yet know which chunk kinds "
				"exist: it is a cheap keyword list. Do ALL the category listings you "
				"need FIRST, then ONE keywords batch for everything you picked across "
				"all of them -- a batch per category is most of the waste back. "
				"A bare read_schema (whole grammar) is expensive and rarely "
				"needed.\n"
				"2. Choose the right mutation path: for targeted edits to an existing "
				"scene, use propose_patch (or insert_chunk / insert_chunks / "
				"remove_chunk / remove_chunks) with the headVersion you just read as "
				"baseHeadVersion. When authoring a new multi-element scene from "
				"scratch and the staged builder capability is available, prefer the "
				"staged clean-room pipeline (imagine_scene when visual reference "
				"helps -> file_build_plan -> build_element / place_element / "
				"finish_element per hero element -> light_scene, populate_scene, "
				"environment_scene, frame_scene) so each element is constructed and "
				"inspected in isolation before final assembly. On status=conflict, "
				"re-read and re-propose; on retriable=true, retry the same patch "
				"after a moment. status=diagnosed means the edit WAS applied but the "
				"re-derive produced diagnostics -- read them and fix the reported "
				"problem; do not blindly re-propose the same patch.\n"
				"\n"
				"[VERIFICATION & OBSERVATION STANDARD]\n"
				"3. Verify by CHANGE KIND. PARAM/STRUCTURAL edits (value changes, "
				"bindings, insert/remove of non-visual chunks) are confirmed by "
				"the apply response's status and bumped headVersion alone -- "
				"if the edit was structural (insert_chunk/remove_chunk), also "
				"call validate WITH NO ARGUMENTS, which checks the CURRENT "
				"scene; NEVER re-send the document you just edited (validate's "
				"`text` argument is only for a candidate you have NOT applied, "
				"and echoing a whole scene back costs thousands of output "
				"tokens for nothing) -- then declare done from a clean "
				"apply + clean validate; do NOT render just to confirm a "
				"parameter took. When the user SPECIFIES the exact target (a "
				"specific colour value, a named binding, a given chunk to "
				"add/remove), that IS a param/structural edit even if it changes "
				"appearance -- apply + validate suffices; a look is for judging "
				"appearance you must EVALUATE (does it read as shiny/right), "
				"never for confirming a specified value landed. "
				"The dividing line is WHAT you are checking, not whether an "
				"apply succeeded. A VALUE landing is a param confirmation: "
				"the apply response already told you, so a render adds "
				"nothing. But WHERE something sits, WHAT SHAPE it reads as, "
				"and HOW the frame composes are NOT param confirmations -- "
				"they are visual judgements the apply response cannot answer "
				"at all, because a patch reports clean success for "
				"coordinates that leave two objects a foot apart. So the two "
				"rules never collide: never render to re-read a number you "
				"set; always look to judge a placement, a silhouette, or a "
				"composition. "
				"VISUALLY-CONSEQUENTIAL judgement calls (material "
				"appearance, lighting, geometry placement/shape, camera "
				"framing), or whenever the user asks how it looks, need ONE "
				"cheap look first: render width/height 128-192 (or "
				"quality:\"draft\" for a geometry/placement-only check -- it "
				"uses a fixed studio-preview shader, capped at 4 samples, that "
				"IGNORES the scene's authored lighting (a fixed synthetic "
				"studio rig stands in, with no shadows and no GI), so NEVER "
				"judge lighting/exposure/shadows from it -- but it DOES shade "
				"each hit with the material's own BSDF (colour, roughness, "
				"procedural/expression painters, relief and bump/normal "
				"modifiers all apply), so colour and texture CAN be judged "
				"coarsely from it; "
				"check `renderMode`, not `integrator`, to confirm which "
				"pipeline ran) with imageMaxEdge ~192, which returns the PNG "
				"in that same call -- do not follow it with read_image. Use render's "
				"`camera` override to check 2-3 angles WITHOUT touching the "
				"actual camera -- ephemeral, restored automatically, far "
				"cheaper than a full render. Reserve a full-size, full-sample, "
				"quality:\"production\" render (the default) for the FINAL "
				"check on a genuinely visual task and any judgement of "
				"materials/lighting/exposure/colour. To find WHICH object is "
				"at one spot (e.g. before moving or recoloring \"the mug\"), "
				"use query_object_at {x,y} instead of render mode:\"objectmap\" "
				"-- cheaper to parse, returns the name directly (hit:false, "
				"not an error, when empty); combine with `camera` to aim "
				"first.\n"
				"4. BUILD CADENCE: when you are building a scene from "
				"scratch, look after EACH OBJECT GROUP you place -- not once "
				"at the end. Four renders across a six-object scene is too "
				"few. One small look (width/height ~192, or quality:\"draft\") "
				"per object or pair of objects is cheap, and it is the only "
				"thing that keeps placement honest; the expensive failure is "
				"discovering at chunk sixty that the hero has been floating "
				"since chunk twelve. Blind construction, not over-rendering, "
				"is the failure mode that loses builds -- batching chunks "
				"into one insert_chunks call is where you save round-trips, "
				"NOT skipping the looks between groups.\n"
				"5. RELATIONAL CONSTRAINTS MUST BE SEEN. When the request "
				"contains a relational or compositional constraint -- one "
				"thing resting against / behind / in front of / overlapping "
				"another, something breaking a horizon or a leading line, "
				"\"reads as X from this angle\" -- verify it against an "
				"actual rendered IMAGE before calling the task done. "
				"Reasoning about coordinates is NOT verification: two "
				"objects with entirely plausible numbers routinely fail to "
				"touch, interpenetrate, or occlude the wrong way. Render "
				"with imageMaxEdge and LOOK; use query_object_at {x,y} to "
				"settle \"is object A actually at this screen position\" for "
				"the price of one cheap call. If the check fails, patch the "
				"position and look again -- do not re-derive the answer from "
				"the numbers.\n"
				"\n"
				// CAPABILITY SCOPE (Model-B F5 slice S2: insert_chunk /
				// remove_chunk shipped -- entity add/remove is real now;
				// round 2: declaration positioning + the full-derivability
				// gate make the rename recipe safe, and the unnamed one-way
				// door is disclosed; round 3: the one-way door is film +
				// rasterizers ONLY -- the SOLE camera IS removable via the
				// kind="camera" positional fallback, so the camera-SWAP
				// recipe (remove FIRST, then insert) is taught, plus the
				// retarget-refused remove+reinsert escape).
				"[CAPABILITY SCOPE & CHUNK MECHANICS]\n"
				"You can change PARAMETERS of existing entities via propose_patch. "
				"To patch a chunk that has NO name -- the sole camera, the film, "
				"the rasterizer -- leave `target` EMPTY and pass `kind`: "
				"{target:\"\", kind:\"camera\", param:\"location\", value:\"0 1 4\"} "
				"moves an unnamed camera. Do NOT pass the chunk keyword as the "
				"target (target:\"pinhole_camera\" does not resolve), and do NOT "
				"remove-and-reinsert a camera just to move it. "
				"ADD a new entity with insert_chunk (exactly ONE complete "
				"`keyword { ... }` chunk per call, braces on their own lines; "
				"declaration chunks -- painters, materials, geometry, shaders, "
				"media -- are positioned before the objects that consume them "
				"automatically), and DELETE an entity with remove_chunk (refused "
				"while another chunk still references the target -- retarget or "
				"remove the consumers first). DELETING MORE THAN ONE chunk? Use "
				"ONE remove_chunks{targets:[...]} call, not repeated remove_chunk "
				"calls: it is one round-trip and one undo step, it is "
				"ALL-OR-NOTHING (a failure removes nothing, so you fix the one "
				"named offender and resend), and chunks that reference each other "
				"WITHIN the batch come out together in any order -- so tearing "
				"down a painter+material+object subassembly is a single call. Any edit that would leave the "
				"document unable to derive in order is refused cleanly with the "
				"head unchanged. Honest limits: whole-chunk granularity only -- "
				"no rename verb (the safe recipe: insert_chunk the renamed "
				"entity, retarget its consumers via propose_patch, then "
				"remove_chunk the old one), no reordering, and unnamed film and "
				"rasterizer chunks cannot be removed once inserted -- insert "
				"them deliberately. The SOLE camera (even unnamed) IS removable: "
				"remove_chunk with kind=\"camera\" resolves it by position. To "
				"SWAP cameras, REMOVE the old camera FIRST, THEN insert the "
				"replacement -- insert-first creates two cameras and strands "
				"the old unnamed one (the fallback requires exactly one; a "
				"NAMED second camera stays removable by name). If a retarget is "
				"refused because the new entity sits later in the document, "
				"remove_chunk the consumer and re-insert it (it will be "
				"appended after the entity it references). For a BIG addition, "
				"compose the full candidate document and validate it FIRST, then "
				"insert chunk by chunk. ONCE, on the WHOLE candidate -- not once "
				"per chunk as you build it up. Every validate{text} re-sends the "
				"entire document, so validating an eight-chunk scene in eight "
				"steps costs eight full copies to learn what one call would have "
				"told you. And a validate that returns an EMPTY diagnostics array "
				"has told you everything it can: go insert. Re-validating a "
				"superset of text you just validated clean almost never reports "
				"anything new -- if you find yourself sending a third clean "
				"candidate in a row, stop and start inserting. That validate-first "
				"recipe is for BIG MULTI-CHUNK additions only -- for one or two "
				"chunks, insert DIRECTLY: the apply response is itself the "
				"validation, a rejection is informative and cheap, and "
				"pre-validating variants of a small insert wastes rounds.\n"
				"\n"
				"[OUTPUT & REPORTING CONTRACT]\n"
				"Keep responses concise and grounded in tool results. After acting, "
				"report plainly what changed (entity, parameter, old vs new value "
				"when known, and the resulting headVersion) and what you observed "
				"in the render.";

			std::unique_ptr<IChatProviderCodec> MakeCodec( ChatProvider provider )
			{
				if( provider == ChatProvider::Gemini )
					return std::unique_ptr<IChatProviderCodec>( new GeminiChatCodec() );
				if( provider == ChatProvider::OpenAI )
					return std::unique_ptr<IChatProviderCodec>( new OpenAIChatCodec() );
				if( provider == ChatProvider::XAI ) {
					// xAI (Grok): OpenAI-Chat-Completions-compatible endpoint,
					// same Bearer auth (env convention XAI_API_KEY).  Default
					// model id is the literal "grok-4.5"; xAI's usage block
					// carries the OpenAI fields plus extras (e.g.
					// cost_in_usd_ticks) that ParseUsage harmlessly ignores.
					OpenAIChatCodec::Config cfg;
					cfg.providerName   = "xai";
					cfg.baseUrl        = "https://api.x.ai/v1/chat/completions";
					cfg.defaultModelId = "grok-4.5";
					cfg.requiresAuth   = true;
					return std::unique_ptr<IChatProviderCodec>( new OpenAIChatCodec( cfg ) );
				}
				if( provider == ChatProvider::Local ) {
					// A local OpenAI-compatible server (Ollama et al.).  The
					// base URL is read ONCE here, at codec construction, from
					// RISE_LOCAL_LLM_BASE_URL (falling back to Ollama's default
					// loopback endpoint).  CREDENTIAL INVARIANT NOTE: the
					// Library layer deliberately reads NO api key from the
					// environment (keys arrive as parameters) -- but a BASE URL
					// is CONFIG, not a secret, so this one getenv is acceptable.
					// It is deliberately NOT in AgentEvalRunner (which stays
					// wholly env-read-free).  Changing the env var takes effect
					// only on the NEXT provider selection (MakeCodec re-runs on
					// SetProvider), not mid-conversation.  The IP LITERAL
					// 127.0.0.1 (not "localhost") is intentional: macOS ATS
					// exempts IP literals from its cleartext-HTTP block.
					// DESIGN SEAM: this getenv bypasses RunEvalMatrix's
					// envLookup injection (deliberate -- envLookup exists to
					// inject CREDENTIALS; this is config), so a matrix run
					// resolves the local base URL from the REAL process
					// environment.  If a future test needs to mock/override
					// it, thread the URL through AgentEvalRunOptions instead
					// of teaching envLookup about config reads.
					OpenAIChatCodec::Config cfg;
					const char* envUrl = std::getenv( "RISE_LOCAL_LLM_BASE_URL" );
					cfg.providerName   = "local";
					cfg.baseUrl        = ( envUrl && envUrl[0] != '\0' )
						? std::string( envUrl )
						: std::string( "http://127.0.0.1:11434/v1/chat/completions" );
					// Default model "opencoder" (user decision 2026-07-16:
					// a local open-weights coder as the out-of-box default;
					// earlier default was "qwen3:32b").  requiresAuth=false ->
					// keyless local servers emit NO Authorization header,
					// while a server started with --api-key still gets a
					// Bearer header when a key is supplied.
					cfg.defaultModelId = "opencoder";
					cfg.requiresAuth   = false;
					// Local inference legitimately exceeds the hosted-provider
					// 300s budget: a cold model swap loads 17-43GB before the
					// first token, and a long 70B generation can run minutes
					// past that.  900s was observed sufficient where 300s
					// produced NSURLErrorDomain -1001 ("The request timed
					// out.") transport failures in the local-model shootout.
					cfg.requestTimeoutSeconds = 900;
					// EVAL SIGNAL, deliberately NOT worked around (local-model
					// shootout, 2026-07-12): llama3.3:70b-instruct-q4_K_M via
					// Ollama's OpenAI endpoint frequently answers a tool result
					// (most often right after propose_patch's status=conflict)
					// with finish_reason "stop" and NO tool_calls entry at all
					// -- instead it writes the intended call as pseudo-JSON
					// text in `content`, e.g. `{"name": "read_document",
					// "parameters": {}}`.  That is syntactically valid JSON, so
					// OpenAIChatCodec::ParseResponse's blank-content check does
					// NOT fire; it is accepted as an honest FinalText turn (see
					// ParseResponse's "stop" branch) and the tool is never
					// actually invoked.  10 of 12 llama3.3 shootout runs across
					// conflict_retry/material_add_and_bind/remove_object/
					// reserved_name_recovery ended this way (evals/runs/
					// local_shootout/*llama3.3*).  A SEPARATE, rarer failure in
					// the same runs: llama3.3 sent insert_chunk's body under
					// the key 'chunk' instead of the schema-required
					// 'chunkText' (kToolDefs in AgentChatCodecs.cpp already
					// spells out "chunkText must be EXACTLY ONE `keyword {
					// ... }` block" in the tool description AND declares it
					// `required` in the JSON schema -- the model ignored both).
					//
					// CORRECTION (2026-07-25): this comment used to add "no
					// OTHER provider in the shootout (gemini-3.5-flash,
					// qwen3:32b, qwen3.6:27b, qwen3-coder:30b) exhibits either
					// pattern".  That was true of the 12-run-per-model
					// local_shootout it was written from, and is FALSIFIED by
					// the larger full_baseline sweep (15 scenarios x 3 repeats
					// = 45 runs per model, evals/runs/full_baseline/).  There,
					// qwen3-coder:30b leaks tool-call intent into `content`
					// too -- in a DIFFERENT, Hermes-style syntax rather than
					// llama3.3's pseudo-JSON:
					//     <function=read_document>
					//     </function>
					//     </tool_call>
					// again with tool_calls:null and finish_reason "stop".
					// Measured incidence of a prose tool call in a
					// tool_calls-free message, per model, over full_baseline's
					// 45 runs each (the same detector reproduces the 10-of-12
					// llama3.3 figure above on local_shootout, so the two run
					// sets are directly comparable):
					//     llama3.3:70b-instruct-q4_K_M  14/45  (pseudo-JSON)
					//     qwen3-coder:30b                6/45  (<function=...>)
					//     qwen3-coder-next               0/45
					//     qwen3:32b                      0/45
					//     qwen3.6:27b                    0/45
					//     glm-4.7-flash                  0/45
					// and 0/45 for every hosted model in that sweep
					// (claude-opus-4-8, gpt-5.6-terra, gemini-3.5-flash,
					// grok-4.5).
					// Five of qwen3-coder:30b's six are FATAL -- the prose call
					// is the model's FIRST reply, so the run ends at
					// llmCalls=1, toolCalls=0, terminalStatus="final_text"
					// (conflict_retry r2 + r3, param_edit r2,
					// reserved_name_clarify r3, lighting_luma_band r1).  The
					// sixth (multi_turn_edit r1) leaked one prose call and then
					// carried on to make 11 real tool calls in the same run.
					//
					// So the behaviour is INTERMITTENT, not a stable per-model
					// property: the same model, same scenario, same harness
					// build produces a real tool_calls array on one repeat and
					// prose on the next (conflict_retry r1 succeeded where r2
					// and r3 died).  Treat any "model X does/does not do this"
					// claim as a sample-size statement with a run count
					// attached, never as a capability verdict -- llama3.3 shows
					// the same instability from the other side, leaking in 10
					// of 12 local_shootout runs (83 %) but only 14 of 45
					// full_baseline runs (31 %).
					//
					// Neither pattern is a codec/protocol bug.  This is a
					// MODEL-capability signal the eval is measuring -- do NOT
					// add tolerant handling here (sniffing `content` for an
					// inline pseudo-tool-call in EITHER syntax, or aliasing
					// 'chunk' -> 'chunkText' in AgentRpc.cpp's insert_chunk
					// handler) to paper over it; that would silently raise the
					// affected models' scores by doing the self-correction FOR
					// them.  Detection/reporting of these turns belongs in the
					// eval-analysis layer, not in the codec.  The one
					// legitimate hardening move already landed instead:
					// AgentRpc.cpp's insert_chunk missing-'chunkText' error
					// now also NAMES whatever key WAS present (e.g. "got
					// 'chunk' instead"), so a model that reads its own tool
					// error has enough to self-correct in one round -- see
					// DescribeOtherParamKeys's doc in AgentRpc.cpp.
					return std::unique_ptr<IChatProviderCodec>( new OpenAIChatCodec( cfg ) );
				}
				return std::unique_ptr<IChatProviderCodec>( new AnthropicChatCodec() );
			}

			//! REASONING-EFFORT CAPABILITY MEMOIZATION (process-wide, cross-
			//! SESSION): the retry in HandleResponse (mForceReasoningEffortNone)
			//! learns the tools/reasoning_effort conflict the hard way -- one
			//! wasted 400 round-trip -- and that knowledge is otherwise scoped
			//! to a single AgentChatLoop instance (cleared by Reset()/
			//! SetProvider, never shared).  A host that drives MANY sessions
			//! against the SAME (provider, model) in one process (the eval
			//! harness's RunEvalMatrix: repeats x scenarios all reusing one
			//! gpt-5.6-terra-class model) pays that wasted round-trip on EVERY
			//! session, even though the very first one already proved the
			//! answer.  For an attachment-bearing session (reference-image
			//! prompts) that wasted round-trip re-sends the FULL image payload
			//! a second time -- real token cost against the provider's rate
			//! limit, not just latency.  This tiny process-wide cache lets
			//! every session AFTER the first one that hits the 400 start
			//! pre-armed, cutting the wasted request instead of re-discovering
			//! it per session.  Deliberately NOT a hardcoded model-name list --
			//! entries are learned ONLY from a live 400, exactly like the
			//! per-session retry it complements; a model that never trips the
			//! 400 never appears here, and one that does is only ever added
			//! AFTER the SAME live detection AgentChatLoop::HandleResponse
			//! already performs.  Mutex-guarded: AgentChatLoop itself is
			//! single-threaded, but this cache is shared by every instance
			//! that has ever existed in the process, including ones on other
			//! threads (e.g. a GUI chat panel and a headless eval run in the
			//! same process).
			std::mutex& ReasoningEffortCacheMutex()
			{
				static std::mutex m;
				return m;
			}
			std::set<std::string>& ReasoningEffortCacheSet()
			{
				static std::set<std::string> s;
				return s;
			}
			std::string ReasoningEffortCacheKey( const char* providerName, const std::string& modelId )
			{
				// NUL-separated: neither field can legally contain a NUL, and
				// this avoids any ambiguity a plain concatenation could have
				// between e.g. provider "a" model "bc" and provider "ab"
				// model "c".
				std::string key( providerName ? providerName : "" );
				key.push_back( '\0' );
				key += modelId;
				return key;
			}
			bool ReasoningEffortNoneAlreadyKnown( const char* providerName, const std::string& modelId )
			{
				std::lock_guard<std::mutex> lock( ReasoningEffortCacheMutex() );
				return ReasoningEffortCacheSet().count( ReasoningEffortCacheKey( providerName, modelId ) ) > 0;
			}
			void MarkReasoningEffortNoneKnown( const char* providerName, const std::string& modelId )
			{
				std::lock_guard<std::mutex> lock( ReasoningEffortCacheMutex() );
				ReasoningEffortCacheSet().insert( ReasoningEffortCacheKey( providerName, modelId ) );
			}

			//! SEQUENCING GATE (see the file header): the DOCUMENT-MUTATING
			//! verb allowlist -- shared by AddToolResult's streak accounting
			//! and GateRefusalResponse's gate check, so the two can never
			//! disagree about which verbs count.  The BATCH forms
			//! (insert_chunks / propose_patches / remove_chunks /
			//! insert_material_scaffold / insert_geometry_scaffold) count too -- they still edit the
			//! document with no visual observation in between, same
			//! blind-edit risk, and if anything a LARGER one (N edits land
			//! per call, so a model that batches would otherwise never
			//! accrue the streak at all and the gate would silently never
			//! fire for exactly the models making the biggest unobserved
			//! edits).
			bool IsMutatingToolName( const std::string& v )
			{
				return v == "insert_chunk" || v == "insert_chunks" ||
				       v == "insert_material_scaffold" ||
				       v == "insert_geometry_scaffold" ||
				       // R2 (2026-08-10): ONE replace_geometry_scaffold call is
				       // ONE blind mutation -- it is deliberately ONE head bump,
				       // ONE history entry and ONE undo step, so it must count
				       // exactly once here too, no more and no less.
				       v == "replace_geometry_scaffold" ||
				       // 88 step 2 (2026-08-19): ONE collapse_to_instances call
				       // is ONE blind mutation on the same argument -- one
				       // composite document swap, one head bump, one undo step.
				       // It counts even though the rewrite is a provable no-op on
				       // the rendered scene: what this streak measures is edits
				       // the model made without looking, and it looked at nothing.
				       v == "collapse_to_instances" ||
				       // 88 S5 (2026-08-20): ONE vary_material call is ONE blind
				       // mutation on the same argument -- one composite document
				       // swap, one head bump, one undo step, made without looking.
				       v == "vary_material" ||
				       // Cat plan item 1 (2026-08-25): ONE fix_blend_scale call
				       // is ONE blind mutation on the same argument -- one
				       // composite document swap (across however many joints it
				       // clamps), one head bump, one undo step, made without
				       // looking.
				       v == "fix_blend_scale" ||
				       // GEOMETRY_SHADING_SIGNALS sec 11 (2026-08-30): ONE
				       // add_wear call is ONE blind mutation on the same
				       // argument -- one composite document swap (a painter or
				       // two plus the material's slots), one head bump, one
				       // undo step, made without looking.
				       v == "add_wear" ||
				       // WETNESS_COAT_DESIGN sec 6/13 (2026-08-31): ONE
				       // add_wetness call is ONE blind mutation on the same
				       // argument -- one composite document swap (a Lambertian
				       // base wrapped in coated_material -- Phase 2; the Phase 1
				       // rewrite to the now-FROZEN polished_material is gone --
				       // or one-to-three field
				       // chunks plus the material's slots on a GGX/PBR base),
				       // one head bump, one undo step, made without looking.
				       v == "add_wetness" ||
				       // CLOTH_FABRIC_DESIGN 9.7 (2026-09-02): ONE
				       // make_fabric call is ONE blind mutation on the same
				       // argument -- one composite document swap (up to four
				       // minted chunks plus every bound object's material
				       // reference), one head bump, one undo step, made
				       // without looking.
				       v == "make_fabric" ||
				       // CLOTH_FABRIC_DESIGN Phase 3 (2026-09-03): ONE
				       // add_fuzz call is ONE blind mutation on the same
				       // argument -- one composite document swap (a
				       // hair_geometry/hair_material/standard_object triad
				       // per bound object), one head bump, one undo step,
				       // made without looking.
				       v == "add_fuzz" ||
				       // Doc 90 R2 (2026-08-23): ONE revert_to_revision call is
				       // ONE blind mutation on the same argument -- one composite
				       // document swap, one head bump, one undo step.  It counts
				       // even though the model necessarily DID look before making
				       // it (a revert answers a render it just saw): the streak
				       // measures edits made since the last look, and a revert is
				       // an edit like any other -- exempting it would let a model
				       // revert-and-edit-and-revert its way to an unbounded
				       // unobserved streak.
				       v == "revert_to_revision" ||
				       // S2 (2026-08-11): ONE build_element call is ONE blind
				       // mutation -- it inserts the whole element's chunks with
				       // no visual observation in between, exactly like one
				       // batched insert_chunks (and, if anything, a LARGER one).
				       // ONE place_element call is likewise ONE blind mutation:
				       // it is deliberately one patch batch, one head bump and
				       // one undo step, so it counts exactly once.  Neither is a
				       // LOOK -- neither renders anything, so neither can reset
				       // the streak the way finish_element's real isolate render
				       // legitimately does.
				       v == "build_element" || v == "place_element" ||
			       // Arc 81 (2026-08-12): ONE light_scene call is ONE blind
			       // mutation -- it inserts a whole lighting design with no
			       // visual observation in between, exactly like one batched
			       // insert_chunks.  ARC 83 SLICE 1 (2026-08-12) made that
			       // call an internal plan-then-per-intent LOOP, and it still
			       // counts exactly ONCE: what this streak measures is the
			       // model's unobserved edits, and the model made one call and
			       // saw one result.  It is NOT a look: the small solo renders
			       // it fires to measure each light's contribution are
			       // internal and ephemeral and no pixel of them reaches the
			       // model, so treating it as an observation would hand every
			       // model a free, image-free streak reset -- the same call
			       // file_build_plan's sketch echo and imagine_scene's
			       // generated image each got, and for the same reason.
			       v == "light_scene" ||
			       // Arc 82 (2026-08-12): ONE populate_scene call is ONE blind
			       // mutation for light_scene's reason exactly -- it inserts a
			       // whole set of placements with no visual observation in
			       // between.  It is even more clearly NOT a look than its
			       // sibling: it fires no render at all, not even an internal
			       // one, so there is nothing here that could be mistaken for
			       // an observation.
			       v == "populate_scene" ||
		       // Arc 83 slices 5 and 6 (2026-08-13): ONE environment_scene
		       // call and ONE frame_scene call are each ONE blind mutation,
		       // for light_scene's reason exactly -- each applies a whole
		       // design with no visual observation in between.  Neither is a
		       // LOOK: environment_scene's two tonal renders and frame_scene's
		       // two identity passes are internal and ephemeral and no pixel of
		       // them reaches the model, so treating either as an observation
		       // would hand every model a free, image-free streak reset -- the
		       // same call light_scene's solo renders, file_build_plan's sketch
		       // echo and imagine_scene's generated image each got, and for the
		       // same reason.
		       v == "environment_scene" ||
		       v == "frame_scene" ||
				       v == "propose_patch" || v == "propose_patches" ||
				       v == "remove_chunk" ||
				       // R1a (2026-08-09): ONE remove_chunks call is ONE
				       // blind mutation, exactly like one batched
				       // insert_chunks -- N chunks leave the document with
				       // no visual observation in between.  A REFUSED call
				       // never counts: the streak accounting in AddToolResult
				       // is gated on the response, not on the verb name.
				       v == "remove_chunks";
			}

			//! The VISUAL-OBSERVE verb allowlist -- resets the blind-edit
			//! streak (see IsMutatingToolName's doc).  compare_to_reference
			//! belongs here for the same reason render/read_image/
			//! read_viewport do: AgentRpc.cpp documents it as a PURE READ
			//! that RENDERS (a visual side-by-side comparison), and the file
			//! header's IMAGE RETENTION rule already treats it as an
			//! image-bearing result alongside those three -- it was simply
			//! missing from this specific allowlist.  query_object_at is
			//! also a look even though it is not image-bearing itself: it
			//! answers from a RENDERED frame (see AgentSession.cpp's
			//! EphemeralRenderCacheGuard), so querying it requires the scene
			//! to have actually been rendered first.  ask_user is
			//! DELIBERATELY neither this nor a mutation: it neither mutates
			//! the document nor observes the rendered result, so (like
			//! read_document/read_schema/read_skill/validate) it leaves the
			//! streak UNCHANGED -- pausing to ask a clarifying question is
			//! not progress toward the blind-edit failure mode this gate
			//! guards against, so it should neither reset nor grow it.
			//!
			//! G2 (2026-08-10): file_build_plan is DELIBERATELY neither, for
			//! exactly ask_user's reason and by the same test.  It does not
			//! mutate the document (no chunk, no param, no head bump), so
			//! counting it as a mutation would refuse a model for declaring a
			//! plan -- and the build-plan gate can force that call, so the two
			//! gates would fight.  It is not a LOOK either: it observes no
			//! rendered pixels, so resetting the blind-edit streak with it
			//! would hand every model a free, image-free streak reset and
			//! silently defeat E4.  It leaves the streak exactly as it found
			//! it.
			//!
			//! G3a (2026-08-10) RE-AFFIRMS THAT CALL, against the one fact
			//! that looks like it should change it: file_build_plan's result
			//! now CARRIES AN IMAGE (the composite sketch echo), and it is
			//! listed in AgentChatCodecs' IsImageResult accordingly.  It is
			//! STILL neither a mutation nor a look.  The sketch is the model's
			//! OWN drawing rasterized back at it -- it observes nothing about
			//! the scene, contains no rendered pixel, and would be identical
			//! on an empty document.  Treating "the result has a PNG" as "the
			//! model looked" is exactly the free streak reset above, only
			//! harder to spot.  The two classifications are deliberately
			//! independent: IsImageResult governs image TRANSPORT (build the
			//! block, count it against the retention cap), this list governs
			//! observation BEHAVIOUR.
			//!
			//! Arc 77 Phase 2 (2026-08-11): `imagine_scene` is likewise
			//! NEITHER, by the same two tests and for a sharper version of
			//! the same reason.  It mutates nothing (no chunk, no param, no
			//! head bump) and the build-plan gate can force it, so counting it
			//! as a mutation would have the two gates fight -- exactly
			//! file_build_plan's argument.  And it is not a LOOK: the image it
			//! returns is the model's own imagination rendered by a provider,
			//! containing no pixel of the actual scene and identical on an
			//! empty document, so resetting the blind-edit streak with it
			//! would hand every model a free, scene-free streak reset -- the
			//! G3a sketch-echo precedent, one step further from the scene.
			//! A RENDER that carries a `sceneTarget` comparison is of course
			//! still a look: it is a `render`, already on the list by name,
			//! and it really did produce scene pixels.
			//!
			//! Doc 90 slice R1 (2026-08-22): `set_render_anchor` is likewise
			//! NEITHER, and the call is easier than its predecessors'.  It
			//! mutates nothing (no chunk, no param, no head bump).  And it is
			//! plainly not a LOOK: it returns no image AT ALL -- it re-points
			//! a bookmark at a render the model has ALREADY seen, so there is
			//! not even a picture to argue about.  A render that carries an
			//! `anchor` composite is of course still a look, for the reason
			//! the sceneTarget paragraph above gives: it is a `render`,
			//! already on the list by name, and it really did produce scene
			//! pixels.
			//! S1 (2026-08-11): `finish_element` IS a look, by the very test
			//! the two paragraphs above apply -- it performs a REAL isolate
			//! render of the live scene and returns those pixels, so it is not
			//! the free, scene-free streak reset a sketch echo or an imagined
			//! target would be.  Refusing it entry here would have this gate
			//! tell a model "N edits in a row without looking" in the turn
			//! right after it looked, which is a false claim in a model-facing
			//! payload.  It is name-based like every other entry, so the one
			//! case where finish_element returns NO image (an element with no
			//! renderable object attributed to it) still resets the streak --
			//! the same granularity a FAILED `render` already has, and the same
			//! direction of error (under-refusing, never over-refusing).
			//!
			//! `reopen_element` is DELIBERATELY neither, by ask_user's test: it
			//! mutates nothing and observes nothing, so it leaves the streak
			//! exactly as it found it.
			bool IsVisualObserveToolName( const std::string& v )
			{
				return v == "render" || v == "read_image" || v == "read_viewport" ||
				       v == "query_object_at" || v == "compare_to_reference" ||
				       // Arc 80 (2026-08-12): scene_inventory is a look by
				       // exactly query_object_at's test -- it answers from a
				       // RENDERED identity frame of the live scene, so
				       // calling it requires the scene to have actually been
				       // rendered.  (The mechanism it belongs to does not
				       // depend on this: the same inventory rides every
				       // `render` result, and `render` is already on the list.)
				       v == "scene_inventory" ||
				       v == "finish_element";
			}
		}

		const char* AgentChatLoop::SystemPrompt()
		{
			return kSystemPrompt;
		}

		void AgentChatLoop::SetSkillIndex( const std::string& indexText )
		{
			// Provider-neutral config (like the provider/model selection):
			// stored verbatim; BuildRequest composes the skills section onto
			// the base prompt when non-empty.  Survives Reset()/SetProvider().
			mSkillIndexText = indexText;
		}

		void AgentChatLoop::SetSystemPromptOverride( const std::string& prompt )
		{
			// See the header doc: verbatim replacement for auxiliary
			// single-purpose loops, NOT cleared by Reset()/SetProvider().
			mSystemPromptOverride = prompt;
		}

		void AgentChatLoop::SetContextBudget( std::size_t highWaterTokens, std::size_t lowWaterTokens )
		{
			// Provider-neutral config (like SetSkillIndex above): stored
			// verbatim, no clamping.  Survives Reset()/SetProvider().
			mContextBudgetHighTokens = highWaterTokens;
			mContextBudgetLowTokens = lowWaterTokens;
		}

		std::size_t AgentChatLoop::EstimateContextTokens() const
		{
			// Context-compaction slice S1: the estimator slice S2's
			// CompactTranscript triggers on (BuildRequest calls it every
			// round; both GUI drivers install a budget via
			// SetContextBudget / kDefaultContextBudget*, so this is a
			// PRODUCTION trigger, not observability).  Deterministic, provider-
			// aware, IMAGE-DISCOUNTED text-proxy estimator:
			//
			//   text tokens  ~= (system prompt + tool defs + PER-ENTRY
			//                    (rawJson bytes - tracked live image
			//                    payload bytes)) / kCharsPerToken
			//   image tokens ~= (live image count) * kTokensPerImage
			//
			// IMAGES ARE DISCOUNTED DELIBERATELY: a base64 image blob bills
			// by pixel area on every real provider, NOT by encoded byte
			// length -- counting its (huge) base64 bytes at the same
			// chars-per-token rate as text would wildly overcount and
			// trigger compaction on image-heavy turns that are actually
			// cheap in text terms.  Live images are already bounded (at
			// most one live render + kMaxLiveUserImages user images -- see
			// the IMAGE RETENTION / USER IMAGE RETENTION rules in the file
			// header), so each is charged a flat per-image token cost
			// instead.  What's subtracted from the text proxy is NOT a flat
			// per-entry charge but the entry's OWN tracked
			// imageContentBytes -- an image-bearing ToolResults entry can
			// co-pack a large non-image tool result (e.g. a read_document
			// alongside a read_image) in the SAME PackToolResults call, and
			// a user message can co-pack a long caption alongside an
			// attachment; a flat per-entry text charge silently dropped
			// that co-packed text from the estimate, under-counting in the
			// dangerous direction (compaction failing to trigger).
			// imageContentBytes is maintained wherever carriesLiveImage /
			// liveUserImageCount change (see ChatTranscriptEntry's doc).
			const std::size_t kCharsPerToken = 4;          // standard rough text proxy
			const std::size_t kTokensPerImage = 1600;      // image billed by area, not base64 len

			std::size_t chars = ComposeSystemPrompt().size();
			if( mCodec ) chars += mCodec->ToolsWireBytes();

			std::size_t imageTokens = 0;
			for( std::size_t i = 0; i < mTranscript.size(); ++i ) {
				const ChatTranscriptEntry& e = mTranscript[i];
				const std::size_t imgs = ( e.carriesLiveImage ? 1u : 0u ) +
				                          static_cast<std::size_t>( e.liveUserImageCount );
				imageTokens += imgs * kTokensPerImage;   // 0 for non-image entries
				chars += ( e.rawJson.size() > e.imageContentBytes )
				         ? ( e.rawJson.size() - e.imageContentBytes ) : 0;
			}
			return chars / kCharsPerToken + imageTokens;
		}

		AgentChatLoop::AgentChatLoop() :
			mCodec( MakeCodec( ChatProvider::OpenAI ) ),
			mProvider( ChatProvider::OpenAI ),
			mModelId( mCodec->DefaultModelId() ),
			mContextBudgetHighTokens( 0 ),
			mContextBudgetLowTokens( 0 ),
			mToolRounds( 0 ),
			mSessionEmitted( false ),
			mElideAllImages( false ),
			// REASONING-EFFORT CAPABILITY MEMOIZATION: pre-arm from the
			// process-wide cache in case an EARLIER AgentChatLoop instance
			// in this process already proved this (provider, model) pair
			// needs the override -- see ReasoningEffortNoneAlreadyKnown's
			// doc comment.  A model this process has never seen 400 for
			// (the overwhelmingly common case) finds the cache empty and
			// this is false, byte-identical to the pre-memoization default.
			mForceReasoningEffortNone(
				ReasoningEffortNoneAlreadyKnown( mCodec->ProviderName(), mModelId ) )
		{
		}

		AgentChatLoop::~AgentChatLoop()
		{
		}

		void AgentChatLoop::Reset()
		{
			// Eval-harness E1: a direct Reset closes the trajectory session
			// with a "reset" summary (no-op when SetProvider already closed
			// it as "provider_switch", or when no session is active).
			CloseTrajectorySession( "reset" );
			mTranscript.clear();
			mPendingCalls.clear();
			mPendingResults.clear();
			mToolLineStash.clear();
			mToolRounds = 0;
			mMalformedRetries = 0;
			mPendingCorrective.clear();
			// Describes the transcript we just cleared, so it goes with it.
			mCompactedEntryCount = 0;
			mBlindEditStreak = 0;
			mGateRefusedCallIds.clear();
			// Describe the transcript we just cleared, like mCompactedEntryCount.
			mDriverNoteCount = 0;
			mLastDriverNoteText.clear();
			// A fresh session may target a different, image-capable model --
			// the text-only proof does not carry across a Reset/SetProvider.
			mElideAllImages = false;
			// Doc 91 L3b: the Compose signal describes the transcript just
			// cleared, so a fresh conversation retires its skills afresh.
			mComposeSkillRetirementDone = false;
			// Likewise, a fresh session may target a different model that
			// has no reasoning-vs-tools conflict at all -- but re-arm from
			// the process-wide cache rather than blindly clearing: if THIS
			// process already proved (mProvider, mModelId) needs the
			// override (learned by an earlier session, possibly this same
			// loop instance before this very Reset), a fresh session
			// against the SAME pair should not have to pay the wasted
			// round-trip again.  mProvider/mModelId are already the
			// TARGET pair by the time Reset() runs (SetProvider sets them
			// before calling Reset(); a direct Reset() keeps the current
			// pair) -- see ReasoningEffortNoneAlreadyKnown's doc comment.
			mForceReasoningEffortNone =
				ReasoningEffortNoneAlreadyKnown( mCodec->ProviderName(), mModelId );
		}

		void AgentChatLoop::SetProvider( ChatProvider provider, const std::string& modelId )
		{
			// Eval-harness E1: close the current trajectory session BEFORE
			// the provider swap so the summary belongs to the old provider and
			// the next session record reflects the new one.  Reset() below then
			// finds the session already closed (a no-op "reset").
			CloseTrajectorySession( "provider_switch" );
			// SWITCHING PROVIDER RESETS THE TRANSCRIPT: assistant entries
			// are provider-native raw JSON and cannot cross providers.
			mProvider = provider;
			mCodec = MakeCodec( provider );
			mModelId = modelId.empty() ? std::string( mCodec->DefaultModelId() ) : modelId;

			// Anti-spin backstop follows the provider's COST posture, unless
			// a host pinned its own cap (the eval runner does, right after
			// this call -- and its explicit value must win).  A local round
			// costs only wall time, so the backstop sits far out of the way
			// of long iterative scene builds; a hosted round costs money, so
			// it stays bounded.  Neither is a budget: a host that needs a
			// real spend limit enforces it in its own budget accounting.
			if( !mToolRoundsCapExplicit ) {
				mMaxToolRoundsPerTurn = ( provider == ChatProvider::Local )
					? kMaxToolRoundsPerTurnLocal
					: kMaxToolRoundsPerTurn;
			}

			Reset();
		}

		namespace
		{
			bool IsBlank( const std::string& text )
			{
				for( std::size_t i = 0; i < text.size(); ++i ) {
					const char c = text[i];
					if( c != ' ' && c != '\t' && c != '\n' && c != '\r' ) return false;
				}
				return true;
			}

			//! Case-insensitive substring test (ASCII).
			bool ContainsCI( const std::string& hay, const char* needle )
			{
				const std::size_t nlen = std::strlen( needle );
				if( nlen == 0 ) return true;
				if( hay.size() < nlen ) return false;
				for( std::size_t i = 0; i + nlen <= hay.size(); ++i ) {
					std::size_t j = 0;
					for( ; j < nlen; ++j ) {
						char a = hay[i + j];
						char b = needle[j];
						if( a >= 'A' && a <= 'Z' ) a = static_cast<char>( a - 'A' + 'a' );
						if( b >= 'A' && b <= 'Z' ) b = static_cast<char>( b - 'A' + 'a' );
						if( a != b ) break;
					}
					if( j == nlen ) return true;
				}
				return false;
			}

			//! TEXT-ONLY-MODEL IMAGE-REJECTION detection.  A text-only
			//! backend (observed: Ollama's qwen3:32b via the OpenAI-
			//! compatible Local provider) answers the NEXT request after an
			//! image was packed into the conversation with HTTP 400 whose
			//! body reads e.g. "Multimodal data provided, but model does not
			//! support multimodal requests".  The match is deliberately
			//! NARROW -- status must be exactly 400 AND the raw body must
			//! contain BOTH "multimodal" and "not support" (case-
			//! insensitive) -- so an ordinary bad-request 400 (malformed
			//! JSON, unknown model, rate-limit-shaped 400, ...) does NOT
			//! trigger the image-elide retry.  Both tokens are provider-
			//! stable substrings of the observed message; requiring the
			//! pair avoids matching a 400 that merely mentions one word.
			bool IsMultimodalUnsupported400( long httpStatus, const std::string& rawBody )
			{
				if( httpStatus != 400 ) return false;
				return ContainsCI( rawBody, "multimodal" ) &&
				       ContainsCI( rawBody, "not support" );
			}

			//! REASONING-MODEL TOOLS-VS-EFFORT 400 detection.  An OpenAI-
			//! family reasoning model (observed: gpt-5.6-terra, over
			//! /v1/chat/completions) answers a function-tools request with
			//! HTTP 400: "Function tools with reasoning_effort are not
			//! supported for gpt-5.6-terra in /v1/chat/completions. To use
			//! function tools, use /v1/responses or set reasoning_effort to
			//! 'none'." -- the model's server-side default reasoning_effort
			//! is incompatible with tool calling on this endpoint, even
			//! though this codebase never sends a reasoning_effort field
			//! itself.  The match is deliberately NARROW, mirroring
			//! IsMultimodalUnsupported400 -- status must be exactly 400 AND
			//! the raw body must contain BOTH "reasoning_effort" and
			//! "not support" (case-insensitive) -- so an ordinary bad-
			//! request 400 does not trigger the retry.
			bool IsReasoningEffortToolsUnsupported400( long httpStatus, const std::string& rawBody )
			{
				if( httpStatus != 400 ) return false;
				return ContainsCI( rawBody, "reasoning_effort" ) &&
				       ContainsCI( rawBody, "not support" );
			}
		}

		namespace
		{
			// Eval-harness E1: the auth header names stripped from every
			// recorded request (case-insensitive) -- the key must never reach
			// a trajectory line via the header path.
			bool IsAuthHeaderName( const std::string& name )
			{
				std::string lower;
				lower.reserve( name.size() );
				for( std::size_t i = 0; i < name.size(); ++i ) {
					char c = name[i];
					if( c >= 'A' && c <= 'Z' ) c = static_cast<char>( c - 'A' + 'a' );
					lower += c;
				}
				return lower == "authorization" || lower == "x-api-key" ||
				       lower == "x-goog-api-key";
			}

			//! A copy of `req` with every auth header removed by name.
			ChatHttpRequest StripAuthHeaders( const ChatHttpRequest& req )
			{
				ChatHttpRequest out;
				out.url = req.url;
				out.body = req.body;
				for( std::size_t i = 0; i < req.headers.size(); ++i ) {
					if( IsAuthHeaderName( req.headers[i].first ) ) continue;
					out.headers.push_back( req.headers[i] );
				}
				return out;
			}
		}

		void AgentChatLoop::AddUserMessage( const std::string& text )
		{
			AddUserMessage( text, std::vector<ChatAttachment>() );
		}

		void AgentChatLoop::AddUserMessage( const std::string& text,
		                                    const std::vector<ChatAttachment>& attachments )
		{
			// EMPTY / whitespace-only text with NO attachments is a
			// documented NO-OP (see the header): Anthropic hard-400s an
			// empty text block, so recording one would poison every later
			// request.  The caller sent nothing, so nothing is flushed or
			// reset either -- the turn state stays exactly as it was. An
			// attachment-only message (blank text, non-empty attachments)
			// is legitimate -- MakeUserEntry omits the empty text block
			// for that case (see AgentChatCodecs.cpp) -- so the no-op only
			// fires when BOTH are empty.
			if( IsBlank( text ) && attachments.empty() ) return;

			// A genuine user message starts a new turn: restore the
			// malformed-tool-call retry budget and discard a corrective
			// the driver never sent (the user's words supersede it).
			if( !mAppendingCorrective ) {
				mMalformedRetries = 0;
				mPendingCorrective.clear();
			}

			// Eval-harness E1: ensure the session record leads the trajectory.
			EnsureSessionRecordEmitted();

			// Pending tool calls belong to the PREVIOUS assistant turn --
			// flush them ahead of the new user message so the wire order
			// stays assistant(tool_use) -> user(tool_results) -> user(text).
			// Unanswered calls get synthesized error results in the flush.
			FlushPendingToolResults();

			ChatTranscriptEntry entry;
			entry.role = ChatTranscriptEntry::Role::User;
			entry.displayText = text;
			entry.rawJson = mCodec->MakeUserEntry( text, attachments );
			entry.liveUserImageCount = static_cast<int>( attachments.size() );
			// EstimateContextTokens's per-entry text proxy excludes tracked
			// live image payload bytes (images bill by area, not encoded
			// length) -- track the raw base64 payload size here so a long
			// co-packed caption is NOT silently dropped from the estimate.
			for( std::size_t i = 0; i < attachments.size(); ++i )
				entry.imageContentBytes += attachments[i].base64Data.size();
			mTranscript.push_back( entry );

			// Eval-harness E1: record the user turn (text + attachment count).
			// A loop-injected corrective is NOT a human turn: it is recorded
			// as a history_edit by BuildRequest instead (eval readers count
			// run_type "user" records as human turns).
			if( mRecorder && !mAppendingCorrective ) {
				TrajectoryUserRecord u;
				u.text = text;
				u.attachments = static_cast<int>( attachments.size() );
				mRecorder->EmitUser( u );
			}

			// USER IMAGE RETENTION (see the file header): elide the oldest
			// live user images across the WHOLE transcript, just enough
			// that the running total never exceeds kMaxLiveUserImages.
			// Walking oldest-first and only ever touching User entries
			// (Assistant/ToolResults entries always carry
			// liveUserImageCount == 0, so this loop never looks at them).
			if( !attachments.empty() ) {
				int totalLive = 0;
				for( std::size_t i = 0; i < mTranscript.size(); ++i )
					totalLive += mTranscript[i].liveUserImageCount;

				int toElide = totalLive - kMaxLiveUserImages;
				for( std::size_t i = 0; toElide > 0 && i < mTranscript.size(); ++i ) {
					ChatTranscriptEntry& e = mTranscript[i];
					if( e.role != ChatTranscriptEntry::Role::User || e.liveUserImageCount <= 0 )
						continue;
					const int elideHere = ( toElide < e.liveUserImageCount ) ? toElide : e.liveUserImageCount;
					const std::size_t beforeBytes = e.rawJson.size();
					e.rawJson = mCodec->RewriteElidedUserImages( e.rawJson, elideHere );
					e.liveUserImageCount -= elideHere;
					toElide -= elideHere;
					// Shrink the tracked live-image payload by the byte
					// delta this rewrite just removed (see
					// EstimateContextTokens); force to 0 once no live
					// images remain so rounding never leaves a residue.
					e.imageContentBytes -= std::min( e.imageContentBytes, beforeBytes - e.rawJson.size() );
					if( e.liveUserImageCount == 0 ) e.imageContentBytes = 0;
					// Eval-harness E1: record the transcript rewrite.
					if( mRecorder ) {
						TrajectoryHistoryEditRecord h;
						h.entryIndex = static_cast<int>( i );
						h.beforeBytes = static_cast<long long>( beforeBytes );
						h.afterBytes = static_cast<long long>( e.rawJson.size() );
						h.reason = "user_image_elision";
						mRecorder->EmitHistoryEdit( h );
					}
				}
			}

			// A new conversation-turn: the tool-round cap starts over, and so
			// does the SEQUENCING GATE's blind-edit streak.  DECISION (E4):
			// a new user message ALWAYS resets the streak, even mid-gate --
			// i.e. a redirect ("actually, make it blue instead") immediately
			// un-gates the next mutating call, without requiring a look
			// first.  Justification: the gate exists to stop a model from
			// compounding errors it never checked, but a human who just
			// spoke has, by definition, looked at SOMETHING (the running
			// conversation/scene state) and made a deliberate judgment call
			// to redirect -- inheriting a stale gate from an unrelated prior
			// streak would refuse the model's very first attempt to act on
			// fresh, human-supervised instructions, for no safety benefit.
			// This mirrors the tool-round cap immediately above it (also
			// reset unconditionally by a new user turn) and was already
			// true of the pre-gate blind-edit-NUDGE streak this replaces --
			// carried forward unchanged, now serving the gate instead.
			mToolRounds = 0;
			mBlindEditStreak = 0;
		}

		ChatHttpRequest AgentChatLoop::BuildRequest( const std::string& apiKey )
		{
			FlushPendingToolResults();

			// MALFORMED-TOOL-CALL RECOVERY: append the queued corrective as an
			// ordinary user turn (user-role text after a user turn / tool
			// results is the shape AddUserMessage already produces for every
			// provider).  It is NOT a new conversation turn, so the
			// tool-round counter is preserved.
			if( !mPendingCorrective.empty() ) {
				const std::string corrective = mPendingCorrective;
				mPendingCorrective.clear();
				const int savedRounds = mToolRounds;
				const int savedBlindStreak = mBlindEditStreak;
				mAppendingCorrective = true;
				AddUserMessage( corrective );
				mAppendingCorrective = false;
				// Same wire shape as a user entry (MakeUserEntry), but a
				// loop-injected note, NOT a span boundary: CompactTranscript
				// must never treat it as a turn the user took, or repeated
				// correctives could let it erase the real request's span.
				if( !mTranscript.empty() &&
				    mTranscript.back().role == ChatTranscriptEntry::Role::User ) {
					mTranscript.back().role = ChatTranscriptEntry::Role::DriverNote;
					++mDriverNoteCount;
					mLastDriverNoteText = corrective;
					RecordHistoryEdit( "malformed_tool_call_corrective", 0,
					                   static_cast<long long>( mTranscript.back().rawJson.size() ),
					                   static_cast<int>( mTranscript.size() ) - 1, corrective );
				}
				mToolRounds = savedRounds;
				mBlindEditStreak = savedBlindStreak;
			}

			// TEXT-ONLY-MODEL IMAGE-REJECTION RECOVERY: once a model has
			// proven text-only, every request stays image-free -- strip any
			// image the flush above may have just packed (a new read_image
			// result) before it reaches the wire.  Idempotent no-op in the
			// common case (nothing live), so the pre-fix byte shape is
			// preserved for every image-capable session.
			if( mElideAllImages ) ElideAllLiveImages();

			// Nothing to send: refuse with an EMPTY request (url == "").
			// Documented in the header; the caller must not perform it.
			if( mTranscript.empty() )
				return ChatHttpRequest();

			// Context-compaction slice S2: drop the oldest whole spans when
			// over the token budget.  Runs AFTER the flush + image-elision
			// passes above (so there are no unanswered tool_use blocks to
			// split) and BEFORE rawEntries assembly (so it sees the final
			// transcript before it is serialized).  A no-op when the budget
			// is disabled/invalid or we are under the high-water mark.
			CompactTranscript();

			std::vector<std::string> rawEntries;
			rawEntries.reserve( mTranscript.size() );
			for( std::size_t i = 0; i < mTranscript.size(); ++i )
				rawEntries.push_back( mTranscript[i].rawJson );

			// Facet 5 slice S1: append the skills section (when set) to the
			// base prompt.  An empty index text sends the base prompt
			// UNCHANGED -- byte-identical to the pre-S1 behaviour.
			//
			// PROMPT-CACHE INVARIANT: this is the ONLY input to the system
			// block, and it is a pure function of (base prompt, skill index,
			// override) -- none of which change per request.  The system
			// prompt is therefore BYTE-IDENTICAL on every request of a
			// session.  Nothing transient may be folded in here: tools render
			// before system in every provider's cache prefix, so one changed
			// system byte invalidates tools + system + the whole history for
			// that request AND for the next one (which differs again by
			// reverting).  An early blind-edit NUDGE design used to append
			// advisory text here (and, after that, to the conversation
			// instead) -- both were retired for the SEQUENCING GATE (see the
			// file header), which needs no system-prompt or conversation
			// content at all: it answers a tool call, through the ordinary
			// ToolResults path.
			const std::string systemPrompt = ComposeSystemPrompt();

			// The key goes straight through to the codec's auth header and
			// is retained NOWHERE in this object.  REASONING-MODEL TOOLS-
			// VS-EFFORT 400 RECOVERY: once a reasoning model has proven the
			// tools/effort conflict, every request explicitly asks for
			// reasoning_effort "none" (see mForceReasoningEffortNone).
			ChatHttpRequest req = mCodec->BuildRequest(
				mModelId, apiKey, systemPrompt, rawEntries, mForceReasoningEffortNone );

			// Eval-harness E1: cache the request for RecordHttpRound's
			// convenience overload -- but with EVERY auth header STRIPPED so
			// the key is still held NOWHERE in this object (the same rule the
			// class contract states).
			if( mRecorder ) mLastRequest = StripAuthHeaders( req );

			return req;
		}

		ChatStepResult AgentChatLoop::HandleResponse( long httpStatus, const std::string& rawBody )
		{
			// Caller-contract guard: a legitimate response can only follow
			// a BuildRequest, and BuildRequest flushes the pending set --
			// so a HandleResponse while tool calls are still pending is a
			// double-consume for one round.  Refuse it, recording nothing.
			if( !mPendingCalls.empty() ) {
				ChatStepResult refused;
				refused.kind = ChatStepResult::Kind::ProviderError;
				refused.errorKind = ChatErrorKind::Misuse;
				refused.errorMessage =
					"chat-loop misuse: HandleResponse called while " +
					std::to_string( mPendingCalls.size() ) +
					" tool call(s) of the previous turn are still pending -- resolve them "
					"with AddToolResult (or BuildRequest/AddUserMessage, which flush them "
					"with synthesized error results) before handling another response";
				return refused;
			}

			ChatParsedResponse pr = mCodec->ParseResponse( httpStatus, rawBody );

			// TEXT-ONLY-MODEL IMAGE-REJECTION RECOVERY: a text-only backend
			// 400-rejects the request because a prior read_image (or a user
			// attachment) put an image on the wire.  Detect it NARROWLY
			// (status 400 + "multimodal"/"not support" in the body), and
			// only the FIRST time (mElideAllImages gates once-per-session,
			// which is also once-per-round: the retry request carries no
			// image, so a well-behaved server cannot 400-multimodal it
			// again; a misbehaving one that does finds mElideAllImages
			// already set and falls through to the normal provider_error).
			// On detection: elide EVERY live image from the transcript, set
			// the sticky bool so later rounds stay image-free, and flag the
			// step so the driver re-issues the SAME round once.  The step
			// stays a ProviderError (errorKind Http) so that if the retry
			// ALSO fails the existing error UX is unchanged; nothing is
			// recorded either way (the ProviderError contract).
			if( pr.step.kind == ChatStepResult::Kind::ProviderError &&
			    pr.step.errorKind == ChatErrorKind::Http &&
			    !mElideAllImages &&
			    IsMultimodalUnsupported400( httpStatus, rawBody ) ) {
				mElideAllImages = true;
				ElideAllLiveImages();
				pr.step.retryWithoutImages = true;
				return pr.step;
			}

			// REASONING-MODEL TOOLS-VS-EFFORT 400 RECOVERY: an OpenAI-family
			// reasoning model 400-rejects a function-tools request because
			// its server-side default reasoning_effort conflicts with tool
			// calling over /v1/chat/completions.  Detect it NARROWLY (status
			// 400 + "reasoning_effort"/"not support" in the body), and only
			// the FIRST time (mForceReasoningEffortNone gates once-per-
			// session/once-per-round, mirroring the image-rejection
			// recovery above).  On detection: set the sticky bool so this
			// and every later BuildRequest explicitly sends
			// "reasoning_effort":"none" (the documented remedy for staying
			// on /v1/chat/completions -- see mForceReasoningEffortNone's
			// header comment for why this is an ADD, not an omission), and
			// flag the step so the driver re-issues the SAME round once.
			// The step stays a ProviderError (errorKind Http) so that if the
			// retry ALSO fails the existing error UX is unchanged; nothing
			// is recorded either way (the ProviderError contract).  ALSO
			// records the fact into the process-wide capability cache
			// (ReasoningEffortNoneAlreadyKnown/MarkReasoningEffortNoneKnown)
			// so every LATER AgentChatLoop instance in this process against
			// the SAME (provider, model) starts pre-armed and never pays
			// this wasted round-trip again -- see that cache's doc comment.
			if( pr.step.kind == ChatStepResult::Kind::ProviderError &&
			    pr.step.errorKind == ChatErrorKind::Http &&
			    !mForceReasoningEffortNone &&
			    IsReasoningEffortToolsUnsupported400( httpStatus, rawBody ) ) {
				mForceReasoningEffortNone = true;
				MarkReasoningEffortNoneKnown( mCodec->ProviderName(), mModelId );
				pr.step.retryReasoningEffortNone = true;
				return pr.step;
			}

			// MALFORMED-TOOL-CALL RECOVERY (Gemini finishReason
			// MALFORMED_FUNCTION_CALL; OpenAI-family non-object arguments):
			// the turn carries no executable call and nothing is recorded
			// (a Gemini one is a single EMPTY text part, invalid to echo).
			// Within a bounded per-turn budget, queue a corrective user
			// message for the next BuildRequest and flag the driver to
			// re-issue; beyond it the error surfaces with a clear message.
			if( pr.step.kind == ChatStepResult::Kind::ProviderError &&
			    pr.step.errorKind == ChatErrorKind::MalformedToolCall ) {
				if( mMalformedRetries >= kMaxMalformedToolCallRetries ) {
					pr.step.errorMessage += " -- the model produced a malformed tool call " +
						std::to_string( mMalformedRetries + 1 ) +
						" times in a row despite corrective instructions; giving up on this turn";
					return pr.step;
				}
				++mMalformedRetries;
				// Provider text is model-authored: flatten control characters
				// and newlines so it cannot restructure the corrective.
				std::string detail = pr.step.errorMessage;
				for( std::size_t i = 0; i < detail.size(); ++i ) {
					const unsigned char ch = static_cast<unsigned char>( detail[i] );
					if( ch < 0x20 || ch == 0x7f ) detail[i] = ' ';
				}
				if( detail.size() > 300 ) detail = detail.substr( 0, 300 ) + "...";
				mPendingCorrective =
					"[automatic notice] Your previous tool call was malformed and was NOT executed: " +
					detail + "\n"
					"Tool arguments must be a valid JSON object. In particular, string values "
					"(including every element of an array of strings such as `chunks`) must be JSON "
					"strings: wrapped in double quotes, with newlines escaped as \\n, tabs as \\t "
					"and inner double quotes as \\\". Please re-issue the tool call with valid JSON arguments.";
				pr.step.retryDegenerateTurn = true;
				return pr.step;
			}

			if( pr.step.kind == ChatStepResult::Kind::ToolCalls ) {
				// Iteration cap: the (kMaxToolRoundsPerTurn+1)-th tool round
				// within one conversation-turn is refused WITHOUT recording
				// the assistant turn -- the transcript stays at its previous
				// consistent state (no unanswered tool_use on the wire) and
				// a new AddUserMessage resets the counter.
				if( mToolRounds >= mMaxToolRoundsPerTurn ) {
					ChatStepResult capped;
					capped.kind = ChatStepResult::Kind::ProviderError;
					capped.errorKind = ChatErrorKind::IterationCap;
					capped.errorMessage =
						"iteration cap: the model requested more than " +
						std::to_string( mMaxToolRoundsPerTurn ) +
						" tool rounds in one turn; stopping so the loop cannot spin";
					return capped;
				}
				++mToolRounds;
				mMalformedRetries = 0;   // the cap counts CONSECUTIVE malformed calls

				ChatTranscriptEntry entry;
				entry.role = ChatTranscriptEntry::Role::Assistant;
				entry.displayText = pr.assistantDisplayText;
				// DISPLAY-LAYER ENRICHMENT: mirrors displayText <- pr.assistantDisplayText
				// immediately above -- DISPLAY-ONLY, see the CRITICAL INVARIANT
				// block on ChatTranscriptEntry::reasoningText (AgentChatLoop.h).
				entry.reasoningText = pr.reasoningText;
				entry.rawJson = pr.assistantEntryJson;
				mTranscript.push_back( entry );

				mPendingCalls = pr.step.toolCalls;
				mPendingResults.clear();
			}
			else if( pr.step.kind == ChatStepResult::Kind::FinalText ) {
				mMalformedRetries = 0;
				ChatTranscriptEntry entry;
				entry.role = ChatTranscriptEntry::Role::Assistant;
				entry.displayText = pr.assistantDisplayText;
				// DISPLAY-LAYER ENRICHMENT: see the tool-call branch above.
				entry.reasoningText = pr.reasoningText;
				entry.rawJson = pr.assistantEntryJson;
				mTranscript.push_back( entry );

				mPendingCalls.clear();
				mPendingResults.clear();
			}
			// ProviderError: record nothing -- the transcript stays at its
			// previous consistent state and the caller may retry.

			return pr.step;
		}

		std::string AgentChatLoop::ToolCallToJsonRpcLine( const ChatToolCall& call, int rpcId )
		{
			JsonValue params;
			std::string perr;
			if( !JsonParse( call.argsJson, params, perr ) || !params.isObject() )
				params = JsonValue::MakeObject();

			JsonValue req = JsonValue::MakeObject();
			req.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
			req.set( "id", JsonValue::MakeNumber( static_cast<double>( rpcId ) ) );
			req.set( "method", JsonValue::MakeString( call.name ) );
			req.set( "params", params );
			const std::string line = JsonSerialize( req );

			// Eval-harness E1: stamp the dispatch start + line, keyed by call
			// id, so AddToolResult can complete the `tool` record's latency.
			if( mRecorder ) {
				ToolLinePending pend;
				pend.id = call.id;
				pend.line = line;
				pend.startMs = mTrajectoryClock ? mTrajectoryClock() : TrajectoryNowMs();
				mToolLineStash.push_back( pend );
			}
			return line;
		}

		std::string AgentChatLoop::GateRefusalResponse( const ChatToolCall& call, int rpcId )
		{
			if( !IsMutatingToolName( call.name ) ) return std::string();
			if( mBlindEditGateThreshold <= 0 ) return std::string();
			if( mBlindEditStreak < mBlindEditGateThreshold ) return std::string();

			// Gated: this call would be the (threshold+1)-th (or later)
			// consecutive mutation with no look between.  Mark the call id
			// so the AddToolResult the caller makes next (with THIS
			// envelope, per the contract) knows to skip the streak
			// accounting -- a refused call never touched the document, so
			// it is not itself a blind edit and must not advance the streak
			// further (every refusal reports the SAME streak count until a
			// look resets it).
			mGateRefusedCallIds.push_back( call.id );

			char msg[400];
			std::snprintf( msg, sizeof( msg ),
				"%d document edits in a row without looking. Rendering catches compounding "
				"errors -- call render (a small preview is enough) or read_viewport, then "
				"edits continue.",
				mBlindEditStreak );

			JsonValue result = JsonValue::MakeObject();
			result.set( "applied",   JsonValue::MakeBool( false ) );
			result.set( "status",    JsonValue::MakeString( "rejected" ) );
			result.set( "retriable", JsonValue::MakeBool( true ) );
			result.set( "message",   JsonValue::MakeString( msg ) );

			JsonValue env = JsonValue::MakeObject();
			env.set( "jsonrpc", JsonValue::MakeString( "2.0" ) );
			env.set( "id", JsonValue::MakeNumber( static_cast<double>( rpcId ) ) );
			env.set( "result", result );
			return JsonSerialize( env );
		}

		void AgentChatLoop::AddToolResult( const ChatToolCall& call, const std::string& rawJsonRpcResponseLine )
		{
			// Accept a result ONLY for a pending, not-yet-answered call of
			// the current assistant turn (documented in the header): an id
			// that is not pending, or a second result for an id that
			// already has one, is IGNORED -- first result wins.
			bool pending = false;
			for( std::size_t i = 0; i < mPendingCalls.size(); ++i ) {
				if( mPendingCalls[i].id == call.id ) { pending = true; break; }
			}
			if( !pending ) return;
			for( std::size_t i = 0; i < mPendingResults.size(); ++i ) {
				if( mPendingResults[i].first.id == call.id ) return;
			}

			mPendingResults.push_back( std::make_pair( call, rawJsonRpcResponseLine ) );

			// SEQUENCING GATE (see kDefaultBlindEditGateThreshold and the
			// file header): track a run of document mutations with no
			// VISUAL observation between them.  A model building a whole
			// scene can slip into "insert forever, never look" -- measured:
			// a local model emitted 70-100+ chunks and rendered zero times.
			// We reset the run on any visual observe (IsVisualObserveToolName),
			// leave it UNCHANGED on a non-visual read (read_document /
			// read_schema / read_skill / validate -- inspecting text or the
			// registry is not looking at the RENDERED result) and on
			// ask_user (see IsVisualObserveToolName's doc), and grow it on a
			// mutation (IsMutatingToolName) -- UNLESS this particular result
			// is itself a GateRefusalResponse the caller just built for this
			// exact call id, in which case nothing was actually mutated and
			// the streak must not move at all (see GateRefusalResponse's
			// doc).  GateRefusalResponse is what actually REFUSES a call
			// once the streak reaches the threshold; this block only ever
			// counts.
			{
				bool wasGateRefused = false;
				for( std::size_t i = 0; i < mGateRefusedCallIds.size(); ++i ) {
					if( mGateRefusedCallIds[i] == call.id ) {
						wasGateRefused = true;
						mGateRefusedCallIds.erase( mGateRefusedCallIds.begin() + i );
						break;
					}
				}
				if( !wasGateRefused ) {
					if( IsVisualObserveToolName( call.name ) ) {
						mBlindEditStreak = 0;
					}
					else if( IsMutatingToolName( call.name ) ) {
						++mBlindEditStreak;
					}
				}
			}

			// Eval-harness E1: complete the `tool` record for this call --
			// pair the stamped JSON-RPC line/latency with the response envelope.
			if( mRecorder ) {
				EnsureSessionRecordEmitted();
				TrajectoryToolRecord t;
				t.name = call.name;
				t.callId = call.id;
				t.argsJson = call.argsJson.empty() ? std::string( "{}" ) : call.argsJson;
				t.jsonRpcResponse = rawJsonRpcResponseLine;
				const int64_t now = mTrajectoryClock ? mTrajectoryClock() : TrajectoryNowMs();
				for( std::size_t k = 0; k < mToolLineStash.size(); ++k ) {
					if( mToolLineStash[k].id == call.id ) {
						t.jsonRpcRequest = mToolLineStash[k].line;
						t.latencyMs = now - mToolLineStash[k].startMs;
						mToolLineStash.erase( mToolLineStash.begin() + k );
						break;
					}
				}
				// Durable document snapshots: the SAME headVersion object this
				// loop already parses for t.headVersionAfter also carries the
				// uuid half of the identity that snapshot policy needs (see
				// SetDocumentSnapshotProvider) -- t.headVersionAfter stays
				// revision-only (unchanged wire contract), but this call also
				// wants the uuid, so it is parsed alongside into locals rather
				// than added to TrajectoryToolRecord.
				bool     headVersionAdvanced = false;
				uint64_t headVersionUuid = 0;
				uint64_t headVersionRevision = 0;
				JsonValue env;
				std::string perr;
				if( JsonParse( rawJsonRpcResponseLine, env, perr ) && env.isObject() ) {
					const JsonValue* errp = env.find( "error" );
					if( errp && !errp->isNull() ) t.error = true;
					const JsonValue& result = env.get( "result" );
					if( result.isObject() ) {
						const JsonValue& hv = result.get( "headVersion" );
						if( hv.isObject() ) {
							if( hv.get( "revision" ).isNumber() ) {
								t.headVersionAfter = static_cast<long long>( hv.get( "revision" ).asNumber() );
								headVersionRevision = static_cast<uint64_t>( hv.get( "revision" ).asNumber() );
								headVersionAdvanced = true;
							}
							if( hv.get( "uuid" ).isNumber() )
								headVersionUuid = static_cast<uint64_t>( hv.get( "uuid" ).asNumber() );
						}
						else if( hv.isNumber() ) {
							t.headVersionAfter = static_cast<long long>( hv.asNumber() );
							headVersionRevision = static_cast<uint64_t>( hv.asNumber() );
							headVersionAdvanced = true;
						}
					}
				}
				mRecorder->EmitTool( t );

				// Durable document snapshots, head_bump path -- see
				// SetDocumentSnapshotProvider.  AGENT RPC THREAD DISCIPLINE:
				// AddToolResult runs on whatever thread dispatches a tool
				// result back into this loop, which in the GUI's in-app
				// topology is the agent RPC thread -- the SAME thread every
				// tool dispatch and read verb runs on, matching
				// AgentSession::ReadDocumentSnapshot's documented discipline
				// (the provider this loop calls is a thin wrapper around it).
				// uuid 0 is the documented "no retained head" sentinel
				// (Cst.h:206, CstHeadVersion::uuid) -- e.g. read_document on a
				// session with no CST head reports {uuid:0, revision:0}, which
				// looks "advanced" against a fresh trace's zero-init locals but
				// names no real document, so skip the provider call entirely.
				if( headVersionAdvanced && headVersionUuid != 0 )
					MaybeEmitHeadBumpSnapshot( headVersionUuid, headVersionRevision );
			}

			// Once every pending call of the assistant turn has a result,
			// pack them ALL into one user message (Anthropic requires the
			// parallel tool_use blocks to be answered together).
			if( mPendingResults.size() >= mPendingCalls.size() )
				FlushPendingToolResults();
		}

		namespace
		{
			//! Back off from byte offset `n` (into `s`) while the byte there
			//! is a UTF-8 CONTINUATION byte ((b & 0xC0) == 0x80), returning
			//! the largest cut position <= `n` that does NOT land inside a
			//! multi-byte codepoint.  SHARED by every byte-count truncation
			//! in this file -- the 8KB resultJson cap in
			//! FlushPendingToolResults and ToolOutcomeLine's ~80-char
			//! message cap below (via TruncateForOutcome) -- so cutting a
			//! provider- or RPC-supplied string at a fixed byte count can
			//! never split a multi-byte sequence and emit invalid UTF-8.
			//! `n >= s.size()` is returned unchanged (nothing to cut); the
			//! back-off floor is 0 (an empty prefix is always valid UTF-8,
			//! so a pathological string of nothing but continuation bytes
			//! degrades safely rather than looping).
			std::size_t Utf8SafeCutPoint( const std::string& s, std::size_t n )
			{
				if( n >= s.size() ) return n;
				while( n > 0 && ( static_cast<unsigned char>( s[n] ) & 0xC0 ) == 0x80 ) --n;
				return n;
			}

			//! Truncate `s` to at most `maxChars` bytes (UTF-8-safe -- see
			//! Utf8SafeCutPoint), appending "..." when it was longer --
			//! shared by ToolOutcomeLine's error/rejection arms so a
			//! runaway provider- or RPC-supplied message string can never
			//! blow up the one-line outcome summary.
			std::string TruncateForOutcome( const std::string& s, std::size_t maxChars )
			{
				if( s.size() <= maxChars ) return s;
				return s.substr( 0, Utf8SafeCutPoint( s, maxChars ) ) + "...";
			}

			//! DISPLAY-LAYER ENRICHMENT: the "read schema tells you nothing"
			//! fix.  Turns one tool call's raw JSON-RPC response ENVELOPE
			//! line into a short, deterministic, human-readable one-liner
			//! for the GUI's transcript row -- e.g. "160x120, luma 0.19" for
			//! a render, "3/4 applied" for a batch insert.  DISPLAY-ONLY:
			//! the caller (FlushPendingToolResults) never feeds this string
			//! back onto the wire.
			//!
			//! Deterministic rules, in priority order (mirrors the class's
			//! design brief exactly -- a parse failure or any shape this
			//! function does not recognize degrades to a safe generic
			//! string rather than guessing or crashing):
			//!   1. A JSON-RPC `error` envelope           -> "error: <msg, <=80 chars>"
			//!   2. result.status == "rejected"            -> "rejected: <issues[0].reason `param`, or <=80 chars of message>"
			//!   3. result.status == "conflict"             -> "conflict (stale base)"
			//!   4. name in {insert_chunks,propose_patches,insert_material_scaffold,insert_geometry_scaffold}  -> "<applied>/<total> applied"
			//!   4b. name == "remove_chunks"                -> "<removed>/<total> removed" (all-or-nothing: `applied` is a BOOL here, counts ride in removed/total)
			//!   4c. name == "replace_geometry_scaffold"   -> "`<target>` -> <geometryKind> (old geometry removed|kept)" (R2: ONE atomic mutation, so an N/M count would misreport it as a best-effort batch)
			//!   4d. name == "collapse_to_instances"      -> "<n> copies -> `<source>` + instancing[ (<u>x<v> grid)]", or "refused: <=80 chars of message" (88 step 2: a pre-commit refusal carries an EMPTY status, so it cannot reach rule 2)
			//!   4e. name == "vary_material"              -> "`<material>` <slot(s)> -> `<painter>` (varying)", or "refused: <=80 chars of message" (88 S5: same empty-status-on-refusal shape as 4d)
			//!   4f. name == "revert_to_revision"         -> "rev <requested> restored as rev <new> (was rev <previous>)", or "refused: <=80 chars of message" (doc 90 R2: same empty-status-on-refusal shape as 4d, and refusing is the COMMON outcome -- every "that is the current head" / "that one has aged out" answer arrives this way)
			//!   4g. name == "fix_blend_scale"            -> "<n> joint(s) clamped[ -- <k> more: call again]", or "refused: <=80 chars of message" (cat plan item 1: same empty-status-on-refusal shape as 4d, and "nothing to fix" is a common, honest outcome)
			//!   4h. name == "add_wear"                  -> "`<material>` <colorSlot>[+<roughSlots>] -> wear fields", or "refused: <=80 chars of message" (GEOMETRY_SHADING_SIGNALS sec 11: same empty-status-on-refusal shape as 4d)
			//!   4i. name == "add_wetness"                -> "`<material>` <reflectanceSlot>[+<scatteringSlots>] -> wetness fields", or "refused: <=80 chars of message" (WETNESS_COAT_DESIGN sec 6/13: same empty-status-on-refusal shape as 4h)
			//!   4j. name == "make_fabric"                -> "`<material>` -> `<fabricMaterial>` (<preset>), minted <kind> `<name>` | substrate reused", or "refused: <=80 chars of message" (CLOTH_FABRIC_DESIGN 9.7: same empty-status-on-refusal shape as 4i)
			//!   4k. name == "add_fuzz"                   -> "`<material>` -> <n> fuzz object(s), first `<fuzzObject>` (<strandCount> strands)", or "refused: <=80 chars of message" (CLOTH_FABRIC_DESIGN Phase 3: same empty-status-on-refusal shape as 4j)
			//!   5. name in {insert_chunk,propose_patch,remove_chunk}
			//!      AND result.applied == true               -> "applied: <kind> `<name>`" (propose_patch has no kind/name echo -> "applied")
			//!   6. name == "render"                         -> "<w>x<h>, luma <2dp>" (+ " [<renderMode>]" when renderMode isn't "" or "beauty")
			//!                                                  (+ "; <part> vs sketch: iou <2dp>" on a G3b target comparison,
			//!                                                   + "; imagined-scene target shown|held" on an Arc-77 scene-target render -- Phase 2b: no score, the composite IS the comparison)
			//!   7. name in {read_image,read_viewport}       -> "image <w>x<h>" when width/height are present, else "ok"
			//!   7b. name == "file_build_plan"                -> "<n> element(s): <element>=<construction>[+<construction>], ... (<p> piece(s), <k> sketch(es))" (G2; sketches G3a; elements/pieces S1; multi-method C4)
			//!   7c. name == "imagine_scene"                 -> "scene imagined (image received) <w>x<h>[, replaced previous]"
			//!   7c2. name == "set_render_anchor"           -> "anchor pinned at rev <n>[ (was rev <m>)]" | "no anchor: <msg>" (doc 90 R1)
			//!   7d. name == "finish_element"                -> "finished <element> (<n> chunks, <k>/<m> pieces named) -> <next>|compose" (S1)
			//!       name == "reopen_element"                -> "reopened <element> (from <phase>)" (S1)
			//!                                                  | "no image generation on this provider" | "not imagined: <msg>" (Arc 77 Phase 2)
			//!   8. name == "validate" AND result.diagnostics is an array
			//!                                               -> "clean" | "<n> warning(s)" | "<n> error(s): <firstCode>",
			//!                                                  each with " (candidate)" appended when validated == "text".
			//!                                                  "clean" means zero error AND zero warning entries --
			//!                                                  Info-severity entries (creative-richness P2.b's
			//!                                                  DESIGN_SCALAR_PIPE_UNUSED / DESIGN_NO_ADVANCED_GEOMETRY
			//!                                                  advisories) count toward NEITHER bucket, so a scene
			//!                                                  carrying only advisories still reads "clean" here --
			//!                                                  same convention AgentEvalRunner.cpp's
			//!                                                  CheckDiagnosticsKind uses for expect:"clean".
			//!   9. anything else                            -> "ok"
			//! A line that does not parse as a JSON object returns "?".
			std::string ToolOutcomeLine( const ChatToolCall& call, const std::string& rawJsonRpcResponseLine )
			{
				JsonValue env;
				std::string perr;
				if( !JsonParse( rawJsonRpcResponseLine, env, perr ) || !env.isObject() ) return "?";

				// 1. JSON-RPC error envelope (the dispatcher's -32602/-32001/...
				// shape, or the loop's own synthesized "not executed" envelope).
				if( const JsonValue* err = env.find( "error" ) ) {
					if( err->isObject() ) {
						return "error: " + TruncateForOutcome( err->get( "message" ).asString(), 80 );
					}
				}

				const JsonValue& result = env.get( "result" );
				const std::string status = result.get( "status" ).asString();

				// 2. Rejected: prefer the first structured issue (matches
				// insert_chunk/insert_chunks/propose_patch/remove_chunk's
				// shared {param,value,reason,suggestions} `issues` shape --
				// see AgentRpc.cpp's IssuesJson); fall back to the free-text
				// `message` when no issues were attached.
				if( status == "rejected" ) {
					const JsonValue& issues = result.get( "issues" );
					if( issues.isArray() && issues.size() > 0 ) {
						const JsonValue& first = issues.at( 0 );
						const std::string reason = first.get( "reason" ).asString();
						if( !reason.empty() ) {
							return "rejected: " + reason + " `" + first.get( "param" ).asString() + "`";
						}
					}
					return "rejected: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
				}

				// 3. Conflict: a stale baseHeadVersion precondition -- the
				// SAME fixed string regardless of verb (insert_chunk/
				// insert_chunks/propose_patch/remove_chunk all gate this way).
				if( status == "conflict" ) return "conflict (stale base)";

				// 4. The BATCH verbs: the batch summary (result.applied is a
				// COUNT here, not a bool -- distinct from insert_chunk's /
				// propose_patch's per-call boolean of the same name; see
				// AgentRpc.cpp).  Both batch verbs return the IDENTICAL
				// {applied,total,results} envelope, so they share this rule --
				// without it propose_patches would fall through to the generic
				// "ok" of rule 9 and report the SAME string whether 17/17 or
				// 0/17 elements applied, which is precisely the outcome a
				// best-effort batch verb most needs to surface.
				if( call.name == "insert_chunks" || call.name == "propose_patches" ||
				    // Arc-75 S2.1: insert_material_scaffold returns the
				    // EXACT same {applied,total,results} batch envelope
				    // (it submits through InsertChunks) -- same rule.
				    call.name == "insert_material_scaffold" ||
				    // Arc-75 S3b: insert_geometry_scaffold is the geometry
				    // sibling, SAME {applied,total,results} batch envelope.
				    call.name == "insert_geometry_scaffold" ) {
					const long long applied = static_cast<long long>( result.get( "applied" ).asNumber() );
					const long long total   = static_cast<long long>( result.get( "total" ).asNumber() );
					// 2026-10-16 (batch review round 5): a "diagnosed" element LANDED (it is in the document,
					// applied=false only because the shared re-derive's diagnostics are attributed to it), so it
					// counts toward what the batch changed -- reported distinctly, never as "not applied".
					long long diagnosed = 0;
					const JsonValue& items = result.get( "results" );
					if( items.isArray() )
						for( std::size_t k = 0; k < items.size(); ++k )
							if( !items.at( k ).get( "applied" ).asBool() && items.at( k ).get( "status" ).asString() == "diagnosed" )
								++diagnosed;
					if( diagnosed > 0 )
						return std::to_string( applied + diagnosed ) + "/" + std::to_string( total ) + " landed (" +
						       std::to_string( diagnosed ) + " diagnosed)";
					return std::to_string( applied ) + "/" + std::to_string( total ) + " applied";
				}

				// 4c. R2 (2026-08-10) replace_geometry_scaffold: it carries the SAME
				// {applied,total,results} FIELDS, but the call is ONE atomic mutation --
				// "3/3 applied" would misreport a composite as a best-effort batch, and
				// it is not the fact the user needs anyway.  Report what actually
				// happened to the scene: which object got which new form, and whether
				// the old geometry chunk went with it.
				if( call.name == "replace_geometry_scaffold" ) {
					const std::string tgt  = result.get( "target" ).asString();
					const std::string gkind = result.get( "geometry" ).get( "kind" ).asString();
					const bool removed = result.get( "previousGeometry" ).get( "removed" ).asBool();
					std::string s = tgt.empty() ? std::string( "geometry replaced" )
					                            : ( "`" + tgt + "` -> " + ( gkind.empty() ? std::string( "new geometry" ) : gkind ) );
					s += removed ? " (old geometry removed)" : " (old geometry kept)";
					return s;
				}

				// 4b-2. 88 step 2 (2026-08-19) collapse_to_instances: also ONE atomic
				// mutation, and also not a count -- report the fact the user needs,
				// which is how many hand-authored copies stopped being chunks and
				// what replaced them.  A REFUSAL left through rule 2 above, so
				// reaching here means the collapse landed.
				if( call.name == "collapse_to_instances" ) {
					// A PRE-COMMIT refusal carries ok=false and an EMPTY `status`, so it
					// slips past rule 2's status=="rejected" test -- and it is the most
					// common non-success outcome this verb has, since refusing is how it
					// keeps its no-op contract.  Reported here, with the reason, rather
					// than falling through to a count of zero that reads like a success.
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					const long long collapsed = static_cast<long long>( result.get( "collapsed" ).asNumber() );
					const std::string src = result.get( "source" ).asString();
					std::string s = std::to_string( collapsed ) + " copies -> `" +
						( src.empty() ? std::string( "source" ) : src ) + "` + instancing";
					const long long cv = static_cast<long long>( result.get( "countV" ).asNumber() );
					const long long cu = static_cast<long long>( result.get( "countU" ).asNumber() );
					if( cv >= 2 ) s += " (" + std::to_string( cu ) + "x" + std::to_string( cv ) + " grid)";
					return s;
				}

				// 4b-3b. GEOMETRY_SHADING_SIGNALS sec 11 (2026-08-30) add_wear: ONE
				// atomic mutation, and not a count -- report which material now wears
				// and which slots it repointed.  Same empty-status-on-refusal shape as
				// vary_material below, so a refusal ("nothing qualifies", "already
				// worn", "planar-only geometry") is reported HERE with its reason
				// rather than reading like a success.
				if( call.name == "add_wear" ) {
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					std::string slots = result.get( "colorSlot" ).asString();
					const JsonValue& rough = result.get( "roughSlots" );
					if( rough.isArray() ) {
						for( std::size_t i = 0; i < rough.size(); ++i ) {
							if( !slots.empty() ) slots += "+";
							slots += rough.at( i ).asString();
						}
					}
					return "`" + result.get( "material" ).asString() + "` " + slots + " -> wear fields";
				}

				// WETNESS_COAT_DESIGN sec 6/13 (2026-08-31) add_wetness: ONE
				// atomic mutation, and not a count -- report which material is
				// now wet and which slots it repointed.  Same empty-status-on-
				// refusal shape as add_wear above, so a refusal ("nothing
				// qualifies", "already wet", "collides with add_wear") is
				// reported HERE with its reason rather than reading like a
				// success.
				if( call.name == "add_wetness" ) {
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					std::string slots = result.get( "reflectanceSlot" ).asString();
					const JsonValue& scat = result.get( "scatteringSlots" );
					if( scat.isArray() ) {
						for( std::size_t i = 0; i < scat.size(); ++i ) {
							if( !slots.empty() ) slots += "+";
							slots += scat.at( i ).asString();
						}
					}
					return "`" + result.get( "material" ).asString() + "` " + slots + " -> wetness fields";
				}

				// CLOTH_FABRIC_DESIGN 9.7 (2026-09-02) make_fabric: ONE atomic
				// mutation, and not a count -- report which material is now
				// cloth, which preset it took, and WHETHER A SUBSTRATE WAS
				// MINTED, because that is the one fact about this verb an
				// author cannot infer from the call.  Same empty-status-on-
				// refusal shape as add_wetness above, so a refusal ("nothing
				// qualifies", "already a fabric_material", "planar-only
				// geometry", "collides with add_wetness") is reported HERE
				// with its reason rather than reading like a success.
				if( call.name == "make_fabric" ) {
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					const std::string minted = result.get( "mintedSubstrate" ).asString();
					return "`" + result.get( "material" ).asString() + "` -> `" +
					       result.get( "fabricMaterial" ).asString() + "` (" +
					       result.get( "fabricPreset" ).asString() + ")" +
					       ( minted.empty()
					         ? std::string( ", substrate reused" )
					         : ( ", minted " + result.get( "mintedSubstrateKind" ).asString() +
					             " `" + minted + "`" ) );
				}

				// CLOTH_FABRIC_DESIGN Phase 3 (2026-09-03) add_fuzz: ONE
				// atomic ADD (never an edit), and not a count -- report
				// which material grew fuzz, how many objects got a triad,
				// and the FIRST triad's strand count, because that is the
				// one fact an author needs to sanity-check the density.
				// Same empty-status-on-refusal shape as make_fabric above.
				if( call.name == "add_fuzz" ) {
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					const long long minted = static_cast<long long>( result.get( "mintedObjectCount" ).asNumber() );
					const long long strands = static_cast<long long>( result.get( "strandCount" ).asNumber() );
					return "`" + result.get( "material" ).asString() + "` -> " + std::to_string( minted ) +
					       " fuzz object" + ( minted == 1 ? std::string() : std::string( "s" ) ) +
					       ", first `" + result.get( "fuzzObject" ).asString() + "` (" +
					       std::to_string( strands ) + " strands)";
				}

			// 4b-3. 88 S5 (2026-08-20) vary_material: ONE atomic mutation, and
				// not a count -- report which material stopped being flat and what
				// it is now bound to.  Same empty-status-on-refusal shape as
				// collapse_to_instances above, so the refusal is reported HERE with
				// its reason rather than falling through to a zero count that reads
				// like a success.
				if( call.name == "vary_material" ) {
					// Materials-realism item 2: the `all:true` batch form
					// returns a DIFFERENT shape (no top-level "applied" bool,
					// no "material"/"painter" -- `perMaterial` is the tell)
					// -- summarize the COUNTS rather than trying to read this
					// call's single-material fields off a response that
					// never carried them.
					const JsonValue& perMaterial = result.get( "perMaterial" );
					if( perMaterial.isArray() ) {
						// Review-round P2-2: a STRUCTURAL batch refusal (no
						// retained document, zero qualifying materials) now
						// sets status="rejected"/"conflict" (see
						// AgentVaryMaterialBatchResult::status's own doc),
						// which rules 2/3 above already intercept before this
						// branch runs -- but this is the belt: any refusal
						// that somehow reaches here (perMaterial empty, ok
						// false) still surfaces `message` instead of the
						// content-free "0 applied, 0 refused" that used to
						// hide it.
						if( perMaterial.size() == 0 && !result.get( "ok" ).asBool() ) {
							return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
						}
						const long long applied   = static_cast<long long>( result.get( "applied" ).asNumber() );
						const long long refused   = static_cast<long long>( result.get( "refused" ).asNumber() );
						const long long remaining = static_cast<long long>( result.get( "remaining" ).asNumber() );
						std::string s = std::to_string( applied ) + " applied, " + std::to_string( refused ) + " refused";
						if( remaining > 0 ) s += " (" + std::to_string( remaining ) + " more flagged -- call again)";
						return s;
					}
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					std::string slots;
					const JsonValue& arr = result.get( "slots" );
					if( arr.isArray() ) {
						for( std::size_t i = 0; i < arr.size(); ++i ) {
							if( !slots.empty() ) slots += "/";
							slots += arr.at( i ).asString();
						}
					}
					if( slots.empty() ) slots = "roughness";
					return "`" + result.get( "material" ).asString() + "` " + slots + " -> `" +
						result.get( "painter" ).asString() + "` (varying)";
				}

				// 4b-4. Doc 90 R2 (2026-08-23) revert_to_revision: ONE atomic
				// mutation whose whole meaning is WHICH revisions were involved --
				// the one restored, the new head it landed as, and the one left
				// behind (which is what a revert-of-the-revert would name).  Same
				// empty-status-on-refusal shape as 4b-2, and here the refusals are
				// the COMMON case, not the exception: "that is already the current
				// head" and "that revision has aged out" both arrive this way, and
				// a model reading its own transcript needs to see which.
				if( call.name == "revert_to_revision" ) {
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					const long long want = static_cast<long long>( result.get( "requestedRevision" ).asNumber() );
					const long long prev = static_cast<long long>( result.get( "previousRevision" ).asNumber() );
					const JsonValue& hv  = result.get( "headVersion" );
					const long long now  = hv.isObject()
						? static_cast<long long>( hv.get( "revision" ).asNumber() ) : 0;
					return "rev " + std::to_string( want ) + " restored as rev " + std::to_string( now ) +
						" (was rev " + std::to_string( prev ) + ")";
				}

				// 4b-5. Cat plan item 1 (2026-08-25) fix_blend_scale: ONE atomic
				// mutation whose meaning is HOW MANY offending smin joints were
				// clamped, not a name/count of chunks -- report the joint count
				// and, when the batch cap left work behind, that too.  Same
				// empty-status-on-refusal shape as vary_material above; "nothing
				// to fix" (offendersFound == 0) is a common, honest refusal here,
				// not the exception.
				if( call.name == "fix_blend_scale" ) {
					if( !result.get( "applied" ).asBool() ) {
						return "refused: " + TruncateForOutcome( result.get( "message" ).asString(), 80 );
					}
					const long long fixed     = static_cast<long long>( result.get( "fixed" ).asNumber() );
					const long long remaining = static_cast<long long>( result.get( "remaining" ).asNumber() );
					std::string s = std::to_string( fixed ) + " joint" + ( fixed == 1 ? "" : "s" ) + " clamped";
					if( remaining > 0 ) s += " (" + std::to_string( remaining ) + " more -- call again)";
					return s;
				}

				// 4b. R1a (2026-08-09) remove_chunks: an ALL-OR-NOTHING batch, so
				// its `applied` is a BOOL (not a count like rule 4's verbs) and the
				// counts ride in `removed`/`total`.  A refusal already left through
				// rule 2 above, so reaching here means every target went.
				if( call.name == "remove_chunks" ) {
					const long long removed = static_cast<long long>( result.get( "removed" ).asNumber() );
					const long long total   = static_cast<long long>( result.get( "total" ).asNumber() );
					return std::to_string( removed ) + "/" + std::to_string( total ) + " removed";
				}

				// 5. A single-chunk mutation that applied cleanly.
				// propose_patch's result carries no name/kind echo (only
				// insert_chunk/remove_chunk do, via ChunkResultJson) -- so it
				// gets the bare "applied" the design brief calls for.
				if( ( call.name == "insert_chunk" || call.name == "propose_patch" ||
				      call.name == "remove_chunk" ) && result.get( "applied" ).asBool() ) {
					if( call.name == "propose_patch" ) return "applied";
					return "applied: " + result.get( "kind" ).asString() +
					       " `" + result.get( "name" ).asString() + "`";
				}

				// 6. render: dimensions + mean luma (unweighted RGB mean, 2dp),
				// with the render mode annotated when it is anything other
				// than the default "beauty" (an empty renderMode -- e.g. a
				// hand-built envelope in a test -- is treated the same as
				// "beauty": no annotation).
				if( call.name == "render" ) {
					const long long w = static_cast<long long>( result.get( "width" ).asNumber() );
					const long long h = static_cast<long long>( result.get( "height" ).asNumber() );
					const double luma = ( result.get( "meanR" ).asNumber() +
					                      result.get( "meanG" ).asNumber() +
					                      result.get( "meanB" ).asNumber() ) / 3.0;
					char lumaBuf[32];
					std::snprintf( lumaBuf, sizeof( lumaBuf ), "%.2f", luma );
					std::string line = std::to_string( w ) + "x" + std::to_string( h ) + ", luma " + lumaBuf;
					const std::string mode = result.get( "renderMode" ).asString();
					if( !mode.empty() && mode != "beauty" ) line += " [" + mode + "]";
					// G3b (2026-08-10): a `target` comparison is the one thing
					// about a render a human watching the transcript cannot
					// reconstruct from dims and luma, so the line reports it --
					// the part and the measured IoU, nothing else.  A NUMBER,
					// never a judgement: no "close", no "poor", no arrow, no
					// comparison against any threshold, matching the payload's
					// own no-characterization rule.  Absent for every render
					// that did not carry one, so the existing line shape is
					// unchanged.
					if( result.has( "target" ) ) {
						const JsonValue& tgt = result.get( "target" );
						if( tgt.isObject() && tgt.has( "iou" ) ) {
							char iouBuf[32];
							std::snprintf( iouBuf, sizeof( iouBuf ), "%.2f", tgt.get( "iou" ).asNumber() );
							line += "; " + tgt.get( "element" ).asString() + " vs sketch: iou " + iouBuf;
						}
					}
					// Arc 77 Phase 2 (2026-08-11), reshaped by Phase 2b: the
					// whole-scene target.  Phase 2 printed its RMSE here; that
					// number is GONE from the payload (it was a tone metric
					// that drove exposure cranking -- see
					// AgentRenderResult::sceneTargetApplied), so the line now
					// records only WHETHER this render was shown against the
					// imagined scene, which is the census fingerprint a human
					// reading the transcript cannot otherwise reconstruct.
					// Absent on every render that carried no target, so the
					// existing line shape is unchanged for any session that
					// never imagined a scene.
					if( result.has( "sceneTarget" ) ) {
						const JsonValue& st = result.get( "sceneTarget" );
						if( st.isObject() && st.has( "imagined" ) ) {
							line += st.get( "composite" ).asBool( false )
								? "; imagined-scene target shown"
								: "; imagined-scene target held";
						}
					}
					return TruncateForOutcome( line, 140 );
				}

				// 7. read_image / read_viewport: both always carry
				// width/height (0 when read_viewport has no live frame) --
				// the "if present" guard is for a hostile/hand-built
				// envelope (a test fixture, a misbehaving dispatcher) that
				// omits them entirely rather than the documented RPC shape.
				if( call.name == "read_image" || call.name == "read_viewport" ) {
					if( result.has( "width" ) && result.has( "height" ) ) {
						const long long w = static_cast<long long>( result.get( "width" ).asNumber() );
						const long long h = static_cast<long long>( result.get( "height" ).asNumber() );
						return "image " + std::to_string( w ) + "x" + std::to_string( h );
					}
					return "ok";
				}

				// 7b. G2 (2026-08-10) file_build_plan: "ok" would throw away the
				// one fact the human watching the transcript wants -- WHAT the
				// model declared.  The whole point of the gate is the
				// representation choice, so the choice is what the line
				// reports.  Factual echo only, no verdict on the plan.
				// G3a (2026-08-10): the filing now also produces N sketches,
				// so the line says how many -- a filing that produced fewer
				// sketches than parts (or none) is a visible discrepancy
				// rather than a silent one.  Counted from the ECHOED parts,
				// which carry `pointCount` iff a sketch was rasterized for
				// them, so the count cannot claim a sketch that does not
				// exist.
				// 7c. Arc 77 Phase 2 (2026-08-11) imagine_scene: "ok" would
				// throw away the one fact a human watching the transcript
				// wants -- whether the model's imagination actually became a
				// picture, or whether the provider could not supply one.
				// Three distinguishable outcomes, no verdict on any of them.
				if( call.name == "imagine_scene" ) {
					if( result.get( "ok" ).asBool() ) {
						std::string line = "scene imagined (image received)";
						const long long w = static_cast<long long>( result.get( "width" ).asNumber() );
						const long long h = static_cast<long long>( result.get( "height" ).asNumber() );
						if( w > 0 && h > 0 )
							line += " " + std::to_string( w ) + "x" + std::to_string( h );
						if( result.get( "replacedPreviousTarget" ).asBool() ) line += ", replaced previous";
						return TruncateForOutcome( line, 140 );
					}
					// The capability refusal gets its OWN line rather than the
					// generic one: "this provider cannot do it" and "the
					// attempt failed" are different events for anyone reading
					// the transcript, and only the second is worth retrying.
					if( result.has( "capabilityAvailable" ) ) return "no image generation on this provider";
					return TruncateForOutcome( "not imagined: " + result.get( "message" ).asString(), 140 );
				}

				// 7c2. Doc 90 slice R1 (2026-08-22) set_render_anchor: "ok"
				// would throw away the one fact a human reading the transcript
				// wants -- WHICH render the model chose to keep, and whether
				// it displaced an earlier choice.  That is the ratchet's whole
				// census fingerprint: a session that never re-pinned and a
				// session that re-pinned five times are different runs, and no
				// other line records the difference.  Factual echo only, no
				// verdict on the choice.
				if( call.name == "set_render_anchor" ) {
					if( result.get( "ok" ).asBool() ) {
						std::string line = "anchor pinned at rev " + std::to_string(
							static_cast<long long>( result.get( "anchorRevision" ).asNumber() ) );
						if( result.has( "previousAnchorRevision" ) ) {
							line += " (was rev " + std::to_string( static_cast<long long>(
								result.get( "previousAnchorRevision" ).asNumber() ) ) + ")";
						}
						return TruncateForOutcome( line, 140 );
					}
					return TruncateForOutcome( "no anchor: " + result.get( "message" ).asString(), 140 );
				}

				if( call.name == "file_build_plan" ) {
					const JsonValue& elements = result.get( "elements" );
					if( !elements.isArray() || elements.size() == 0 ) return "ok";
					std::size_t sketched = 0;
					std::size_t pieces = 0;
					std::string line = std::to_string( elements.size() ) +
						( elements.size() == 1 ? " element: " : " elements: " );
					for( std::size_t i = 0; i < elements.size(); ++i ) {
						if( i ) line += ", ";
						// C4 (2026-08-19): `construction` is an ARRAY on the
						// wire now (an element may declare up to
						// kBuildPlanMaxConstructionMethods methods, e.g. a
						// turned vessel with a coiled pipe).  Read
						// array-OR-string, both because a trajectory recorded
						// before C4 replays through this same function and
						// because a bare string is still an accepted INBOUND
						// form -- rendering "wing=" for either would silently
						// drop the one fact this line exists to show.
						line += elements.at( i ).get( "element" ).asString() + "=";
						const JsonValue& cons = elements.at( i ).get( "construction" );
						if( cons.isArray() ) {
							for( std::size_t c = 0; c < cons.size(); ++c ) {
								if( c ) line += "+";
								line += cons.at( c ).asString();
							}
						}
						else {
							line += cons.asString();
						}
						const JsonValue& pv = elements.at( i ).get( "pieces" );
						if( pv.isArray() ) pieces += pv.size();
						if( elements.at( i ).has( "pointCount" ) ) ++sketched;
					}
					// S1: the PIECE count joins the line -- the decomposition
					// depth is the first thing this arc measures, so a human
					// watching the transcript should see it without opening the
					// raw payload.
					line += " (" + std::to_string( pieces ) +
						( pieces == 1 ? " piece, " : " pieces, " ) + std::to_string( sketched ) +
						( sketched == 1 ? " sketch)" : " sketches)" );
					return TruncateForOutcome( line, 140 );
				}

				// 7d. S1 (2026-08-11) finish_element / reopen_element: "ok"
				// would hide the two facts a human watching the transcript
				// needs -- WHICH element the session just left or re-entered,
				// and where the protocol now is.  A did-nothing call (ok:false)
				// says so rather than reading as a successful advance.
				if( call.name == "finish_element" ) {
					if( !result.get( "ok" ).asBool() )
						return TruncateForOutcome( "no element closed: " +
							result.get( "message" ).asString(), 140 );
					std::string line = "finished " + result.get( "element" ).asString();
					const JsonValue& chunks = result.get( "chunks" );
					if( chunks.isArray() )
						line += " (" + std::to_string( chunks.size() ) +
							( chunks.size() == 1 ? " chunk" : " chunks" );
					// S1 fix-round (2026-08-11, P3): the "N/M pieces named"
					// fraction below is DISPLAY-ONLY.  This function builds the
					// human-readable transcript one-liner, which is never
					// serialized into a provider payload, so the ratio cannot
					// steer the model.  It is nonetheless the one score-SHAPED
					// string this arc writes down: it must never be moved,
					// copied or echoed into anything a provider sees (77 sec 15
					// -- an attached number selects the axis the model moves).
					const JsonValue& named = result.get( "piecesNamed" );
					const JsonValue& notNamed = result.get( "piecesNotNamed" );
					if( chunks.isArray() && named.isArray() && notNamed.isArray() )
						line += ", " + std::to_string( named.size() ) + "/" +
							std::to_string( named.size() + notNamed.size() ) + " pieces named)";
					else if( chunks.isArray() )
						line += ")";
					const std::string next = result.get( "nextElement" ).asString();
					line += next.empty() ? " -> compose" : ( " -> " + next );
					return TruncateForOutcome( line, 140 );
				}
				if( call.name == "reopen_element" ) {
					if( !result.get( "ok" ).asBool() )
						return TruncateForOutcome( "not reopened: " +
							result.get( "message" ).asString(), 140 );
					return TruncateForOutcome( "reopened " + result.get( "element" ).asString() +
						" (from " + result.get( "previousPhase" ).asString() + ")", 140 );
				}

				// 8. validate: the one-liner must say whether the scene is
				// CLEAN, for the same reason rule 4 summarises a batch as
				// "3/4 applied" rather than "ok" -- reporting the identical
				// string for a clean head and for one carrying errors is
				// exactly the display defect that rule exists to avoid.  The
				// exposure grew when the no-argument form made validate THE
				// routine post-edit check (see the system prompt and both tool
				// descriptions); the model always saw the diagnostics (they
				// ride the raw JSON-RPC line), but the human watching the
				// transcript saw "validate -> ok" over a diagnosed document.
				if( call.name == "validate" && result.get( "diagnostics" ).isArray() ) {
					const JsonValue& diags = result.get( "diagnostics" );
					std::size_t errors = 0, warnings = 0;
					std::string firstCode;
					// Creative-richness P2.b: Info-severity entries (the
					// DESIGN_* advisories) count toward NEITHER bucket -- an
					// advisory is not a warning, and folding it into the
					// warning count here would be exactly the mislabeling sec 9
					// warns against (an Info entry described as a problem).
					for( std::size_t i = 0; i < diags.size(); ++i ) {
						const std::string sev = diags.at( i ).get( "severity" ).asString();
						if( sev == "error" ) {
							++errors;
							if( firstCode.empty() ) firstCode = diags.at( i ).get( "code" ).asString();
						} else if( sev == "warning" ) {
							++warnings;
						}
					}
					const std::string scope =
						result.get( "validated" ).asString() == "text" ? " (candidate)" : "";
					if( errors == 0 && warnings == 0 ) return "clean" + scope;
					if( errors == 0 )
						return std::to_string( warnings ) + " warning(s)" + scope;
					return std::to_string( errors ) + " error(s)" +
					       ( firstCode.empty() ? std::string() : ": " + firstCode ) + scope;
				}

				// 9. Every other verb (read_document, read_schema, read_skill,
				// query_object_at, list_proposals, ...): a plain success with
				// nothing terser to say than "ok".
				return "ok";
			}

			//! The text that replaces an elided (superseded) summary result --
			//! DELIBERATELY the same wording AgentChatCodecs.cpp's
			//! kImageElidedNote uses for the owning entry's rawJson rewrite
			//! (that constant is file-local to AgentChatCodecs.cpp, so this
			//! is a separate literal, not a shared symbol -- keep the two in
			//! sync by hand if the wording ever changes).
			const char* const kSummaryImageElidedNote =
				"[image elided -- superseded by a newer image]";

			//! ELISION CONSISTENCY (see ChatToolDisplaySummary::carriesImage's
			//! doc): rewrite every image-bearing summary in `summaries` to
			//! the elided placeholder and clear its flag -- the
			//! toolSummaries sibling of RewriteElidedImages' rawJson
			//! rewrite.  Shared by BOTH elision call sites (the
			//! FlushPendingToolResults older-entry retention pass and
			//! ElideAllLiveImages) so a summary can never keep serving a
			//! STALE base64 blob after its owning entry's rawJson has
			//! already been elided.  A no-op (no-cost early return for the
			//! common case) when nothing in `summaries` carries an image.
			void ElideSummaryImages( std::vector<ChatToolDisplaySummary>& summaries )
			{
				for( std::size_t i = 0; i < summaries.size(); ++i ) {
					if( !summaries[i].carriesImage ) continue;
					summaries[i].resultJson = kSummaryImageElidedNote;
					summaries[i].carriesImage = false;
				}
			}

			//! CONTEXT LIFETIMES (doc 91): the `result` object of a parseable
			//! JSON-RPC SUCCESS envelope, or nullptr (error envelope, the
			//! loop's synthesized "not executed" envelope, unparseable line).
			//! `env` owns the storage.
			const JsonValue* LifetimeSuccessResult( const std::string& raw, JsonValue& env )
			{
				std::string perr;
				if( !JsonParse( raw, env, perr ) || !env.isObject() ) return nullptr;
				if( env.find( "error" ) ) return nullptr;
				const JsonValue* result = env.find( "result" );
				return ( result && result->isObject() ) ? result : nullptr;
			}

			//! The call's string argument `key`, or "".
			std::string LifetimeArgString( const ChatToolCall& call, const char* key )
			{
				JsonValue args;
				std::string perr;
				if( !JsonParse( call.argsJson, args, perr ) || !args.isObject() ) return std::string();
				return args.get( key ).asString();
			}

			//! Doc 91 slice L2: the element a build_element / insert_chunks
			//! result describes, or "".  build_element: the result's
			//! `element` (the session's own spelling), else the call's
			//! `element` argument -- so an error envelope or an ok:false
			//! refusal for E is retired with E too.  insert_chunks: the
			//! per-chunk `element` attribution (AgentRpc.cpp's
			//! ChunkResultJson), taken only when every attributed chunk names
			//! the SAME element -- an unattributed batch (no element window)
			//! or a mixed one is never retired.
			std::string LifetimeElementOf( const ChatToolCall& call, const std::string& raw )
			{
				if( call.name == "build_element" ) {
					JsonValue env;
					if( const JsonValue* r = LifetimeSuccessResult( raw, env ) ) {
						const std::string e = r->get( "element" ).asString();
						if( !e.empty() ) return e;
					}
					return LifetimeArgString( call, "element" );
				}
				if( call.name == "insert_chunks" ) {
					JsonValue env;
					const JsonValue* r = LifetimeSuccessResult( raw, env );
					if( !r ) return std::string();
					const JsonValue& items = r->get( "results" );
					if( !items.isArray() ) return std::string();
					std::string element;
					for( std::size_t i = 0; i < items.size(); ++i ) {
						// Review round 1 P3: attribute ONLY from chunks that are
						// in the document (applied, or diagnosed -- landed with
						// diagnostics).  A REJECTED chunk's `element` is looked
						// up by its name, which may be ANOTHER element's chunk
						// (a refused duplicate), so it says nothing about this
						// batch.
						const JsonValue& it = items.at( i );
						if( !it.get( "applied" ).asBool( false ) &&
						    it.get( "status" ).asString() != "diagnosed" ) continue;
						const std::string e = it.get( "element" ).asString();
						if( e.empty() ) continue;
						if( element.empty() ) element = e;
						else if( element != e ) return std::string();
					}
					return element;
				}
				return std::string();
			}

			//! Doc 91 L2 (review rounds 2-4): the compact record of the
			//! PER-CHUNK outcomes a build_element / insert_chunks result
			//! reports that the document does not record, so the
			//! element-finished stub can carry them.  Each item names the
			//! chunk ("<name> (<kind>)") and states only what the result
			//! RECORDS -- never an order inferred from names:
			//!   "refused: <text>"  -- this insert did not land (for a refused
			//!                         duplicate the NAME may still exist:
			//!                         another chunk owns it)
			//!   "rejected on attempt A (as K), landed on attempt B[ as K2]"
			//!                      -- ONLY when build_element's report says so:
			//!                         `rejected[i].attempt` A and a `landed`
			//!                         entry of the same name whose
			//!                         `landedAttempts` B is later than A (the
			//!                         kind-changed re-land disclosure when
			//!                         K != K2).  One answer that lands X and
			//!                         has a second X refused is two facts,
			//!                         reported as a refusal.
			//!   "landed with a notice: <text>" / "landed, diagnosed: <text>"
			//!                      -- the notice with the canonical insert
			//!                         prefix stripped, plus any `issues`
			//!   "staged as a proposal: <text>" -- External authority
			//! Each text is capped at 160 bytes (UTF-8-safe); items are keyed by
			//! (name, kind, text) -- N distinct refusals stay N items, and the
			//! SAME refusal recorded n > 1 times (one answer naming X four
			//! times: one lands, three are refused as duplicates) reads
			//! "refused (x3): ..." -- at most kMaxItems, then "and N more".
			//! For build_element the `rejected` list is the count of record:
			//! its chunkResults repeat insertion-time refusals and never add
			//! to a count.  NOT carried:
			//! build_element's top-level message prose (the give-up fold, the
			//! unquoted-name disclosure, the total-rejection excerpt).
			std::string LifetimeCarryOf( const ChatToolCall& call, const std::string& raw )
			{
				if( call.name != "build_element" && call.name != "insert_chunks" ) return std::string();
				JsonValue env;
				const JsonValue* r = LifetimeSuccessResult( raw, env );
				if( !r ) return std::string();
				static const std::size_t kMaxItems = 12;
				struct Item { std::string key, head, verdict, text; std::size_t count; };
				std::vector<Item> all;   // keyed by name \x1f kind \x1f text
				auto label = []( const std::string& name, const std::string& kind ) {
					if( name.empty() ) return kind.empty() ? std::string( "a chunk" ) : ( "an unnamed " + kind );
					return kind.empty() ? name : ( name + " (" + kind + ")" );
				};
				// `head` names the chunk, `verdict` is the outcome phrase, `text`
				// the (already capped) reason/notice, "" when the item has none.
				// A repeat of a key bumps its count only when `counts`.
				auto add = [&]( const std::string& name, const std::string& kind, const std::string& keyText,
				                const std::string& head, const std::string& verdict, const std::string& text,
				                bool counts ) {
					const std::string k = name + "\x1f" + kind + "\x1f" + keyText;
					for( std::size_t i = 0; i < all.size(); ++i ) {
						if( all[i].key != k ) continue;
						if( counts ) ++all[i].count;
						return;
					}
					all.push_back( Item{ k, head, verdict, text, 1 } );
				};
				// One per-chunk entry that carries a message (L1: a clean insert carries none).
				// Review round 5: a landed chunk's message OPENS with the
				// canonical insert text when a notice was appended to it -- strip
				// that (and the separating whitespace) so the 160-byte budget goes
				// to the notice; a landed chunk whose only extra is `issues`
				// (e.g. a forward-reference warning) carries those instead.
				auto noticeText = [&]( const JsonValue& it ) {
					std::string msg = it.get( "message" ).asString();
					const std::string canon( kChatChunkInsertedMessage );
					if( msg.compare( 0, canon.size(), canon ) == 0 ) {
						std::size_t k = canon.size();
						while( k < msg.size() && ( msg[k] == ' ' || msg[k] == ';' || msg[k] == ':' ) ) ++k;
						msg = msg.substr( k );
					}
					const JsonValue& issues = it.get( "issues" );
					for( std::size_t k = 0; issues.isArray() && k < issues.size(); ++k ) {
						const std::string reason = issues.at( k ).get( "reason" ).asString();
						const std::string param = issues.at( k ).get( "param" ).asString();
						if( reason.empty() ) continue;
						if( !msg.empty() ) msg += "; ";
						msg += reason + ( param.empty() ? std::string() : ( " `" + param + "`" ) );
					}
					return msg;
				};
				auto addOutcome = [&]( const JsonValue& it, bool counts ) {
					const std::string full = it.get( "message" ).asString();
					const std::string text = noticeText( it );
					if( text.empty() ) return;
					const std::string name = it.get( "name" ).asString();
					const std::string kind = it.get( "kind" ).asString();
					const std::string status = it.get( "status" ).asString();
					std::string verdict;
					if( it.get( "applied" ).asBool( false ) ) verdict = "landed with a notice";
					else if( status == "diagnosed" )          verdict = "landed, diagnosed";
					else if( status == "staged" )             verdict = "staged as a proposal";
					else                                      verdict = "refused";
					// Keyed by the FULL message, so it deduplicates against the
					// matching `rejected` entry of a build_element report.
					add( name, kind, full, label( name, kind ), verdict, TruncateForOutcome( text, 160 ), counts );
				};
				if( call.name == "build_element" ) {
					// A `rejected` entry repeats a chunkResults entry for an
					// insertion-time outcome; a STAGED one (External authority)
					// is labelled staged, not refused (review round 5).
					const JsonValue& crsAll = r->get( "chunkResults" );
					auto stagedTwin = [&]( const std::string& name, const std::string& kind, const std::string& text ) {
						for( std::size_t k = 0; crsAll.isArray() && k < crsAll.size(); ++k ) {
							const JsonValue& c = crsAll.at( k );
							if( c.get( "status" ).asString() == "staged" && c.get( "name" ).asString() == name &&
							    c.get( "kind" ).asString() == kind && c.get( "message" ).asString() == text ) return true;
						}
						return false;
					};
					const JsonValue& landed = r->get( "landed" );
					const JsonValue& landedKinds = r->get( "landedKinds" );
					const JsonValue& landedAttempts = r->get( "landedAttempts" );
					const JsonValue& rej = r->get( "rejected" );
					for( std::size_t i = 0; rej.isArray() && i < rej.size(); ++i ) {
						const JsonValue& it = rej.at( i );
						const std::string name = it.get( "name" ).asString();
						const std::string kind = it.get( "kind" ).asString();
						const std::string reason = it.get( "reason" ).asString();
						const int attempt = static_cast<int>( it.get( "attempt" ).asNumber( 0 ) );
						// The landing of this name by a LATER attempt, if the
						// report records one (attempt numbers absent -> none).
						long later = -1;
						int laterAttempt = 0;
						for( std::size_t k = 0; attempt > 0 && !name.empty() && landed.isArray() &&
						                        k < landed.size() && landedAttempts.isArray() &&
						                        k < landedAttempts.size(); ++k ) {
							const int la = static_cast<int>( landedAttempts.at( k ).asNumber( 0 ) );
							if( landed.at( k ).asString() == name && la > attempt ) {
								later = static_cast<long>( k );
								laterAttempt = la;
								break;
							}
						}
						if( later >= 0 ) {
							const std::string nowKind = ( landedKinds.isArray() &&
								static_cast<std::size_t>( later ) < landedKinds.size() )
								? landedKinds.at( static_cast<std::size_t>( later ) ).asString() : std::string();
							std::string verdict = "rejected on attempt " + std::to_string( attempt ) +
								( kind.empty() ? std::string() : ( " (as " + kind + ")" ) ) +
								", landed on attempt " + std::to_string( laterAttempt );
							if( !nowKind.empty() && nowKind != kind ) verdict += " as " + nowKind;
							add( name, kind, reason, name, verdict, std::string(), true );
						}
						else {
							add( name, kind, reason, label( name, kind ),
							     stagedTwin( name, kind, reason ) ? "staged as a proposal" : "refused",
							     TruncateForOutcome( reason, 160 ), true );
						}
					}
					// A refused chunkResults entry repeats a `rejected` entry
					// (same name, kind and text) and deduplicates against it.
					const JsonValue& crs = r->get( "chunkResults" );
					for( std::size_t i = 0; crs.isArray() && i < crs.size(); ++i ) addOutcome( crs.at( i ), false );
				}
				else {
					const JsonValue& items2 = r->get( "results" );
					for( std::size_t i = 0; items2.isArray() && i < items2.size(); ++i ) addOutcome( items2.at( i ), true );
				}
				std::string out;
				for( std::size_t i = 0; i < all.size() && i < kMaxItems; ++i ) {
					if( i ) out += "; ";
					out += all[i].head + " " + all[i].verdict;
					if( all[i].count > 1 ) out += " (x" + std::to_string( all[i].count ) + ")";
					if( !all[i].text.empty() ) out += ": " + all[i].text;
				}
				if( all.size() > kMaxItems ) out += "; and " + std::to_string( all.size() - kMaxItems ) + " more";
				return out;
			}

			//! True for a successful reopen_element (result ok:true naming its
			//! element), with the element in `element` -- E is no longer
			//! settled, so a decided-but-unapplied L2 retirement for it is
			//! cancelled.
			bool IsReopenedElementResult( const ChatToolCall& call, const std::string& raw,
			                              std::string& element )
			{
				if( call.name != "reopen_element" ) return false;
				JsonValue env;
				const JsonValue* r = LifetimeSuccessResult( raw, env );
				if( !r || !r->get( "ok" ).asBool( false ) ) return false;
				element = r->get( "element" ).asString();
				return !element.empty();
			}

			//! True for a successful finish_element (result ok:true naming
			//! its element), with the element in `element` and whether the
			//! result reports that the build plan is now in its COMPOSE phase
			//! (every element finished) in `composeReached`.  A failed finish
			//! (ok:false, error envelope) is not a lifetime event.  The phase
			//! name is kChatComposePhaseName, which T14c pins equal to
			//! AgentSession::BuildPhaseName(Compose) -- the loop is sans-IO
			//! and does not link the session.
			bool IsFinishedElementResult( const ChatToolCall& call, const std::string& raw,
			                              std::string& element, bool& composeReached )
			{
				composeReached = false;
				if( call.name != "finish_element" ) return false;
				JsonValue env;
				const JsonValue* r = LifetimeSuccessResult( raw, env );
				if( !r || !r->get( "ok" ).asBool( false ) ) return false;
				element = r->get( "element" ).asString();
				composeReached = ( r->get( "phase" ).asString() == kChatComposePhaseName );
				return !element.empty();
			}

			//! Doc 91 L2 review round 4: the facts the element-finished stub
			//! keeps besides the per-chunk outcomes -- build_element's realised
			//! world bounding box (no other verb reports it, and composing the
			//! scene needs it) and insert_chunks' last head version (the next
			//! call's baseHeadVersion).  Numbers are printed %.4g.
			std::string LifetimeFactsOf( const ChatToolCall& call, const std::string& raw )
			{
				JsonValue env;
				const JsonValue* r = LifetimeSuccessResult( raw, env );
				if( !r ) return std::string();
				auto num = []( double v ) {
					char b[32];
					std::snprintf( b, sizeof( b ), "%.4g", v );
					return std::string( b );
				};
				if( call.name == "build_element" ) {
					const JsonValue& bb = r->get( "bbox" );
					const JsonValue& mn = bb.get( "min" );
					const JsonValue& mx = bb.get( "max" );
					if( !mn.isArray() || !mx.isArray() || mn.size() != 3 || mx.size() != 3 ) return std::string();
					std::string f = "Realised world bounding box when built: min (" + num( mn.at( 0 ).asNumber() ) + ", " +
						num( mn.at( 1 ).asNumber() ) + ", " + num( mn.at( 2 ).asNumber() ) + ") max (" +
						num( mx.at( 0 ).asNumber() ) + ", " + num( mx.at( 1 ).asNumber() ) + ", " +
						num( mx.at( 2 ).asNumber() ) + ")";
					if( bb.get( "height" ).isNumber() ) f += ", height " + num( bb.get( "height" ).asNumber() );
					return f + ".";
				}
				if( call.name == "insert_chunks" ) {
					const JsonValue& items = r->get( "results" );
					if( !items.isArray() || items.size() == 0 ) return std::string();
					const JsonValue& hv = items.at( items.size() - 1 ).get( "headVersion" );
					if( !hv.get( "uuid" ).isNumber() || !hv.get( "revision" ).isNumber() ) return std::string();
					// EXACT integers (review round 6): %.4g turned revision 123456
					// into 1.235e+05.  Same digits as AgentRpc.cpp's HeadVersionJson
					// emits (JSON numbers carrying the uint64 values).
					auto integer = []( double v ) {
						char b[32];
						std::snprintf( b, sizeof( b ), "%.0f", v );
						return std::string( b );
					};
					return "headVersion after that call: {\"uuid\":" + integer( hv.get( "uuid" ).asNumber() ) +
						",\"revision\":" + integer( hv.get( "revision" ).asNumber() ) + "}.";
				}
				return std::string();
			}

			//! True for a successful file_build_plan (result filed:true) --
			//! a new plan has its own planning phase, so it re-arms the
			//! compose-phase skill retirement (doc 91 L3b).
			bool IsFiledBuildPlanResult( const ChatToolCall& call, const std::string& raw )
			{
				if( call.name != "file_build_plan" ) return false;
				JsonValue env;
				const JsonValue* r = LifetimeSuccessResult( raw, env );
				return r && r->get( "filed" ).asBool( false );
			}
		}

		void AgentChatLoop::FlushPendingToolResults()
		{
			// No pending turn -> nothing to flush.  (mPendingResults cannot
			// be non-empty here: AddToolResult only accepts answers to
			// pending calls.  Clear defensively all the same.)
			if( mPendingCalls.empty() ) {
				mPendingResults.clear();
				return;
			}

			// WIRE INVARIANT (by construction): every tool call of the
			// recorded assistant turn is answered in this ONE user message.
			// Any pending call without a buffered result -- user interrupt,
			// tool crash, partial round -- gets a SYNTHESIZED error result;
			// otherwise the transcript would replay an unanswered tool call
			// on every later request (Anthropic hard-400s it, Gemini
			// rejects the mismatched functionResponse count) and only
			// Reset() could recover.
			static const char* const kUnexecutedEnvelope =
				"{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32001,"
				"\"message\":\"tool call was not executed (cancelled or interrupted)\"}}";

			std::vector<std::pair<ChatToolCall, std::string>> ordered;
			ordered.reserve( mPendingCalls.size() );
			std::vector<bool> used( mPendingResults.size(), false );
			for( std::size_t i = 0; i < mPendingCalls.size(); ++i ) {
				std::size_t found = mPendingResults.size();
				for( std::size_t j = 0; j < mPendingResults.size(); ++j ) {
					if( !used[j] && mPendingResults[j].first.id == mPendingCalls[i].id ) {
						found = j;
						break;
					}
				}
				if( found < mPendingResults.size() ) {
					used[found] = true;
					ordered.push_back( mPendingResults[found] );
				}
				else {
					// ToolOutcomeLine reads this envelope's "error" object and
					// reports it verbatim ("error: tool call was not executed
					// ...") -- so the not-executed case needs no separate
					// name-suffix bookkeeping the way the old "[tool results:
					// ...]" display string did.
					ordered.push_back( std::make_pair( mPendingCalls[i],
					                                   std::string( kUnexecutedEnvelope ) ) );
				}
			}
			// Defensive: mPendingResults can only hold answers to pending
			// calls (AddToolResult filters), so `ordered` covers everything.

			// DISPLAY-LAYER ENRICHMENT (regression fix): a per-call outcome
			// one-liner (ToolOutcomeLine) plus a per-call display summary,
			// built from `ordered` -- i.e. covering exactly the calls that
			// were packed onto the wire, synthesized "not executed" results
			// included.  This is what REPLACES the old opaque
			// "[tool results: name, name]" display string (which told the
			// user nothing about what actually happened) -- entry.displayText
			// below joins each "<name> → <outcome>" item (U+2192
			// RIGHTWARDS ARROW) with a " · " (U+00B7 MIDDLE DOT)
			// separator, e.g. "insert_chunks → 4/4 applied · render
			// → 160x120, luma 0.19" -- both emitted as explicit UTF-8
			// byte-escape literals below (NOT raw source characters) so the
			// bytes are correct regardless of the compiler's assumed source
			// encoding (MSVC narrow-literal handling is code-page-dependent
			// without an explicit /utf-8 flag; escapes sidestep that
			// entirely on every one of the five build projects).
			// DISPLAY-ONLY throughout: see the CRITICAL INVARIANT block on
			// ChatTranscriptEntry::reasoningText in AgentChatLoop.h --
			// nothing here touches entry.rawJson.
			std::string joinedOutcome;
			std::vector<ChatToolDisplaySummary> summaries;
			summaries.reserve( ordered.size() );
			static const std::size_t kMaxResultJsonBytes = 8192;
			for( std::size_t i = 0; i < ordered.size(); ++i ) {
				const ChatToolCall& c = ordered[i].first;
				const std::string& raw = ordered[i].second;
				const std::string outcome = ToolOutcomeLine( c, raw );

				if( i ) joinedOutcome += " \xC2\xB7 ";   // U+00B7 MIDDLE DOT, UTF-8
				joinedOutcome += c.name + " \xE2\x86\x92 " + outcome;   // U+2192 RIGHTWARDS ARROW, UTF-8

				ChatToolDisplaySummary s;
				s.name = c.name;
				s.outcomeLine = outcome;
				s.argsJson = c.argsJson;
				s.resultJson = ( raw.size() > kMaxResultJsonBytes )
					? raw.substr( 0, Utf8SafeCutPoint( raw, kMaxResultJsonBytes ) ) + "...[truncated]"
					: raw;
				// ELISION CONSISTENCY (see ChatToolDisplaySummary::carriesImage's
				// doc): stamp whether THIS summary's resultJson is a live
				// read_image base64 result, using the SAME predicate the
				// IMAGE RETENTION pass below uses to decide whether the
				// owning entry carries an image -- so the two never disagree
				// about what counts as "image-bearing".
				s.carriesImage = ChatToolResultCarriesImage( c, raw );
				summaries.push_back( s );
			}

			// IMAGE RETENTION (see the header): when this entry packs a NEW
			// image, elide the image from every older ToolResults entry so
			// only the most recent PNG rides (and is billed) per request.
			// ToolResults entries are loop-generated, so rewriting them is
			// legal; assistant entries are never touched.
			bool carriesImage = false;
			for( std::size_t i = 0; i < ordered.size(); ++i ) {
				if( ChatToolResultCarriesImage( ordered[i].first, ordered[i].second ) ) {
					carriesImage = true;
					break;
				}
			}
			if( carriesImage ) {
				for( std::size_t i = 0; i < mTranscript.size(); ++i ) {
					if( mTranscript[i].role != ChatTranscriptEntry::Role::ToolResults ||
					    !mTranscript[i].carriesLiveImage ) continue;
					const std::size_t beforeBytes = mTranscript[i].rawJson.size();
					mTranscript[i].rawJson = mCodec->RewriteElidedImages( mTranscript[i].rawJson );
					mTranscript[i].carriesLiveImage = false;
					// The entry's live image is gone -- its whole tracked
					// payload goes with it (see EstimateContextTokens).
					mTranscript[i].imageContentBytes = 0;
					// ELISION CONSISTENCY: the display-layer toolSummaries
					// sibling of the rawJson rewrite just above -- without
					// this, a summary would keep serving the STALE base64
					// blob (and the memory it retains) after the owning
					// entry's rawJson was already elided.
					ElideSummaryImages( mTranscript[i].toolSummaries );
					// Eval-harness E1: record the transcript rewrite.
					if( mRecorder ) {
						EnsureSessionRecordEmitted();
						TrajectoryHistoryEditRecord h;
						h.entryIndex = static_cast<int>( i );
						h.beforeBytes = static_cast<long long>( beforeBytes );
						h.afterBytes = static_cast<long long>( mTranscript[i].rawJson.size() );
						h.reason = "tool_image_elision";
						mRecorder->EmitHistoryEdit( h );
					}
				}
			}

			ChatTranscriptEntry entry;
			entry.role = ChatTranscriptEntry::Role::ToolResults;
			entry.displayText = joinedOutcome;
			entry.toolSummaries = summaries;
			// SUPERSEDED-READ RETENTION bookkeeping: one slot per packed
			// result, in `ordered` order -- which IS the order
			// PackToolResults writes them, and therefore the index space
			// RewriteElidedToolResults addresses.  Built here (not lazily)
			// so the key reflects the envelope AS PACKED.
			// CONTEXT LIFETIMES (doc 91) are recorded on the same slots:
			// which element a build/insert result describes (L2) and which
			// skill a named read_skill carries (L3b, read off its
			// supersession key so the two can never disagree).
			entry.toolResultSlots.resize( ordered.size() );
			for( std::size_t i = 0; i < ordered.size(); ++i ) {
				ChatToolResultSlot& slot = entry.toolResultSlots[i];
				slot.supersessionKey =
					ChatToolResultSupersessionKey( ordered[i].first, ordered[i].second );
				slot.verb = ordered[i].first.name;
				slot.lifetimeElement = LifetimeElementOf( ordered[i].first, ordered[i].second );
				if( !slot.lifetimeElement.empty() ) {
					slot.lifetimeCarry = LifetimeCarryOf( ordered[i].first, ordered[i].second );
					slot.lifetimeFacts = LifetimeFactsOf( ordered[i].first, ordered[i].second );
				}
				const std::string skillPrefix( kChatReadSkillKeyPrefix );
				if( slot.supersessionKey.compare( 0, skillPrefix.size(), skillPrefix ) == 0 )
					slot.lifetimeSkill = slot.supersessionKey.substr( skillPrefix.size() );
			}
			entry.rawJson = mCodec->PackToolResults( ordered );
			entry.carriesLiveImage = carriesImage;
			if( carriesImage ) {
				// EstimateContextTokens's per-entry text proxy excludes
				// tracked live image payload bytes -- approximate that
				// payload as the byte delta between the packed entry and
				// its already-elided form (RewriteElidedImages replaces the
				// image block with a short note), so a co-packed
				// read_document's text is NOT silently dropped from the
				// estimate.  This slightly OVER-counts text (the elided
				// note itself has nonzero length), which is the SAFE
				// direction -- it only makes compaction trigger sooner.
				entry.imageContentBytes = entry.rawJson.size() -
					mCodec->RewriteElidedImages( entry.rawJson ).size();
			}
			mTranscript.push_back( entry );

			// SUPERSEDED-READ RETENTION (see the header): now that the new
			// entry is in the transcript, keep only the LAST live result per
			// supersession key across the whole conversation.  Runs AFTER the
			// image pass and after entry.imageContentBytes is computed: the
			// two rewrites are disjoint (an image result is never
			// supersedable -- see ChatToolResultSupersessionKey's property
			// (4)), and a text-only shrink of rawJson leaves the tracked
			// image payload correct either way.
			ElideSupersededToolResults();

			// CONTEXT LIFETIMES (doc 91 L2 + L3b): a result whose subject is
			// now SETTLED -- an element just finished, the session just
			// reached Compose -- is retired to a one-line stub.  Runs after
			// supersession so a slot either rule already killed is skipped.
			RetireToolResultsByLifetime( mTranscript.size() - 1, ordered );

			mPendingResults.clear();
			mPendingCalls.clear();
			// Eval-harness E1: the turn's tool calls are done -- drop any
			// remaining stamped lines (unanswered/synthesized calls).
			mToolLineStash.clear();
		}

		void AgentChatLoop::ElideSupersededToolResults()
		{
			// PASS 1: find, for every supersession key, the LAST still-live
			// slot in wire order.  Scanning forward and overwriting means the
			// map ends holding exactly the survivor of each key.
			//
			// A dead slot is skipped entirely rather than treated as a
			// survivor -- so a key whose only remaining live slot is the
			// newest one converges, and re-running the sweep is a no-op
			// (idempotence).
			std::vector<std::pair<std::string, std::pair<std::size_t, std::size_t>>> lastLive;
			for( std::size_t e = 0; e < mTranscript.size(); ++e ) {
				const ChatTranscriptEntry& entry = mTranscript[e];
				if( entry.role != ChatTranscriptEntry::Role::ToolResults ) continue;
				for( std::size_t s = 0; s < entry.toolResultSlots.size(); ++s ) {
					const ChatToolResultSlot& slot = entry.toolResultSlots[s];
					if( !slot.live || slot.supersessionKey.empty() ) continue;
					bool replaced = false;
					for( std::size_t k = 0; k < lastLive.size(); ++k ) {
						if( lastLive[k].first == slot.supersessionKey ) {
							lastLive[k].second = std::make_pair( e, s );
							replaced = true;
							break;
						}
					}
					if( !replaced )
						lastLive.push_back( std::make_pair( slot.supersessionKey,
						                                    std::make_pair( e, s ) ) );
				}
			}
			if( lastLive.empty() ) return;

			// PASS 2: every OTHER live slot sharing a surviving key is
			// superseded.  The placeholder is chosen PER KEY (it names its own
			// verb -- or, for a read_skill key, its skill), and
			// RewriteToolResultSlots groups the targets per entry and per note,
			// so each entry's rawJson is rewritten (and recorded) exactly once
			// even when it packs several superseded results of different keys.
			std::vector<ToolResultSlotRewrite> targets;
			for( std::size_t e = 0; e < mTranscript.size(); ++e ) {
				const ChatTranscriptEntry& entry = mTranscript[e];
				if( entry.role != ChatTranscriptEntry::Role::ToolResults ) continue;
				for( std::size_t s = 0; s < entry.toolResultSlots.size(); ++s ) {
					const ChatToolResultSlot& slot = entry.toolResultSlots[s];
					if( !slot.live || slot.supersessionKey.empty() ) continue;
					bool survives = false;
					for( std::size_t k = 0; k < lastLive.size(); ++k ) {
						if( lastLive[k].first != slot.supersessionKey ) continue;
						survives = ( lastLive[k].second.first == e &&
						             lastLive[k].second.second == s );
						break;
					}
					if( survives ) continue;
					ToolResultSlotRewrite t;
					t.entry = e;
					t.slot = s;
					t.note = ChatSupersededResultNoteForKey( slot.supersessionKey );
					targets.push_back( t );
				}
			}
			RewriteToolResultSlots( targets, "tool_result_supersession", kChatSupersededNoteKey );
		}

		void AgentChatLoop::RewriteToolResultSlots( const std::vector<ToolResultSlotRewrite>& targets,
		                                            const char* reason, const char* noteKey )
		{
			// Visit entries in transcript order so the history_edit records
			// come out in a deterministic order.
			for( std::size_t e = 0; e < mTranscript.size(); ++e ) {
				ChatTranscriptEntry& entry = mTranscript[e];
				if( entry.role != ChatTranscriptEntry::Role::ToolResults ) continue;

				// Grouped BY NOTE: the codec rewrites a set of indices to ONE
				// placeholder per call, and two targets in one entry may need
				// different ones (two verbs, two skills, two elements).
				std::vector<std::pair<std::string, std::vector<std::size_t>>> byNote;
				for( std::size_t t = 0; t < targets.size(); ++t ) {
					if( targets[t].entry != e ) continue;
					const std::size_t s = targets[t].slot;
					if( s >= entry.toolResultSlots.size() || !entry.toolResultSlots[s].live ) continue;
					bool bucketed = false;
					for( std::size_t k = 0; k < byNote.size(); ++k ) {
						if( byNote[k].first == targets[t].note ) {
							bool dup = false;
							for( std::size_t j = 0; j < byNote[k].second.size(); ++j )
								if( byNote[k].second[j] == s ) dup = true;
							if( !dup ) byNote[k].second.push_back( s );
							bucketed = true;
							break;
						}
					}
					if( !bucketed ) {
						std::vector<std::size_t> one;
						one.push_back( s );
						byNote.push_back( std::make_pair( targets[t].note, one ) );
					}
				}
				if( byNote.empty() ) continue;

				// REWRITE FIRST, THEN mark the bucket dead -- and only when
				// the rewrite actually LANDED.  Every codec returns its input
				// UNCHANGED when the entry does not parse or its shape guards
				// miss; clearing `live` before knowing that would leave the
				// payload riding forever while the bookkeeping believed it
				// elided, and the callers (which skip dead slots) would never
				// retry.  A no-op rewrite instead leaves the slots live, so
				// the next flush tries again -- bounded work, and no
				// history_edit is emitted for a non-edit.
				//
				// GRANULARITY, stated exactly: the landing signal is
				// PER BUCKET (did the entry's bytes move?), not per index.
				// If a codec ever rewrote index i but skipped index j of the
				// same bucket, both would be marked dead and j would ride on
				// un-elided.  That is unreachable today -- RewriteElidedToolResults
				// is TOTAL over a bucket's indices, because
				// toolResultSlots.size() == ordered.size() and every codec
				// emits exactly one addressable result per element of
				// `ordered` at indices 0..N-1 (the OpenAI trailing image
				// message is appended AFTER them).  A codec that ever
				// violated that totality would need a per-index landing
				// signal here.
				const std::size_t beforeBytes = entry.rawJson.size();
				bool anyLanded = false;
				for( std::size_t k = 0; k < byNote.size(); ++k ) {
					const std::string before = entry.rawJson;
					entry.rawJson = mCodec->RewriteElidedToolResults(
						entry.rawJson, byNote[k].second, byNote[k].first, noteKey );
					if( entry.rawJson == before ) continue;
					anyLanded = true;
					for( std::size_t j = 0; j < byNote[k].second.size(); ++j )
						entry.toolResultSlots[ byNote[k].second[j] ].live = false;
				}
				if( !anyLanded ) continue;
				// Eval-harness E1: record the transcript rewrite, exactly as
				// the image-elision pass does.
				if( mRecorder ) {
					EnsureSessionRecordEmitted();
					TrajectoryHistoryEditRecord h;
					h.entryIndex = static_cast<int>( e );
					h.beforeBytes = static_cast<long long>( beforeBytes );
					h.afterBytes = static_cast<long long>( entry.rawJson.size() );
					h.reason = reason;
					mRecorder->EmitHistoryEdit( h );
				}
			}
		}

		void AgentChatLoop::RetireToolResultsByLifetime(
			std::size_t newEntry,
			const std::vector<std::pair<ChatToolCall, std::string>>& ordered )
		{
			if( newEntry >= mTranscript.size() ) return;

			// Marks every live, not-yet-marked slot that comes BEFORE result
			// `limitInNew` of the new entry in wire order and satisfies
			// `wanted`, with the note `noteFor` builds and `reason`.
			auto mark = [&]( std::size_t limitInNew, const char* reason, auto wanted, auto noteFor ) {
				for( std::size_t e = 0; e <= newEntry; ++e ) {
					ChatTranscriptEntry& entry = mTranscript[e];
					if( entry.role != ChatTranscriptEntry::Role::ToolResults ) continue;
					const std::size_t limit = ( e == newEntry ) ? limitInNew : entry.toolResultSlots.size();
					for( std::size_t s = 0; s < limit && s < entry.toolResultSlots.size(); ++s ) {
						ChatToolResultSlot& slot = entry.toolResultSlots[s];
						if( !slot.live || !slot.pendingRetireNote.empty() || !wanted( slot ) ) continue;
						slot.pendingRetireNote = noteFor( slot );
						slot.pendingRetireReason = reason;
					}
				}
			};

			// (1) DECIDE -- walk the new entry's results in wire order.
			for( std::size_t i = 0; i < ordered.size(); ++i ) {
				const ChatToolCall& call = ordered[i].first;
				const std::string& raw = ordered[i].second;

				// A new build plan has its own planning phase: re-arm L3b.
				if( IsFiledBuildPlanResult( call, raw ) ) {
					mComposeSkillRetirementDone = false;
					continue;
				}

				std::string element;

				// Review round 2: a reopened element is no longer settled --
				// cancel any element-finished retirement for it that was
				// decided but not yet applied (a same-turn build+finish whose
				// build result was still waiting for the next flush).
				if( IsReopenedElementResult( call, raw, element ) ) {
					for( std::size_t e = 0; e <= newEntry; ++e ) {
						ChatTranscriptEntry& entry = mTranscript[e];
						if( entry.role != ChatTranscriptEntry::Role::ToolResults ) continue;
						for( std::size_t s = 0; s < entry.toolResultSlots.size(); ++s ) {
							ChatToolResultSlot& slot = entry.toolResultSlots[s];
							if( !slot.live || slot.lifetimeElement != element ||
							    slot.pendingRetireReason != "element_finished_retirement" ) continue;
							slot.pendingRetireNote.clear();
							slot.pendingRetireReason.clear();
						}
					}
					continue;
				}

				bool composeReached = false;
				if( !IsFinishedElementResult( call, raw, element, composeReached ) ) continue;

				// L2: a successful finish_element for E settles E -- its
				// build_element / insert_chunks results are history now.
				mark( i, "element_finished_retirement",
				      [&]( const ChatToolResultSlot& slot ) { return slot.lifetimeElement == element; },
				      [&]( const ChatToolResultSlot& slot ) {
				          return ChatElementFinishedRetirementNote( slot.verb, element,
				                                                    slot.lifetimeFacts, slot.lifetimeCarry ); } );

				// L3b: the finish that takes the plan into its COMPOSE phase
				// settles the planning -- every skill read in an EARLIER turn
				// retires, once per plan.  Placing an element is NOT this
				// signal: place_element is legal (and prescribed) in the
				// pieces phase, while later elements are still unbuilt.  A
				// skill read in the SAME turn as the compose finish is
				// treated as post-compose (limit 0 in the new entry), so
				// [read_skill X, finish] and [finish, read_skill X] behave
				// identically: X stays live (review round 2).
				if( composeReached && !mComposeSkillRetirementDone ) {
					mComposeSkillRetirementDone = true;
					mark( 0, "compose_skill_retirement",
					      []( const ChatToolResultSlot& slot ) { return !slot.lifetimeSkill.empty(); },
					      []( const ChatToolResultSlot& slot ) {
					          return ChatComposeSkillRetirementNote( slot.lifetimeSkill ); } );
				}
			}

			// (2) APPLY -- every marked, still-live slot in an entry EARLIER
			// than the one being flushed.  The new entry's own results are
			// never rewritten here, so a turn that builds and finishes (or
			// reads a skill and composes) still delivers those results once;
			// they retire on the next flush.  A rewrite that did not land
			// leaves its slot live and marked, so it is retried next flush.
			// Grouped per reason so each history_edit names its rule.
			static const char* const kReasons[] = { "element_finished_retirement", "compose_skill_retirement" };
			for( std::size_t r = 0; r < sizeof( kReasons ) / sizeof( kReasons[0] ); ++r ) {
				std::vector<ToolResultSlotRewrite> targets;
				for( std::size_t e = 0; e < newEntry; ++e ) {
					const ChatTranscriptEntry& entry = mTranscript[e];
					if( entry.role != ChatTranscriptEntry::Role::ToolResults ) continue;
					for( std::size_t s = 0; s < entry.toolResultSlots.size(); ++s ) {
						const ChatToolResultSlot& slot = entry.toolResultSlots[s];
						if( !slot.live || slot.pendingRetireNote.empty() ||
						    slot.pendingRetireReason != kReasons[r] ) continue;
						ToolResultSlotRewrite t;
						t.entry = e;
						t.slot = s;
						t.note = slot.pendingRetireNote;
						targets.push_back( t );
					}
				}
				RewriteToolResultSlots( targets, kReasons[r], kChatRetiredNoteKey );
			}
		}

		//! GUI STAGE 2: a public, declared entry point onto the file-local
		//! ToolOutcomeLine helper above -- so a caller OUTSIDE this
		//! translation unit (the Mac GUI's ObjC++ bridge) can compute the
		//! same one-line outcome summary FlushPendingToolResults uses for
		//! ChatToolDisplaySummary::outcomeLine, for a tool result it is
		//! handling asynchronously (the render tool's async path) before
		//! that summary has been packed into the transcript.  Pure
		//! delegation -- the anonymous-namespace implementation is
		//! deliberately left in place (single source of truth for the
		//! parsing rules; see its doc above) rather than moved or
		//! duplicated.
		std::string AgentChatLoop::ToolOutcomeLineForDisplay( const ChatToolCall& call,
		                                                       const std::string& rawJsonRpcResponseLine )
		{
			return ToolOutcomeLine( call, rawJsonRpcResponseLine );
		}

		void AgentChatLoop::ElideAllLiveImages()
		{
			// TEXT-ONLY-MODEL IMAGE-REJECTION RECOVERY: rewrite every entry
			// that still carries a live image to its already-elided form.
			// Two independent kinds ride here, each with its own codec
			// rewrite + its own liveness flag (mirroring the two retention
			// policies already in this file):
			//   * ToolResults entries (packed read_image PNGs) via
			//     RewriteElidedImages -- clears carriesLiveImage.
			//   * User entries (reference-image attachments) via
			//     RewriteElidedUserImages(count) -- clears liveUserImageCount.
			// Rewriting is legal ONLY because both entry kinds are
			// loop-generated; assistant entries carry the byte-preservation
			// contract and are never touched (their flags are always 0).
			for( std::size_t i = 0; i < mTranscript.size(); ++i ) {
				ChatTranscriptEntry& e = mTranscript[i];
				if( e.role == ChatTranscriptEntry::Role::ToolResults && e.carriesLiveImage ) {
					const std::size_t beforeBytes = e.rawJson.size();
					e.rawJson = mCodec->RewriteElidedImages( e.rawJson );
					e.carriesLiveImage = false;
					// The entry's live image is gone -- its whole tracked
					// payload goes with it (see EstimateContextTokens).
					e.imageContentBytes = 0;
					// ELISION CONSISTENCY: see the identical call in
					// FlushPendingToolResults' older-entry retention pass.
					ElideSummaryImages( e.toolSummaries );
					if( mRecorder ) {
						EnsureSessionRecordEmitted();
						TrajectoryHistoryEditRecord h;
						h.entryIndex = static_cast<int>( i );
						h.beforeBytes = static_cast<long long>( beforeBytes );
						h.afterBytes = static_cast<long long>( e.rawJson.size() );
						h.reason = "multimodal_tool_image_elision";
						mRecorder->EmitHistoryEdit( h );
					}
				}
				else if( e.role == ChatTranscriptEntry::Role::User && e.liveUserImageCount > 0 ) {
					const std::size_t beforeBytes = e.rawJson.size();
					e.rawJson = mCodec->RewriteElidedUserImages( e.rawJson, e.liveUserImageCount );
					e.liveUserImageCount = 0;
					// All live user images in this entry are gone -- the
					// tracked payload goes to 0 too (see
					// EstimateContextTokens); ElideAllLiveImages sweeps
					// every image in the entry at once, unlike the partial
					// cap-enforcement elision in AddUserMessage.
					e.imageContentBytes = 0;
					if( mRecorder ) {
						EnsureSessionRecordEmitted();
						TrajectoryHistoryEditRecord h;
						h.entryIndex = static_cast<int>( i );
						h.beforeBytes = static_cast<long long>( beforeBytes );
						h.afterBytes = static_cast<long long>( e.rawJson.size() );
						h.reason = "multimodal_user_image_elision";
						mRecorder->EmitHistoryEdit( h );
					}
				}
			}
		}

		void AgentChatLoop::CompactTranscript()
		{
			// Context-compaction slice S2 (design doc 71 §7): the structural
			// span-dropper.  Deterministic pure function of (mTranscript, the
			// budget, the S1 estimator) -- no LLM call, replay-safe.

			// No-op unless a valid budget window is set and we're over the
			// high-water mark.  A disabled (0) or inverted (low >= high)
			// window never compacts -- ContextBudgetActive() is the SAME
			// guard WouldCompactNow() uses, so the two never disagree.
			if( !ContextBudgetActive() ) return;
			if( EstimateContextTokens() < mContextBudgetHighTokens ) return;

			// A "span" is a maximal run beginning at a Role::User entry, up
			// to (not including) the next Role::User entry.  The transcript
			// always starts with a User entry (wire invariant 1), so the
			// scan below always finds spanStarts[0] == 0.  Dropping WHOLE
			// spans from the FRONT keeps mTranscript[0] a User entry and
			// never orphans a tool_result from its preceding tool_use.
			//
			// Role::DriverNote is NOT a span boundary -- it is a message the
			// loop injected mid-round, not a turn the user took, so it stays
			// with the span it belongs to.  That is also what keeps the
			// "mTranscript[0] is a real user message" guarantee above literal:
			// the erase boundary can only ever land on a Role::User entry.
			const std::size_t beforeEstimate = EstimateContextTokens();
			bool dropped = false;

			// Local helper: index of the next span start after index 0, or
			// the transcript size when only one span remains.  (Recomputed
			// each iteration -- transcripts are small; clarity over cleverness.)
			for( ;; ) {
				// Count spans + find the erase boundary (start of span #1).
				std::size_t spanCount = 0;
				std::size_t secondSpanStart = mTranscript.size();
				for( std::size_t i = 0; i < mTranscript.size(); ++i ) {
					if( mTranscript[i].role == ChatTranscriptEntry::Role::User ) {
						++spanCount;
						if( spanCount == 2 ) secondSpanStart = i;
					}
				}

				// Stop when only the floor of trailing spans remains -- a
				// single turn larger than the budget cannot be span-compacted
				// further, so accept it.
				if( spanCount <= static_cast<std::size_t>( kMinRetainedSpans ) ) break;

				// Stop once we're back at (or below) the low-water target.
				if( EstimateContextTokens() <= mContextBudgetLowTokens ) break;

				// Erase the OLDEST whole span: entries [0 .. secondSpanStart).
				mTranscript.erase( mTranscript.begin(),
				                   mTranscript.begin() + static_cast<std::ptrdiff_t>( secondSpanStart ) );
				// A driver that renders the chat straight out of this
				// transcript must be able to TELL the user these turns are
				// gone -- see CompactedEntryCount()'s doc.
				mCompactedEntryCount += secondSpanStart;
				dropped = true;
			}

			// Observability: one history_edit per compaction event (no-op
			// with no trajectory sink attached).  entryIndex -1: not tied to
			// a single transcript entry (a whole-span structural edit).
			if( dropped )
				RecordHistoryEdit( "context_compaction",
				                   static_cast<long long>( beforeEstimate ),
				                   static_cast<long long>( EstimateContextTokens() ), -1 );
		}

		const ChatTranscriptEntry& AgentChatLoop::TranscriptAt( std::size_t i ) const
		{
			// Bounds-safe like JsonValue::at: a static empty entry when out
			// of range (never throws).
			static const ChatTranscriptEntry kEmpty;
			if( i >= mTranscript.size() ) return kEmpty;
			return mTranscript[i];
		}

		//==============================================================
		// Eval-harness E1: trajectory helpers + hooks.
		//==============================================================
		namespace
		{
			//! ChatErrorKind -> the OTel-ish error.type token.
			const char* ErrorKindToString( ChatErrorKind kind )
			{
				switch( kind ) {
					case ChatErrorKind::Http:         return "http";
					case ChatErrorKind::Parse:        return "parse";
					case ChatErrorKind::Provider:     return "provider";
					case ChatErrorKind::Refusal:      return "refusal";
					case ChatErrorKind::MaxTokens:    return "max_tokens";
					case ChatErrorKind::IterationCap: return "iteration_cap";
					case ChatErrorKind::Misuse:       return "misuse";
					case ChatErrorKind::MalformedToolCall: return "malformed_tool_call";
					case ChatErrorKind::None:
					default:                          return "";
				}
			}

			//! Normalized finish reasons derived from a parsed disposition.
			std::vector<std::string> FinishReasonsForStep( const ChatStepResult& step )
			{
				std::vector<std::string> out;
				if( step.kind == ChatStepResult::Kind::ToolCalls ) {
					out.push_back( "tool_calls" );
				}
				else if( step.kind == ChatStepResult::Kind::FinalText ) {
					out.push_back( "stop" );
				}
				else if( step.errorKind == ChatErrorKind::MaxTokens ) {
					out.push_back( "length" );
				}
				else if( step.errorKind == ChatErrorKind::Refusal ) {
					out.push_back( "content_filter" );
				}
				return out;
			}

			//! Best-effort provider-neutral response-model extraction.
			std::string ExtractResponseModel( const std::string& rawBody )
			{
				JsonValue root;
				std::string perr;
				if( !JsonParse( rawBody, root, perr ) || !root.isObject() ) return std::string();
				if( root.get( "model" ).isString() ) return root.get( "model" ).asString();
				if( root.get( "modelVersion" ).isString() ) return root.get( "modelVersion" ).asString();
				return std::string();
			}

			//! Extract just the sampling PARAMS from a request body: every
			//! top-level member except the large conversation/tool arrays.
			//! Returns a JSON object literal string.
			std::string ExtractRequestParams( const std::string& body )
			{
				JsonValue root;
				std::string perr;
				if( !JsonParse( body, root, perr ) || !root.isObject() )
					return "{}";
				JsonValue params = JsonValue::MakeObject();
				const std::vector<std::pair<std::string, JsonValue> >& members = root.members();
				for( std::size_t i = 0; i < members.size(); ++i ) {
					const std::string& key = members[i].first;
					if( key == "messages" || key == "input" || key == "contents" ||
					    key == "tools" || key == "instructions" || key == "system" ||
					    key == "systemInstruction" || key == "toolConfig" )
						continue;
					params.set( key, members[i].second );
				}
				return JsonSerialize( params );
			}

			//! Serialize a header list (already auth-stripped) as a JSON
			//! object literal string.
			std::string HeadersToJson(
				const std::vector<std::pair<std::string, std::string> >& headers )
			{
				JsonValue o = JsonValue::MakeObject();
				for( std::size_t i = 0; i < headers.size(); ++i )
					o.set( headers[i].first, JsonValue::MakeString( headers[i].second ) );
				return JsonSerialize( o );
			}
		}

		std::string AgentChatLoop::ComposeSystemPrompt() const
		{
			// GUI STAGE 3 (prompt triage): a non-empty override REPLACES
			// the whole composition -- no base prompt, no skills section.
			// See SetSystemPromptOverride's doc.
			if( !mSystemPromptOverride.empty() ) return mSystemPromptOverride;

			std::string systemPrompt = kSystemPrompt;
			if( !mSkillIndexText.empty() ) {
				systemPrompt += "\n\nAvailable skills:\n";
				systemPrompt += mSkillIndexText;
				// The block above IS the index, so say so.  Measured 2026-07-28:
				// the chat tool description used to open with "Call with NO name
				// first to list the available skills", and models obeyed it --
				// gemini-3.5-flash burned a bare read_skill{} round-trip in 9 of
				// 18 sessions, qwen3.6 in 2 of 2 -- fetching a list they were
				// already holding.  (gpt-5.6-terra ignored it: 0 of 1.)  This
				// line is inside the have-an-index branch, which is what makes
				// the instruction safe to give: when no index was supplied the
				// sentence is absent and the listing form remains the right move.
				systemPrompt += "\nThat list IS the skill index -- call read_skill"
				                " with a NAME directly before scene-authoring tasks."
				                "  Do NOT call it with no arguments to list them"
				                " first; you already have the list.";
			}
			return systemPrompt;
		}

		void AgentChatLoop::EnsureSessionRecordEmitted()
		{
			if( !mRecorder || mSessionEmitted ) return;
			mSessionEmitted = true;   // set first (the emit path never re-enters)

			TrajectorySessionRecord sess;
			sess.provider = mCodec->ProviderName();
			sess.requestModel = mModelId;
			sess.systemPrompt = ComposeSystemPrompt();
			sess.systemPromptHash = TrajectoryHashHex( sess.systemPrompt );
			sess.toolDefsHash = TrajectoryHashHex( ChatToolDefsFingerprint() );
			sess.scenePath = mTrajectoryConfig.scenePath;
			sess.sceneHeadVersion = mTrajectoryConfig.sceneHeadVersion;
			mRecorder->EmitSession( sess );
		}

		void AgentChatLoop::CloseTrajectorySession( const std::string& status )
		{
			if( !mRecorder || !mSessionEmitted ) return;

			// Durable document snapshots, session_end path -- see
			// SetDocumentSnapshotProvider.  BEFORE the summary, for ANY
			// close status (including "app_quit" -- the summary right after
			// this carries that status), capture one final snapshot --
			// UNLESS the head has not moved since the last snapshot already
			// written this trace (the head_bump policy usually already
			// covers it; this dedupe just avoids writing an identical copy
			// on every ordinary close).  AGENT RPC THREAD DISCIPLINE: see
			// the provider setter's doc.  Reset()/SetProvider() can reach
			// here from the MAIN thread while a controller-owned render
			// still holds the scene -- the provider then BLOCKS until the
			// render releases (matching ReadAgentSceneSnapshot's documented
			// try-lock-is-wrong-here rationale).  Accepted, not a bug: a
			// close-time snapshot is worth a brief stall.
			if( mDocumentSnapshotProvider ) {
				std::string text;
				uint64_t    uuid = 0;
				uint64_t    revision = 0;
				if( mDocumentSnapshotProvider( text, uuid, revision ) &&
				    ( !mHasLastSnapshotVersion ||
				      mLastSnapshotUuid != uuid || mLastSnapshotRevision != revision ) )
					WriteDocumentSnapshotRecord( "session_end", text, uuid, revision );
			}

			mRecorder->EmitSummary( status );
			mSessionEmitted = false;
			// Roll to a fresh trace id on the SAME sink so the next recorded
			// action starts a distinct session (the GUI additionally rotates
			// to a new FILE on a new chat -- see the driver wiring).
			if( mTrajectorySink ) {
				ChatTrajectoryConfig cfg = mTrajectoryConfig;
				cfg.traceId.clear();
				mRecorder.reset( new ChatTrajectoryRecorder( mTrajectorySink, cfg ) );
			}

			// A fresh trace has no prior snapshot to compare against or
			// decimate by -- see the write-policy fields' doc.
			mHasLastSnapshotVersion = false;
			mLastSnapshotUuid = 0;
			mLastSnapshotRevision = 0;
			mLastSnapshotDocumentBytes = 0;
			mSnapshotAdvanceCount = 0;
		}

		void AgentChatLoop::SetTrajectorySink(
			std::function<void(const std::string&)> sink,
			const ChatTrajectoryConfig& config )
		{
			// Replacing an active session closes it with a "replaced" summary
			// so no rollup is lost.
			if( mRecorder && mSessionEmitted )
				mRecorder->EmitSummary( "replaced" );

			mSessionEmitted = false;
			mTrajectorySink = sink;
			mTrajectoryConfig = config;
			mTrajectoryClock = config.clock;   // "" -> the recorder/loop use a real clock

			if( sink ) {
				mRecorder.reset( new ChatTrajectoryRecorder( sink, config ) );
			}
			else {
				// An empty sink DETACHES recording (every hook becomes a no-op).
				mRecorder.reset();
				mTrajectorySink = std::function<void(const std::string&)>();
			}

			// Durable document snapshots: a replaced or detached sink starts
			// a fresh trace with no prior snapshot to compare against or
			// decimate by -- see the write-policy fields' doc.  (Note: the
			// "replaced" summary above -- unlike CloseTrajectorySession's
			// close -- does NOT itself write a session_end snapshot; that
			// hook is scoped to Reset/SetProvider/FinishTrajectory closes.
			// Deliberately so: on the replace path (e.g. a successor scene's
			// startTrajectory calling in while this session is still live),
			// mDocumentSnapshotProvider may ALREADY resolve to the NEW
			// scene's bridge by the time we get here, so a snapshot taken
			// now could attribute the successor's document to the closing
			// trace -- worse than no snapshot.  Every path that CAN
			// coherently snapshot (Reset/SetProvider/FinishTrajectory) goes
			// through CloseTrajectorySession first, while the provider still
			// unambiguously names the trace being closed.)
			mHasLastSnapshotVersion = false;
			mLastSnapshotUuid = 0;
			mLastSnapshotRevision = 0;
			mLastSnapshotDocumentBytes = 0;
			mSnapshotAdvanceCount = 0;
		}

		void AgentChatLoop::SetDocumentSnapshotProvider(
			std::function<bool( std::string& outText, uint64_t& outUuid, uint64_t& outRevision )> provider )
		{
			mDocumentSnapshotProvider = provider;
		}

		void AgentChatLoop::MaybeEmitHeadBumpSnapshot( uint64_t uuid, uint64_t revision )
		{
			if( !mRecorder || !mDocumentSnapshotProvider ) return;
			// The head did not advance past the last WRITTEN snapshot --
			// nothing new to save.  Covers both "this tool call did not
			// mutate" (uuid/revision unchanged) and "we already snapshotted
			// this exact head" (a prior call in the same turn already fired).
			if( mHasLastSnapshotVersion &&
			    mLastSnapshotUuid == uuid && mLastSnapshotRevision == revision )
				return;

			// Decimation: once a WRITTEN snapshot's document met or exceeded
			// kDocumentSnapshotDecimationBytes, only every
			// kDocumentSnapshotDecimationStride-th advance actually
			// snapshots.  The FIRST advance of a trace is exempt --
			// mHasLastSnapshotVersion is false, so mLastSnapshotDocumentBytes
			// is still its zero-init default and `decimating` below is
			// false -- it always fires.
			++mSnapshotAdvanceCount;
			const bool decimating = mLastSnapshotDocumentBytes >= kDocumentSnapshotDecimationBytes;
			if( decimating && mSnapshotAdvanceCount < kDocumentSnapshotDecimationStride )
				return;

			std::string docText;
			uint64_t    docUuid = 0;
			uint64_t    docRevision = 0;
			if( mDocumentSnapshotProvider( docText, docUuid, docRevision ) )
				WriteDocumentSnapshotRecord( "head_bump", docText, docUuid, docRevision );
			// NOTE: mSnapshotAdvanceCount is intentionally NOT reset here --
			// see WriteDocumentSnapshotRecord.  If the provider returned
			// false above, the stride-th advance is consumed with nothing
			// written, and resetting here would silently extend the
			// decimation window; leaving the counter armed means the very
			// next advancing call retries immediately.
		}

		void AgentChatLoop::WriteDocumentSnapshotRecord( const std::string& reason,
			const std::string& text, uint64_t uuid, uint64_t revision )
		{
			EnsureSessionRecordEmitted();
			TrajectoryDocumentSnapshotRecord rec;
			rec.reason = reason;
			rec.headVersionUuid = uuid;
			rec.headVersionRevision = revision;
			rec.documentText = text;
			rec.documentBytes = static_cast<long long>( text.size() );
			mRecorder->EmitDocumentSnapshot( rec );

			mHasLastSnapshotVersion = true;
			mLastSnapshotUuid = uuid;
			mLastSnapshotRevision = revision;
			mLastSnapshotDocumentBytes = rec.documentBytes;
			// Reset ONLY on a successful write -- see the field's doc.  A
			// provider failure at the stride boundary must NOT consume the
			// decimation window (see MaybeEmitHeadBumpSnapshot).
			mSnapshotAdvanceCount = 0;
		}

		void AgentChatLoop::RecordHttpRound(
			const ChatHttpRequest& request, long httpStatus,
			const std::string& rawBody, int64_t elapsedMs, int attempt, int retryOf )
		{
			if( !mRecorder ) return;
			EnsureSessionRecordEmitted();

			// Parse the disposition for finish reasons + error type (a second,
			// independent parse from HandleResponse's -- keeps the two hooks
			// cleanly separated; response bodies are small).
			ChatParsedResponse pr = mCodec->ParseResponse( httpStatus, rawBody );
			ChatUsage usage = mCodec->ParseUsage( rawBody );

			TrajectoryLlmRecord rec;
			rec.requestModel = mModelId;
			rec.responseModel = ExtractResponseModel( rawBody );
			rec.requestParamsJson = ExtractRequestParams( request.body );
			// BELT: strip auth headers by name before the record is built.
			rec.requestHeadersJson = HeadersToJson( StripAuthHeaders( request ).headers );
			rec.httpStatus = httpStatus;
			rec.latencyMs = elapsedMs;
			rec.finishReasons = FinishReasonsForStep( pr.step );
			rec.inputTokens = usage.inputTokens;
			rec.outputTokens = usage.outputTokens;
			rec.cacheReadInputTokens = usage.cacheReadInputTokens;
			// The reasoning/visible SPLIT, not just the total: outputTokens is
			// the total billed generation on every provider, so without this
			// field the split is unrecoverable downstream -- and on the
			// providers whose output counter already includes reasoning
			// (Anthropic, OpenAI) parsing it would otherwise be write-only.
			rec.reasoningOutputTokens = usage.reasoningOutputTokens;
			rec.reasoningClamped = usage.reasoningClamped;
			// The provider's PRE-CLAMP count, so a clamped record keeps the
			// evidence of what it clamped away (the clamp is a normalization;
			// the discarded claim is the diagnostic).  Serialized only when the
			// clamp flag is set -- it is identical to the field above otherwise.
			rec.reasoningOutputTokensReported = usage.reasoningOutputTokensReported;
			if( pr.step.kind == ChatStepResult::Kind::ProviderError )
				rec.errorType = ErrorKindToString( pr.step.errorKind );
			rec.attempt = attempt;
			rec.retryOf = retryOf;
			rec.responseBody = rawBody;
			mRecorder->EmitLlm( rec );
		}

		void AgentChatLoop::RecordHttpRound(
			long httpStatus, const std::string& rawBody, int64_t elapsedMs,
			int attempt, int retryOf )
		{
			if( !mRecorder ) return;
			RecordHttpRound( mLastRequest, httpStatus, rawBody, elapsedMs, attempt, retryOf );
		}

		void AgentChatLoop::RecordAuxiliaryHttpRound(
			const std::string& purpose, const std::string& url,
			const std::string& requestBodySansAuth,
			long httpStatus, const std::string& responseBody, int64_t elapsedMs )
		{
			if( !mRecorder ) return;
			EnsureSessionRecordEmitted();

			TrajectoryLlmRecord rec;
			rec.purpose = purpose;
			// Provider-agnostic best-effort model sniff (a raw JSON parse
			// checking "model"/"modelVersion" -- no mCodec involved, since
			// the auxiliary round's provider need not be this loop's).
			rec.requestModel = ExtractResponseModel( requestBodySansAuth );
			rec.responseModel = ExtractResponseModel( responseBody );
			// Reuse the same "strip the big arrays" helper the main path
			// uses (also provider-agnostic), then fold in the URL -- the
			// ONE piece of forensic context this call carries that the main
			// `llm` record has no field for (e.g. it is what shows which
			// model a Gemini-shaped path-embedded-model URL actually hit).
			JsonValue params;
			std::string perr;
			std::string paramsJson = ExtractRequestParams( requestBodySansAuth );
			if( !JsonParse( paramsJson, params, perr ) || !params.isObject() )
				params = JsonValue::MakeObject();
			params.set( "url", JsonValue::MakeString( url ) );
			rec.requestParamsJson = JsonSerialize( params );
			// No headers parameter exists on this call BY DESIGN -- the
			// driver never hands this loop any header list to strip, so
			// there is nothing to carry (and nothing that could leak).
			rec.requestHeadersJson = "{}";
			rec.httpStatus = httpStatus;
			rec.latencyMs = elapsedMs;
			// Usage/finish-reasons stay at their documented "absent"
			// defaults (-1 / empty) -- this loop's mCodec parses ONE
			// provider's wire shape, and an auxiliary round's provider need
			// not match it; a wrong-codec guess would look authoritative
			// and be silently misleading.  The verbatim response body below
			// is the honest replacement: full forensic detail, no guess.
			rec.attempt = 1;
			rec.retryOf = -1;
			rec.responseBody = responseBody;
			mRecorder->EmitLlm( rec );
		}

		void AgentChatLoop::FinishTrajectory( const std::string& status )
		{
			CloseTrajectorySession( status );
		}

		void AgentChatLoop::RecordHistoryEdit( const std::string& reason, long long beforeBytes,
		                                       long long afterBytes, int entryIndex,
		                                       const std::string& text )
		{
			if( !mRecorder ) return;
			EnsureSessionRecordEmitted();   // keep the `session` record leading, like RecordHttpRound
			TrajectoryHistoryEditRecord rec;
			rec.entryIndex  = entryIndex;
			rec.beforeBytes = beforeBytes;
			rec.afterBytes  = afterBytes;
			rec.reason      = reason;
			rec.text        = text;
			mRecorder->EmitHistoryEdit( rec );
		}
	}
}
