# sim_live_stop
> hook: Pause playback and detach a live simulation; the viewport shows the baked cache again.

Full reference for the `sim_live_stop` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Pause playback and detach a live simulation; the viewport shows the baked cache again. Returns {ok,supported,message?}; supported:false when headless.

## Parameters

- `simulation` (string): The simulation started with sim_live_start.
