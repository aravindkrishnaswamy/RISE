# sim_wait
> hook: Block up to timeoutMs for a bake job to end (finished, stopped, failed or cancelled).

Full reference for the `sim_wait` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Block up to timeoutMs for a bake job to end (finished, stopped, failed or cancelled). Returns {completed,found,job}: completed is true iff it ended within the timeout. A long bake needs several calls; read job.progress and job.etaSeconds between them. READ-ONLY.

## Parameters

- `jobId` (number): A jobId from sim_bake.
- `timeoutMs` (number): OPTIONAL wait bound in milliseconds, CLAMPED to [0,60000]. Default 5000. 0 polls once without blocking.
