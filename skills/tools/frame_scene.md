# frame_scene
> hook: Re-frame the scene's camera from its full object inventory.

Full reference for the `frame_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Decides where the camera goes. The prompt carries every object with its screen footprint (and, for those covering no pixel, why), the current camera chunk verbatim and resolved, the world bounds, the frame's tone and the camera palette.

The answer is exactly ONE camera chunk; a second one, a `film` or anything else is rejected. The same kind as the current camera is applied as one patch batch (parameters left out keep their value); a different kind replaces the camera and needs a fresh `name`.

Object coverage is measured through the old and the new camera. A frame that covers fewer objects is reported, not undone. Once a camera edit has been applied there is no repair step. Populate and light first: this verb frames what the scene contains.

Returns `{ok, action:"patched"|"replaced"|"inserted", paramsApplied, cameraKindBefore, cameraKindAfter, objectsBefore, coveredBefore, objectsAfter, coveredAfter, broughtIntoFrame, pushedOutOfFrame, rejected, patchResults, chunkResults, retryRan, retrySucceeded, completions, headVersion, documentMoved?, message}`.

## How to answer

1. Call `frame_scene{notes}`. The response is `{needsCompletion:true, ticket, step, prompt, promptBytes, nextStep}`. Nothing has changed yet.
2. Answer `prompt` in a FRESH context: a subagent if you have one, that sees the prompt and nothing else. The prompt is complete (grammar, scene facts, rules), and a context full of other work is what makes these answers thin. The best split is to let the subagent make the calls itself: it starts the pass, reads the pages, answers, and sends the answer, so neither the prompt nor the scene text enters your main context.
3. Call `frame_scene{ticket, completion}` with the answer text verbatim. Prose and markdown fences around the chunks are tolerated; a paraphrase of the chunks is not an answer.

**Long prompts are paged.** When a response would be too large, `prompt` is the first page and `next:{promptOffset}` is present: call `frame_scene{ticket, promptOffset}` until `next` is absent, and join the pages in order. `promptBytes` is the full length. Reading pages does not use the ticket up, and `{ticket}` alone re-reads page 1.

**The repair step is optional.** If any chunk was rejected, the response reports everything that landed AND carries `optional:true`, `step:"repair"` and a new ticket whose prompt quotes the rejections. Answer it the same way (send the corrected set whole; chunks that already landed are skipped), or ignore it and fix the scene with insert_chunks / propose_patch. There is one repair, not a loop.

**If someone else edits the scene while your answer is being applied**, what you sent still lands, the result says `documentMoved:true`, and no repair is offered, because it could overwrite that edit. Re-read the document first. `headVersion` in a result is always safe as a `baseHeadVersion`: after such an edit, a call guarded by it answers `conflict`.

**Long reports are shortened, never silently.** A reason several chunks share is written once (`same as rejected[0]`), and `<list>Omitted` counts the entries a list leaves out.

## Ticket rules

- A ticket works once, for this verb, for the arguments it was issued with, and for the document it was issued against. Later calls send only `ticket` and `completion`.
- Refusals are `{ok:false, refusal, retriable, message}` and change nothing: `head_moved` (the document was edited since; start again), `ticket_used`, `ticket_expired` (a session keeps its latest 4), `unknown_ticket` (tickets end with the session, with new_scene and when access is revoked), `wrong_verb`, `arguments_changed`, `plan_changed` (you filed or ended a build plan, or its active element changed), `completion_empty`, `completion_too_large` (256 KB), `too_many_chunks` (512), `invalid_utf8`, and `busy` (the message says why: an open edit, a running render, a closing scene; retry the same call when `retriable` is true). After `busy` and the four `completion` refusals the ticket is still good.
- Do not edit the scene between asking and answering: any edit, yours or the user's, makes the ticket stale.

## Parameters

- `notes` (string): OPTIONAL free text for the prompt (what the picture is of), up to 8 KB; the prompt carries the first 2000 bytes.
- `ticket` (string): from the previous response.
- `completion` (string): the answer to that ticket's prompt, up to 256 KB.
- `promptOffset` (number): read a later page of the ticket's prompt; pass back `next.promptOffset`.

## Example

`frame_scene{notes:"the lantern is the subject"}`, then `frame_scene{ticket, completion:"pinhole_camera\n{\n...\n}"}`.
