# sim_bake
> hook: Bake a simulation from the saved scene file into its cache, in the background.

Full reference for the `sim_bake` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Bake a simulation into its cache in the background: a separate rise-sim process runs on the scene FILE, so the bake never changes the loaded scene. Upstream simulations that are not complete are baked first. A partial cache of the current key is continued (this is also how a stopped bake resumes); a stale one is rebaked. Returns at once with {ok,jobId,jobIds,jobs,scene}: block on sim_wait with `jobId`, or poll sim_status. `scene` is the file the bake runs from. One GPU bake runs at a time on this machine (a later one reports state waiting-gpu); CPU bakes run a few at a time. Needs commit autonomy; works headless.

A `fire_simulation` can take hours of GPU time: ask the user before baking one.

## What it refuses (ok:false with a `message`)

- **Unsaved edits.** The bake reads the file on disk, so call `save_scene` after changing the document.
- **A cache outside `<root>/caches/`.** The project root is the scene's directory (or `--root`). A simulation with no `cache` line bakes to a per-user folder, so it is refused too. Set it with `propose_patch{target:"<simulation>", param:"cache", value:"caches/<simulation>"}`, save, and bake. The rule covers everything the call would bake: upstreams, and a `simulation_group`'s members.
- **An untitled scene.** It has no project root: the user must save it in RISE first.

If the file's cache location changes while the job waits in the queue, the job fails with "scene mismatch" and writes nothing.

## Who can stop it

The job carries your session's label (`job.requester`). In a RISE window (full control), `sim_cancel` reaches only the bakes your session started, and the user's Revoke stops them at a checkpoint. If the simulation is already baking, the call returns that job instead of starting another; if the user started it, you cannot cancel it.

## Parameters

- `simulation` (string): The simulation to bake (its `name`). Exactly one of `simulation` and `all`.
- `all` (boolean): OPTIONAL. true: bake every simulation that has a solver.
- `staleOnly` (boolean): OPTIONAL, with all:true: only the simulations that are not complete with their current key.
- `force` (boolean): OPTIONAL. Rebake the named simulation(s) even when complete (not their upstreams).

## Example

`save_scene{}`, `sim_bake{simulation:"flag"}`, then `sim_wait{jobId}` until `completed`; then `render` or `render_job_start`.
