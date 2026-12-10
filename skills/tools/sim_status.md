# sim_status
> hook: Bake job state: with jobId {found,job}, without {jobs:[...]}.

Full reference for the `sim_status` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

A bake job's state. With jobId: {found,job}; without: {jobs:[...]} for this scene. job = {jobId,simulation,state,terminal,resumable,adopted,interrupted,resume,force,solver,backend,cacheDir,simulatedTime,endTime,framesWritten,framesTotal,progress,wallSeconds,etaSeconds,pid,dependsOn,waitingFor?,detail?,error?,log?}. `state`: queued (waitingFor says why), waiting-gpu, running, stopping, stopped, finished, failed, cancelled. `resumable`: stopped or failed with a partial cache -- sim_bake the same simulation to continue it. etaSeconds is null when unknown. READ-ONLY.

## Parameters

- `jobId` (number): OPTIONAL. A jobId from sim_bake. Omit to list every bake job of this scene.
