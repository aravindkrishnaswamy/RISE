# close_scene
> hook: Clear the RISE window's scene (Full control).

Full reference for the `close_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

A RISE window under Full control only. Clears the window's scene, as Clear Scene does. Afterwards no scene is open: `open_scene` and `new_scene` still work (rooted at the folder of the last scene the user opened), and `read_skill` answers; every other tool answers that the scene was closed. To switch scenes, `open_scene` alone is enough: it closes the current one for you.

Refused (`ok:false`, `retriable:false`) while the window has unsaved changes: RISE never discards the user's work for a harness and never asks the user on your behalf. Call `save_scene` first, or ask the user. Refused with `retriable:true` while the window is busy (a render, a dialog, the user's playback, scrub, gesture or live run, RISE's own agent at work). Refused when no scene is open.

On success: `{ok:true, status:"closed", message}`. A live run your session started ends with the scene. The step is listed under Harness activity.

## Parameters

None.
