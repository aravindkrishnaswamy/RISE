# render_job_status
> hook: A render job's state, or every render job.

Full reference for the `render_job_status` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

With `jobId`: `{found, job}`. Without: `{jobs:[...]}` (no images). `job` is `{jobId, state, terminal, progress, etaSeconds, elapsedSeconds, width, height, samples, samplesApplied, pixelSamples, timeLimitSeconds, clamped?, format, snapshotHeadVersion, requester, root, output, outputs, error?, log?, meanLinear?, previewWidth?, previewHeight?}`.

`state` is `queued`, `running`, `cancelling`, `delivering`, `finished`, `failed`, `cancelled` or `timed_out`. A session sees only the jobs it started. `outputs` are the delivered files, relative to `root`. A finished job's status by id also carries a downscaled preview image (at most 512 px on the long edge), never the full-resolution file. READ-ONLY.

## Parameters

- `jobId` (string): OPTIONAL. Omit to list every render job.
