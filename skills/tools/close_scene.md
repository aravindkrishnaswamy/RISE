# close_scene
> hook: Clear the RISE window's scene (Full control).

Full reference for the `close_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

A RISE window under Full control only. Clears the window's scene, as Clear Scene does. Afterwards no scene is open, and every tool call answers that the scene was closed, until the user opens one. To switch scenes, use `open_scene` instead: it closes the current one for you.

Refused (`ok:false`, `retriable:false`) while the window has unsaved changes: RISE never discards the user's work for a harness and never asks the user on your behalf. Call `save_scene` first, or ask the user. Refused with `retriable:true` while the window is busy (a render, a dialog, the user's playback, scrub, gesture or live run, RISE's own agent at work).

On success: `{ok:true, status:"closed", message}`. A live run your session started ends with the scene. The step is listed under Harness activity.

## Parameters

None.
