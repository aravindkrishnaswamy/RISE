# Multi-Simulation Molecular Interaction (multiphase fire/water)

This doc is the canonical home for the effort to couple RISE's simulations
physically and thermodynamically, molecule by molecule: fire, water mist and
steam, dispersed parcels, liquid, cloth, and the char bed. The engineering
specification it follows ("Molecular & Thermodynamic Cross-Simulation
Interaction in RISE: Engineering Specification & Roadmap", **Revision 21**,
517 review findings resolved over 20 adversarial review rounds) was written
outside the repo. It is copied verbatim into [Appendix A](#appendix-a-specification-revision-21-verbatim),
so this file is enough to resume the work. If the two ever disagree, change
this file, not the outside copy.

- Branch: `multi-simulation-molecular-interaction`
- Status below is as of 2026-12-16: Phases 0, 1, 2, 3a (CPU V2), 3b (Metal
  V2), V2 burner+bed & event-aligned timestepping, and Phase 4 (4-solver
  `fire.methane` V2 + `liquid.mac` + `dispersed.parcels` + `cloth.shell`
  molecular bridges) are done on macOS.
- Phases run in order: 0 → 1 → 2 → 3 → 4. Do **not** start Phase 1
  (`dispersed.parcels`) until every Phase 0 gate passes cleanly.

Status legend: **done** (implemented and verified where stated), **partial**
(some of it landed; what is missing is named), **not started**.

## Resume here

**Phase 0 is done on macOS** (the authoritative platform, decision 4), with the
deferrals and deviations listed below; every macOS gate passes (see
[Phase 0 gates](#phase-0-gates)). It was built in six parallel lanes, each
through two or three rounds of adversarial review, then integrated and gated
together, then reviewed once more across lanes and once independently.
`FireSolverTest --settings-only` (also part of `--extended`) runs the two slow
checks (about 20 minutes on Metal): every result-affecting fire option but
`pilot_duration` changes the published frames, not only the cache key, and three
certified fuels run concurrently past the EOS table bound. (`pilot_duration` first
acts after about 2.1 s; `FireCaseTest` checks its setpoint.)

**Phase 1 is done on macOS** with the narrowed scope below (see
[Phases 1 and 2 decisions](#phases-1-and-2-decisions-2026-12-12)). **Phase 2 is
done on macOS** with the gaps listed in [Phase 2 audit](#phase-2-audit-2026-12-13)
and the choices in [Phase 2 decisions](#phase-2-decisions-2026-12-13): the
`preview_only` wet companion, the char bed wired into `fire.methane`, parcel
`bed_deposition`, water-mist steam optics and the steam transport changes in
every integrator.

**Phase 3a is done on the CPU** (2026-12-14; see [Phase 3a audit](#phase-3a-audit-2026-12-14)):
`manifold v2` runs the 11-component (Z_f, Z_w) manifold with Eulerian H2O(l) on
[250, 5000] K on the CPU backend, end to end (V2 records, thermochemistry and
saturation, 6-flux radiation, the V2 bed, 13-row FCT transport, checkpoint codec
16, implicit/staggered coupling with carries, V2 caches as preview). This closes
the Phase 2 gaps for V2 (water lives in the conservative state, so its expansion
is not cancelled; K_i > 1 embers via points multiplicity). The V1 companion stays
`preview_only`; predictive V2 stays fail-closed until the owner picks evidence.

**Phase 3b is done on macOS/Metal** (2026-12-16; see [Phase 3b audit](#phase-3b-audit-2026-12-16)):
`manifold v2` now runs the 11-component $(Z_f, Z_w)$ projected-Heun transport
step (projection with §4.3 in-place 19→38→64 escalation and §4.4 3-word bed
inlet, total-mixture force, molecular transport, 13-row FCT, certified & fast
EOS, divergence target with r70 drain and closed-box mean removal, and resident
3-stage R0/R1/Heun/R2 execution with zero interstage D2H transfers) on Metal,
verified against the CPU V2 reference and full integration / PT render gates.
All 15 V1 raw MSL strings (`ProjectionSource`, `ForceSource`,
`SingleStageFCTSource`, `Source`, `FastModeSource`, `PayloadMerkleSource`,
`RemapSource`), `R216KernelAccepted`, `R220KernelSHA`, and frozen contract
versions remain byte-identical.

**Phase 4 is done on macOS** (2026-12-16; see [Phase 4 audit](#phase-4-audit-2026-12-16)):
V2 char bed now merges alongside the active burner/pilot by default (opt-in
`char_bed_bed_only` preserves bed-only mode), V2 driver event-aligned
timestepping splits steps cleanly to avoid `~1e-10 s` slivers while maintaining
checkpoint timeline invariants, `liquid.mac <-> dispersed.parcels` implements
conservative two-way breakup (`< 1.5 dx`) and puddle re-absorption (`>= 2.5 dx`
hysteresis deadband) with exact `density * dV_phi` / `dP_MAC` transfer in both
Gauss-Seidel orderings, `dispersed.parcels -> cloth.shell` implements
`surface_deposition` with exact remaining-step gravity closure, `ClothModel`
wet-mass deposition + exact BDF2 impulse shift (`vPrev += dv; xPrev -= hPrev * dv`)
+ `SolveStatic` minimum areal density floor + `cloth.shell.state.v3` (backward-
compatible with `v2`), and `SimulationGroup` enforces `position(parcels) <
position(cloth)` for owned `liquid <-> cloth` partners. Verified through
`Phase4FourSolverBridgeGateTest` (116/116 checks, including 4-solver V2 Metal
fast stop/resume bit-identity), red-proofs, independent adversarial review (all
5 must-fix and 6 should-fix items resolved), and full gate suite.

**Next:** Showcase 4-solver awning-runoff campfire-dousing scene bake (Tier 6
Metal fast) and 720p spectral PT + OIDN movie render; remaining deferred items
outside Phase 4 (hybrid periodic/walled V2 boxes, bed ice model, owner
decisions on predictive V2 evidence and V2 feasibility envelopes).

**Deferred (owner decisions; not blocking Phase 1):**

- Slice 4 (Win32 `SimulationProcess` / `SimulationBakeManager` parity) and the
  Windows-only parts of slice 3 (decision 4).
- The remaining `IJob` slots, each to the phase that builds it (decisions 5 and 6).
- Android and Windows keep 12 and 6 non-strict fire TUs (decision 7).
- `FireProductionSolverTest` stays out of `STRICT_FP_TESTS` (decision 8).

**Follow-ups found during Phase 0 (small, not scheduled):**

- `FireProductionSolverTest`: make the `sharedLimiterAlpha` comparison
  condition-aware (alpha is ill-conditioned where the limiter barely binds), or
  pin its inputs bitwise, then make it strict (decision 8).
- The single-entry `ExactContentHashMemo`s in `FireProductionTransport.cpp`
  thrash (CPU only) when two fire solvers run concurrently.
- `FireWindowMetadataTest`'s admission-parity check cannot see the probe's
  sub-3 MiB terms (pilot mask, source/fuel planes, centerline integrals, FCT
  inflow flags, the tier-4 geometry frame); `ProbeFieldBytes` counts them from the
  driver's own types.
- `RunFireMethaneDriver` and `PlanProductionTemporalWindowMetadata` derive the
  case separately (about 30 lines); `FireWindowMetadataTest` keeps them equal.
  Factor one helper.
- Live playback refuses coupled simulations; routing them into a live
  `SimulationGroup` needs a group-capable `LiveSimulation`.
- Pre-existing on master, not Phase 0: `CstDeriveGoldenTest` reports 5 fire
  scenes added upstream on 2026-12-06 and later (premixed stove, propane pool, three
  wood scenes) as UNCOVERED (0 drift); regenerate the golden after checking their
  derives.

**Known limitations:**

- Concurrent fire solvers in one process share one host-memory admission. Each
  run's driver samples the whole process's RSS and physical footprint against its
  own ceiling, min(RAM/2, 32 GiB), less its reserve (the next step's owner peak plus
  2 GiB). A second solver's fields, Metal owners and the shared EOS prefix tables
  therefore count against the first solver's ceiling, so two large solvers in one
  process can stop each other even when each fits alone. On Metal, one solver's step
  attempt runs at a time (its working-set certificate reads the device's whole
  allocation), so concurrent fires share the GPU rather than overlap on it; other
  Metal work in the same process is still charged to an attempt. Run large concurrent
  bakes as separate `rise-sim` workers; group bakes that host two certified fires
  in one process will need a per-run budget.
- `Job::SetFireSequencePreflightPolicy` has no scene or CLI option yet (it needs a
  chunk or `scene_options` field); hosts set it through `Job`.
- A schema 3 record binds a `fire_medium` only as a `preview_only` steam cache that
  binds its steam (Phase 2); every other schema 3 record waits for Phase 3 to relax
  `Job::AddFireMedium`'s domain check (see [slice 2](#slice-2-schema_version-3-provenance-and-ijob-spec-51-item-2-decision-2)).
- `fire.methane`'s `scalar_slope central` (an unlimited diagnostic slope) is accepted
  by `Configure`, but the Metal step validation refuses the first step of the default
  tier-4 case. `superbee` runs.
- Native solver caches are still preview only: `fire.methane` earns only
  `"preview"` and writes a schema 1 frame template.

**Resolved decisions (2026-12-10):**

1. **1f definition (`PlanProductionTemporalWindowMetadata` & uniform `bool coupled`).**
   - `PlanProductionTemporalLaunch` (`FireRun.cpp:153-171`) currently calls
     `RunFireMethaneDriver(1u, 0u, ...)` **twice** during `FireSolver::Configure`
     just to derive `dimensions`, `flowThroughTimeS`, `caseRecordId`, and
     `ProductionTemporalWindowPlan`, allocating full 3D solver arrays on every
     GUI edit / `PlanSimulations` call. `PlanProductionTemporalWindowMetadata(...)`
     is the zero-allocation replacement that derives that metadata directly from
     `FireCase` without allocating 3D state arrays.
   - Implemented (slice 1f). Correction found in review: scene planning keys fire by
     prediction (`FireParameterSchema` `Predict`), so `Configure` did not run on GUI
     edits; the gain is `rise-sim` bake startup and the tests (177 configurations:
     19 s with the old planner, 0.1 s with the new one).
   - Define `bool coupled = (SceneGroupOf(specs, spec.name) != nullptr) || !spec.portSources.empty()`
     uniformly across `SceneSimulationWorker.cpp:270-271` (already matches),
     `SceneSimulation.cpp:190, 234, 532`, and `SceneEditController::PrepareSceneLive_`
     (`SceneEditController.cpp:21534`), so live GUI playback routes or refuses
     coupled members cleanly instead of stepping them solo.
2. **Multiphase `FireSequence` schema version moves from `2` to `3`.**
   - Upstream's `fire.premixed` (`bc962e0d2`) already claimed `schema_version: 2`
     for `premixed_spectral_chem_preview_v1` SPDs and exact chem quadrature
     (`FireSequence.cpp:674-678, 790`).
   - Rather than overloading `2`, this plan's multiphase fire sequence manifest
     uses **`schema_version: 3`** (monotonic: `1` = frozen dry OpenVDB-only;
     `2` = `fire.premixed` spectral chem SPDs; `3` = native `"grid.v1"` +
     optional `"steam"` / `"H2O(l)"` aerosol record + `[250, 5000] K` thermo
     domain with clamped transport/HITEMP subdomains). Treat every
     "`schema_version: 2`" reference in Appendix A for multiphase fire/water
     manifests as `schema_version: 3`.
3. **Drop the legacy `RISE_FIRE_SEQUENCE_PREFLIGHT` env read in Slice 1b.**
   - Remove the compatibility `std::getenv("RISE_FIRE_SEQUENCE_PREFLIGHT")` in
     the `Job` constructor when landing 1b so `AbiAndCodeInvariantsTest`'s
     `RISE_FIRE_*` ban has zero exceptions. Its only in-repo caller
     (`tools/fire/r275/follow_render.py`) passes `used` (already the default);
     `Job::SetFireSequencePreflightPolicy(...)` (and a CLI/scene option if
     needed) replaces it.
4. **Platform policy: macOS / Metal (+ Unix) is primary; Windows is best-effort.**
   - Do **not** remove existing Windows support, and keep all 5 build projects
     in lockstep for added/removed `src/Library/` files so `BuildParityTest`
     stays green (`AGENTS.md` invariant).
   - However, do **not** spend effort bending over backwards for Windows-only
     runtime parity. **Slice 4** (Win32 `SimulationProcess` /
     `SimulationBakeManager` parity) and Windows-only `RISE.sln` /
     `run_all_tests.ps1` / MSVC Debug DLL-staging polish in **Slice 3** are
     **deferred / non-blocking** for Phase 0 exit and subsequent phases.
   - Open question on premixed Windows test failures: out of scope for this
     effort (Windows-only, predates branch; see
     [premixed check](#premixed-burner-tests-on-plain-master)).

5. **`IJob` slots are appended per phase, not all 8 in Phase 0** (owner, 2026-12-10).
   - Appendix A §5.1 item 2 names 8 methods but gives a parameter list for none of
     them; only `RemoveScalarPainter(name)` is determined (by §5.3 and its
     `RemovePainter` sibling). `IJob` is append-only, so a guessed signature would be
     permanent.
   - Phase 0 appends `RemoveScalarPainter` only. `AddFireMediumBoundV2`,
     `AddFireMediumFromSimulationV2`, `AddBlackBodyPainterV2` (Phase 2/3),
     `AddSimulatedGridScalarPainter`, `AddSimulatedGridScalarPainterFromSimulation`
     (Phase 1/2), `AddSimulatedPointsGeometryV2` and
     `AddSimulatedPointsGeometryFromSimulationV2` (Phase 1) are appended at the start
     of the phase that builds them, once their parameters are designed. Their open
     choices: steam channel and `thermal_cutoff_kelvin` (fire media), temperature
     painter, `units` and cutoff (blackbody), output/channel/time map (grid painter),
     new parameters versus the V1 cache-or-source form (points).
   - "exposed in `RISE_API.{h,cpp}`" in Appendix A does not apply: `RISE_API` holds
     factory functions and the scene-editor API, and wraps no `IJob` method.

6. **Future-phase types are slots only in Phase 0** (owner, 2026-12-10).
   `PredictiveWithWaterMistV2`, `SimulatedGridScalarPainter`, the V2 blackbody and
   points paths, the char-bed model and its `"bed"` output, and a steam producer
   are built in their own phases; Phase 0 adds only what is meaningful today
   (schema 3 validation, the fidelity and provenance plumbing for `PredictiveV1`).
7. **Android and Windows keep their current strict-FP sets** (owner,
   2026-12-10). See [slice 3](#slice-3-build-parity-spec-51-item-3-first-three-bullets).
8. **`FireProductionSolverTest` stays out of `STRICT_FP_TESTS`** (owner,
   2026-12-10), as a follow-up (see "Resume here").
9. **Run settings** (owner, 2026-12-10): the library reading no `RISE_FIRE_*`
   variable, so `rise-sim` and bake workers ignore them, is accepted; `workers` is a
   documented, scene-settable, unkeyed run-control parameter; a
   `simulation_group` member with its own `port_source` lines is refused.

**macOS/Metal verification (2026-12-10, final tree):** clean `make` rebuild and
Xcode `RISE-GUI` Deployment and `RISE-GUI-Opto` (full LTO) builds with no code
warnings (the only `ld` warnings are Homebrew libraries built for a newer macOS
than the deployment target); fast tier 370/371 (the one failure is the
pre-existing `CstDeriveGoldenTest` coverage gap above); the 16 heavy fire and
simulation gates pass. `tests/TestChildProcess.h` compiles and runs on POSIX; the
V1 MSL kernel strings, `R216KernelAccepted` and `R220KernelSHA` are unchanged.

## Status by phase (2026-12-16)

| Phase | Scope (spec §7) | Status |
|---|---|---|
| 0 | Native Windows, OpenVDB-free, reentrant, rollback-capable CPU `fire.methane` v6 | **done on macOS** (slices 1–3); slice 4 and Windows-only work deferred (decision 4) |
| 1 | `dispersed.parcels` substance solver, conservation ports, dyadic `SimulationGroup` | **done on macOS**, narrowed scope (see below) |
| 2 | `preview_only` staggered companion prototype (Mie steam, 2D char-bed quench) | **done on macOS**, with gaps (see [Phase 2 audit](#phase-2-audit-2026-12-13)) |
| 3 | Certified 11-component 3-stream $(Z_f, Z_w)$ manifold, `V2` records, implicit predictive coupling | **3a (CPU) and 3b (Metal) done on macOS** (with recorded limits; predictive V2 pending owner evidence decision) |
| 4 | Staggered 4-solver `liquid.mac` + PSD-sheet `cloth.shell` bridges + showcase | not started |

### Phase 0 slices

Phase 0 (spec §5.1 and §7) was split into four slices; on the Mac they were
built as six parallel lanes (1b/1c, 1f, slice 2 cache/schema, slice 2
fidelity/provenance, the `IJob` slot, slice 3).

#### Slice 1: OpenVDB-free reentrant fire solver (spec §5.1 item 1)

| Item | What | Status |
|---|---|---|
| 1a | Lift `RISE_ENABLE_OPENVDB` / `pthread` / `_WIN32` guards off `FireSolver`/`FireRun`; native `grid.v1` frames | **done** |
| 1b | `FireRunConfig` replaces every `RISE_FIRE_*` `getenv`; retire `FireSolverEnvironmentOptions`; `AbiAndCodeInvariantsTest` ban | **done**: all 72 former variables (71 `RISE_FIRE_*` + `RISE_R271_PROJECTION_TRACE`) travel in an explicit `FireRunConfig`, including the Metal `.mm` sites (their `static const` caches became variant-keyed pipeline caches); the environment apply path and env-derived defaults are retired; tools/research drivers build the config at their own boundary; the ban covers every source extension, aliasing and literal building; bakes byte-identical |
| 1c | Delete `Process().live` / `Process().applied`; instance-owned `FireProductionSource.cpp:223` statics; synchronous heap-owned `FireStepRunner` | **done**: the singleton is gone; each `FireSolver` owns a heap `FireStepRunner` (config, per-run state, private run directory when the host gives no side-output directory); two solvers run concurrently with frames equal to single-solver runs; in-memory restore tested. The EOS prefix table is a bounded LRU (4 entries, about 4.3 GB) keyed by node count, device, thermochemistry and bounds (`FireEOSPrefixTableCache.h`, tested without a GPU). Remaining process-wide state is immutable compiled pipelines, the shared CPU pools, `FireProfile` counters and the single-entry `ExactContentHashMemo`s (CPU-only thrash under concurrent solvers; follow-up) |
| 1d | `FireCPUBackend::ParallelSlices` through the persistent `FireProductionCPUPool` | **done** |
| 1e | Fire sequence preflight policy stored on `Job` | **done**; the legacy `RISE_FIRE_SEQUENCE_PREFLIGHT` read is removed (decision 3) |
| 1f | Zero-allocation `PlanProductionTemporalWindowMetadata` and uniform `bool coupled` | **done**: `FireSolver::Configure` plans from `FireCase` with no driver probe and no solver state, including the launch's memory admission (`FireWindowMetadataTest` compares it with `PlanProductionTemporalLaunch` over 177 fuel/tier/backend/option/refusal configurations, and checks admission parity in fresh processes, host-independently); `Start` still plans the full launch and reports its own refusals. `SceneSimulationCoupled` / `SceneCoupledRunOf` are the one coupled rule for planning, `rise-sim`, status and live playback; coupled simulations are not offered Live |
| — | Modernize `tests/FireSolverTest.cpp` | **done** (Windows and macOS; `TestChildProcess.h` on both) |

What 1a landed:

- **Native frames.** `BuildProductionTemporalGridFrame` (`FireRunFrames.cpp`)
  builds the `grid.v1` frame directly from the solver's step values:
  - 8³ leaves, every voxel active, channels sorted;
  - velocity `indexToWorld` carries a −s translation;
  - backgrounds come from the channel descriptors.

  The legacy VDB writer shares the gram/chem-band helpers and still writes
  the same bytes.
- **No legacy output when it can't be written.** `FireRunPersistenceOptions::legacyFrameExport`
  is false without OpenVDB, so nothing writes VDB or `.time` files.
  `RunProductionTemporalCapstone` returns 91 when there is no legacy export.
- **Driver thread.** It runs on Win32 (`_beginthreadex`, 256 MB stack
  reservation) or pthread, behind `WaitForDriverThread()`.
- **Solver version 5 → 6.** Every fire cache key changes.
  - Version 6 uses frame receipt `rise.fire.methane.frame.v2` =
    `{accepted_step, format, grid_sha256}`, and `grid_sha256` must equal the
    cache entry digest.
  - Versions 1–5 keep receipt v1 (`legacy_sha256`) and stay playable; 0 and
    7 are refused.
  - `FireSequenceCache.cpp::AttachSolverCache` enforces both formats.
  - `fire.premixed` caches (producer version "1") take the v1 path.
- **Re-pinned keys and playback.** `SimulationSceneSuiteTest` keys are
  re-pinned to version 6, and `FireCachePlaybackTest` accepts versions 1–6.
  This pulls slice 2's version bump forward: native frames needed a receipt
  that does not name a legacy VDB file.

What 1d landed: `ParallelSlices` opens a
`FireProductionCPUParallelScope(workers)` and calls
`FireProductionCPUParallelFor(count, body, 4096)`. It no longer creates
threads on each call, and nested calls inside a slice run serially.

What 1e landed:

- `Job::FireSequencePreflightPolicy {OnDemand, AllFrames}`, with a setter and
  getter, stored in `m_fireSequencePreflight`. `InitializeContainers` does not
  reset it.
- `AddFireMedium` reads the member instead of the environment.

The `FireSolverTest` work:

- New `tests/TestChildProcess.h` provides cross-platform
  `SpawnChild` / `WaitChild` / `PollChild` / `InterruptWorkerChild`.
- The test uses the CPU backend when there is no Metal, and checks v6
  receipts.
- Lines parsed from the child log handle CRLF.
- Checks no longer build their detail string in the same call as the
  condition (MSVC evaluates arguments right to left).
- New `--configuration-only` mode skips the roughly one-hour bake.

#### Slice 2: `schema_version: 3`, provenance and `IJob` (spec §5.1 item 2; decision 2)

| Item | Status |
|---|---|
| `FireMethaneSolverVersion = "6"` | **done** (pulled into 1a) |
| `grid.v1` SHA frame receipts | **partial**: v2 receipt with `grid_sha256` for the single `"volume"` output; multi-output receipts deferred until a second output exists (decision 6; `AttachSolverCache` already skips other outputs) |
| `schema_version: 3` with `"grid.v1"` and `"steam"` in `g/m3`, validated in `FireSequence.cpp` and `describeOutputs` | **done for Phase 0** (`0fc428699`, `8c393598a`): schema 3 records carry `grid.v1` frames, load only as a native cache's frame template and need `frame.v2` receipts; optional `"steam"` (`g/m3`, `frozen_material_advection`, `+0` background, carbon lattice, non-negative); declared domain = fuel ∩ gas ∩ aerosol, within [250, 5000] K; schemas 1 and 2 unchanged. `describeOutputs` unchanged (nothing produces steam). Not yet: `water_mist_phase` pairing, clamped transport/opacity subdomains, case-ambient background (Phase 3, V2 records). See "Schema 3 gaps" below |
| Optional 2D `"bed"` `grid.v1` output (`FireParameterSchema.cpp`, `FireSolver.cpp`) | deferred to the char-bed phase (owner decision: future-phase types are slots only); `AttachSolverCache` already skips non-`"volume"` outputs |
| `AttachSolverCache`: locate the `"volume"` entry in `d.outputs`; host `d.fidelity` as the authoritative ceiling | **done** (`b23a46199`): the `"volume"` `grid.v1` output is found among all outputs and other outputs' entries are skipped; `"predictive"` needs `predictive_qualified` + evidence, `"preview"` downgrades to `preview_only`. `AcquirePlaybackSnapshot` refuses a reopened cache whose qualification changed (`4a353e9f8`, symmetric, fail-closed) |
| Native solver-cache branch in `FireSequenceManifest::PreflightPredictive` | **done** (`b23a46199`): reopens the cache, needs `Complete()`, `fidelity == "predictive"`, evidence and `PreflightAllFrames`, pins `qualifiedGeneration_ = Digest()`; exercised by fixture caches only, since `fire.methane` still earns only preview |
| `FileEncoderObserver` / `FrameStore` `"predictive_primary"` / `"preview_primary"` provenance | **done** (`7fa78e65f`): `FrameStoreOutput::PrimaryArtifactFidelityFor`; a derivative's primary fidelity follows `render_fidelity_status`; no provenance schema bump (P-1 already defined `predictive_primary`) |
| `MultichannelHeterogeneousMedium::RecomputeFireFidelity()` + `FrameStorage` snapshot/swap | **done** (`06cd7f9b5`, `e5f0da475`): recomputed in the constructors, frame install and rebuild; rollback (including a failed install) restores fidelity. `RebindSequence`/`UnbindSequence` do not exist; the qualification is fixed at bind and `Job` cross-checks it every render (`b23919d49`, `2ae9e8c67`) |
| `FireOpticsPreset::EvaluateFidelity` recognizing `PredictiveWithWaterMistV2()` | **done for `PredictiveV1`** (`8be731804`, `b39cc56fa`): a sequence-backed, `predictive_qualified`, chem-none, condensed-free medium earns no `producer_unqualified` / `chem_none_unqualified`; an unqualified optical record is reported only as `qualified_record_override`. `PredictiveWithWaterMistV2` is a marked extension point (Phase 2/3) |
| Monotonic fidelity `status` across `activeMedia` in `Job.cpp` | **done** (`06cd7f9b5`, `44b6dc49e`): `Job::AggregateFireRenderStatus`, "preview" absorbing, tested directly for order independence; Job-level predictive render chain in `FireSequenceTest` (`7b7281401`) |
| `IJob` tail slots + `tests/IJobVtableManifest.txt` | **done for Phase 0** (decision 5): `IJob::RemoveScalarPainter(const char*)` appended and implemented (`5d330404d`, `cbf3be611`); the other 7 slots are appended in the phases that build them |

Schema 3 gaps and behaviour changes (2026-12-10):

- **A schema 3 record binds a `fire_medium` only as a preview steam cache.**
  `Job::AddFireMedium` requires the declared domain to equal the intersection
  of all embedded records, transport and opacity included (with today's V1 records
  [300, 2500] K against schema 3's [300, 5000] K). Since Phase 2 the one exception
  is a `preview_only` schema 3 cache that binds its `steam` channel: its reader
  already pins the domain to the fuel/gas/aerosol intersection, and the exception
  keys on the cache's own qualification, so switching to predictive later is still
  refused. A steam frame bound without `channel_steam` is refused, never ignored.
  Phase 3 relaxes the check for clamped V2 records. `FireCachePlaybackTest` pins
  every refusal reason.
- **Provisional until Phase 3:** a `"steam"` channel refuses `predictive_qualified`.
  The refusal runs in `LoadFrameTemplate`, before the host ceiling, so such a record
  is refused even in a preview cache rather than downgraded.
- **Provenance of existing preview renders changes.** Preview renders of a
  `predictive_qualified`, chem-none, condensed-free sequence now record
  `{requested_preview, …}` instead of also `producer_unqualified` and
  `chem_none_unqualified`, so their sidecar bytes and `provenance_id` change. Pixels
  do not change; no golden file pins these.
- **Native solver caches are still preview only.** `fire.methane` writes a schema 1
  `preview_only` frame template and earns only `"preview"`; producing schema 3 or
  predictive caches needs a solver version bump and an evidence case (later phase).

#### Slice 3: build parity (spec §5.1 item 3, first three bullets)

**Done for macOS/Unix** (`52411f094`..`8a160827d`); production compile lines
are byte-identical to before for every object in every LTO mode. Details:
[BUILD_FLAGS.md](BUILD_FLAGS.md) §10.

- One `STRICT_FP_LIB_SRCS` / `STRICT_FP_LIB_MM_SRCS` list in the `Makefile`
  drives both the production and the test-library strict-FP rules (66 TUs),
  mirrored in Xcode (already identical), `Library.vcxproj` (`Strict` FP and
  `NotUsing` PCH; the 5 `Premixed*.cpp` TUs gained `NotUsing`, which removes their
  C4651-C4653 warnings), Android and `rise-tests/CMakeLists.txt`.
- One `STRICT_FP_TESTS` list (23 tests, including every `Fire*Test` except the
  two below) in the `Makefile` and `rise-tests/CMakeLists.txt`.
- `$(PATHTOOLDEST)rise_sim` is an order-only prerequisite of every Unix test
  link, beside `simulation_cache_import`.
- `BuildParityTest` enforces all of it with allow-lists (single canonical list
  assignments, full rule recipes, no fast-math re-enabled on a strict TU in any
  project, known gaps must stay a subset of the strict list).

Deviations (owner decisions, 2026-12-10):

- **Android and Windows keep their current flags.** 12 fire/premixed TUs are not
  strict on Android and 6 fire-adjacent TUs are not strict on Windows
  (`FireOptics`, `FireParameterSchema`, `FireProductionTables`, `FireSequence`,
  `FireSequenceCache`, `FireSimulationRecords`; Android adds
  `FireCondensableStream`, `PremixedChemistryRecords` and the four premixed solver
  TUs). Making them strict would change fire numbers on those platforms;
  `BuildParityTest` lists them as known gaps and fails if one is closed without
  deleting its entry.
- **`FireProductionSolverTest` is not in `STRICT_FP_TESTS`** (Appendix A excludes
  only the FMA-pinned `FireSimulationSolverTest`). Built strict, its inputs differ
  by about 1 ulp, which exposes a CPU-oracle versus Metal disagreement in the
  `sharedLimiterAlpha` diagnostic ("Metal applies one shared tuple limiter to a
  cancellation-sensitive affine row": 7.45e-5 against a 3e-5 tolerance at face 14)
  while the remapped values and fluxes agree to about 1e-7. Fire output is not
  affected. Follow-up: make the alpha comparison condition-aware, or pin the
  test inputs bitwise, then make the test strict.
- **Deferred / best-effort (Windows-only; decision 4):** `rise_sim` /
  `simulation_cache_import` CMake/MSVC targets and Release/Debug
  `stage_rise_{test,tool}_dlls`; `RISE.sln` targets and a `-NoBuild`-safe
  `run_all_tests.ps1` tool preflight.

#### Slice 4: Win32 `SimulationProcess` / `SimulationBakeManager` parity (deferred / non-blocking; decision 4)

Deferred per owner platform policy (do not remove Windows support, but do not
block Phase 0–4 on Win32 runtime infrastructure):

- `ProcessInfoWin32`.
- The `0x7fffffffu`-offset `AdvisoryFileLock` (the `TestGpuLock` fix).
- UTF-8 `SpawnDetachedProcess`.
- `SimulationBakeManagerTest` `_WIN32` environment isolation.
- Cross-platform `KillAll()`.
- `_WIN32` case-insensitive `Within`, the `FireSequenceCache` helper, the
  trusted cache root and JobObject `SetImportMemoryBudget()`.

### Phase 0 gates

macOS (Metal + CPU) + `BuildParityTest` + `AbiAndCodeInvariantsTest` are the
authoritative Phase 0 exit gates; Windows results are recorded for reference
only (decision 4).

| Gate | macOS (authoritative), final tree | Windows MSVC (reference; before the Mac lanes) |
|---|---|---|
| `FireSolverTest` | **pass**: each native frame byte-identical to the legacy import of the same VDB frame; stop/resume byte identity; final checkpoint equal; two concurrent solvers equal to single-solver runs; in-memory restore; `workers` keying | **pass**: 66/66 (slice 1a) |
| Other fire unit/solver/CPU tests | **pass** (fast tier; heavy set: `FireCPUBackendTest`, `FireCPUMetalAgreementTest`, `FireSequenceTest`, `FireSimulationSolverTest`, `FireProductionSolverTest`, `FireProductionProjectionTest`, `FireProductionCalibrationTest`, `FireWindowMetadataTest`, `PremixedStoveCrownTest`, `PremixedBurner3DTest`) | **partial**: see the [Windows baseline](#windows-test-baseline) |
| `SimulationBakeManagerTest` (incl. `TestGpuLock`) | **pass** | **deferred** (4 pre-existing Win32 failures; slice 4 deferred) |
| `BuildParityTest` | **pass** (76/0) | not rerun |
| `AbiAndCodeInvariantsTest` | **pass** (472/0, including the fire environment ban) | not rerun |
| Native `grid.v1` `fire_medium` render | **pass** (`FireSolverTest`): the baked cache is copied without its legacy VDB run directory, so only native frames can be read, and rendered through `Job::Rasterize` (spectral path tracer, linear 32-bit EXR): every pixel finite, provenance verifies as `preview` / `preview_primary`, and a tier-4 frame just after ignition lights 269 of 576 pixels. It catches a native frame builder that drops the chemiluminescence channels; at that frame a temperature-only fault would not show, which the bake-time legacy-identity check on OpenVDB builds covers. `Job::SetFireSequencePreflightPolicy(AllFrames)` refuses a corrupt cache at bind (tested) | not run |
| Clean warning-free build | **pass**: `make` clean rebuild; Xcode `RISE-GUI` Deployment and `RISE-GUI-Opto` | slice 1a only; the merged branch has not been compiled with MSVC |
| `schema_version: 1` dry v5 caches bit-identical | **pass**: no V1 data, snapshot or cache file changed; bakes byte-identical through slices 1b/1c; `FireCachePlaybackTest` and `SimulationGoldenCacheTest` pass | **partial** (slice 1a) |

### Phase 2 audit (2026-12-13)

Gemini built Phase 2; an independent review found two sampling biases in
ordinary volume renders, a V1 fire Pel bias, dry fires forcing transactional
groups, energy and mass leaks in the companion, and gates that printed numbers
without asserting them. All were fixed and re-reviewed. Each row names the test
that proves it.

| Spec §7 Phase 2 gate | Status | Proved by |
|---|---|---|
| Thick white steam slab (τ = 25, ω0 = 0.99999), camera inside/outside, null boundary and global, Pel/NM/HWSS | **done** | `Phase2SteamTransportGateTest`: PT against an independent adding-doubling slab solver (itself checked by analog Monte Carlo), within 0.2%; inside/outside parity within measured noise |
| Mixed carbon + condensed + steam slab | **done** | same test, against the adding-doubling reference |
| DL-247 `max_volume_bounce` 0 parity | **done** | same test, bed × exp(−τ) closed form |
| BDPT/VCM/MLT parity | **done**, MLT loosely | BDPT/VCM against PT within measured noise at τ ≈ 2.5, and BDPT against PT at τ = 25; MLT against BDPT within 4 BDPT standard errors plus 5%, capped at 15% (MLT reads ~12% high at τ = 25, open) |
| `AutoRasterizer` probe | **done** | the probe runs on the prepared frame and routes non-emissive steam to PT with a valid σ²T signal (asserted) |
| `MediumInsideOutsideInvariantTest` | **done** | 41/41; the DL-346 coverage check sampled too few env roots (it failed at `3003dd7ed` too) and now samples until 128 are inspected |
| `Direct + Indirect == Full` | **done** | same steam test, 1e-11, Pel/NM/HWSS |
| 1200 K Kirchhoff cavity | **done** | Pel at 1e-4; Spectral rendered result within 4 measured standard errors (it is not zero-variance) |
| 300 K / 373.15 K wet-bed zero drift | **done** | `FireCharBedCouplingTest`, with positive controls: closed-form boil rate, and a wired wet bed that cools by the ODE amount |
| Rain-doused campfire | **partial** | `Phase2CampfireShowcaseGateTest` asserts the bed enthalpy change against an independent ledger and zero steam in the dry control; it covers 0.0625 s after ignition, not an established fire |
| Unbaked preview → bake → live rebind → scrub | **done** | same test |
| K_i > 1 super-parcel embers | **not covered** | `SimulatedPointsGeometry` has no multiplicity; Phase 3 |
| Heptane/propane flare-up | **done** | same test (extended), against water-spray and no-spray controls |
| Wet companion wired into the core | **done** | `FireWetCompanionTest`: vapor reaches the companion, Q[8] heating scaled, core density responds; conservation, Galilean invariance, carry energy and resume refusals each tested |
| Phase 1 fire deferrals ([16, 45] kg/kmol, `|Δt S_div| ≤ 0.45`) | **done** | `ParcelDepositionTest`: both bounds refused, the coupled budget lands on 0.45 against a ledger, and a violation fails closed |
| Sobol streams after volume scatter and null passes | **done** | `VolumeWalkStreamReuseTest` audits every (stream, dimension) a path draws |

## Decisions and review notes

These decisions were made during the first implementation session
(Windows, 2026-12-09/10). The spec's own review history (Rounds 1–20) is in
Appendix A's revision note.

- **Version 6 came forward into slice 1.**
  - Native frames cannot carry a receipt that names a legacy VDB file, so the
    receipt format, the solver version and the pinned cache keys had to change
    together.
  - Version 6 frames are meant to hold the same payload version 5 published.
  - On OpenVDB builds `PublishFrame` checks this for every frame, but that has
    not run yet (see "Mac/Metal checks").
- **The legacy VDB export stays where OpenVDB exists.**
  `legacyFrameExport` defaults to true and is false only when OpenVDB is
  missing.
  - The playable-version gate and the v1 receipt path keep version 1–5
    caches loading.
- **`ParallelSlices` opens its own scope.** The spec asks that callers outside
  a scope, such as `FireCPUBackend.cpp:550`, run in parallel. Opening the
  `FireProductionCPUParallelScope` inside `ParallelSlices` does that, with no
  per-Picard-iteration thread creation.
- **The preflight policy lives on `Job`, not in a global.**
  - The constructor's legacy `RISE_FIRE_SEQUENCE_PREFLIGHT` read is removed (decision 3).
- **1b/1c moved to the Mac.** The 43 `getenv` reads in Metal-only `.mm` files
  cannot be compiled or tested on Windows, and 1c needs 1b.
- **1f is defined (decision 1).** Zero-allocation `FireCase` metadata derivation
  for `FireSolver::Configure` + uniform `bool coupled` across
  `SceneSimulationWorker`, `SceneSimulation`, and `SceneEditController`.
- **Platform focus (decision 4).** macOS / Metal (+ Unix) is primary going
  forward; keep Windows compiling / `BuildParityTest` green without bending
  over backwards on Win32 runtime infrastructure (Slice 4 deferred).
- **Windows test-harness lessons.** Both are recorded so nobody rediscovers
  them:
  - A child process's stdout is CRT text mode on Windows, so parsed lines end
    in `\r`. This made every parsed cache key 65 characters and failed every
    "cache key changes" check.
  - MSVC evaluates function arguments right to left, so a `Check(cond(),
    detail())` call whose detail reads state set by the condition shows stale
    values. Compute the result first.
- **`tests/SimulationVDBImportTest`** has a CMake target whose source file does
  not exist (C1083). This predates the branch and was left alone.
- **Frozen, per the owner's brief:**
  - `kSolverContractVersion = 1`.
  - All 5 hashed `V1` MSL kernel strings (`R216KernelAccepted`, `R220KernelSHA`).
  - `V1` `schema_version: 1` dry caches and the committed `V1` source snapshots,
    byte for byte.
  - `RISE_BLENDER_API_VERSION 28`.
  - No new hidden `static thread_local` caches outside `ExpressionMemo::Tables`.
  - `IJob` changes only append at the tail.
  - Compiler warnings are bugs.

## Phases 1 and 2 decisions (2026-12-12)

Phase 1 and the first Phase 2 pieces were built by Codex in parallel lanes,
reviewed independently (20 findings, all fixed), then re-reviewed. The owner
decided:

- **Phase 1 scope is narrowed.** In scope: rate-based emission with exact
  decimal birth times, affine grid exchange with conservative source transfer,
  RAM admission (including an unconditional 128³ CPU test, which needs about
  3.5 GB), field deposition and `preview_only` surrogate species routing.
  Deferred:
  - Thermodynamics stay at the reference pressure (the nine medium channels
    carry no pressure; `Configure` refuses rather than extrapolating).
  - Generic carriers keep the [2, 200] kg/kmol molar-mass bounds. The fire
    bounds [16, 45] and `|Δt_macro S_div| ≤ 0.45` need a fire manifold, the
    two-way fire ports and the fire EOS, so they arrive with the Phase 2
    companion adapter and the Phase 3 predictive source authority.
- **`IJob` tail.** The two simulated-points V2 slots moved from Phase 1 to the
  light work in Phase 2. The tail after `RemoveScalarPainter` is now
  `AddSimulatedGridScalarPainter`, `AddSimulatedGridScalarPainterFromSimulation`,
  `AddSimulatedPointsGeometryV2`, `AddSimulatedPointsGeometryFromSimulationV2`,
  `AddBlackBodyPainterV2`; every options type starts with
  `std::uint32_t version = 1`.
- **Particle births do not split substeps.** Every parcel born inside a substep
  joins it at once and advances only from its exact birth time. Splitting the
  substep at each birth re-stepped the whole population per birth, so cost grew
  with the square of the parcel count.
- **A producer may outlive its receiver.** Dose still in flight to a finished
  receiver is dropped and reported (`SimulationGroup::DroppedDoses()`, printed
  by `rise-sim`), not an error.
- **Char-bed column.** The saturation (boiling) solve is opt-in; the default
  keeps prescribed rates. Gas cooling the floor could not deliver is banked and
  repaid at most one extra convective dose per step, and the bank is cleared
  once the bed reaches the gas temperature, so a stale balance never heats the
  bed later.
- **Light.** Every luminary, and every emitter's own power average, estimates
  power on a 32×32 grid (it was 10×10); the power floor stays particle-only.
  Existing scenes render identically; spatially varying emitters change only in
  noise. Direct C++ callers of `BlackBodyPainterV2Options` get
  `normalize = false` (absolute per-nm radiance); scene files keep V1's
  `normalize = true` default.

## Phase 2 decisions (2026-12-13)

- **Steam renders in Phase 2 as preview only.** `Job::AddFireMedium` relaxes its
  four-record domain rule only for a `preview_only` schema 3 cache that binds its
  steam; predictive schema 3 caches stay fail-closed until Phase 3. Binding steam
  replaces a cache's `PredictiveV1` optics with `PredictiveWithWaterMistV2` and
  records the substitution in provenance; any other optics record is refused.
  `PredictiveWithWaterMistV2` is an uncertified placeholder (flat table, no pinned
  digest) and is not a qualified predictive record.
- **Volume depth model (spec §6.2, corrected).** A volume scatter consumes no
  surface depth; walks are bounded by `max_volume_bounce`. A scatter at depth d is
  a vertex only while d + 1 < `max_depth`, the same in Pel, NM and HWSS, so
  `max_depth` 1 renders no volume scattering. §6.2's reset of the Sobol stream to
  `16 + depth` on the next surface hit replayed the scatter's random numbers; the
  surface vertex keeps its walk stream instead, and BDPT keys its medium-distance
  stream on null passes too. These change pixels in ordinary volume scenes.
  `max_volume_bounce` is capped at 1023 (not §6.2's 1024) so walk streams never
  wrap, and a BDPT walk that would exceed 1024 iterations ends instead of reusing
  a stream.
- **MLT on thick steam reads high.** At τ = 25, long-chain MLT is about 12% above
  BDPT, which matches PT there; on non-fire fog scratch scenes it is within ±3%.
  The gate allows it (cap 15% of the mean); the cause is open.
- **Pel fire media sample distance by the channel mean.** Per spec §6.1 every
  fire medium, V1 included, now proposes distances with
  `PelProposalExtinction(σt) = (σR + σG + σB) / 3` instead of the channel maximum,
  with log-domain weights `exp(τ_prop − τ_c)`; V1 fire Pel renders change in noise,
  not in expectation. The fast optical depth and the Pel majorant use the same hot-soot
  extinction as `GetCoefficients`; mixing the 633 nm and 550 nm hot albedos biased
  emissive hot-soot media.
- **PT and BDPT still differ at the depth cap.** BDPT samples medium vertices on
  the segment after its last surface vertex; PT forbids a scatter at its last
  level. Matching them touches BDPT/VCM MIS admissibility and MLT, so it is
  documented at the eye-walk cap and left for a later change.
- **Preview energy model, accepted for `preview_only`.** The companion's molar
  expansion is about 93% cancelled by the V1 core's pressure target (p_core = p0),
  chemistry heat goes fully into the core, and core molar expansion is divided by
  core moles rather than total moles. Fixing these changes the frozen V1 core and
  belongs to Phase 3's implicit predictive coupling. The cancellation comes from
  `DivergenceFromDiscreteIncrement` pulling the core back to its own p0 manifold
  each step; a wet-only target of p0·(1 − X_v) fails the V1 scalar FCT envelope
  once X_v passes about 6%, so the envelope, the tail drain and the matching Metal
  FCT kernels must move to the shared-volume manifold first.
- **Coupling.** `fire.methane` declares `rollback` but not `couplingVeto` (no
  non-staggered mode exists), so dry fires no longer make a group transactional.
  `bed_deposition` accepts water only. Parcels apply the fire bounds only when
  authored `fire_coupled`.

## Phase 3 plan (2026-12-14)

Owner decisions (2026-12-14):

- **Split.** Phase 3a builds `V2` on the CPU backend only: `manifold v2` requires
  `backend cpu`, and Configure refuses Metal with a reason. Phase 3b adds the five
  `V2` MSL kernels and the CPU/Metal `V2` parity gates. The five `V1` MSL strings
  stay byte-frozen in both.
- **Cup burner.** The 3D cup-burner extinction gate is replaced in 3a by a 0D/1D
  check: with the `V2` CFT and the 3-regime adiabatic temperature, the water-vapour
  dilution at which a stoichiometric parcel stops reaching the critical flame
  temperature must read X_H2O,ext = 0.32 ± 0.03. The 3D burner moves to Phase 4.
- **64³ gates** run only in `--extended`, as a fixed number of steps checking the
  working-set certificate and the steam-expansion ledger; 16³ runs with the fire
  gates.
- **Built here** by parallel Claude lanes with adversarial review, as Phase 0 was.

Defaults taken pending the owner (record and revisit): the `2.0.0-preview.1`
records are used as merged; the V1 wet companion stays `preview_only` and no V1
FCT, tail-drain or Metal kernel moves; the new keyed parameters are `manifold`
(`v1` default) and `ambient_rh` (0 default), keyed only when non-default so V1
cache keys do not change; which evidence lets a `V2` run earn `predictive` waits for
the owner (predictive stays fail-closed until then). Water-mist optics (owner,
2026-12-14): a Mie table computed from the Hale & Querry (1973) liquid-water
refractive index over lognormal droplets (effective radius 5 µm, σ_g 1.5),
digest-pinned and used by `PredictiveWithWaterMistV2`.

Integrator decisions during Phase 3a (2026-12-14; the owner may override):

- **6-flux stop rule.** §4.2.2's 1e-3 sweep criterion is necessary but not
  sufficient: sweeps continue while the change still contracts at least 4× per
  sweep, down to 1e-14 or M_max, and acceptance is judged on the published
  iterate. Stopping at 1e-3 leaves about 1e-3 spurious radiant exchange at
  Second-Law equilibrium.
- **One saturation curve.** The humid ambient and the saturation adjustment both
  use the record-derived curve (`LiquidWaterSaturationPressurePaV2`), so
  `ambient_rh = 1` starts exactly at equilibrium; it is tested against IAPWS
  values.
- **V2 bed thermochemistry.** The V2 bed takes water (vapour and liquid) from the
  V2 records; the bed's liquid-fuel proxy stays, with its record-mismatch term
  published separately and kept out of the cooling clamp.
- **Case binding.** A V2 run keeps the fire-case-v1 envelope on the fuel's V1
  record; the `manifold` parameter selects the matching V2 record.
- **V2 feasibility envelope.** Until the V2 records carry one, V2 uses the V1
  kappa values (4096 binary64, 1024 binary32) as named constants (owner-pending).
- **Further defaults (owner may change):** saturation relaxation time floor
  τ_sat,min = 1 ms (τ_sat = max(1 ms, 2·dx/c_amb)); 6-flux boundary emissivity =
  the case's floor emissivity on the floor, 0 on skirt walls; molecular Schmidt
  number 0.7 for D_mol = μ/(ρ_tot·Sc) (Appendix A gives none); the FCT and
  projection feasibility factors are borrowed from V1 like kappa.
- **Known limits accepted for 3a:** a wet bed below 273.15 K is a retryable
  rejection (no ice model), so a sustained freezing case fails closed; V2
  stages take one fixed-point pass instead of V1's Picard iteration, and each
  V2 projection derives its own open-boundary class and head.
- **More accepted limits (2026-12-14):** hybrid periodic topology (some axes
  periodic, others walled) is refused by the V2 momentum carrier (fully periodic
  and fully bounded boxes work); a V2 bed beside an active burner is refused;
  the Pel steam proxy keeps a non-negative Ångström exponent (the Mie table's is
  −0.048, a ~1.6 % blue overestimate); the parcels' and fire's saturation curves
  agree at 300 K and 350 K (both ~1.4 % / 0.6 % above IAPWS).
- **MLT on thick steam (owner, 2026-12-15: accepted limitation, revisit
  later):** MLT reads +13.6 % ± 0.6 % above BDPT at τ = 25 with the Mie optics
  (+12 % before); `Phase2SteamTransportGateTest` caps it one-sided at 15 %. PT is
  the path that matters for steam and fire.
- **Integrator calls during integration (2026-12-14):** a V2 run defaults soot
  radiative cap and self-absorption off and refuses V1-only options at Configure
  (V2 cache keys only); admitted interphase mass enters at the cell velocity
  through the source authority's external momentum rate (exact momentum ledger);
  the 6-flux veto and the interphase veto fire only under `policy implicit`.

### Phase 3a audit (2026-12-14)

| Gate (§7 Phase 3, as narrowed) | Proving test | Status |
|---|---|---|
| Isobaric CV equilibrium to 250 K | `FireV2ThermochemistryTest` (0D), `FireV2IntegrationGateTest` (4³ open) | passes against an independent quadrature solve |
| Moving-plume hail condensation, commuting identity | `FireV2IntegrationGateTest`, `FireProductionTransportV2Test` | passes (CPU; Metal half is 3b) |
| Cryogenic-spray radiative interface | `FireSixFluxV2Test` | passes |
| Condense–advect–reevaporate, energy to the binary64 ledger | `FireV2ThermochemistryTest`, `FireV2IntegrationGateTest` | passes |
| Closed reflective and fully periodic First/Second Law | `FireV2IntegrationGateTest`, `FireSixFluxV2Test` | passes; entropy check red-proven |
| 16³ wet bed and mixed pyrolysis + wet char, 1× steam expansion, energy ledger | `FireV2IntegrationGateTest` | passes |
| 64³ (extended) working-set certificate and expansion ledger | `FireV2IntegrationGateTest` with `RISE_TEST_EXTENDED=1` | passes; whole-substep certificate |
| Cup-burner extinction (0D/1D, owner narrowing) | `FireV2ThermochemistryTest` | X_ext 0.331 (vapour), 0.219 (mist), model-consistency |
| Interphase momentum and coupling ports (staggered carry, implicit veto) | `FireV2IntegrationGateTest`, `FireSolverTest` | passes; Galilean invariance checked |
| V2 stop/resume byte identity | `FireRunV2Test` | passes |
| A real V2 cache through PT against physics (mist box via the production writer; rise-sim methane fire), Pel and spectral HWSS | `FireV2CachePTRenderGateTest` | transmittance within 5 measured se (+ reference error), furnace, provenance, mist ×1000 red-proven; see below |
| CPU vs Metal parity | — | Phase 3b |
| Dry V1 bit-identical | the V1 freeze suite | passes |

Open items: predictive
V2 evidence (owner); a V2 feasibility envelope in the records (owner); an ice
model for the bed; hybrid periodic topology; a V2 bed beside an active burner.

Found by `FireV2CachePTRenderGateTest` (2026-12-15):

- **Fixed (2026-12-15): spectral PT counted one scattering order too many at
  the volume cap.** NM and HWSS kept going past a medium collision that is not
  a vertex (past `max_volume_bounce`, or at the last depth level): they added
  the volume-emission NEE (direct-only when `marchAllowed` was false) and a
  source-only march, i.e. one more order of scattered thermal light than
  DL-247 and the Phase 2 volume depth model allow, and than Pel. Every
  variant now ends at such a collision after scoring its own thermal (and
  chem) source (`PathTracingIntegrator.cpp`, the camera collision and the
  main loop). Tracked divergence: the legacy shader-dispatch `RayCaster` path
  (`RayCaster.cpp`, its own 64-bounce cap) still adds that extra order.
  Pixels change in spectral PT renders at the volume cap or the depth limit
  (light reaching a non-vertex collision through the source-only march), mostly
  media with thermal emission. `PathTracingThermalEmissionTest`'s two
  depth-capped NM rows moved (they pinned the old march: 1.0 → 0, chem
  0.04 → 0.02). Red-proof:
  with the old code the gate's case C (a 1400 K soot core in a 400 K smoke
  shell, `max_volume_bounce 0`) reads +8.6 % (8.6 se) above the order-0
  reference, with light on rays that see only cool smoke.
- **Fixed (2026-12-15): fire media faded to 0 across the lattice's outer
  half-voxel.** The sequence medium's lattice (`Volume::GetValue` read 0
  outside) made temperature head to 0 K there. A sequence channel now reads its
  declared background beyond the outer voxel centres (FIRE_SMOKE_DESIGN.md
  §7.2.3; `FireSequenceDenseChannel::background`, `BackgroundVolume` in
  `HeterogeneousMedium.cpp`): temperature blends to T_inf, the mass and source
  channels to 0. Render-side only (simulation bytes and keys unchanged);
  V1 and V2 fire renders change in the outer half-voxel: there the soot's hot
  fraction (700–900 K band) and so its extinction changes (11 % in the gate's
  case C); thermal emission barely moves, since the carbon blends to 0 and T
  towards T_inf, below the 500 K cutoff, either way. The floor-layer emission
  loss first reported was mostly the original reference holding the edge
  carbon, against the spec. Red-proof: the pre-fix medium reads 1050 K a quarter
  voxel under a 1400 K floor cell where T_inf blending gives 1125 K. Painter-
  authored media (no declared background) keep reading 0 there.
- The spectral rasterizers' `num_wavelengths` below 10000 is a left-endpoint
  quadrature on that many nodes (DL-391), not sampling. Measured on the gate's
  cases: soot thermal emission reads −0.7 % with 8 nodes (0.0 % with 64); the
  chem bands' sharp edges read −18 % to −19 % with 8 (+0.7 % with 64). Not a
  defect; the gate samples continuously (10000), which costs no more than 8.
- **Fixed (2026-12-15): V2 chemiluminescence, bed-only V2, ambient
  temperature.** V2 frames publish `reaction` (the last accepted substep's
  gas heat release, W/m³, as V1; checkpointed). With `manifold v2`,
  `char_bed` replaces the burner and pilot (a bed-only case; the burner's
  always-defaulted parameters only size the domain and key the case; no
  ignition source; the bed boils water at 373.15 K); a V2 bed beside an
  active burner is not supported. New keyed V2 parameter
  `ambient_temperature_k` ([250, 500] K, default 300, keyed only when not
  300, refused with v1; an optional case-record field), feeding the humid
  ambient, boundaries, force density, walls, run binding and the schema-3
  temperature background; Configure refuses any ambient/humidity pair the run
  would refuse. Cold humid air plus a warm vapour source forms mist through
  FireSolver (0.68 g/m³ at 270 K, rh 0.9); a methane fire alone makes only
  trace mist.
- **Fixed (2026-12-15, external review): V2 inversion at the bracket ends.**
  `InvertEnergy` clamped with the wrong sign, snapping valid binary32 states in
  (250, ~250.72] K and [~4998.5, 5000) K to the ends (a hard 6-flux start
  failure, or the ceiling refusal); and a 250 K gas in a 250 K enclosure was
  rejected forever by cancellation roundoff at the cone limit. Both fixed
  (`f6c412003`); `ambient_temperature_k` is admitted on [250, 500] K again.
  `radiation_G` on the V2 `medium_state` port is now the accepted 6-flux G.
- **Open (small):** the V2 driver can take a ~1e-10 s final step to land on
  its target time, and the frame step limiter restarts from a tiny step after
  every frame cut (many extra steps for finely framed runs).

Lanes (one owner per hot file; Appendix A line numbers have drifted, so find code
by name):

| Lane | Scope | Owns |
|---|---|---|
| 0 Foundation (first) | `V2` record loaders, `FireManifoldDescriptor` (runtime descriptor and compile-time V1/V2 traits), accepted-temperature fields, `manifold`/`ambient_rh` parameters, interface skeleton | `FireSimulationRecords.*`, new descriptor header, `FireParameterSchema.cpp`, build lists |
| A Thermochemistry | §4.1: productWitness, Z̃_f soot, 13-row EOS validation, CFT flash, saturation adjustment and ledger; §2.2.3 cone and S_div | `FireProductionSourceKernel.h`, `FireProductionSource.cpp`, the source-authority part of `FireProductionTransport.h` |
| B Radiation and bed | §4.2.2 6-flux, §4.4 `V2` bed | new radiation and bed files, `FireWetCompanion.*` (V1 numbers frozen) |
| C CPU transport | 13-row FCT, D=11 transport/force/projection, §4.3 escalation, mirrors | `FireProductionTransport.cpp`, `FireProductionForce.*`, `FireProductionProjection.*`, `FireProductionAdvection.*`, `FireCPUBackend.*` |
| E Integration | `V2` path in the driver, humid ambient, checkpoint codec 16 (14 and 15 are taken), steam frame from Q9, evidence; integration gates | `FireRunDriver.*`, `FireRun.cpp`, `FireRunCheckpoint.*`, `FireRunFrames.cpp`, `FireSolver.*`, `FireCase.*` |
| F Coupling, schema, optics, points | implicit-coupling veto semantics and carries, schema-3 `V2` validation, water-mist optics generator, K_i multiplicity | `SimulationGroup.*`, `FireSequence*.cpp`, `FireOptics.*`, `Job.cpp` (fire medium binding), `SimulatedPoints*` |

Order: Lane 0 with F in parallel; then A, B, C and E's V1-neutral work; then E
wires the CPU `V2` run end to end; then the integration gates. Before every lane
merge the V1 freeze suite runs: `FireSolverTest` bytes, `SimulationGoldenCacheTest`,
`FireCachePlaybackTest`, `FireSequenceTest` (R216/R220), `AbiAndCodeInvariantsTest`,
`BuildParityTest`, `FireProductionCalibrationTest`, `FireCPUMetalAgreementTest`,
`FireSimulationRecordsTest`, the record generator tests, the mirror check and a
zero-warning build.

## Phase 3b plan (2026-12-16)

Phase 3b moves the V2 projected-Heun transport step (`AttemptFireProductionProjectedHeunV2StepCPU` / `AdvanceFireProductionProjectedHeunV2CPU`) onto Metal, checked against the CPU V2 reference in both certified and fast modes. The V2 source authority (`FireProductionSourceV2`), 6-flux radiation (`FireSixFluxRadiationV2`), and 2D char bed (`FireCharBedV2`) remain on the host CPU (matching V1). All five V1 MSL kernel strings (`ProjectionSource`, `ForceSource`, `SingleStageFCTSource`, `Source`, `FastModeSource`), `PayloadMerkleSource`, `RemapSource`, `R216KernelAccepted`, and `R220KernelSHA` remain byte-identical.

### Kernel & host inventory (V2 Metal vs V1 counterpart)

| V2 Metal kernel / host path | V1 counterpart | Disposition | V2 changes |
|---|---|---|---|
| `ProjectionV2Source()` (`FireProductionProjectionMac.mm`) | `ProjectionSource()` | **Copied** (new V2 MSL string beside V1) | `wordsPerInletFace = 3u` bed pack `(mask, j_f + m_w, rho_inj)` in `build_faces_v2` (per-face `rho_inj`, §4.4.2); `setup_velocity_v2`, `correct_faces_v2`, `cell_post_residual_v2` read total `j_f + m_w`; MG V-cycle, diagonal, restriction, prolongation, open classification, reductions identical in structure |
| `ProjectFireProductionV2Metal` & `ProjectFireProductionV2MetalResidentState` | `ProjectFireProductionMetalImpl` | **Copied** host path (shares `ValidateFireProductionProjectionRequest`, `MultiphaseBand`, `MultiphaseResidualWithinBand`) | §4.3 pre-loop `d[4]` `S_max` reduction; initial 19 V-cycles on open & closed/periodic domains; in-place warm-started `19 -> 38 -> 64` escalation retaining `fineLevel.pressure`; `adaptiveCycles` relaxed to `(hasOpenBoundary \|\| multiphaseEscalation)`; descriptor-driven working-set certificate |
| `ForceV2Source()` (`FireProductionForceMac.mm`) | `ForceSource()` | **Copied** (new V2 MSL string beside V1) | `setup_face_velocity_v2`, `build_cell_velocity_v2`, `build_stress_v2`, `build_face_force_v2` operate on total-mixture `rho_tot` (inertia and buoyancy `(rho_tot,f - rho_amb,tot) g`); `build_combined_rate_v2` combines `gravity + viscous + canonicalized externalMomentumRate` (phase-source rate is identically 0 in V2 because chemistry/saturation conserve total mixture); compact/WALE/hyper-Vreman/explicit-substep V1 kernels **not needed** |
| `EvaluateFireProductionNonpressureMomentumRHSV2Metal{,Resident}` | `EvaluateFireProductionNonpressureMomentumRHSMetal{,Resident}` | **Copied** host path | Accepts optional `externalMomentumRate` Private buffer (canonicalized for walls/periodic seams), `bottomInletMask`, and `rho_tot` cell/face densities; descriptor-driven working-set bytes |
| `SingleStageFCTV2Source()` (`FireProductionAdvectionMac.mm`) | `SingleStageFCTSource()` | **Copied** (new V2 MSL string beside V1) | `D = 11`, `M = 10`, `S = 8`, `13` inequality rows (`nuH2OMass` uploaded in params); shared `FireManifoldV2MassBlockScale` on rows `0..10` and `FireManifoldV2EnergyBlockScale` on rows `11..12` across `fct_build_ratios_v2`, `fct_build_face_alpha_v2`, `fct_commit_scalar_v2` (§4.1.1); `A_3s` (`3 x 10`) affine check; total-mixture (`components 2..9`) carrier in `fct_centered_momentum_carrier_v2`, `fct_compatible_stage_rate_v2`, `fct_commuting_identity_v2`, `fct_extract_total_density_v2`; masked bed faces (`u_z * Q_0`) in `fct_build_flux_pair_v2` |
| `SourceV2()` (`FireProductionAdvectionMac.mm`) | `ResidentTransportMetalContext::Source()` | **Copied** (new V2 MSL string beside V1) | `evaluate_resident_transport_v2` (8-species `cp`, 6-gas Wilke `mu`/`k` with `[250, 3000]` K clamped transport curves, `D_mol = mu / (rho_tot * 0.7)`, Vreman `nu_t` using CPU V2's `eff == PressureOpen` boundary rule); `evaluate_resident_physical_flux_v2` (bed inlet carrier subtraction + unmasked conductive wall `physicalEnergy = q_thermal` before Wall early return, `rho_tot * D_eff` Fickian diffusion projected onto `ker(C_3s)` (`10 x 6`) in double-float, 8-species 4-segment enthalpy + Fourier conduction, `physicalGas` & `physicalTotal`); `evaluate_resident_advective_pair_v2` (`ker(A_3s)` `10 x 7` MC slope, bed inlet `u_z * Q_0`); `compose_resident_flux_pair_v2` (exact `F_imposed`, `delta = 0` on masked bed faces); certified DD EOS V2 (`build_eos_endpoint_table_v2`, `build_eos_deep_prefix_table_v2`, `evaluate_resident_eos_candidate_v2` on 8 species × 4 segments, 13-row + `A_3s` + positive `C_p` lower bound + fixed `InvertEnergy` endpoint clamping without interior snapping + 6-gas `VolumeRatio`); certified DD divergence target V2 (`evaluate_resident_target_terms_v2`, `finalize_resident_target_v2` closed-box mean removal & `+0.0f` canonicalization); resident step glue (`owner_average_flux_v2`, `owner_predict_momentum_v2`, `owner_heun_momentum_v2`, `owner_pack_faces_v2`, `owner_carrier_identity_v2`, `owner_zero_mean_target_v2`) |
| `FastModeV2Source()` (`FireProductionAdvectionMac.mm`) | `FastModeSource()` | **Copied** (new V2 MSL string appended in fast mode only) | `FMDF` double-float `evaluate_resident_eos_candidate_v2_fast` (13-row + `A_3s` + `C_p` + fixed `InvertEnergy` endpoint rules + 10-level prefix bracket + Newton + 6-gas `VolumeRatio`) and `evaluate_resident_target_terms_v2_fast` (`FMDF` `D(f_N)` on 8 species + `S_src` + r70 signed tail drain) |
| `AttemptFireProductionProjectedHeunV2StepMetal` & working-set certificate | `AttemptFireProductionProjectedHeunResidentStepMetal` / `FireProductionProjectedHeunMetalOwnerWorkingSetBytes` | **Copied** resident driver (shares `FireEOSPrefixTableCache`, `FireProductionComputeMac` device discovery, `FireManifoldDescriptor`) | Executes the exact V2 3-stage step (R0 2-pass -> R1 2-pass -> Heun average & 13-row FCT -> commuting & carrier identity -> R2 endpoint projection) with zero interstage full-grid D2H transfers, typed `FireProductionV2StepRejection` classification, autorelease-pool exception boundary, and descriptor-driven working-set certificate & device admission |
| V1 Picard loop, active-set cycle canonicalization, integrated open head, r204 Merkle sealing, r217/r222/r225 diagnostics, r245 budget packet, legacy remap/palindrome, compact/WALE force | V1 `FireProductionAdvectionMac.mm` / `ForceMac.mm` | **Not needed** for V2 | V2 uses single-pass fixed-point target updates (`AdvanceFireProductionProjectedHeunV2CPU`), per-projection open classification/head, and the host-side source/radiation/bed authority |

### Size estimate & spec verification

- **Updated LOC estimate:** ~4,800–5,800 lines total (~3,700–4,400 lines of V2 MSL + Obj-C++ host code across `FireProductionProjectionMac.mm`, `FireProductionForceMac.mm`, `FireProductionAdvectionMac.mm`, and non-Apple `*Unsupported.cpp` stubs, plus ~1,100–1,400 lines of parity/integration tests). This is roughly half of the pre-Phase-3a estimate (8,000–15,000 lines) because Phase 3a established a clean single-pass V2 step (`AdvanceFireProductionProjectedHeunV2CPU`) without V1's Picard/Merkle/diagnostic machinery and already built `FireManifoldDescriptor`.
- **Spec feasibility:** Meets Appendix A §4.1–§4.4 and §7 Phase 3 as narrowed, incorporating two Phase 3a fixes already verified on CPU: (1) `InvertEnergy` clamps only outside/at `[E_lo, E_hi]` within `tolerance` (never snapping interior `(E_lo, E_lo + tol]` states to `T_min` or refusing `[E_hi - tol, E_hi)`, commit `f6c412003`); (2) V2 molecular transport clamps curve lookups to `[250, 3000]` K (`LookupTemperatureK`) and uses `eff == PressureOpen` for Vreman velocity-gradient boundaries (`FireProductionTransport.cpp:5942-5958`).

### Phase 3b audit (2026-12-16)

| Gate (Phase 3b / §7 Phase 3 on Metal) | Proving test | Status |
|---|---|---|
| Metal V2 projection: §4.3 in-place `19 -> 38 -> 64` escalation, `d[4]` `S_max` floor, §4.4 3-word bed inlet, descriptor-driven working set, adaptive fast V-cycles | `FireProductionProjectionTest`, `FireManifoldDescriptorTest` | **passes**; exact parity with CPU V2, zero interstage D2H, byte-identical repeatability; red-proven (broken per-face `rho_inj`, disabled escalation) |
| Metal V2 nonpressure momentum RHS (`ForceV2Source`): total-mixture inertia/buoyancy, zero phase source, canonicalized external momentum rate | `FireV2MetalParityTest` | **passes**; exact parity with CPU V2 across open/walled/periodic + bed + external rate; red-proven (omitted `externalRate`) |
| Metal V2 molecular transport, physical flux (bed inlet & wall conduction), 13-row FCT, certified DD EOS (including near-250 K bracket ends), divergence target + r70 drain + closed-box mean removal | `FireV2MetalParityTest` | **passes** across methane, propane, and wood V2 records; red-proven (snapping near-250 K EOS, zeroing unmasked bed wall `thermalFlux`) |
| Metal V2 fast mode (`FastModeV2Source`), resident 3-stage R0/R1/Heun/R2 step, commuting & carrier identities, typed `FireProductionV2StepRejection`, working-set admission (64³ admitted, 256³ refused) | `FireV2MetalParityTest` | **passes**; single-step and 5-step short runs match CPU V2 in certified & fast modes (centered & FCT carrier), mist column sinks, 0 interstage D2H; red-proven (disabled fast Newton loop, flipped `adv0` sign) |
| Metal V2 admission, `FireRunV2` driver parity (certified & fast), and stop/resume byte identity | `FireV2MetalParityTest`, `FireRunV2Test`, `FireSolverTest` | **passes**; 4-step tier-4 driver parity `maxRel(Q) = 6.62e-5`, `maxRel(T) = 4.24e-8` (certified) and `maxRel(Q) = 4.51e-4`, `maxRel(T) = 2.47e-6` (fast); stop at step 2 → resume to step 4 is byte-identical; red-proven (inverted Metal gravity sign) |
| Full `FireV2IntegrationGateTest` on Metal, including 64³ extended wet bed (certified & fast) | `FireV2IntegrationGateTest` (`RISE_TEST_EXTENDED=1`) | **passes** (27/27 gates, 156/156 checks); 64³ wet bed (32 steps): Metal certified `64.07 s` / fast `63.34 s` vs CPU `268.24 s` (~4.2× faster end-to-end), identical 7-digit energy/water ledgers, `metal-resident ok` (0 interstage D2H) |
| Metal-baked V2 cache through PT (Pel & spectral HWSS) against physics | `FireV2CachePTRenderGateTest` | **passes** (69/69 checks); Metal mist box matches CPU within `1.16e-5 g/m³` (`1.74e-6` rel); tier-4 V2 methane fire bakes on Metal to `0.250 s` in `18.3 s` (`max T 1421 K`, `max soot 0.181 g/m³`, `max mist 9.07e-6 g/m³`), passes transmittance, emission, outer-half-voxel, and preview provenance gates |
| Dry V1 immutability, mirrors, build parity, zero warnings (`make` + Xcode `Deployment`/`Opto`) | `/Volumes/SSD/RISE/rise-full-gates.sh` (`/Volumes/SSD/gemini-tmp/gates-phase3b`) | **passes**; all 15 V1 raw MSL strings byte-identical, `R216`/`R220` untouched, `mirrors ok`, `make` 0 warnings, Xcode `Deployment`/`Opto` baseline 4 warnings, 407/408 fast tier (only pre-existing `CstDeriveAndResolverSuiteTest`), 26/26 heavy tests + extended 64³ V2 & campfire showcase PASS |

Remaining open items (outside Phase 3b): hybrid periodic/walled boxes; owner decisions on predictive V2 evidence and V2 feasibility envelopes; bed ice model. (V2 char bed beside an active burner, event-aligned V2 timestepping, and Phase 4 landed below.)

### Phase 4 audit (2026-12-16)

| Gate (Phase 4 / §6.5 & §7 Phase 4) | Proving test | Status |
|---|---|---|
| V2 merged char bed + active burner inlets (`char_bed_bed_only` opt-in FALSE) & event-aligned V2 timestepping | `FireRunV2Test` (219/219), `FireCharBedCouplingTest` | **passes**; additive mass/thermal flux + harmonic-mean injection density; no `~1e-10 s` slivers; V2 checkpoint timeline & empty-diagnostics restore verified |
| `LiquidModel` breakup (`< 1.5 dx`) & puddle re-absorption (`>= 2.5 dx` hysteresis deadband) exact mass & MAC momentum conservation | `Phase4FourSolverBridgeGateTest` Gate 1A | **passes**; breakup mass & momentum exact `< 1e-12`, idempotent; `AbsorbLiquidDeposition` `rel_dM = 5.59e-12`, `rel_tot = 2.31e-15`, `momErr = 3.12e-16`; dynamic bisection ceiling & air-face `valid` cleanup |
| Isolated `liquid.mac <-> dispersed.parcels` in BOTH Gauss-Seidel orderings (`liquid -> parcels` & `parcels -> liquid`) + breakup checkpoint/restore | `Phase4FourSolverBridgeGateTest` Gate 1B, `ParcelSolverTest`, `LiquidCoreSuiteTest` | **passes**; single breakup spawn with zero duplication/oscillation; both orderings agree to `6e-6` (`0.04%` closed mass on 16³); bit-identical checkpoint/restore right after breakup spawn on both members |
| Owned `liquid <-> cloth` + `surface_deposition` ordering refusal (`cloth -> parcels` refused when `cloth` is owned partner) & lagged unowned `cloth -> parcels` gravity closure | `Phase4FourSolverBridgeGateTest` Gates 2A, 2C | **passes**; owned `cloth -> parcels` refused at `Configure`; unowned `cloth -> parcels` applies lagged deposition at `tStart^+` (`Pz2` relErr `0.43%`) |
| `ClothSystem` wet `ApplySurfaceDeposition`, exact BDF2 impulse shift (`vPrev += dv; xPrev -= hPrev * dv`), `SolveStatic` `triMinDensity_` floor, and `cloth.shell.state.v3` | `Phase4FourSolverBridgeGateTest` Gates 2B, 2C; `ClothSuiteTest`; `LiquidClothCouplingTest` | **passes**; mass & momentum exact `< 1e-14`; BDF2 non-uniform ratio `zErr = 0`, `xyErr = 0`; `surface_deposition` remaining-step gravity closure `relErr = 7.1e-5`; `xClosed` pre-sweep barrier restore fixes `LiquidSolver` stop/resume parity; red-proven (zeroed `remDt`, skipped `sheet.mass` restore, omitted `xClosed`) |
| Full 4-solver staggered `fire.methane` (V2 Metal fast) → `liquid.mac` → `dispersed.parcels` (32 fps) → `cloth.shell` (`owned liquid cloth`) | `Phase4FourSolverBridgeGateTest` Gate 3 | **passes**; live breakup spawns on step 1, rain locally quenches hot 520 K V2 char bed by `168.9 K` (`350.9 K` min) producing `9.05 g/m³` steam, and stop/resume at step 1 is **bit-identical across all 4 solvers** (`fire`, `liquid`, `parcels`, `cloth`) |
| Independent adversarial review (`d4ec19bde..HEAD`) & V1/ABI/build immutability | Reviewer audit + `/Volumes/SSD/RISE/rise-full-gates.sh` (`/Volumes/SSD/gemini-tmp/gates-phase4`) | **all 5 must-fix & 6 should-fix items resolved** (commit `548fc7c1b`); V1 MSL strings, `R216`/`R220`, `kSolverContractVersion`, `FireMethaneSolverVersion`, `RISE_BLENDER_API_VERSION`, and unauthored cache keys untouched |

## Windows test baseline

These results come from clean master before this work (`c709f3c30`, Windows
MSVC x64 Release), so this branch did not cause them:

- The `run_all_tests.ps1` Fire preflight aborts because
  `fire_gas_opacity_synthetic_v1.json` is stale.
- `FireCaseTest`: 1 failure, "seed 1234 has a frozen r57 source-pattern digest".
- `FireSimulationSolverTest`: 3 failures:
  - binary32 propagation;
  - r80 cycling;
  - V2/V3 projected-Heun R0/R1/R2.
- `SimulationBakeManagerTest`: 4 failures:
  - `TestGpuLock` "worker two waits for the GPU";
  - two clean-stop-log failures;
  - the `sim_cache` trusted-roots check.
- `FireSolverTest`, `FireCPUBackendTest`, `FireSequenceTest` and
  `FireCPUMetalAgreementTest` skipped. `FireSolverTest` now runs on Windows.

## Premixed burner tests on plain master

On Windows (MSVC x64 Release, after the master sync) `PremixedBurner3DTest`
failed 1 of 30 checks ("P1.2 FLASHBACK_TO_INLET triggered cleanly") and
`PremixedStoveCrownTest` did not finish in 15 minutes. The premixed code shares
no file with this branch, both pass on macOS/Metal on the final tree, and
Windows-only failures are out of scope (decision 4), so they were not chased on
Windows.

## Appendix A: specification Revision 21 (verbatim)

The Rev 21 plan, copied verbatim from the planning session that produced it
(`multiphase_fire_water_interaction_plan.md`, last updated
2026-12-10T04:55Z). Its links pointed at a Windows checkout and were rewritten to repo-relative
paths; nothing else was changed. Its line numbers come from
the tree the plan reviewed and may have drifted; the status tables above give
current ones where they matter.

---

# Molecular & Thermodynamic Cross-Simulation Interaction in RISE: Engineering Specification & Roadmap (v21)

> [!NOTE]
> **Revision 21 (Post-Round-20 Adversarial Review — Ready for Phase 0 Implementation):** Resolves all `517` cumulative code- and math-verified findings across Rounds 1–20, closing Round 20's remaining verified items: (1) non-overlapping sequential `Delta_interphase` $\to$ `Delta_sat` $\to$ `Delta_rad` substep cone budgeting (zero $\ker(A_{3\text{s}})$ nullspace mixing), convex `"grid.v1"` Aitken clamping `w[g] in [1e-4, 1.0]` (+ `+0.0f` canonicalization in `ReplaceVector`), exact sub-macro-step + staggered-`carryDose` gravitational impulse closure on `continuum_sources`, `binary32`-safe $\overline{W}_{\text{non-}v,c}^{(0)}$ reconstruction ($10^{-5}$ threshold + physical molar-mass clamp), and $\max(M_p^k, M_p^{k+1})$ condensation drag monotonicity; (2) deterministic 3-stage axis-alternating block Gauss–Seidel 6-flux sweeps, CPU in-place `19 -> 38 -> 64` projection escalation & `BurnerFace` `V2` parity, `V2` $D_{\text{mol}} = \mu_{\text{mol}}/(\rho_{\text{tot}}\text{Sc})$, and symmetric lagged/same-step `breakup_parcels` spawn rules; and (3) `MultichannelHeterogeneousMedium::RecomputeFireFidelity()` + `FrameStorage` rollback + `fire-chem-none-v1` predictive qualification in `FireOpticsPreset::EvaluateFidelity`, `FireSequence.cpp` `schema_version: 2` `"grid.v1"` + `"H2O(l)"` validation, native `FireSequenceManifest::PreflightPredictive` + host-ceiling `AttachSolverCache`, `FireSolver.cpp:630, 804` singleton removal & capability promotion, `HyperspectralRadiometricRasterizer` prepared-render & object-emitter validation parity, `Job::DescribeTimeVaryingAssets` `SimulatedGridScalarPainter` wiring, and log-domain `ComputeMediumScatterWeight<PelTag>` on fire media.

---

## 1. Executive Summary & State of the Art

RISE combines a frozen co-stepping multi-solver architecture (`kSolverContractVersion = 1`: `SimulationGroup`, CBOR caches, `grid.v1`, `points.v1`, `field.v1`, `mesh.v2`, `transform.v1`) with a NIST-grade low-Mach reactive combustion & spectral radiometry pipeline (`fire.methane` v5: NASA-9/Cantera thermochemistry, exact-rational elemental nullspaces, FDS Extinction Model 2 `StoichiometricParcelPassesCFT`, six-flux + HITEMP radiation, and spectral Planck/Mie/RDG-FA/chemiluminescence path tracing).

No existing engineering CFD or VFX system unifies **3D free-surface bulk liquids, multi-substance Lagrangian droplets, multi-species low-Mach flame & fuel-bed extinction, and spectral path-traced condensed-steam optics**:

| System / Paper | Liquid & Droplets | Thermodynamics & Extinction | Steam Optics | Gap Filled by RISE |
|---|---|---|---|---|
| **NIST FDS v6** / **FM Global FireFOAM** | Lagrangian spray parcels + 1D/2D wall film; **no 3D bulk liquid** | Ranz–Marshall / Spalding evaporation, **Extinction Model 2 ($T_{\text{CFT}}$)**, 1D pyrolysis cooling | None (diagnostic) | Coupled `liquid.mac` free-surface bulk water + spectral Mie steam & wet-char path tracing |
| **Wētā FX *Kora*** *(2024–25)* / ***Fire-X*** *(SIGGRAPH Asia 2025)* | Eulerian combustion + liquid spray (*Kora*) or SPH water (*Fire-X*) | 6-species reactive transport + latent heat & stoichiometric $\text{O}_2$ starvation | Volume shader / heuristic vapor | Certified low-Mach EOS manifold, Kirchhoff enthalpy cycle closure, Leidenfrost 2D bed, spectral Mie re-condensation |
| **Houdini Pyro+FLIP, Phoenix, Bifrost, EmberGen+LiquiGen** | FLIP / grid liquids + Pyro grids | Heuristic field sinks (subtract `T`/`fuel`, add `density`) | Artist-spawned smoke | True mass, elemental, enthalpy, and momentum conservation across solvers |

---

## 2. Multiphase Governing Equations & Exact Conservation Ledgers

### 2.1 Common Reference State ($T_{\text{ref}} = 300.0\text{ K}$), $1/64\text{ K}$-Certified `"H2O(l)"` Bridge & `V2`-Only Low-$T$ Continuations
In `fire.methane` ([FireSimulationRecords.cpp:1979-1980](../src/Library/Utilities/FireSimulationRecords.cpp#L1979-L1980)), conservative energy slot $\mathcal{H}_s$ stores **sensible enthalpy density** ($\text{J/m}^3$) anchored at $T_{\text{ref}} = 300.0\text{ K}$ with $h_{s,k}(T_{\text{ref}}) = 0$ for every constituent $k$.

To guarantee **zero First-Law drift around any non-isothermal evaporation $\to$ advection $\to$ cooling $\to$ re-condensation cycle**, every volatile `SubstanceRecord` anchors its condensed total specific enthalpy $h_p$ relative to **its target gas vapor species at $T_{\text{ref}} = 300.0\text{ K}$** ($h_{v}(T_{\text{ref}}) \equiv 0$, $h_{v}(T) \equiv h_{s,v}(T)$):
* **Low-$T$ `[200, 300] K` Parcel Continuation (`propane` Support), Byte-Frozen `V1` Snapshots & `V2` `[250, 5000] K` Records:**
  * Every `SubstanceRecord` embeds a self-contained `[200.0 K, 300.0 K]` vapor/liquid polynomial $C^1$-joined to `FireThermochemistrySpecies` at $300.0\text{ K}$, so cryogenic/LPG sprays — specifically **`propane` (`C3H8`, $T_{\text{sat}}(1\text{ atm}) = 231.02\text{ K} \in [200, 300]\text{ K}$)** — evaluate parcel-side $h_{s,v}(T_p)$, $h_{s,v}(T_{\text{sat}})$, and Clausius–Clapeyron saturation cleanly across Phases 1–3 while all Eulerian `V2` fuel records share a unified `[250.0, 5000.0] K` `common_temperature_domain_K` ([FireSimulationRecords.cpp:1858](../src/Library/Utilities/FireSimulationRecords.cpp#L1858)).
  * Keep all committed `V1` source snapshots (`fire_sim_open_sources_v1.json`, `fire_sim_propane_source_v1.json`, `fire_sim_wood_source_v1.json`, `EXPECTED_SOURCE_SNAPSHOT_SHA256` at [tools/generate_fire_simulation_records.py:47](../tools/generate_fire_simulation_records.py#L47), and `kFireGasOpacityHITEMPPlanckMeanV1`) **100% byte-frozen**. For `[300, ...] K`-only fuel species (`C3H8`, `C2H4`, `CH3CHO,ethanal` $\implies$ `WOOD_VOL`), prepend a `V2`-only `[250.0, 300.0] K` $C^1$-continuous NASA-9 segment anchored at `300.0 K` (admitting `V2` fuel continuation certificates in [FireSimulationRecords.cpp:3473-3475](../src/Library/Utilities/FireSimulationRecords.cpp#L3473-L3475)), and supply `250.0 K` & `275.0 K` Cantera transport knots via a separate committed `docs/data/source_pulls/fire_sim_v2_low_temp_transport_v1.json` sidecar (`111` knots on `[250.0, 3000.0] K` $\le 128\text{u}$).
  * Add `acceptedTemperatureMinK` (`300.0` in `V1`, `fuel.TemperatureMinK() == 250.0` in `V2`) and `acceptedTemperatureMaxK` (`2300.0` in `V1`, `fuel.TemperatureMaxK() == 5000.0` in `V2`) to `FireCase::Derived` (keeping `pilotAmbientTemperatureK = 300.0` for the physical $300 \to 900\text{ K}$ pilot ramp at [FireCase.cpp:545, 671-679](../src/Library/Utilities/FireCase.cpp#L671-L679)), and wire `[acceptedTemperatureMinK, acceptedTemperatureMaxK]` uniformly across **all** CPU & Metal EOS admissibility and temperature-inversion sites (`FireProductionAdvectionMac.mm:11719-11722`, `FireCPUBackend.cpp:249-250, 295-296`, `FireRunDriver.cpp:3094-3095`, `FireProductionSource.cpp`, and `FireRunCheckpoint.cpp:213-244`).
  * On $[T_{\min,\text{sub}}, T_{\text{sat}}(p_0)]$ ($T_{\min,\text{sub}} = 200.0\text{ K}$), liquid enthalpy is $h_\ell(T) = -L_v(T_{\text{ref}}) + c_{p,\ell}(T - T_{\text{ref}})$, fixing $L_v(T) \equiv h_{s,v}(T) - h_\ell(T) = L_v(T_{\text{ref}}) + h_{s,v}(T) - h_{s,\text{cond}}(T)$ (water: $L_v(300\text{ K}) = 2.438\text{ MJ/kg}$, $L_v(373.15\text{ K}) = 2.257\text{ MJ/kg}$).
  * Above $373.15\text{ K}$, Eulerian `"H2O(l)"` declares `phase = "aerosol_liquid"` ([FireSimulationRecords.cpp:1848, 3424](../src/Library/Utilities/FireSimulationRecords.cpp#L1848), [tools/generate_fire_simulation_records.py:818](../tools/generate_fire_simulation_records.py#L818)) and uses a **4-segment NASA-9 table** (`[250, 373.15] K` constant $c_{p,\ell}$, `[373.15, 500.0] K` cubic Hermite $C^1$ bridge, `[500, 1000] K` CEA `H2O`, `[1000, 5000] K` CEA `H2O`), keeping $h_{s,\text{H2O}(l)}(300\text{ K}) = 0$ and $L_v(T) \ge 2.11\text{ MJ/kg}$ across $[250, 5000]\text{ K}$.
  * Anchor `hs_offset_J_per_kg` in `clipped_thermo_species` ([tools/generate_fire_simulation_records.py:747-778](../tools/generate_fire_simulation_records.py#L747-L778)) on the segment containing `reference_temperature = 300.0 K` first, propagating $C^0$ continuity both downward and upward. Refine `CpDerivativeBound` subintervals in [FireSimulationRecords.cpp:1478, 3492-3498](../src/Library/Utilities/FireSimulationRecords.cpp#L1478) (`certificateWork` cap `16000000`) and [tools/generate_fire_simulation_records.py:725-736](../tools/generate_fire_simulation_records.py#L725-L736) to `min(65536, max(1, ceil(span * 64.0)))` ($h \le 1/64\text{ K}$), certifying `CertifiedCpLower = 1948.1 > 1900 J/(kg*K)` on `[373.15, 500.0] K` while leaving embedded dry `V1` records 100% valid without regeneration (`line 1890`).
* **Meltable Solid Phase (`meltable_solid`, e.g., `ice`/hail/wax with $T_m = 273.15\text{ K}$ and fusion heat $L_f(T_m)$):**
  Specific enthalpy $h_p$ ($\text{J/kg}$) uniquely determines $T_p(h_p)$ and liquid fraction $f_\ell(h_p) \in [0, 1]$ across solid ($h_p \le h_{\text{ice}}(T_m) \equiv h_\ell(T_m) - L_f(T_m)$, $f_\ell = 0$), isothermal slush ($h_{\text{ice}}(T_m) < h_p < h_\ell(T_m)$, $T_p \equiv T_m$, $f_\ell = \frac{h_p - h_{\text{ice}}(T_m)}{L_f(T_m)}$), liquid ($h_\ell(T_m) \le h_p \le h_\ell(T_{\text{sat}}(p_0))$, $f_\ell = 1$), and boiling plateau ($h_p \ge h_\ell(T_{\text{sat}}(p_0)) \implies T_p \equiv T_{\text{sat}}(p_0)$), with $L_{\text{eff}}(h_p) \equiv h_{s,v}(T_p(h_p)) - h_p > 0$.
* **Inert Thermal/Radiative Solid Phase (`char_ember`, `has_vapor_phase == false`, Preserving `V2` $\ker(A_{3\text{s}})$):**
  `char_ember` sets `has_vapor_phase = false` ($p_{\text{sat}}(T) \equiv 0$, $B_M \equiv 0$, $\dot{M}_{\text{Euler},p} \equiv 0$, `mass_rate_fuel = 0`, `mass_rate_h2o = 0`, $\rho_d = 1350\text{ kg/m}^3$, JANAF graphite $h_{\text{char}}(T)$ anchored to $h_{\text{char}}(300\text{ K}) = 0$ on $[200, 5000]\text{ K}$, $Q_{\text{abs}} = 0.92$), exchanging drag momentum, sensible convection $\dot{Q}_{\text{conv}}$, and thermal radiation $\dot{Q}_{\text{rad}}$ while preserving $A_{3\text{s}} Q = 0$ identically (optional `ember_oxidation_mode = "visual_burnout"` allowed strictly in `preview_only` / standalone `dispersed.parcels`, refused in `predictive` mode).
* **Phase-Branched Piecewise Clausius–Clapeyron Curves:** $\ln\frac{p_{\text{sat}}(T)}{p_{\text{anchor}}} = \int_{T_{\text{anchor}}}^T \frac{L_{\text{phase}}(T')}{R_v T'^2}\,dT'$ integrates analytically across segments along liquid/mist $p_{\text{sat},\ell}(T)$ anchored at $(T_{\text{sat}}(p_0), p_0)$ down to $200\text{ K}$ (`phase == liquid`, `c_steam`, or $f_\ell > 0$) and solid $p_{\text{sat,ice}}(T)$ anchored continuously at $(T_m, p_{\text{sat},\ell}(T_m))$ with $L_{\text{sub}}(T)$ for `meltable_solid` at $f_\ell = 0$ ($T \le T_m$).

### 2.2 Exact Discrete Telescoping Ledgers, Canonical Source Substep Realizability & Programmatic `FireManifoldDescriptor`
Throughout §2.2 and §3.1–3.2, $(M_p, H_p, \mathbf{P}_p, \Delta E_{\text{rad},p}, \mathbf{I}_{\text{grav},p}^{\text{eff}}) \equiv (m_p, m_p h_p, m_p \mathbf{v}_p, \Delta E_{\text{rad},p}, \mathbf{g}\int_0^{\Delta t_{\text{eff}}} M_p(\tau)d\tau)$ denote **extensive per-droplet** conserved quantities ($\text{kg}$, $\text{J}$, $\text{kg\cdot m/s}$), scaled to the super-parcel strictly once by multiplicity $N_p \ge 1$. Effective kinematic duration is $\Delta t_{\text{eff}} \equiv (M_p^{k+1} == 0.0) ? \Delta t_{\text{alive}}^{\text{post}} : \Delta t_{\text{sub}}^{(k)}$, and along $r_p^k \to r_p^{k+1}$, $\mathbf{I}_{\text{grav},p}^{\text{eff}} \equiv \mathbf{g}\,\frac{4}{3}\pi\rho_d\Delta t_{\text{eff}}\cdot\frac{2}{5}\frac{(r_p^k)^4 + (r_p^k)^3 r_p^{k+1} + (r_p^k)^2(r_p^{k+1})^2 + r_p^k(r_p^{k+1})^3 + (r_p^{k+1})^4}{r_p^k + r_p^{k+1}}$ (`0` when $r_p^k + r_p^{k+1} == 0$). Using cell-centered CIC weights $w_{p \to c}$ ($\sum_c w_{p \to c} = 1$, $V_c = \Delta x^3$), substep increments divide by $\Delta t_{\text{macro}}$ at macro-step commit:
1. **Species Mass Increment ($\text{kg/m}^3$):** $\Delta \rho_{v,c \leftarrow p} = -\frac{N_p w_{p \to c}}{V_c}\left(M_p^{k+1} - M_p^k\right)$.
2. **Gas Sensible Enthalpy & Cell-Local Radiation-Field Attribution ($\text{J/m}^3$, Zero CIC Cross-Cell Phantom Emission):**
   * Purely convective + phase-change gas sensible enthalpy increment: $\Delta \mathcal{H}_{s,c \leftarrow p} = -\frac{N_p w_{p \to c}}{V_c}\left[\left(H_p^{k+1} - H_p^k\right) - \Delta E_{\text{rad},p}\right]$ (zero $(G_c - G_p)$ kick on cold gas cells!).
   * Parcel $p$'s non-negative thermal emission is $E_{\text{emit},p}^{\text{real}} \equiv \theta_{\text{floor},p}^{(k)}\big(f_{\text{cap},p,\text{rad}}^{(k)} A_{\text{rad},p} - \Delta E_{\text{rad},p}'\big) \ge 0$ (`ApportionCappedHeat`), and its **cell-$c$-local radiation-field net extraction** is
     $$\Delta E_{\text{rad-field},c \leftarrow p} \equiv w_{p\to c}\Big(\theta_{\text{floor},p}^{(k)} f_{\text{cap},p,\text{rad}}^{(k)}\Delta t_{\text{alive}}^{\text{post}} Q_{\text{abs},p}\pi\overline{r_{p,\text{post}}^2}\, G_{c,\text{served}} - E_{\text{emit},p}^{\text{real}}\Big), \qquad \sum_c \Delta E_{\text{rad-field},c\leftarrow p} \equiv \Delta E_{\text{rad},p},$$
     accumulated into `continuum_sources.spray_rad_net_rate` (`conserveIntegralDose = true`), while `continuum_sources.spray_rad_emit` (9th channel, $\text{W/m}^3$, `conserveIntegralDose = false`) accumulates $e_{\text{spray},c}^{\text{real}} \equiv \frac{1}{\Delta t_{\text{macro}} V_c}\sum_{k,p} N_p w_{p\to c} E_{\text{emit},p}^{\text{real}} \ge 0$.
3. **Adjoint Cell-to-MAC Momentum Transfer & `FireProductionCanonicalSourceAuthority::Build` Substep Realizability:**
   * Parcels interpolate $\mathbf{u}_g(\mathbf{x}_p) = \sum_c w_{p\to c}(\mathcal{A}_{f\to c}\mathbf{u}_f)_c$ and accumulate total substep impulse density $\Delta \mathbf{p}_{c \leftarrow p} = -\frac{N_p w_{p \to c}}{V_c}\big[(\mathbf{P}_p^{k+1} - \mathbf{P}_p^k) - \mathbf{I}_{\text{grav},p}^{\text{eff}}\big]$, **plus the exact sub-macro-step evaporation/condensation gravitational timing residual $\delta\mathbf{I}_{\text{grav,substep},p}^{(n)} = N_p\big[\frac{M_p^{n-1} + M_p^{\text{end}}}{2}\mathbf{g}\Delta t_{\text{macro}} - \sum_k \mathbf{I}_{\text{grav},p}^{\text{eff},(k)} - \mathbb{I}_{\text{dep}}\,M_p^{\text{hit}}\mathbf{g}(t_n - t_{\text{hit}})\big]$ ($M_p^{\text{end}} \equiv \mathbb{I}_{\text{dep}}\,M_p^{\text{hit}} + (1 - \mathbb{I}_{\text{dep}})\,M_p^n$; identically $\mathbf{0}$ for constant $\dot{M}_p$ or non-evaporating deposition, exact for mid-step burnout!)**, mapped to MAC faces via $(\mathcal{R}_{c\to f}\dot{\mathbf{p}})_{f_a} = \frac{1}{V_{f_a}}\sum_{c \ni f_a} \frac{1}{2} V_c \dot{p}_{c,a}$ ($V_{f_a} = \Delta x^3$ interior, $\frac{1}{2}\Delta x^3$ open boundary half-cells).
   * **`V2` Single-Velocity Total-Mixture MAC Momentum, `V1` `chemGasSourceRateKGPerM3S_` & Non-Overlapping Sequential Substep Cone Budget ([FireProductionSource.cpp:158](../src/Library/Utilities/FireProductionSource.cpp#L158)):**
     * In **`V2` only** (keeping `V1` 100% byte-frozen on gas-only $\rho_g$), define MAC momentum $\mathbf{m}_f = \rho_{\text{tot},f}\mathbf{u}_f$ and its inertial/buoyancy face density (`OwnerMixtureDensityV2`, `ProjectionV2Source()`, `ForceV2Source()` + `BuildFireProductionFrozenForceFieldsImpl` [`FireProductionForce.cpp:1163, 1215, 1280, 1450`] gated on `bottomInletMask = (j_f > 0) || (m_dot_water > 0)`, `RemapFireProductionDualMomentum`, `physicalTotalMassFluxKGPerM2S = sum_{s=1}^8 physicalMass[s]`, **and all 5 `SingleStageFCTV2Source()` / CPU FCT momentum-carrier & commuting-identity sites [`fct_accepted_total_mass`, `fct_centered_momentum_carrier` into `central[speciesBegin*all + gid]` using `physicalTotalMass`, `fct_extract_total_density`, `fct_commuting_identity`, and CPU `advectiveTotal{Low,Delta}Flux` / `acceptedTotalMassFlux` / `centeredCellTotalDensity`] summing total mixture species `components 2..9` [$S = 8$]**, plus `molecularNu = mixtureMu / rho_tot` and `D_mol = mixtureMu / (rho_tot * Sc)` in `V2` transport [`FireProductionTransport.cpp:2423-2429`] so $\mu_{\text{eff}} = \mu_{\text{mol}} + \rho_{\text{tot}}\nu_t$ and $\rho_{\text{tot}} D_{\text{eff}} = \mu_{\text{mol}}/\text{Sc} + \rho_{\text{tot}}\nu_t/\text{Sc}_t$ without inflating molecular viscosity or diffusion in heavy mist!) on the **total co-moving Eulerian mixture density** $\rho_{\text{tot}} = \sum_{s=1}^8 \rho_s = \rho_g + \rho_{\text{C(gr)}} + \rho_{\text{H2O}(l)}$ (whose continuity under $\ker(C_{3\text{s}})$ has zero diffusive mass flux and zero net chemical/saturation mass source $\sum_{s=1}^8 \Delta\rho_{s,\text{chem}} \equiv 0 \implies \text{chemMixtureSourceRate} \equiv 0.0\text{f}$ in `V2`, restoring condensed-mist gravitational weight $(\rho_{\text{tot},f} - \rho_{\text{amb}})\mathbf{g}$ with two-sided gravity-wave CFL `9.80665 * std::fabs(ambient.TotalDensity() - rhoTot) / rhoTot` at `FireRunDriver.cpp:2722-2723`, and making $\sum_f V_f\mathbf{m}_f$ the exact staggered `[MAC gas + co-moving Eulerian condensed C(gr)/H2O(l)]` momentum!), while keeping ideal-gas EOS $p/p_0$, low-Mach $S_{\text{div}}$ (`physicalGasFluxKGPerM2S`), and `medium_state.rho_g` strictly on gas-only $\rho_g$. In **`V1`** (Phase 2), retain `chemGasSourceRateKGPerM3S_` (`cells` floats, strictly `chemSourceDelta[gasBegin..gasEnd) / dt`) on `FireProductionFrozenSourcePacketSeal` + `ResidentFrozenSourceMetalAuthority` so `cellGasPhaseSourceRateKGPerM3S` ([FireProductionForce.cpp:2639, 3872](../src/Library/Utilities/FireProductionForce.cpp#L2639), `owner_gas_source` [FireProductionAdvectionMac.mm:3891-3895](../src/Library/Utilities/FireProductionAdvectionMac.mm#L3891-L3895)) never double-counts interphase carrier momentum.
     * Bound `FireSolver`'s internal substep $\Delta t_{\text{sub}}$ on interphase/bed/saturation-active cells (in `FireCase::SelectTimeStepS` and by returning a retryable substep rejection from `FireProductionCanonicalSourceAuthority::Build` so `FireRunDriver` halves `trialStep *= 0.5` internally without shrinking $\Delta t_{\text{macro}}$) such that $\Delta t_{\text{sub}}\big(\text{outflowRate}_c/\Delta x + 6 D_{\max,c}/\Delta x^2 + \mathbb{I}_{z_c=0}\frac{h_{\text{conv},c}}{\rho_{g,c} c_{p,g,c}\Delta z}\big) \le 0.40 \implies \alpha_{\text{sub},c} \equiv 0.50 > \beta_{\text{macro}} = 0.45$. Inside `FireProductionCanonicalSourceAuthority::Build` (invoked inside the `trialStep` halving loop at [FireRunDriver.cpp:3011](../src/Library/Simulation/Fire/FireRunDriver.cpp#L3011); enforce symmetric two-sided `std::fabs(scaled) > 0.5` / `maximumAbsScaledDivergence` in `FrozenSourcePacketExpansionAdmissible` at [FireProductionSourceKernel.h:1998](../src/Library/Utilities/FireProductionSourceKernel.h#L1998) whenever `V2 || hasInterphaseSources` while keeping dry `V1` one-sided `scaled > 0.5` bit-identical, canonicalize `+0.0f` / `+0.0` across `sourceDelta_`, `divergenceTargetPerS_`, `chemGasSourceRateKGPerM3S_`, `externalMomentumRateKGPerM2S2`, and all 12 `double` diagnostic arrays to prevent `-0.0f` `seal.Matches()` / Metal `failure |= 2048u` rejections, bypass [FireRunDriver.cpp:3112](../src/Library/Simulation/Fire/FireRunDriver.cpp#L3112)'s unused 9-component host `MonitoredProductionTangentDivergenceTarget3D` whenever `persistence.UsesProjectedHeunOwner() && (FireFastMode() || isV2 || hasInterphaseSources)`, and remove the premature `break;` on retryable resident projected-Heun rejections at [FireRunDriver.cpp:4054](../src/Library/Simulation/Fire/FireRunDriver.cpp#L4054) so rejected attempts fall through to `trialStep *= 0.5` at `4096-4105`), **allocate the single cone budget $\alpha_{\text{sub},c} Q_c^m + \Delta Q_{\text{tot}} \in \mathcal{K}$ strictly sequentially by source class without mixing $\ker(A_{3\text{s}})$ nullspace directions:**
       1. *External `Delta_interphase` first (against $\alpha_{\text{sub},c} = 0.50 > \beta_{\text{macro}} = 0.45$):* Clamp negative interphase vapor withdrawal strictly against $-\alpha_{\text{sub},c} Q_c^m[v]$, applying all $Q_{0/1}$ shifts ($\delta\rho_{v,\text{clip}} \ge 0$), enthalpy shifts ($+\delta\rho_{v,\text{clip}}\,h_{s,v}(T_c^{\text{chem}})$ in $\ker(A_{3\text{s}})$), Galilean-invariant `externalMomentumRateKGPerM2S2` refunds ($+\frac{1}{\Delta t_{\text{sub}}}\mathcal{R}_{c\to f}\big(\delta\rho_{\text{clip},c}(\mathcal{A}_{f\to c}\mathbf{u}_f^m)_c\big)$), `interphaseCarry` banking, and `HasCouplingVeto()` strictly to `Delta_interphase` clips. Decompose post-mass-clip interphase (+ Phase-2 volumetric bed) enthalpy into isothermal mass-carried $\Delta\mathcal{H}_{s,\text{iso},c} \equiv \sum_{v\in\{\text{FUEL,H2O}\}} \Delta\rho_{v,\text{interphase},c}^{\text{eff}}\, h_{s,v}(T_c^{\text{chem}})$ plus pure thermal excess $\Delta\mathcal{H}_{s,\text{thermal},c} \equiv \Delta\mathcal{H}_{s,\text{interphase},c}^{\text{after-mass-clip}} - \Delta\mathcal{H}_{s,\text{iso},c}$, and shrink only $\Delta\mathcal{H}_{s,\text{thermal},c}$ by $\lambda_c \in [0, 1]$ toward `0` so $\alpha_{\text{sub},c} Q_c^m + \Delta Q_{\text{chem}} + \Delta Q_{\text{interphase}}^{\text{eff}} \in \mathcal{K}$ (since $T(\lambda_c = 0) \equiv T_c^{\text{chem}} \in [T_{\min,\text{adm}}, T_{\max})$, a Second-Law-preserving $\lambda_c \in [0, 1]$ always exists even below $300\text{ K}$!).
       2. *Internal `Delta_sat` second (strictly within the **remaining** post-`(chem + interphase)` $\alpha_{\text{sub},c}$ species & enthalpy headroom):* Bound $\delta\rho_{\text{cond}}$ (§4.1.3) strictly inside the residual $\alpha_{\text{sub},c} Q_c^m + \Delta Q_{\text{chem}} + \Delta Q_{\text{interphase}}^{\text{eff}}$ cone along its own internal $[0, 0, \dots, -\delta, 0, 0, +\delta, +\delta L_v(T_{\text{ref}})]^T$ direction (zero $Q_1$, zero momentum, zero carry, zero `HasCouplingVeto()`).
       3. *6-flux `Delta_rad` third (full combined cone verification):* After §4.2.2's conservative 6-flux sweep, verify the full combined lower/upper enthalpy cone $\alpha_{\text{sub},c} Q_c^m + \Delta Q_{\text{chem}} + \Delta Q_{\text{interphase}}^{\text{eff}} + \Delta Q_{\text{sat}} + \Delta Q_{\text{rad}} \in \mathcal{K}$; if radiative cooling alone breaches the lower $\alpha_{\text{sub},c}$ headroom, return a retryable substep rejection (`trialStep *= 0.5`, shrinking $\Delta\mathcal{H}_{s,\text{rad}}$ as $O(\Delta t)$ without raising `HasCouplingVeto()`).
     * Expose a retryable coupling-clip veto `ISimulationSolver::HasCouplingVeto()` (cleared on each `Advance` entry and raised only when genuine macro-step depletion still clips at $\alpha_{\text{sub},c} = 0.50$, i.e. $\max_c(\sum_v |\delta\rho_{v,\text{clip}}| + |\delta\mathcal{H}_{s,\text{clip}}|) > 0$ or $\max_c |\delta\dot{q}_{\text{spray-sync},c} - \delta\dot{q}_{\text{spray-sync},c}^{\text{eff}}| > 0$). In `SimulationGroup::StepInterval` ([SimulationGroup.cpp:1049-1153](../src/Library/Simulation/SimulationGroup.cpp#L1049-L1153)), `HasCouplingVeto()` **forces `converged = false`** (never accepting a clipped iterate, while letting pass `k = 1` replace stale pass-0 warm-starts or $G(t_{n-1})$!) and triggers early `break` $\to$ `restore()` + `Halve` only once either (a) all link residuals already converged (`linkConverged == true` for every link) yet `HasCouplingVeto()` remains true, or (b) `k >= 1` with all vetoing links `l->fresh` and unchanged served inputs, or (c) `k + 1 == policy_.subIterations`; in `policy staggered`, bank paired `interphaseMassCarryKGPerM3` ($-\delta\rho_{\text{clip},c} \le 0$), `interphaseEnthalpyCarryJPerM3`, **and Galilean-invariant deferred carrier momentum `interphaseMomentumCarry` ($-\delta\rho_{\text{clip},c}(\mathcal{A}_{f\to c}\mathbf{u}_f^m)_c$, plus exact trapezoidal in-flight weight $\frac{1}{2}(M_{\text{clip},c}^{m-1} + M_{\text{clip},c}^m)\mathbf{g}\Delta t_{\text{sub}}$ per `FireSolver` substep!)** (persisted in `FireRunCheckpoint` v2, drained on subsequent substeps/6-connected vapor-bearing neighbors, and summed alongside `V2` total-mixture MAC momentum $\sum_f V_f\mathbf{m}_f$ in closed-inventory conservation ledgers).
   * **MAC-Face `externalMomentumRateKGPerM2S2` & Mechanical Mirror Regeneration:** Add optional `externalMomentumRateKGPerM2S2` (`allFaces` floats) to `FireProductionNonpressureMomentumRHSRequest`, `ResidentProjectedHeunMetalOwner` (compiled in a **separate auxiliary `MTLLibrary`** for `V1` so the 5 hashed `V1` MSL strings and `R216KernelAccepted`/`R220KernelSHA` remain 100% unchanged, and included directly in `V2`'s `ForceV2Source()`, uploaded once in `Prepare` preserving `R201` at [AbiAndCodeInvariantsTest.cpp:3474-3479](../tests/AbiAndCodeInvariantsTest.cpp#L3474-L3479)), and `FireProductionAcceptedStageBudget` / `FastModeConservationCheck` (parameterized by `speciesBegin = D - S - 1`, `energyRow = D - 1`, `totalMassRow = D` at [FireRunDriver.cpp:1404-1420](../src/Library/Simulation/Fire/FireRunDriver.cpp#L1404-L1420), clamping published `"steam"` `"grid.v1"` frames via `(q9 > 0.0f) ? (1000.0f * q9) : 0.0f`). Mechanically regenerate `tests/fire_production_{fp64,trace}/*` + `SourceManifest.h`.
4. **Single-Source Programmatic `FireManifoldDescriptor` (`V1` Byte-Frozen vs. `V2` Multiphase CPU/Metal Parity):**
   * **`V1` (100% Byte-Frozen):** `D = 9, M = 8, S = 7, gas = [1..6], condensed = [7], affine = 3x8` (rank 3, nullity 5), `constraints = 11, maxSegments = 3`. Keep **all 5 hashed `V1` MSL kernel strings** (`Source()`, `SingleStageFCTSource()`, `ForceSource()`, `ProjectionSource()`, `PayloadMerkleSource()`), `FastModeSource()`, `MetalLevelParameters` (`100u` B), and `V1` `hasPrescribedInlet = !bottomFuelMassFluxKGPerM2S.empty()` **100% untouched** (`R216KernelAccepted` & `R220KernelSHA` bit-identical).
   * **`V2` (Programmatic `FireManifoldDescriptor` Contract):** `D = 11, M = 10, S = 8, speciesBegin = 2, gas = [2..7], condensed = [8..9], affine = 3x10` (rank 3, `advectiveNullity = 7`, `advectiveBasis = 70u` floats), `constraints = 13, maxSegments = 4u`, transport knots `111u <= 128u`, collision-free 4-segment obligation bitmasks (`7u + min(seg, 3u)` in `eosObligations_` vs. `seg < 3u ? (7u + seg) : 13u` in `physicalObligations_`), and dedicated `V2` MSL kernel sets (**`SourceV2()`**, **`SingleStageFCTV2Source()`**, **`FastModeV2Source()`**, **`ForceV2Source()`**, **`ProjectionV2Source()`**) carrying `float nuH2OMass` on device (`FCTParamsV2` / `EOSParamsV2` / `eosThermoV2`).
   * **Single-Source Buffer & Certificate Accounting Invariant:** Derive **every** CPU and Metal buffer length, `Prepare()` `copyIn` `inputBound` (`AdvectionMac.mm:9914`), `FireProductionProjectedHeunMetalOwnerWorkingSetBytes` (`12045`), `PhysicalFluxMetalAccountingBytes` (`12627`), `ProjectionWorkingSetBytes` (`Projection.cpp:158`, `ProjectionMac.mm:859, 880, 1053, 1153`), `EOSPrefixTableBytes` (`cache.thermochemistry.size() == eosThermoHost_.size()` guard at `8266`, `2u * S + 1023u` threads at `8292`, **also routing `FireParameterSchema.cpp:210, 328-359` & `FireSolver.cpp:901` through `FireManifoldDescriptor` and deleting the duplicated `V1` literal at `FireParameterSchema.cpp:193`**), `budgetBytes`, `publicationBytes`, and `ProjectedHeunObserverPacketBytes` programmatically from `FireManifoldDescriptor(version, hasInterphase, hasChemGasRate, hasExternalMomentum, hasBottomBed, wordsPerInletFace)` — never from duplicated literal constants — and admit `FireCPUBackendHostCeilingBytes()` (`min(physicalBytes / 2, 32 GiB)`, retaining the `2 GiB` fallback only when `workingSetLimitBytes == 0`) with capped `FireWorkerCapacity()` (`<= 64` / `FireWorkerPool()` high-water mark) across **all** CPU working-set checks (`FireProductionSource.cpp:134-171`, `FireProductionTransport.cpp:1120, 2589, 2723, 2927, 3095, 3382, 3755, 4144`, and `FireProductionForce.cpp:1025, 1113, 1390, 1519`) so `128^3`–`256^3` CPU grids and $\ge 256$-thread workstations pass cleanly (`FireCPUMetalAgreementTest`).

### 2.3 Exact Low-Mach Volume Divergence ($\nabla \cdot \mathbf{u}$) Physics
For vapor molar mass $W_v$, gas density $\rho_g$, gas mean molar mass $\overline{W}_g$, and total mixture heat capacity $C_T(T_g) = \sum_{k\in\text{all}} \rho_k c_{p,k}(T_g)$, `DivergenceFromDiscreteIncrement` ([FireSimulationRecords.cpp:3114-3119](../src/Library/Utilities/FireSimulationRecords.cpp#L3114-L3119)) yields $\nabla \cdot \mathbf{u} = \frac{\dot{S}_v}{\rho_g}\frac{\overline{W}_g}{W_v} - \frac{\frac{N_p}{V}\dot{Q}_{\text{conv}} + \dot{S}_v(h_{s,v}(T_g) - h_{s,v}(T_p))}{C_T(T_g)\,T_g}$.

---

## 3. Unconditionally Stable Parcel Physics & Zalesak One-Sided Voxel Shadow Budget

### 3.1 Burnout-Safe Drag, Species-Specific Carrier $B_M$ & Sign-Free Universal `ApportionCappedHeat`
1. **Burnout-Safe Aerodynamic Drag & Gravitational Attenuation Factors:** Short-circuit complete burnout **$M_p^{k+1} == 0.0 \implies (E_1 = 1.0,\; \phi_2 = 1.0,\; \mathbf{P}_p^{k+1} = \mathbf{0})$** without dividing by $\tau_{v,p}(0) = 0$; for $M_p^{k+1} > 0$, evaluate $x = \Delta t_{\text{eff}} / \tau_{v,p}(r_p^{k+1})$ in `binary64`:
   $$E_1(x) = -\text{expm1}(-x), \qquad \phi_2(x) = \begin{cases} x\Big(\frac{1}{2} - x\big(\frac{1}{6} - \frac{x}{24}\big)\Big), & x < 10^{-3} \\[4pt] 1 + \dfrac{\text{expm1}(-x)}{x}, & x \ge 10^{-3} \end{cases}$$
2. **EOS-Consistent Frozen-$k=0$ Carrier Molar Mass $\overline{W}_{\text{non-}v,c}^{(0)}$, Species-Specific $\rho_{\text{non-}v,c}^{(k)}$ & Division-Free $B_M \in [-0.90, 20.0]$:**
   At substep $k = 0$, read EOS mean molar mass $\overline{W}_{g,c}^{(0)}$ directly from `medium_state` (never inferred from $\rho_g R_u T / p_0$), reconstruct $\overline{W}_{\text{non-}v,c}^{(0)} = (1 - Y_{v,g,c}^{(0)} \le 10^{-5}) ? W_{\text{carrier}} : \text{clamp}\!\big(\frac{1 - Y_{v,g,c}^{(0)}}{\max(10^{-12},\; 1/\overline{W}_{g,c}^{(0)} - Y_{v,g,c}^{(0)}/W_v)},\; W_{\min,\text{gas}},\; W_{\max,\text{gas}}\big)$ (`[16.0, 45.0] kg/kmol` on the fire manifold, `[2.0, 200.0] kg/kmol` generically, preventing `binary32` cancellation collapse in near-pure-steam pockets!), and define species-$v$-specific carrier density $\rho_{\text{non-}v,c}^{(k)} \equiv \max(0.0,\; \rho_{g,c}^{(k)} - \rho_{v,c}^{(k)})$. Evaluate $Y_{v,g} = \rho_{v,c}^{(k)} / \rho_{g,c}^{(k)}$, $X_{v,s} = \text{clamp}(p_{\text{sat,branch}}(T_p^k)/p_0,\; 0.0,\; 1.0)$, $Y_{v,s} = \frac{X_{v,s} W_v}{X_{v,s} W_v + (1 - X_{v,s})\overline{W}_{\text{non-}v}^{(0)}} \in [0, 1]$, division-free $B_M \in [-0.90, 20.0]$, 3 Abramzon–Sirignano Picard steps, $s_p^{\text{diff}} = \max(0, s_p^k + \dot{s}_p\Delta t_{\text{sub}}^{(k)})$, **sub-boiling diffusive survival duration $\Delta t_{\text{alive}}^{\text{diff}} \equiv (\dot{s}_p < 0 \land s_p^k + \dot{s}_p\Delta t_{\text{sub}}^{(k)} < 0) ? (-s_p^k / \dot{s}_p) : \Delta t_{\text{sub}}^{(k)}$**, and $(\bar{r}_p, \overline{r_p^2})$ averaged over $\Delta t_{\text{alive}}^{\text{diff}}$ (so sub-boiling diffusive burnout $M_p^{\text{diff}} == 0$ never integrates convection, radiation, opacity, or gravity past its true survival time $\Delta t_{\text{alive}}^{\text{diff}}$!).
3. **Sign-Free Universal `ApportionCappedHeat` ($\forall\Delta E_{\text{target}} \in \mathbb{R}$) & Extensive Enthalpy Solve:**
   Let $\Delta Q_{\text{conv,raw}}(\bar{r}, T) \equiv \Delta t_{\text{alive}}\dot{Q}_{\text{conv}}(\bar{r}, T)$, $A_{\text{rad}}(\Delta t_{\text{alive}}, \overline{r^2}) \equiv \Delta t_{\text{alive}} Q_{\text{abs},p}\pi\overline{r^2} G_p \ge 0$ ($G_p \equiv \sum_c w_{p\to c} G_{c,\text{served}}$), $E_{\text{rad}}(\Delta t_{\text{alive}}, \overline{r^2}, T) \equiv \Delta t_{\text{alive}} Q_{\text{abs},p}\pi\overline{r^2}\cdot 4\sigma T^4 \ge 0$, $\Delta Q_{\text{rad,raw}} \equiv A_{\text{rad}} - E_{\text{rad}}$, and $\Delta Q(T) \equiv \Delta Q_{\text{conv,raw}}(\bar{r}, T) + \Delta Q_{\text{rad,raw}}(\Delta t_{\text{alive}}, \overline{r^2}, T)$.
   * **Sign-Free Universal `ApportionCappedHeat` (Valid for EVERY $\Delta E_{\text{target}} \in \mathbb{R}$):**
     * *Upper cap ($\Delta Q_{\text{conv,raw}} + \Delta Q_{\text{rad,raw}} \ge \Delta E_{\text{target}}$, excess $\delta \equiv \max(0.0, \Delta Q_{\text{conv,raw}} + \Delta Q_{\text{rad,raw}} - \Delta E_{\text{target}})$):*
       $$f_{\text{cap,rad}} = (\Delta Q_{\text{rad,raw}} > 0.0) ? \Big(1.0 - \frac{\min(\delta,\, \Delta Q_{\text{rad,raw}})}{\Delta Q_{\text{rad,raw}}}\Big) : 1.0 \in [0, 1], \qquad \Delta E_{\text{rad}} = f_{\text{cap,rad}}\Delta Q_{\text{rad,raw}}, \qquad \Delta Q_{\text{conv,real}} = \Delta E_{\text{target}} - \Delta E_{\text{rad}}.$$
     * *Lower cap ($\Delta Q_{\text{conv,raw}} + \Delta Q_{\text{rad,raw}} \le \Delta E_{\text{target}}$, deficit $\delta \equiv \max(0.0, \Delta E_{\text{target}} - (\Delta Q_{\text{conv,raw}} + \Delta Q_{\text{rad,raw}}))$):*
       $$f_{\text{cap,rad}} = 1.0, \qquad \Delta E_{\text{rad}} = \Delta Q_{\text{rad,raw}} + \min\!\big(\delta,\; \max(0.0, -\Delta Q_{\text{rad,raw}})\big), \qquad \Delta Q_{\text{conv,real}} = \Delta E_{\text{target}} - \Delta E_{\text{rad}}.$$
     * **Unconditional First- & Second-Law Proof:** $\Delta Q_{\text{conv,real}} + \Delta E_{\text{rad}} \equiv \Delta E_{\text{target}}$ and $f_{\text{cap,rad}} A_{\text{rad}} - \Delta E_{\text{rad}} \ge 0$ hold for **every** $\Delta E_{\text{target}} \in \mathbb{R}$.
   * **Inert Solid (`has_vapor_phase == false`, `char_ember`):** $M_p^* \equiv M_p^k$, $\Delta t_{\text{alive}}^* = \Delta t_{\text{sub}}^{(k)}$; solve monotone $M_p^k(h_{\text{char}}(T_p^*) - h_p^k) = \Delta Q(T_p^*)$ on $[200.0\text{ K}, 5000.0\text{ K}]$ (`ApportionCappedHeat` if clamped, else $f_{\text{cap,rad}}^* = 1.0, \Delta E_{\text{rad},p}^* = \Delta Q_{\text{rad,raw}}(T_p^*)$), $H_p^* = M_p^k h_{\text{char}}(T_p^*)$.
   * **Volatile (`has_vapor_phase == true`) on $[T_{\min,\text{sub}}, T_{\text{sat}}(p_0)]$ ($200.0\text{ K}$, initialized at $\Delta t_{\text{alive}} = \Delta t_{\text{alive}}^{\text{diff}}$):** With $E_{\text{burnout}} \equiv M_p^k(h_{s,v}(T_{\text{sat}}) - h_p^k) > 0$, $\Delta E_{\text{boil}} \equiv \Delta Q(T_{\text{sat}}) - M_p^k(h_\ell(T_{\text{sat}}) - h_p^k) + (M_p^{\text{diff}} - M_p^k)L_v(T_{\text{sat}})$, and $\Delta E_{\min} \equiv \Delta Q(T_{\min,\text{sub}}) + M_p^k(h_p^k - h_p(T_{\min,\text{sub}})) - (M_p^k - M_p^{\text{diff}})L_{\text{eff}}(h_p(T_{\min,\text{sub}}))$:
     * **Case A ($\Delta Q(T_{\text{sat}}) > E_{\text{burnout}} > 0$):** $f_{\text{boil}} = E_{\text{burnout}} / \Delta Q(T_{\text{sat}}) \in (0, 1)$, $\Delta t_{\text{alive}}^* = f_{\text{boil}}\Delta t_{\text{alive}}^{\text{diff}}$, $(M_p^*, H_p^*) = (0, 0)$, $f_{\text{cap,rad}}^* = 1.0$, $\Delta E_{\text{rad},p}^* = \Delta t_{\text{alive}}^*\dot{Q}_{\text{rad}}(\overline{r_p^2}, T_{\text{sat}})$.
     * **Case B ($\Delta E_{\text{boil}} > 0$, Case A false):** $\Delta t_{\text{alive}}^* = \Delta t_{\text{alive}}^{\text{diff}}$, $M_p^* = \max(0.0, M_p^{\text{diff}} - \Delta E_{\text{boil}} / L_v(T_{\text{sat}}))$, $h_p^* = h_\ell(T_{\text{sat}})$, $H_p^* = M_p^* h_p^*$, $f_{\text{cap,rad}}^* = 1.0$, $\Delta E_{\text{rad},p}^* = \Delta t_{\text{alive}}^*\dot{Q}_{\text{rad}}(\overline{r_p^2}, T_{\text{sat}})$.
     * **Case C ($\Delta E_{\min} < 0$):** With $E_{\text{evap,floor}} \equiv M_p^k(h_{s,v}(T_{\min,\text{sub}}) - h_p^k)$, if $M_p^{\text{diff}} < M_p^k$, evaluate throttled evaporation over full $\Delta t_{\text{sub}}^{(k)}$: $\Delta M_{\text{evap},\max} = \text{clamp}\!\big(\frac{M_p^k(h_p^k - h_p(T_{\min,\text{sub}})) + \Delta Q_{\text{full}}(T_{\min,\text{sub}})}{L_{\text{eff}}(h_p(T_{\min,\text{sub}}))},\; 0.0,\; M_p^k - M_p^{\text{diff}}\big)$ and $M_p^* = M_p^k - \Delta M_{\text{evap},\max}$. If $M_p^* > 0$, set $\Delta t_{\text{alive}}^* = \Delta t_{\text{sub}}^{(k)}$, recompute $(\bar{r}_p^*, \overline{r_p^{2*}}, \Delta Q^*)$ at locked $M_p^*$, and **dispatch through the exact same unconditional dual-endpoint + interior-root check and universal sign-free `ApportionCappedHeat` as Stage-2A step 2** (preventing Second-Law convection reversal when larger $(\bar{r}_p^*, \overline{r_p^{2*}})$ pushes $\Delta Q^*(T_{\min,\text{sub}}) > \Delta E_{\text{target}}(M_p^*)$!); **else if $M_p^{\text{diff}} == 0$ and $M_p^* == 0$** ($\dot{Q}(T_{\min,\text{sub}}) > 0$), set exact heat-limited burnout duration $\Delta t_{\text{alive}}^* = \text{clamp}\!\big(E_{\text{evap,floor}} / \dot{Q}(T_{\min,\text{sub}}),\; \Delta t_{\text{alive}}^{\text{diff}},\; \Delta t_{\text{sub}}^{(k)}\big)$ (zero convective heat amplification!), $h_p^* = h_p(T_{\min,\text{sub}}), H_p^* = 0$, and call universal `ApportionCappedHeat`; else keep $M_p^* = M_p^{\text{diff}}, \Delta t_{\text{alive}}^* = \Delta t_{\text{alive}}^{\text{diff}}, h_p^* = h_p(T_{\min,\text{sub}}), H_p^* = M_p^* h_p^*$, and evaluate $(\Delta E_{\text{rad},p}^*, f_{\text{cap,rad}}^*)$ via universal `ApportionCappedHeat` at $\Delta E_{\text{target}} = (H_p^* - H_p^k) - (M_p^* - M_p^k)h_{s,v}(T_{\min,\text{sub}})$.
     * **Case D (Sub-boiling root on $[h_p(T_{\min,\text{sub}}), h_\ell(T_{\text{sat}})]$):** Set $\Delta t_{\text{alive}}^* = \Delta t_{\text{alive}}^{\text{diff}}$ and solve $R(h_p) \equiv M_p^{\text{diff}}(h_p - h_{s,v}(T_p(h_p))) + M_p^k(h_{s,v}(T_p(h_p)) - h_p^k) - \Delta Q(T_p(h_p)) = 0$, setting $M_p^* = M_p^{\text{diff}}$, $H_p^* = M_p^{\text{diff}} h_p^*$, $f_{\text{cap,rad}}^* = 1.0$, $\Delta E_{\text{rad},p}^* = \Delta t_{\text{alive}}^*\dot{Q}_{\text{rad}}(\overline{r_p^2}, T_p^*)$. Fold $0 < M_p^* < \frac{4}{3}\pi\rho_d(0.5\,\mu\text{m})^3$ into $(0, 0)$ in Pass 1.

### 3.2 Boundary-Deduplicated CSR, Dual-Endpoint-Checked Stage-2A Trims & Stokes Settling
1. **Sorted SoA, `< (1ULL << 56)` ID Guard & Boundary-Deduplicated 8-Byte `(cell_index, parcel_slot)` CSR Gather:**
   Enforce `monotonic_seq < (1ULL << 56)` fail-closed (`parcel_id = (monotonic_seq << 8) | producer_tag`), step in synchronized global substeps $\Delta t_{\text{sub}}^{(k)}$ keeping SoA sorted by `parcel_id`, deduplicate each parcel's $\le 8$ clamped boundary CIC `cell_index` targets before emitting 8-byte `(uint32_t cell_index, uint32_t parcel_slot)` pairs, and sum all octant trilinear weights mapping to `cell_index` in registers ($\sum_{c\in\text{unique}(p)} w_{p\to c} \equiv 1$).
2. **Stage-2A/2B Shadow Budget, Dual-Endpoint-Checked Mass Trims & Post-Stage-2A $\kappa_{\text{spray},c}^*$:**
   * Initialize $T_{\text{anchor},c} = \min(T_c^{(0)}, T_{\text{head,floor}})$ ($T_{\text{head,floor}} = T_{\min,\text{adm}}$: `300.0 K` in Phase 2 `V1`, `250.0 K` in Phase 3 `V2`), macro-step sensible-enthalpy extraction budget $\beta_{\text{macro}} H_{\text{head},c}^{(0)}$ with **$\beta_{\text{macro}} = 0.45$** (so across any $M \ge 1$ `FireSolver` substeps, the tightest substep $M - 1$ requests $\le \frac{0.45}{0.55 M + 0.45} \le 0.45 < 0.50$ of remaining headroom with zero substep clipping while multi-step $(1 - 0.45)^n \to 0$ converges to exact equilibrium down to $T_{\min,\text{adm}}$!), $E_{\text{anchor},c}^{(0)}$, $\bar{C}_{\text{sec},c}^{(0)}$, and $C_{T,\min,c}^{(0)}$, with reference-shifted $\Delta\mathcal{E}_{c\leftarrow p}^*(T_*) \equiv \Delta\mathcal{H}_{s,c\leftarrow p}^* - \Delta\rho_{v,c\leftarrow p}^*\,h_{s,v}(T_*)$.
   * **Stage-2A Psychrometric/Depletion Mass Limiters & Dual-Endpoint-Checked Locked-$M_p'$ Re-Evaluation:**
     * *Condensation:* Bound vapor removal against $\rho_{v,\text{eq,min},c}^{(k)} = \min_{p\in\text{CSR}(c):\,\Delta\rho_{v,c\leftarrow p}^*<0} \rho_{\text{non-}v,c}^{(k)}\frac{Y_{v,s}(T_p^*)}{1 - \min(0.999, Y_{v,s}(T_p^*))}$ via $\Delta\rho_{\text{cond,avail},v,c}^{(k)} = \min\big(0.45\rho_{v,c}^{(k)},\; \max(0.0, \rho_{v,c}^{(k)} - \rho_{v,\text{eq,min},c}^{(k)})\big)$ (matching $\beta_{\text{macro}} = 0.45 < 0.50$ across all $M \ge 1$ substeps).
     * *Evaporation:* Because sub-boiling droplets ($T_p^* < T_{\text{sat}}(p_0) \implies X_{v,s} < 1$) condense rather than evaporate as $\rho_{\text{non-}v,c} \to 0$, set $\theta_{\text{psych,evap},v,c}^{(k)} = 1.0$ whenever $T_{p,\max,c}^* \ge T_{\text{sat}}(p_0)$ for **every** volatile species $v \in \{\text{H2O}, \text{FUEL}\}$ across standalone Phase 1, Phase 2, and Phase 3 `V2` (subject to coupled $|\Delta t_{\text{macro}} S_{\text{div},c}| \le 0.45$ when two-way coupled to `FireSolver`), applying the non-vapor carrier psychrometric cap $\rho_{\text{non-}v,c}^{(k)}\frac{Y_{v,s}(\max(T_c^{(k)}, T_{p,\max,c}^*))}{1 - \min(0.999, Y_{v,s}(\max(T_c^{(k)}, T_{p,\max,c}^*)))}$ strictly to sub-boiling diffusive evaporation ($T_{p,\max,c}^* < T_{\text{sat}}(p_0)$).
     * *Locked-$M_p'$ Re-Evaluation with Post-Trim Dual-Endpoint Check:* If $\theta_{\text{mass},p}^{(k)} == 1$, keep Pass-1 outputs. When $\theta_{\text{mass},p}^{(k)} < 1$, lock $M_p' = M_p^k + \theta_{\text{mass},p}^{(k)}(M_p^* - M_p^k) > 0$, reset surviving $\Delta t_{\text{alive}}^{\text{post}} = \Delta t_{\text{sub}}^{(k)}$, recompute $(\bar{r}_p', \overline{r_{p,\text{post}}^2}, \Delta Q')$, and define $\Delta E_{\max}(M_p') \equiv M_p' h_\ell(T_{\text{sat}}) - M_p^k h_p^k + (M_p^k - M_p')h_{s,v}(T_{\text{sat}})$ and $\Delta E_{\text{target,min}}(M_p') \equiv M_p' h_p(T_{\min,\text{sub}}) - M_p^k h_p^k + (M_p^k - M_p')h_{s,v}(T_{\min,\text{sub}})$:
       1. *Phase-change mass trim (at most once):* If $\Delta Q'(\bar{r}_p', T_{\text{sat}}) > \Delta E_{\max}(M_p')$ and $M_p' > M_p^k$, trim excess condensation $M_p' \leftarrow \max\!\big(M_p^k,\; \min\!\big(M_p',\; M_p^k + \frac{\max(0.0,\, M_p^k(h_\ell(T_{\text{sat}}) - h_p^k) - \Delta Q'(\bar{r}_p', T_{\text{sat}}))}{L_v(T_{\text{sat}})}\big)\big)$ and recompute $(\bar{r}_p', \overline{r_{p,\text{post}}^2}, \Delta Q')$; else if $\Delta Q'(\bar{r}_p', T_{\min,\text{sub}}) < \Delta E_{\text{target,min}}(M_p')$ and $M_p' < M_p^k$, trim excess evaporation $M_p' \leftarrow \min\!\big(M_p^k,\; \max\!\big(M_p',\; M_p^k - \frac{\max(0.0,\, M_p^k(h_p^k - h_p(T_{\min,\text{sub}})) + \Delta Q'(\bar{r}_p', T_{\min,\text{sub}}))}{L_{\text{eff}}(h_p(T_{\min,\text{sub}}))}\big)\big)$ and recompute $(\bar{r}_p', \overline{r_{p,\text{post}}^2}, \Delta Q')$.
       2. *Unconditional post-trim dual-endpoint dispatch (preventing lower-to-upper overshoot!):* After step 1, test **both** endpoints at final $(M_p', \bar{r}_p', \overline{r_{p,\text{post}}^2})$: if $\Delta Q'(\bar{r}_p', T_{\text{sat}}) \ge \Delta E_{\max}(M_p')$ ($R_{M_p'}(h_{\max}) \le 0$), set $h_p' = h_\ell(T_{\text{sat}}), H_p' = M_p' h_p'$ and apply `ApportionCappedHeat` Upper Cap; **else if** $\Delta Q'(\bar{r}_p', T_{\min,\text{sub}}) \le \Delta E_{\text{target,min}}(M_p')$ ($R_{M_p'}(h_{\min}) \ge 0$), set $h_p' = h_p(T_{\min,\text{sub}}), H_p' = M_p' h_p'$ and apply `ApportionCappedHeat` Lower Cap; **else** ($R_{M_p'}(h_{\min}) < 0 < R_{M_p'}(h_{\max})$ certified!) solve the bracketed interior root $R_{M_p'}(h_p') = 0$.
   * **Stage-2B Thermal-Floor Limiter & Post-Stage-2A `spray_kappa_abs` / `spray_rad_emit`:** Apply $\theta_{\text{floor},p}^{(k)}$ to $(M_p' - M_p^k, H_p' - H_p^k, \Delta E_{\text{rad},p}')$, advance cell shadow state via removable-singularity $\bar{c}_{p,v}(T_a, T_b)$, and accumulate `spray_kappa_abs`, `spray_rad_emit`, and cell-local `spray_rad_net_rate` (§2.2.2):
     $$\kappa_{\text{spray},c}^* \equiv \frac{1}{\Delta t_{\text{macro}} V_c}\sum_k \sum_p N_p w_{p\to c}\,\theta_{\text{floor},p}^{(k)} f_{\text{cap},p,\text{rad}}^{(k)}\Delta t_{\text{alive}}^{\text{post}}\,Q_{\text{abs},p}\pi\overline{r_{p,\text{post}}^2}.$$
3. **Endpoint-Weighted Drag-Attenuated Condensation Momentum Commit ($0\%$ Fine-Mist Stokes Settling Error & Monotone Evaporation Relaxation):**
   For $M_p^{k+1} > 0$, with $\Phi_{m,c} \equiv \frac{\sum_{p\in\text{CSR}(c),\,M_p^{k+1}>0} N_p w_{p\to c} \max(M_p^k,\, M_p^{k+1}) E_1(x_p)}{V_c\max(\epsilon,\; \min(\rho_{g,c}^{(k)},\; \rho_{g,c}^{(k)} + \sum_v \Delta\rho_{v,c}^{(k)}))}$ (using $M_p^k / \rho_{g,c}^{(k)}$ under evaporation $\Delta M_p \le 0$ and $M_p^{k+1} / (\rho_{g,c}^{(k)} + \Delta\rho_v)$ under condensation $\Delta M_p > 0$ so $E_1 = 1$ yields exact zero-overshoot inelastic equilibrium $\mathbf{u}_g' \equiv \mathbf{v}_p^{k+1} \equiv \mathbf{u}_{\text{eq}}$ and strict monotonicity $\forall E_1 \in [0, 1]$ across both evaporation and stiff condensation!), $\theta_{\text{mom},p}^{(k)} \equiv \min_{c:\,w_{p\to c}>0}\frac{1}{1 + \Phi_{m,c}}$, and $\alpha_p(x) \equiv \theta_{\text{mom},p}^{(k)}\phi_2(x)$:
   * $\Delta M_p \le 0$: $\mathbf{v}_p^{k+1} = \mathbf{v}_p^k + \theta_{\text{mom},p}^{(k)}(\mathbf{u}_g - \mathbf{v}_p^k)E_1(x) + (1 - \alpha_p(x))\mathbf{g}\Delta t_{\text{eff}}$, $\mathbf{P}_p^{k+1} = M_p^{k+1}\mathbf{v}_p^{k+1}$.
   * $\Delta M_p > 0$: $\mathbf{P}_p^{k+1} = M_p^k\big(\mathbf{v}_p^k + \theta_{\text{mom},p}^{(k)}(\mathbf{u}_g - \mathbf{v}_p^k)E_1(x)\big) + \Delta M_p\,\mathbf{u}_g(\mathbf{x}_p) + (1 - \alpha_p(x))\big[(1 - \alpha_p(x))\mathbf{I}_{\text{grav},p}^{\text{eff}} + \alpha_p(x) M_p^{k+1}\mathbf{g}\Delta t_{\text{eff}}\big]$, $\mathbf{v}_p^{k+1} = \mathbf{P}_p^{k+1}/M_p^{k+1}$.

---

## 4. `fire.methane` Wet Thermochemistry, Substep-Safe Monotone 6-Flux Radiation & 2D Bed

### 4.1 Phase 3 Certified 11-Component 3-Stream $(Z_f, Z_w)$ Manifold, Explicit 13-Row Bounds & Saturation Adjustment
1. **Dry-Air Embedded `V2` Record, Non-Combustion-$Z_w$ `productWitness` / `LSP` Soot Parity & Explicit 13-Row Bounds:**
   Retain dry-air `ambient_state` in the embedded CBOR `V2` fuel record on $Q = [\rho_{\text{tot}} Z_f, \rho_{\text{tot}} Z_w, \rho_{\text{FUEL}}, \rho_{\text{O2}}, \rho_{\text{N2}}, \rho_{\text{CO2}}, \rho_{\text{H2O}}, \rho_{\text{CO}}, \rho_{\text{C(gr)}}, \rho_{\text{H2O(l)}}, \mathcal{H}_s]^T \in \mathbb{R}^{11}$ ($A_{3\text{s}} \in \mathbb{Q}^{3\times 10}$ rank 3, $C_{3\text{s}} \in \mathbb{Q}^{4\times 10}$ rank 4), while `FireRunDriver` constructs its runtime `ambient` conservative vector (feeding `openBoundary.ambientState`, `ambientDensityKGPerM3`, `ambientTemperatureK`, and `forceContract.ambientDensityKGPerM3`) from the case's actual `(ambientTemperatureK, ambient_rh)` state along $(0, Z_w) \in \ker(A_{3\text{s}})$ (leaving dry `300 K` `V1` bit-identical and preserving exact hydrostatic equilibrium & open-boundary humid inflow!). Because $Q_1 = \rho_{\text{tot}} Z_w$ is the exact conserved non-combustion water density, evaluate combustion-generated water in pre-pilot `productWitness` ([FireProductionSource.cpp:355-357](../src/Library/Utilities/FireProductionSource.cpp#L355-L357) & [FireRunDriver.cpp:1159-1161](../src/Library/Simulation/Fire/FireRunDriver.cpp#L1159-L1161)) strictly as $\rho_{\text{H2O,comb}} = \max(0.0, \rho_{\text{H2O}} + \rho_{\text{H2O}(l)} - Q_1)$ (preventing $300\text{ K}$ spontaneous false ignition from `ambient_rh > 0`, water spray, or wet-bed steam!) and evaluate `V2` rich-window `LSP` soot formation ([FireProductionSourceKernel.h:1279](../src/Library/Utilities/FireProductionSourceKernel.h#L1279) & `SourceV2()`) using water-diluted fuel-to-(fuel + dry-air) mixture fraction $\tilde{Z}_f = (\rho_{\text{tot}} - Q_1 > 10^{-12}) ? Q_0 / (\rho_{\text{tot}} - Q_1) : 0.0$ (both bit-identical to `V1` when $Q_1 = 0$). Enforce all **13** `V2` FCT/admissibility inequalities on CPU & Metal (`nuH2OMass` uploaded via `FireManifoldDescriptor`): Row `0` $-Q_0 \le 0$, Row `1` $-(\nu_{\text{H2O,mass}} Q_0 + Q_1) \le 0$, Row `2` $(Q_0 + Q_1) - \sum_{s=1}^8 Q_{1+s} \le 0$, Rows `3..10` $-Q_{2..9} \le 0$, and Rows `11..12` lower/upper enthalpy bounds. In `V2` (`SingleStageFCTV2Source()`, CPU `EvaluateFireProductionScalarFCTStagesCPU`, `ReportFCTRefusal`, `evaluate_resident_eos_candidate{,_fast}`, and CPU `Invert/ValidateAcceptedConservativeState`, leaving `V1` `SingleStageFCTSource()` untouched), use the **identical mass-block scale `max(1.0f, max(1.0f, nuH2OMass) * |Q_0| + sum_{c=1}^{9} |Q_c|)` across all four sites (`fct_build_ratios` `lowEnvelopeScale` & limiter `rowScale` on `inequality < 11u`, `fct_commit_scalar`, `evaluate_resident_eos_candidate{,_fast}`, and CPU EOS validation)** and **r60 `energy_block_scale` `max(1.0f, |Q_{10}| + sum_{s=0}^{7} (|enthalpyBounds[s]| + |enthalpyBounds[8 + s]|) * |Q_{2 + s}|)` on enthalpy Rows `11..12`** (eliminating both the $88\times$ `failure |= 16u/128u` refusal near $250\text{ K}$ and Row-1 FCT-vs-EOS `failure |= 64u` mismatches!).
2. **Non-Double-Counted `"H2O(l)"` CFT Flash & 3-Regime Boiling-Plateau `TrialAdiabaticTemperatureK`:**
   In `V2` `StoichiometricParcelPassesCFT` and `MethaneSootSheetReachesOxidationTemperature` ([FireProductionSourceKernel.h:2071-2075](../src/Library/Utilities/FireProductionSourceKernel.h#L2071-L2075)), clamp `parcel_H2Ol_plus = std::max(0.0, state.constituent[MethaneH2Ol]) * scale` for `available`, **skip `species == MethaneH2Ol` in the loop's `required += ...` sum**, and add `parcel_H2Ol_plus * (L_v(T_ref) + criticalEnthalpy[MethaneH2O])` once; invert `TrialAdiabaticTemperatureK` across its 3 $T_{\text{sat}} = 373.15\text{ K}$ regimes using $\rho_\ell^+ = \max(0.0, \rho_{\text{H2O}(l)})$.
3. **Division-Free Total-Gas-Carrier-Preserving Eulerian `"H2O"` $\leftrightarrow$ `"H2O(l)"` Saturation Adjustment & `energyScale` Ledger Parity:**
   With total post-reaction gas density $\rho_g^+ \equiv \rho_{\text{non-H2O}} + \rho_v^+$ and **unclamped-at-1 $\chi_{\text{sat}}(T) \equiv \min(2.0, p_{\text{sat},\ell}(T)/p_0)$**, evaluate $\tilde{f}(\delta\rho) \equiv \frac{\rho_v^+ - \delta\rho}{W_{\text{H2O}}}\big(1 - \chi_{\text{sat}}(T(\delta\rho))\big) - n_{\text{non-H2O}}\,\chi_{\text{sat}}(T(\delta\rho))$ **first at $\delta\rho = 0$** using already-inverted $T_0 = T(0)$: if $\tilde{f}(0) \le 0$ (undersaturated/superheated, covering all $T_0 \ge 373.15\text{ K}$) and $\rho_\ell^+ == 0$, return $\delta\rho_{\text{eq}} = 0$ in $O(1)$ (zero redundant inversions when `ambient_rh > 0`!); else if $\tilde{f}(0) \le 0$, solve on $[\delta\rho_{\min}, 0]$; else ($\tilde{f}(0) > 0$, supersaturated $T_0 < 373.15\text{ K}$) solve on $[0, \rho_{v,\max}]$, where:
   $$\delta\rho_{\min} \equiv -\min\!\left(\alpha_{\text{sub},c}\,\rho_\ell^+,\; \alpha_{\text{sub},c}\,\frac{\max\!\big(0.0,\; \mathcal{H}_{s,0} - \sum_k \rho_k^+ h_{s,k}(T_{\min,\text{adm}})\big)}{L_v(T_{\min,\text{adm}})}\right), \qquad \rho_{v,\max} \equiv \max\!\left(0.0,\; \min\!\left(\alpha_{\text{sub},c}\,\rho_v^+,\; \rho_g^+ - \max(0.5\rho_g^n,\; 10^{-6}),\; \alpha_{\text{sub},c}\,\frac{\max\!\big(0.0,\; \sum_k \rho_k^+ h_{s,k}(T_{\max}) - \mathcal{H}_{s,0}\big)}{L_v(T_{\max})}\right)\right)$$
   (bounding $\delta\rho_{\min}$ and $\rho_{v,\max}$ strictly to the **remaining** post-`(chem + interphase)` $\alpha_{\text{sub},c}$ species & enthalpy headroom of $\alpha_{\text{sub},c} Q_c^m + \Delta Q_{\text{chem}} + \Delta Q_{\text{interphase}}^{\text{eff}}$ along `Delta_sat`'s own zero-$Q_1$/zero-momentum/zero-veto direction as specified in §2.2.3!) strictly guarantee $T(\delta\rho) \in [T_{\min,\text{adm}}, T_{\max}]$, $\rho_v^{\text{post}} \ge 0$, $Q_c^{\text{low}} \ge 0$, and $\rho_g^{\text{post}} = \rho_g^+ - \delta\rho \ge \max(0.5\rho_g^n, 10^{-6}) > 0$ across all $Y_{\text{H2O}} \in [0, 1]$ (clamping to bracket endpoint if $\tilde{f}$ has uniform sign) with $\mathcal{H}_s(\delta\rho) = \mathcal{H}_{s,0} + \delta\rho\,L_v(T_{\text{ref}})$. Relax over finite phase timescale $\tau_{\text{sat}} = \max(\tau_{\text{sat,min}}, 2\,\Delta t_{\text{acoustic}})$ via $\delta\rho_{\text{raw}} = (1 - \exp(-\Delta t / \tau_{\text{sat}}))\,\delta\rho_{\text{eq}}$ ($O(\Delta t)$ shrinkage under `trialStep *= 0.5`) and cap $|\delta\rho_{\text{cond}}|$ so $|\Delta(\Delta t \cdot S_{\text{div}})_{\text{sat}}| \le 0.25$. Store `condensedWaterPhaseDeltaKGPerM3 = delta_rho_cond` on `FireProductionFrozenMethaneSourcePacket`, and update `ValidateFrozenMethaneSourcePacketLedger` ([FireProductionSourceKernel.h:2701, 2720-2736](../src/Library/Utilities/FireProductionSourceKernel.h#L2701-L2736)) so `expectedH2O = nuH2OMass * reactedFuel - delta_rho_cond`, `expectedH2Ol = +delta_rho_cond`, `expectedEnergy += delta_rho_cond * L_v(T_ref)`, **and `energyScale += std::fabs(delta_rho_cond * L_v(T_ref))`**.

### 4.2 Unified `V2` Records & Substep-Positivity-Safe Monotone Sub-Solution 6-Flux Radiation
1. **Unified `V2` Records (`[250, 5000] K` Thermo State Domain, Clamped Transport/HITEMP Subdomains, `"grid.v1"` + `"H2O(l)"` Validation & `PredictiveWithWaterMistV2()` Soot Binding):** Keep `V1` (`schema_version: 1`) frozen (`frame_encoding == "openvdb-v1"`); generate all `V2` fuel/gas/aerosol thermochemistry records (`methane`, `propane`, `wood`) on unified thermodynamic state domain `common_temperature_domain_K = [250.0, 5000.0] K` (`acceptedTemperatureMinK = 250.0 K, acceptedTemperatureMaxK = 5000.0 K`), all `V2` transport records on `[250.0, 3000.0] K` (`111 <= 128u` knots via `fire_sim_v2_low_temp_transport_v1.json`, clamped above `3000 K`), and clamp HITEMP Planck-mean gas-opacity lookup temperature in `V2` to `std::clamp(T, 300.0, 2500.0)` (keeping `kFireGasOpacityHITEMPPlanckMeanV1` byte-frozen). In `schema_version: 2` (`FireSequence.cpp:103-182, 332-335, 632-635, 833-835, 862-864, 887-918` & `Job.cpp:10936-10953`), admit `frame_encoding == "grid.v1"`, validate optional `"water_mist_phase"` (`species_id = "H2O(l)"`, `phase = "aerosol_liquid"`) inside `ValidateAerosolThermochemistryRecord` paired with the `"steam"` (`frozen_material_advection`, `"g/m3"`) channel, validate `temperature_domain_K = [250.0, 5000.0]` as `intersection(fuel, gas_thermochemistry, aerosol_thermochemistry)` while validating `transport` and `opacity` against their declared clamped-lookup subdomains, accept `PredictiveWithWaterMistV2()` (`soot-mac-equivalent-e-v1` pinned density $1800\text{ kg/m}^3$) in `ResolveSootDensityKGPerM3`, and validate `temperature` `background_value` against `case_record` ambient temperature.
2. **Monotone Sub-Solution Iterative 6-Flux Radiation (Explicit `spray_rad_emit`, Deterministic 3-Stage Block Gauss–Seidel, Zero Thin-Periodic Leak):**
   * **Direct `spray_rad_emit` $e_{\text{spray},c}^{\text{real}}$ & Exact $\Delta_{\text{col}}, \Delta_{\text{per}} > 10^{-300}$ $2\times 2$ Column Closure:**
     Freeze $\kappa_{\text{Euler},c}^* = \sum_{s\in\{\text{CO2,H2O}\}} N_{s,c}^*\sigma_{P,s}(T_{\text{opac},c}^*, T_{\text{opac},c}^*) + \frac{3.83\cdot 6\pi E(m)}{c_2}f_{v,\text{soot},c}^* T_c^*$ (modeling boundary: Eulerian re-condensed `H2O(l)` mist scatters visible light via `PredictiveWithWaterMistV2()` while thermal IR shielding in Phase 3 6-flux is carried by HITEMP vapor + spray $\kappa_{\text{spray},c}^*$), $\kappa_{\text{spray},c}^*$, Taylor-guarded $\psi_0(\tau), \psi_1(\tau)$, and **read $e_{\text{spray},c}^{\text{real}} \ge 0$ directly from `continuum_sources.spray_rad_emit[c]`** (§2.2.2).
     Solve every 1D column in two $O(N)$ passes with **exact 6-flux directional boundary closure $F_{\text{bnd,in}} = (1 - \varepsilon_w) F_{\text{bnd,out}} + \varepsilon_w \frac{2}{3}\sigma T_w^4$** (preserving simultaneous First-Law balance and $G = 4\sigma T_0^4$ isothermal cavity equilibrium; note the known cardinal 6-flux $\frac{2}{3}$ half-range moment factor vs. Phase 2's 1D `-z` hemispherical sweep): bounded columns use $\Delta_{\text{col}} = (\rho_0\rho_1 == 1.0) ? -\text{expm1}(-2\tau_{\text{col}}) : -\text{expm1}(-2\tau_{\text{col}}) + \mathcal{T}^2(\varepsilon_0 + \varepsilon_1 - \varepsilon_0\varepsilon_1)$ ($\Delta_{\text{col}} > 10^{-300}$, else $\frac{2}{3}\sigma T_{\text{col,mean}}^4$), and **periodic columns use $\Delta_{\text{per}} = -\text{expm1}(-\tau_{\text{col}})$ with $\Delta_{\text{per}} > 10^{-300}$** ($F_{\pm,\text{in}} = (\Delta_{\text{per}} > 10^{-300}) ? E_\pm / \Delta_{\text{per}} : \frac{2}{3}\sigma T_{\text{col,mean}}^4$).
   * **Cryogenic-Safe Sub-Solution Seed $\Phi_{\text{floor}}$, Deterministic Parallel 3-Stage Axis-Alternating Block Gauss–Seidel Sweeps ($M_{\max} = 64$) & Co-Iterated Bed $\underline{T}_{\text{bed}}^{(k)}(i,j)$:**
     Seed $T_{w,\min}$ using the zero-irradiance bed lower bound $\underline{T}_{\text{bed}}^{(0)}(i,j)$ (bed ODE solved at $q''_{\text{rad,in}} = 0$) and define unclamped $T_{\text{floor,glob}} = \max(0.0,\; \min(\min_c T_c^*, T_{\text{amb}}, T_{w,\min}))$, $\Phi_{\text{floor}} = \min\!\big(\sigma T_{\text{floor,glob}}^4,\; \min_{c:\,\kappa_{\text{spray},c}^*>0} \frac{e_{\text{spray},c}^{\text{real}}}{4\kappa_{\text{spray},c}^*}\big)$, $\underline{e}_{\text{Euler},c}^{(0)} = 4\kappa_{\text{Euler},c}^*\Phi_{\text{floor}}$, and cell escape factor $\alpha_{\text{esc},c}^* \equiv \psi_0(\tau_c^*) + \tau_{\text{spray},c}^*\psi_1(\tau_c^*) \in (0, 1]$. Run **deterministic parallel 3-stage axis-alternating block Gauss–Seidel sweeps** $k = 1 \dots M_{\max}$ ($M_{\max} = 64$: `[parallel x-columns -> parallel cell update] -> [parallel y-columns -> parallel cell update] -> [parallel z-columns + bed -> parallel cell update]`, preserving strict monotonicity $\underline{e}^{(k)} \ge \underline{e}^{(k-1)}$, 1-vs-N thread bit-identity, and CPU-vs-Metal parity!): inside each $z$-column $2\times 2$ closure solve the strictly monotone scalar 1D bed root against column $(i,j)$'s non-negative incident source $I_{\text{ext}}^{(k)} = \mathcal{T}(\rho_1 S_{\uparrow}^{(k)} + B_1) + S_{\downarrow}^{(k)}$ using cancellation-free $\Delta_{\text{col}}$ (line 125) and $\Delta_1 \equiv (\varepsilon_1 == 0.0) ? -\text{expm1}(-2\tau_{\text{col}}) : -\text{expm1}(-2\tau_{\text{col}}) + \varepsilon_1\mathcal{T}^2$: short-circuit `if (eps_bed <= 0.0 || Delta_col <= 1e-300) q_rad_net = 0.0;`, else $q''_{\text{rad,net}}(T_{\text{bed}}) = \varepsilon_{\text{bed}}\big(I_{\text{ext}}^{(k)} - \Delta_1\frac{2}{3}\sigma T_{\text{bed}}^4\big) / \Delta_{\text{col}}$ for $\underline{T}_{\text{bed}}^{(k)}(i,j)$ ($\underline{T}_{\text{bed}}^{(0)} \le \dots \le \underline{T}_{\text{bed}}^{(M+1)} \equiv T_{\text{bed}}^{m+1}$); and on each sweep stage $m$, solve on $[T_{\min,\text{adm}}, T_{\max}]$ with frozen $\kappa_{\text{Euler},c}^*$:
     $$\frac{\mathcal{H}_{s,c}\big(T_c^{(m)}\big) - \mathcal{H}_{s,c}^*}{\Delta t} + \alpha_{\text{esc},c}^*\cdot 4\kappa_{\text{Euler},c}^*\sigma\big(T_c^{(m)}\big)^4 = R_c^{(m)} \equiv \kappa_{\text{Euler},c}^*\Big[\psi_0(\tau_c^*)\sum_{d=1}^6 F_{d,\text{in},c}^{(m)} + \Delta x\,\psi_1(\tau_c^*)e_{\text{spray},c}^{\text{real}}\Big],$$
     extracting $q_{\text{Euler,loss},c}^{(m)} \equiv \max\!\big(0.0,\; R_c^{(m)} - \frac{\mathcal{H}_{s,c}(T_c^{(m)}) - \mathcal{H}_{s,c}^*}{\Delta t}\big)$ and $\underline{e}_{\text{Euler},c}^{(m)} = q_{\text{Euler,loss},c}^{(m)} / \alpha_{\text{esc},c}^*$.
   * **Conservative Final Sweep, Stiffness Halving Fallback & Substep-Clamped $\delta\dot{q}_{\text{spray-sync},c}^{\text{eff}}$:**
     Stop early at sweep $M \le M_{\max}$ once the conservative sweep $(M+1)$ on $e_{\text{tot,raw},c}^{\text{real}} = \underline{e}_{\text{Euler},c}^{(M)} + e_{\text{spray},c}^{\text{real}}$ satisfies **all three**: $\max_c \frac{\Delta t(R_c^{(M+1)} - R_c^{(M)})}{\max(1.0,\, C_{T,c} T_c^{(M)})} \le 10^{-3}$, $\mathcal{H}_{s,c}^{\text{Euler,rad}} < \mathcal{H}_{s,c}(T_{\max})$, and the full combined lower/upper $\alpha_{\text{sub},c}$ enthalpy cone (§2.2.3) for all cells $c$ (if any check fails, return a retryable substep rejection to `FireRunDriver` so `trialStep *= 0.5` halves radiative stiffness $\Gamma_c$ without raising `HasCouplingVeto()`!). Publish $G_c^{\text{real}} = \psi_0(\tau_c^*)\sum_{d=1}^6 F_{d,\text{in},c}^{(M+1)} + \Delta x\,\psi_1(\tau_c^*)e_{\text{tot,raw},c}^{\text{real}}$ (`radiation_G`), and with $\delta\dot{q}_{\text{spray-sync},c} = (\kappa_{\text{spray},c}^* G_c^{\text{real}} - e_{\text{spray},c}^{\text{real}}) - \text{spray\_rad\_net\_rate}_c$ (`0` cell-by-cell at $G_c^{\text{real}} = G_{c,\text{served}}$), clamp $\delta\dot{q}_{\text{spray-sync},c}^{\text{eff}}$ into $[T_{\min,\text{adm}}, T_{\max}]$ on every `FireSolver` substep, raising `HasCouplingVeto()` in `policy implicit` if clipped and carrying `radSyncCarryJPerM3[c]` in `policy staggered`.

### 4.3 Pre-Loop `d[4]` Metal Reduction, In-Place CPU/Metal Escalation & `batchMaxVelocity` Parity
* Add `float projectionTolerancePerS = 0.0f;` and `bool multiphaseEscalation = false;` (`V2 || hasInterphaseSources`) to `FireProductionProjectionRequest` ([FireProductionProjection.h:118-155](../src/Library/Utilities/FireProductionProjection.h#L118-L155)), retaining dry `V1` (`!multiphaseEscalation`) cycle counts (`19u`/`12u`/`16u`) and `validationBandPerS` bit-identically.
* When `request.multiphaseEscalation` is true: fail-closed at `FireCase` / `FireProductionProjection` admission whenever `!HasOpenBoundary(boundary)` is paired with mass-injecting `hasBottomBed` (`bottomFuelMask || bottomWaterMask`, allowing `!HasOpenBoundary` only for zero-mass-flux walls); set initial V-cycles to `19u` across open and closed/periodic domains (`Projection.cpp:916` & `ProjectionMac.mm:625`), relax `adaptiveCycles` to `(hasOpenBoundary || request.multiphaseEscalation)` (`Projection.cpp:1009` & `ProjectionMac.mm:1313`), encode GPU `d[4]` pre-loop (`ProjectionMac.mm:1298`) and hoist CPU `S_max` above `Projection.cpp:1012`, reset `batchMaxVelocity = initialProvisionalMaxVelocity` before every CPU escalation batch (`Projection.cpp:801, 995, 1036`), test division-free `postResidual <= sigmaGlobal` ($\sigma_{\text{global,phys}} = \max(0.005\text{f}\cdot U_{\max}/L_{\max}, \max(0.005\text{f}\cdot S_{\max}, \text{projectionTolerancePerS}))$, $\sigma_{\text{global,rest}} = \max(0.005\text{f}\cdot S_{\max}, \text{projectionTolerancePerS})$) for `FireFastAdaptiveVCycles` and warm-started in-place `19 -> +19 (38) -> +26 (64)` escalation **inside `ProjectFireProductionCPUImplementation` (bypassing the outer restart loop at `FireProductionProjection.cpp:1176-1186` whenever `request.multiphaseEscalation` is true, leaving dry `V1` untouched)**, hoist CPU `beginningVelocity` in `CPUProjectionRestoration`, retain Metal `fineLevel.pressure` in-place, and bypass outer retries in `FireRunDriver.cpp:3237-3261`.

### 4.4 Phase 2 (`V1` Byte-Frozen) Volumetric Bed Cooling & Phase 3 (`V2`) Carrier-Subtracted `PrescribedInlet` 2D Bed
1. **Phase 2 (`V1`) Wet Companion Adapter (`preview_only`):** Advance external $(q_{\text{H2O},v}, q_{\text{H2O},\ell})$ via FCT while keeping core $Q \in \mathbb{R}^9 \in \ker(A_{2\text{s}})$; solve implicit wet-bulb saturation on total vapor $\max(0, Q[\text{H2O,core}]) + q_{\text{H2O},v} - \delta\rho$, scale core `Q[8]` enthalpy coupling by $\text{PreviewWetHeatCapacityRatio}^{-1}$, include companion expansion in `S_div`, and add external steam/liquid enthalpy burden to `StoichiometricParcelPassesCFT`'s `required`.
2. **JANAF-Exact 2D Bed (Phase 2 Volumetric Floor Source vs. Phase 3 `V2` Carrier-Subtracted `PrescribedInlet`):**
   * Evaluate the 2D bed update **tentatively from a frozen substep-start snapshot `bedState^m` inside the `trialStep` halving loop** (committing `bedState^{m+1}` strictly once after `advancedOK == true`): solve $\frac{H''_{\text{bed}}(m''^m, T_{\text{bed}}^{m+1}) - H''_{\text{bed}}(m''^m, T_{\text{bed}}^m)}{\Delta t_{\text{sub}}} = q''_{\text{rad,net}}(T_{\text{bed}}^{m+1}) - h_{\text{conv}}(T_{\text{bed}}^{m+1} - T_{g,0}^m) + [\dot{q}''_{\text{dep}} - \dot{m}''_{w,\text{dep}}h_\ell(T_{\text{bed}}^{m+1}) - \dot{m}''_{f,\text{dep}}h_{f,\ell}(T_{\text{bed}}^{m+1})] - \dot{m}''_{w,\text{evap}}L_v(T_{\text{bed}}^{m+1}) - \dot{m}''_{\text{pyr}}\Delta h_{\text{pyr}}(T_{\text{bed}}^{m+1})$ with **non-negative** outgassing intervals $\dot{m}''_{w,\text{evap}} \in \big[0,\; m''^m_{\text{water}}/\Delta t_{\text{sub}} + \dot{m}''_{w,\text{dep}}\big]$ and $j_f = \dot{m}''_{\text{pyr}} \in \big[0,\; m''^m_{\text{fuel}}/\Delta t_{\text{sub}} + \dot{m}''_{f,\text{dep}}\big]$ (vapor re-condensation above cold beds occurs volumetrically in cell $(i,j,0)$ via §4.1.3 & §3).
   * **Phase 2 (`V1` companion — Byte-Frozen `V1` Metal Compatibility & $O(N^3)$ Total-Species `-z` Column Sweep):** Keep `V1` `hasPrescribedInlet = !bottomFuelMassFluxKGPerM2S.empty()` untouched! Compute $O(N^3)$ floor irradiance $q''_{\text{rad,in}}(i,j)$ via a 1D `-z` absolute-radiance column sweep over total `CO2 + (H2O_core + q_{H2O,v}) + soot + spray` $\kappa_{\text{tot},c}$ and $4\kappa_{\text{tot},c}\sigma T_c^4$ initialized at the top boundary with $\sigma T_{\text{top,bnd}}^4$ (regardless of `sootSelfAbsorption`, giving $q''_{\text{rad,in}} \equiv \sigma T_{\text{iso}}^4 \implies q''_{\text{rad,net}}(T_{\text{iso}}) = \varepsilon_{\text{bed}}(q''_{\text{rad,in}} - \sigma T_{\text{iso}}^4) \equiv 0$ at both $300\text{ K}$ and $373.15\text{ K}$!), inject $\dot{m}''_{w,\text{evap}}(i,j)/\Delta z$ into cell $(i,j,0)$ companion `q_{H2O,v}` (+ companion molar & thermal `S_div`), and inject sensible bed cooling/heating $q''_{\text{wall}}(i,j)/\Delta z$ **volumetrically into cell $(i,j,0)$'s `floorHeatingWPerM3` (`Q[8]` + thermal `S_div`) inside `FireProductionCanonicalSourceAuthority::Build`** ([FireRunDriver.cpp:3013](../src/Library/Simulation/Fire/FireRunDriver.cpp#L3013)) routed through §2.2.3's `300.0 K` substep enthalpy realizability clamp (banking any unextracted cooling in tentative $H''_{\text{bed}}$).
   * **Phase 3 (`V2` — Unified `hasBottomBed`, Host-Pre-`Prepare()` `250 K`-Safe `PrescribedInlet` & Exact 6-Flux Bed Closure):**
     * In `V2` only, activate `hasBottomBed = !bottomFuelMassFluxKGPerM2S.empty() || !bottomWaterMassFluxKGPerM2S.empty() || !bottomWallThermalFluxWPerM2.empty()`, packing `ambient[D] + injectedConservative_or_zeros[D] + 4u * bottomBedFaces` `(bottomInletMask, j_fuel_or_0, m_dot_water_or_0, q_thermal_or_0)` via `FireManifoldDescriptor`. Couple the 2D bed and the final conservative `(M+1)` 6-flux sweep at the **same** solved $T_{\text{bed}}^{m+1}$ using the exact 6-flux boundary exchange $q''_{\text{rad,net}}(T_{\text{bed}}^{m+1}) = F_{-z,\text{out}}^{(M+1)}(i,j,0) - F_{+z,\text{in}}^{(M+1)}(i,j,0) = \varepsilon_{\text{bed}}\big(F_{-z,\text{out}}^{(M+1)}(i,j,0) - \frac{2}{3}\sigma(T_{\text{bed}}^{m+1})^4\big)$ (preserving both closed-container First-Law radiant energy conservation and Second-Law isothermal cavity equilibrium to machine precision!).
     * Inject bed vapor into `F_imposed` at $T_{\text{inj,eff}} = \max(T_{\text{bed}}^{m+1}, T_{\min,\text{adm}})$ with anchored vapor enthalpy $q''_{\text{bed,vap}} = j_f h_{s,f}(T_{\text{inj,eff}}) + \dot{m}''_{w,\text{evap}} h_{s,\text{H2O}}(T_{\text{inj,eff}})$ (folding sensible warming $\dot{m}''_{\text{evap}}(h_{s,v}(T_{\text{inj,eff}}) - h_{s,v}^{\text{sub}}(T_{\text{bed}}^{m+1})) \ge 0$ into $q''_{\text{conv}}$), and clamp only negative conductive/convective $q''_{\text{conv}} = q''_{\text{bed,tot}} - q''_{\text{bed,vap}}$ **on the host before `ResidentProjectedHeunMetalOwner::Prepare()`** jointly with cell-$(i,j,0)$ interphase thermal excess against cell $(i,j,0)$'s CFL-aware pre-step `250.0 K` headroom $\alpha_{\text{sub},(i,j,0)}$ (retaining throttled cooling in tentative $H''_{\text{bed}}$ without touching device-private `lowState[10]` post-`Prepare()`, preserving `R201`, `validate_resident_physical_flux`, and `fct_commuting_identity`).
     * Form `bottomInletMask[face] = (j_f > 0.0f) || (\dot{m}''_{w,\text{evap}} > 0.0f)`: route masked mass-injecting bed faces through `PrescribedInlet` carrier subtraction (`donor = u_z * Q_0`, `physical = F_imposed - donor`, `low = high = F_imposed`, `physicalGas = (j_f + \dot{m}''_{w,\text{evap}}) - u_z \rho_{g,0}`, exempt from `C_{3s}` in `ValidScalarHeunFluxStage:2667`) with $F_{\text{imposed}} = [j_f,\, \dot{m}''_{w,\text{evap}},\, j_f,\, 0,\, 0,\, 0,\, \dot{m}''_{w,\text{evap}},\, 0,\, 0,\, 0,\, q''_{\text{bed,tot}}]^T$; on `!bottomInletMask[face]` `side == 4` conductive wall faces ($u_z = 0, \mathbf{f}_{N,\text{mass}} = \mathbf{0} \in \ker(C_{3\text{s}})$), write `physicalEnergy[packed] = q_thermal` (`low = high = q_thermal`) **before** taking the `Wall` (`2u`) early return in `SourceV2()`, `FastModeV2Source()`, and `BuildFireProductionScalarPhysicalFluxPrerequisiteCPU` ([FireProductionAdvectionMac.mm:2741](../src/Library/Utilities/FireProductionAdvectionMac.mm#L2741), [FireProductionTransport.cpp:2404](../src/Library/Utilities/FireProductionTransport.cpp#L2404)); and supply quenched-safe per-face positive $\rho_{\text{inj}}(i,j) = (j_f + \dot{m}''_{w,\text{evap}} > 10^{-30}) ? \frac{p_0(j_f + \dot{m}''_{w,\text{evap}})}{R_u T_{\text{inj,eff}}(j_f/W_f + \dot{m}''_{w,\text{evap}}/W_{\text{H2O}})} : \rho_{g,(i,j,0)} > 0$ (`wordsPerInletFace = 3u`) to **both** Metal `ProjectionV2Source()` (`build_faces_v2`) and CPU `BurnerFace` (`FireProductionProjection.cpp:786-798, 941-945`, using `bottomInletMask` and `j_f + m_dot_water`).

---

## 5. RISE Architecture, Port Contracts, Build Parity & Technical-Debt Closure

### 5.1 OpenVDB-Free Native `FireSolver`, Unified `STRICT_FP_LIB_SRCS` & Win32 `SimulationProcess` Parity (Phase 0)
1. **OpenVDB-Free Reentrant `FireStepRunner`, `FireSolverTest.cpp` Modernization & Uniform `bool coupled`:**
   * Lift `#if defined(RISE_ENABLE_OPENVDB)` and POSIX `pthread` / `#if defined(_WIN32)` off `FireSolver`/`FireRun` for synchronous heap-owned `FireStepRunner` (`FireRunConfig` replacing all `RISE_FIRE_*` `std::getenv`, retiring `FireSolverEnvironmentOptions` in `FireSolver.h:47`, **deleting process-singleton `Process().live`/`Process().applied` guards in `FireSolver.cpp:630-632, 802-812`**, routing `FireCPUBackend.cpp::ParallelSlices` through persistent `FireProductionCPUPool` with a local `FireProductionCPUParallelScope scope(workers)` so out-of-scope callers such as `FireCPUBackend.cpp:550` run in parallel with zero per-Picard-iteration `std::thread` spawns, moving `FireProductionSource.cpp:223-226`'s `static` `previousEnergy`/`currentEnergy`/`currentTimeS` into instance-owned `FireStepRunner` state, and storing `Job.cpp:10900`'s preflight policy directly on `Job` as enforced by `AbiAndCodeInvariantsTest.cpp`). Promote `FireSolver::Configure` capabilities to `{externalMacroStep, rollback, threadCountInvariant} = true` in Phase 2 and `earnableFidelity = {"preview", "predictive"}` with digest-bound `Evidence` for qualified `V2` runs in Phase 3 (`FireSolver.cpp:898-906`).
   * Modernize [tests/FireSolverTest.cpp](../tests/FireSolverTest.cpp) and factor zero-allocation `PlanProductionTemporalWindowMetadata(...)` threading `bool coupled = (SceneGroupOf(specs, spec.name) != nullptr) || !spec.portSources.empty()` uniformly across `SceneSimulation.cpp`, `SceneSimulationWorker.cpp`, and `SceneEditController::PrepareSceneLive_`.
2. **Native `schema_version: 2` `"grid.v1"` Multi-Output Receipts, End-to-End `"predictive_primary"` Provenance & All 8 Tail-Appended `IJob` Virtuals:**
   * `FireMethaneSolverVersion = "6"` & `schema_version: 2` (`"grid.v1"` SHA receipts, `"steam"` in `"g/m3"` validated across `FireSequence.cpp`, `describeOutputs`, `"preview"`/`"predictive"` `AttachSolverCache` & `PreflightPredictive`). Declare optional 2D `"bed"` `grid.v1` output in `FireParameterSchema.cpp:317` & `FireSolver.cpp:884` when the char-bed model is enabled, update `FireSequenceManifest::AttachSolverCache` ([FireSequenceCache.cpp:435-460](../src/Library/Utilities/FireSequenceCache.cpp#L435-L460)) to locate the `"volume"` `grid.v1` entry in `d.outputs` (skipping non-`"volume"` snapshot entries while validating `"volume"` receipts) and enforce host `d.fidelity` as the authoritative ceiling (`"predictive"` requires `sourceQualification_ == "predictive_qualified" && !d.evidence.empty()`; `"preview"` accepts either and downgrades `sourceQualification_ = "preview_only"`), and add a native solver-cache branch (`native_->Description().producer == FireMethaneSolverId`) to `FireSequenceManifest::PreflightPredictive` ([FireSequenceCache.cpp:579-595](../src/Library/Utilities/FireSequenceCache.cpp#L579-L595)) checking `Complete()`, `fidelity == "predictive"`, `!evidence.empty()`, and `PreflightAllFrames(error)` and pinning `qualifiedGeneration_ = native_->Digest()` without requiring `originalManifestPath_` or VDB `resolver`.
   * Close the end-to-end `"predictive"` / `"predictive_primary"` EXR provenance & fidelity chain: update [FileEncoderObserver.cpp:1223, 1229-1232](../src/Library/Rendering/FileEncoderObserver.cpp#L1223-L1232) and [FrameStore.cpp:1004-1009, 1149-1154](../src/Library/Rendering/FrameStore.cpp#L1004-L1154) so `"predictive_primary"` is accepted iff `renderFidelityStatus == "predictive"` (with `renderReasonCodes.empty()`), `"preview_primary"` iff `"preview"`, and derivative validation derives `primaryArtifactFidelity` from `render_fidelity_status`; add `MultichannelHeterogeneousMedium::RecomputeFireFidelity()` storing `(m_sequenceBacked, m_sourceQualification, m_hasChemRecord)` and invoked after `m_sequenceBacked = true` in the sequence ctor (`HeterogeneousMedium.cpp:2480`), `InstallPreparedFireSequenceFrame`, `RebindSequence`/`UnbindSequence`, and `RebuildFireDerivedStructuresForRender()`, snapshotting/swapping `m_previewFidelity` + `m_predictiveFidelity` inside `FrameStorage` (`2497-2558`); update `FireOpticsPreset::EvaluateFidelity` ([FireOptics.cpp:2512-2542](../src/Library/Utilities/FireOptics.cpp#L2512-L2542)) to recognize `PredictiveWithWaterMistV2().RecordId()` alongside `PredictiveV1().RecordId()`, accept `(sequenceBacked, sourceQualification, hasChemChannels)`, and suppress both `"producer_unqualified"` and `"chem_none_unqualified"` (setting `predictiveAllowed = true`, `renderFidelityStatus = "predictive"` when `predictiveRequested && reasonCodes.empty()`) for `sequenceBacked && sourceQualification == "predictive_qualified"` media with `fire-chem-none-v1` and zero `condensed` organics inventory (keeping both reasons on `static_authored`/`preview_only` media and `"requested_preview"` when `!predictiveRequested`); and aggregate `status` monotonically across `activeMedia` at [Job.cpp:16351-16358](../src/Library/Job.cpp#L16351-L16358) (`"preview"` always wins over `"predictive"`).
   * Tail-append **all 8** new defaulted virtual methods strictly at the end of [src/Library/Interfaces/IJob.h](../src/Library/Interfaces/IJob.h) (`AddFireMediumBoundV2`, `AddFireMediumFromSimulationV2`, `AddSimulatedGridScalarPainter`, `AddSimulatedGridScalarPainterFromSimulation`, `AddBlackBodyPainterV2`, `AddSimulatedPointsGeometryV2`, `AddSimulatedPointsGeometryFromSimulationV2`, and `RemoveScalarPainter` — each calling `RISE::SetFinalizeDiagIfEmpty` on every error return, exposed in `RISE_API.{h,cpp}`, with [tests/IJobVtableManifest.txt](../tests/IJobVtableManifest.txt) updated in lockstep).
3. **Unified `STRICT_FP_LIB_SRCS`, Explicit `STRICT_FP_TESTS`, Deduplicated Release/Debug DLLs & Win32 Lock/UTF-8 Parity:**
   * Factor a single unified **`STRICT_FP_LIB_SRCS`** (+ `STRICT_FP_LIB_MM_SRCS`) list in `build/make/rise/Makefile` driving **both** production `$(PATHLIBRARY)%.o` (`librise.a`, linked by `rise_sim`, `rise`, and Linux tests!) **and** `TEST_SAFE_FP32_OBJS` (`librise_test.a`), and mirror that exact strict-FP TU set across `Library.vcxproj` (**setting both `<FloatingPointModel>Strict</FloatingPointModel>` and `<PrecompiledHeader>NotUsing</PrecompiledHeader>` across `Debug|x64` and `Release|x64`**), `project.pbxproj`, `rise-android/CMakeLists.txt`, and `rise-tests/CMakeLists.txt` (`BuildParityTest.cpp`).
   * Define an explicit **`STRICT_FP_TESTS`** list in `build/make/rise/Makefile:481-505` using `$(call TEST_CPPFLAGS_FOR,$*)` and `$(filter-out -ffast-math,$(call TEST_CXXFLAGS_FOR,$*)) -fno-fast-math -ffp-contract=off` (backfilling `HyLIoSParticleGeometrySuiteTest`, `HyLIoSAdjointAndSourceSuiteTest`, `HyperspectralOutputTest`, `RadiometricPrimitivesTest` alongside all `Fire*Test` except FMA-pinned `FireSimulationSolverTest` and new Phase 0–4 multiphase test targets), mirror the identical set in `rise-tests/CMakeLists.txt:352-361` (`BuildParityTest.cpp`), and add `$(PATHTOOLDEST)rise_sim` to Unix test order-only prerequisites at `Makefile:518, 534, 543`.
   * Add `rise_sim` and `simulation_cache_import` targets + dedicated filename-deduplicated `stage_rise_{test,tool}_dlls` targets to `rise-tests/CMakeLists.txt` resolving Release (`200-211`, `${VCPKG_INSTALLED}/bin`) and Debug (`220-259`, `${VCPKG_INSTALLED}/debug/bin`) DLLs directly from canonical roots; run `run_all_tests.ps1`'s tool preflight before Phase 2 (including `-NoBuild`), and add `.vcxproj` targets + canonical-root DLL staging to `build/VS2022/RISE.sln`.
   * Unlock `SimulationBakeManager.cpp:286` on `_WIN32`, implement POSIX-mirror mutex-locked `ProcessInfoWin32`, **lock high sentinel byte offset `0x7fffffffu` in Win32 `AdvisoryFileLock::{TryLock,Unlock}` ([SimulationProcess.cpp:483, 498](../src/Library/Simulation/SimulationProcess.cpp#L483-L519)) so `ReadLockFileContent` at offset `0` never hits mandatory `ERROR_LOCK_VIOLATION` (`TestGpuLock`)**, convert UTF-8 `argv` via `MultiByteToWideChar(CP_UTF8, ...)` with `CommandLineToArgvW` backslash/quote escaping in `SpawnDetachedProcess` (`414-418`), set `RISE_SIMULATION_CACHE_DIR` under `_WIN32` in `SimulationBakeManagerTest.cpp:1308`, implement cross-platform `KillAll()`, `_WIN32` case-insensitive `Within`, Win32 `FireSequenceCache` helper, `_WIN32` `RISE_API_AddTrustedCacheRoot`, and JobObject `SetImportMemoryBudget()`.

### 5.2 `simQuanta` Halving, Warm-Started Split `ServeRawAdapted` / `ApplyCarryDose` & `StateFormat`/`StreamFormat` v2
1. **Integer-Quanta `simQuanta` ($q = 2^{-22}\text{ s}$) & Halving:** Bypass `LimitBinary32ProductionStepToEvent`, quantize pilot/group events onto $q$, keep `checkpoint.previousStepS == checkpoint.lastAcceptedStepS` (`unclampedGrowthReferenceS` shrunk on rejections), and split integer quanta `qLeft = qTotal / 2, m = a + qLeft * q` in `SimulationGroup::StepInterval` halving (`SimulationGroup.cpp:1147`).
2. **4-File Dynamic Grid Budgets, Unconditional `CanonicalizeSparseGridPair` & Split `ServeRawAdapted` / `ApplyCarryDose`:**
   * Scale all 4 hardcoded `1 GiB` budgets (`SimulationGroup.cpp:38, 456`, `SimulationPortAdapters.cpp:33`, `FireSequenceCache.cpp:50, 250` + `FireSolver.cpp:1145`); domain-clip $8^3$ bricks and unconditionally expand every `b.constant == true` block (`active[0] == 1` and `0`) using raw `uint32_t` `ch.background` words in `CanonicalizeSparseGridPair`.
   * Read `PortChannel::conserveIntegralDose` from post-adapter `l->accept.channels`, hash the dose mask into `l->identity` whenever `l->hasConservedDose` is true, publish zero-rate initial offers in `dispersed.parcels::Advance` during `SimulationGroup::Start()`'s initial zero-length `Advance(MacroStep, macroEnd == t_)` (`SimulationGroup.cpp:851-861`), snapshot/restore `carryDose` across Picard retries and halving failures, and split **`ServeRawAdapted`** (`l.memoOut` caching **only** unmodulated post-adapter payloads, covering `!l.adapter` direct links too) from **`ApplyCarryDose`**:
     * Keep optical state channels (`spray_kappa_abs`, `spray_rad_emit`) strictly `conserveIntegralDose = false` (never entering `carryDose`). When `dt = stepEnd_ - stepStart_ <= 0.0`, return `rawAdapted` unchanged; when `dt > 0.0`, set $S_{\text{base}} = (!members_[l.from]->cached && ((!multiPassImplicit && offerTime \le stepStart_) || offerTime < stepStart_)) ? 0.0 : S_{\text{raw}}$ on conserved-dose channels (**warm-starting `multiPassImplicit` pass `k = 0` at `offerTime == stepStart_` with $S_{\text{raw}}(t_{n-1})$ for 1-pass steady-state convergence**, while zeroing lagged `!multiPassImplicit` offers whose dose is already banked in $D^{(n-1)}$!), and encode `f = F32(S_base + D / dt)` with **universal sign-symmetric 1-ULP toward-zero rounding on target dose $E \equiv S_{\text{base}}\cdot\text{dt} + D$**: if `E == 0.0`, set `f = 0.0f`; else if `(E > 0.0 && double(f) * dt > E) || (E < 0.0 && double(f) * dt < E)`, set `f = std::nextafter(f, 0.0f)` (preventing opposite-sign carry overshoot across **both** positive evaporation and negative cooling/condensation/drag pulses while keeping `double(f) * dt == E` exact whenever $D == 0$ under `simQuanta`, ordering `parcels -> fire` under `GaussSeidel` so `l->fresh == true`, and **canonicalizing `if (f == 0.0f) f = 0.0f;`**).
     * Drive `multiPassImplicit` Picard convergence/relaxation against modulated `Serve(*l, freshMod, error)` **evaluating `"grid.v1"` convergence per channel group `g` (`rn_g <= policy_.convergenceTolerance * nn_g + policy_.absoluteTolerance` for every channel `g` in `groups`, `rel = max_g(rn_g / std::max(nn_g, 1e-300))` at [SimulationGroup.cpp:1080-1088](../src/Library/Simulation/SimulationGroup.cpp#L1080-L1088) so `radiation_G` never masks `Y_H2O`/`Y_FUEL`/`rho_g`/`u_g` residuals!), clamping Aitken relaxation strictly to convex under-relaxation `w[g] in [1e-4, 1.0]` on `"grid.v1"` links (`SimulationGroup.cpp:1113-1115`, falling back to `policy_.relaxation` $\in (0, 1]$ whenever `f <= 0`, capped at `1.0`, so relaxed grids can never extrapolate negative `rho_g`/`T`/`radiation_G`/`spray_kappa_abs`/`spray_rad_emit` or flipped signs!), canonicalizing `+0.0f` (`if (v == 0.0) v = 0.0;`) in `ReplaceVector` (`SimulationGroup.cpp:155-156`), retaining canonicalized `p.canonicalServed` + per-channel sorted brick-origin layout in `Pending` so `ReplaceVector` (`line 1126`, asserting `k == v.size()`) writes into `*p.canonicalServed` without cross-channel shifts and Aitken `lastR[p.link]` (`line 1100`) matches per-channel brick-origin layouts instead of raw vector length**, and snapping `next[q] = freshMod[q]` at $\omega = 1.0$ whenever unmodulated $S_{\text{fresh,raw}}(b) == 0.0$; commit the exact `binary64` ledger in **both** modes strictly against unmodulated `ServeRawAdapted` (`S_{fresh,raw}(b) = 0` when `offerTime <= stepStart_`, `S_{served} = 0` if `!l->served`), adding exact trapezoidal in-flight gravity $\frac{1}{2}(D_{\text{mass},c}^{(n-1)} + D_{\text{mass},c}^{(n)})\mathbf{g}\Delta t_{\text{macro}}$ to `carryDose` momentum at macro-step commit:
       $$D^{(n)} = D^{(n-1)} + \text{dt}\cdot\big(S_{\text{fresh,raw}}(b) - S_{\text{served}}\big),$$
       flushing $|D^{(n)}| \le 10^{-30}$ to `+0.0` and pruning `GridBlock`s equal to `ch.background` (`> 99.99999%` drained step 1, `"v1"` checkpoints restored within $\le 5$ post-cessation `binary32` steps).
   * **Both `StateFormat` & `StreamFormat` Versioned:** Emit `"v1"` when `carryDose` is empty and `"v2"` when non-empty across `Checkpoint`/`Restore` and `CheckpointTo`/`RestoreFrom`.
3. **Canonical Port Schemas, `species_source_router` Identity Gate & `"points.v1"` Super-Parcel Radius Contract (`SIMULATION_GRID_FORMAT.md`):** `medium_state` (9 channels), `continuum_sources` (9 channels, including `spray_rad_emit`), `bed_deposition` (2D `(nx, ny, 1)`), `surface_deposition` (`field.v1`), Phase 4 `liquid_state` / `breakup_parcels` / `liquid_deposition` + `Units[]` & `species_source_router` (**requiring exact species identity `substance.vapor_species_id == eulerian_target_species_id` for `predictive` qualification, restricting surrogate cross-fuel routing such as `heptane` / non-`propane` flare-up to `preview_only` while anchoring routed sensible enthalpy & Stage-2B's $h_{s,v}(T_*)$ to the target Eulerian fuel's $h_{s,\text{Euler,FUEL}}(T)$**), and `"points.v1"` super-parcel effective radius $r_{\text{eff},i} = N_p^{1/3} r_p$ (volume-conserving condensed liquid/ice parcels) vs. $r_{\text{eff},i} = \sqrt{N_p}\, r_p$ with `LambertianEmitter` `scale = Q_abs` (radiative-power/cross-section-conserving `char_ember`, invariant to $N_p = K_i \ge 1$).

### 5.3 `28 + 9` `ProducesScalarPainter`, 5-DSL `DocRename`, Viewport `BumpLightTopologyGeneration()` & `PrepareAndFreeze`
* Scope `AbiAndCodeInvariantsTest.cpp`'s `"\"scalar_painter\""` audit to `{Cst.cpp, ConnectionLegality.cpp, PainterIntrospection.cpp, CstIntrospection.cpp, SceneEditController.cpp, EntityTemplates.cpp}`, converting all **28** pipe-classification & sub-namespace sites (including `ConnectionLegality.cpp:93, 156, 237, 251, 276, 297`, `Cst.cpp:4489, 4577, 5197, 5202, 5233, 5241, 5324`, `PainterIntrospection.cpp:135`, and `CstIntrospection.cpp:229, 233, 250, 271, 508, 535` so `ProducesScalarPainter(kw)` is true for both `"scalar_painter"` and `"simulated_grid_scalar_painter"`, seeding `kScalarPainterSubCat`, rewriting `sample_scalar(...)` on rename, excluding `simulated_grid_scalar_painter` from `IsColorCapable` / `IsFunction2DCapable` / `Function2D` dual-registration, and tested in `tests/ConnectionLegalityTest.cpp`) and allowlisting the **9** Form-specific/adapter/seed literals (`CstIntrospection.cpp:147, 669`, `ConnectionLegality.cpp:473`, `SceneEditController.cpp:17207, 17345, 17423, 17473, 18801`, `EntityTemplates.cpp:887`).
* **CST D14 `DocRename`, `output` Disambiguation, Incremental `Remove*` Hygiene & `DL-194`-Safe `RemoveScalarPainter`:**
  * Accept optional `output` (`ValueKind::String`, defaulted to `"volume"` / sole `grid.v1` output for multi-output `cache <dir>` manifests, matching `simulated_mesh_geometry` and `simulated_points_geometry`) on `simulated_grid_scalar_painter` / `IJob::AddSimulatedGridScalarPainter*`, preserve `.<output>` suffixes (`newName + cur.substr(dot)` at [Cst.cpp:5337](../src/Library/Cst/Cst.cpp#L5337)) on `ValueKind::Reference` simulation consumers during `DocRename`, strip `.<output>` on `rc == ChunkCategory::Simulation` in `Cst::DeriveToJobIncremental` (`Cst.cpp:4054`), and implement structured token extraction + atomic rewrite-or-refuse across `DocRename`, `ComputeChunkRefs`, and `IsGraphAffectingParam` for all **5** `ValueKind::String` simulation DSLs (**`<solver>.port_source` [including `aux`], `simulation_group.connect` [including `aux`], `simulation_group.owned`, `simulation_group.member_order`, and `standard_object.transform_source`**) plus scene-object emitter/collider fields (declared via `SchemaChunkField::Kind::ObjectReference` on `dispersed_parcels_simulation`, with structured `Kind::Text` `sceneInputs` covered as well).
  * Keep `DL-194`'s `case ChunkCategory::Painter:` incremental refusal (`Cst.cpp:3846-3854`) intact; clear `Job::simulated{Geometries,PointsGeometries,FireMedia,ScalarPainters}` in `Job::ClearAll()`/`Shutdown()`; pass `keyword` into `DropChunkByCategory` (`ProducesScalarPainter(keyword) ? RemoveScalarPainter : RemovePainter`) and wire `remove scalarpainter <name>` in `AsciiCommandParser::ParseRemove`; erase `simulated{Geometries,PointsGeometries}` in `Job::RemoveGeometry`; and erase `transformSource{Objects,States}` (+ derived `Animator` keyframes) in `Job::RemoveObject` and when `StandardObjectAsciiChunkParser::Finalize` runs without `transform_source`.
* **Unbound `IsFireMedium() { return IsBound(); }`, Interactive Viewport Light Invalidation & `PrepareAndFreeze` Ordering:**
  1. Instantiate `MultichannelHeterogeneousMedium::CreateUnbound()` on missing preview caches in `Job::AddFireMediumFromSimulation{,V2}` (`IsFireMedium()` returning `IsBound()`, in-place `RebindSequence`/`UnbindSequence` preserving `IMedium*` pointer identity on `Scene` and container `Object`s without pre-bake `"output_provenance_unavailable"` rejections). For painter-driven (`static_authored`) `MultichannelHeterogeneousMedium` bound to any `SimulatedGridScalarPainter`, **retain `addref()`'d source `IScalarPainter*` pointers (released in `~MultichannelHeterogeneousMedium`) and snapshot their monotonic `uint64_t m_portGeneration`**, defer initial `BakeScalarChannel` (leaving `IsBound() == false` rather than failing `m_valid` on unbound `0 K` painters!), re-run `BakeScalarChannel` inside `RebuildFireDerivedStructuresForRender()` whenever any source `m_portGeneration` changed, **include `"steam"` in `BuildBakedChannelRecord` when `m_pSteamAccessor != nullptr`** (preserving V1 `static_fire_medium_bakes_v1` when null), and store `authoredParameterRecord` (+ `chemSPDs`) on `Job` so `Job.cpp:16330` refreshes `fireAuthoredConfigDigests[managedMedium]` via `FinalizeFireAuthoredConfigDigest` after each rebuild.
  2. Wire `SimulatedGridScalarPainter` (`ITimeVaryingAssetProvider`) and `SimulatedPointsGeometry` (`RebindSource`/`UnbindSource`) into **`Job::ActiveTimeVaryingAssets()` (`Job.cpp:11071-11119`), `Job::DescribeTimeVaryingAssets()` (`Job.cpp:11127-11205`, via `Simulation::DescribeGridSource` mirroring `DescribePointsSource`), `IJobPriv::HasTimeVaryingAssets()` (declared on `IJobPriv` for `SceneEditController::RequestProductionRender:3643-3644`), and `InstallSimulatedMeshesAtTime` (`LiveSimulation.cpp:46-92`)** (removing geometry-only `bound.empty()` early returns so grid-only scenes advance `SimulationGroup::AdvanceTo`, and installing target-frame `ITimeVaryingAssetProvider`s + `fireSequenceControllers` + `RebuildFireDerivedStructuresForRender()` *before* `ResolveFireRasterizerForPreflight` / `PrepareFireRenderFidelityMetadata` across **all** render entry points: `RasterizeStillAtTime`, `RasterizeAnimationOwned`, `RasterizeRegion`, and `RasterizeExternalStillAtTime`), **extend `SceneEditController::RefreshSimulationFrames` ([SceneEditController.cpp:21785-21845](../src/Library/SceneEditor/SceneEditController.cpp#L21785-L21845)) to rebind/unbind `simulatedPointsGeometries` (`PointsCacheSource::Open`), `simulatedScalarPainters` (`GridCacheSource::Open`), and `simulatedFireMedia` (`FireSequenceManifest` + `fireSequenceControllers`/`fireSequenceManifests` sync) on initial bake, epoch/key replacement, and cache deletion**, **call `BumpLightTopologyGeneration()` alongside `InvalidateSpatialStructure()` in both `InstallSimulatedMeshesAtTime` ([LiveSimulation.cpp:90](../src/Library/SceneEditor/LiveSimulation.cpp#L90)) and `SceneEditController::RefreshSimulationFrames`**, and update `EntityTemplates.cpp:1018` + `tests/EntityTemplatesTest.cpp:1564-1572` `kFileNeeded[]` in lockstep (`S18f`).
  3. Route non-fire `HasTimeVaryingAssets()` in `Job::RasterizeRegion` through `RasterizeScenePrepared`; **override `PredictTimeToRasterizeScenePrepared`, `RasterizeScenePrepared`, `RasterizeSceneAnimationPrepared`, and `LastRenderCompleted` (`mutable std::atomic<bool> mLastRenderCompleted`) on `MLTRasterizer` (with spectral dispatch in `MLTSpectralRasterizer`) AND override `PredictTimeToRasterizeScenePrepared`, `RasterizeScenePrepared`, `RasterizeSceneAnimationPrepared`, and `SupportsFireMediaTransport(const IScene&)` on `HyperspectralRadiometricRasterizer` ([HyperspectralRadiometricRasterizer.h:92-161](../src/Library/Rendering/HyperspectralRadiometricRasterizer.h#L92-L161))**, classifying `"hyperspectral_radiometric_rasterizer"` under non-HWSS `spectralTransport` in `Job::PrepareFireRenderFidelityMetadata` (`Job.cpp:16475-16583`, publishing fire fidelity metadata into its per-band provenance CBOR/manifest rather than requiring `GetFrameStore() != nullptr`) and adding an object-emitter & medium walk to `HyperspectralRadiometricRasterizer::ValidateSceneAndConfig` (`774-841`) to reject unnormalized `"per_meter"` `BlackBodyPainter`s co-rendered with `MultichannelHeterogeneousMedium`; **in `PrepareAndFreeze` (`PixelBasedRasterizerHelper.cpp:98-109`), run `InvalidateSpatialStructure()` and `caster.InvalidateLightSamplers()` (+ generation bumps) *after* `controller.PrepareMediaForRender(...)` at line `103`**; and in `PrepareSceneForFrame:2093-2099`, rebuild spatial structure and `RefreshLightSamplers()` whenever spatial/light generations changed. Wire `CstIntrospection`, `PainterPreview`, `SnapshotLeafClone`, `tests/CstRenderEquivalence.h`, and `tests/SceneEditorSuggestionsTest.cpp`.

---

## 6. Spectral Rendering, High-Albedo Steam, BDPT/VCM/MLT Parity & Multiscale Parcels

### 6.1 `m_thermalCutoffKelvin` (`500 K`), `HasActiveVolumeEmission` & Dual-Vector RAII BDPT/VCM/MLT Support
* **8-Site `"steam"` Plumbing, `m_thermalCutoffKelvin` (`500 K` V2 Default) & `AutoRasterizer` Short-Circuit:**
  * Wire `m_pSteamAccessor` (`PredictiveWithWaterMistV2()`) across all 8 `MultichannelHeterogeneousMedium` sites, override `SampleDistance`, `SampleDistanceWithPdf`, `EvalDistancePdf`, and tail-appended `IMedium::EvalLogDistancePdf` with `PelProposalExtinction(sigmaT) = max(0, (sigma_R + sigma_G + sigma_B) / 3)` and log-domain `<PelTag>` weights $\exp(\text{clamp}(\tau_{\text{prop}} - \tau_c, -700, 700))$ across **both `BDPTIntegrator.cpp` and `PathTracingIntegrator.cpp`** (`446-466` `PTEventThermalEmissionPel`, `1480-1489`, `2609-2615`, `6544-6550`), and eliminate `<NMTag>` and native-HWSS scatter-weight underflow in `PathTracingIntegrator.cpp` (`medWeight = coeff.sigma_s / coeff.sigmaTReduced` without `Tr > 0` gating at `2624-2634, 6559-6566, 8184-8187, 9865-9868`, plus log-domain `logCombinedPdf` equiangular/HWSS-MIS fallback at `2602-2606, 6537-6541, 8178-8183, 9859-9864`).
  * Add visible-band thermal cutoff **`m_thermalCutoffKelvin`** to `MultichannelHeterogeneousMedium` (**defaulting to `500.0 K` on V2 `AddFireMedium*V2` and `0.0 K` on legacy V1 `AddFireMedium*`**, author-overridable via `thermal_cutoff_kelvin`), zeroing `ThermalEmissionFromState`, `GetThermalEmissionPel`, and `EmissionBinUpperBound` whenever `temperature < m_thermalCutoffKelvin` so $300\text{–}373.15\text{ K}$ Mie steam ($\omega_0 = 0.99999 < 1$) has **`m_thermalEmissionImportance == 0.0` identically**! On V2 `MultichannelHeterogeneousMedium` (`AddFireMedium*V2` / `PredictiveWithWaterMistV2()`, keeping legacy V1 `PathTracingThermalEmissionTest` untouched), define 3-channel Kirchhoff-exact Pel thermal emission $j_{\text{th,Pel},c}(\mathbf{x}) = (\sigma_{t,\text{Pel},c}(\mathbf{x}) - \sigma_{s,\text{Pel},c}(\mathbf{x}))\,\frac{1}{\pi} M_{\text{Pel},c}^{\text{2019}}(T(\mathbf{x})) \ge 0$ sharing the exact gamut-mapped (`ColorUtils::XYZtoRec709RGB`, `/ ySum`) `4096`-entry log-$T$ LUT with `BlackBodyPainter` V2 `GetRadianceColor` (eliminating negative blue pixels at $1200\text{ K}$ and guaranteeing exact Pel Kirchhoff cavity parity!).
  * Tail-append `virtual bool HasActiveVolumeEmission(bool spectralDomain) const` to `IMedium` (`IsBound() && (GetThermalEmissionImportance() > 0 || (spectralDomain && HasNonZeroChemEmission()))` on `MultichannelHeterogeneousMedium`), gating **both `Job.cpp:16448-16465` (`unsupported_integrator_for_fire_media`, while classifying `vcm_spectral_rasterizer` with `enable_vm == true` and `"vcm"`-resolved `auto_spectral_rasterizer` under `pelTransport = true` / `"pel_transport"` at `Job.cpp:16466-16484`) and `Rasterizer::SupportsFireMediaTransport(const IScene&)` (`Rasterizer.cpp:213-218`, `BidirectionalRasterizerBase.h:72`, `MLTRasterizer.h:221`)** so BDPT, VCM, and MLT admit non-emissive `fire_medium` scenes, **short-circuiting `if (medium->IsFireMedium()) return medium->HasActiveVolumeEmission(spectralDomain);` *before* `if (!medium->IsHomogeneous()) return true;` in [AutoRasterizer.cpp:225](../src/Library/Rendering/AutoRasterizer.cpp#L225) (clearing `mResolutionComplete` and re-resolving `mPinned == AutoIntegratorChoice::Auto` back to PT if an animation frame transitions `HasActiveVolumeEmission` from `false` to `true`!), deriving `ProbeCaptureOutput` from `IFireRasterizerOutputRoute` (`FireArtifactRouteKind::DisplayOnly`), entering a scoped prepared-probe depth guard around `d->RasterizeScene`, and permitting `FireRenderPreflightAuthorization::InternalProbe` in `FireOutputTopologyLease` / `RequireFireRenderPreflight` when `mFrameStore == nullptr` and all outputs are `DisplayOnly` ([AutoRasterizer.cpp:816-845](../src/Library/Rendering/AutoRasterizer.cpp#L816-L845))**!
* **Complete 4-Part BDPT, VCM & MLT Volumetric Integration (`Job.cpp:16353` `"preview"`/`"predictive"`, `"pel_transport"`):**
  1. *Dual stack-local RAII `CollisionPhaseClosure` vectors:* Add `noexcept` move ctor/assign to `MediumTransport::CollisionPhaseClosure` ([MediumTransport.h:65-84](../src/Library/Utilities/MediumTransport.h#L65-L84)), call `phaseClosures.clear()` on entry to `Generate{Eye,Light}Subpath{,NM}`, read `const IPhaseFunction* pPhase = vertices.back().pPhaseFunc;` at `BDPTIntegrator.cpp:2386, 7653`, and pass two distinct stack-local vectors `lightPhaseClosures` and `eyePhaseClosures` across all callers (`BDPT{Pel,Spectral}Rasterizer`, `VCM{Pel,Spectral}Rasterizer`, `VCMRasterizerBase.cpp:319, 508, 731, 764`, `MLTRasterizer.cpp:409-410`, `MLTSpectralRasterizer.cpp:437-440, 552-555`, `ConnectBDPT`, and `tests/{BDPT,VCM}*.cpp`).
  2. *Log-domain `<PelTag>` (`outSigmaTScalar = PelProposalExtinction`, `BDPTNoScatterSurvivalWeight<Tag>`), `!bHit` env-escape survival, underflow-free `<NMTag>` & chromatic continuation:* In `ComputeMediumScatterWeight<PelTag>` (`BDPTIntegrator.cpp:1863-1879`), set `outSigmaTScalar = medium.IsFireMedium() ? PelProposalExtinction(coeff.sigma_t) : ColorMath::MaxValue(coeff.sigma_t)` (keeping VCM `mv.sigma_t_scalar` 3D volume-merge MIS densities exact at `VCMIntegrator.cpp:3169, 3321, 3560`) **and on `medium.IsFireMedium()` replace `Tr_scalar = ColorMath::MinValue(Tr)` (`1873-1876`) with log-domain `medWeight[c] = std::exp(std::clamp(tau_prop - tau_c, -700.0, 700.0)) * (coeff.sigma_s[c] / outSigmaTScalar)`**; replace linear `BDPTSurvivalWeight` at all 3 `BDPTIntegrator.cpp` no-scatter sites (`2469` `!bHit` escape, `2480-2483` eye hit, `7729-7733` light hit) with log-domain `BDPTNoScatterSurvivalWeight<Tag>(*pMed, currentRay, dist, tag)` ($\exp(\text{clamp}(\tau_{\text{prop}} - \tau_c, -700, 700))$ on `<PelTag>` fire media, `Scalar(1)` on `<NMTag>`, eliminating `0 * (+INF) = NaN` and `RISEPel(1,1,1)` vacuum leaks!), remove the `TrNM > 0` gate at `1886-1892`, **and branch `if constexpr (Traits::is_pel)` at subpath volume continuation sites ([BDPTIntegrator.cpp:2392-2402, 2424-2426, 7659-7665](../src/Library/Shaders/BDPTIntegrator.cpp#L2392-L2426)) to weight `beta` and OpenPGL `guidingScatteringWeight` by `pPhase->EvaluatePel(wo, wi) * (Scalar(1) / pPhase->PdfProposal(wo, wi))`**.
  3. *Outward-`(-wi, wo)` `PathVertexEval.h` sign:* `EvaluatePel(-wi, wo)` (`Pel`) and `PdfProposal(-wi, wo)` (`Pel`) vs. `Pdf(-wi, wo)` (`NM`) at `PathVertexEval.h:267, 539-550, 629, 717`.
  4. *`LightSampler::SceneHasFireMedia()`-gated `swl.TerminateSecondary()`* right after `SampleEquidistant` in `BDPTSpectralRasterizer.cpp:273`, `VCMSpectralRasterizer.cpp:309`, and `MLTSpectralRasterizer.cpp:421`.

### 6.2 Camera-Inside/Outside Volume-Depth Parity (`startDepth = 0`), DL-247 `max_volume_bounce` & `Direct + Indirect == Full`
> **Correction (2026-12-13):** resetting `sampler.StartStream(16 + depth)` on the
> next non-null surface hit replays the scatter vertex's random numbers once depth
> stops advancing; the implementation keeps the walk stream, the gating rule is
> d + 1 < `max_depth`, and `max_volume_bounce` is capped at 1023. See [Phase 2 decisions](#phase-2-decisions-2026-12-13).

* **Null-Boundary & Camera-In-Medium Volume-Depth Parity (`MediumInsideOutsideInvariantTest`, Pel/NM/Native HWSS):**
  * Set `depthIncrement = 0; continueSameTransportSegment = true; enteredFromVolumeScatter = true;` on in-loop volume scatters (`PathTracingIntegrator.cpp:2550, 2991`), **keep `walkDepth = depth` constant across volume scatters in native HWSS `IntegrateFromHitHWSS` (`8160-8340`: RR on `depth + walkVolumeBounces` at `8235`, removing `walkDepth++` at `8249` and `walkDepth >= maxDepth` at `8253`, passing `depth` to `IntegrateFromHitNM` at `8327`)**, and pass `startDepth = 0` at all primary camera-ray volume-scatter continuation hand-offs (`lines 6817, 7168, 7189, 10014`, with `enteredFromVolumeScatter_initial = true` / `PTVolumeWalkStream` across `6815`) so camera-inside/global and camera-outside null-boundary media share identical `depth` budgets, RR schedules, and Sobol streams across Pel, NM, and native HWSS!
  * Pass `pathDepthAllowsContinuation` (`depth < maxDepth`) into `ResolveMediumContinuationAvailability` at `2551` (`0 < maxDepth` at `6586`), gate `PTEvaluateInScattering<Tag>` (`2719, 6672`) on `mediumAvailability.vertexAllowed`, **gate `PathTracingIntegrator.cpp:2472-2473`, `line 6462`, and HWSS `line 9771` (`bScatterAllowed`) on `HasActiveVolumeEmission(!Traits::is_pel)` (`true` in HWSS)** so non-emissive steam takes deterministic DL-247 `Tr` at `volumeBounces >= maxVolumeBounce` (including `max_volume_bounce == 0`), reset `sampler.StartStream(16 + depth); enteredFromVolumeScatter = false;` on non-null surface hits past `line 3043`, and clamp `max_volume_bounce <= 1024`.
* **Complete Transport-History `Direct + Indirect == Full` Across Pel, NM & Native HWSS:**
  * Add `bool lastScatterWasCameraDirect_initial = false` across `IntegrateFromHit{Templated,ForTag,NM,HWSS}` (`true` at `6815`; `volumeBounces == 1` at `7167, 7188, 10012`), thread `pDirectResult` across `<NMTag>` (`line 7440`) **and `Scalar* pDirectResult = nullptr` (`SampledWavelengths::N` lanes) end-to-end through `IntegrateRayHWSS` and `IntegrateFromHitHWSS`** (routing all suppressed primary/null-boundary volume NEE & additive emission, primary emitter/background/surface hits, bounce-1 volume/BSDF MIS partners, and scaled `innerDirect` across all `IntegrateFromHitNM` delegations `7703, 7746, 7806, 8325, 8660, 8723, 10104, 10180` alongside Pel/NM `6815, 7167, 7188, 7346`), update indirect clamp guards (`3728, 4105, 8932`) to `depth > 0 || volumeBounces > 0`, and implement `IntegrateRayDirectIndirect{NM,HWSS}` across both CRN and native HWSS paths.

### 6.3 Full Pel/Spectral `cutoffKelvin` & `"per_nm"` `BlackBodyPainter` V2 & DL-448-Exact `Object::SampleAreaLightPoint`
* Keep `BlackBodyPainterAsciiChunkParser::Finalize` on V1 (`units = "per_meter"`, factor `1`) when no V2 parameter is authored. In V2 (`AddBlackBodyPainterV2`), accept `units` $\in \{\text{"per\_nm"}\,(10^{-9}),\; \text{"per\_meter"}\,(1)\}$ **defaulting V2 `temperature_painter`-driven blackbodies and all Phase 2–4 char-bed / `char_ember` templates to `"per_nm"` ($10^{-9}$, matching `MultichannelHeterogeneousMedium::ThermalEmissionFromState` / `PlanckSpectralRadianceNM`, and failing closed in `Job::PrepareFireRenderFidelityMetadata` & `HyperspectralRadiometricRasterizer::ValidateSceneAndConfig` if `MultichannelHeterogeneousMedium` is co-rendered with an active unnormalized `"per_meter"` `BlackBodyPainter` unless preview uplift override is set)**, **apply `if (!(T > 0.0) || !std::isfinite(T) || T < cutoffKelvin || T < 50.0) return 0;` identically across ALL Pel and Spectral methods (`GetColor`, `GetRadianceColor`, `GetColorNM`, `GetRadianceNM`, `GetSpectrum`)**, evaluate `PlanckExitance2019SI(nm, T, units)` ($M_\lambda^{\text{2019}}(T) = \pi B_\lambda^{\text{2019}}(T) = \frac{2\pi h c^2}{\lambda^5\,\text{expm1}(hc/(\lambda k_B T))} \times (10^{-9}\text{ or }1)$, returning `+0.0` when `hc / (lambda * k_B * T) > 709.0`), and build **both `/ ySum` (`GetRadianceColor`) and D65-weighted (`GetColor`) `4096`-entry uniform-in-$\ln T$ `binary64` log-XYZ LUTs (`192 KiB` total on `[200, 15000] K`, `< 0.0018%` error, direct-integration fallback on `[50, 200) K` and `> 15000 K`)**. Carry `GradedIndexDemand::Registration m_gradedDemand{ true }` and override inline DL-09/DL-292 `IsWorldPositionField() == true`, `IsPositionIndependent() == false`, `ReadsWorldPosition() == true`, and `GetPathDependence() == 0u` on `SimulatedGridScalarPainter.h` (extending `ExpressionScalarPainter::IsWorldPositionProgram` at [ExpressionPainter.h:494-506](../src/Library/Painters/ExpressionPainter.h#L494-L506) to preserve `CompositeIsWorldPositionField` over scalar-only `sample_scalar(...)` programs for Gladstone–Dale hot-plume `ior` refraction), **retain `IsSpectrallyDefined() == true` (`DL-165`) and forward inline `GetPathDependence()` & `ReadsWorldPosition()` on `BlackBodyPainter.h` (`AbiAndCodeInvariantsTest` Part-0/DL-292)**, and tail-append `virtual bool ReadsWorldPosition() const { return false; }` to `IEmitter.h` (overridden on `LambertianEmitter`, `PhongEmitter`, and `CompositeEmitter` at [CompositeEmitter.h:63](../src/Library/Materials/CompositeEmitter.h#L63) forwarding `topEmitter || bottomEmitter || extinction`).
* **Complete Ember & Char-Bed `LightSampler` / BDPT / VCM / Photon / SMS Parity:**
  1. *Unconditional `CanBeAreaLight()`, $T_i \ge \text{areaLightMinTemperatureK}$ `m_areaCDF`, `ShutterFraction()` & Complete SMS Caster Exclusion:* Return `m_options.allowAreaLight` unconditionally in `SimulatedPointsGeometry::CanBeAreaLight()`; build `m_area` (`GetArea()`) and `m_areaCDF` strictly from 3D sphere area $A_{\text{geom},i} = 4\pi r_{\text{eff},i}^2$ over active spheres satisfying $T_i \ge \text{areaLightMinTemperatureK}$ (`500 K`, returning `GetArea() == 0` when all quenched; require `cutoff_kelvin == areaLightMinTemperatureK` for exact BSDF-vs-NEE MIS support agreement!); evaluate centers at `f = m_blur ? ShutterFraction() : Scalar(0)`; and explicitly exclude `SimulatedPointsGeometry` across **all** extended and legacy SMS specular-caster paths (`ObjectManager.cpp:466-468, 3177-3182`, `ManifoldSolver.cpp::EnumerateSpecularCasters` `SpecularCasterCollector:5260`, `ManifoldSolver.cpp::SnellContinueChain`, `SMSPhotonMap.cpp::TraceOnePhoton:303`, and PT `PTNextSMSChainUncovered` / `smsChain.broken`) so sub-centimeter dielectric sprays retain unbiased PT caustics without double-counting, `1 cm` Snell-seed jumps, or single-`IObject*` `17x` `IORStack` fireflies.
  2. *$O(1)$ Unit-Sphere `Object::BuildGeometryData`, DL-448-Exact `Object::SampleAreaLightPoint`, `outBuried`-Zeroed Power Quadrature, Bounded `SMSPhotonMap::Build` & `LightSample` `vColor`:* Add an $O(1)$ `dynamic_cast<const SimulatedPointsGeometry*>(pGeometry)` branch in `Object::BuildGeometryData` ([Object.cpp:2605](../src/Library/Objects/Object.cpp#L2605)) building `fineN`/`fineA`/`coarseN`/`coarseA`/`vertexNormals`/`maxNormalSpread` once from a single unit `SphereGeometry(1.0)` (independent of $N$ and `ShapeRevision()`) so `AcquireWorldAreaView` and `Object::GetArea()` are exact under non-uniform scales! Implement **`Object::SampleAreaLightPoint` alongside `Object::UniformRandomPoint` ([Object.cpp:1940-2009](../src/Library/Objects/Object.cpp#L1940-L2009))**, running `TimeClone()` and DL-448 `stretch(nLocal)` `PrandStream` rejection sampling on raw `(sphere_i, nLocal)` draws *before* evaluating and returning `outBuried` ($O(\log N)$ `m_bvh` neighbor check in `SimulatedPointsGeometry::SampleAreaLightPoint`, never re-drawing on `outBuried == true`). Route **both** `AverageLuminaryExitance` (`1265`) and `EstimateSpectralPower` (`1380`, sharing deterministic particle/4096-draw quadrature on `SimulatedPointsGeometry`, `32x32` on `IEmitter::ReadsWorldPosition()`, **`outBuried == true` contributing `0` exitance and `uniform = false` while keeping `1 / N_draws` normalization**, plus `bFloor` in `LightSampler::Prepare:1769`), `SampleLight` (**returning `false` when `outBuried == true`**, matching `AcceptEmitterAlpha:2501`), `EvaluateDirectLighting{,NM}` (counted zero draw on `outBuried`), `PhotonTracer.h:119-142`, `SpectralPhotonTracer.h:114-142`, and **bounded-attempt `SMSPhotonMap.cpp:502-560` (`for (unsigned int attempt = 0; attempt < target; ++attempt) { ++numShot; ... if (outBuried) continue; ... }` with pointwise `power = pEmitter->radiantExitanceAt(rig) * area`)** through `Object::SampleAreaLightPoint`. Add `(bHasVertexColor, vColor)` to `LightSample` ([LightSampler.h:139-155](../src/Library/Lights/LightSampler.h#L139-L155)) and stamp `BDPTVertex::LIGHT` (`BDPTIntegrator.cpp:7358`), forwarding `(bHasVertexColor, vColor)` into every `LightSampler::FillEmitterRecord` call across PT, `VCMIntegrator.cpp:2241`, `BDPTIntegrator.cpp:7253, 7450, 9026`, `ManifoldSolver.cpp` (`SMSAreaLe`, `SMSAreaLeNM`, `EvaluateExtendedAreaReference`), `PhotonTracer.h`, `SpectralPhotonTracer.h`, and `SMSPhotonMap.cpp`!

### 6.4 Thread-Bit-Identical Bounded-Depth `BVH`, Radial `ImplicitSelfHitBand` & `firstExitDist` `IORStackSeeding`
* **Thread-Bit-Identical Bounded-Depth `BVH` & Zero-TLS Fixed-Stack Queries ([BVH.h:784, 799, 883, 935, 1000](../src/Library/Acceleration/BVH.h#L784)):** Add `uint32_t depth = 0` to `BVH::TopNode` and forward root-relative `t.depth` into `BuildRecursive` at `BVH.h:1000` (preserving 1-vs-N thread `BVH` bit-identity for $N \ge 65536$!); clamp `maxLeafCap = std::min<uint32_t>(cfg.maxLeafSize, UINT16_MAX)` at `784`; at `depth >= 48` call `MakeLeaf` whenever `count <= UINT16_MAX` (splitting `mid = first + count / 2` only if `count > UINT16_MAX`, matching degenerate-centroid `cMax - cMin < 1e-12` at `799`); and whenever `bestSplit < 0` (`count > maxLeafCap`), `depth >= 28`, or SAH proposes an extreme outlier peel ($\min(\text{leftCount}, \text{rightCount}) < \text{count} / 32$ for `count > 64`), force a spatial centroid median split (`std::nth_element` along `axis` at `902-910` with strict index tie-breaking `c_a < c_b || (c_a == c_b && a < b)`), guaranteeing binary depth $\le 48$, stack-safe `CollapseRecursive`, and $O(N \log N)$ worst-case build! Implement `double`-slab `Scalar& tMax`-pruned `BVH::ForEachRayIntervalOverlap`, `SignedDistanceLower`, and padded-AABB enclosing queries over `BVH::nodes` using **stack-allocated `uint32_t stack[64]`** (zero `static thread_local`, `std::fabs(dir[k]) <= 1e-300` containment guard).
* **Grazing- & Backoff-Safe Radial Enclosing Classification:** Compute $\epsilon_{\text{band}}(r_j) \equiv \text{ImplicitSelfHitBand}(|o_x| + |o_y| + |o_z| + r_j)$ on unshifted object coordinates, query enclosing candidates via point-in-$\epsilon_{\text{band,max}}$-padded-AABB traversal of `BVH::nodes`, classify sub-sphere $j$ ($s_j = \|\mathbf{o} - \mathbf{c}_j(f)\| - r_j$) as initially enclosing iff $s_j < -\epsilon_{\text{band}}(r_j)$ or $(|s_j| \le \epsilon_{\text{band}}(r_j) \land \mathbf{d}\cdot(\mathbf{o} - \mathbf{c}_j(f)) < 0 \land \Delta > 0 \land t_1 > t_0)$ (dropping self-roots closest to `0` when $|s_j| \le \epsilon_{\text{band}}(r_j)$ on exterior rays), and chain union exits via fixed-point radial handoff.
* **Union-Safe `SignedDistanceLower`, Coplanar-Safe `ProbeEntry::firstExitDist` & Tail-Packed `bSkipSimulatedPoints` (`IORStackSeeding.h`, `RayIntersectionGeometric.h`):** Override `IGeometry::SignedDistanceLower` on `SimulatedPointsGeometry` (`outSigned = min_i (||ptObject - CentreAt(i, f)|| - r_i)` via $O(\log N)$ `m_bvh` branch-and-bound, **`outExact = (m_count == 1 || outSigned > Scalar(0))`** honoring `IGeometry.h:397-401`). Short-circuit `ObjectEnclosesCrossing` (`4807`) and `ClosedObjectEnclosesCrossing` (`4825`) whenever `SignedDistanceLower` returns `true` (**testing exact strict sign `sd < 0` without requiring `outExact == true`**, preserving anisotropic-scale support!). Add `Scalar firstExitDist, firstEntryDist` to `IORStackSeeding::ProbeEntry` (stamping all primary `ri` and coplanar `ctRi` hits in the same `TallyProbe` `step` with one canonical `stepDist`, normalizing `entry.firstExitDist = entry.firstEntryDist` at `2016` for `DL-444` inward-wound meshes, and treating `std::fabs(a.firstExitDist - b.firstExitDist) <= kCoTol` as tied via `SheetGeomKeyLess` when sorting `ordered[]` descending at `4307, 4402`), and pack `bool bSkipSimulatedPoints = false` immediately after `bIsCameraRay` in the post-line-268 tail bool block of `RayIntersectionGeometric` ([RayIntersectionGeometric.h:280, 300](../src/Library/Intersection/RayIntersectionGeometric.h#L280-L300), zero `sizeof` increase, copied in `PropagateCastInputs`, and checked behind `SimulatedPointsGeometry::AnyActiveInstances()` in **both** `ObjectManager` BVH/Octree element callbacks and `items.size() <= nMaxObjectsPerNode` linear loops at `ObjectManager.cpp:1987-2011`): classify all `SimulatedPointsGeometry` objects whose posed AABB contains `pos` up front at `TallyProbe` entry (`cat.closedTrackableBvh` query before `step = 0`) via `SignedDistanceLower < -eps_band` (intersecting `pCloudObj` alone along `Ray(pos, probe.Dir())` once if inside to record `firstExitDist`), set `bSkipSimulatedPoints = true` across `TallyProbe` (+ the `1923` `closedTrackable` coplanar loop), `OpenSheetNormalRayReaches`, `ConfirmSharedNormalRay`, and `HasFreeSpaceDetourToSheet{,s}`, and test any enclosing `ordered[m]` `SimulatedPointsGeometry` via a single per-cloud ray along the sheet normal (`unionExitDist < sheetHitDist`) when counting `closedInner` / `crossed`!

### 6.5 Phase 4 `liquid.mac` Bridge, Exact Deposition/Breakup Gravity Boundaries & Wet-`sheet.mass` Owned `ClothModel` Deposition
* `liquid.mac <-> dispersed.parcels` transfers `< 1.5 dx` breakup components matching measured $\Delta V_\phi$ and `FluidMomentum()` $\Delta\mathbf{P}_{\text{MAC}}$ with `< 1.5 dx` / `>= 2.5 dx` puddle hysteresis. Whenever a parcel deposits onto `surface_deposition` (`cloth.shell`) or `liquid_deposition` (`liquid.mac`) at sub-macro-step impact time $t_{\text{hit}} \in [t_{n-1}, t_n]$, `dispersed.parcels` accumulates the post-impact remaining-step gravitational impulse into deposited momentum: $\Delta\mathbf{P}_{\text{dep},p} = N_p\big[\mathbf{P}_p^{\text{hit}} + M_p^{\text{hit}}\mathbf{g}(t_n - t_{\text{hit}})\big]$. **Exact macro-step commit boundaries (zero missing or double-counted gravity):** `liquid.mac` absorbs lagged `liquid_deposition` (`offerTime <= stepStart_`, as in `fire -> liquid -> parcels -> cloth`) at $t_n^+$ (**start** of macro-step $n+1$, *before* `liquid`'s substeps & gravity over $[t_n, t_{n+1}]$) and same-step `liquid_deposition` (`offerTime > stepStart_`, as in `parcels -> liquid` or `policy implicit`) at $t_n^-$ (**end** of macro-step $n$, *after* `liquid`'s substeps); `dispersed.parcels` spawns lagged `breakup_parcels` (`offerTime <= stepStart_`, e.g., `parcels -> liquid`) at $t_n^+$ (**start** of macro-step, *before* advancing parcels over $[t_n, t_{n+1}]$) and same-step `breakup_parcels` (`offerTime > stepStart_`, e.g., `liquid -> parcels`) at $t_{n+1}^-$ (**end** of macro-step, *after* advancing existing parcels over $[t_n, t_{n+1}]$); and require `parcels -> cloth` ordering whenever `owned liquid cloth` is paired with `surface_deposition` so `cloth.shell`'s end-of-step commit always receives same-step deposition while `LiquidSheets::Replay` retains untouched $M^-$ (`< 10^{-6}` total momentum!).
* Define `triMinDensity_[t] = min_{k in {0,1,2}}(sheet_.mass[t.v[k]] / sheet_.area[t.v[k]])` across `ClothModel`. Persist wet vertex masses `sheet.mass`, `double heldStart_ = 0.0`, and held `surface_deposition` channels in both `ClothState` and `cloth.shell.state.v3` (**restoring wet `sheet.mass` *before* `system.Initialize(sheet, model_, error)` in `ClothSolver::Apply` at [ClothSolver.cpp:2051](../src/Library/Simulation/Cloth/ClothSolver.cpp#L2051)** so rollbacks and mid-step `stop_`/resume preserve wet inertia and `triMinDensity_`), record `heldStart_ = segStart_` when `!macro || !held_ || heldFor_ != request.macroEnd` (`1846, 1862`), replay owned `liquid` substeps over $[t_{n-1}, t_n]$ with $(M^-, \mathbf{v}^-, \mathbf{f}_0^-)$ (`LiquidSheets::Replay` binary32 linear-copy parity), and commit `surface_deposition` over `dtMacro = request.macroEnd - heldStart_` (`sheet_.mass[q] += dm`, `if (system_.Linear()) sheet_.mass[q] = RoundF32(sheet_.mass[q]);`, inelastic $\delta\mathbf{v}_q$, BDF2 shift, `triMinDensity_`, `RoundF32`, **stamping `heldStart_ = t_` and clearing `held_ = false; heldFor_ = 0.0;` at macro-step completion**) strictly once when `macro && t_ == request.macroEnd && segN_ == 0 && dtMacro > 0.0` before `Publish` / `OfferState` / `OfferMechanics(t_n)`.

---

## 7. Phased Execution Plan & Acceptance Gates

### Phase 0 — Native Windows, OpenVDB-Free, Reentrant & Rollback-Capable CPU `fire.methane` v6
* **Scope:** OpenVDB-free synchronous heap-owned `FireStepRunner` (`FireRunConfig` + persistent-pool `FireCPUBackend::ParallelSlices` + instance-owned noncanonical diagnostics + `Job` preflight policy + `AbiAndCodeInvariantsTest` `RISE_FIRE_*` `getenv` ban + modernized `FireSolverTest.cpp`); zero-allocation `PlanProductionTemporalWindowMetadata` & uniform `bool coupled`; `schema_version: 2` (`"grid.v1"`, `"steam"` checks, all 8 tail-appended `IJob` virtuals + `IJobVtableManifest.txt`, `"preview"`/`"predictive"` `AttachSolverCache` & `PreflightPredictive`); unified `STRICT_FP_LIB_SRCS` 5-project strict-FP backfill (`NotUsing` PCH + `Strict` FP in `Library.vcxproj`, explicit `STRICT_FP_TESTS` parity across `Makefile` & `rise-tests/CMakeLists.txt`, `BuildParityTest.cpp`); Release & Debug canonical-root `stage_rise_{test,tool}_dlls` targets + Unix `Makefile` `rise_sim` order-only prereq + `-NoBuild`-safe `run_all_tests.ps1` preflight + `RISE.sln` targets; Win32 `ProcessInfoWin32`, `0x7fffffffu`-offset `AdvisoryFileLock`, UTF-8 `SpawnDetachedProcess`, `SimulationBakeManagerTest` `_WIN32` env isolation & `KillAll()`, `_WIN32` `Within`/`FireSequenceCache`/trusted-cache/JobObject parity.
* **Gates:** All fire unit/solver/CPU tests (`FireSolverTest` included) + `SimulationBakeManagerTest` (`TestGpuLock` included!) + `BuildParityTest` + `AbiAndCodeInvariantsTest` + native `"grid.v1"` `fire_medium` render pass on Windows MSVC (fresh-checkout Release & Debug) & macOS; `schema_version: 1` dry v5 caches bit-identical.

### Phase 1 — `dispersed.parcels` General Substance Solver, Conservation Ports & Dyadic `SimulationGroup`
* **Scope:** `SubstanceRecord` (`water`, `propane` `[200, 300] K`, `heptane`, `ice`, `[200, 5000] K` solid `char_ember`); `dispersed.parcels` (initial zero-length `Advance` zero-rate offers, deduplicated 8-byte CSR, species-specific $\rho_{\text{non-}v,c}^{(k)}$, burnout-safe drag, $\Delta t_{\text{alive}}^{\text{diff}}$ sub-boiling burnout survival, sign-free `ApportionCappedHeat`, $\beta_{\text{macro}} = 0.45$ macro headroom & universal $T_{p,\max,c}^* \ge T_{\text{sat}}$ boiling relief, dual-endpoint-checked Stage-2A trims, post-Stage-2A `spray_kappa_abs` + `spray_rad_emit` + cell-local `spray_rad_net_rate`, endpoint-weighted Stokes settling, `"points.v1"` $r_{\text{eff},i}$ contract); `simQuanta` + halving + immediate-break `ISimulationSolver::HasCouplingVeto()`; 4-file multi-GiB budgets, unconditional `b.constant` `CanonicalizeSparseGridPair`, warm-started split `ServeRawAdapted` / `ApplyCarryDose` (+ sign-symmetric 1-ULP guard, non-freezing `GaussSeidel` `parcels -> fire` / 1-ULP downward positive commit, canonical `+0.0f`, implicit cessation $\omega = 1.0$ snap, exact `binary64` $D^{(n)}$, `1e-30` flush & block pruning, `StateFormat` & `StreamFormat` `"v1"`/`"v2"`); root-relative `TopNode::depth` bounded-depth `BVH` + zero-TLS `uint32_t stack[64]` queries + unshifted `ImplicitSelfHitBand` radial enclosing probe + union-safe `SignedDistanceLower` & `ProbeEntry::firstExitDist` + atomic-gated `bSkipSimulatedPoints` across `TallyProbe` & open-sheet `IORStackSeeding`; `28 + 9` `ProducesScalarPainter` (`ConnectionLegality.cpp` & `Cst.cpp`), 5-DSL `Cst::DocRename` + incremental `Remove*` hygiene, `IsFireMedium() { return IsBound(); }` + `simulatedScalarPainters` `ActiveTimeVaryingAssets` / `m_portGeneration` / post-bake digest refresh + `EntityTemplatesTest` `S18f` + interactive viewport `BumpLightTopologyGeneration()` + post-`PrepareMediaForRender` `PrepareAndFreeze` invalidation.
* **Gates:** Godsave/Spalding $d^2$-law ($<1\%$), `propane` ($231.02\text{ K}$ in $300\text{ K}$ air, MSVC Debug clean) & `heptane` evaporation, pure-steam boiling, sub-boiling micron diffusive burnout, fine-mist Stokes settling ($<2\%$), $T_c^{(k)} == T_{\text{anchor},c}$ multi-substep test, implicit (1-pass steady-state!) & staggered (`32` & `30` fps) 1-step-pulse spray-cessation (`> 99.99999%` drained step 1, `"v1"` checkpoint restored within $\le 5$ drain steps, zero overshoot / negative rate / `-0.0f`) + streamed `CheckpointTo`/`RestoreFrom` bit-identity, multiscale + $\ge 3$-sphere micron droplet (`0 m` & `100 m`, anisotropic transform, grazing/exiting rays, $> 65536$ co-located & $10^6$ periphery-outlier BVH, dense disjoint + flush-sheet `SeedFromPoint`) dielectric `IORStack` & intra-droplet NEE parity, 1-vs-N thread bit-identity.

### Phase 2 — Fast `preview_only` Staggered Companion Prototype (Mie Steam & 2D Char-Bed Quench)
* **Scope:** `PredictiveWithWaterMistV2()` + 8-site `"steam"` `MultichannelHeterogeneousMedium` (`m_thermalCutoffKelvin = 500 K` default on V2, `IsFireMedium() { return IsBound(); }`, `HasActiveVolumeEmission(spectralDomain)` gating `Job.cpp:16448`, `Rasterizer::SupportsFireMediaTransport(scene)`, & `AutoRasterizer.cpp:225` + `InternalProbe` on `AutoRasterizer::ProbeCandidate`, `"pel_transport"` on `vcm_spectral_rasterizer` `enable_vm`) + log-domain `<PelTag>` (`PTEventThermalEmissionPel`, `outSigmaTScalar = PelProposalExtinction`, `!bHit` env-escape survival) & zero-underflow `<NMTag>`/native-HWSS scatter weights + `<PelTag>` `EvaluatePel/PdfProposal` BDPT/VCM/MLT continuation weights + dual stack-local `lightPhaseClosures`/`eyePhaseClosures` + Pel/NM/native-HWSS camera-inside/outside `startDepth = 0` / `walkDepth = depth` / DL-247 parity + end-to-end Pel/NM/native-HWSS `pDirectResult` `Direct + Indirect == Full`; Phase 2 companion adapter; JANAF-exact 2D bed ($O(N^3)$ total-species `-z` column sweep + `300 K`-clamped volumetric `floorHeatingWPerM3` + non-negative $\dot{m}''_{w,\text{evap}}$ companion `q_{H2O,v}`); `"per_nm"` ($10^{-9}$) & full Pel/Spectral `cutoffKelvin` `PlanckExitance2019SI` (`192 KiB` `/ ySum` + D65 `4096`-entry LUTs) + DL-165/DL-292/Part-0 `BlackBodyPainter` V2 + `IEmitter::ReadsWorldPosition()` + $O(1)$ unit-sphere `Object::BuildGeometryData` & DL-448-exact `Object::SampleAreaLightPoint` (`SampleLight` `return false` & zeroed exitance quadrature on `outBuried`, bounded `SMSPhotonMap::Build`, full SMS caster exclusion, `LightSample`/`BDPTVertex::LIGHT` `vColor` propagation) + `GradedIndexDemand` / composite `IsWorldPositionField()` `SimulatedGridScalarPainter`.
* **Gates:** Thick white steam & mixed `carbon + condensed` slab ($\tau = 25, \omega_0 = 0.99999, T = 373.15\text{ K}$, camera-inside & camera-outside null-boundary & global, `max_volume_bounce` `0` & `256`, glowing bed & env map) Pel/NM/native-HWSS + BDPT/VCM/MLT + `AutoRasterizer` ($\ge 256$ SPP `probe TRUE`) + `MediumInsideOutsideInvariantTest` + `Direct + Indirect == Full` + exact DL-247 bounce-cap parity; isothermal $1200\text{ K}$ flame-over-bed Kirchhoff cavity radiance parity ($< 10^{-4}$ Pel & Spectral); $300\text{ K}$ & $373.15\text{ K}$ isothermal wet-bed zero-drift tests & rainstorm dousing $50\text{ kW}$ wood campfire into white steam & cooling quenched char bed (unbaked preview -> live GUI viewport bake rebind -> timeline scrub -> scrubbed production render & CLI animation, non-uniformly scaled & super-parcel $K_i > 1$ motion-blurred embers + `0 K`-background char-bed Pel/Spectral/BDPT/VCM/SMS NEE + MIS parity); `heptane` & `propane` spray flare-up.

### Phase 3 — Certified 11-Component 3-Stream $(Z_f, Z_w)$ Manifold, `V2` Records & Implicit Predictive Coupling
* **Scope:** `generate_fire_simulation_records.py` unified `V2` records across `methane`, `propane`, and `wood` (`[250, 5000] K` thermodynamic `temperature_domain_K` & `FireCase::Derived` `[acceptedTemperatureMinK, acceptedTemperatureMaxK]`, `[250, 3000] K` `--v2-low-temp-transport` `fire_sim_v2_low_temp_transport_v1.json` sidecar checked across all 3 fuel `.inc` targets in `run_all_tests.{sh,ps1}`, `[300, 2500] K`-clamped byte-frozen HITEMP opacity, `schema_version: 2` subdomain & `PredictiveWithWaterMistV2()` soot-density validation, reference-anchored `clipped_thermo_species`, $1/64\text{ K}$-certified 4-segment `"aerosol_liquid"` `"H2O(l)"`, non-combustion-$Z_w$-subtracted `productWitness` & water-diluted $\tilde{Z}_f$ `LSP` soot, explicit 13-row FCT/admissibility with `max(1.0f, nuH2OMass)` Row-1 scaling, non-double-counted `"H2O(l)"` CFT flash & 3-regime `TrialAdiabaticTemperatureK`, fast-$\tilde{f}(0)$ $[T_{\min,\text{adm}}, T_{\max}]$-bracketed total-gas-carrier-preserving $O(\Delta t)$-relaxed Eulerian saturation adjustment); `FireProductionCanonicalSourceAuthority::Build` (`\alpha_{sub,c} = 0.50` substep cap, `+0.0f`/`+0.0` canonicalization, symmetric `|dt * S_div| <= 0.5`, certified-mode `MonitoredProductionTangentDivergenceTarget3D` bypass, `FireRunDriver.cpp:4054` retryable halving, `chemGasSourceRateKGPerM3S_`); programmatic `FireManifoldDescriptor` driving all `V2` Metal/CPU buffers, certificates, `SourceV2()`, `SingleStageFCTV2Source()`, `FastModeV2Source()`, `ForceV2Source()`, and `ProjectionV2Source()` (`hasBottomBed`, tentative `bedState^m`, non-negative outgassing, `!bottomInletMask` `Wall` `physicalEnergy`, host-pre-`Prepare()` `250 K` clamp, quenched-safe $\rho_{\text{inj}}(i,j)$, fail-closed `!HasOpenBoundary` + mass-injecting `hasBottomBed` guard) while keeping all 5 `V1` MSL strings byte-frozen; regenerated `fire_production_{fp64,trace}` mirrors & `FireRunCheckpoint` v2; direct-`spray_rad_emit` monotone co-iterated-$\underline{T}_{\text{bed}}^{(k)}$ 6-flux radiation; pre-loop `d[4]` / CPU `S_max`, `(hasOpenBoundary || multiphaseEscalation)` `adaptiveCycles`, reset `batchMaxVelocity`, & `19 -> 38 -> 64` V-cycle escalation; per-channel-group `policy implicit` + `HasCouplingVeto()` + `RegisterCouplingEvidence`.
* **Gates:** Isobaric ($p_0 = 1\text{ atm}$, `PressureOpen` adiabatic open-piston outflow) control-volume exact $(T_{\text{eq}}, Y_{\text{H2O,eq}}, V_{\text{eq}}/V_0)$ to $250\text{ K}$ & moving-plume $360\text{ K}$ flue-gas hail condensation ($Z_w < 0$, `commutingIdentityPassed == true`, zero `failure |= 64u/128u`); straddling-parcel $2500\text{ K}$-adjacent-$251\text{ K}$ cryogenic-spray radiative interface test ($T_0^{\text{rad}} \ge 250\text{ K}$, zero phantom emission, $\delta\dot{q}_{\text{spray-sync}} \equiv 0$ at fixed point); non-isothermal condense-advect-reevaporate to $5000\text{ K}$ ($|\Delta E| < 10^{-12}$); zero-boundary-injection closed reflective & thin/transparent periodic ($\tau_c \in [0, 10]$, $|p_c/p_0 - 1| \le 0.25$) First-Law conservation & Second-Law isothermal equilibrium; `16^3` & `64^3` fuel-free wet-bed (pure-steam pocket!), quenched/cryogenic conductive bed & mixed pyrolysis+wet-char $1\times$ steam expansion & working-set certificate pass; cup-burner steam/mist extinction ($X_{\text{H2O,ext}} \approx 0.32 \pm 0.03$); CPU vs. Metal parity (`fastMode` & certified); dry `V1` records, snapshots, caches, `R216KernelAccepted` & `R220KernelSHA` 100% bit-identical.

### Phase 4 — Staggered 4-Solver `liquid.mac` & PSD-Sheet `cloth.shell` Molecular Bridges + Showcase
* **Scope:** `policy staggered` (`owned liquid cloth`, dyadic `16`/`32` fps, single-pass `offerTime`-guarded `carryDose` & Galilean-invariant `-\delta\rho_{\text{clip}}\mathbf{u}_g` `interphase{Mass,Enthalpy,Momentum}Carry` active) `fire -> liquid -> parcels -> cloth` group; `liquid_state`, `breakup_parcels`, and `liquid_deposition` matching measured $\Delta V_{\phi}$ and `FluidMomentum()` $\Delta\mathbf{P}_{\text{MAC}}$ with `< 1.5 dx` / `>= 2.5 dx` puddle hysteresis and remaining-step deposition gravity $N_p M_p^{\text{hit}}\mathbf{g}(t_n - t_{\text{hit}})$; vertex-min `triMinDensity_[t]` `ClothModel` committing owned `surface_deposition` over persisted `dtMacro = request.macroEnd - heldStart_ > 0` (`system_.Linear()` `RoundF32` vertex-mass parity + BDF2 shift, wet `sheet.mass` restored before `system.Initialize`) at $t = t_n$ post-`LiquidSheets::Replay` before `OfferMechanics(t_n)`, `cloth.shell.state.v3` persistence; awning-runoff campfire-dousing showcase.
* **Gates:** Pressure-relieved closed-water-inventory 4-solver water mass (bed-evaporated steam & any residual staggered carry included!) & total momentum conservation (`liquid.mac + dispersed.parcels + fire.methane [V2 total-mixture MAC \sum_f V_f \rho_{tot,f} u_f + interphaseMomentumCarry] + cloth.shell`, including gravity & mid-macro-step `stop_`/resume!) to $< 10^{-6}$ with exact `LiquidSheets::Replay` linear-copy parity, Cholesky-PSD coupling, definite `SolveStatic`, and zero breakup/puddle oscillation.
