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
| P1 | `sim_bake` unhidden; requester-labelled bakes; scoped `sim_cancel`; revoke stops harness bakes | in implementation |
| P2 | Completion hand-off for the five clean-room verbs | implemented (see "P2 as built") |
| P3 | Read jail, `set_reference_image`, `compare_to_reference`, `imagine_scene` by file | in implementation |
| P4 | Opt-in staged build | planned |
| P5 | Live simulation under Full control | planned |
| P6 | Guidance parity, viewport camera in `render`, the parity pin, guide update | planned |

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
  `tools/list` gate: see `AgentMcpAdapterTest` [S3] (48 tools, 55,519 B at Headless/Commit; 43 tools, 52,425 B at GuiFull; 56,418 B at Headless/Read; gate 62,000).
