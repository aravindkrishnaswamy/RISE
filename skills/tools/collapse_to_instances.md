# collapse_to_instances
> hook: Rewrite hand-placed copies of one geometry (a row or grid of identical objects) as an instancing chunk with the same positions; the render is unchanged.

Full reference for the `collapse_to_instances` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

REWRITE a run of hand-authored copies as ONE instancing chunk. Call this the moment you notice (or are told) that several standard_objects share one geometry and differ only in where they sit -- five bottles along a shelf, a grid of books, a row of fence posts. It keeps the FIRST copy, replaces the others with a `source` + `count_u` chunk whose `position expr(...)` reproduces exactly the positions they already had, and does the whole thing in ONE call, ONE headVersion bump and ONE undo step. THE RENDERED SCENE IS UNCHANGED -- this is a re-expression, not a redesign: nothing moves and nothing disappears, because `source` COPIES rather than moves or hides (which is why `count_u` is one LESS than the number of copies -- the kept one is still there). Pass NO ARGUMENTS to collapse the largest such run. It REFUSES, changing nothing and costing only this call, whenever it cannot prove the rewrite is exact: copies that are not on a regular line or grid, copies that differ in orientation/quaternion/scale as well as position, any copy carrying a `matrix` (which overrides position), or any copy NAMED by another chunk (a `parent` link, an override_object, a CSG operand -- and a child of the kept copy would be cloned into every minted copy, since `source` copies a whole SUBTREE). A refusal is a real answer with the reason in `message`: read it and leave the objects alone rather than retrying with hand-written chunks. A GRID takes TWO instancing chunks rather than one, because the kept copy already occupies the first cell and there is no way to skip a cell. Returns {ok,applied,rawCode,status,retriable,headVersion,message,source,geometry,collapsed,countU,countV,instanceChunks,removedObjects}; a PRE-COMMIT refusal is ok=false with an EMPTY status, so branch on `applied`. Always pass the headVersion you last read as baseHeadVersion.

## Parameters

- `target` (string): OPTIONAL. The name of ANY ONE standard_object in the run of copies to collapse. Omit it to take the LARGEST run of hand-authored copies in the document -- which is what a DESIGN NOTE about repeated copies is pointing at, so the no-argument call is the usual one.
- `name` (string): OPTIONAL. The name for the instancing chunk. Omit for <source>_array. A grid also mints <name>_row0 for the remainder of the first row.
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
