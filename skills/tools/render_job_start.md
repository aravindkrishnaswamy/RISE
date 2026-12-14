# render_job_start
> hook: Render a snapshot of the current head at full resolution and samples, out of process.

Full reference for the `render_job_start` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Starts a production render of a SNAPSHOT of the current head in a separate `rise` process, so it is not bound by `render`'s 256 px / 16 spp preview caps and never blocks this session. Returns at once with `{ok, jobId, job}`; poll `render_job_wait` (bounded by the session's wait cap: 5 s over HTTP, 25 s over stdio) until `completed` is true. Edits made meanwhile do not affect the job; `job.snapshotHeadVersion` names the head it rendered. In a RISE window the job renders the moment the playhead shows (as the window's own render does), recorded as `job.sceneTime`; move it first with `timeline{action:"seek"}`. Headless, it renders the animation's start.

The result is delivered under the project root's `rendered/` folder: `rendered/<scene>-<jobId>.<ext>` by default, or the name given in `output`. A scene with denoising on also gets `<name>_denoised.<ext>`. A file is never overwritten: an existing target refuses the start, and one that appears while the job runs fails the delivery.

Refusals (`ok:false` with a `message`): an untitled scene (no project root: save it first); a simulation that is not completely baked (`sim_bake` it and wait); one whose `sim_list` state is `unchecked` is accepted here and checked by the job, which ends `failed` with the reason if its cache is not current; four jobs already queued or running; an `output` outside `rendered/`, or whose extension contradicts `format`; a job over its compute budget (below). One job per scene runs at a time; later ones queue.

Cost is bounded. The budget is width x height x effective samples per pixel, where the effective count is the larger of `samples` and `adaptive_max_samples`, plus path-guiding training passes, times `spectral_samples`, times the hyperspectral band count. The default budget is 2^30 (1,073,741,824; 1920x1080 at 256 spp is about 5.3e8), and `pixelSampleBudget` raises it up to 2^34. A scene whose own samples exceed 16384 must pass `samples`. Other cost knobs in the snapshot are clamped (training iterations 16, training spp 64, spectral samples 64, photon counts 1e7, MLT chains 65536, ...) and listed in `job.clamped`; a rasterizer whose samples cannot be read refuses the job. Each job has a wall-clock limit (`timeLimitSeconds`, default 7200, max 86400): past it the worker is stopped and the job ends `timed_out`. A job whose private directory grows past the disk cap fails.

An ANIMATION job (`frames`) renders frames of the scene's active animation, as the window's Render Animation does: frame indices `start` to `end` every `step` (`end` omitted: to the last frame; `{}` renders them all), each at its own scene time, one file per frame named `<name>NNNN.<ext>` (plus `<name>_denoisedNNNN.<ext>` when denoising is on). The default name is a folder per job, `rendered/<scene>-<jobId>/frameNNNN.<ext>`; `output:"walk.png"` gives `rendered/walk0000.png`, ... The budget covers every frame (an open range is counted by the job, which fails before rendering when the total is over it), and so does the time limit. `job.frames` reports `{start,end,step,done,total}`: poll `done` of `total`. A range past the animation fails and says how many frames it has. No movie: render the frames and assemble them yourself (the window's movie output is not available out of process).

A REGION job (`region`) renders film pixels `[x, x+w) x [y, y+h)` of one frame, as the window's Render Region does; the rest of the image is left empty. The rectangle is in pixels of the job's film (`width` / `height` if given, else the scene's), and the budget counts only its pixels. Refused for a rasterizer that ignores regions (MLT). `frames` and `region` cannot be combined.

Every output location the scene itself names (`file_rasterizeroutput` patterns, hyperspectral prefixes) is redirected into the job's private directory, so a job only ever writes the delivered file(s) under `rendered/`. EXR and HDR jobs are written linear (`Rec709RGB_Linear`).

## Parameters

- `width`, `height` (numbers): the film size in pixels, each in [16, 8192]; give both or neither (neither = the scene's film).
- `samples` (number): samples per pixel, [1, 16384]; omit for the scene's own count. `job.samplesApplied` says whether a rasterizer took it.
- `format` (string): `png` (default), `exr`, `hdr` or `tif`.
- `output` (string): a new file under `rendered/`, e.g. `final.exr` or `rendered/shots/a.png`.
- `pixelSampleBudget` (number): the cost cap above, [1, 2^34]; default 2^30.
- `timeLimitSeconds` (number): the wall-clock limit, [1, 86400]; default 7200.
- `frames` (object): OPTIONAL `{start?, end?, step?}`, integers (start default 0, step default 1, end default the last frame): an animation job.
- `region` (object): OPTIONAL `{x, y, w, h}`, integers, all four required: a region of one frame.

## Example

`render_job_start{width:1920,height:1080,samples:256,format:"exr",output:"final.exr"}`, then `render_job_wait{jobId}` until `completed`.

`render_job_start{width:640,height:360,samples:64,frames:{start:0,end:48,step:2}}`, then `render_job_wait{jobId}` (read `job.frames.done`) until `completed`.
