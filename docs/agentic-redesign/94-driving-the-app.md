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
| Q1 | `app_state` (everything in the Observe row) and `read_log{since}`; the GUI→endpoint plumbing the later slices reuse | SHIPPED 2026-12-11; review round 1 (no P1) fixed, pending re-review |
| Q2 | `open_scene`, `new_scene` and `close_scene` in the window under rulings 1–2; the session re-arms on the new scene | planned |
| Q3 | `undo`, `redo` under ruling 3 | SHIPPED 2026-12-11; review round 1 (no P1) fixed, pending re-review |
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
| `scene.unsavedChanges`, `unsavedReasons` | `edits`: `SceneEditor::HasUnsavedChanges`; `editorText`: the scene editor's unapplied text (`isEditorDirty`), pushed by the window the moment it changes and with every poll. Exactly what `RenderViewModel.promptToSaveUnsavedWork` asks about | atomic / board |
| `scene.headVersion`, `history.undo/redo` `{available,label}` | the Job's head; `EditHistory` labels and depths (the Edit menu's strings) | scene lock, try-locked for up to 250 ms |
| `timeline` `present,start,end,frames` | `TimelineRangeLocked_` (the timeline the window shows) | scene lock (same hold) |
| `timeline` `time,playing,fps,loop` | the playback clock (`PlaybackClock::GetStatus`); the editor's scene time when stopped | clock's own lock |
| `timeline.owner` (`none`, `user`, `you`, `harness` + `ownerName`), `liveRuns` | the harness owner (`mPlaybackControlMutex`); attached live runs (`mLiveMutex`, 50 ms bound) | leaf / bounded |
| `viewport` `renderMode` (the primary pane's), `xray,layout,primaryPane,panes[]` | `SnapshotPaneSetForParkedRead` (mode, content, camera source and name per visible pane) | scene lock (same hold) |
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
| `scene_closing` | the controller is being torn down | no |
| `output_path` | the step would bring back an output location outside the project root that this session may not write (review fix: see below) | no |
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
- **Output-path containment** (review fix) vets an undo or redo as it vets every edit of the session: the session's
  commit-time check is installed on the calling thread around the step, so a step whose commit would newly hold an
  output location outside the root (one the user or the in-app agent added after the session armed, and later
  removed; the hyperspectral rasterizer writes straight to its `output_prefix`) is refused at the commit,
  `reason:"output_path"`, and stays where it was. A composite step is atomic (a refused inner rolls the group back).
  The user's own Cmd-Z is not jailed.

**The stuck Cmd-Z (fixed in the review round, separate commits).** Undoing a single inserted chunk removed the three
items at the index the insert recorded. A whole-document text replace since (Duplicate Node, `revert_to_revision`,
a scaffold swap, the in-app agent's whole-document verbs, and their undo / redo) re-parses the document and merges
the insert's separators, so the index went stale and the step was refused forever, silently, with the Edit menu still
offering it. User-only repro: Duplicate, Duplicate Node, Cmd-Z twice. Now:
- the single-insert inverse (`Job::ApplyCstRemoveItemsAt` with the chunk's bytes) finds the chunk by its exact
  bytes when the recorded index is stale (the byte-identical twin nearest the index), as the batch inverse
  (`UndoInsert_`) does, and removes it with the newline its insert put on either side; no chunk with those bytes
  still refuses, so an edited chunk is never removed;
- the single remove's inverse: see the follow-up below (this round's claim, an end-of-document fallback, was wrong:
  a stale index is LATER, a later index still splices, and the chunk landed past its neighbours silently);
- a param edit resolves by name, an insert's redo places by kind, a whole-document swap carries its texts;
- every refused step leaves a notice (`SceneEditor::Undo` / `Redo`): which step, and the reason the refusal logged;
- the user's own actions carry their own labels ("Duplicate mat_diffuse", "Delete lgt_unused", "Edit <entity>
  <param>", "Connect ...", "Add ..."): they commit through the agent primitives and read "Agent Insert Chunk" /
  "Agent Edit" before. The in-app agent's steps keep the generic labels; a harness's stay attributed.
Section 14 now requires its whole history to undo.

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

Fix round (each reverted after):

| Mutation | Failing assertions |
|---|---|
| The single-insert inverse refuses a stale index again | `EntityTemplatesTest` "T2b MONEY: the second Cmd-Z takes the Duplicate back, byte for byte" and the redo / undo-again checks; `AgentHarnessEndpointTest` "Q3 MONEY: the whole history undoes", "undo with nothing left" |
| No notice for a refused step | `SceneEditTransactionTest` "[p1dep] ... and leaves a notice naming the step" |
| (superseded by the follow-up: the end-of-document fallback is gone) | |
| User actions not labelled | `EntityTemplatesTest` "T2b the user's Duplicate is labelled as theirs", "T2c the user's Delete is labelled as theirs" |
| `editorText` left out of `unsavedReasons` | "Q1 MONEY: unapplied scene-editor text makes the scene unsaved, and says which" |
| `read_log` honours a `since` from before the clear | "Q1 MONEY: read_log{since:0} after a clear returns only what the drawer shows" (it returned the pre-clear lines) |
| `limit` above 200 clamped again | "Q1 read_log{limit:201} is -32602, as the schema's 1-200 says" |
| `renderMode` read from pane 0 | "Q1 viewport.renderMode is the primary pane's mode, not pane 0's" |
| The closing checks removed (app_state, the early refusal and the fallback reason) | "Q1 app_state of a closing scene" (it said "a render owns the scene"), "Q3 undo of a closing scene: scene_closing, not retriable" |
| No output-path check around the step | "Q3 MONEY: an undo that would bring back an output path outside the root" (the undo landed), and the two checks after it |
| `AgentLiveCommitTest` 30 was rewritten, not mutated: the old test pinned the refusal this round removes | its new assertions are the relocation's (only matZ goes) and the refusal's when matZ is gone |

The window side of the editor flag (`RenderViewModel` pushing `isEditorDirty` on change) builds warning-free in Xcode
and was not watched in a running app; its library half is the tested `SetHostEditorTextDirty`.

Not tested: the `live_call` refusal (a user's Live, Reset, Record or Stop live in progress), which needs a solver
whose setup can be held; it is the check doc 93 P5's verbs make (`mUserLiveCalls`), read under the same lock.

**Not verifiable here:** the window side. The Xcode `RISE-GUI` (Development) build compiles the poll, the bridge and
the log-clear calls warning-free, but that the board reflects the top bar during a real production render, that a
scene load's clear reaches the ring, and that the Edit menu relabels after a harness's step (its next poll) were not
watched in a running app. The library half of each is tested with the test thread acting as the window.

**Suites (final tree, after the review round).** `AgentHarnessEndpointTest` 694 (section 14: 107),
`AgentMcpAdapterTest` 7,451, `AgentLiveReadTest` 385, `AgentLiveCommitTest` 897, `AgentSkillsTest` 628,
`AgentCliStdioSuiteTest` (2 sub-suites), `SceneEditTransactionTest` 275, `EntityTemplatesTest` 531, `AbiAndCodeInvariantsTest`
428, `BuildParityTest` 36, `AgentChunkCrudTest` 4,550, `AgentStagedBuildTest` 744, `AgentRevertRevisionTest` 187,
`AgentViewportReadTest` 463, `AgentCompletionHandoffTest` 649, `GeometryPanelJumpTest` 262, `ViewportPaneSchedulerTest` 909,
`DeleteDuplicateGraphNodeTest` 181, `RewireConnectionTest` 333, `SceneEditorBasicsSuiteTest` (4 sub-suites),
`ViewportConfigAndPoseSuiteTest` (3), J4 20, J7 14, J11 34, all passing; `tools/harness_stress.py` 71 checks. No
warnings in `make all`, in any `build-test/<Name>` log, or in RISE sources under the Xcode `RISE-GUI` Development build.
`tools/list` is unchanged by the review round (no schema or description changed): GuiFull 59 tools, 66,627 bytes.

### Q3 follow-up: a Delete's undo, exactly (branch `q3-delete-undo`, pending review)

**What was wrong.** The undo of a single remove spliced the captured bytes back at the top-level item index recorded
at the remove. A whole-document re-parse since (Duplicate Node, `revert_to_revision`, a scaffold swap, the in-app
agent's whole-document verbs, and their undo / redo) regroups the trivia items, so the index was LATER than it should
be, and a later index still splices: the chunk came back after a comment, or after the next light (the light order,
and so potentially the last-wins rasterizer, changed), with no notice. The record is never updated, so Redo's by-name
erase saw the same stale world. The fallback this doc described (restore at the end when the position does not
derive) only made that worse. T2c passed because its chunk was the document's last. A randomized probe by the
reviewer (300 seeds x 30 operations) found 103 inexact steps, all Delete-undo misplacements.

**Now.** A remove records an anchor (`SceneEdit::agentRemoveAnchor`, `SceneEditor::EncodeRemovalAnchor`): the chunk
before and the chunk after the removal point (keyword, name path, and which of the chunks with that identity), and
the exact text between each of them and the point. The text of a CST document is the concatenation of its items', so
the anchor is a statement about TEXT, which no regrouping of trivia changes. It is taken only when the document after
the remove is exactly the one before with the captured bytes cut out at the captured item's offset (else the record
keeps the positional route, and the log says so).
- **Undo** finds the chunk before (with the exact text after it), else the chunk after (with the exact text before
  it), and puts the bytes back at that point; comments and blank lines that belonged around the chunk stay where they
  were. The document then equals the one before the Delete, byte for byte.
- **Redo** takes exactly those bytes out at that point (the by-name erase only when they are not there).
- **Out of band.** When something outside the history changed the text on one side of the point (the anchor holds on
  the other), the bytes still go at that point, with `ApplyCstRestoreChunkAt`'s glue rule (a newline only where a
  non-space would touch the chunk). "Exact" means the text on both sides and the next chunk (or the document's end)
  right after; then nothing is added.
- **When neither neighbour stands where the anchor says**, the step refuses and the notice says why. A chunk is never
  put back anywhere else, so a rasterizer or camera keeps its last-wins place or does not come back. The positional
  route is left only for a record without an anchor (the capture check failed; the log says so at the remove): it
  splices at the recorded index and refuses, with a notice, when that does not derive. The end-of-document fallback,
  and its second attempt after a veto, are gone.

**Pre-existing, fixed here: light edits did not round-trip.** The undo of a CST-routed light property edit wrote back
the live light's `%g`-formatted value (`power 3` for `power 3.0`). The forward capture now keeps the parameter's own
text in the chunk (when the chunk spells it at most once) and the undo writes that back, or removes the line the edit
added. `AgentAppState`'s undo no longer appends a log reason itself (dead since `SceneEditor` writes the notice with
it); the message is the user's notice.

**Tests (`EntityTemplatesTest`).** T2e: the reviewer's two repros (`pnt_c` before `# the material`; `lgt_unused`
before `# trailing comment` and `lgt_two`), byte for byte. T2f: the probe, deterministic: 20 fixed seeds x 24 steps
of Duplicate, Delete and Duplicate Node on a fixture with comments and two lights (light property edits not among the
steps); after every landed step, undo-all must give the original bytes and redo-all each step's bytes back:
**431 steps checked, 431 exact, 0 inexact** (about 10 s). T2d: a record whose position does not derive refuses, with
a notice, the document unchanged. T2g: a file light's and a template light's power edit undo byte for byte. T2c now
says it covers only the last-chunk case. `AgentLiveCommitTest` 30 unchanged; `AgentHarnessEndpointTest` section 14
checks a refused step's message is the user's notice with its reason.

**Red-proofs** (each reverted after):

| Mutation | Failing assertions |
|---|---|
| Undo ignores the anchor (the positional route) | T2e (1) and (2) MONEY, the light-order check; T2f "every step ... exactly" (20 inexact of 97) |
| The end-of-document fallback back on the positional route | T2d "refused, document unchanged, step kept, and a notice", "nothing was put back anywhere" |
| Light undo writes the live value again | T2g (both MONEY checks, and the redo-undo one) |
| No glue rule when one side changed out of band | `AgentLiveCommitTest` (last-chunk out-of-band append): "`obj`'s text is back in the Document after Undo", "the derived scene resolves `obj` again", "the reload resolves `obj`" |
| The harness's refused message not the notice | section 14 "a step the window refuses answers with the user's notice and its reason" |
| Redo erases by name again | none: the by-name erase gave the same bytes in every probe sequence; the anchored redo is kept as the same exact-bytes rule as the undo, without a discriminating test |

**Suites (final tree of the follow-up).** `AgentHarnessEndpointTest` 695 (section 14: 108), `EntityTemplatesTest` 550 (the
probe: 431 steps, all exact), `AgentMcpAdapterTest` 7,451, `AgentLiveReadTest` 385, `AgentLiveCommitTest` 897,
`AgentSkillsTest` 628, `AgentCliStdioSuiteTest` (2 sub-suites), `SceneEditTransactionTest` 275, `AbiAndCodeInvariantsTest`
428, `BuildParityTest` 36, `AgentChunkCrudTest` 4,550, `AgentStagedBuildTest` 744, `AgentRevertRevisionTest` 187,
`AgentViewportReadTest` 463, `AgentCompletionHandoffTest` 649, `GeometryPanelJumpTest` 262, `ViewportPaneSchedulerTest` 909,
`DeleteDuplicateGraphNodeTest` 181, `RewireConnectionTest` 333, `SceneEditorBasicsSuiteTest` (4), `ViewportConfigAndPoseSuiteTest`
(3), J4 20, J7 14, J11 34, all passing; `tools/harness_stress.py` 71 checks. No warnings in `make all` or any test build.
`tools/list` unchanged (GuiFull 59 tools, 66,627 bytes). No Swift or Objective-C changed in the follow-up.

### Q4 as built (2026-12-11, pending review)

`timeline{action, time?, fps?, loop?}`: GuiFull at Commit only (headless has no playhead; Review was asked about
edits). One verb with an action enum (`play`, `pause`, `seek`, `stop`), not four. Library:
`SceneEditController::HarnessTimeline`, `ReadHarnessTimeline`, `EndHarnessSession` (the P5 lock and checks,
extended to the clock); `AgentAppState` (the verb, the activity row); `AgentMcpAdapter` (schema, routing);
`AgentSession` and `RenderJobManager` (renders at the playhead). App: the bridge's `harnessDrivesPlayback` now
includes a harness's timeline playback (`HarnessPlaysTimeline`). Guide `skills/tools/timeline.md`; `sim_seek.md`,
`app_state.md` and `render_job_start.md` follow.

**The answer is the timeline after the call**, so a harness needs no second read: `{ok, action, changed, start,
end, frames, animated, time, playing, fps?, loop?, owner, ownerName?, liveRun?, restoreTime?}`. `owner` is
`app_state`'s (`none`, `user`, `you`, `harness`); `animated` is the window's Play-button test (keyframes,
simulations, simulated meshes, time-varying media); `restoreTime` is where `stop` or the session's end puts the
playhead; `liveRun` is the caller's own live run. Behind a render the range is left out and `unavailable` says
why (it is never invented).

**Actions.**
- `seek {time}` is `sim_seek` (the same controller call, `HarnessSeek`): clamped to the timeline and to the
  caller's live run's latest frame; with nothing playing it moves the user's playhead (how a harness looks at a
  moment with `read_viewport` or `render`), while the caller's clock plays it moves the clock.
- `play {fps?, loop?}` starts the clock from the playhead (the start when it sits at the end). Without `fps`
  the user's Play-button rule (`PlaybackArguments_`: simulation assets in real time on the timeline grid, an
  ordinary animation one authored frame per 1/30 s); with it, real time on that grid. `loop` defaults to false
  (a harness that forgets leaves nothing looping). With the caller's own live run attached it plays that run
  (once: `loop` is refused, `live_run_plays_once`); a later `sim_live_start` pauses the caller's own timeline
  playback first. Playing again while one's own plays changes the rate. A scene with nothing to play is
  `no_animation`.
- `pause` halts the caller's clock where it is (its live run stays attached, as P5's run at its end does).
  Nothing of the caller's playing: a no-op, `changed:false` with a `note`.
- `stop` ends what the session did to the timeline: its clock stops, its live run ends (`sim_live_stop`'s
  path), and the playhead goes back to `restoreTime`. It is what the session's end does (`EndHarnessSession`),
  while the session goes on, and like it never half done: a render that claims the scene after the checks
  answers `ok:true, pending:true` (the clock is stopped; the run's end and the restore follow when the render
  ends).

**One model with the live verbs.** `sim_live_start` / `sim_live_stop` / `sim_seek` are kept (no client breaks)
and share the state: a harness's clock is its live run's or its timeline playback's; `sim_seek` and
`timeline{seek}` are one call; `timeline` pauses, resumes and stops a live run as it does any playback.

**Ownership (doc 93 P5, extended).** `mHarnessPlayOwner` (beside P5's `mHarnessOwner`) names the session whose
clock plays the timeline; both are under `mPlaybackControlMutex`, in P5's lock order. The user's play, pause,
scrub, Live, Reset or Record (`UserTakesPlayback_`) takes it over as it is, and clears the lease (below). While
the user's playback plays, or the user has a live run attached, every action is refused `user_playing` /
`user_live_run`, **not retriable** ("ask them"); `sim_*` keep P5's retriable answers. Another session's
playback is `another_harness` (retriable), the user's drag `user_scrubbing`, a render `render_owns_scene`.
The window's transport adopts a harness's timeline playback as it adopts its live run (`PollPlayhead`'s
`harnessPlays`), and its options poll does not stop it (`harnessDrivesPlayback`); adopting only reads, pressing
the button is the takeover. With nothing playing after a takeover a harness may seek again (P5's rule).
The window stops the USER's playback when the timeline's range is edited; a harness's it must not stop (that
would hand it to the user), so `PollPlayhead` re-ranges a harness's timeline clock instead (review fix: it kept
the range it had at play, and parked at a shortened end for the rest of each old loop).

**The playhead lease.** The first seek, play or live start of a session remembers where the user had the
playhead (`mHarnessLeaseTime`); a later session takes the lease over with that time. `stop` and the session's
end (`EndHarnessSession`, from `OnSessionClosed`: revoke, Full -> Review, Off, scene switch, DELETE, expiry)
put the playhead back there, clamped to the timeline (an edit may have shortened it), without an undo record,
and the window's poll shows it. Not restored:
- after the user touched the transport (the lease is dropped: the playhead is where they put it);
- when something else moved the playhead after the harness last left it (`mHarnessLeftTime`: the user's Cmd-Z
  of a time change, the window's clamp after an edit shortened the timeline). While the harness's own clock
  has the playhead there is nothing to compare; a clock that stopped by itself (a play without loop ran to its
  end) left it at the last time it showed (`PlaybackStatus::time`), so the user's Cmd-Z after it counts (review
  fix: it was restored over).
A live run's end first puts the playhead back where the run found it (P5), clamped into the timeline, and the
lease goes on from there (review fix: it was recorded before the clamp, so a clamp of the harness's own read as
someone else's move). Behind a render the
restore waits on a thread of its own (`mTimelineEnding`, retried every 20 ms, joined at shutdown); a revoke
never waits for it. Repeated seeks are one activity row (`timeline`, subject `seek`: "seek to 5.75 s (13
calls)"), as are repeated plays or pauses; each row is the client's, with no undo label.

**Undo.** No call is an undo step: seeks go through `SetSceneTimeWithoutHistory`, the clock runs with
`mClockWithoutHistory`, and the restore is the same path. Edits are not refused while a harness plays; `undo`
and `redo` are (Q3's `playing`, whose message now says `timeline{action:"pause"}` for the caller's own
playback). P5's timeline-undo case holds with a harness in it (tested): the user at 8, a harness seeks to 3,
the user sets the end to 5, the harness seeks to 4, the session ends: the playhead is the user's 8 clamped to 5,
no step was added, Cmd-Z undoes the user's edit with its Redo kept through the window's polls, and Redo works.

**Renders follow the playhead (the P5 gap, fixed here: contained).** `Job::Rasterize()` poses a scene with
simulated geometry or time-varying media through the prepared path at the animation's START, and the prepared
path evaluates every keyframe there too. A window session's `render` now gives such a scene the controller's
scene time (`RasterizeAtSceneTime`), with the same test as the window's `RequestProductionRender`
(`HasTimeVaryingMedia() || SceneBindsSimulatedMesh`); any other scene still renders through `Rasterize()`, already
posed at the playhead by the scrub path (review fix: the first version called `RasterizeAtSceneTime` for every
window render and bypassed the `Rasterize()` seams three render suites observe). Unlike the window's production
render (`RISEBridge rasterizeAtSceneTime`), an agent `render` does not call `SetSceneTime`: photon maps are not
regenerated at the playhead (an agent render is a capped preview; its photon maps are those last traced). Headless
keeps the start. `render_job_start` from a window records the playhead, read with the document snapshot under the same scene
lock and clamped to the timeline that snapshot describes (`ReadAgentSceneSnapshot`'s `outSceneTime`;
`RenderJobRequest::sceneTime`, `job.sceneTime` in every job answer) and the worker poses the animator there (`SetSceneTimeForPreview`), regenerates photon maps
there (`SetSceneTime`) and renders through `RasterizeAtSceneTime`. Draft, objectmap and view-mode renders rasterize
the scene as the viewport last posed it (not prepared; not changed, and not tested here). The in-app agent's `render`
follows the playhead too (it shares the session code; `kToolDefs` is unchanged).

**Found by the tests, fixed before commit:** factoring the window's `GetHasAnimation` into `HasAnimationLocked_`
first returned `true` unconditionally (the `no_animation` test caught it; the window's Play button would have
shown on every scene).

**`tools/list`** (gate 68,000, met without the 80,000 headroom): GuiFull/Commit 60 tools, 67,733 bytes (+1,
+1,106); Headless/Commit 58, 66,484; Headless/Read 58, 67,441; Headless/Propose 41, 46,961; GuiReview/Propose 22,
29,141 (all unchanged).

**Red-proofs (Q4).** Each by a temporary edit, the named assertions failing, then reverted (`git status` clean).
Mutations in one row went into one build; their assertions are disjoint unless the row says otherwise.

| Mutation | Failing assertions |
|---|---|
| `render` back to `Job::Rasterize()` | "Q4 MONEY: render draws the moment the playhead shows" (7.153 at 0 and 7.141 at 10: both the start) |
| The render job's worker ignores `sceneTime` | "Q4 MONEY: render_job_start renders the moment the playhead shows" (7.153 at both) |
| `UserTakesPlayback_` keeps the lease (alone) | "Q4 MONEY: once the user paused it, stop does not take their playhead back to where the harness started". The scrub case stays green: the left-time rule is a second layer there (the user's drag moved the playhead off the harness's last seek) |
| No lease taken by a seek | "seek moves the playhead and answers the timeline" (no `restoreTime`), "MONEY: stop puts the playhead back where the user had it" (it went to 1, the play's start), the revoke, Review, DELETE, render-in-the-way and P5-case restores |
| `OnSessionClosed` back to `EndHarnessPlayback` (the run only) | "MONEY: revoke (Off) puts the playhead back", "MONEY: Full -> Review stops its playback and restores the playhead", "MONEY: the session's end (DELETE) restores the playhead", "MONEY: the user's 8, clamped ..." |
| No left-time check | "the playhead something else moved after the harness's seek is not restored" (it went back to 2) |
| No clamp on restore | "MONEY: the user's 8, clamped to the shortened timeline" (8 with the timeline ending at 5) |
| No background restore behind a render | "MONEY: ... and the playhead is restored when the render ends" |
| The play clock records history (`mClockWithoutHistory` not set) | "MONEY: play, pause, play and stop leaves the undo and redo stacks alone" (47 undo steps, the redo gone) |
| `PollPlayhead` ignores a harness's timeline playback | "the window's transport adopts it" |
| No `another_harness` refusal for a playing session | "a seek while another harness session plays", "a pause of another session's playback" (both answered `user_playing`) |
| `user_playing` left retriable | the four "MONEY: the user's playback: ..." refusals and "MONEY: after the takeover the harness may not pause it" |
| No activity subject (each seek its own summary) | "MONEY: a run of seeks is ONE activity row", "the activity list names each action" |
| No `no_animation` check | "play with nothing to play: no_animation, not retriable" |
| No `live_run_plays_once` check | "a live run plays once: loop refused" |
| `stop` does not end the caller's live run | "MONEY: stop ends its live run too" |
| `ReadHarnessTimeline` reads the animation before the scene lock | `AgentLiveReadTest` "1 GuiFull: timeline{...} reads live scene state without the commit lock: EnumerateSimulationNames, GetScene" (all four calls) |
| Headless routes `timeline` | `AgentMcpAdapterTest` "S3 Headless/Commit / Read / Propose advertises the expected tool count", "Headless/Read tools/list is within its byte budget" |

Not red-proved: the `HarnessRunCheck` exclusion (a timeline call no longer asks a live run to resync: a cost, with no
observable difference), and the `user_scrubbing` / `render_owns_scene` refusals (P5's checks, unchanged; tested).

**Tests.** `AgentHarnessEndpointTest` section 15 (`--q4` runs it alone, 112 checks): every action and its answer,
each refusal (the user's playback and live run, a drag, a render, another session, arguments), ownership and
takeover, the restores (stop, revoke, Full -> Review, DELETE, behind a render, clamped, not after something else
moved the playhead), the activity rows, the undo interplay (stacks untouched, P5's case), the live-run interplay,
`render` and `render_job_start` at the playhead (a sphere that leaves the frame between 0 and 10 s: the means
drop to under a quarter), and `no_animation` through the controller. `AgentMcpAdapterTest` S3 (roster 66, GuiFull
60 tools, Headless and Review unchanged), `AgentLiveReadTest` (four `timeline` calls in the GuiFull audit),
`AgentSkillsTest` (the guide), `AgentCliStdioSuiteTest` and `tools/harness_stress.py` (not offered headless).

**Not verifiable here: the window.** The bridge change (`harnessDrivesPlayback`) builds warning-free in the Xcode
`RISE-GUI` Development build; that the transport's button reads Stop while a harness plays the timeline, that
pressing it takes the playback over, and that the playhead jumps back at a revoke were not watched in a running
app. The library half of each is tested with the test thread as the window (`PollPlayhead`, `PlaybackPause`).

**Suites (final tree).** `AgentHarnessEndpointTest` 814 (section 15: 112), `AgentMcpAdapterTest` 7,502,
`AgentLiveReadTest` 397, `AgentLiveCommitTest` 897, `AgentSkillsTest` 629, `AgentCliStdioSuiteTest` (2 sub-suites),
`SceneEditTransactionTest` 275, `SimulationViewportTest` 104, `SimulationHostTest`, `SimulationSceneSuiteTest` (2),
`SimulationToRenderJourneyTest` J1 22, `SceneEditorBasicsSuiteTest` (4), `SimulatedPointsGeometryTest` 65,
`RenderJobManagerTest` 227, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68, all passing;
`tools/harness_stress.py` 71 checks. No warnings in `make all` or any test build.

### Q4 review round 1 (2026-12-11)

Two P1s and six P3s, all fixed on `q4-timeline` (the fixes are described in place above).

| Finding | Fix | Red-proof (mutation: failing assertions) |
|---|---|---|
| P1: `render` called `RasterizeAtSceneTime` for every window render, bypassing the `Rasterize()` seams of AgentRenderAsyncTest (18), AgentProposeRenderTest (2), PainterPreviewTest (4) | `RasterizeAtSceneTime` only for a time-varying scene, `RequestProductionRender`'s test. Every Job seam in the three suites now wraps both calls, and their controller-attached cases run again on a time-varying scene (an unbaked, hidden simulated mesh: the same images): AgentRenderAsyncTest's whole suite twice, AgentProposeRenderTest's pre-S2 hardening, PainterPreviewTest's render-owns-scene refusal | The seams' `RasterizeAtSceneTime` bypassing the seam: exactly the reviewer's 18 / 2 / 4 failures, now in the time-varying passes. The first version again (every window render through `RasterizeAtSceneTime`): the three suites stay green, as they must now. `render` back to `Rasterize()` alone: "Q4 MONEY: render draws the moment the playhead shows" |
| (found by the fix) `SceneBindsSimulatedMesh` let a later object clear an earlier match (`EnumerateObjects` ignores the callback's stop), so a scene whose last object by name was not simulated read as static: the window's production render posed it at the start, and its Play button hid. Pre-existing | `found` only ever set | The old assignment: "Q4 MONEY: render draws the moment the playhead shows" (7.153 at 0 and at 10) |
| P1: the lease restored over the user's Cmd-Z after a harness play ran to its end | A stopped clock's last shown time is where the harness left the playhead | Without it: "Q4 MONEY: revoke after the harness's playback ran to its end leaves the user's Cmd-Z alone" (8, the user's Cmd-Z had put it at 1) |
| P3: `EndHarnessRunLocked_` recorded the left time before its clamp | After it | Before it: "Q4 MONEY: the clamp was the harness's own: the session's end still gives the user their 2" (5) |
| P3: a looping harness play kept its old range | `PollPlayhead` re-ranges it (`FollowHarnessRangeLocked_`, try-locks only) | Without it: "the window's poll gives the harness's clock the new range" (end 10), "MONEY: it wraps at the new end, never past it" (highest 10) |
| P3: `stop` could half apply and answer `ok:false` | `stop` is `EndHarnessSession` after the checks: `ok:true, pending:true` when a render holds up the rest (test seam `ForTest_OnHarnessStopAdmitted`) | `ok` tied to finishing: "MONEY: stop answers ok with what is pending" |
| P3: photon maps | Not regenerated by an agent `render`; doc says so (above) | doc only |
| P3: `render_job_start` read the playhead apart from the snapshot, unclamped | `ReadAgentSceneSnapshot( ..., &sceneTime )`: one lock, clamped to that snapshot's timeline | Unclamped: "Q4 a job's playhead is clamped to the timeline of its snapshot" (8 with the end at 5) |
| P3: docs | doc 93 P5's open item and its `sim_seek` paragraph; `timeline.md` reasons `invalid`, `unsupported`, `refused`, `pending`, range following | |

Several mutations shared one build where their assertions are disjoint (the run-out restore, the re-range and
`stop`; the left-time order and the job clamp). New checks in section 15: 136 (was 112).
