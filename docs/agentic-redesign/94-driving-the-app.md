# 94 — Driving the app: a Full-control harness can do what the user at the window does

Status: PLANNED 2026-12-11. Follows [92](92-external-harness-surface.md) (the external surface) and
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
| Q1 | `app_state` (everything in the Observe row) and `read_log{since}`; the GUI→endpoint plumbing the later slices reuse | planned |
| Q2 | `open_scene`, `new_scene` and `close_scene` in the window under rulings 1–2; the session re-arms on the new scene | planned |
| Q3 | `undo`, `redo` under ruling 3 | planned |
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
- **Residual.** The window reads the file by path, so a swap that is put back between the read and the Job's
  stat could show outside content with a matching identity. It needs write access to the root and exact timing;
  the root itself still cannot move (it is never taken from the scene).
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
