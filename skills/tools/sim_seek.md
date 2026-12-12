# sim_seek
> hook: Move the viewport playhead to a scene time (clamped to the latest live frame while a live simulation runs).

Full reference for the `sim_seek` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Move the viewport's playhead to a scene time. With your own live run attached (`sim_live_start`) it seeks that run, up to its latest published frame. With nothing playing it moves the playhead the user sees, so you can look at any baked frame. The time is clamped to the timeline.

Look at the result with `read_viewport` or `render` (both show the moment the playhead shows). `timeline{action:"seek"}` is the same seek; `timeline` also plays, pauses and stops any animation, not only a live run.

Returns {ok,supported,time,playing}: `time` is the time shown (while playing, the time playback continues from: never past the latest frame), or {ok:false,supported,retriable,message}. supported:false when headless.

Refused while the user plays or scrubs the timeline or has a live run attached, and while another harness session's run (or playback) is attached. The playhead is view state, not an edit: no undo step. Each seek is in the window's Harness activity list; a run of seeks is one entry. When your session ends the playhead goes back where the user had it before you first moved it (unless they moved it since).

## Parameters

- `time` (number): Scene time in seconds.

## Example

`sim_seek{time:1.5}`, then `read_viewport{}`
