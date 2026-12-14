# render_job_wait
> hook: Wait for a render job to end.

Full reference for the `render_job_wait` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Blocks up to `timeoutMs` for a render job to reach a terminal state. Returns `{completed, found, job}` (job as in `render_job_status`); `completed` is true iff it ended. The wait is clamped to the session cap (5 s over HTTP, 25 s over stdio), so a long render needs several calls; read `job.progress` and `job.etaSeconds` between them. When the job finished, the result also carries a preview image of at most 512 px on the long edge, and `job.outputs` names the delivered files under the root. READ-ONLY.

## Parameters

- `jobId` (string): from `render_job_start`.
- `timeoutMs` (number): OPTIONAL, default 5000, clamped to the session cap.
