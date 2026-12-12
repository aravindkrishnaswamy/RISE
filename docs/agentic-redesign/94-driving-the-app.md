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
