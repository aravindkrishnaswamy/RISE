# GPU migration: measurements

**Lifecycle:** evidence snapshot, taken 2026-12-22 at `HEAD` `005a0428e`. It records what was measured before any GPU code entered the tree. It is not updated; later measurements belong next to the phase that made them.
**Used by:** [../GPU_MIGRATION_PLAN.md](../GPU_MIGRATION_PLAN.md).

**Machine:** MacBook Pro (`Mac17,6`), M5 Max, 18 CPU cores, 40 GPU cores, 128 GB, macOS 27.0.1, Xcode 27.1. Everything below was measured on this one Mac. Nothing here says anything direct about M1 to M4.

**Prototypes:** small stand-alone Metal programs, not RISE code. Sources are kept on this machine in `.claude/gpu-prototypes/` (ignored by git).

**Units:** Mpaths/s is millions of complete camera paths per second, all bounces and shadow rays included. Mrays/s is millions of rays per second. FP32 is `float`, FP64 is `double`.

## 1. How fast RISE is today

`bin/rise` of 12 December, 18 threads, denoiser and adaptive sampling off. Rows marked * are slopes between two sample counts, so they exclude scene setup.

| Scene | Mpaths/s | | Scene | Mpaths/s |
|---|---:|---|---|---:|
| `perf_avocado_rgb` | 8.4 | | `sdf_morph_torture` | 0.95 |
| `shapes` (direct light only) | 7.8 | | `plank_closeup` | 0.79 |
| `perf_avocado_spectral` | 7.1 | | `bench_bdpt` | 0.70 |
| `bench_pt_bigmesh` | 2.8 | | `pt_heterogeneous_sphere` | 0.56 |
| `rwsss_thin_slab` | 2.5 | | `bench_vcm` | 0.49 |
| `ggx_showcase` | 2.3 | | `variety_gallery`* (hair) | 0.27 |
| `bench_pt` | 2.2 | | `enamel_watch`* (spectral) | 0.080 |
| `hwss_cornellbox` | 1.3 | | `cyberpunk_city`* | 0.033 |
| `corridor_100lights` | 1.2 | | | |

At their authored size, `cyberpunk_city` takes about 30 minutes, `variety_gallery` about 24 and `enamel_watch` about 15.

Where the time goes in the slow scenes:

| Scene | Main costs |
|---|---|
| `cyberpunk_city` | lattice noise 44 %, `Noise3D` 17 %, `SmoothedNoise3D` 6 %, expression interpreter 6 % |
| `plank_closeup` | lattice noise 44 %, expression interpreter 14 %, SDF parts 5 % |
| `enamel_watch` | expression interpreter 29 %, SDF parts 8 %, object traversal 8 % |
| `variety_gallery` | ribbon subdivision 27 %, BVH, box and object traversal about 45 % |
| `bdpt_crystal_garden` | object traversal and box tests about 40 %, `dynamic_cast` and type comparison about 13 % |

**Before the first ray.** Loading a scene, building its meshes and preparing its lights takes 5 ms in half of 459 scenes and at most 119 ms in nine out of ten. Seven scenes need more than 2 s, mostly on one thread: density grids filled from painters (up to 5.1 s), one displaced mesh (4.2 s), hair (2.7 s). Nine more scenes did not load with the test library of 12 December, because media files or newer parameters were missing.

**After an edit.** Changing any colour rebuilds the whole scene, because the fast path for edits refuses all painters. It does so twice: a trial run on a throwaway copy, then the real one. An edit by the agent adds a third pass. Time before the first ray, both passes together:

| Scene | One colour edit | Main costs |
|---|---:|---|
| `cyberpunk_city` | 650 ms | meshes 44 %, bounds of the fog 43 %, brightness of the emitters 7 % |
| `bench_pt_bigmesh` | 560 ms | building the same mesh again |
| `enamel_watch` | 355 ms | meshes 69 %, slope bound of a height field 25 % |
| `shelf_bunny` | 125 ms | |
| Five others | 2 to 25 ms | |

**Denoiser 2.4.1 spoils the top rows on this Mac.** It is the version RISE shipped until package 0.1, running on the GPU. On this M5 Max its result is wrong in the upper rows, down to row 29, at 61 of the 107 image sizes our scenes use, among them 800 x 600, 800 x 800 and 640 x 480. Between 300 and 6,000 pixels are off by more than 5 %, by 20 to 60 % at worst in most sizes. Two runs on the same input differ. OIDN on the CPU does not have the fault, and neither do 256², 512², 1024² and 1920 x 1080 on the GPU. 169 of 404 denoised scenes have an affected size. In `glass_pavilion`, rendered with RISE itself, it shows as a bright band along the top left edge. OIDN 2.5.0 lists a fix for "corrupted output" on M5 Pro and Max. With 2.4.1, `oidn_device cpu` avoids it, and so does padding the image to a multiple of 128 x 64: none of the 62 padded sizes showed the fault. RISE now ships 2.5.1: the same program over the scenes' sizes (1600 x 1600 skipped) finds no affected size among 107.

**Free gain on the CPU, independent of the GPU work.** The expression interpreter spends most of its time in noise that hashes 216 lattice points per octave where 64 are needed. The same program compiled to C++ with 64 hashes runs 20.9 instead of 6.8 million evaluations per second (3.1x) and agrees to 1e-13.

## 2. How fast the GPU can be

Scene: a Cornell-type box with two displaced spheres (1.25 M triangles), one area light, next-event estimation with power-2 weights, roulette from depth 3, 1024 x 1024. RISE today renders the matched scene at 2.4 to 2.55 Mpaths/s. K is the number of different material programs; "heavy" means 24 noise octaves per hit.

| Kernel organisation | 1 simple | 8 medium | 32 heavy | 64 heavy |
|---|---:|---:|---:|---:|
| One big kernel, paths restarted in place | 837 | 311 | 84 to 91 | 74 to 79 |
| One big kernel, one path per thread | 610 | 240 | not run | not run |
| Classic wavefront (separate trace, shade, shadow kernels) | 212 to 259 | 173 to 178 | 161 | 166 |
| The same, finished paths restarted at once | 372 | 231 | 211 | 211 (lighter) |
| One kernel per material, path re-queued after every hit | 387 to 476 | 242 | 246 | 230 (more octaves) |
| One kernel per material, path stays while its next hit uses the same material ("resident") | 880 to 931 | 292 | 268 to 273 | 261 (lighter) |

Notes:

- These runs carry only 64 bytes of state per path, less than a real renderer needs. The table on cells below uses 160 bytes.
- With 4 octaves the resident kernel runs at 279, 270 and 257 Mpaths/s with 64, 128 and 250 different programs, the big kernel at 173, 163 and 186.
- Metal has no call for regrouping rays by shader. Routing material code through intersection functions, the one way to get hardware regrouping, was the slowest variant on heavy materials (49 to 53).
- 11.5 M triangles: 714 Mpaths/s in the resident kernel. The acceleration structure takes 544 MB and 0.147 s to build and compact.
- A pool of 1 M paths is enough; 8 M is slower (206 against 269).
- Splitting a frame between CPU and GPU is not worth it: the CPU would add about 1 % at most.

**Cells: batching on the chip instead of in memory.** Each thread group owns about 1,000 paths and sorts them by material in its own fast memory. A SIMD group takes up to 32 paths of the fullest material, runs them, and keeps the batch while 24 or more of them stay with that material. Nothing waits for another group. Measured with a realistic 160 bytes of path state, precise math and the exact film, in Mpaths/s:

| | 1 simple | 8 medium | 32 heavy | 250 medium |
|---|---:|---:|---:|---:|
| One big kernel, paths restarted in place | 781 | 205 | 69 | 140 |
| Global queues, resident | 755 | 180 | 165 | 168 |
| **Cells, material programs linked into the kernel** | 590 | **347** | **295** | **252** |
| Cells, material programs called as shared binaries | 515 | 267 | 217 | 194 |

- Path state costs less here, because about 330,000 paths are enough instead of 1 M.
- Linking 32 programs takes 0.3 s, 250 take 1.8 s. Shared binaries take 0.16 and 0.6 s.
- The size of a cell hardly matters: 160, 320 or 640 cells of 1,024 paths give 291, 295 and 297.
- Emptying the pool after every pass is expensive for cells: 81, 179 and 261 Mpaths/s at 1, 4 and 16 samples per pass, against 150, 162 and 166 for global queues. The pool must survive from pass to pass.

**A few cheap materials** are the exception. If every material costs little (plain colours, checkers, gradients), one kernel that contains them all wins clearly. Mpaths/s:

| Different programs | One kernel | Cells | Global queues |
|---|---:|---:|---:|
| 5 cheap ones, one per object | **763** | 428 | 193 |
| 8 cheap ones, mixed over the meshes | **804** | 410 | 198 |
| 5 with one noise octave | 365 | **388** | 184 |
| 5 with 4 / 12 noise octaves | 262 / 148 | **367 / 325** | 180 / 166 |

488 of the 546 scene files contain at most 8 materials, only 4 more than 64.

**One function left outside costs more than all the others.** With 8 materials linked into the kernel, a custom sphere function linked in as well costs 1 to 3 % (341 against 348). The same function called as a shared binary drops the speed to 264, even if the scene contains no sphere.

**Size of a cell.** 256 threads with 1,024 paths reach 287, 128 threads with 512 paths 284. One cell per GPU core, however, only 120, because nothing else runs while that cell waits for memory. On M1 and M2 a cell of 512 threads would fill the registers of a whole core, so the size must depend on the chip.

**With RISE's own glossy material** instead of a matte one: conductor Fresnel, energy compensation, diffuse base, one-sample MIS, in cells. The scene is brighter and its paths are longer, so the two rows do not compare the material alone.

| | 1 simple | 8 medium | 32 heavy |
|---|---:|---:|---:|
| Matte | 543 | 330 | 282 |
| Glossy, table lookup as RISE has it | 255 | 178 | 150 |
| Glossy, plain table lookup | 298 | 198 | 167 |

**Four wavelengths per path** instead of RGB run 14 to 25 % slower and need 1.35 to 1.45x the time for equal noise in brightness. Colour noise is higher, above all in blue (+74 % variance).

**Cores.** 10, 20 and 40 thread groups gave 124, 238 and 471 Mpaths/s: one group per core scales linearly.

**Queues.** One index array filled by a counting sort costs 3 to 4 % against one array per material (217 against 226 Mpaths/s with 32 heavy programs), and needs 8 MB instead of 2 GB with 250 programs and 1 M paths.

**Path state is expensive.** Carrying 128 bytes more per path costs 30 to 34 %, 512 bytes about 80 %, when a path is re-queued after every hit. Staying resident removes most of that: with 160 bytes of state, 821 Mpaths/s against 242 on the simple scene.

**Pass size with global queues** and 64 bytes of state: emptying the pool at the end of each pass costs little. 1 sample per pixel per pass still runs at 439 Mpaths/s (simple) or 216 (heavy), 16 samples at 845 and 268. Cells lose more, see above.

## 3. Accuracy of FP32 on this GPU

One kernel source compiled three times (Metal FP32, clang FP32, clang FP64), same random numbers, 8.4 M paths:

| Maximum depth | Mean difference, GPU FP32 against CPU FP64 | z | Paths equal within 1e-5 / 1e-3 |
|---:|---:|---:|---:|
| 1 | -5.1e-6 | -1.0 | 98.34 % / 99.99 % |
| 2 | -1.2e-6 | -1.1 | 99.13 % / 99.99 % |
| 32 | -1.8e-6 | -1.6 | 99.31 % / 99.99 % |

**A trap in this test.** Both sides used the same small push of each new ray away from its surface. An error caused by that push is invisible when both sides make it. The table below gives the FP64 side its own, far smaller push. "Shift" moves the whole scene away from the origin along every axis.

| Scene, up to 32 bounces | Shift | Usual FP32 offset (256 steps) | Error-bound offset and retrace |
|---|---:|---:|---:|
| Matte | 0 | -2.4e-5 ± 1.7e-5 | -2.3e-6 ± 4.2e-6 |
| Two glass objects | 0 | -2.3e-4 ± 2.1e-4 | +3.3e-6 ± 3.0e-5 |
| Glass and mirror | 0 | -1.4e-4 ± 1.9e-4 | -2.5e-5 ± 2.7e-5 |
| Matte | 1,000 | **-0.80 %** (z -47) | -1.7e-5 ± 4.8e-5 |
| Two glass objects | 1,000 | **-0.85 %** (z -11) | +1.1e-4 ± 5.8e-4 |
| Glass and mirror | 1,000 | **-0.86 %** (z -12) | +6.3e-5 ± 5.3e-4 |
| Matte | 10,000 | **-7.1 %** | **-0.85 %** |

- The error-bound offset adds up the rounding of every step between object and world space, measured along the surface normal. If the ray still hits the triangle it started on, it is traced again from just past that hit. The same formula with FP64 rounding gives the reference its own offset.
- The last row is a real limit: the lamp hangs 0.01 below the ceiling at a distance of 17,000. FP32 cannot separate features smaller than about a millionth of their distance.
- With the new offset, 94 % of matte and 93 % of glass paths agree within 1e-5, and 99.8 % or more within 1e-2.
- Comparing same-seed paths is about 2,000 times more sensitive than comparing two independent renders.
- With a one-sided light instead of RISE's two-sided one, the image mean was off by 1 %. A difference in convention is far larger than FP32 error.
- The same source on the CPU in FP64 runs at 13.3 Mpaths/s, about 5x today's RISE on this scene.
- Single operations: a plain running FP32 sum loses 1.5e-5 relative; 64-bit fixed-point and protected double-FP32 sums lose nothing. Double-FP32 is silently destroyed by the compiler in fast **and** relaxed math unless a strict-math pragma protects it.
- The compiler also removes the test `x != x` in both modes. `isnan`, `isfinite` and bit tests work.
- Worst errors of Metal's fast / precise functions, in units of the last place: `exp` 8.0 / 1.4, `pow` 72 / 1.4, `log` 3.6 / 2.5.

**Against RISE itself.** Same scene, different code. 8 renders from RISE and 8 from the GPU, 16 samples each, all with independent noise, RISE's pixel filter on both sides, no denoiser. RISE uses flat normals here, as the prototype does. The noise is taken from the spread between the renders. The limits come from shuffling which render belongs to which side (400 times), for blocks of 16, 32, 64, 128 and 256 pixels.

| Material | Difference of the image mean (R, G, B) | Smallest p-value of 10 tests | Result |
|---|---|---:|---|
| Matte | -0.014, -0.011, -0.013 %, each ± 0.006 | 0.07 | equal |
| RISE's GGX with diffuse base | -0.029, -0.013, -0.008 %, ± 0.013, 0.007, 0.007 | 0.18 | equal |

The same test with an error planted in the GPU images found every one, in both scenes: 2 % in the darkest tenth of the image, 0.5 % everywhere, 1 % in one region of 128 x 128 pixels, and a shift by one pixel.

- An earlier test with 64 x 64 blocks found that the prototype used flat normals where RISE smooths them by default. The difference is up to 3 % in one block and invisible in the mean. The accuracy gate needs both, mean and blocks.
- Noise must not be estimated from the pixels inside one image. RISE spreads each sample over neighbouring pixels, so their errors are correlated (0.07 to 0.13).
- Repeated stills of today's RISE share most of their noise, because the sample pattern depends on the pixel alone. The error images of three renders correlate at 0.63 to 0.71. Animation frames with `sample_seed frame` are independent (0.005) and were used here.
- RISE takes 8.1 s for the glossy scene at 16 samples (2.07 Mpaths/s). The GPU takes 0.8 to 1.0 s at 256 samples (272 to 322 Mpaths/s), 130 to 155 times faster like for like.

**Math modes** (resident kernel, simple / 32 heavy): fast 932 / 272, relaxed with precise functions 789 / 247, safe with precise functions 734 / 130 Mpaths/s.

**Order-independent film.** Radiance added as 64-bit fixed point from two 32-bit atomics with carry gives bit-identical films for different pool sizes and residence limits, at 0 to 5 % cost. Splats into a 1080p film: 11 G/s; into 64 hot pixels: 3.9 G/s; no energy lost.

**A film must not be read while paths are still on their way.** Short paths finish first, so the picture is too dark until all are done. 32 heavy materials, error of the red mean:

| Finished samples per pixel | 1.3 | 2.8 | 5.7 | 11 | 23 | 46 | 64, all done |
|---|---:|---:|---:|---:|---:|---:|---:|
| Error | -2.7 % | -1.0 % | -0.5 % | -0.31 % | -0.16 % | -0.08 % | 0 |

The fix is one film per block of samples, for example 8. A block counts only when all its paths have finished, while the pool keeps running. Tested with blocks of 5, 8 and 16 samples: the block films add up to exactly the bits of the plain film, at the same speed (293 to 295 against 297 Mpaths/s), and repeat bit for bit from run to run. A block was complete one or two passes after its last path had started.

**Sampler.** RISE's own Sobol-Owen sequence (1 MiB table) costs 6 to 12 % against a plain hash and cuts the RMS error at 64 samples from 0.0284 to 0.0193, which a plain hash would need 2.2x the samples for.

## 4. Metal ray tracing

**Correctness** against an independent FP64 BVH, 512 rotated and unevenly scaled instances, 8.4 M rays: none missed, none extra, 9 on another surface (all grazing a shared edge). Median relative distance error 6.5e-8 for camera rays and 5e-7 for random rays.

**Not watertight for adversarial rays.** Rays aimed exactly at shared edges of a closed mesh slip through in 0.06 to 0.11 % of cases. Rays aimed at vertices did not. A software watertight test caught every one of the 1,800 misses that were replayed. Random rays slip through too, but 2.4 to 2.9 times in a billion (120 billion rays). A 1080p image with 1,024 samples can expect a few dozen, so stacks of nested media and CSG must survive a missed surface.

**Self-intersection**, 16.8 M rays leaving 256 rotated, unevenly scaled objects. First number: rays that wrongly hit their own object. Second: rays sent inwards that start outside.

| Object | Distance from origin | No offset | Usual offset (256 steps) | Error-bound offset and retrace |
|---|---:|---:|---:|---:|
| Sphere mesh | 10,000 | 0.50 / 3e-4 | 1.1e-4 / 6e-8 | 0 / 0 |
| Cube | 10,000 | 0.40 / 3e-4 | 0 / 1.7e-2 | 0 / 2.3e-4 |
| Slab 0.002 thick | 0 | 0.44 / 1.3e-4 | 1.5e-6 / 7.7e-3 | 8.8e-6 / 1.0e-4 |
| Slab 0.002 thick | 1,000 | 0.43 / 7e-3 | 0 / 0.55 | 0 / 7e-3 |

The new offset is 4 to 25 times smaller. What remains of the second number is the hit point itself rounding across an edge.

**Distance from the origin costs speed.** 1.25 M triangles with edges of 0.011, Mrays/s:

| Shift | 0 | 100 | 1,000 | 10,000 |
|---|---:|---:|---:|---:|
| Added to the vertices | 3,369 | 1,709 | 308 | 5.9 |
| Kept in the instance matrix | 3,371 | 3,373 | 3,374 | 3,363 |

Every mesh must stay in its own local coordinates.

**Speed**

| Case | Mrays/s |
|---|---:|
| 1 instance, camera / random rays | 4,086 / 2,127 |
| 512 instances, camera / random rays | 1,364 / 795 |
| 1,000 spheres: own intersection function / intersection query / as 2,304 triangles each | 12,798 / 3,607 / 9,084 |
| 20,000 spheres: own intersection function / intersection query / as triangles | 4,574 / 959 / 1,072 |
| 1,000 / 20,000 distance-field objects of 16 parts, own intersection function | 331 / 178 |

**Two silent traps.**

- A buffer reached only through an intersection function table must be made resident explicitly. Otherwise reads return zero and the command buffer reports success. Metal's shader validation does name the buffer, but only in the system log unless `MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1`.
- A command buffer does not keep an intersection function table alive. If the program releases it before the commit, hits are wrong, and no checker reports it.

**Motion blur**, 256 overlapping moving instances, own time per ray, checked against FP64: 0 missed, 0 extra, 3 to 7 on another surface out of 262,144.

| | Mrays/s |
|---|---:|
| Static | 6,581 |
| Instance motion, 9 matrix keys | 476 |
| Instance and vertex motion, 5 vertex keys | 180 |

**Motion blur as frozen moments.** Each pass builds the scene at 16 random times and every path picks one. Building took 4 ms for 256 instances with small meshes.

| | Hardware motion | 16 frozen moments |
|---|---:|---:|
| 256 moving instances | 474 Mrays/s | 3,225 Mrays/s |
| Moving instances and vertices | 180 | 2,726 |

**Distance fields: mesh first, then confirm.** The hardware hits a mesh of the shape, and the exact function confirms or rejects the hit. Smooth union of 16 parts, 1,000 instances, checked against FP64:

| | Speed | Wrong primary rays | Wrong secondary rays | Memory per shape |
|---|---:|---:|---:|---:|
| March inside an intersection function | 419 Mrays/s | 17 of 39,720 | 47 of 12,006 | none |
| Mesh 128³ and confirm | 1,418 | 3 of 39,720 | 46 of 11,909 | 11 MB |
| Mesh 256³ and confirm | 2,173 | 1 of 39,720 | 20 of 11,919 | 46 MB |

Thin and animated shapes were not tried.

**Hair with Metal's flat curves** is accurate: 7,387 hits compared with an FP64 ribbon, 0 missed, 2 extra, 32 disagreements inside 5 % of a ribbon edge. It is slow on a dense, frizzy synthetic groom:

| Strands (5 segments each) | Curves | Same pieces as flat triangles |
|---|---:|---:|
| 400,000, not split | 13 | 30 |
| 400,000, each segment split in 4 (2.2 GB) | 23 | 36 |
| 100,000, split in 8 | 116 | 144 |
| 40,000, split in 4 | 349 | 534 |

The cost is the overlap of axis-aligned boxes around thin diagonal pieces, not the curve test. Grouping neighbouring strands into rotated instances did not help. Real combed grooms were not tested.

## 5. Volumes and vertex merging

**Volumes.** Tracking and scattering 1 M paths through a cloudy density grid. "Cells" is a coarse grid of local upper bounds.

| Grid, upper bound, density scale | Own filtering in a buffer | Metal 3D texture |
|---|---:|---:|
| 128³, one global bound, 40 | 416 | 42 |
| 128³, 16³ cells, 40 | 632 | 182 |
| 256³, 32³ cells, 40 | 454 | 436 |
| 256³, 32³ cells, 200 (8.7 scatters per path) | 215 | 62 |

Values are Mpaths/s for the tracking alone. The whole CPU renderer reaches 0.56 on `pt_heterogeneous_sphere`. Densities belong in plain buffers.

**Vertex merging for VCM.** Light vertices of 72 bytes on the faces of a box, sorted into a hash grid by a counting sort.

| Light vertices | Grid build | Merges per eye vertex | Million eye vertices per second |
|---:|---:|---:|---:|
| 1 M | 0.7 ms | 10 | 334 |
| 4 M | 3 to 4 ms | 10 / 50 | 194 / 59 |
| 16 M | 15 to 20 ms | 10 / 200 | 105 / 8 |

Neither step will limit VCM. Light tracing and shading will. For 1 M paths in the box scene of section 2:

| Step | Time |
|---|---:|
| Path tracing, 1 sample at 1024 x 1024 | 1.60 ms |
| Trace 1 M light paths, store 1.47 M vertices | 0.64 ms |
| Build the grid | 0.49 ms |
| Merge at the first camera hit | 0.70 ms, mean within 0.1 % of path tracing |
| Path tracing with a merge at every hit | 7.4 ms |
| Path tracing with one light vertex connection per hit | 2.6 ms |

## 6. Material programs and compile time

The `plank_closeup` expression (293 instructions, 7 noise calls), against the FP64 interpreter: mean absolute difference 1.7e-6, bias -2.4e-7. In 0.0002 % of points the difference exceeds 1e-3 and can reach 0.6, because FP32 and FP64 fall on different sides of a lattice cell boundary.

This expression also calls geometry signals (`occlusion`, `proximity`, `convexity`). The test replaced them with constants in every version, so the speeds below are for arithmetic and noise only. The cost of the signals on the GPU is not known yet.

| | Million evaluations per second |
|---|---:|
| RISE's interpreter today, 16 threads | 6.8 |
| Compiled C++, 16 threads | 20.9 |
| Interpreter on the GPU | 264 to 322 |
| Generated Metal code, parameters in a buffer | 413 to 741 |

Compile time:

| | |
|---|---|
| One small generated program, source to ready pipeline | about 27 ms |
| 32 different programs in parallel | 0.10 s |
| 64 programs, integrator pasted into each | 3.1 to 3.4 s |
| 64 programs, integrator compiled once as a function they call | 0.62 s once, then 0.10 s for all 64 |
| **One integrator kernel that calls 250 compiled programs** | **0.54 s in total** (1.50 s with each pasted in) |
| Adding one edited program to that finished kernel | under 0.1 ms, plus the program's own 27 ms |
| Integrator of 308 KB source, once | 3.4 s, then cached by the OS |
| Custom geometry functions pasted into 32 programs / linked as shared binaries | 0.68 s / 0.07 s (plus 0.22 s once) |

- **Who calls whom matters.** With light steps, programs that call the integrator lose up to half their speed. The other way round, one integrator kernel calling small programs, costs little. In the path tracer of section 2:

| Different programs | Pasted in, one kernel each | Called from one kernel |
|---|---:|---:|
| 1 simple | 816 | 820 |
| 32 heavy | 249 | 233 |
| 250 medium | 228 | 219 |

- With a very large integrator, pasting is even slower to run (43 against 62 million steps per second at 454 KB of source).
- Marking large functions "do not inline" costs nothing measurable when each call does a lot of work, and keeps compile time in proportion to code size. A 2.7 MB kernel took 223 s inlined and 7.2 s without inlining.
- Inlined and linked builds agree in the mean but not bit for bit, because rounding differs across the call. A reproducible render must therefore use the same kernels from start to end.
- Shared C++ code can use plain references when compiled as MSL 4.1. Speed and output bits are the same as with address-space keywords.

**Moving RISE's formulas to Metal.** 4,916 lines of today's code (GGX, sheen, hair, noise, distance fields, light tree, weights) compiled as Metal after 22 small edits. Results against today's classes, GPU FP32 against CPU FP64:

| | Accuracy | Speed, today on 18 threads | Speed on the GPU |
|---|---|---:|---:|
| GGX value and density | value / density within 2.3e-4 in the worst case, 1.5e-5 in 99 % | 35 M/s | 612 M/s as it is |
| Distance field of 16 parts | no hit or miss differs; normals within 4e-4 in 99.9 % | 3.3 to 3.8 M rays/s | 17 M rays/s as it is, 65 M restructured |

Text that compiles is not yet fast. The GGX formulas themselves run at 25,000 to 88,000 M/s. The energy-compensation tables hold them back: five lookups per evaluation at 2,000 to 5,400 M/s each. Four of the five depend only on the hit and can be looked up once per hit.

## 7. Memory, submission and denoising

- Shared and private buffers read and write at the same speed (541 to 546 GB/s) and give the same random-load rate.
- Wrapping 1 GiB of existing page-aligned memory takes 113 µs; copying it takes 60 ms.
- Metal recommends at most 115.4 GB of the 128 GB for one program.
- Metal's linear texture filter knows 256 steps between two texels, in 32-bit float, 16-bit float, 8-bit and 16-bit textures alike. The error is up to 0.2 % of the difference between the texels.
- From commit to completion of an empty command buffer: 145 µs back to back, 540 to 600 µs after the GPU has been idle. A CPU round trip per bounce is therefore out of the question.
- Drawing the 1080p picture while a render runs, time from commit to completion:

| | Passes of 19 ms | Passes of 163 ms |
|---|---:|---:|
| On the renderer's own queue | 39 to 58 ms | 393 ms |
| On a second queue, as a compute job | 16 ms | 206 ms |
| On a second queue, as a drawing job | 1 ms | 0.8 ms |

- A job of 3 ms that is committed and waited for, as the fire solver does it, takes 17 to 22 ms next to passes of 20 ms, 115 ms next to passes of 177 ms, and 8 ms next to passes of 5.6 ms. The short passes cost the renderer 11 %.
- The denoiser on its own queue suffers far more, because it consists of many small jobs and each one waits for a pass. Fast quality, time per picture:

| | Alone | Next to passes of 5 ms | 20 ms | 160 ms |
|---|---:|---:|---:|---:|
| 1920 x 1080 | 7.3 ms | 54 ms | 119 ms | 2,300 ms |
| 3840 x 2160 | 31 ms | 235 ms | 425 ms | 3,240 ms |

  Pausing the renderer for those 7 to 31 ms is the better deal.
- Copying the paths and the film for a restart: 164 MB (1080p) in 0.8 to 1.4 ms, 363 MB (4K) in 1.3 to 1.7 ms, 860 MB (4K with half film and guides) in 3.1 ms.
- No fixed time limit on GPU work was found with the display on: a command buffer of 14.2 s and a single thread group of 12.0 s completed. Long threads on every core at once were not tried.
- Open Image Denoise 2.4.1 on the GPU, colour + albedo + normal:

| | High | Balanced | Fast |
|---|---:|---:|---:|
| 1920 x 1080 | 27 ms | 12.5 ms | 7.3 ms |
| 3840 x 2160 | 118 ms | 52 ms | 30 ms |

  With 2.5.1 one execute at 1920 x 1080 takes the same time within 0.4 ms (`fast` and `high`), and the process peaks about 40 % higher in memory: 1127 against 798 MB (`fast`), 2166 against 1508 MB (`high`).

## 8. What was not measured

- Any other Mac: M1 and M2 have no ray-tracing hardware, M3 and M4 an older version of it. The path tracing kernel with RISE's glossy material compiles for all 18 Mac GPU variants from the M1 on, with almost the same code size, but it ran only here.
- Sustained speed of anything but one scene. Most speeds here are bursts of 0.1 to 3 s on mains power in High Power mode. Early runs of 25 to 28 s had lost 17, 9 and 6 %. A run of five minutes with the glossy scene did not repeat that: 258.3 million paths per second at the start, 258.5 after 288 s, 256.9 at the end. RISE on the CPU, same scene, five minutes: 8.46 s per picture at the start, 8.49 s at the end. Script and numbers: `.claude/gpu-prototypes/therm/`.
- When long GPU work makes the display stutter or gets stopped by the system.
- Layered materials, textures, and complete volume and VCM renders inside the path tracer.
- Combed hair, and grooms larger than 2 M segments.
