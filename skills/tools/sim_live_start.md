# sim_live_start
> hook: Run an interactive simulation live in the app viewport (no cache is written).

Full reference for the `sim_live_start` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Run an interactive simulation LIVE in the user's viewport and play it once from the playhead: the solver steps in the app, no cache is written. `sim_list` says which simulations can: `interactive:true`, with a `simulated_mesh_geometry` bound to them (or, for rigid bodies, an object that follows one). The rest bake instead (`sim_bake`).

Returns {ok,supported,time,playing}, or {ok:false,supported,retriable,message}. Needs the app's window under full control: in headless rise --agent-stdio / --mcp it returns supported:false. Needs commit autonomy.

It is the viewport's view state, not an edit: no undo step, nothing to save. The user sees it start in the window's Harness activity list, under your client's name.

## Whose playback it is

The run is your session's. It ends, and the viewport shows the baked cache again, when you call `sim_live_stop`, when your session ends, and when the user revokes access, switches to Review or opens another scene. At the end of its range it stops playing and stays attached, so you can `sim_seek` in it.

It becomes the USER'S as soon as they press play, pause or stop, scrub the timeline, or use Live, Reset or Record. From then on `sim_live_stop` and `sim_seek` are refused for it, and a revoke leaves it running.

## What it refuses (ok:false with a `message`)

- The user is playing or scrubbing the timeline, or has a live run attached. Do not work around it: ask them.
- One live run is already attached: yours (`sim_live_stop` it first) or another harness session's.
- `retriable:true`: a render owns the scene, or the previous run's solver is still finishing. Call again shortly.
- A simulation that is not interactive, or that takes more than 20 s to set up: bake it.

An edit you make while the run is attached restarts it from its first frame with the edited scene.

## Parameters

- `simulation` (string): The simulation to run live in the viewport.
- `fps` (number): OPTIONAL playback rate, at most 1000; 0 or omitted: the timeline's frame spacing.

## Example

`sim_live_start{simulation:"flag"}`, look with `read_viewport{}`, then `sim_seek{time:0.5}` and `read_viewport{}` to judge one moment, then `sim_live_stop{simulation:"flag"}`.
