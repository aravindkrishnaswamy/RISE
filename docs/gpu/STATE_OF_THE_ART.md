# GPU rendering on Apple hardware: state of the art

**Lifecycle:** evidence snapshot, researched 2026-12-22. It is not updated.
**Used by:** [../GPU_MIGRATION_PLAN.md](../GPU_MIGRATION_PLAN.md). Our own numbers are in [MEASUREMENTS.md](MEASUREMENTS.md).

Each section ends with what it means for RISE. Statements without a link are our own measurements or conclusions and say so.

## 1. How other renderers moved to the GPU

| Renderer | What they did | What they left out or regretted |
|---|---|---|
| Cycles (Blender) | [Rewrote the whole architecture first](https://code.blender.org/2021/04/cycles-x/) ("Cycles X", 2021), then added Metal with Apple's help in 3.1. One kernel source for CPU, CUDA, HIP, oneAPI and Metal, [in a C++ subset](https://projects.blender.org/blender/blender-developer-docs/src/branch/main/docs/features/cycles/kernel_language.md) without recursion, virtual functions or doubles | Dropped OpenCL and branched path tracing. No BDPT or VCM; path guiding is [CPU only](https://raw.githubusercontent.com/blender/blender/main/intern/cycles/kernel/features.h) |
| RenderMan XPU (Pixar) | [New renderer beside the old one](https://research.pixar.com/docs/2025.HPG.CFKGRSFJBRNSS.pdf), one source for CPU and GPU, wavefront, compact data built on the CPU | No BDPT, VCM or manifold walks at publication. Earlier simplified GPU shaders "got out of sync" and died. "A dedicated team over many years" |
| pbrt-v4 | [Same C++ classes for CPU and GPU](https://pbr-book.org/4ed/Wavefront_Rendering_on_GPUs), tagged pointers instead of virtual calls, queues per material type | The GPU version has only the volumetric path tracer. No Metal |
| Karma XPU, Arnold GPU | Added a GPU mode to a CPU renderer | Both document missing features or different output next to their CPU mode ([Karma](https://www.sidefx.com/docs/houdini/solaris/karma_xpu.html)). NVIDIA only |
| MoonRay | [Metal code since 2024](https://github.com/dreamworksanimation/moonray) in which the GPU finds the hits and the CPU shades | Shading stays at CPU speed |
| Redshift, Octane X, V-Ray | Ported to Metal | Long lists of Metal-only fixes: precision artefacts, crashes, slow start, compile memory ([Redshift notes](https://help.maxon.net/r3d/maya/en-us/Content/html/Release+Notes+Latest.html)) |
| Mitsuba 3.9 (June 2026) | [Metal backend](https://mitsuba.readthedocs.io/en/latest/release_notes.html) through a tracing just-in-time compiler | FP32 only on Metal |

**For RISE:**

1. Everyone who succeeded changed the data model first: flat arrays, integer handles, no virtual calls. Nobody moved an object graph as it was.
2. One kernel source for CPU and GPU is the norm. Separate, simplified GPU shaders drifted away and were abandoned.
3. BDPT, VCM, manifold sampling and guiding come last or never. RISE would go further than any published Metal renderer.
4. Keep an independent CPU renderer as the reference until the new one has earned trust.

## 2. Apple GPU generations

| Chip | Metal family | GPU cores (largest) | Memory bandwidth (largest) | Ray tracing |
|---|---|---:|---:|---|
| M1 | Apple7 | 32 (Ultra 64) | 410 (819) GB/s | in shader code |
| M2 | Apple8 | 38 (Ultra 76) | 410 (819) GB/s | in shader code |
| M3 | Apple9 | 40 (Ultra 80) | 410 (819) GB/s | hardware, first generation |
| M4 | Apple9 | 40 | 546 GB/s | hardware, "2x" M3 |
| M5 | Apple10 | 40 (Ultra 80) | 614 GB/s (1.2 TB/s) | hardware, instance transforms included |
| M6 | Apple11 | 12 so far | 170 GB/s | hardware; first with forward-progress guarantees |

Sources: [feature tables](https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf), [M5 Pro and Max](https://www.apple.com/newsroom/2026/03/apple-debuts-m5-pro-and-m5-max-to-supercharge-the-most-demanding-pro-workflows/), [M6 and M5 Ultra](https://www.apple.com/newsroom/2026/08/apple-introduces-m6-and-m5-ultra-for-a-big-leap-in-performance-and-ai-compute/). There is no M4 Ultra.

Median [Blender Open Data](https://opendata.blender.org/benchmarks/query/?compute_type=METAL&group_by=device_name&blender_version=5.2.0) scores for Cycles 5.2 on Metal, a fair proxy for path tracing:

| M1 | M1 Max | M2 Max | M3 Max | M4 Max | M5 Max | M3 Ultra | M5 Ultra |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 268 | 1,083 | 1,746 | 4,555 | 5,867 | 8,141 | 8,603 | 15,326 |

- The big step is M2 to M3 (2.6x): [hardware ray tracing and dynamic register allocation](https://developer.apple.com/videos/play/tech-talks/111375/).
- M5 Max to M5 Ultra scales 1.9x with twice the cores.
- By this proxy an M1 Max is about 7.5x slower than the M5 Max we measure on, and an M4 Max about 1.4x slower.
- macOS 27 [runs on every M1 Mac](https://support.apple.com/en-ae/127255). RISE's Xcode project already requires it, and Metal 4 with it.

**For RISE:** one design serves M1 to M6. Hardware features must be optional: M1 and M2 trace rays in shader code, and nothing may rely on one thread group waiting for another before M6.

## 3. Megakernel or wavefront

- [Laine, Karras and Aila](https://research.nvidia.com/sites/default/files/publications/laine2013hpg_paper.pdf) (2013) showed that splitting a path tracer into small kernels with queues wins, and wins more with costlier materials.
- On an M1 Max, [LuisaRender](https://www.cs.ucr.edu/~ygu/papers/SIGASIA22/LuisaRender.pdf) found wavefront about twice as fast as one big kernel.
- Our M5 Max disagrees for simple scenes, where one big kernel is 2.3 times faster than a wavefront that also restarts finished paths, and agrees for heavy materials, where it is about 2.3 times slower.
- Metal has [no call to regroup rays](https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf) by shader, as NVIDIA's shader execution reordering does. Its hardware regroups only custom intersection functions.

**For RISE:** group paths by material program, and let a group trace its shadow and next rays in the same kernel. A path moves only when its next hit needs another program. The best place for the grouping is the chip itself: each thread group owns about 1,000 paths and sorts them in its own fast memory. With 8 to 250 materials linked into the kernel that ran 1.5 to 1.9 times faster than queues in main memory. A handful of cheap materials is the exception: one kernel that contains them all is about twice as fast again. No published renderer we found does this on Apple GPUs, so phase 1 measures it again with real materials and keeps the queues as a fallback.

## 4. Metal ray tracing

- `intersector` [uses the hardware and regroups custom intersection functions](https://developer.apple.com/videos/play/tech-talks/111375/). `intersection_query` does not. We measured no difference on opaque triangles, but 3.5 to 5 times less speed on spheres.
- Triangles, boxes with custom functions, and [curves](https://developer.apple.com/videos/play/wwdc2023/10128/) (Catmull-Rom, round or flat) are supported, as are instance and vertex [motion](https://developer.apple.com/videos/play/wwdc2021/10149/).
- Apple states no accuracy or watertightness guarantee. We measured that rays aimed exactly at shared edges can slip through, and random ones about once in 400 million.
- Metal has no closest-point query. RISE's `proximity` and `interior` signals need our own tree.
- Cycles uses Metal's ray tracing by default [only on M3 and later](https://projects.blender.org/blender/blender/pulls/120299) and its own tree on M1 and M2.
- Bugs come with the operating system. Open today: [wrong blocks on instanced objects on M5 Max](https://projects.blender.org/blender/blender/issues/165459), [a compile hang with motion blur](https://projects.blender.org/blender/blender/issues/167727). Neither appeared in our tests.

**For RISE:** take only the instance, primitive and barycentrics from Metal and rebuild everything else ourselves. Keep every mesh in local coordinates, because hardware tracing slows down up to several hundred times far from the origin. Check hits against a CPU tracer on every new macOS version. Keep our own tree as a fallback.

## 5. Which language

| Option | Verdict |
|---|---|
| **Shared C++17 / Metal Shading Language 4.1 headers** | Chosen. Full access to Metal's ray tracing; the same code runs on the CPU in FP64 under a normal debugger. Price: no inheritance, no virtual functions, no doubles, no standard library in kernels |
| Slang | Its guide calls [Metal ray tracing "a work in progress"](https://github.com/shader-slang/slang/blob/master/docs/user-guide/09-targets.md), it [always emits the slow query form](https://github.com/shader-slang/slang/issues/13690) and has no curves |
| Dr.Jit, LuisaCompute | Kernels become a recorded domain language. A rewrite with a large dependency and no plain debugging. Mitsuba remains useful as an outside check |
| Vulkan on Metal (MoltenVK, KosmicKrisp) | [No ray tracing merged](https://github.com/KhronosGroup/MoltenVK/pull/2771) |
| WebGPU | [No ray tracing](https://github.com/gpuweb/gpuweb/issues/535) |
| A separate Metal port of the C++ | Two sources that drift apart, the failure Pixar describes |

## 6. Compile time, the largest practical trap

- Cycles' main kernel went from 36 to 151 seconds to compile between two releases on an M4 Pro ([report](https://projects.blender.org/blender/blender/issues/166491)). The cure was to [stop inlining large functions](https://projects.blender.org/blender/blender/pulls/166825). It loads generic kernels first and swaps specialised ones in later.
- We measured the same effect: time grows much faster than size once everything is inlined (2.7 MB of source: 223 s).

**For RISE:** the integrator is one kernel, compiled once per variant. Each scene material is a small generated function that the kernel calls through a table. We measured 0.5 s for 250 of them. Calling costs 0 to 7 % in speed with queues and 8 to 27 % with on-chip grouping. For final frames all functions can be linked into the kernel instead, custom shapes included, which takes 1.8 s for 250 and costs no speed.

## 7. Procedural materials

- Cycles interprets a node list on the GPU. [MaterialX](https://github.com/AcademySoftwareFoundation/MaterialX/tree/main/source/MaterialXGenMsl) generates Metal source. RenderMan compiles shaders at run time and keeps edited numbers in a buffer so that edits do not recompile ([paper](https://research.pixar.com/docs/2025.HPG.CFKGRSFJBRNSS.pdf)).
- We measured generated code 1.3 to 2.3 times faster than an interpreter, and constants in a buffer as fast as constants in code.

**For RISE:** do both from one definition: generated code on the GPU, the interpreter on the CPU and in tests. Compiling is fast enough that the GPU needs no interpreter to start.

## 8. Volumes, subsurface and hair

- Null-collision tracking over a coarse grid of upper bounds is the standard ([pbrt](https://pbr-book.org/4ed/Volume_Scattering/Media)); Cycles made it the [default in 5.0](https://projects.blender.org/blender/blender-developer-docs/raw/branch/main/docs/release_notes/5.0/cycles.md). A bound that is too low gives a wrong image, so bounds for procedural densities must be proven or checked.
- Long random walks leave the GPU half empty unless survivors are regrouped (RenderMan paper). They must be stages that can pause, never loops with a hard limit.
- No published renderer samples fire emission on the GPU the way RISE does.
- Metal's texture unit [interpolates with 8-bit weights](MEASUREMENTS.md), too coarse for accurate output. Filtering in shader code costs almost nothing for scattered access.

## 9. Bidirectional methods and caustics

- [Davidovič and others](https://cgg.mff.cuni.cz/%7Ejaroslav/papers/2014-gpult/2014-gpult-paper.pdf) (2014) ran BDPT and VCM on the GPU with one global cache of light vertices and a hash grid, 6 to 10 times faster than their CPU version. Overflowing the cache loses energy.
- Specular manifold sampling takes 43 to 145 solver steps per solution in three published test scenes and 1,183 in the fourth ([Hong and others, 2025](https://research.nvidia.com/labs/rtr/publication/hong2025partition/hong2025partition_paper.pdf)). Cycles ships only a restricted form.
- Path guiding: Intel's library is [CPU only](https://raw.githubusercontent.com/RenderKit/openpgl/main/README.md); GPU ports are announced, not released.
- ReSTIR reuses samples between pixels. That suits previews, not a reference image.

**For RISE:** VCM fits the GPU, and BDPT becomes VCM without merging. Manifold sampling and guiding wait until the rest is done.

## 10. Accuracy: how others check it

- [pbrt](https://pbrt.org/users-guide-v4) and RenderMan do not promise equal bits between CPU and GPU: rounding occasionally flips a decision, and the difference averages out.
- [Cycles](https://raw.githubusercontent.com/blender/blender/main/tests/python/modules/render_report.py) compares against stored images with a visible tolerance. Its CPU kernels are FP32 too, so it never compares with FP64.
- [Mitsuba](https://raw.githubusercontent.com/mitsuba-renderer/mitsuba3/master/src/render/tests/test_renders.py) runs a statistical test per pixel against stored means and variances.
- We found no published standard for FP32 against FP64 in an offline renderer.

**For RISE:** compile the same kernels in FP64 on the CPU and compare path by path with the same random numbers. That is about 2,000 times more sensitive than comparing two noisy images, and it separates precision errors from compiler errors.

## 11. Denoising

[Open Image Denoise 2.5.0](https://github.com/RenderKit/oidn/releases/tag/v2.5.0) "fixed corrupted output on Apple M5 Pro/Max GPUs using Metal". RISE ships 2.5.1, the current version. With 2.4.1 the corruption shows on an M5 Max ([MEASUREMENTS.md](MEASUREMENTS.md) section 1). It can read and write Metal buffers directly, without copies.
