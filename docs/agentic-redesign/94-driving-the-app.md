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
New verbs are GuiFull-only (Headless answers `supported:false` where a headless analogue does not exist) and
go through `IsRoutableTool` (advertised ⇔ routable). The `tools/list` byte gate is 68,000; prefer one verb
with an `action` enum over several near-identical verbs, and trim before raising a gate.
