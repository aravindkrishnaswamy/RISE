# 94 — Driving the app: a Full-control harness can do what the user at the window does

Status: SHIPPED 2026-12-12 (Q1-Q8). Follows [92](92-external-harness-surface.md) (the external surface) and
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
| Q1 | `app_state` (everything in the Observe row) and `read_log{since}`; the GUI→endpoint plumbing the later slices reuse | SHIPPED 2026-12-11; reviewed to zero P1 |
| Q2 | `open_scene`, `new_scene` and `close_scene` in the window under rulings 1–2; the session re-arms on the new scene | SHIPPED 2026-12-11; reviewed to zero P1 |
| Q3 | `undo`, `redo` under ruling 3 (plus the user's own undo fixes: stuck Cmd-Z, Delete anchor, environment and film steps) | SHIPPED 2026-12-11; reviewed to zero P1 |
| Q4 | Timeline transport for any animation; the P5 takeover rules hold; `render` follows the playhead | SHIPPED 2026-12-12; review P1s fixed and red-proved |
| Q5 | View control, named views, scene camera, viewport mode, selection (`view`, `select`); the view lease | SHIPPED 2026-12-12; review P1 fixed and red-proved |
| Q6 | Animation and region render jobs; bake resume; live reset and record | SHIPPED 2026-12-12; review P1 (refused record wiped the cache) fixed and red-proved |
| Q7 | Graph rewire and duplicate with the canvas's legality checks (`graph`) | SHIPPED 2026-12-12; review P1 (delete deadlock) fixed and red-proved |
| Q8 | Guide, parity statement, stress tool coverage, docs; the canvas Duplicate & Retry fix, `namedViewsMine`, `named_capture{pane}` | SHIPPED 2026-12-12 |

Each slice: red-proof every guarantee, independent adversarial review to zero P1, merge, then gate.
New verbs are GuiFull-only (hidden for Headless, not listed with `supported:false`, where a headless analogue
does not exist) and go through `IsRoutableTool` (advertised ⇔ routable). **Byte gates (owner-goal decision,
2026-12-11):** driving the app adds window-only verbs; GuiFull's `tools/list` gate is 80,000 bytes; the
Headless gates stay 68,000. Prefer one verb with an `action` enum over several near-identical verbs, and trim
before raising a gate.

## 4. As built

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
before and the chunk after the removal point (keyword, name path, which of the chunks with that identity, how many
there were, and a hash of its bytes), and the exact text between each of them and the point. A neighbour is found again
as the one chunk of its identity with those bytes; else, only while as many chunks share its identity as at the remove,
by its ordinal; else it does not stand (so two unnamed rasterizers, one removed out of band, never let "the first" mean
the other one). The text of a CST document is the concatenation of its items', so
the anchor is a statement about TEXT, which no regrouping of trivia changes. It is taken only when the document after
the remove is exactly the one before with the captured bytes cut out at the captured item's offset (else the record
keeps the positional route, and the log says so).
- **Undo** finds the chunk before (with the exact text after it), else the chunk after (with the exact text before
  it), and puts the bytes back at that point; comments and blank lines that belonged around the chunk stay where they
  were. The document then equals the one before the Delete, byte for byte.
- **Redo** takes exactly those bytes out at that point, resolved from either side: from the chunk after, the point is
  the trail text's start less the bytes' length, since the restored bytes sit between them (the by-name erase only
  when they are not there).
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
| Redo erases by name again | none at the time (corrected in the leftovers round below: the redo anchored only from the chunk before, and T2j now discriminates) |

**Suites (final tree of the follow-up).** `AgentHarnessEndpointTest` 695 (section 14: 108), `EntityTemplatesTest` 550 (the
probe: 431 steps, all exact), `AgentMcpAdapterTest` 7,451, `AgentLiveReadTest` 385, `AgentLiveCommitTest` 897,
`AgentSkillsTest` 628, `AgentCliStdioSuiteTest` (2 sub-suites), `SceneEditTransactionTest` 275, `AbiAndCodeInvariantsTest`
428, `BuildParityTest` 36, `AgentChunkCrudTest` 4,550, `AgentStagedBuildTest` 744, `AgentRevertRevisionTest` 187,
`AgentViewportReadTest` 463, `AgentCompletionHandoffTest` 649, `GeometryPanelJumpTest` 262, `ViewportPaneSchedulerTest` 909,
`DeleteDuplicateGraphNodeTest` 181, `RewireConnectionTest` 333, `SceneEditorBasicsSuiteTest` (4), `ViewportConfigAndPoseSuiteTest`
(3), J4 20, J7 14, J11 34, all passing; `tools/harness_stress.py` 71 checks. No warnings in `make all` or any test build.
`tools/list` unchanged (GuiFull 59 tools, 66,627 bytes). No Swift or Objective-C changed in the follow-up.

### Q7 as built (2026-12-12, pending review)

`graph{action: check|connect|duplicate|delete, target, slot?, source?, category?, sourceCategory?, occurrence?,
cascade?, baseHeadVersion?}`, GuiFull at Commit only. Library: `SceneEditController::HarnessGraphEdit` (+ `CheckRewire`,
a `dryRun` on `RewireConnectionInner_`, an `attribution` on `DeleteGraphNode`), `AgentAppState` (the verb),
`AgentSession::HostCommitCheck`, `AgentMcpAdapter`. Guide `skills/tools/graph.md`. Gates: `AgentHarnessEndpointTest`
section 18 (`--q7`), `AgentMcpAdapterTest` [Q7] and S3, `AgentLiveReadTest`, `AgentSkillsTest`.

**The canvas's gates, not a copy.** `connect` is `RewireConnection`, `delete` is `DeleteGraphNode`, `duplicate` is
`DuplicateGraphNode`: the functions the canvas calls, so legality, cycle, ownership closure, the occurrence contract
and the addressing seam are the canvas's. `check` is the same rewire function stopped before its commit
(`dryRun`): it runs every gate `connect` runs and writes nothing (bytes, head, history, activity unchanged: tested).
Not run by `check`: the derive, so a source declared after its target passes `check` and is refused by `connect`
(`refused`, "would not derive"); the canvas shows the same. Pre-existing, not changed.

**Attribution.** The controller entry installs the harness's attribution around the commit (as every `ApplyAgent*`
does), so the history step reads `<client>: graph connect target.slot` / `graph duplicate <copy>` / `graph delete
<names>` and a Harness activity entry (`verb` "graph connect" ...) is recorded; the user's own `Connect ...` label
yields to it. `DeleteGraphNode` needed the attribution passed to the two remove commits it makes (they reset it
otherwise). Live runs follow it as they follow any harness edit (`RunsToMeasure_`, `HarnessEditMeasure_`).
`undo` of the step is byte-exact (tested for all three, and for the cascade as one step).

**Refusals** (`ok:false`, `reason`, `retriable`, `message` = the canvas's text; nothing changes): `illegal` (also a
missing slot; `canInsertScalarAdapter` when a scalar_painter adapter would fit), `cycle`, `shared` (with `shared`,
`owners`, `referrers`), `still_referenced` (`referrers`), `cascade_shared`, `expression_driven`, `unresolved`,
`ambiguous` (a name two kinds declare, no category given), `conflict`, `busy` (open transaction; retriable),
`render_owns_scene`, `scene_closing`, `revoked`, `output_path`, `refused`. Strict arguments: each action takes
only its own (-32602): `check` takes no `cascade` or `baseHeadVersion`, `delete` no `slot`, and so on.

**Delete and duplicate stay, with reasons.** `remove_chunk` removes one chunk and reports what still names it;
the canvas's delete adds the cascade (the solely-owned downstream nodes, never a node another material uses, one
atomic undo step) and the labelled referrer list. `duplicate` adds a positioned fork (the copy right after the
original, deduped name, one step) which `insert_chunk` would make a harness assemble by hand, and it is the canvas's
way out of a `shared` refusal. No `disconnect`: the canvas has none (a rewire refuses to unbind; `propose_patch` with
`none` does it, unchecked).

**Visibility.** GuiFull at Commit only: the gates live on the window's controller, which a headless session does
not have, and Headless/Read is at 67,441 of 68,000. Not GuiReview (it was asked about staging edits). Not
InProcess (`kToolDefs` is frozen; the in-app agent has the canvas). `IsRoutableTool` is the one predicate;
a hidden call is -32601 (tested for every other class).

**Commit-time checks.** The session's output-path veto and the revoke latch are installed around the call (a rewire,
duplicate or delete cannot introduce an output location, so the former is installed but not exercised by a test);
a revoke racing the call changes nothing (tested), and `CaptureHeadForRevert` records the starting head.

**`tools/list`** GuiFull/Commit 66 tools, 72,755 bytes (gate 80,000; `graph` 1,952 bytes); Headless unchanged
(Commit 65,396, Read 66,353, Propose 46,961), GuiReview 29,141.

**Red-proofs** (each a temporary edit, reverted):

| Mutation | Failing assertions |
|---|---|
| `dryRun` never returns early | "check of a legal wire", "check changes nothing: bytes, head, history, activity" (the check committed), "the category settles it" |
| `DeleteGraphNode` not given the attribution | "delete's step is labelled", "delete is in the Harness activity list" |
| `connect` outside the attribution scope | "the step is labelled with the client and the action", "it is in the Harness activity list", "the harness's undo names the same step" |
| No revoke check, no host veto | "a graph edit racing the revoke changes nothing" |
| Per-action argument check off | "delete{slot}", "check{cascade}", "check{baseHeadVersion}", "duplicate{source}" are -32602, "no -32602 changed the scene" |
| `shared` not mapped from the closure | "check/connect a node used by two materials: refused as shared" (x2) |
| `graph` routable in every class | `AgentMcpAdapterTest` [Q7] "hides graph" and "-32601" for 5 classes, S3 counts and budgets; endpoint "headless: graph is not routable" |
| Category lookup without the scene lock | `AgentLiveReadTest` crashes (SIGSEGV) at the graph rows (the audit probe) |

**Suites.** `AgentHarnessEndpointTest` 1,152 (section 18: 87), `AgentMcpAdapterTest` 7,910, `AgentLiveReadTest` 448,
`AgentLiveCommitTest` 897, `AgentSkillsTest` 634, `AgentCliStdioSuiteTest` 2 sub-suites, `RewireConnectionTest` 333,
`DeleteDuplicateGraphNodeTest` 181, `EntityTemplatesTest` 708, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68,
`tools/harness_stress.py` 72 checks. No warnings in `make all` or the test builds.

**Not verified:** the window side (the canvas's own refresh after a harness edit rides the scene-epoch bump the commit
already makes; not watched in a running app). The canvas's "Duplicate & Retry" duplicates the dragged SOURCE, while the
shared node a refusal names is the TARGET (RewireConnectionTest 1c' forks the shared target); noted, not changed.

### Q2 as built (2026-12-11)

`open_scene{path}`, `new_scene{path, template?}` and `close_scene{}` drive the window's scene under Full
control. Library: `AgentSession::RequestWindowScene` / `WhyNotOpenableScene` / `WriteStarterSceneFile` /
`SetDeclaredProjectRoot` (`AgentSceneLifecycle.cpp`, `AgentSession.cpp`), `AgentHarnessEndpoint` (the request,
the decision, the kept session, the granted root), `AgentLoopbackHttpServer::DropAllSessionsKeeping`,
`SceneEditController::HarnessSceneSwapRefusal`, `AgentRpc` (the three verbs), `AgentMcpAdapter` (visibility,
schemas), `AgentMcpStdioProxy` (its own change adopted). GUI: `RISEHarnessEndpointBridge`
(`setSceneRequestHandler`, `decideSceneRequest`, `sceneLoadFailed`), `RenderViewModel`
(`handleHarnessSceneRequest`, `performClearScene`), the Full-control confirmation text. Guides:
`skills/tools/{open_scene,close_scene}.md`, `new_scene.md`. Gates: `AgentHarnessEndpointTest` section 14,
`AgentMcpAdapterTest` [Q2] and S3, `AgentLiveReadTest`, `AgentSkillsTest`.

**Visibility.** `open_scene` and `close_scene`: GuiFull only. `new_scene`: Headless (as before) and now
GuiFull, whose schema has no `discardUnsaved` (strict arguments make it -32602). Headless has no
`open_scene` / `close_scene` (hidden, so a call is -32601): a headless session is bound to the file it was launched on, and `new_scene` is
its one re-target; another file is another `rise mcp --scene`. They are not in `kToolDefs` (frozen), so the
P6 parity pin is untouched; like `save_scene` they are external-only and InProcess does not route them.

**The ask, and why it cannot deadlock.** The session checks what it can see on the serve thread: Full
control (a window-scene host, a controller, a harness label, Owner), the root (an untitled scene has none),
and the path through the jail by the session's root pin: relative, no `..`/`~`/absolute, `.RISEscene`, a
regular file with one link on the root's volume, reached without a symbolic link (`LeafStat` walk). For
`new_scene` the created-path rules of S10 and "must not exist". Only then is the request posted to the host
through the endpoint's scene-request hook (the bridge posts to the main queue and returns). The serve thread
waits at most 5 s. It holds the server's session lock while it waits and no other lock; every host-thread
endpoint entry that takes that lock (`Stop`, `SetAccess`, `AttachScene`, `DetachScene`, `SceneLoadFailed`)
first abandons a waiting request and blocks new ones until it returns (review P3), so the main thread never waits behind a scene request (it can still wait for one ordinary call in flight, bounded as before). A request not decided in time
is abandoned; a late decision on it does nothing.

**The decision (main thread), in order.** The window's own refusals (`RenderViewModel`): unsaved scene-editor
text (not retriable), a modal dialog or sheet, a production render, a load in progress, the user's preview
playback, the in-app agent busy. Then the library's: no scene (close_scene only, see the follow-up); unsaved changes in the controller (not
retriable: "call save_scene first, or ask the user"); `HarnessSceneSwapRefusal`, all retriable: a render
owning the scene, the user's playback, scrub, live run or live call in progress, another harness session's
live run (the P5 `HarnessMayDrive_` rules), an open transaction, a gizmo drag, a save. Under the request
lock, so the waiter cannot give up in between: `open_scene` re-checks the path, `new_scene` writes the file
(nothing is written for a refused request). No prompt is ever shown for a harness.

**The change.** The window carries an accepted request out exactly as its own Clear & Load or Clear Scene
(`continueClearAndLoad`, `performClearScene`), so the harness path drops the same things the user's path
does: the in-app chat turn (refused if busy, above), every harness session's live run (P5: session close),
staged builds and tickets (session state). Render jobs and bakes of any harness keep running, as on the
user's own switch. The detach and the attach that follow keep the REQUESTING session
(`DropAllSessionsKeeping`): same Mcp-Session-Id and label, its old adapter and `AgentSession` destroyed with
the old scene (its live run ended), a fresh one built on the new scene. So no ticket, plan, revert ring,
image reference or head of the old scene survives: an old `baseHeadVersion` is a conflict (the new load mints
a new uuid) and an old ticket is `unknown_ticket` (tested). While the file loads the kept session answers
"RISE is opening ..."; a load that fails answers "RISE could not load ..." (`sceneLoadFailed`). Every other
session is dropped as on any switch (404, and `rise mcp` re-attaches with its reset rule, since the record's
scene and generation changed). `rise mcp` adopts the record change that follows its own client's accepted
request without re-attaching (`mOwnSceneChange`, same pid, stamp, port, token and mode); if the endpoint did
not keep the session, the 404 re-attaches as before. Activity: `open_scene` / `new_scene` is an entry in the
NEW scene's feed (the list the window shows after the switch); `close_scene` is an entry in the closed
scene's feed, which the window reads just before clearing it.

**Root after an open.** The project root is the directory of the scene the USER opened (or saved as), by
identity (`JailRootPin`, taken at the user's attach), and stays so while the window shows scenes a harness
opened under it: sessions arm on that pin (`SetDeclaredProjectRoot`, adopted as is, never re-pinned by name).
So a harness can open `sub/b.RISEscene` and then `a.RISEscene` again, and `copyTo` still lands at the root; it
can never reach above the root, and a root moved or replaced since is refused by every jail. A scene the user
opens, or a Save As, sets the root again. Relative `cache` values in a subfolder scene resolve under that
subfolder, which is not `<root>/caches/`, so new ones there are refused (as for headless `new_scene` into a
subfolder).

**Revoke.** A Revoke abandons a waiting request. One the window already accepted is not undone: the window
keeps what it shows and the old scene is never reopened. Its hold ends, harness work stops as before (S11
jobs, bakes, live runs), and the granted root is cleared, so the next grant's root is the shown scene's own
folder (narrower or equal). Leaving Full for Review also ends a pending change's hold.

**close_scene** leaves no scene; the kept session answers that the scene was closed (superseded by the
follow-up below: it can open the next one itself). `open_scene` replaces the scene directly and is the way to
switch.

**Only a real window can show:** that the main-queue hook runs while an `NSAlert` is up (it is refused as a
dialog; the GCD main queue is serviced in modal run-loop modes), the scene-editor dirty refusal, the
production-render and preview-play refusals, the activity row ordering in the panel, and that the TopBar,
recents and title follow a harness open as they do a user open (the same code path).

**`tools/list`.** GuiFull/Commit 58 tools, 66,083 bytes (gate 68,000): +1,544 for `new_scene` (604, without
`discardUnsaved` and `template`), `open_scene` (557) and `close_scene` (383). Headless/Commit 56 tools, 65,234;
Headless/Read 56, 66,191 (the shared `new_scene` text is shorter than before); Headless/Propose 39, 45,783;
GuiReview 22, 29,141.

**Red-proofs** (each a temporary edit, reverted; `git status` clean after).

| Mutation | Failing assertions |
|---|---|
| the controller's unsaved check skipped in `DecideSceneRequest` | `AgentHarnessEndpointTest` 14: "Q2 MONEY: open_scene is refused while the window has unsaved changes", the same for close_scene and new_scene, "the unsaved edit is still there; nothing was opened", and nine that follow from the scene having switched (13) |
| the granted root not declared (sessions re-pinned at the opened scene's folder) | "the root did not narrow to sub/: copyTo lands at the root", "Q2 MONEY: back to the parent folder's scene", new_scene and load-failure checks (5) |
| the asking session not kept (`keep.clear()`) | "Q2 MONEY: the SAME session id reads the new scene" (404), the stale base / stale ticket / root / new_scene / load-failure / closed-session checks, "Q2p MONEY: the asking client goes on in the same session" (12) |
| `SetAccess` does not abandon a waiting request | "an access change abandons the waiting request at once (19941 ms, not the 20 s wait)" |
| `WhyNotOpenableScene` accepts a non-regular leaf | "open_scene refuses a symbolic link to a file outside the root" and every later check (18) |
| `new_scene.discardUnsaved` not hidden for GuiFull | `AgentMcpAdapterTest` [Q2]: "GuiFull/Commit new_scene listed WITHOUT discardUnsaved", "GuiFull new_scene{discardUnsaved} is -32602"; endpoint test "GuiFull lists ... without discardUnsaved" (the dispatcher's own refusal still answered -32602: defence in depth) |
| the proxy never adopts its own change | "Q2p MONEY: ... with no reset" (the reset error came back) |
| `HarnessSceneSwapRefusal` ignores an open transaction | "refused (retriable) while the user is in the middle of an edit" and the checks after it (the run then stalls with no scene) |

Not red-proved separately: the abandon in `Stop` and `SwapScene_` (same call as `SetAccess`'s), the other
refusals inside `HarnessMayDrive_` (P5's own tests cover them), and "fresh session" by keeping the old adapter
(that would leave an `AgentSession` on a destroyed scene).

**Suites (final tree).** `AgentHarnessEndpointTest` 649 (section 14 and 14b: 62), `AgentMcpAdapterTest` 7,425,
`AgentLiveReadTest` 375, `AgentLiveCommitTest` 888, `AgentSkillsTest` 626, `AgentCliStdioSuiteTest` (13 + 40),
`AbiAndCodeInvariantsTest` 428, `BuildParityTest` 36, `AgentSaveSceneTest` 162, `AgentLoopbackHttpTest` 231;
`tools/harness_stress.py` 67 checks. No warnings in `make all`, any test build, or the Xcode `RISE-GUI`
Development build.

### Q2 follow-up (2026-12-11, coordinator rulings)

1. **The answer waits for the load.** An accepted `open_scene` / `new_scene` now answers once the window has
   attached the new scene: `{ok:true, status:"opened"|"created", path, headVersion}`, so a harness can edit at
   once. A load that fails answers `{ok:false, status:"load_failed"}`. The wait is at most 60 s
   (`kSceneLoadWaitMs`); past that the answer is `status:"opening"` and says to poll `app_state` or
   `read_document`.
   - **Why it cannot deadlock.** The window's detach and attach take the server's session lock, so the wait
     cannot happen inside the dispatch. The acceptance creates a `SceneLoadWait_` (under the request lock,
     before the window can attach anything); the dispatch returns; the server releases the session lock and
     calls the new `IMcpSessionHost::AfterDispatch` on the serve thread with NO lock held, which waits on the
     request condition variable and rewrites the verb's answer. Signals: the attach that completes the change
     (`Loaded`, with `ReadAgentHeadVersion` of the new controller), `SceneLoadFailed` (`Failed`), and
     `Cancelled` from `Stop` and `SetAccess` (both before they join or drain anything) and from an attach of
     some other scene. A Revoke therefore returns at once and the waiting call is answered "opening ... harness
     access was turned off".
   - The serve loop is serial, so other clients wait while a scene loads; they were dropped by the switch
     anyway, and the bound is 60 s. `rise mcp`'s call timeout is 120 s.
2. **An empty window takes `open_scene` and `new_scene`.** A Full-control adapter with no scene gets a
   scene-less window host (`AgentMcpAdapter::SetScenelessWindowHost`): `open_scene`, `new_scene` and
   `read_skill` answer; every other tool answers the no-scene message, as before. The checks are the session's
   (`AgentSession::RequestWindowSceneFor`, shared with the session path) on the endpoint's pinned root:
   - the root is the last one pinned in this app run: the folder of the last scene the user opened or saved
     as, by identity, kept across a close (the harness's or the user's Clear Scene) and across an untitled
     scene (which pins nothing);
   - no pin (nothing opened since launch, or after a Revoke, which clears it): refused, "ask the user to open
     a scene first", before the window is asked;
   - `close_scene` in an empty window is refused;
   - the window side: `RenderViewModel` no longer refuses for "no scene" (the library does that for
     `close_scene`), and loads into an empty window with the plain `loadScene`, as the user's Open does;
   - the session keeps its id across it (the kept session's adapter carries the transport label,
     `SetHostLabel`).
   - **Record and `rise mcp`.** The record names no scene (`scene:""`) while the window is empty; `rise mcp`
     attaches to it as to any window (`--match` matches the scene path, so it does not pick an empty window).
     `tools/list` is the GuiFull list whatever the window shows (tested byte-for-byte against the null-session
     GuiFull adapter), and every listed tool is routable (never -32601): in an empty window most answer the
     no-scene message, as before.
3. Headless keeps `open_scene` / `close_scene` hidden; the surface rule above now says so.
4. Revoke clears the pinned root (unchanged).
5. **Budget.** GuiFull's gate is 80,000 (owner-goal decision, in the surface rules and the S3 test comment);
   Headless stays at 68,000. GuiFull/Commit is now 58 tools, 66,128 bytes (`open_scene` 582, `close_scene`
   403, `new_scene` 604); Headless/Commit 65,234, Headless/Read 66,191 (unchanged).

**Red-proofs of the follow-up** (temporary edits, reverted; one left a stray `a.RISEscene` in the worktree
from the mutated root, removed).

| Mutation | Failing assertions |
|---|---|
| `AfterDispatch` returns the answer without waiting | "open_scene is accepted" (status `opening`), "Q2 MONEY: the open_scene answer waited for the load and carries the new scene's headVersion (null vs ...)", "the open_scene answer is the load error", and the rest of the run then races the load |
| `Stop` does not end the load wait | "Q2 MONEY: Revoke during a load returns at once and answers the waiting call (2888 ms)" |
| `SetAccess` does not end the load wait | "Q2 MONEY: an access change ends the load wait at once (19893 ms, not the 30 s wait)" |
| no scene-less host on an empty window | "an empty window still serves read_skill", "Q2 MONEY: after its own close_scene the same session opens a scene into the empty window", "Q2 MONEY: after the user's Clear Scene a client creates a scene in the empty window", the load-wait checks, "after a Revoke an empty window has no root ...", "Q2n MONEY: open_scene / new_scene in a window that has shown no scene ..." (9) |
| an empty window with no pin falls back to the working directory | "Q2n MONEY: open_scene / new_scene in a window that has shown no scene is refused (no root)", "after a Revoke an empty window has no root", "Q2n nothing reached the window" (5) |

**Only a real window can show** (in addition to the list above): the plain load into an empty window after the
user's Clear Scene, and a long load of a large scene against the 60 s bound.

**Suites (follow-up, final tree).** `AgentHarnessEndpointTest` 668 (sections 14, 14b, 14c: 81),
`AgentMcpAdapterTest` 7,425, `AgentLiveReadTest` 375, `AgentLiveCommitTest` 888, `AgentSkillsTest` 626,
`AgentCliStdioSuiteTest` (13 + 40), `AbiAndCodeInvariantsTest` 428, `BuildParityTest` 36, `AgentSaveSceneTest`
162, `AgentLoopbackHttpTest` 231; `tools/harness_stress.py` 67 checks. No warnings in `make all`, any test
build, or the Xcode `RISE-GUI` Development build. (`AbiAndCodeInvariantsTest` scans the worktree, so it must
run after the Xcode DerivedData folder is removed: it counts the bundled skills copy as an unregistered surface.)

### Q2 review fix round (2026-12-11)

**P1-1: a folder swapped while the window loads.** The jail checks `rel` without following symbolic links, but
the window loads the absolute path by name, later and on another thread. A folder replaced by a symlink in
between made the window load a file outside the root, and the arrival then rooted sessions at the scene's own
folder (the symlink's target), or, if the request had been cancelled first, pinned that folder as the user's root.
- **What is recorded.** At acceptance (under the request lock) the checked leaf's device and inode, the pin and
  `rel` go into `mHarnessLoad`, beside the request bookkeeping. It survives a cancel (Stop, SetAccess, another
  scene first), so a late arrival of that path is still the harness's.
- **On arrival** (`VerifyHarnessLoad_`): the Job's load identity (a stat of what it loaded) must be that inode,
  AND a fresh symlink-free walk of `rel` under the pin must reach that inode at the same absolute path.
- **Fail closed.** If either differs, no harness session works on the scene at all (`SceneRooting_::
  HarnessUnverified`): every client's adapter is session-less, so nothing reads it, saves it or roots at it; the
  answer to the waiting call is `load_failed` saying so, and the activity entry says "not the checked file".
  `open_scene` / `new_scene` still work over it, under the user's root.
- **A harness-caused attach never moves a root.** `mGrantedRoot` is set only by a user attach (and cleared by
  Revoke). A verified harness scene is rooted ONLY at the granted root; when there is none (after a Revoke) its
  sessions have no root (`SetDeclaredScenePath("")` with a reason), never the scene's own folder. Audit: the
  only writers of `mGrantedRoot` are `SwapScene_`'s user branch and `Stop`; the only place containment is
  armed from an attach is `CreateAdapter`, which follows `mSceneRooting`.
- **Residual (corrected by the re-review fix below).** This round's text called a swap put back between the
  window's read and the Job's stat a narrow "exact timing" race. It was not: the read was by path and the stat
  came after the whole derive, so the window was as long as the derive, and with a FIFO leaf it was
  deterministic. The re-review fix closes it by taking the identity from the descriptor the bytes were read
  through.
- **Tests.** `AgentHarnessEndpointTest` 14: the reviewer's probe (a 400 ms load; `rename(sub, sub_real)`,
  `symlink(outside, sub)` after acceptance), in both orders (during the load, and after a SetAccess cancel): the
  window loads the outside file; `read_document` and `save_scene{copyTo}` are refused, nothing is written inside
  or outside the root, `b.RISEscene` (only outside) does not exist under the root, and `a.RISEscene` opens
  again. After a Revoke a harness-opened scene has no root and nothing can be written beside it.

**P1-2: duplicate JSON keys.** `JsonValue::set` appended, and `find` took the last, so a rewritten result
carried `status` twice. `set` now REPLACES an existing key in place (keeping its position). Objects under 32
keys scan; from 32 keys an index (`shared_ptr<unordered_map>`, copy-on-write when a copy shares it) keeps `set`
and `find` O(1) amortised: 200,000 keys set one by one take about 20 to 40 ms. A parsed object with a repeated
key keeps it once (last value). Audit: the only producer of a duplicate on the wire was `tools/list` itself,
`file_build_plan`'s `elements` added again by `WithStagedBuildParams`; the fix removes about 1 KB from every list
that has it. Wire checks: `AgentHarnessEndpointTest` scans every response body (and every tool result text that
is JSON, through HTTP and through `rise mcp`) with an independent scanner; `tools/harness_stress.py` parses every
message and result with an `object_pairs_hook` that records duplicates.

**P2: the in-app chat.** A switch resets the in-app chat exactly as the user's own Open does (`sceneClosed`:
transcript, input, attachments, proposals). The transcript going is accepted. Work the user has not sent or
approved is not: `RenderViewModel` refuses (not retriable, "ask the user") while the chat has an unsent draft,
an attachment or a pending proposal.

**P3.**
- **Block, not only abandon.** Every host-thread entry that takes the session lock (`Stop`, `SetAccess`,
  `SwapScene_`, `SceneLoadFailed`) holds a scene-request block (`SceneRequestBlock_`) for its whole run; a
  request submitted meanwhile is refused at once (checked under `mSceneRequestMutex`), so none can register just
  after the abandon and keep the main thread waiting 5 s.
- **What a switch loses, as the user's own Open does.** Named views and the Home view, a production render
  shown only in the window (not saved with File > Save Rendered Image or the scene's file output), an
  uncommitted Properties field, the in-app chat's transcript, viewport layout state tied to the scene. The window
  cannot tell whether a finished production render was written to disk by the scene's own file output, so a
  switch is not refused for it; this is the harness's to know (ask the user before switching away from a render
  they have not seen saved).
- `close_scene` is `destructiveHint:true`.
- The Full-control confirmation says a harness switch disconnects other connected tools and resets the chat.

**`tools/list` after the fix round** (the duplicate `elements` gone): Headless/Commit 56 tools, 64,218 bytes;
GuiFull/Commit 58, 65,111 (gate 80,000; `open_scene` 582, `close_scene` 402, `new_scene` 604); Headless/Read 56,
65,175; Headless/Propose 39, 45,783; GuiReview 22, 29,141.

**Red-proofs of the fix round** (temporary edits, reverted; `git status` clean after each).

| Mutation | Failing assertions |
|---|---|
| `VerifyHarnessLoad_` always true | both probe orders: "the open_scene answer says the loaded file is not the checked one", "P1-1 MONEY: no session reads the outside file", "nothing can be saved from it", "the session opens a checked scene again" (10) |
| a harness-caused attach pins its own folder as the granted root | the probes ("the root did not move to the outside folder", "no session reads the outside file", ...) and every later root check (22) |
| a verified harness scene with no granted root falls back to its own folder | "P1-1: after a Revoke a harness-opened scene has NO root", "... and nothing can be written beside it" |
| `JsonValue::set` appends again | `AgentMcpAdapterTest`: "P1-2 a second set replaces in place", "a parsed duplicate key is held once", "an indexed object replaces in place"; `AgentHarnessEndpointTest`: "P1-2 no response ... carried a JSON key twice (... `elements` in tools/list)"; `harness_stress.py`: "no JSON object ... carried a key twice (duplicates: ['elements'])" |
| `SubmitSceneRequest_` ignores the scene-request block | "review P3: a request while a host-thread entry holds the block is refused at once (3001 ms)" |

P2 (the chat refusal) lives in `RenderViewModel` and has no test seam without a window; it compiles warning-free.

**Suites (fix round, final tree).** `AgentHarnessEndpointTest` 682 (section 14 to 14c: 95), `AgentMcpAdapterTest`
7,407 (fewer than before: the duplicated `elements` property was checked twice), `AgentLiveReadTest` 375,
`AgentLiveCommitTest` 888, `AgentSkillsTest` 626, `AgentCliStdioSuiteTest` (13 + 40), `AbiAndCodeInvariantsTest`
428, `BuildParityTest` 36, `AgentSaveSceneTest` 162, `AgentLoopbackHttpTest` 231; `tools/harness_stress.py` 68
checks. No warnings in `make all`, any test build, or the Xcode `RISE-GUI` Development build.

### Q2 merged with Q1/Q3 and origin's multi-simulation Phase 0 (2026-12-11)

`q2-documents` merges master `b493f91d4` (Q1/Q3) as `27cbb8dfd` and master `e56b7a6fb` (origin's multi-simulation
Phase 0, no conflicts) as `c9ce7c7c7`.
- **Conflicts and their resolutions.** The destructive-hint and known-tool lists, the controller (Q2's
  `HarnessSceneSwapRefusal` beside Q1/Q3's functions), the S3 roster (67 names) and class rows, the skills test
  lists, `AgentHarnessEndpointTest` (Q2 is section 14, Q1/Q3 section 15; both `--q2` and `--q`), and this doc:
  everything from both slices was kept.
- **One definition of unsaved work.** `SceneEditController::UnsavedReasons` ("edits" plus the scene editor's
  unapplied text the window pushes) is what app_state reports as `scene.unsavedReasons` AND what
  open_scene / new_scene / close_scene refuse on. The window's own `isEditorDirty` check in `RenderViewModel` is
  gone (it pushes the state instead). An editor the window has not reported yet refuses, retriable.
- **app_state across Q2.** After an open or new it reports the new path and headVersion, with the window's part
  `unavailable` until the window's first poll for the new controller (tested). In an empty window (or over a
  scene no harness session works on) the session-less adapter answers app_state itself: `scene.open`, path,
  unsaved reasons, `projectRoot`, `canOpen` and `window.reason`; `read_log` answers too. A harness-opened scene
  with no root keeps its path in app_state (`SetNoProjectRoot` instead of an empty declared path).
- **Undo / redo across an open.** The old scene's history goes with it: `undo` on the new scene answers
  `ok:false, reason:"nothing_to_undo"` and changes nothing; in an emptied window it answers the no-scene message.
- **Opening guidance.** A load longer than the wait says to poll app_state until `scene.path` is the file.
- **Json.** The wire scan now also runs over section 15 (Q1/Q3) and found no repeated key. The merge gate found
  one regression of the review round's replacing `set`: it also de-duplicated PARSED input, so
  `HyLIoSResolvedExperiment` (which must refuse a repeated key) accepted `{"x":1,"x":2}`. `JsonParse` now keeps a
  repeated key as written (`AppendParsedMember`); `find`, `get` and `set` act on its last occurrence; what RISE
  builds still never holds a key twice (`25e256425`).
- **Red-proofs.** The refusal on `HasUnsavedChanges` alone: "Q1+Q2 unapplied editor text ... open_scene is
  refused for it" fails. The unknown-editor refusal removed: "an editor the window has not reported yet refuses"
  fails. No session-less app_state: "app_state in the emptied window ..." fails. The parser using `set` again:
  `HyLIoSResolvedExperimentTest` fails ("unexpected rejection ... duplicate JSON key"; it did at the merge gate).
- **`tools/list` (combined).** GuiFull/Commit 62 tools, 67,199 bytes (gate 80,000); Headless/Commit 58, 65,396;
  Headless/Read 58, 66,353 (gate 68,000); Headless/Propose 41, 46,961; GuiReview 22, 29,141.
- **Gate (one run over both merges and the Json fix).** `AgentHarnessEndpointTest` 803, `AgentMcpAdapterTest`
  7,552, `AgentLiveReadTest` 392, `AgentLiveCommitTest` 897, `AgentSkillsTest` 630, `AgentCliStdioSuiteTest`
  (13 + 41), `AgentSaveSceneTest` 162, `AgentLoopbackHttpTest` 231, `SceneEditTransactionTest` 275,
  `EntityTemplatesTest` 531, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68; the JsonValue users
  `AgentAutonomyPolicyTest` 404, `AgentChatLoopTest` 2,002, `AgentChunkCrudTest` 4,550,
  `AgentCompletionHandoffTest` 649, `AgentEndToEndAuthoringJourneyTest`, `AgentEvalCheckTest` 1,767,
  `AgentExternalEvalTest` 62, `AgentEvalLiveTransportTest` 450, `AgentEvalReplayTest` 270, `AgentFirstSliceTest`
  380, `AgentJsonLifetimeTest`, `AgentJsonLocaleTest`, `AgentObjectMapTest` 254, `AgentGeometryVerbsSuiteTest`,
  `AgentRenderAsyncTest` 850, `AgentRenderAnchorTest` 262, `AgentMaterialVerbsSuiteTest`,
  `AgentProposeRenderTest` 555, `AgentStagedBuildTest` 744, `AgentViewportReadTest` 463,
  `AgentRevertRevisionTest` 187, `AgentReadValidateTest` 436, `AgentTrajectoryTest` 206,
  `AgentViewModeRenderTest` 833, `HyLIoSLocalBakeTest`, `HyperspectralOutputTest`, `HyLIoSResolvedExperimentTest`,
  `RenderJobManagerTest` 227 (needs `RISE_MEDIA_PATH`), `SimulationBakeManagerTest` 418; `tools/harness_stress.py`
  72 checks. No warnings in `make all`, any test build, or the Xcode `RISE-GUI` Development build.

### Q2 re-review fix (2026-12-11): the load identity is the file read

**P1.** `Job::LoadAsciiSceneViaCst` read the scene through `std::ifstream` by path and recorded the load
identity with a second stat by path after the whole `DeriveToJob`; `LoadAsciiSceneAuto` read the file a further
time to classify it. A folder swapped in for the read and put back before that stat passed both of
`VerifyHarnessLoad_`'s checks: the reviewer's probe succeeded deterministically with a FIFO leaf (the reader
blocks until the attacker has written and put the folder back), and in 6 of 8 tries with a regular outside scene
swapped back 5 to 30 ms after the read, after which `save_scene{copyTo}` wrote the outside content inside the root.
- **Fix (every load, POSIX).** `ReadSceneFileOnce_` opens the file once (`O_RDONLY | O_NONBLOCK | O_CLOEXEC`, so
  a FIFO can never hold the load), `fstat`s that descriptor and refuses anything but a regular file (FIFO, device,
  socket, directory), reads the bytes through it, and records the identity from that same descriptor
  (`CaptureFileIdentityOfDescriptor`, beside `CaptureFileIdentity`). `LoadAsciiSceneAuto` classifies and loads
  those same bytes (`LoadAsciiSceneViaCstFromText_`); there is no second read. The arrival check's inode
  comparison therefore compares the checked inode with the inode the scene was derived from, and the fresh
  no-follow walk binds it to `rel`. A leaf symlink is still followed for users' own opens (a harness's `rel` is
  already refused if any component is a link, and a leaf swapped to one reads another inode). Windows
  (unmaintained) keeps the by-path read.
- **The window's path.** `RenderViewModel.loadScene` -> `RISEBridge.loadAsciiScene` -> `Job::LoadAsciiSceneAuto`:
  the one read above. Native v7 refuses `> load` includes; no CST re-read or reload happens on attach. Two by-path
  reads remain and are not the scene: media a chunk names (textures, meshes; doc 92's unjailed-read residual) and
  the scene editor's display text (`refreshEditorContents`), which the user applies or not.
- **Tests.** `AgentHarnessEndpointTest` 14: the swap put back from `Job::ForTest_SetAfterSceneReadHook` (between
  the read and the identity record, no sleeps): the window read the outside file and the folder is back, the
  answer is `load_failed`, no session reads it, `copyTo` writes nothing. The reviewer's FIFO variant with a
  writer thread playing the attacker: nothing loads (`load_failed`), nothing the FIFO carried is readable, and a
  checked scene opens again.
- **Red-proofs.** The by-path identity record restored: "swap put back after the read ... fails closed" (the
  answer was `opened`), "no session reads the outside content", "nothing of it is saved inside the root" fail.
  The whole old read restored (by-path `ifstream`, blocking, by-path identity): those three plus "(FIFO leaf) the
  window refuses to read a FIFO" (`opened`) and "no session reads what the FIFO carried" fail, deterministically.
- **P3s.** The index rebuilt after a copy-then-set and the `use_count()` copy-on-write test are left as they are
  (noted by the review; the rebuild is O(n) once per shared copy).
- **Merge and gate.** Master `66acdb691` (the Delete-undo anchor fix) merged as `b5c668aa1` (one doc conflict:
  the Q3 follow-up section is kept before the Q2 sections). One gate over the fix and the merge:
  `AgentHarnessEndpointTest` 812, `AgentMcpAdapterTest` 7,552, `AgentLiveReadTest` 392, `AgentLiveCommitTest` 897,
  `AgentSkillsTest` 630, `AgentCliStdioSuiteTest` (13 + 41), `AgentSaveSceneTest` 162, `AgentLoopbackHttpTest` 231,
  `SceneEditTransactionTest` 275, `EntityTemplatesTest` 550, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68,
  and the 29 JsonValue users of the last round (all passing; `RenderJobManagerTest` 227 with `RISE_MEDIA_PATH`);
  `tools/harness_stress.py` 72 checks. No warnings in `make all`, any test build, or the Xcode `RISE-GUI`
  Development build. `tools/list` unchanged: GuiFull/Commit 62 tools, 67,199 bytes; Headless/Commit 58, 65,396;
  Headless/Read 58, 66,353.

### Q2 follow-ups (2026-12-11, branch `q2-followups`)

**P2-1: the scene editor re-read the scene by path.** After every load, success or failure, the window filled
its scene editor with `String(contentsOfFile: path)` (`RenderViewModel.refreshEditorContents`). A folder swapped
in for that read put outside bytes into the editor without marking it dirty, and Save & Reload (enabled when
nothing was dirty) wrote them over the scene inside the root with one click; a deliberately failed load (a
FIFO) still won the editor read.
- `refreshEditorContents` now fills the editor from the retained document (`serializedSceneText`: the bytes the
  scene was loaded from, and what a save writes), whenever a scene is loaded. That covers the load and the four
  save paths that refresh it (Save, Save As, the Properties panel's save and Save As).
- After a failed load the harness asked for, nothing is read by path: the editor is left empty and the error is
  shown (the top bar, the log). A user's own failed open still shows the file so they can fix it (the P1-6
  behaviour); the user chose that path, and no harness is in the loop.
- Save & Reload is disabled while the editor holds no unsaved text.
- Audit of other by-path reads of the open scene in Swift: recent files hold paths only; there are no
  thumbnails; jump-to-source takes its locations from the retained document (`getEntitySourceLocation`); Reveal in Finder only shows a simulation cache folder. The simulation probes
  (`SimulationProbes.swift`, a developer bootstrap behind environment variables) read a scene by path for their
  own checks; they are not reachable by a harness.
- Only a real window shows this (no unit-test seam for `RenderViewModel`); it builds warning-free.

**P2-2: the tests now load as the app does.** The stand-in window (`Q2Host`) loads through
`LoadAsciiSceneAuto`, the app's route (`RISEBridge.loadAsciiScene`), not `LoadAsciiSceneViaCst`. Section 14d
checks that route directly: the load identity is the file read (inode and size), a FIFO is refused at once, a
missing file is refused, and a file written while it is read is refused.

**P3s.**
- Open and read errors carry `strerror(errno)`.
- The open adds `O_NOCTTY`.
- The identity is taken from the descriptor BEFORE the read and again after it; a change in between (size,
  mtime, inode, or bytes read short of the size) refuses the load, so the save guard's baseline describes exactly
  the bytes read.
- An open refused with `EWOULDBLOCK` / `EAGAIN` (a Linux lease under `O_NONBLOCK`) is retried blocking. A FIFO
  never answers that (its non-blocking open succeeds and is refused as non-regular), so the retry cannot wait on
  one.
- The test hook pointer is atomic.
- **Pipes stay refused for every load**, the CLI's included (`rise <(...)`, `/dev/stdin`): the reader cannot tell
  a harness's load from another, a pipe has no identity to check, and a process-wide switch for the CLI would
  also reach `rise mcp` in the same binary. Write the scene to a file.
- The JSON index rebuild after copy-then-set and the `use_count()` copy-on-write test are left as noted.

**Red-proofs.**
- `LoadAsciiSceneAuto` handing on no read identity (so the load identity falls back to a stat by path): section
  14's "swap put back after the read ... fails closed", "no session reads the outside content" and "nothing of it
  is saved inside the root" fail. These had stayed green before because the host loaded through
  `LoadAsciiSceneViaCst`.
- The before/after identity comparison removed: "Q2r a file that changed while it was read is refused" fails.
- The FIFO refusal's red-proof is the previous round's (the old blocking read).

**Gate (follow-ups).** `AgentHarnessEndpointTest` 817 (`--q2` 115), `AgentSaveSceneTest` 162, `AgentMcpAdapterTest`
7,552, `CliOverridesTest` 77, `SceneVariantTest` 32, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68;
`tools/harness_stress.py` 72 checks. No warnings in `make all`, any test build, or the Xcode `RISE-GUI` Development
build.

### Q3 leftovers (branch `undo-leftovers`)

- **Light edits keep their own spacing.** The light-edit undo above wrote back the token-joined value, so
  `position   0  -3  0` came back as `position 0 -3 0`, and an earlier Duplicate of that light could then not undo (the
  copy no longer had the recorded bytes). A light edit now records the light chunk's whole text before and after, and
  Undo / Redo swap it verbatim through `Job::ApplyCstParamEditOwnerRestore` (the harness patch path's route,
  `SceneEditor::RouteLightOwnerRestore_`) when the chunk still holds the expected text; otherwise the value routes as
  before.
- **Neighbours by bytes.** See the anchor paragraph above: a neighbour whose identity count changed is matched by its
  bytes or not at all.
- **Redo from the chunk after.** See the Redo bullet above.
- **Environment edits undo.** Pre-existing: the `radiance_*` edits (intensity, rotation, background, and the bind and
  unbind inside Add and Remove) mirrored into the Document with no history record, so an undo left the rasterizer's
  text changed, and Add / Set file were two or more records. Each Environment panel action is now one labelled step
  (Add Environment, Set Environment Intensity, Rotate Environment, Show / Hide Environment Background, Set
  Environment, Remove Environment); see the review fix round below for how it is recorded (the first version swapped
  the whole document, which lost edits made since). A legacy scene with no Document is unchanged. After a Remove the live
  `radiance_scale` / `radiance_background` keep their values while the document drops them (they act on no map); a redo,
  a re-derive, reads the document's defaults.

**Tests (`EntityTemplatesTest`).** T2h: the first of two unnamed rasterizers removed out of band, the painter between
them comes back before the remaining one, byte for byte. T2i: the same shape's redo takes out exactly the Delete's
bytes. T2j: an unnamed `timeline` removed and undone, then a second timeline put out of band right after the chunk
before it; the redo must anchor on the chunk after (the by-name erase refuses as ambiguous). T2k: a duplicated and the
original light with `position   0  -3  0`, moved and undone (and redo-undo), and the Duplicate still undoing. T2l: each
of the six Environment actions is one labelled step, undo and redo byte for byte with the live environment following.
T2f: the probe now mixes the six Environment actions in: **426 steps checked, 426 exact** (147 of them with an
Environment step).

**Red-proofs** (each reverted after):

| Mutation | Failing assertions |
|---|---|
| A neighbour by ordinal only (the old rule) | T2h MONEY, "byte for byte where it was" |
| Redo from the chunk after points past the bytes (the old rule) | T2j MONEY (the by-name fallback refuses: two unnamed timelines) |
| Light undo / redo without the owner swap | T2k: all four checks |
| The Environment step records nothing (first version) | T2l: 17 checks (one step, label, undo byte for byte, live environment); T2f: every seed; `AgentChunkCrudTest` BR14 [environment]: 3 checks |

### Q3 leftovers, review fix round

**P1: an Environment step's Undo or Redo discarded later edits that had no history record.** The step recorded the
whole document, so its Undo or Redo put that text back over everything changed since; the Film inspector's edits and
film presets wrote the document with no record, so Set Environment Intensity, then film height 40, then Cmd-Z put the
film back to 24, in the text and live. Now:
- **One chunk, not the document.** `SceneEdit::PanelChunkSwap` records ONE singleton chunk's text before and after (the
  active rasterizer, or `film`) and the live state the edit found and left. Undo / Redo swap that chunk's text byte for
  byte, Document-only (`Job::ApplyCstSingletonChunkSwap`, appended to `IJobPriv`), then replay the live state as the
  forward edit did (`SetRasterizerParameter` and `ClearGlobalRadianceMap`, or `SetFilm`). When the chunk no longer
  holds the expected text the step refuses with a notice; nothing else in the Document is touched. No re-derive, and no
  whole document in the history.
- **The step.** `SceneEditController::PanelStep_` (it replaces `EnvironmentStep_`) takes the chunk's text and the live
  state before the action and, after it, pushes the swap together with what the action recorded itself -- Add's
  painter insert (the anchored `AgentInsertChunk` record), Set file's `file` edit (`SetAgentCstParam`, with its owner
  text) -- as one labelled record or one composite (`SceneEditor::PushPanelStep`). An action that changed nothing
  records nothing, and a no-op record it pushed is dropped.
- **The audit.** The controller's other Document writers with no history record were the Film inspector (width,
  height, pixelAR) and film presets; both are now panel steps ("Set Film Width", "Set Film Height", "Set Film Pixel
  Aspect Ratio", "Film Preset <label>"). Rasterizer, animation, geometry, painter and simulation inspector edits already
  ride the recorded agent param path; camera, rasterizer, animation and variant activations write no Document text.
  A film chunk the scene lacked is appended by the first film edit (`ApplyCstFilmEdit`'s insert), and that step's undo
  removes exactly that tail again.

**P2: an Environment action during an agent render froze the window.** The step took the editor mutex (which the
render holds) before checking the render gates, so `SetEnvironmentScale` waited out a 3 s render with the admission
lock held. The step now checks `mAgentRenderBlocksInteractive` / `mRenderOwnsScene` first and refuses at once.

**P3.** Set file to the file already bound is a no-op: no step, and the redo stack is kept. The dirty notification
goes out after the admission lock is released (the step defers it for its life).

**Tests.** `EntityTemplatesTest` T2m: an out-of-band film edit (a direct Job call, what the inspector used to do)
survives an Environment step's undo and redo -- intensity, Add, Remove -- in the text and live; the reviewer's
sequence with the inspector undoes the film edit, then the intensity; a step whose rasterizer chunk changed out of band
refuses with a notice and changes nothing. T2n: the Film inspector's width, height and pixelAR edits and a preset are
each one labelled step, byte for byte both ways with the live film following; the same preset again records nothing.
T2l: Set file to the bound file records nothing and keeps the redo. T2f: the probe adds film edits and presets
(**407 steps checked, 407 exact**, 151 of them Environment or film steps). `EnvironmentEditTest` E8: during a 1.5 s
agent render every Environment action refuses in 0 ms and nothing changes. `AgentChunkCrudTest` BR14, `RewireConnectionTest` 9
and `GeometryPanelJumpTest` T29d used the film inspector as their "edit outside the history"; it is a step now, so
they make that edit out of band (a direct Job call), and BR14 checks a film inspector edit after a batch is its own
step.

**Red-proofs** (each reverted after):

| Mutation | Failing assertions |
|---|---|
| The pre-fix library (`e16d332c6`) under the new tests | T2m: 16 checks; T2n; T2l same file; T2f: 19 seeds; E8: 7 (1,504 ms) |
| Render gates checked after the editor mutex (the old order) | E8: 7 checks (the first action waits 1,502 ms) |
| Set file: no bound-file check (with and without the no-op filter) | T2l "the bound file again records nothing and keeps the redo" |
| Film inspector without a step | T2f: 17 seeds; T2m (seq), T2n |

**Undo timings on `watch_dial`** (67 kB document, `pathtracing_spectral_rasterizer`, 3 runs):

| | forward | undo | redo |
|---|---|---|---|
| Environment intensity, before | 0.3 ms | 1,160-1,200 ms | 1,150-1,180 ms |
| Environment intensity, after | 0.1-0.4 ms | 0.10-0.15 ms | 0.05-0.07 ms |
| Film height, after (no step before) | 0.5-3 ms | 0.6-1.4 ms | 0.8-1.1 ms |

An Add Environment step's undo still removes the painter it inserted through the anchored chunk record, a full
re-derive, as every chunk insert's undo does.

**Suites (fix round, final tree).** `EntityTemplatesTest` 686, `AgentLiveCommitTest` 897, `SceneEditTransactionTest`
275, `AgentChunkCrudTest` 4,554, `AgentRevertRevisionTest` 187, `DeleteDuplicateGraphNodeTest` 181,
`RewireConnectionTest` 333, `SceneEditorBasicsSuiteTest` (4), `AgentHarnessEndpointTest` 702, `AgentStagedBuildTest` 744,
`EnvironmentEditTest` 80, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68, `GeometryPanelJumpTest` 262,
`CstSliceThreeExpansionTest` 277, `SourceTraceTest` 71, all passing; no warnings in `make all` or any test build. No
Swift or Objective-C changed.

`AgentChunkCrudTest` BR14's environment case assumed an environment edit is outside the history; it now checks the
first Undo takes the environment edit back, the second the batch, and both Redos put them back (the film case still
checks a non-history edit survives a batch's undo and redo).

**Suites (final tree).** `EntityTemplatesTest` 623 (the probe: 426 steps, all exact), `AgentLiveCommitTest` 897,
`SceneEditTransactionTest` 275, `AgentChunkCrudTest` 4,550, `AgentRevertRevisionTest` 187, `DeleteDuplicateGraphNodeTest`
181, `RewireConnectionTest` 333, `SceneEditorBasicsSuiteTest` (4), `AgentHarnessEndpointTest` 702, `AgentStagedBuildTest`
744, `EnvironmentEditTest` 68, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68, all passing. No warnings in
`make all` or any test build. No Swift or Objective-C changed (the panel's calls are unchanged; the steps are made in
the controller), so no Xcode build.

### Q3 leftovers, re-review fix round

**P1: on a scene with no `film` chunk, a film edit could block undo for good.** The first film edit appends a chunk
(`ApplyCstFilmEdit`'s insert: "\n" + chunk + "\n" at the end), and its undo removed it only while the items were exactly
newline, chunk, newline at the tail. A Delete's undo since gives the same bytes back but groups the trivia before the
chunk differently (the leading newline folded into a comment block), so the film step refused -- with a wrong notice,
"no longer holds the text" -- and so did every step before it. `Job::ApplyCstSingletonChunkSwap` now finds that tail
by its bytes and re-parses only the trivia it trims back; a chunk no longer at the tail refuses with its own notice
(code -2). The swap creates a chunk nowhere else: an environment edit on a scene with no rasterizer chunk is refused
before it lands.

**P2: an environment step's undo / redo switched the active rasterizer.** The live replay sets the radiance params
through `SetRasterizerParameter`, which rebuilds and activates that rasterizer; the one active before (the viewport
switched to BDPT) is made active again, and a map is un-installed only when the active rasterizer binds none of its own.

**P3.** A film step's undo / redo refreshes the cached full-res camera size (`GetCameraDimensions`), as the forward edit
does. Remove Environment, forward and in the undo replay, gives a procedural sky (`hosek_wilkie_skylight`) its map back
rather than leaving the live scene with none -- what a fresh load of the unbound text installs (Job holds the sky's
map). `CstDeriveGoldenTest`: the five fire scenes in `scenes/Tests/Simulation/` had no golden rows; regenerated with the
documented `--generate`, the diff adds exactly those five rows (its own commit).

**Tests (`EntityTemplatesTest`).** T2o: film width on a film-less scene with a comment block at the end, then Delete,
Undo, Undo -- exact, and the camera size follows; redo and the whole sequence exact. T2p: BDPT stays active across an
intensity step's undo and redo; with the Hosek-Wilkie sky template, Remove Environment keeps the sky's map live as a
fresh load of the text has it, and through undo / redo. T2f: the probe also runs a film-less fixture and adds light
templates (the sky among them): **876 steps checked, 876 exact** (354 of them environment, film or light-template steps).

**Red-proofs** (each reverted after):

| Mutation | Failing assertions |
|---|---|
| The film tail matched by item layout (the old rule) | T2f [film-less]: 19 of 20 seeds; T2o: 5 checks |
| No active-rasterizer restore in the replay | T2p: both "leaves BDPT active" checks |
| No camera-size refresh after undo / redo | T2o "the cached camera size follows the undo" (32 vs film 960) |
| Remove Environment clears to no map (the old rule) | T2p: "keeps the sky's map live", "and so do its undo and redo" |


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

**`tools/list`** at Q4 alone (gate then 68,000): GuiFull/Commit 60 tools, 67,733 bytes (+1, +1,106). Merged with
Q2 (master `1fc192774`, GuiFull gate 80,000): GuiFull/Commit 63 tools, 68,305 bytes; Headless/Commit 58, 65,396;
Headless/Read 58, 66,353; Headless/Propose 41, 46,961; GuiReview/Propose 22, 29,141.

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

**Tests.** `AgentHarnessEndpointTest` section 16 after the Q2 merge (`--q4` runs it alone, 112 checks at first build): every action and its answer,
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

**Suites (first build, before review).** `AgentHarnessEndpointTest` 814 (section 15 then: 112), `AgentMcpAdapterTest` 7,502,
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
`stop`; the left-time order and the job clamp). New checks in the section: 136 (was 112).

**Merged with Q2** (master `1fc192774`; six conflicts: this doc, `AgentAppState.cpp`, `AgentMcpAdapter.cpp`, the
endpoint, adapter and skills tests). Q4 is section 16 (`--q4`; Q2 is 14, Q1/Q3 15).
- `timeline` in an empty window: listed, so routable (Q2's rule); like `undo` it answers the no-scene message
  (`IsError`, "close_scene closed the RISE window's scene ..."), not -32601 (tested).
- A Q2 scene switch: `DropAllSessionsKeeping` reports the kept session's old adapter to `OnSessionClosed`, which
  ends its playback, its live run and its lease on the old scene (`EndHarnessSession`) before that scene closes
  (tested: the harness seeks scene a to 0.75 over the user's 0.25, `open_scene` b: the old scene's playhead is back
  at 0.25 before the window closes it, and on b the session holds nothing). Red-proof: `OnSessionClosed` without
  `EndHarnessSession`: that check fails (0.75). The other sessions dropped there take the same path.
- `app_state`'s `timeline.owner` is Q4's (a harness's live run, or its timeline playback while its clock runs);
  in an empty window `app_state` is Q2's sceneless answer (no timeline).

**Suites (review round 1, merged tree).** `AgentHarnessEndpointTest` 958 (`--q4` 137, `--q2` 120), `AgentMcpAdapterTest`
7,603, `AgentLiveReadTest` 404, `AgentLiveCommitTest` 897, `AgentSkillsTest` 631, `AgentCliStdioSuiteTest` (2),
`SimulationViewportTest` 104, `SimulationHostTest`, `SceneEditTransactionTest` 275, `AbiAndCodeInvariantsTest` 430,
`BuildParityTest` 68, `SimulationSceneSuiteTest` (2), `SimulationToRenderJourneyTest` J1 22, `SceneEditorBasicsSuiteTest`
(4), `SimulatedPointsGeometryTest` 65, `AgentRenderAsyncTest` 1,702 (two passes), `AgentProposeRenderTest` 592,
`PainterPreviewTest` 168, `AgentViewModeRenderTest` 833, `AgentFirstSliceTest` 380, `AgentEndToEndAuthoringJourneyTest`
J11 34, `AgentEvalCheckTest` 1,767, `AgentEvalReplayTest` 270, `AgentSaveSceneTest` 162, `AgentLoopbackHttpTest` 231,
`SimulatedMeshSuiteTest` (4), `SimulationBakeManagerTest` 418, `AgentFrameStoreIsolationTest` 586, `AgentViewportReadTest`
463, `AgentStagedBuildTest` 744, `AgentObjectMapTest` 254, `AgentChunkCrudTest` 4,550, `AgentRevertRevisionTest` 187,
`CallbackOutputRenderScopeTest` 241, J4 20, J7 14, `AgentCompletionHandoffTest` 649, `AgentChatLoopTest` 2,002,
`FireCachePlaybackTest`, `RenderJobManagerTest` 227, all passing (the suites chosen by grepping `tests/` for every
class and function this slice changed); `tools/harness_stress.py` 72 checks. No warnings in `make all` or any test
build.
### Q5 as built (2026-12-11, branch `q5-view`, pending review)

`view{action, ...}` and `select{category?, name?}`: GuiFull at Commit only. Library: `SceneEditController::
HarnessApplyView` (the actions, the gates, the activity rows), the view lease (`ReleaseHarnessViewLease`,
`ProcessHarnessViewLease_` from `PublishHostWindowState`), `NamedView::harnessOwner`; `AgentHarnessEndpoint`
(`SetViewRequestHook`, `RunViewRequest`, `SubmitViewRequest_`, the release in `OnSessionClosed`);
`AgentAppState` (the two verbs, `WindowViewCall`, the viewport block shared with `app_state`); `AgentSession::
SetWindowViewHost`, `ReadPaneCameraFacts`; `AgentRpcPaneCameraJson`; `AgentMcpAdapter` (schemas, routing). App:
`RISEHarnessEndpointBridge` (`setViewRequestHandler`, `runViewRequest`), `RISEViewportBridge.harnessViewSerial`,
`RenderViewModel` (`handleHarnessViewRequest`, `harnessViewEpoch`, the poll's re-read), `ContentView` and
`MultiPaneViewport` (re-read on the epoch). Guides `skills/tools/{view,select}.md`.

**The verb shape (decision).** Two verbs, not eleven: `view` with an `action` enum (`free_fly`, `scene_camera`,
`named_restore`, `home`, `set_home`, `axis`, `mode`, `named_capture`, `named_update`, `named_delete`,
`named_promote`) and `select`. One schema costs 1,856 bytes where eleven near-identical tools would cost several
times that, and a harness reads one guide. Each action takes only its own arguments: the handler refuses any other
key with `-32602` naming the ones the action takes (the adapter's strict check already refuses a key no action
takes, nested `camera.*` included). `select` is apart because it is not a view: it is what the inspector shows.

| action | arguments | the user's control it is | writes the document |
|---|---|---|---|
| `free_fly` | `pane`, `camera` | Enter Free-Fly; at a pose: the free-fly pose (`SetViewportPose`) | no |
| `scene_camera` | `pane`, `name` | the pane's vantage menu: Scene Camera / a named scene camera (pane 0 refuses `name`: it shows the active camera, which `select` changes, as the menu has no camera list for pane 0) | no |
| `named_restore` | `pane`, `name` | the Named Views panel's restore (pane 0: free-fly at the view's pose); another pane follows the view | no |
| `home` / `set_home` | `pane` | the navigation ball's Home / Set Home | no |
| `axis` | `pane`, `axis` | the navigation ball's axis nubs | no |
| `mode` | `pane`, `mode`, `xray` | the render-mode menu (per pane) and the X-ray toggle | no |
| `named_capture` / `named_update` / `named_delete` | `name` | the Named Views panel (capture is pane 0's view, as the panel's) | no |
| `named_promote` | `name`, `cameraName` | the panel's Promote: a camera chunk, made active | **yes**: one undo step, attributed |
| `select{category, name}` | | an outliner pick; a camera pick makes it the active camera | no (the active camera is live state, not the document: the user's own pick is not undoable either) |

- **`camera` is `render{camera}`'s form**, so a `viewportCamera.cameraArgument` from `render` or `read_viewport`
  passes straight in. Parts left out keep the pane's current EFFECTIVE pose (the user's orbit and roll included,
  as P6 reports it), and the orientation fields are zeroed, so the pose set IS location / lookat / up. `fov` is
  for a pinhole camera only; a degenerate pose (eye on the look-at point, up along the view) is refused.
- **Named views by name.** The panel allows twins; `named_update`, `named_delete` and `named_promote` refuse an
  ambiguous name (`ambiguous`), `named_capture` a taken one (`name_taken`). `named_restore` and `render{view}`
  take the same names; `render{view}` takes the first of twins (`FindNamedViewPose`), as before.
- **The user's named views are the user's.** Named views are session state with no undo and are never saved, so a
  harness may restore or promote any, but update or delete only one a harness captured (`user_view` otherwise),
  in the spirit of owner ruling 2. `NamedView::harnessOwner` records who captured it; the user's own panel
  actions are unchanged.
- **Rasterizer, film, animation and scene-variant picks are not offered by `select`**: picking one ACTIVATES it
  (a film preset even writes the document, without an undo step; a variant re-derives the scene). They are
  scene changes; the edit verbs are the way. The schema's `category` enum leaves them out (`-32602`).
- **Every answer is the resulting view**: `viewportCamera` of the pane (one parked read, as `read_viewport`'s, so
  `read_viewport` straight after agrees) and `app_state`'s `viewport` block (`ViewportJson`, now shared); a
  promote adds `camera`, `headVersion` and the Edit menu's `undo`; a camera `select` adds the primary pane's
  `viewportCamera`. `app_state`'s `selection` shows a harness's `select` at once (the board is updated on the
  main thread that the poll writes it from).

**The main-thread route (decision).** View state is the window's main thread's (the user's view controls run
there; the named-view list has a single writer, which `UpdateNamedView`'s identity check relies on; the selection
is main-thread state, Q3). So the change runs there, the way Q2's scene requests are decided there, and nothing
of it runs on the endpoint's thread:
- The serve thread posts the request through the view-request hook (the GUI posts to its main queue and returns)
  and waits at most `kViewRequestWaitMs` (5 s) for the window to TAKE it, holding the server's session lock and no
  other. Every host-thread entry that takes that lock (Stop, SetAccess, AttachScene, DetachScene, SceneLoadFailed)
  holds Q2's scene-request block, which now abandons a waiting view request too and refuses new ones at once, so
  the main thread never waits behind one. A request not taken in time is abandoned; the window's late run of it
  does nothing (`window_busy`, retriable, nothing changed).
- Once taken (`RunViewRequest`, main thread) it runs `HarnessApplyView` against the controller the request was made
  of (another scene: refused), with the user's own setters; the serve thread waits for it at most
  `kViewRunWaitMs` (10 s; the setters park one pass each), past which it answers `unknown_outcome`.
- Because the user's gestures and a harness's view change run on the same thread, no gesture can begin while one
  runs; the gate (`user_gesture`, `transaction_open`) only has to look before it starts. Revoke runs on that thread
  too, so nothing of a view request lands after Revoke returns (a request queued behind it finds itself abandoned).
- The window refuses on its own while a dialog or sheet is up, while it shows no scene, and while a render owns the
  scene (`window_busy`, the reason in the message); the library refuses `render_owns_scene`, `user_gesture`
  (pointer down, a gizmo drag, a property or timeline scrub, an open edit), `transaction_open`, `scene_closing`.
- The window re-reads what it shows of the view after a run that changed it (`harnessViewSerial`): the mode and
  x-ray mirrors, the inspector, outliner and Named Views panel (`propertyRefresh`), the pane strips
  (`chromeRefresh`).

**Production renders and refinement.** A view change restarts the viewport's progressive refinement, as the user's
own orbit does (the setters cancel and park the pass). While a production or agent render owns the scene every
action is refused, retriable; the render is never parked or cancelled for a view change.

**The view lease (decision: yes, as Q4's playhead lease, for everything that is view state).** What a harness
changes of the view is the user's, lent: each visible pane's binding and pose, each pane's mode, x-ray, the home
view and the active scene camera. Before a harness's first change the controller keeps the user's view; each
session that changes it holds the lease. When the last holder ends (every way a session ends reaches
`OnSessionClosed`: disconnect, expiry, Revoke, an access change, a scene switch), the window's next poll (its main
thread) gives the view back, PART BY PART: a part that is still as the harnesses left it goes back to the user's; a
part changed since (by the user's hand, or by an edit or undo that re-derived the scene and reset the active camera)
is theirs now and stays. A part changed that way between two harness changes becomes the value given back for it.
A layout switch alone moves no view (only the panes both layouts show are compared). Not leased: the selection,
named views a harness captured (they stay, useful to the user), and a promoted camera (a document edit: Cmd-Z).
Before this round the lease compared the whole view at once; the gate's first run showed why that is wrong: the
harness's own `undo` of a promote reset the active camera, the whole-view rule then took the harness's free-fly view
for the user's, and "gave it back" at the end.

**Activity.** Every accepted view or select call is a row in the Harness activity list (`verb` `view` or `select`,
`summary` what changed, e.g. "free_fly pane 0 (posed)"), recorded as P5's seeks are: a run of them by one session is
one row with a count (`RecordAgentActivity` now groups `view` and `select` whatever each changed, as `sim_seek`).
A promote's row is its attributed commit's: "claude-code: view named_promote cam_x" in the Edit menu and the list.

**`render{view}` and `view` agree.** The names are the same store (`FindNamedViewPose`). The gate found that
`render{view:X}` beside a viewport showing X answered `sameView:false` whenever the view's stored up was not
perpendicular to its viewing direction (a view captured from any camera that looks down or up: the stored up stays
"0 1 0", the viewport reports the frame's up). `SameCameraPose` (P6) now compares up as the frame uses it (its part
across the viewing direction, normalized), which is the same frame; a roll still differs.

**Headless** has no viewport: both verbs are hidden (Headless, GuiReview and InProcess), as Q2/Q3's window verbs are.
They are not in `kToolDefs` (frozen), so the P6 parity pin is untouched (external-only verbs, like `undo`). The
working guide does not name them: it must name only verbs both classes can call, and it is at 8,187 bytes.

**Only a real window can show:** the main-queue hop and the panels' refresh (the inspector, outliner, Named Views
panel and pane strips re-reading on `harnessViewEpoch`), the dialog refusal, the Edit menu relabelling after a
promote, and the lease's restore at the real poll. The library half of each is tested with a thread playing the
window.

**`tools/list`** (GuiFull gate 80,000): GuiFull/Commit 64 tools, 69,697 bytes (+2,498: `view` 1,856, `select` 642);
Headless/Commit 58, 65,396; Headless/Read 58, 66,353; Headless/Propose 41, 46,961; GuiReview 22, 29,141 (unchanged).

**Red-proofs** (temporary edits on top of the commit, reverted with `git checkout -- src`; several in one build
where their assertions are disjoint).

| Mutation | Failing assertions |
|---|---|
| The gate without its pointer-down check (alone: still refused by the open-composite check, two layers) and without the open-edit check | "Q5 MONEY: a view change during the user's orbit drag" (the free-fly landed under the drag), and the checks after it that assume pane 0 untouched |
| The user-view ownership check removed | "Q5 MONEY: the user's own named view is neither overwritten nor deleted", "named_delete removes a harness's view" (the user's twin went first) |
| The selection board not updated after a select | "Q5 MONEY: select picks the object; app_state shows it at once" |
| `view` / `select` not grouped in the activity list | "Q5 MONEY: the view calls are in the Harness activity list, grouped (20 rows ...)" |
| `SameCameraPose` compares the stored up again | "Q5 MONEY: render{view} takes the name view{named_capture} made, and draws the view named_restore shows (sameView)" |
| A request not taken in time left pending (no abandon, no reset) | "Q5 MONEY: the window's late run of an abandoned request does nothing", and the three cancellation checks' late runs |
| `OnSessionClosed` does not release the lease | every lease check ("at the window's next poll the user's view is back", "Revoke gives the user's view back", ...) |
| The promote's attribution note removed | "Q5 the step is labelled with the client's name" (the step read "Add Camera"), the activity count |
| The scene-request block does not abandon a view request | "Q5 MONEY: an access change / Revoke / a scene switch abandons a waiting view request at once" (each 20,001 ms: the host thread waited behind it) |
| The per-action argument check removed | "Q5 MONEY: an argument that does not belong to the action is -32602" (`home{name}` ran) |
| The lease's end all-or-nothing again | "Q5 MONEY: ... and the part the user did not touch (the home view) is given back" |
| The lease's take replaces the user's view wholesale again | "Q5 (premise) no lease; pane 0 on the scene camera", "Q5 MONEY: at the window's next poll the user's view is back" |
| `view` / `select` routable for Headless | `AgentMcpAdapterTest` "Q5 Headless/Commit hides view and select", "S3 Headless/Commit advertises the expected tool count" |
| The poll does not process the lease | every lease check |

Not red-proved separately: the early `render_owns_scene` refusal (the setters refuse behind a render too, and the
`refused` path re-asks why: two layers), the `transaction_open` check, and the window's own refusals in
`RenderViewModel` (no seam without a window; the bridge passes them through, tested with the stand-in window).

**Suites (final tree).** `AgentHarnessEndpointTest` 907 (`--q5` 91), `AgentMcpAdapterTest` 7,714, `AgentLiveReadTest`
425 (the audit calls `view` and `select`, the window's part included: its hook runs the request on the calling
thread), `AgentLiveCommitTest` 897, `AgentSkillsTest` 632, `AgentCliStdioSuiteTest` (2 sub-suites),
`AgentViewportReadTest` 463, `ViewportPaneSchedulerTest` 909, `ViewportConfigAndPoseSuiteTest` (3),
`SceneEditTransactionTest` 275, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68, all passing;
`tools/harness_stress.py` 72 checks. No warnings in `make all`, any test build, or RISE sources in the Xcode
`RISE-GUI` Development build.

### Q5 review fix (2026-12-11)

**P1: ending a session could overwrite a pane the user set up after a layout switch.** The lease compared only the
panes both layouts showed (`min(visible)`) but restored every pane shown at the end, so Single -> harness free-fly ->
the user's Quad with pane 2 in free-fly -> session end put pane 2 back on the scene camera. Now every one of the four
panes is compared and merged, shown or hidden, and only a part still as the harnesses left it is given back. A pane
the layout hides at the end is given back too, unless the user changed it since (the P2 the review noted: a hidden
pane the harness changed was never given back): its config is written as its setters would write it
(`RestoreHiddenPane_`; the setters refuse a hidden pane), and it shows the user's view when it is shown again. A
hidden free-fly pane whose config is waiting to be realized is read from its config, not its stale slot.

**P2: named views are the capturing session's.** `named_update` / `named_delete` accept only a view this session
captured (`not_yours` for another harness's) that the user has not updated since (the panel's Update makes it the
user's: `user_view`). Restore and promote stay open to any view.

**Flake.** "the view given back is the one the user set last" read the pose through `GetViewportPose`, which try-locks
the scene and answers "no pose" while a pass holds the lock (the restore just before kicks a pass). The Q5 section now
reads pane state through `ForTest_HarnessViewPane` (the lease's own capture, blocking on the scene lock), except behind
a held render, where the lock is the render's. Ten runs of `--q5` since: no failure. (The user's own `SnapViewToAxis`
and `GetPaneVantage` try-lock the same way; not changed here.)

**Tests and red-proofs.** `AgentHarnessEndpointTest` `--q5` steps 7-9: the reviewer's repro, the hidden pane, and the
two named-view owners.

| Mutation | Failing assertions |
|---|---|
| The merge looks at pane 0 only (the old `min(visible)` in the repro) | "Q5 MONEY (review P1): ending the session leaves the pane the user set up after a layout switch as they set it" |
| Hidden panes skipped at the restore | "Q5 MONEY (review P2): a hidden pane the harness changed is given back (mode wireframe, was normals)", "... and shows the user's view when the user shows it again" |
| No `not_yours` check | "Q5 MONEY (review P2): another session's capture is not yours to update or delete" |
| The panel's Update does not make the view the user's | "Q5 MONEY (review P2): a view the user updated is theirs now" |

**Merged with master `5e69a0a52` (Q4 `timeline` and the undo work).** Conflicts were all additive (both slices'
verbs in the known-tool list, routing, compact texts, schemas, the S3 roster and counts, the skills lists, this doc);
`IsAgentAppStateVerb` takes `timeline`, `view` and `select`. On session end `OnSessionClosed` ends the session's
playback and gives the playhead back (Q4's `EndHarnessSession`) and releases the view lease (the window's next poll
gives the view back). Activity grouping covers both: Q4's `timeline` rows group by their action (`subject`), `sim_seek`,
`view` and `select` group whatever each changed. New check: `--q5` step 10 (the Q5 scene now has an animation): one
session seeks the playhead and moves the view; its end gives back both (red-proved: without `EndHarnessSession` the
playhead stays at 6.5). `tools/list` after the merge: GuiFull/Commit 65 tools, 70,803 bytes (gate 80,000); Headless
and GuiReview unchanged.

**Gate (fix round and merge, final tree).** `AgentHarnessEndpointTest` 1,066 (`--q5` 109, `--q4` 137; `--q5` ten
times clean before the merge), `AgentMcpAdapterTest` 7,765, `AgentLiveReadTest` 437, `AgentSkillsTest` 633,
`AgentViewportReadTest` 463, `ViewportPaneSchedulerTest` 909, `ViewportConfigAndPoseSuiteTest` (3),
`AgentRenderAsyncTest` 1,702, `AbiAndCodeInvariantsTest` 430 (without `.dd`), `BuildParityTest` 68;
`tools/harness_stress.py` 72 checks. No warnings in `make all`, any test build, or RISE sources in the Xcode
`RISE-GUI` Development build.

### Q6 as built (2026-12-11, branch `q6-render-sim`, pending review)

The window's Render Animation, Render Region, the Simulations panel's Resume, Reset and Record, for a harness. No new
verb: four optional arguments on three existing ones. Library: `RenderJobManager` (request, rewrite, worker,
delivery), `AgentRpc` (`render_job_start`, activity), `AgentSimulation` (`sim_bake`, `sim_live_start`),
`SimulationBakeManager::Resume` (a policy overload), `SceneSimulationWorker` (a confined resume), `CacheWriter::
RequireDirectory`, `InProcessHost::Record`, `LiveSimulation::CreateFor*Simulation` (a recording from the first frame),
`SceneEditController::HarnessLiveStart` (`HarnessLiveOptions`), `AgentMcpAdapter` (external-only properties). No
Swift or Objective-C changed. Guides: `skills/tools/{render_job_start,sim_bake,sim_live_start}.md`.

**Animation jobs: `render_job_start{frames:{start?, end?, step?}}`.** The worker loads the snapshot as before, reads
the active animation as the window's Render Animation does (`GetAnimationOptions`), and renders frame indices `start`
to `end` (default: the last) every `step` (default 1) with `RasterizeAnimationUsingOptions(frame)`, each at its own
scene time, into one `file_rasterizeroutput` with `multiple TRUE`: one file per frame, `<stem>NNNN.<ext>` (and
`<stem>_denoisedNNNN`). The default stem is a folder per job, `rendered/<scene>-<jobId>/frame`; `output:"walk.png"`
gives `rendered/walk0000.png`. Progress is frames done of total (`job.frames {start,end,step,done,total}`; `progress`
counts within the frame), written by the worker to its status file. The same machinery throughout: the out-of-process
worker, the private job directory, the output jail, status/wait/cancel, the wall-clock limit and the disk cap.
- **The budget covers every frame.** With `end` given, Start multiplies the frame's pixel-samples by the count and
  refuses over the budget (and over 10,000 frames, `kRenderJobMaxFrames`). With `end` open the count is the scene's,
  known only after the load: the worker gets the budget and the per-frame cost in `job.json` and fails, before
  rendering any frame, when the total is over it. A range past the animation fails with its frame count.
- **Delivery checks every target first.** A frame file that exists (or a link planted at one) refuses the whole
  delivery before anything is copied; with `end` given, Start refuses an existing frame file at once.
- **No movie.** The window's movie writer (`MovieRasterizerOutput`, AVFoundation) lives in the GUI bridge, not in
  `rise`; an out-of-process job writes frames only, and the guide says so.

**Region jobs: `render_job_start{region:{x,y,w,h}}`.** Film pixels of the job's film (its `width`/`height` if given),
as `setInteractiveRegion*` / `rasterizeRegion...` take them; the worker calls `RasterizeRegion` with the inclusive
rectangle and the rest of the image stays empty. The rewrite refuses a rectangle not inside the film and a region for
an active (last) rasterizer that ignores regions (`mlt_rasterizer`, `mlt_spectral_rasterizer`: `HonorsRegion` false,
the window's `productionRasterizerHonorsRegion`); the worker checks `HonorsRegion()` again (an `auto_rasterizer`'s
delegate). The budget counts the region's pixels. `frames` and `region` together are refused.

**Bake resume: `sim_bake{simulation, resume:true}`.** The panel's Resume (`rise-sim resume`), held to P1's rules for a
harness bake by `SimulationBakeManager::Resume(scene, simulation, policy, ...)`: the same request checks as
`sim_bake` (a project root, the root by identity, the saved file, no change on disk), then, under the manager's lock,
the cache is judged by the session's `admit` on the directory it RESOLVES to and pinned as a literal
(`--expect-cache`, `--expect-upstream`, `--expect-root`, with `--expect-key` / `--expect-configuration`), the label
and its limits go on the worker (`--requester`, `--wall-limit`, `--disk-limit`), and it counts against the four
shared harness bakes. It never rebakes or replaces: refused when there is nothing to resume (missing, complete or
stale), for a simulation that bakes only in a coupled run (a `simulation_group` member or `port_source`: bake the
run, which continues its own checkpoint), and for a labelled resume with no cache policy. The confined worker then
checks again before it appends: a cache that is by then not a partial one of the key the file plans (or a failed
bake's partial cache of it) ends the job `failed`, "nothing to resume ... nothing was written", where an unconfined
resume still answers "nothing to resume" and finishes (the user's Resume is unchanged). `all`, `staleOnly` and
`force` with `resume` are -32602. The in-app `sim_bake` is unchanged (its schema has no `resume`).

**Live Reset and Record: `sim_live_start{simulation, reset?, record?}`** (GuiFull; hidden for Headless, so -32602).
Both go through `HarnessLiveStart` with `HarnessLiveOptions`, so every P5 rule holds: `HarnessMayDrive_` before and
after the setup, the setup on its own thread (abandoned on a revoke or a takeover), the size estimate, the epoch.
- `reset:true` replaces the caller's own attached run of that simulation: a fresh run is set up off every lock, then,
  under the playback-control lock, the old run is ended (`EndHarnessRunLocked_`) and the new one attached and played.
  The playhead the user had before the FIRST run is kept, so whenever the run ends the playhead goes back there.
  Refused without a run of the caller's own; a run the user took over is the user's (refused as P5 refuses).
- `record:true` also writes every frame to a new cache generation, sealed at the run's end (the window's Record,
  which replaces the cache there). The agent judges the cache as `sim_bake` does (`WhyExternalBakeRefused` on the
  resolved directory: strictly inside `<root>/caches/`, the root opened by its pin) and passes the canonical path
  down; the setup thread refuses when the scene's `cache` no longer resolves to it, and the writer is bound to it:
  `CacheWriter::RequireDirectory` makes the directory it opens (and writes through) be exactly that path, so a
  component swapped for a link after the judgement is refused instead of followed. With the caller's run attached it
  restarts it, recording; while that run already records it is refused (its writer holds the cache's lock). The run
  carries the harness store limit, so it stops at 1 GiB of stored frames and the cache stays partial. The result
  adds `recording:true, cache:"caches/<name>"`; a reset adds `reset:true`. The activity entry reads `flag (reset)`
  or `flag (recording)`.
- Recording runs the solver's validation cases at Configure (a labelled cache needs them), so a record can take
  longer to set up than a plain run; the 20 s setup bound and the abandonment rules are P5's.

**`tools/list`** (gates: GuiFull 80,000, Headless 68,000): GuiFull/Commit 62 tools, 68,115 bytes (+916 against
the last recorded 67,199); Headless/Commit 58, 66,051 (+655); Headless/Read 58, 67,008 (+655, 992 under its gate);
Headless/Propose 41, 47,616 (+655); GuiReview/Propose unchanged, 22, 29,141. The new properties are external-only
(`kExternalOnlyProps`, now with boolean and integer-object kinds), so the InProcess schema is the in-app one.

**Red-proofs** (temporary edits, several disjoint ones per build, restored with `git restore`; `git status` clean after):

| Mutation | Failing assertions |
|---|---|
| The worker renders `frameFirst` for every frame | `RenderJobManagerTest` [11] "MONEY: frames 0 and 2 (step 2) are delivered, frame 1 is not", "MONEY: each frame renders its own scene time", "the open range renders frames 1 and 2" |
| No budget check in the worker | "MONEY: the worker refuses the third frame's budget before rendering any" |
| A region job calls `Rasterize()` | "MONEY: only the region is rendered (the rest of the frame is empty)" (equal means) |
| No MLT refusal in the rewrite | "MONEY: a region for MLT (no region support) is refused", "a region of an MLT scene is refused at the start" |
| No delivery pre-pass | "a planted frame file refuses the whole delivery: nothing is copied" (frame 1 was copied) |
| `Resume` with a policy does not call `admit` | `SimulationBakeManagerTest` Q6 "MONEY: a partial cache outside <root>/caches/ is refused" (the confined worker started on the outside cache), "no job was queued" |
| No labelled limit in `Resume` | "a resume counts against the harness bake limit" (and the checks after it, the bake already running) |
| No confined-resume refusal in the worker | "MONEY: a confined resume of a complete cache fails and says so", "MONEY: ... of a cache of another key fails" |
| `CacheWriter` ignores `RequireDirectory` | `SimulationCacheTest` "a writer bound to one directory refuses another" (the suite stops at its first failure; the swap check after it has its own premise check that an unbound writer follows the link) |
| `sim_live_start{record}` not judged by `WhyExternalBakeRefused` | `AgentHarnessEndpointTest` 13d "Q6 MONEY: record into a cache outside <root>/caches/ is refused and creates nothing" |
| The setup thread does not compare the literal with the scene's cache | "Q6 MONEY: a record directory the scene's cache does not resolve to is refused, nothing created" |
| A recording run gets no store limit | "Q6 MONEY: a harness's recording run stops at the store limit", "and records no further" |
| `replacing` always false | "Q6 MONEY: reset restarts the caller's run ...", "record restarts the caller's run ...", "MONEY: the recorded frames land in <root>/caches/flag" and four more |
| Headless lists `reset` / `record` | `AgentMcpAdapterTest` [Q6] "Headless/Commit (and Read) has no sim_live_start.reset/.record", "Headless sim_live_start{reset} (and {record}) is -32602" |

An equivalent mutant: taking the replaced run's playhead from the scene time instead of the saved `mHarnessTimeBefore`
changes nothing tested, because `EndHarnessRunLocked_` has just put the playhead back there; the saved value only
differs when that end clamped it into a shortened timeline.

**Suites (final tree).** `AgentHarnessEndpointTest` 842 (13d: Q6 live), `AgentMcpAdapterTest` 7,660,
`AgentLiveReadTest` 392, `AgentSkillsTest` 630, `AgentCliStdioSuiteTest` (2), `RenderJobManagerTest` 273,
`SimulationBakeManagerTest` 439, `SimulationCacheTest`, `SimulationHostTest`, `SimulationSceneSuiteTest` (2),
`SimulationViewportTest` 104, `SimulationWorkerTest`, `SimulationGroupSuiteTest` (5), `SimulationToRenderJourneyTest`
22, `ClothSuiteTest` (4), `LiquidCoreSuiteTest` (4), `RigidSolverTest`, `FireCPUBackendTest`, `FireSequenceTest`,
`FireSolverTest`, `FireCachePlaybackTest`, `SimulationPlumeBannerTest`, `SimulatedPointsGeometryTest` 65,
`SimulationGoldenCacheTest`, `SimulatedMeshSuiteTest` (4), `SimulationCodecSuiteTest` (6), `AbiAndCodeInvariantsTest`
430, `BuildParityTest` 68, all passing; `tools/harness_stress.py` 72 checks. No warnings in `make all` or any test
build. (`FireSolverTest` must run without `RISE_MEDIA_PATH`: with it set, its relative output patterns resolve
against the media path and its provenance checks read the wrong folder; that is how the suite is, not this slice.)

**Only a real window can show:** the transport and the Simulations row following a harness's reset (a new run
attached under the same owner) and a recording run (the row's "recording" state), and the activity rows
"flag (reset)" / "flag (recording)". The controller and endpoint halves are tested with the test thread as the window.

**For the merge with Q4** (`render` / `render_job_start` at the playhead, `job.sceneTime`): a region job renders at
the same scene time as a still job (the worker's `RasterizeRegion` follows whatever Q4 does for `Rasterize`); an
animation job's frames carry their own times and should not take `sceneTime`.

**Open.** No movie output for animation jobs (above). Recording replaces the simulation's cache with a new
generation, also one the user baked, as the window's Record does and as `sim_bake{force}` may (doc 93 P1's
residual). A harness's record first sets the run up with its validation cases, which can approach the 20 s setup
bound for an expensive liquid (P5's limits apply; such a simulation is better baked).

### Q6 merged with Q4 and Q5 (master `d313e0fd2`), coordinator rulings

- **Rulings.** Region jobs render at the scene time Q4 gives still jobs; animation frames keep their own times. No
  movie output (frames only). A record replacing a user's cache is accepted, as the window's Record and
  `sim_bake{force}` do; `sim_live_start`'s guide hook says so.
- **Render jobs.** `RenderJobManager` conflicts resolved so the worker renders a region at `job.sceneTime` (the scene
  posed there, as `rasterizeRegion...:atSceneTime:` does: `SetSceneTimeForPreview` + `SetSceneTime`, then
  `RasterizeRegion`), a still with Q4's `RasterizeAtSceneTime`, and an animation's frames with their own times: an
  animation job records no `sceneTime` (not in `job.json`, `job.hasSceneTime` false).
- **Live reset and record under Q4's timeline rules.** `HarnessLiveStart` keeps Q4's additions: the caller's own
  `timeline` playback gives way to the run, `HarnessMayDrive_` refuses another session's timeline playback, and the
  attach takes the playhead lease (`TakeLeaseLocked_`). A replacing run (reset, or record of an attached run) ends the
  old one through `EndHarnessRunLocked_`, which leaves the lease's `mHarnessLeftTime` where the old run put the
  playhead back, then attaches under the same lease owner, so the session's end still puts the playhead back where
  the user had it.
- **Tests added at the merge.** `RenderJobManagerTest` [11]: region jobs at scene times 0 and 1 of the moving box
  differ ("MONEY: a region renders at its job's scene time"); an animation job records no scene time.
- **Gate (merged tree, one run).** `AgentHarnessEndpointTest` 1,091 (`--q4` 137, `--q5` 109), `AgentMcpAdapterTest`
  7,873, `AgentLiveReadTest` 437, `AgentSkillsTest` 633, `AgentCliStdioSuiteTest` (2), `AgentRenderAsyncTest` 1,702,
  `RenderJobManagerTest` 276, `SimulationBakeManagerTest` 439, `AbiAndCodeInvariantsTest` 430, `BuildParityTest` 68,
  and the simulation and fire suites of the first gate (`FireSolverTest` without `RISE_MEDIA_PATH`), all passing;
  `tools/harness_stress.py` 72 checks. No warnings in `make all` or any test build.
- **`tools/list` (merged).** GuiFull/Commit 65 tools, 71,719 bytes (gate 80,000); Headless/Commit 58, 66,051;
  Headless/Read 58, 67,008 (gate 68,000); Headless/Propose 41, 47,616; GuiReview/Propose 22, 29,141.

### Q6 review fix (P1, one P2)

**P1: a refused or abandoned record wiped the cache.** A harness's record set its run up through
`InProcessHost::Record`, and `CacheWriter::Begin` (a new generation) published an empty manifest at once; the
setup's first step added a frame. Everything after the setup can still refuse (the user's takeover, the setup
deadline, a revoke, an attach or clock failure), and none restored the old manifest: the reviewer's repro turned a
complete 121-frame cache into `partial frames=1` with a scrub. Now a harness's recording writer DEFERS publication
(`CacheWriter::DeferPublication`): every manifest it would write is kept in memory, and its payloads are
content-addressed files that do not touch the generation on disk. `HarnessLiveStart` releases it
(`LiveSimulation::CommitRecording` -> `InProcessHost::CommitRecording` -> `CacheWriter::ReleasePublication`) only
once the run is attached, owned and playing, still under the playback-control lock, so no takeover can come in
between; a run dropped before that leaves the previous cache byte for byte (a few unreferenced payload files
aside). A run that seals before the release keeps its writer until then. `Append`, `AppendStatic`, `Seal` and the
release share a writer mutex (the solver's thread and the endpoint's). The window's own Record is unchanged (it never
defers).

**P2 (taken): an open `frames` range** is held to `kRenderJobMaxFrames` by the worker, which alone can count it.
**P2 (not taken): the user's Record or Bake of a simulation a harness is recording** still meets "cache writer lock
busy" until the harness's run ends. Ending the harness's writer at the takeover needs the host to drop its recorder
in step with the solver's thread (it is used inside a step), which is more than a few lines; the window's own Record
of its own recording run meets the same lock today.

**Tests.** `AgentHarnessEndpointTest` 13d: the reviewer's repro (a complete `flag` recording, then a record refused
by the user's scrub during its setup: the cache stays `complete frames=121`, its manifest byte for byte) and a record
abandoned at a lowered setup deadline (`ForTest_SetHarnessBuildWaitMs`; a 4-frame cloth at 400 ms a step).
`SimulationCacheTest` `DeferredPublication`. `RenderJobManagerTest`: an open range of 10,005 frames fails before
rendering any. **Red-proofs:** the harness writer not deferring fails both 13d MONEY checks (`partial frames=1`);
`Publish` ignoring the deferral fails "MONEY: neither its begin nor its frames touch the manifest on disk"; no
worker frame maximum fails the open-range check.

## 5. Closing: as built (Q8, 2026-12-12)

**What a Full-control harness can do now.** Eight verbs exist only for GuiFull/Commit: `open_scene`,
`close_scene`, `undo`, `redo`, `timeline`, `view`, `select`, `graph`. `app_state` and `read_log` answer headless
(the scene part, the process log) and under Full control; `new_scene` is in both (under Full control it opens in
the window). Animation (`frames`) and region render jobs, `sim_bake{resume}` and live record / reset are parameters
of the shared verbs, so Headless has the render-job and bake ones too. GuiReview has none of the window verbs.
The user-only controls of ruling list 1 are unchanged. The harness learns this from the working guide
(`skills/agent/working-with-rise.md`, which describes the window verbs without naming them, as it may name only
verbs both classes can call) and from `tools/list` itself.

**Q8 changes.** The canvas's "Duplicate & Retry" after a `shared` rewire refusal forked the dragged SOURCE; the
node the refusal names is the TARGET, and RewireConnectionTest 1c' forks the target. It now forks the target,
re-points the requesting consumer (the target's one parent, or the selected node when there are several; else it
asks the user to select one) at the fork, then retries the rewire on the fork, which it solely owns.
`app_state.viewport.namedViewsMine` lists the named views the asking session captured (what it may update or
delete; omitted when none). `view{action:"named_capture"}` and `named_update` take `pane` (default 0, as before;
`no_such_pane` past the layout). `tools/harness_stress.py` gained an animation job (3 frames), a region job, the
frames+region and partial-region refusals, a range past the animation, and `sim_bake{resume}` on a complete cache
(refused, nothing queued, cache untouched) and with `force` (refused): 85 checks, about 3 seconds.

**Final `tools/list` bytes** (`AgentMcpAdapterTest` S3; gates in brackets):

| Class | Tools | Bytes | Gate |
|---|---|---|---|
| GuiFull/Commit | 66 | 73,700 | 80,000 |
| Headless/Commit | 58 | 66,051 | 68,000 |
| Headless/Read | 58 | 67,008 | 68,000 |
| Headless/Propose | 41 | 47,616 | 62,000 |
| GuiReview/Propose | 22 | 29,141 | 30,000 |

**Known residuals.**
- Photon maps are not regenerated at the playhead for an agent's render.
- No movie output: an animation job writes frames; assembling them is the caller's.
- A user Record of a harness-recorded simulation waits for the harness run to end.
- The chat transcript is lost on a harness switch, as on a user Open.
- `check` (the legality pre-check of a rewire) is advisory: the commit re-checks.
- Pipes are refused for scene loads (`open_scene`, `new_scene`).

## 6. Root approval (follow-up, 2026-12-12)

**Owner ruling (2026-12-12): "Harness asks, I approve."** Before this, the project root a Full-control harness
works under (`AgentHarnessEndpoint::mGrantedRoot`) was set only when the USER opened or saved-as a scene, so a
freshly launched RISE with no scene open refused `open_scene` / `new_scene` outright. The harness must still never
pick its own root (RISE runs outside the harness's sandbox: a harness-chosen root would make RISE a write-anywhere
deputy), so the harness ASKS and the user approves in the window.

**As built.**
- **Request.** `open_scene` / `new_scene` (an empty window's session-less adapter, and a session over an open
  scene) with an ABSOLUTE `path`: inside the session's root, or inside the granted root, it goes on as before
  (rebased to a root-relative path). Otherwise RISE records ONE root request for the scene's folder (its directory
  resolved; the leaf is never resolved, the jail still walks it without following links), or for the optional
  `root` argument (absolute, existing, containing the scene), and answers at once `{ok:false, retriable:true,
  status:"awaiting_approval", path?, message}`; the message names the folder and says to call again with the same
  arguments (or poll `app_state`) after the user answers. Nothing is opened and the call never waits for a human.
  A relative path with no root keeps the old refusal. A name that cannot be a scene (not `.RISEscene`) is refused
  before anyone is asked. `root` is listed for GuiFull only (hidden from Headless `new_scene`, whose root is fixed;
  the dispatcher refuses it there too).
- **Prompt.** `AgentHarnessEndpoint::SetRootRequestHook` tells the window (serve thread, non-blocking; the GUI posts
  to its main queue); `PendingRootRequest` reads it. The window shows an in-window banner under the top bar
  (`HarnessRootRequestBanner`), not an app-modal alert: the session's label in quotes, the full folder path, and
  that the folder becomes the project root of every connected Full-control harness (control and bidi characters
  escaped). Only `AnswerRootRequest` (host thread, Full control only) answers it; no MCP verb reaches it. `/`, the
  home folder, any folder above it and any mount point are refused outright, by identity.
- **Answer.** Allow sets `mGrantedRoot` -- the ENDPOINT's root, which every Full-control session uses until Revoke,
  quit or the user's own Open, not only the asking harness's -- to the pin taken when the request was recorded (`ProjectRootJail::PinRoot`,
  by identity: a folder moved or replaced since is refused by every jail Open). The harness's next identical call
  then goes through the Q2 flow unchanged (unsaved work, busy window, load wait). Deny: the next call from the same
  session for the same folder answers `{ok:false, retriable:false, status:"declined"}` once, then the request is
  gone. One request at a time (a different one while it waits: refused, retriable, "another folder request is
  waiting for the user"); it expires after 5 minutes (`kRootRequestExpiryMs`); Stop (Revoke, quit), leaving
  Full and the asking session closing clear it.
- **app_state** carries `rootRequest: {folder, label, state:"waiting"|"declined"}` while there is one (an empty
  window and a session over a scene alike); an empty window's `canOpen` still means "a granted root exists".
- **Tests.** `AgentHarnessEndpointTest` section 14e (`TestQ2RootApproval`): the schema, a relative path with no
  root, awaiting with nothing opened, the repeat that asks no second time, one at a time, `/` / home / a `root` of
  `/`, a bad `root`, Allow then open, an absolute path under the root with no request, a request from a session
  over a scene, Deny then declined once, expiry, Revoke, `new_scene` with a broader `root` making the missing
  folders, and leaving Full.
- **tools/list bytes.** `root` on `open_scene` / `new_scene` and the absolute-path note on `open_scene`: GuiFull/Commit
  74,046 (gate 80,000); the Headless rows are unchanged (`root` is hidden there).

### Root approval, review follow-ups (2026-12-12)

An independent review found no P1; these five follow-ups landed on `root-approval`:
1. **Leaving Full could leave a live request.** `SetAccess` cleared the request before the latch and the drain, so
   an `open_scene` in flight could record one after the clear that survived into Review. Now `GateRoot_` refuses
   while the endpoint is detaching or not in Full control (retriable, "nothing was asked"), the request is cleared
   again inside the drain (no dispatch can run there), and `AnswerRootRequest` requires a running endpoint in Full
   control. Test: "RA1 ..." (an open_scene held in flight across Full -> Review).
2. **Never-ask by identity.** The string check missed volume roots (`root:"/System/Volumes/Data"` contains the home
   folder). Now `/`, the home folder and every folder above it are compared by device and inode, and a mount point
   (`fstatfs` `f_mntonname` naming the same directory; elsewhere a `..` on another device) is refused.
3. **Grant scope stated truthfully.** Allow sets the endpoint-wide root; the banner, this section and
   EXTERNAL_HARNESS say "every connected Full-control harness". A request whose session closes is cleared (not the
   session a scene switch keeps).
4. **Firmlink spellings.** The scene directory came from `realpath` (keeps `/System/Volumes/Data/...`) while the pin's
   path comes from `F_GETPATH` (folds it), so an allowed folder spelled the other way asked again and then failed.
   Containment is now by the pin's identity (`RelativeToPinByIdentity`, ProjectRootJail.h) everywhere the root is
   matched: the session's root, the granted root, `root`, and the rooting of a harness-opened scene.
5. **Escaped banner text.** Control, format and bidirectional-override characters in the folder and the label are
   shown as `\u{XXXX}`.

