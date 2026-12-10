# 92 — External harness surface: RISE as a first-class local MCP server

Status: **DESIGN (2026-12-10)**. Owner-approved, all phases. No code yet.
Owner decision (2026-12-10): stop growing RISE's in-app agent harness (provider
codecs, chat loop, staged-build protocol, prompt builders). Expose RISE instead so
that any local harness (Claude Code, Codex CLI, Gemini CLI) drives the running
binary over MCP with its own model and quota.

Phase 1 (S1–S10) makes RISE a first-class MCP server for local harnesses; Phase 2
(S11–S12) freezes the in-app harness and repoints measurement. Slices are ordered,
each ships and is reviewed alone; §7 is the dependency graph. Windows/Qt is
unmaintained: no Qt parity is designed.

---

## 1. Ground truth (verified at `af43c0817`; corrections to the brief marked ✱)

Probed against the prebuilt `bin/rise --agent-stdio --mcp` and read from source;
byte counts are `json.dumps` of each tool object.

| # | Fact | Evidence |
|---|---|---|
| F1 | `tools/list` = **173,804 B across 54 tools** (the response line is 172 KB, ≈43k tokens). Descriptions are 103.6 KB and inputSchemas 70.2 KB. | Probe, `shapes.RISEscene`. |
| F2 ✱ | `render` is 24.9 KB, but its **description is 4.4 KB**. The other **20.4 KB is inputSchema property text** across 15 properties. Next largest: compare_to_reference 8.4K, make_fabric 7.0K, file_build_plan 6.7K, insert_geometry_scaffold 6.2K, add_wetness 6.1K, light_scene 5.4K. | Probe. |
| F3 ✱ | **The staged-build compulsion is live on every MCP surface.** On `scenes/Templates/empty_starter.RISEscene`, `insert_chunk{sphere_geometry}` under `--agent-autonomy=commit` is *refused*, with "no build plan has been filed … call file_build_plan first". The process default is on (`AgentSession::SetBuildPlanGateDefaultEnabled`). An MCP session **can never leave BUILDING**, because only `NoteFinalAnswer` flips the mode and nothing on the wire calls it (see `AgentSession::AgentSessionMode`'s doc, "CANNOT FLIP: the MCP surfaces"). `AgentMcpAdapterTest` opts out of the gate in `main()`, so this path has no test. | Probe and source. |
| F4 ✱ | With **no scene argument, a headless MCP server cannot author anything**. `insert_chunk` returns "no session loaded" and there is no `new_scene` verb. | Probe. |
| F5 ✱ | **Image results carry ≈47 KB of base64 as text** on top of the image block. This holds for both `render{imageMaxEdge:256}` (53 KB text block) and `read_image` (47.5 KB). The image itself costs about 90 tokens. The text copy costs tens of thousands, against Claude Code's `MAX_MCP_OUTPUT_TOKENS` cap (25k by default). | Probe; `AgentMcpAdapter::HandleLine`'s `ChatToolResultCarriesImage` branch. |
| F6 | MCP descriptions are **not shared with the in-app harness**. The in-app loop renders its own hand-synced table (`kToolDefs` in `AgentChatCodecs.cpp`), and `AgentMcpAdapter.cpp`'s `BuildToolsList` serves MCP only. The diet therefore cannot change the in-app path. | Source. |
| F7 | `initialize` answers `2025-03-26` even when a client asks for `2025-06-18`. It returns no `instructions`, and its capabilities are `{tools:{}}`. ✱ The adapter header says "2025-03-26 dropped batching". In fact 2025-03-26 *added* JSON-RPC batching and 2025-06-18 removed it, so a strict 2025-03-26 client may batch and get rejected. | Probe; `kProtocolVersion`. |
| F8 | The HTTP server answers a notification with **200 + `{}`** (Streamable HTTP requires 202 with no body). GET returns 405, which is legal. There is no `Mcp-Session-Id` and no `MCP-Protocol-Version` check. It closes every connection, runs a serial accept loop, and rate-limits mutating calls to 60/min. | `AgentLoopbackHttpServer.cpp` (`Serve`, `CheckAndConsumeMutatingRateLimit`). |
| F9 ✱ | **The GUI endpoint lives per scene, not per app.** `ChatViewModel.sceneClosed()` calls `stopExternalHosting()`, a new scene gets a fresh bridge with no server, and both port and token change on every toggle. The hosted session is `External` plus `Propose`, with a private image cache and the label `"external-mcp"`. | `RISEViewportBridge.mm` `-startAgentHostedServerWithLabel:`; `ChatViewModel.swift`. |
| F10 ✱ | **`read_viewport` is not gated by authority.** The hosted External session can already read the user's live viewport pixels, because it is attached to the controller and `read_viewport` is on `IsReadSafeVerb`. Only the *render image cache* is isolated. | `AgentSession::ReadViewport`; `AgentImageCache` doc. |
| F11 ✱ | **The release DMG ships no `rise` CLI.** `Contents/MacOS` holds `RISE-GUI`, `rise-sim` and `rise-cache-import`. A `rise` Xcode target exists but is not embedded. | `scripts/create_macos_release.sh`; pbxproj "Embed rise-sim worker". |
| F12 | A proven out-of-process job pattern already exists. `SimulationBakeManager` runs workers on the scene **file**, tracks them by pid plus `ProcessStartStamp` plus a writer lock, and survives app quit. `SimulationProcess.h` provides `SpawnDetachedProcess`, `ProcessAlive`, `InterruptProcess` and `AdvisoryFileLock` (0600 files, 0700 dirs, symlinks refused). | Source. |
| F13 | `SceneEditController::RequestSave` (whole-Document atomic save with the `FileIdentity` external-modification guard) and `SubmitProductionRenderSync` already exist. There is **no save verb**. Agent `render` is capped at `kAgentSurfaceMaxRenderEdge` = 256 and `kAgentSurfaceMaxSamples` = 16 (probe: a 4000² request returned 256², `resolutionCapped:true`). `render_wait` clamps `timeoutMs` to 60 s, which is the same as common client tool timeouts. | Source and probe. |
| F14 | Skills: `skills/agent/*.md` holds 9 files totalling 371 KB, and the largest is 77 KB (`object-modeling-recipes`). The resolution order is `$RISE_SKILLS_PATH` → `$RISE_MEDIA_PATH/skills/agent/` → `./skills/agent/` (`SkillsRoot` in `AgentSession.cpp`). The GUI bundles the whole `skills/` folder and sets `RISE_SKILLS_PATH` (`RISEApp.swift`). `docs/skills/` is the separate contributor set. | Source. |
| F15 ✱ | `set_render_anchor` is **not** staged-protocol. It is the doc-90 ratchet, it works without a build plan, and once an anchor is set, image renders come back as anchor-over-current composites. The "light-object delete-ban" ✱ is the **compose-phase** remove refusal (build protocol, inert in REFINING), and lights are *exempt* from it (`976b0a044`). | Tool text; git log. |
| F16 | `compare_to_reference` accepts only **host-registered** reference names (`AgentSession::SetReferenceImages`). No external client can register one, so the tool is 8.4 KB of dead weight for them. | Tool text. |
| F17 | The six provider verbs (imagine_scene, build_element, light_scene, populate_scene, environment_scene, frame_scene) depend on `SetTextCompleter` / `SetImageGenerator`. Neither is installed on any headless or hosted-external session. | Source. |

## 2. Prior decisions this doc builds on, or reverses (read before reviewing)

- **Secure-MCP S1–S6** (`a3faa469a`…`69c6e522e`, plus 5c `ee39b7bf7`): the adapter,
  read-default autonomy, loopback HTTP with bearer token and Host/Origin checks,
  propose/approve staging, and the limits (queue cap, deadlines, rate limit). These
  all stay. **Decision S2, "annotate, don't hide"** (refused tools stay listed with a
  note) is refined here. *Annotate* what the operator can unlock. *Hide* what this
  session class can never route. The existing "advertised ⇒ routable" pin becomes
  "advertised ⇔ routable for this session" (S3).
- **Shared undo U1/U2** (`b6cae6dfe`, `b96e11d55` and fix rounds): agent commits made
  through `SceneEditController::ApplyAgent*` are first-class undo steps. Full control
  (S7) relies on this unchanged.
- **Doc 50 §2.4 "v1 single-writer: an external agent is propose-only"** and
  **AI_SECURITY_MODEL §4.1(4)/§5.1(3)** (Save-As only through the OS dialog; overwrite
  is always-confirm). **Reversed in part, deliberately** (§3.4). The owner accepted
  this security expansion. S7 and S8 keep it proportionate.
- **MCP_TOOL_SURFACE.md** already sketches `save_scene` with an expected-document
  precondition, `export_image`, resources and annotations. S1, S4 and S8 implement
  the useful subset. `ProjectRootJail` (unbuilt) gets its *write* half in S8.
- **Doc 79 §1**: context volume, not knowledge, limits construction richness
  (60 KB of skills in context roughly halved SDF parts). A 174 KB `tools/list` is the
  same failure at the harness level, which motivates S3.
- **Doc 91**: context lifetimes are now the *harness's* job. RISE's lever is result
  size at the source, so S1 removes the base64 copy and S3 sections the skill reads.
- **Arc 83 BUILDING/REFINING** (`8d8064f5d`): "compulsion belongs to the first build".
  External sessions are pinned to REFINING (S2). The harness owns its own planning.
- **Measured 2026-08-19**: models pull only 1–2 skills. Guidance moved out of
  descriptions is invisible unless something pulls it, which is the main risk in S3.

## 3. Cross-cutting decisions

### 3.1 Session classes (one predicate drives visibility, defaults and limits)

`McpSessionClass` ∈ {`InProcess` (tests and in-app; today's behaviour), `Headless`
(`rise mcp --scene`, `--agent-stdio --mcp`, `--agent-http`), `GuiReview`, `GuiFull`}.
`AgentMcpAdapter` is constructed with this class. Tool visibility (S3), session mode
(S2), rate limits (S5) and the instructions text (S1) all read the class. Nothing
on the wire can change it.

### 3.2 Posture matrix

| | Headless (`rise mcp --scene`) | GUI · Review | GUI · Full control |
|---|---|---|---|
| Authority / autonomy | Owner / Commit (launching it is the operator grant; `--read-only` opts out). `--agent-stdio --mcp` keeps its Read default. | External / Propose (today's 5c) | Owner / Commit, harness-labelled |
| Session mode | REFINING (pinned) | REFINING | REFINING |
| Mutations | commit; `revert_to_revision` to back out | stage → human approves | commit through controller → shared undo + activity feed |
| `resolve_proposal` / `list_proposals` | hidden / hidden | hidden / shown | hidden / hidden |
| `save_scene` | in place + `copyTo` (jailed) | hidden | in place + `copyTo` (jailed); never re-roots the window |
| Render jobs | yes (jailed output) | hidden | yes (jailed output) |
| `read_viewport` | `no_controller` | yes | yes |
| HTTP mutating rate limit | n/a (stdio) | 60/min (queue-flood guard) | 600/min |

**Retained in every class (renderer and authoring policy, not harness policy):**
the `ambient_light` ban; the zero-area-light confirmation (one refusal, then the
same call lands); the frozen-chunk and deprecated-parameter bans; the rasterizer
allowlist; `>` command directives refused in validate/insert; the 256 px / 16 spp
preview caps on `render`; no shell, no general file read/write tool, no
`load_scene` in the GUI (the user owns which scene is open); a private image cache
per session.

The compose-phase delete ban does not apply: it is build-protocol, inert in
REFINING, and exempts lights anyway (F15).

### 3.3 Long renders: job model, not progress notifications

Production renders become jobs: `render_job_start` / `_status` / `_wait` / `_cancel`,
with `_wait` bounded at 25 s. The reasons:

1. Client tool-call ceilings vary and are often near 60 s: Codex's per-server
   `tool_timeout_sec` defaults to 60, the MCP TypeScript SDK's default request
   timeout is 60 s, Claude Code reads `MCP_TOOL_TIMEOUT`; "reset timeout on
   progress" support is not uniform.
2. The HTTP server is serial (S5): a synchronous 10-minute render would block every
   other call, including a second harness and `ping`.
3. A job survives harness restarts, context compaction and `/clear`.
4. The surface already teaches this shape (`sim_bake` / `sim_status` / `sim_wait`),
   and MCP 2025-11-25 "tasks" is the protocol-native successor job ids can map onto.

Progress notifications: none in v1.

### 3.4 Filesystem and path policy (the security expansion, stated)

The new write capability is that a same-user local process holding the token can
commit edits, overwrite *the open scene's own file* and create new files *under the
project root* without per-edit approval. Before this, it could only propose. Bounds:

- Writes go only through `ProjectRootJail`. The root is the open scene's directory,
  or the `--root` / cwd of a headless `rise mcp`. Paths are relative, resolved one
  component at a time with `openat(O_NOFOLLOW)`, and created `O_EXCL`. Extensions
  are allowlisted (`.RISEscene`; `.png/.exr/.hdr/.tif`).
- **No overwrite** except (a) the open scene's own path via `save_scene{}` and (b)
  files this job family created in this session.
- The first in-place harness save of each session keeps the pre-session bytes as
  `<scene>.harness-bak`. That makes the one irreversible operation reversible.
- Chunk-embedded *read* paths (texture, mesh and HDRI filenames) still resolve
  through `MediaPathLocator`, unjailed. This is an accepted residual: reads only,
  and the pixels come back only through renders. The read half of the jail stays
  on the ROADMAP §3.1 row.

### 3.5 Threat model (loopback HTTP, proportionate)

- **Network.** The server binds only `127.0.0.1`. The Host check (loopback names
  only) and the Origin check (absent, or loopback) already exist; both block DNS
  rebinding. The server **never emits CORS headers and never answers `OPTIONS`**, so
  a web page cannot send `Authorization` cross-origin (preflight fails). A "simple"
  POST without the token gets 401.
- **A malicious web page** can neither learn nor attach the token; rebinding fails
  on Host *and* Origin *and* token.
- **Other local users** can reach the port but not the token. It lives in a 0600
  file under a 0700 directory (§S6) and in the GUI's memory. It never appears in
  argv, environment, logs or the file log (existing rule).
- **Same-user processes** can read the token. This is accepted: they can already
  read and write the scene file and drive the GUI. The *new* exposure is the
  commit-and-save capability above. It is visible (pill plus activity feed),
  revocable in one click, jailed, undoable, and has no shell.
- **Prompt injection through the harness** (hostile comments in scene text) is
  bounded by the same jail, no-overwrite and no-shell rules. Every edit is undoable
  and attributed.
- **Pid reuse or stale records** are handled by pid plus `ProcessStartStamp` plus a
  held `AdvisoryFileLock` (§S6), the same triple that `SimulationBakeManager` trusts.
- **Session ids** (S5) are CSPRNG values used for correlation only, never for
  authentication (AI_SECURITY_MODEL §8.1.4).

---

## 4. Phase 1 slices

Each slice gates on the suites in its Tests line only (`build-test/<Name>`, never
the full suite); red-proofs run in an isolated worktree; new `src/Library` files
update the three build lists (`BuildParityTest`).

### S1 — Wire hygiene: no duplicate base64, protocol negotiation, `instructions`, annotations

- **Goal.** Remove the largest per-call cost and make the handshake honest and
  modern without changing any verb.
- **Files and symbols.**
  - `AgentMcpAdapter.cpp`: the `ChatToolResultCarriesImage` branch of
    `AgentMcpAdapter::HandleLine`, `kProtocolVersion` → `kSupportedProtocolVersions`,
    the `initialize` arm, `MakeTool` (+annotations), and a new `BuildInstructions(McpSessionClass)`.
  - `AgentMcpAdapter.h`: header doc (fix the batching history) and a constructor
    `McpSessionClass` parameter, defaulting to `InProcess`.
  - `commandconsole.cpp`: `RunAgentMcpStdio` / `RunAgentHttp` pass `Headless`.
- **Behaviour.**
  - **Image results.** The text block carries the result JSON with `png_base64`
    replaced by `"png_base64":"<omitted: see image block>"`. `byteLength`, `width`
    and `height` are kept. MCP results only: the in-app path never passes through
    this adapter (F6).
  - **Protocol negotiation.** Echo the client's version if it is in {`2025-06-18`,
    `2025-03-26`}. Otherwise answer `2025-06-18`. For the 2025-03-26 compat version,
    accept batch arrays (map each element; drop notification entries). Echoing
    `2025-11-25` is added only after a written checklist pass against that
    revision's server MUSTs, recorded in the commit.
  - **Instructions.** `instructions` is ≤1,200 bytes (test-gated): what RISE is; the
    edit loop (read_document → insert_chunks/propose_patch with `baseHeadVersion` →
    `render{imageMaxEdge}`); "skills are pulled with read_skill"; this class's
    posture (review vs commit); caps, save and render-job pointers.
  - **Annotations** on every tool: `readOnlyHint` = `IsReadSafeVerb(name)` ("read"
    = touches neither document nor filesystem); `destructiveHint` for
    remove_chunk(s), revert_to_revision and save_scene; `idempotentHint` for read
    verbs and save_scene; `openWorldHint:false` everywhere.
  - **Trace.** `RISE_MCP_TRACE=1` logs each `initialize`'s
    `protocolVersion/clientInfo/capabilities` to stderr (to GlobalLog in the GUI),
    never headers. This gives ground truth for what Claude Code, Codex and Gemini
    actually send. The S10 matrix records it.
- **Tests.** `AgentMcpAdapterTest`: no base64 run longer than 64 chars in the image
  text block; the version echo table (unknown → `2025-06-18`); a batch under
  2025-03-26; the instructions byte cap; every tool carries `annotations` with
  `readOnlyHint == IsReadSafeVerb` (parity loop).
  `AgentCrossPlatformTransportJourneyTest`: its image expectations.
- **Red-proof.** Restore the raw `TextBlock(JsonSerialize(innerResult))`; the
  base64-length check fails. Map `readOnlyHint` to `true` for `insert_chunk`; the
  parity loop fails.
- **Risks.** A client that decodes `png_base64` from the text instead of the image
  block breaks; no known consumer does. Older clients that require `2025-03-26` are
  still served.
- **Try it.** `claude mcp add rise-dev -- $PWD/bin/rise --agent-stdio --mcp --agent-autonomy=commit $PWD/scenes/Tests/Geometry/shapes.RISEscene` (with `-e RISE_MEDIA_PATH=$PWD/`).
  Ask it to "render with imageMaxEdge 256". The result fits easily under the output
  cap, and the server instructions appear in the session.

### S2 — External sessions start REFINING (staged-build compulsion off for harnesses)

- **Goal.** Harnesses author from an empty starter without `file_build_plan` (F3).
  The in-app path is unchanged.
- **Files and symbols.** `AgentSession`: a `LoadFromFile` overload taking a pinned
  `AgentSessionMode`, mirroring `WrapJobWithSessionMode` (whose doc is rewritten:
  product callers now exist). `commandconsole.cpp`: `RunAgentMcpStdio` /
  `RunAgentHttp` pin `Refining`; raw `--agent-stdio` (JSON-RPC) is unchanged.
  `RISEViewportBridge.mm` `-startAgentHostedServerWithLabel:` switches to
  `WrapJobWithSessionMode(…, Refining, External)`.
- **Behaviour.** In REFINING every `RefuseForPhase_` arm and the build-plan gate are
  inert (existing semantics). The process gate default stays on for in-app sessions.
  `StartedEmpty()` still reports the truth.
- **Tests.** `AgentMcpAdapterTest`: a new block that does **not** opt out of the
  gate loads `empty_starter` through the headless MCP factory and inserts a
  `sphere_geometry` that applies. `AgentCliStdioSuiteTest` for the CLI paths.
  `AgentChunkCrudTest`'s G2 block unchanged (the in-app gate is still armed).
- **Red-proof.** Drop the pin. The new block's insert is refused with the
  `file_build_plan` text.
- **Risks.** External sessions lose the build discipline. That is intended: the
  harness plans with its own model (and subagents). An optional `prompts` entry in
  S4 offers the clean-room recipe as guidance, not compulsion.
- **Try it.** Register S1's `rise-dev` command on a copy of
  `scenes/Templates/empty_starter.RISEscene`. In Claude Code: "add a red sphere on a
  ground plane and render it". It lands first try, with no `file_build_plan`.

### S3 — `tools/list` diet: advertised ⇔ routable, description budget, sectioned guides

- **Goal.** Cut 173.8 KB to **≤ 48,000 B** for `GuiFull` and `Headless` (≈12k tokens,
  −72%), including the tools S8 and S9 add later. In-app is untouched (F6).
- **Files and symbols.** `AgentMcpAdapter.cpp`: `IsKnownToolName` →
  `IsRoutableTool(name, McpSessionClass, const AgentSession*)`, used by both
  `BuildToolsList` and the `tools/call` unknown-name check; per-tool description
  rewrites; render's schema props. `AgentSession::ReadSkill(name, section)`
  (additive; `section` matches a `##` heading slug) plus a `tool:` namespace served
  from a new `skills/tools/<verb>.md` directory (sibling of `SkillsRoot()`).
  `AgentRpc.cpp`: the `read_skill` param.
- **Visibility rules.**
  - **Provider verbs** (F17): hidden without a completer/image generator, so always
    in the external classes (−23.7 KB).
  - **Staged-protocol verbs** `file_build_plan`, `finish_element`, `reopen_element`,
    `place_element`: hidden in external classes (−12.7 KB).
  - **`compare_to_reference`**: hidden unless references are registered (−8.4 KB).
  - **Proposals.** `resolve_proposal` hidden in every external class;
    `list_proposals` shown only in `GuiReview`.
  - **Async preview family** (`render_status`/`render_wait`/`render_cancel` and
    render's `async` property): hidden in external classes; S9's jobs cover long
    renders.
  - **Kept:** `set_render_anchor` (generic, F15) and all `sim_*`.
- **Budget rules.** Description ≤ 600 chars; each property description ≤ 200
  chars; at most three named exceptions, each with a comment giving the measured
  reason. Descriptions keep the *error-preventing* gotchas tests pin today (paired
  width/height, the `baseHeadVersion` conflict protocol). Explanatory prose moves
  to `skills/tools/<verb>.md`; each description ends "More:
  read_skill{name:"tool:<verb>"}". The in-app skill index scans `skills/agent/`
  only, so in-app prompts do not change.
- **Tests.** `AgentMcpAdapterTest`: a byte gate per class; per-tool caps; every
  advertised tool routes and every hidden one answers -32601; the existing gotcha
  spot checks are retargeted, not deleted. `AgentAutonomyPolicyTest`: note counts
  under Read/Propose recomputed. `AgentSkillsTest`: `section`, the `tool:`
  namespace, traversal rejection for `tool:../x`. `AbiAndCodeInvariantsTest`: the
  verb-parity scan for the new routing function.
- **Red-proof.** Re-add `light_scene` to `Headless`: the routable-parity check and
  the byte gate fail. Pad render's `zoom` description to 400 chars: the
  per-property cap fails.
- **Risks.** The pull-rate finding (§2) means moved prose is effectively gone for
  most models. Mitigations: refusal messages already name the fix; S12's
  before/after error rate on the owner's test prompts; anything that causes a
  repeat error moves back into the description.
- **Measured target** (the commit records actuals): baseline 173,804 → after hiding
  124,041 (38 tools) → mechanical 600/200 cap ≈55,200 → **hand-edited ≤48,000
  including the S8/S9 tools**.
- **Try it.** In Claude Code, `/mcp` shows rise with ~40 tools. In a fresh session,
  `/context` shows MCP tools at about a quarter of before.

### S4 — Resources and prompts

- **Goal.** Skills and tool guides become attachable context in harnesses that
  support resources, without making them the only path.
- **Files and symbols.** `AgentMcpAdapter.cpp`: `resources/list`,
  `resources/read`, `prompts/list` and `prompts/get` arms; capabilities become
  `{tools:{}, resources:{}, prompts:{}}` (no subscribe or listChanged in v1). Data
  comes from the `AgentSession::ReadSkill` index.
- **Behaviour.**
  - **Resources:** `rise://skills/<name>` (text/markdown), `rise://tools/<verb>`,
    and `rise://scene/document` (current CST text, the same bytes as
    `read_document`; headVersion stays tool-only because edits need it).
  - **Prompts:** `rise_build_scene{description}` expands to a short message naming
    skills to pull and the clean-room recipe (build each element in a fresh
    subagent at local frame, base at origin, `<element>_` prefixes; doc 79 §2.1).
    `rise_review_render{}` is a critique-then-fix loop over `render{imageMaxEdge}`
    and `read_viewport`.
  - **Fallback.** `read_skill` stays the guaranteed path, because not every harness
    lets the *model* read resources.
- **Tests.** `AgentMcpAdapterTest`: list and read every skill; unknown URI →
  -32602; traversal URI (`rise://skills/..%2Fx`) rejected; prompt arguments
  validated. `AgentSkillsTest`: resources/list equals the read_skill index.
- **Red-proof.** Bypass `IsSafeSkillName` in the resource arm; the traversal case
  fails.
- **Risks.** Low. If a harness auto-attaches every resource, that is a context bomb.
  None of the three do this, and S10 checks.
- **Try it.** Claude Code: type `@rise:` to attach `skills/lighting-recipes`, or run
  `/mcp__rise__rise_build_scene "a lighthouse at dusk"`.

### S5 — HTTP transport fitness and per-client sessions

- **Goal.** Make the loopback server compliant with Streamable HTTP, give each
  connecting client its own session (and attribution label), and bound
  long-blocking calls.
- **Files and symbols.**
  - `AgentLoopbackHttpServer.h/.cpp`:
    - a new `IMcpSessionHost` interface, with
      `CreateAdapter(clientName) → unique_ptr<AgentMcpAdapter>` and `OnSessionClosed`;
    - a session map in place of the single borrowed `mAdapter`. The single-adapter
      constructor is kept for headless `--agent-http`, which stays sessionless.
  - `IsMutatingMcpToolCall` / `CheckAndConsumeMutatingRateLimit`: the limit becomes
    per session class.
  - `AgentRpc.cpp`: when the adapter is MCP-classed, the `render_wait` / `sim_wait`
    clamp becomes 25 s.
- **Behaviour.**
  - Notifications return **202, no body**.
  - `initialize` responses carry a CSPRNG `Mcp-Session-Id`. A later request without
    it → 400; an unknown or expired id → 404 (the spec has the client
    re-initialize); `DELETE` closes the session; cap 4, LRU-evicted, 30-minute idle
    expiry.
  - An `MCP-Protocol-Version` header naming an unsupported version → 400; absent
    falls back to the negotiated version.
  - GET stays 405 (no SSE stream in v1). No `OPTIONS` or CORS.
  - **The serial loop and `Connection: close` are kept.** Loopback connect cost is
    negligible, and serialization is what keeps the single-threaded
    adapter/session contract true across sessions. What actually breaks is a long
    synchronous call starving everyone else. That is bounded by the preview caps
    (F13), the 25 s waits and S9's jobs.
- **Concurrency with GUI edits.** Unchanged in kind: every mutation takes
  `SceneEditController::mMutex` through `ApplyAgent*`; an open gesture transaction
  refuses with `retriable:true`; `baseHeadVersion` conflicts force a rebase.
- **Tests.** `AgentLoopbackHttpTest`: 202 on notifications; the session-id
  lifecycle (missing → 400, unknown → 404, DELETE, cap and eviction); a
  protocol-version header mismatch → 400; no `Access-Control-*` header on any
  response, including 401/403; two sessions stage proposals under distinct labels.
  `AgentRenderAsyncTest`: the 25 s clamp.
- **Red-proof.** Revert the notification path to the old `{}` 200; the 202 assertion
  fails. Share one adapter across ids; the distinct-label assertion fails.
- **Risks.** SDK clients that mishandle the 404 re-init (the `rise mcp` proxy, S6,
  hides this). Eviction under four or more harnesses (logged; acceptable).
- **Try it.** `curl -i -X POST` a notification and see 202. Run two Claude Code
  sessions against one GUI; proposals show two different labels.

### S6 — One-line connect: app-level endpoint, discovery record, `rise mcp`

- **Goal.** `claude mcp add rise -- /Applications/RISE-GUI.app/Contents/MacOS/rise mcp`
  just works, before or after RISE is opened, and across scene switches.
- **Files and symbols.**
  - **New `src/Library/Agent/AgentHarnessEndpoint.{h,cpp}`.** It owns the
    `AgentLoopbackHttpServer`, implements `IMcpSessionHost`, and gets
    `(Job, controller)` from a host callback per session creation. Scene close calls
    `DetachScene()`, which drains any in-flight `HandleLine` under an endpoint lock
    and drops all sessions; clients then get 404, then re-initialize. With no scene
    open, `initialize` works and tools return "no scene is open in RISE".
  - **New `AgentDiscoveryRecord.{h,cpp}`.** It writes
    `~/Library/Application Support/RISE/harness/<pid>.json` (0600, dir 0700,
    temp+rename) with `{version, pid, startStamp, port, token, mode, scene,
    appVersion}`, and holds `<pid>.lock` through `AdvisoryFileLock`. It rewrites the
    record on scene switch, removes it on stop, and readers drop stale records
    (lock free, or pid/`ProcessStartStamp` mismatch).
  - **New `AgentMcpStdioProxy.{h,cpp}`**, called from `commandconsole.cpp` when
    `argv[1]=="mcp"`. It is checked before the scene-positional parse, with the same
    stdout hygiene as `--agent-stdio`.
  - **GUI.** The `RISEViewportBridge.mm` hosted-server block moves to app scope (a
    new `RISEHarnessEndpointBridge.mm`). `ChatViewModel.swift`'s
    `startExternalHosting` / `stopExternalHosting` become a persistent
    `harnessAccess` setting (Off / Review / Full, in UserDefaults; Full arrives in S7).
  - **Bundle.** Embed the `rise` target in `Contents/MacOS` (a copy phase like
    "Embed rise-sim worker", plus a codesign line in `create_macos_release.sh`).
- **Proxy behaviour.**
  - **Target selection.** One live record → attach. Several → `--pid N` or
    `--scene <substring>`, else the most recently started (stderr note). None →
    **waiting mode**: answer `initialize` locally (instructions say "waiting for a
    RISE window"), serve `tools/list` from a null-session `GuiFull` adapter, and on
    each `tools/call` re-resolve, attach, re-initialize and forward; if still
    nothing, return isError "No RISE window accepts harness connections. Open
    RISE, then Settings → Harness access."
  - **Transparent recovery.** On connection refused, 401 or 404, re-read the
    record, replay the cached `initialize`, and retry once.
  - **Tool-set changes.** When attaching changes the tool set (for example a Review
    posture), emit `notifications/tools/list_changed`, advertising
    `tools.listChanged:true`.
  - **Headless fallback.** `rise mcp --scene <file>` (or
    `--new <file> [--root <dir>]`) runs in-process. `initialize` answers immediately
    and the scene loads lazily on the first call, because Codex's
    `startup_timeout_sec` defaults to 10 s.
- **Port and token.** Token: per app launch (not per toggle or scene);
  "Regenerate" in Settings rotates it. Port: automatic, sticky for the app's
  lifetime, or fixed from Settings. Auto-start: when `harnessAccess != Off` the
  endpoint starts at app launch (default Off). The proxy makes rotation invisible;
  direct-HTTP users re-copy.
- **Tests.** New `AgentHarnessEndpointTest`: record mode bits; stale-record
  rejection (dead pid, mismatched stamp, unheld lock); DetachScene drains a blocked
  call; no-scene responses; the proxy against an in-process endpoint over a
  socketpair (attach, waiting → attach, 404 replay, `list_changed`, `--scene` lazy
  load). `AgentCliStdioSuiteTest`: the `mcp` subcommand parse. `BuildParityTest`
  for the new files.
- **Red-proof.** Skip the start-stamp check; the recycled-pid fixture attaches to a
  wrong record and fails. Remove the replay; the 404 case surfaces an error.
- **Risks.** Scene-switch races (endpoint-thread vs main-thread teardown order):
  review it like 5c's two-dispatcher argument and write the argument into the file
  header. The bundle grows by about 43 MB. macOS may prompt on the embedded
  binary's first terminal run (it is signed with the app).
- **Try it.** With RISE closed, `claude mcp add -s user rise -- …/rise mcp` then
  `claude`. "What's in my scene?" returns a "no RISE window" error. Open a scene and
  set Settings → Harness access: Review. Ask again without restarting Claude Code.
  It works. Switch scenes and ask again; it is still connected.

### S7 — GUI full control: trusted local harness, visible and revocable

- **Goal.** A user-granted Commit posture for GUI-attached harnesses. Edits land
  through shared undo, are visible as they happen, and stop at one click.
- **Files and symbols.**
  - `AgentHarnessEndpoint`'s `GuiFull` factory: `WrapJobWithSessionMode(job,
    Refining, Owner)` + `AttachController` + label `harness:<clientInfo.name>#k` +
    private image cache + adapter at `AgentAutonomy::Commit` / `GuiFull`.
  - `AgentSession::SetActivityLabel`; after any committed mutation (`applied:true`
    from `ApplyAgent*` or a whole-document swap) the session records one entry.
  - `SceneEditController::RecordAgentActivity` / `ListAgentActivity(sinceSeq)`: a
    256-entry ring `{seq, label, verb, summary, headRevision, timeMs}` behind its
    own **leaf** mutex, never `mMutex` (the `66ccab3c0` lesson: a GUI poll wedged
    on a render-held lock). Harness edits get the undo label prefix "Harness: ".
  - `ChatPanel.swift`: Settings → Harness access gets three choices; Full shows a
    one-time confirmation sheet stating the §3.4 expansion; a top-bar pill reads
    "Claude Code · full control · Revoke"; a "Harness activity" list is polled at
    the proposals cadence.
- **Behaviour.**
  - **Differences from External/Propose:** commits instead of stages; S8/S9 verbs
    visible; rate limit 600/min. Everything in §3.2's "retained" list still holds.
  - **Revoke.** Revoke = Off: drain, drop sessions, delete the record. Full → Review
    rebuilds sessions at Propose, and clients re-initialize transparently through
    the proxy.
  - **Undo.** Cmd-Z undoes harness edits like any other. The harness backs out with
    `revert_to_revision`.
  - **Viewport parity.** The controller kicks the interactive render on every
    commit (existing `ApplyAgent*` contract), so the user watches edits land.
    `read_viewport` returns exactly the user's pane. `render` results gain
    `camera` (the active camera name) and `viewportCamera` (the camera the user's
    focused pane shows), so a harness can tell when its preview and the user's
    view diverge.
  - **Gate item.** Audit every read-safe verb that can run on the endpoint thread
    for unparked Job reads while the main thread re-derives. The candidates are
    `scene_inventory`, `query_object_at` and `validate` (head form). Write the
    verdict per verb into the endpoint header; do not assume.
- **Tests.** `AgentLiveCommitTest`: a `GuiFull`-shaped session over a live
  controller commits; the undo label carries the prefix; the activity entry is
  recorded; `ListAgentActivity` returns while a hook-blocked render holds `mMutex`
  (like the proposals-poll regression test). `AgentMcpAdapterTest`: `GuiFull`
  visibility. `AgentViewportReadTest`: the `viewportCamera` field.
- **Red-proof.** Take `mMutex` in `ListAgentActivity`; the render-held poll times
  out. Construct `GuiFull` at Propose; the commit assertion fails.
- **Risks.** Two agents (in-app plus harness) editing concurrently: handled by CAS,
  visible in the feed. The pill can be missed: the first commit of each session
  also posts a transient banner.
- **Try it.** Settings → Harness access: Full control. In Claude Code: "make the
  sphere gold". The viewport updates, the activity list shows
  `harness:claude-code#1 propose_patch …`, and Cmd-Z reverts it. Click Revoke; the
  next call says the endpoint is off.

### S8 — `ProjectRootJail` (write half) and scene lifecycle verbs

- **Goal.** Save and create scenes safely from any class that may write.
- **Files and symbols.** New `src/Library/Agent/ProjectRootJail.{h,cpp}`:
  `Open(root)`, `OpenForCreate(rel, exts, noOverwrite) → (dirfd, leaf)`,
  `OpenOwnForReplace(rel)`, `MkdirsUnder(rel)`; walks per component with
  `openat(O_NOFOLLOW|O_DIRECTORY)`, fstat-verifies the device, refuses absolute
  paths, `..` and symlinks. `SaveEngine`: a `(dirfd, leaf)` write overload (openat
  temp + `renameat`, TOCTOU-safe). `AgentSession::SaveScene` / `NewScene`;
  `AgentRpc.cpp` `save_scene` / `new_scene` (Headless only); `AgentMcpAdapter.cpp`
  schemas and visibility.
- **Behaviour.**
  - **`save_scene{baseHeadVersion?, copyTo?}`.** *In place*: GUI →
    `SceneEditController::RequestSave(currentPath)` (the Cmd-S path, `FileIdentity`
    external-modification guard intact; `Refused` surfaces as isError); headless →
    `SaveEngine` on the session's path. The first harness save keeps
    `<scene>.harness-bak`. An untitled GUI scene → isError ("ask the user to save
    once"). *`copyTo`*: a jailed new file; never overwrites, never re-roots the
    window. Returns the saved `headVersion`; a stale `baseHeadVersion` → `conflict`.
  - **`new_scene{path, template?:"empty"}`** (Headless only). Template from
    `$RISE_MEDIA_PATH/scenes/Templates/empty_starter.RISEscene` (compiled-in
    minimal fallback); `path` must not exist; the session re-targets to it, pinned
    REFINING; refused while dirty unless `discardUnsaved:true`.
- **Tests.** New `ProjectRootJailTest`: absolute, `..`, intermediate symlink, final
  symlink, symlink swapped after `Open`, disallowed extension, existing file under
  no-overwrite — all refused. `AgentLiveCommitTest`: in-place save through the
  controller plus `.harness-bak` content. `AgentMcpAdapterTest`: visibility by
  class (hidden in `GuiReview`). `AgentCliStdioSuiteTest`: `new_scene` → edit →
  `save_scene` → reload round-trip.
- **Red-proof.** Replace the per-component walk with `realpath`-then-check; the
  swapped-symlink case writes outside the root and fails.
- **Risks.** Untitled-scene UX. The `.bak` leaves clutter (one file, overwritten
  each session).
- **Try it.** Headless: `claude mcp add rise-h -- …/rise mcp --new ~/Scenes/demo.RISEscene`,
  build something, then "save it". GUI Full: "save a copy as variants/gold.RISEscene"
  creates the file next to the scene, while the window still shows the original.

### S9 — Production render jobs (real resolution and spp, out of process)

- **Goal.** Full-quality renders to files, without blocking the endpoint or
  exceeding client timeouts.
- **Files and symbols.** New `src/Library/Agent/RenderJobManager.{h,cpp}`, modelled
  on `SimulationBakeManager` (process-wide, thread-safe, monitor thread, adoption by
  pid + `ProcessStartStamp`, one running job per scene, FIFO queue capped at 4).
  `commandconsole.cpp`: a `--render-job <job.json>` mode that loads the snapshot,
  renders, and atomically writes `status.json` `{state, progress, etaSeconds,
  error}` from an `IProgressCallback`. `AgentRpc.cpp` / `AgentMcpAdapter.cpp`:
  `render_job_start`, `render_job_status`, `render_job_wait` (≤25 s; a finished
  result carries a ≤512 px preview image block and the output path),
  `render_job_cancel` (`InterruptProcess`).
- **Behaviour.**
  - **Start.** Snapshot the head (`SerializedSceneText`) and apply CST edits to it:
    film width/height (≤8192), the rasterizer `samples`, an optional camera pose,
    and the scene's `file_rasterizeroutput` replaced by one that points at the
    jailed `output` (default `rendered/<scene>-<jobId>.png`).
    EXR outputs set `color_space Rec709RGB_Linear` explicitly (the default is sRGB
    even for EXR). The authored `oidn_denoise` is kept.
  - **Worker.** The snapshot is written under `<root>/.rise-jobs/<id>/` so relative
    media resolves identically. Spawn `CurrentExecutablePath()` (headless) or the
    bundled `rise` (GUI) through `SpawnDetachedProcess`, which inherits
    `RISE_MEDIA_PATH`.
  - **Isolation.** Edits continue during the job, and the result names the
    `snapshotHeadVersion` it rendered.
  - **GUI.** The job appears in the activity feed with "Reveal in Finder". The
    interactive viewport keeps running (owner can cancel).
- **Tests.** New `RenderJobManagerTest`: a 64² job on a fixture scene finishes
  with output under the root; status transitions; cancel → `cancelled`; adoption
  after a manager restart; a recycled pid is not adopted; parity with an in-process
  `RISE_API` render of the same snapshot on mean luminance within 2% (renders are
  rand()-seeded, not byte-equal). `AgentMcpAdapterTest`: schemas, visibility, the
  wait clamp.
- **Red-proof.** Drop the `file_rasterizeroutput` rewrite; the output lands at the
  scene's authored path, outside the expected file, and the test fails.
- **Risks.** CPU contention with the viewport. Snapshot media-path resolution for
  scenes using scene-relative paths (the parity test covers one such fixture). Disk
  use (the `.rise-jobs` snapshot is deleted on terminal state).
- **Try it.** "Render the scene at 1920×1080, 256 spp to rendered/final.exr." The
  harness polls `render_job_wait`, shows the preview, and reports the path. Edit
  the scene meanwhile; nothing blocks.

### S10 — `docs/EXTERNAL_HARNESS.md` and the harness smoke matrix

- **Goal.** Concrete, copy-paste connection for each harness, plus a recorded
  matrix the owner fills while testing.
- **Content.**
  - **Primary (stdio proxy).** Claude Code:
    `claude mcp add -s user rise -- /Applications/RISE-GUI.app/Contents/MacOS/rise mcp`.
    Codex (`~/.codex/config.toml`): `[mcp_servers.rise] command = "…/rise",
    args = ["mcp"], tool_timeout_sec = 120`. Gemini CLI (`settings.json`):
    `"mcpServers": {"rise": {"command": "…/rise", "args": ["mcp"], "timeout": 600000}}`.
  - **Headless.** The same, with `args = ["mcp", "--scene", "<file>"]`, or
    `["mcp", "--new", "<file>"]`.
  - **Direct HTTP (advanced).** Claude Code: `claude mcp add --transport http rise
    http://127.0.0.1:<port>/mcp --header "Authorization: Bearer ${RISE_MCP_TOKEN}"`;
    Codex: `url` + `bearer_token_env_var`; Gemini: `httpUrl` + `headers`. The token
    goes through env-var indirection; `rise mcp --print-http-config` prints the
    current URL and token for scripting.
  - **Allow-lists.** Claude Code `permissions.allow`: `["mcp__rise__read_*",
    "mcp__rise__render","mcp__rise__read_viewport","mcp__rise__validate"]`; Gemini
    `includeTools`.
  - **Troubleshooting:** output caps, timeouts, images not shown.
- **Fallback for harnesses that don't surface image blocks.** If the matrix finds
  one, `render{imageFile:true}` writes the PNG under `<root>/rendered/agent/` and
  returns the path, which the harness's own file viewer can open. This is a
  one-line addition, gated on the observed need.
- **Smoke matrix** (rows Claude Code / Codex / Gemini; owner fills): connect;
  initialize trace (S1); tool count and bytes; image visible; Review stage →
  approve; Full commit and undo; save; render job end-to-end; revoke; scene switch
  survives. Harness flag names above are as of writing; the matrix records the
  versions tested.
- **Tests.** None. The doc is linked from `README.md`, `docs/README.md` and
  `AGENTS.md`. The doc ships with S6 (connect sections) and is completed after S9.

---

## 5. Phase 2 — freeze the in-app harness

### S11 — Freeze declaration, guards and doc moves

- **"Frozen" means:** `AgentChatLoop`, `AgentChatCodecs` (provider codecs),
  `ChatHttpTransport` / `TlsTransport*`, the chat-side system-prompt and skill-index
  assembly, doc-71/91 compaction, the staged build protocol (docs 78/83), the six
  provider verbs, live `AgentEvalRunner` paths and the GUI chat panel all keep
  compiling, keep their tests green, and stay available to GUI users. Allowed:
  crash, security and regression fixes. Not done any more: new provider quirks,
  context-lifetime rules, staged-protocol phases or gates, provider-calling verbs.
- **Where new capability lands:** (1) deterministic MCP verbs, annotated, within
  the S3 budget, long guidance in `skills/tools/`; (2) skills (`skills/agent/`,
  sectioned); (3) observation tools (render modes, viewport, inventory). A verb is
  no longer added to `kToolDefs` by default; it goes in-app only if the owner asks.
- **Guards.** `AbiAndCodeInvariantsTest` pins `kToolDefs` (count plus names); growth
  needs an explicit, commented bump (a tripwire, not a ban). A header banner in
  each frozen file names this doc.
- **Doc changes:**
  - **AGENTS.md:** a short "Agent surface" section (the session classes, the
    annotate/hide rule, the description budget, "new capability = verb + skill").
    Add `rise mcp` to the entry-point line.
  - **CLAUDE.md:** one invariant bullet (external sessions are REFINING; MCP
    descriptions are the budgeted surface).
  - **ROADMAP:** §3.2 "Context Compaction Extensions" → FROZEN; §2.3 "Android
    in-app LLM agent tab TLS" → FROZEN; §2.3 "Linux headless TLS" → FROZEN (it
    serves only live `--agent-eval`); §3.2 "Agent Eval Harness Refresh" → replaced
    by S12; §3.1 security row notes the `ProjectRootJail` write half shipped.
  - **Elsewhere:** `docs/gui/MCP_TOOL_SURFACE.md` status header points here; doc 50
    §2.4 gets an erratum ("v1 propose-only" amended by doc 92 §3.2);
    `docs/agentic-redesign/00-OVERVIEW.md` gets an index row.
- **Tests and red-proof.** Add a verb to `kToolDefs`; the pin fails.
- **Try it.** Nothing user-visible. The GUI chat still works with an API key.

### S12 — Measure external harnesses with the existing eval assets

- **Goal.** Grade a run by any harness on the same scenarios.
- **Files and symbols.** `AgentEvalRunner`: expose `CheckScenario` over (final
  scene file, server-side trajectory) via `rise --agent-eval-grade <scenario.json>
  <scene> [--trajectory <jsonl>]`. `AgentMcpAdapter`: optional server-side
  trajectory recording in the `ChatTrajectory` schema (tool name, arguments, result
  sizes, headVersion; no model text), enabled by `--trajectory-dir` (headless) or
  the GUI's existing "record trajectories" toggle. `tools/external_eval.sh`
  (owner-run; needs each harness's own auth) loops scenarios through `claude -p` /
  `codex exec` / `gemini -p` against `rise mcp --new`, then grades.
- **Behaviour.** State and tool-call checkpoints grade; `finalText` checkpoints
  report "n/a (external)". `tools/trajectory_census.py` works unchanged on server
  trajectories. The S3 before/after error-rate check uses this.
- **Tests.** `AgentEvalCheckTest`: grade a committed scene plus trajectory fixture.
  `AgentTrajectoryTest`: server-trajectory schema parity, no base64 in it.
- **Red-proof.** Feed a scene missing a required chunk; the grade fails the
  matching checkpoint.
- **Risks.** Harness CLIs drift. The script is best-effort and is not gated.
- **Try it.** `tools/external_eval.sh claude evals/scenarios/<one>.json` →
  `evals/runs/external/…/report.json`.

---

## 6. Open questions for the owner (each with a recommendation)

1. **Should Full control persist across app launches?** *Recommend yes.* Keep the
   Off/Review/Full choice in UserDefaults and auto-start the endpoint. Full needs a
   one-time confirmation and a persistent pill. Re-confirming every launch adds
   friction without adding safety, because same-user processes are already trusted.
2. **What should headless `rise mcp --scene` default to?** *Recommend Commit*,
   with `--read-only` as the opt-out. Registering the server and naming the file is
   the operator grant. `--agent-stdio --mcp` keeps Read.
3. **Should the harness be able to Save-As and re-root the GUI document?**
   *Recommend no.* Use `copyTo` only, so the window's file never changes under the
   user.
4. **Is embedding `rise` in the bundle (≈+43 MB) acceptable?** *Recommend yes.* One
   binary serves both the proxy and the render-job worker. A slimmer proxy-only
   helper would still need the worker.
5. **What about `compare_to_reference` for external harnesses?** *Recommend hiding
   it now.* Add a read-jailed `referencePath` only if a harness trajectory shows
   the need.
6. **Should the deterministic halves of clean-room construction (local-frame
   validated element insertion plus placement) become verbs a harness can drive
   from its own subagents?** *Recommend deferring* until S12 trajectories show
   harnesses losing richness. MCP sampling (letting RISE's provider verbs borrow
   the harness model) is not viable today: none of the three harnesses is known to
   support it.

## 7. Slice dependency graph

```
S1 wire hygiene ──┬──────────────► S3 diet ──► S4 resources/prompts
                  │                  ▲
S2 REFINING pin ──┼──────────────────┘
                  │
                  └──► S5 HTTP + per-client sessions ──► S6 endpoint/discovery/`rise mcp` ──┬──► S7 full control
                                                                                             │        ▲
S2 ──────────────────────────────────────────────────────────────────────────────────────────┼────────┘
S2 ──► S8 jail + save/new ──────────────────────────────────────────────► S9 render jobs ◄───┘ (bundled `rise`)
S6 ──► S10 EXTERNAL_HARNESS.md (connect sections) … completed after S7, S9
S3, S7 ──► S11 freeze          S5, S6 ──► S12 external eval
```

Critical path to "owner tries Claude Code against the GUI with full control":
S1 → S2 → S5 → S6 → S7 (S3 can run in parallel after S1/S2). S8/S9 then add
saving and production renders.
