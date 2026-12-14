# undo
> hook: Undo the newest step of the RISE window's shared history, exactly as the user's Cmd-Z.

Full reference for the `undo` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Takes back the newest step of the window's undo history, which you share with the user: your own edit or theirs (the owner allows both). It is the user's Cmd-Z: the same step, the same label, and `redo` (or the user's Shift-Cmd-Z) brings it back. Each accepted call is an entry in the window's Harness activity list under your name. GUI Full control only; headless has no shared history (use `revert_to_revision`).

Look before you undo: `app_state{}` shows `history.undo.label`, the step this call would take back. Undoing a step of the user's is allowed, but it is their work: say so when you do it.

Returns `{ok:true, undone, undo, redo, headVersion}`: `undone` is the label of the step taken back, `undo` / `redo` are `{available, label}` after it, `headVersion` the new head (the revision moves on; `revert_to_revision` can return to the one before).

`ok:false` changes nothing, with `reason`, `message` and `retriable`:

- `nothing_to_undo` (not retriable).
- `user_gesture`: the user is dragging, scrubbing or has an edit open in the window (retriable).
- `playing`: the timeline plays (yours: `sim_live_stop` first) (retriable).
- `render_owns_scene`: a production or agent render holds the scene (retriable).
- `transaction_open`, `live_call`: the window is in the middle of something (retriable).
- `refused`: the window refused the step itself, as it would the user's (for example a batch edit whose inverse would not derive); `message` is the text the user would see.
- `output_path`: the step would bring back an output location (a simulation `cache`, a render `pattern`, a radiometric prefix) outside the project root that this session may not write; the user's own Cmd-Z can still take it.
- `scene_closing`: the window is closing the scene.
- `revoked`: access was revoked or changed.

## Parameters

None.

## Example

`app_state{}` (check `history.undo.label`), then `undo{}`.
