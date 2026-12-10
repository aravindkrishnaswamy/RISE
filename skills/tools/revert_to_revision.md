# revert_to_revision
> hook: Restore the whole document to an earlier head revision as ONE new edit (history is kept; the revert can itself be reverted).

Full reference for the `revert_to_revision` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

PUT THE WHOLE DOCUMENT BACK to what it was at an earlier head revision of this session. Call it the moment you can see that the scene got worse -- most often straight after a render whose anchor pane looks better than the render below it, passing the anchor's revision. Every render and every edit result you have received carries the head revision it belongs to; those are the numbers this takes. WHAT IT DOES: the restore is ONE NEW EDIT producing a NEW head revision whose contents equal the old one's. Nothing is rewound and no history is rewritten -- the revision you are leaving stays available, so you can revert the revert if the older scene turns out to be worse after all, and one undo in the app undoes the restore like any other edit. It is a WHOLE-DOCUMENT restore: everything goes back together, including chunks you added since. It REFUSES, changing nothing, when the revision is the CURRENT head (there is nothing to restore), is higher than the head (it does not exist yet), or is one this session no longer holds -- it keeps the recent revisions its own edits and renders passed through, and a refusal names the oldest one still available. Returns {ok,applied,rawCode,status,retriable,headVersion,requestedRevision,previousRevision,oldestAvailableRevision,droppedAttributions?,restoredAttributions?,message}; `previousRevision` is the head you just left, which is the number to pass to undo this restore, and a PRE-COMMIT refusal is ok=false with an EMPTY status, so branch on `applied`. Always pass the headVersion you last read as baseHeadVersion.

## Parameters

- `revision` (number): REQUIRED. The head revision to restore the document to -- a number this session has already reported to you (a render's anchorRevision, or the headVersion.revision of an earlier edit result). NOT the current head: that is refused, because there would be nothing to restore.
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
