# place_element
> hook: Move a whole element of your build plan into the scene, in one undo step.

Full reference for the `place_element` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Writes one transform to the element's ROOT object, the container every object of the element is parented to. `position` is where its base centre goes in the world; `scale` and `orientation` act about that same point. The objects keep their arrangement, and their own values are not rewritten.

**It is absolute.** The three values replace what the root had, so the same call twice changes nothing more, and a call without `scale` or `orientation` sets them back to `1` and `0 0 0`. If the user has moved the root in the window, this overwrites that: pass `baseHeadVersion` when it matters.

**One commit, one undo step**, or nothing. If the document changes while the placement is being prepared, nothing is written and `status` is `conflict`; call it again.

Returns `{ok, status, headVersion, element, root, objects, skipped:[{object, reason}], patchResults, patchesApplied, patchesRejected, bbox?, message}`. `status` is `applied`, `conflict` (re-read, retry) or `rejected` (see `message`). `objects` is everything that moved: every object under the root, including ones an earlier plan or the user put there. `skipped` names objects of the element the root does not carry: those you gave a `parent` outside the element, and the operands of a CSG object, which cannot be parented. `bbox` is the element's box in the world afterwards: check it against the ground and its neighbours.

It needs a filed plan and an element with at least one object; the root is created with the first. **Without a plan**, place what build_element built with propose_patch on its `rootObject`.

## Parameters

- `element` (string): its name, exactly as filed. Required.
- `position` (string): `x y z` in world units. Required.
- `scale` (string): OPTIONAL, one factor or `sx sy sz`, each greater than 0. Default 1.
- `orientation` (string): OPTIONAL Euler degrees, `x y z`. Default `0 0 0`.
- `baseHeadVersion` (object): OPTIONAL `{uuid, revision}`; a stale one answers `conflict`.

## Example

All three transforms are STRINGS, numbers separated by spaces, never arrays or bare numbers:

`place_element{element:"lantern", position:"0.3 0.8 -0.2", orientation:"0 25 0", scale:"1.5"}` (or `scale:"1.5 1 1.5"`), then `scene_inventory{}` to see where it landed in the frame.
