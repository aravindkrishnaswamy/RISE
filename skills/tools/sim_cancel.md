# sim_cancel
> hook: Stop a bake: a queued job is cancelled; a running one stops at a safe point with a checkpoint (resumable:true).

Full reference for the `sim_cancel` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Stop a bake. A queued job is cancelled. A running one stops at its next safe point, writes a checkpoint and ends `stopped` with resumable:true -- sim_bake the same simulation later to continue exactly where it stopped. Returns {cancelled,found,job,message?}; cancelled is true when the request was accepted (the job then goes stopping -> stopped: sim_wait for it). Needs commit autonomy.

In a RISE window (full control) it reaches only the bakes your session started: the user's bake, another harness's, and an unknown id all answer `cancelled:false, found:false`.

## Parameters

- `jobId` (number): The job to stop (or give `simulation`).
- `simulation` (string): The simulation whose queued or running bake to stop.
- `kill` (boolean): OPTIONAL, default false. true ends the worker at once with NO checkpoint (a resume then continues from the last periodic checkpoint). Use only when a normal stop does not end it.
