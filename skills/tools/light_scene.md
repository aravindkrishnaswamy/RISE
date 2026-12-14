# light_scene
> hook: Light the whole scene in two steps: list what emits light, then write the lights.

Full reference for the `light_scene` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Designs the whole scene's lighting. Step `sources` asks one question about the scene, what in this world physically emits light, and is answered with one source per line (no scene text). Step `build` asks for the chunks that build all of those sources, with the light palette and its grammar.

The palette leads with area lights (`rect_light`, `shape_light`, an emissive object) and `hosek_wilkie_skylight`. omni, spot and directional lights have no size: each is refused once with the alternatives and lands when the repair step (or any later insert) repeats it unchanged. `ambient_light` is refused; the rest of an answer that has one still lands. Geometry is accepted only as the carrier of an emissive material written in the same answer. Cameras, film, rasterizers are refused.

The result measures what each light does by rendering the scene with only that light on, so this call takes a few seconds. At most 16 lights are measured; when the scene has more, the ones this call built come first.

Returns `{ok, landed, landedKinds, rejected, chunkResults, sources, sourcesReturned, areaLights, zeroAreaLights, skyLights?, contributions:[{name,kind,soloed,meanLuma,share}], allLightsMeanLuma, retryRan, retrySucceeded, completions, headVersion, documentMoved?, message}`.

## How to answer

1. Call `light_scene{notes}`. The response is `{needsCompletion:true, ticket, step, prompt, promptBytes, nextStep}`. Nothing has changed yet.
2. Answer `prompt` in a FRESH context: a subagent if you have one, that sees the prompt and nothing else. The prompt is complete (grammar, scene facts, rules), and a context full of other work is what makes these answers thin. The best split is to let the subagent make the calls itself: it starts the pass, reads the pages, answers, and sends the answer, so neither the prompt nor the scene text enters your main context.
3. Call `light_scene{ticket, completion}` with the answer text verbatim. Prose and markdown fences around the chunks are tolerated; a paraphrase of the chunks is not an answer.
4. This verb hands off TWICE: the answer to step `sources` returns a new ticket and the prompt of step `build`. Nothing is inserted until `build` is answered. An answer to `sources` with no readable line ends the pass.

**Long prompts are paged.** When a response would be too large, `prompt` is the first page and `next:{promptOffset}` is present: call `light_scene{ticket, promptOffset}` until `next` is absent, and join the pages in order. `promptBytes` is the full length. Reading pages does not use the ticket up, and `{ticket}` alone re-reads page 1.

**The repair step is optional.** If any chunk was rejected, the response reports everything that landed AND carries `optional:true`, `step:"repair"` and a new ticket whose prompt quotes the rejections. Answer it the same way (send the corrected set whole; chunks that already landed are skipped), or ignore it and fix the scene with insert_chunks / propose_patch. There is one repair, not a loop.

**If someone else edits the scene while your answer is being applied**, what you sent still lands, the result says `documentMoved:true`, and no repair is offered, because it could overwrite that edit. Re-read the document first. `headVersion` in a result is always safe as a `baseHeadVersion`: after such an edit, a call guarded by it answers `conflict`.

**Long reports are shortened, never silently.** A reason several chunks share is written once (`same as rejected[0]`), and `<list>Omitted` counts the entries a list leaves out.

## Ticket rules

- A ticket works once, for this verb, for the arguments it was issued with, and for the document it was issued against. Later calls send only `ticket` and `completion`.
- Refusals are `{ok:false, refusal, retriable, message}` and change nothing: `head_moved` (the document was edited since; start again), `ticket_used`, `ticket_expired` (a session keeps its latest 4), `unknown_ticket` (tickets end with the session, with new_scene and when access is revoked), `wrong_verb`, `arguments_changed`, `plan_changed` (you filed or ended a build plan, or its active element changed), `completion_empty`, `completion_too_large` (256 KB), `too_many_chunks` (512), `invalid_utf8`, and `busy` (the message says why: an open edit, a running render, a closing scene; retry the same call when `retriable` is true). After `busy` and the four `completion` refusals the ticket is still good.
- Do not edit the scene between asking and answering: any edit, yours or the user's, makes the ticket stale.

## Parameters

- `notes` (string): OPTIONAL free text for both prompts (mood, time of day), up to 8 KB; the prompt carries the first 2000 bytes.
- `ticket` (string): from the previous response.
- `completion` (string): the answer to that ticket's prompt, up to 256 KB.
- `promptOffset` (number): read a later page of the ticket's prompt; pass back `next.promptOffset`.

## Example

`light_scene{notes:"late afternoon, quiet"}`, then `light_scene{ticket, completion:"low sun through the west window\na reading lamp on the desk"}`, then `light_scene{ticket, completion:"<scene text>"}`.
