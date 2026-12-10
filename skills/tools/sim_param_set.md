# sim_param_set
> hook: Set one simulation parameter, validated against the solver schema and applied as one undoable propose_patch edit.

Full reference for the `sim_param_set` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Set one simulation parameter. The value is validated against the solver's parameter schema (type, range, enum), then applied through propose_patch: one undoable edit, the document marked dirty, the scene re-derived. It marks the cache stale (sim_list shows the reason) and STARTS NO BAKE -- sim_bake when you want one. Returns propose_patch's result {applied,status,retriable,headVersion,message,issues?} plus {simulation,validated}; a schema refusal is {applied:false,validated:false,message} naming what the parameter accepts. Needs commit autonomy.

## Parameters

- `simulation` (string): The simulation (its `name`).
- `param` (string): A parameter or chunk field of its solver (see sim_param_get).
- `value` (string): The new value in scene syntax (a number or boolean is accepted too: TRUE / FALSE). Checked against the schema's type, range and enum before anything changes.
- `occurrence` (number): OPTIONAL, 0-based. Which line of a REPEATABLE field (pin, collider_object, follow_object, ...) to edit; it must exist.
- `baseHeadVersion` (object): OPTIONAL. The head version you last read (propose_patch's precondition).
