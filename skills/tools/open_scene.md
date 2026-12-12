# open_scene
> hook: Open an existing scene file under the project root in the RISE window (Full control).

Full reference for the `open_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

A RISE window under Full control only. Opens `path`, an existing `.RISEscene` relative to the project root, in the window, as File > Open does. The project root does not change: it stays the folder of the scene the user opened, so you can open a scene in a subfolder and come back to one above it. `path` must be a regular file reached without a symbolic link, with one hard link: no absolute path, no `..`, no `~`.

Refused (`ok:false`, `retriable:false`) while the window has unsaved changes, including unsaved text in its scene editor: RISE never discards the user's work for a harness and never asks the user on your behalf. Call `save_scene` first, or ask the user. Refused with `retriable:true` while the window is busy: a render, a dialog, the user playing, scrubbing, dragging or editing, a live simulation run, or RISE's own agent at work. Retry later. If the window does not answer within 5 seconds the request is dropped (nothing happens later) and you may retry.

On success the answer is `{ok:true, status:"opening", path, message}`. The window loads the file in the background. Your session (the same connection) moves to the new scene with nothing of the old one: head version, hand-off tickets, build plan and revisions are gone, and a `baseHeadVersion` from the old scene is a conflict. Call `read_document` next; while the file is still loading it answers that RISE is opening it. If the file does not load, the window has no scene and `read_document` says so. Other connected harness clients are reset (they must re-read). The step is listed under Harness activity.

## Parameters

- `path` (string): REQUIRED existing `.RISEscene` path RELATIVE to the project root.
