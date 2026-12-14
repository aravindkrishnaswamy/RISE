# replace_geometry_scaffold
> hook: Replace an existing object's form: expands a geometry family (as insert_geometry_scaffold; no volume_bank) and rebinds `target`, a standard_object (not a geometry chunk).

Full reference for the `replace_geometry_scaffold` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

REPLACE THE FORM of a part already in the scene: expand a geometry family template exactly as insert_geometry_scaffold does, and rebind an EXISTING object's geometry to it, in ONE call. Reach for this whenever a rendered shape reads as too plain or the wrong form -- it costs the same single call a colour tweak costs. `target` names the standard_object (NOT the geometry chunk -- passing a geometry name is refused with the names of the objects that use it). The object's position, orientation, scale, material and every other parameter are PRESERVED byte-for-byte; only `geometry` changes, so placement stays put across a form change. Families and their per-family required params are IDENTICAL to insert_geometry_scaffold's (including "quadruped"/"creature", the self-scaling skeleton_geometry family), with ONE exception: "volume_bank" is not available here (it emits its own standard_object -- use insert_geometry_scaffold for it). The old geometry chunk is REMOVED when nothing else references it; when something does, it is RETAINED and the referrers are named in the result. Chunks left unreferenced one hop deeper (e.g. the noise source that only fed the old displaced geometry) are REPORTED in `orphans` for removal with remove_chunks -- never deleted silently. ATOMIC: one head version bump, one undo step, and on ANY refusal (unknown or ambiguous target, name collision, a stale baseHeadVersion conflict, a candidate that would not derive, or a transient busy/in-progress reject) NOTHING changes -- check `status`: "applied" is the only outcome where anything landed. The ONE exception is "diagnosed": the Document WAS mutated (the new geometry landed and the object's slot was rebound) but the re-derive still emitted diagnostics, so `previousGeometry`/`orphans` describe something real, not a discarded plan -- look at the log before touching this part again. Returns {applied,total,results:[...],status,retriable,headVersion,target,geometry:{name,kind},previousGeometry:{name,kind,removed,referrers},orphans,message} -- every `results` element carries the SAME verdict, because the call is ONE mutation, not a batch. Always pass the headVersion you last read as baseHeadVersion.

## Parameters

- `target` (string): The NAME of the standard_object whose geometry to replace -- the OBJECT, not the geometry chunk.
- `family` (string): One of: displaced_slab, sweep_rail, blended_vessel, sdf_column, blended_chain, quadruped (alias: creature). (volume_bank is NOT available here -- it emits its own standard_object.)
- `name` (string): A fresh, unique prefix for this expansion (letters/digits/underscore/hyphen). Every generated chunk is named tmpl_<name>_<role>, e.g. tmpl_rail1_rail.
- `size` (number): Overall scale, > 0 (for blended_chain: base radius at the FIRST point).
- `detail` (number): 0..1: displacement amplitude / profile complexity / smin blend tightness / tessellation / node density, per family.  NOT used by quadruped (omit it there).
- `aspect` (number): Elongation, > 0 (1.0 is roughly proportionate; larger stretches the form). Required for every family EXCEPT blended_chain and quadruped (omit it for those two).
- `points` (string): blended_chain ONLY, REQUIRED: 2-6 semicolon-separated "x y z" triplets, e.g. "0 0 0; 0.5 1.2 -0.3; 1 3 0" -- the spine path; the first/last node lands exactly on the first/last triplet.
- `taper` (number): blended_chain ONLY, REQUIRED: 0..1, end-to-end radius falloff from the first point to the last.
- `build` (string): quadruped ONLY, optional (default "average"): "lean" / "average" / "stocky".
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
