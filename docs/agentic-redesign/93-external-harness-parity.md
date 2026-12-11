# 93 — External harness parity: everything the in-app agent can do

**Status:** IN PROGRESS (opened 2026-12-10 at `308d7ab40`). Follows [doc 92](92-external-harness-surface.md).

**Owner ruling (2026-12-10).** A connected harness (headless, or GUI under Full control) gets the
full equivalent ability of the in-app chat agent. This supersedes doc 92 §6 rulings 5
(`compare_to_reference` hidden) and 6 (clean-room verbs deferred). The in-app harness stays frozen
(doc 92 S13): `kToolDefs` and the in-app behaviour of every verb below do not change.

## 1. The gap (measured at `308d7ab40`)

In the in-app tool table (`kToolDefs`) but not routable under GuiFull:

| Group | Verbs | Why hidden | Slice |
|---|---|---|---|
| Simulation bake | `sim_bake`, `sim_cancel` | doc 92 S7 conditions | P1 |
| Clean-room passes | `build_element`, `light_scene`, `populate_scene`, `environment_scene`, `frame_scene` | need a host `AgentTextCompleter` (the user's API key) | P2 |
| Target image | `imagine_scene`, `compare_to_reference` | need a host image generator / host-registered references | P3 |
| Staged build | `file_build_plan`, `finish_element`, `reopen_element`, `place_element` | external sessions are pinned REFINING | P4 |
| Live simulation | `sim_live_start`, `sim_live_stop`, `sim_seek` | not covered by revoke, undo or attribution | P5 |

Not verbs, but part of the in-app ability: the system prompt's co-editing and build guidance, and
the viewport camera in `render` results (doc 92 S9 "Deferred, no code"). Slice P6.

**Staying hidden, because the in-app agent does not have them either:** `resolve_proposal`
(approving is the human's call) and the async preview family `render_status/wait/cancel` (host
plumbing in the app; external previews are synchronous). **Review is unchanged:** the in-app agent
under Propose is refused the same verbs.

## 2. Decisions

1. **The harness supplies the intelligence; RISE never spends the user's API key for it.** The
   in-app provider credentials are never installed on an external session.
2. **Hand-off instead of a completer (P2).** MCP sampling is not assumed. A clean-room verb called
   without an answer returns `{needsCompletion:true, ticket, step, prompt}`: the exact prompt the
   in-app path sends its provider. The harness answers it in a fresh context (a subagent where it
   has one) and calls the same verb with `{ticket, completion}`. RISE then runs the same
   extraction, admissibility checks, bans, validation and insertion as the in-app path.
   - No mutation happens before the answer arrives. `light_scene` has two steps (source
     enumeration, then build), so it hands off twice.
   - A ticket is per-session, single-use per step, bounded in number and size, and bound to the
     verb, its arguments and the head version. If the head moved, the call is refused and asks for
     a fresh start. Revoke, re-root and session close drop tickets.
   - The in-app repair retry becomes one further hand-off step when chunks were rejected; the
     harness may ignore it and fix things with ordinary verbs.
   - The prompt is read through the output pager/cap rules of doc 92 S4 if it is large.
3. **Images come from files under the project root (P3).** A read jail (same descriptor-relative,
   `O_NOFOLLOW` walk as the write jail) lets the harness register a PNG/JPEG by path:
   `set_reference_image{name, path}`, then `compare_to_reference`. `imagine_scene{description,
   imagePath}` sets the scene target from an image the harness generated. Dimensions, bytes and
   count are bounded; a decode failure reports a category, never file content. An untitled scene
   has no root and is refused.
4. **The staged build is offered, never compelled (P4).** A session stays REFINING. Filing a plan
   opts in to the protocol's bookkeeping (phases, attribution, isolate renders, placement); none of
   the construction refusals arm. `build_element` and `place_element` work against the plan.
5. **Live simulation joins Full control's guarantees (P5).** Playback a harness starts is labelled
   in the activity list, and Revoke stops it. A harness cannot stop or seek playback the user
   started.
6. **Budgets.** The Headless/GuiFull `tools/list` gate rises from 52,000 to 62,000 bytes for the new
   verbs. The 400-character description rule holds; long guidance goes to `skills/tools/<verb>.md`.
7. **Parity is pinned by a test (P6).** Every `kToolDefs` name is routable under Headless/Commit and
   GuiFull/Commit, except an explicit, reasoned exception list. Adding an in-app-only ability then
   fails the test.

## 3. Slices

Order: P1 → P5 (same revoke code); P2 and P3 in parallel; P4 after P2; P6 last. Each slice: red-proof
every new guarantee, independent review to zero P1, then merge and an "as built" note here.

| Slice | Content | State |
|---|---|---|
| P1 | `sim_bake` unhidden; requester-labelled bakes; scoped `sim_cancel`; revoke stops harness bakes | SHIPPED 2026-12-10; reviewed to zero P1 |
| P2 | Completion hand-off for the five clean-room verbs | SHIPPED 2026-12-10; reviewed to zero P1 |
| P3 | Read jail, `set_reference_image`, `compare_to_reference`, `imagine_scene` by file | SHIPPED 2026-12-10; reviewed to zero P1 |
| P4 | Opt-in staged build | planned |
| P5 | Live simulation under Full control | implemented, pending review |
| P6 | Guidance parity, viewport camera in `render`, the parity pin, guide update | planned |

### P1 as built

`sim_bake` and `sim_cancel` are listed and routable for Headless and GuiFull, never for GuiReview.
`SimulationBakeManager`, the `rise-sim` worker (`SimulationWorker`, `SceneSimulationWorker`,
`SimulationCache`), `AgentSimulation`, `AgentHarnessEndpoint`. The in-app agent's behaviour is unchanged.

**What is refused at the request.** No project root (untitled); a document that differs from its file
(always compared byte for byte; "changed on disk" when the file is not the one RISE loaded or saved); a
cache of any new job that does not resolve strictly inside `<root>/caches/`; a simulation name that
starts with `-` or contains `=` or a control character; more than four active harness bakes.
A refusal queues nothing.

**What the worker enforces (fail closed).** A bake runs later than its request and from the scene FILE,
which the same harness can save again, so the request's judgement is not enough. The manager hands the
worker the complete set it was judged on: `--expect-cache NAME=DIR` for every simulation the run writes
(a group's members and the group's own directory included), DIR being the canonical path resolved at the
request, and `--expect-upstream NAME=UP`. The worker then
- refuses ("scene mismatch") when a simulation is gone, its cache resolves to anything but the literal,
  its upstream set differs, or the run it belongs to writes another set of simulations (a group that
  appeared, gained or lost a member); `--expect-key` is checked on the coupled path as well;
- confines itself (`CacheWriteConfinement`): `CacheWriter`, `ReplaceFileDurably`, `RemoveSidecarFile`,
  `DurableSidecarWriter` and the directory creation behind `CheckCacheLocation` refuse any directory that
  is not on the list. The judgement is made on the OPEN directory's path as the kernel reports it, not on
  the path's spelling, and the write goes through that descriptor, so a symbolic link planted before or
  after the check does not redirect it. Clearing a side output happens with the checked directory as the
  working directory, for the same reason;
- checks the project root by identity: `--expect-root` carries the session's pin (`JailRootPin`, P3), and a
  root that was moved or replaced is refused when the bake starts and at every later write. The request
  itself is refused the same way, and so is the manager's stop file;
- looks inside a solver's side output folder (the fire solver's `<cache>/legacy/`), which the solver writes
  by path and a resume keeps: a symbolic link, anything but files and directories, and a file with a
  second hard link are refused, before the solver starts or resumes and about once a second while it
  runs. The walk follows nothing. It takes about 23 ms for 20,000 files on the development Mac, and is
  spaced so that it never takes more than a fiftieth of the run. A complete fire bake and its resume
  were run confined: nothing the solver makes is refused;
- reads scene names only after a `--` terminator, and refuses the confined options without
  `--expect-cache`. The manager in turn never starts a labelled job that has no admitted caches.

`RenderJobManager` was checked for the same argv problem and has none: its worker gets two fixed
arguments and a path built from a random job id.

**Who can stop what.** Jobs carry the session's label. An external `sim_cancel` (Headless too) reaches
only that session's jobs, checked under the manager's lock; any other id answers as unknown, and
`sim_status` / `sim_wait` answer another scene's jobs the same way. A revoke (Off, Full -> Review) stops
every `harness:` bake: queued ones are cancelled, and running ones checkpoint and stop. A worker that THIS
process started and that has not stopped after 30 s is killed with its process group. The label is also in
the worker's status record, so a bake adopted after a crash, or from another process, is still asked to
stop by a revoke. That record is a file and is not trusted: its label lets no session cancel anything, and
its pid may name any process. So an adopted worker is never killed by a revoke. It gets the stop file, and
SIGINT only when the process is a rise-sim of this user (executable and user checked, `ProcessIsWorker`);
the user's own explicit kill of an adopted bake passes the same check or is refused. If the user asks for
a bake a harness is running, it becomes the user's and its label is cleared; while a revoke is stopping
it, the request is refused with that reason instead.

**Limits on harness bakes** (constants in `SimulationBakeManager.h`): 4 active for all harness sessions
of the app together (`kLabelledBakesAtOnce`), so reconnecting gives no new allowance; the user's bakes start first in the CPU and GPU queues; 6 h of wall clock
(`kLabelledBakeWallSeconds`) and 32 GiB per bake (`kLabelledBakeDiskBytes`), enforced by the worker, which
stops at a checkpoint, resumable, and says which limit it was. The user's own bakes have none of these.

**Activity.** An accepted `sim_bake` and a successful `sim_cancel` are entries in the window's Harness
activity list, without an undo label. No Swift change was needed.

**Also fixed:** a SIGINT during the start of a coupled bake was ignored; a stop file left behind by an
earlier run ended the next group bake with no frames (one written since the worker started still counts).

**What is left open, plainly.**
- The fire solver opens its side output files itself, by path. A link planted, or a directory or the
  project root replaced, between two checks (about a second while it runs, an instant at its start) can
  still redirect what it writes until the next check ends the bake. It takes a process with write access
  to the project's directories; no RISE verb can do it. Every other cache file goes through a descriptor
  that was checked.
- A forged status record can still make a revoke stop, at a checkpoint, ANOTHER rise-sim of the same user,
  or let the user's explicit kill of that adopted job end it. Forging one takes write access to the cache.
- The confinement covers cache directories. The per-user files any bake writes (the GPU lock, job logs,
  solver evidence and the fire import cache) are RISE's own, under names the scene cannot choose.
- Quitting the app is weaker than Revoke: it asks every harness bake to stop, but nothing is left running
  to kill one that does not. After a crash or a force quit harness bakes keep running, within their
  limits. A later Revoke reaches one only after RISE has found it again: open its scene and look at the
  Simulations panel (or let an agent call `sim_list`), then revoke. It asks that bake to stop and does not
  kill it.
- The disk limit is per bake and is measured about every 5 s, so a bake can overshoot it.
- A bake the user took over keeps the limits its worker was started with: it may stop after 6 h and need
  to be started again.
- `force`, or a changed parameter, REPLACES the cache the scene names, and that may be a bake the user
  made, as long as it lies inside `<root>/caches/`.
- Taking a bake over clears its label in this process only; the worker's record keeps it. So a revoke in a
  second RISE window that runs as its own process and has the same scene open, or in this app after a
  crash, can still stop a bake the user took over (at a checkpoint).

**Gates.** `SimulationBakeManagerTest` H, C, X, K, M, W, Y, Z, O; `AgentHarnessEndpointTest` §12; `AgentMcpAdapterTest` S3.
**`tools/list`** (gate 62,000): Headless/Commit 47 tools, 54,911 bytes; GuiFull/Commit 43 tools, 52,587;
Headless/Read 47, 55,694; Headless/Propose 39, 45,524; GuiReview/Propose unchanged at 22 tools, 29,090.

### P2 as built (2026-12-10)

Library: `AgentSession` (the pass machinery), `AgentRpc` (wire shape, paging), `AgentMcpAdapter`
(visibility, schemas). Guides: `skills/tools/{build_element,light_scene,populate_scene,environment_scene,frame_scene}.md`.
Gates: `AgentCompletionHandoffTest` (new), `AgentMcpAdapterTest` [S3], `AgentHarnessEndpointTest` §8,
and `AgentChunkCrudTest` (unmodified) for the in-app path.

- **One implementation, two drivers.** Each verb is now a *pass*: `Begin_` (checks, measurements, first
  prompt), `Answer_` (extract, judge, insert, maybe ask again), `Finish_` (measure, report). The in-app
  verb runs them in a loop around the completer; the hand-off runs one leg per call. Nothing is
  duplicated, so prompts, bans, admissibility and insertion cannot drift apart.
- **A state machine, not a replay.** The pass object is kept in the session between calls. Replaying
  would repeat the identity and tone renders, re-record the zero-area-light confirmations, and could
  not cover the repair step, where chunks have already landed. No thread, no lock, no blocking.
- **Wire.** Start: the verb's own arguments. Response, in this order: `{needsCompletion, ticket, step,
  optional?, next?, nextStep, headVersion, promptBytes, prompt, ...}`, `step` being `sources`
  (light_scene only), `build` or `repair`. `{ticket, completion}` answers; `{ticket}` or
  `{ticket, promptOffset}` re-reads (a repair ticket stays `optional` on a re-read). A finished pass
  returns `headVersion`, `documentMoved?` and the in-app result, without `provider` / `model`.
- **Every response fits the 36 KB budget**, not only the prompt pages. The report is bounded in one
  place (`BoundReport`): strings are cut on a character boundary and say by how much; a reason several
  chunks share is written once (`same as rejected[0]`); lists lose their tails, largest first, and
  `<list>Omitted` counts what is missing. A hand-off's `message` states counts and leaves the reasons to
  `rejected`. In-app results are not touched.
- **Answers are bounded too:** 256 KB, 512 chunks (more is refused whole, before anything is inserted),
  32 reported brace problems, notes 8 KB. The extractor counts lines incrementally, so 256 KB of `}` takes
  milliseconds (it took 9 s, and answered 33 MB, before the review).
- **UTF-8.** Cuts never split a character (the five `notes` caps, the source-line cap, the excerpt; in-app
  this only changes text that was already broken). A completion or argument that is not UTF-8 is refused.
  Scene bytes that are not UTF-8 are replaced by U+FFFD in the prompt, and `AgentMcpAdapter::HandleLine`
  does the same for every response of an external class, so no verb can emit invalid JSON.
- **Paging.** A prompt whose response would exceed the 36 KB budget (measured doubly escaped, as S4
  does) is served in pages with `next:{promptOffset}`; pages never split a UTF-8 sequence. Sizes on
  `shapes.RISEscene` / `dreamscape_coral_queens_hour.RISEscene`: build_element (lathe) 52,983 B
  (2 pages); light_scene sources 3,843 / 5,233 B, build 35,702 / 37,092 B (2 pages); populate_scene
  13,463 / 15,364 B; environment_scene 18,906 / 20,181 B; frame_scene 27,685 / 30,473 B (2 pages on
  the larger scene).
- **Tickets.** 128 random bits; per session; spent before the answer is applied; bound to the verb, its
  arguments (omit them or repeat them exactly) and the `headVersion` read before the prompt was
  composed. At most 4 outstanding (the oldest expires), completions at most 256 KB. Refusals are
  `{ok:false, refusal, status, retriable, message}` and change nothing (`revoked` alone may follow
  commits already made, and says so): `unknown_ticket`, `ticket_used`, `ticket_expired`, `wrong_verb`, `arguments_changed`, `head_moved`, `completion_empty`,
  `completion_too_large`, `too_many_chunks`, `invalid_utf8`, `busy`, `revoked`. Of these only `head_moved`
  retires a ticket that was still good.
- **Someone else's edit is never absorbed.** While an answer is applied the session tracks the head its OWN
  last commit left, as reported under the commit lock (`OwnHead_`). A commit veto (`HandoffHeadPin_`)
  compares it at every commit: until something has landed, a foreign head refuses the answer; after that
  the pass goes on and the edit is noted. If the document moved beyond the pass's own head, the result says
  `documentMoved`, no repair ticket is issued (a repair rewrites what the pass wrote, and would have
  overwritten the edit), and the message says why.
- **`headVersion` is safe as a `baseHeadVersion`.** It is the pass's own last head, never one read back
  later; if a foreign edit fell between two of the pass's commits it is the ticket's head, which conflicts.
  The per-chunk and per-patch results carry the same value. Refusals carry none.
- **Repair.** When chunks were rejected, the response is the report of what happened (with the
  measurements) plus `optional:true` and a repair ticket bound to the pass's own head. For environment_scene
  the interim report already binds the dome that landed; a repair re-binds only if its dome differs, so
  that pass can take one more undo step than in-app. Rejection text over 32 KB is condensed in the repair
  prompt (the one case where it is not the in-app prompt byte for byte).
- **Commits** go through `InsertChunks` / `ProposePatches` / `RemoveChunk` as in-app. Tested under
  GuiFull: the same number of Undo steps as the in-app pass, each labelled `<client>: <verb> ...` and
  listed in the activity feed; output-path containment by the pre-check and by the commit veto alone;
  a revoke between hand-off and answer, and one racing an accepted answer, commit nothing. A revoke during
  an answer stops it at the next chunk (`ICstCommitVeto::CommitsEnded`), skips the report's renders, and so
  waits for at most the one commit or render in progress.
- **Reads on the serve thread.** A hand-off pass runs on the endpoint's serve thread while the window's main
  thread may commit, which frees the retained Document and replaces every manager. The first version of
  this note said "reads are parked"; that was not true of two document walks, one of them a
  use-after-free. Every read the five passes reach, and what protects it:

  | Read | Protection |
  |---|---|
  | Film size, object count, population stock and example, lights, dome and medium flags, camera chunk and name, rasterizer name, every prompt's scene facts, populate_scene's whole pre-check, the element's bounding box | `ReadLiveScene_`: one park of the interactive render, holding the commit lock |
  | `RecordLightSoloMeasurements` (was a raw walk: the P1), `ResolveCameraPatchKind_` / `PatchTargetIsCamera_` (raw walks after every camera patch once frame_scene has run; reachable from `propose_patch` too), the element root lookup | `ReadHeadDocumentCopy_`: a copy taken under the commit lock |
  | The object inventory before and after | one park for pass and walk (`ComputeSceneInventory_`) |
  | Tone and solo renders, including the display transform and design-note walks inside them | the controller's render path (`RunPreviewRenderParked` / `SubmitAgentRenderSync`) |
  | Head version, document snapshot, batch preview, `ReadHeadDocumentAt_`, rejection analysis | `SceneEditController` calls that lock, then the returned copy |
  | Insert, patch, remove | `SceneEditController::ApplyAgent*`; the raw `mJob` branches beside them are headless-only |
  | `HandoffHeadPin_`'s head version | read by the Job inside the commit, under its lock |
  | `TargetIsFormBearing_` (raw; frame_scene's camera replacement) | not reached: its caller is inert in a REFINING session, which every external session is. P4 must keep it so, or convert it |
  | Extraction, admissibility, schemas, attribution, the report text | no shared state: the answer's text, the static registry, the session's own fields |

  `busy` names what refused the park (an open edit, a running render, a closing scene) and whether a retry
  can help.
  `AgentCompletionHandoffTest` runs each verb with another thread committing while the prompt is composed,
  while the answer is applied and while the report is measured; it is clean under AddressSanitizer and
  ThreadSanitizer, and putting the raw walk back is a use-after-free in both the sanitized and the plain
  build.
- **build_element without a plan** takes `element`, `height`, `pieces?`, `construction?`, `notes?` and
  runs as if a one-element plan holding them were filed (`DirectElementScope_`, scratch state only).
  Its document equals the plan-based one. The objects hang under `<prefix>element_root`, named in
  `rootObject` with its `rootTransform`: propose_patch on it places the element, because `place_element`
  stays hidden. A root left by an earlier build of the same name is reused where it stands; the result says
  so (`rootReused`) and the guide explains it. With a
  plan filed (P4) the plan's entry is used and repeating `pieces` / `construction` is an error.
- **Different from in-app, on purpose:** the per-session call caps (16 / 4 / 4 / 2 / 2) bound billed
  provider calls and do not apply to hand-offs.
- **Visibility.** Headless/Commit and GuiFull; listed with the read note under Headless/Read; hidden
  under every Propose posture. An external session never uses a completer, even if one were installed.
  `tools/list` gate: see `AgentMcpAdapterTest` [S3] (with P1 and P3: 52 tools, 60,237 B at Headless/Commit; 48 tools, 57,913 B at GuiFull; 61,165 B at Headless/Read; gate 62,000).

### P3 as built

- **Read jail** (`ProjectRootJail::ReadFileBytes`). The write half's component walk, then one
  `openat(O_RDONLY | O_NOFOLLOW | O_NONBLOCK)`. Every check is an `fstat` of that descriptor: a
  regular file, one hard link, the root's volume, at most 16 MiB. The bytes come from the same
  descriptor, and a file that grows while it is read is refused. An absolute path must spell the
  canonical root as its prefix. Any other absolute path is refused without touching the disk, in
  one wording, so it cannot be used to ask whether a file exists. `/tmp/...` for a root that
  resolves to `/private/tmp/...` is therefore refused; the message names the root and asks for a
  relative path. A hard-linked file is refused as on the write side; this goes beyond decision 3.
- **Root pin.** Each jail is opened per call, so arming a session records the root's resolved path,
  device and inode (`JailRootPin`), and every jail is opened on that pin. A root that was moved and
  replaced, by a symlink or by another directory, is refused with a message that says so. This
  covers the two image verbs, `save_scene`, `copyTo`, `new_scene` (the new session inherits the
  pin) and render jobs, at start and at delivery.
- **Image load** (`AgentSession::LoadProjectImage_`), shared by both verbs. `CheckImageFile`
  (`ImageFileCheck.h`) bounds the decode from the file's structure before any decoder sees it. This
  matters because Revoke, an access change and a scene switch wait on the GUI's main thread for the
  call in flight, and a decode cannot be cancelled.
  - PNG or JPEG is decided by the leading bytes. The header's dimensions are checked first: each
    edge at least 16 px, at most 4096 x 4096 pixels in all, and narrow only as far as the reduced
    copy keeps 16 px too (under 16:1 for a reference, 32:1 for a target).
  - JPEG: a marker walk from SOI to EOI sums, over all scans, blocks visited times coefficients
    decoded, with stb's own geometry, up to `kJpegMaxWork`. A sequential file may scan each
    component once only. Bytes after EOI (a motion photo's video) are neither counted nor decoded.
    A 4096x4096 4:4:4 file with libjpeg's 10-scan progressive script uses 62% of the limit.
  - PNG: only IHDR, IDAT, IEND and the first PLTE and tRNS ahead of the pixels are kept. The IDAT stream is inflated into a 64 KB
    scratch buffer and must hold exactly the raw size IHDR implies; its number of deflate blocks
    is bounded too.
  - The decode is the in-app `DecodeGeneratedImageToRgb8_`. EXIF rotation, colour profiles and
    alpha are ignored. Only a re-encoded RGB copy is kept.
  - Measured through the whole load on the development Mac, `-O3`
    (`ImageFileCheckTest --measure`), at 4096x4096: the costliest accepted JPEG found 1.1 s
    (progressive, 16-bit codes, the limit filled), the costliest accepted PNG found 0.6 s (16-bit
    RGBA, interlaced, near the byte cap). A 3840x2160 photo takes 0.2 s as baseline JPEG and 0.3 s
    as progressive. The two files the review reproduced (72.7 s and 11.3 s) are refused in about
    1 ms.
- **`set_reference_image{name, path | remove:true}`.** Names are 1 to 64 of `[A-Za-z0-9._-]`. At
  most 8 references, each reduced to a 256 px long edge. That is the agent-surface preview cap:
  `compare_to_reference` renders at the reference's size, which the caller now chooses. Count and
  edge together bound the stored bytes, so there is no separate byte total. A failed replacement
  keeps the earlier picture. Refusals are `ok:false` with a `reason` category.
- **Classification.** Both verbs are read-safe: they change per-session state only (the
  `set_render_anchor` test, doc 92 F15), so they also work under `--read-only`. `readOnlyHint` is
  false for both. The HTTP limiter counts them with the mutating calls all the same, because each
  can hold the serial server for about a second. That limits their number, not the total time
  (600 a minute under Full); `render`, unmetered, can hold the server as long.
- **Visibility.** The two image verbs and `compare_to_reference` are listed statically for Headless
  (every autonomy) and GuiFull. With no reference registered, `compare_to_reference` answers with
  an error naming `set_reference_image`. `tools/list_changed` exists only in the `rise mcp` proxy,
  for attaching to a window or a change of access, and was not extended.
- **GuiReview sees none of the three.** In the app under Propose the dispatcher allows
  `imagine_scene` and `compare_to_reference`, but their pictures come from the provider or the
  host. Nothing on that surface reads a file the agent names, and the user who granted Review was
  asked about edits, not files. `compare_to_reference` still appears there if a host registers a
  reference, as before; none does.
- **`imagine_scene` by file.** An armed session always takes `ImagineSceneFromFile`, even if an
  image generator is installed, so no external call reaches a provider. Storage is
  `StoreSceneTarget_`, split out of `ImagineScene` and used by both. The result carries no
  `provider` or `model`. The in-app path keeps its messages, spend cap and schema; `imagePath` is
  added to the external classes' schema only (`kExternalOnlyProps`), and an in-app call that sends
  it is ignored as any unknown parameter is.
- **Lifetime.** References and target are members of the client's `AgentSession`. Session close,
  Revoke, any access change and a Save-As re-root destroy that session. `new_scene` starts a fresh
  one with neither, and says so when something was dropped.
- **`tools/list`** (gate 62,000): Headless/Commit 46 tools, 54,086 bytes; GuiFull/Commit 41 tools,
  50,992; Headless/Read 46, 54,840; Headless/Propose 38, 44,669; GuiReview/Propose unchanged at 22
  tools, 29,090 (gate 30,000).
- **Gates.** `ProjectRootJailTest` (the read half, with a swap race that catches a
  check-then-reopen; the root pin), `ImageFileCheckTest` (decode work, counted rather than timed),
  `AgentMcpAdapterTest` (`TestP3ImageFiles`), `AgentHarnessEndpointTest` §11,
  `RenderJobManagerTest` [3b], `AgentLoopbackHttpTest` (the limiter).
- **Residuals.**
  - Scene text can still name any file for a texture painter to read (doc 92 §3.4 "Chunk-embedded
    read paths stay unjailed"), and such a texture's decode is not bounded here. P3 covers the new
    verbs, not that older path.
  - `save_scene{}` checks the pin, then the save engine writes the open scene's file by its path, so
    a root swapped in that instant is not caught. The output-path rule for scene text also judges
    by path.

### P5 as built (2026-12-10)

`sim_live_start`, `sim_live_stop` and `sim_seek` are shown for GuiFull, as they were for Headless (where
they still answer `supported:false`), and hidden for GuiReview. `SceneEditController` ("Playback an
external harness drives", the `Harness*` calls), `LiveSimulation`, `AgentSimulation`, `AgentRpc`,
`AgentHarnessEndpoint`, `AgentLoopbackHttpServer`. The in-app agent's verbs are unchanged: they use the
window's own calls, so they count as the user.

**Who owns playback.** At most one thing in a window is a harness's: the live run its session started,
and the playback clock while it plays that run. It carries the session's label. Everything else is the
user's. The rules are in the controller, where the window's buttons and the harness meet, and each check
is one step with what it allows (`mPlaybackControlMutex`).

| Event | Effect |
|---|---|
| `sim_live_start` | Attaches and plays once. Refused if anything is attached or playing, or the user is dragging the playhead |
| `sim_live_stop` | Ends the caller's own run only |
| `sim_seek` | Moves the caller's own run; with nothing playing or attached, the window's playhead |
| The user presses play, pause or stop, scrubs, or uses Live, Reset or Record | The run becomes the user's, as it is. The harness can no longer stop or move it, and no revoke ends it |
| The user does any of those while a harness's run is still being set up | The start is refused; nothing is attached |
| The user's own Live, Reset, Record or Stop live is still working | The harness is refused, as if the run were attached |
| The user holds a drag still, so that the watchdog has closed its undo group | Still a drag: the harness is refused |
| The run reaches its end | Playback stops; the run stays attached and the harness's |
| An edit (anybody's) changes what the run was set up from | The run ends. The edit's result, or the session's next one, carries `liveSimulation`, and the activity list has an entry |
| Any other edit, also one that rebuilds the scene | The run goes on |
| The session ends: revoke, Full -> Review, Off, scene switch, Save-As, DELETE, eviction, expiry | Clock stopped, run detached, baked cache shown again, playhead back where the user had it |

The last row is one mechanism: `IMcpSessionHost::OnSessionClosed` now carries the session's label, and
the endpoint answers it with `EndHarnessPlayback( label )`. A session cannot end without it. A client that
died sends no request to expire its session, so a thread of the endpoint looks every 5 s. Labels are not
reused: the session number goes on after Off.

**No solver is set up inside an edit.** An edit first compares what the run would be configured from now
(parameters, scene inputs' identities, consumer) with what it was; equal means nothing to do. That check
costs no setup, so the user's own edits are as fast with a live run attached as without one, theirs or a
harness's. If it differs, a harness's run ends (above) and a user's restarts as before. A harness's edit
under the USER's run restarts that run on another thread, because a revoke waits for the edit.

**Size.** A solver's schema estimates a setup without configuring it (`ParameterSchema::estimateSetup`:
time, and memory for the setup and every frame the run keeps). A harness's run must fit
`kHarnessSetupSeconds` (2 s) and `kHarnessRunBytes` (1 GiB); the user's is not limited. Measured for cloth
on the development Mac: 10,201 vertices 0.36 s and 897 MiB; 40,000 vertices 3.5 s and 3.4 GiB; 90,000
vertices 15 s and 7.7 GiB. Memory is the limit that binds, at about 11,000 vertices. A simulation that takes
another one's output as a scene input is refused, because learning that one's key configures it.

**The window's playhead.** Twice a second the window asks the library whether its playhead must show
something else (`SceneEditController::PollPlayhead`). It must after a harness moved it, and when an edit
put it outside the timeline. Bringing it back inside is not an undo step. (The first version copied the
scene time whenever nothing played and clamped it with a recorded scrub: with a shortened timeline that
undid the user's Undo and dropped their redo at every poll, with no harness connected.)

**`sim_seek` with nothing playing is allowed.** It moves the user's playhead. The playhead is view state,
the in-app agent can move it, and without it a harness cannot look at a baked frame (`read_viewport`).
It is listed in the activity list and refused whenever the user is using the timeline. The time is
clamped to the timeline.

**No undo step, literally.** The window's scrub path records each step, so playback would have pushed one
undo record per frame, cleared the user's redo, and after about 1,000 frames evicted their undo history.
A harness's playback and seeks go through the same path without the records
(`SceneEditor::SetSceneTimeWithoutHistory`). They leave both stacks alone, and edits are not refused
while a harness's run plays.

**Activity.** An accepted start, stop or seek is an entry with the client's label and no undo label.
Until the session does something else, its seeks are one entry ("to 0.04 s (40 calls)"), and so are its
starts and its stops of one simulation: a new `seq`, so a poll sees it, and the same `group`, which the
window uses as the row's identity. Two clients seeking in turn keep one entry each.

**Threads.** The in-app agent calls the controller from the main thread; the window's Live, Stop live and
Reset already call it from a background thread. The controller's locks, not a thread, are what makes
these calls safe, so a harness call runs on the endpoint's serve thread and nothing is sent to the main
thread. What bounds each wait:

| Wait | Bound |
|---|---|
| A solver configuring and publishing its first frame | On a thread of its own. The call gives up within about 10 ms when access is revoked or the user touches playback (and after 20 s in any case). The abandoned run ends on its own thread, within the 2 s the size limit allows |
| A solver's current step, when a run ends | None. The run is detached from the scene and its solver finishes the step elsewhere. A new start is refused, retriable, until it has |
| An edit of a harness's run | The check above, then the same detach |
| Closing the scene | An abandoned setup and a step in progress: about 2 s each at most. The user's own runs as before |
| A render that owns the scene | None. The verbs refuse, retriable. A revoke stops the clock and returns; the run is detached when the render ends |
| The live-run lock (a frame being shown, or the user's own live call) | 2 s, then refused, retriable |
| The window, in a revoke | The harness call in flight, then one frame's park; at most 2 s |

Reads a start makes on its own thread: the declaration, the consumer, the scene inputs and the topology
the consumer is bound to are copied under the scene lock. The topology was read after the lock was
released, which a bake that advanced could have raced; the restart after an edit read the geometry
manager without the lock. Both are fixed for the user's path too.

**Window.** The transport adopts a harness's playback: the button reads Stop, the playhead follows, and
the Simulations row offers Stop live. Adopting only reads; pressing the button is the takeover.

**Limits.** One live run for all harness sessions of a window together; `interactive` simulations only,
the rule the window applies; `fps` at most 1000; no loop, so playback ends with the run.

**What is left open, plainly.**
- Configuring a solver cannot be interrupted. After a revoke an abandoned one keeps its thread until it is
  done, and closing the scene waits for it. The size limit is an estimate, measured on one Mac: a slower or
  loaded machine takes longer in proportion.
- The estimate covers a cloth's vertices, frames, `pace_ms` and mesh colliders, and a rigid scene's bodies.
- The size limit covers live runs. `sim_list`, `sim_status` without a job, `sim_bake` and the Simulations
  panel learn a simulation's state by configuring it once per configuration, whatever its size. After an
  edit to a very large cloth the next of them takes that long, and a revoke waits for a call in flight.
  That was so before this slice.
- When an input of the user's own run shows another simulation's output, each edit still plans that
  simulation to learn its key.
- Closing the scene after a harness edited under the user's large run waits for that run's restart, as after
  the user's own edit.
- The app pausing playback for its own reasons (a production render, the in-app agent's render) counts as
  the user: the run then stays attached after a revoke. Stop live in the Simulations panel ends it.
- A client that dies without closing its session keeps its run until the session expires (30 minutes after
  its last call) or access is revoked. The `rise mcp` proxy closes its session when its input ends.
- A restart of the user's run (an edit of the simulation, a Reset) pauses the solver for a moment. A clock already
  at the latest frame can take that for the end of the run and stop; the run stays attached. This is how
  the window's own live runs behave too, and is not changed here.
- `render` does not follow the playhead: the agent's preview draws simulated geometry at the animation's
  start time. This is so in the app as well, and is not changed here. `read_viewport` shows the frame.

**Gates.** `AgentHarnessEndpointTest` section 13 (`--live` runs it alone), `AgentMcpAdapterTest` S3,
`AgentLoopbackHttpTest` S6, `AgentSkillsTest`.
**Measured** on the thread that calls `SetAccess`, 300 ms into the harness's call, and on the one that stops
the controller (`flag` with 100 vertices across):

| Case | Before: revoke / scene close | Now |
|---|---|---|
| The harness edits its run to 30,000 vertices | 2,014 / 63 ms | 1 / 0 ms: the run ends, nothing is set up |
| ... to 40,000 vertices | 3,322 / 68 ms | 1 / 0 ms |
| ... to `pace_ms` 10000 (10 s a frame) | 9,792 / 10,014 ms | 1 / 0 ms |
| A start of 40,000 vertices, revoked during its setup | 14 / 2,959 ms | 1 / 0 ms: refused by size |
| A start with `pace_ms` 10000, the same | 4 / 9,705 ms | 0 / 0 ms: refused by size |
| A start with a setup of 1.5 s, which the limit allows | | 7 / 1,190 ms |

**`tools/list`** (gate 62,000): GuiFull/Commit 51 tools, 59,678 bytes; Headless/Commit 52, 60,445;
Headless/Read 52, 61,373; GuiReview/Propose unchanged at 22 tools, 29,090.
