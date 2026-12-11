# file_build_plan
> hook: Optional: declare a scene's elements, and RISE records which chunk belongs to which while you build.

Full reference for the `file_build_plan` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Declares the ELEMENTS a scene is made of (a still, its worktable, the cat on the sill). It is an offer. Nothing requires a plan, and filing one never causes a refusal: you can insert, patch, remove and render anything at any time, in any order.

**When it helps.** A scene of several distinct things, above all when each is built in its own subagent. The plan then keeps the bookkeeping that is otherwise yours: which chunks belong to what, one object that moves each thing, and a close look at each when it is done. **When it does not.** One object, a tweak to a finished scene, or work where you already keep track yourself: use build_element without a plan, or insert_chunks.

Plan with your own model first. RISE does not judge the plan; it records it.

**What filing turns on:**

- The first element becomes ACTIVE. Every chunk you create, by any verb, is recorded against the active element.
- An object created while an element is active (`standard_object`, `csg_object`, `rect_light`, `shape_light`) is parented to that element's root object (`rootObject` in the response), unless you give it a `parent` yourself. place_element moves the root. The root is created in the same commit as the first object, never on its own. What the scene-wide passes add (light_scene, populate_scene, environment_scene, frame_scene) belongs to the scene at any time, not to the active element. The ground and any backdrop belong to the scene too: insert them once the elements are finished, not inside one.
- **Composites.** The operands of a `csg_object` may not have a parent, so RISE takes them off the root when you insert the composite, or point it at another object of the element, and the composite hangs there instead. That holds for composites of composites, in any order, and after the element is finished.
- build_element builds the active element: its pieces, construction and outline go into the prompt.
- finish_element closes it, shows it alone and close up, and opens the next one. reopen_element goes back to any element.
- render{isolate, target} compares an object's silhouette with its element's outline.

Returns `{filed:true, replacedPreviousPlan, activeElement, phase, next, elementCount, elements:[{element, prefix, rootObject, existingRoot?, view, pointCount, areaFraction, aspect}], message}` and one image: the outlines as silhouettes, in order. `next` holds the calls that usually follow. `phase` is `pieces` while an element is active, `compose` once all are finished, `plan` with no plan; it describes the plan and restricts nothing.

**A name used before.** `existingRoot:{stands, objects}` is present when the scene already has that element's root object, from an earlier plan or build: where it stands and how many objects it carries. It is kept as it is. New objects of the element join it where it stands, so check `stands` before building "at the origin", and place_element moves the old objects with the new.

## The outline

A closed 2D polygon, the element's silhouette from one side: `x y` points separated by semicolons, x to the right, y up, at least 3 points and at most 512. Units do not matter, only proportions. It closes itself; do not repeat the first point. A rough shape is fine.

- A slab: `0 0; 3 0; 3 0.2; 0 0.2`
- A bottle: `0 0; 2 0; 2 3; 1.3 4; 1.3 5; 0.7 5; 0.7 4; 0 3`
- A sitting cat, from the side: `0 0; 3 0; 3.4 1; 2.6 1.2; 2.4 2.6; 2.6 3.4; 2.1 3.2; 1.6 3.4; 1.5 2.6; 0.6 1.4`

## The life of a plan

- It belongs to this session. Another client has its own, and neither sees the other's.
- Filing again REPLACES it: the chunk records and the sketches of the old plan go, the scene stays, and the first element of the new plan is active.
- `file_build_plan{elements:[]}` ENDS it (`{filed:false, ended:true}`). RISE cannot tell when you are done, so a plan otherwise lasts as long as the session. Ending it is optional.
- It ends with the session: new_scene, a scene switch or a Save As in the RISE window, a change of access, and a revoke.
- Edits by the user, undo and revert_to_revision do not touch the plan. If they take a recorded chunk out of the scene, the plan verbs leave it out and say so (`missingChunks`); if a redo brings it back, it counts again.
- Filing, ending, finish_element and reopen_element retire the open tickets of the clean-room verbs (`plan_changed`): their answers would be recorded against the wrong element.

## Parameters

- `elements` (array): the elements, in the order you will build them, at most 64. An empty array ends the plan.
- `elements[].element` (string): its name, up to 128 bytes. Lowercased, with other characters as `_`, it makes the prefix of every chunk name in the element; two elements may not make the same prefix.
- `elements[].pieces` (array of strings): the parts it breaks into, in your own words, 1 to 32 of up to 256 bytes. A checklist for the prompt and for finish_element, never a requirement.
- `elements[].construction` (array of strings, or one string): 1 or 2 of primitive, csg, sweep, lathe, chain, displaced, mesh. Each adds its grammar and a worked example to the build_element prompt. Any kind of chunk may be used whatever it says.
- `elements[].outline` (string): the silhouette, above. Up to 16 KB.
- `elements[].view` (string): OPTIONAL, the side the outline shows: `front` (default), `side` or `top`.
- `elements[].note` (string): OPTIONAL, up to 2000 bytes, stored with the plan.

## Example

`file_build_plan{elements:[{"element":"lantern","pieces":["body","handle"],"construction":["lathe"],"outline":"0 0; 2 0; 2 3; 0 3"},{"element":"table","pieces":["top","legs"],"construction":["primitive"],"outline":"0 0; 6 0; 6 3; 0 3"}]}`, then `build_element{element:"lantern", height:0.4}`, then `finish_element{}`, then `place_element{element:"lantern", position:"0.3 0.8 0"}`, and at the end `file_build_plan{elements:[]}` if you want to carry on without the plan.
