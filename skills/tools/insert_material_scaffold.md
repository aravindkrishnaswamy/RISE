# insert_material_scaffold
> hook: Expand a material template (weathered_wood, rough_stone, brushed_metal, aged_bronze, glazed_ceramic) into 2-4 wired painters plus one material, named tmpl_<name>_<role>. family, name, tone, wear and scale are ALL required.

Full reference for the `insert_material_scaffold` tool. The short description in tools/list carries the gotchas; this is the long form.

## Description

Expand ONE of five material-family templates into a small wired painter graph (2-4 painters + 1 material) added to the scene in one call. Families: "weathered_wood" (pbr_metallic_roughness, base_color AND roughness both bound to a domainwarp3d wood-grain painter), "rough_stone" (ggx with fresnel_mode schlick_f0 and a 0.04 dielectric F0 tint, rd bound to a worley3d pebble field, alphax/alphay both bound to a spatially-varying scalar field), "brushed_metal" (ggx with fresnel_mode schlick_f0, alphax/alphay both bound to a spatially-varying scalar field at different scale for the anisotropic groove), "aged_bronze" (ggx conductor, rd bound to a reactiondiffusion3d oxidation-patina field, alphax/alphay both bound to a spatially-varying scalar field), "glazed_ceramic" (ggx with fresnel_mode schlick_f0, alphax/alphay both bound to a LOW-amplitude spatially-varying scalar field). Every family binds AT LEAST ONE microsurface parameter to a real painter chunk. ALL FIVE params are REQUIRED, no defaults -- a missing one is a blocking error naming it. Internal graph constants are jittered deterministically from `name`: the SAME name reproduces byte-identical chunks, a DIFFERENT name visibly differs. Every generated chunk is an ORDINARY, EDITABLE document chunk named tmpl_<name>_<role> -- read_document shows them, and propose_patch/remove_chunk work on them exactly like any hand-authored chunk. Applied IN ORDER through the SAME batch machinery insert_chunks uses (SEQUENTIAL, BEST-EFFORT). Returns {applied,total,results:[...]} -- the EXACT insert_chunk per-element shape -- plus `material` ({name,kind} of the one material chunk) and `boundSlots` ([{param,painter},...], purely factual). Check every element's own status. A missing/invalid param, an unrecognized family, or a NAME COLLISION refuses the WHOLE call before any chunk is generated (document unchanged) -- reported as a tool error, not a partial result. Always pass the headVersion you last read as baseHeadVersion.

## Parameters

- `family` (string): One of: weathered_wood, rough_stone, brushed_metal, aged_bronze, glazed_ceramic.
- `name` (string): A fresh, unique prefix for this expansion (letters/digits/underscore/hyphen). Every generated chunk is named tmpl_<name>_<role>, e.g. tmpl_desk1_mat, tmpl_desk1_grain.
- `tone` (string): Base colour as "r g b", each 0..1, e.g. "0.55 0.42 0.30".
- `wear` (number): Variation intensity, 0..1.
- `scale` (number): Spatial frequency of the variation, > 0 (larger = tighter/finer features).
- `baseHeadVersion` (object): OPTIONAL optimistic-concurrency precondition {uuid,revision}. When present, the edit is REJECTED with status="conflict" (head left untouched) if the current head does not match -- re-read read_document and retry with the new headVersion. Omit for an unconditional edit (back-compat).
- `baseHeadVersion.uuid` (number): The head's uuid, as read from a prior read_document/*_chunk/propose_patch call's headVersion.
- `baseHeadVersion.revision` (number): The head's revision, as read from a prior call's headVersion.
