# sim_param_get
> hook: Read a simulation's solver parameter schema (type, default, range, enum, units, keyed) with the chunk's current values, plus chunk-only fields (pins, colliders).

Full reference for the `sim_param_get` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Read a simulation's parameters with their schema: the solver's declared parameters (type, default, range, enum values, units, whether it enters the cache key) and the chunk's current value of each, plus its chunk-only fields (pins, colliders, object references) with every occurrence. Returns {ok,simulation,keyword,solver,state,parameters:[{name,type,default?,minimum?,maximum?,values?,units,doc,keyed,set,value}],chunkFields:[{name,kind,repeatable,values?,doc,occurrences}]}. `set:false` means the chunk does not state it and the default applies. ok:false for a simulation_group or simulation_cache (no solver schema). READ-ONLY.

## Parameters

- `simulation` (string): The simulation (its `name`).
- `param` (string): OPTIONAL. One parameter or chunk field; omit for all.
