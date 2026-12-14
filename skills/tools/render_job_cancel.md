# render_job_cancel
> hook: Cancel a render job.

Full reference for the `render_job_cancel` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

A queued job is cancelled at once. A running one has its worker process stopped (interrupted, then killed if it does not exit); its state goes `cancelling`, then `cancelled`. Nothing is delivered and the job's private directory is removed. Returns `{cancelled, found, job, message?}`; `cancelled` is false for an unknown or already finished job, or one another session started (a session can cancel only its own jobs). Needs commit autonomy.

## Parameters

- `jobId` (string): the job to cancel.
