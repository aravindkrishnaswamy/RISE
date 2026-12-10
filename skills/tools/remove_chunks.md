# remove_chunks
> hook: Remove several chunks atomically in one call (one undo step): if ANY target fails, nothing is removed.

Full reference for the `remove_chunks` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Remove SEVERAL chunks in ONE call, ATOMICALLY. Prefer ONE remove_chunks call over repeated remove_chunk calls whenever you delete more than one chunk: each separate remove_chunk costs a full round-trip and a separate undo step, while one remove_chunks call is one round-trip, ONE headVersion bump, and ONE undo step. REQUIRES a scene to be loaded. ALL-OR-NOTHING -- unlike insert_chunks, which applies what it can: if ANY target fails (unknown name, ambiguous name, or still referenced from outside the batch) then NOTHING is removed and the head is byte-identical, so you fix the one offender and resend. A chunk referenced ONLY by other chunks IN THE SAME BATCH is removable, in ANY order -- list a painter and the material that uses it together and both go; there is no need to order the list by dependency. "still_referenced" is therefore reported only for referrers OUTSIDE the batch, and `suggestions` NAMES them. Duplicate names are deduped, not refused: the chunk is removed once and `note` says which names were listed more than once. There is NO per-target `kind` -- targets are bare names only; for an ambiguous name, or the sole-unnamed-camera case, use the singular remove_chunk with `kind` for that one chunk. Same result gating as propose_patch (including the "staged" status -- an External-authority session stages the WHOLE batch as ONE proposal, never N). The result carries `applied` (a BOOL -- all or nothing), `removed`/`total`, an optional `note`, and `results`: one entry per UNIQUE target in first-occurrence order (match by `name`, not index), each with the same {param,value,reason,suggestions} `issues` shape remove_chunk returns, localizing exactly which target blocked the batch.

## Parameters

- `targets` (array): The bare NAMES of the chunks to remove, 1 or more. Order does not matter -- chunks that reference each other WITHIN the batch are removed together regardless of listed order.
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
