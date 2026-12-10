# sim_live_start
> hook: Run an interactive simulation (cloth in interactive mode) LIVE in the app's viewport and start playback:

Full reference for the `sim_live_start` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Run an interactive simulation (cloth in interactive mode) LIVE in the app's viewport and start playback: the solver steps in the app, no cache is written. Returns {ok,supported,message?}. Needs the in-app viewport: in headless rise --agent-stdio / --mcp it returns supported:false (bake with sim_bake instead). Needs commit autonomy.

## Parameters

- `simulation` (string): The simulation to run live in the viewport.
- `fps` (number): OPTIONAL playback rate; 0 or omitted: the timeline's frame spacing.
