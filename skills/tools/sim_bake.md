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

- **An option-like name.** A simulation whose name starts with `-`, or contains `=` or a control character, must be renamed.
- **A file changed on disk.** If something other than RISE changed the scene file, ask the user to reopen it.

A simulation too large for this process to work its key out (`sim_list`: `unchecked`, or `keyStatus` unknown with "too large to evaluate here") bakes like any other: rise-sim works the key out, keeps a cache that is current, and from then on `sim_list` recognises it.

The bake starts later than the call and reads the file then. If you saved a change to its simulations in the meantime (a cache moved, a group or an upstream added or changed, a parameter edited), the job ends `failed` with "scene mismatch" before it writes a cache: call `sim_bake` again for the scene as it is now. Do not edit the simulations of a scene while its bakes are queued.

## Resuming only: `resume:true`

`sim_bake{simulation, resume:true}` is the Simulations panel's Resume: it continues the simulation's partial cache from its checkpoint and never rebakes or replaces it. It is refused (ok:false, nothing queued) when there is nothing to resume (no cache, a complete one, or a stale one of another key: bake it without `resume`), for a simulation that bakes only in a coupled run (`simulation_group` member or `port_source`: bake the run, which continues its own checkpoint), and by every rule above (saved file, cache inside `<root>/caches/`, the limits; it counts as one of your four bakes). The worker checks again before it appends: if the cache is by then not a partial one of the key the scene file plans, the job ends `failed` with "nothing to resume" and writes nothing. It takes no `all`, `staleOnly` or `force`.

## What it replaces

`force`, or a parameter that changed since the last bake, REPLACES the simulation's existing cache, including one the user baked. Ask before you rebake something the user may want to keep.

## Limits

- At most 4 harness bakes are queued or running at once, counting every connected harness session and earlier ones of yours. A call that would exceed that is refused and queues nothing.
- The user's own bakes start before yours.
- A bake stops at a checkpoint after 6 hours, or when its cache reaches 32 GiB. It ends `stopped` with the reason in `job.error`; after the time limit, `sim_bake` continues it.

## Who can stop it

The job carries your session's label (`job.requester`). `sim_cancel` reaches only the bakes your session started. In a RISE window (full control) the user's Revoke stops them at a checkpoint. If the simulation is already baking, the call returns that job instead of starting another; if the user started it, you cannot cancel it. A bake that is being stopped because access was revoked cannot be joined: bake again once it has stopped.

## Parameters

- `simulation` (string): The simulation to bake (its `name`). Exactly one of `simulation` and `all`.
- `all` (boolean): OPTIONAL. true: bake every simulation that has a solver.
- `staleOnly` (boolean): OPTIONAL, with all:true: only the simulations that are not complete with their current key.
- `force` (boolean): OPTIONAL. Rebake the named simulation(s) even when complete (not their upstreams).
- `resume` (boolean): OPTIONAL, with `simulation`: only continue its partial cache (above).

## Example

`save_scene{}`, `sim_bake{simulation:"flag"}`, then `sim_wait{jobId}` until `completed`; then `render` or `render_job_start`.
