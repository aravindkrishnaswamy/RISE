# build_element
> hook: Build one element of a scene in a fresh context, at the origin, under one root object.

Full reference for the `build_element` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Builds ONE element (a lantern, a chair, a tree) as if it stood alone: base-centre at the origin, +Y up, facing +Z, about `height` units tall. RISE composes the prompt (the pieces you named, the local-frame rules, the chunk grammar), you answer it with your own model, and RISE checks every chunk and inserts the good ones: a chunk it may not take (an `ambient_light`, a camera) or that does not derive is left out with its reason, and the rest still land.

Every chunk name must begin with the element's prefix (the name lowercased, other characters as `_`, plus `_`; the prompt states it); a chunk that does not is rejected, never renamed. Cameras, lights, film, rasterizers and ground planes do not belong in an element.

**Placing it.** Every object of the element is parented to one container object, `rootObject` in the result (`<prefix>element_root`), and `rootTransform` says where it stands. The container is created together with the first object that lands; when nothing lands, nothing is left behind. Move, turn or scale the whole element with propose_patch on that object's `position`, `orientation` or `scale`. `height` is a request, not a limit: the realised `bbox` is measured in the world and reported.

**Building it again.** The prefix comes from the name, so a second build under the same name collides with the chunks of the first: remove those first, or use another name. The root object is NOT replaced: if it is still in the scene it is reused with the transform it has (`rootReused:true`), so the new objects stand where the old element stood, not at the origin.

**With a build plan** (file_build_plan, optional), `element` must be the plan's active one, its pieces and construction come from the plan, and place_element moves it. reopen_element makes another element active. To build something the plan does not list, file a new plan or end this one with `file_build_plan{elements:[]}`.

Returns `{ok, element, landed, landedKinds, landedAttempts, rejected:[{name,kind,reason,attempt}], chunkResults, retryRan, retrySucceeded, sdfPartCount, bbox?, rootObject?, rootReused?, rootTransform?, headVersion, documentMoved?, message}`. `ok` means the answer was processed, not that everything landed: read `rejected`.

## How to answer

1. Call `build_element{element, height, pieces, notes}`. The response is `{needsCompletion:true, ticket, step, prompt, promptBytes, nextStep}`. Nothing has changed yet.
2. Answer `prompt` in a FRESH context: a subagent if you have one, that sees the prompt and nothing else. The prompt is complete (grammar, scene facts, rules), and a context full of other work is what makes these answers thin. The best split is to let the subagent make the calls itself: it starts the pass, reads the pages, answers, and sends the answer, so neither the prompt nor the scene text enters your main context.
3. Call `build_element{ticket, completion}` with the answer text verbatim. Prose and markdown fences around the chunks are tolerated; a paraphrase of the chunks is not an answer.

**Long prompts are paged.** When a response would be too large, `prompt` is the first page and `next:{promptOffset}` is present: call `build_element{ticket, promptOffset}` until `next` is absent, and join the pages in order. `promptBytes` is the full length. Reading pages does not use the ticket up, and `{ticket}` alone re-reads page 1.

**The repair step is optional.** If any chunk was rejected, the response reports everything that landed AND carries `optional:true`, `step:"repair"` and a new ticket whose prompt quotes the rejections. Answer it the same way (send the corrected set whole; chunks that already landed are skipped), or ignore it and fix the scene with insert_chunks / propose_patch. There is one repair, not a loop.

**If someone else edits the scene while your answer is being applied**, what you sent still lands, the result says `documentMoved:true`, and no repair is offered, because it could overwrite that edit. Re-read the document first. `headVersion` in a result is always safe as a `baseHeadVersion`: after such an edit, a call guarded by it answers `conflict`.

**Long reports are shortened, never silently.** A reason several chunks share is written once (`same as rejected[0]`), and `<list>Omitted` counts the entries a list leaves out.

**Large answers take time.** RISE checks and derives every chunk before it answers. A few dozen chunks take a moment; hundreds of chunks on a very large scene can take tens of seconds, so allow for that in your client's tool timeout, or build the thing as several elements.

## Ticket rules

- A ticket works once, for this verb, for the arguments it was issued with, and for the document it was issued against. Later calls send only `ticket` and `completion`.
- Refusals are `{ok:false, refusal, retriable, message}` and change nothing: `head_moved` (the document was edited since; start again), `ticket_used`, `ticket_expired` (a session keeps its latest 4), `unknown_ticket` (tickets end with the session, with new_scene and when access is revoked), `wrong_verb`, `arguments_changed`, `plan_changed` (you filed or ended a build plan, or its active element changed), `completion_empty`, `completion_too_large` (256 KB), `too_many_chunks` (512), `invalid_utf8`, and `busy` (the message says why: an open edit, a running render, a closing scene; retry the same call when `retriable` is true). After `busy` and the four `completion` refusals the ticket is still good.
- Do not edit the scene between asking and answering: any edit, yours or the user's, makes the ticket stale.

## Parameters

- `element` (string): the element's name, up to 128 bytes. Required to start.
- `height` (number): target height in world units, greater than 0. Required to start.
- `pieces` (array of strings): OPTIONAL, up to 32: the parts it breaks into, in your own words. They go into the prompt as a checklist.
- `construction` (array of strings): OPTIONAL, at most 2 of primitive, csg, sweep, lathe, chain, displaced, mesh. Each method adds its own grammar and a worked example to the prompt, so name the one the form needs (a vase: lathe; a creature: chain; a pipe or tail: sweep).
- `notes` (string): OPTIONAL free text for the prompt, up to 8 KB; the prompt carries the first 2000 bytes.
- `ticket` (string): from the previous response.
- `completion` (string): the answer to that ticket's prompt, up to 256 KB.
- `promptOffset` (number): read a later page of the ticket's prompt; pass back `next.promptOffset`.

## Example

`build_element{element:"lantern", height:0.8, pieces:["body","handle","glass"], construction:["lathe"]}`, then `build_element{ticket:"ho_...", completion:"<scene text>"}`, then `propose_patch{target:"lantern_element_root", param:"position", value:"1.5 0 -0.4"}`.
