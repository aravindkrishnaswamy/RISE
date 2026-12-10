# sim_seek
> hook: Move the viewport's playhead to a scene time (clamped to the latest live frame when a live simulation runs).

Full reference for the `sim_seek` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Move the viewport's playhead to a scene time (clamped to the latest live frame when a live simulation runs). Returns {ok,supported,time,message?}: time is the time shown. supported:false when headless.

## Parameters

- `time` (number): Scene time in seconds.
