# open_scene
> hook: Open an existing scene file under the project root in the RISE window (Full control).

Full reference for the `open_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

A RISE window under Full control only. Opens `path`, an existing `.RISEscene` relative to the project root, in the window, as File > Open does. The project root does not change: it stays the folder of the last scene the user opened (or saved as), so you can open a scene in a subfolder and come back to one above it. `path` must be a regular file reached without a symbolic link, with one hard link: no absolute path, no `..`, no `~`.

It works in an empty window too (after `close_scene`, or after the user cleared the scene), rooted at that same folder. If the user has not opened a scene since RISE started (or since access was revoked), there is no root and the call is refused: ask the user to open a scene first.

Refused (`ok:false`, `retriable:false`) while the window has unsaved changes, including unsaved text in its scene editor: RISE never discards the user's work for a harness and never asks the user on your behalf. Call `save_scene` first, or ask the user. Refused with `retriable:true` while the window is busy: a render, a dialog, the user playing, scrubbing, dragging or editing, a live simulation run, or RISE's own agent at work. Retry later. If the window does not answer within 5 seconds the request is dropped (nothing happens later) and you may retry.

The call waits (up to 60 seconds) until the window has loaded the file. Then the answer is `{ok:true, status:"opened", path, headVersion, message}` and you can edit straight away with that `headVersion`. If the file does not load, `{ok:false, status:"load_failed", message}` and the window has no scene. If loading takes longer, or harness access changes meanwhile, `{ok:true, status:"opening", message}`: poll `app_state` until its `scene.path` is the file (in an empty or unchecked window `scene.open` and `window.reason` say what happened).

Your session (the same connection) moves to the new scene with nothing of the old one: hand-off tickets, build plan and revisions are gone, and a `baseHeadVersion` from the old scene is a conflict. Other connected harness clients are reset (they must re-read). The step is listed under Harness activity.

## Parameters

- `path` (string): REQUIRED existing `.RISEscene`, relative to the project root.
