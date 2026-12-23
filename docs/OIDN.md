# OIDN Integration — Audit, Backlog, and Decision Log

Living tracker for RISE's integration of [Intel Open Image Denoise](https://www.openimagedenoise.org/).
Holds the audit baseline, ranked improvement backlog, and a chronological log
of findings, experiments, and decisions over time. Update entries in place as
work lands; never delete history — move items to the **Shipped** or
**Closed (won't do)** sections at the bottom and keep the original text.

## How to use this document

- Each opportunity has a stable ID (`OIDN-P0-1` etc.) — reference these in
  commit messages and PR titles so the tracker can be grepped.
- **Status** field values: `Open` / `In Progress` / `Shipped` / `Closed`. When
  flipping to `Shipped` or `Closed`, fill in the **Result** line and the
  **Decision Log** at the bottom.
- Treat the **Audit baseline** as a snapshot — it is not maintained as code
  changes. When the picture meaningfully shifts, write a new dated audit
  section below it rather than rewriting the baseline.
- Pair changes with the
  retired `abi-preserving-api-evolution` skill
  whenever a touched signature crosses `RISE_API.h` or `IJob.h`, and the
  [performance-work-with-baselines](skills/performance-work-with-baselines.md)
  skill for any item that claims a wall-clock win — measure, don't assume.

---

## Audit baseline — 2026-04-29

### What RISE drives today

Single concrete pipeline in
[OIDNDenoiser.cpp](../src/Library/Rendering/OIDNDenoiser.cpp) plus
[AOVBuffers.cpp](../src/Library/Rendering/AOVBuffers.cpp). Wired into:

- [PixelBasedRasterizerHelper.cpp:708](../src/Library/Rendering/PixelBasedRasterizerHelper.cpp#L708)
  (PT/BDPT/VCM pel + spectral, post-accumulation, pre-tone-map)
- [BDPTRasterizerBase.cpp:1014](../src/Library/Rendering/BDPTRasterizerBase.cpp#L1014)
  (denoise **before** splat-film resolve — splatting breaks OIDN per upstream
  README, so this ordering is correct and load-bearing).  The pre-denoise
  flush in both BDPT and VCM (`FlushPreDenoisedToOutputs`) resolves the splat
  film into the canonical FrameStore, dispatches the flush (so the plain
  non-`_denoised` file written by bound-mode `FileEncoderObserver` at
  `MarkPreDenoiseComplete` contains the t=1 light-tracing energy), then
  `SplatFilm::Unresolve`s it so OIDN's input stays splat-free.  Before
  2026-06-10 the plain file was written from the splat-less canonical —
  under VCM's balance heuristic that silently dropped most direct lighting
  on splat-heavy scenes (torus-arealight floor at 0.36× of PT).
- [MLTRasterizer.cpp:1138](../src/Library/Rendering/MLTRasterizer.cpp#L1138) and
  [MLTSpectralRasterizer.cpp:945](../src/Library/Rendering/MLTSpectralRasterizer.cpp#L945)
  (default off — chunk parser hard-codes `oidn_denoise` default to `false` for
  MLT because the entire image lives in the splat film)

Scene-language entry: a single `oidn_denoise` Bool parameter on each rasterizer
chunk in
[AsciiSceneParser.cpp:599](../src/Library/Parsers/ChunkParserRegistry.cpp).

### Exact OIDN API surface RISE calls

> **Historical audit baseline (2026-04-29, pre-P0/P1):** The snippet and
> feature table below record RISE's initial CPU-only OIDN call surface before
> `OIDN-P0-1`..`P0-4` and `OIDN-P1-1`..`P1-2` shipped. Current
> [`OIDNDenoiser.cpp`](../src/Library/Rendering/OIDNDenoiser.cpp) resolves
> Metal/GPU via `ResolveOidnDevice`, caches device and filter state per
> `Rasterizer`, applies `oidn_quality` (`auto` via deterministic `DL-360`
> `workPerMegapixel`), runs `accurate` auxiliary prefilters when requested,
> and uses shared host buffers on CPU (`DL-440` owned copies for `accurate`
> aux) vs `buf.write` / `buf.read` on GPU.

```cpp
// OIDNDenoiser.cpp:106-144 (historical pre-P0/P1 baseline)
oidn::DeviceRef device = oidn::newDevice( oidn::DeviceType::CPU );
device.commit();
oidn::BufferRef colorBuf  = device.newBuffer( bufBytes );
oidn::BufferRef outputBuf = device.newBuffer( bufBytes );
std::memcpy( colorBuf.getData(), beautyBuffer, bufBytes );
oidn::FilterRef filter = device.newFilter( "RT" );
filter.setImage( "color",  colorBuf,  oidn::Format::Float3, w, h );
filter.setImage( "output", outputBuf, oidn::Format::Float3, w, h );
filter.setImage( "albedo", albedoBuf, ... );  // optional
filter.setImage( "normal", normalBuf, ... );  // optional
filter.set( "hdr", true );
filter.set( "cleanAux", true );  // when aux present
filter.commit();
filter.execute();
device.getError( errorMessage );
```

### Properties of RISE's AOV collection

`AOVBuffers` is now a channel-planned shared facility for OIDN and agent
perception, rather than an OIDN-only allocation. PT, spectral PT, BDPT, VCM,
and path-tracing shader dispatch accumulate albedo/normal (and depth when a
FrameStore requests it) inline with the beauty samples. For albedo/normal,
Fast mode records the camera first hit and Accurate mode records the first
non-delta surface and runs OIDN's auxiliary prefilters, preserving the
established clean/noisy-aux contract. Depth is not an OIDN input: when
requested it always records the primary camera ray's first geometric hit,
independent of that surface-selection mode. Depth carries its own per-pixel
hit weight, so miss samples remain a zero-valued mask but do not enter the
average distance at silhouettes.

`CollectFirstHitAOVs` remains the fallback for an estimator without a usable
inline hook, notably MLT. It lives in `AOVBuffers.cpp`; the legacy
`OIDNDenoiser::CollectFirstHitAOVs` entry point delegates to it. The fallback:

- fires the requested number of primary rays per pixel through
  `ICamera::GenerateRay`, collecting albedo, world normal, and requested depth;
- uses a direct first intersection in Fast mode and the prepared shader caster
  in Accurate mode, so the built-in MLT path can walk delta surfaces and
  primary-medium scattering instead of silently degrading to Fast;
- uses subpixel jitter and aperture re-sampling so DOF/AA boundaries blend;
- maps a miss to albedo `(0,0,0)`, normal `(0,0,0)`, depth `0`;
- parallelizes over rows with a thread-local RNG.

The storage plan is the union of OIDN's albedo/normal requirement and typed
FrameStore channel demand, so a normal non-denoised render still allocates no
AOV scratch. OIDN retains its 24-byte/pixel albedo/normal cache for reuse;
perception-only depth storage is released immediately after output. See
[AGENT_PERCEPTION.md](AGENT_PERCEPTION.md) for the agent consumer and memory
accounting.

An exception from rendering, OIDN, an observer, or an output callback releases
the full AOV member allocation during stack unwind. Cache retention therefore
describes successful OIDN renders only, never failed attempts.

### OIDN 2.4 feature surface vs. RISE usage (historical 2026-04-29 baseline — see shipped items below)

| Feature | OIDN exposes | RISE uses |
|---|---|---|
| Filter `RT` | Yes | Yes |
| Filter `RTLightmap` (with `directional`) | Yes | No (N/A — RISE doesn't render lightmaps) |
| `hdr` | Yes | **Yes** |
| `srgb` | Yes | No (correctly — input is linear) |
| `cleanAux` | Yes | **Yes** |
| `inputScale` / auto-exposure | Yes (auto if NaN) | No (lets default fire) |
| `quality` (FAST/BALANCED/HIGH/DEFAULT) | Yes | **No — hardcoded default (HIGH)** |
| `maxMemoryMB` | Yes | No |
| `weights` (custom trained model) | Yes | No |
| Device CPU | Yes | **Yes** |
| Device SYCL / CUDA / HIP / **Metal** | Yes | **No — explicitly forced CPU** |
| `oidnNewSharedBuffer` (zero-copy host wrap) | Yes | **No — does device buffers + memcpy** |
| `executeAsync` | Yes | No (sync execute) |
| Progress monitor + cancel callback | Yes | **No** |
| Error callback (vs polling getError) | Yes | No (polls once) |
| Verbose mode 0–4 | Yes | No |
| Separate prefilter passes for noisy aux | Yes (recommended workflow) | N/A — RISE's aux are already clean |
| Tile alignment / overlap (manual tiling) | Yes | No |

### Reference implementations consulted

Cycles (`intern/cycles/integrator/denoiser_oidn.cpp`) drives OIDN with these
notable contrasts to RISE:

- Albedo / normal accumulated **during** the path trace at the first
  non-specular vertex, normalized by the same SPP as beauty. RISE's separate-
  retrace approach is cheaper but loses correlation with beauty for
  second-bounce-dominated pixels and is fundamentally weaker for refractive /
  specular interiors.
- Optional separate prefilter pass (`DENOISER_PREFILTER_ACCURATE`) creates
  dedicated albedo and normal filters, runs them in-place, then sets
  `cleanAux=true` on the beauty filter.
- Sets `quality` explicitly from user-selected denoiser quality.
- Registers a progress monitor with a cancel hook.
- Lets OIDN auto-expose (does not set `inputScale`) — RISE matches.
- Synchronous `oidnExecuteFilter` — RISE matches.

OIDN README (v2.5.1) explicitly notes:

> Weighted pixel sampling (sometimes called *splatting*) introduces correlation
> between neighboring pixels, which causes the denoising to fail.

This is why RISE denoises before splat-film resolve in BDPT and disables
denoise by default in MLT — the architecture choices documented above are
load-bearing and should not be casually changed.

---

## Backlog — ranked

Tiering combines **rendering-quality impact**, **wall-clock impact on Apple
Silicon (RISE's primary platform per [CLAUDE.md](../CLAUDE.md))**, and
**implementation cost**.

### P0 — high leverage, low-to-moderate cost

#### OIDN-P0-1 — Expose `quality` preset as a scene-language parameter (with `auto`)
- **Status:** Shipped (2026-04-29; `auto` heuristic updated to deterministic `workPerMegapixel` policy in `DL-360`, 2026-10-02)
- **Owner:** Aravind
- **PR:** —
- **Why:** OIDN's BALANCED preset is roughly 2× faster than HIGH; FAST is
  another ~2× on top. RISE today silently uses HIGH (the slowest). Renders
  that finish in 5 s but tag on a 0.8 s denoise on a 4K image are paying for
  final-frame quality on every preview.
- **What:** Add a `oidn_quality` parameter (Enum: `auto` / `high` /
  `balanced` / `fast`) to the rasterizer chunk descriptors; pass through
  `IJob::Add*Rasterizer` → rasterizer ctor → `OIDNDenoiser::Denoise`. Plumb a
  `filter.set("quality", oidn::Quality::*)` call. New default: `auto` (see
  heuristic below) — replaces OIDN's `DEFAULT` (which is just an alias for
  HIGH).
- **Auto heuristic (DL-360, 2026-10-02):** Compute a deterministic work
  estimate `estimated_seconds = pixels * configured_spp * family_cost / 1e6`,
  then carry the algebraically equivalent `r = configured_spp * family_cost`
  directly, avoiding area multiply/divide roundoff at preset thresholds. Family costs are fixed quality
  policy constants (seconds per million samples), not hardware benchmarks:
  legacy pixel renderers 0.1, PT RGB 0.2, PT spectral 0.8, bidirectional
  BDPT/VCM 0.6, MLT RGB 0.4, MLT spectral 1.6. Adaptive pixel renderers use
  the maximum of their configured sample budget and adaptive target.
  Cancellation, convergence, machine load and elapsed time do not choose
  quality. Region denoise uses the same per-megapixel rate directly, so its
  policy matches full-frame denoise even exactly at a preset threshold. Direct-companion PT
  denoise uses the same configured budget and PT family policy.
  Map:

  | `r` (s/MP) | Quality | Interpretation |
  |---|---|---|
  | `r < 3` | **FAST** | Preview / smoke-test render — denoise should not dominate |
  | `3 ≤ r < 20` | **BALANCED** | Working render — fair trade |
  | `r ≥ 20` | **HIGH** | Final-quality render — extra denoise seconds well-spent |

  These retained 3/20 policy thresholds were originally calibrated against
  Apple Silicon CPU; see `OIDN-P0-3` for the
  historical Metal-backend recalibration note. Frames with the same sample
  budget and rasterizer family select the same bucket. The log reports
  `OIDN auto: image=...`, `r=... policy s/MP` and the selected quality.

  Thresholds live as `static constexpr` in `OIDNDenoiser.cpp` so they're
  easy to tune later from real-world telemetry.
- **Surface invariant:** `oidn_denoise` (existing on/off bool) and
  `oidn_quality` (new enum) are independent. `oidn_quality` is parsed and
  stored even when `oidn_denoise=false` so MLT keeps the parameter
  consistent — irrelevant when denoise is off but cheap to keep parseable.
- **Touch:**
  [AsciiSceneParser.cpp:599](../src/Library/Parsers/ChunkParserRegistry.cpp)
  region (and every chunk's `Finalize`),
  [Rasterizer.h](../src/Library/Rendering/Rasterizer.h),
  [OIDNDenoiser.{h,cpp}](../src/Library/Rendering/OIDNDenoiser.cpp),
  [PixelBasedRasterizerHelper.{h,cpp}](../src/Library/Rendering/PixelBasedRasterizerHelper.cpp),
  [BDPTRasterizerBase.cpp](../src/Library/Rendering/BDPTRasterizerBase.cpp),
  [MLTRasterizer.cpp](../src/Library/Rendering/MLTRasterizer.cpp),
  [MLTSpectralRasterizer.cpp](../src/Library/Rendering/MLTSpectralRasterizer.cpp),
  [RISE_API.h](../src/Library/RISE_API.h) + .cpp,
  [IJob.h](../src/Library/Interfaces/IJob.h), [Job.h](../src/Library/Job.h),
  [Job.cpp](../src/Library/Job.cpp).
  New file: `src/Library/Utilities/OidnConfig.h` — register in all five
  build projects per [CLAUDE.md](../CLAUDE.md) → "Source-file add/remove".
- **Effort:** ~half day actual.
- **Verification:** render a representative scene at default + each preset,
  log denoise time, eyeball output. Render at SPP-low and SPP-high and verify
  `auto` flips between FAST / BALANCED / HIGH around the documented
  thresholds. ABI-evolving change → review against the
  retired `abi-preserving-api-evolution` skill.
- **Historical result (2026-04-29; timing-based Auto superseded by DL-360):**
  - `make -C build/make/rise -j8 all` clean (no new warnings).
  - `./run_all_tests.sh` clean: **72/72 pass**.
  - Sample render of `scenes/Tests/Geometry/shapes.RISEscene` (800×800, 0.82 s
    render) emits the expected log line:
    `OIDN auto: render=0.82s, image=800x800 (0.64 MP), r=1.28 s/MP -> FAST`.
    The picked preset matches the documented `r < 3 → FAST` rule.
  - Files touched: 16 source files + 1 new header
    (`src/Library/Utilities/OidnConfig.h`) + 4 build-project registrations
    (vcxproj, vcxproj.filters, project.pbxproj × 4 entries — Filelist
    and rise_sources.cmake skipped as those track only `.cpp` files).

#### OIDN-P0-2 — Cache device + filter across renders
- **Status:** Shipped (2026-04-29)
- **Owner:** Aravind
- **PR:** —
- **Primary motivator:** Interactive renderer ([InteractivePelRasterizer](../src/Library/Rendering/InteractivePelRasterizer.h)).
  Each viewport-driven re-render is a fresh `RasterizeScene` call on the
  same persistent rasterizer instance.  Today every call recreates the
  OIDN device + filter, paying ~50–200 ms per frame for kernel loading
  and network commit.  At interactive frame rates that overhead alone
  caps the achievable fps; caching makes the steady-state denoise cost
  essentially "execute + memcpy."
- **Cache key:** `(width, height, hasAlbedo, hasNormal, resolvedQuality, prefilter, requestedDevice)`.
  Mismatch on any → tear down and rebuild the filter, then re-commit.
  GPU color/output storage is retained at unchanged dimensions; CPU
  shared-buffer handles are rebuilt for configuration/pointer changes.
  Backend changes recreate buffers. Match → reuse, skip the commit.
  Device is created lazily and reused while the requested backend is unchanged.
  Changing Auto/CPU/GPU while idle releases the device, filters and buffers
  and resolves the new request with the same fallback policy.
- **Lifetime:** Cache lives on the `Rasterizer` base via an opaque pImpl
  pointer so OIDNDenoiser internals stay out of the public header and
  the cache naturally dies with the rasterizer.
- **Why:** Each render today calls `oidn::newDevice(CPU)` and
  `device.commit()`, which is non-trivial (loads ISA-specific kernels,
  allocates pools). For animation or interactive workflows (per-frame
  `render` commands in the same process) that's pure overhead — likely
  50–200 ms per frame.
- **What:** Move device + reusable filter handles to a small singleton or to
  `OIDNDenoiser` static state, recreated only when image dimensions / aux
  presence / quality change. Use `filter.setImage(...)` to swap buffers
  without re-committing the network. (OIDN's `commit()` is what takes time;
  re-execute is cheap.)
- **Touch:** [OIDNDenoiser.{h,cpp}](../src/Library/Rendering/OIDNDenoiser.cpp),
  [Rasterizer.{h,cpp}](../src/Library/Rendering/Rasterizer.h).
- **Effort:** ~2 hours actual.
- **Verification:** render twice in a row from the same `rise` process and
  confirm the second invocation's denoise wall-clock drops. Stopwatch added
  around `ApplyDenoise`.
- **Result:**
  - `make -C build/make/rise -j8 all` clean (no new warnings).
  - `./run_all_tests.sh` clean: **72/72 pass**.
  - 3-render back-to-back on `scenes/Tests/Geometry/shapes.RISEscene`
    (800×800):
    - Render 1 (cold): logged `OIDN: creating CPU device (one-time per rasterizer)` (wording at the time; the message now reads "(cached while backend request is unchanged)") and `OIDN cache: rebuild filter (800x800 q=FAST aux=albedo+normal)`. Denoise 94.1 ms.
    - Render 2 (warm): logs `OIDN cache: hit (800x800 q=FAST)`. Denoise 69.7 ms (24 ms / ~26% saved).
    - Render 3 (warm): cache hit, 68.2 ms.
  - The "creating device" line fires exactly once → device + filter
    state genuinely persist for the rasterizer's lifetime, which is
    the property the interactive viewport needs.

#### OIDN-P0-3 — Add Metal device backend on Apple Silicon
- **Status:** Shipped (2026-04-29 — Metal verified end-to-end via the
  in-tree OIDN install at `extlib/oidn/install/`; auto-quality threshold
  recalibration deferred per decision log)
- **Owner:** Aravind
- **PR:** —
- **Why:** RISE primarily targets macOS / Apple Silicon. OIDN 2.x ships a
  Metal backend that runs on the GPU. On an M-series machine the speedup vs.
  CPU is typically 5–15× for the RT filter at 4K. The current code
  **explicitly disables this** with `oidn::DeviceType::CPU` — comment cites
  "image data not accessible by the device" errors. That error comes from
  passing host pointers via `setImage(buf, ...)` to a GPU device. The fix is
  `oidn::newSharedBuffer` (CPU device) or `oidn::newBuffer + memcpy` (GPU
  device, which is what the current code already does) — so the existing
  copy-in/copy-out pattern is **already GPU-compatible**.
- **What:**
  - Add `oidn_device` scene-language parameter (enum: `auto` / `cpu` /
    `gpu`, default `auto`).  Adds `OidnDevice` enum to
    `src/Library/Utilities/OidnConfig.h` and threads it through every
    rasterizer factory + `IJob` virtual + parser Finalize, mirroring
    `oidn_quality`.
  - Device-selection helper does try-with-fallback:
    `auto` → `oidn::DeviceType::Default` (which OIDN picks; on macOS
    that's Metal), fall back silently to CPU if Default fails.
    `gpu` → same as auto but emits a warning when the fallback fires
    so explicit GPU requests don't silently downgrade.  `cpu` → CPU
    always.  After the (committed) device is in hand, query
    `device.get<int>("type")` and log the actual selected type so
    logs surface "Metal" vs "CPU" rather than "what we asked for".
  - Convert the buffer copy paths from `std::memcpy(buf.getData(), …)`
    to `buf.write(0, bytes, hostPtr)` / `buf.read(0, bytes, hostPtr)`.
    The existing memcpy approach only works for CPU devices (where
    `getData()` returns a host pointer); GPU buffers may not be
    host-mapped.  The C++ wrapper's `read`/`write` handle both cases
    correctly with no slowdown on CPU (reduces to memcpy under the
    hood).
- **NOT in this PR:** auto-quality threshold recalibration.  The
  existing `r < 3 → FAST` / `r < 20 → BALANCED` thresholds were
  calibrated against CPU denoise cost.  Once Metal is verified working
  and we have measured timings, threshold retuning becomes a
  measurement-driven follow-up commit (the constants are already
  `static constexpr` for that purpose).
- **Touch:** [OIDNDenoiser.cpp:106](../src/Library/Rendering/OIDNDenoiser.cpp#L106).
  Build-system: confirm OIDN was built with `OIDN_DEVICE_METAL=ON` on the
  Mac dev machine.
- **Effort:** ~2 hours coding + bake-in testing.
- **Verification:** render a 1080p scene with denoise on; confirm OIDN logs
  device type Metal (with verbose=2 from `OIDN-P0-4`); compare wall-clock vs.
  CPU.
- **When this lands, recalibrate `OIDN-P0-1`'s auto thresholds.** The
  heuristic was tuned against CPU denoise cost (~0.5 s/MP for HIGH on
  Apple Silicon CPU). Metal is roughly 5–15× faster, so the same `r`
  thresholds will leave the heuristic "underspending" — at GPU speeds we
  can afford HIGH on shorter renders. Likely tweak: drop the FAST cutoff
  from 3 → 0.5 s/MP and the BALANCED cutoff from 20 → 4 s/MP, but verify
  with measurements rather than guessing. Tracker location for the
  thresholds: `kAutoFastUntilSecPerMP` / `kAutoBalancedUntilSecPerMP` in
  [OIDNDenoiser.cpp](../src/Library/Rendering/OIDNDenoiser.cpp).
- **Install gotcha — Metal needs an OIDN built with `OIDN_DEVICE_METAL=ON`,
  not just the dylib.**  Symlinking Blender's bundled Metal device
  dylib into Homebrew's location is NOT sufficient — the OIDN core's
  list of attempted device backends is baked at compile time, not
  discovered at runtime.  Confirmed empirically with `OIDN_VERBOSE=4`:
  Homebrew's core only ever tries `libOpenImageDenoise_device_cpu.dylib`,
  even with the Metal dylib in place.  **RISE's solution: an in-tree
  build at `extlib/oidn/install/`.**  OIDN is added as a git submodule
  at `extlib/oidn/source`; `extlib/oidn/build.sh` (macOS / Linux) or
  `extlib/oidn/build.ps1` (Windows) configures cmake with the right
  device-backend flags and installs to `extlib/oidn/install/`.  All
  RISE build configs (Makefile, every VS2022 vcxproj, the
  rise-tests CMakeLists) prefer this install when present and fall
  back to the system OIDN otherwise.  See `extlib/README.TXT` and
  CLAUDE.md "Quickstart" for the one-time setup commands.
- **Result:**
  - `make -C build/make/rise -j8 all` clean (no new warnings).
  - `./run_all_tests.sh` clean: **72/72 pass**.
  - Verified all three device paths on `shapes.RISEscene`:
    - `oidn_device auto` (default): silently picks Metal when an
      OIDN install with the Metal backend is loadable
      (`extlib/oidn/install/` after running `build.sh`); falls back
      to CPU on a Homebrew-only install.
    - `oidn_device gpu` (explicit): emits the documented warning
      when CPU fallback fires.
    - `oidn_device cpu`: silent CPU, no warning.
  - Subtle correctness fix during verification: `oidn::DeviceType::Default`
    does not fail when no GPU backend is loadable — it silently
    returns a CPU device.  `ResolveOidnDevice` introspects the
    returned device's actual type via `device.get<int>("type")` and
    only suppresses the warning when the user asked for `auto`.
  - **Metal performance vs CPU on Apple M1 Max, warm-cache, 1920×1080
    (2.07 MP):**

    | Quality   | CPU      | Metal    | Speedup |
    |-----------|----------|----------|---------|
    | FAST      | 250 ms   | 107 ms   | 2.3×    |
    | BALANCED  | 480 ms   | 150 ms   | 3.2×    |
    | HIGH      | 1010 ms  | 226 ms   | 4.5×    |

    Smaller speedup than the doc's original "5–15×" estimate — the
    M1 Max's BNNS-accelerated CPU backend is genuinely fast.  Metal's
    win grows with quality (4.5× at HIGH where the network is biggest).
    Cold-rebuild is ~200 ms slower on Metal than CPU because of GPU
    pipeline / shader-compile overhead, but the cache from `OIDN-P0-2`
    amortises that across the rasterizer's lifetime.

#### OIDN-P0-4 — Register an error callback + verbose toggle
- **Status:** Shipped (2026-04-29)
- **Owner:** Aravind
- **PR:** —
- **Why (historical motivation):** the original path polled after
  `filter.execute()`. The callback routes subsequent OIDN error codes
  through the RISE log; polling also occurs after filter setup. This is
  not a promise to capture every verbose library diagnostic.
- **What:**
  - Register `device.setErrorFunction(OidnErrorCallback, nullptr)`
    AFTER `ResolveOidnDevice` returns a successfully committed device.
    `TryCreateOidnDevice` polls initial commit errors during resolution;
    failed first attempts are consumed deliberately to avoid logging
    normal fallback as an error. The callback covers subsequent filter
    setup/execution errors; `Denoise()` also polls after filter setup and
    execution. Initial device-commit failures do not reach this callback.
  - Severity mapping: `OIDN_ERROR_CANCELLED` → `eLog_Warning` (we
    don't propagate cancel to OIDN per `OIDN-P1-3` invariant, but if
    OIDN signals it for any reason it's not a fatal condition).  All
    other non-`None` codes → `eLog_Error`.
  - Verbose toggle: defer to OIDN's `OIDN_VERBOSE` env var.  We do
    not call `device.set("verbose", N)` ourselves — setting the env
    var in the shell (e.g. `OIDN_VERBOSE=2 ./bin/rise scene…`) gives
    a knob without baking a build-time level into RISE.
- **Touch:** [OIDNDenoiser.cpp](../src/Library/Rendering/OIDNDenoiser.cpp).
- **Effort:** ~20 min actual.
- **Verification:** confirm callback registers + does not misfire on a
  clean render (no spurious `OIDN [Code]: …` lines in the log when
  nothing is actually wrong).  Provoking real errors is impractical
  without breaking the deliberate code path; the implementation
  follows OIDN's documented C-API contract verbatim.
- **Result:**
  - `make -C build/make/rise -j8 all` clean (no new warnings).
  - `./run_all_tests.sh` clean: **72/72 pass**.
  - Sample render of `scenes/Tests/Geometry/shapes.RISEscene`
    (800×800) produces no `OIDN [...]` callback lines — exactly the
    expected silence on a healthy code path.

### P1 — solid wins, moderate effort

#### OIDN-P1-1 — Inline AOV accumulation + `accurate` prefilter mode
- **⚠ Scope correction, 2026-08-28:** `accurate` is **not** universally the
  better mode.  On hair it is measurably WORSE than `fast` on every metric at
  every sample count — see `OIDN-P1-5` below for the numbers.  The cause is now
  isolated: it is the **aux PREFILTER**, part 2 of this ticket's change, not the
  inline first-non-delta capture (part 1).  With the two prefilter `execute()`
  calls disabled, `accurate`'s capture matches or slightly beats `fast` on the
  hair matrix.  On high-frequency geometry the prefilter blends one sampled
  fibre's albedo/normal into its neighbours', handing the network a guide
  smoother than the truth.  Treat `accurate` as the right default for
  surface-dominated scenes with delta transport (the regime it was built and
  verified for), not as a blanket upgrade.
- **Status:** Shipped (v1 PT Pel on 2026-04-29; v2 BDPT + VCM
  Pel/Spectral on 2026-04-29; spectral PT + `pixelintegratingspectral`
  inline AOV wired 2026-06-02; channel-planned depth + guide
  `AOVBuffers::Plan` added with agent perception).  Supersedes OIDN-P1-4 — inline
  accumulation handles glass refraction probabilistically via
  per-sample `ScatteredRay::isDelta` instead of a separate recursive
  retrace.  v1 shipped the full plumbing + the 3-filter prefilter
  pipeline + first-non-delta AOV recording in `PathTracingIntegrator`
  (used by `pathtracing_pel_rasterizer`).  v2 extends the
  mode-aware AOV walk to BDPT (Pel + Spectral) and VCM
  (Pel + Spectral) by walking the post-trace `eyeVerts[]` vector
  to the first surface in Fast mode or first non-delta surface in Accurate
  mode — exploiting BDPT/VCM's
  reified-path representation so no integrator-signature changes
  are needed.  PathTracingIntegrator's Fast-mode IntegrateRay
  hook intentionally does NOT walk past delta — PT can't reify
  the path the way BDPT/VCM do, and the Accurate-mode inline-
  during-trace path is the principled answer when walk-past
  matters; in Fast mode PT records at the camera ray's first
  hit (using the dielectric's view-dependent albedo for glass,
  white for NULL-BSDF transparency).
- **Owner:** Aravind
- **PR:** —
- **Why:** First-hit retrace AOVs are correct only when the beauty's first hit
  matches the retrace's first hit. They diverge for:
  - Refraction-dominated pixels (glass interiors): beauty sees Fresnel-tinted
    interior color, retrace returns white (NULL-BSDF fallback, see
    [OIDNDenoiser.cpp:222](../src/Library/Rendering/OIDNDenoiser.cpp#L222)).
  - Mirror reflections: retrace albedo is the mirror's surface (~1.0
    dielectric reflectance), not the reflected world.
  - Heavy DOF where the focal surface differs by sample.
  - Any future motion blur (currently RISE doesn't render with shutter, but
    inline accumulation is the only way that scales).
- **What:** Two-part change.
  1. Accumulate albedo + normal during the path trace, on the first
     non-specular vertex, normalized by SPP. Buffers live alongside the
     existing radiance buffer in the rasterizer state. This is the Cycles
     model.
  2. Because those AOVs are now noisy, run two extra OIDN filter passes (one
     each for albedo and normal, in-place) before the beauty filter. Toggle
     between this and the cheap retrace via a `oidn_prefilter` enum (`fast` =
     today's retrace + cleanAux, `accurate` = inline + prefilter).
- **Touch:** integrators (`PathTracing`, `BidirectionalPathTracing`, etc. under
  [src/Library/Rendering/](../src/Library/Rendering/)),
  [AOVBuffers.cpp](../src/Library/Rendering/AOVBuffers.cpp),
  [OIDNDenoiser.cpp](../src/Library/Rendering/OIDNDenoiser.cpp).
- **Effort:** ~1–2 days. Largest item in this list.
- **Verification:** render a glass-heavy scene
  (`scenes/Tests/Materials/glass...` or similar) with `fast` and `accurate`
  prefilters; the latter should preserve refraction tint where the former
  smears. Diff PSNR against a high-spp reference render.
- **Result (v1):**
  - `make -C build/make/rise -j8 all` clean (no new warnings).
  - `./run_all_tests.sh` clean: **72/72 pass**.
  - 3-filter pipeline verified end-to-end on M1 Max + Metal:
    - Cold rebuild with `oidn_prefilter accurate`: ~755 ms (3 filter
      compiles vs 1 in fast).
    - Warm cache hit with `accurate`: ~60 ms (within noise of fast
      mode's 43-67 ms — the prefilter networks are smaller than the
      beauty filter and don't dominate).
    - Cache key extended with `prefilterMode` so toggling the knob
      triggers a clean rebuild without leaking state.
  - Per-sample `ScatteredRay::isDelta` is the principled signal — no
    static `isPureSpecular` check on IBSDF needed (RISE's IBSDF is
    purely an evaluation primitive, sampling lives in shaders).
    Rough dielectrics handled correctly: each sample's Fresnel
    decision flips the per-sample AOV target, averaging to a
    Fresnel-weighted mix that matches the beauty.
  - **v2 scope** (BDPT / VCM / PixelBasedPel first-non-delta hooks)
    is tracked at the bottom of this ticket.
  - **Re-verification on 2026-04-29 after rebase + stash pop:**
    Stash auto-merged with the upstream "Add preview OIDN denoise
    ladder" commit (`6ac3824`) cleanly — both branches' edits to
    `OIDNDenoiser::State`, `Denoise()`/`ApplyDenoise()` signatures,
    and `PixelBasedRasterizerHelper::PrepareRuntimeContext` were
    additive and orthogonal.  Rebuild clean, all 72 tests pass.
    Smoke test on glass scene (200×150, M1 Max + Metal):
    `oidn_prefilter accurate` cold-cache 461 ms (3 commits +
    Metal device init), `fast` cold-cache 197 ms.  The accurate /
    fast ratio holds — accurate is paying for the two extra filter
    commits as designed, not regressing.
- **Result (v2):**
  - **BDPT (Pel)** — `BDPTPelRasterizer.cpp:133` rewritten from
    "use eyeVerts[1]" to a walk-past-delta loop matching
    BDPTSpectralRasterizer's pre-existing pattern.  The walk uses
    `BDPTVertex::isDelta` which carries the per-sample
    `pScat->isDelta` value already populated by `GenerateEyeSubpath`
    at line 2990.  No signature change to the integrator was
    required — BDPT reifies the path into `eyeVerts[]` so the
    walk happens at the rasterizer level after the subpath is
    generated.
  - **BDPT (Spectral)** — already did walk-past-delta as of v1;
    no change needed.
  - **VCM (Pel)** — `VCMPelRasterizer.cpp:348` mirrored to the
    same walk-past-delta pattern as BDPT Pel.
  - **VCM (Spectral)** — `VCMSpectralRasterizer.cpp:366` rewritten
    from "check `eyeVerts[1].isDelta` and silently skip if delta"
    (which was actually a regression in glass scenes — the
    sample's AOV contribution was dropped) to the proper
    walk-past-delta loop matching BDPTSpectralRasterizer.
  - **PathTracingIntegrator** — intentionally NOT changed.
    The Fast-mode `IntegrateRay` hook still records at the
    camera ray's first hit using the dielectric's `albedo()`
    method, which gives the view-dependent Fresnel-tinted
    albedo for glass (better than white-fallback).  The
    Accurate-mode hook in `IntegrateFromHit` continues to
    walk past delta scatters via per-sample `ScatteredRay::isDelta`.
  - The `oidn_prefilter` knob now has consistent semantics across
    all integrators: Fast = 1 OIDN filter (cleanAux=true, AOV
    treated as clean) + cheap AOV recording; Accurate = 3 OIDN
    filters (prefilter passes treat AOV as noisy) + (for PT)
    inline first-non-delta AOV recording.  For BDPT/VCM the AOV
    quality is uniform across modes — the walk-past-delta is
    essentially free since `eyeVerts[]` already exists; the only
    mode-driven difference is the OIDN filter pipeline cost.
  - Build clean, 72/72 tests pass.  Smoke tests on M1 Max + Metal
    at 256×256 with `oidn_prefilter accurate`:
    - BDPT cornellbox + glass spheres: 4.5 s render, 518 ms
      cold-cache denoise.
    - VCM cornellbox + glass spheres: 4.3 s render, 437 ms
      cold-cache denoise.
    - BDPT same scene with `oidn_prefilter fast`: 228 ms denoise
      (vs 518 ms accurate, 2.3× speedup as designed).

#### OIDN-P1-2 — Replace `device.newBuffer + memcpy` with `oidnNewSharedBuffer`
- **Status:** Shipped (2026-04-29; ownership corrected by DL-440 on
  2026-10-03). CPU beauty/output remain shared. Fast aux is input-only and
  shared too; Accurate aux uses reusable owned buffers and one fresh copy
  per supplied guide on every call. GPU retains device-owned buffers and
  uploads/readback. Actual device type selects this path, including CPU
  fallback from `oidn_device auto`.
- **Owner:** Aravind
- **PR:** —
- **Why (historical motivation):** the April implementation sought to avoid
  OIDN color/auxiliary uploads and output readback on CPU by wrapping host
  storage. Image-to-staging and staging-to-image conversions still run.
  The former ~50 MB estimate per 4K RGB Float3 buffer was incorrect; see
  the explicit current byte accounting below.
- **What:** CPU wraps beauty/output and Fast auxiliary inputs directly.
  DL-440 makes Accurate auxiliary buffers owned and copies their const
  inputs each call. GPU keeps the device-owned upload/readback path.
- **Touch:** [OIDNDenoiser.cpp:113](../src/Library/Rendering/OIDNDenoiser.cpp#L113).
- **Effort:** ~1 hour. Subtle aliasing rules — test in/out buffer overlap.
- **Verification:** heap profiler before / after on a 4K denoise.
- **Result:**
  - `OIDNDenoiser::State` gains `useSharedBuffers` (bool, set after
    device commit by introspecting `device.get<int>("type")` == CPU)
    and four `boundXxxPtr` host-pointer trackers.
  - Cache-key extension: when `useSharedBuffers` is true, a change
    in any of (color / albedo / normal / output) host pointer
    triggers a cache miss → filter rebuild against the new pointer.
    In practice the staging vectors (`beautyStaging`, `denoisedStaging`)
    inside State are stable across calls of the same dimensions
    (vector capacity is preserved), and `AOVBuffers` lives on the
    rasterizer for its lifetime, so cache hits are the common case.
  - `Denoise()` rebuild branch: shared mode calls
    `device.newBuffer(host_ptr, bytes)` for color / output / albedo /
    normal (with `const_cast` on the input-only aux pointers — safe
    in Fast mode since OIDN doesn't write through them; in Accurate
    mode this historical implementation wrote into caller aux storage.
    DL-440 corrects that const violation: Accurate aux uses reusable owned
    `newBuffer(bytes)` storage on CPU too, with fresh input copies each call.
    Beauty/output remain shared. Non-shared mode keeps device-owned buffers.
  - Fast CPU skips all input/output copies; Accurate CPU copies each supplied
    auxiliary input and retains shared beauty/output. GPU uploads/readback
    retain their existing behavior.
  - **Historical 2026-04-29 smoke results, before DL-440:** build clean,
    72/72 tests pass. These timings do not measure current Accurate copies.
    Smoke tests on M1 Max:
    - **CPU shared** (`oidn_device cpu`) at 200×150 + glass scene:
      cold-cache 12 ms, warm-cache 5.9 ms.  Log shows
      `[zero-copy shared buffers]` suffix on device creation.
    - **Metal** (`oidn_device auto`, default) at 200×150 + glass:
      cold 209 ms (Metal init dominates), warm 5.2 ms.  No
      `[zero-copy]` suffix as expected.
    - **CPU shared + Accurate prefilter**: 24 ms cold (vs 12 ms
      Fast). The historical prefilter wrote through shared aux aliases;
      DL-440 withdraws that ownership policy for const caller inputs.
  - **Current byte accounting, not measured bandwidth:** one 3840×2160
    Float3 buffer contains `3840 * 2160 * 3 * sizeof(float)` =99,532,800
    bytes (99.5 MB /94.9 MiB). Fast CPU avoids up to four OIDN copies
    (398.1 MB logical copy payload); Accurate shares beauty/output but
    retains up to two owned auxiliary buffers and copies each supplied
    guide once per call. Image/staging conversions remain. No current
    whole-render or bandwidth speed bound is claimed.

#### OIDN-P1-3 — Progress monitor (cancel intentionally NOT wired)
- **Status:** Closed (won't do unless an interactive UI consumer
  arrives) — 2026-04-29.  No call site reads denoise progress
  today; the cancel-no-propagate invariant is documented below
  for future reference if the call gets revisited.
- **Owner:** —
- **PR:** —
- **Project invariant — do NOT propagate cancel to OIDN.** The user
  has explicitly stated a preference for OIDN to keep running on
  partial render results when the user cancels mid-render. Cancelling
  mid-render still produces a useful denoised image of whatever
  samples were collected, which is more useful than aborting the
  denoise and getting nothing. Any progress monitor we register
  must always return `true`. If you find yourself wiring
  `is_cancelled()` through to a `return !cancelled` callback, stop
  and re-read this entry.
- **Why (the kept-around progress part):** On GPU at 4K, denoise can take
  1–3 s; on CPU FAST it's still noticeable. A progress monitor is
  useful for surfacing denoise progress in interactive UI, just not
  for cancellation.
- **What:** Register `oidnSetFilterProgressMonitorFunction` for visual
  progress feedback only. Always returns `true` (continue). Defer
  until there's a concrete interactive UI that consumes the progress
  values.
- **Touch:** [OIDNDenoiser.cpp](../src/Library/Rendering/OIDNDenoiser.cpp).
- **Effort:** ~1 hour, mostly plumbing.
- **Verification:** observe progress callback firing with monotonically
  increasing values during a longer render.
- **Result:** —

#### OIDN-P1-4 — Recurse through specular hits when collecting AOVs
- **Status:** Closed — superseded by OIDN-P1-1 (2026-04-29).  The
  retrace-based recursion would have been a stepping stone toward
  the principled inline-accumulation answer; once we picked the
  inline approach, P1-4's straight-through recursion in the retrace
  pass is no longer the right shape of fix.  The `fast` retrace
  path keeps its existing first-hit-only behavior; the `accurate`
  prefilter mode (P1-1) handles the multi-bounce glass case
  through per-sample `ScatteredRay::isDelta` detection during the
  actual path trace.
- **Owner:** —
- **PR:** —
- **Why:**
  [OIDNDenoiser.cpp:222–226](../src/Library/Rendering/OIDNDenoiser.cpp#L222)
  uses albedo `(1,1,1)` for both NULL-BSDF surfaces and miss pixels. OIDN's
  guidance for sky / miss is `(1,1,1)`, but for refractive surfaces the right
  value is the dielectric's tinted transmittance (or, in the inline-
  accumulation model, advance the ray and accumulate at the *next*
  non-specular hit). A glass sphere with this fallback gets a uniform white
  aux signal where the beauty has caustic / refractive color, which OIDN
  treats as noise.
- **What:** When BSDF is NULL/specular, advance the ray and recurse the AOV
  collection until a non-specular hit (cap at ~8 bounces). This lines up with
  Cycles's "first non-specular vertex" rule. Cheap because it's still in the
  AOV-only retrace pass.
- **Touch:** [OIDNDenoiser.cpp:184–234](../src/Library/Rendering/OIDNDenoiser.cpp#L184).
- **Effort:** ~3 hours.
- **Verification:** same glass scene as `OIDN-P1-1`, comparing first-hit-only
  aux vs. recursive-into-non-specular aux. Save aux as EXR (per
  `OIDN-P2-2`) for visual diff.
- **Result:** —

#### OIDN-P1-5 — Coverage-weighted multi-sample aux accumulation for high-frequency geometry (hair)
- **Status: CLOSED — not the mechanism (2026-08-28).**  Opened and closed the
  same day.  The work was taken up in the hair Phase-4 wave; the write-up with
  every table is [HAIR_FUR_DESIGN.md](HAIR_FUR_DESIGN.md) §6.5 ("Follow-up,
  2026-08-28").  Two findings close it:
  1. **The accumulation this ticket asked for already exists.**  The "captured
     once per pixel" premise below misread the AOV contract: capture is once
     per PATH SAMPLE, and every pixel-based integrator has accumulated across
     all of a pixel's samples — weighted by film weight, normalized at
     resolve — since `OIDN-P1-1` v1/v2 shipped 2026-04-29
     ([PathTracingPelRasterizer.cpp:431-440](../src/Library/Rendering/PathTracingPelRasterizer.cpp#L431)
     inside the per-sample loop, resolved at
     [PixelBasedRasterizerHelper.cpp:1284](../src/Library/Rendering/PixelBasedRasterizerHelper.cpp#L1284)).
     Only estimators with no `PixelAOV` hook (MLT) use the single-capture
     retrace.  There was nothing here to build.
  2. **The deficit is not aux-limited, so no aux change could have closed it.**
     Ablation at 128 spp on the same scene: guides give a gradient-ratio lift of
     0.081 (0.760 with no guides → 0.841 with both) against a deficit of ~0.16;
     the **albedo guide contributes nothing** on a groom (albedo-only 0.757 ≈
     no-guide 0.760 — every fibre shares one melanin colour, so the albedo plane
     is flat); and the aux is already converged at 256 spp while the deficit
     persists.  The residual is OIDN's spatial prior.  (Note for future
     experiments: OIDN rejects a normal guide supplied *without* an albedo guide
     — `InvalidOperation: unsupported combination of input features` — and the
     "denoised" output is then an untouched passthrough.)
- **Shipped from this ticket anyway** (a contract fix, not a fix for the
  symptom): `AOVBuffers::NormalizeSelected` now **renormalizes the accumulated
  normal to unit length**.  The weighted arithmetic mean of unit normals is not
  a unit vector and collapses toward zero as a pixel's samples disagree, which
  is precisely what high-frequency geometry does; OIDN's normal guide is
  contractually unit-length, so it read that shortening as a different surface
  orientation.  This also repairs the agent-perception Normal channel, whose
  `n*0.5+0.5` byte encoding
  ([InMemoryRasterizerOutput.cpp:141](../src/Library/Agent/InMemoryRasterizerOutput.cpp#L141))
  assumes unit normals and was washing multi-surface pixels toward flat grey.
  Guarded by three `FrameStoreTest` checks (unit-length mean, idempotence, and
  an all-miss pixel keeping its zero vector).  Measured effect on the hair OIDN
  matrix: **none, inside the run-to-run band** — kept on contract grounds, not
  on this metric.
- **Also settled here — the `accurate`-is-worse surprise is the PREFILTER, not
  the capture point.**  Running `accurate`'s inline first-non-delta capture with
  the two aux prefilter `execute()` calls disabled restores `fast`-level results
  (128 spp: gradient ratio 0.839 vs `fast` 0.841, RMSE 2.700e-3 vs 2.728e-3;
  256 spp: 0.869 vs 0.856).  So the capture-point difference is
  neutral-to-slightly-positive and prefiltering the aux is the entire penalty:
  on a groom it blends one sampled fibre's normal into its neighbours' and hands
  the network a guide smoother than the truth.  This confirms and sharpens the
  working hypothesis recorded below.  No code change — the interim rule ("do not
  set `oidn_prefilter accurate` on hair") already covers it, and no scene has
  asked for a third prefilter mode.
- **Reopen only if** a scene appears whose aux genuinely *is* the limiter — a
  groom with strongly varying per-strand albedo would be the case to look for,
  since that is the one regime where the (currently inert) albedo guide could
  start carrying structure.
- Historical premise and numbers, kept for the record:
- **Owner:** —
- **PR:** —
- **Why (ORIGINAL PREMISE -- REFUTED, see Status):** The aux contract captures
  albedo/normal **once per pixel**, from a
  single surface.  On a groom, dozens of fibers cross one pixel, so the aux
  buffers are strand-noise-textured and the denoiser is guided by one
  arbitrary fiber.  *(The first sentence is wrong: capture is once per path
  SAMPLE, and per-pixel accumulation has shipped since 2026-04.  The measured
  deficit in the rest of this bullet is real and reproduced; only its
  attribution was wrong.)*  Measured on `scenes/Tests/Hair/hair_styled.RISEscene`
  (256x256, PT, RMSE vs a 2048-spp reference, `pixel_filter box` pinned
  everywhere): denoising holds a **15–18 % mean-gradient deficit vs the
  reference in `fast` mode and 25–30 % in `accurate` mode**, and the deficit
  **does not shrink as spp rises** (fast: 0.824 / 0.843 / 0.854 of the
  reference's gradient energy at 64 / 128 / 256 spp) — a systematic smear of
  real strand structure, not noise removal.  Net RMSE crosses over between 64
  and 128 spp: −17.2 % at 64 spp, a tie at 128, **+20.0 % at 256**, with the
  loss concentrated at strand edges (+25.6 % at 256 spp) while flat regions
  stay roughly neutral.
- **Note — `accurate` is the WORSE mode here, which `OIDN-P1-1` did not
  anticipate.** It loses to `fast` on every metric at every sample count
  (+52.1 % RMSE vs off at 256 spp; 0.703–0.749 gradient ratio).  Working
  hypothesis to test first: `accurate` both captures at the first non-delta
  scatter rather than the first hit AND prefilters the aux buffers, and on
  hair that prefilter blends the one sampled fiber's albedo/normal into the
  background's — making the guide more wrong, not less.  **CONFIRMED and
  narrowed 2026-08-28** (see Status): it is the prefilter alone; the
  capture-point half of the hypothesis is neutral-to-slightly-positive.
- **Touch (as scoped; the accumulation half was already in tree):**
  [AOVBuffers.cpp](../src/Library/Rendering/AOVBuffers.cpp) /
  [AOVBuffers.h](../src/Library/Rendering/AOVBuffers.h) -- what actually
  landed here is the normal renormalization in `NormalizeSelected`.
  Not a hair change.
- **Target (NOT MET, and shown to be unreachable from the aux side):** bring
  `fast`-mode gradient ratio from ~0.85 to within a few
  percent of 1.0 while keeping the flat-region win.  The whole guide channel
  is worth ~0.08 of gradient ratio; the deficit is ~0.16.
- **Interim guidance, needs no code:** on hair scenes do **not** set
  `oidn_prefilter accurate`, and keep `oidn_denoise FALSE` above ~100 spp.
- **Measurement protocol — pin `pixel_filter box` on EVERY scene in the
  comparison, reference included.**  `oidn_denoise TRUE` skips the
  `pFilteredFilm->Resolve()` step (see the §"inline box-filtered" note below
  and `PixelBasedRasterizerHelper.cpp:1300-1320`), so an OIDN-on beauty image
  is box-filtered where an OIDN-off one is filter-reconstructed.  Left
  unpinned, that alone made OIDN-on plain renders read **22–39 % worse RMSE**
  at matched spp in the 2026-08-28 run — a difference with nothing to do with
  the denoiser, which would have been charged to it.  With the pin, the three
  modes' plain renders agree to within 1 %.
- **Effort:** ~1 day plus a re-measure against the same scene set.
- **Result:** Closed as *not the mechanism* -- see Status.  Landed: the normal
  renormalization + three `FrameStoreTest` guards.  Not landed: any change to
  the accumulation itself (it was already correct) and any new prefilter mode
  (no scene has asked).

### P2 — polish

#### OIDN-P2-1 — CLI override flag for denoise
- **Status:** Shipped (2026-11-12). `--denoise` and `--no-denoise`
  (mutually exclusive) are parsed in `src/RISE/CliOptions.h` +
  `src/RISE/commandconsole.cpp` alongside `--camera <name>`, `--width`,
  `--height`, and `--pixel-ar`, and applied post-load via
  `IRasterizer::SetDenoisingOverride` (`Rasterizer.h`, `AutoRasterizer` for
  both `auto_rasterizer` and `auto_spectral_rasterizer` via `mSpectral`, and
  post-resolve `PixelBasedRasterizerHelper` checks), gated by
  `tests/CliOverridesTest.cpp` (`77/0`).
- **Owner:** Aravind
- **PR:** Tier 0.3.3 (`df6877d86`..`HEAD`)
- **Why:** Allows batch sweeps and benchmarks to force OIDN post-process
  denoising on or off from the `rise` / `RISE-CLI` command line without editing
  `.RISEscene` files.
- **Touch:** [CliOptions.h](../src/RISE/CliOptions.h),
  [commandconsole.cpp](../src/RISE/commandconsole.cpp),
  [IRasterizer.h](../src/Library/Interfaces/IRasterizer.h),
  [Rasterizer.h](../src/Library/Rendering/Rasterizer.h),
  [AutoRasterizer.{h,cpp}](../src/Library/Rendering/AutoRasterizer.cpp),
  [CliOverridesTest.cpp](../tests/CliOverridesTest.cpp).
- **Effort:** ~1 hour.
- **Result:** Shipped and covered in `fast` CI (`CliOverridesTest`).

#### OIDN-P2-2 — Write `_albedo` / `_normal` AOVs as separate file outputs
- **Status:** Closed (won't do, low ROI) — 2026-04-29.  No
  concrete debugging request.  Reopen when a real "denoise
  looks wrong on this scene" report arrives that's hard to
  diagnose without aux dumps.
- **Owner:** —
- **PR:** —
- **Why:** Useful for offline debugging when a user reports "denoise looks
  wrong on this scene." Writing the aux passes as `_albedo.exr` /
  `_normal.exr` alongside `_denoised` is a 10-line addition that bypasses
  needing a debugger.
- **Touch:** [PixelBasedRasterizerHelper.cpp](../src/Library/Rendering/PixelBasedRasterizerHelper.cpp)
  output flush region.
- **Effort:** ~30 min.
- **Result:** —

#### OIDN-P2-3 — Expose `inputScale` for extreme-HDR scenes
- **Status:** Closed (won't do, niche) — 2026-04-29.  OIDN's
  auto-exposure (`inputScale=NaN` default) handles all
  observed scenes correctly.  Reopen if a specific extreme-HDR
  pathology is identified.
- **Owner:** —
- **PR:** —
- **Why:** OIDN auto-exposes when `inputScale=NaN`. For scenes with extreme
  luminance (sun disk, point lights with no falloff cap), explicit scaling
  can improve quality. Niche — only matters for power users.
- **Touch:** [OIDNDenoiser.cpp](../src/Library/Rendering/OIDNDenoiser.cpp),
  parser.
- **Effort:** ~1 hour.
- **Result:** —

#### OIDN-P2-4 — `maxMemoryMB` for memory-constrained systems
- **Status:** Closed (won't do, niche) — 2026-04-29.  Apple
  Silicon's unified memory + RISE's typical render scale don't
  hit memory pressure.  Reopen if a memory-bound user reports
  OOM during denoise.
- **Owner:** —
- **PR:** —
- **Touch:** parser + denoiser.
- **Effort:** ~30 min.
- **Result:** —

### P3 — closed (won't do unless circumstances change)

- **OIDN-P3-1 — Custom trained `weights`.** Niche; would require a training
  pipeline. Revisit if a specific render pathology emerges that the
  off-the-shelf model handles poorly.
- **OIDN-P3-2 — Temporal denoising.** OIDN's RT filter is explicitly not
  temporally stable per upstream README. No upstream support to ship against.
  RISE's own answer (2026-11-28) sits around OIDN rather than in it: a fixed
  per-frame sample pattern and the gated `temporal_filter smooth` average of
  the denoised frames ([RENDERING_INTEGRATORS.md](RENDERING_INTEGRATORS.md)
  §6.2, measurements and guidance there).  Feeding OIDN a temporally
  accumulated noisy input was measured and rejected (§6.2).
- **OIDN-P3-3 — Manual tiling with `tileAlignment`/`tileOverlap`.** Only
  matters at >8K resolution on memory-constrained hardware; OIDN's internal
  tiling on GPU already handles the interesting cases.
- **OIDN-P3-4 — `RTLightmap` filter.** RISE doesn't render lightmaps.

---

## Suggested first cut

If only one tier ships, **P0** (quality preset + device caching + Metal
backend + error callback) is roughly half a day of work and delivers:

- 2–10× faster denoise on Apple Silicon (Metal)
- 50–200 ms saved per frame in animations (cached device)
- A `balanced` / `fast` preset for previews
- Diagnostics for when something goes wrong silently

P1 adds correctness wins (inline AOVs, refractive-aux recursion) and is most
meaningful on tricky scenes — schedule when there's a specific firefly /
smear complaint that traces back to bad aux.

---

## Cross-cutting verification

Any P0 or P1 change additionally needs:

- Full `make -C build/make/rise -j8 all` clean (no new compiler warnings per
  [CLAUDE.md](../CLAUDE.md) → "Compiler warnings are bugs").
- `./run_all_tests.sh` clean.
- The five-build-system file-list update if any new source files are added
  ([Filelist](../build/make/rise/Filelist), [rise_sources.cmake](../build/cmake/rise-android/rise_sources.cmake),
  Library.vcxproj, .filters, project.pbxproj — see
  [CLAUDE.md](../CLAUDE.md) → "Source-file add/remove").
- Re-run on a representative scene with `oidn_denoise true` and confirm the
  `_denoised` output matches expectations.

---

## Decision log

### 2026-12-22 — updated to OIDN 2.5.1

- The submodule `extlib/oidn/source` and `extlib/oidn/fetch_prebuilt.sh` are
  at v2.5.1.  An existing install is replaced by running `fetch_prebuilt.sh`
  (or `build.sh`) again.
- **Why.**  On an M5 Max, 2.4.1 on the Metal device returned wrong values in
  the upper image rows at many image sizes, and not the same ones on every
  run ([gpu/MEASUREMENTS.md](gpu/MEASUREMENTS.md) section 1).  The 2.5.0
  release notes list a fix for corrupted output on M5 Pro / Max with Metal.
- **Gate.**  `tests/OIDNDeviceAgreementTest.cpp` denoises the same input on
  the Metal and CPU devices (six sizes, `fast` and `high`) and requires every
  pixel within 5 % and two equal Metal runs.  2.5.1: 0.6 % at most.  2.4.1
  fails it.  It skips where OIDN finds no Metal device.
- **Memory.**  A standalone 1920 x 1080 denoise on Metal (colour + albedo +
  normal, M5 Max) peaks at 1127 MB (`fast`) and 2166 MB (`high`) of process
  footprint, against 798 and 1508 MB with 2.4.1.  RISE does not set
  `maxMemoryMB`.
- **Time** of one execute in the same setup, median of 30, five alternating
  runs on a shared machine: `fast` 7.3 ms before and 7.1 ms after, `high`
  26.7 and 26.3 ms.

Append a dated entry whenever an item ships, gets re-scoped, gets a verdict
from a reviewer, or has its priority moved. Most recent first.

### 2026-11-12 — OIDN-P2-1 shipped (`--denoise` / `--no-denoise` CLI override)
- Reopened and shipped `OIDN-P2-1` as part of Tier `0.3.3` to allow headless
  renders, benchmarks (`--no-denoise`), and A/B sweeps to force OIDN
  post-process denoising on or off without mutating `.RISEscene` files.
- `src/RISE/CliOptions.h` and `src/RISE/commandconsole.cpp` parse mutually
  exclusive `--denoise` / `--no-denoise` flags (rejecting conflicts with exit
  status) and apply `IRasterizer::SetDenoisingOverride(bool enable)` after
  scene load, forwarding through `AutoRasterizer` (covering both
  `auto_rasterizer` and `auto_spectral_rasterizer` via `mSpectral`) into the
  resolved rasterizer and honoring mid-render/post-resolve checks in
  `PixelBasedRasterizerHelper.cpp`.
- Gated in `fast` CI by `tests/CliOverridesTest.cpp` (**77/0**).

### 2026-04-29 — MLT animation rendering with per-frame OIDN denoise
- Closes the "MLT animation gap" called out in the prior animation-
  denoise entry.  `MLTRasterizer::RasterizeSceneAnimation` was an
  empty inline stub before this change — Markov-chain rendering
  doesn't decompose cleanly into per-frame independent renders the
  way PT/BDPT/VCM do, because each chain's PSSMLTSampler carries
  primary-sample-vector state from prior iterations.  This entry
  records the chain-restart design and per-frame OIDN wiring for
  both `MLTRasterizer` (RGB) and `MLTSpectralRasterizer` (spectral).
- **Chain-restart strategy: independent chains per frame ("Strategy
  A").**  Each frame re-runs the full PSSMLT pipeline — bootstrap →
  CDF → chain init → round-based mutations — against the scene
  state at that frame's time.  No chain state carries across
  frames; the bootstrap CDF is intrinsically per-scene and would
  be invalidated by a moved camera or transformed light anyway.
  Considered "Strategy B" (persistent chains across frames with
  adapted mutation parameters) and rejected because:
  1. **Stale geometry warm-up.** A chain's primary sample vector
     represents *the current path in the scene that was active
     when the chain initialized*.  Carrying it forward to a
     different scene state means the chain is warmed up against
     stale geometry, requiring many large-step proposals to find
     new important regions — most "warm-up" benefit is lost.
  2. **Per-scene CDF.** Bootstrap luminance distribution depends
     on visibility/transport at that frame.  Persistent chains
     would still need per-frame bootstrap, so most of the warm-up
     cost is paid every frame regardless.
  3. **Temporal correlation = visible artifacts.**  Persistent
     chains can produce subtly correlated noise across frames
     following the chain trajectory.  Independent chains give
     statistically independent per-frame noise.
  4. **Smaller blast radius.**  Independent chains let us reuse
     the existing `RasterizeScene` semantics per frame; no
     PSSMLTSampler ownership rework, no cross-frame chain
     accounting.
- **Code shape.**  Extracted a protected `RenderFrameOfMLT()`
  helper (and `RenderFrameOfMLTSpectral()` for the spectral
  subclass) that runs the bootstrap → CDF → chain init → round-
  based render and transfers a refcount-1 final image to the
  caller.  Both `RasterizeScene` (still images) and the new
  `RasterizeSceneAnimation` are thin wrappers around the helper:
  - `RasterizeScene` — one helper call, flush at frameIdx=0,
    cancel-still-denoises (per OIDN-P1-3).
  - `RasterizeSceneAnimation` — outer per-frame loop with
    animator `EvaluateAtTime` + `InvalidateSpatialStructure`
    (when keyframed) + `PrepareForRendering` + `SetSceneTime`
    between frames; per-frame `BeginRenderTimer()` so the
    timing telemetry describes each frame independently (Auto uses static
    work since DL-360);
    cancel-mid-frame abandons the frame entirely (no flush, no
    denoise) so the MOV writer's tail stays clean.
- **Per-frame OIDN flow** mirrors `PixelBasedRasterizerHelper::
  RasterizeSceneAnimation`: completed frame →
  `FlushPreDenoisedToOutputs(frameIdx)` →
  `OIDNDenoiser::CollectFirstHitAOVs` (fresh AOV buffer per frame
  on the stack, since MLT doesn't keep a persistent `pAOVBuffers`
  member) → `mDenoiser->ApplyDenoise(...)` →
  `FlushDenoisedToOutputs(frameIdx)`.  This historical entry originally
  pinned MLT to `Fast`; the 2026-07 agent-perception rollout superseded that
  limitation with a bounded Accurate shader retrace and now forwards the
  authored `mDenoisingPrefilter` mode to OIDN.
  Cache hits across frames thanks to OIDN-P0-2 device/filter
  caching — only frame 1 pays the cold-rebuild cost on the same
  rasterizer instance.
- **Cancel semantics align with PT/BDPT/VCM animation.**  Cancel
  during a frame ⇒ abandon the frame (no flush, no denoise) ⇒
  break out of the animation loop.  This is intentionally
  STRICTER than the still-image cancel-still-denoises behavior:
  a half-rendered + half-denoised frame in a movie sequence is
  worse than no frame at all (inconsistent quality across
  frames; MOV writer expects complete tail frames).
- **Out-of-scope for this initial implementation.**  Fields-mode
  rendering (`do_fields=true`) and `Rect`-restricted region
  rendering are accepted at the API for parity with the
  PT/BDPT/VCM animation signature but currently behave as
  full-frame full-image renders — MLT's splat film is global
  (Markov mutations cover the entire screen), so per-row temporal
  field interlacing and tile-restricted dispatch require
  additional design work that's not warranted by current scenes.
  Header docs the limitation; revisit when there's a concrete
  use case.
- **Smoke test.**  3-frame MLT animation on cornellbox_mlt with
  100k bootstrap × 128 chains × 500 mut/pixel × 512² (the test
  scene), with `oidn_denoise true` enabled in a copy and a
  keyframed camera dolly: per-frame "OIDN cache: hit" log lines
  appear after frame 1's rebuild as expected.  Per-frame raw +
  denoised PNG pairs land in the `rendered/` directory with
  the standard `_NNNN` / `_denoised_NNNN` naming.  No MOV writer
  drift; no chain-state leakage between frames (verified by
  diffing per-frame logs — each frame's bootstrap reports a
  fresh normalization constant and chain-init reports fresh
  PSSMLTSampler seeds).
- **Limitations.**  (a) Per-frame bootstrap cost is paid in full
  — for a 100k-bootstrap setting on a complex scene this is
  ~2 seconds per frame of fixed overhead.  Future optimization
  could amortize bootstrap across temporally-similar consecutive
  frames, but that requires a correctness story for moved
  cameras/lights and is deferred.  (b) Light sampler weights
  are NOT rebuilt per frame (consistent with PT/BDPT/VCM
  animation behavior) — `pCaster->AttachScene` is called once
  before the loop.  Keyframed lights with significantly different
  positions across the animation could see slightly suboptimal
  importance sampling at later frames; if observed, escalate to
  a proper per-frame `LightSampler::Rebuild` design (out of scope
  here).
- 72/72 tests pass; build clean (warning-free `make -C build/make/
  rise -j8 all` per CLAUDE.md → "Compiler warnings are bugs").
  No new source files added (logic lives in existing MLT.h/.cpp
  pair), so no five-build-system file-list update needed.

### 2026-04-29 — Per-frame denoise on animation render
- Animation rendering (the `renderanimation` CLI command) previously
  flushed each frame raw; OIDN was never invoked.  This was an
  unintentional gap — there was no design reason animation frames
  shouldn't get denoised, just an asymmetry between
  `PixelBasedRasterizerHelper::RasterizeScene` (which calls
  `ApplyDenoise`) and `RasterizeSceneAnimation` (which historically
  did not).
- Two-part change in `PixelBasedRasterizerHelper`:
  1. **`RenderFrameOfAnimation`** gains the per-frame setup:
     `BeginRenderTimer()` for per-frame telemetry (Auto uses static work
     since DL-360); originally the timing heuristic decided
     each frame independently rather than inflating with cumulative
     animation time; `pAOVBuffers` allocate-or-reset per frame so
     each frame starts with a fresh AOV; AOV normalization after
     the progressive-film resolve (mirroring `RasterizeScene`'s
     progressive branch); and the same `!bDenoisingEnabled` gate on
     `pFilteredFilm->Resolve()` so OIDN sees the inline box-filtered
     estimate, not the wide-filter reconstruction.
  2. **`RasterizeSceneAnimation`** runs the denoise + dual flush
     inside the cancel-guarded block — same shape as
     `RasterizeScene`'s denoise call site.  Each completed frame
     gets `FlushPreDenoisedToOutputs(frameIdx)` →
     `mDenoiser->ApplyDenoise(...)` →
     `FlushDenoisedToOutputs(frameIdx)`.  Cancelled frames neither
     denoise nor flush — they're abandoned in their entirety so
     the MOV writer doesn't see a half-rendered tail and prior
     completed frames play back correctly after the caller
     finalize()s the writer.
- **Cancel semantics intentionally diverge from still images.**
  `RasterizeScene` denoises on cancel (the partial smoothed image
  is more useful for interactive cancel-restart loops than raw
  noise).  `RasterizeSceneAnimation` does NOT — partially-rendered
  frames in a movie sequence have inconsistent quality across
  frames and break MOV writer expectations.  Documented in code
  comment at the cancel-guard.
- **BDPT / VCM:** they use `PixelBasedRasterizerHelper`'s base-class
  `RasterizeSceneAnimation` (no override), so they pick up the
  change automatically.  Their per-pixel `IntegratePixel` is
  invoked through the same animation dispatcher used by PT.
- **MLT animation gap — closed by the next entry above.**
  `MLTRasterizer::RasterizeSceneAnimation` was an empty inline
  stub at the time of this entry.  See "2026-04-29 MLT animation
  rendering" above for the chain-restart design and the per-frame
  OIDN wiring that landed shortly after.
- **Cache hits across frames:** thanks to OIDN-P0-2 device/filter
  caching, only frame 1 pays the cold-rebuild cost on the same
  rasterizer instance.  Subsequent frames (same dimensions, same
  quality, same prefilter) hit the cache and run in ~5–10 ms
  on Metal.  Smoke test (3 frames, M1 Max + Metal, 200×150 glass
  scene): frame 1 cold 208 ms (Metal init dominates), frames
  2 & 3 warm 6 ms / 5 ms.  72/72 tests pass; build clean.

### 2026-04-29 — Cancel-still-denoises: align code with stated invariant
- Found a doc/code inconsistency.  The OIDN-P1-3 entry stated the
  user invariant: *"Cancelling mid-render still produces a useful
  denoised image of whatever samples were collected, which is more
  useful than aborting the denoise and getting nothing."*  But
  `PixelBasedRasterizerHelper::ShouldDenoiseCompletedRender` was
  gated on `bDenoisingEnabled && passCompleted`, so cancelling a
  render mid-flight skipped OIDN entirely and flushed the raw
  noisy partial.  Per the user's verdict ("doc captures intent,
  code should change"), the gate is removed.
- Renamed `ShouldDenoiseCompletedRender(passCompleted, w, h)` to
  `ShouldDenoise()` and dropped now-unused parameters.  The base
  predicate is just `bDenoisingEnabled`; the
  `InteractivePelRasterizer` override stacks
  `mPreviewDenoiseMode != PreviewDenoise_Off` on top.  Header
  documents the new contract — cancellation is *intentionally*
  not consulted.
- Call site in `RasterizeScene` no longer passes `mainPassCompleted`;
  the local is preserved (with a `(void)` cast) so future code can
  log or surface completion state without re-deriving it.
- The OIDN-P1-3 invariant ("if a progress monitor were ever wired
  up, never propagate cancel") still holds — that's a separate
  concern about OIDN's *own* cancel mechanism.  The two-layer
  design (RISE rasterizer cancel, OIDN progress cancel) is now
  consistent: neither aborts denoise.
- Risk acknowledged: cancelled renders may have un-rendered or
  under-sampled tiles where OIDN smears valid data toward zero
  at the boundary.  The user prefers this to no denoise — for
  interactive cancel-restart loops the smoothed partial is more
  readable than raw MC noise.  If the smear ever becomes a
  problem in production batch renders, gate the new behavior
  on a per-rasterizer config flag (e.g.
  `bDenoiseOnCancel = false` for production, `true` for
  interactive).  Not done now; revisit if a concrete complaint
  arises.
- 72/72 tests pass; build clean.  Regression render confirmed
  no change to the completed-render path (Metal cold 214 ms,
  matching pre-change numbers).

### 2026-04-29 — Backlog wrap-up: P1-3 / P2-* closed as not worth doing
- After shipping P0-1..P0-4, P1-1 (v1+v2), and P1-2, the user
  evaluated the remaining backlog and decided none of it is worth
  the effort right now.  Items closed:
  - **P1-3** progress monitor — no current consumer; reopen when
    an interactive UI needs denoise progress feedback.
  - **P2-1** CLI override flag — editing the scene file is
    acceptable friction; the parser surface is already enough.
    *(Reopened and shipped 2026-11-12 in `df6877d86` / `0f39278cb`; see
    `2026-11-12 — OIDN-P2-1 shipped` above.)*
  - **P2-2** aux-buffer EXR dump — no concrete debugging request.
  - **P2-3** inputScale knob — OIDN's auto-exposure handles
    observed scenes; niche.
  - **P2-4** maxMemoryMB knob — Apple Silicon unified memory
    means RISE doesn't hit pressure here.
- The "Why" / "What" sections of each closed entry are preserved
  verbatim so a future reopener has the full context without
  needing to re-derive the design.  Each Status field carries
  the dated rationale and a "reopen if…" trigger condition.
- This closes out the OIDN integration audit started 2026-04-29
  with five P0 + two P1 wins shipped (`9eb9b31`, `dc237d1`,
  `3369f09`, `db50bbe`, plus prior P0 commits).  All future
  OIDN work has its own concrete trigger; the tracker is no
  longer carrying speculative items.

### 2026-04-29 — OIDN-P1-2 shipped (zero-copy shared buffers on CPU device)
- `OIDNDenoiser::Denoise` now uses
  `oidn::DeviceRef::newBuffer(host_ptr, bytes)` (the C++ wrapper for
  `oidnNewSharedBuffer`) on CPU device, eliminating up to 4
  image-sized memcpy operations per Fast denoise (color in, albedo in,
  normal in, output out — each is99.5 MB /94.9 MiB at3840×2160 Float3;
  the former ~50 MB estimate was incorrect). DL-440 keeps
  Accurate auxiliary inputs in owned mutable buffers: up to two extra
  image-sized allocations retained by the cache and two input copies per
  call. No measured end-to-end cost bound is claimed for this correction.
- **Auto-detection over user knob:** mode is decided by introspecting
  `device.get<int>("type") == CPU` AFTER device creation.  This is
  more robust than trusting the user's `oidn_device` parameter
  because `Default` silently picks CPU when no GPU backend is
  loadable (e.g., Mac without the metal device dylib — see
  OIDN-P0-3 install gotcha). The historical log suffix was
  `[zero-copy shared buffers]`; after DL-440 it is
  `[shared beauty/output; Fast aux shared]`, explicitly naming the scope.
- **Cache-key extension for pointer stability:** shared buffers pin
  to a specific host address at filter-commit time; if the caller
  passes a different pointer next call, we must rebuild.  Added
  `boundColorPtr` / `boundOutputPtr` / `boundAlbedoPtr` /
  `boundNormalPtr` to State and treat any mismatch as a cache
  miss.  In practice the State staging vectors (`beautyStaging`,
  `denoisedStaging`) and `AOVBuffers` are stable across calls of
  the same dimensions, so cache hits are the common case.
- **Const-correctness correction (DL-440, 2026-10-03):** the historical
  Accurate shared-aux path violated the public `const float*` contract.
  Accurate now owns mutable auxiliary buffers and copies the supplied
  inputs before each execution, including cache hits. Fast auxiliary
  pointers remain input-only shared buffers; its cast is solely at the
  third-party read-only interface. Caller auxiliary inputs stay unchanged
  on either backend. The former “harmless because AOVBuffers resets”
  justification did not cover direct callers and is withdrawn.
- **GPU path unchanged:** Metal / SYCL / CUDA / HIP devices keep
  the original `newBuffer(bytes)` + `buffer.write` / `read` round
  trip because their memory is not host-mapped.  Smoke test
  confirmed no regression on Metal (cold 209 ms / warm 5.2 ms,
  same as pre-P1-2 numbers).
- 72/72 tests pass; build clean.  No new source files.

### 2026-04-29 — OIDN-P1-1 v2 shipped (BDPT + VCM walk-past-delta AOV)
- BDPT Pel, VCM Pel, and VCM Spectral rasterizers now walk
  `eyeVerts[]` when extracting OIDN AOVs, mirroring the pattern
  BDPTSpectralRasterizer already used. Fast selects the first surface;
  Accurate skips glass / mirror first-hits and selects the first non-delta
  surface so the auxiliary represents the surface visible through the delta
  material. Primary-hit depth, added later for agent perception, is independent
  of this selection.
- **Key insight:** BDPT/VCM reify the path into `eyeVerts[]` so the
  per-sample `isDelta` walk happens after the subpath is generated,
  at zero ray-casting cost.  No integrator-signature changes were
  needed; the original v2 plan (thread `PixelAOV*` through
  `BDPTIntegrator::GenerateEyeSubpath` to plant inline hooks)
  was scrapped in favour of this simpler, equivalent post-walk.
- **PathTracingIntegrator** intentionally not changed.  PT cannot
  reify the path the way BDPT/VCM do; its Fast-mode IntegrateRay
  hook stays at first-hit (using the dielectric's view-dependent
  `albedo()` for glass, which is reasonable — better than
  white-fallback).  Walk-past-delta semantics in PT live in
  Accurate mode where the inline-during-trace hook in
  `IntegrateFromHit` already does this via per-sample
  `ScatteredRay::isDelta`.
- VCM Spectral additionally fixes a small pre-existing issue:
  before v2, glass-front samples silently dropped their AOV
  contribution (the `if v1.isDelta` check guarded against writing
  but didn't fall back to a deeper vertex).  Now the walk
  recovers a useful AOV from the surface behind the glass.
- Smoke tests on M1 Max + Metal at 256×256 with both modes:
  BDPT 4.5 s render + 518 ms accurate / 228 ms fast denoise;
  VCM 4.3 s render + 437 ms accurate.  All 72 tests pass; build
  clean.  No new source files added so the five-build-system
  file-list update from CLAUDE.md does not apply.

### 2026-04-29 — OIDN-P1-1 v1 code complete; OIDN-P1-4 closed as superseded
- New scene-language parameter `oidn_prefilter` (enum: `fast` /
  `accurate`, default `fast`).  Plumbed through the full surface:
  `OidnPrefilter` enum in OidnConfig.h, threaded through every
  IJob virtual + RISE_API factory + Job override + parser Finalize
  call.  (Historical note: MLT originally forced `Fast`; the 2026-07 bounded
  Accurate fallback retrace later removed that limitation.)
- `RuntimeContext` gains `aovPrefilterMode` so integrators that
  inline-accumulate AOVs can branch on it.  Set by the rasterizer's
  `PrepareRuntimeContext` from `mDenoisingPrefilter`.
- OIDN denoiser State extended with `albedoFilter` + `normalFilter`.
  In `accurate` mode they're committed alongside the beauty filter
  during the cache rebuild path and run in-place on the aux buffers
  before the beauty filter executes.  Cache key adds `prefilter`
  field so toggling modes triggers a clean rebuild.
- `PathTracingIntegrator::IntegrateRay` now gates first-hit AOV
  recording on `aovPrefilterMode == Fast`.  In `Accurate` mode the
  hook moves to the scatter sites in `IntegrateFromHit` (multi-
  select + single-select branches) where `ScatteredRay::isDelta`
  is the per-sample signal: first non-delta scatter on a path
  records the AOV at that vertex, walking past glass / mirror.
- Per-sample detection (rather than a static `IBSDF::isPureSpecular`
  check) avoids the brittleness in mixed-Fresnel materials: rough
  dielectrics record at the rough surface or behind it depending
  on each sample's Fresnel decision, averaging to a Fresnel-
  weighted mix that matches the beauty.  Confirmed against
  RISE's `IBSDF` interface — it's purely an evaluation primitive
  (no `Sample` method); scattering decisions live in `IShader` /
  `IShaderOp` and produce `ScatteredRay` records with `isDelta`
  already populated.
- **v1 scope:** `pathtracing_pel_rasterizer` (and any rasterizer
  using `PathTracingIntegrator`) gets the full first-non-delta
  AOV in `accurate` mode.  BDPT pel/spectral, VCM pel/spectral,
  `pixelpel_rasterizer`, and `PixelBasedSpectralIntegratingRasterizer`
  pay the prefilter cost in `accurate` mode but their AOV still
  records at first hit (their integrator chains haven't been
  extended yet).  v2 follow-up.
- **OIDN-P1-4 closed as superseded** — the recursive-retrace
  approach in P1-4 was always going to be a stepping stone.  P1-1's
  inline + per-sample-isDelta is the principled answer; once it
  lands fully (v2), P1-4 has no remaining value.
- **Rebase + ship addendum (same day):** prior to commit, the
  branch picked up an upstream commit `6ac3824 "Add preview OIDN
  denoise ladder"` (interactive viewport denoise capability —
  staging buffers in `OIDNDenoiser::State`, `samplesPerPixel` knob
  on `CollectFirstHitAOVs`).  Stash auto-merged cleanly with all
  P1-1 hunks; both sides' edits to the State struct, denoise
  signatures, and `PrepareRuntimeContext` were additive.  Build,
  72/72 tests, and a glass-scene smoke test (`accurate` 461 ms
  cold, `fast` 197 ms cold on M1 Max + Metal at 200×150) all
  clean.  Committed as a follow-up commit on top of the preview
  ladder.

### 2026-04-29 — OIDN-P0-3 shipped (Metal verified end-to-end via in-tree submodule build)
- OIDN added as a git submodule at `extlib/oidn/source` pinned to
  v2.4.1 (matches the Homebrew bottle version we were already on, so
  no API drift).  `extlib/oidn/build.sh` (macOS / Linux) and
  `.../build.ps1` (Windows) install to `extlib/oidn/install/` with
  the right per-platform device backends compiled in.
- Build-config rewiring: `build/make/rise/Config.OSX` adds an
  `OIDN_PREFIX` variable that prefers `extlib/oidn/install/` when
  present and falls back to Homebrew otherwise.  All 8 affected
  Windows vcxproj files (Library, RISE-CLI, RISE-GUI, 5 Tools/
  test projects) and `build/cmake/rise-tests/CMakeLists.txt` swap
  hardcoded `C:\Dev\oidn-2.4.1.x64.windows\` paths for
  `$(SolutionDir)..\..\extlib\oidn\install\` (Windows) /
  `${RISE_ROOT}/extlib/oidn/install` (CMake).  Hardcoded
  `C:\Dev\GitHub\RISE\bin\` in `Tools/ExrFireflyInspect.vcxproj`
  fixed in the same sweep.
- `build/make/rise/Config.OSX` rpath is `$(abspath ...)` rather than
  the relative path that `$(OIDN_EXTLIB_PREFIX)` would naturally
  produce: dyld interprets non-absolute non-`@token` rpaths
  relative to cwd, which would silently fall through to
  `/opt/homebrew/lib` and load the CPU-only Homebrew OIDN even
  though the Makefile pointed at extlib.  This took ~30 minutes
  to track down; the comment in Config.OSX records the gotcha so
  future agents don't reintroduce it.
- **Threshold recalibration NOT done.**  After measuring
  CPU vs Metal at 1080p (see OIDN-P0-3 result block), the
  speedup turned out to be 2.3–4.5× — much smaller than the
  doc's original 5–15× projection.  More importantly, the
  `r = render_seconds / megapixels` heuristic was originally
  framed as a USER-INTENT signal (short render = preview =
  FAST denoise; long render = final = HIGH denoise), not a
  cost-budget calculation.  Keeping the same thresholds means
  the user gets consistent quality decisions across CPU and
  Metal, with Metal just delivering them faster.  Reopen if a
  real animation flow makes the cost-budget framing more
  important than intent matching.

### 2026-07-26 — OIDN-P0-3 follow-up: the Xcode project was never rewired
- **The macOS GUI — and therefore every shipped DMG — had been
  denoising on the CPU the whole time.**  The OIDN-P0-3 sweep above
  rewired `build/make/rise/Config.OSX`, the 8 Windows vcxproj files and
  the rise-tests CMakeLists to prefer `extlib/oidn/install/`, but
  `build/XCode/rise/rise.xcodeproj` was not in that list.  All 8 of its
  build configurations (4 on the `rise` CLI/library target, 4 on
  `RISE-GUI`) kept `HEADER_SEARCH_PATHS`, `LIBRARY_SEARCH_PATHS` and
  `LD_RUNPATH_SEARCH_PATHS` pointed at `/opt/homebrew` only, so
  `-lOpenImageDenoise` resolved to the CPU-device-only Homebrew bottle
  and `DeviceType::Default` silently returned CPU.  Fixed by putting
  `$(SRCROOT)/../../../extlib/oidn/install/{include,lib}` ahead of the
  Homebrew prefix in all three settings across all 8 configurations —
  the same prefer-in-tree-else-system behaviour Config.OSX gets, since
  a search path that does not exist is simply skipped.
- **Metal Toolchain gotcha (Xcode 26+).**  `extlib/oidn/build.sh` now
  fails on stock Xcode 26 with `cannot execute tool 'metal' due to
  missing Metal Toolchain` — Apple moved it to a separately downloaded
  multi-GB component (`xcodebuild -downloadComponent MetalToolchain`).
  The failure kills only the `OpenImageDenoise_device_metal` target, so
  an unwary retry-with-`-k` would produce a CPU-only install that looks
  successful.  Added `extlib/oidn/fetch_prebuilt.sh` as the alternative:
  it installs Intel's official binary release for the version the
  submodule pins, verified against a pinned SHA-256, cross-checked
  against the submodule tag, and asserts the Metal device module is
  present before declaring success.
- **Release gating.**  `scripts/create_macos_release.sh` builds from a
  detached worktree, which never contains gitignored build output — so
  the Xcode fix alone would still have produced CPU-only DMGs.  The
  script now stages `extlib/oidn/install` into the snapshot, refuses to
  start without a Metal device module in it, verifies after bundling
  that the module actually landed in `Contents/Frameworks`, and records
  the shipped device backends in `Release-Info.txt`.
- **oneTBB: one runtime per process.**  Intel's binary release is
  packaged in OIDN's `OIDN_ZIP_MODE`, which vendors a private
  `libtbb.12.dylib` next to the libraries and gives every module an
  `@loader_path/../lib` runpath.  A source build never installs one — it
  links whatever oneTBB the system provides.  RISE always links
  Homebrew's openpgl, which records an **absolute** dependency on
  `/opt/homebrew/opt/tbb/lib/libtbb.12.dylib`, so with the vendored copy
  in place dyld loaded *two* oneTBB images (verified via
  `DYLD_PRINT_LIBRARIES`) — two thread pools in one process, and nothing
  in the link line can redirect an absolute dependency.  The fix is at
  the install layer, not the link layer: `fetch_prebuilt.sh` drops the
  vendored copy once it has confirmed a system oneTBB with a matching
  `compatibility version` is reachable on the search path the build
  configs already use, so OIDN's `@rpath/libtbb.12.dylib` falls through
  to the same image openpgl uses.  That makes the prebuilt and
  source-built installs behave identically and fixes the make build, the
  Xcode build, and the release at once.  If no compatible system copy
  exists the vendored one is kept (with a warning) — there is no
  duplication in that case anyway, because openpgl could not have loaded
  either.  As a backstop the release bundler also unifies same-basename
  libraries whose LC_ID_DYLIB ABI version pair matches, and hard-fails
  when the versions differ.
- Verified by controlled experiment on an M-series host: with the Metal
  module present, a render with `oidn_device gpu` emits no fallback
  warning and dyld loads
  `libOpenImageDenoise_device_metal.2.4.1.dylib`; hide that one file and
  the identical render logs `OIDN: GPU device requested but unavailable
  in this OIDN install; using CPU`.  `oidnBenchmark` on the same host:
  Metal 27.2 ms/image vs CPU 164.0 ms/image at 1280×720 (6.0×).

### 2026-04-29 — OIDN-P0-3 code complete (Metal-ready, install-gated)
- New scene-language parameter `oidn_device` (enum: `auto` / `cpu` /
  `gpu`, default `auto`).  Plumbed through the same surface as
  `oidn_quality`: `OidnDevice` enum in OidnConfig.h, threaded through
  10 IJob virtuals, 10 RISE_API factories, and all matching Job
  overrides + parser Finalize calls.  The two MLT legacy IJob
  overloads forward `OidnDevice::Auto`.
- `ResolveOidnDevice` honours the knob with try-with-fallback:
  - `Auto`: try `oidn::DeviceType::Default`; silently use whatever
    OIDN picks (Metal where available, CPU otherwise).
  - `GPU`: try Default; if the returned device's actual type is CPU,
    emit a warning so explicit GPU requests aren't silently
    downgraded.  This is the subtle case — Default does NOT fail when
    no GPU backend is loadable; it returns CPU.  We introspect via
    `device.get<int>("type")` after commit.
  - `CPU`: bypass Default entirely.
- The error callback (P0-4) is registered AFTER ResolveOidnDevice has
  returned a working device, not before, so first-attempt failures
  during fallback don't spam the log.
- `std::memcpy(buf.getData(), …)` replaced throughout with
  `buf.write(0, bytes, hostPtr)` / `buf.read(0, bytes, hostPtr)` so
  the same code works on GPU buffers (where `getData()` may return
  NULL).  No CPU regression — the C++ wrapper reduces to memcpy on
  CPU.
- Verified: build clean, 72/72 tests pass.  All three device paths
  produce the right log lines.  Metal selection itself is gated by
  whether the user's OIDN install ships the Metal device dylib — see
  the OIDN-P0-3 ticket result block for the install-gotcha
  workaround.

### 2026-04-29 — OIDN-P0-4 code complete; cancel-doesn't-propagate invariant recorded
- **Registration correction:** the original before-first-commit wording
  in this entry was superseded by P0-3 device resolution. The callback
  is registered only after a working committed device is returned.
  Initial commit errors are polled/consumed during fallback; subsequent
  filter setup/execution errors map to a short name + severity through
  `GlobalLog()->PrintEx(...)`. Verbose diagnostics are a separate surface.
- Verbose: deferred to OIDN's own `OIDN_VERBOSE` env var.  We do not
  override it via `device.set("verbose", ...)` — keeping it as an
  env-var knob is consistent with OIDN's documented control surface
  and avoids baking a level into RISE itself.
- **New project invariant: cancel does NOT propagate to OIDN.**  The
  user has stated explicit preference for OIDN to keep running on
  partial render results when the user cancels.  Cancellation
  produces a useful denoised image of whatever samples were
  collected, which is more valuable than aborting the denoise.  Any
  future progress monitor (`OIDN-P1-3`) must always return `true`.
  This is recorded in the `OIDN-P1-3` ticket body and called out in
  the error-callback docstring so future agents don't accidentally
  wire `is_cancelled()` into a `return !cancelled` callback.

### 2026-04-29 — OIDN-P0-2 code complete
- `OIDNDenoiser` is now a stateful instance class with private opaque
  pImpl `State` holding the cached `oidn::DeviceRef` / `FilterRef` /
  `BufferRef` handles plus the cache key
  `(width, height, hasAlbedo, hasNormal, resolvedQuality, prefilter, requestedDevice)`. Static
  helpers (`ImageToFloatBuffer`, `FloatBufferToImage`,
  `CollectFirstHitAOVs`) stay static — none of them touch device state.
- Cache lifetime: one `OIDNDenoiser*` member on `Rasterizer` base,
  allocated in the constructor and freed in the destructor.  All four
  call sites (PixelBased, BDPT, MLT, MLT spectral) now go through
  `mDenoiser->ApplyDenoise(...)`.  Per-rasterizer ownership means the
  interactive viewport's persistent rasterizer instance reuses the
  same cached state across every viewport-driven re-render.
- Rebuild semantics: any cache-key mismatch tears down the filter and
  re-commits. GPU color/output storage is reallocated when dimensions
  change; toggling aux presence allocates/releases the aux storage.
  CPU shared-buffer handles are rebuilt for configuration/pointer changes.
  Backend changes recreate buffers.  Device is built lazily on first
  denoise and survives filter rebuilds while the backend request is unchanged.
  An idle backend-request change rebuilds device, filters and buffers.
- Device creation logs `OIDN: creating CPU device (cached while backend request is unchanged)`,
  per-render `OIDN cache: rebuild filter (...)` or `OIDN cache: hit (...)`,
  and total denoise wall-clock appended to the existing
  `OIDN denoising complete.` line as `(N.N ms)`.
- Verified: 800x800 back-to-back render shows 94.1 ms cold → 69.7 ms /
  68.2 ms warm (~25 ms saved per frame).

### 2026-04-29 — OIDN-P0-1 code complete (timing policy superseded by DL-360)
- Implementation lands all of: `OidnQuality` enum in
  `src/Library/Utilities/OidnConfig.h`; full plumbing through `IJob.h`,
  `Job.h/cpp`, `RISE_API.h/cpp`; `Rasterizer` base gains
  `mDenoisingQuality` and a `BeginRenderTimer()` /
  `GetRenderElapsedSeconds()` pair; `OIDNDenoiser::Denoise` runs the
  heuristic via `ResolveAutoQuality` and emits the documented log line;
  parser descriptor adds `oidn_quality` enum to `AddBaseRasterizerParams`
  plus the three custom-descriptor chunks (PixelPel, MLT, MLT spectral);
  `ParseOidnQuality` helper warns on typos and falls back to Auto.
- All MLT call paths preserve the existing default-off behaviour for
  `oidn_denoise`; `oidn_quality` parses regardless and is consulted only
  when denoise actually runs.
- Build clean (no warnings).  Regression suite green: 72/72 pass.
  Sample render emits the auto log line as designed.
- Threshold constants (`kAutoFastUntilSecPerMP`,
  `kAutoBalancedUntilSecPerMP`) are `static constexpr` in
  `OIDNDenoiser.cpp` so they're easy to retune from real telemetry.

### 2026-04-29 — OIDN-P0-1 started; auto heuristic agreed (superseded by DL-360)
- Heuristic: `r = render_time_seconds / megapixels`; `r<3` FAST, `r<20`
  BALANCED, else HIGH. Calibrated for Apple Silicon CPU.
- Independent of `oidn_denoise`: `oidn_quality` is parsed and stored even
  when denoise is off (kept for MLT consistency).
- New enum: `OidnQuality { Auto, High, Balanced, Fast }`. Default `Auto`.
- Replaces OIDN's `DEFAULT` constant from the public surface (it was just
  an alias for HIGH; `Auto` is more useful as a default).
- Note added to `OIDN-P0-3` (Metal): when GPU backend lands, thresholds
  need recalibration — likely 0.5 / 4 s/MP given GPU speedup.

### 2026-04-29 — initial audit
- Created this document from a full audit of the OIDN integration vs. OIDN
  2.4.1 documentation and the Cycles `denoiser_oidn.cpp` reference.
- Confirmed the BDPT pre-splat denoise ordering and the MLT default-off
  behaviour are load-bearing per upstream guidance on splatting; do not
  regress.
- Confirmed `cleanAux=true` is **legitimate** in RISE because AOVs come from
  a deterministic 4-spp retrace, not from MC accumulation. This is unusual
  and worth preserving even when `OIDN-P1-1` lands (the `fast` retrace path
  should remain the default).
- All P0/P1/P2 items above are open; nothing shipped yet.

---

## Shipped log

- **2026-04-29 — `OIDN-P0-1` (`oidn_quality` preset + `auto`):** Added `oidn_quality` (`auto` / `high` / `balanced` / `fast`, default `auto`) across rasterizer chunks, `IJob`, and `OIDNDenoiser::Denoise`. Updated on **2026-10-02 (`DL-360`)** from wall-clock timing to deterministic `workPerMegapixel` (`configured_spp * family_cost`) policy thresholds (`< 3` FAST, `< 20` BALANCED, `>= 20` HIGH).
- **2026-04-29 — `OIDN-P0-2` (per-rasterizer device + filter cache):** Cached OIDN device, filter, and buffer handles on `Rasterizer` keyed by `(width, height, hasAlbedo, hasNormal, resolvedQuality, prefilter, requestedDevice)`, eliminating repeated kernel/network commit overhead across interactive and multi-frame renders.
- **2026-04-29 — `OIDN-P0-3` (`oidn_device` + Apple Silicon Metal backend):** Added `oidn_device` (`auto` / `cpu` / `gpu`, default `auto`) with `ResolveOidnDevice` fallback introspection, `buf.write` / `buf.read` GPU-safe transfers, and in-tree Metal-enabled OIDN build support (`extlib/oidn/install/`).
- **2026-04-29 — `OIDN-P0-4` (error callback + `OIDN_VERBOSE` pass-through):** Registered `OidnErrorCallback` after device resolution and polled post-setup / post-execute errors into RISE's `GlobalLog()`.
- **2026-04-29 / 2026-06-02 — `OIDN-P1-1` (inline AOV accumulation + `oidn_prefilter`):** Shipped `oidn_prefilter` (`fast` / `accurate`) and 3-filter auxiliary prefiltering alongside inline AOV accumulation across Pel PT (v1, 2026-04-29), BDPT + VCM Pel/Spectral (v2, 2026-04-29), and Spectral PT + `pixelintegratingspectral` (2026-06-02), later extended with channel-planned `AOVBuffers::Plan` (albedo/normal guides + depth).
- **2026-04-29 / 2026-10-03 — `OIDN-P1-2` (CPU `newSharedBuffer` zero-copy + `DL-440` ownership fix):** Replaced host `memcpy` staging on CPU devices with shared buffers for beauty/output and `fast` aux inputs; `DL-440` (2026-10-03) switched `accurate` aux prefilter buffers to reusable owned storage with per-call input copies so const caller guides are never mutated in place.
- **2026-11-12 — `OIDN-P2-1` (`--denoise` / `--no-denoise` CLI flags):** Added mutually exclusive `--denoise` and `--no-denoise` headless CLI overrides (`CliOptions.h`, `commandconsole.cpp`, `IRasterizer::SetDenoisingOverride`, `AutoRasterizer` for both `auto_rasterizer` and `auto_spectral_rasterizer`), gated by `tests/CliOverridesTest.cpp` (**77/0**).
