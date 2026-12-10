# fix_blend_scale
> hook: Clamp over-wide sdf_geometry smin blend radii (k) that dissolve small parts into their neighbours.

Full reference for the `fix_blend_scale` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

CLAMP AN SDF `smin` BLEND THAT IS TOO WIDE, in one call. Call this the moment you notice (or are told) that an sdf_geometry joint's blend radius (k) is comparable to the size of the part it joins -- a wide k dissolves a small feature (a limb, an ear, a fin) into its neighbour instead of blending it. It finds EVERY offending smin joint in scope (the SAME scan a DESIGN NOTE about a blend-scale joint reads) and rewrites just its `k` value down to the safe bound for that joint, leaving position/orientation/scale/shape untouched -- ONE headVersion bump, ONE undo step, no matter how many joints it fixes. Pass NO ARGUMENTS to fix every offending joint in the whole document. Pass `target` (the name of one sdf_geometry chunk) to scope the fix to just that chunk. It REFUSES, changing nothing and costing only this call, when no joint in scope is currently offending (a clean, honest "nothing to fix"). NOTE: if the response names a proportion problem on a joint (the part is much smaller than what it joins), narrowing k alone will not make that part readable -- the part itself needs enlarging toward proportion, or the body needs rebuilding with skeleton_geometry; this verb still clamps that joint's k (it is not wrong to do), it just cannot fix size on its own. Returns {ok,applied,rawCode,status,retriable,headVersion,message,offendersFound,fixed,remaining,perJoint}. A PRE-COMMIT refusal is ok=false with an EMPTY status, so branch on `applied`. Always pass the headVersion you last read as baseHeadVersion.

## Parameters

- `target` (string): OPTIONAL. The name of one sdf_geometry chunk to scope the fix to. Omit it to fix every offending joint in the whole document -- which is what a DESIGN NOTE about a blend-scale joint is pointing at, so the no-argument call is the usual one.
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
