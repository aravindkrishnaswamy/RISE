# populate_scene
> hook: Place more copies of geometry and materials the scene already has.

Full reference for the `populate_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Adds placements, not form: the prompt lists the geometries and materials the scene already has, who uses them, where everything is, and one worked example made of this scene's own names. The only chunk that lands is `standard_object`, either naming an existing `geometry` and `material`, or cloning an existing object with `source` (optionally repeated with integer `count_u` / `count_v` and `expr(...)` positions). One chunk may make at most 256 objects and one call 1024.

New form is build_element's job: build the thing first, then populate with it. A scene with no object naming both a geometry and a material has nothing to repeat, and the call says so without issuing a ticket.

Returns `{ok, created:[{name,kind,geometry?,material?,source?,objects?}], rejected, chunkResults, objectsBefore, objectsAfter, retryRan, retrySucceeded, headVersion, documentMoved?, message}`.

## How to answer

1. Call `populate_scene{notes}`. The response is `{needsCompletion:true, ticket, step, prompt, promptBytes, nextStep}`. Nothing has changed yet.
2. Answer `prompt` in a FRESH context: a subagent if you have one, that sees the prompt and nothing else. The prompt is complete (grammar, scene facts, rules), and a context full of other work is what makes these answers thin. The best split is to let the subagent make the calls itself: it starts the pass, reads the pages, answers, and sends the answer, so neither the prompt nor the scene text enters your main context.
3. Call `populate_scene{ticket, completion}` with the answer text verbatim. Prose and markdown fences around the chunks are tolerated; a paraphrase of the chunks is not an answer.

**Long prompts are paged.** When a response would be too large, `prompt` is the first page and `next:{promptOffset}` is present: call `populate_scene{ticket, promptOffset}` until `next` is absent, and join the pages in order. `promptBytes` is the full length. Reading pages does not use the ticket up, and `{ticket}` alone re-reads page 1.

**The repair step is optional.** If any chunk was rejected, the response reports everything that landed AND carries `optional:true`, `step:"repair"` and a new ticket whose prompt quotes the rejections. Answer it the same way (send the corrected set whole; chunks that already landed are skipped), or ignore it and fix the scene with insert_chunks / propose_patch. There is one repair, not a loop.

**If someone else edits the scene while your answer is being applied**, what you sent still lands, the result says `documentMoved:true`, and no repair is offered, because it could overwrite that edit. Re-read the document first. `headVersion` in a result is always safe as a `baseHeadVersion`: after such an edit, a call guarded by it answers `conflict`.

**Long reports are shortened, never silently.** A reason several chunks share is written once (`same as rejected[0]`), and `<list>Omitted` counts the entries a list leaves out.

## Ticket rules

- A ticket works once, for this verb, for the arguments it was issued with, and for the document it was issued against. Later calls send only `ticket` and `completion`.
- Refusals are `{ok:false, refusal, retriable, message}` and change nothing: `head_moved` (the document was edited since; start again), `ticket_used`, `ticket_expired` (a session keeps its latest 4), `unknown_ticket` (tickets end with the session, with new_scene and when access is revoked), `wrong_verb`, `arguments_changed`, `plan_changed` (you filed or ended a build plan, or its active element changed), `completion_empty`, `completion_too_large` (256 KB), `too_many_chunks` (512), `invalid_utf8`, and `busy` (the message says why: an open edit, a running render, a closing scene; retry the same call when `retriable` is true). After `busy` and the four `completion` refusals the ticket is still good.
- Do not edit the scene between asking and answering: any edit, yours or the user's, makes the ticket stale.

## Parameters

- `notes` (string): OPTIONAL free text for the prompt (what deserves repeating, where), up to 8 KB; the prompt carries the first 2000 bytes.
- `ticket` (string): from the previous response.
- `completion` (string): the answer to that ticket's prompt, up to 256 KB.
- `promptOffset` (number): read a later page of the ticket's prompt; pass back `next.promptOffset`.

## Example

`populate_scene{notes:"scatter the stones along the path"}`, then `populate_scene{ticket, completion:"<scene text>"}`.
