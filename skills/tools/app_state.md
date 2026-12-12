# app_state
> hook: What the user sees in the RISE window, in one read: scene, selection, undo/redo, timeline, viewport, render progress, recent files, notices.

Full reference for the `app_state` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

One read of the window's state, so you can act on what the user is looking at instead of guessing. It changes nothing and is never refused. GUI Full control and headless sessions have it; a review session does not.

- `scene`: `path` (the scene's file, as `save_scene` reports it; `""` and `untitled:true` before the user saves it), `unsavedChanges` and `unsavedReasons` (what the window's own close prompt asks about: `edits` to the scene, and `editorText`, text typed in the scene editor and not applied), `headVersion` (pass it as `baseHeadVersion`).
- `selection`: `{category, name}` as the inspector shows it (`category` is `none`, `object`, `material`, `light`, `camera`, ...).
- `history`: `undo` and `redo`, each `{available, label}`: the labels the Edit menu shows ("claude-code: insert_chunk sphere_geometry ball" for a harness's step). `undo` / `redo` step this history.
- `timeline`: `present`, `start`, `end`, `frames`, `time` (the playhead), `playing` (with `fps`, `loop`), `owner` (`none`, `user`, `you`: your own live run or `timeline` playback, or `harness`: another session's, with `ownerName`) and `liveRuns` (simulations attached live).
- `viewport`: `renderMode` of the primary pane and `xray`, `tool` (`select`, `translate`, `rotate`, `scale`, `orbit`, `pan`, `zoom`, `roll`, `scrub_timeline`), `layout`, `primaryPane`, `panes[]` (`mode`, `content`, `camera`: `scene_camera`, `free_fly` or `named_view`, with `cameraName`), `namedViews`.
- `render`: `sceneOwnedByRender` (a production render or an agent's holds the scene: edits wait), and the window's own render as its top bar shows it: `state` (`idle`, `scene_loaded`, `rendering`, `completed`, `cancelled`, `error`, ...), `progress` 0..1, `title`, `elapsedSeconds`, `etaSeconds`, `paused`, `region`, `error`. `yourJobs` counts your `render_job_*` jobs by state.
- `recentFiles`: the window's recent scenes, newest first. One inside the project root is `{path}` relative to the root; one outside it is only `{name}` (it is the user's other work).
- `notices`: what the window shows the user: `history` (the "Undo/Redo refused" alert), `simulations` (the Simulations panel's message), `simulationRows` (rows with an `error` or a `liveNotice`).
- `unavailable`: the parts not in this answer and why. The parts the scene lock guards (head, history, timeline range, viewport panes) are missing while a render owns the scene; selection, tool, render progress, recent files and notices come from the window's half-second poll, so they are missing for a moment after a scene opens. `windowAgeMs` is how old that poll is.

Headless: `surface:"headless"`, the `scene` part (`unsavedChanges` compares the document with its file), `render.yourJobs`, and `window:{available:false}`.

A scene that is closing answers without the scene-lock parts, and `unavailable` says "the scene is closing".

## Parameters

None.

## Example

`app_state{}`, then `undo{}` if `history.undo.label` is the step you meant to take back.
