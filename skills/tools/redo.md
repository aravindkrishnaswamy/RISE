# redo
> hook: Redo the step an undo took back in the RISE window's shared history, as the user's Shift-Cmd-Z.

Full reference for the `redo` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Brings back the step the last undo took back, yours or the user's Cmd-Z. It is the user's Shift-Cmd-Z: the same step, with its label. Any new edit (anybody's) clears what can be redone. Each accepted call is an entry in the Harness activity list under your name. GUI Full control only.

Returns `{ok:true, redone, undo, redo, headVersion}`, or `ok:false` with `reason` (`nothing_to_redo` and the reasons `undo` lists), `message` and `retriable`; a refusal changes nothing.

## Parameters

None.

## Example

`redo{}` right after an `undo{}` you did not mean.
