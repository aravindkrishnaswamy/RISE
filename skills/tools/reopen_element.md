# reopen_element
> hook: Make an element of your build plan the active one again, at any time.

Full reference for the `reopen_element` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

The named element becomes active: chunks you create from here are recorded against it and parented to its root object, and build_element may build it. Use it to go back to a finished element, or to switch to another one before finishing this one; the order of the plan is a suggestion. It works in every phase, as often as you like, and changes nothing in the document.

You do not need it to EDIT an element's chunks. propose_patch, remove_chunk and the material verbs work on anything at any time. Reopen when you will ADD something that should belong to the element and move with it.

Returns `{ok, element, phase, previousPhase, chunks, missingChunks?, unfinished, message}`. `unfinished` lists the elements without a finish, in plan order. `ok:false` means nothing happened: no plan is filed, or the name is not in it (the message lists the names).

Building an element a second time under the same name collides with its first chunks: remove those first.

If it makes another element active, the open tickets of the clean-room verbs are retired (`plan_changed`).

## Parameters

- `element` (string): the element's name, exactly as you filed it. Required.

## Example

`reopen_element{element:"lantern"}`, then `insert_chunks{chunks:["..."]}` with names starting `lantern_`, then `finish_element{}`.
