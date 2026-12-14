# Working With RISE From an External Harness
> hook: Read FIRST when you drive RISE over MCP (Claude Code, Codex, Gemini, ...) -- how to co-edit safely, which edit verb to pick, what to verify with a render and what not, the build cadence, how to use subagents for the passes, and how to finish (save_scene, render jobs, sim_bake).

The other skills say WHAT to write; this one says HOW to work. Tool-by-tool
detail: `read_skill{name:"tool:<verb>"}`.

## Co-editing and ground truth

The scene may change under you: in a GUI session the user sees and may edit the
same document, and in any session another call of yours may have moved it. So:

- Work from a fresh `read_document`; pass its `headVersion` as `baseHeadVersion`
  on every edit. `status:"conflict"`: the head moved; re-read, re-decide, resend.
  `retriable:true`: retry the same call shortly. `status:"diagnosed"`: the edit
  WAS applied but left diagnostics; fix that problem, do not resend the edit.
- Tool output (read_document, scene_inventory, validate diagnostics,
  query_object_at, rendered images) is ground truth; your memory of an earlier
  turn and your coordinate arithmetic are not.
- Under Full control a committed edit is an undo step in the user's window,
  labelled with your client name; prefer one `insert_chunks` per element over many
  single inserts (a batch that lands together is one step).
  `revert_to_revision` backs out a bad edit.
- `app_state` is what the user sees (selection, undo/redo, playhead, render);
  `read_log` tails the log.
- Full control also lets you DRIVE the window: open, new and close a scene
  (refused with unsaved work: `save_scene` first; an absolute path outside the
  root asks the user to allow its folder: `awaiting_approval`), undo and
  redo (the user's history), timeline transport, viewport camera, named views,
  selection, graph rewiring, animation and region render jobs, live simulation
  record and reset. `tools/list` shows these only then. They change what the
  user sees: check `app_state` first.
  Access mode, Revoke, approvals and keys stay the user's.

## Your posture

- Full control (GUI) and headless Commit apply your edits at once.
- Review (GUI) STAGES them: an edit answers `status:"staged"`, nothing is in the
  scene until the user approves it, and you re-read afterwards. The build verbs
  and the five passes are not offered there.
- Read (headless `--read-only`, or the default of `--agent-stdio`) refuses edits;
  look, validate and say what you would do.
- An untitled scene has no project root. Saving, baking, render jobs and reference
  images are refused until the user saves it.

## Find out before you write

- `read_skill` (the index), then the skills that fit the task, before building.
- `read_schema` is cheap when batched. List the categories you are unsure of
  (`{category:"material"}`), then ask for every chunk kind you chose in ONE call: `{keywords:["sdf_geometry","pbr_metallic_roughness_material",
  "omni_light","standard_object"]}` (at most 24, answered in order). A bare
  `read_schema` returns the whole grammar; avoid it.

## Choosing the mutation path

- Targeted change to an existing scene: `propose_patch` / `propose_patches`
  (several changes, one undo step), or `insert_chunk(s)` / `remove_chunk(s)`.
- A new scene of several distinct things: build element by element, either
  `file_build_plan` then `build_element` / `finish_element` / `place_element`, or
  author each with `insert_chunks`. Then `light_scene`, `populate_scene`,
  `environment_scene`, `frame_scene`. Nothing enforces this; it measured best.
- The five passes (`build_element`, `light_scene`, `populate_scene`,
  `environment_scene`, `frame_scene`) return a prompt instead of doing the work.
  Answer it in a FRESH CONTEXT (a subagent, if you have one) so the 3 to 55 KB
  prompt stays out of your main conversation, then call the verb again with
  `{ticket, completion}`. RISE checks the chunks, inserts the good ones and
  tells you what it rejected. Any edit between the two calls retires the
  ticket (`head_moved`): start again.
- For a BIG multi-chunk addition, compose the whole candidate and `validate{text}`
  it ONCE, then insert. An empty `diagnostics` array means the chunks parse and
  derive (it does not check the document's `RISE ASCII SCENE` header line); do
  not validate a growing prefix. For one or two chunks insert directly.

## What to verify, and how

Verify by KIND of change.

- A value, binding, insert or remove: the response's `status` and the new
  `headVersion` confirm it. For a structural edit also call `validate` with NO
  arguments (it checks the open scene). Never send back the document you just
  edited: `text` is only for a candidate you have not applied. Do not render to
  confirm a number took.
- Anything you must JUDGE: material look, lighting, placement, shape, framing,
  or "how does it look". Look. One cheap render first:
  `render{imageMaxEdge:192}` returns the image in the same call (do not follow it
  with `read_image`). `quality:"draft"` is a fixed studio preview with no
  authored lighting, shadows or GI: good for geometry and placement, colour and
  texture coarsely; never for lighting or exposure. Check `renderMode`.
- Other angles, scene camera untouched: `render{camera:{location,lookat,up?,fov?}}`
  (ephemeral). `isolate:"<object>"` renders one object alone.
- Which object is at a pixel: `query_object_at{x,y}` (name, no image), aimed with
  the same `camera`.
- Relational constraints (A rests on B, X breaks the horizon) must be SEEN in a
  render: plausible coordinates routinely leave objects apart or intersecting.
  Render, look, patch the position, look again.

## Build cadence

Look after each object group you place, not once at the end: a small render
(about 192 px, or draft) per object or pair. Finding at chunk sixty that the hero
floated at chunk twelve costs most. Batch chunks into one `insert_chunks`, never
to skip the looks between groups.

## Capability scope and chunk mechanics

- `propose_patch` changes parameters. To patch a chunk with NO name (the sole
  camera, the film, the rasterizer) leave `target` empty and pass `kind`:
  `{target:"", kind:"camera", param:"location", value:"0 1 4"}`. Never pass a
  chunk keyword as the target, and do not remove and reinsert a camera to move it.
- `insert_chunk` takes exactly ONE complete `keyword { ... }` chunk, braces on
  their own lines. Declarations (painters, materials, geometry, shaders, media)
  are placed before the objects that use them for you.
- `remove_chunk` is refused while something still references the target. To
  delete several, use ONE `remove_chunks{targets:[...]}`: one undo step,
  all-or-nothing, and chunks that reference each other inside the batch go
  together in any order.
- No rename verb: insert the renamed entity, retarget its consumers with
  `propose_patch`, then remove the old one. Unnamed film and rasterizer chunks
  cannot be removed once inserted.
- To SWAP cameras remove the old one FIRST, then insert the new one. Inserting
  first leaves two cameras and strands the unnamed one.

## Finishing, saving, rendering

- Previews are capped at 256 px and 16 spp. For a final image start
  `render_job_start{width,height,samples}` (out of process; poll with
  `render_job_wait`) and read the result from the project's `rendered/` folder.
  You may keep editing: the job renders the head it started from.
- `save_scene` writes the scene; `save_scene{copyTo:"variants/a.RISEscene"}`
  writes a copy. A headless session is in memory until you save.
- A simulation (cloth, fire, liquid, rigid) must be baked and current before a
  render job: `save_scene`, `sim_bake`, `sim_wait`, then render. A bake writes
  only under the project's `caches/`. `sim_live_start` plays a small one live.
- A reference picture to match: `set_reference_image{name, path}` (a PNG or JPEG
  under the project root), then `compare_to_reference{reference:name}`. A target
  to aim at: make the picture yourself and pass it to
  `imagine_scene{description, imagePath}`. RISE never generates images.
- Report: entity, parameter, old and new value, `headVersion`, what the render showed.
