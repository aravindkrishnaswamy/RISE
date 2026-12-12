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

