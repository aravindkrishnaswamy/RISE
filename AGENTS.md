# RISE Agent Guide

Navigation aid for LLM-powered contributors. Use [README.txt](README.txt) for historical user context, [README.md](README.md) for the repo map, and [docs/README.md](docs/README.md) for deep dives and roadmap docs.

## Doc Split

- `README.md`: repo map, read order, and canonical command quick reference
- `AGENTS.md`: agent-focused working model, invariants, and change checklist
- `CLAUDE.md`: Claude companion and chronological invariant/correctness-debt closure log
- `docs/ROADMAP.md`: prioritized next-steps implementation roadmap
- `docs/*.md`: focused design notes and forward-looking plans

## Start Here

- Public external construction API: [src/Library/RISE_API.h](src/Library/RISE_API.h)
- High-level convenience interface: [src/Library/Interfaces/IJob.h](src/Library/Interfaces/IJob.h)
- Main assembly implementation: [src/Library/Job.cpp](src/Library/Job.cpp)
- Runtime scene object: [src/Library/Scene.h](src/Library/Scene.h)
- Canonical scene parse/derive path: [src/Library/Cst/Cst.cpp](src/Library/Cst/Cst.cpp)
- Scene chunk registry: [src/Library/Parsers/ChunkParserRegistry.cpp](src/Library/Parsers/ChunkParserRegistry.cpp)
- Pixel render loop: [src/Library/Rendering/PixelBasedRasterizerHelper.cpp](src/Library/Rendering/PixelBasedRasterizerHelper.cpp)
- Iterative PT integrator: [src/Library/Shaders/PathTracingIntegrator.h](src/Library/Shaders/PathTracingIntegrator.h)
- Main CLI entry point: [src/RISE/commandconsole.cpp](src/RISE/commandconsole.cpp)

Simulation work (cloth, rigid, liquid, fire, groups, caches): read [docs/SIMULATION_SOLVER_CONTRACT.md](docs/SIMULATION_SOLVER_CONTRACT.md), [docs/SIMULATION_GUI_STATUS.md](docs/SIMULATION_GUI_STATUS.md), and [docs/SIMULATION_PERFORMANCE.md](docs/SIMULATION_PERFORMANCE.md). Fire/smoke solver specifics and open problems live in [docs/FIRE_SMOKE_STATUS.md](docs/FIRE_SMOKE_STATUS.md).

Large models that are not in the repository (New Sponza, the XYZ RGB scans, `models/risemesh/internal`) have one shared home in the owner's Google Drive: read [docs/LARGE_ASSETS.md](docs/LARGE_ASSETS.md) before downloading one or reporting it missing.

Active work is mainly in `src/Library`, `src/RISE`, `scenes/FeatureBased`, `scenes/Tests`, `tests`, and `build/make/rise`. `src/DRISE`, `src/PRISE`, `src/3DSMax`, `build/VS2005` and the SGI / Solaris make configs are FROZEN legacy surfaces (kept, unsupported, may not build; docs/LEGACY_DEPRECATION_ASSESSMENT.md §13), and `src/RISE/risempi.cpp` is a legacy sidecar.

## Core Mental Model

1. `commandconsole.cpp` creates a `Job`.
2. `Job::InitializeContainers()` creates the `Scene` plus all named managers and installs default null assets and default shader ops.
3. A parser loads a `.RISEscene` or script into the `Job`.
4. The `Job` wires cameras, geometry, painters, materials, lights, shaders, photon maps, rasterizer state, and outputs together by name.
5. The rasterizer attaches the `Scene` to a `RayCaster` and renders through a raster sequence.
6. If an irradiance cache exists and is not precomputed, the pixel renderer performs a dedicated irradiance pass before the normal pass.

## Repo-Specific Invariants

- The primary external construction boundary is the C-style API in `RISE_API.h`, even when higher-level wrappers exist.
- `IJob` is the easiest high-level way to understand how external code is expected to build scenes.
- `Job::SetPrimaryAcceleration()` replaces the object manager. Calling it after adding objects discards them. Default since 2026-05 is **top-level BVH4** (SAH-binned, BVH4 SIMD collapse — same `BVH<>` template as the per-mesh accelerator) with leaf cap 4 and depth cap 32. Pre-2026-05 was no top-level structure (linear loop). Constructor flag `bUseBSPtree` is the historical name; semantically it now means "build a top-level BVH" (the BSPTreeSAH path was removed when ObjectManager moved to `BVH<>`). See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) "Top-Level Acceleration (TLAS)" and the BVH retrospective Tier D1 entry.
- Most scene elements are named and stored in managers. Parser chunks usually resolve dependencies by name through those managers.
- `Job::InitializeContainers()` installs `"none"` defaults for a null material and null painter, and also creates several default shader ops.
- Native scenes use the header `RISE ASCII SCENE 7` (post-CST-cutover). The
  version-agnostic CST parser can tokenize a transitional `6` header, but the
  native-v7 gate rejects legacy streaming constructs. v5 scenes (legacy:
  width/height/pixelAR authored inside camera chunks) must be migrated — see
  the `Build And Test` migration recipe below.
- In `.RISEscene` files, chunk braces must appear on their own lines.
- The legacy streaming language (`$(...)`, macros, `FOR` / `ENDFOR`, and
  render-affecting `>` directives) was retired in the July 2026 CST cutover.
  Native scenes use CST `expr(...)` values and document-level `let` constants.
  See [src/Library/Parsers/README.md](src/Library/Parsers/README.md).
- Tests are standalone executables, not a framework-based suite.
- Two rendering pipelines exist: **shader-dispatch** (RayCaster → ShaderOp chain; its user-facing chunks -- `pixelpel_rasterizer`, `pixelintegratingspectral_rasterizer`, the chain ops, photon maps, MLT -- are FROZEN since 2026-10-09, docs/SCENE_CONVENTIONS.md §11.4) and **pure integrator** (PathTracingIntegrator called directly by `pathtracing_pel_rasterizer`, `pathtracing_spectral_rasterizer`, and `hyperspectral_radiometric_rasterizer`). Changes to path tracing logic should go in `PathTracingIntegrator`, which serves both pipelines.
- **OIDN + FilteredFilm invariant**: When OIDN denoising is enabled, the filtered film resolve is skipped. OIDN needs raw MC noise, not filter-reconstructed images. See `docs/ARCHITECTURE.md` for details.
- **Interactive viewport parity invariant**: macOS (`build/XCode/rise/RISE-GUI/Bridge/RISEViewportBridge.mm`), Windows (`build/VS2022/RISE-GUI/ViewportBridge.cpp`, unmaintained: best effort, not gated), Android (`android/app/src/main/cpp/RiseBridge.cpp`), and the Blender add-on's Rendered viewport (`rise_blender_viewport_*` in `src/Blender/native/rise_blender_bridge.cpp`) must use the same interactive render pipeline. Shared preview shading / AO / rasterizer behavior belongs in `src/Library/Rendering/InteractivePelRasterizer.{h,cpp}` (currently `CreateInteractiveMaterialPreviewPipeline`) rather than platform bridges. Platform bridge code should only adapt frame delivery and UI lifecycle.
- **No path-tree branching at multi-lobe vertices (excised 2026-05)**: `branching_threshold` and deterministic subpath splitting across PT, BDPT, VCM, MLT, and uniform-mode SMS were completely removed after deterministic Fresnel splits were shown to bias BDPT `MISWeight` ratios on SDS regions and lose wall-clock-normalized variance in PT. All integrators use stochastic single-lobe selection (`ScatteredRayContainer::RandomlySelect`) with `kray / selectProb` compensation and aggregate `ISPF::Pdf()` MIS partners. Scenes authoring `branching_threshold` fail to parse; the retired `branch` flag on `PathTracingShaderOp` / `DistributionTracingShaderOp` is silently ignored by the parser; photon tracers retain their own separate `bBranch` parameter.
- **Silent-negative pixel detector**: `FileRasterizerOutput::WriteImageToFile` scans the image at output time and warns if any pixel has a negative channel. Common cause: pixel reconstruction filter with negative side lobes (Mitchell/Lanczos) interacting with bright neighbors. Implementation: `src/Library/Utilities/RasterSanityScan.h`. Unit test: `tests/FileRasterizerOutputShimTest.cpp`. If the warning becomes noise on a specific scene, switch that scene's `pixel_filter` to `gaussian` / `triangle` / `box`.
- **Thread priority invariant (LOAD-BEARING)**: `GlobalThreadPool()` is topology-aware — every P-core gets a render worker, every E-core except `render_thread_reserve_count` (default 1) also gets one. Workers use `QOS_CLASS_USER_INITIATED` on macOS and `sched_setaffinity` on Linux/Windows to stay on fast cores. Benchmarks MUST set option `render_thread_reserve_count 0` to use every core — otherwise 1 E-core is reserved for the OS and wall-time looks ~10 % slower. Never put all workers at `QOS_CLASS_UTILITY` / `BELOW_NORMAL` thinking it's "nicer" — the old bug cost 2–4× real throughput on Apple Silicon. Full rationale in [docs/PERFORMANCE.md](docs/PERFORMANCE.md) "Thread priority policy."
- **Path-dependence containment (Part 0, 2026-11)**: Non-physical view/ray shading signals (`osl_layer_weight`, `osl_fresnel`, `osl_is_camera_ray`, `osl_backfacing`) and spatially varying SSS `MixMaterial` weights propagate `RISE::PathDependence` flags (`IPainter::GetPathDependence()`, `IScalarPainter`, `IRayIntersectionModifier`, `IMaterial`). `osl_ao` is physically based (`kNone`). `ObjectManager::PrepareForRendering()` emits a one-shot load warning and excludes flagged casters from SMS; `AutoRasterizer` routes flagged scenes to PT; `BDPT`, `VCM`, and `MLT` refuse flagged scenes (`MLT` also refuses `MixMaterial`); OpenPGL path guiding skips flagged hits. Every new composite painter, modifier, or material MUST forward `GetPathDependence()` from its children/painters; a composite PAINTER must also forward `ReadsWorldPosition()` (DL-292; `AbiAndCodeInvariantsTest` `dl292-forwarding` checks `src/Library/Painters/*.h`).
- **Interface ABI, hot-struct layout, and TLS invariants**:
  - Do NOT grow `ICamera`'s vtable for helper queries — use `dynamic_cast<const CameraCommon*>` helpers (e.g., `BDPTCameraUtilities`, `OslBuiltins::QueryCameraFrame`).
  - `IJob` is append-only at the tail; keep `tests/IJobVtableManifest.txt` updated in lockstep.
  - Keep `RayIntersectionGeometric` cold/optional pointers (`pmxObjectToWorld`, `pCamera`, `pObjectInfo`) at the tail and pack bools together. Never add `mutable` scene pointers on `ObjectManager` (stamp `ri.geometric.pCamera` at ray-cast entry points).
  - Do NOT add hidden `static thread_local` caches outside `ExpressionMemo::Tables` (trivially default-constructible, `<= 4096 B` per thread, invalidated in `ExpressionMemo::Refresh()`).
  - Gate per-ray hot-path checks behind single relaxed atomics (`SurfaceSignalSelfExclusionActive()`, `IMaterial::AnyAlphaMaterials() || IMaterial::AnyMixMaterials()`).
- **Camera `near_clip` (Option A) contract**: Primary camera rays advance their origin by `tNear` to the planar near-clip plane; `BDPT`/`VCM` keep unclipped `eyeVerts[0]` position, reject `t==0`/`t==1` vertices before the plane (`BDPTCameraUtilities::IsPointPastNearClip`), test visibility against `ApplyNearClipToConnectionEndpoint` while keeping `dist`/`We`/`G` unclipped; AOV depth adds `+ tNear` back so depth matches true unclipped distance from the camera eye/lens.
- **Blender `.RISEscene` export invariant (bridge ABI v28)**: `rise_blender_export_scene` writes the render's own translation -- the bridge records one chunk per registration through the `rec::` wrappers (or a `Record*` call) in `src/Blender/native/rise_blender_bridge.cpp`. Any new bridge registration needs its `rec::` wrapper or `Record*` call AND a case in `tests/BlenderBridgeExportTest.cpp`, which checks that every entity in the job's eight enumerable managers (painters, scalar painters, materials, modifiers, geometries, objects, lights, shaders) exists by name in the reloaded export and that the export renders the bridge's image; a record that changes neither a name nor the image needs its own text check. The test also checks the rasterizer and camera chunk kinds; media, cameras, shader ops and functions only through the references that would fail the load; VDB volumes are not covered (the test is built without the bridge's OpenVDB support). CLAUDE.md carries the same rule.
- **Cycles/OSL strict-FP32 & third-party notice invariant**: Code ported from Blender/Cycles SVM/OSL MUST live in a dedicated strict-FP32 TU (`src/Library/Utilities/Osl*.cpp`, compiled without `-ffast-math` across all 5 build projects) with an Apache-2.0 attribution header, registered in `licenses/Cycles-NOTICE.txt` and `licenses/README.md`, and checked by `python3 tools/test_third_party_notices.py`.

## Agent Surface

Design and rationale: [docs/agentic-redesign/92-external-harness-surface.md](docs/agentic-redesign/92-external-harness-surface.md); user-facing connect guide: [docs/EXTERNAL_HARNESS.md](docs/EXTERNAL_HARNESS.md).

- **The MCP surface is the growth path; the in-app harness is FROZEN (owner decision 2026-12-10).** `AgentChatLoop`, `AgentChatCodecs`, `ChatHttpTransport` / `TlsTransport*`, the chat-side system-prompt and skill-index assembly, doc 71/91 compaction, the staged build protocol (docs 78/83), the provider-calling verbs, the live-provider paths of `AgentEvalRunner`, and the GUI chat keep compiling, keep their tests green and stay available to GUI users. Allowed: crash, security and regression fixes. Not done any more: provider quirks, context-lifetime rules, new phases or gates, new provider-calling verbs. Each frozen file carries a banner naming doc 92 S13.
- **New capability = verb + skill (+ observation tool).** A deterministic MCP verb in `AgentMcpAdapter` (annotated, within the description budget below), guidance in `skills/tools/<verb>.md` (served as `read_skill{name:"tool:<verb>"}`), runtime skills in `skills/agent/`, and observation tools. `kToolDefs` (the in-app chat table in `AgentChatCodecs.cpp`) grows only on explicit owner request: `AbiAndCodeInvariantsTest` check (14) pins its count and names, and a new entry fails it on purpose. Update the pin (and the tool-count assertions in `AgentChatLoopTest`) in the same commit only when the owner has ruled that a tool joins the in-app harness.
- **Parity with the in-app agent (doc 93).** A committing external session (Headless, GUI Full control) can do everything the in-app agent can; [docs/agentic-redesign/93-external-harness-parity.md](docs/agentic-redesign/93-external-harness-parity.md). `AgentMcpAdapterTest` [P6] fails when a `kToolDefs` tool is not listed and routable for both, except entries in its reasoned exception list; an exception that has become false fails too. An external session refuses an argument the tool's listed schema does not declare (-32602), so a new parameter must be in the schema `tools/list` serves (a hidden one is refused). The working rules the in-app system prompt carries live for harnesses in `skills/agent/working-with-rise.md`; `tools/harness_stress.py <rise>` drives a whole session against a binary (about 3 seconds). Under GUI Full control a harness also drives the window ([doc 94](docs/agentic-redesign/94-driving-the-app.md): open/new/close, undo/redo, timeline, view/select, graph, animation and region render jobs, live record/reset); the user-only controls (Harness access mode, Revoke, approvals, keys) are unchanged.
- **Session classes.** `McpSessionClass` is `InProcess` (tests, in-app), `Headless` (`rise mcp --scene`, `--agent-stdio --mcp`, `--agent-http`), `GuiReview` (propose, human approves) or `GuiFull` (trusted local harness, visible and revocable). It is fixed at construction and nothing on the wire changes it. External sessions are pinned to REFINING (arc 83): the staged build is offered (`file_build_plan` and its verbs) and never compelled (doc 93 P4), and the five clean-room passes hand their prompt to the harness instead of calling a provider (doc 93 P2).
- **Annotate what an operator can unlock, hide what a class can never route.** `tools/list` is "advertised iff routable for this session" (`IsRoutableTool`), every tool carries MCP annotations, and descriptions are budgeted (description <= 400 chars, each property description <= 120 chars, with a byte gate per class in `AgentMcpAdapterTest`). Move explanatory prose to `skills/tools/`; keep error-preventing gotchas in the description.
- **Output paths are contained.** Any new parameter that names a location the engine WRITES (render output, simulation cache, checkpoint) must set `ParameterDescriptor::outputPath`, or an external session could point it outside the project root. `ProjectRootJail` (`openat`-verified, no symlinks, own-file tracking) is the only way a verb writes files itself. `AbiAndCodeInvariantsTest` check (13) is the tripwire.

## Reference Counting

- Many core classes derive from `Implementation::Reference` and use explicit reference counting.
- Managers usually `addref()` on insertion and release on shutdown.
- Before changing lifetime behavior, inspect [src/Library/Utilities/Reference.h](src/Library/Utilities/Reference.h), [src/Library/Interfaces/IManager.h](src/Library/Interfaces/IManager.h), and [src/Library/Managers/GenericManager.h](src/Library/Managers/GenericManager.h).

## Change Checklist

- New render feature: implement the class, expose it through `RISE_API` if externally constructible, add a tail-appended `IJob` / `Job` wrapper if needed (with `RISE::SetFinalizeDiagIfEmpty` on every error return and `tests/IJobVtableManifest.txt` updated), register a scene chunk if user-authored (updating `tests/SceneEditorSuggestionsTest.cpp` keyword count), wire GUI/SceneEditor/CST parity (`MaterialIntrospection` / `CameraIntrospection` / `EntityTemplates` / `ConnectionLegality` / `MaterialPreview` / `PainterPreview` / `InteractivePelRasterizer` / `SnapshotLeafClone` / `tests/CstRenderEquivalence.h`, plus `Cst.cpp` `ComputeChunkRefs` / `DocRename` / `IsGraphAffectingParam` for any custom String references, and resolved-config provenance in `Job.cpp` / `PixelBasedRasterizerHelper.cpp` / `FrameStore.cpp::ValidateCameraSchema` / `tests/AbiAndCodeInvariantsTest.cpp` for camera/film/rasterizer parameters), forward `GetPathDependence()` if material/painter/modifier, add a sample scene, add a focused test, and update **every** build project for new `.cpp` / `.h` files (see next item).
- **Adding a scene chunk OR a parameter to an existing chunk**: chunk parsers are descriptor-driven (since 2026-04). Each `IAsciiChunkParser` overrides `Describe()` (returns a `ChunkDescriptor` that enumerates every accepted parameter) and `Finalize(const ParseStateBag&, IJob&)` (reads typed values out of the bag and emits the `pJob.AddX` call) — no chunk parser overrides `ParseChunk` directly; the default impl dispatches via the descriptor. The descriptor IS the parser's accepted-parameter set, so drift between "what gets parsed" and "what the syntax highlighter / suggestion engine advertise" is structurally impossible. To add a new chunk: define a new `IAsciiChunkParser` subclass (`Describe` + `Finalize`) in `ChunkParserRegistry.cpp` and register it in `CreateAllChunkParsers()`; both syntax highlighters and the scene-editor suggestion engine pick it up automatically. To add a parameter: append one entry to the chunk's `Describe()` parameter list and read it via `bag.GetX(...)` in `Finalize`. Full how-to (with skeleton, helper-template catalog, and `ParseStateBag` accessor reference) lives in [src/Library/Parsers/README.md](src/Library/Parsers/README.md). The architecture overview is documented in the header of [src/Library/Parsers/ChunkParserRegistry.cpp](src/Library/Parsers/ChunkParserRegistry.cpp).
- **Adding OR removing a source file anywhere under `src/Library/`**: the three maintained build lists (`Filelist`, Android `rise_sources.cmake`, Xcode `project.pbxproj`) must be updated in lock-step, whether you are adding new files or deleting existing ones. **Windows (VS2022) is UNMAINTAINED (owner directive): the two `build/VS2022/Library` entries are optional best effort; `BuildParityTest` only prints their drift.** None of the lists auto-discovers files:
  - `build/make/rise/Filelist` — SRCLIB sub-list for `.cpp` (the canonical Unix/Linux build).
  - `build/cmake/rise-android/rise_sources.cmake` — `RISE_LIB_SOURCES` list for `.cpp` (Android NDK build, mirrors `Filelist` SRCLIB by hand). The Android Gradle build reads this via `build/cmake/rise-android/CMakeLists.txt`; no other file in `android/` references the library source list.
  - `build/VS2022/Library/Library.vcxproj` — `<ClCompile>` for `.cpp` and `<ClInclude>` for `.h` (Windows build, tracked in git; optional, unmaintained).
  - `build/VS2022/Library/Library.vcxproj.filters` — same entries with `<Filter>` tags mirroring the existing folder taxonomy. Keep `.cpp` in `ClCompile` and `.h` in `ClInclude` so Visual Studio's Solution Explorer tree matches what's actually built.
  - `build/XCode/rise/rise.xcodeproj/project.pbxproj` — `PBXFileReference` + `PBXBuildFile` + group + build-phase entries. When removing a file, every matching ID must be deleted from the `PBXBuildFile` section, the `PBXFileReference` section, the containing `PBXGroup`, and the `Sources` / `Headers` build phases (there is one pair per target — library + GUI — so removals typically touch each ID in two places in each section).
  - A GPU kernel (`src/Library/RenderCore/metal/*.metal`) goes into `SRCMETAL` in the Filelist and, in `project.pbxproj`, into a `PBXFileReference` and the `inputPaths` of all three "Compile GPU Kernels" phases, never into a `Sources` phase. A kernel header (`RenderCore/kernel/*.h`) needs no entry in the Filelist. Details: [docs/gpu/KERNEL_BUILD.md](docs/gpu/KERNEL_BUILD.md) section 2; `BuildParityTest` checks both.
  - Exclusions: `ManagedJob.cpp` (C++/CLI only), Windows-only files (`Utilities/Threads/ThreadsWin32.cpp`, `Utilities/Log/Win32Console.{cpp,h}`, `Rendering/Win32WindowRasterizerOutput.cpp`, `Agent/TlsTransportWin.cpp`), Apple-only files (`Agent/TlsTransportMac.mm`), `pch.cpp` (VS precompiled header), `Agent/TlsTransportUnsupported.cpp` (non-Apple/non-Windows stub, including Android/Linux), `Rendering/PixelBasedSpectralIntegratingRasterizerRGB.cpp` (included template TU, `<ExcludedFromBuild>` in VS), the `Utilities/Communications/*` DRISE socket stack (out of Android cmake), and 10 historical frozen `.cpp` TUs still listed only in `Library.vcxproj`/`project.pbxproj` (`DetectorSpheres/{AdaptiveDetectorSphere,CircularDiskDetector}.cpp`, `Functions/{CubicFunction,KleinBottleParametricFunctions,LinearFunction,ParametricSurface,QuadraticFunction,QuarticFunction}.cpp`, `Geometry/TriangleMeshLoaderPSurf.cpp`, `Utilities/Math3D/Math3D.cpp`) follow platform-specific inclusion — everything else under `src/Library/` MUST appear in all three maintained build lists (mechanically enforced by `tests/BuildParityTest.cpp`; the two VS2022 files are optional and their drift is informational).
- When a change is wider than just `src/Library/` (new parser chunk, new API, new test, etc.), also update the other surfaces the feature touches: `src/Library/RISE_API.{h,cpp}`, `src/Library/Interfaces/IJob.h`, `src/Library/Job.{h,cpp}`, `src/Library/Parsers/ChunkParserRegistry.cpp`, `tests/` and its build rules in `build/make/rise/Filelist`, and the relevant scene coverage under `scenes/`.
- **Integrator wavelength variants — check ALL three (Pel / NM / HWSS) on any fix or feature**: integrators (PT, BDPT, VCM, MLT, …) are implemented as parallel RGB-per-lobe (`Pel`, e.g. `IntegrateFromHit`), single-wavelength (`NM`, e.g. `IntegrateFromHitNM`), and hero-wavelength spectral sampling (`HWSS`, e.g. `IntegrateFromHitHWSS`) variants in the same file. They diverge in subtle ways — e.g. NM and HWSS sites must call `RandomlySelect(xi, true)` so lobe selection uses spectral `krayNM` weights matching the spectral selectProb compensation, while Pel uses `RandomlySelect(xi, false)` for RGB max-channel selection — so a correctness bug or new feature almost never applies identically to all three but almost always applies to MORE than one. When touching any single variant, grep for the matching code in the other two (same function-name stem, parallel structure) and explicitly decide for each: does this fix/feature apply here too, does it need a variant-specific form, or is it genuinely inapplicable? Document the answer for the inapplicable cases so the next agent doesn't re-audit. Prior incidents (both fixed in 2026-05): (1) missing `/selectProb` division at multi-lobe scatter sites in PT's iterative path biased RGB renders dim and amplified RR fireflies; (2) NM/HWSS sites called `RandomlySelect(xi, false)` (RGB-domain selection) while compensating with spectral `selectProb` — biased the spectral estimator at every multi-lobe vertex.  Both were caught by adversarial review after path-tree branching was excised.
- Scene language change: inspect the parser registry, decide whether `CURRENT_SCENE_VERSION` should change, update representative scenes, and keep [src/Library/Parsers/README.md](src/Library/Parsers/README.md) aligned.
- Sample coverage change: use `scenes/FeatureBased` for curated showcase or torture scenes, and `scenes/Tests` for isolated baselines, feature checks, and regression coverage.

## Build And Test

- Linux/macOS build: `make -C build/make/rise -j8 all`
- Linux/macOS single test build: `make -C build/make/rise build-test/<TestName>`
- Linux/macOS all tests build: `make -C build/make/rise -j8 tests`
- Linux/macOS tests run: `./run_all_tests.sh` (`--tier all|fast|extended` [default `all`], `--filter "<glob>"`, `--timeout <sec>`, `--jobs <n>` [default: one test per core; tests marked `exclusive` in `tests/test_schedule.tsv` run alone])
- Stash-based red-proof check: `tools/red_prove.sh [--args "<test-args>"] <TestName> <marker> <src-file>...`
- Windows tests (UNMAINTAINED, best effort, not gated) configure: `cmake -S build/cmake/rise-tests -B build/cmake/rise-tests/_out -A x64`
- Windows tests build: `cmake --build build/cmake/rise-tests/_out --config Release --target rise_all_tests --parallel`
- Windows tests run: `.\run_all_tests.ps1` (`-Tier all|fast|extended` [default `all`], `-Filter "<glob>"`, `-TimeoutSeconds <sec>`, `-Jobs <n>`)
- Windows tests run (Debug): `.\run_all_tests.ps1 -Config Debug`
- Batch scene render: `./run_scenes.sh`
- Connect an external harness (Claude Code, Codex CLI, Gemini CLI) over MCP: [docs/EXTERNAL_HARNESS.md](docs/EXTERNAL_HARNESS.md)
- Fire gates (macOS, Metal; about an hour, run one at a time): `FireCPUMetalAgreementTest`, `FireProductionProjectionTest`,
  `FireProductionSolverTest`, `FireSequenceTest`, `FireSolverTest`, `FireSolverTest --settings-only` (~20 min),
  `FireCPUBackendTest --agreement 10` (~20 min), `FireWindowMetadataTest`, `PremixedBurner3DTest`, `PremixedStoveCrownTest`,
  `FireCPUBackendTest`, `SimulationSceneSuiteTest`, `SimulationGroupSuiteTest`, `SimulationGoldenCacheTest`,
  `FireCachePlaybackTest` (each as `./bin/tests/<name> [args]`). Every change needs the build and `--tier fast`; run the fire
  gates as well only when the change (for a merge: `git diff --name-only <last gated commit>..HEAD`) touches
  - fire code: `src/Library/Simulation/Fire/`, `src/Library/Utilities/Fire*`, `src/Library/Utilities/Premixed*`, their
    `.mm` Metal hosts and kernel strings;
  - shared simulation code a fire bake runs through: `src/Library/Simulation/Simulation*`, `SceneSimulation*`,
    `BuiltinSolvers.*`, `SceneInputs.*`, the solver contract;
  - build configuration: `build/make/rise/` (Makefile, Filelist, `Config.*`, `STRICT_FP_*`), compiler, LTO or
    floating-point flags, `build/XCode/`, `build/cmake/`, `extlib/`;
  - a frozen fire invariant (fire bake bytes and cache keys, `kSolverContractVersion`, the V1 MSL kernels).
  Renderer, parcel, bed, cloth, liquid, scene, doc and non-fire test changes need only the build and the fast tier.
- Agent / MCP / eval CLI entry points: `./bin/rise mcp [--scene <file>] [--read-only]` (the external-harness server; headless with `--scene`, otherwise it proxies to a running RISE-GUI), `./bin/rise --agent-stdio [--mcp]`, `./bin/rise --agent-http[=PORT]`, `./bin/rise --agent-eval <runconfig.json>`, `./bin/rise --agent-eval-grade <scenario.json> [<scene>] [--trajectory <jsonl>]`
- Sample scene render:

```sh
export RISE_MEDIA_PATH="$(pwd)/"
# ~1 s: path-traced (direct light only) shapes -> rendered/shapes.png + shapes_denoised.png
# (`mkdir -p rendered` first in a fresh checkout or worktree; the directory is gitignored)
printf "render\nquit\n" | ./bin/rise scenes/Tests/Geometry/shapes.RISEscene
```

### A FRESH CHECKOUT OR GIT WORKTREE CANNOT `make` UNTIL YOU DO THIS

`build/make/rise/Config.specific` is a per-machine symlink and is
**gitignored**, and the output directories are not tracked either.  A
brand-new clone — and, the usual way this bites, a `git worktree add`
used to isolate a reviewer or a parallel agent — therefore fails the
very first `make` with a missing-include or missing-directory error
that looks like a code problem and is not.  One-time, per checkout:

```sh
ln -s Config.OSX build/make/rise/Config.specific   # or Config.Linux
mkdir -p bin rendered            # `make install` does the same, without -p
```

(`bin/tests` and `bin/tools` are created by the `tests` / tools targets
themselves — only `bin/` and `rendered/` need to pre-exist.)

Do this BEFORE the first `make -C build/make/rise -j8 all`.  (This cost
a worktree-based reviewer real time; it is not obvious from the error.)

**Expect `ld` search-path warnings when `extlib/oidn/install/` is
absent, and do NOT chase them.**  That directory is a build product of
the one-time OIDN setup in [CLAUDE.md](CLAUDE.md); it is neither tracked
nor carried into a `git worktree add`.  The Xcode `RISE-GUI` link then
emits, once per link action (two on a `-configuration Development`
build here):

```
ld: warning: search path '…/extlib/oidn/install/lib' not found
```

and falls back to the system (Homebrew, CPU-only) OIDN.  Under this
repo's "compiler warnings are bugs" rule that reads like a regression
and it is not — it is a missing build product of the CHECKOUT, not of
the change under review.  (The `make` build is unaffected: its
`Config.OSX` `wildcard`-tests for the dylib and silently picks the
Homebrew prefix instead, so no warning is emitted at all.)  Either
populate the install (`extlib/oidn/fetch_prebuilt.sh`, run from the
worktree) or discount exactly those `ld: warning: search path` lines;
anything else in the log still counts as a warning you own.

### Render test scenes at lower resolution (CLI override)

Production scenes often author 1920×1080 (or higher) in their `film`
chunk or camera-chunk dims; rendering at full res for an iteration cycle
is slow.  Override the resolution at the command line — no scene-file
edit required:

```sh
# Linux/macOS
./bin/rise --width 480 --height 270 scenes/Tests/Geometry/shapes.RISEscene
```

```powershell
# Windows
.\bin\RISE-CLI.exe --width 480 --height 270 scenes\Tests\Geometry\shapes.RISEscene
```

Flags:

- `--width N` — image width in pixels (positive integer)
- `--height N` — image height in pixels (positive integer)
- `--pixel-ar X` — pixel aspect ratio (positive float; 1.0 = square)
- `--denoise` / `--no-denoise` — force OIDN post-process denoising on or off (mutually exclusive)
- `--camera <name>` (or `--camera=<name>`) — switch the active camera to a named camera in the scene

Partial overrides preserve the non-overridden axes from whatever the
scene file installed.  Order does not matter — the flag scanner accepts
`RISE-CLI scene.RISEscene --width 480 --height 270` and
`RISE-CLI --width 480 --height 270 scene.RISEscene` identically.

If the scene file omits a `film` chunk and the camera chunk has no
explicit `width`/`height`, the default qHD (960 × 540, square pixels)
applies — the agent doesn't have to author anything for a fast preview.
Background and full design are in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) "Camera / Film / Output
Separation".

### Migrate a v5 scene to native v7

If the parser fails to load a scene with an error mentioning "Scene is
version 5" or you're handed a `.RISEscene` that still authors
`width` / `height` / `pixelAR` inside a `pinhole_camera` (or any other
camera) chunk, run the migration tool:

```sh
# One file
python tools/migrate_scenes_v5_to_v7.py path/to/scene.RISEscene

# A whole directory (recursive; modifies in place)
python tools/migrate_scenes_v5_to_v7.py path/to/dir/

# Default: migrate every scene under scenes/
python tools/migrate_scenes_v5_to_v7.py
```

What the script does to each v5 file:

1. Bumps the header from `RISE ASCII SCENE 5` → `RISE ASCII SCENE 7` (post-CST-cutover default; the reader still accepts `6`).
2. Lifts every `width` / `height` / `pixelAR` line out of every
   `pinhole_camera`, `onb_pinhole_camera`, `thinlens_camera`,
   `fisheye_camera`, and `orthographic_camera` chunk.
3. Emits a top-level `film { width … height … pixelAR … }` chunk
   immediately before the first camera chunk in the file.
4. **Multi-camera files**: if multiple cameras authored different dims,
   the LAST camera's values win in the emitted `film` chunk (matches the
   v5 parser's last-write-wins semantics, so renders stay
   bit-equivalent to pre-migration).

Properties to rely on:

- **Idempotent for the film migration.** Running it on a v6/v7 scene (or a v5 scene that already
  has a `film` chunk and no camera-chunk dims) is a no-op.
- **Preserves CRLF vs LF line endings and leaves unrelated bytes alone.**
  It does not translate retired macros, `$(...)`, `FOR` loops, or includes.
  A v5 file containing those constructs needs the canonical CST migration
  flow described in
  [src/Library/Parsers/README.md](src/Library/Parsers/README.md), not just
  this camera/film rewrite.
- **Never touches an existing `film` chunk.** Files that already have
  one get the version bump only.

When NOT to use it:

- The scene already loads cleanly — leave it alone.
- You're authoring a new scene from scratch — write a v7 header and a
  `film` chunk directly; no need to run the migrator.
- The "scene" is actually a glTF / OBJ / 3DS file — the migrator only
  handles `.RISEscene` text.

After running, verify with one short render:

```sh
printf "render\nquit\n" | ./bin/rise --width 320 --height 180 path/to/scene.RISEscene
```

`git diff --shortstat` gives you the blast radius.  Full details in
[docs/SCENE_CONVENTIONS.md](docs/SCENE_CONVENTIONS.md) §8.5 ("The `film`
chunk").

> **Render renders sequentially, never in parallel.** A single `./bin/rise`
> render is already an embarrassingly-parallel job that takes every CPU core
> (>700 % CPU on a typical workstation). Stacking two renders concurrently
> thrashes the machine to a crawl and makes other work impossible. For A/B
> comparisons or sweeps, chain renders in a single shell sequence
> (`render A; render B`) — never start a second render while a first is still
> running, even if the first is in the background. This applies whether you
> launch with `Bash run_in_background:true`, a separate terminal, or a script
> that invokes `bin/rise` in parallel — always one at a time.

## Compiler Warnings Are Bugs

This codebase treats compiler warnings as bugs.  Do not introduce them
and do not leave them behind when you finish a task.

- **Do not suppress.**  No `#pragma GCC diagnostic ignored`, no
  `#pragma clang diagnostic push`, no `-Wno-foo` added to any build
  file's compile flags, no `(void)unused_var` to silence "unused"
  unless the variable is genuinely intentional dead state (and even
  then, prefer deleting it).  The compiler is right; suppressing it
  is hiding the symptom.
- **Fix the root cause.**  A warning means the compiler found something
  worth your attention.  Examples of the principled fix per warning kind:
  - `-Winconsistent-missing-override` → add `override` to every method
    that overrides a base class virtual.  This is not cosmetic — it
    catches future signature drift between base and derived classes
    at compile time, which is exactly the kind of latent bug RISE has
    been bitten by historically.
  - `-Wunused-function` / `-Wunused-variable` → delete the dead code.
    Git history preserves it if you ever need to resurrect.  Prefer
    deletion over `[[maybe_unused]]`; the latter is for genuinely-
    intentional dead state (e.g., variables kept for debugging).
  - `-Wsign-compare` → fix the type mismatch.  Don't cast.  If a
    container's `size()` is being compared against a signed counter,
    change the counter to `size_t` (or use a range-for).
  - `-Wimplicit-fallthrough` → add `[[fallthrough]];` if intentional,
    `break;` if not.  Don't suppress.
  - `-Wshadow` → rename one of the shadowed variables.  Almost always
    a legit readability concern.
  - `-Wreorder` → fix the member-init order to match declaration order.
  - `-Wdeprecated-declarations` → migrate to the non-deprecated API.
- **Verify before you finish.**  Both the make build and the Xcode build
  must come up warning-free on a clean rebuild:

  ```sh
  # make build
  make -C build/make/rise clean
  make -C build/make/rise -j8 all 2>&1 | grep "warning:"   # expect empty

  # Xcode RISE-GUI build
  cd build/XCode/rise
  xcodebuild -project rise.xcodeproj -scheme RISE-GUI -configuration Deployment clean
  xcodebuild -project rise.xcodeproj -scheme RISE-GUI -configuration Deployment build 2>&1 | grep "warning:" | grep -v appintentsmetadataprocessor   # expect empty
  ```

  ⚠ **`Deployment` is NOT the configuration that ships.**  The release DMG is
  built from `Opto` (`scripts/create_macos_release.sh`, scheme `RISE-GUI-Opto`).
  All Xcode configurations (`Development`, `Deployment`, `Default`, `Opto`) now
  carry `-ffast-math -fno-finite-math-only` globally (matching `make`, with
  strict-FP32 simulation/fire/OSL sources pinned to `-fno-fast-math
  -ffp-contract=off` — see [docs/BUILD_FLAGS.md](docs/BUILD_FLAGS.md)), but
  `Opto` uses full `LLVM_LTO = YES` while `Deployment` uses `YES_THIN`.  The
  warning gate above is fine for warnings, but anything **LTO-sensitive must
  additionally be verified against `Opto`** — historically the worst
  miscompiles only appeared with full LTO.

  Incremental builds will hide warnings on files that didn't recompile.
  When you've finished a task that touched headers or shared sources,
  always do at least one clean rebuild to surface warnings the
  incremental build missed.
- **Third-party headers are out of scope.**  System headers (libc++,
  Foundation, etc.) and bundled dependencies (`opt/homebrew/...`) sometimes
  emit warnings the compiler attributes to RISE source via include chains.
  Filter these out by path; don't try to fix them.

## Noise To Ignore

- `.claude/` is local agent workspace state, not project source.
- `.agents/` is local agent workspace state, not project source.
- `rendered/` is output, not source.
- `.DS_Store` files are incidental.
- Untracked `*.o` files or `* 2.o` files under `src/Library` are local build artifacts and not source-of-truth code.
- Ignored `*.o` files or `* 2.o` files under `tests/` are local build artifacts, not source-of-truth tests.
- `build/make/rise/RISELog.txt`, `build/make/rise/build_log.txt`, and `RISE_Log.txt` are generated logs.
- `/.vscode/`, `Xcuserdata/`, and `Config.specific` are local IDE or platform artifacts.
- `*.mov` files are rendered video output.

## Engineering Skills

Process skills distilled from prior RISE sessions live in
[docs/skills/](docs/skills/).  Read the relevant skill BEFORE starting
a task of the matching kind — the lessons are captured there
precisely because ad-hoc judgment reliably misses them.

| Skill | Trigger |
|---|---|
| [implementation-review-loop](docs/skills/implementation-review-loop.md) | Definition of done for non-trivial implementation work: gate, independent review, fix, and repeat until a fresh round has no P1 findings. |
| [adversarial-code-review](docs/skills/adversarial-code-review.md) | Validate a non-trivial change; user asks for multiple / adversarial reviewers. |
| [audit-by-bug-pattern](docs/skills/audit-by-bug-pattern.md) | After fixing a non-trivial bug, sweep sibling variants and downstream consumers for the same pattern. |
| [bdpt-vcm-mis-balance](docs/skills/bdpt-vcm-mis-balance.md) | BDPT/VCM disagrees with PT, or MIS code is being changed. |
| [performance-work-with-baselines](docs/skills/performance-work-with-baselines.md) | Optimize runtime or memory; any change framed as "make X faster." |
| [const-correctness-over-escape-hatches](docs/skills/const-correctness-over-escape-hatches.md) | Tempted to add `mutable` / `const_cast` / drop a `const` — apply this decision tree first. |
| [precision-fix-the-formulation](docs/skills/precision-fix-the-formulation.md) | Tempted to widen a `< NEARZERO` / `< EPSILON` check, add an ε fudge, or pick a magic `1e-N` to silence FP-noise speckle / firefly / near-zero misclassification.  Find the cancellation and reformulate. |
| [rise-animation-render](docs/skills/rise-animation-render.md) | Render an animation to HDR video or diagnose an SDR-tagged `.mov`. |
| [sms-firefly-diagnosis](docs/skills/sms-firefly-diagnosis.md) | Bright outlier pixels in an SMS render; user reports "fireflies" in an SMS scene. |
| [variance-measurement](docs/skills/variance-measurement.md) | Prove a rendering change reduces variance or RMSE using repeated EXR trials. |
| [write-highly-effective-tests](docs/skills/write-highly-effective-tests.md) | Add or strengthen tests; convert smoke tests into strong regression guards; decide whether coverage belongs in `tests/`, `scenes/Tests`, or `tools/`. |
| [effective-rise-scene-authoring](docs/skills/effective-rise-scene-authoring.md) | Author a new `.RISEscene`, port from another tool (glTF / Blender / Unity / Unreal), or diagnose a scene that renders unexpectedly dark / wrong-coloured / oriented backwards.  Walks the [SCENE_CONVENTIONS.md](docs/SCENE_CONVENTIONS.md) checklist + Lambertian-control-sphere diagnostic. |

Claude Code auto-discovers these via thin shims under
`.claude/skills/<name>/SKILL.md`.  Other LLM tools should read the
`docs/skills/` directory directly.  See [docs/skills/README.md](docs/skills/README.md)
for the full format and authoring rules.

## Reading Order

1. [README.md](README.md)
2. [docs/README.md](docs/README.md)
3. [src/Library/README.md](src/Library/README.md)
4. [src/Library/Interfaces/README.md](src/Library/Interfaces/README.md)
5. [src/Library/Parsers/README.md](src/Library/Parsers/README.md)
6. [scenes/README.md](scenes/README.md)
7. [scenes/FeatureBased/README.md](scenes/FeatureBased/README.md)
8. [scenes/Tests/README.md](scenes/Tests/README.md)
9. [tests/README.md](tests/README.md)
10. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) when touching scene mutability, animation, rasterizers, or thread safety
11. [docs/skills/](docs/skills/) when starting a task whose shape matches one of the skills above
