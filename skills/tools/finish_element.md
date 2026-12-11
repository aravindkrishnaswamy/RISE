# finish_element
> hook: Close the active element of your build plan, look at it close up, and open the next one.

Full reference for the `finish_element` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Takes no arguments: it closes the element that is active in the plan you filed with file_build_plan and makes the next unfinished one active. It never refuses for what the element contains, and it changes nothing in the document: no chunk, no head version, no undo step.

Returns `{ok, element, nextElement?, phase, chunks, missingChunks?, piecesNamed, piecesNotNamed, isolate?, isolateCandidates?, rendered, materialLook, message}` and one image.

- `chunks`: what was recorded against the element and is in the scene now. `missingChunks`: what was recorded and has since been removed or undone.
- `piecesNamed` / `piecesNotNamed`: which of your declared pieces appear inside a chunk NAME. It compares names; it says nothing about what was built.
- The image is the element's most detailed object alone in the frame. LEFT: its shape, under a plain studio preview. RIGHT: its real materials under fixed studio lights that replace the scene's own for this render only. One panel is missing when that render failed; `message` says so.

Look at the image. If detail you wrote is missing or melted, or something meant to be glass reads as paint, reopen_element and fix it before moving on. With several objects in the element, `isolate` names the one shown; reopen and finish again with the shape unchanged to see the next one.

After the last element `phase` is `compose` and `nextElement` is absent. Nothing is blocked then: place what is still at the origin, run the scene-wide passes (light_scene, populate_scene, environment_scene, frame_scene), edit anything.

`ok:false` means nothing happened: no plan is filed, every element is already finished, or the RISE window was busy (`retriable:true`: call it again; the element is still open).

Closing an element retires the open tickets of build_element and the other clean-room verbs (`plan_changed`). Answer them first.

## Parameters

None.

## Example

`finish_element{}`, and if the right-hand panel shows a flat colour where you wanted brass: `reopen_element{element:"lantern"}`, `propose_patch{target:"lantern_mat", param:"roughness", value:"0.25"}`, `finish_element{}`.
