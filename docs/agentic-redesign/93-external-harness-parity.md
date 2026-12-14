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
   P4 raises the Headless/Commit, Headless/Read and GuiFull gates to 68,000: the four staged-build verbs
   cost 4.8 KB (a plan's elements are a nested schema), the list stood 1.7 KB under the old gate, and P1
   and P5 still add to it. The other rows keep their gates.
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
| P4 | Opt-in staged build; live-read safety for every routable verb | SHIPPED 2026-12-10; reviewed to zero P1 |
| P5 | Live simulation under Full control | SHIPPED 2026-12-11; reviewed to zero P1 |
| P6 | Guidance parity, viewport camera in `render`, the parity pin, strict arguments, the stress tool | SHIPPED 2026-12-10; reviewed to zero P1 |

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
  GuiFull: the same number of Undo steps as the in-app pass (build_element: one, where in-app has its root's
  too; see P4), each labelled `<client>: <verb> ...` and listed in the activity feed; output-path containment by the pre-check and by the commit veto alone;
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

### P4 as built (2026-12-10)

Library: `AgentSession`, `AgentRpc`, `AgentMcpAdapter`, `AgentSimulation`, `AgentSceneLifecycle`,
`AgentHarnessEndpoint`, `SceneEditController`, `Job` (a test probe). Guides:
`skills/tools/{file_build_plan,finish_element,reopen_element,place_element}.md`. Gates:
`AgentLiveReadTest` and `AgentStagedBuildTest` (new), `AgentMcpAdapterTest` [S3].

**Part A: no routable verb reads live scene state without the commit lock.**

- **What was raw** (all predating this arc, found by review, each a use-after-free when the window
  commits at that moment): session construction (`JobStartedEmpty_`), `add_fuzz`'s object sizes,
  `sim_param_get`, `sim_param_set` with an `occurrence`, and the path strings `save_scene` and
  `render_job_start` read while a Save As rewrites them.
- **The rule, in one place.** `AgentMcpAdapter` marks every session of an external class
  (`AgentSession::SetExternalHarness`). For those, `ReadLiveScene_` always parks, not only during a
  hand-off. Document walks use `ReadHeadDocumentCopy_`. The endpoint passes the controller to session
  construction. In-app, `ReadLiveScene_` just runs its body, as before.
- **The mechanism.** The public `Job` accessors that read live scene state (the managers, the Document, the head
  version, the load identity, the enumerations, the animations and variants, the simulation graph, the
  rasterizer registry) report to `Job::LiveReadProbe`, null in the product. Plain counters and render settings
  do not.
  `AgentLiveReadTest` installs a hook and calls every verb routable for GuiFull and GuiReview over a session
  the endpoint itself built. An accessor reached while nobody holds the controller's lock fails the verb; at
  that point the hook also commits from another thread, so under AddressSanitizer a regression is a
  use-after-free at the exact read. **A routable verb with no call in the test fails it**, so a verb
  unhidden later (P5) must join the audit. Its limit: it sees accessors, not a pointer kept past the lock;
  those were checked by reading.
- **The audit.** Run on the code before the fixes it found the reads above and nothing else. The per-read
  table is under P2; the rows P4 adds or changes:

  | Read | Protection |
  |---|---|
  | The document a new session classifies | a copy under the lock (`CopyAgentHeadDocument`) |
  | `add_fuzz`'s areas and boxes | `ReadLiveScene_`; a busy window refuses the call (`retriable`) |
  | `sim_param_get`, `sim_param_set`'s occurrence count | a copy |
  | The load identity (`save_scene`), the simulation identity (`render_job_start`) | `CstLoadIdentityPath`; `ReadAgentSimulationSceneIdentity` |
  | The visibility census's camera (reached once chunks are attributed) | `ReadLiveScene_`, or the park it already runs in |
  | `FinishElement`: candidates, form digest, blend scan | `ReadLiveScene_` and one copy, read before anything changes (in-app the retained Document, as before: `DocumentToWalk_`) |
  | `PlaceElement`: the parent chains, the box afterwards | `ReadLiveScene_` |
  | `TargetIsFormBearing_` | still not reached (its caller is inert without compulsion), converted all the same |

- **A batch never vouches for someone else's edit.** `insert_chunks` and `propose_patches` report the head
  their own last commit left, not one read back afterwards. When an edit by someone else fell between two of
  the call's commits (or before its only one), even that head contains it, so the version from before the
  call is reported, which makes the next guarded edit conflict. With nobody else editing the value is the
  one reported before.
- **`environment_scene` does not replace a dome bound meanwhile.** The binding is written only onto the head
  the pass left; the commit compares the versions under its lock, so there is no gap between look and write.
  Otherwise the painter lands unbound, and the result says so and how to bind it.
- **The chunk limit counts chunks.** Exactly 512 chunks followed by stray braces are applied.

**What an answer says (fix round; external sessions only).**

- **A root lands with its first object, or not at all.** The element's root object, and the detach of a
  composite's operands, used to be commits of their own ahead of the object they are for. That made the
  caller's own `baseHeadVersion` stale, left an empty root (and an undo step) behind a refused object or a
  build_element that landed nothing, and minted a root even when the base was stale. They are now COMPANIONS
  in the object's commit (`CstBatchEdit::companion`, `needs`): `Job::ApplyCstEditBatch` drops a companion none
  of whose elements landed, and the per-element fallback commits an element together with the companions it
  still needs. Every chunk declares each companion of the batch it relies on, also one made for an earlier chunk
  (`PlanInsertCompanions_`): a second composite on the same operands, an object that names the root itself. If
  the document without the dropped companions still does not derive, nothing is refused on its account: the batch
  goes element by element. `AgentStagedBuildTest` section 8 runs fourteen shapes through the batch, the fallback
  and a session without a plan, and requires the same verdicts. So an element's first object is one commit, one undo step and one activity entry; in-app it is
  still two or more, and the resulting document is the same.
- **`baseHeadVersion` covers the whole `insert_chunks` call.** It is compared before anything is checked or
  written, and again at the commit under its lock. A stale one is `conflict` for every chunk with nothing
  written. (Before, only chunk 0 was guarded and the rest landed.) `insert_chunk` into an element behaves the
  same way. In the per-element fallback the base guards the first commit; a later foreign edit does not stop the
  rest, and the version reported is then the one from before the call.
- **A plan never causes a refusal.** An operand of a composite may not have a parent, and RISE parents every
  object of an element, so the detach covers what a harness can write: operands that are composites themselves,
  a composite with a `parent` of its own, one sent before its operands, one made after the element is finished
  (it takes the operands' place under their root), and a patch that points a composite at another object of its
  element. In-app only `standard_object` operands inside the active element are detached, as before.
- **A banned chunk is refused alone.** `insert_chunks` still refuses a whole batch that carries an
  `ambient_light`, a frozen or deprecated construct, an escaping output path, an unconfirmed zero-area light or
  a rasterizer that is not allowed. The five passes now judge each chunk of an answer by those rules first and
  insert the rest (`InsertAnswerChunks_`).
- **No "see log".** `ScopedLogCapture` (thread-local, installed for the span of an external session's edit or
  `validate`) keeps the warnings and errors logged while one chunk is parsed and applied, and the derive puts
  them in its diagnostic. It works for every chunk kind because it is the derive, not the chunk, that does it.
  The refusal carries the reason in `message` and as an `issues` entry (`duplicate_name`, `invalid_value`, or
  `derive_failed` with `detail`). In-app texts are as they were. Diagnostics of an edit that landed but was
  `diagnosed`, and a scene that fails to load, still name the log.
- **`validate`** keeps its codes and positions whatever the wording: `DeriveToJob` reports which diagnostics are
  parameter failures (`outParameterFailures`), and those are classified from the document.
- **A patch that matches nothing** names the target or parameter, with suggestions (a name several chunks share
  is `ambiguous_target`, with their kinds), and says how to address a
  camera, film or rasterizer that has no name (empty target and its kind), instead of reporting that its output
  paths could not be checked.
- **`save_scene{copyTo}` into another folder** of a scene with a relative cache leads with that reason and
  names a copy beside the original.
- **`light_scene`** measures the lights it built first when the scene has more than 16.

**Part B: the staged build.**

- **Nothing is compelled.** An external session never has construction compulsion: not through its mode (the
  pin of doc 92 S2), and not if the pin were missing (`ConstructionCompulsionActive_` asks for the harness
  mark too). The plan gate, the part and clean-room refusals, the compose-phase bans and
  populate-before-render stay silent with a plan and without one, and nothing is counted towards them.
- **What a plan turns on** is the in-app bookkeeping, by the in-app code: the active element, attribution of
  every chunk created, the element's root object and automatic parenting, build_element on the plan's entry,
  finish_element's facts and two-panel isolate render, reopen_element, place_element, `render{target}`
  (advertised again), and the first full-frame render after the last finish as the render anchor. The
  resulting document equals the in-app one. The responses are written for a harness: no text about
  refusals, no echo of the plan; instead each element's prefix, root object and outline measurements, the
  calls that usually follow, and the outline grammar with examples in every outline error.
- **The life of a plan.** It is state of the client's own session.

  | Event | Effect |
  |---|---|
  | `file_build_plan` again | replaces the plan, its records and its sketches; first element active; the scene is untouched. A refused filing changes nothing |
  | `file_build_plan{elements:[]}` | ends it (`{filed:false, ended:true}`): back to ordinary editing |
  | The harness's turn ends | nothing: it does not cross the wire, and guessing would be worse |
  | A user edit, undo or redo | the plan, its phase and active element stay. A recorded chunk that is gone is left out and counted (`missingChunks`); if a redo brings it back it counts again |
  | `revert_to_revision` | as above; records come back with their chunks, unless their element is in no current plan |
  | `new_scene`, a scene switch, a Save As re-root, a change of access, a revoke | a new session, so no plan (`new_scene` says so) |
  | A second client | has its own plan, or none |

- **Tickets.** Filing, ending, finish_element, and reopen_element when it changes the active element retire
  the session's open hand-off tickets (`plan_changed`). A ticket is bound to the head version, which none of
  them moves, while its answer is recorded against whichever element is active when it lands.
- **`place_element`** commits through the controller as one batch: one undo step labelled
  `<client>: place_element ...`, one activity entry, the output-path veto and the revoke latch. It adds
  `status`, `headVersion` and an optional `baseHeadVersion`. Everything it read comes from one head, and the
  commit refuses any other (`conflict`, nothing written). `objects`, the count in `message` and `bbox` cover
  everything under the root, recorded against the element or not.
- **A scene-wide pass belongs to no element.** What `light_scene`, `populate_scene`, `environment_scene` and
  `frame_scene` add is neither recorded against the active element nor parented to its root (in-app it is).
- **A name used before.** The root object of an earlier build under the same name stays where it was put and
  new objects join it there. `file_build_plan` reports it per element (`existingRoot:{stands, objects}`).
- **Read-only.** Under `--read-only` the answer to `file_build_plan` offers only `finish_element`.
- **Busy window.** finish_element and place_element read the scene first; if the park is refused they change
  nothing, the element stays open, and `retriable` says whether to call again.
- **Bounds.** On top of the in-app counts (64 elements, 32 pieces, 512 outline points): names 128 bytes,
  pieces 256, notes 2,000, outlines 16 KB, 256 KB in all, valid UTF-8, and no two names with one chunk
  prefix. Responses go through `BoundReport` (36 KB, cuts on character boundaries, every omission counted);
  the one picture is an image block and is neither cut nor counted.
- **Visibility.** Headless/Commit and GuiFull; under Headless/Read all four are listed and `place_element`
  carries the read note, as in-app (filing a plan changes no document); no Propose posture has them.
  `tools/list` (P1 included): Headless/Commit 56 tools, 65,047 B; GuiFull 52, 62,723; Headless/Read 56, 66,004 (gate
  68,000); Headless/Propose 39, 45,524 (gate 62,000) and GuiReview 22, 29,090 (gate 30,000), neither changed by P4.
- **Prompt.** `rise_build_scene` for a session that commits recommends the plan and the five passes, says
  that nothing enforces them, and is shorter than before; the review and read-only texts name none of the
  verbs. The ground is added to the whole scene in all three, no longer listed as an element as well.
- **In-app is unchanged.** A driver printed every response of the in-app dispatcher over 104 configurations
  (with and without a controller, building and refining, with and without a completer, three autonomies, nine
  scripts of plan verbs, refusals past their give-up, compose-phase removals, placement, batches and
  simulation parameters; 1,664 calls, 244 images). Built against the code before P4 and after it, the two
  outputs are byte-identical, prompts and resulting documents included. `kToolDefs` is untouched. Repeated for
  the fix round against the merged branch, with a tenth script for what it touched (refusal texts, stale and
  fresh bases, composites, a banned chunk in each pass, more than 16 lights, refiling, wetness): 112
  configurations, 1,936 calls, byte-identical. Once more after the re-review (1,992 calls): byte-identical.
- **Residuals.**
  - finish_element's two renders hold the serial server like `render` does. A revoke between them skips the
    second.
  - A launch with `--agent-build-protocol=off` or `--agent-part-plan-gate=off` turns the bookkeeping off for
    external sessions too; filing says so.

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

### P5 as built (2026-12-11)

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

**No long setup inside an edit.** An edit first compares what the run would be configured from now
(parameters, scene inputs' identities, consumer) with what it was; equal means nothing to do. That check
costs no setup, so the user's own edits are as fast with a live run attached as without one, theirs or a
harness's. If it differs, a harness's run ends (above) and a user's restarts. It restarts inside the edit
when the setup is estimated at 0.25 s or less, else on another thread, as it always does after a harness's
edit. That thread holds no lock while the solver is set up: another edit, which only asks it to look again,
and the user's Stop do not wait for it. If the user stopped the run and started it again meanwhile, the new
run is left alone. A harness's edit ends the user's run only when that edit took it over the limits below: over
a limit, and more than just before the edit. Each edit of a harness is judged by itself, with no other edit in
between, so what the user enlarged is never put down to a harness whose edit meets the same restart. A run
that the user made too large for a harness restarts as after any edit.

**When a live run stops by itself** the reason is shown in its row of the Simulations panel until the run is
started again or, while it is still there, ended (`SceneEditController::LiveNotice`), whoever's run it was.
That holds for a harness's run that an edit ended too. If a harness had to do with it (its own run, or its
edit), the reason is also an entry in the activity list, and `liveSimulation` in that harness's next result.

**Size.** A solver's schema estimates a setup without configuring it (`ParameterSchema::estimateSetup`:
time, and memory for the setup and every frame the run keeps). A harness's run must fit
`kHarnessSetupSeconds` (2 s) and `kHarnessRunBytes` (1 GiB); the user's is not limited. Measured for cloth
on the development Mac (Configure, Start and first frame; peak memory): 10,201 vertices 45 ms and 112 MiB;
40,000 vertices 0.2 s and 0.4 GiB; 160,000 vertices 0.8 s and 1.5 GiB; 1,000,000 vertices 5.3 s and 9 GiB.
Memory is the limit that binds. A liquid runs live up to 32,768 cells; its estimate counts the marker
particles in the solver, and the particles and fields it publishes. A simulation that takes another one's
output as a scene input is refused.

**The limit on memory is hard.** An estimate can be wrong: liquids accepted at under 100 MB had used 3 to
8 GB. A live run keeps every frame, so what is stored is counted as it is stored, for every solver
(`InProcessHost::SetStoreLimit`: payloads plus 640 bytes an entry). A harness's run stops before the step that
may not fit, judged by its largest step so far and a quarter more; a step that turns out larger still is
refused inside, and nothing of it is kept. Then playback ends, the reason is told as above ("live run of
`pool` stopped: it reached the 1 GiB live limit; use sim_bake"), and what was stored stays playable until the
run is ended. The limit is on stored frames. The solver's own state comes on top, which the estimate bounds.

Measured with the estimate out of the way, played until the limit (1 m cubes):

| Liquid | Used before | Stored | Peak memory of the process | Estimate now |
|---|---|---|---|---|
| 32^3, 121 frames, `publish_particles` | 3.2 GB | 1,005 MiB, 56 frames | 1,181 MiB | 1.7 GiB: refused |
| 24^3, 2,900 frames, particles and fields | 7.6 GB and growing | 1,019 MiB, 181 frames | 1,082 MiB | 22 GiB: refused |
| 20^3, 121 frames, 256 particles a cell, published | 5.8 GB and growing | 968 MiB, 22 frames | 1,220 MiB | 9.5 GiB: refused |

**The user's own runs have no limit.** That is the rule for a run they start, and for a harness's run from the
moment they take it over: neither the estimate nor the store limit applies, and it grows until it is finished
or they stop it. A run that had already stopped at the limit goes on when they play it. Only one stopped inside
a step cannot go on, and says to reset it.

**Configure is cheap, or is not called.** The state of a simulation in `sim_list`, the Simulations panel and
the other status calls needs its cache key, and a key needs the solver's `Configure`, with the scene locked
and often on the window's main thread. A 400 x 400 cloth froze the window for 48 s. Three changes, all in
`SceneSimulationGraph`, the solvers and `Job::DescribeSimulations`:
- Cloth built a tree of millions of values to name two index spaces, and fitted an element frame for each
  rod by searching every triangle. Both are gone; the digests, and so every key, are the same. 400 x 400:
  0.45 s where it was 48 s.
- The validation cases behind a label (evidence) are no longer run for a status or a live run in memory:
  0.7 s for a cloth and 1.2 s for a liquid at default settings, 53 s for a liquid with `wave_cfl 0.01`. One
  that has been run and stored is used. Keys do not depend on them. Until a bake, `fidelityLimit` says the
  cases have not been run. A bake and a recorded live run still run them.
- What is still too large is not configured: over 2 s or 2 GiB by the estimate (a cloth of about 230,000
  vertices; `kInProcessConfigureSeconds`, `kInProcessConfigureBytes`). The key is `unknown`, the row's
  `error` is "too large to evaluate here (...); sim_bake works it out", and a cache that may or may not be
  current has the state `unchecked`, with its frames. What reads such a simulation, or is coupled with it,
  is not evaluated either. Several that are each under the limit are configured for up to 2 s in any ten;
  the rest read "not evaluated yet" and follow at later calls. What fails to configure is not tried again for
  a minute, then twice as long each time, so failures do not keep the others waiting. The panel asks again
  every second while it shows such a row.

**A bake of a simulation with no key** runs like any other: rise-sim configures it. What held the worker to
the document was the key (`--expect-key`). Without one it is now `--expect-configuration`: a digest of the
solver, its version and the authored parameters and couplings, and of the scene inputs' identities, which is
everything the key is made of. The worker computes it from the file and refuses a difference before it writes,
and says which part differs.
When the inputs cannot be read yet, or the simulation is coupled, only the first part is compared, and a
document with unsaved changes is refused as before. (A fire that has never been baked had no key either,
and nothing held its worker to the document's parameters. It is held now.)

**A cache that is current is recognised.** The worker leaves the same digest beside the cache with the key it
worked out (`rise-sim.scene.cbor`). A status that finds its own digest there, and that key in the cache, has
the key without configuring: after its first bake a large simulation reads `complete` in the panel, and
whatever reads it can be evaluated. Another digest, or none (an older cache), reads `unchecked`; Bake then
checks it in rise-sim, keeps it if it is current, and writes the record. Not for coupled simulations.

**Render jobs** check in their own process. The session still refuses a simulation it knows not to be
complete. It accepts an `unchecked` one, and the job configures every simulation of its snapshot before it
renders and ends `failed` with the reason if one is not current.

**The window's playhead.** Twice a second the window asks the library whether its playhead must show
something else (`SceneEditController::PollPlayhead`). It must after a harness moved it, after an undo or
redo moved the scene time, and when an edit put it outside the timeline. Bringing it back inside is not an
undo step. (A redo after such a correction had left the viewport at 8 s and the playhead at 5 s.) (The first version copied the
scene time whenever nothing played and clamped it with a recorded scrub: with a shortened timeline that
undid the user's Undo and dropped their redo at every poll, with no harness connected.)

**`sim_seek` with nothing playing is allowed.** It moves the user's playhead. (Since doc 94 Q4 the session's end
puts it back where the user had it, unless the user moved it since: the playhead lease, shared with `timeline`.) The playhead is view state,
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
| A solver's current step, when a run ends | None. The run is detached from the scene and its solver leaves the step on another thread, at its next iteration. A new start is refused, retriable, until it has |
| An edit of a harness's run | The check above, then the same detach |
| Closing the scene; the user's Stop live and Reset | A step in progress: one Newton or linear-solver iteration of a cloth, one pressure or viscosity iteration of a liquid, not the step (which a harness's iteration settings could stretch to minutes). Closing also waits for a setup that is going on, which cannot be interrupted: within the 2 s of the size limit for a harness's run, and for a user's run a harness edited |
| A status call or the panel's refresh | Configuring what the estimate lets through: 2 s in any ten |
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
the rule the window applies; `fps` at most 1000; no loop, so playback ends with the run. No coupled
simulation (a `simulation_group` member or a `port_source` simulation; the rule of
[MULTI_SIMULATION_MOLECULAR_INTERACTION.md](../MULTI_SIMULATION_MOLECULAR_INTERACTION.md) Phase 0 slice 1f,
merged after P5): the refusal names the run to bake with `sim_bake`. An edit that makes a harness's run
coupled, or removes its consumer, ends it as any edit of its setup does, but its `liveSimulation` gives that
reason instead of "call sim_live_start again", which would be refused. Likewise in a status: a group member
with `port_source` lines of its own is refused, in its row and in its group's, whatever the sizes; the limits
of a status never leave that refusal `unchecked`.

**A solver can be abandoned.** `ISimulationSolver::Abandon` (additive) asks for the end of a step from inside
its iterations, for good: the solver can only be destroyed afterwards. It is used only where the run is being
thrown away. A solver that is not abandoned computes what it did: seven test scenes, baked to their sixth
output step before and after, are equal in every frame, manifest and checkpoint.

**What is left open, plainly.**
- Configuring a solver cannot be interrupted. After a revoke an abandoned one keeps its thread until it is
  done, and closing the scene waits for it. The limits are estimates, measured on one Mac: a slower or
  loaded machine takes longer in proportion.
- Nor can `pace_ms` (a sleep inside a step, for tests; it counts towards the 2 s), one collision search of a
  self-colliding cloth, or a rigid scene's step (its solver has no expensive iteration to leave).
- The estimates cover a cloth's vertices, frames, `pace_ms` and mesh colliders, a rigid scene's bodies, a
  liquid's cells and frames, and a premixed burner's cells. Hashing a scene input's mesh is not estimated:
  it is done once for each geometry, as before.
- A coupled simulation over the limits stays `unchecked` after its bake. Its state in the panel says so, and
  a render job still checks it.
- When an input of the user's own run shows another simulation's output, each edit still plans that
  simulation to learn its key, within the limits above.
- The user's own edit, Live or Reset of a large simulation of theirs sets it up as before. Closing the scene
  waits for a restart of it that is going on.
- The app pausing playback for its own reasons (a production render, the in-app agent's render) counts as
  the user: the run then stays attached after a revoke. Stop live in the Simulations panel ends it.
- A client that dies without closing its session keeps its run until the session expires (30 minutes after
  its last call) or access is revoked. The `rise mcp` proxy closes its session when its input ends.
- A restart of the user's run (an edit of the simulation, a Reset) pauses the solver for a moment. A clock already
  at the latest frame can take that for the end of the run and stop; the run stays attached. This is how
  the window's own live runs behave too, and is not changed here.
- ~~`render` does not follow the playhead: the agent's preview draws simulated geometry at the animation's
  start time.~~ Fixed by doc 94 Q4: a window session's `render` and `render_job_start` render the moment the
  playhead shows (the app's own production render already did; the `SceneBindsSimulatedMesh` bug that made it
  miss some scenes is fixed there too).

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

(Measured before Configure became cheaper: a cloth of 40,000 vertices and 121 frames now fits the limits, and
sets up in 0.2 s.)

| Case (a cloth of 400 x 400, or of 151 x 151 with `newton_iterations 1000`, `cg_iterations 1000000` and tiny tolerances) | Before | Now |
|---|---|---|
| The panel's refresh after a harness makes the 400 x 400 cloth | 48 s | 0.45 s once, then under 1 ms. At 500 x 500, which is not evaluated: under 1 ms |
| A revoke during `sim_list` of it | 47.6 s | 0.47 s during the first one. At 500 x 500: 3 ms |
| Closing the scene in the middle of an expensive step | 122 s | 2 ms (`pcg`), 6 ms (`direct`) |
| The user's unrelated edit while their run restarts after a harness's edit | 5.9 s | 3 ms and 19 ms, with a setup of 1.5 s going on |

**`tools/list`** (gate 68,000, with P4's verbs): GuiFull/Commit 55 tools, 64,539 bytes; Headless/Commit 56, 65,306;
Headless/Read 56, 66,263; GuiReview/Propose 22 tools, 29,141 (gate 30,000).

### P6 as built (2026-12-10)

Library: `AgentMcpAdapter` (strict arguments, instructions, prompts), `AgentRpc` (`SetExternalSurface`, the camera facts), `AgentSession` (`ReadSkill`, `ReadCameraFacts`, the two P4 leftovers), `SceneEditController` (`SnapshotViewportCameraForParkedRead`), `AgentChatCodecs` (`ChatToolNames`, read by the pin only). Guides: `skills/agent/working-with-rise.md`, a paragraph each in `skills/tools/{render,read_viewport}.md`. Tool: `tools/harness_stress.py`. Gates: `AgentMcpAdapterTest` [P6], `AgentSkillsTest`, `AgentViewportReadTest`, `AgentStagedBuildTest` section 8. `kSystemPrompt` and `kToolDefs` are untouched.

**1. The parity pin.** `AgentMcpAdapterTest` [P6] takes every name in `kToolDefs` (through `ChatToolNames()`, a new accessor beside the fingerprint; the table itself is not edited) and requires it to be listed by `tools/list` and routable (not -32601) for Headless/Commit and GuiFull/Commit, except an explicit table. Each exception names the classes it applies to and gives a reason; an exception that is no longer true (the verb is routable, or listed) fails the test, so the list cannot outlive its gap.

| Exception | Classes | Reason |
|---|---|---|
| `ask_user` | Headless, GuiFull | in-app only: it puts a question card in the chat panel; a harness talks to its own user |

**2. Strict arguments.** For Headless, GuiFull and GuiReview a `tools/call` whose `arguments` hold a key the tool's listed schema does not declare is `-32602`, before the dispatcher runs: `Invalid params: unknown argument 'document' for validate. Closest valid name: 'text'. Valid names: text. Nothing was run.` The valid names are read from the `inputSchema` that `tools/list` serves for the same class and autonomy (`CompactTool` over `BuildToolsListFull`, built once per class, autonomy and tool), so the two cannot drift: a property a class hides is refused, one it lists is accepted. The closest name is by edit distance.
- **Covered:** the top level of every verb, and nested objects wherever the schema spells their members: `patches[]`, `elements[]` (file_build_plan), `camera` (render, query_object_at, compare_to_reference), and any other object schema with `properties`; the path is in the message (`patches[0].valu`, `camera.fovv`).
- **Not covered:** an object schema with no `properties` is opaque and passes: `baseHeadVersion` (an object or a version the dispatcher parses itself). `_meta` is accepted at the top level of `arguments` (the protocol's key; it lives in `params` and is never forwarded). Values are not checked here; the verbs do that.
- **Accepted before, refused now, on purpose:** `render{async}` (async is not offered to external sessions, and the tool text says so), `render{pinned}` for Headless (it has no controller), `render{target}` where no plan is offered.
- **Audit of every verb** against its schema (the keys each handler reads, by script over `AgentRpc.cpp`, `AgentSimulation.cpp`, `AgentSceneLifecycle.cpp`, plus the nested `camera`, `patches[]` and `elements[]` readers): no argument that works today was missing from a schema, so none was added. The one near miss, `async`, is deliberate. The test sends every declared property of every listed tool and fails if any is refused as unknown.
- A test fixture sent `description` to `set_reference_image` and `name` to `imagine_scene` (one argument object for two verbs); it was wrong and is fixed.
- In-app (`InProcess`) behaviour is unchanged: an unknown argument is ignored as before.

**3. Guidance parity.** `skills/agent/working-with-rise.md` (8.1 KB) carries what `kSystemPrompt` tells the in-app agent and an external harness never saw: co-editing and ground truth, batching `read_schema`, choosing the mutation path, what to verify by kind of change (and what not to render), the build cadence, relational constraints must be seen, capability scope and chunk mechanics (empty `target` with `kind` for an unnamed chunk, `remove_chunks`, no rename, camera swap order), and then what is true only externally: the passes answered in a subagent, `save_scene`, render jobs, `sim_bake`, reference and target images. No provider talk, no in-app tool, no hidden verb (the test scans the guide for every tool name and requires each to be callable under both classes).
- **Where it lives, and why there.** `skills/agent/`, because that is where `read_skill` looks and where the GUI bundle picks it up (the Xcode project bundles the whole `skills/` folder as a folder reference, so a new file needs no project edit). But the in-app index is built from the same directory (`AgentSession::ReadSkill()` -> `RenderSkillIndex` -> the in-app system prompt), so a new file there would change the in-app prompt. `ReadSkill` therefore takes `externalSurface` (false by default): a skill in `kExternalOnlySkills` is neither listed nor fetchable without it, and with it is listed FIRST. Only `AgentRpcDispatcher::SetExternalSurface(true)` (set by `AgentMcpAdapter` for every non-InProcess class) turns it on. The in-app index, `RenderSkillIndex`, and the system prompt are byte-for-byte what they were; `AgentSkillsTest` pins that.
- **Pointers.** `instructions` (one line, "FIRST read_skill{name:"working-with-rise"}"; the waiting proxy's text too), the `rise_build_scene` prompt (every posture), and the first row of the `read_skill` index and of `resources/list`. `instructions` stays within 1,200 bytes: Headless 1,184 (it was exactly 1,200; the posture sentences were tightened to make room), GuiFull 1,197, GuiReview 748, InProcess 563 (no pointer: it has no guide), all measured by the test.

**4. Viewport parity.** For GuiFull and GuiReview, `render` results carry `renderCamera` (`source` scene, override, view or auto; `kind`, `location`, `lookat`, `up`, `fov` in degrees, and `name` or `view`), `viewportCamera` (the primary pane's effective camera: `source` `scene_camera` or `free_fly`, the same fields, `name` only for the scene camera, `pane`) and `sameView` (both have a pose and location, look-at and fov agree to 1e-6). `read_viewport` carries `viewportCamera` for the pane the frame came from.
- **Reads are parked.** `SceneEditController::SnapshotViewportCameraForParkedRead` reads the pane's override camera or the scene camera under `mMutex` with the render parked, as `SnapshotPaneSetForParkedRead` does. In `read_viewport` it runs inside the same `RunPreviewRenderParked` closure as the frame copy, so the pose is that of the frame; in `render` it is one extra parked read after the render (`AgentSession::ReadCameraFacts`), which can be refused (`viewportCamera:{available:false, reason}`; the render's own result is untouched). A named view's pose is read from the controller's own store outside the park, as the render reads it. `AgentLiveReadTest` stays green.
- **In-app is unchanged**: the fields are added only when `AgentRpcDispatcher::ExternalSurface()` is set, and `AgentViewportReadTest` asserts an in-app `read_viewport` and `render` have neither. Headless has no controller and adds nothing.
- Measured: a free-fly pose set with `SetViewportPose` is reported `free_fly` with its own location, and a scene-camera render then says `sameView:false`.

**5. P4 leftovers.**
- **(a) A refused composite sent before its operands.** The operands are left unparented while the composite stands in the batch (parenting them would break it), so when it is refused they hang under no root and `place_element` skips them; the note said "It is an operand of `c1`" although `c1` was refused. A document cannot parent an object to a root declared after it, so RISE cannot parent them afterwards without removing and re-inserting them. The note is now true and says what to do: "It was to be an operand of `c1`, which was refused, so it hangs under no root object yet and place_element will not move it. Send a corrected `c1` again: as an object of the element it is parented to `<root>`, and its operands go with it. Or remove_chunk this one and insert it again...". Doing the first works and is tested (the corrected composite lands under the root and `place_element` moves it). A composite that landed keeps the old note.
- **(b) Plan inserts re-parsed the document for every chunk.** `PlanInsertCompanions_` read and parsed the whole document for each chunk of a batch. It now does so only for a chunk that can have something to plan from it: a composite, or an object that would hang under the root. Painters, materials and geometry cannot. Measured on `rise mcp --new` (3,000 chunks in the scene, 60 painters in one `insert_chunks` call, on the development Mac): without a plan 4.33 s; with a plan before the change 5.33 s and 5.47 s (+23% to +26%); after, 3.83 s and 3.90 s against 3.88 s without a plan (no measurable cost). (The review's 6,000-chunk scene takes minutes to build here, quadratic in the chunk count; the 3,000-chunk one shows the same effect.)

**6. `tools/harness_stress.py`.** The supervisor's stress test as a repeatable tool: `tools/harness_stress.py <rise>` (standard library, a few seconds). It asserts on every result, checks stdout is only JSON, prints a timing table, exits 0, 1 (an assertion failed) or 2 (the server died). See [EXTERNAL_HARNESS.md](../EXTERNAL_HARNESS.md) for what it drives.

**Gates and sizes.** `tools/list` is unchanged by P6 (no schema changed): Headless/Commit 56 tools, 65,047 bytes; GuiFull 52, 62,723; Headless/Read 56, 66,004 (gate 68,000); Headless/Propose 39, 45,524; GuiReview 22, 29,090. `instructions`: see 3.

**Red-proofs.** Each guarantee was broken by a temporary hand edit and the named assertions failed; the edit was then reverted (`git diff` empty).

| Mutation | Failing assertions |
|---|---|
| strict-argument check skipped (`if( false && ...)` before `UnknownArgumentMessage`) | `AgentMcpAdapterTest`: "P6 <class>: validate{document} is -32602", "the refusal names the argument, the closest valid one and the list", "a verb with no arguments says so", "an unknown key inside patches[0] / elements[0] / render.camera is named with its path", "render{async} is refused" (each for Headless, GuiFull, GuiReview). `tools/harness_stress.py`: "validate{document} is -32602 and names 'text'", "an unknown key inside patches[0] is named with its path", "place_element{scal}...", "sim_bake{simulaton}...", exit 1 |
| `scene_inventory` hidden from the external classes (parity, direction 1) | "P6 Headless/Commit: in-app tool 'scene_inventory' is listed and routable for an external session (add it, or list it in kExceptions with a reason)", the same for GuiFull/Commit, "P6 the guide names 'scene_inventory', which both ... can call", the S3 tool counts |
| GuiFull stops hiding the three live-simulation verbs (the P5 exception goes stale, direction 2) | "P6 GuiFull/Commit: 'sim_live_start' is a listed exception (P5, remove on merge: ...) ..." for each of the three (the text then said "is still hidden"; it now says the exception is stale and to delete it), "S9 GuiFull hides 'sim_live_start'" |
| the external-only guide listed in the in-app index (`if( !externalSurface ) continue;` removed) | `AgentSkillsTest`: "P6: the in-app index does not list working-with-rise", "P6: the in-app system prompt's skill index does not mention working-with-rise", and 27 more (the seed-skill list); `AgentMcpAdapterTest`: "P6 InProcess read_skill index does not list the guide", "P6 InProcess resources/list does not list the guide" |
| `renderCamera` / `viewportCamera` added to an in-app render (`mExternalSurface &&` dropped) | `AgentViewportReadTest`: "P6: an in-app render has neither renderCamera nor viewportCamera (result unchanged)" |
| `viewportCamera` not emitted by an external `read_viewport` | `AgentViewportReadTest`: "P6: an external read_viewport carries the scene camera the pane shows (location, lookat, up, fov, name): null", "P6: a free-fly viewport is reported as free_fly with its own pose" |
| the refused composite's operand note left as it was (`ExplainOrphanedOperands_` not called) | `AgentStagedBuildTest` section 8, Headless and window: "operand 1 / 2 says it is outside the element and what to do" (four) |
| the head parsed for every chunk again (`needHead = true ||`) | not an assertion: the measurement in 5(b), 5.3 s against 3.9 s |
| `tools/harness_stress.py` against a binary that prints a non-JSON line and exits | "stdout carried only JSON (1 stray lines)", "SERVER DIED", exit 2 |

**Suites (final tree, this worktree).** `AgentMcpAdapterTest` 7,220, `AgentViewportReadTest` 368, `AgentStagedBuildTest` 742, `AgentSkillsTest` 624, `AgentLiveReadTest` 353, `AgentCliStdioSuiteTest` (13 + 40), `AgentCompletionHandoffTest` 649, `AgentHarnessEndpointTest` 298, `AgentLoopbackHttpTest` 230, `AgentSaveSceneTest` 162, `RenderJobManagerTest` 221, `AgentAutonomyPolicyTest` 404, `AgentChatLoopTest` 2,002, `AgentReadValidateTest` 436, `AgentChunkCrudTest` 4,550, `AbiAndCodeInvariantsTest` 428, `BuildParityTest` 36 assertions, all passing; `tools/harness_stress.py` 67 checks. Build warnings: none, in `make all` and in every `build-test/<Name>` log.

#### P6 fix round (independent review: one P1, three P2s, P3s)

This section supersedes the wording above where they differ (the camera facts in 4, the note in 5a, the guide size in 3).

**P1: the reported cameras ignored orbiting.** `CaptureCameraSnapshot` reports the STORED location, look-at and up. An orbit (`OrbitCamera`) changes only `target_orientation`, a roll only `orientation`, and a scene camera authored with `orientation`, `target_orientation` or `theta` / `phi` has the same property, so `viewportCamera` and `sameView` reported the unchanged pose after the user orbited. Now:
- `SceneEditController::SnapshotViewportCameraForParkedRead` also records an `EffectivePose` of the pane's camera and of the scene camera, from the live frame (`CameraCommon::GetCameraFrame`): the eye, a look-at point along the frame's forward direction at the stored look-at distance, and the frame's up (roll included). `AgentSession::CameraFactsFromSnapshot` reports that, plus `optics` where the kind has any (orthographic scale, thin-lens focal length, sensor size, f-stop, focus distance, tilt and shift, fisheye scale).
- `sameView` compares kind, eye, viewing direction (not the look-at point, which depends on a distance nobody renders), up, fov and optics.
- A `camera` argument of an external session now replaces the camera's orbit and roll (`orientation` and `target_orientation` are set to zero for the call, in `render`, `query_object_at` and `compare_to_reference`), instead of stacking on them: an orbited camera given location / lookat / up would otherwise be orbited a second time. In-app calls are untouched (the zeroing lives in `AgentRpc`, behind `ExternalSurface()`). For `override`, what the call does not name keeps the STORED up. A named view's pose is reported only when it carries no orbit or roll of its own.
- Every reported camera carries `cameraArgument`, the pose in the form `render{camera}` takes (strings `"x y z"`, `fov`), so a harness can pass it straight back; the arrays stay for reading (P3).
- **Tested by rendering, with the real gestures.** `AgentViewportReadTest` `RunEffectiveCameraRoundTrip`: the camera is orbited by the `OrbitCamera` tool and rolled by the `RollCamera` tool through the controller's pointer path (never by editing fields), and also authored with `orientation` + `target_orientation`, and with `theta` + `phi`. Each case renders the scene camera (A), renders again with the reported `cameraArgument` (B), and with the STORED pose (C), on an off-centre scene at 48x36, `quality:"draft"` (deterministic: the noise floor is 0). B equals A in every case (mean absolute difference 0.00000); C does not (0.027 orbit, 0.070 roll, 0.249 authored orientation, 0.061 theta/phi). The reported pose is checked to differ from the stored one (orbit: 2.70 in location; roll: 0.35 in up).

**P2-1: `free_fly` was a guess** (`cam != sceneCam`). `viewportCamera.source` is now the pane's vantage: `scene_camera` (the active camera or one named scene camera; `name`), `free_fly` (no name) or `named_view` (`name`). Tested with a captured named view bound to the primary pane, and a pane bound to a named scene camera.

**P2-2: the guide's posture paragraph.** `## Your posture`: Full control and headless Commit apply edits; Review stages them (`status:"staged"`, the user approves in the window, re-read afterwards, the build verbs and passes are not offered); Read refuses; an untitled scene has no project root, so saves, bakes, render jobs and reference images are refused until the user saves it. The undo-step sentence is qualified (a batch that lands together is one step; chunks applied one at a time can be several). 8,135 bytes.

**P2-3: the second direction of the argument audit.** `AgentMcpAdapterTest` reads `AgentRpc.cpp`, `AgentSimulation.cpp` and `AgentSceneLifecycle.cpp` (from the repository root) and, for each verb block, collects the keys read from `params` (`params.find/get/has("k")`, `Parse...(params, "k")`, `ParseJobId`); every key must be a property some external class lists for that verb. Two reasoned exceptions: `render.async` (not offered; refused as unknown on purpose) and `replace_geometry_scaffold.tone` (read only to refuse `volume_bank` with its real reason). Each exception also fails when its key is no longer read. It audits 40+ verb blocks.

**P3.**
- `replace_geometry_scaffold{tone}` is accepted by the strict check and reaches the verb, which answers with its real refusal (volume_bank cannot replace a form) instead of "unknown argument 'tone'". Not added to the schema (it would advertise an argument the verb refuses). `tools/list` is unchanged.
- The orphan-operand note is decided on the document as it stands after the batch: if any composite uses the object, the note stays as it was, so a same-named duplicate composite that was refused beside the one that landed no longer turns the landed twin's operands into "orphans". Tested.
- Guide: an empty `diagnostics` array "means the chunks parse and derive (it does not check the document's `RISE ASCII SCENE` header line)"; the untitled-scene paragraph above.
- `tools/harness_stress.py`: the docstring says about 5 seconds; `main` runs the session inside `try` / `finally`, so any unexpected exception (the script's or an answer's shape) is reported as a failure, the summary prints, the project is cleaned up and the exit status is 2; `RISE_MEDIA_PATH` is the repository the script lives in, never an inherited value (`--media-path` overrides); with `RISE_MEDIA_PATH=/nonexistent/` inherited it still passes 67 checks.
- The waiting-mode `instructions` no longer say "FIRST read_skill{...}" (nothing can be read yet): "Once a RISE window is attached, read_skill{name:"working-with-rise"} first."

**Red-proofs of the fix round.** Each by a temporary edit, then reverted (`git status` clean):

| Mutation | Failing assertions |
|---|---|
| `EffectivePoseOf` returns false (the stored pose is reported again) | `AgentViewportReadTest`: "P6 <orbited / rolled / authored / theta-phi>: the reported pose is the effective one: it differs from the stored location/up", "the render and the viewport are the same view", "an override of the reported camera is sameView:true", the P6 read_viewport and scene-camera render checks |
| the external `camera` stops zeroing orbit and roll (`ExternalEffectiveCamera`) | for all four cases: "the reported camera, passed back, draws the same picture" and "the stored pose would not have (it draws a different picture): the test discriminates" (8) |
| `cameraArgument` not emitted | for all four cases: "an override of the reported camera is sameView:true against the viewport" (4; the render with a missing camera then equals the scene camera, the others fail first) |
| `sameView` ignores up | "P6: the same eye, direction and fov with the camera rolled is sameView:false (up counts)" |
| `source` always `free_fly` | "P6 vantage: a pane showing a named view is named_view with its name", "a pane bound to a named scene camera is scene_camera with that name" |
| `IsReadForItsRefusal` returns false | "P6 replace_geometry_scaffold{tone} is not refused as an unknown argument" |
| a handler reads `params.find("bogus_argument")` | "P6 source audit: src/Library/Agent/AgentRpc.cpp: 'read_viewport' reads argument 'bogus_argument' that no external class lists" |
| the head check dropped from `ExplainOrphanedOperands_` | `AgentStagedBuildTest` section 8: "an operand of a composite that landed keeps its note", "a refused duplicate of the composite does not make its landed twin's operands orphans" (headless and window) |
| the posture paragraph removed from the guide | "P6 the guide says what each posture does (applies, stages, refuses) and that an untitled scene has no root" (three classes) |
| the waiting instructions as before | "P6 the waiting proxy says to read the guide once a window is attached" |
| `harness_stress.py`: `raise RuntimeError` inside `run` | summary printed, "unexpected exception in step ...", exit 2 |

**Suites (fix round, final tree).** `AgentMcpAdapterTest` 7,273, `AgentViewportReadTest` 463, `AgentStagedBuildTest` 744, `AgentSkillsTest` 624, `AgentLiveReadTest` 353, `AgentCliStdioSuiteTest` (13 + 40), `AgentCompletionHandoffTest` 649, `AgentHarnessEndpointTest` 298, `AgentLoopbackHttpTest` 230, `AgentSaveSceneTest` 162, `RenderJobManagerTest` 221, `AgentAutonomyPolicyTest` 404, `AgentChatLoopTest` 2,002, `AgentReadValidateTest` 436, `AgentChunkCrudTest` 4,550, `AbiAndCodeInvariantsTest` 428, `BuildParityTest` 36, and for the camera ops `SceneEditorBasicsSuiteTest` 85, `ViewportConfigAndPoseSuiteTest` 530, `ViewportPaneSchedulerTest` 909, `SceneEditorCancelRestartTest` 14, `SceneEditTransactionTest` 274, `AgentRenderAsyncTest` 850; all passing, no build warnings; `tools/harness_stress.py` 67 checks. `tools/list` sizes unchanged (Headless/Commit 56 tools, 65,047 bytes; GuiFull 52, 62,723; Headless/Read 56, 66,004; Headless/Propose 39, 45,524; GuiReview 22, 29,090); `instructions` Headless 1,184, GuiFull 1,197, GuiReview 748, InProcess 563.
