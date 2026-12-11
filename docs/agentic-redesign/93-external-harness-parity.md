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
| P2 | Completion hand-off for the five clean-room verbs | in implementation |
| P3 | Read jail, `set_reference_image`, `compare_to_reference`, `imagine_scene` by file | SHIPPED 2026-12-10; reviewed to zero P1 |
| P4 | Opt-in staged build | planned |
| P5 | Live simulation under Full control | planned |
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
