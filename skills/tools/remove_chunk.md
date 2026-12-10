# remove_chunk
> hook: Remove the chunk resolved by bare name (+ optional kind) from the scene document via a trivia-preserving erase

Full reference for the `remove_chunk` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Remove the chunk resolved by bare name (+ optional kind) from the scene document via a trivia-preserving erase. REQUIRES a scene to be loaded. Same result gating as propose_patch (including the "staged" status -- see propose_patch's description), plus the removed chunk's `name`/`kind` echo. An unknown target is rejected; an ambiguous name is rejected with a disambiguation hint; a target still REFERENCED by another chunk fails the dry-run and is rejected with the diagnostic (document left byte-identical). A REJECTED remove may carry `issues`: [{param,value,reason,suggestions:[...]}] -- the SAME shape propose_patch/insert_chunk return. The one reason remove_chunk produces is "still_referenced": `value` is the target's own name and `suggestions` NAMES every chunk the reference graph found still referencing it (edit or remove those first, then retry). An EMPTY or ABSENT `issues` on a rejection does NOT mean the target was unreferenced -- it means either the remaining document fails to derive for the OTHER reason (order, not reference), or a DYNAMIC reference (e.g. a timeline naming this entity) this static pass cannot see; `message` still carries the engine's own hedged diagnostic in that case.

## Parameters

- `target` (string): The bare NAME of the chunk to remove.
- `kind` (string): OPTIONAL chunk KIND keyword to disambiguate a cross-category name clash (same resolution rules as propose_patch's `kind`).
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
