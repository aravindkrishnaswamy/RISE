# sim_live_stop
> hook: Pause playback and detach a live simulation; the viewport shows the baked cache again.

Full reference for the `sim_live_stop` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Stop the live run your session started with `sim_live_start`: playback stops, the solver is detached and the viewport shows the baked cache again (nothing, if the simulation was never baked). Returns {ok,supported,time,playing}, or {ok:false,supported,retriable,message}; supported:false when headless. No undo step.

Refused for a run the user started, or took over by using a playback control, and for another harness session's run. `retriable:true` means a render owns the scene: call again when it ends. You do not have to call this before you disconnect: the run ends with your session.

## Parameters

- `simulation` (string): The simulation started with sim_live_start.

## Example

`sim_live_stop{simulation:"flag"}`
