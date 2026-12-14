# sim_live_start
> hook: Run an interactive simulation live in the app viewport; record:true also writes its cache, replacing it (a user bake too), as the window's Record and sim_bake{force} do.

Full reference for the `sim_live_start` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Run an interactive simulation LIVE in the user's viewport and play it once from its first frame: the solver steps in the app, no cache is written. `sim_list` says which simulations can: `interactive:true`, with a `simulated_mesh_geometry` bound to them (or, for rigid bodies, an object that follows one). The rest bake instead (`sim_bake`).

Returns {ok,supported,time,playing}, or {ok:false,supported,retriable,message}. Needs the app's window under full control: in headless rise --agent-stdio / --mcp it returns supported:false. Needs commit autonomy.

It is the viewport's view state, not an edit: no undo step, nothing to save. The user sees it start in the window's Harness activity list, under your client's name.

## Whose playback it is

The run is your session's. It ends, and the viewport shows the baked cache again with the playhead where the user had it, when you call `sim_live_stop`, when your session ends, and when the user revokes access, switches to Review or opens another scene. At the end of its range it stops playing and stays attached, so you can `sim_seek` in it.

It becomes the USER'S as soon as they press play, pause or stop, scrub the timeline, or use Live, Reset or Record. From then on `sim_live_stop` and `sim_seek` are refused for it, and a revoke leaves it running.

## What it refuses (ok:false with a `message`)

- The user is playing or scrubbing the timeline, or has a live run attached. Do not work around it: ask them.
- One live run is already attached: yours (`sim_live_stop` it first) or another harness session's.
- `retriable:true`: a render owns the scene, or the previous run's solver is still finishing. Call again shortly.
- A coupled simulation (a `simulation_group` member, or one with `port_source` lines): it runs only in its coupled run, so bake that run with `sim_bake` and play its cache.
- A simulation that is not interactive, that takes another simulation's output as a scene input, or that is too large: its setup would take more than 2 s or its run more than 1 GiB (for a cloth of 121 frames, about 75,000 vertices; a liquid that publishes particles or fields gets there with few cells). The message names the size and the limits. Bake it.

A run also stops by itself when the frames it keeps reach 1 GiB, whatever was estimated. Your next result carries `liveSimulation: "live run of `pool` stopped: it reached the 1 GiB live limit; use sim_bake"`. The frames it has can still be played (`sim_seek`) until you `sim_live_stop` it.

## Reset and Record (`reset`, `record`)

The Simulations panel's Reset and Record, for your own run (full control only; headless has neither, and a call with them is -32602).

- `reset:true` sets your attached run of `simulation` up again from its first frame and plays it once; its published frames are dropped. Refused when you have no run of it. It stays your run: the same ownership, limits and end.
- `record:true` also writes every frame the run makes to the simulation's cache, as a new cache generation that replaces the one there (also a bake the user made), sealed when the run reaches its end. The cache must lie inside `<root>/caches/`, judged as `sim_bake` judges it (set `cache caches/<name>` otherwise); the writer is held to that directory, and the call is refused if the scene's `cache` resolves elsewhere by the time the run is set up. Without a run it starts one; with your run attached it restarts it, recording. Refused while your run already records (`sim_live_stop` it first; what it recorded stays). Returns `recording:true` and `cache` (root-relative).
- The 1 GiB live limit holds for a recording run: it stops there, and its cache stays partial (bake it to finish it). Recording runs the solver's validation cases at setup, so it may take longer to start than a plain run.
- Once the user takes the run over (play, pause, stop, scrub, Live, Reset, Record), you can neither reset nor record it; a recording it was making goes on as theirs.

## Editing while it runs

An edit that does not change the simulation's setup leaves the run playing. One that does (its parameters, its colliders, its consumer), yours or the user's, stops it: the result of your edit, or of your next call, carries `liveSimulation: "live run of `flag` stopped: its setup changed; call sim_live_start again"`. Finish the edits, then start it again. An edit after which the scene does not take the run at all (its consumer is gone, or it became coupled) says why instead, and a new start is refused for the same reason.

## Parameters

- `simulation` (string): The simulation to run live in the viewport.
- `fps` (number): OPTIONAL playback rate, at most 1000; 0 or omitted: the timeline's frame spacing.
- `reset` (boolean): OPTIONAL (full control). Restart your own run of it from its first frame.
- `record` (boolean): OPTIONAL (full control). Also write its frames to its cache inside `<root>/caches/`; restarts your run if attached.

## Example

`sim_live_start{simulation:"flag"}`, look with `read_viewport{}`, then `sim_seek{time:0.5}` and `read_viewport{}` to judge one moment, then `sim_live_stop{simulation:"flag"}`.
