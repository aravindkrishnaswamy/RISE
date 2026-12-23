# RISE on the GPU: migration plan

**Status:** approved by the owner on 2026-12-22, after three independent reviews (accuracy, GPU systems, migration). Phase 0 has started. Section 9 records the decisions.
**Read with:** [architecture](gpu/ARCHITECTURE.md), [measurements](gpu/MEASUREMENTS.md), [state of the art](gpu/STATE_OF_THE_ART.md), [porting checklist](gpu/PORTING_CHECKLIST.md).

## 1. In short

- **Goal.** RISE renders on the Mac's GPU with results as trustworthy as today's CPU renders. Tuned for M4 Max and later, correct from M1 on.
- **Approach.** A new render core, written once and compiled for GPU and CPU. The scene language, parser, editor, importers, simulations and output path stay.
- **Why not port the integrators.** They are FP64 C++ built from virtual classes. Apple GPUs have no FP64, and Metal's language rejects inheritance. Every renderer that made this move well rewrote its data model first.
- **What we know already.** Prototypes on this M5 Max render a matched scene 130 to 300 times faster than RISE does today. They have no textures and none of RISE's painters yet. Set up alike, RISE and the prototype pass a strict statistical image test, matte and with RISE's own glossy material: the means agree within 0.03 %, and no region of the image differs.

| Test scene: box, 1.25 M triangles, one lamp | RISE today, 18 CPU cores | GPU prototype |
|---|---:|---:|
| Matte materials | 2.4 to 2.6 million paths per second | 780 |
| RISE's GGX metal with diffuse base | 2.0 to 2.1 | 270 to 320 |
| 32 noise-heavy matte materials | not run | 295 |

- **The CPU gains too.** The same new source, built for the CPU in FP64, ran the matte scene at 13 million paths per second, about 5 times today's speed. Linux, Android and the accuracy reference use that build.
- **Scope.** Six phases after the groundwork. Of the 83 scenes outside the test folders, 11 run on the GPU after the first phase, 43 after the second, 79 after the fifth. The first phase mainly proves the method: most of its 136 scenes are tests.
- **Size.** About 35,000 to 45,000 new lines of code and 20,000 of tests. How much old code can leave depends on decision 1: about 80,000 lines, or 18,000 to 33,000.

## 2. How it will work

```
 .RISEscene, GUI, Blender, agent
            |
   scene objects (unchanged)            FP64, virtual classes
            |  Describe()
   flat render scene                    shared memory: records, meshes, textures, programs
        /          \
  Metal kernels    CPU build            one source, FP32 on the GPU, FP64 or FP32 on the CPU
        \          /
   film -> denoiser -> FrameStore       shared memory, no transfers
```

The main decisions, with the reason for each:

| # | Decision | Reason |
|---|---|---|
| 1 | **One kernel source** in the part of C++17 that Metal's language also accepts: plain structs, free functions, no inheritance. Built as Metal FP32, CPU FP32 and CPU FP64 | The FP64 build is the accuracy reference, runs in a normal debugger, and serves Linux and Android. Separate GPU ports drift apart; Pixar abandoned theirs for that reason |
| 2 | **Flat scene.** Every geometry, material, painter, light, medium and camera class describes itself into plain records. A class that cannot says so by name | Unsupported scenes go to the CPU renderer with a clear message. The GPU never approximates silently |
| 3 | **Cells.** Each thread group on the GPU owns about 1,000 paths and batches them by material in its own fast memory. Finished paths restart at once. There is no global queue. Scenes with only a few cheap materials run as one plain loop instead | With 8 to 250 materials, 1.5 to 1.9 times faster than queues. With a handful of cheap ones, the plain loop is about twice as fast as cells. The path code does not know its scheduler, so this can be changed later, and the size of a cell can follow the chip |
| 4 | **One integrator kernel calls small compiled material functions** through a table. The same table serves emitters, alpha and volume density | An edited material is ready in about 30 ms. For final frames everything is linked into the kernel, custom shapes too, because a single function left outside costs about a quarter of the speed. That took 0.3 s for 32 materials and 1.8 s for 250 with the prototype's small integrator. Pasting a larger integrator into each of 64 materials took 3 to 8 s |
| 5 | **Painters, expressions and normal modifiers become small programs** with one definition and two back ends: generated Metal code and a CPU interpreter. Numbers stay in buffers | Expressions ran about 60 to 110 times faster than today, not counting geometry signals such as `occlusion`, whose cost is still open. Changing a value never recompiles; changing a graph recompiles one program in about 25 ms |
| 6 | **Metal ray tracing for all geometry.** Meshes as triangles, analytic shapes, SDFs and CSG through custom functions. Metal returns only what was hit; RISE computes position and normals itself, and starts new rays with a proven error bound | 0.8 to 4 billion rays per second on meshes. Metal gives no accuracy promise. With the scene moved 1,000 units away, the usual fixed offset darkened a test image by 0.8 %; the error bound shows no bias there |
| 7 | **Our own ray tree as a fallback**, used by the CPU build and by the GPU if a macOS version breaks Metal's | There are open bugs in other renderers on exactly this hardware |
| 8 | **Counter-based random numbers** everywhere, with RISE's own Sobol sequence and a `seed` setting | Same seed, same image. Different seeds give independent images, which today's stills do not. It also makes GPU and CPU comparable path by path |
| 9 | **Whole-number film, one per block of samples.** Light is added in signed 64-bit fixed point, in CIE XYZ for spectral renders. Only finished blocks are shown, saved or used for decisions | The sum does not depend on order, so images repeat bit for bit with the same kernels on the same machine. Cost 0 to 5 %. A film that is read while paths are still under way is up to 3 % too dark, because short paths finish first |
| 10 | **Short passes that can be repeated.** Every ray and every march step counts towards the length of a pass. Paths and open blocks are copied twice a second, in 1 to 3 ms. A pass that fails is restored and repeated with half the work. After three failures the render stops and keeps what it has | macOS may stop GPU work at any time. Nothing is lost or counted twice, and a pass that was too long does not fail forever |
| 11 | **Volumes and subsurface walks pause and resume**, never end at a hard step limit. Where a density exceeds its assumed maximum, the path carries a signed weight | A limit would change the image: today's 64 steps lose up to 21 % of the light in a dense, clear material. The weight keeps the result exact where counting the error would not |
| 12 | **Unified memory.** The flat scene, the film and the denoiser's buffers are shared by CPU and GPU | No transfers. Today's scene objects keep their own FP64 data for editing, picking and simulation |
| 13 | **One Metal device service** with separate queues for renderer, picture, denoiser and fire solver | Today each opens its own, and nobody decides who goes first. On its own queue the picture is drawn in 1 ms during a render, on the renderer's queue in 40 to 60. The renderer pauses while the denoiser works, for 7 to 31 ms, because side by side the denoiser takes 7 times as long or more. During a fire bake it cuts its passes to 5 ms |
| 14 | **The viewport uses the same kernels.** Small complete frames while the camera moves, cells and finished blocks at rest. An edit starts a new copy of the scene records and drops the paths under way | What you see while editing is what the final render computes |
| 15 | **Formulas are moved, not rewritten.** Today's classes call the same shared headers. Each moved function must match the old one bit for bit before the old one goes | 4,900 lines of today's formulas compiled for Metal with 22 small edits. The layer between them (integrators, light sampling, media, ray handling) is written anew |

**Protection against new chips and systems.** A short check in the background, repeated for each new macOS version and GPU, compares math, sampling and ray hits with the CPU. If they disagree, RISE names the failing check and uses the CPU.

**Room to grow.** In the prototype, speed grew in step with the number of GPU cores, from 10 to 40. From the M6 on, Apple guarantees that waiting threads make progress, so cells may hand work to each other. The neural accelerators in M5 GPUs could make path guiding cheap: a small network ran 9.6 billion times per second. The design has room for both and needs neither.

**Memory.** A scene with 10 million triangles needs about 4.5 GB at 1080p and 7.5 GB at 4K, denoiser included (estimate). About 2 GB of that is today's CPU copy of the geometry, which later exists only when a CPU tool asks for it. RISE adds everything up before it starts and names what does not fit. 4K with denoiser on an 8 GB Mac is not a goal.

## 3. What "accurate" means here

| Level | Test | Limit |
|---|---|---|
| Function | Each kernel function against FP64 on random and extreme inputs | A bound written next to the function |
| Known answer | Each material: a white furnace stays white, light can travel both ways, probabilities add up to 1, samples follow their density | Independent of any code, old or new |
| Hit | Today's material and geometry classes evaluate the hits that the GPU wrote | The bounds of the functions involved |
| Path | GPU against the CPU FP64 build with the same random numbers. The FP64 build uses its own, far smaller ray offsets, so an error in the offsets cannot hide | Mean within 0.01 % at 99 % confidence. The share of paths that agree is recorded per scene and may not drop |
| Image | New core against a frozen copy of today's renderer: 16 independent renders on each side, denoiser and adaptive sampling off. First with the new core in FP64 on the CPU, then on the GPU | Mean within 0.3 % per channel at 99 % confidence. No block of 16 to 256 pixels differs statistically. If the noise is too high to tell, the answer is "unknown", not "passed" |
| Adaptive | Adaptive against fixed sampling | Mean within 0.3 %, also in the darkest tenth of the image |
| Outside | Mitsuba 3.9, where today's renderer has a known bias: four wavelengths, long subsurface walks, VCM | Same statistics as "Image" |
| Health | All scenes | No NaN or infinity, no leaks through closed meshes. Clamped, lost or overflowing paths are counted and shown |

- **Why a frozen copy.** Once old and new code share formulas, an error made while moving them appears on both sides. The reference is therefore built and tagged before the first formula moves.
- **Two changes to the picture come before that.** Texture lookup and, if you agree to the measured differences, glass on open sheets (section 6) change in today's renderer first, each with pictures before and after. CPU and GPU then agree from the first day, and a scene does not change its look when it falls back to the CPU.
- **A standing test against drift.** From package 1.4 on, one test renders about 20 tiny scenes with the frozen program, the new core on the CPU and the GPU. Every change to rendering code must pass it, because the automatic builds never run on a Mac.
- **The image test itself was tested.** My first version, made of tiles and a table of limits, rejected a correct renderer and overlooked an error of 2 % in the darkest tenth of the image in 19 of 20 trials. The version above found every planted error in 20 of 20 trials and raised one false alarm in 20. A failing scene is therefore rendered again before it counts.
- **The GPU image is not identical to today's grain by grain.** It converges to the same picture with different noise. On the same Mac and macOS version, with the same seed, a final render repeats exactly.

## 4. Phases

Each phase ends with working scenes, a passed accuracy and speed gate, and a review. The table counts scenes that need nothing beyond the phases so far. For phase 1 every parameter and every function in an expression was checked. For the later phases the numbers are upper bounds, because only features and the most important parameters were.

| Phase | Content | Scenes outside the test folders, of 83 | All scenes, of 468 |
|---|---|---:|---:|
| 0 Groundwork | Metal build rules, device service, shared math and sampling, comparison tools, seeds, reference images, denoiser update, faster edits | 0 | 0 |
| 1 First complete path | Path tracer in RGB: meshes, analytic shapes, instances; matte, GGX, PBR, mirror, clear and slightly blurred glass; textures, painters, expressions, relief; all lights and environments, shadow switches; film, denoiser, cancel and progress | 11 | 136 |
| 2 Remaining RGB surfaces, then the viewport | Coats, thin film, fabric, thin sheets, mix, alpha; SDF, CSG, patches; other cameras; geometry signals in expressions; simulated cloth and liquid. Then the GPU viewport with live edits | 43 | 212 |
| 3 Media, fire, spectral | Fog and smoke, fire emission sampling, one-wavelength and four-wavelength rendering | 55 | 301 |
| 4 Subsurface, hair, rough glass, motion | Random-walk and diffusion subsurface, hair and fur, rough dielectrics, motion blur, rolling shutter, particles | 63 | 332 |
| 5 Bidirectional | VCM. BDPT as VCM without merging | 79 | 436 |
| 6 Finish | Caustic solver, if still wanted. Old renderer removed as far as you agree | up to 81 | up to 461 |

Of the 7 scenes in `Showcase`, 5 run after phase 2, `hearth` after phase 3 and `campfire_dousing_v2` after phase 4. Five of the 11 scenes of phase 1 need files that are not in the repository: the four Sponza scenes ([where they are](LARGE_ASSETS.md)) and `pr`, whose mesh is missing. Twelve scenes switch on path guiding. They render without it, with more noise but the same converged picture.

Phase 1 is deliberately wide and thin. It contains every risky mechanism once: generated programs, the three builds, the scheduler, the film and the denoiser. Its order never leaves two unknowns at the same time: first the new renderer against the old one on the CPU, then the GPU against the new renderer. It ends with three throwaway trials: a volume walk and a light-tracing pass, to prove that the path layout can carry phases 3 and 5, and `proximity` in `shelf_bunny`, because no expression I measured contained a geometry signal.

**When we stop.** There are two exits.
- **After package 1.4**, before the GPU renderer is built: if more than a tenth of the phase 1 scenes fail the image test for reasons nobody can name.
- **At the end of phase 1**: if a scene of the exit test runs less than 20 times faster, or the accuracy gates cannot be met. Scenes with constant colours would make that test too easy, so it has 15 scenes: the eight of the 20 standard scenes that phase 1 covers, five with procedural surfaces (`oxidized_copper`, `receding_pier`, `glint_flakes`, `sombrero`, `relief_crackle_glaze`), and `plank_closeup` and `cyberpunk_city`, cut down to what phase 1 supports, because these two are slow today.

After a stop, the GPU part leaves the tree and stays under a tag. Repeatable renders, the comparison tool, the shared formulas, the faster edits and the repaired denoiser remain. Whether the new path tracer is worth finishing for the CPU alone is decided then, by the owner.

Two ideas measured well and get a fair trial where they matter. Phase 2 compares marching a distance field with hitting its mesh first and confirming the hit exactly (2 to 5 times faster). Marching alone was only 13 to 20 times faster than today, so scenes full of distance fields need the second way to reach the target. Phase 4 compares hardware motion blur with 16 frozen moments per pass (7 to 15 times faster).

**Work packages of phases 0 and 1**

| | Package | Done when |
|---|---|---|
| 0.1 | Denoiser 2.4.1 to 2.5.1. 2.4.1 spoils the top rows of the image on M5 Max, in 169 of 404 denoised scenes; its successor lists a fix | GPU and CPU denoiser agree at every image size the scenes use; denoiser tests pass |
| 0.2 | Three parts: (a) `seed` for all renders; (b) HDR comparison tool with its own tests; (c) the tests that repeat a render use `seed` | Same seed gives the same file, different seeds independent noise. The tool finds planted errors and stays quiet on equal images |
| 0.3 | First the picture changes in today's renderer (texture lookup; glass on open sheets as far as you agree). Then the frozen copy, with switches for the other intended changes; reference images of the 27 acceptance scenes | Pictures before and after for each change. Tagged commit, stored program, 16 renders per scene, list of its known biases |
| 0.4 | `.metal` files in make and Xcode, kernels embedded in the library | Clean builds without warnings, also for programs compiled at run time. The kernels compile for every Mac GPU from M1 to M6. The test of the build lists covers them. Android still builds |
| 0.5 | Device service: queues, bounded passes, memory budget, error handling, capture, start-up check | With injected failures a pass is repeated and the image is unchanged. The picture is drawn within 5 ms during a render |
| 0.6 | Shared math, sampling and random numbers in three builds | Fuzz tests within their written bounds |
| 0.7 | Faster edits: whatever is built from a description that did not change is kept. Meshes, bounds of fog and distance fields, brightness of emitters, light tables, textures. Needs no GPU and helps today's app at once; at the latest before the viewport of phase 2 | A colour edit costs less than 50 ms before rendering starts in `cyberpunk_city`, `bench_pt_bigmesh` and `enamel_watch`. The scene equals a freshly loaded one |
| 1.1 | Flat scene and `Describe` on the phase 1 classes | Each record matches its object on fuzzed queries. A test lists every class without a description against a written list of accepted gaps |
| 1.2 | Formulas of materials, lights and noise moved into shared headers | Old and new agree bit for bit on fuzzed inputs. Accuracy tests that were deleted in November return for the families that move. The Metal build meets its bounds |
| 1.3 | Painter programs: expressions, textures, normal and relief modifiers | Each painter matches today's painter on fuzzed inputs |
| 1.4 | The new path tracer on the CPU in FP64: lights, light tree, environment, film, filter. The standing test against drift | Image test against the frozen renderer. No GPU and no FP32 involved yet. **First exit** |
| 1.5 | Acceleration structures and hit reconstruction in Metal | Millions of rays agree with the CPU tracer, including edges and far coordinates |
| 1.6 | The same path tracer on the GPU: cells, exact film, guides for the denoiser | Path test against 1.4. The scheduler is measured again with real materials and the real size of a path. Every build prints registers and stack memory per chip |
| 1.7 | `render_device cpu, gpu, auto` in CLI, GUI, agent and Blender, with the reason when it falls back. One choice per document or animation, stored in the image file. Tests use the CPU unless they ask for the GPU | Existing scenes render unchanged on the CPU |
| 1.8 | The exit test with its 15 scenes: accuracy, speed, compile time, fault tests; the three trials | Report to the owner. **Second exit** |

## 5. Speed targets

To be measured on this M5 Max against today's CPU renderer: equal samples, mains power, High Power mode, after five minutes of load.

| | Target |
|---|---|
| Acceptance scenes of a phase, median | at least 50 times faster |
| The slowest of them | at least 20 times faster. Dense hair about 10 times, because overlapping strands are slow in hardware too |
| First pixel after opening a scene with 64 materials | under 2 s, plus the scene's own preparation. That takes less than 0.12 s in nine scenes out of ten and more than 2 s in 7 of 459. Once longer after a macOS update, when all kernels are compiled again |
| Material edit to updated viewport | under 100 ms. Today a colour edit rebuilds the whole scene twice, a trial run and then the real one. That takes 2 to 25 ms in most scenes, but 355 ms in `enamel_watch`, 560 in `bench_pt_bigmesh` and 650 in `cyberpunk_city`. Package 0.7 removes most of it |
| Viewport while the camera moves | 30 pictures per second on an M4 Max, at half resolution if needed |

These are targets, not promises. Real scenes have costlier lighting and materials than the prototypes. Small previews gain less, because loading the scene and preparing the kernels takes time either way. Every phase reports its measured numbers next to them.

Other Macs, scaled by Blender's public scores: an M4 Max should reach about 70 % of these speeds, an M1 Max about 13 %, an M5 Ultra about 190 %. On M1 and M2 the plan promises correct images. Their speed stays unknown until one of them runs a test.

## 6. What changes for scenes

| Change | Why | Scenes |
|---|---|---|
| Noise pattern differs; a scene can fix its `seed` | New random numbers | all |
| Glass on open sheets: which medium lies behind the sheet follows from its orientation and from what the path has crossed | Today RISE sends extra rays through the whole scene to find out. That rule grew out of five entries of the debt ledger (DL-345 to DL-626). So package 0.3 measures first where the simpler rule changes a picture, and you decide | 17, of which 11 test the caustic solver |
| Texture lookup moves by one texel, to the usual convention | Matches other software and Metal | textured scenes, slightly |
| Four-wavelength and subsurface rendering no longer split a path | Same result, more noise per path but cheaper paths | 14 and 19 |
| Spectral scenes sample all wavelengths instead of 8 to 64 fixed ones | Fixed wavelengths shift colours, by up to 4 % with 8 or 12 of them and by less than 1 % from 16 on | 52, visibly the 32 with 8 or 12 |
| Per-object `shader` settings go | The path tracer uses them only for light that enters or leaves subsurface materials | 17, of which 10 already ignore them |
| Meshes with alpha and mix materials draw per crossing, not in a fixed order | The GPU has no fixed order | 9 |
| Path guiding is accepted and ignored | It lowers noise and does not change the converged picture | 12 |

These two (texture lookup, glass on open sheets) change in today's renderer already in package 0.3. Every scene edit is part of the package that needs it and is listed in its commit.

## 7. What stays on the CPU

- HyLIoS, BioSpec and tissue skin, and the radiometric rasterizer: 4 scenes, FP64 by design. Today they run on the old path tracer. If you choose to replace it (decision 1), phase 6 moves them to the CPU build of the new core.
- The four frozen rasterizers and shader-op chains, for as long as you want to keep them.
- Graded-index media (2 test scenes), until someone needs them.
- Linux and Android, through the CPU build of the new core.

## 8. Risks

| Risk | Answer |
|---|---|
| Compile times grow out of control, as in Blender | Decision 4; a compile-time test in every phase |
| Metal ray tracing bugs, new macOS versions | Start-up check, own ray tree, a ray-by-ray comparison test |
| FP32 fails in a corner: nested glass, CSG, huge scenes | Path comparison against FP64 finds it early; listed formulas change; coordinates relative to the camera |
| The old and new renderer drift apart | The old code of an area freezes when the phase that ports it starts (decision 6). The standing test runs with every change to rendering code |
| Hidden rules in the old code are missed | [Porting checklist](gpu/PORTING_CHECKLIST.md): one test per item |
| Only one Mac to test on | Correctness is checked by the start-up test everywhere. Kernels compile for every GPU from M1 to M6 in each build. Speed on M1 to M4 stays an estimate until someone runs it |
| The project is too large to finish | Every phase from the second on is useful alone, and two exits come before it. The CPU renderer keeps working throughout. The table in section 10 warns early |

## 9. Decisions

Made by the owner on 2026-12-22.

| # | Question | Decided |
|---|---|---|
| 1 | What happens to today's renderer once the new core matches it? **Replace it:** the frozen rasterizers go, HyLIoS, BioSpec and the radiometric rasterizer move to the CPU build of the new core, and about 80,000 lines leave. **Keep it for those tools:** 18,000 to 33,000 lines leave, and two renderers stay for good | Replace it. Until then it is the reference. Nothing is removed before you lift the hold of October 2026 |
| 2 | Which light transport methods must the GPU have? | Path tracing and VCM. BDPT scenes run through these two. Path guiding is ignored, the caustic solver is decided in phase 6, on measurements |
| 3 | Is "the same converged picture, with different noise" accurate enough? | Yes, within the limits of section 3 |
| 4 | How does the work reach `master`? | One branch per package, merged locally when its gate passes. Nothing is pushed without you |
| 5 | What comes right after phase 1? | The remaining surfaces and the viewport. After two phases that gives 43 of the 83 scenes outside the test folders. Fire and smoke first would give 13, and its ten fire scenes are all tests. `hearth` needs phases 1 to 3 in any order, `campfire_dousing_v2` 1 to 4 |
| 6 | When do new rendering features in the old code pause? | Area by area, when the phase that ports the area starts. Work on fire and smoke can go on until phase 3, and the port takes over its final state. Bug fixes always go into both |
| 7 | Which other Macs can run a test? | An M1 or M2 and an M4. That settles the largest unknown in this plan |
| 8 | May I download the denoiser update for package 0.1? | Yes: `oidn-2.5.1.arm64.macos.tar.gz`, 51 MB, from the RenderKit project on GitHub. Without it, RISE would enlarge the image to a safe size before denoising |

Three smaller questions wait until there is something to look at: the simpler rule for glass on open sheets (package 0.3), whether the studio-lit material preview of today's viewport stays next to the new one (phase 2), and how VCM treats very bright light (phase 5).

## 10. How the work runs

- One branch per work package, merged when its gate passes. The CPU stays the default until phase 2 passes. From then on the default is `auto`, which takes the GPU for every scene it fully supports.
- One implementer, one reviewer, targeted tests. Only serious findings block.
- Every phase ends with a short report: scenes covered, accuracy, speed, compile time, open deviations.
- **Time.** Typing the code is the small part, one to two hours of my output in total. Builds, tests, reviews and corrections take most of the time. The nearest earlier work here, the Metal fire solver, ran from 18 August to 16 December 2026 with 132 commits to its main file. Phase 0 will show the pace, and the plan gets dates after it.
- **Early warning.** After every package this table is updated:

| Number | Alarm |
|---|---|
| Scenes outside the test folders that run without an edit, against the plan | below 80 % |
| The three most common reasons for falling back to the CPU | a reason that no phase covers |
| Failed image tests without a known cause | more than 2 open |
| Commits that repair the new core, against commits that extend it | more than 2 to 1 over two packages |
| Compile time, registers and stack memory per chip | up by a quarter in one package |
