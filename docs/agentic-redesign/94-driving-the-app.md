# 94 — Driving the app: a Full-control harness can do what the user at the window does

Status: IN PROGRESS (Q1 and Q3 built 2026-12-11, pending review). Follows [92](92-external-harness-surface.md) (the external surface) and
[93](93-external-harness-parity.md) (parity with the in-app agent). 93 gave a connected harness everything
RISE's own agent can do. This doc goes further, at the owner's direction (2026-12-11): "add all the
necessary features needed for you to drive the app through MCP. That is the ultimate end goal."

## 1. Owner rulings (2026-12-11)

1. **The window's scene can be opened, created and closed by a Full-control harness.** This lifts doc 92
   §3.2's "no `load_scene` in the GUI". Paths stay inside the project-root jail (doc 92 S7, doc 93 P3).
2. **Unsaved work is never discarded by a harness.** `open_scene`, `new_scene` and `close_scene` are refused
   while the window has unsaved changes. The harness calls `save_scene` first (which keeps its backup) or asks
   the user. There is no `discardUnsaved` under GuiFull.
3. **Undo and redo act on the shared history, as the user's Cmd-Z does.** A harness may undo the user's last
   edit as well as its own. Each step stays labelled with its author, every harness undo or redo appears in
   the Harness activity list, and redo brings the step back.

Unchanged and still user-only (doc 92 S9, §3.4; doc 93 §1, Decision 1): the Harness access mode, Revoke,
Allow Full Control, approving proposals, provider keys, trusting a cache location, cancelling or pausing the
user's own render, and taking over playback the user started (doc 93 P5).

## 2. Gap inventory (2026-12-11)

From a read of the macOS app (`build/XCode/rise/RISE-GUI/`, its bridge) against the GuiFull tool list.

| Area | Missing today |
|---|---|
| Observe | selection, dirty flag, loaded path, undo/redo labels, playhead/range/fps/playing without a live run, viewport mode/X-ray/tool, the window's own render state and progress, named views, recent files, log drawer lines, panel errors, Harness activity |
| Documents | open, new, close (Clear Scene) in the window; Save As stays `save_scene{copyTo}` (no re-root) |
| History | undo, redo |
| Timeline | play, pause, stop, seek, status for any animation (today only a live simulation run) |
| View | camera pose / free-fly, named views (capture, restore, update, delete), active scene camera, viewport mode and X-ray, selection |
| Render and simulation | animation and region render jobs, resuming a partial bake, live reset and record |
| Graph | legality-checked rewire (cycle checks), duplicate |

Pure presentation stays out: panel visibility, theme, layout, node positions, gizmo drawing.

## 3. Slices

| Slice | Content | Status |
|---|---|---|
| Q1 | `app_state` (everything in the Observe row) and `read_log{since}`; the GUI→endpoint plumbing the later slices reuse | SHIPPED 2026-12-11, pending review |
| Q2 | `open_scene`, `new_scene` and `close_scene` in the window under rulings 1–2; the session re-arms on the new scene | planned |
| Q3 | `undo`, `redo` under ruling 3 | SHIPPED 2026-12-11, pending review |
| Q4 | Timeline transport for any animation; the P5 takeover rules hold | planned |
| Q5 | View control, named views, scene camera, viewport mode, selection | planned |
| Q6 | Animation and region render jobs; bake resume; live reset and record | planned |
| Q7 | Graph rewire and duplicate with the canvas's legality checks | planned |
| Q8 | Guide, parity statement, stress tool coverage, docs | planned |

Each slice: red-proof every guarantee, independent adversarial review to zero P1, merge, then gate.
New verbs are GuiFull-only (Headless answers `supported:false` where a headless analogue does not exist) and
go through `IsRoutableTool` (advertised ⇔ routable). The `tools/list` byte gate is 68,000; prefer one verb
with an `action` enum over several near-identical verbs, and trim before raising a gate.

### Q1 as built (2026-12-11, pending review)

`app_state{}` and `read_log{since?, limit?}`. Library: `AgentAppState` (new: the two verbs, `undo` / `redo`, the
log ring), `SceneEditController` (`PublishHostWindowState`, `ReadHarnessAppState`), `AgentRpc` (dispatch, read-safe),
`AgentMcpAdapter` (schemas, routing). App: `RenderViewModel.publishHarnessWindowState` (the half-second poll),
`RISEViewportBridge.publishHarnessWindowState:`, `RISEHarnessEndpointBridge.noteLogDrawerCleared`. Guides:
`skills/tools/{app_state,read_log}.md`. Gates: `AgentHarnessEndpointTest` section 14 (`--q` runs it alone),
`AgentMcpAdapterTest` S3/P6, `AgentLiveReadTest`, `AgentSkillsTest`.

**Two sources, one rule: the endpoint never calls back into the window.** What the library owns is read on the
endpoint's thread under the lock that guards it. What only the window knows, and what only its main thread writes,
is pushed by the window's existing half-second poll (`pollRefinementState`) into a leaf-locked board in the
controller; a harness reads the board. Nothing waits for the main thread, and the main thread never waits for a
harness (the push copies a small struct under a leaf lock).

| Field | Read from | Lock / wait |
|---|---|---|
| `scene.path`, `untitled` | the path the window declared (`AttachScene`; "" untitled), as `save_scene` reports it | none |
| `scene.unsavedChanges` | `SceneEditor::HasUnsavedChanges` (the window's unsaved marker) | atomic |
| `scene.headVersion`, `history.undo/redo` `{available,label}` | the Job's head; `EditHistory` labels and depths (the Edit menu's strings) | scene lock, try-locked for up to 250 ms |
| `timeline` `present,start,end,frames` | `TimelineRangeLocked_` (the timeline the window shows) | scene lock (same hold) |
| `timeline` `time,playing,fps,loop` | the playback clock (`PlaybackClock::GetStatus`); the editor's scene time when stopped | clock's own lock |
| `timeline.owner` (`none`, `user`, `you`, `harness` + `ownerName`), `liveRuns` | the harness owner (`mPlaybackControlMutex`); attached live runs (`mLiveMutex`, 50 ms bound) | leaf / bounded |
| `viewport` `renderMode,xray,layout,primaryPane,panes[]` | `SnapshotPaneSetForParkedRead` (mode, content, camera source and name per visible pane) | scene lock (same hold) |
| `viewport.namedViews` | the controller's named views | `mNamedViewsMutex` (leaf) |
| `viewport.tool`, `selection` | recorded by the window's poll, on its main thread | board |
| `render.sceneOwnedByRender` | `mRenderOwnsScene` / `mAgentRenderBlocksInteractive` | atomic |
| `render` `state,progress,title,elapsedSeconds,etaSeconds,paused,region,error` | `RenderViewModel` (what the top bar shows) | board |
| `render.yourJobs` | `RenderJobManager` jobs with this session's label, counted by state | its own lock |
| `recentFiles` | `RenderViewModel.recentFiles` | board |
| `notices` `history,simulations,simulationRows` | the "Undo/Redo refused" alert on screen, the Simulations panel's message, rows with an error or a live notice | board |
| `windowAgeMs`, `unavailable` | how old the board is; every part not in this answer and why | |

- **Behind a render**, `app_state` answers at once without the scene-lock parts and says so in `unavailable`
  ("a render owns the scene ..."); a viewport pass holding the lock longer than 250 ms gives "busy; retry". It never
  parks the render: a status poll must not restart the user's refinement.
- **Paths.** The open scene is reported absolute, as `save_scene` and `sim_cache` report paths (it is the project's
  own file). A recent file inside the project root is `{path}` relative to it; one outside is `{name}` only: it is
  the user's other work, which a harness can neither open (Q2 jails to the root) nor needs to locate.
- **Before the first poll** (a scene that just opened) the board's parts are absent and `unavailable` says so.
- **Text** from the window is sanitized (controls, bidi overrides, invalid UTF-8 dropped) and bounded per field;
  recent files at 20, named views at 64, simulation rows at 32. No `include` filter: the whole answer is a few KB.
- **Headless** answers too (decision): `surface:"headless"`, the `scene` part (`unsavedChanges` compares the document
  with its file, as `new_scene` decides), `render.yourJobs`, `window:{available:false}`. A headless harness gets its
  path, revision and dirty state in one read, and the working guide can name the verb for both classes (the guide
  test requires a named tool to be callable in both).
- **Visibility.** Headless (every autonomy) and GuiFull. Not GuiReview: a Review grant was asked about staging edits,
  not the window's state or log. Not InProcess: the in-app agent has the window itself, and `kToolDefs` is frozen.
  Both are read-safe (`IsReadSafeVerb`), so they work at Read autonomy.

**`read_log`.** `AgentLogRing`: one per process, a printer on the global log, never removed. It is installed by
whichever comes first: the endpoint's construction, the window's first drawer clear (a scene opening), or an
external adapter (headless); lines logged before that are not kept. It keeps what the drawer shows (events, warnings,
errors, fatal; not info), the last 2,000 lines, each cut at 2,000 bytes when stored and 1,000 (on a character
boundary) when read; an answer holds at most 24 KB of text and 200 lines. Without `since`: the drawer's last `limit`
lines after its last clear (the window reports every clear: the Clear button and a scene load). With `since`: the
lines after it, oldest first, `more` when lines wait, `missed` for lines a slow reader lost. The transport's own
access line (`agent-http: POST /mcp -> 200 ...`, an event) is left out: every call would log itself and a tail would
never rest. Its lock is a leaf: lines are logged from every thread, often under library locks. Log text is passed
as the drawer shows it (it can name paths, as the drawer does).

### Q3 as built (2026-12-11, pending review)

`undo{}`, `redo{}`: GuiFull at Commit only (headless has no shared history; `revert_to_revision` is its way back;
the in-app agent has Cmd-Z). Library: `SceneEditController::HarnessUndoRedo`, the existing `UndoInner_` /
`RedoInner_` with an optional harness step; `AgentAppState`. Guides `skills/tools/{undo,redo}.md`.

**The same step as Cmd-Z.** The harness's call runs the user's own `UndoInner_` / `RedoInner_` (the same stack, the
same derive, the same refusal of a batch whose inverse would not derive). The step keeps its label (a harness's
"claude-code: insert_chunk ...", a user's own); the redo carries it, and the window's Shift-Cmd-Z brings back a step
a harness undid (tested). Owner ruling 3: a harness may undo the user's step. Each accepted call is a Harness
activity entry (`verb` undo or redo, `summary` the step's label, no undo label of its own, the new head revision).
Returns `{ok, undone|redone, undo:{available,label}, redo:{...}, headVersion}`.

**Refused, changing nothing** (`ok:false`, `reason`, `retriable`, `message`):

| reason | when | retriable |
|---|---|---|
| `nothing_to_undo` / `nothing_to_redo` | the stack is empty | no |
| `render_owns_scene` | a production or agent render owns the scene (asked before the head is read, so it never waits for the render) | yes |
| `user_gesture` | the user is dragging in the viewport (a drag held still included), scrubbing a property or the playhead, or an edit is open | yes |
| `playing` | the timeline plays (anyone's; for the caller's own live run the message says `sim_live_stop` first) | yes |
| `live_call` | the user's Live, Reset, Record or Stop live is working | yes |
| `transaction_open` | an editing transaction is open | yes |
| `revoked` | the session's revoke latch fired (asked again under the scene lock, the last moment before the step) | no |
| `refused` | the window refused the step itself; the message is the user's notice or the log's reason (`ScopedLogCapture`), never "see log" | no |

The gesture, playback and live checks are made in doc 93 P5's lock order (playback control, admission, scene), held
across the step, so the user's play button cannot slip between the check and the step.

**What it does not do on the endpoint's thread.** The selection is the main thread's to write: after a harness's
step the controller only marks it, and the window's next poll (`PublishHostWindowState`) drops a selection that
points at nothing and re-syncs the bound material and medium, exactly what the user's Cmd-Z does inline (tested: the
selection of an undone object clears at the next poll). A live run follows the step as it follows a harness's edit
(the user's run restarts on another thread; a harness's own run ends if its setup changed).

**History and the harness's other guarantees.**
- **The revision ring.** Head revisions only increase (an undo or redo is a new revision, never an old number come back),
  so the ring's revision-to-text map stays true. The call records the head it starts from, as every mutating verb does,
  so `revert_to_revision` can return to it (tested: undo straight after an insert, then revert to the insert's head).
- **Stale bases and tickets** refuse as before: an edit with the pre-undo `baseHeadVersion` is `conflict`; a hand-off
  ticket issued before it is `head_moved`.
- **The staged build** (doc 93 P4) needs nothing: a plan already survives the user's undo and redo (records of chunks
  that are gone are left out and counted; a redo brings them back).
- **Revoke.** Nothing lands after a revoke returns: an undo accepted for dispatch when the user revokes answers
  `revoked` and changes nothing (tested by the S9 race). Revoke re-applies nothing and loses nothing: a step a harness
  undid stays on the redo stack, with its label, for the user's Shift-Cmd-Z, and a step it redid stays an ordinary
  undo step.
- **Output-path containment** does not vet an undo or redo: each step restores a document the window already held,
  authored by the user or by a harness edit that was itself vetted, and the writers a harness can trigger (`save_scene`,
  `sim_bake`, `render_job_start`) check their own outputs. (Open question for review.)

**Found while testing, not changed:** in section 14's drain the user's own Cmd-Z gets stuck on an earlier insert
(`Job::ApplyCstRemoveItemsAt: the chunk ... no longer matches the captured bytes`) after a sequence that includes a
viewport orbit drag (which writes `orientation` / `target_orientation` into the camera chunk) and a
`revert_to_revision` and its undo. The Edit menu keeps offering the step and no notice is shown. A harness's undo
refuses it the same way and says why; the test asserts that parity if it happens. Not investigated further.

**`tools/list`** (gate 68,000): GuiFull/Commit 59 tools, 66,627 bytes (+4, +2,088); Headless/Commit 58, 66,484;
Headless/Read 58, 67,441; Headless/Propose 41, 46,961 (gate 62,000); GuiReview/Propose unchanged, 22, 29,141.

**Red-proofs (Q1 and Q3).** Each by a temporary edit, the named assertions failing, then reverted (`git status`
clean). Several mutations went in one build where their assertions are disjoint.

| Mutation | Failing assertions |
|---|---|
| The gate without its pointer-down and open-edit checks | "undo during a viewport drag": the harness undid the user's half-done "Orbit Camera" step. (Without the pointer-down check alone the open-edit check still refused it: two layers.) |
| The gate without its property-scrub check | "undo while the user scrubs a property": the user's last step was undone under their hand |
| The gate without its timeline-scrub and open-edit checks | "undo while the user drags the playhead": the drag's step was undone |
| No `playing` check | "undo while the timeline plays": refused only by the scrub composite the clock holds, with the wrong reason |
| No `transaction_open` check (the early one and the reason given when the user's own path refuses) | "undo inside an open transaction": `reason:"refused"` |
| No empty-stack check | "a fresh history: nothing_to_undo, nothing_to_redo", "redo with an empty redo stack": `reason:"refused"`, `retriable:true` |
| The poll does not re-validate the selection | "the window's next poll drops the selection of the gone object", "app_state shows no selection" |
| `app_state` without its render checks (the early answer and the one in the wait) | "app_state behind a render: answers at once, says what it could not read" (it read under the scene lock during the render). Without the early answer alone, the wait's own check still caught it |
| No activity entry | "MONEY: the undo is in the Harness activity list under the client's name", "the redo is listed too" |
| No head recorded before the step | "MONEY: revert_to_revision returns to the head the undo started from", and the two checks after it |
| A recent file outside the root sent by its path | "recentFiles: inside the root by relative path, outside it by name only", "MONEY: no absolute path outside the project root is sent" |
| The transport's access lines kept in the ring | "read_log{since:next}: nothing new", "read_log tails: only the new line", "... and new lines show" |
| `undo` without its render check before the head is read | "undo behind a render": the call waited behind the render (no answer before the client gave up) |
| Both revoke checks removed | "MONEY: an undo racing the revoke changes nothing" (the raced undo landed) |
| The head read before the scene lock in `ReadHarnessAppState` | `AgentLiveReadTest` "1 GuiFull: app_state{} reads live scene state without the commit lock: GetCstHeadVersion" |
| GuiReview routes `app_state` / `read_log` | `AgentMcpAdapterTest` "S3 GuiReview/Propose advertises the expected tool count", "... tools/list is within its byte budget" |

Not tested: the `live_call` refusal (a user's Live, Reset, Record or Stop live in progress), which needs a solver
whose setup can be held; it is the check doc 93 P5's verbs make (`mUserLiveCalls`), read under the same lock.

**Not verifiable here:** the window side. The Xcode `RISE-GUI` (Development) build compiles the poll, the bridge and
the log-clear calls warning-free, but that the board reflects the top bar during a real production render, that a
scene load's clear reaches the ring, and that the Edit menu relabels after a harness's step (its next poll) were not
watched in a running app. The library half of each is tested with the test thread acting as the window.

**Suites (final tree, this worktree).** `AgentHarnessEndpointTest` 679 (section 14: 92), `AgentMcpAdapterTest` 7,451,
`AgentLiveReadTest` 385, `AgentLiveCommitTest` 888, `AgentSkillsTest` 628, `AgentCliStdioSuiteTest` (2 sub-suites),
`SceneEditTransactionTest` 274, `AbiAndCodeInvariantsTest` 428, `BuildParityTest` 36, `AgentChunkCrudTest` 4,550,
`AgentStagedBuildTest` 744, `AgentRevertRevisionTest` 187, `AgentViewportReadTest` 463, `AgentCompletionHandoffTest` 649,
`GeometryPanelJumpTest` 262, `ViewportPaneSchedulerTest` 909, all passing; `tools/harness_stress.py` 71 checks. No
warnings in `make all`, in any `build-test/<Name>` log, or in RISE sources under the Xcode `RISE-GUI` Development build.
