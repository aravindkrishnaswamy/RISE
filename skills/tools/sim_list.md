# sim_list
> hook: List the scene's simulations against their caches: {simulations:[{name,solver,state,keyStatus,cacheDir,framesAvailable,framesTotal,job?}]}.

Full reference for the `sim_list` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

List the scene's simulations (cloth_simulation, fire_simulation, simulation_cache chunks) with their state against their caches. Returns {ok,scene,unsavedChanges,liveSupported,simulations:[{name,keyword,solver,state,upstreamOutOfDate,keyStatus,expectedKey,cacheKey,fidelity,cacheDir,interactive,backend,framesAvailable,framesTotal,startTime,interval,endTime,upstream,inputs,error?,job?}]}. `state` is missing / baking / partial / complete / stale / failed / unchecked (there is a cache, and the simulation is too large for this process to tell whether it is current; `error` says so). `keyStatus` compares the key the scene asks for with the cache's: current, stale, missing (no cache) or unknown (not computable yet: an upstream simulation is not baked, or the solver's key is known only after a bake; or too large to work out here). sim_bake settles an unknown key in its own process: a current cache is kept as it is. `job` is the newest bake job of that simulation, same shape as sim_status's. READ-ONLY; also adopts bakes still running from an earlier session so they appear as jobs.
