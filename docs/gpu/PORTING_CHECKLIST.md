# What the new renderer must not miss

**Lifecycle:** working checklist, read from the code at `005a0428e` on 2026-12-22.
**Used by:** [../GPU_MIGRATION_PLAN.md](../GPU_MIGRATION_PLAN.md). Every item needs a test or a written decision before its phase can pass.

RISE's integrators carry rules that no interface shows. Each one below has already been a bug once, or changes the image without a warning when it is forgotten.

## 1. Rules of the path tracer

| # | Rule | Where today |
|---|---|---|
| 1 | Two densities per bounce. Throughput divides by the density of the lobe that was picked; the weight against light sampling uses the density over all lobes, evaluated with the live refraction stack | `misBsdfPdf` in `IntegrateFromHitTemplated` |
| 2 | An emitter hit keeps full weight when light sampling could not have produced it: emitters outside the light table, emitters that are not area lights, and a ray that returns to the emitter it left | `CachedPdfSelectLuminary`, `pNEESelfObject` |
| 3 | The path tracer's light selection probability excludes the environment, because it samples both. BDPT and VCM include it and always use the alias table, never the light tree | `PdfSelectLuminary` against `CachedPdfSelectLuminary` |
| 4 | Order at a surface: look up the medium, then update the stack. Apply the eta-squared factor after the lobe is picked and before roulette | PT loop |
| 5 | Volume scatters and invisible boundaries do not count as bounces | PT loop |
| 6 | Weights use the distance from the start of the transport segment, not from the last invisible boundary | `segmentStartOrigin` |
| 7 | Past a bounce limit, a rough bounce still collects emission, a specular one ends | per-type caps |
| 8 | No roulette at materials without a BSDF (glass, mirror) | PT loop, step 11 |
| 9 | Power-2 weights in PT and BDPT. Balance weights in VCM, because its running sums require them | `docs/MIS_HEURISTICS.md` |
| 10 | RGB picks a lobe by its largest channel; one-wavelength and four-wavelength modes pick by the main wavelength | `RandomlySelect(xi, false/true)` |
| 11 | Directional and ambient lights are not in the light table. Every one is evaluated at every vertex | `EvaluateDirectLighting` |
| 12 | The path tracer drops paths whose throughput exceeds 1e6 or is not finite, without a message. The new renderer counts them | PT loop, step 1 |

## 2. Inputs that hide in globals

Each becomes a path flag, a kernel variant or a frame constant.

- **Per thread:** `SSSContainmentScope` depth, sample time, `BSDFImportanceModeFlag`, `SurfaceSignalSelfExclusion`, `CurrentVolumeEmissionSegmentState`.
- **Per process:** `GradedIndexDemand`, demand flags for curvature and shading signals, flags for alpha and mix materials.
- **Options:** `raster_sequence_type`, `time_indexed_motion_blur`, six `vcm_*` keys, `RISE_DISABLE_IOR_STACK_SEEDING`.
- **Viewport and agent modes inside the path tracer:** clay override, indirect only, separate direct image, single light.

## 3. Rays, hits and geometry

- The child of a `mix_material` is drawn during intersection. Store it in the hit.
- A CSG hit needs its operand and side, because the side flips the normal.
- A ray carries a minimum range, an exact-boundary flag and a flag to skip simulated points.
- New rays start at the hit point moved by an error bound along the normal, never by a fixed distance. If a ray hits the flat triangle it started on, trace again from just past it. Never do this for curved shapes: a ray inside a glass sphere must hit the same sphere again.
- Every mesh stays in local coordinates and its placement in the instance matrix. The world is shifted to the camera in FP64.
- Metal misses a surface about 2.5 times in a billion rays. Medium stacks, inside tests and CSG must recover from that.
- Glass on an open sheet casts rays from inside `Scatter` (`ResolveOpenSheetCrossing`), in 17 scenes, counting materials that an object names directly.
- `casts_shadows` is an instance mask, `receives_shadows` a shading flag. Each is set in 38 maintained scenes.
- Alpha draws depend on the order of crossings today. Key them by path, instance and primitive.
- Near clip also applies to connections from light paths to the camera.
- Path tracing draws a shutter time per sample. Rolling shutter shifts it per row and column. Lights, cameras and uniform colours can move within one exposure.

## 4. Lights

- A mesh emitter needs a full hit record at the sampled point, sometimes a probe ray, and an alpha draw. Light sampling must therefore be able to run the emitter's painter program.
- A light that picks itself is not drawn again and not renormalised.
- `hosek_wilkie_skylight` is Preetham's model, not Hosek and Wilkie's.
- VCM has no directional or ambient lights today. A scene lit only by them renders black.
- VCM clamps outlier throughput on purpose.

## 5. Media and fire

- There is no priority between nested media. The order of entry decides.
- RGB media use the largest channel to sample distance, but RGB fire uses the mean of the channels.
- Heterogeneous media are the same at all wavelengths. Their emission does not scale with density.
- The transmittance used for the weights is a deterministic integral, even where the estimate itself is random. Sampler and evaluator must use the same definition.
- Density from a painter is evaluated at every tracking step. Its upper bound is only checked at grid points today, so fine detail can exceed it.
- Fire keeps weights in log space. Densities fall below the FP32 range.

## 6. Formulas that must change for FP32

Self-intersection offsets, sphere and quadric roots, torus and Bézier roots, `GGX_D` (slope form; below a roughness of 1e-3 its value can be 14 % off at rare points, so value and density must use the same expression), the cone warp of rough dielectrics, the companion test for dispersion, squared densities in weights (use ratios), `expm1` and `log1p`, SDF normals and curvature, and all film sums.

Absolute steps such as `Advance(1e-8)` and `distance - 0.001` do nothing, or too much, in FP32. They become relative.

## 7. Data that already has a counter, and data that does not

Counters exist for material binding, shape, pose, spatial structure, light topology and per-geometry shape (`MaterialBindingEpoch`, `GlobalGeometryShapeEpoch`, `GlobalTransformPoseEpoch`, `GetSpatialStructureGeneration`, `GetLightTopologyGeneration`, `ShapeRevision`). Parameter values of materials, painters, media, cameras and lights have none. Until they do, those tables are rebuilt for every render.

**No combination of these identifies a shape over time.** Pointer, `ShapeRevision` and `GetItemSerial` together repeat after a rebuild of the scene, because memory is reused and the counters start again. In a test with 60 `let` edits, 145 to 175 of 180 lookups found a key that had belonged to another shape. Acceleration structures are cached under a number that is never given out twice.

## 8. Traps in the host code

- `*Prepared` rasterizer methods default to doing nothing. A new rasterizer that omits them renders nothing in animated scenes. `SetSampleCountOverride` returns false by default (previews of the agent use it), and `HonorsRegion` returns true even if regions are not built.
- `SupportsFireMediaTransport()` defaults to true.
- `Job`, `AgentSession`, `AutoRasterizer`, `SceneEditController`, `InteractivePelRasterizer` and the Blender bridge cast to concrete rasterizer classes. `AgentSession::ClassifyAgentRasterizerKind` has a fixed list.
- Every edit of a painter rebuilds the whole scene twice (`DeriveToJobIncremental` refuses them, then `RederiveCstDocumentFull_` runs a trial and the real pass), and so do edits of `let` values and any edit in scenes with `source` instances, variants or overrides. All managers and pointers are new afterwards.
- `Realize` builds deferred meshes when the caster attaches the scene, on one thread. The flat scene must do this itself, and only for shapes it does not have yet.
- Files with strict math and files with fast math can end up with each other's copy of an inline function. Kernel functions are therefore private to each file (`RC_FN`).
- Scenes built through the API have no text form, so the export must read objects, not chunks.
- The denoiser treats a cropped render as a whole image, so its edges differ from the full frame.
- `FrameStore` holds doubles in memory that is not page aligned.
- Fire bakes, the denoiser and the viewport each create their own Metal device or queue today.
- A process in a sandbox may see no Metal device at all. The fire solver has a report for that case (`DiscoveryFailure`).
- A new `.metal` file belongs in make's `SRCMETAL` and in the Xcode project ([where](KERNEL_BUILD.md), section 2). `BuildParityTest` checks it.
- A kernel header with the name of a system header (`Math.h`) breaks the app target. The build of the kernels refuses it.
- Many tests get independent repeats of a render from `std::srand` or `SobolSamplerTestHooks::ValueSalt`. The new core ignores both, so such a test would average equal images and look certain. They must use `seed`.
- Commit `a05b344df` of 2026-11-19 deleted 142 test files, among them the accuracy tests for thin film, coatings and grazing Fresnel. They are the right tests for moving those formulas.

## 9. Traps in Metal

- A buffer that is not resident reads as zero without an error. Test runs use `MTL_SHADER_VALIDATION=1`.
- A command buffer does not keep an intersection function table alive. Hold it until the work has finished.
- `x != x` is optimised away in fast and relaxed math. Use `isnan` or bit tests; `isnan` and `isinf` worked in all three math modes.
- Fast math is the compiler's default, and the Xcode project also sets `MTL_FAST_MATH = YES`. The mode is therefore written in the source (`#pragma METAL fp math_mode(...)`), which wins everywhere.
- Metal returns no warnings for a program that compiles at run time. Tests ask for them with `SetKernelWarningsAreErrors`.
- `atan2(0, 0)` is NaN with fast functions, where C++ returns 0.
- Compensated sums and double-FP32 need a strict-math pragma around them.
- 64-bit atomics offer only minimum and maximum, and M1 has none. Use two 32-bit additions with carry.
- A path that one SIMD group stores and another loads needs an acquire and a release fence with `mem_device`, not only `mem_threadgroup`.
- One function called as a shared binary slows down the whole kernel, even if it never runs. Final frames link everything in.
- No SIMD group or cell may wait for another without a limit. Only M6 guarantees progress.
- The picture is drawn by a fragment shader on its own queue. The same work as a compute job waits behind the renderer.

## 10. What today's renderer gets slightly wrong

The new renderer must not copy these. Where a scene shows the difference, the comparison uses the reference with the matching switch, or Mitsuba.

| Today | Effect | New renderer |
|---|---|---|
| Fewer than 10,000 `num_wavelengths` sample the lower end of each interval | Colours shift, by up to 4 % with 8 or 12 wavelengths in the ranges our scenes use | Samples the whole range |
| Subsurface walks end after 64 steps, volume paths at `max_volume_bounce` | No loss in the scenes we have; 7 to 21 % in clear, dense materials | Walks pause and resume |
| Four wavelengths: when the path becomes dispersive, the companions are dropped after the main wavelength has already steered the choice of lobe | Up to about 7 % in a constructed case. Derived from the code, not yet shown in a render | Light found earlier keeps its shared weight. After the drop the main wavelength continues with its own ratio |
| Shadow rays end 0.001 units before the light | Small contact shadows near lights | The light point moves by its own error bound |
| Paths above a throughput of 1e6 vanish, and every path ends at depth 128 | Very small | Counted and shown |
| VCM caps very bright light vertices: at 20 times the median in its first pass, by percentile in the later ones | Darker, less noisy caustics. Only the later cap has an option | Decided in phase 5 |
| Repeated stills use the same sample pattern | Averaging them gains little | `seed` |

## 11. Scenes that do not render as they are

Seen while loading all 468 maintained scenes with the library of 12 December. None of this has to do with the GPU.

- **Files that are not in the repository:** the models of the four `sponza_new*` scenes ([where they are](../LARGE_ASSETS.md)) and the mesh of `pr`.
- **Meant to fail:** `thinlens_retired_keys` tests that old camera parameters are rejected.
- **Broken:** `film_chunk` writes `color white` in an `omni_light`, which takes numbers.
- **Need something first:** `simulated_cloth_drape` needs its simulation cache.
- **Need the current code:** `campfire_dousing_v2` uses parameters newer than that library.
