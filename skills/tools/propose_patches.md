# propose_patches
> hook: Set MULTIPLE parameters across one or several named entities in the scene document IN ONE CALL, applied in arr

Full reference for the `propose_patches` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Set MULTIPLE parameters across one or several named entities in the scene document IN ONE CALL, applied in array order. USE THIS instead of many separate propose_patch calls when adjusting multiple parameters or entities together -- it is ONE round-trip instead of N. SEQUENTIAL and BEST-EFFORT: a rejected patch element does NOT stop the batch -- every remaining element is still attempted in order. `baseHeadVersion`, when given, is checked against the FIRST element only; if it is STALE the whole batch stops with every element status="conflict" and nothing applied (re-read the document and resubmit). Returns {applied,total,results:[...]}: `total` is patches.size(), `applied` is how many results have applied=true, and each `results[i]` is the EXACT same shape propose_patch returns. The whole batch is realized by ONE re-derive, so every result carries the same headVersion; if that re-derive emits diagnostics, the element a diagnostic names is status="diagnosed" and the other landed elements are applied=true with rawCode 3 and the diagnostics in `message` (every landed element is "diagnosed" when no diagnostic names one) -- a diagnosed element IS in the document, so do not resubmit it.

## Parameters

- `patches` (array): Array of patch objects ({target,param,value,kind?}), applied in order.
- `patches[].target` (string): The entity NAME to edit.
- `patches[].kind` (string): OPTIONAL entity KIND keyword to disambiguate a name clash.
- `patches[].param` (string): The parameter role to set.
- `patches[].value` (string): The new value string.
- `patches[].occurrence` (number): OPTIONAL 0-based occurrence index for a REPEATABLE param -- same meaning as propose_patch's own `occurrence`.
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
