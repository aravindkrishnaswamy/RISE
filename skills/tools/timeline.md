# timeline
> hook: Play, pause, seek or stop the RISE window's timeline, for any animation, as the user's transport does.

Full reference for the `timeline` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

The window's transport: it works on any animation the timeline shows (keyframed cameras, objects and lights, simulated meshes from baked caches, fire media), not only a live simulation run. GUI Full control only; headless has no playhead.

Every call answers with the timeline after it, so you rarely need `app_state` as well: `{ok, action, changed, start, end, frames, animated, time, playing, fps?, loop?, owner, ownerName?, liveRun?, restoreTime?}`.

- `owner`: `none`, `you` (your playback, or your live run), `user` (their playback, or a live run they started or took over), `harness` (another session's, `ownerName` says whose).
- `restoreTime`: where the playhead goes back to when you `stop` or your session ends: where the user had it before you first moved it.
- `animated`: whether the scene has anything to play (the window shows its Play button only then).
- `liveRun`: your own live run (`sim_live_start`), if one is attached.

Actions:

- `seek {time}`: move the playhead (clamped to the timeline, and to your live run's latest frame). With nothing playing it moves the playhead the user sees; this is how you look at a moment with `read_viewport` or `render`. While your own playback plays, the clock jumps there.
- `play {fps?, loop?}`: play from the playhead (from the start when it sits at the end). If the user edits the timeline's range while it plays, your playback follows the new range. Without `fps` the Play button's rate applies: a scene with simulations or simulated media plays in real time on the timeline's frame grid, an ordinary animation one authored frame per 1/30 s. `loop` (default false) wraps at the end; your live run plays once, so `loop` is refused while it is attached. Playing again while yours plays changes its rate.
- `pause`: halt your playback where it is (your live run stays attached). Pausing nothing of yours is a no-op (`changed:false`).
- `stop`: end what you did to the timeline: your playback stops, your live run ends (as `sim_live_stop`), and the playhead goes back to `restoreTime`. If a render claims the scene in the middle, the answer is `ok` with `pending:true`: your playback has stopped, and the rest is done when the render ends.

Whose playback it is:

- Playback you start is yours. It becomes the user's the moment they press play or pause, drag the playhead, or use Live, Reset or Record. From then on you are refused while it plays, and nothing of yours is restored: the playhead is where they put it.
- You never stop or move playback the user started: `user_playing` or `user_live_run`, not retriable. Ask them.
- When your session ends (the user revokes access, switches to Review or opens another scene, or your client disconnects), your playback stops and the playhead goes back where the user had it, as `stop` does. If something else moved it after you (the user's Cmd-Z of a time change, an edit that shortened the timeline) it stays.

No call is an undo step: seeks and playback leave the user's undo and redo alone, and edits are not refused while you play (but `undo` and `redo` are: pause first). Each call that changed something is in the window's Harness activity list; a run of seeks (or of plays, pauses) is one entry.

`render` and `render_job_start` render the moment the playhead shows (a job records it as `job.sceneTime`).

`ok:false` changes nothing, with `reason`, `retriable` and `message`:

- `user_playing`, `user_live_run`: the user's (not retriable: ask them).
- `user_scrubbing`, `user_live_call`: the user is dragging the playhead or starting a live run (retriable).
- `another_harness`: another session's playback or live run (retriable).
- `render_owns_scene`: a production or agent render holds the scene (retriable).
- `no_animation`: `play` on a scene with nothing to play.
- `live_run_plays_once`: `loop` with your live run attached.
- `busy`, `closing`: retry, or access is being changed.
- `invalid`: an argument the controller refused (`fps` out of range).
- `unsupported`: not a Full-control window session (headless has no playhead).
- `refused`: anything else the window refused; `message` says what.

Arguments that do not belong to the action (`time` on play, `fps` on pause, ...) are `-32602`.

## Parameters

- `action` (string): `play`, `pause`, `seek` or `stop`.
- `time` (number): seek only, scene seconds.
- `fps` (number): play only, OPTIONAL: frames per scene second, at most 1000.
- `loop` (boolean): play only, OPTIONAL, default false.

## Example

`timeline{action:"seek", time:2.5}`, then `read_viewport{}` (or `render{}`), then `timeline{action:"stop"}` to give the user their playhead back.
