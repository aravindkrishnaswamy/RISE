# Simulation solver contract (frozen, version 1)

2026-11-23. The specification that closes M3 ([plan](SIMULATION_IN_RISE_PROPOSAL.md) §4.1, §5). It is written so
that a third solver can be implemented from it alone; [Appendix A](#appendix-a-a-liquid-solver-against-the-contract)
walks a liquid solver through it. Code: `src/Library/Simulation/SimulationSolver.h` (contract),
`SimulationHost.h` (in-process host, publisher, group-host and adapter interfaces), `SimulationWorker.h`
(`rise-sim`), `SimulationCache.h` (cache, location policy), and the codecs `SimulationGrid.h`, `SimulationMesh.h`,
`SimulationField.h`. History: [M2 design](SIMULATION_SOLVER_CONTRACT.md), [M3a](SIMULATION_SOLVER_CONTRACT.md) §9 and
[M3b](SIMULATION_SOLVER_CONTRACT.md) §8 (the gaps this freeze closes; [Appendix B](#appendix-b-what-the-freeze-changed)).

Conforming solvers today: `fire.methane` (version 4; Metal + experimental CPU backend, grid output, worker/playback), `cloth.shell` (m3a.13; CPU, mesh output, interactive, ports, colliders, inclined-plate air by default), `rigid.bodies` (m6.2; CPU, transform output, interactive, body-body contact, ports), `liquid.mac` (m7m.1; CPU, particles/mesh/grid output, rigid & corotational cloth/sheet coupling, sheet viscosity), and the test solvers `test.advection_diffusion` and `test.membrane` (`tests/SimulationReferenceSolvers.h`).

## 1. Roles

- A **solver** advances a state through time and publishes typed, encoded frames. It owns no files, threads,
  clocks, UI or timeline. It is created by id from a process-wide registry (`RegisterSolver`, `CreateSolver`).
- A **host** owns everything else: it configures the solver, completes its description, steps it, receives its
  frames into a cache or an in-memory publisher, checkpoints it, stops it. Hosts: `InProcessHost` (in the app),
  the worker `rise-sim`, and `SimulationGroup` (the co-stepping group host, shipped in M6).
- The **cache** is the only thing consumers (renderer, viewport, other solvers' ports) read; a live run is read
  through the same `IReadOnlyCacheSnapshot` interface as a disk cache.
- Nothing in the contract, the hosts or the cache is solver-specific; anything fire- or cloth-shaped there is a
  defect.

## 2. Versioning

`kSolverContractVersion = 1`. It is bumped only for a change an existing solver or host could observe: removing
or renaming a member, changing a signature, a default value, or the meaning of a field or a call, or a stricter
rule a conforming solver could fail. It is **not** bumped for additive, defaulted changes: a new struct member
whose default reproduces the old behaviour, a new virtual member with a default implementation (as
`SampleTransform`, `ResolveStatic`, `PublishStatic`, `OfferStatic`, `SaveState` were added), a new codec, a new
optional manifest member that is absent when unused, a new capability flag defaulting to "not claimed". Codec
versions (`mesh.v1`/`mesh.v2`) and solver versions (`SolverDescription::version`, which enters the cache key) are
independent of the contract version.

## 3. Lifecycle, threads and errors

Order: `Configure`, then `Start` or `Restore`, then any number of `Advance`. `Configure` may be called again (it
resets the solver; a host then starts or restores again). `Checkpoint`, `SaveState`, `RestoreState` and
`Position` are valid between `Advance` calls, including after one that returned `Stopped`.

- **Threads.** All members are called from one thread at a time (the host serialises them), except
  `RequestStop`, which is thread-safe and may be called at any time. A solver may run its own threads inside a
  call; it must not call the sink, ports or progress from another thread after the call returned, and must not
  call them concurrently.
- **RequestStop is sticky.** The `Advance` in progress, or the next one if none is running, returns `Stopped` at
  its next safe point. The request is cleared only when an `Advance` consumes it by returning `Stopped`. (A request
  is not consumed by an `Advance` that returns `Advanced` or `Finished` before reaching a safe point.) `IProgress::
  Report` returning false also stops the call, without touching the request.
- **Errors.** Every fallible member returns `bool` and fills `error` with a human-readable sentence. After a
  failed `Configure` the solver is unconfigured; after a failed `Start`/`Restore` it is not started; after a failed
  `Advance` its state is unspecified and the host must `Restore`, `RestoreState` or discard it. A failed call never
  leaves a half-published frame: a payload either reached the sink or not. Codecs and cache calls leave their
  outputs untouched on failure.

## 4. Configure and the description

`Configure(parameters, inputs, description, error)`: `parameters` is a canonical CBOR map (the worker accepts JSON,
integral numbers becoming integers). Unknown keys are refused. The solver fills `SolverDescription`:

| Field | Rule |
|---|---|
| `solverId`, `version` | Registry id and solver version; the version changes whenever output bytes for the same parameters change |
| `effectiveParameters` | Canonical: defaults applied, values that cannot change results removed (pace, thread count when `threadCountInvariant`). `Configure(effectiveParameters)` reproduces the same description |
| `cache` | The solver fills time support (`firstIndex`, `count`, `startTime`, `interval`, `hold`), `outputs` (name, codec type, channels with units and representation) and `physicalRecords` (opaque, e.g. a material record). The host owns and overwrites `key`, `epoch`, `producer`, `producerVersion`, `fidelity`, `evidence`, `evidenceConditions`, `evidenceScope` |
| `inputs` | Names of every scene input read (payloads and transforms), unique, in the order their identities enter the key |
| `ports` | See §8 |
| `capabilities` | See §5 |
| `evidence` | See §6 |
| `sideOutput` | A directory leaf for solver-owned exports beside the cache (`ValidSideOutputName`), or empty. Not keyed |
| `notes` | Human-readable configuration notes. Not keyed |

**Cache key** = `MakeCacheKey(solverId, version, effectiveParameters, [(name, Identity(name)) for name in inputs])`
= SHA-256 of canonical CBOR `["rise.simulation.key.v1", id, version, params, [[name, hash]...]]`. **Epoch** =
`DeriveEpoch(key, parent manifest digest)`: a rerun of the same configuration into a fresh cache is
reproducible, a rebake always differs. `PrepareCacheDescription` (every host calls it) validates ports, inputs
and side output, computes key and epoch, writes the producer identity, the effective fidelity and the scoped
evidence digests.

Output times: index `i` is published at `startTime + (i - firstIndex) × interval`, exactly that double. The last
output is at `startTime + (count - 1) × interval`; this is the "end time" everywhere (progress, worker status).

## 5. Capabilities

| Field | Meaning |
|---|---|
| `backends` | Each with name (`cpu`, `metal`, …), status (`supported`/`experimental`/`unsupported`), availability now, detail. Every solver lists a portable CPU path (possibly `unsupported`) |
| `interactive` | Cheap enough, in this configuration, to step live in an app |
| `deterministic` | Identical inputs give identical payload bytes (hosts then verify replays byte for byte) |
| `resumable` | `Checkpoint`/`Restore` reproduce an uninterrupted run |
| `externalMacroStep` | Honours `AdvanceRequest::Mode::MacroStep` (required for co-stepping) |
| `rollback` | `SaveState`/`RestoreState` are implemented (required for sub-iterated coupling) |
| `threadCountInvariant` | Payload bytes do not depend on the solver's thread count (a thread parameter is then unkeyed) |
| `modes` | Operating modes the solver offers (`certified`/`fast` for fire, `bake`/`interactive` for cloth); the configured one is a parameter and an evidence condition |
| `earnableFidelity` | Labels this configuration can earn (`preview`, and `predictive` only if its conditions allow) |
| `fidelityLimit` | One sentence: why `predictive` is not earnable here (empty when it is) |
| `costEstimate`, `memoryEstimate` | Seconds per simulated second on the reference machine, peak bytes; 0 = unknown |
| `backend` | (Additive, Appendix C.) The backend, by name from `backends`, this configuration will run on (`cpu` for cloth, `metal` for fire); empty = not stated. A scheduler applies "one GPU solver at a time" from it |

## 6. Fidelity and evidence

- A solver **requests** a label (`Evidence::fidelity`) and supplies `cases`, each with a computed `error`, a
  `tolerance`, `passed`, and a digest `EvidenceDigest(id, configuration, error, tolerance, passed)` binding the case
  to the configuration that produced it.
- It states what the label **covers**: `conditions` (machine-readable: strictly increasing names, each with a
  nonempty strictly increasing set of values; e.g. cloth: `bending`, `colliders`, `contact`, `drag`, `integrator`,
  `material`, `mesh`, `mode`, `motion`, `self_collision`, `triangulation`) and `scope` (one sentence, including
  what it does **not** cover).
- The host derives the label: `EffectiveFidelity` is `predictive` only when requested, a scope is stated, the
  conditions are valid and every case is present, finite and within tolerance with a valid digest; else `preview`.
  Hosts write that label, never the requested one.
- The host records `conditions` and `scope` in the cache description and writes, per case,
  `ScopedEvidenceDigest(case digest, conditions, scope)` (SHA-256 of canonical CBOR
  `["rise.simulation.evidence.scope.v1", digest, conditions, scope]`; the case digest itself when both are empty).
  Changing what a label claims to cover therefore changes its evidence digests.
- Consumers that request `predictive` fail closed (`PreflightPredictive`: complete, current key, predictive
  label, consumer-supplied qualification of the snapshot and of every verified frame, every static payload
  verified).
- Evidence certifies a model family on canonical problems; it does not bound a given bake's error unless a case
  says so. A solver that cannot earn `predictive` says why (`fidelityLimit`).
- Stated limits of preview models are documented with the solver, not in the contract. Those that authors meet with
  `liquid.mac`'s implicitly coupled sheets ([M7m results](SIMULATION_SOLVER_CONTRACT.md), Known limits):
  (1) liquid resting on a sheet needs a layer about 2.5 cells deep, as on a rigid floor (m7l.1: the level set
  two-valued at the sheet; without the volume correction over 2 s a held flat sheet's 2.4-cell sloshing layer loses
  6%, a sagging bag's 2.4 cells 4%, a held bowl's 1.3-cell rim 2.5%, a rigid floor's 2.4 cells 4%;
  [M7l results](SIMULATION_SOLVER_CONTRACT.md) §1; m7f.1-m7k.1 needed 5 cells, [M7i results](SIMULATION_SOLVER_CONTRACT.md)
  §3); (2) very light cloth (below about 0.1 kg/m²) with a free edge at a waterline on a coarse grid is kicked at
  the edge (24 cells, 0.05 kg/m², dam break: edge peaks of 3-9 m/s, [M7k results](SIMULATION_SOLVER_CONTRACT.md) §1.4);
  the progress detail warns when a step's rotation stretch or linearisation correction exceeds 1%, and authors
  should use heavier cloth, pin the edge or refine the grid; (3) with viscosity (m7m.1) sheets are no-slip walls
  on each wetted side, an implicitly coupled cloth's velocities being unknowns of the viscous solve (its drag
  returned through its load steps), and a staggered or one-way port sheet with viscosity is refused. The
  `liquid_simulation` chunk's `sheet` help says the same. Not a contract change.

## 7. Scene inputs

`ISceneInputs` (host-implemented, `const`, callable concurrently from the solver's own threads; the object passed
to `Configure` stays valid until the solver is configured again or destroyed):

- `Identity(name)` — content hash of the input over the whole simulated span (payload and motion). It enters the
  cache key, so a change of the scene element makes the cache stale.
- `Sample(name, time)` — the encoded payload (codec named in `codec`) at a solver time; `ResolveStatic(digest)`
  serves static payloads such a payload references (a `mesh.v2` collider).
- `SampleTransform(name, time)` — a rigid transform (`R x + t`, metres) at any solver time, including inside a
  step; this is how pins and colliders follow scene objects (cloth: motion `{type: scene_transform, input: name}`).
- `NoSceneInputs` / `EmptySceneInputs()` — the empty scene (`rise-sim bake <solver id>`). Since M4 a scene supplies
  real inputs (`Simulation/SceneInputs.h`: detached object snapshots, world-space `mesh.v1` samples, rigid parts of
  keyframed transforms) to `rise-sim bake <scene>` and to live sessions; identities are defined in
  [M4 results](SIMULATION_SOLVER_CONTRACT.md) §3.

## 8. Ports and coupling

A `PortDeclaration` names a port, whether it **offers** or **accepts**, its codec, physical quantity and units, the
list of `channels` (name, quantity, units, components) its payloads carry, an optional `domain` (the index-space
digest of a `field.v1` port when fixed by the configuration, e.g. cloth's topology digest), and `output`: the
cache output carrying the same payloads. **An empty `output` means live-only**: the port works between live
solvers but cannot be fed from a cache.

- **Compatibility.** `PortsCompatible(offer, accept)` requires the same codec, quantity, units and channel list,
  and equal domains when both are stated. Solvers require exact matches. Unit conversion, resampling between index
  spaces or lattices and channel mapping are the group host's job through registered `IPortAdapter`s (implemented in
  `SimulationPortAdapters.h`); adapters are pure functions of the input bytes.
- **Timing (baseline: explicit, staggered).** A solver reads accepted ports at the start of each macro step
  (`Accept(port, step start)`, returning the latest value at or before that time) and holds them over the whole
  step. Free-running (`NextOutput`), each segment between output times is a step. It offers at the end of each
  step, stamped with the step-end time (also at every output time it publishes). Exchange order (Jacobi or
  Gauss–Seidel) is the group's policy, never the solver's.
- **Time reconstruction from a cache** (additive, Appendix C). An adapter whose `WantsBracket()` is true is called
  through `ConvertBracketed` with an `IPortAdapter::Bracket` instead of the latest payload: from a cached member the
  entry at or before the middle of the accepting member's macro step and the next entry after it (none past the last,
  where the latest is held), their times, the sample time and the hold window, all in cache time (group time plus the
  member's offset; `CachedPortFeed::AcceptBracket`); from a live member its latest offer alone (no later value exists).
  The solver still holds what it accepts over its step. Every other adapter, and every direct connection, is served
  as before. `gas_sample` (version 2) is the one built-in user.
- **Implicit coupling.** A group host that sub-iterates calls `SaveState` before the step and `RestoreState` before
  each repeat; the solver then re-reads its ports at the step start and repeats exactly what an uninterrupted run
  with those values would do. Frames published during a repeated step are superseded; the group host holds them
  back until the step is accepted. `GroupPolicy::subIterations > 1` requires `rollback` on every live member.
- **Owned implicit exchange** (additive, M7 prerequisites). A member that solves a partner's motion inside its own
  step (a liquid whose pressure solve includes a rigid body's six degrees of freedom) declares the ports of that
  exchange in `Capabilities::ownedImplicitPorts`; the group lists it in `GroupPolicy::ownedExchanges` (owner and
  partners). The group then exchanges those connections once per macro step (Gauss-Seidel, the owner first: it
  reads the partner's state at the step start, the partner integrates the owner's end-of-step offer) and does not
  sub-iterate them; the label treats them as implicit when every owned port is declared and the owner's own
  evidence, which must cover the joint solve, is predictive. `rigid.bodies` offers what an owner needs:
  `body_mass_properties` (mass, body-frame inertia, centre of mass and, since M7b, `external_force`: the constant
  load it applies besides `body_load`, m g; constant, offered at the start time) beside `body_state`, and
  integrates `body_load`. Sub-iterating other members beside an owned exchange is refused. Since M7b the label
  also requires every member upstream of a coupled member to be predictive, as for other couplings (a partner
  with a preview model, such as rigid plane contact, makes the owned exchange preview).
- **Static payloads through ports.** A port payload may reference static payloads (a `mesh.v2` surface). The
  offering solver calls `OfferStatic` before the first `Offer` that references it; the accepting solver resolves
  through `ResolveStatic` (`IPortExchange::Resolver()`). `PortRelay` keeps offered statics; `CachedPortFeed`
  resolves them from its snapshot.
- **Status.** `Accept` returns `Ready`, `Unbound` (not connected), `Unavailable` (nothing at or before the time) or
  `Failed`. A solver treats `Unbound`/`Unavailable` as "no load" and `Failed` as an error.

## 9. Stepping

`AdvanceRequest{NextOutput}` advances until the next output index has been published (or the end).
`AdvanceRequest{MacroStep, macroEnd}` advances exactly to `macroEnd`, publishing every output index reached on the
way; `macroEnd` in the past is refused; the solver chooses its own substeps (cloth and the reference solvers split
each segment into `ceil(length / nominal substep)` equal substeps, so macro ends on the output grid reproduce free
stepping byte for byte). `Advance` may return `Stopped` at any safe point; the state is then valid for `Checkpoint`
and a later `Advance` continues the same sequence of substeps. `AdvanceResult` reports the status, the position
(`time`, `nextIndex`, `finished`) and the number of payloads published. An `Advance` after the end returns
`Finished` and publishes nothing. `IProgress::Report(simulated time, end time = last output time, detail)` may be
called inside long steps; returning false stops at the next safe point.

## 10. Frames and static payloads

- `IFrameSink::Publish(index, output, time, payload, receipt)` hands over an immutable shared payload in the
  output's codec; `receipt` is opaque per-frame provenance. Each (index, output) is published once per run; a
  resumed or replayed run may publish an already committed pair again and must then produce identical bytes
  (non-deterministic solvers: the worker keeps the committed frame).
- **Static payloads**: immutable, content-addressed (SHA-256) blobs of a static codec type
  (`mesh.topology.v1`), published with `IFrameSink::PublishStatic(type, payload, digest)` and referenced by frames.
  A frame may reference a static payload only after it was published to the same sink in the same run (after
  `Start` or `Restore`); publishing it again is a no-op. Sinks refuse a native frame whose references are not
  published. Fixed-topology streams publish their connectivity once; changing-topology streams carry or reference
  a different connectivity per frame.

## 11. Checkpoint, restore, rollback

- `Checkpoint` returns an opaque, solver-versioned byte string (solvers use canonical CBOR). `Restore(state)` on a
  freshly configured solver with the same effective parameters continues exactly as the uninterrupted run would,
  including from the middle of a segment and with held port values. A solver refuses a malformed or foreign
  state. Hosts tie checkpoints to the cache key (worker: also solver id and version, and the position, verified
  after `Restore`).
- `SaveState`/`RestoreState`: an in-memory `SolverStateToken` that may be restored any number of times on the
  instance that made it (others refuse it). It captures everything `Checkpoint` does; cloth rebuilds its system
  from it exactly as from a checkpoint, so a rollback equals a re-run (`ClothSolverTest`, `SimulationHostTest`).
  Fire reports `rollback = false` (default implementation).
- **Streamed checkpoints** (additive, M7 prerequisites; Appendix C). `CheckpointTo(ICheckpointSink&)` writes the
  checkpoint in chunks (`Write(data, size)`), `RestoreFrom(ICheckpointSource&)` reads it back (`Read` fills exactly
  the bytes asked; `Remaining()` is what is left) instead of `Restore`, and must consume the whole stream. The
  stream may have another byte layout than `Checkpoint`, but both must resume identically. The defaults write
  `Checkpoint`'s buffer in one call and read the stream into one buffer for `Restore`, so a solver that does not
  override them (fire, cloth, rigid) behaves as before. A solver with a multi-gigabyte state overrides them and
  never holds a second copy. `MemoryCheckpointSink` / `MemoryCheckpointSource` keep a stream in memory.

## 12. Determinism

A `deterministic` solver produces identical payload bytes for identical effective parameters and input
identities on any host (in-process and worker hosts are tested byte for byte), for stop/resume, for
`threadCountInvariant` thread counts, and for macro steps on the output grid. Different macro grids agree only to
discretisation error. Non-deterministic solvers (fire fast mode) say so; the worker then does not verify replays.

## 13. What hosts guarantee to solvers, and vice versa

Hosts guarantee: one calling thread at a time; scene inputs alive for the configuration's lifetime; a sink that
accepts static payloads; `PrepareCacheDescription`; a private, owner-only side-output directory when one is
declared and the run is on disk (`SetSideOutputDirectory` before `Start`/`Restore`, emptied for a new epoch); stop
requests through `RequestStop` only; checkpoint bytes returned unchanged.

Solvers guarantee: no file, thread, clock or global-state side effects beyond the side-output directory (fire, one
per process, is the documented exception: it keeps process-wide state and refuses a second live instance);
honest capabilities and evidence; payloads valid in their declared codecs; statics before references; the
timing rules of §8; exact checkpoints when `resumable`.

**InProcessHost**: caller-thread (`Step`, `StepToIndex`) or worker-thread (`Play`, `Pause`, `WaitIdle`) stepping;
frames go to a `MemoryPublisher` and optionally to a recording `CacheWriter` (`Record`); generations share storage
(a persistent 32-way vector: a publish costs O(log n), not a copy of the entry list; `Entries()` materialises once
per generation, so a reader following a live run should use `FindEntry`, `EntryCount` and `Span`); snapshots are immutable. `Pause`
interrupts the current step; a stop that misses it is consumed by the host's next step, never leaked into a later
caller step. `RestoreCheckpoint` discards frames at or after the checkpoint's next index from later snapshots (a
recording keeps its committed frames and refuses conflicting republication). `SetSideOutputDirectory` lets a
side-output solver run in-process; a recording host uses `<cache>/<sideOutput>`.

**Worker** (`rise-sim bake|resume|status`): a cache writer per run, sidecars `rise-sim.job.cbor`,
`rise-sim.checkpoint` (since the M7 prerequisites, version 2: header, the solver's `CheckpointTo` stream, and a
trailer with the stream's length and SHA-256, written through a staged file, fsync and rename; resume verifies the
digest before the solver reads a byte and re-hashes what it reads; version-1 files, header + state, are still
resumed. A streaming solver's 1 GB state peaks at the state's size, writing or resuming; through the default
`CheckpointTo` it peaks at the state plus the solver's own checkpoint copy, as before), `rise-sim.status.cbor` (simulated time /
end = last output time); checkpoints at a wall-time cadence and on SIGINT/SIGTERM through one sticky
`RequestStop`; resume verifies job, key, epoch, version and position.

## 14. Cache

- **Manifest** `manifest.cbor`, canonical CBOR, replaced durably per generation. Format
  `rise.simulation.cache.v1` (4 members: format, description, frames, complete) is written whenever there are no
  static payloads and no evidence scope, byte-identical to caches written before the freeze; otherwise
  `rise.simulation.cache.v2` adds `statics` (`[digest, type, size]`, sorted by digest) and the description may carry
  `conditions` and `scope`. Readers accept both.
- **Frames** `<sha256>.frame`, **static payloads** `<sha256>.static`: immutable, written once (`linkat`), owner-only
  (0600), verified on every read against the manifest digest and size, read with a caller budget
  (`BudgetExceeded` before allocating). A native frame may be appended only when its referenced statics are
  declared; resume verifies every frame and static.
- **Snapshots**: `IReadOnlyCacheSnapshot` (`Description`, `Entries`, `FindEntry`, `EntryCount`, `Span`, `Statics`, `Read`, `ReadStatic`,
  `Resolver`, `MapTime`, `PreflightPredictive`) is served by disk (`CacheSnapshot`) and memory
  (`MemoryCacheSnapshot`) alike.
- **States**: missing, baking (writer lock held), partial, complete, corrupt; a stale cache is one whose key no
  longer matches (`Stale`).

### Cache location policy

The writer (POSIX) verifies the cache directory through one chain of directory descriptors from `/`, never
following a symlink below the canonicalised existing prefix; it refuses an ancestor that another user could
modify (owner neither this user nor root, group/world-writable without the sticky bit, or an ACL that grants
rights) and a cache directory that is a symlink, not owned by this user or writable by anyone else; it creates
every missing directory 0700, files 0600, and uses the canonical path for everything that follows.

*What the refusal protects against:* another local user (or any member of a shared group) who can rename entries
in an ancestor could swap a directory between the check and the writes, redirecting payloads, manifests and
sidecars elsewhere, or substitute a cache whose frames a later render (even a `predictive` one) trusts.

*Trusted roots* (`RISE_SIMULATION_TRUSTED_ROOTS`, colon-separated absolute paths; relative or missing entries are
ignored; and `AddTrustedCacheRoot` for the GUI) stop the ancestor check at the root: only the components below the
root are checked, the cache directory and everything created below it are still owner-only, and the descriptor
walk, `O_NOFOLLOW` opens, writer lock and digest verification all stay in force. *What trusting a root gives up:*
protection against whoever can write the root or its ancestors (for a 0775 external drive, the drive's group) —
they could still swap the first directory below the root. Trust a root only when everyone who can write it is
trusted with the caches. Windows keeps its previous checks (no ancestor policy).

*Default location.* A scene's simulation chunk that names no `cache` writes to the per-user cache folder, as
disposable application data, not beside the scene: `<base>/scene-caches/<scene-stem>-<16 hex of SHA-256 of the scene
file's canonical absolute path>/<name>`, where `<base>` is `~/Library/Caches/RISE` (macOS), `$XDG_CACHE_HOME` or
`~/.cache` + `/rise` (Linux), `%LOCALAPPDATA%\RISE` (Windows), or the system temporary directory + `/RISE` when there is
no home directory (Android). `RISE_SIMULATION_CACHE_DIR` (an absolute path; relative values are ignored) replaces
`<base>` for a machine whose home volume is small; the policy above applies to it unchanged, so a shared or
group-writable volume needs `RISE_SIMULATION_TRUSTED_ROOTS`. The per-user default needs no trusted root: its
ancestors are owned by the user or root. Every process resolves the default through one function
(`DefaultSimulationCachePath`, `SimulationProcess.h`), so the in-process host, `rise-sim` workers, the bake manager,
the GUI and render-time playback agree, and two scenes with a simulation of the same name never share a directory.
A Job with no scene file (built through the API) keeps `caches/<name>` relative to its scene directory, else the
working directory. An explicit `cache` is unchanged (relative paths resolve against the scene's directory). The
directory is not part of any cache key, manifest or frame bytes. Nothing is migrated or deleted: when the default
holds no cache and `caches/<name>` beside the scene does, loading prints one informational line naming it; name it
with `cache` (or move it) to reuse it, it is never read automatically.

## 15. Codecs

| Type | Kind | Status | Spec |
|---|---|---|---|
| `grid.v1` | frame | implemented | [grid](SIMULATION_GRID_FORMAT.md): sparse blocked binary32 grids, channels with units |
| `mesh.v1` | frame | implemented, read forever | [mesh](SIMULATION_MESH_FORMAT.md): triangles, positions, velocities, normals |
| `mesh.v2` | frame | implemented | [mesh §v2](SIMULATION_MESH_FORMAT.md#mesh-v2): + UV sets with units, named attributes, static topology reference |
| `mesh.topology.v1` | static | implemented | [mesh §v2](SIMULATION_MESH_FORMAT.md#mesh-v2): connectivity + static UV sets |
| `field.v1` | frame / port | implemented | [field](SIMULATION_FIELD_FORMAT.md): channels over a domain digest |
| `points.v1` | frame | implemented (M7 prerequisites) | [points](SIMULATION_POINTS_FORMAT.md): positions, optional velocities, uniform or per-point radius, u64 ids, named attributes with units |
| `transform.v1` | frame / port | implemented (M6) | [transform](SIMULATION_TRANSFORM_FORMAT.md): named rigid bodies, position, unit quaternion, linear and angular velocity, binary64 |

## Appendix A. A liquid solver against the contract

### A.1 Walk-through

A hypothetical `liquid.flip`: FLIP particles, a reconstructed surface mesh whose topology changes every frame, an
optional density/velocity grid, two-way coupled to `cloth.shell`.

| Step | How it maps | Works today? |
|---|---|---|
| Registry, parameters | `RegisterSolver("liquid.flip")`; canonical CBOR map; effective parameters fixed point | yes |
| Backends, modes | `cpu` supported, `metal` experimental; `modes {bake, interactive}` | yes |
| Inputs | Colliders by `Sample` (`mesh.v1`/`mesh.v2` through `ResolveStatic`) at substep times; emitters and rigid boundaries by `SampleTransform`; all named in `inputs` so their identities key the cache | yes (M4/M7: `rise-sim bake <scene>` feeds scene objects; `liquid_simulation` chunk is shipped for `liquid.mac`) |
| Outputs | `particles` as `points.v1`; `surface` as `mesh.v2` with inline indices (or a fresh `mesh.topology.v1` per frame) and velocities of the current frame's vertices; `volume` as `grid.v1` | yes (M7 prerequisites: `points.v1` implemented; `simulated_mesh_geometry` renders a changing-topology or empty `mesh.v2`) |
| Evidence | Dam-break front against published data, hydrostatic rest, volume conservation; conditions (resolution, boundary kinds, surface-tension on/off) and a scope sentence | yes |
| Ports to cloth | Accept cloth's `surface_state` (`mesh.v2`, channels normal/position/velocity, resolved via `ResolveStatic`), declared with an identical channel list; offer `cloth_load` as `field.v1` over the cloth's topology digest (read from the accepted payload with `PeekMeshTopology`), channels `pressure` [Pa] x1 and `traction` [Pa] x3, `domain` left empty in the declaration (decided per payload; cloth's is stated, so `PortsCompatible` passes) | yes; the offered field is live-only unless the liquid also declares a `field.v1` output for it |
| Timing | Accept cloth at each macro-step start, offer the load at its end; cloth does the same | yes (solver side + M6 `SimulationGroup` host) |
| Implicit coupling | `SaveState`/`RestoreState` on both | yes (solver side + M6 `SimulationGroup` sub-iteration) |
| Macro steps | Adaptive CFL substeps inside each macro step, ending exactly at `macroEnd` | yes |
| Determinism | Parallel particle-to-grid transfer with atomics is not bit-reproducible: `deterministic = false` (worker keeps committed frames), or a deterministic reduction and `threadCountInvariant` | yes |
| Checkpoints | Particles + grid, streamed (`CheckpointTo` / `RestoreFrom`) | yes (M7 prerequisites: the worker holds a streamed state once) |
| Rendering | Refractive surface from `surface`, spray from `particles` | yes (`simulated_mesh_geometry` per-frame rebuild; `simulated_points_geometry`) |
| Rigid bodies in the pressure solve | Accept `body_state` and `body_mass_properties` from `rigid.bodies`, offer `body_load`; the group marks the exchange as owned by the liquid (`GroupPolicy::ownedExchanges`), the liquid declares `Capabilities::ownedImplicitPorts` | yes (M7 prerequisites) |

### A.2 `points.v1` (implemented)

Specified here at the freeze as a channel list; implemented in the M7 prerequisites with typed optional records
instead (uniform or per-point radius, velocity units, u64 ids, named attributes): [points format](SIMULATION_POINTS_FORMAT.md),
which records the differences. The per-point `field.v1` domain is `PointsDomain`: SHA-256 of the id words when ids
are present, else of the position words.

### A.3 What would not work, and what this freeze fixed for it

Fixed now (cheap): static payloads in scene inputs (`ISceneInputs::ResolveStatic`) so a `mesh.v2` collider can be
sampled; static payloads through ports (`OfferStatic`/`ResolveStatic`); per-vertex port payloads on another
solver's mesh (`field.v1` with a domain); undeclared `domain` decided per payload; `points.v1` specified.

Not working yet (each belongs to a later milestone):
1. ~~`points.v1` encoder/decoder and its renderer path (M7).~~ Done in the M7 prerequisites (`SimulationPoints.h`, `simulated_points_geometry`).
2. ~~Rendering a changing-topology or empty mesh (`SimulatedMeshSource` refuses both; M3b §8).~~ Done in the M7
   prerequisites (per-frame rebuild when the topology digest changes; [results](SIMULATION_SOLVER_CONTRACT.md)).
3. ~~The co-stepping group host, port adapters and sub-iteration (interfaces only; M6).~~ Done in M6 (`SimulationGroup.h`, `SimulationPortAdapters.h`; [M6 results](SIMULATION_SOLVER_CONTRACT.md)).
4. ~~Scene inputs in the worker (M4).~~ Done in M4 (`rise-sim bake <scene>`).
5. ~~Streaming or chunked checkpoints for very large states (all of `Checkpoint` is one in-memory `Bytes`).~~ Done
   in the M7 prerequisites (`CheckpointTo` / `RestoreFrom`, Appendix C).
6. ~~No `Capabilities` field says which backend a configuration will actually run on.~~ M4 added
   `Capabilities::backend` (Appendix C).
7. ~~(M4) A one-way coupling fed from a cached output through a port (`CachedPortFeed`) is not keyed~~ (fixed in M6: the
   group host adds the key input `rise.coupling`, covering the upstream cache key and the adapter identity): the key covers
   `inputs` (scene inputs) only, so a downstream simulation fed through a port would not go stale when its upstream
   changes. M4 binds an upstream simulation through a scene element instead (an object showing its output), whose
   identity embeds the upstream key; keying port feeds (an additive key input) belongs with M6's group host.

## Appendix B. What the freeze changed

| Gap (M3a §9 / M3b §8) | Decision | Where |
|---|---|---|
| Mesh attributes, UVs, connectivity re-sent every frame | `mesh.v2` (UV sets, attributes, length units), static payloads as a generic cache feature; `mesh.v1` stays readable | `SimulationMesh`, `SimulationCache`, `SimulationHost` (memory), `SimulatedMeshSource`, `SimulatedMeshGeometry` |
| Per-vertex port payloads | `field.v1`; ports declare channels and domain; cloth `surface_load` is per-vertex | `SimulationField`, `PortDeclaration`, `ClothSolver` |
| Port timing, macro steps | Accept at macro-step start and hold; offer at step end stamped with its time; rollback for implicit coupling; adapters for non-identical ports; live-only ports | `SimulationSolver.h`, `SimulationHost.h`, cloth, reference solvers |
| Stop between calls ignored | Sticky `RequestStop` | all solvers, `InProcessHost::Pause`, worker watcher |
| `fidelityModes` used two ways | `modes` and `earnableFidelity` (+ `fidelityLimit`) | all solvers |
| Collider and pin motion inside a step | `SampleTransform`; cloth motion `scene_transform` | `ISceneInputs`, `ClothModel` (`Motion::Track`), `ClothSolver` |
| Label conditions, thread count | `Evidence::conditions`, `Evidence::scope` (recorded, in the digests); `threadCountInvariant` | `SimulationSolver`, `PrepareCacheDescription`, cloth |
| Host gaps | In-process side output; restore discards later frames; shared snapshot storage; worker end time = last output; checkpoint without an extra copy | `SimulationHost`, `SimulationWorker` |
| Cache on 0775 drives | Ancestor policy kept (now enforced by the native writer) with trusted roots | `SimulationCache` |
| Progress end time `1 / 1.0333` | End time = last output time | cloth, reference solvers, worker |

## Appendix C. Additive changes after the freeze (contract version stays 1)

| Date | Change | Default / compatibility |
|---|---|---|
| 2026-11-23 | `IReadOnlyCacheSnapshot::EntryCount()` and `Span(output)` (`OutputSpan`: frame count, lowest and highest index of one output). Readers that follow a live run use them (and `FindEntry`) instead of `Entries()`; the disk snapshot indexes its spans once per generation, the memory snapshot keeps them per generation in O(outputs). | Virtual with defaults computed from `Entries()`; third-party snapshots keep working unchanged. |
| 2026-11-23 | `EncodeMeshV2` overload taking a prepared `MeshStaticRecord` (`PrepareMeshStatic`): a fixed-topology stream encodes and hashes its static record once; frames are byte-identical to the existing call. Cloth uses it. | New functions only; no codec or solver version change. |
| 2026-11-23 | `PortRelay::OfferStatic` skips the hash when it is offered the same shared payload again. | Same relay contents. |
| 2026-11-23 | (M4) `Capabilities::backend`: the backend this configuration runs on (cloth `cpu`, fire `metal`). | Empty string = not stated; not keyed; existing caches and keys unchanged. |
| 2026-11-23 | (M4, host side) `rise-sim bake\|resume\|status <scene.RISEscene>`; the worker no longer refuses a configuration with scene inputs (it bakes it from its scene; `bake <solver id>` keeps the empty scene). `WorkerBakeConfiguration`, `WorkerResumeConfiguration`, `ReadWorkerJobRecord`. | Same sidecars, key and epoch rules; `bake <solver id>` behaves as before. |
| 2026-11-23 | (M4, not part of the contract) Solver parameter schemas (`SimulationParameterSchema.h`, `RegisterSolverSchema` beside `RegisterSolver`): names, types, defaults, ranges, units, docs; scene producer chunks are generated from them. | Optional; a solver without one still works through the contract. |
| 2026-11-23 | `FindTrustedCacheRoot(path, root)`: the one decision of which trusted root a location falls under (`SecureCacheDirectory` and `DiskFileWriteBuffer`'s staging-ancestor check both use it; opt-in, nothing trusted by default). | New function; the cache writer's behaviour is unchanged. |
| 2026-11-23 | (M5, host side, not part of the solver contract; [M5a results](SIMULATION_SOLVER_CONTRACT.md)) Worker: `rise-sim.status.cbor` gains the optional members `pid`, `pid_start`, `host` and the state `waiting-gpu`; a configuration whose `Capabilities::backend` is stated and not `cpu` takes an advisory GPU lock (`--gpu-lock`, `RISE_SIM_GPU_LOCK`, per-user default) before `Start`/`Restore`; a `rise-sim.stop` file in the cache directory stops the worker like SIGINT; scene bakes take `--no-upstream` and `--expect-key NAME=KEY`. `WorkerStatus` and `WorkerOptions` gain defaulted members. `SceneSimulationStatus` gains `memoryEstimate`/`costEstimate` (from `Capabilities`). | Readers ignore the new status members (older records have none); a solver that states no backend or `cpu` never touches the lock; keys, epochs, payloads, manifests and every other sidecar are unchanged. |
| 2026-11-23 | (M5c; [M5c results](SIMULATION_GUI_STATUS.md)) Cloth and fire fill the existing `Capabilities::costEstimate` and `memoryEstimate` (cloth from vertices, substeps and mode, measured; fire from the driver's host-memory admission reserve for the tier's grid and the r275 s/step). Host side, not part of the contract: `ParameterSchema::describeUnkeyed` (a predicted solver states its unkeyed time support and estimates), `SceneSimulationStatus::staleReason` / `wallEstimate`, `FormatSimulationEstimate`, `PlaybackClock` time scale. | No new contract field; estimates are not keyed, so keys, epochs, payloads, manifests and outputs are unchanged (fire's predicted key checked equal in `SimulationSceneTest` M). `describeUnkeyed` null = the previous behaviour. |
| 2026-11-25 | (M6; [M6 results](SIMULATION_SOLVER_CONTRACT.md)) `IPortAdapter` gains `Identity()`, `Fidelity()`, `Scope()` and `ConvertWithAuxiliary(...)` (payloads of other offered ports an adapter reads); `PortConnection` gains `adapter`, `adapterParameters`, `auxiliary`; `GroupPolicy` gains `relaxation`, `aitken`, `absoluteTolerance`, `onNonConvergence` (`Fail`/`Halve`), `minimumMacroStep`. | Virtual members with defaults (identity empty = the registry id, fidelity `preview`, auxiliary ignored); new struct members default to the behaviour of the fields before them. |
| 2026-11-25 | (M6) A group host may append the key input `rise.coupling` to a coupled member's `SolverDescription::inputs`; its identity covers the policy, every member upstream of it (solver, version, effective parameters, input identities; a cached member's key, plus its manifest digest when foreign, plus a time offset when set) and every connection into them with its adapter's identity. A member nothing feeds keeps its standalone key. | Absent for every uncoupled configuration: their keys, epochs and caches are unchanged. |
| 2026-11-25 | (M6) Codec `transform.v1` ([spec](SIMULATION_TRANSFORM_FORMAT.md)) is a native payload type; `TransformBodyDomain` names per-body `field.v1` data. | New codec; existing caches unaffected. |
| 2026-11-25 | (M6, host side) `SimulationGroup` implements `ISimulationGroupHost`; `RegisterPortAdapterFactory` / `CreatePortAdapter` beside `RegisterPortAdapter`; `RegisterCouplingEvidence`; group manifest sidecar `rise-sim.group.cbor` in each recorded member cache and `rise-sim.group.checkpoint` in the group directory; `WriteWorkerStatus`. Solver side (additive, no version change for existing parameters): `cloth.shell` mesh colliders take `motion: {type: port, port: <name>}` and then offer `collider_reaction`; new solver `rigid.bodies`. | Existing parameters, keys and payloads unchanged; the cloth checkpoint gains `port_colliders` only when a port-driven collider exists. |
| 2026-11-25 | (M7 prerequisites; [results](SIMULATION_SOLVER_CONTRACT.md)) Codec `points.v1` implemented ([spec](SIMULATION_POINTS_FORMAT.md); refines the Appendix A.2 sketch: typed records, uniform or per-point radius, u64 ids) and a native payload type of the disk cache and the in-memory publisher. | New codec; existing caches unaffected. |
| 2026-11-25 | (M7 prerequisites) Streamed checkpoints: `ICheckpointSink` / `ICheckpointSource`, `MemoryCheckpointSink` / `MemoryCheckpointSource`, `ISimulationSolver::CheckpointTo` / `RestoreFrom`, `ISimulationGroupHost::CheckpointTo` / `RestoreFrom` (the group's: an index of member stream lengths, then the members' streams). Host side: `InProcessHost::SaveCheckpointTo` / `RestoreCheckpointFrom`, `DurableSidecarWriter`, `SidecarReader`, `WriteStreamedCheckpoint` / `ReadStreamedCheckpoint`; the worker and the scene group worker write version-2 checkpoint files and still resume version 1. | Defaulted virtuals reproduce `Checkpoint` / `Restore`; no solver version, key or payload changes; an older worker cannot resume a version-2 file. |
| 2026-11-25 | (M7 prerequisites) `Capabilities::ownedImplicitPorts` (ports a solver couples implicitly inside its own step) and `GroupPolicy::ownedExchanges` (connections between an owner and its partners exchanged once per macro step, Gauss-Seidel with the owner first; implicit for the label when the owner declares the ports and its own evidence is predictive). `rigid.bodies` offers `body_mass_properties` (`field.v1` over the body set: centre of mass, body-frame inertia, mass; offered once at the start time). | Empty by default: group identities, keys and labels of every existing group are unchanged (the policy member enters the identity only when used). The new rigid port is live-only; the rigid key and payloads are unchanged. |
| 2026-11-25 | (M7 prerequisites, host side, not part of the contract) `simulated_mesh_geometry` renders a changing-topology or empty mesh (full rebuild when the frame's topology digest differs from the installed one; refit otherwise, unchanged); `simulated_points_geometry` (IJob tail `AddSimulatedPointsGeometry`); the BVH builder's opt-in parallel build (same tree as serial); recycled mesh mailbox ids. | Fixed-topology streams install exactly as before; scenes without the new chunk are unchanged. |
| 2026-11-25 | (M7a, solver side; [M7a results](SIMULATION_SOLVER_CONTRACT.md)) New solver `liquid.mac` (free-surface liquid on a staggered grid: `surface` mesh.v2 with changing topology, optional `fields` grid.v1 offered as a cached-output port, optional `particles` points.v1; streamed checkpoints, rollback, external macro steps, thread-count invariant) and its generated `liquid_simulation` chunk. No contract member added or changed. | Existing solvers, keys, payloads and caches unchanged. |
| 2026-11-26 | (M7b; [M7b results](SIMULATION_SOLVER_CONTRACT.md)) `rigid.bodies`' `body_mass_properties` gains the channel `external_force` (N ×3, the constant load the solver applies besides `body_load`: m g), between `center_of_mass` and `inertia` (channels stay sorted). An owner that solves a body's motion needs it to reproduce the rigid solver's step. | The payload gains a channel; consumers that read channels by name are unaffected. A direct connection must declare the same channel list (`PortsCompatible`), so an acceptor declaring the M7-prerequisite list must add the channel (the repository's only one, `test.added_mass`, did). `rigid.bodies` stays `m6.1`: its outputs, key and cache are unchanged. |
| 2026-11-26 | (M7b, host side) The group label rule for owned exchanges also requires every member in a coupled member's upstream closure to be predictive (it had been omitted for owned-only couplings); `simulation_group` gains the repeatable field `owned <owner> <partner> [<partner> ...]` (`GroupPolicy::ownedExchanges` from a scene). | Groups without owned exchanges are unchanged; an owned exchange with predictive partners keeps its label. |
| 2026-11-26 | (M7b, solver side) `liquid.mac` `m7b.1`: parameter `bodies` (rigid bodies coupled in the pressure solve: dynamic, prescribed, or following `rigid.bodies` through ports), output `bodies` (`transform.v1`, when there are bodies), ports `body_state`, `body_mass_properties` (accepted) and `body_load` (offered: force and torque about the centre of mass, the mean over the macro step; no `point` channel), declared in `ownedImplicitPorts` when every port body is implicit; `liquid_simulation` chunk field `body`. | Without bodies every frame is byte-identical to `m7a.2`; the version (and so the key) changes. |
| 2026-11-26 | (M7c, solver side; [M7c results](SIMULATION_SOLVER_CONTRACT.md)) `liquid.mac` `m7c.1`: parameters `viscosity`, `viscous_walls`, `surface_tension`, `viscosity_tolerance`, `viscous_cfl`, `capillary_cfl`, `curvature` (on the `liquid_simulation` chunk through the schema); evidence conditions `viscosity` and `surface_tension` ({off, on}) and their cases when on; the physical record names viscosity and surface tension when either is on; checkpoints hold the bodies' last impulses when there are bodies and viscosity. No contract member added or changed. | With both off every frame is byte-identical to `m7b.1` (a dam break with fields and particles, a dynamic and a prescribed body); the version (and so the key) changes. |
| 2026-11-26 | (M7d, solver side; [M7d results](SIMULATION_SOLVER_CONTRACT.md)) `liquid.mac` `m7d.1`: parameter `sheets` (thin open surfaces as face-crossing moving boundaries, preview: `prescribed` rectangles or open meshes, or `port` sheets that accept a `mesh.v2` surface on a port declared exactly as `cloth.shell`'s `surface_state` and offer the pressure load on a port declared exactly as its `surface_load`, `field.v1` over the accepted surface's topology digest, channel `pressure` only); bodies gain `shape: mesh` (closed triangle meshes, inline or `scene_input`); evidence condition `sheets` when there are sheets; `liquid_simulation` chunk fields `sheet` and `body_object`. No contract member added or changed. | Without sheets and mesh bodies every frame is byte-identical to `m7c.1` (a dam break with fields and particles, a dynamic and a prescribed body); the version (and so the key) changes. |
| 2026-11-26 | (M7e; [M7e results](SIMULATION_SOLVER_CONTRACT.md)) `PortDeclaration::startOfStep` (accepted ports, default false): the port must read its source's value at the macro step's start. The group serves a live source's offer as of the step's start for such a port in any order (under Gauss–Seidel with the source first, instead of its end-of-step offer). | Additive; false reproduces every earlier port. `liquid.mac`'s sheet surfaces set it: a staggered sheet whose cloth steps first now reads the step-start state (the bytes of the Jacobi order) instead of drifting a macro step; with the liquid first nothing changes. A cached source keeps its rule. |
| 2026-11-26 | (M7e, host side) A macro end within 1e-6 of a macro step of a live member's output time is that output time (`SimulationGroup::StepMacro`). | Exact multiples are unchanged; a macro step written a few ulp short or long of dividing the frame interval no longer leaves sliver segments (the M7d demo's hundredfold slowdown). |
| 2026-11-26 | (M7e) `cloth.shell` m3a.4 declares three more ports: `surface_mechanics` (offered, `field.v1` over its vertices: `damping_mass` 1/s, `damping_stiffness` s, `fixed`, `force` N ×3, `mass` kg) and `surface_stiffness` (offered, `field.v1` over the upper blocks of its projected elastic Hessian: `column`, `row`, `stiffness` N/m ×9), offered with `surface_state`; `surface_load_steps` (accepted, `field.v1` over (step, vertex) pairs: `impulse` N s ×3, `segment`): when present the cloth takes those steps by backward Euler with the macro step's elasticity linearised at its start. `surface_load` gains the channel `force` (N ×3, before `pressure`). | No output byte, parameter or key changes (ports do not enter keys); groups without the new connections publish the same frames (tested on a rigid+cloth group). A direct connection to `surface_load` must declare the new channel list (`liquid.mac` does). |
| 2026-11-26 | (M7e, solver side) `liquid.mac` `m7e.1`: port sheets take `coupling: implicit` (with `mechanics_port`, `stiffness_port`, `steps_port`, `response`), declared in `ownedImplicitPorts`; evidence condition `sheets` gains `port-implicit`; the sheet ports' load declares `force`; checkpoints hold an implicit sheet's linear model and step history. | Without implicit sheets every frame is byte-identical to `m7d.1` (staggered and one-way sheets included); the version (and so the key) changes. |
| 2026-11-26 | (M8, host side, not part of the solver contract; [M8 results](SIMULATION_SOLVER_CONTRACT.md)) `RISE_SIMULATION_TRUSTED_ROOTS` is split on `;` on Windows (`:` elsewhere, unchanged). `BackendInfo::detail` of `cloth.shell`, `rigid.bodies`, `liquid.mac` and `fire.methane` states the platform evidence; statuses are unchanged (fire `cpu` stays `unsupported`). New committed fixture `tests/data/simulation_golden_cache/`. | No codec, manifest, checkpoint, key or version change; details are not keyed; caches written before M8 read unchanged and re-encode to the same bytes. |
| 2026-11-26 | (M8 part A, solver side; [M8 results §10](SIMULATION_SOLVER_CONTRACT.md)) `fire.methane` gains the parameter `backend` (`"metal"`, the default, or `"cpu"`) and the coarse smoke tier 4; its `cpu` backend is `experimental` and available (unless a Metal-only operator option is set), and `Capabilities::backend` is `"cpu"` when it runs. The CPU backend's description is `deterministic` in both modes. No contract member added or changed; `backend` and tier 4 are not in the fire scene schema. | `"cpu"` enters the effective parameters and so the key; `"metal"` and an absent `backend` do not, so every existing fire key, cache, checkpoint and the solver version are unchanged. Metal output bytes are unchanged. |
| 2026-11-26 | (Host side, not part of the solver contract) Default simulation cache location: a simulation that names no `cache` uses the per-user `<base>/scene-caches/<scene-stem>-<hash>/<name>` (`DefaultSimulationCacheDirectory`, `DefaultSimulationCachePath`; `RISE_SIMULATION_CACHE_DIR` overrides the base) instead of `caches/<name>` beside the scene. | Keys, epochs, payloads and manifests do not contain the directory; caches at explicit locations are found as before; an old default cache is not read (one informational line names it). |
| 2026-11-26 | (M8d, host side, not part of the solver contract; [M8 results §12.4](SIMULATION_SOLVER_CONTRACT.md)) The fire scene schema gains `backend` (`metal`, the default, or `cpu`), so `fire_simulation` takes `backend cpu`. Fire's schema completion leaves `backend` out unless it is `cpu` (an omitted or `metal` value is never completed), matching `FireSolver::Configure`, which keys it only as `cpu`; the predicted capabilities state the CPU memory estimate for it. No host-level backend override exists outside the key. | Every existing fire scene keeps its key byte for byte (pinned in `SimulationSceneTest` J), as does one stating `backend metal`; `backend cpu` keys differently and bakes on the CPU backend through `rise-sim` and the in-process host (`FireCPUBackendTest`). The chunk gains one field; chunk keywords stay 191. |
| 2026-11-26 | (M8 re-baseline, solver side; [M8 results §13](SIMULATION_SOLVER_CONTRACT.md)) `fire.methane` **solver version 2 → 3**: before the pilot is established a burner-rim cell becomes reaction-eligible only at a product mass fraction (CO₂+H₂O)/ρ of 1e-6 (`FireCase::RimIgnitionProductWitness`; was: above the ambient zero, which binary32 rounding residue crossed at step 2–3), on the Metal and CPU backends alike. The test-only parameter `rim_product_witness` (§12.2) is removed. No contract member added or changed. | The version is in the key, so **every fire key changes** and existing fire caches read as stale and rebake; caches of versions 1 and 2 (same grid and receipt formats) stay playable (`FireMethaneSolverCacheVersionPlayable`). Fire output bytes change for the same parameters (ignition about 0.12 s later; developed-fire statistics within run-to-run scatter). |
| 2026-11-26 | (M7f, solver side; [M7f results](SIMULATION_SOLVER_CONTRACT.md)) `liquid.mac` `m7f.1`: implicitly coupled sheets are walls or boundaries of the level set's stencils, the level set is the signed distance to a sheet that holds liquid on one side, and a 2-D grid's sheets push only in its plane; the progress detail reports the sheet's rotation stretch per macro step. `cloth.shell` (`m3a.4`, unchanged otherwise) refuses a `surface_load` with the `force` channel while `surface_load_steps` is unbound. | Bakes without implicit sheets publish the frames of m7e.1 (content-addressed names compared); the version changes every liquid key. No member added or changed. |
| 2026-11-26 | (M7g, solver side; [M7g results](SIMULATION_SOLVER_CONTRACT.md)) `liquid.mac` `m7g.1`, implicitly coupled sheets only: the liquid on a closed face moves with the sheet along its normal (the face mass), a closed face whose free surface lies below the sheet short of it is a free surface in the projection (no load across an air gap), and the reinitialisation's ghosts at the domain walls are constant. The progress detail adds the PCG iteration total and the through-sheet counts. Host side, not part of the solver contract: `SimulationGroup` passes each member a progress object and keeps its last detail (`MemberDetail`); a group bake prints it at the end. | Bakes without implicit sheets publish the frames of m7f.1 (content-addressed names compared); the version changes every liquid key. No member added or changed. |
| 2026-11-26 | (M7h, solver side; [M7h results](SIMULATION_SOLVER_CONTRACT.md)) Ports added, no member changed. `cloth.shell` `m3a.5` offers `surface_elements` (field.v1 over each element's upper 3x3 blocks: element, kind, row, column, stiffness, and the element's gradient on its diagonal items), and inside a macro step with a partner's steps its linear model is corotational (each element's g0 and K0 turned by the element's rotation, set per step from x + h v). `liquid.mac` `m7h.1` accepts it on `sheet_elements` (sheet option `elements_port`) and refuses an implicit sheet with `response stiffness` without it; it accepts the optional `body_contact` (planes, then per body its contact flag, restitution and friction), which, when connected, replaces its fixed wall stop for its body copies (domain walls, restitution 0, friction 0.3) with rigid.bodies' planes and body-body contact; both are owned implicit ports. `rigid.bodies` `m6.2` offers `body_contact` (once, at t = 0), resolves body-body contact (spheres, boxes, cylinders; body options `restitution`, `friction`, `contact`; a mesh body among others needs `contact false`), and resolves a non-sphere body's plane contact at all its support points below the plane together. Checkpoints: the liquid's stream adds the elements (header `elements`, `elementsDomain`) and the body contact (`contactPlanes`, `contactBodies`) only when present. | Bakes without implicitly coupled sheets, without bodies in contact with each other and without boxes or cylinders below a plane publish the frames of m7g.1 / m6.1 (content-addressed names compared, results §9); the three versions change every key of their solvers. Scenes with implicit sheets must connect `surface_elements` (the committed wave and catch do). Chunk keywords unchanged (191). |
| 2026-11-27 | (M7m, solver side; [M7m results](SIMULATION_SOLVER_CONTRACT.md)) `liquid.mac` `m7m.1`: `viscosity` with prescribed and implicitly coupled sheets (refused since m7d): the sheets are no-slip walls of the viscous solve on each wetted side, an implicitly coupled sheet's vertex velocities are unknowns of it (its step matrix as their mass; the system stays symmetric positive definite) and its viscous impulse is part of the steps' impulses on `surface_load_steps`; a staggered or one-way port sheet with viscosity is refused. No port, member or parameter added or changed. | Configurations without viscous sheets publish the frames of m7l.1 (content-addressed names compared, results §5); the version changes every liquid key. |
| 2026-11-27 | (M8 strict re-pin, solver side; [FIRE_SMOKE_STATUS.md](FIRE_SMOKE_STATUS.md) "Fire solver version 4", [BUILD_FLAGS §8](BUILD_FLAGS.md)) `fire.methane` **solver version 3 → 4**: the fire tables, records, optics, sequence, cache and schema sources compile with strict IEEE arithmetic (no fast-math, no FP contraction) in make and Xcode, so fire's bytes no longer depend on the LTO mode or the build system; and the exporter's chemistry-light channels (`chem_CH/C2/CO2`, still `SYNTHETIC_NON_PREDICTIVE`) follow the local reaction at a fixed absolute scale (3e-6 W/m³ of CH band power per W/m³ of heat release, C2 and CO2 at 50/120 and 8/120) instead of max(normalised reaction, normalised temperature). No contract member added or changed. | The version is in the key, so **every fire key changes**; existing fire caches read as stale and rebake; caches of versions 1–3 (same grid and receipt formats) stay playable (`FireMethaneSolverCacheVersionPlayable`). Solver output moves by rounding (the CPU backend's bytes change; developed-fire statistics within run-to-run scatter); rendered chemistry light now marks the reaction zone only. |
| 2026-11-27 | (M9, solver side; syntax and limits: [Parsers README](../src/Library/Parsers/README.md) "Liquid inflow sources and drains"; status: [proposal §5](SIMULATION_IN_RISE_PROPOSAL.md)) `liquid.mac` gains the parameters `sources` and `drains` (inflow regions: box, cylinder nozzle or sphere with a velocity, a window and a piecewise-linear schedule, or rain drops released per column and period; drains remove the liquid in a region; evidence condition `sources`, always preview; the progress detail reports their volumes) and the `liquid_simulation` chunk fields `source` and `drain`; `rigid.bodies` bodies of analytic shape gain `surface_input` (a scene object's mesh) or `surface_vertices` / `surface_triangles` as their coupling surface in the record (`rigid_simulation` body option `surface <object>`), so `rigid_surface` can drive a cloth collider made from the same mesh while the body keeps body-body contact; the liquid's barrier watertightness check judges only faces whose segment between cell centres crosses the sheet once (diagnostic; a sagging sheet crossing a segment twice had produced false holes), and its progress detail reads `barrier holes (paths of open faces through the sheet pinned all round) N (faces crossed twice by the sheet, not judged: up to M)`. Host side, not part of the contract: a single-solver `rise-sim` bake prints the solver's last progress detail when it finishes. No contract member added or changed. | Written back only when present: configurations without them keep their effective parameters, keys and frames (all committed non-fire simulation scenes' keys and reduced bakes compared byte for byte); solver versions unchanged (`liquid.mac` m7m.1, `rigid.bodies` m6.2). Checkpoints gain `sources` only with sources. No chunk keyword added. Tests: `LiquidSourceTest`, `ClothRigidPrimitiveTest` (fast tier). |
| 2026-11-28 | (Solver side; [Parsers README](../src/Library/Parsers/README.md) "Cloth that reads as fabric") `cloth.shell` **m3a.8 → m3a.9**: a cloth is in still air by default: `drag_coefficient` 0 → 1.2 (a thin flat plate broadside, Re 1e3-1e5) and `air_density` 1.2 → 1.225 kg/m³ (ISA sea level, 15 °C); an explicit `drag_coefficient 0` is a vacuum. The drag (quadratic, along the normal, against still air) takes the vertex's lumped area scaled by the change of its area vector (was the triangles' thirds: 2/3 to 4/3 of the lumped area, a checkerboard under the alternating triangulation) and the held force is limited to what stops a vertex's normal motion within the step. Drag no longer makes the label preview: it joins the predictive conditions (`drag` = `none` | `quadratic-normal-still-air`) with two evidence cases when on, `drag-flat-n8` (a sheet falling broadside to its terminal state against the closed form with gravity, quadratic drag and the mass damping: exact up to the Newton tolerance, tolerance 1e-8, a solver-tolerance level) and `drag-edge-n8` (an edge-on fall at the vacuum rate; 1.3e-4 / 7.8e-7 / 4.5e-9 for backward Euler / BDF2 / implicit midpoint, 1.25 × the largest over the built-in records). The scope names what the air model leaves out (skin friction, added mass, wake, wind). New built-in record `silk-charmeuse` (0.14 kg/m², stretch 800 / 600 N/m and shear 10 N/m as silk-lightweight, ν 0.2, bending 3e-6 / 2.5e-6 N m, Rayleigh 0.05 / 2e-4; representative, not measured); no existing evidence tolerance moved with it. Host side: a group notes a cloth that has its own drag and is loaded through `aerodynamic_drag` (air counted twice), and `rise-sim`'s group bake prints its members' notes as a single producer's bake does. | Every cloth that does not set `drag_coefficient 0` gets new bytes and keys; with drag 0 the frames differ from m3a.8 only through the version in the key. Evidence persisted for m3a.8 is not reused (keyed by version). |
| 2026-11-28 | (Solver side; [SIMULATION_FIRE_LOOK.md](SIMULATION_FIRE_LOOK.md) "Sustained pilot") `fire.methane` gains the parameter `pilot_duration` (text, a number 1 < x ≤ 16 in flow-through times; legacy transport `RISE_FIRE_PILOT_DURATION`, written by `Configure`, never read as a default) and the `fire_simulation` field of the same name: the case's 900 K burner-rim ignition pilot stays on for x flow-through times instead of 1 (16 = past the case's 25.2 s target). The case record gains the authored `pilot_duration_multiplier_t_ft` and the derived `sustained_pilot` (`record_class` `SYNTHETIC_NON_PREDICTIVE`), so the case ID differs; `Configure` adds a `SYNTHETIC_NON_PREDICTIVE` note and refuses it with `inert_plume`; the progress detail reports the pilot's heat (kW, share of the fire's heat release). Both backends honour it (the pilot is evaluated in the shared driver from the case record). No contract member added or changed; solver version stays 4. | Keyed only when set: fire's schema completion and `Configure` leave it out unset, so every existing fire scene's effective parameters, key, case ID and frame bytes are unchanged (pinned keys in `SimulationSceneTest` J; a tier-6 certified window baked before and after the change gives the same case ID and byte-identical frames). No chunk keyword added. |
| 2026-11-28 | (Solver side; [showcase `unveiling`](SIMULATION_SHOWCASE.md)) `cloth.shell` **m3a.9 → m3a.10**: a Newton iteration whose projected (positive definite) Hessian admits no multigrid on its element-pattern part is solved by CG on the whole matrix with block-Jacobi preconditioning (`ClothModel.cpp` `Solve`). The multigrid and the direct factor see only the pattern part; a cloth-cloth pair whose four points are only partly pattern neighbours leaves a non-principal part of its projected block there (the rest in the extension), which a stiff barrier makes indefinite. m3a.9 then returned no direction and Newton fell back to a diagonally scaled gradient step, which stalls in crumpled self-contact: the `unveiling` final (61 x 61, gathered `silk-charmeuse`) failed at t = 0.085 s with "did not reach its tolerance (residual 10.2 m/s^2)" after four halvings, as did 41 x 41 and 51 x 51, 32 substeps, `drag_coefficient 0` (m3a.8 and m3a.9 alike) and m3a.8's air (C_d 1.0, rho 1.2) under m3a.9's drag area; m3a.8's final had passed by chance (13 halvings) under its checkerboard drag area. The progress detail adds ", block-Jacobi fallbacks N" when N > 0. Regression: `ClothSolverTest` `CrumpledSelfContact` (21 x 21, stretch_u 0.8: m3a.9 failed at t = 0.34 s, m3a.10 bakes without a halving). | Only runs that reach that case change (needs `self_collision`: without cloth-cloth pairs the pattern part is the whole matrix, which is positive definite when projected); every other run gives the frames of m3a.9, but the version enters every cloth key, so m3a.9 caches are stale. No parameter, port or chunk keyword changed. |
| 2026-11-29 | (Solver and adapter side; [Parsers README](../src/Library/Parsers/README.md) "Cloth that reads as fabric") `cloth.shell` **m3a.10 → m3a.11**: the air is an implicit quasi-steady **inclined plate** by default (`air_model plate`; `normal` keeps m3a.10's explicit drag): per vertex, normal and gas frozen at the step's start, a normal force with attached-flow lift linear in the tilt (`lift_slope`, default `auto`: Helmbold's slope of the rest sheet's aspect ratio along the local flow, with the thin aerofoil's chordwise loading, centre of pressure at the quarter chord) plus broadside drag (`drag_coefficient`, now C_D), skin friction by Reynolds number (`skin_friction auto`: Blasius, then the mixed turbulent law; `air_viscosity` by Sutherland's law at a gas's temperature), as a convex dissipation potential minimised with the step (a symmetric positive semidefinite diagonal block per vertex: no new matrix pattern); and **added air mass** along the frozen normal (`added_mass`, default 1: a local strip-profile estimate) with its configuration dependence (the Lagrangian of the air's kinetic energy) applied explicitly, at the state extrapolated to the step's end under BDF2. New accepted port **`surface_air`** (`field.v1` over the vertices: `density` kg/m³, `temperature` K, `velocity` m/s ×3; read at each macro step's start and held; unbound: still air; refused with `air_model normal` or a vacuum) and adapter **`gas_sample`** (grid.v1 + the auxiliary `surface_state` → `surface_air`: sampled gas, ideal-gas density; exact up to the trilinear sampling, predictive; auto-attached like `aerodynamic_drag` in `port_source`). Evidence condition `drag` gains `plate-quasi-steady` with the cases `plate-flat-n8` (broadside to the terminal state with the added mass, lift off: a flat sheet with lift glides off and tumbles) and `plate-edge-n8` (edge-on in a uniform updraft to the skin-friction terminal speed), both at a solver-tolerance level (1e-8); the plate model is **preview** (`fidelityLimit`; its scope names what it leaves out: reactive flutter terms, stall and hysteresis, the lagged skew part of the lift, the local added-mass estimate, the gas's acceleration). The cloth checkpoint gains `air_gas_density`, `air_gas_temperature`, `air_gas_velocity` only while a gas is held. In the linear model of an implicitly coupled sheet (a partner's steps) the cloth keeps m3a.10's explicit still-air drag and no added mass, and `surface_mechanics` offers m3a.10's force. No contract member added or changed. | The version is in the key: every cloth key changes, and every cloth with air (the default) gets new frames and is preview; a vacuum (`drag_coefficient 0`) and implicitly coupled liquid sheets publish the frames of m3a.10 (`liquid_honey_cloth` baked under both: content-addressed names equal). `aerodynamic_drag` (identity version 1) is unchanged. Parameters `air_model`, `lift_slope`, `skin_friction`, `air_viscosity`, `added_mass` enter the effective parameters (and the schema); no chunk keyword added. Tests: `ClothSuiteTest` `ClothAirTest` (closed forms and reference ODEs), `SimulationGroupSuiteTest` (`gas_sample`), `SimulationPlumeBannerTest` (a cached plume through `gas_sample`). |
| 2026-11-29 | (Adapter and host side; [Parsers README](../src/Library/Parsers/README.md) "Cloth that reads as fabric") **Time reconstruction and sub-grid turbulence (M2 of the cloth air plan).** `IPortAdapter` gains `WantsBracket()` (default false) and `ConvertBracketed(offer, accept, const Bracket&, auxiliary, resolve, accepted, error)` (default: `ConvertWithAuxiliary` of `bracket.before`), with `struct IPortAdapter::Bracket {before, after, beforeTime, afterTime, time, holdBegin, holdEnd}`; `CachedPortFeed` gains `AcceptBracket`. The group serves a wanting adapter on a cached member the entries bracketing its macro step's midpoint (cache time) and the hold window ([stepStart, stepEnd] + the offset); a live member's latest offer alone. **`gas_sample` version 1 → 2**: `time_interpolation` `advected` (default: frozen-turbulence reconstruction, frame k sampled at x − a τ and frame k+1 at x + a (Δ − τ), blended linearly in time, a the blend of the two frames' velocities at x; exact for a uniformly translating field, second order otherwise; plain linear at x where a displaced sample leaves the data), `linear`, or `hold` (m3a.11's latest frame, served unbracketed and unchanged); past the last cached frame the last one is held, before the first nothing is served (still air). `turbulence` `synthetic` (default) or `none`: a Smagorinsky estimate of the sub-grid kinetic energy (C_s 0.17, Lilly's equilibrium with the Kolmogorov spectrum, C_K 1.6: k ≈ 0.105 Δ² \|S\|², central differences one cell apart) on a new `turbulence` channel (m²/s²), and a synthetic divergence-free velocity (random Fourier modes on 24 shells over [π/Δ, 64 π/Δ], Kolmogorov shares, 4 directions per shell, swept by the resolved velocity, renewed over each scale's Lagrangian time `turbulence_time` (κ_c/κ)^(2/3) by overlapping realisations, filtered by the vertex's patch along the surface, every draw a counter-based hash of (`seed`, shell, direction, window)) added to `velocity` as its mean over the hold; `turbulence_time` (s, default 0.1), `seed` (default 0). With `turbulence synthetic` the adapter's fidelity is preview (a synthetic field, not a prediction of the unresolved flow); with `none` predictive. A grid sample outside every block takes the channel's background only when it is a gas state (a temperature above 1 K, a positive density), else the ambient gas (it blended as 0 K, or a vacuum, before). `cloth.shell` stays **m3a.11** (no result of a cloth without `gas_sample` changes): `surface_air` also takes the optional `turbulence` channel (held and checkpointed as `air_gas_turbulence`, not read by the air model; the declaration lists it); a cloth with `air_model normal` or a vacuum connected to `surface_air` is refused at the group's Configure and, for a scene bake, before anything upstream is baked (`SceneCouplingPreflight`); `added_mass` ∈ [0, 10], `air_viscosity` ∈ [1e-6, 1e-3] Pa s, `lift_slope` ≤ 2π, `skin_friction` ≤ 0.1 are refused outside; a restored gas must be finite (density ≥ 0, temperature > 0, turbulence ≥ 0); a bound `surface_air` with nothing to serve (still air) is counted once in the progress detail. No contract member changed. | Only connections through `gas_sample` change key (its identity's version and parameters); `aerodynamic_drag` (identity version 1), every other adapter, the fire and every cloth without `gas_sample` keep their keys and bytes (measured: the planned keys of all 45 simulations in `scenes/` equal under both builds apart from `hearth`'s pennant; a pennant fed through `aerodynamic_drag` bakes the same frames; `gas_sample time_interpolation=hold turbulence=none` bakes `hearth`'s m3a.11 frames). Tests: `SimulationGroupSuiteTest` (`SimulationPortAdapterTest`: the translating field, second-order convergence, frame times, hold, past the last frame, the fallback, missing blocks, Smagorinsky on a shear, the synthetic field's divergence, energy, correlation time, hold mean, determinism; `SimulationGroupSceneTest`: the preflight), `SimulationPlumeBannerTest` (an unsteady cache through the group: midpoint interpolation, the turbulence channel, threads, checkpoint resume), `ClothSuiteTest` (`ClothAirTest`: the channel set, refusals, the bounds, Restore, a 33 × 33 thread check, the unavailable note). |
| 2026-11-29 | (Solver side; [Parsers README](../src/Library/Parsers/README.md) "Cloth that reads as fabric", [showcase `conjurer`](SIMULATION_SHOWCASE.md)) `cloth.shell` **m3a.11 → m3a.12**: the added air mass acts along the normal of each vertex's **patch** (the grid's vertices within half its added-mass length, clipped to the sheet; the patch's vector area over its length) instead of the vertex's own normal, with a share s(r) = 1 for r = \|vector area\| / area ≥ 1/2 and 4 r (1 − r) below (a patch folded on itself, whose entrained flow has no direction). The air's kinetic energy is T_a = Σ ½ m_a s (n̄·v)², and its explicit configuration term (dT_a/dx − (dM/dt) v, at the BDF2-extrapolated state as before) follows the patch normals. The m3a.11 term turned with the vertices' normals at the cell's rate: explicit, it was stable only for steps below about the cell's crossing time over the added-to-cloth mass ratio (a 4 m/s dent in 61 × 61 silk: about 0.7 ms against the 2.1 ms substep), and where `conjurer`'s props dented its canopy it diverged (measured: correction accelerations from 1e4 to 1.8e6 m/s², cloth vertices at 23 m/s beside props at 4 m/s, until the kinematic contact stages ran out at 400). A patch's vector area depends only on its boundary, so its normal turns at the patch's rate and the term stays at ρU²/m″ whatever the mesh (a dented disc at 21/41/81 vertices a side: m3a.11 1.2e3/1.9e3/3.9e3 m/s², m3a.12 0/107/113 m/s², ρU²/m″ = 140). Flat sheets are unchanged (the patch normal is the normal; `plate-flat-n8` within 1e-8). Also: when the kinematic contact stages stall, the cloth is relaxed to convergence (at least 50 Newton iterations) before the motion is declared infeasible, also in interactive mode, whose truncated 3-iteration solve could leave the cloth pressed into the barrier (a gap of 4e-7 m against the barrier's 1e-3) and refuse a motion the relaxed cloth makes room for (measured on the live-test scene of `SimulationSceneSuiteTest`, a 21 × 21 sheet falling onto a slowly moving ball: of the scene and 8 small perturbations of it (origin, resolution) m3a.11 failed 2, the patch normals without this 3, with it none); a bake's solves already converge, so bakes are unaffected. No contract member, parameter or port added or changed. | The version is in the key: every cloth key changes. Runs with added mass (the plate default) get new frames; `added_mass 0`, `air_model normal`, a vacuum and the linear model of an implicitly coupled sheet compute what m3a.11 computed. Tests: `ClothSuiteTest` `ClothAirTest` (`AddedMassRefinement`: the dented disc's correction bounded by 2 ρU²/m″ and converging under refinement, which m3a.11 fails by 9-28×; Lagrange's terms against central differences and the spinning sheet's energy with the patch normals); `SimulationSceneSuiteTest`'s live scene (interactive, its bake stalled without the converged relaxation); `ClothSolverTest`'s crumpled `unveiling` drape (the m3a.10 regression) runs in m3a.10's air (`air_model normal`), where it still needs the block-Jacobi fallback, and in the default air, which bakes it without one or a halving. |
| 2026-12-02 | (Solver side) `cloth.shell` **m3a.12 → m3a.13**: an implicitly coupled sheet (a partner's steps: the linear model, m7i) continues from the binary32 state it offers at the end of **every** macro step. m3a.12 rounded its state (`ClothSystem::RoundState`) only in `OfferState`, which runs at macro ends that are not output frames; at a frame `Publish` offers the state and the cloth went on from its unrounded state, so the partner's linear copy and the cloth started the next macro step from different values there, and a group at a fixed macro step gave different frames at 30 and at 60 frames per second (reproduced: a 24-cell liquid + cloth flap at macro step 1/60 s, 9 of its 10 shared frames differed in both members). The rounding now happens at the macro end before any frame is published (the published frame, normals included, is computed from the rounded state). No contract member, parameter or port changed. | The version is in the key: every cloth key changes, so every cloth cache is stale. Only implicitly coupled sheets get new frames (`honey`, `cascade`, `scenes/Tests/Simulation/liquid_honey_cloth`, `liquid_cloth_catch`, `liquid_cloth_wave`; their liquid's frames change with them); every other cloth run computes what m3a.12 computed. Test: `LiquidClothCouplingTest` O (the coupled flap at 30 and 60 frames per second publishes the same bytes at the shared times; `LiquidRigidTest` F checks the same for an owned rigid body, which already held). |
| 2026-12-06 | (Solver side; [FIRE_SMOKE_SOOT_LSP_ANALYSIS.md](FIRE_SMOKE_SOOT_LSP_ANALYSIS.md)) `fire.methane` **solver version 4 → 5**: promotes the Phase 1b/1c $\mathrm{O}_2$-free Laminar Smoke Point (LSP) rich-window soot closure to the default for reacting methane on the `fire.methane` solver and `fire_simulation` scene schema: `soot_lsp_prefactor` = `"0.68"` m³/(kg·s) (from `FireSimulationMethaneRecord::DefaultMethaneSootLspPrefactorM3PerKGS`, C++ record accessor leaving `PhysicalV1()`'s frozen CBOR unchanged; $\text{CH}_4 + \text{CO}_2 \to 2\,\text{C(gr)} + 2\,\text{H}_2\text{O}$ with $C^1$ cubic Hermite turn-on over $[1000\text{ K}, 1300\text{ K}]$ and fail-closed non-negative formation-heat guard $r_F\,\text{LHV} - \Delta h_C \ge 0$), `soot_ltb_mixing_cap` = `"1"` ($\min(k_{\text{LTB}}, 1/\tau_{\text{mix}})$), `soot_ltb_diameter_nm` = `"20"` nm (from `FireSimulationMethaneRecord::DefaultMethaneSootLtbDiameterNM`), `soot_radiative_fraction_cap` = `"0.45"`, and `soot_self_absorption` = `2` (six-flux soot radiation with absorption/deposition). `floor_emissivity` remains unset by default (as in v1–v4; directly verified at tier 8 in `t8_m068_flooroff`: `7.104 mg/s` formed, `0.889 mg/s` escaping at `1.0 m` [`-0.6%` vs `floor_emissivity=1`], `12.51%` escape fraction, $\chi_{\text{rad}} = 0.2113$, `32.88 kW`, zero retries; Phase 1c sensitivity/high-$A_f$ runs used `RISE_FIRE_FLOOR_EMISSIVITY=1`). Both `soot_lsp_prefactor` and `soot_radiative_fraction_cap` accept `"off"` for opt-out; active `soot_lsp_prefactor` requires active `soot_radiative_fraction_cap` (refused fail-closed with `"off"`), and `soot_ltb_*` require active `soot_lsp_prefactor`. Shared default resolution (`ResolveFireSootDefaults`, used identically by `FireSolver::Configure` and `FireParameterSchema::Complete`, including empty text) falls `soot_lsp_prefactor` back to `"off"` (and `soot_ltb_*` to `""`) when `inert_plume`, nonzero `methane_soot_yield`, `soot_sheet_oxidation`, or `soot_radiative_fraction_cap "off"` is authored without an explicit `soot_lsp_prefactor`, and falls `soot_radiative_fraction_cap` / `soot_self_absorption` back to `"off"` / `0` on `inert_plume` (and `soot_self_absorption` to `0` when `soot_radiative_fraction_cap "off"`). Note that a scene authoring legacy `methane_soot_yield` without explicit radiative options inherits `soot_radiative_fraction_cap = "0.45"` and `soot_self_absorption = 2` (in `scenes/`, only `hearth.RISEscene` uses `methane_soot_yield` and already states both). Active v5 soot closure parameters are hashed into `FireCase::caseRecordId` (`soot_closure` block, `model_version` = `lsp_o2free_ltb_v1` or `r273_soot_radiation_v1`) and `sourceInputIdentity_` so checkpoints cannot silently cross active LSP / radiative-cap / self-absorption closures (legacy `methane_soot_yield` and `soot_sheet_oxidation` remain keyed at the solver/scene cache layer, not in `FireCase::caseRecordId`); historical unauthored cases (`hasSootClosure == false`) keep their pre-v5 `r57` case IDs and low-level driver defaults unchanged. **Resolution-tier & qualification caveats:** soot inventory, luminous intensity, and escaping smoke are resolution-tier-dependent under v5 (Phase 1c Table 5c-1, run with `floor_emissivity=1`: tier 6 forms ~39% less soot and carries ~2.9–3.7× less luminous-zone soot than tier 8; tier 8 → 10 is close on formation `+7.5%` and $\chi_{\text{rad}}$ `+0.0017` while escaping flux drops `-18%`, escape fraction `14.75% → 11.73% → 8.92%`, and upper-flame $Y_{\text{soot}}$ rises, with the tier-10 arm sampled ~2.2 s post-pilot from `r262` `t = 3.0 s` rather than a late-window `t >= 10 s` state). No contract member added or changed. | The version is in the key, so **every fire key changes** (`SimulationSceneTest` J re-pinned at version 5: base `6f2c8ca7…f5fd`, options `51a36288…9950`); existing fire caches read as stale and rebake; caches of versions 1–4 (same grid and receipt formats) stay playable (`FireMethaneSolverCacheVersionPlayable`). Explicit v5 defaults normalize identically to omitted defaults (`Configure` and schema `Complete` produce identical keys, including fallback paths and empty text); `pilot_duration` remains keyed-only-when-set; `RISE_FIRE_SOOT_LSP_*` / `RISE_FIRE_SOOT_LTB_*` are never read as legacy env defaults. Both Metal and CPU backends share the CPU source authority. Tests: `FireSimulationRecordsTest`, `FireCaseTest` (lineage round-trip/refusals + unchanged `r57` ID), `FireCachePlaybackTest` (versions 1–5 playable, 0/6 refused), `FireSimulationSolverTest`, `FireSolverTest` (v5 defaults/opt-out/radiative-coupling refusals + uninterrupted & `SIGINT` stop/resume byte-for-bit identity under v5), `FireCPUBackendTest` (including `--agreement 10`), `SimulationSceneSuiteTest` (scene-level fallback & empty-string parity), `FireSequenceTest`, `FireProductionCalibrationTest`, `BuildParityTest`. |
| 2026-12-06 | (Solver side; [FIRE_SMOKE_SOOT_LSP_ANALYSIS.md](FIRE_SMOKE_SOOT_LSP_ANALYSIS.md) §5d) **Multi-fuel 7-species hydrocarbon generalization + Propane ($\text{C}_3\text{H}_8$)**: generalizes the `fire.methane` production stack (source authority, transport, force, Metal/CPU projected-Heun owners, checkpoints, manifests, driver, `FireSolver`, and `FireParameterSchema`) to dispatch any adopted 7-species hydrocarbon fuel record via `fuelRecordId` / `fuelId` without process-global fuel state, and adds **Propane ($\text{C}_3\text{H}_8$)** backed by cryptographically pinned CBOR64 records (`FireSimulationPropaneRecordData.inc`: NASA CEA `thermo.inp` NASA-9 thermochemistry, `LHV = 46.335 MJ/kg`, exact rational stoichiometry $\text{C}_3\text{H}_8 + 5\,\text{O}_2 \to 3\,\text{CO}_2 + 4\,\text{H}_2\text{O}$ and rank-3/rank-4 nullspace certificates, Cantera 3.1.0 `gri30.yaml` PCHIP $\mu(T), k(T)$ transport, Zabetakis 1965 $T_{\text{AIT}} = 723.15\text{ K}$, gas-band baseline $\chi_r = 0.20$, and $\mathrm{O}_2$-free LSP formation $\text{C}_3\text{H}_8 + 2\,\text{CO}_2 \to 5\,\text{C(gr)} + 4\,\text{H}_2\text{O}$ with positive formation heat `+1.26 MJ/kg C` and empirical tier-6 default $A_f = 15\text{ m}^3/(\text{kg}\cdot\text{s})$, $d_p = 20\text{ nm}$). Adds `fuel` (`"methane"` [default] or `"propane"`) to `FireSolver` and `fire_simulation`, keyed **only when non-default** (`"propane"`, mirroring `backend`), with `soot_lsp_prefactor = "off"` producing exact `0.0` soot on propane unless `methane_soot_yield` is explicitly set. Supports propane pool pairs `(0.30 m, 33 kW)` plus NIST TN 2162r1 `0.37 m` cases (`20.7`, `34.4`, `50.1 kW`); methane keeps `(0.30 m, 33 kW)`; unsupported `(fuel, pool_diameter_m, heat_release_rate_kw)` pairs fail closed at scene load, `rise-sim status`, and `Configure`. Legacy non-projected-Heun Metal path and `RebuildProductionTemporalManifest` refuse non-methane fuels fail-closed. Solver version stays `5`; no contract member added or changed. | Existing methane CBOR records (`PhysicalV1()`, `OpenV1()`), table package ID (`e7912153…eeed`), `FireCaseTest` `r57` round-trip, certified bytes, and v5 cache keys (`6f2c8ca7…f5fd` / `51a36288…9950`) are unchanged (`fuel methane` keys identically to omitted `fuel`; fast-mode `CheckFastModeConservation` reads element mass fractions from the fuel record). `fuel propane` gets distinct case IDs, keys, manifests (`preview_gas_zero_condensable`), and `window_launch.v1` `fuel propane` receipts, and runs on both Metal and CPU backends (3-step tier-4 Metal/CPU agreement within `5.0e-11` fuel / `4.7e-9` T / `5.0e-6` velocity; tier-4 CPU stop/resume bit-identical; cross-fuel checkpoints refused in both directions). Preliminary **tier-6 uncertified fast-mode** (`dt <= 4 ms`, `floor_emissivity` unset) check on NIST 37 cm / 34.4 kW propane (`A_f = 15`, `t = 0..4.5 s`, 1,475 steps, zero retries, sealed): `HRR = 33.69 kW` (`-2.1%`), `peakT = 1742 K`, partial `2.5–4.5 s` escaping flux `2.062 mg/s` (`y_s = 0.00278`) and `3.5–4.5 s` tail `2.33 mg/s` (`y_s = 0.00314` vs NIST `0.0046 ± 0.0004`, while inventory decayed `18.75 → 7.02 mg`); **caveats:** total $\chi_{\text{rad}}$ unmeasured (`end_time_s < statistics_start_s`), centerline $Y_{\text{soot}}(z)$ shape mismatch vs NIST (`~12×` low at `0.14 m`), `FAST_CONSERVATION` residuals (`< 4e-9`) observed on live stderr (not archived), tier-8 / settled / certified propane runs not yet executed; `fire_propane_pool_scene.RISEscene` is an unbaked fixture. Propane tests: `test_fire_simulation_record_generator.py` (13/13), `FireSimulationRecordsTest`, `FireCaseTest`, `FireSimulationSolverTest`, `SimulationSceneSuiteTest`, `FireSolverTest`, `FireCPUBackendTest`, `FireCPUMetalAgreementTest`. Regression tests: `FireProductionSolverTest`, `FireProductionCalibrationTest`, `FireCachePlaybackTest`, `FireSequenceTest`, `SceneEditorSuggestionsTest`, `BuildParityTest`. |
| 2026-12-06 | (Solver side; [FIRE_SMOKE_SOOT_LSP_ANALYSIS.md](FIRE_SMOKE_SOOT_LSP_ANALYSIS.md) §5e) **Stage W1 Dry Flaming Wood Volatiles (`fuel wood`) + Hot Pyrolysis Injection (`T_inj`)**: extends `FireSimulationMethaneRecord` to accept exact-rational composite fuel formulas and per-fuel injection temperatures (`InjectedTemperatureK()`), adds **Stage W1 Dry Flaming Wood (`WOOD_VOL`, `preview_only`)** backed by cryptographically pinned CBOR64 records (`FireSimulationWoodRecordData.inc`: chosen 25-mol surrogate of 9 species in pinned NASA CEA `thermo.inp` and Cantera 3.1.0 `gri30.yaml`, exact rational formula $\text{C}_1\text{H}_{52/25}\text{O}_{24/25}$, `O/C = 0.96`, `MW = 29.467 kg/kmol`, `LHV = 16.202 MJ/kg`, $s_{\text{st}} = 1.1294$, $Z_{\text{st}} = 0.1710$, whole physical record `SHA-256 = ab66d19f…0d04`, Cantera mixture PCHIP $\mu(T), k(T)$ transport record `SHA-256 = 4d80f936…8c7f`, `T_inj = 623.15 K` [range `593.15–653.15 K` preserved in CBOR], solid-wood gate `T_AIT = 700.0 K`, gas-band baseline $\chi_r = 0.20$, $\mathrm{O}_2$-free LSP formation `r_F = 2.3590` / `+5.46 MJ/kg C` with empirical chosen tier-6 default $A_f = 30\text{ m}^3/(\text{kg}\cdot\text{s})$, $d_p = 20\text{ nm}$), and adds `"wood"` to `FireSolver` and `fire_simulation` (`fuel` keyed when non-default) supporting `(0.30 m, 33 kW)`, `(0.37 m, 34.4 kW)`, and `(0.40 m, 50 kW)` enforced fail-closed at scene load, `rise-sim status`, and `Configure`. `soot_lsp_prefactor = "off"` yields exact `0.0` soot on wood unless `methane_soot_yield` is explicitly set. Condensed-organics smoke transport (`Y_cv`/`c_condensed`) is deferred to Stage W2. Solver version stays `5`; no contract member added or changed. | Existing methane and propane CBOR records, `r57` case round-trip, table package ID (`e7912153…eeed`), certified bytes, and v5 cache keys (`6f2c8ca7…f5fd` / `51a36288…9950`) are unchanged. `fuel wood` injects hot pyrolysis volatiles (`T_inj = 623.15 K`) via `injectedConservative[8]` across CPU and Metal (3-step ~5 ms pre-ignition warm-mixing tier-4 Metal/CPU agreement within `7.7e-12` fuel / `2.74e-9` T / `1.04e-7` energy / `6.02e-6` velocity; tier-4 CPU stop/resume bit-identical across worker counts; cross-fuel checkpoints refused, with raw `LoadMethaneRunCheckpoint` refusal implicit via temperature re-inversion mismatch). Preliminary **tier-6 uncertified fast-mode** (`floor_emissivity` unset, uncapped `dt <= 1.646 ms`, pinned record `ab66d19f…0d04`, key `0ed97d93db78`, `+1`-offset flux convention) check on `0.40 m / 50 kW` wood campfire (`A_f = 30`, `t = 0..4.5 s`, 2,738 steps, 33 frames sealed, zero retries): `HRR = 49.03 kW` (`-1.9%`), mean frame peak `T = 1748 K` (abs max `1815 K`), partial `2.5–4.5 s` escaping flux `3.220 mg/s` (`y_s = 0.00104` per kg volatiles) and `3.5–4.5 s` tail `2.563 mg/s` at `1.0 m` (`y_s = 0.00083`; `2.714 mg/s` / `y_s = 0.00088` at `1.5 m`, vs NIST FCD wood cribs `0.00195 ± 0.00031` and TN 2327r1 `0.00455 ± 0.00085` per kg solid mass lost, while inventory decayed `55.21 → 23.02 mg`; capped `dt <= 4 ms` arm gives ~20% higher inventory/flux), archived `FAST_CONSERVATION` residuals (`campfire40_t6_af30_pinned.log`, 274 checks logged every 10th step): `max C_rel = H_rel = 2.005e-8` (step 1), `max energy_rel = 1.516e-8` (step 51), `max mass_rel = 1.844e-9`, step 2,731 `C_rel = 3.23e-10` / `energy_rel = 1.04e-9`; **caveats:** total $\chi_{\text{rad}}$ unmeasured (`end_time_s = 4.5 s < statistics_start_s = 10.73 s`), `T_inj > T_pilot` warm-vertex behavior (seed still required from pilot ramp ~0.14 s), `preview_only` surrogate composition, tier-8 / settled / certified wood runs not yet executed; `fire_wood_campfire_scene.RISEscene` is an unbaked fixture (with render-only 1050 K blackbody glowing char bed and crib logs). Wood tests: `test_fire_simulation_record_generator.py` (14/14), `FireSimulationRecordsTest`, `FireCaseTest`, `FireSimulationSolverTest`, `SimulationSceneSuiteTest`, `FireSolverTest`, `FireCPUBackendTest`, `FireCPUMetalAgreementTest`. Regression tests: `FireProductionSolverTest`, `FireProductionCalibrationTest`, `FireCachePlaybackTest`, `FireSequenceTest`, `SceneEditorSuggestionsTest`, `BuildParityTest`. |
