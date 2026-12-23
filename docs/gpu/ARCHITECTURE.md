# The new render core: architecture

**Status:** design of 2026-12-22 for phases 0 and 1, with the hooks that later phases need. Implemented so far: the build of the kernels ([KERNEL_BUILD.md](KERNEL_BUILD.md)).
**Read with:** [plan](../GPU_MIGRATION_PLAN.md) (what and why), [porting checklist](PORTING_CHECKLIST.md) (rules that must not get lost), [measurements](MEASUREMENTS.md) (evidence).
**Changing it:** a package may deviate where the code proves this document wrong. It then changes this document in the same commit and says why.

## 1. Layers

```
src/Library/RenderCore/
  kernel/    shared headers: math, random numbers, film, camera, closures, lights, hit, path step
  scene/     host: flat records, builder, Describe helpers, snapshots
  program/   host: painter programs, Metal code generator, CPU interpreter
  cpu/       host: ray tree, drivers that run the path step on CPU threads
  metal/     embedded kernel library, device service, acceleration structures, pipelines, kernel entry points
  host/      rasterizer class, choice of device, film to FrameStore, progress and cancel
```

- `kernel/` knows nothing about threads, queues, schedulers or files. It is the only folder that Metal and C++ both compile.
- `scene/` and `program/` compile on every platform. `metal/` exists on macOS only, with a stub elsewhere.
- Nothing in `kernel/` includes a header from outside `kernel/`. Formulas that today's classes need move here, and those classes include them.

## 2. One source, three builds

| Build | `Real` | Used for |
|---|---|---|
| Metal, language version 4.1 | `float` | rendering on the GPU |
| C++, FP64 | `double` | reference in tests; the CPU renderer |
| C++, FP32 | `float` | tests that separate rounding from compiler and hardware |

- Allowed: plain structs, free functions, templates, `if constexpr`, operators, references. Not allowed: base classes, virtual functions, `double` by name, `thread_local`, static data inside functions, `new`, recursion.
- Each build lives in its own namespace (`rcm`, `rc64`, `rc32`), set by one macro. With a shared name the linker keeps one copy, and in our test one build then returned 0 for a value of 3.5.
- Every kernel function is declared with `RC_FN`, which means `static inline`. RISE compiles some files with fast math and the simulation files with strict math. Without private copies, a strict file that used a shared header got the fast version, or the other way round, depending on the link order. Types are shared between files, so structs have no member functions that calculate. Operators are free functions too.
- Relaxed math with precise functions on the GPU. The shared platform header sets the math mode with `#pragma METAL fp math_mode(relaxed)`. In our test this beat every compiler option, in offline and in run-time compiles. The pragma does not cover the choice of functions, so the header calls `metal::precise::sin` and the others by name. A block that relies on exact rounding switches to `safe` with the same pragma. C++ builds follow the project's flags.
- Every function that loses digits in FP32 has its bound written in the header, and a test that enforces it.

## 3. The flat scene

**Builder.** Every class that a scene can contain gets `Describe(FlatSceneBuilder&) const`: geometry, CSG object, material, painter, modifier, light, medium, camera, pixel filter, and the smaller parts (functions, environment maps, UV generators, image and volume accessors, phase functions, diffusion profiles). It returns a handle, or `Unsupported("reason")`. The default body returns `Unsupported` with the class name; a pure virtual one would break 96 test classes in 39 files. One test lists every library class that still uses the default against a written list of accepted gaps, so a new class cannot be forgotten. One unsupported object sends the whole render to the CPU renderer, and the log lists every reason, not only the first.

**Records.** Plain structs, 16-byte aligned, 32-bit handles, 0 means "none". No pointers. Tables:

| Table | Content |
|---|---|
| Instances | placement (3 x 4, both directions, FP32), geometry, program, medium inside, mask, flags |
| Geometries | kind, ranges into vertex, index and normal buffers, or parameters of a function shape |
| Materials | program, offset of its parameters, cost class, flags: emits, has alpha, is a medium boundary |
| Lights | kind, parameters, power; alias table and light tree |
| Textures | offset, size, format, wrap, colour meaning |
| Parameters | one block of numbers per program use |

**Coordinates.** Transforms are composed in FP64 on the host. The world is then shifted so that its origin lies near the camera. The shift snaps to a coarse grid, so that ordinary camera moves change only the camera record. Meshes stay in their own coordinates.

**Snapshots.** A render works on an immutable snapshot. An edit builds the changed tables anew and swaps the snapshot. The old one lives until the last pass that uses it has finished.

**Reuse.** Small tables are rebuilt for every render. Acceleration structures are reused by a shape number that is unique for the whole process and never given out twice. That is safe, but an edit that rebuilds the scene also rebuilds every shape. Package 0.7 therefore adds a content key: a hash of the chunk's resolved parameters, of everything it refers to, and of the size and date of its files. A rebuilt scene then takes over the finished part instead of making it again. The key covers everything that is costly to derive: meshes, bounds of fog and distance fields, brightness of emitters, light and environment tables, decoded textures, programs. The trial run that checks an edit uses the same store. All this helps today's renderer too. Today's combination of pointer, revision and serial number is not safe: in a test with 60 edits that rebuild the scene, 145 to 175 of 180 lookups found a key that had already been used for another shape.

## 4. Programs

A program is a small function without side effects, generated from a painter graph. There are five kinds: surface, emission at a sampled light point, alpha, density, and shape.

- **One definition.** Painter classes write a typed list of operations. Types keep reflectance, radiance and physical numbers apart, because they are converted to wavelengths differently. The Metal generator and the CPU interpreter read the same list.
- **Identity.** The hash of the structure. Numbers are parameters in a buffer, so moving a slider never compiles anything.
- **Compiled at run time against the kernel headers that RISE contains as text**, with the same language version and math as the kernels of the build. In tests a warning is an error. How: [KERNEL_BUILD.md](KERNEL_BUILD.md), section 4.
- **A surface program returns a closure record**: normal, frame, a bit set of lobes and their parameters. At most 256 bytes, usually 128. Everything that depends only on the hit is resolved here, once: textures, energy tables, wavelength conversion.
- **Shared code works on closures**: value and density for a pair of directions, sample one lobe. Two densities on purpose: the chosen lobe's for the throughput, all lobes' for the weights.
- **Cheap programs are merged.** The generator counts operations. All programs below a threshold become one function with a `switch`, which counts as one program for the scheduler.
- **Geometry signals** (phase 2, 18 scenes). Curvature comes from the hit. Occlusion, thickness and convexity of meshes are computed per vertex on the host before the render, those of SDFs from the field inside the program. `proximity` and `interior` ask our own tree for the closest surface, because Metal has no such query. `osl_ao` casts its rays inside the program. Programs with such queries always count as heavy. Their speed is unknown; `proximity` is tried out at the end of phase 1.
- **Two ways to link, never mixed in one picture.** While editing: separate binaries, ready in about 30 ms. For final frames: everything linked into the kernel, custom shapes included. A shape or alpha function that the scene does not use is left out.

## 5. The path step

`step(Path&, Scene, Closure)` handles one hit: emission, light sample with its shadow ray, choice of lobe, throughput, roulette, next ray. The order of the rules is fixed by section 1 of the checklist. The function does not know what scheduled it.

- **State**, at most 160 bytes for RGB: ray origin and direction, throughput, collected light, last density, random key, pixel and block, bounce counters and flags, pending hit, four nested media, time. Four wavelengths may use 190, spectral fire with a paused walk about 310.
- **Long loops do not belong in the step.** Volume tracking, subsurface walks and shadow rays through many surfaces are programs of their own, with a limited number of steps per turn. The path keeps its place and continues. Splitting a turn never changes the probabilities.
- **Counters**, always on: values that are not finite, clamped values, nested-media overflow, paths ended by the depth limit, density above its bound, retraces. The render log shows every counter that is not zero.

## 6. Scheduling

| Scheduler | When |
|---|---|
| Plain loop: one kernel, finished paths restart | every program is cheap; also small complete frames while the camera moves |
| Cells | all other cases |
| Queues in main memory | not built; the fallback if cells fail on real scenes at the end of phase 1 |

**Cells.** One thread group owns a fixed set of paths. Bitmaps and counters in its own fast memory say which path waits for which program (program number modulo 64). A SIMD group takes up to 32 paths of the fullest group with an atomic operation, runs them, keeps the batch while at least 24 stay with the same program, and otherwise puts them back.

- No SIMD group waits for another without a limit. If nothing is found after a bounded number of tries, it leaves.
- Path state moves between SIMD groups only behind fences on device memory.
- Threads per group, paths per cell and cells per core depend on the GPU family and are asked from the pipeline at run time. Starting point on M3 and later: 512 threads, 1,024 paths, 8 cells per core. Smaller on M1 and M2.
- The choice depends on the scene only, never on measured time. The two kernels round differently, so a choice by time could give the same seed another picture.
- Camera samples are handed out per SIMD group, not per thread.

## 7. Film

- **Numbers.** Signed 64-bit fixed point from two 32-bit atomics with carry, rounded to nearest. One power-of-two scale per render, chosen from the brightest emitter. Values that do not fit are counted. Spectral renders add CIE XYZ, RGB renders linear Rec. 709.
- **Blocks.** Samples are grouped into blocks, normally 8 per pixel. Each block has its own film of 32 bytes per pixel. A block is complete when its count of finished paths is full. Usually two or three are open at once.
- **Only complete blocks count.** The host adds them to a master film in FP64. Display, denoiser, files, adaptive sampling and "stop after n seconds" read the master.
- **Pixel filter** by moving the sample position (importance sampling), with signed weights for filters with negative lobes. Splats from light paths use the same kernel.
- **Guides for the denoiser** (albedo, normal, depth) come from the first blocks.
- **Adaptive sampling.** A pilot of 32 samples only decides how many samples each pixel and its neighbours get. The numbers are then fixed. Deciding from the running result darkens the picture, by 1 to 3.6 % in our test.

## 8. Random numbers

- Every number is a function of seed, pixel, sample and dimension. Nothing is drawn from a sequence with hidden state.
- Fixed decisions use RISE's Sobol sequence with Owen scrambling. Loops without a known end use a keyed hash stream.
- One table in the header assigns dimensions: camera, then per bounce light choice, light point, lobe, direction, roulette. Two decisions never share one.
- `seed` is a scene parameter with a fixed default.

## 9. Rays and hits

- **Metal reports** instance, primitive, barycentrics and distance. Position, normals, texture coordinates and footprints are computed from the mesh in object space.
- **Meshes, boxes, flat quads and everything that is tessellated today** are triangles. Spheres, cylinders, ellipsoids, discs, tori and SDFs are functions inside bounding boxes, one per kind. Infinite planes are tested in the path step.
- **Leaving a surface.** The new origin moves along the normal by the error bound of that hit. If the ray still meets the flat triangle it started on, it continues from just past it. Shadow rays aim at the light point moved by its own bound. Code: `.claude/gpu-prototypes/far3/kern.h`.
- **Masks** carry visibility to the camera, to shadows and to other rays.
- **Missed surfaces happen**, about 2.5 times in a billion rays. Inside and outside follow from the direction of each crossing and are never toggled blindly.
- **Glass on open sheets.** Which medium lies behind the sheet follows from what the path has crossed and from the sheet's orientation, without extra rays. Package 0.3 measures where this differs from today's rule. Scenes whose difference the owner does not accept go to the CPU.
- **The own tree** (`cpu/`) serves the CPU build, closest-point queries and, compiled for Metal, as the fallback when the start-up check rejects Metal's ray tracing.

## 10. Device service

- One device. Separate queues for renderer, picture, denoiser and simulations, ordered by shared events. The picture is drawn by a fragment shader; as a compute job it would wait behind the renderer.
- Passes have a budget that counts every ray and march step. The first pass after a change is small, then the budget follows the measured time: 10 to 30 ms with a window open, 100 to 250 ms without, 5 ms during a simulation.
- Renderer and denoiser take turns. The renderer submits nothing while the denoiser works (7 to 31 ms). Side by side, each of the denoiser's many small jobs waits for a pass.
- Twice a second, paths, counters and open blocks are copied. A failed pass restores the copy and repeats with half the budget. Passes already under way behind it see that their predecessor is missing and do nothing.
- Memory is added up before it is allocated. What does not fit is named, with its size.
- Every buffer belongs to a residency set, and the service keeps function tables alive until the work has finished.
- The start-up check runs in the background once per macOS build, GPU and kernel version. Its result is stored in the user's cache folder.

## 11. How it joins RISE

- `render_device auto | gpu | cpu`, as a global option, a CLI flag and a setting in the app. `auto` picks the GPU if every feature is supported and the start-up check has passed. The choice is made once per document and once per animation, with its reason in the log and in the image file. Otherwise the picture could change its noise in the middle, for example when an unsupported object appears at frame 30. `gpu` fails loudly instead of falling back. Tests use `cpu` unless they ask for the GPU, because the test runner starts one process per core.
- The new renderer enters through one class derived from `Rasterizer` that overrides scene, animation, their `*Prepared` variants, `SetSampleCountOverride` and `HonorsRegion`. The inherited versions of these do nothing or claim too much. Scene files keep their rasterizer chunks. `pathtracing_pel_rasterizer` picks the core by device.
- The places that cast to concrete rasterizer classes are listed in the checklist. Package 1.7 replaces the casts it needs with questions to the interface.
- Progress and cancel keep today's callback. Cancel takes effect within one pass.
- Today's integrators, their caster and their ray tree are not touched, apart from formulas that move into shared headers.

## 12. Rejected, with the reason

| Idea | Reason |
|---|---|
| Hit on the GPU, shading on the CPU | Shading is the larger cost in RISE's slow scenes. Kept as a test only: today's classes check the hits the GPU wrote |
| One kernel per material | Compile time grows with the integrator, 3 to 8 s for 64 materials |
| An interpreter for materials on the GPU | A third to a half of the speed. Compiling takes 30 ms |
| Splitting a frame between CPU and GPU | Gains about 1 % |
| Slang, Dr.Jit, Luisa, Vulkan, WebGPU | See [state of the art](STATE_OF_THE_ART.md), section 5 |
| A fixed distance to leave surfaces | Light leaks or dark images far from the origin |
| Choosing the scheduler by a speed test at run time | The same seed would no longer give the same picture, bit for bit |
